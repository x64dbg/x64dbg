#include <ElfBug/process/MemoryMap.h>
#include <ElfBug/process/ProcFs.h>
#include <ElfBug/process/TraceeMemory.h>
#include <elf.h>
#include <algorithm>
#include <cctype>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

namespace ElfBug
{
    namespace
    {
        constexpr std::string_view kHeapName = "[heap]";
        constexpr std::string_view kStackName = "[stack]";
        constexpr std::string_view kVdsoName = "[vdso]";
        constexpr std::string_view kGlibcBssName = "[anon: glibc: .bss ";
        constexpr std::string_view kSystemPrefixes[] =
        {
            "/lib/", "/lib32/", "/lib64/", "/usr/lib/", "/usr/lib32/", "/usr/lib64/",
        };

        std::vector<MemoryRegion> readRegions(const pid_t pid)
        {
            std::vector<MemoryRegion> regions;
            const std::string maps = procfs::ReadFile(procfs::Path(pid, "maps"));
            for(const std::string_view line : procfs::Split(maps, '\n'))
            {
                const auto entry = procfs::ParseMapsLine(line);
                if(!entry)
                    continue;
                MemoryRegion region;
                region.start = entry->start;
                region.end = entry->end;
                region.offset = entry->offset;
                region.file = entry->file;
                region.perms = std::string(entry->perms);
                region.name = std::string(entry->path);
                region.type = region.file.Known() || region.Shared() ? RegionType::Mapped : RegionType::Private;
                regions.push_back(std::move(region));
            }
            return regions;
        }

        Party partyOf(const std::string & path, const bool mainProgram)
        {
            if(mainProgram)
                return Party::User;
            if(path == kVdsoName)
                return Party::System;
            for(const auto prefix : kSystemPrefixes)
            {
                if(path.starts_with(prefix))
                    return Party::System;
            }
            return Party::User;
        }

        std::optional<MemoryModule> reuseModule(std::vector<MemoryModule> & previous, const MemoryRegion & first)
        {
            const auto found = std::lower_bound(previous.begin(), previous.end(), first.start, [](const MemoryModule & module, const uint64_t base)
            {
                return module.base < base;
            });
            if(found == previous.end() || found->base != first.start || found->file != first.file)
                return std::nullopt;
            return std::move(*found);
        }

        bool isAnonymous(const MemoryRegion & region)
        {
            return !region.file.Known() && region.name.empty();
        }

        bool joinsAnonymously(const MemoryModule & module, const MemoryRegion & region, const uint64_t joinedEnd)
        {
            if(region.file.Known() || !(region.name.empty() || region.name == kHeapName || region.name.starts_with(kGlibcBssName)))
                return false;
            const auto & segments = module.headers->Segments();
            return std::any_of(segments.begin(), segments.end(), [&](const ElfSegment & segment)
            {
                const bool inside = region.start < module.bias + segment.End() && region.end > module.bias + segment.vaddr;
                return inside && (region.start == joinedEnd || (segment.flags & PF_X));
            });
        }

        bool sameFile(const MemoryRegion & region, const ImageId & file)
        {
            return file.Known() && region.file == file;
        }

        // The loader maps a segment at its file offset and reserves the span between segments linearly from the base, so other offsets aren't the module's.
        bool joinsByFile(const MemoryModule & module, const MemoryRegion & region)
        {
            if(!sameFile(region, module.file))
                return false;
            if(region.offset == region.start - module.base)
                return true;
            const auto & segments = module.headers->Segments();
            return std::any_of(segments.begin(), segments.end(), [&](const ElfSegment & segment)
            {
                const uint64_t start = module.bias + PageFloor(segment.vaddr);
                const bool inside = region.start >= start && region.start < module.bias + segment.End();
                return inside && region.offset == PageFloor(segment.offset) + (region.start - start);
            });
        }

        std::optional<size_t> regionIndex(const std::vector<MemoryRegion> & regions, const uint64_t address)
        {
            auto found = std::upper_bound(regions.begin(), regions.end(), address, [](const uint64_t value, const MemoryRegion & region)
            {
                return value < region.start;
            });
            if(found == regions.begin())
                return std::nullopt;
            --found;
            if(address >= found->end)
                return std::nullopt;
            return static_cast<size_t>(found - regions.begin());
        }

