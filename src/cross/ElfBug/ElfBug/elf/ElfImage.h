#pragma once

#include <ElfBug/elf/ElfSymbols.h>
#include <sys/types.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ElfBug
{
    constexpr uint64_t kPageSize = 0x1000;

    inline uint64_t PageFloor(const uint64_t value)
    {
        return value & ~(kPageSize - 1);
    }

    inline uint64_t PageCeil(const uint64_t value)
    {
        return PageFloor(value + kPageSize - 1);
    }

    struct ElfSegment
    {
        uint64_t vaddr = 0;
        uint64_t memsz = 0;
        uint64_t offset = 0;
        uint64_t filesz = 0;
        uint32_t flags = 0;

        [[nodiscard]] uint64_t End() const { return vaddr + std::max(memsz, filesz); }
    };

    struct ElfSection
    {
        std::string name;
        uint64_t addr = 0;
        uint64_t size = 0;
        uint64_t flags = 0;
    };

    struct ElfDebugLink
    {
        std::string filename;
        uint32_t crc32 = 0;
    };

    class ElfImage
    {
    public:
        enum class Parts
        {
            Headers,
            HeadersAndSections,
            HeadersSectionsAndSymbols,
        };

        static std::optional<ElfImage> Parse(const ElfReader & read, Parts parts);
        static std::optional<ElfImage> ParseFromTraceeMemory(pid_t pid, uint64_t bias, const ElfImage & headers);
        static std::string ReadBuildId(const ElfReader & read);
        static std::string ReadBuildIdFromTraceeMemory(pid_t pid, uint64_t bias, const ElfImage & headers);

        [[nodiscard]] bool IsCompatibleDebugElf(const ElfReader & debugRead) const;
        bool MergeSeparateDebugSymbols(const ElfReader & debugRead);

        [[nodiscard]] const std::vector<ElfSegment> & Segments() const { return mSegments; }
        [[nodiscard]] const std::vector<ElfSection> & Sections() const { return mSections; }
        [[nodiscard]] const ElfSymbolTable & Symbols() const { return mSymbols; }
        [[nodiscard]] const std::string & BuildId() const { return mBuildId; }
        [[nodiscard]] const std::optional<ElfDebugLink> & DebugLink() const { return mDebugLink; }
        [[nodiscard]] bool HasSymtab() const { return mSymbols.HasSymtab(); }
        [[nodiscard]] bool HasDynamic() const { return mHasDynamic; }
        [[nodiscard]] std::span<const std::byte> HeaderBytes() const { return mHeaderBytes; }
        [[nodiscard]] bool SameHeaders(const ElfImage & other) const { return mHeaderBytes == other.mHeaderBytes; }
        [[nodiscard]] std::optional<uint64_t> LoadBias(uint64_t mappingStart, uint64_t mappingOffset) const;
        [[nodiscard]] uint64_t End() const;

    private:
        uint16_t mType = 0;
        uint64_t mDynamicVaddr = 0;
        uint64_t mDynamicSize = 0;
        bool mHasDynamic = false;
        std::vector<ElfSegment> mSegments;
        std::vector<ElfSection> mSections;
        std::vector<std::byte> mHeaderBytes;
        ElfSymbolTable mSymbols;
        std::string mBuildId;
        std::optional<ElfDebugLink> mDebugLink;
    };
}
