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

        struct ParsedSections
        {
            std::vector<ElfSection> sections;
            std::vector<Elf64_Shdr> rawHeaders;
            std::string shstrtab;
        };

        ParsedSections readSections(const ElfReader & read, const Elf64_Ehdr & header)
        {
            if(header.e_shoff == 0 || header.e_shentsize != sizeof(Elf64_Shdr))
                return {};

            uint64_t count = header.e_shnum;
            uint64_t namesIndex = header.e_shstrndx;
            if(count == 0 || namesIndex == SHN_XINDEX)
            {
                Elf64_Shdr first{};
                if(!read(header.e_shoff, &first, sizeof(first)))
                    return {};
                if(count == 0)
                    count = first.sh_size;
                if(namesIndex == SHN_XINDEX)
                    namesIndex = first.sh_link;
            }
            if(count == 0 || count > kMaxSectionTable / sizeof(Elf64_Shdr) || namesIndex >= count)
                return {};

            std::vector<Elf64_Shdr> headers(count);
            if(!read(header.e_shoff, headers.data(), headers.size() * sizeof(Elf64_Shdr)))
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
        if(std::memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 || header.e_ident[EI_CLASS] != ELFCLASS64 ||
                header.e_ident[EI_DATA] != ELFDATA2LSB || header.e_machine != EM_X86_64 ||
                (header.e_type != ET_EXEC && header.e_type != ET_DYN))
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
                    image.mSymbols = ElfSymbolTable::ParseFromSections(read, parsed.rawHeaders, parsed.shstrtab);
                else if(image.mHasDynamic)
                    image.mSymbols = ElfSymbolTable::ParseFromDynamic(read, image.mDynamicVaddr, image.mDynamicSize,
                                     0, image.mSegments, false);
            }
        }
        return image;
    }

    std::optional<ElfImage> ElfImage::ParseFromTraceeMemory(const pid_t pid, const uint64_t bias, const ElfImage & headers)
    {
        if(pid <= 0 || !headers.mHasDynamic)
            return std::nullopt;

        const ElfReader read = [pid](const uint64_t addr, void* buffer, const size_t size)
        {
            if(size == 0 || addr > std::numeric_limits<uint64_t>::max() - size)
                return false;
            return ReadTraceeMemory(pid, addr, buffer, size) == static_cast<ssize_t>(size);
        };
        ElfSymbolTable symbols = ElfSymbolTable::ParseFromDynamic(
                                     read, headers.mDynamicVaddr, headers.mDynamicSize,
                                     bias, headers.mSegments, true);
        if(symbols.Empty())
            return std::nullopt;

        ElfImage image;
        image.mType = headers.mType;
        image.mSegments = headers.mSegments;
        image.mHeaderBytes = headers.mHeaderBytes;
        image.mDynamicVaddr = headers.mDynamicVaddr;
        image.mDynamicSize = headers.mDynamicSize;
        image.mHasDynamic = headers.mHasDynamic;
        image.mSymbols = std::move(symbols);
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