        // [vdso], or the first mapping of a file that is executable or mapped again next, as the loader maps each segment by itself.
        bool startsModule(const std::vector<MemoryRegion> & regions, const size_t firstIndex)
        {
            const MemoryRegion & first = regions[firstIndex];
            if(first.name == kVdsoName)
                return true;
            if(!first.file.Known() || first.offset != 0)
                return false;
            if(first.Executable())
                return true;
            for(size_t i = firstIndex + 1; i < regions.size(); ++i)
            {
                if(!isAnonymous(regions[i]))
                    return sameFile(regions[i], first.file);
            }
            return false;
        }

        // Each PT_LOAD with file content is mapped from this file at its offset, or is code moved onto anonymous huge pages.
        bool segmentsMapped(const std::vector<MemoryRegion> & regions, const MemoryRegion & first, const ElfImage & image, const uint64_t bias)
        {
            size_t withContent = 0;
            bool mappedApart = false;
            for(const auto & segment : image.Segments())
            {
                if(segment.filesz == 0)
                    continue;
                ++withContent;
                const uint64_t address = bias + PageFloor(segment.vaddr);
                const auto index = regionIndex(regions, address);
                if(!index)
                    return false;
                const MemoryRegion & region = regions[*index];
                mappedApart = mappedApart || (region.start == address && address != first.start);
                if(isAnonymous(region) && (segment.flags & PF_X))
                    continue;
                if(!sameFile(region, first.file) || region.offset + (address - region.start) != PageFloor(segment.offset))
                    return false;
            }
            return mappedApart || (withContent == 1 && first.Executable());
        }

        std::optional<MemoryModule> detectModule(const pid_t pid, const std::vector<MemoryRegion> & regions, const MemoryRegion & first)
        {
            // The vDSO has no file on disk, so its sections are read straight from memory.
            const bool vdso = first.name == kVdsoName;
            const ElfReader read = [pid, base = first.start](const uint64_t offset, void* buffer, const size_t size)
            {
                if(size == 0 || offset > std::numeric_limits<uint64_t>::max() - base)
                    return false;
                const uint64_t addr = base + offset;
                if(addr > std::numeric_limits<uint64_t>::max() - size)
                    return false;
                return ReadTraceeMemory(pid, addr, buffer, size) == static_cast<ssize_t>(size);
            };
            auto image = ElfImage::Parse(read, vdso ? ElfImage::Parts::HeadersSectionsAndSymbols : ElfImage::Parts::Headers);
            if(!image)
                return std::nullopt;
            const auto bias = image->LoadBias(first.start, first.offset);
            if(!bias)
                return std::nullopt;
            if(!vdso && !segmentsMapped(regions, first, *image, *bias))
                return std::nullopt;

            MemoryModule module;
            module.file = first.file;
            module.base = first.start;
            module.bias = *bias;
            module.headers = std::make_shared<const ElfImage>(std::move(*image));
            if(vdso)
            {
                module.imageResolved = true;
                module.image = module.headers;
            }
            return module;
        }

        void splitRegion(std::vector<MemoryRegion> & regions, const size_t index, const uint64_t at)
        {
            MemoryRegion rest = regions[index];
            rest.start = at;
            if(rest.file.Known())
                rest.offset += at - regions[index].start;
            regions[index].end = at;
            regions.insert(regions.begin() + static_cast<std::ptrdiff_t>(index) + 1, std::move(rest));
        }

        void placeLabels(std::vector<MemoryRegion> & regions, const std::span<const ThreadPointers> threads)
        {
            const auto place = [&regions](const uint64_t address, std::string text)
            {
                if(address == 0)
                    return;
                if(const auto index = regionIndex(regions, address))
                    regions[*index].labels.push_back({address, std::move(text)});
            };
            for(const auto & thread : threads)
            {
                const std::string tid = std::to_string(thread.tid);
                place(thread.threadPointer, "TLS (" + tid + ")");
                place(thread.stackPointer, "Stack (" + tid + ")");
            }
        }

        std::vector<const ElfSection*> sectionsIn(const MemoryModule & module, const uint64_t start, const uint64_t end)
        {
            std::vector<const ElfSection*> sections;
            if(!module.image)
                return sections;
            for(const auto & section : module.image->Sections())
            {
                if(module.bias + section.addr < end && module.bias + section.addr + section.size > start)
                    sections.push_back(&section);
            }
            return sections;
        }

