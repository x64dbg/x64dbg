#include <ElfBug/elf/ElfSymbols.h>
#include <ElfBug/elf/ElfImage.h>
#include <cxxabi.h>
#include <zydis_wrapper.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace ElfBug
{
    namespace
    {
        constexpr uint64_t kMaxSymtabBytes = 64 * 1024 * 1024;
        constexpr uint64_t kMaxStrtabBytes = 64 * 1024 * 1024;
        constexpr uint64_t kMaxRelaBytes = 32 * 1024 * 1024;
        constexpr uint64_t kMaxPltBytes = 8 * 1024 * 1024;
        constexpr uint64_t kMaxDynamicBytes = 256 * 1024;
        constexpr size_t kMaxSymbolNameLen = 4096;
        constexpr size_t kMaxDemangleInputLen = 4096;
        constexpr uint32_t kMaxGnuHashBuckets = 1024 * 1024;
        constexpr uint32_t kMaxGnuHashChainSteps = 2 * 1024 * 1024;
        constexpr uint64_t kMaxUnsizedOffset = 0x10000;
        constexpr size_t kMaxEnclosingWalk = 16;

        constexpr uint16_t kVersymHidden = 0x8000;
        constexpr uint16_t kVersymIndexMask = 0x7FFF;

        ElfSymbolKind symbolKindFromType(const unsigned char stType)
        {
            switch(stType)
            {
            case STT_FUNC:
            case STT_GNU_IFUNC:
                return ElfSymbolKind::Function;
            case STT_OBJECT:
            case STT_COMMON:
                return ElfSymbolKind::Object;
            default:
                return ElfSymbolKind::Other;
            }
        }

        int bindingPriority(const uint8_t binding)
        {
            switch(binding)
            {
            case STB_GLOBAL:
            case STB_GNU_UNIQUE:
                return 3;
            case STB_WEAK:
                return 2;
            case STB_LOCAL:
                return 1;
            default:
                return 0;
            }
        }

        int kindPriority(const ElfSymbolKind kind)
        {
            switch(kind)
            {
            case ElfSymbolKind::Function:
                return 4;
            case ElfSymbolKind::Object:
                return 3;
            case ElfSymbolKind::Other:
                return 2;
            case ElfSymbolKind::PltStub:
                return 1;
            case ElfSymbolKind::Import:
            default:
                return 0;
            }
        }

        bool isInternalAlias(const std::string_view name)
        {
            return name.starts_with("__GI_") ||
                   name.starts_with("_dl_") ||
                   name.starts_with("__libc_") ||
                   name.starts_with(".L") ||
                   name.starts_with('$');
        }

        // True if 'a' is a strictly better canonical name for an address than 'b'.
        bool betterCanonical(const ElfSymbol & a, const std::string_view nameA,
                             const ElfSymbol & b, const std::string_view nameB)
        {
            const bool synA = IsSyntheticSymbolKind(a.kind);
            const bool synB = IsSyntheticSymbolKind(b.kind);
            if(synA != synB)
                return !synA;

            if(a.hiddenVersion != b.hiddenVersion)
                return !a.hiddenVersion;

            // Exported (GLOBAL / GNU_UNIQUE / WEAK) beats LOCAL; within exported symbols,
            // prefer public names over internal aliases (__libc_*, __GI_*, _dl_*) so glibc
            // weak_alias(__libc_calloc, calloc) resolves cleanly, then prefer GLOBAL over WEAK.
            const bool exportedA = a.binding != STB_LOCAL;
            const bool exportedB = b.binding != STB_LOCAL;
            if(exportedA != exportedB)
                return exportedA;

            const bool intA = isInternalAlias(nameA);
            const bool intB = isInternalAlias(nameB);
            if(intA != intB)
                return !intA;

            const int bindA = bindingPriority(a.binding);
            const int bindB = bindingPriority(b.binding);
            if(bindA != bindB)
                return bindA > bindB;

            const int kindA = kindPriority(a.kind);
            const int kindB = kindPriority(b.kind);
            if(kindA != kindB)
                return kindA > kindB;

            if(a.fromSymtab != b.fromSymtab)
                return a.fromSymtab;

            if(nameA.size() != nameB.size())
                return nameA.size() < nameB.size();

            return nameA < nameB;
        }

        bool readStringFromTable(const std::string & strtab, const uint32_t offset, std::string_view & out)
        {
            if(offset == 0 || offset >= strtab.size())
                return false;
            const char* start = strtab.data() + offset;
            const size_t avail = std::min(strtab.size() - offset, kMaxSymbolNameLen + 1);
            const auto* end = static_cast<const char*>(std::memchr(start, '\0', avail));
            if(!end || end == start)
                return false;
            out = std::string_view(start, static_cast<size_t>(end - start));
            return true;
        }

        std::string_view sectionName(const Elf64_Shdr & shdr, const std::string & shstrtab)
        {
            if(shdr.sh_name >= shstrtab.size())
                return {};
            const char* start = shstrtab.data() + shdr.sh_name;
            const auto* end = static_cast<const char*>(std::memchr(start, '\0', shstrtab.size() - shdr.sh_name));
            return end ? std::string_view(start, static_cast<size_t>(end - start)) : std::string_view{};
        }

        bool checkedAdd(const uint64_t a, const uint64_t b, uint64_t & out)
        {
            if(a > std::numeric_limits<uint64_t>::max() - b)
                return false;
            out = a + b;
            return true;
        }

        bool matchesDemangledStem(const std::string_view candidate, const std::string_view stem)
        {
            if(!candidate.starts_with(stem))
                return false;
            size_t pos = stem.size();
            while(candidate.substr(pos).starts_with("[abi:"))
            {
                const size_t close = candidate.find(']', pos);
                if(close == std::string_view::npos)
                    return false;
                pos = close + 1;
            }
            return pos < candidate.size() && candidate[pos] == '(';
        }

        // True when prefix (ending in ' ') looks like a demangled return type rather than a
        // libiberty thunk/clone/vtable prefix ("... to ", "... for ", "... in ") or operator.
        bool isValidReturnTypePrefix(const std::string_view prefix)
        {
            if(prefix.empty() || prefix.back() != ' ')
                return false;
            if(prefix.ends_with(" to ") || prefix.ends_with(" for ") || prefix.ends_with(" in ") ||
                    prefix.find("operator ") != std::string_view::npos ||
                    prefix.find("operator\"\"") != std::string_view::npos)
                return false;
            int parenDepth = 0;
            int angleDepth = 0;
            for(size_t i = 0; i < prefix.size(); ++i)
            {
                const char c = prefix[i];
                if(c == '(')
                    ++parenDepth;
                else if(c == ')')
                {
                    if(--parenDepth < 0)
                        return false;
                }
                else if(parenDepth == 0 && c == '<')
                {
                    if(angleDepth > 0 && i + 1 < prefix.size() && prefix[i + 1] == '<')
                        ++i;
                    else
                        ++angleDepth;
                }
                else if(parenDepth == 0 && c == '>')
                {
                    if(--angleDepth < 0)
                        return false;
                }
            }
            return parenDepth == 0 && angleDepth == 0;
        }

        // Extracts a pure identifier token guaranteed to appear verbatim in the Itanium mangled name,
        // or empty if prefiltering cannot safely be applied.
        std::string_view demangledPrefilterToken(const std::string_view query)
        {
            if(query.find("std::") != std::string_view::npos ||
                    query.find("(anonymous namespace)") != std::string_view::npos)
                return {};

            const size_t end = query.find_first_of("(<[");
            std::string_view stem = end == std::string_view::npos ? query : query.substr(0, end);
            if(stem.find(' ') != std::string_view::npos)
                return {};
            const size_t colons = stem.rfind("::");
            if(colons != std::string_view::npos)
                stem = stem.substr(colons + 2);
            if(stem.starts_with('~'))
                stem.remove_prefix(1);
            if(stem.empty() || stem.starts_with("operator") || stem == "decltype" || stem == "typeof")
                return {};
            const bool pureIdent = std::all_of(stem.begin(), stem.end(), [](const char c)
            {
                return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
            });
            return pureIdent ? stem : std::string_view{};
        }

        // Fast reject for module-like strings ("libstdc++", "ld-linux-x86-64") that contain
        // '+' or '-' in their unqualified stem outside operator names / templates / parens.
        bool hasImpossibleDemangledStem(const std::string_view query)
        {
            const size_t end = query.find_first_of("(<[");
            std::string_view stem = end == std::string_view::npos ? query : query.substr(0, end);
            if(stem.find(' ') != std::string_view::npos)
                return false;
            const size_t colons = stem.rfind("::");
            if(colons != std::string_view::npos)
                stem = stem.substr(colons + 2);
            if(stem.starts_with("operator"))
                return false;
            return stem.find_first_of("+-") != std::string_view::npos;
        }

        std::optional<uint64_t> vaddrToFileOffset(const uint64_t vaddr, const std::vector<ElfSegment> & segments)
        {
            for(const auto & seg : segments)
            {
                if(seg.filesz == 0)
                    continue;
                uint64_t segFileEnd = 0;
                if(!checkedAdd(seg.vaddr, seg.filesz, segFileEnd))
                    continue;
                if(vaddr >= seg.vaddr && vaddr < segFileEnd)
                {
                    uint64_t fileOff = 0;
                    if(checkedAdd(seg.offset, vaddr - seg.vaddr, fileOff))
                        return fileOff;
                }
            }
            return std::nullopt;
        }

        bool vaddrInLoadedSegments(const uint64_t runtimeAddr, const uint64_t bias, const std::vector<ElfSegment> & segments)
        {
            return std::any_of(segments.begin(), segments.end(), [runtimeAddr, bias](const ElfSegment & seg)
            {
                const uint64_t segStart = bias + seg.vaddr;
                const uint64_t segEnd = bias + seg.End();
                return segEnd > segStart && runtimeAddr >= segStart && runtimeAddr < segEnd;
            });
        }

        // Translates a PT_DYNAMIC d_ptr using a table-wide relocation decision (never mixing modes).
        std::optional<uint64_t> resolveDynamicPtr(const uint64_t dPtr,
                const uint64_t bias,
                const std::vector<ElfSegment> & segments,
                const bool inMemory,
                const bool addBias)
        {
            if(dPtr == 0)
                return std::nullopt;
            if(!inMemory)
                return vaddrToFileOffset(dPtr, segments);
            const uint64_t target = addBias ? (bias + dPtr) : dPtr;
            return vaddrInLoadedSegments(target, bias, segments) ? std::optional<uint64_t>(target) : std::nullopt;
        }

        struct RawSymtab
        {
            std::vector<Elf64_Sym> syms;
            std::string strtab;
            std::vector<uint32_t> shndxExt;
            std::vector<uint16_t> versym;
        };

        bool loadSectionSymtab(const ElfReader & read,
                               const std::vector<Elf64_Shdr> & shdrs,
                               const size_t symIndex,
                               RawSymtab & out)
        {
            const Elf64_Shdr & symShdr = shdrs[symIndex];
            if(symShdr.sh_entsize != sizeof(Elf64_Sym) || symShdr.sh_size < sizeof(Elf64_Sym) || symShdr.sh_size > kMaxSymtabBytes)
                return false;
            if(symShdr.sh_link >= shdrs.size())
                return false;
            const Elf64_Shdr & strShdr = shdrs[symShdr.sh_link];
            if(strShdr.sh_type != SHT_STRTAB || strShdr.sh_size == 0 || strShdr.sh_size > kMaxStrtabBytes)
                return false;

            const auto count = static_cast<size_t>(symShdr.sh_size / sizeof(Elf64_Sym));
            out.syms.resize(count);
            if(!read(symShdr.sh_offset, out.syms.data(), count * sizeof(Elf64_Sym)))
                return false;

            out.strtab.resize(static_cast<size_t>(strShdr.sh_size));
            if(!read(strShdr.sh_offset, out.strtab.data(), out.strtab.size()))
                return false;
            if(out.strtab.back() != '\0')
                out.strtab.push_back('\0');

            // Optional parallel extended section index table (SHT_SYMTAB_SHNDX) and symbol version table (SHT_GNU_versym).
            for(const auto & shdr : shdrs)
            {
                if(shdr.sh_link != symIndex)
                    continue;
                if(shdr.sh_type == SHT_SYMTAB_SHNDX && shdr.sh_size == count * sizeof(uint32_t))
                {
                    out.shndxExt.resize(count);
                    if(!read(shdr.sh_offset, out.shndxExt.data(), out.shndxExt.size() * sizeof(uint32_t)))
                        out.shndxExt.clear();
                }
                else if(shdr.sh_type == SHT_GNU_versym && shdr.sh_size == count * sizeof(uint16_t))
                {
                    out.versym.resize(count);
                    if(!read(shdr.sh_offset, out.versym.data(), out.versym.size() * sizeof(uint16_t)))
                        out.versym.clear();
                }
            }
            return true;
        }
    }

    struct ElfSymbolTable::Builder
    {
        ElfSymbolTable & table;

        bool add(const uint64_t vaddr,
                 const uint64_t size,
                 const std::string_view name,
                 const ElfSymbolKind kind,
                 const uint8_t binding,
                 const bool fromSymtab,
                 const bool hiddenVersion)
        {
            if(name.empty() || table.mNames.size() + name.size() + 1 > kMaxStrtabBytes)
                return false;

            ElfSymbol sym;
            sym.vaddr = vaddr;
            sym.size = size;
            sym.nameOffset = static_cast<uint32_t>(table.mNames.size());
            sym.nameLen = static_cast<uint32_t>(name.size());
            sym.kind = kind;
            sym.binding = binding;
            sym.fromSymtab = fromSymtab;
            sym.hiddenVersion = hiddenVersion;
            table.mNames.append(name.data(), name.size());
            table.mNames.push_back('\0');
            table.mSymbols.push_back(sym);
            return true;
        }

        size_t ingestRawSymtab(const RawSymtab & raw,
                               const std::vector<Elf64_Shdr>* shdrs,
                               const bool fromSymtab)
        {
            size_t added = 0;
            for(size_t i = 1; i < raw.syms.size(); ++i)
            {
                const Elf64_Sym & sym = raw.syms[i];
                const unsigned char type = ELF64_ST_TYPE(sym.st_info);
                if(type == STT_FILE || type == STT_SECTION || type == STT_TLS)
                    continue;

                uint32_t shndx = sym.st_shndx;
                if(shndx == SHN_UNDEF)
                    continue;
                if(shdrs)
                {
                    if(shndx == SHN_XINDEX)
                    {
                        if(i >= raw.shndxExt.size())
                            continue;
                        shndx = raw.shndxExt[i];
                    }
                    else if(shndx >= SHN_LORESERVE)
                        continue;

                    if(shndx == SHN_UNDEF || shndx >= shdrs->size())
                        continue;
                    const Elf64_Shdr & sec = (*shdrs)[shndx];
                    if(!(sec.sh_flags & SHF_ALLOC) || (sec.sh_flags & SHF_TLS))
                        continue;
                }
                else if(shndx >= SHN_LORESERVE)
                    continue;

                std::string_view name;
                if(!readStringFromTable(raw.strtab, sym.st_name, name))
                    continue;

                bool hidden = false;
                if(!fromSymtab && i < raw.versym.size())
                {
                    const uint16_t ver = raw.versym[i];
                    const uint16_t verIdx = ver & kVersymIndexMask;
                    hidden = (verIdx >= 2 && (ver & kVersymHidden) != 0);
                }

                if(add(sym.st_value, sym.st_size, name, symbolKindFromType(type),
                        ELF64_ST_BIND(sym.st_info), fromSymtab, hidden))
                    ++added;
            }
            return added;
        }

        // Expects table.finalize() to have run over defined symbols so R_X86_64_IRELATIVE can resolve resolvers.
        void ingestRelas(const std::vector<Elf64_Rela> & relas,
                         const RawSymtab* linkedSymtab,
                         std::unordered_map<uint64_t, std::string>* gotMap)
        {
            for(const auto & rela : relas)
            {
                const auto rType = static_cast<uint32_t>(ELF64_R_TYPE(rela.r_info));
                std::string ownedName;
                std::string_view symName;
                if(rType == R_X86_64_JUMP_SLOT || rType == R_X86_64_GLOB_DAT)
                {
                    if(!linkedSymtab)
                        continue;
                    const auto symIdx = static_cast<size_t>(ELF64_R_SYM(rela.r_info));
                    if(symIdx == 0 || symIdx >= linkedSymtab->syms.size())
                        continue;
                    if(!readStringFromTable(linkedSymtab->strtab, linkedSymtab->syms[symIdx].st_name, symName))
                        continue;
                }
                else if(rType == R_X86_64_IRELATIVE)
                {
                    const auto match = table.FindByAddress(static_cast<uint64_t>(rela.r_addend), true, {}, {});
                    if(!match || IsSyntheticSymbolKind(match->symbol->kind))
                        continue;
                    ownedName = std::string(table.NameOf(*match->symbol));
                    symName = ownedName;
                }
                else
                    continue;

                if(gotMap)
                    gotMap->try_emplace(rela.r_offset, std::string(symName));
                add(rela.r_offset, sizeof(uint64_t), symName, ElfSymbolKind::Import, STB_GLOBAL, false, false);
            }
        }
    };

    std::string DemangleSymbol(const std::string_view rawName)
    {
        if(rawName.size() < 2 || rawName.size() > kMaxDemangleInputLen || !rawName.starts_with("_Z"))
            return std::string(rawName);

        auto tryDemangle = [](const std::string_view core) -> std::optional<std::string>
        {
            const std::string nulTerminated(core);
            int status = -1;
            const std::unique_ptr<char, decltype(&std::free)> demangled(
                abi::__cxa_demangle(nulTerminated.c_str(), nullptr, nullptr, &status),
                &std::free);
            if(status != 0 || !demangled)
                return std::nullopt;
            return std::string(demangled.get());
        };

        // Try splitting at each '.' (compiler/linker clone suffixes like .cold, .part.0, .isra.0)
        // before trying the full name so clone suffixes stay preserved while GCC unnamed-type
        // manglings containing '.' (e.g. _ZN12_GLOBAL__N_18._anon_01fEv) still demangle cleanly.
        for(size_t dot = rawName.find('.'); dot != std::string_view::npos; dot = rawName.find('.', dot + 1))
        {
            if(auto demangled = tryDemangle(rawName.substr(0, dot)))
            {
                demangled->append(rawName.data() + dot, rawName.size() - dot);
                return *demangled;
            }
        }
        if(auto demangled = tryDemangle(rawName))
            return *demangled;
        return std::string(rawName);
    }

    std::string FormatSymbolName(const std::string_view rawName, const ElfSymbolKind kind, const bool undecorate)
    {
        std::string base = undecorate ? DemangleSymbol(rawName) : std::string(rawName);
        if(kind == ElfSymbolKind::PltStub)
            return "JMP.&" + base;
        if(kind == ElfSymbolKind::Import)
            return "&" + base;
        return base;
    }

    void ElfSymbolTable::finalize()
    {
        if(mSymbols.empty())
            return;

        // Deduplicate identical (vaddr, name) entries in-place while preserving authoritative .dynsym version flags.
        std::sort(mSymbols.begin(), mSymbols.end(), [this](const ElfSymbol & a, const ElfSymbol & b)
        {
            if(a.vaddr != b.vaddr)
                return a.vaddr < b.vaddr;
            return NameOf(a) < NameOf(b);
        });

        size_t write = 0;
        for(size_t i = 0; i < mSymbols.size();)
        {
            const uint64_t vaddr = mSymbols[i].vaddr;
            const std::string_view name = NameOf(mSymbols[i]);
            size_t j = i + 1;
            while(j < mSymbols.size() && mSymbols[j].vaddr == vaddr && NameOf(mSymbols[j]) == name)
                ++j;

            if(j == i + 1)
            {
                mSymbols[write++] = mSymbols[i];
                i = j;
                continue;
            }

            bool hasDynVer = false;
            bool dynHidden = true;
            bool preservedHidden = false;
            uint64_t fallbackSize = 0;
            for(size_t k = i; k < j; ++k)
            {
                const ElfSymbol & s = mSymbols[k];
                if(!s.fromSymtab && !IsSyntheticSymbolKind(s.kind))
                {
                    hasDynVer = true;
                    dynHidden = dynHidden && s.hiddenVersion;
                }
                else if(s.hiddenVersion)
                    preservedHidden = true;
                if(fallbackSize == 0 && s.size != 0)
                    fallbackSize = s.size;
            }
            const bool mergedHidden = hasDynVer ? dynHidden : preservedHidden;

            ElfSymbol best = mSymbols[i];
            best.hiddenVersion = mergedHidden;
            for(size_t k = i + 1; k < j; ++k)
            {
                ElfSymbol cand = mSymbols[k];
                cand.hiddenVersion = mergedHidden;
                if(betterCanonical(cand, name, best, name))
                    best = cand;
            }
            if(best.size == 0)
                best.size = fallbackSize;
            mSymbols[write++] = best;
            i = j;
        }
        mSymbols.resize(write);

        std::sort(mSymbols.begin(), mSymbols.end(), [this](const ElfSymbol & a, const ElfSymbol & b)
        {
            if(a.vaddr != b.vaddr)
                return a.vaddr < b.vaddr;
            return betterCanonical(a, NameOf(a), b, NameOf(b));
        });

        mCanonical.clear();
        mCanonical.reserve(mSymbols.size());
        for(uint32_t i = 0; i < mSymbols.size(); ++i)
        {
            if(mCanonical.empty() || mSymbols[i].vaddr != mSymbols[mCanonical.back()].vaddr)
                mCanonical.push_back(i);
            else if(!IsSyntheticSymbolKind(mSymbols[i].kind))
            {
                // Propagate known size from non-canonical aliases when the canonical alias is unsized.
                ElfSymbol & canonical = mSymbols[mCanonical.back()];
                if(!IsSyntheticSymbolKind(canonical.kind) && canonical.size == 0 && mSymbols[i].size > 0)
                    canonical.size = mSymbols[i].size;
            }
        }
    }

    ElfSymbolTable ElfSymbolTable::ParseFromSections(const ElfReader & read,
            const std::vector<Elf64_Shdr> & shdrs,
            const std::string & shstrtab)
    {
        ElfSymbolTable table;
        Builder builder{table};
        bool hasAllocRela = false;
        std::unordered_set<size_t> relaLinkedSymtabs;
        for(const auto & shdr : shdrs)
        {
            if(shdr.sh_type == SHT_RELA && (shdr.sh_flags & SHF_ALLOC) &&
                    shdr.sh_entsize == sizeof(Elf64_Rela) &&
                    shdr.sh_size >= sizeof(Elf64_Rela) && shdr.sh_size <= kMaxRelaBytes)
            {
                hasAllocRela = true;
                if(shdr.sh_link < shdrs.size())
                    relaLinkedSymtabs.insert(shdr.sh_link);
            }
        }

        std::unordered_map<size_t, RawSymtab> loadedSymtabs;

        auto ingestSymtab = [&](const size_t symIndex, const bool fromSymtab) -> bool
        {
            RawSymtab raw;
            if(!loadSectionSymtab(read, shdrs, symIndex, raw))
                return false;

            const size_t added = builder.ingestRawSymtab(raw, &shdrs, fromSymtab);

            // Only retain symtabs needed by allocated SHT_RELA sections (avoids keeping huge .symtab in RAM).
            if(relaLinkedSymtabs.contains(symIndex))
                loadedSymtabs.emplace(symIndex, std::move(raw));
            return added > 0;
        };

        // Parse .symtab and .dynsym independently so an oversized/corrupt .symtab falls back cleanly to .dynsym.
        bool parsedSymtab = false;
        bool parsedDynsym = false;
        for(size_t i = 0; i < shdrs.size(); ++i)
        {
            if(shdrs[i].sh_type == SHT_SYMTAB && !parsedSymtab)
            {
                if(ingestSymtab(i, true))
                    table.mHasSymtab = true;
                parsedSymtab = true;
            }
            else if(shdrs[i].sh_type == SHT_DYNSYM && !parsedDynsym)
            {
                ingestSymtab(i, false);
                parsedDynsym = true;
            }
        }

        if(hasAllocRela)
            table.finalize();

        // Collect GOT slots from allocated SHT_RELA sections (.rela.plt, .rela.dyn, .rela.iplt).
        std::unordered_map<uint64_t, std::string> gotMap;
        for(const auto & shdr : shdrs)
        {
            if(shdr.sh_type != SHT_RELA || !(shdr.sh_flags & SHF_ALLOC) ||
                    shdr.sh_entsize != sizeof(Elf64_Rela) ||
                    shdr.sh_size < sizeof(Elf64_Rela) || shdr.sh_size > kMaxRelaBytes)
                continue;

            const auto relaCount = static_cast<size_t>(shdr.sh_size / sizeof(Elf64_Rela));
            std::vector<Elf64_Rela> relas(relaCount);
            if(!read(shdr.sh_offset, relas.data(), relaCount * sizeof(Elf64_Rela)))
                continue;

            const RawSymtab* linkedSymtab = nullptr;
            if(const auto it = loadedSymtabs.find(shdr.sh_link); it != loadedSymtabs.end())
                linkedSymtab = &it->second;
            builder.ingestRelas(relas, linkedSymtab, &gotMap);
        }

        // Synthesize PLT stubs by decoding RIP-relative indirect jumps in allocated .plt / .plt.sec / .plt.got / .iplt.
        if(!gotMap.empty())
        {
            ZydisDecoder decoder;
            ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);

            for(const auto & shdr : shdrs)
            {
                if(shdr.sh_type == SHT_NOBITS || !(shdr.sh_flags & SHF_ALLOC) || !(shdr.sh_flags & SHF_EXECINSTR) ||
                        shdr.sh_size == 0 || shdr.sh_size > kMaxPltBytes ||
                        shdr.sh_addr > std::numeric_limits<uint64_t>::max() - shdr.sh_size)
                    continue;
                const std::string_view name = sectionName(shdr, shstrtab);
                if(name != ".plt" && name != ".plt.sec" && name != ".plt.got" && name != ".iplt")
                    continue;

                std::vector<uint8_t> code(static_cast<size_t>(shdr.sh_size));
                if(!read(shdr.sh_offset, code.data(), code.size()))
                    continue;

                size_t offset = 0;
                bool prevWasEndbr64 = false;
                uint64_t prevAddr = 0;
                uint64_t prevEnd = 0;

                while(offset < code.size())
                {
                    ZydisDecodedInstruction instr{};
                    ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
                    const ZyanStatus status = ZydisDecoderDecodeFull(
                                                  &decoder, code.data() + offset, code.size() - offset,
                                                  &instr, operands);
                    const uint64_t pc = shdr.sh_addr + offset;
                    if(!ZYAN_SUCCESS(status) || instr.length == 0)
                    {
                        prevWasEndbr64 = false;
                        ++offset;
                        continue;
                    }

                    if(instr.mnemonic == ZYDIS_MNEMONIC_JMP &&
                            instr.operand_count_visible >= 1 &&
                            operands[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                            operands[0].mem.base == ZYDIS_REGISTER_RIP &&
                            operands[0].mem.index == ZYDIS_REGISTER_NONE &&
                            operands[0].mem.disp.has_displacement)
                    {
                        const uint64_t target = pc + instr.length + static_cast<uint64_t>(operands[0].mem.disp.value);
                        const auto gotIt = gotMap.find(target);
                        if(gotIt != gotMap.end())
                        {
                            const bool hasEndbr = prevWasEndbr64 && prevEnd == pc;
                            const uint64_t stubAddr = hasEndbr ? prevAddr : pc;
                            uint64_t stubEnd = pc + instr.length;

                            // Classic non-CET .plt entry is: jmp [rip+got]; push reloc_idx; jmp PLT0.
                            // Include the lazy-binding trampoline so stepping into it still resolves to JMP.&sym+offset.
                            if(name == ".plt" && !hasEndbr && offset + instr.length < code.size())
                            {
                                ZydisDecodedInstruction pushInstr{};
                                ZydisDecodedOperand pushOps[ZYDIS_MAX_OPERAND_COUNT];
                                const size_t afterJmp = offset + instr.length;
                                if(ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, code.data() + afterJmp, code.size() - afterJmp,
                                                                       &pushInstr, pushOps)) &&
                                        pushInstr.mnemonic == ZYDIS_MNEMONIC_PUSH &&
                                        afterJmp + pushInstr.length < code.size())
                                {
                                    ZydisDecodedInstruction tailJmp{};
                                    ZydisDecodedOperand tailOps[ZYDIS_MAX_OPERAND_COUNT];
                                    const size_t afterPush = afterJmp + pushInstr.length;
                                    if(ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, code.data() + afterPush, code.size() - afterPush,
                                                                           &tailJmp, tailOps)) &&
                                            tailJmp.mnemonic == ZYDIS_MNEMONIC_JMP &&
                                            tailJmp.operand_count_visible >= 1 &&
                                            tailOps[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                                        stubEnd = shdr.sh_addr + afterPush + tailJmp.length;
                                }
                            }

                            builder.add(stubAddr, stubEnd - stubAddr, gotIt->second, ElfSymbolKind::PltStub, STB_GLOBAL, false, false);
                        }
                    }

                    prevWasEndbr64 = (instr.mnemonic == ZYDIS_MNEMONIC_ENDBR64);
                    prevAddr = pc;
                    prevEnd = pc + instr.length;
                    offset += instr.length;
                }
            }
        }

        table.finalize();
        return table;
    }

    bool ElfSymbolTable::MergeSymtabFromSections(const ElfReader & read,
            const std::vector<Elf64_Shdr> & shdrs)
    {
        RawSymtab raw;
        bool loaded = false;
        for(size_t i = 0; i < shdrs.size(); ++i)
        {
            if(shdrs[i].sh_type == SHT_SYMTAB)
            {
                loaded = loadSectionSymtab(read, shdrs, i, raw);
                break;
            }
        }
        if(!loaded)
            return false;

        Builder builder{*this};
        if(builder.ingestRawSymtab(raw, &shdrs, true) == 0)
            return false;

        mHasSymtab = true;
        finalize();
        return true;
    }

    ElfSymbolTable ElfSymbolTable::ParseFromDynamic(const ElfReader & read,
            const uint64_t dynamicVaddr,
            const uint64_t dynamicSize,
            const uint64_t bias,
            const std::vector<ElfSegment> & segments,
            const bool inMemory)
    {
        if(dynamicSize < sizeof(Elf64_Dyn) || dynamicSize > kMaxDynamicBytes)
            return {};

        std::optional<uint64_t> dynLoc;
        if(inMemory)
        {
            if(dynamicVaddr > std::numeric_limits<uint64_t>::max() - dynamicSize)
                return {};
            const uint64_t dynEnd = dynamicVaddr + dynamicSize;
            const bool mapped = std::any_of(segments.begin(), segments.end(), [&](const ElfSegment & seg)
            {
                return dynamicVaddr >= seg.vaddr && dynEnd <= seg.End();
            });
            if(!mapped)
                return {};
            dynLoc = bias + dynamicVaddr;
        }
        else
            dynLoc = vaddrToFileOffset(dynamicVaddr, segments);
        if(!dynLoc)
            return {};

        const auto dynCount = static_cast<size_t>(dynamicSize / sizeof(Elf64_Dyn));
        std::vector<Elf64_Dyn> entries(dynCount);
        if(!read(*dynLoc, entries.data(), dynCount * sizeof(Elf64_Dyn)))
            return {};

        uint64_t dtSymtab = 0;
        uint64_t dtStrtab = 0;
        uint64_t dtStrsz = 0;
        uint64_t dtSyment = sizeof(Elf64_Sym);
        uint64_t dtHash = 0;
        uint64_t dtGnuHash = 0;
        uint64_t dtVersym = 0;
        uint64_t dtJmprel = 0;
        uint64_t dtPltrelsz = 0;
        uint64_t dtPltrel = 0;
        uint64_t dtRela = 0;
        uint64_t dtRelasz = 0;
        uint64_t dtRelaent = sizeof(Elf64_Rela);

        for(const auto & dyn : entries)
        {
            if(dyn.d_tag == DT_NULL)
                break;
            switch(dyn.d_tag)
            {
            case DT_SYMTAB:
                dtSymtab = dyn.d_un.d_ptr;
                break;
            case DT_STRTAB:
                dtStrtab = dyn.d_un.d_ptr;
                break;
            case DT_STRSZ:
                dtStrsz = dyn.d_un.d_val;
                break;
            case DT_SYMENT:
                dtSyment = dyn.d_un.d_val;
                break;
            case DT_HASH:
                dtHash = dyn.d_un.d_ptr;
                break;
            case DT_GNU_HASH:
                dtGnuHash = dyn.d_un.d_ptr;
                break;
            case DT_VERSYM:
                dtVersym = dyn.d_un.d_ptr;
                break;
            case DT_JMPREL:
                dtJmprel = dyn.d_un.d_ptr;
                break;
            case DT_PLTRELSZ:
                dtPltrelsz = dyn.d_un.d_val;
                break;
            case DT_PLTREL:
                dtPltrel = dyn.d_un.d_val;
                break;
            case DT_RELA:
                dtRela = dyn.d_un.d_ptr;
                break;
            case DT_RELASZ:
                dtRelasz = dyn.d_un.d_val;
                break;
            case DT_RELAENT:
                dtRelaent = dyn.d_un.d_val;
                break;
            default:
                break;
            }
        }

        if(dtSymtab == 0 || dtStrtab == 0 || dtStrsz == 0 || dtStrsz > kMaxStrtabBytes || dtSyment != sizeof(Elf64_Sym))
            return {};

        // Decide once per PT_DYNAMIC table from the required tables (DT_SYMTAB, DT_STRTAB)
        // whether d_ptr values are already relocated (+bias) or link-time vaddrs.
        bool addBias = false;
        if(inMemory && bias != 0)
        {
            const bool rawValid = vaddrInLoadedSegments(dtSymtab, bias, segments) &&
                                  vaddrInLoadedSegments(dtStrtab, bias, segments);
            const bool biasedValid = vaddrInLoadedSegments(bias + dtSymtab, bias, segments) &&
                                     vaddrInLoadedSegments(bias + dtStrtab, bias, segments);
            if(biasedValid && !rawValid)
                addBias = true;
            else if(!rawValid && !biasedValid)
                return {};
        }

        const auto symLoc = resolveDynamicPtr(dtSymtab, bias, segments, inMemory, addBias);
        const auto strLoc = resolveDynamicPtr(dtStrtab, bias, segments, inMemory, addBias);
        if(!symLoc || !strLoc)
            return {};

        const uint64_t maxSyms = kMaxSymtabBytes / sizeof(Elf64_Sym);

        // Pre-read DT_JMPREL / DT_RELA so we can discover undefined import indices when DT_GNU_HASH has empty buckets.
        std::vector<Elf64_Rela> dynamicRelas;
        uint64_t maxRelaSymIdx = 0;
        auto readDynamicRelas = [&](const uint64_t relaPtr, const uint64_t relaSize)
        {
            if(relaPtr == 0 || relaSize < sizeof(Elf64_Rela) || relaSize > kMaxRelaBytes)
                return;
            const auto relaLoc = resolveDynamicPtr(relaPtr, bias, segments, inMemory, addBias);
            if(!relaLoc)
                return;
            const auto count = static_cast<size_t>(relaSize / sizeof(Elf64_Rela));
            const size_t base = dynamicRelas.size();
            dynamicRelas.resize(base + count);
            if(!read(*relaLoc, dynamicRelas.data() + base, count * sizeof(Elf64_Rela)))
            {
                dynamicRelas.resize(base);
                return;
            }
            for(size_t i = base; i < dynamicRelas.size(); ++i)
            {
                const auto rType = static_cast<uint32_t>(ELF64_R_TYPE(dynamicRelas[i].r_info));
                if(rType == R_X86_64_JUMP_SLOT || rType == R_X86_64_GLOB_DAT)
                {
                    const auto rSym = static_cast<uint64_t>(ELF64_R_SYM(dynamicRelas[i].r_info));
                    if(rSym > 0 && rSym < maxSyms)
                        maxRelaSymIdx = std::max(maxRelaSymIdx, rSym);
                }
            }
        };
        if(dtPltrel == DT_RELA)
            readDynamicRelas(dtJmprel, dtPltrelsz);
        if(dtRelaent == sizeof(Elf64_Rela))
            readDynamicRelas(dtRela, dtRelasz);

        // Determine symbol count from DT_HASH, DT_GNU_HASH, and dynamic relocation references.
        uint64_t symCount = 0;
        bool authoritativeCount = false;
        if(dtHash != 0)
        {
            if(const auto hashLoc = resolveDynamicPtr(dtHash, bias, segments, inMemory, addBias))
            {
                uint32_t header[2] = {};
                if(read(*hashLoc, header, sizeof(header)) && header[1] > 0 && header[1] <= maxSyms)
                {
                    symCount = header[1]; // nchain
                    authoritativeCount = true;
                }
            }
        }
        if(!authoritativeCount && dtGnuHash != 0)
        {
            if(const auto gnuLoc = resolveDynamicPtr(dtGnuHash, bias, segments, inMemory, addBias))
            {
                uint32_t header[4] = {};
                if(read(*gnuLoc, header, sizeof(header)))
                {
                    const uint32_t nbuckets = header[0];
                    const uint32_t symoffset = header[1];
                    const uint32_t bloomSize = header[2];
                    uint64_t bucketsLoc = 0;
                    uint64_t chainsLoc = 0;
                    const uint64_t bloomBytes = static_cast<uint64_t>(bloomSize) * sizeof(uint64_t);
                    const uint64_t bucketBytes = static_cast<uint64_t>(nbuckets) * sizeof(uint32_t);
                    if(nbuckets > 0 && nbuckets <= kMaxGnuHashBuckets && bloomSize <= kMaxGnuHashBuckets &&
                            symoffset <= maxSyms &&
                            checkedAdd(*gnuLoc, sizeof(header) + bloomBytes, bucketsLoc) &&
                            checkedAdd(bucketsLoc, bucketBytes, chainsLoc))
                    {
                        std::vector<uint32_t> buckets(nbuckets);
                        if(read(bucketsLoc, buckets.data(), buckets.size() * sizeof(uint32_t)))
                        {
                            uint32_t maxBucket = 0;
                            for(const uint32_t b : buckets)
                                maxBucket = std::max(maxBucket, b);

                            if(maxBucket == 0 || maxBucket < symoffset)
                                symCount = symoffset;
                            else if(maxBucket < maxSyms)
                            {
                                uint64_t idx = maxBucket;
                                uint32_t steps = 0;
                                bool terminated = false;
                                while(steps < kMaxGnuHashChainSteps && idx < maxSyms)
                                {
                                    uint64_t entryLoc = 0;
                                    uint32_t word = 0;
                                    if(!checkedAdd(chainsLoc, (idx - symoffset) * sizeof(uint32_t), entryLoc) ||
                                            !read(entryLoc, &word, sizeof(word)))
                                        break;
                                    ++idx;
                                    ++steps;
                                    if((word & 1u) != 0)
                                    {
                                        terminated = true;
                                        break;
                                    }
                                }
                                if(terminated && idx <= maxSyms)
                                {
                                    symCount = idx;
                                    authoritativeCount = true;
                                }
                            }
                        }
                    }
                }
            }
        }
        if(!authoritativeCount && maxRelaSymIdx > 0)
            symCount = std::max(symCount, maxRelaSymIdx + 1);

        if(symCount == 0 || symCount > maxSyms)
            return {};

        RawSymtab raw;
        raw.strtab.resize(static_cast<size_t>(dtStrsz), '\0');
        if(!read(*strLoc, raw.strtab.data(), raw.strtab.size()))
            return {};
        if(raw.strtab.back() != '\0')
            raw.strtab.push_back('\0');

        raw.syms.resize(static_cast<size_t>(symCount));
        if(!read(*symLoc, raw.syms.data(), raw.syms.size() * sizeof(Elf64_Sym)))
            return {};

        if(dtVersym != 0)
        {
            if(const auto verLoc = resolveDynamicPtr(dtVersym, bias, segments, inMemory, addBias))
            {
                raw.versym.resize(raw.syms.size());
                if(!read(*verLoc, raw.versym.data(), raw.versym.size() * sizeof(uint16_t)))
                    raw.versym.clear();
            }
        }

        ElfSymbolTable table;
        Builder builder{table};
        builder.ingestRawSymtab(raw, nullptr, false);
        if(!dynamicRelas.empty())
        {
            table.finalize();
            builder.ingestRelas(dynamicRelas, &raw, nullptr);
        }
        table.finalize();
        return table;
    }

    std::optional<ElfSymbolMatch> ElfSymbolTable::FindByAddress(const uint64_t vaddr,
            const bool exactOnly,
            const std::vector<ElfSection> & sections,
            const std::vector<ElfSegment> & segments) const
    {
        if(mCanonical.empty())
            return std::nullopt;

        const auto it = std::upper_bound(mCanonical.begin(), mCanonical.end(), vaddr,
                                         [this](const uint64_t addr, const uint32_t idx)
        {
            return addr < mSymbols[idx].vaddr;
        });
        if(it == mCanonical.begin())
            return std::nullopt;

        const size_t startPos = static_cast<size_t>((it - mCanonical.begin()) - 1);
        const ElfSymbol & direct = mSymbols[mCanonical[startPos]];
        if(direct.vaddr == vaddr)
            return ElfSymbolMatch{&direct, 0};

        if(exactOnly)
            return std::nullopt;

        // First look for a sized enclosing parent symbol (handles nested inner labels, including unsized ones).
        for(size_t step = 0; step < kMaxEnclosingWalk && step <= startPos; ++step)
        {
            const ElfSymbol & cand = mSymbols[mCanonical[startPos - step]];
            if(cand.size > 0)
            {
                const uint64_t offset = vaddr - cand.vaddr;
                if(offset < cand.size)
                    return ElfSymbolMatch{&cand, offset};
            }
        }

        // Fall back to an unsized immediate predecessor only within the same executable section/segment.
        const uint64_t directOffset = vaddr - direct.vaddr;
        if(direct.size == 0 && !IsSyntheticSymbolKind(direct.kind) && directOffset < kMaxUnsizedOffset)
        {
            if(!sections.empty())
            {
                for(const auto & sec : sections)
                {
                    if((sec.flags & SHF_EXECINSTR) &&
                            direct.vaddr >= sec.addr && direct.vaddr < sec.addr + sec.size &&
                            vaddr >= sec.addr && vaddr < sec.addr + sec.size)
                        return ElfSymbolMatch{&direct, directOffset};
                }
            }
            else
            {
                for(const auto & seg : segments)
                {
                    const uint64_t segEnd = seg.End();
                    if((seg.flags & PF_X) &&
                            direct.vaddr >= seg.vaddr && direct.vaddr < segEnd &&
                            vaddr >= seg.vaddr && vaddr < segEnd)
                        return ElfSymbolMatch{&direct, directOffset};
                }
            }
        }
        return std::nullopt;
    }

    const ElfSymbol* ElfSymbolTable::FindByName(const std::string_view name,
            const std::optional<ElfSymbolKind> requiredKind) const
    {
        if(name.empty() || mSymbols.empty())
            return nullptr;

        auto pickBetter = [this](const ElfSymbol* current, const ElfSymbol & candidate) -> const ElfSymbol*
        {
            if(!current)
                return &candidate;
            return betterCanonical(candidate, NameOf(candidate), *current, NameOf(*current)) ? &candidate : current;
        };

        // Pass 1: exact raw name match (fast, zero allocations).
        const ElfSymbol* best = nullptr;
        for(const auto & sym : mSymbols)
        {
            if(requiredKind && sym.kind != *requiredKind)
                continue;
            if(NameOf(sym) == name)
                best = pickBetter(best, sym);
        }
        if(best)
            return best;

        // Pass 2: demangled C++ name match (full signature > return-type-stripped > parameterless stem).
        if(hasImpossibleDemangledStem(name))
            return nullptr;
        const std::string_view token = demangledPrefilterToken(name);
        const ElfSymbol* noRetMatch = nullptr;
        const ElfSymbol* stemMatch = nullptr;

        for(const auto & sym : mSymbols)
        {
            if(requiredKind && sym.kind != *requiredKind)
                continue;
            const std::string_view raw = NameOf(sym);
            if(!raw.starts_with("_Z"))
                continue;
            if(!token.empty() && raw.find(token) == std::string_view::npos)
                continue;
            const std::string demangled = DemangleSymbol(raw);
            if(demangled == name)
            {
                best = pickBetter(best, sym);
                continue;
            }
            if(matchesDemangledStem(demangled, name))
            {
                stemMatch = pickBetter(stemMatch, sym);
                continue;
            }
            const std::string_view view(demangled);
            for(size_t pos = view.find(name, 1); pos != std::string_view::npos; pos = view.find(name, pos + 1))
            {
                if(!isValidReturnTypePrefix(view.substr(0, pos)))
                    continue;
                const std::string_view tail = view.substr(pos);
                if(tail == name && tail.find('(') != std::string_view::npos)
                    noRetMatch = pickBetter(noRetMatch, sym);
                else if(matchesDemangledStem(tail, name))
                    stemMatch = pickBetter(stemMatch, sym);
                break;
            }
        }
        if(best)
            return best;
        return noRetMatch ? noRetMatch : stemMatch;
    }
}
