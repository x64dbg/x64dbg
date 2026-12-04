#include <ElfBug/elf/ElfSymbols.h>
#include <ElfBug/elf/ElfImage.h>
#include <cxxabi.h>
#include <zydis_wrapper.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>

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

        // Known GCC/LLVM function-clone suffixes that appear after an Itanium mangled name.
        size_t findCloneSuffix(const std::string_view name)
        {
            const size_t dot = name.find('.');
            if(dot == std::string_view::npos || dot == 0)
                return std::string_view::npos;
            const std::string_view tail = name.substr(dot);
            static constexpr std::string_view kPrefixes[] =
            {
                ".cold",
                ".part.",
                ".constprop.",
                ".isra.",
                ".lto_priv.",
                ".localalias",
                ".clone.",
            };
            for(const std::string_view prefix : kPrefixes)
            {
                if(tail.starts_with(prefix))
                    return dot;
            }
            return std::string_view::npos;
        }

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

        bool isSynthetic(const ElfSymbolKind kind)
        {
            return kind == ElfSymbolKind::PltStub || kind == ElfSymbolKind::Import;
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
            const bool synA = isSynthetic(a.kind);
            const bool synB = isSynthetic(b.kind);
            if(synA != synB)
                return !synA;

            if(a.hiddenVersion != b.hiddenVersion)
                return !a.hiddenVersion;

            const int bindA = bindingPriority(a.binding);
            const int bindB = bindingPriority(b.binding);
            if(bindA != bindB)
                return bindA > bindB;

            const int kindA = kindPriority(a.kind);
            const int kindB = kindPriority(b.kind);
            if(kindA != kindB)
                return kindA > kindB;

            const bool intA = isInternalAlias(nameA);
            const bool intB = isInternalAlias(nameB);
            if(intA != intB)
                return !intA;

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

        // Strips a leading return type from a demangled template function signature, e.g.
        // "long ns::Fn<int>(int)" -> "ns::Fn<int>(int)", while preserving "operator new(...)".
        std::string_view stripReturnType(const std::string_view demangled)
        {
            int angleDepth = 0;
            size_t parenPos = std::string_view::npos;
            size_t lastTopSpace = std::string_view::npos;
            for(size_t i = 0; i < demangled.size(); ++i)
            {
                const char c = demangled[i];
                if(c == '<')
                    ++angleDepth;
                else if(c == '>' && angleDepth > 0)
                    --angleDepth;
                else if(angleDepth == 0)
                {
                    if(c == '(')
                    {
                        parenPos = i;
                        break;
                    }
                    if(c == ' ')
                        lastTopSpace = i;
                }
            }
            if(parenPos == std::string_view::npos || lastTopSpace == std::string_view::npos)
                return demangled;
            const std::string_view beforeSpace = demangled.substr(0, lastTopSpace);
            if(beforeSpace.ends_with("operator"))
                return demangled;
            return demangled.substr(lastTopSpace + 1);
        }

        // Extracts a substring token that must appear in the Itanium mangled name for 'query',
        // or empty if prefiltering cannot be applied (e.g. operators or std:: standard substitutions).
        std::string_view demangledPrefilterToken(const std::string_view query)
        {
            if(query.find("std::") != std::string_view::npos)
                return {};
            const size_t paren = query.find('(');
            const size_t angle = query.find('<');
            const size_t end = std::min(paren, angle);
            std::string_view stem = end == std::string_view::npos ? query : query.substr(0, end);
            const size_t colons = stem.rfind("::");
            if(colons != std::string_view::npos)
                stem = stem.substr(colons + 2);
            if(stem.starts_with('~'))
                stem.remove_prefix(1);
            if(stem.empty() || stem.starts_with("operator"))
                return {};
            return stem;
        }

        std::optional<uint64_t> vaddrToFileOffset(const uint64_t vaddr, const std::vector<ElfSegment> & segments)
        {
            for(const auto & seg : segments)
            {
                if(seg.filesz == 0)
                    continue;
                if(vaddr >= seg.vaddr && vaddr < seg.vaddr + seg.filesz)
                    return seg.offset + (vaddr - seg.vaddr);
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

        // Translates a PT_DYNAMIC d_ptr value to a reader address:
        // - In tracee memory: glibc x86_64 relocates d_ptr in-place (+bias), whereas [vdso], musl,
        //   non-PIE, and pre-relocation stops leave it as a link-time vaddr.
        // - On disk: translates link-time vaddr via PT_LOAD segments to a file offset.
        std::optional<uint64_t> resolveDynamicPtr(const uint64_t dPtr,
                const uint64_t bias,
                const std::vector<ElfSegment> & segments,
                const bool inMemory)
        {
            if(dPtr == 0)
                return std::nullopt;
            if(!inMemory)
                return vaddrToFileOffset(dPtr, segments);
            if(vaddrInLoadedSegments(dPtr, bias, segments))
                return dPtr;
            if(bias != 0 && vaddrInLoadedSegments(bias + dPtr, bias, segments))
                return bias + dPtr;
            return std::nullopt;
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
            if(symShdr.sh_entsize != sizeof(Elf64_Sym) || symShdr.sh_size == 0 || symShdr.sh_size > kMaxSymtabBytes)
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
        ElfSymbolTable table;
        std::unordered_map<uint64_t, std::vector<uint32_t>> byVaddr;

        uint32_t internName(const std::string_view name)
        {
            const auto offset = static_cast<uint32_t>(table.mNames.size());
            table.mNames.append(name.data(), name.size());
            table.mNames.push_back('\0');
            return offset;
        }

        void add(const uint64_t vaddr,
                 const uint64_t size,
                 const std::string_view name,
                 const ElfSymbolKind kind,
                 const uint8_t binding,
                 const bool fromSymtab,
                 const bool hiddenVersion)
        {
            if(name.empty() || table.mNames.size() + name.size() + 1 > kMaxStrtabBytes)
                return;

            // Deduplicate identical (vaddr, name) entries, upgrading metadata if the new entry is richer.
            auto & bucket = byVaddr[vaddr];
            for(const uint32_t idx : bucket)
            {
                ElfSymbol & existing = table.mSymbols[idx];
                if(table.NameOf(existing) != name)
                    continue;
                ElfSymbol candidate = existing;
                candidate.size = size != 0 ? size : existing.size;
                candidate.kind = kind;
                candidate.binding = binding;
                candidate.fromSymtab = fromSymtab;
                candidate.hiddenVersion = hiddenVersion;
                if(betterCanonical(candidate, name, existing, name))
                    existing = candidate;
                else if(existing.size == 0 && size != 0)
                    existing.size = size;
                return;
            }

            ElfSymbol sym;
            sym.vaddr = vaddr;
            sym.size = size;
            sym.nameOffset = internName(name);
            sym.nameLen = static_cast<uint32_t>(name.size());
            sym.kind = kind;
            sym.binding = binding;
            sym.fromSymtab = fromSymtab;
            sym.hiddenVersion = hiddenVersion;
            const auto idx = static_cast<uint32_t>(table.mSymbols.size());
            table.mSymbols.push_back(sym);
            bucket.push_back(idx);
        }

        // Canonical defined name at an exact vaddr (used for R_X86_64_IRELATIVE resolver naming).
        // Returns an owning std::string so subsequent internName() appends cannot invalidate it.
        std::string findCanonicalDefinedName(const uint64_t vaddr) const
        {
            const auto it = byVaddr.find(vaddr);
            if(it == byVaddr.end() || it->second.empty())
                return {};
            const ElfSymbol* best = nullptr;
            std::string_view bestName;
            for(const uint32_t idx : it->second)
            {
                const ElfSymbol & sym = table.mSymbols[idx];
                if(isSynthetic(sym.kind))
                    continue;
                const std::string_view name = table.NameOf(sym);
                if(!best || betterCanonical(sym, name, *best, bestName))
                {
                    best = &sym;
                    bestName = name;
                }
            }
            return std::string(bestName);
        }
    };

    std::string DemangleSymbol(const std::string_view rawName)
    {
        if(rawName.size() < 2 || rawName.size() > kMaxDemangleInputLen || !rawName.starts_with("_Z"))
            return std::string(rawName);

        const size_t suffixPos = findCloneSuffix(rawName);
        const std::string_view core = suffixPos != std::string_view::npos ? rawName.substr(0, suffixPos) : rawName;
        const std::string_view suffix = suffixPos != std::string_view::npos ? rawName.substr(suffixPos) : std::string_view{};

        const std::string nulTerminated(core);
        int status = -1;
        const std::unique_ptr<char, decltype(&std::free)> demangled(
            abi::__cxa_demangle(nulTerminated.c_str(), nullptr, nullptr, &status),
            &std::free);
        if(status != 0 || !demangled)
            return std::string(rawName);

        std::string result(demangled.get());
        if(!suffix.empty())
            result.append(suffix.data(), suffix.size());
        return result;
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
        }
    }

    ElfSymbolTable ElfSymbolTable::ParseFromSections(const ElfReader & read,
            const std::vector<Elf64_Shdr> & shdrs,
            const std::string & shstrtab)
    {
        Builder builder;
        std::unordered_map<size_t, RawSymtab> loadedSymtabs;

        auto ingestSymtab = [&](const size_t symIndex, const bool fromSymtab)
        {
            RawSymtab raw;
            if(!loadSectionSymtab(read, shdrs, symIndex, raw))
                return;

            for(size_t i = 1; i < raw.syms.size(); ++i)
            {
                const Elf64_Sym & sym = raw.syms[i];
                const unsigned char type = ELF64_ST_TYPE(sym.st_info);
                if(type == STT_FILE || type == STT_SECTION || type == STT_TLS)
                    continue;

                uint32_t shndx = sym.st_shndx;
                if(shndx == SHN_UNDEF)
                    continue;
                if(shndx == SHN_XINDEX)
                {
                    if(i >= raw.shndxExt.size())
                        continue;
                    shndx = raw.shndxExt[i];
                }
                else if(shndx >= SHN_LORESERVE)
                    continue;

                if(shndx == SHN_UNDEF || shndx >= shdrs.size())
                    continue;
                const Elf64_Shdr & sec = shdrs[shndx];
                if(!(sec.sh_flags & SHF_ALLOC) || (sec.sh_flags & SHF_TLS))
                    continue;

                std::string_view name;
                if(!readStringFromTable(raw.strtab, sym.st_name, name))
                    continue;

                bool hidden = false;
                if(!fromSymtab && i < raw.versym.size())
                {
                    const uint16_t ver = raw.versym[i];
                    const uint16_t verIdx = ver & kVersymIndexMask;
                    if(verIdx >= 2 && (ver & kVersymHidden) != 0)
                        hidden = true;
                }

                builder.add(sym.st_value, sym.st_size, name, symbolKindFromType(type),
                            ELF64_ST_BIND(sym.st_info), fromSymtab, hidden);
            }

            loadedSymtabs.emplace(symIndex, std::move(raw));
        };

        // Parse .symtab and .dynsym independently so an oversized/corrupt .symtab falls back cleanly to .dynsym.
        for(size_t i = 0; i < shdrs.size(); ++i)
        {
            if(shdrs[i].sh_type == SHT_SYMTAB)
                ingestSymtab(i, true);
            else if(shdrs[i].sh_type == SHT_DYNSYM)
                ingestSymtab(i, false);
        }

        // Collect GOT slots from SHT_RELA sections (.rela.plt, .rela.dyn, .rela.iplt).
        std::unordered_map<uint64_t, std::string> gotMap;
        for(const auto & shdr : shdrs)
        {
            if(shdr.sh_type != SHT_RELA || shdr.sh_entsize != sizeof(Elf64_Rela) ||
                    shdr.sh_size == 0 || shdr.sh_size > kMaxRelaBytes)
                continue;

            const auto relaCount = static_cast<size_t>(shdr.sh_size / sizeof(Elf64_Rela));
            std::vector<Elf64_Rela> relas(relaCount);
            if(!read(shdr.sh_offset, relas.data(), relaCount * sizeof(Elf64_Rela)))
                continue;

            const RawSymtab* linkedSymtab = nullptr;
            if(shdr.sh_link < shdrs.size())
            {
                auto it = loadedSymtabs.find(shdr.sh_link);
                if(it == loadedSymtabs.end() &&
                        (shdrs[shdr.sh_link].sh_type == SHT_DYNSYM || shdrs[shdr.sh_link].sh_type == SHT_SYMTAB))
                {
                    RawSymtab extra;
                    if(loadSectionSymtab(read, shdrs, shdr.sh_link, extra))
                        it = loadedSymtabs.emplace(shdr.sh_link, std::move(extra)).first;
                }
                if(it != loadedSymtabs.end())
                    linkedSymtab = &it->second;
            }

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
                    ownedName = builder.findCanonicalDefinedName(static_cast<uint64_t>(rela.r_addend));
                    if(ownedName.empty())
                        continue;
                    symName = ownedName;
                }
                else
                    continue;

                gotMap.try_emplace(rela.r_offset, std::string(symName));
                builder.add(rela.r_offset, sizeof(uint64_t), symName, ElfSymbolKind::Import, STB_GLOBAL, false, false);
            }
        }

        // Synthesize PLT stubs by decoding RIP-relative indirect jumps in .plt / .plt.sec / .plt.got / .iplt.
        if(!gotMap.empty())
        {
            ZydisDecoder decoder;
            ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);

            for(const auto & shdr : shdrs)
            {
                if(shdr.sh_type == SHT_NOBITS || !(shdr.sh_flags & SHF_EXECINSTR) ||
                        shdr.sh_size == 0 || shdr.sh_size > kMaxPltBytes)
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
                            const uint64_t stubAddr = (prevWasEndbr64 && prevEnd == pc) ? prevAddr : pc;
                            const uint64_t stubSize = (pc + instr.length) - stubAddr;
                            builder.add(stubAddr, stubSize, gotIt->second, ElfSymbolKind::PltStub, STB_GLOBAL, false, false);
                        }
                    }

                    prevWasEndbr64 = (instr.mnemonic == ZYDIS_MNEMONIC_ENDBR64);
                    prevAddr = pc;
                    prevEnd = pc + instr.length;
                    offset += instr.length;
                }
            }
        }

        builder.table.finalize();
        return std::move(builder.table);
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

        const auto dynLoc = inMemory
                            ? std::optional<uint64_t>(bias + dynamicVaddr)
                            : vaddrToFileOffset(dynamicVaddr, segments);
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

        const auto symLoc = resolveDynamicPtr(dtSymtab, bias, segments, inMemory);
        const auto strLoc = resolveDynamicPtr(dtStrtab, bias, segments, inMemory);
        if(!symLoc || !strLoc)
            return {};

        // Pre-read DT_JMPREL / DT_RELA so we also discover undefined import symbol indices when
        // DT_GNU_HASH has all-zero buckets (GNU ld emits symoffset = 1 on zero-export PIEs).
        std::vector<Elf64_Rela> dynamicRelas;
        uint64_t maxRelaSymIdx = 0;
        auto readDynamicRelas = [&](const uint64_t relaPtr, const uint64_t relaSize)
        {
            if(relaPtr == 0 || relaSize < sizeof(Elf64_Rela) || relaSize > kMaxRelaBytes)
                return;
            const auto relaLoc = resolveDynamicPtr(relaPtr, bias, segments, inMemory);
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
                    maxRelaSymIdx = std::max(maxRelaSymIdx, static_cast<uint64_t>(ELF64_R_SYM(dynamicRelas[i].r_info)));
            }
        };
        if(dtPltrel == DT_RELA)
            readDynamicRelas(dtJmprel, dtPltrelsz);
        if(dtRelaent == sizeof(Elf64_Rela))
            readDynamicRelas(dtRela, dtRelasz);

        // Determine symbol count from DT_HASH, DT_GNU_HASH, and dynamic relocation references.
        uint64_t symCount = 0;
        if(dtHash != 0)
        {
            if(const auto hashLoc = resolveDynamicPtr(dtHash, bias, segments, inMemory))
            {
                uint32_t header[2] = {};
                if(read(*hashLoc, header, sizeof(header)))
                    symCount = header[1]; // nchain
            }
        }
        if(symCount == 0 && dtGnuHash != 0)
        {
            if(const auto gnuLoc = resolveDynamicPtr(dtGnuHash, bias, segments, inMemory))
            {
                uint32_t header[4] = {};
                if(read(*gnuLoc, header, sizeof(header)))
                {
                    const uint32_t nbuckets = header[0];
                    const uint32_t symoffset = header[1];
                    const uint32_t bloomSize = header[2];
                    if(nbuckets > 0 && nbuckets <= kMaxGnuHashBuckets && bloomSize <= kMaxGnuHashBuckets)
                    {
                        const uint64_t bucketsLoc = *gnuLoc + sizeof(header) + static_cast<uint64_t>(bloomSize) * sizeof(uint64_t);
                        std::vector<uint32_t> buckets(nbuckets);
                        if(read(bucketsLoc, buckets.data(), buckets.size() * sizeof(uint32_t)))
                        {
                            uint32_t maxBucket = 0;
                            for(const uint32_t b : buckets)
                                maxBucket = std::max(maxBucket, b);

                            if(maxBucket < symoffset)
                                symCount = symoffset;
                            else
                            {
                                const uint64_t chainsLoc = bucketsLoc + static_cast<uint64_t>(nbuckets) * sizeof(uint32_t);
                                uint32_t idx = maxBucket;
                                uint32_t steps = 0;
                                while(steps < kMaxGnuHashChainSteps)
                                {
                                    uint32_t chain = 0;
                                    const uint64_t entryLoc = chainsLoc + static_cast<uint64_t>(idx - symoffset) * sizeof(uint32_t);
                                    if(!read(entryLoc, &chain, sizeof(chain)))
                                        break;
                                    ++idx;
                                    ++steps;
                                    if((chain & 1u) != 0)
                                        break;
                                }
                                symCount = idx;
                            }
                        }
                    }
                }
            }
        }
        if(maxRelaSymIdx > 0)
            symCount = std::max(symCount, maxRelaSymIdx + 1);

        const uint64_t maxSyms = kMaxSymtabBytes / sizeof(Elf64_Sym);
        if(symCount == 0 || symCount > maxSyms)
            return {};

        std::string strtab(static_cast<size_t>(dtStrsz), '\0');
        if(!read(*strLoc, strtab.data(), strtab.size()))
            return {};
        if(strtab.back() != '\0')
            strtab.push_back('\0');

        std::vector<Elf64_Sym> syms(static_cast<size_t>(symCount));
        if(!read(*symLoc, syms.data(), syms.size() * sizeof(Elf64_Sym)))
            return {};

        std::vector<uint16_t> versym;
        if(dtVersym != 0)
        {
            if(const auto verLoc = resolveDynamicPtr(dtVersym, bias, segments, inMemory))
            {
                versym.resize(syms.size());
                if(!read(*verLoc, versym.data(), versym.size() * sizeof(uint16_t)))
                    versym.clear();
            }
        }

        Builder builder;
        for(size_t i = 1; i < syms.size(); ++i)
        {
            const Elf64_Sym & sym = syms[i];
            const unsigned char type = ELF64_ST_TYPE(sym.st_info);
            if(type == STT_FILE || type == STT_SECTION || type == STT_TLS)
                continue;
            if(sym.st_shndx == SHN_UNDEF || sym.st_shndx >= SHN_LORESERVE)
                continue;

            std::string_view name;
            if(!readStringFromTable(strtab, sym.st_name, name))
                continue;

            bool hidden = false;
            if(i < versym.size())
            {
                const uint16_t ver = versym[i];
                const uint16_t verIdx = ver & kVersymIndexMask;
                if(verIdx >= 2 && (ver & kVersymHidden) != 0)
                    hidden = true;
            }

            builder.add(sym.st_value, sym.st_size, name, symbolKindFromType(type),
                        ELF64_ST_BIND(sym.st_info), false, hidden);
        }

        for(const auto & rela : dynamicRelas)
        {
            const auto rType = static_cast<uint32_t>(ELF64_R_TYPE(rela.r_info));
            std::string ownedName;
            std::string_view symName;
            if(rType == R_X86_64_JUMP_SLOT || rType == R_X86_64_GLOB_DAT)
            {
                const auto symIdx = static_cast<size_t>(ELF64_R_SYM(rela.r_info));
                if(symIdx == 0 || symIdx >= syms.size())
                    continue;
                if(!readStringFromTable(strtab, syms[symIdx].st_name, symName))
                    continue;
            }
            else if(rType == R_X86_64_IRELATIVE)
            {
                ownedName = builder.findCanonicalDefinedName(static_cast<uint64_t>(rela.r_addend));
                if(ownedName.empty())
                    continue;
                symName = ownedName;
            }
            else
                continue;

            builder.add(rela.r_offset, sizeof(uint64_t), symName, ElfSymbolKind::Import, STB_GLOBAL, false, false);
        }

        builder.table.finalize();
        return std::move(builder.table);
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

        // Walk backward a bounded window to find an enclosing sized parent symbol (handles nested inner labels).
        for(size_t step = 0; step < kMaxEnclosingWalk && step <= startPos; ++step)
        {
            const ElfSymbol & cand = mSymbols[mCanonical[startPos - step]];
            const uint64_t offset = vaddr - cand.vaddr;
            if(cand.size > 0)
            {
                if(offset < cand.size)
                    return ElfSymbolMatch{&cand, offset};
            }
            else if(step == 0 && !isSynthetic(cand.kind) && offset < kMaxUnsizedOffset)
            {
                // For unsized symbols, only accept offsets within the same executable section (or PF_X segment when stripped).
                if(!sections.empty())
                {
                    for(const auto & sec : sections)
                    {
                        if((sec.flags & SHF_EXECINSTR) &&
                                cand.vaddr >= sec.addr && cand.vaddr < sec.addr + sec.size &&
                                vaddr >= sec.addr && vaddr < sec.addr + sec.size)
                            return ElfSymbolMatch{&cand, offset};
                    }
                }
                else
                {
                    for(const auto & seg : segments)
                    {
                        const uint64_t segEnd = seg.End();
                        if((seg.flags & PF_X) &&
                                cand.vaddr >= seg.vaddr && cand.vaddr < segEnd &&
                                vaddr >= seg.vaddr && vaddr < segEnd)
                            return ElfSymbolMatch{&cand, offset};
                    }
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
        const std::string_view token = demangledPrefilterToken(name);
        const bool hasParen = name.find('(') != std::string_view::npos;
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
            const std::string_view noRet = stripReturnType(demangled);
            if(noRet == name)
            {
                noRetMatch = pickBetter(noRetMatch, sym);
                continue;
            }
            if(!hasParen)
            {
                const bool matchesFullStem = demangled.size() > name.size() &&
                                             demangled.starts_with(name) && demangled[name.size()] == '(';
                const bool matchesNoRetStem = noRet.size() > name.size() &&
                                              noRet.starts_with(name) && noRet[name.size()] == '(';
                if(matchesFullStem || matchesNoRetStem)
                    stemMatch = pickBetter(stemMatch, sym);
            }
        }
        if(best)
            return best;
        return noRetMatch ? noRetMatch : stemMatch;
    }
}