        const ElfSection* sectionAt(const MemoryModule & module, const uint64_t address)
        {
            if(!module.image)
                return nullptr;
            const ElfSection* found = nullptr;
            for(const auto & section : module.image->Sections())
            {
                if(address >= module.bias + section.addr && address < module.bias + section.addr + section.size)
                    found = &section;
            }
            return found;
        }

        void appendSectionName(std::string & sections, const ElfSection & section)
        {
            if(!sections.empty())
                sections += ", ";
            sections += '"';
            sections += section.name;
            sections += '"';
        }

        MemoryPage pageFor(const MemoryRegion & region, const MemoryModule* module, const uint64_t start, const uint64_t end,
                           std::string info, std::string sections = {})
        {
            MemoryPage page;
            page.base = start;
            page.size = end - start;
            page.moduleBase = module ? module->base : 0;
            page.type = region.type;
            page.party = module ? module->party : Party::User;
            page.perms = region.perms;
            page.sections = std::move(sections);
            page.info = std::move(info);
            for(const auto & label : region.labels)
            {
                if(label.address < start || label.address >= end)
                    continue;
                if(!page.info.empty())
                    page.info += ", ";
                page.info += label.text;
            }
            if(page.info.empty() && page.sections.empty() && page.perms.starts_with("---"))
                page.info = "Reserved";
            return page;
        }

        MemoryPage plainPage(const MemoryRegion & region)
        {
            std::string info = region.name;
            if(region.name == kHeapName)
                info = "Heap";
            else if(region.name == kStackName)
                info = region.labels.empty() ? "Stack" : "";
            return pageFor(region, nullptr, region.start, region.end, std::move(info));
        }

        MemoryPage regionPage(const MemoryRegion & region, const MemoryModule & module)
        {
            std::string info = region.start == module.base ? std::string(module.FileName()) : std::string();
            std::string sections;
            std::string mainSection;
            uint64_t largest = 0;
            for(const ElfSection* section : sectionsIn(module, region.start, region.end))
            {
                appendSectionName(sections, *section);
                const uint64_t start = module.bias + section->addr;
                const uint64_t overlap = std::min(start + section->size, region.end) - std::max(start, region.start);
                if(overlap > largest)
                {
                    largest = overlap;
                    mainSection = section->name;
                }
            }
            MemoryPage page = pageFor(region, &module, region.start, region.end, std::move(info), std::move(sections));
            page.section = std::move(mainSection);
            return page;
        }

        // One row per section start. Padding before the region's first section joins that section's row, so no row goes unnamed.
        void appendSectionPages(std::vector<MemoryPage> & pages, const MemoryRegion & region, const MemoryModule & module)
        {
            std::vector<uint64_t> cuts{region.start};
            for(const ElfSection* section : sectionsIn(module, region.start, region.end))
            {
                if(module.bias + section->addr > region.start)
                    cuts.push_back(module.bias + section->addr);
            }
            std::sort(cuts.begin(), cuts.end());
            cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
            uint64_t firstSection = region.start;
            if(cuts.size() > 1 && region.start != module.base && !sectionAt(module, region.start))
            {
                firstSection = cuts[1];
                cuts.erase(cuts.begin() + 1);
            }

            for(size_t i = 0; i < cuts.size(); ++i)
            {
                const uint64_t start = cuts[i];
                const uint64_t end = i + 1 < cuts.size() ? cuts[i + 1] : region.end;
                const ElfSection* section = sectionAt(module, i == 0 ? firstSection : start);
                std::string info;
                std::string sections;
                if(section)
                    appendSectionName(sections, *section);
                else if(start == module.base)
                    info = module.FileName();
                MemoryPage page = pageFor(region, &module, start, end, std::move(info), std::move(sections));
                if(section)
                    page.section = section->name;
                pages.push_back(std::move(page));
            }
        }

        size_t findSoExtension(const std::string_view name)
        {
            for(size_t p = name.find(".so", 1); p != std::string_view::npos; p = name.find(".so", p + 1))
            {
                const size_t after = p + 3;
                if(after == name.size() || name[after] == '.')
                    return p;
            }
            return std::string_view::npos;
        }

        bool asciiEqualIgnoreCase(const std::string_view a, const std::string_view b)
        {
            if(a.size() != b.size())
                return false;
            for(size_t i = 0; i < a.size(); ++i)
            {
                if(std::tolower(static_cast<unsigned char>(a[i])) !=
                        std::tolower(static_cast<unsigned char>(b[i])))
                    return false;
            }
            return true;
        }

