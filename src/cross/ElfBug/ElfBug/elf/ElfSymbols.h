#pragma once

#include <elf.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ElfBug
{
    struct ElfSegment;
    struct ElfSection;

    using ElfReader = std::function<bool(uint64_t offset, void* buffer, size_t size)>;

    enum class ElfSymbolKind : uint8_t
    {
        Function,
        Object,
        PltStub,
        Import,
        Other,
    };

    inline bool IsSyntheticSymbolKind(const ElfSymbolKind kind)
    {
        return kind == ElfSymbolKind::PltStub || kind == ElfSymbolKind::Import;
    }

    struct ElfSymbol
    {
        uint64_t vaddr = 0;         // link-time VA; runtime VA = module.bias + vaddr
        uint64_t size = 0;          // st_size (GOT slot = 8; PLT stub = stub size)
        uint32_t nameOffset = 0;    // offset of raw (unprefixed, mangled) name in ElfSymbolTable::mNames
        uint32_t nameLen = 0;
        ElfSymbolKind kind = ElfSymbolKind::Other;
        uint8_t binding = 0;        // STB_LOCAL / STB_GLOBAL / STB_WEAK / STB_GNU_UNIQUE
        bool fromSymtab = false;    // true = .symtab, false = .dynsym or synthetic
        bool hiddenVersion = false; // SHT_GNU_versym bit 15 (VERSYM_HIDDEN)
    };

    struct ElfSymbolMatch
    {
        const ElfSymbol* symbol = nullptr;
        uint64_t offset = 0;
    };

    // Demangles an Itanium ABI C++ symbol name (_Z...), preserving GCC clone suffixes (.cold, .part.0, etc.).
    // Returns the original name if not mangled or demangling fails.
    [[nodiscard]] std::string DemangleSymbol(std::string_view rawName);

    // Formats a raw symbol name for display (demangles first when undecorate is true, then prepends JMP.& or &).
    [[nodiscard]] std::string FormatSymbolName(std::string_view rawName, ElfSymbolKind kind, bool undecorate);

    class ElfSymbolTable
    {
    public:
        static ElfSymbolTable ParseFromSections(const ElfReader & read,
                                                const std::vector<Elf64_Shdr> & shdrs,
                                                const std::string & shstrtab);

        // Fallback for binaries without section headers (e_shoff == 0) or tracee-memory-only modules.
        // When inMemory is true, read takes virtual addresses in tracee memory; otherwise it takes file offsets.
        static ElfSymbolTable ParseFromDynamic(const ElfReader & read,
                                               uint64_t dynamicVaddr,
                                               uint64_t dynamicSize,
                                               uint64_t bias,
                                               const std::vector<ElfSegment> & segments,
                                               bool inMemory);

        [[nodiscard]] bool Empty() const { return mSymbols.empty(); }
        [[nodiscard]] bool HasSymtab() const { return mHasSymtab; }
        [[nodiscard]] size_t Count() const { return mSymbols.size(); }
        [[nodiscard]] const std::vector<ElfSymbol> & All() const { return mSymbols; }

        // Merges SHT_SYMTAB symbols from a separate .debug file while preserving existing
        // .dynsym version flags and synthetic PLT/GOT entries from the main image.
        bool MergeSymtabFromSections(const ElfReader & read,
                                     const std::vector<Elf64_Shdr> & shdrs);

        [[nodiscard]] std::string_view NameOf(const ElfSymbol & sym) const
        {
            return {mNames.data() + sym.nameOffset, sym.nameLen};
        }

        [[nodiscard]] std::optional<ElfSymbolMatch> FindByAddress(uint64_t vaddr,
                bool exactOnly,
                const std::vector<ElfSection> & sections,
                const std::vector<ElfSegment> & segments) const;

        // Searches raw names first, then demangled names. Prefers defined, default-version, higher-binding symbols.
        [[nodiscard]] const ElfSymbol* FindByName(std::string_view name,
                std::optional<ElfSymbolKind> requiredKind = std::nullopt) const;

    private:
        struct PendingIrelative
        {
            uint64_t gotVaddr = 0;
            uint64_t resolverVaddr = 0;
            uint64_t pltVaddr = 0;
            uint64_t pltSize = 0;
        };

        struct Builder;
        void finalize();

        std::vector<ElfSymbol> mSymbols;
        // One canonical index into mSymbols per unique vaddr, strictly sorted by vaddr.
        std::vector<uint32_t> mCanonical;
        std::string mNames;
        std::vector<PendingIrelative> mPendingIrelatives;
        bool mHasSymtab = false;
    };
}
