#include <ElfBug/elf/ElfImage.h>
#include <ElfBug/process/TraceeMemory.h>
#include <elf.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace ElfBug
{
    namespace
    {
        constexpr size_t kMaxProgramHeaders = 1024;
        constexpr uint64_t kMaxSectionTable = 4 * 1024 * 1024;
        constexpr uint64_t kMaxNameTable = 1024 * 1024;
        constexpr size_t kMaxNameBytes = 1024 * 1024;
        constexpr uint64_t kMaxNoteBytes = 64 * 1024;
        constexpr uint32_t kMinBuildIdBytes = 2;
        constexpr uint32_t kMaxBuildIdBytes = 64;
        constexpr uint64_t kMaxDebugLinkBytes = 4096;
        constexpr size_t kMaxDebugLinkNameLen = 255;

        bool isValidElfHeader(const Elf64_Ehdr & header)
        {
            return std::memcmp(header.e_ident, ELFMAG, SELFMAG) == 0 &&
                   header.e_ident[EI_CLASS] == ELFCLASS64 &&
                   header.e_ident[EI_DATA] == ELFDATA2LSB &&
                   header.e_machine == EM_X86_64 &&
                   (header.e_type == ET_EXEC || header.e_type == ET_DYN);
        }

        bool readRawSectionHeaders(const ElfReader & read, const Elf64_Ehdr & header,
                                   std::vector<Elf64_Shdr> & outHeaders, uint64_t* outNamesIndex = nullptr)
        {
            if(header.e_shoff == 0 || header.e_shentsize != sizeof(Elf64_Shdr))
                return false;

            uint64_t count = header.e_shnum;
            uint64_t namesIndex = header.e_shstrndx;
            if(count == 0 || (outNamesIndex && namesIndex == SHN_XINDEX))
            {
                Elf64_Shdr first{};
                if(!read(header.e_shoff, &first, sizeof(first)))
                    return false;
                if(count == 0)
                    count = first.sh_size;
                if(namesIndex == SHN_XINDEX)
                    namesIndex = first.sh_link;
            }
            if(count == 0 || count > kMaxSectionTable / sizeof(Elf64_Shdr))
                return false;
            if(outNamesIndex && namesIndex >= count)
                return false;

            outHeaders.resize(static_cast<size_t>(count));
            if(!read(header.e_shoff, outHeaders.data(), outHeaders.size() * sizeof(Elf64_Shdr)))
            {
                outHeaders.clear();
                return false;
            }
            if(outNamesIndex)
                *outNamesIndex = namesIndex;
            return true;
        }

        constexpr size_t alignUp(const size_t value, const size_t align)
        {
            return (value + (align - 1)) & ~(align - 1);
        }

        std::string parseBuildIdNoteWithAlign(const std::span<const std::byte> data, const size_t align)
        {
            size_t offset = 0;
            while(offset + sizeof(Elf64_Nhdr) <= data.size())
            {
                Elf64_Nhdr nhdr{};
                std::memcpy(&nhdr, data.data() + offset, sizeof(nhdr));
                const size_t nameOff = offset + sizeof(nhdr);
                if(nhdr.n_namesz > data.size() - nameOff)
                    break;
                const size_t descOff = alignUp(nameOff + nhdr.n_namesz, align);
                if(descOff > data.size() || nhdr.n_descsz > data.size() - descOff)
                    break;

                if(nhdr.n_type == NT_GNU_BUILD_ID &&
                        nhdr.n_namesz == 4 &&
                        std::memcmp(data.data() + nameOff, "GNU\0", 4) == 0 &&
                        nhdr.n_descsz >= kMinBuildIdBytes &&
                        nhdr.n_descsz <= kMaxBuildIdBytes)
                {
                    static constexpr char kHex[] = "0123456789abcdef";
                    std::string hex;
                    hex.reserve(static_cast<size_t>(nhdr.n_descsz) * 2);
                    for(size_t i = 0; i < nhdr.n_descsz; ++i)
                    {
                        const auto byte = static_cast<uint8_t>(data[descOff + i]);
                        hex.push_back(kHex[byte >> 4]);
                        hex.push_back(kHex[byte & 0x0Fu]);
                    }
                    return hex;
                }

                const size_t next = alignUp(descOff + nhdr.n_descsz, align);
                if(next <= offset || next > data.size())
                    break;
                offset = next;
            }
            return {};
        }

        std::string parseBuildIdNote(const std::span<const std::byte> data, const uint64_t rawAlign)
        {
            const size_t primary = rawAlign == 8 ? 8 : 4;
            if(std::string id = parseBuildIdNoteWithAlign(data, primary); !id.empty())
                return id;
            // Mixed 4-byte/8-byte PT_NOTE segments and align > 8 sections can use the alternate stride.
            if(rawAlign >= 8)
                return parseBuildIdNoteWithAlign(data, primary == 8 ? 4 : 8);
            return {};
        }

        std::string readBuildIdFromSections(const ElfReader & read, const std::vector<Elf64_Shdr> & shdrs)
        {
            for(const auto & shdr : shdrs)
            {
                if(shdr.sh_type != SHT_NOTE || shdr.sh_size < sizeof(Elf64_Nhdr) || shdr.sh_size > kMaxNoteBytes)
                    continue;
                std::vector<std::byte> buf(static_cast<size_t>(shdr.sh_size));
                if(!read(shdr.sh_offset, buf.data(), buf.size()))
                    continue;
                if(std::string id = parseBuildIdNote(buf, shdr.sh_addralign); !id.empty())
                    return id;
            }
            return {};
        }

        std::string readBuildIdFromPrograms(const ElfReader & read,
                                            const std::vector<Elf64_Phdr> & programs,
                                            const std::vector<ElfSegment> & segments,
                                            const bool inMemory,
                                            const uint64_t bias)
        {
            for(const auto & phdr : programs)
            {
                if(phdr.p_type != PT_NOTE)
                    continue;
                uint64_t size = 0;
                uint64_t loc = 0;
                if(inMemory)
                {
                    if(phdr.p_memsz == 0)
                        continue;
                    size = phdr.p_filesz != 0 ? std::min(phdr.p_memsz, phdr.p_filesz) : phdr.p_memsz;
                    if(size < sizeof(Elf64_Nhdr) || size > kMaxNoteBytes)
                        continue;
                    if(phdr.p_vaddr > std::numeric_limits<uint64_t>::max() - size)
                        continue;
                    const uint64_t noteEnd = phdr.p_vaddr + size;
                    const bool mapped = std::any_of(segments.begin(), segments.end(), [&](const ElfSegment & seg)
                    {
                        return phdr.p_vaddr >= seg.vaddr && noteEnd <= seg.End();
                    });
                    if(!mapped)
                        continue;
                    loc = bias + phdr.p_vaddr;
                }
                else
                {
                    size = phdr.p_filesz;
                    if(size < sizeof(Elf64_Nhdr) || size > kMaxNoteBytes)
                        continue;
                    loc = phdr.p_offset;
                }
                std::vector<std::byte> buf(static_cast<size_t>(size));
                if(!read(loc, buf.data(), buf.size()))
                    continue;
                if(std::string id = parseBuildIdNote(buf, phdr.p_align); !id.empty())
                    return id;
            }
            return {};
        }

        std::optional<ElfDebugLink> parseDebugLink(const ElfReader & read,
                const std::vector<Elf64_Shdr> & shdrs,
                const std::string & shstrtab)
        {
            for(const auto & shdr : shdrs)
            {
                if(shdr.sh_name >= shstrtab.size())
                    continue;
                if(std::strcmp(shstrtab.c_str() + shdr.sh_name, ".gnu_debuglink") != 0)
                    continue;
                if(shdr.sh_type != SHT_PROGBITS || shdr.sh_size < 8 || shdr.sh_size > kMaxDebugLinkBytes)
                    return std::nullopt;

                std::string data(static_cast<size_t>(shdr.sh_size), '\0');
                if(!read(shdr.sh_offset, data.data(), data.size()))
                    return std::nullopt;

                const size_t nul = data.find('\0');
                if(nul == std::string::npos || nul == 0 || nul > kMaxDebugLinkNameLen)
                    return std::nullopt;

                const std::string_view name(data.data(), nul);
                if(name == "." || name == ".." ||
                        name.find('/') != std::string_view::npos ||
                        name.find('\\') != std::string_view::npos)
                    return std::nullopt;

                const size_t crcOff = (nul + 1 + 3) & ~size_t{3};
                if(crcOff + sizeof(uint32_t) > data.size())
                    return std::nullopt;

                const auto* p = reinterpret_cast<const uint8_t*>(data.data() + crcOff);
                const uint32_t crc = static_cast<uint32_t>(p[0]) |
                                     (static_cast<uint32_t>(p[1]) << 8) |
                                     (static_cast<uint32_t>(p[2]) << 16) |
                                     (static_cast<uint32_t>(p[3]) << 24);
                return ElfDebugLink{std::string(name), crc};
            }
            return std::nullopt;
        }

        struct ParsedSections
        {
            std::vector<ElfSection> sections;
            std::vector<Elf64_Shdr> rawHeaders;
            std::string shstrtab;
        };

        ParsedSections readSections(const ElfReader & read, const Elf64_Ehdr & header)
        {
            std::vector<Elf64_Shdr> headers;
            uint64_t namesIndex = 0;
            if(!readRawSectionHeaders(read, header, headers, &namesIndex))
                return {};

            const Elf64_Shdr & names = headers[namesIndex];
            if(names.sh_type != SHT_STRTAB || names.sh_size == 0 || names.sh_size > kMaxNameTable)
                return {};
            std::string table(names.sh_size, '\0');
            if(!read(names.sh_offset, table.data(), table.size()) || table.back() != '\0')
                return {};

            std::vector<ElfSection> sections;
            size_t nameBytes = 0;
            for(const auto & section : headers)
            {
                if(!(section.sh_flags & SHF_ALLOC) || section.sh_size == 0)
                    continue;
                if(section.sh_addr + section.sh_size < section.sh_addr)
                    return {};
                // .tbss takes no address space in the image.
                if((section.sh_flags & SHF_TLS) && section.sh_type == SHT_NOBITS)
                    continue;
                if(section.sh_name >= table.size())
                    return {};
                const char* name = table.c_str() + section.sh_name;
                // lld's .relro_padding only pads RELRO out to a page.
                if(section.sh_type == SHT_NOBITS && std::strcmp(name, ".relro_padding") == 0)
                    continue;
                const size_t room = std::min(kMaxNameBytes - nameBytes, table.size() - section.sh_name - 1);
                const auto* nameEnd = static_cast<const char*>(std::memchr(name, '\0', room + 1));
                if(!nameEnd)
                    return {};
                nameBytes += static_cast<size_t>(nameEnd - name);
                sections.push_back({std::string(name, nameEnd), section.sh_addr, section.sh_size, section.sh_flags});
            }
            std::sort(sections.begin(), sections.end(), [](const ElfSection & a, const ElfSection & b)
            {
                return a.addr < b.addr;
            });
            return {std::move(sections), std::move(headers), std::move(table)};
        }
    }

    std::optional<ElfImage> ElfImage::Parse(const ElfReader & read, const Parts parts)
    {
        Elf64_Ehdr header{};
        if(!read(0, &header, sizeof(header)))
            return std::nullopt;
        if(!isValidElfHeader(header))
            return std::nullopt;
        if(header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum == 0 || header.e_phnum > kMaxProgramHeaders)
            return std::nullopt;

        std::vector<Elf64_Phdr> programs(header.e_phnum);
        if(!read(header.e_phoff, programs.data(), programs.size() * sizeof(Elf64_Phdr)))
            return std::nullopt;

        ElfImage image;
        image.mType = header.e_type;
        const auto* headerBytes = reinterpret_cast<const std::byte*>(&header);
        const auto* programBytes = reinterpret_cast<const std::byte*>(programs.data());
        image.mHeaderBytes.assign(headerBytes, headerBytes + sizeof(header));
        image.mHeaderBytes.insert(image.mHeaderBytes.end(), programBytes, programBytes + programs.size() * sizeof(Elf64_Phdr));
        for(const auto & program : programs)
        {
            if(program.p_type == PT_DYNAMIC)
            {
                image.mDynamicVaddr = program.p_vaddr;
                image.mDynamicSize = program.p_memsz != 0 ? program.p_memsz : program.p_filesz;
                image.mHasDynamic = true;
                continue;
            }
            if(program.p_type != PT_LOAD)
                continue;
            const ElfSegment segment{program.p_vaddr, program.p_memsz, program.p_offset, program.p_filesz, program.p_flags};
            if(segment.End() < segment.vaddr || segment.offset + segment.filesz < segment.offset)
                return std::nullopt;
            image.mSegments.push_back(segment);
        }
        if(parts == Parts::HeadersAndSections || parts == Parts::HeadersSectionsAndSymbols)
        {
            auto parsed = readSections(read, header);
            image.mSections = std::move(parsed.sections);
            if(parts == Parts::HeadersSectionsAndSymbols)
            {
                if(!parsed.rawHeaders.empty())
                {
                    image.mSymbols = ElfSymbolTable::ParseFromSections(read, parsed.rawHeaders, parsed.shstrtab);
                    image.mBuildId = readBuildIdFromSections(read, parsed.rawHeaders);
                    image.mDebugLink = parseDebugLink(read, parsed.rawHeaders, parsed.shstrtab);
                }
                else if(image.mHasDynamic)
                {
                    image.mSymbols = ElfSymbolTable::ParseFromDynamic(read, image.mDynamicVaddr, image.mDynamicSize,
                                     0, image.mSegments, false);
                }
                if(image.mBuildId.empty())
                    image.mBuildId = readBuildIdFromPrograms(read, programs, image.mSegments, false, 0);
            }
        }
        return image;
    }

    std::string ElfImage::ReadBuildId(const ElfReader & read)
    {
        Elf64_Ehdr header{};
        if(!read(0, &header, sizeof(header)) || !isValidElfHeader(header))
            return {};

        std::vector<Elf64_Shdr> shdrs;
        if(readRawSectionHeaders(read, header, shdrs))
        {
            if(std::string id = readBuildIdFromSections(read, shdrs); !id.empty())
                return id;
        }
        if(header.e_phentsize == sizeof(Elf64_Phdr) && header.e_phnum > 0 && header.e_phnum <= kMaxProgramHeaders)
        {
            std::vector<Elf64_Phdr> programs(header.e_phnum);
            if(read(header.e_phoff, programs.data(), programs.size() * sizeof(Elf64_Phdr)))
                return readBuildIdFromPrograms(read, programs, {}, false, 0);
        }
        return {};
    }

    bool ElfImage::IsCompatibleDebugElf(const ElfReader & debugRead) const
    {
        Elf64_Ehdr header{};
        return debugRead(0, &header, sizeof(header)) &&
               isValidElfHeader(header) &&
               header.e_type == mType &&
               header.e_shoff != 0 &&
               header.e_shentsize == sizeof(Elf64_Shdr);
    }

    bool ElfImage::MergeSeparateDebugSymbols(const ElfReader & debugRead)
    {
        Elf64_Ehdr header{};
        if(!debugRead(0, &header, sizeof(header)) || !isValidElfHeader(header) || header.e_type != mType)
            return false;

        std::vector<Elf64_Shdr> shdrs;
        if(!readRawSectionHeaders(debugRead, header, shdrs))
            return false;
        return mSymbols.MergeSymtabFromSections(debugRead, shdrs);
    }

    std::string ElfImage::ReadBuildIdFromTraceeMemory(const pid_t pid, const uint64_t bias, const ElfImage & headers)
    {
        if(pid <= 0 || headers.mHeaderBytes.size() <= sizeof(Elf64_Ehdr))
            return {};

        const ElfReader read = [pid](const uint64_t addr, void* buffer, const size_t size)
        {
            if(size == 0 || addr > std::numeric_limits<uint64_t>::max() - size)
                return false;
            return ReadTraceeMemory(pid, addr, buffer, size) == static_cast<ssize_t>(size);
        };

        const size_t phBytes = headers.mHeaderBytes.size() - sizeof(Elf64_Ehdr);
        const size_t phCount = phBytes / sizeof(Elf64_Phdr);
        std::vector<Elf64_Phdr> programs(phCount);
        std::memcpy(programs.data(), headers.mHeaderBytes.data() + sizeof(Elf64_Ehdr), phCount * sizeof(Elf64_Phdr));
        return readBuildIdFromPrograms(read, programs, headers.mSegments, true, bias);
    }

    std::optional<ElfImage> ElfImage::ParseFromTraceeMemory(const pid_t pid, const uint64_t bias, const ElfImage & headers)
    {
        if(pid <= 0)
            return std::nullopt;

        const ElfReader read = [pid](const uint64_t addr, void* buffer, const size_t size)
        {
            if(size == 0 || addr > std::numeric_limits<uint64_t>::max() - size)
                return false;
            return ReadTraceeMemory(pid, addr, buffer, size) == static_cast<ssize_t>(size);
        };

        ElfSymbolTable symbols;
        if(headers.mHasDynamic)
        {
            symbols = ElfSymbolTable::ParseFromDynamic(
                          read, headers.mDynamicVaddr, headers.mDynamicSize,
                          bias, headers.mSegments, true);
        }

        std::string buildId = ReadBuildIdFromTraceeMemory(pid, bias, headers);

        if(symbols.Empty() && buildId.empty())
            return std::nullopt;

        ElfImage image;
        image.mType = headers.mType;
        image.mSegments = headers.mSegments;
        image.mHeaderBytes = headers.mHeaderBytes;
        image.mDynamicVaddr = headers.mDynamicVaddr;
        image.mDynamicSize = headers.mDynamicSize;
        image.mHasDynamic = headers.mHasDynamic;
        image.mSymbols = std::move(symbols);
        image.mBuildId = std::move(buildId);
        return image;
    }

    std::optional<uint64_t> ElfImage::LoadBias(const uint64_t mappingStart, const uint64_t mappingOffset) const
    {
        for(const auto & segment : mSegments)
        {
            if(PageFloor(segment.offset) != mappingOffset)
                continue;
            const uint64_t bias = mappingStart - PageFloor(segment.vaddr);
            if(mType == ET_EXEC && bias != 0)
                return std::nullopt;
            return bias;
        }
        return std::nullopt;
    }

    uint64_t ElfImage::End() const
    {
        uint64_t end = 0;
        for(const auto & segment : mSegments)
            end = std::max(end, segment.End());
        return end;
    }
}