        std::string_view trimWhitespace(std::string_view text)
        {
            while(!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
                text.remove_prefix(1);
            while(!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
                text.remove_suffix(1);
            return text;
        }

        int moduleSearchRank(const MemoryModule & module)
        {
            if(module.mainProgram)
                return 0;
            if(module.party == Party::User)
                return 1;
            return 2;
        }

        // Returns 0 for exact match, 1 for case-insensitive match, or 2 for no match.
        int moduleMatchQuality(const MemoryModule & module, const std::string_view query)
        {
            const std::string_view file = module.FileName();
            const std::string shortName = module.ShortName();
            const std::string stem = module.StemName();
            if(file == query || shortName == query || stem == query)
                return 0;
            if(asciiEqualIgnoreCase(file, query) ||
                    asciiEqualIgnoreCase(shortName, query) ||
                    asciiEqualIgnoreCase(stem, query))
                return 1;
            return 2;
        }

        // Finds the first single ':' outside [...], (...), and <...> (preserving "[vdso]:sym",
        // C++ "::", "[abi:cxx11]", and ternary "decltype(... ? ... : ...)").
        size_t findSingleColon(const std::string_view expr)
        {
            int bracketDepth = 0;
            int parenDepth = 0;
            int angleDepth = 0;
            for(size_t i = 0; i < expr.size(); ++i)
            {
                const char c = expr[i];
                if(c == '[')
                    ++bracketDepth;
                else if(c == ']' && bracketDepth > 0)
                    --bracketDepth;
                else if(c == '(')
                    ++parenDepth;
                else if(c == ')' && parenDepth > 0)
                    --parenDepth;
                else if(parenDepth == 0 && c == '<')
                    ++angleDepth;
                else if(parenDepth == 0 && c == '>' && angleDepth > 0)
                    --angleDepth;
                else if(c == ':' && bracketDepth == 0 && parenDepth == 0 && angleDepth == 0)
                {
                    const bool prevColon = i > 0 && expr[i - 1] == ':';
                    const bool nextColon = i + 1 < expr.size() && expr[i + 1] == ':';
                    if(!prevColon && !nextColon)
                        return i;
                }
            }
            return std::string_view::npos;
        }

        const MemoryModule* findModuleByNameIn(const std::vector<MemoryModule> & modules, const std::string_view name)
        {
            const std::string_view query = trimWhitespace(name);
            if(query.empty())
                return nullptr;

            const MemoryModule* best = nullptr;
            int bestQuality = 2;
            int bestRank = 3;
            for(const auto & module : modules)
            {
                const int quality = moduleMatchQuality(module, query);
                if(quality >= 2)
                    continue;
                const int rank = moduleSearchRank(module);
                if(!best || quality < bestQuality || (quality == bestQuality && rank < bestRank))
                {
                    best = &module;
                    bestQuality = quality;
                    bestRank = rank;
                }
            }
            return best;
        }

        struct ParsedSymbolQuery
        {
            std::string_view name;
            std::optional<ElfSymbolKind> requiredKind;
        };

        ParsedSymbolQuery parseSymbolQuery(const std::string_view symExpr)
        {
            if(symExpr.starts_with("JMP.&"))
                return {symExpr.substr(5), ElfSymbolKind::PltStub};
            if(symExpr.starts_with('&'))
                return {symExpr.substr(1), ElfSymbolKind::Import};
            return {symExpr, std::nullopt};
        }

        std::optional<uint64_t> lookupSymbolInModule(const MemoryModule & module, const ParsedSymbolQuery & query)
        {
            if(!module.image || query.name.empty())
                return std::nullopt;
            const ElfSymbol* sym = module.image->Symbols().FindByName(query.name, query.requiredKind);
            if(!sym)
                return std::nullopt;
            return module.bias + sym->vaddr;
        }
    }

    std::string_view MemoryModule::FileName() const
    {
        const std::string_view name = path;
        const size_t slash = name.find_last_of('/');
        return slash == std::string_view::npos ? name : name.substr(slash + 1);
    }

    std::string MemoryModule::ShortName() const
    {
        std::string name(FileName());
        const size_t soPos = findSoExtension(name);
        if(soPos == std::string::npos)
        {
            const size_t dot = name.find_last_of('.');
            if(dot != std::string::npos && dot > 0)
                name.resize(dot);
        }
        else if(soPos + 3 == name.size())
            name.resize(soPos);
        else
            name.erase(soPos, 3);

        return name;
    }

    std::string MemoryModule::StemName() const
    {
        std::string name(FileName());
        const size_t soPos = findSoExtension(name);
        if(soPos != std::string::npos)
        {
            name.resize(soPos);
            return name;
        }
        const size_t dot = name.find_last_of('.');
        if(dot != std::string::npos && dot > 0)
            name.resize(dot);
        return name;
    }

    void MemoryMap::Rebuild(const pid_t pid, const std::span<const ThreadPointers> threads)
    {
        std::vector<MemoryModule> previous = std::move(mModules);
        mModules.clear();
        mRegions = readRegions(pid);
        const std::string exePath = procfs::ReadLink(procfs::Path(pid, "exe"));

        for(size_t i = 0; i < mRegions.size(); ++i)
        {
            const MemoryRegion & first = mRegions[i];
            if(first.module || !startsModule(mRegions, i))
                continue;

            std::optional<MemoryModule> module = reuseModule(previous, first);
            if(!module)
                module = detectModule(pid, mRegions, first);
            if(!module)
                continue;
            module->path = first.name;
            module->mainProgram = !exePath.empty() && first.name == exePath;
            module->party = partyOf(first.name, module->mainProgram);

            const size_t index = mModules.size();
            const uint64_t end = PageCeil(module->bias + module->headers->End());
            mRegions[i].module = index;
            mRegions[i].type = RegionType::Image;
            uint64_t joinedEnd = mRegions[i].end;
            for(size_t j = i + 1; j < mRegions.size() && mRegions[j].start < end; ++j)
            {
                if(mRegions[j].module)
                    continue;
                if(!joinsByFile(*module, mRegions[j]) && !joinsAnonymously(*module, mRegions[j], joinedEnd))
                    continue;
                if(mRegions[j].end > end)
                    splitRegion(mRegions, j, end);
                mRegions[j].module = index;
                mRegions[j].type = RegionType::Image;
                joinedEnd = mRegions[j].end;
            }
            mModules.push_back(std::move(*module));
        }
        placeLabels(mRegions, threads);
    }

    void MemoryMap::Clear()
    {
        mRegions.clear();
        mModules.clear();
    }

    bool MemoryMap::HasPendingImages(const bool userOnly) const
    {
        return std::any_of(mModules.begin(), mModules.end(), [userOnly](const MemoryModule & module)
        {
            return !module.imageResolved && (!userOnly || module.party == Party::User);
        });
    }

    std::vector<ImageRequest> MemoryMap::PendingImages(const bool userOnly) const
    {
        std::vector<ImageRequest> requests;
        for(const auto & module : mModules)
        {
            if(module.imageResolved)
                continue;
            if(userOnly && module.party != Party::User)
                continue;
            const bool asked = std::any_of(requests.begin(), requests.end(), [&](const ImageRequest & request)
            {
                return request.file == module.file;
            });
            if(asked)
                continue;
            const MemoryRegion* region = FindRegion(module.base);
            if(!region)
                continue;
            requests.push_back({module.file, module.path, module.base, region->end, module.mainProgram, module.headers, module.bias});
        }
        return requests;
    }

    bool MemoryMap::AttachImages(const std::vector<ResolvedImage> & images)
    {
        bool attached = false;
        for(const auto & resolved : images)
        {
            for(auto & module : mModules)
            {
                if(module.imageResolved || module.file != resolved.file)
                    continue;
                module.imageResolved = true;
                if(!resolved.image)
                    continue;
                // A file found by path may not be the one mapped, so it has to match the headers in memory.
                if(resolved.exact || resolved.image->SameHeaders(*module.headers))
                {
                    module.image = resolved.image;
                    attached = true;
                }
            }
        }
        return attached;
    }

    const MemoryRegion* MemoryMap::FindRegion(const uint64_t address) const
    {
        const auto index = regionIndex(mRegions, address);
        return index ? &mRegions[*index] : nullptr;
    }

    const MemoryModule* MemoryMap::FindModule(const uint64_t address) const
    {
        const MemoryRegion* region = FindRegion(address);
        return region && region->module ? &mModules[*region->module] : nullptr;
    }

    const MemoryModule* MemoryMap::FindModuleByName(const std::string_view name) const
    {
        return findModuleByNameIn(mModules, name);
    }

    std::vector<MemoryPage> MemoryMap::Pages(const bool sectionView) const
    {
        std::vector<MemoryPage> pages;
        pages.reserve(mRegions.size());
        for(const auto & region : mRegions)
        {
            if(!region.module)
                pages.push_back(plainPage(region));
            else if(sectionView)
                appendSectionPages(pages, region, mModules[*region.module]);
            else
                pages.push_back(regionPage(region, mModules[*region.module]));
        }
        return pages;
    }

    std::optional<ResolvedSymbol> MemoryMap::ResolveAddressInModule(const ElfImage & image,
            const uint64_t bias,
            std::string moduleName,
            const uint64_t addr,
            const bool exactOnly,
            const bool undecorate)
    {
        const uint64_t vaddr = addr - bias;
        const auto match = image.Symbols().FindByAddress(
                               vaddr, exactOnly, image.Sections(), image.Segments());
        if(!match || !match->symbol)
            return std::nullopt;

        const ElfSymbol & sym = *match->symbol;
        const std::string_view raw = image.Symbols().NameOf(sym);

        ResolvedSymbol out;
        out.address = bias + sym.vaddr;
        out.size = sym.size;
        out.offset = match->offset;
        out.kind = sym.kind;
        out.name = FormatSymbolName(raw, sym.kind, undecorate);
        out.decoratedName = FormatSymbolName(raw, sym.kind, false);
        out.moduleName = std::move(moduleName);
        return out;
    }

    std::optional<uint64_t> MemoryMap::ResolveSymbolInModules(const std::vector<MemoryModule> & modules,
            const std::string_view expr)
    {
        const std::string_view trimmed = trimWhitespace(expr);
        if(trimmed.empty())
            return std::nullopt;

        // 1. Explicit module:symbol (single ':' at depth 0, not part of C++ '::' or '[abi:cxx11]').
        // Check all matching modules in priority order (exact before case-insensitive, then search rank).
        const size_t colon = findSingleColon(trimmed);
        if(colon != std::string_view::npos)
        {
            const std::string_view modPart = trimWhitespace(trimmed.substr(0, colon));
            const std::string_view symPart = trimWhitespace(trimmed.substr(colon + 1));
            if(!modPart.empty() && !symPart.empty())
            {
                struct ModMatch
                {
                    const MemoryModule* mod;
                    int quality;
                    int rank;
                };
                std::vector<ModMatch> matches;
                for(const auto & mod : modules)
                {
                    const int quality = moduleMatchQuality(mod, modPart);
                    if(quality < 2)
                        matches.push_back({&mod, quality, moduleSearchRank(mod)});
                }
                std::stable_sort(matches.begin(), matches.end(), [](const ModMatch & a, const ModMatch & b)
                {
                    return a.quality != b.quality ? a.quality < b.quality : a.rank < b.rank;
                });
                const ParsedSymbolQuery query = parseSymbolQuery(symPart);
                for(const auto & m : matches)
                {
                    if(const auto resolved = lookupSymbolInModule(*m.mod, query))
                        return resolved;
                }
                return std::nullopt;
            }
        }

        // 2. module.symbol (matching loaded module name prefixes followed by '.', longest/exact/rank first).
        if(!trimmed.starts_with("JMP.&") && !trimmed.starts_with('&'))
        {
            struct PrefixMatch
            {
                const MemoryModule* mod;
                size_t len;
                bool exact;
                int rank;
            };
            std::vector<PrefixMatch> candidates;

            auto considerPrefix = [&](const MemoryModule & mod, const std::string_view candidate)
            {
                if(candidate.empty() || trimmed.size() <= candidate.size() + 1 || trimmed[candidate.size()] != '.')
                    return;
                const std::string_view head = trimmed.substr(0, candidate.size());
                if(head == candidate)
                    candidates.push_back({&mod, candidate.size(), true, moduleSearchRank(mod)});
                else if(asciiEqualIgnoreCase(head, candidate))
                    candidates.push_back({&mod, candidate.size(), false, moduleSearchRank(mod)});
            };

            for(const auto & mod : modules)
            {
                const std::string_view file = mod.FileName();
                const std::string shortName = mod.ShortName();
                const std::string stem = mod.StemName();
                considerPrefix(mod, file);
                if(shortName.size() != file.size())
                    considerPrefix(mod, shortName);
                if(stem.size() != shortName.size() && stem.size() != file.size())
                    considerPrefix(mod, stem);
            }

            std::stable_sort(candidates.begin(), candidates.end(), [](const PrefixMatch & a, const PrefixMatch & b)
            {
                if(a.len != b.len)
                    return a.len > b.len;
                if(a.exact != b.exact)
                    return a.exact;
                return a.rank < b.rank;
            });

            for(const auto & match : candidates)
            {
                const std::string_view symPart = trimWhitespace(trimmed.substr(match.len + 1));
                if(const auto resolved = lookupSymbolInModule(*match.mod, parseSymbolQuery(symPart)))
                    return resolved;
            }
        }

        // 3. Bare symbol across modules: mainProgram -> Party::User -> Party::System.
        // Prefer defined symbols over synthetic PLT/GOT entries unless explicitly requested (JMP.& / &).
        const ParsedSymbolQuery query = parseSymbolQuery(trimmed);
        if(query.name.empty())
            return std::nullopt;

        std::optional<uint64_t> syntheticFallback;
        for(const int rank : {0, 1, 2})
        {
            for(const auto & mod : modules)
            {
                if(moduleSearchRank(mod) != rank || !mod.image)
                    continue;
                const ElfSymbol* sym = mod.image->Symbols().FindByName(query.name, query.requiredKind);
                if(!sym)
                    continue;
                const uint64_t runtimeAddr = mod.bias + sym->vaddr;
                if(query.requiredKind.has_value() || !IsSyntheticSymbolKind(sym->kind))
                    return runtimeAddr;
                if(!syntheticFallback)
                    syntheticFallback = runtimeAddr;
            }
        }
        return syntheticFallback;
    }

    bool MemoryMap::ModBaseFromName(const std::string_view name, uint64_t & base) const
    {
        const MemoryModule* mod = FindModuleByName(name);
        if(!mod)
            return false;
        base = mod->base;
        return true;
    }

    std::optional<Party> MemoryMap::ModParty(const uint64_t addr) const
    {
        const MemoryModule* mod = FindModule(addr);
        if(!mod)
            return std::nullopt;
        return mod->party;
    }

    std::vector<ModuleInfo> MemoryMap::ModuleList() const
    {
        std::vector<ModuleInfo> list;
        list.reserve(mModules.size());
        for(size_t i = 0; i < mModules.size(); ++i)
        {
            const auto & mod = mModules[i];
            ModuleInfo info;
            info.base = mod.base;
            info.codeBase = mod.base;
            if(mod.headers)
            {
                const uint64_t end = PageCeil(mod.bias + mod.headers->End());
                info.size = end > mod.base ? (end - mod.base) : 0;
            }
            for(const auto & r : mRegions)
            {
                if(r.module == i && r.Executable())
                {
                    info.codeBase = r.start;
                    break;
                }
            }
            info.party = mod.party;
            info.symbolCount = mod.image ? static_cast<uint32_t>(mod.image->Symbols().Count()) : 0;
            info.name = std::string(mod.FileName());
            info.path = mod.path;
            list.push_back(std::move(info));
        }
        return list;
    }

    size_t MemoryMap::ModuleSymbolCount(const uint64_t modBase) const
    {
        for(const auto & mod : mModules)
        {
            if(mod.base == modBase)
                return mod.image ? mod.image->Symbols().Count() : 0;
        }
        return 0;
    }

    std::vector<ModuleSymbol> MemoryMap::FormatModuleSymbols(const ElfImage & image,
            const uint64_t bias,
            const bool undecorate)
    {
        const ElfSymbolTable & table = image.Symbols();
        std::vector<ModuleSymbol> out;
        out.reserve(table.Count());
        for(const auto & sym : table.All())
        {
            const std::string_view raw = table.NameOf(sym);
            ModuleSymbol entry;
            entry.address = bias + sym.vaddr;
            entry.size = sym.size;
            entry.kind = sym.kind;
            entry.name = FormatSymbolName(raw, sym.kind, undecorate);
            entry.decoratedName = FormatSymbolName(raw, sym.kind, false);
            out.push_back(std::move(entry));
        }
        return out;
    }
}
