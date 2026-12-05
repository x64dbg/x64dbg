#include "ApiSession.h"
#include <ElfBug/elf/ElfImage.h>
#include <ElfBug/elf/ElfImageCache.h>
#include <ElfBug/elf/ElfSymbols.h>
#include <ElfBug/process/MemoryMap.h>
#include <elf.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
    using namespace ElfBug;
    using namespace ElfBug::test;

    template<typename T>
    T ReadAt(const std::vector<std::byte> & bytes, const size_t offset)
    {
        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    }

    template<typename T>
    void WriteAt(std::vector<std::byte> & bytes, const size_t offset, const T & value)
    {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    }

    template<typename T>
    std::optional<T> TryRead(const ApiSession & s, const uint64_t address)
    {
        T value{};
        if(!ElfBugMemRead(s.dbg, address, &value, sizeof(value)))
            return std::nullopt;
        return value;
    }

    template<typename T>
    T Read(const ApiSession & s, const uint64_t address)
    {
        const auto value = TryRead<T>(s, address);
        REQUIRE(value.has_value());
        return *value;
    }

    void RunSymbolsTargetToReady(ApiSession & s)
    {
        REQUIRE(s.Started());
        REQUIRE(s.WaitForSystemBreakpoint());
        const uint64_t readyAddr = s.Symbol("sym_ready");
        REQUIRE(ElfBugContinue(s.dbg));
        REQUIRE(WaitUntil([&] { return TryRead<int>(s, readyAddr).value_or(0) == 1; }));
        REQUIRE(s.Pause());
    }

    // Runs mem_map_target until its worker has published, then pauses it.
    void RunMemMapToParked(ApiSession & s)
    {
        REQUIRE(s.Started());
        REQUIRE(s.WaitForSystemBreakpoint());
        const uint64_t workerTid = s.Symbol("mm_worker_tid");
        REQUIRE(ElfBugContinue(s.dbg));
        REQUIRE(WaitUntil([&] { return TryRead<int>(s, workerTid).value_or(0) != 0; }));
        REQUIRE(s.Pause());
    }

    void RequestMemMap(ApiSession & s, const std::string & name, const int value = 1)
    {
        const uint64_t flag = s.Symbol(name);
        REQUIRE(ElfBugMemWrite(s.dbg, flag, &value, sizeof(value)));
        REQUIRE(ElfBugContinue(s.dbg));
        REQUIRE(WaitUntil([&] { return TryRead<int>(s, flag).value_or(value) != value; }));
        REQUIRE(Read<int>(s, flag) == value + 1);
    }

    std::vector<std::byte> BuildSyntheticElfWithSpecialSymbols()
    {
        // Minimal 64-bit ELF with:
        // [0] SHT_NULL
        // [1] .shstrtab
        // [2] .text (SHF_ALLOC | SHF_EXECINSTR)
        // [3] .debug_info (non-SHF_ALLOC)
        // [4] .tdata (SHF_ALLOC | SHF_TLS)
        // [5] .strtab
        // [6] .symtab (with SHN_XINDEX, SHN_ABS, SHN_COMMON, STT_TLS, non-SHF_ALLOC,
        //              duplicate versioned symbols, unsized/sized alias pair, C++ edge cases)
        // [7] .symtab_shndx (SHT_SYMTAB_SHNDX)
        // [8] .dynstr
        // [9] .dynsym (versioned pair at same vaddr + undefined pltgot_target)
        // [10] .gnu.version (SHT_GNU_versym)
        // [11] .rela.dyn (SHF_ALLOC R_X86_64_GLOB_DAT for pltgot_target at 0x1180)
        // [12] .plt.got (SHF_ALLOC | SHF_EXECINSTR 8-byte jmp [rip+disp] stub at 0x1100)
        std::vector<std::byte> buf(0x4000, std::byte{0});

        static constexpr char kShstrtab[] =
            "\0.shstrtab\0.text\0.debug_info\0.tdata\0.strtab\0.symtab\0.symtab_shndx\0"
            ".dynstr\0.dynsym\0.gnu.version\0.rela.dyn\0.plt.got";
        const std::string shstrtab(kShstrtab, sizeof(kShstrtab));
        auto shNameOff = [&](const std::string & name) -> uint32_t
        {
            const std::string needle = std::string("\0", 1) + name + std::string("\0", 1);
            const size_t pos = shstrtab.find(needle);
            REQUIRE(pos != std::string::npos);
            return static_cast<uint32_t>(pos + 1);
        };

        std::string strtab(1, '\0');
        auto addStr = [](std::string & tab, const std::string & s) -> uint32_t
        {
            const auto off = static_cast<uint32_t>(tab.size());
            tab.append(s);
            tab.push_back('\0');
            return off;
        };

        const uint32_t sXindex = addStr(strtab, "sym_xindex_fn");
        const uint32_t sAbs = addStr(strtab, "sym_abs_const");
        const uint32_t sCommon = addStr(strtab, "sym_common_var");
        const uint32_t sTls = addStr(strtab, "sym_tls_obj");
        const uint32_t sNonAlloc = addStr(strtab, "sym_non_alloc");
        const uint32_t sUnique = addStr(strtab, "sym_unique_obj");
        const uint32_t sWeak = addStr(strtab, "sym_weak_obj");
        const uint32_t sOld = addStr(strtab, "old");
        const uint32_t sDefault = addStr(strtab, "default_versioned_fn");
        const uint32_t sAliasUnsized = addStr(strtab, "sym_alias_unsized");
        const uint32_t sAliasSized = addStr(strtab, "sym_alias_sized");
        const uint32_t sThunk = addStr(strtab, "_ZThn8_N6sym_ns6Widget7ComputeEi");
        const uint32_t sConvOp = addStr(strtab, "_ZNK6sym_ns6WidgetcvyEv");
        const uint32_t sVtable = addStr(strtab, "_ZTVN6sym_ns6WidgetE");

        std::vector<Elf64_Sym> syms(15);
        std::vector<uint32_t> shndxExt(15, 0);

        // [1] SHN_XINDEX -> section 2 (.text)
        syms[1].st_name = sXindex;
        syms[1].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[1].st_shndx = SHN_XINDEX;
        syms[1].st_value = 0x1000;
        syms[1].st_size = 0x20;
        shndxExt[1] = 2;

        // [2] SHN_ABS -> must be skipped
        syms[2].st_name = sAbs;
        syms[2].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_NOTYPE);
        syms[2].st_shndx = SHN_ABS;
        syms[2].st_value = 0x1000;

        // [3] SHN_COMMON -> must be skipped
        syms[3].st_name = sCommon;
        syms[3].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_OBJECT);
        syms[3].st_shndx = SHN_COMMON;
        syms[3].st_value = 0x1000;

        // [4] .tdata (SHF_TLS) -> must be skipped
        syms[4].st_name = sTls;
        syms[4].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_OBJECT);
        syms[4].st_shndx = 4;
        syms[4].st_value = 0x1000;

        // [5] .debug_info (non-SHF_ALLOC) -> must be skipped
        syms[5].st_name = sNonAlloc;
        syms[5].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_NOTYPE);
        syms[5].st_shndx = 3;
        syms[5].st_value = 0x1000;

        // [6] STB_GNU_UNIQUE vs [7] STB_WEAK at same vaddr 0x1040 -> unique must win
        syms[6].st_name = sUnique;
        syms[6].st_info = ELF64_ST_INFO(STB_GNU_UNIQUE, STT_OBJECT);
        syms[6].st_shndx = 2;
        syms[6].st_value = 0x1040;
        syms[6].st_size = 8;

        syms[7].st_name = sWeak;
        syms[7].st_info = ELF64_ST_INFO(STB_WEAK, STT_OBJECT);
        syms[7].st_shndx = 2;
        syms[7].st_value = 0x1040;
        syms[7].st_size = 8;

        // [8] & [9] Present in BOTH .symtab and .dynsym: .symtab must NOT clobber .dynsym's VERSYM_HIDDEN!
        syms[8].st_name = sOld;
        syms[8].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[8].st_shndx = 2;
        syms[8].st_value = 0x1080;
        syms[8].st_size = 0x10;

        syms[9].st_name = sDefault;
        syms[9].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[9].st_shndx = 2;
        syms[9].st_value = 0x1080;
        syms[9].st_size = 0x10;

        // [10] & [11] Global unsized alias + local sized impl at 0x10B0 -> canonical inherits size 0x18.
        syms[10].st_name = sAliasUnsized;
        syms[10].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[10].st_shndx = 2;
        syms[10].st_value = 0x10B0;
        syms[10].st_size = 0;

        syms[11].st_name = sAliasSized;
        syms[11].st_info = ELF64_ST_INFO(STB_LOCAL, STT_FUNC);
        syms[11].st_shndx = 2;
        syms[11].st_value = 0x10B0;
        syms[11].st_size = 0x18;

        // [12..14] C++ special demangled symbols (thunk, multi-word conversion op, vtable).
        syms[12].st_name = sThunk;
        syms[12].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[12].st_shndx = 2;
        syms[12].st_value = 0x10D0;
        syms[12].st_size = 8;

        syms[13].st_name = sConvOp;
        syms[13].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[13].st_shndx = 2;
        syms[13].st_value = 0x10E0;
        syms[13].st_size = 8;

        syms[14].st_name = sVtable;
        syms[14].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_OBJECT);
        syms[14].st_shndx = 2;
        syms[14].st_value = 0x10F0;
        syms[14].st_size = 8;

        // .dynsym + .gnu.version: hidden short name vs default longer name at 0x1080, plus undefined pltgot_target.
        std::string dynstr(1, '\0');
        const uint32_t dHidden = addStr(dynstr, "old");
        const uint32_t dDefault = addStr(dynstr, "default_versioned_fn");
        const uint32_t dPltGot = addStr(dynstr, "pltgot_target");

        std::vector<Elf64_Sym> dynsyms(4);
        std::vector<uint16_t> versyms = {0, static_cast<uint16_t>(0x8000 | 2), 3, 0};

        dynsyms[1].st_name = dHidden;
        dynsyms[1].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        dynsyms[1].st_shndx = 2;
        dynsyms[1].st_value = 0x1080;
        dynsyms[1].st_size = 0x10;

        dynsyms[2].st_name = dDefault;
        dynsyms[2].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        dynsyms[2].st_shndx = 2;
        dynsyms[2].st_value = 0x1080;
        dynsyms[2].st_size = 0x10;

        dynsyms[3].st_name = dPltGot;
        dynsyms[3].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        dynsyms[3].st_shndx = SHN_UNDEF;

        Elf64_Rela pltGotRela{};
        pltGotRela.r_offset = 0x1180;
        pltGotRela.r_info = ELF64_R_INFO(3, R_X86_64_GLOB_DAT);

        // .plt.got at 0x1100: ff 25 7a 00 00 00 (jmp qword ptr [rip+0x7a] -> 0x1106 + 0x7a = 0x1180) + 66 90 (nop)
        const uint8_t pltGotCode[8] = {0xFF, 0x25, 0x7A, 0x00, 0x00, 0x00, 0x66, 0x90};

        const size_t phoff = sizeof(Elf64_Ehdr);
        const size_t shstrOff = 0x400;
        const size_t strOff = 0x600;
        const size_t symOff = 0x800;
        const size_t shndxOff = 0xC00;
        const size_t dynstrOff = 0xE00;
        const size_t dynsymOff = 0x1000;
        const size_t pltGotOff = 0x1100;
        const size_t versymOff = 0x1200;
        const size_t relaOff = 0x1240;
        const size_t shoff = 0x2000;

        std::memcpy(buf.data() + shstrOff, shstrtab.data(), shstrtab.size());
        std::memcpy(buf.data() + strOff, strtab.data(), strtab.size());
        std::memcpy(buf.data() + symOff, syms.data(), syms.size() * sizeof(Elf64_Sym));
        std::memcpy(buf.data() + shndxOff, shndxExt.data(), shndxExt.size() * sizeof(uint32_t));
        std::memcpy(buf.data() + dynstrOff, dynstr.data(), dynstr.size());
        std::memcpy(buf.data() + dynsymOff, dynsyms.data(), dynsyms.size() * sizeof(Elf64_Sym));
        std::memcpy(buf.data() + pltGotOff, pltGotCode, sizeof(pltGotCode));
        std::memcpy(buf.data() + versymOff, versyms.data(), versyms.size() * sizeof(uint16_t));
        std::memcpy(buf.data() + relaOff, &pltGotRela, sizeof(pltGotRela));

        Elf64_Ehdr ehdr{};
        std::memcpy(ehdr.e_ident, ELFMAG, SELFMAG);
        ehdr.e_ident[EI_CLASS] = ELFCLASS64;
        ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
        ehdr.e_ident[EI_VERSION] = EV_CURRENT;
        ehdr.e_type = ET_DYN;
        ehdr.e_machine = EM_X86_64;
        ehdr.e_version = EV_CURRENT;
        ehdr.e_phoff = phoff;
        ehdr.e_shoff = shoff;
        ehdr.e_ehsize = sizeof(Elf64_Ehdr);
        ehdr.e_phentsize = sizeof(Elf64_Phdr);
        ehdr.e_phnum = 1;
        ehdr.e_shentsize = sizeof(Elf64_Shdr);
        ehdr.e_shnum = 13;
        ehdr.e_shstrndx = 1;
        WriteAt(buf, 0, ehdr);

        Elf64_Phdr phdr{};
        phdr.p_type = PT_LOAD;
        phdr.p_flags = PF_R | PF_X;
        phdr.p_offset = 0;
        phdr.p_vaddr = 0;
        phdr.p_filesz = 0x2000;
        phdr.p_memsz = 0x2000;
        phdr.p_align = 0x1000;
        WriteAt(buf, phoff, phdr);

        std::vector<Elf64_Shdr> shdrs(13);
        shdrs[1].sh_name = shNameOff(".shstrtab");
        shdrs[1].sh_type = SHT_STRTAB;
        shdrs[1].sh_offset = shstrOff;
        shdrs[1].sh_size = shstrtab.size();

        shdrs[2].sh_name = shNameOff(".text");
        shdrs[2].sh_type = SHT_PROGBITS;
        shdrs[2].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
        shdrs[2].sh_addr = 0x1000;
        shdrs[2].sh_offset = 0x1000;
        shdrs[2].sh_size = 0x100;

        shdrs[3].sh_name = shNameOff(".debug_info");
        shdrs[3].sh_type = SHT_PROGBITS;
        shdrs[3].sh_flags = 0;
        shdrs[3].sh_addr = 0;
        shdrs[3].sh_offset = 0x1200;
        shdrs[3].sh_size = 0x10;

        shdrs[4].sh_name = shNameOff(".tdata");
        shdrs[4].sh_type = SHT_PROGBITS;
        shdrs[4].sh_flags = SHF_ALLOC | SHF_WRITE | SHF_TLS;
        shdrs[4].sh_addr = 0x1000;
        shdrs[4].sh_offset = 0x1200;
        shdrs[4].sh_size = 0x10;

        shdrs[5].sh_name = shNameOff(".strtab");
        shdrs[5].sh_type = SHT_STRTAB;
        shdrs[5].sh_offset = strOff;
        shdrs[5].sh_size = strtab.size();

        shdrs[6].sh_name = shNameOff(".symtab");
        shdrs[6].sh_type = SHT_SYMTAB;
        shdrs[6].sh_link = 5;
        shdrs[6].sh_offset = symOff;
        shdrs[6].sh_size = syms.size() * sizeof(Elf64_Sym);
        shdrs[6].sh_entsize = sizeof(Elf64_Sym);

        shdrs[7].sh_name = shNameOff(".symtab_shndx");
        shdrs[7].sh_type = SHT_SYMTAB_SHNDX;
        shdrs[7].sh_link = 6;
        shdrs[7].sh_offset = shndxOff;
        shdrs[7].sh_size = shndxExt.size() * sizeof(uint32_t);
        shdrs[7].sh_entsize = sizeof(uint32_t);

        shdrs[8].sh_name = shNameOff(".dynstr");
        shdrs[8].sh_type = SHT_STRTAB;
        shdrs[8].sh_offset = dynstrOff;
        shdrs[8].sh_size = dynstr.size();

        shdrs[9].sh_name = shNameOff(".dynsym");
        shdrs[9].sh_type = SHT_DYNSYM;
        shdrs[9].sh_link = 8;
        shdrs[9].sh_offset = dynsymOff;
        shdrs[9].sh_size = dynsyms.size() * sizeof(Elf64_Sym);
        shdrs[9].sh_entsize = sizeof(Elf64_Sym);

        shdrs[10].sh_name = shNameOff(".gnu.version");
        shdrs[10].sh_type = SHT_GNU_versym;
        shdrs[10].sh_link = 9;
        shdrs[10].sh_offset = versymOff;
        shdrs[10].sh_size = versyms.size() * sizeof(uint16_t);
        shdrs[10].sh_entsize = sizeof(uint16_t);

        shdrs[11].sh_name = shNameOff(".rela.dyn");
        shdrs[11].sh_type = SHT_RELA;
        shdrs[11].sh_flags = SHF_ALLOC;
        shdrs[11].sh_link = 9;
        shdrs[11].sh_addr = relaOff;
        shdrs[11].sh_offset = relaOff;
        shdrs[11].sh_size = sizeof(Elf64_Rela);
        shdrs[11].sh_entsize = sizeof(Elf64_Rela);

        shdrs[12].sh_name = shNameOff(".plt.got");
        shdrs[12].sh_type = SHT_PROGBITS;
        shdrs[12].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
        shdrs[12].sh_addr = pltGotOff;
        shdrs[12].sh_offset = pltGotOff;
        shdrs[12].sh_size = sizeof(pltGotCode);

        std::memcpy(buf.data() + shoff, shdrs.data(), shdrs.size() * sizeof(Elf64_Shdr));
        return buf;
    }
}

TEST_CASE("DemangleSymbol and FormatSymbolName handle C++, clone suffixes, PLT/GOT, and bad input", "[symbols]")
{
    REQUIRE(DemangleSymbol("printf") == "printf");
    REQUIRE(DemangleSymbol("_start") == "_start");
    REQUIRE(DemangleSymbol("_Znwm") == "operator new(unsigned long)");
    REQUIRE(DemangleSymbol("_ZNK6sym_ns6Widget7ComputeEi") == "sym_ns::Widget::Compute(int) const");
    REQUIRE(DemangleSymbol("_ZNK6sym_ns6Widget7ComputeEi.cold") == "sym_ns::Widget::Compute(int) const.cold");
    REQUIRE(DemangleSymbol("_ZNK6sym_ns6Widget7ComputeEi.part.0") == "sym_ns::Widget::Compute(int) const.part.0");
    REQUIRE(DemangleSymbol("_ZNK6sym_ns6Widget7ComputeEi.constprop.0") == "sym_ns::Widget::Compute(int) const.constprop.0");
    REQUIRE(DemangleSymbol("_ZNK6sym_ns6Widget7ComputeEi.isra.0") == "sym_ns::Widget::Compute(int) const.isra.0");
    REQUIRE(DemangleSymbol("_ZNK6sym_ns6Widget7ComputeEi.lto_priv.0") == "sym_ns::Widget::Compute(int) const.lto_priv.0");
    REQUIRE(DemangleSymbol("_ZNK6sym_ns6Widget7ComputeEi.llvm.42") == "sym_ns::Widget::Compute(int) const.llvm.42");

    // Corrupt and oversized inputs safely return the original string.
    REQUIRE(DemangleSymbol("_Z999not_valid") == "_Z999not_valid");
    const std::string huge = "_Z" + std::string(5000, 'a');
    REQUIRE(DemangleSymbol(huge) == huge);

    // Demangling runs before prepending JMP.& / &.
    REQUIRE(FormatSymbolName("_Znwm", ElfSymbolKind::PltStub, true) == "JMP.&operator new(unsigned long)");
    REQUIRE(FormatSymbolName("_Znwm", ElfSymbolKind::PltStub, false) == "JMP.&_Znwm");
    REQUIRE(FormatSymbolName("_Znwm", ElfSymbolKind::Import, true) == "&operator new(unsigned long)");
    REQUIRE(FormatSymbolName("_Znwm", ElfSymbolKind::Import, false) == "&_Znwm");
    REQUIRE(FormatSymbolName("puts", ElfSymbolKind::PltStub, true) == "JMP.&puts");
    REQUIRE(FormatSymbolName("puts", ElfSymbolKind::Function, true) == "puts");
}

TEST_CASE("ElfSymbolTable filters special sections, resolves SHN_XINDEX, and prioritizes default versions and bindings", "[symbols]")
{
    const auto bytes = BuildSyntheticElfWithSpecialSymbols();
    const auto image = ParseBytes(bytes, ElfImage::Parts::HeadersSectionsAndSymbols);
    REQUIRE(image.has_value());
    const ElfSymbolTable & syms = image->Symbols();

    // SHN_XINDEX resolved into .text.
    const auto xindex = syms.FindByAddress(0x1000, true, image->Sections(), image->Segments());
    REQUIRE(xindex.has_value());
    REQUIRE(syms.NameOf(*xindex->symbol) == "sym_xindex_fn");
    REQUIRE(xindex->offset == 0);

    // SHN_ABS, SHN_COMMON, SHF_TLS, and non-SHF_ALLOC are all excluded.
    REQUIRE(syms.FindByName("sym_abs_const") == nullptr);
    REQUIRE(syms.FindByName("sym_common_var") == nullptr);
    REQUIRE(syms.FindByName("sym_tls_obj") == nullptr);
    REQUIRE(syms.FindByName("sym_non_alloc") == nullptr);

    // STB_GNU_UNIQUE beats STB_WEAK at the same vaddr.
    const auto uniq = syms.FindByAddress(0x1040, true, image->Sections(), image->Segments());
    REQUIRE(uniq.has_value());
    REQUIRE(syms.NameOf(*uniq->symbol) == "sym_unique_obj");
    REQUIRE(syms.FindByName("sym_weak_obj") != nullptr);

    // Default symbol version beats VERSYM_HIDDEN even when both symbols also exist in .symtab!
    const auto ver = syms.FindByAddress(0x1080, true, image->Sections(), image->Segments());
    REQUIRE(ver.has_value());
    REQUIRE(syms.NameOf(*ver->symbol) == "default_versioned_fn");
    REQUIRE(syms.FindByName("old") != nullptr);

    // Unsized canonical alias inherits size from non-canonical sized alias at same vaddr.
    const auto aliasEnclosing = syms.FindByAddress(0x10B8, false, image->Sections(), image->Segments());
    REQUIRE(aliasEnclosing.has_value());
    REQUIRE(syms.NameOf(*aliasEnclosing->symbol) == "sym_alias_unsized");
    REQUIRE(aliasEnclosing->offset == 8);

    // .plt.got stub + R_X86_64_GLOB_DAT GOT slot resolve cleanly.
    const ElfSymbol* pltGotStub = syms.FindByName("pltgot_target", ElfSymbolKind::PltStub);
    const ElfSymbol* pltGotImport = syms.FindByName("pltgot_target", ElfSymbolKind::Import);
    REQUIRE(pltGotStub != nullptr);
    REQUIRE(pltGotStub->vaddr == 0x1100);
    REQUIRE(pltGotStub->size == 6);
    REQUIRE(pltGotImport != nullptr);
    REQUIRE(pltGotImport->vaddr == 0x1180);

    // C++ special demangled lookups: thunk does not masquerade as the underlying method,
    // while exact thunk, multi-word conversion operator, and vtable all resolve.
    REQUIRE(syms.FindByName("sym_ns::Widget::Compute(int)") == nullptr);
    REQUIRE(syms.FindByName("non-virtual thunk to sym_ns::Widget::Compute(int)") != nullptr);
    REQUIRE(syms.FindByName("sym_ns::Widget::operator unsigned long long() const") != nullptr);
    REQUIRE(syms.FindByName("vtable for sym_ns::Widget") != nullptr);
}

TEST_CASE("ElfImage parses .symtab, excludes STT_TLS, breaks alias ties, and handles PLT/GOT variants", "[symbols]")
{
    SECTION("unstripped PIE has .symtab locals, C++, aliases, no TLS, and IFUNC")
    {
        const auto image = ParseBytes(ReadFileBytes(FIXTURE("symbols_target")), ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(image.has_value());
        const ElfSymbolTable & syms = image->Symbols();
        REQUIRE_FALSE(syms.Empty());

        REQUIRE(syms.FindByName("main") != nullptr);
        REQUIRE(syms.FindByName("sym_c_func") != nullptr);
        REQUIRE(syms.FindByName("sym_global_int") != nullptr);
        REQUIRE(syms.FindByName("sym_global_buf") != nullptr);
        REQUIRE(syms.FindByName("_start") != nullptr);
        REQUIRE(syms.FindByName("sym_ns::Widget::Compute(int) const") != nullptr);
        REQUIRE(syms.FindByName("sym_ns::Widget::Compute") != nullptr);
        REQUIRE(syms.FindByName("sym_ns::TemplateAdd<int, long>(int, long)") != nullptr);

        // Local static function from .symtab (anonymous namespace, demangled match).
        REQUIRE(syms.FindByName("(anonymous namespace)::sym_static_local(int)") != nullptr);

        // STT_TLS symbol is excluded.
        REQUIRE(syms.FindByName("sym_tls_var") == nullptr);

        // Canonical alias tie-breaking: global beats weak and __GI_ internal alias.
        const ElfSymbol* alias = syms.FindByName("sym_alias_target");
        REQUIRE(alias != nullptr);
        REQUIRE(syms.FindByName("sym_alias_weak") != nullptr);
        REQUIRE(syms.FindByName("__GI_sym_alias_target") != nullptr);
        const auto canonical = syms.FindByAddress(alias->vaddr, true, image->Sections(), image->Segments());
        REQUIRE(canonical.has_value());
        REQUIRE(syms.NameOf(*canonical->symbol) == "sym_alias_target");

        // R_X86_64_IRELATIVE IFUNC GOT slot & .iplt stub resolve to the canonical IFUNC name.
        const ElfSymbol* ifuncGot = syms.FindByName("sym_ifunc_call", ElfSymbolKind::Import);
        REQUIRE(ifuncGot != nullptr);
        const ElfSymbol* ifuncPlt = syms.FindByName("sym_ifunc_call", ElfSymbolKind::PltStub);
        REQUIRE(ifuncPlt != nullptr);
    }

    SECTION("PLT and GOT synthesis covers default CET, classic .plt, -Wl,-z,now .plt.got, and non-PIE")
    {
        for(const std::string name : {"symbols_target", "symbols_no_cet", "symbols_bind_now", "symbols_nopie"})
        {
            CAPTURE(name);
            const auto image = ParseBytes(ReadFileBytes(FIXTURE(name)), ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(image.has_value());
            const ElfSymbolTable & syms = image->Symbols();

            const ElfSymbol* putsPlt = syms.FindByName("puts", ElfSymbolKind::PltStub);
            const ElfSymbol* putsGot = syms.FindByName("puts", ElfSymbolKind::Import);
            REQUIRE(putsPlt != nullptr);
            REQUIRE(putsGot != nullptr);
            REQUIRE(putsPlt->size > 0);
            REQUIRE(putsGot->size == sizeof(uint64_t));

            const auto pltMatch = syms.FindByAddress(putsPlt->vaddr, true, image->Sections(), image->Segments());
            REQUIRE(pltMatch.has_value());
            REQUIRE(FormatSymbolName(syms.NameOf(*pltMatch->symbol), pltMatch->symbol->kind, true) == "JMP.&puts");

            // C++ operator new PLT stub demangles cleanly.
            const ElfSymbol* newPlt = syms.FindByName("_Znwm", ElfSymbolKind::PltStub);
            REQUIRE(newPlt != nullptr);
            REQUIRE(FormatSymbolName(syms.NameOf(*newPlt), newPlt->kind, true) == "JMP.&operator new(unsigned long)");

            if(name == "symbols_bind_now")
            {
                // CET + bind-now emits .plt.sec with ENDBR64 prefix; stub starts at ENDBR64 (4 + 6/7 bytes).
                REQUIRE(HasSection(*image, ".plt.sec"));
                REQUIRE(putsPlt->size >= 10);
                const auto pltSec = std::find_if(image->Sections().begin(), image->Sections().end(),
                [](const ElfSection & s) { return s.name == ".plt.sec"; });
                REQUIRE(pltSec != image->Sections().end());
                REQUIRE(putsPlt->vaddr >= pltSec->addr);
                REQUIRE(putsPlt->vaddr < pltSec->addr + pltSec->size);
            }
            else if(name == "symbols_no_cet")
            {
                // Classic .plt without CET spans jmp [rip+got] (6) + push N (5) + jmp PLT0 (5) = 16 bytes.
                REQUIRE_FALSE(HasSection(*image, ".plt.sec"));
                REQUIRE(putsPlt->size == 16);
                const auto lazyMatch = syms.FindByAddress(putsPlt->vaddr + 6, false, image->Sections(), image->Segments());
                REQUIRE(lazyMatch.has_value());
                REQUIRE(syms.NameOf(*lazyMatch->symbol) == "puts");
                REQUIRE(lazyMatch->symbol->kind == ElfSymbolKind::PltStub);
                REQUIRE(lazyMatch->offset == 6);
            }
        }
    }

    SECTION("-fno-plt emits R_X86_64_GLOB_DAT GOT imports")
    {
        const auto image = ParseBytes(ReadFileBytes(FIXTURE("symbols_no_plt")), ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(image.has_value());
        const ElfSymbolTable & syms = image->Symbols();
        REQUIRE(syms.FindByName("puts", ElfSymbolKind::Import) != nullptr);
        REQUIRE(syms.FindByName("_Znwm", ElfSymbolKind::Import) != nullptr);
    }
}

TEST_CASE("ElfImage falls back cleanly from stripped or corrupt .symtab to .dynsym and PT_DYNAMIC", "[symbols]")
{
    auto bytes = ReadFileBytes(FIXTURE("symbols_target"));
    const auto ehdr = ReadAt<Elf64_Ehdr>(bytes, 0);

    SECTION("stripped .symtab falls back to .dynsym + PLT/GOT")
    {
        for(uint16_t i = 0; i < ehdr.e_shnum; ++i)
        {
            const size_t off = ehdr.e_shoff + i * sizeof(Elf64_Shdr);
            auto shdr = ReadAt<Elf64_Shdr>(bytes, off);
            if(shdr.sh_type == SHT_SYMTAB)
            {
                shdr.sh_type = SHT_NULL;
                WriteAt(bytes, off, shdr);
            }
        }
        const auto image = ParseBytes(bytes, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(image.has_value());
        REQUIRE(image->Symbols().FindByName("puts", ElfSymbolKind::PltStub) != nullptr);
        REQUIRE(image->Symbols().FindByName("puts", ElfSymbolKind::Import) != nullptr);
        REQUIRE(image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") == nullptr);
    }

    SECTION("oversized corrupt .symtab still parses .dynsym")
    {
        for(uint16_t i = 0; i < ehdr.e_shnum; ++i)
        {
            const size_t off = ehdr.e_shoff + i * sizeof(Elf64_Shdr);
            auto shdr = ReadAt<Elf64_Shdr>(bytes, off);
            if(shdr.sh_type == SHT_SYMTAB)
            {
                shdr.sh_size = 128ull * 1024 * 1024;
                WriteAt(bytes, off, shdr);
            }
        }
        const auto image = ParseBytes(bytes, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(image.has_value());
        REQUIRE(image->Symbols().FindByName("puts", ElfSymbolKind::Import) != nullptr);
    }

    SECTION("section-header-stripped binary (e_shoff == 0) parses via PT_DYNAMIC")
    {
        auto stripped = bytes;
        auto header = ReadAt<Elf64_Ehdr>(stripped, 0);
        header.e_shoff = 0;
        header.e_shnum = 0;
        header.e_shstrndx = 0;
        WriteAt(stripped, 0, header);

        const auto image = ParseBytes(stripped, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(image.has_value());
        REQUIRE(image->HasDynamic());
        REQUIRE(image->Sections().empty());
        // Even with zero exported symbols (all-zero DT_GNU_HASH buckets), GOT imports resolve!
        REQUIRE(image->Symbols().FindByName("puts", ElfSymbolKind::Import) != nullptr);
        REQUIRE(image->Symbols().FindByName("_Znwm", ElfSymbolKind::Import) != nullptr);
    }

    SECTION("malformed DT_HASH, DT_GNU_HASH, and corrupt relocations are handled defensively")
    {
        // Use libmm_gap.so (has exported symbol mm_gap_code in DT_GNU_HASH) stripped of section headers.
        auto gapBytes = ReadFileBytes(FIXTURE("libmm_gap.so"));
        auto gapEhdr = ReadAt<Elf64_Ehdr>(gapBytes, 0);
        gapEhdr.e_shoff = 0;
        gapEhdr.e_shnum = 0;
        gapEhdr.e_shstrndx = 0;
        WriteAt(gapBytes, 0, gapEhdr);

        // Locate PT_DYNAMIC and DT_GNU_HASH / DT_RELA file offsets.
        uint64_t dynOff = 0;
        uint64_t dynSize = 0;
        for(uint16_t i = 0; i < gapEhdr.e_phnum; ++i)
        {
            const auto ph = ReadAt<Elf64_Phdr>(gapBytes, gapEhdr.e_phoff + i * sizeof(Elf64_Phdr));
            if(ph.p_type == PT_DYNAMIC)
            {
                dynOff = ph.p_offset;
                dynSize = ph.p_filesz;
            }
        }
        REQUIRE(dynOff != 0);

        uint64_t gnuHashVaddr = 0;
        uint64_t relaVaddr = 0;
        for(size_t off = dynOff; off + sizeof(Elf64_Dyn) <= dynOff + dynSize; off += sizeof(Elf64_Dyn))
        {
            const auto dyn = ReadAt<Elf64_Dyn>(gapBytes, off);
            if(dyn.d_tag == DT_NULL)
                break;
            if(dyn.d_tag == DT_GNU_HASH)
                gnuHashVaddr = dyn.d_un.d_ptr;
            else if(dyn.d_tag == DT_RELA)
                relaVaddr = dyn.d_un.d_ptr;
        }
        REQUIRE(gnuHashVaddr != 0);

        // Baseline: section-header-stripped libmm_gap.so resolves mm_gap_code.
        const auto baseImg = ParseBytes(gapBytes, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(baseImg.has_value());
        REQUIRE(baseImg->Symbols().FindByName("mm_gap_code") != nullptr);

        // 1. Corrupt DT_GNU_HASH symoffset/maxBucket = UINT32_MAX must not wrap or OOM.
        {
            auto badGnu = gapBytes;
            const uint32_t badHdr[4] = {1, 0xFFFFFFFFu, 1, 0};
            std::memcpy(badGnu.data() + gnuHashVaddr, badHdr, sizeof(badHdr));
            const auto img = ParseBytes(badGnu, ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->Symbols().FindByName("mm_gap_code") == nullptr);
        }

        // 2. Unterminated DT_GNU_HASH chain (terminator bit 0 cleared) must be rejected.
        {
            auto unterminated = gapBytes;
            uint32_t hdr[4] = {};
            std::memcpy(hdr, unterminated.data() + gnuHashVaddr, sizeof(hdr));
            const size_t chainsOff = gnuHashVaddr + sizeof(hdr) +
                                     static_cast<size_t>(hdr[2]) * sizeof(uint64_t) +
                                     static_cast<size_t>(hdr[0]) * sizeof(uint32_t);
            for(size_t pos = chainsOff; pos + sizeof(uint32_t) <= unterminated.size(); pos += sizeof(uint32_t))
            {
                auto word = ReadAt<uint32_t>(unterminated, pos);
                word &= ~1u;
                WriteAt(unterminated, pos, word);
            }
            const auto img = ParseBytes(unterminated, ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->Symbols().FindByName("mm_gap_code") == nullptr);
        }

        // 3. Single corrupt relocation r_sym = 0xFFFFFF must NOT destroy valid DT_GNU_HASH symbols.
        if(relaVaddr != 0)
        {
            auto badReloc = gapBytes;
            auto rela = ReadAt<Elf64_Rela>(badReloc, relaVaddr);
            rela.r_info = ELF64_R_INFO(0xFFFFFFu, R_X86_64_GLOB_DAT);
            WriteAt(badReloc, relaVaddr, rela);
            const auto img = ParseBytes(badReloc, ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->Symbols().FindByName("mm_gap_code") != nullptr);
        }
    }
}

TEST_CASE("C API resolves symbols in two waves, formats C++/PLT/enclosing labels, and truncates safely", "[symbols][api]")
{
    ApiSession s(FIXTURE("symbols_target"));
    RunSymbolsTargetToReady(s);

    // Wave 1: user modules only.
    REQUIRE(ElfBugHasPendingImages(s.dbg, true));
    REQUIRE(ElfBugResolveImages(s.dbg, true));
    REQUIRE_FALSE(ElfBugHasPendingImages(s.dbg, true));
    REQUIRE(ElfBugHasPendingImages(s.dbg, false));

    // User symbols are available right after wave 1.
    const uint64_t cFuncAddr = s.Symbol("sym_c_func");
    uint64_t resolved = 0;
    REQUIRE(ElfBugResolveSymbol(s.dbg, "sym_c_func", &resolved));
    REQUIRE(resolved == cFuncAddr);
    REQUIRE(ElfBugResolveSymbol(s.dbg, "symbols_target:sym_c_func", &resolved));
    REQUIRE(resolved == cFuncAddr);
    REQUIRE(ElfBugResolveSymbol(s.dbg, "symbols_target.sym_c_func", &resolved));
    REQUIRE(resolved == cFuncAddr);

    // Wave 2: remaining system libraries (libc, libstdc++, ld-linux).
    REQUIRE(ElfBugResolveImages(s.dbg, false));
    REQUIRE_FALSE(ElfBugHasPendingImages(s.dbg, false));
    REQUIRE_FALSE(ElfBugResolveImages(s.dbg, false));

    // Exact and enclosing address resolution.
    ElfBugSymbolInfo info = {};
    REQUIRE(ElfBugResolveAddress(s.dbg, cFuncAddr, true, true, &info));
    REQUIRE(info.address == cFuncAddr);
    REQUIRE(info.offset == 0);
    REQUIRE(info.kind == ElfBugSymbol_Function);
    REQUIRE(std::string(info.name) == "sym_c_func");
    REQUIRE(std::string(info.decorated_name) == "sym_c_func");
    REQUIRE(std::string(info.module_name) == "symbols_target");

    REQUIRE_FALSE(ElfBugResolveAddress(s.dbg, cFuncAddr + 4, true, true, &info));
    REQUIRE(ElfBugResolveAddress(s.dbg, cFuncAddr + 4, false, true, &info));
    REQUIRE(info.address == cFuncAddr);
    REQUIRE(info.offset == 4);
    REQUIRE(std::string(info.name) == "sym_c_func");

    // Nested inner labels (sized and unsized) and enclosing parent walk.
    const uint64_t outerAddr = s.Symbol("sym_outer_func");
    const uint64_t innerAddr = Read<uintptr_t>(s, s.Symbol("sym_outer_inner_addr"));
    const uint64_t afterInnerAddr = Read<uintptr_t>(s, s.Symbol("sym_outer_after_inner_addr"));
    const uint64_t unsizedInnerAddr = Read<uintptr_t>(s, s.Symbol("sym_outer_unsized_inner_addr"));
    const uint64_t unsizedAsmAddr = Read<uintptr_t>(s, s.Symbol("sym_unsized_asm_addr"));
    REQUIRE(ElfBugResolveAddress(s.dbg, innerAddr, true, true, &info));
    REQUIRE(std::string(info.name) == "sym_inner_label");
    REQUIRE(ElfBugResolveAddress(s.dbg, afterInnerAddr, false, true, &info));
    REQUIRE(std::string(info.name) == "sym_outer_func");
    REQUIRE(info.address == outerAddr);
    REQUIRE(info.offset == afterInnerAddr - outerAddr);

    // Unsized inner label resolves exact at its start, but defers to the enclosing sized parent past +0.
    REQUIRE(ElfBugResolveAddress(s.dbg, unsizedInnerAddr, true, true, &info));
    REQUIRE(std::string(info.name) == "sym_unsized_inner");
    REQUIRE(ElfBugResolveAddress(s.dbg, unsizedInnerAddr + 1, false, true, &info));
    REQUIRE(std::string(info.name) == "sym_outer_func");
    REQUIRE(info.address == outerAddr);
    REQUIRE(info.offset == (unsizedInnerAddr + 1) - outerAddr);

    // Top-level unsized executable function still resolves +2 within .text.
    REQUIRE(ElfBugResolveAddress(s.dbg, unsizedAsmAddr + 2, false, true, &info));
    REQUIRE(std::string(info.name) == "sym_unsized_asm");
    REQUIRE(info.offset == 2);

    // C++ demangling toggle and forward lookup (full signature, parameterless stem, [abi:cxx11], global template).
    const uint64_t widgetAddr = Read<uintptr_t>(s, s.Symbol("sym_widget_fn_addr"));
    REQUIRE(ElfBugResolveAddress(s.dbg, widgetAddr, true, true, &info));
    REQUIRE(std::string(info.name) == "sym_ns::Widget::Compute(int) const");
    REQUIRE(std::string(info.decorated_name) == "_ZNK6sym_ns6Widget7ComputeEi");

    REQUIRE(ElfBugResolveAddress(s.dbg, widgetAddr, true, false, &info));
    REQUIRE(std::string(info.name) == "_ZNK6sym_ns6Widget7ComputeEi");

    REQUIRE(ElfBugResolveSymbol(s.dbg, "sym_ns::Widget::Compute(int) const", &resolved));
    REQUIRE(resolved == widgetAddr);
    REQUIRE(ElfBugResolveSymbol(s.dbg, "sym_ns::Widget::Compute", &resolved));
    REQUIRE(resolved == widgetAddr);

    // [abi:cxx11] round-trip (single ':' inside brackets must not trigger module:symbol split).
    const uint64_t abiTaggedAddr = Read<uintptr_t>(s, s.Symbol("sym_abi_tagged_addr"));
    REQUIRE(ElfBugResolveAddress(s.dbg, abiTaggedAddr, true, true, &info));
    REQUIRE(std::string(info.name).find("[abi:cxx11]") != std::string::npos);
    REQUIRE(ElfBugResolveSymbol(s.dbg, info.name, &resolved));
    REQUIRE(resolved == abiTaggedAddr);
    REQUIRE(ElfBugResolveSymbol(s.dbg, ("symbols_target:" + std::string(info.name)).c_str(), &resolved));
    REQUIRE(resolved == abiTaggedAddr);

    // Global-namespace template round-trip (with return type, without return type, and parameterless stem).
    const uint64_t globalTplAddr = Read<uintptr_t>(s, s.Symbol("sym_global_tpl_addr"));
    REQUIRE(ElfBugResolveAddress(s.dbg, globalTplAddr, true, true, &info));
    REQUIRE(ElfBugResolveSymbol(s.dbg, info.name, &resolved));
    REQUIRE(resolved == globalTplAddr);
    REQUIRE(ElfBugResolveSymbol(s.dbg, "sym_global_template<int, long>(int, long)", &resolved));
    REQUIRE(resolved == globalTplAddr);
    REQUIRE(ElfBugResolveSymbol(s.dbg, "sym_global_template<int, long>", &resolved));
    REQUIRE(resolved == globalTplAddr);

    // Very long C++ template name (> 256 bytes) still returns true and truncates cleanly.
    const uint64_t longFnAddr = Read<uintptr_t>(s, s.Symbol("sym_long_fn_addr"));
    REQUIRE(ElfBugResolveAddress(s.dbg, longFnAddr, true, true, &info));
    REQUIRE(std::strlen(info.name) == ELFBUG_SYMBOL_NAME_SIZE - 1);
    REQUIRE(std::string(info.name).starts_with("sym_ns::LongTemplateSymbol("));

    // Module base and party lookups across stem, short, and full names.
    uint64_t exeBase = 0;
    uint64_t libcBase = 0;
    uint64_t libcBaseShort = 0;
    uint64_t libcBaseFull = 0;
    uint64_t vdsoBase = 0;
    REQUIRE(ElfBugModBaseFromName(s.dbg, "symbols_target", &exeBase));
    REQUIRE(ElfBugModBaseFromName(s.dbg, "libc", &libcBase));
    REQUIRE(ElfBugModBaseFromName(s.dbg, "libc.6", &libcBaseShort));
    REQUIRE(ElfBugModBaseFromName(s.dbg, "libc.so.6", &libcBaseFull));
    REQUIRE(libcBase == libcBaseShort);
    REQUIRE(libcBase == libcBaseFull);
    REQUIRE(ElfBugModBaseFromName(s.dbg, "[vdso]", &vdsoBase));

    ElfBugParty party = ElfBugParty_System;
    REQUIRE(ElfBugModPartyFromAddr(s.dbg, cFuncAddr, &party));
    REQUIRE(party == ElfBugParty_User);
    REQUIRE(ElfBugModPartyFromAddr(s.dbg, libcBase, &party));
    REQUIRE(party == ElfBugParty_System);
    REQUIRE(ElfBugModPartyFromAddr(s.dbg, vdsoBase, &party));
    REQUIRE(party == ElfBugParty_System);

    // Cross-module reverse lookup: bare "puts" resolves to defined libc function, JMP.&puts to exe PLT stub.
    uint64_t libcPuts = 0;
    uint64_t libcPutsShort = 0;
    uint64_t libcPutsFull = 0;
    uint64_t libcPutsDot = 0;
    uint64_t barePuts = 0;
    uint64_t pltPuts = 0;
    uint64_t gotPuts = 0;
    REQUIRE(ElfBugResolveSymbol(s.dbg, "libc:puts", &libcPuts));
    REQUIRE(ElfBugResolveSymbol(s.dbg, "libc.6:puts", &libcPutsShort));
    REQUIRE(ElfBugResolveSymbol(s.dbg, "libc.so.6:puts", &libcPutsFull));
    REQUIRE(ElfBugResolveSymbol(s.dbg, "libc.puts", &libcPutsDot));
    REQUIRE(ElfBugResolveSymbol(s.dbg, "puts", &barePuts));
    REQUIRE(libcPuts == libcPutsShort);
    REQUIRE(libcPuts == libcPutsFull);
    REQUIRE(libcPuts == libcPutsDot);
    REQUIRE(barePuts == libcPuts);

    REQUIRE(ElfBugResolveSymbol(s.dbg, "JMP.&puts", &pltPuts));
    REQUIRE(ElfBugResolveSymbol(s.dbg, "&puts", &gotPuts));
    uint64_t pltModBase = 0;
    REQUIRE(ElfBugModBaseFromAddr(s.dbg, pltPuts, &pltModBase));
    REQUIRE(pltModBase == exeBase);
    REQUIRE(pltPuts != libcPuts);
    REQUIRE(gotPuts != pltPuts);

    // [vdso] symbols are resolved straight from tracee memory without disk I/O.
    const auto vdsoSyms = ElfBugModuleSymbolList(s.dbg, vdsoBase, true);
    REQUIRE_FALSE(vdsoSyms.empty());
    REQUIRE(ElfBugResolveAddress(s.dbg, vdsoSyms.front().address, true, true, &info));
    REQUIRE(std::string(info.module_name) == "[vdso]");
    uint64_t vdsoLookup = 0;
    REQUIRE(ElfBugResolveSymbol(s.dbg, ("[vdso]:" + std::string(vdsoSyms.front().decorated_name)).c_str(), &vdsoLookup));
    REQUIRE(vdsoLookup == vdsoSyms.front().address);

    // Module list and symbol enumeration count-only + partial buffer checks.
    const auto modules = ElfBugModuleList(s.dbg);
    REQUIRE(modules.size() >= 3);
    REQUIRE(ElfBugGetModuleList(s.dbg, nullptr, 0) == modules.size());
    ElfBugModuleInfo oneMod[2] = {};
    oneMod[1].base = 0xbeef;
    REQUIRE(ElfBugGetModuleList(s.dbg, oneMod, 1) == modules.size());
    REQUIRE(oneMod[0].base == modules[0].base);
    REQUIRE(oneMod[1].base == 0xbeef);

    const uint32_t exeSymCount = ElfBugGetModuleSymbols(s.dbg, exeBase, true, nullptr, 0);
    REQUIRE(exeSymCount > 10);
    const auto exeSyms = ElfBugModuleSymbolList(s.dbg, exeBase, true);
    REQUIRE(exeSyms.size() == exeSymCount);
    ElfBugModuleSymbol oneSym[2] = {};
    oneSym[1].address = 0xdead;
    REQUIRE(ElfBugGetModuleSymbols(s.dbg, exeBase, true, oneSym, 1) == exeSymCount);
    REQUIRE(oneSym[0].address == exeSyms[0].address);
    REQUIRE(oneSym[1].address == 0xdead);

    // Unknown symbol returns false.
    REQUIRE_FALSE(ElfBugResolveSymbol(s.dbg, "definitely_does_not_exist_xyz", &resolved));
}

TEST_CASE("C API resolves symbols from tracee memory for section-header-stripped and deleted binaries", "[symbols][api]")
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(ELFBUG_TESTS_TARGETS_DIR) / ("elfbug_shless_" + std::to_string(getpid()));
    const RemoveOnExit cleanup{dir};
    fs::create_directories(dir);
    const fs::path target = dir / "shless_target";

    auto bytes = ReadFileBytes(FIXTURE("symbols_target"));
    auto header = ReadAt<Elf64_Ehdr>(bytes, 0);
    header.e_shoff = 0;
    header.e_shnum = 0;
    header.e_shstrndx = 0;
    WriteAt(bytes, 0, header);
    {
        std::ofstream out(target, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    fs::permissions(target, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec);

    ApiSession s(target.string());
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    // Pre-relocation stop: section-header-stripped executable resolves via PT_DYNAMIC.
    REQUIRE(ElfBugResolveImages(s.dbg, true));
    uint64_t gotPuts = 0;
    REQUIRE(ElfBugResolveSymbol(s.dbg, "&puts", &gotPuts));
    REQUIRE(gotPuts != 0);

    // Delete from disk and run past ld.so relocation; verify tracee-memory PT_DYNAMIC fallback post-relocation.
    fs::remove(target);
    // Use symbols_target's link-time offset + current base (same layout since only shdr header fields were zeroed).
    uint64_t exeBase = 0;
    REQUIRE(ElfBugModBaseFromName(s.dbg, "shless_target", &exeBase));
    const auto origImg = ParseBytes(ReadFileBytes(FIXTURE("symbols_target")), ElfImage::Parts::HeadersSectionsAndSymbols);
    REQUIRE(origImg.has_value());
    const ElfSymbol* readySym = origImg->Symbols().FindByName("sym_ready");
    REQUIRE(readySym != nullptr);
    const uint64_t readyAddr = exeBase + readySym->vaddr;

    REQUIRE(ElfBugContinue(s.dbg));
    REQUIRE(WaitUntil([&] { return TryRead<int>(s, readyAddr).value_or(0) == 1; }));
    REQUIRE(s.Pause());

    // Read headers from tracee memory and exercise ParseFromTraceeMemory post-relocation (glibc relocated d_ptr).
    const pid_t pid = ElfBugGetPid(s.dbg);
    const ElfReader memRead = [pid, exeBase](const uint64_t off, void* out, const size_t size)
    {
        return ReadTraceeMemory(pid, exeBase + off, out, size) == static_cast<ssize_t>(size);
    };
    const auto headers = ElfImage::Parse(memRead, ElfImage::Parts::Headers);
    REQUIRE(headers.has_value());
    REQUIRE(headers->HasDynamic());
    const auto memImg = ElfImage::ParseFromTraceeMemory(pid, exeBase, *headers);
    REQUIRE(memImg.has_value());
    REQUIRE(memImg->BuildId() == origImg->BuildId());
    REQUIRE(memImg->Symbols().FindByName("puts", ElfSymbolKind::Import) != nullptr);
    REQUIRE(memImg->Symbols().FindByName("_Znwm", ElfSymbolKind::Import) != nullptr);
}

TEST_CASE("ElfImageCache resolves symbols from tracee memory when a dlopen library is deleted or replaced on disk", "[symbols][api]")
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(ELFBUG_TESTS_TARGETS_DIR) / ("elfbug_deleted_so_" + std::to_string(getpid()));
    const RemoveOnExit cleanup{dir};
    fs::create_directories(dir);
    const fs::path target = dir / "mem_map_target";
    const fs::path library = dir / "libmm_gap.so";
    fs::copy_file(FIXTURE("mem_map_target"), target, fs::copy_options::overwrite_existing);

    const auto origBytes = ReadFileBytes(FIXTURE("libmm_gap.so"));
    const auto origImg = ParseBytes(origBytes, ElfImage::Parts::HeadersSectionsAndSymbols);
    REQUIRE(origImg.has_value());
    const ElfSymbol* origCodeSym = origImg->Symbols().FindByName("mm_gap_code");
    REQUIRE(origCodeSym != nullptr);
    const uint64_t origCodeVaddr = origCodeSym->vaddr;

    auto writeBytes = [](const fs::path & path, const std::vector<std::byte> & bytes)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        REQUIRE(out.good());
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        REQUIRE(out.good());
    };

    auto mutateBuildId = [](std::vector<std::byte> & bytes, const bool clearNote)
    {
        const auto ehdr = ReadAt<Elf64_Ehdr>(bytes, 0);
        bool touched = false;
        for(uint16_t i = 0; i < ehdr.e_shnum; ++i)
        {
            const auto shdr = ReadAt<Elf64_Shdr>(bytes, ehdr.e_shoff + i * sizeof(Elf64_Shdr));
            if(shdr.sh_type != SHT_NOTE || shdr.sh_size < sizeof(Elf64_Nhdr) + 8)
                continue;
            auto nhdr = ReadAt<Elf64_Nhdr>(bytes, shdr.sh_offset);
            if(nhdr.n_type != NT_GNU_BUILD_ID || nhdr.n_namesz != 4)
                continue;
            if(clearNote)
            {
                nhdr.n_type = 0;
                WriteAt(bytes, shdr.sh_offset, nhdr);
            }
            else
            {
                bytes[shdr.sh_offset + sizeof(Elf64_Nhdr) + 4] ^= std::byte{0xFF};
            }
            touched = true;
            break;
        }
        REQUIRE(touched);
    };

    auto shiftSymbol = [](std::vector<std::byte> & bytes, const std::string_view name, const uint64_t delta)
    {
        const auto ehdr = ReadAt<Elf64_Ehdr>(bytes, 0);
        size_t shifted = 0;
        for(uint16_t i = 0; i < ehdr.e_shnum; ++i)
        {
            const auto shdr = ReadAt<Elf64_Shdr>(bytes, ehdr.e_shoff + i * sizeof(Elf64_Shdr));
            if((shdr.sh_type != SHT_SYMTAB && shdr.sh_type != SHT_DYNSYM) ||
                    shdr.sh_entsize != sizeof(Elf64_Sym) || shdr.sh_link >= ehdr.e_shnum)
                continue;
            const auto strShdr = ReadAt<Elf64_Shdr>(bytes, ehdr.e_shoff + shdr.sh_link * sizeof(Elf64_Shdr));
            const size_t count = static_cast<size_t>(shdr.sh_size / sizeof(Elf64_Sym));
            for(size_t k = 1; k < count; ++k)
            {
                const size_t symOff = static_cast<size_t>(shdr.sh_offset) + k * sizeof(Elf64_Sym);
                auto sym = ReadAt<Elf64_Sym>(bytes, symOff);
                if(sym.st_name == 0 || sym.st_name >= strShdr.sh_size)
                    continue;
                const char* symName = reinterpret_cast<const char*>(bytes.data() + strShdr.sh_offset + sym.st_name);
                if(std::string_view(symName) == name)
                {
                    sym.st_value += delta;
                    WriteAt(bytes, symOff, sym);
                    ++shifted;
                }
            }
        }
        REQUIRE(shifted > 0);
    };

    auto loadAndExpectRealGapCode = [&](const std::function<void()> & tamperAfterLoad)
    {
        ApiSession s(target.string());
        RunMemMapToParked(s);
        RequestMemMap(s, "mm_load_gap", 1);
        REQUIRE(s.Pause());

        uint64_t gapBase = 0;
        REQUIRE(ElfBugModBaseFromName(s.dbg, "libmm_gap", &gapBase));
        const auto bias = origImg->LoadBias(gapBase, 0);
        REQUIRE(bias.has_value());
        const uint64_t expectedCode = *bias + origCodeVaddr;

        // Tamper on disk BEFORE symbol resolution so ElfImageCache must detect the mismatch and use tracee memory.
        tamperAfterLoad();

        REQUIRE(ElfBugResolveImages(s.dbg, true));
        uint64_t gapCode = 0;
        REQUIRE(ElfBugResolveSymbol(s.dbg, "mm_gap_code", &gapCode));
        REQUIRE(gapCode == expectedCode);
    };

    SECTION("deleted before symbol resolution")
    {
        writeBytes(library, origBytes);
        loadAndExpectRealGapCode([&] { fs::remove(library); });
    }
    SECTION("replaced with a different binary before symbol resolution")
    {
        writeBytes(library, origBytes);
        loadAndExpectRealGapCode([&]
        {
            fs::copy_file(FIXTURE("hello_elfbug"), dir / "impostor", fs::copy_options::overwrite_existing);
            fs::rename(dir / "impostor", library);
        });
    }
    SECTION("replaced with a same-layout binary with different build-id and shifted symbols")
    {
        writeBytes(library, origBytes);
        auto sameLayout = origBytes;
        mutateBuildId(sameLayout, false);
        shiftSymbol(sameLayout, "mm_gap_code", 0x40);
        const auto impImg = ParseBytes(sameLayout, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(impImg.has_value());
        REQUIRE(impImg->SameHeaders(*origImg));
        REQUIRE(impImg->BuildId() != origImg->BuildId());
        REQUIRE(impImg->Symbols().FindByName("mm_gap_code")->vaddr == origCodeVaddr + 0x40);

        loadAndExpectRealGapCode([&]
        {
            writeBytes(dir / "impostor", sameLayout);
            fs::rename(dir / "impostor", library);
        });
    }
    SECTION("replaced with a same-layout build-id-less binary with shifted symbols")
    {
        auto noBuildId = origBytes;
        mutateBuildId(noBuildId, true);
        const auto mappedImg = ParseBytes(noBuildId, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(mappedImg.has_value());
        REQUIRE(mappedImg->BuildId().empty());
        writeBytes(library, noBuildId);

        auto shiftedNoId = noBuildId;
        shiftSymbol(shiftedNoId, "mm_gap_code", 0x40);
        const auto impImg = ParseBytes(shiftedNoId, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(impImg.has_value());
        REQUIRE(impImg->SameHeaders(*mappedImg));
        REQUIRE(impImg->BuildId().empty());
        REQUIRE(impImg->Symbols().FindByName("mm_gap_code")->vaddr == origCodeVaddr + 0x40);

        loadAndExpectRealGapCode([&]
        {
            writeBytes(dir / "impostor", shiftedNoId);
            fs::rename(dir / "impostor", library);
        });
    }

    // Direct ElfImageCache check: mismatched disk headers with no mapped address (start == 0) returns nullptr.
    auto targetHeaders = ParseBytes(ReadFileBytes(FIXTURE("symbols_target")), ElfImage::Parts::Headers);
    REQUIRE(targetHeaders.has_value());
    ElfImageCache cache;
    const ImageRequest mismatch{{0, 12345}, FIXTURE("hello_elfbug"), 0, 0, false,
        std::make_shared<const ElfImage>(std::move(*targetHeaders)), 0};
    const auto loaded = cache.Load(getpid(), cache.Generation(), {mismatch});
    REQUIRE(loaded.size() == 1);
    REQUIRE_FALSE(loaded[0].image);
}

TEST_CASE("C API tracks symbols across dlopen and dlclose", "[symbols][api]")
{
    ApiSession s(FIXTURE("mem_map_target"));
    RunMemMapToParked(s);
    ElfBugResolveImages(s.dbg, false);

    uint64_t addr = 0;
    REQUIRE_FALSE(ElfBugResolveSymbol(s.dbg, "mm_gap_code", &addr));

    // dlopen libmm_gap.so
    RequestMemMap(s, "mm_load_gap", 1);
    REQUIRE(s.Pause());
    REQUIRE(ElfBugHasPendingImages(s.dbg, true));
    REQUIRE(ElfBugResolveImages(s.dbg, true));

    REQUIRE(ElfBugResolveSymbol(s.dbg, "mm_gap_code", &addr));
    REQUIRE(addr != 0);
    uint64_t qualified = 0;
    REQUIRE(ElfBugResolveSymbol(s.dbg, "libmm_gap:mm_gap_code", &qualified));
    REQUIRE(qualified == addr);

    ElfBugSymbolInfo info = {};
    REQUIRE(ElfBugResolveAddress(s.dbg, addr, true, true, &info));
    REQUIRE(std::string(info.name) == "mm_gap_code");
    REQUIRE(std::string(info.module_name) == "libmm_gap");

    // dlclose libmm_gap.so
    RequestMemMap(s, "mm_load_gap", 4);
    REQUIRE(s.Pause());
    REQUIRE_FALSE(ElfBugResolveSymbol(s.dbg, "mm_gap_code", &addr));
}

TEST_CASE("C API symbol functions handle null and inactive debuggers safely", "[symbols][api]")
{
    uint64_t addr = 0;
    ElfBugParty party = ElfBugParty_User;
    ElfBugSymbolInfo info = {};

    REQUIRE_FALSE(ElfBugHasPendingImages(nullptr, false));
    REQUIRE_FALSE(ElfBugResolveImages(nullptr, false));
    REQUIRE_FALSE(ElfBugModBaseFromName(nullptr, "libc", &addr));
    REQUIRE_FALSE(ElfBugModPartyFromAddr(nullptr, 0x1000, &party));
    REQUIRE_FALSE(ElfBugResolveAddress(nullptr, 0x1000, true, true, &info));
    REQUIRE_FALSE(ElfBugResolveSymbol(nullptr, "main", &addr));
    REQUIRE(ElfBugGetModuleList(nullptr, nullptr, 0) == 0);
    REQUIRE(ElfBugGetModuleSymbols(nullptr, 0x1000, true, nullptr, 0) == 0);

    ElfBugDebugger* idle = ElfBugCreate(nullptr);
    REQUIRE(idle != nullptr);
    REQUIRE_FALSE(ElfBugHasPendingImages(idle, false));
    REQUIRE_FALSE(ElfBugResolveImages(idle, false));
    REQUIRE_FALSE(ElfBugModBaseFromName(idle, nullptr, &addr));
    REQUIRE_FALSE(ElfBugModBaseFromName(idle, "libc", nullptr));
    REQUIRE_FALSE(ElfBugModPartyFromAddr(idle, 0x1000, nullptr));
    REQUIRE_FALSE(ElfBugResolveAddress(idle, 0x1000, true, true, nullptr));
    REQUIRE_FALSE(ElfBugResolveSymbol(idle, nullptr, &addr));
    REQUIRE_FALSE(ElfBugResolveSymbol(idle, "main", nullptr));
    REQUIRE(ElfBugGetModuleList(idle, nullptr, 0) == 0);
    REQUIRE(ElfBugGetModuleSymbols(idle, 0x1000, true, nullptr, 0) == 0);
    ElfBugDestroy(idle);
}

TEST_CASE("Canonical aliases prefer public weak names over __libc_* globals and preserve non-zero sizes", "[symbols]")
{
    std::string shstrtab(1, '\0');
    auto addShStr = [&](const char* s) -> uint32_t
    {
        const auto off = static_cast<uint32_t>(shstrtab.size());
        shstrtab.append(s);
        shstrtab.push_back('\0');
        return off;
    };
    const uint32_t shText = addShStr(".text");
    const uint32_t shStr = addShStr(".strtab");
    const uint32_t shSym = addShStr(".symtab");
    const uint32_t shShstr = addShStr(".shstrtab");

    std::string strtab(1, '\0');
    auto addStr = [&](const char* s) -> uint32_t
    {
        const auto off = static_cast<uint32_t>(strtab.size());
        strtab.append(s);
        strtab.push_back('\0');
        return off;
    };

    std::vector<Elf64_Sym> syms(1);
    auto addSym = [&](const char* name, const uint64_t val, const uint64_t sz, const unsigned char bind)
    {
        Elf64_Sym sym{};
        sym.st_name = addStr(name);
        sym.st_info = ELF64_ST_INFO(bind, STT_FUNC);
        sym.st_shndx = 2;
        sym.st_value = val;
        sym.st_size = sz;
        syms.push_back(sym);
    };

    // 1. glibc weak_alias(__libc_calloc, calloc) pattern: public weak beats global __libc_*.
    addSym("__libc_calloc", 0x1000, 0x40, STB_GLOBAL);
    addSym("calloc", 0x1000, 0x40, STB_WEAK);
    // 2. Non-zero canonical size must NOT be overwritten by a larger non-canonical alias.
    addSym("sized_primary", 0x1100, 0x20, STB_GLOBAL);
    addSym("sized_bigger_local", 0x1100, 0x80, STB_LOCAL);
    // 3. C++ stem & special prefix edge cases:
    //    - "(anonymous namespace)::S bar<int>(int)" -> _Z3barIiEN12_GLOBAL__N_11SET_
    //    - "Foo::operator()(int)" -> _ZN3FooclEi
    //    - "Signal<void (int)>::Emit(int)" -> _ZN6SignalIFviEE4EmitEi
    //    - "transaction clone for foo()" -> _ZGTt3foov
    //    - "decltype(auto) decl_auto<int>(int)" -> _Z9decl_autoIiEDcT_
    //    - "decltype(nullptr) decl_null<int>(int)" -> _Z9decl_nullIiEDnT_
    //    - "decltype ({parm#1}+{parm#2}) decl_add<int, long>(int, long)" -> _Z8decl_addIilEDtplfp_fp0_ET_T0_
    //    - "Foo::operator<<(int)" -> _ZN3FoolsEi
    addSym("_Z3barIiEN12_GLOBAL__N_11SET_", 0x1200, 0x10, STB_GLOBAL);
    addSym("_ZN3FooclEi", 0x1220, 0x10, STB_GLOBAL);
    addSym("_ZN6SignalIFviEE4EmitEi", 0x1240, 0x10, STB_GLOBAL);
    addSym("_ZGTt3foov", 0x1260, 0x10, STB_GLOBAL);
    addSym("_Z9decl_autoIiEDcT_", 0x1280, 0x10, STB_GLOBAL);
    addSym("_Z9decl_nullIiEDnT_", 0x12A0, 0x10, STB_GLOBAL);
    addSym("_Z8decl_addIilEDtplfp_fp0_ET_T0_", 0x12C0, 0x10, STB_GLOBAL);
    addSym("_ZN3FoolsEi", 0x12E0, 0x10, STB_GLOBAL);
    addSym("_ZN2nsli3_kmEe", 0x1300, 0x10, STB_GLOBAL);
    addSym("_Z6shl_fnILi2EE4IBoxIXlsT_Li1EEEv", 0x1320, 0x10, STB_GLOBAL);
    addSym("_Z4pickIiEDtqufp_fp0_fp1_EbT_S0_", 0x1340, 0x10, STB_GLOBAL);

    std::vector<std::byte> bytes(sizeof(Elf64_Ehdr) + sizeof(Elf64_Phdr));
    Elf64_Phdr load{};
    load.p_type = PT_LOAD;
    load.p_flags = PF_R | PF_X;
    load.p_offset = 0;
    load.p_vaddr = 0x1000;
    load.p_filesz = 0x1000;
    load.p_memsz = 0x1000;
    load.p_align = 0x1000;
    WriteAt(bytes, sizeof(Elf64_Ehdr), load);

    auto append = [&](const void* data, const size_t n) -> uint64_t
    {
        while(bytes.size() % 8 != 0)
            bytes.push_back(std::byte{0});
        const uint64_t off = bytes.size();
        bytes.resize(off + n);
        std::memcpy(bytes.data() + off, data, n);
        return off;
    };
    const uint64_t shstrOff = append(shstrtab.data(), shstrtab.size());
    const uint64_t strOff = append(strtab.data(), strtab.size());
    const uint64_t symOff = append(syms.data(), syms.size() * sizeof(Elf64_Sym));

    std::vector<Elf64_Shdr> shdrs(5);
    shdrs[1].sh_name = shShstr;
    shdrs[1].sh_type = SHT_STRTAB;
    shdrs[1].sh_offset = shstrOff;
    shdrs[1].sh_size = shstrtab.size();

    shdrs[2].sh_name = shText;
    shdrs[2].sh_type = SHT_PROGBITS;
    shdrs[2].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
    shdrs[2].sh_addr = 0x1000;
    shdrs[2].sh_offset = 0;
    shdrs[2].sh_size = 0x1000;

    shdrs[3].sh_name = shStr;
    shdrs[3].sh_type = SHT_STRTAB;
    shdrs[3].sh_offset = strOff;
    shdrs[3].sh_size = strtab.size();

    shdrs[4].sh_name = shSym;
    shdrs[4].sh_type = SHT_SYMTAB;
    shdrs[4].sh_offset = symOff;
    shdrs[4].sh_size = syms.size() * sizeof(Elf64_Sym);
    shdrs[4].sh_link = 3;
    shdrs[4].sh_entsize = sizeof(Elf64_Sym);

    const uint64_t shOff = append(shdrs.data(), shdrs.size() * sizeof(Elf64_Shdr));
    Elf64_Ehdr ehdr{};
    std::memcpy(ehdr.e_ident, ELFMAG, SELFMAG);
    ehdr.e_ident[EI_CLASS] = ELFCLASS64;
    ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
    ehdr.e_ident[EI_VERSION] = EV_CURRENT;
    ehdr.e_type = ET_DYN;
    ehdr.e_machine = EM_X86_64;
    ehdr.e_version = EV_CURRENT;
    ehdr.e_ehsize = sizeof(Elf64_Ehdr);
    ehdr.e_phoff = sizeof(Elf64_Ehdr);
    ehdr.e_phentsize = sizeof(Elf64_Phdr);
    ehdr.e_phnum = 1;
    ehdr.e_shoff = shOff;
    ehdr.e_shentsize = sizeof(Elf64_Shdr);
    ehdr.e_shnum = static_cast<uint16_t>(shdrs.size());
    ehdr.e_shstrndx = 1;
    WriteAt(bytes, 0, ehdr);

    const auto img = ParseBytes(bytes, ElfImage::Parts::HeadersSectionsAndSymbols);
    REQUIRE(img.has_value());
    const ElfSymbolTable & table = img->Symbols();

    const auto callocMatch = table.FindByAddress(0x1000, true, img->Sections(), img->Segments());
    REQUIRE(callocMatch.has_value());
    REQUIRE(table.NameOf(*callocMatch->symbol) == "calloc");

    const auto sizedMatch = table.FindByAddress(0x1100, true, img->Sections(), img->Segments());
    REQUIRE(sizedMatch.has_value());
    REQUIRE(table.NameOf(*sizedMatch->symbol) == "sized_primary");
    REQUIRE(sizedMatch->symbol->size == 0x20);

    // (anonymous namespace) return type stripped properly.
    const ElfSymbol* barSym = table.FindByName("bar<int>(int)");
    REQUIRE(barSym != nullptr);
    REQUIRE(barSym->vaddr == 0x1200);
    REQUIRE(table.FindByName("bar<int>") == barSym);

    // Parameterless stem matching with '(' inside operator() and template arguments.
    const ElfSymbol* opCallSym = table.FindByName("Foo::operator()");
    REQUIRE(opCallSym != nullptr);
    REQUIRE(opCallSym->vaddr == 0x1220);

    const ElfSymbol* sigEmitSym = table.FindByName("Signal<void (int)>::Emit");
    REQUIRE(sigEmitSym != nullptr);
    REQUIRE(sigEmitSym->vaddr == 0x1240);

    // Special libiberty prefix ("transaction clone for ") must not falsely match "foo()".
    REQUIRE(table.FindByName("foo()") == nullptr);
    REQUIRE(table.FindByName("transaction clone for foo()") != nullptr);

    // decltype(auto) and decltype(nullptr) return types round-trip cleanly via exact demangled match.
    const ElfSymbol* declAutoSym = table.FindByName(DemangleSymbol("_Z9decl_autoIiEDcT_"));
    REQUIRE(declAutoSym != nullptr);
    REQUIRE(declAutoSym->vaddr == 0x1280);

    const ElfSymbol* declNullSym = table.FindByName(DemangleSymbol("_Z9decl_nullIiEDnT_"));
    REQUIRE(declNullSym != nullptr);
    REQUIRE(declNullSym->vaddr == 0x12A0);

    const ElfSymbol* declAddSym = table.FindByName(DemangleSymbol("_Z8decl_addIilEDtplfp_fp0_ET_T0_"));
    REQUIRE(declAddSym != nullptr);
    REQUIRE(declAddSym->vaddr == 0x12C0);

    // Comparison/shift operator stem and full signature matching.
    const ElfSymbol* opShiftSym = table.FindByName("Foo::operator<<(int)");
    REQUIRE(opShiftSym != nullptr);
    REQUIRE(opShiftSym->vaddr == 0x12E0);
    REQUIRE(table.FindByName("Foo::operator<<") == opShiftSym);

    // GCC unnamed-type embedded '.' (with and without clone suffix), user-defined literals,
    // shift inside non-type template return types, and ternary decltype ':' in module resolution.
    REQUIRE(DemangleSymbol("_ZN12_GLOBAL__N_18._anon_01fEv") == "(anonymous namespace)::._anon_0::f()");
    REQUIRE(DemangleSymbol("_ZN12_GLOBAL__N_18._anon_01fEv.cold") == "(anonymous namespace)::._anon_0::f().cold");
    REQUIRE(table.FindByName("_km") == nullptr);
    REQUIRE(table.FindByName("ns::operator\"\" _km") != nullptr);
    const ElfSymbol* shlSym = table.FindByName("shl_fn<2>");
    REQUIRE(shlSym != nullptr);
    REQUIRE(shlSym->vaddr == 0x1320);

    MemoryModule mod;
    mod.path = "/app/test";
    mod.base = 0x500000;
    mod.bias = 0x500000;
    mod.image = std::make_shared<const ElfImage>(*img);
    mod.imageResolved = true;
    const std::string ternaryDecl = DemangleSymbol("_Z4pickIiEDtqufp_fp0_fp1_EbT_S0_");
    REQUIRE(MemoryMap::ResolveSymbolInModules({mod}, ternaryDecl) == std::optional<uint64_t> {0x501340});

    // Also verify real targets: "(anonymous namespace)::sym_static_local" and "sym_ns::AbiTaggedFunc" stem lookups.
    const auto targetImg = ParseBytes(ReadFileBytes(FIXTURE("symbols_target")), ElfImage::Parts::HeadersSectionsAndSymbols);
    REQUIRE(targetImg.has_value());
    REQUIRE(targetImg->Symbols().FindByName("(anonymous namespace)::sym_static_local") != nullptr);
    REQUIRE(targetImg->Symbols().FindByName("sym_ns::AbiTaggedFunc") != nullptr);
}

TEST_CASE("ParseFromDynamic handles SysV DT_HASH, unrelocated in-memory d_ptr, wrapping bias, and bad optional tag", "[symbols]")
{
    // Synthetic in-memory PT_LOAD at link-time vaddr 0x400000 mapped at runtime 0x100000
    // (wrapping bias = 0x100000 - 0x400000).
    constexpr uint64_t kLinkBase = 0x400000;
    constexpr uint64_t kRuntimeBase = 0x100000;
    const uint64_t bias = kRuntimeBase - kLinkBase;

    std::vector<std::byte> imageMem(0x2000, std::byte{0});
    constexpr uint64_t kStrOff = 0x200;
    constexpr uint64_t kSymOff = 0x300;
    constexpr uint64_t kHashOff = 0x400;
    constexpr uint64_t kDynOff = 0x500;

    std::string strtab(1, '\0');
    const auto fnNameOff = static_cast<uint32_t>(strtab.size());
    strtab.append("sysv_hash_func");
    strtab.push_back('\0');
    std::memcpy(imageMem.data() + kStrOff, strtab.data(), strtab.size());

    Elf64_Sym syms[2] {};
    syms[1].st_name = fnNameOff;
    syms[1].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
    syms[1].st_shndx = 1;
    syms[1].st_value = kLinkBase + 0x1000;
    syms[1].st_size = 0x30;
    std::memcpy(imageMem.data() + kSymOff, syms, sizeof(syms));

    // SysV DT_HASH header: {nbucket = 1, nchain = 2}
    const uint32_t sysvHash[5] = {1, 2, 1, 0, 0};
    std::memcpy(imageMem.data() + kHashOff, sysvHash, sizeof(sysvHash));

    // Unrelocated link-time d_ptr values + an out-of-range optional DT_VERSYM tag.
    std::vector<Elf64_Dyn> dyn;
    auto pushDyn = [&](const int64_t tag, const uint64_t val)
    {
        Elf64_Dyn d{};
        d.d_tag = tag;
        d.d_un.d_val = val;
        dyn.push_back(d);
    };
    pushDyn(DT_SYMTAB, kLinkBase + kSymOff);
    pushDyn(DT_STRTAB, kLinkBase + kStrOff);
    pushDyn(DT_STRSZ, strtab.size());
    pushDyn(DT_SYMENT, sizeof(Elf64_Sym));
    pushDyn(DT_HASH, kLinkBase + kHashOff);
    pushDyn(DT_VERSYM, 0xdeadbeefULL);
    pushDyn(DT_NULL, 0);
    std::memcpy(imageMem.data() + kDynOff, dyn.data(), dyn.size() * sizeof(Elf64_Dyn));

    const std::vector<ElfSegment> segs = {{kLinkBase, imageMem.size(), 0, imageMem.size(), PF_R | PF_X}};
    const ElfReader memRead = [&](const uint64_t runtimeAddr, void* out, const size_t size)
    {
        if(runtimeAddr < kRuntimeBase || runtimeAddr - kRuntimeBase + size > imageMem.size())
            return false;
        std::memcpy(out, imageMem.data() + (runtimeAddr - kRuntimeBase), size);
        return true;
    };

    const ElfSymbolTable parsed = ElfSymbolTable::ParseFromDynamic(
                                      memRead, kLinkBase + kDynOff, dyn.size() * sizeof(Elf64_Dyn),
                                      bias, segs, /*inMemory=*/true);
    const ElfSymbol* fn = parsed.FindByName("sysv_hash_func");
    REQUIRE(fn != nullptr);
    REQUIRE(fn->vaddr == kLinkBase + 0x1000);
    // Verify wrapping bias restores the runtime address cleanly.
    REQUIRE(bias + fn->vaddr == kRuntimeBase + 0x1000);
}

TEST_CASE("ResolveSymbolInModules checks all modules sharing a name stem", "[symbols]")
{
    auto makeSingleSymImage = [](const char* symName, const uint64_t vaddr) -> std::shared_ptr<const ElfImage>
    {
        std::string shstrtab(1, '\0');
        const uint32_t shText = 1;
        shstrtab.append(".text\0", 6);
        const uint32_t shStr = static_cast<uint32_t>(shstrtab.size());
        shstrtab.append(".strtab\0", 8);
        const uint32_t shSym = static_cast<uint32_t>(shstrtab.size());
        shstrtab.append(".symtab\0", 8);
        const uint32_t shShstr = static_cast<uint32_t>(shstrtab.size());
        shstrtab.append(".shstrtab\0", 10);

        std::string strtab(1, '\0');
        const uint32_t nameOff = 1;
        strtab.append(symName);
        strtab.push_back('\0');

        Elf64_Sym syms[2]{};
        syms[1].st_name = nameOff;
        syms[1].st_info = ELF64_ST_INFO(STB_GLOBAL, STT_FUNC);
        syms[1].st_shndx = 2;
        syms[1].st_value = vaddr;
        syms[1].st_size = 0x10;

        std::vector<std::byte> bytes(sizeof(Elf64_Ehdr) + sizeof(Elf64_Phdr));
        Elf64_Phdr load{};
        load.p_type = PT_LOAD;
        load.p_flags = PF_R | PF_X;
        load.p_offset = 0;
        load.p_vaddr = vaddr;
        load.p_filesz = 0x1000;
        load.p_memsz = 0x1000;
        load.p_align = 0x1000;
        WriteAt(bytes, sizeof(Elf64_Ehdr), load);

        auto append = [&](const void* data, const size_t n) -> uint64_t
        {
            while(bytes.size() % 8 != 0)
                bytes.push_back(std::byte{0});
            const uint64_t off = bytes.size();
            bytes.resize(off + n);
            std::memcpy(bytes.data() + off, data, n);
            return off;
        };
        const uint64_t shstrOff = append(shstrtab.data(), shstrtab.size());
        const uint64_t strOff = append(strtab.data(), strtab.size());
        const uint64_t symOff = append(syms, sizeof(syms));

        std::vector<Elf64_Shdr> shdrs(5);
        shdrs[1] = {shShstr, SHT_STRTAB, 0, 0, shstrOff, shstrtab.size(), 0, 0, 1, 0};
        shdrs[2] = {shText, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, vaddr, 0, 0x1000, 0, 0, 16, 0};
        shdrs[3] = {shStr, SHT_STRTAB, 0, 0, strOff, strtab.size(), 0, 0, 1, 0};
        shdrs[4] = {shSym, SHT_SYMTAB, 0, 0, symOff, sizeof(syms), 3, 1, 8, sizeof(Elf64_Sym)};

        const uint64_t shOff = append(shdrs.data(), shdrs.size() * sizeof(Elf64_Shdr));
        Elf64_Ehdr ehdr{};
        std::memcpy(ehdr.e_ident, ELFMAG, SELFMAG);
        ehdr.e_ident[EI_CLASS] = ELFCLASS64;
        ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
        ehdr.e_ident[EI_VERSION] = EV_CURRENT;
        ehdr.e_type = ET_DYN;
        ehdr.e_machine = EM_X86_64;
        ehdr.e_version = EV_CURRENT;
        ehdr.e_ehsize = sizeof(Elf64_Ehdr);
        ehdr.e_phoff = sizeof(Elf64_Ehdr);
        ehdr.e_phentsize = sizeof(Elf64_Phdr);
        ehdr.e_phnum = 1;
        ehdr.e_shoff = shOff;
        ehdr.e_shentsize = sizeof(Elf64_Shdr);
        ehdr.e_shnum = static_cast<uint16_t>(shdrs.size());
        ehdr.e_shstrndx = 1;
        WriteAt(bytes, 0, ehdr);

        auto parsed = ParseBytes(bytes, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(parsed.has_value());
        return std::make_shared<const ElfImage>(std::move(*parsed));
    };

    MemoryModule mod1;
    mod1.base = 0x70000000;
    mod1.bias = 0x70000000;
    mod1.path = "/usr/lib/libssl.so.1.1";
    mod1.party = Party::System;
    mod1.image = makeSingleSymImage("ssl_v1_only", 0x1000);
    mod1.imageResolved = true;

    MemoryModule mod2;
    mod2.base = 0x71000000;
    mod2.bias = 0x71000000;
    mod2.path = "/usr/lib/libssl.so.3";
    mod2.party = Party::System;
    mod2.image = makeSingleSymImage("ssl_v3_only", 0x2000);
    mod2.imageResolved = true;

    const std::vector<MemoryModule> mods = {mod1, mod2};
    REQUIRE(MemoryMap::ResolveSymbolInModules(mods, "libssl:ssl_v3_only") == 0x71002000);
    REQUIRE(MemoryMap::ResolveSymbolInModules(mods, "libssl.ssl_v3_only") == 0x71002000);
    REQUIRE(MemoryMap::ResolveSymbolInModules(mods, "libssl:ssl_v1_only") == 0x70001000);
}

TEST_CASE("C API symbol queries remain thread-safe under concurrent stepping and resolution", "[symbols][api]")
{
    ApiSession s(FIXTURE("symbols_target"));
    RunSymbolsTargetToReady(s);
    REQUIRE(ElfBugResolveImages(s.dbg, false));

    uint64_t mainAddr = 0;
    REQUIRE(ElfBugResolveSymbol(s.dbg, "main", &mainAddr));
    uint64_t exeBase = 0;
    REQUIRE(ElfBugModBaseFromName(s.dbg, "symbols_target", &exeBase));

    // Also verify real glibc weak_alias(__libc_calloc, calloc) resolves cleanly as "calloc".
    uint64_t callocAddr = 0;
    if(ElfBugResolveSymbol(s.dbg, "libc:calloc", &callocAddr))
    {
        ElfBugSymbolInfo info = {};
        REQUIRE(ElfBugResolveAddress(s.dbg, callocAddr, true, true, &info));
        REQUIRE(std::string(info.name) == "calloc");
    }

    std::atomic<bool> stop{false};
    auto readerWork = [&]
    {
        while(!stop.load(std::memory_order_relaxed))
        {
            ElfBugSymbolInfo info = {};
            (void)ElfBugResolveAddress(s.dbg, mainAddr, true, true, &info);
            uint64_t addr = 0;
            (void)ElfBugResolveSymbol(s.dbg, "sym_ns::Widget::Compute", &addr);
            (void)ElfBugModuleList(s.dbg);
            (void)ElfBugModuleSymbolList(s.dbg, exeBase, true);
            (void)ElfBugResolveImages(s.dbg, false);
        }
    };

    std::thread t1(readerWork);
    std::thread t2(readerWork);
    for(size_t i = 0; i < 8; ++i)
    {
        if(!ElfBugStepInto(s.dbg))
            break;
        if(!s.WaitForStep(i))
            break;
    }
    stop.store(true, std::memory_order_relaxed);
    t1.join();
    t2.join();
}

namespace
{
    bool RunTool(const std::vector<std::string> & args, const std::filesystem::path & cwd = {})
    {
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for(const auto & arg : args)
            argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);

        const pid_t child = fork();
        if(child == 0)
        {
            if(!cwd.empty() && chdir(cwd.c_str()) != 0)
                _exit(126);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        if(child < 0)
            return false;
        int status = 0;
        while(waitpid(child, &status, 0) == -1 && errno == EINTR) {}
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }

    struct ScopedEnvVar
    {
        std::string name;
        std::optional<std::string> oldValue;

        ScopedEnvVar(const char* envName, const char* newValue) : name(envName)
        {
            if(const char* existing = std::getenv(envName))
                oldValue = existing;
            if(newValue)
                setenv(envName, newValue, 1);
            else
                unsetenv(envName);
        }

        ~ScopedEnvVar()
        {
            if(oldValue)
                setenv(name.c_str(), oldValue->c_str(), 1);
            else
                unsetenv(name.c_str());
        }
    };

    std::vector<std::byte> BuildSyntheticNoteAndDebugLinkElf(const std::vector<std::byte> & notePayload,
            const uint64_t noteAlign,
            const std::optional<std::vector<std::byte>> & debugLinkPayload,
            const bool debugLinkNobits = false)
    {
        std::string shstrtab(1, '\0');
        auto addShStr = [&](const char* s) -> uint32_t
        {
            const auto off = static_cast<uint32_t>(shstrtab.size());
            shstrtab.append(s);
            shstrtab.push_back('\0');
            return off;
        };
        const uint32_t shShstr = addShStr(".shstrtab");
        const uint32_t shNote = addShStr(".note.gnu.build-id");
        const uint32_t shDebugLink = addShStr(".gnu_debuglink");

        std::vector<std::byte> bytes(sizeof(Elf64_Ehdr) + 2 * sizeof(Elf64_Phdr));
        auto append = [&](const void* data, const size_t n) -> uint64_t
        {
            while(bytes.size() % 8 != 0)
                bytes.push_back(std::byte{0});
            const uint64_t off = bytes.size();
            bytes.resize(off + n);
            if(n > 0)
                std::memcpy(bytes.data() + off, data, n);
            return off;
        };

        const uint64_t shstrOff = append(shstrtab.data(), shstrtab.size());
        const uint64_t noteOff = notePayload.empty() ? 0 : append(notePayload.data(), notePayload.size());
        const uint64_t linkOff = (debugLinkPayload && !debugLinkPayload->empty())
                                 ? append(debugLinkPayload->data(), debugLinkPayload->size())
                                 : 0;

        Elf64_Phdr phdrs[2] {};
        phdrs[0].p_type = PT_LOAD;
        phdrs[0].p_flags = PF_R | PF_X;
        phdrs[0].p_offset = 0;
        phdrs[0].p_vaddr = 0;
        phdrs[0].p_filesz = bytes.size();
        phdrs[0].p_memsz = bytes.size();
        phdrs[0].p_align = 0x1000;

        uint16_t phCount = 1;
        if(!notePayload.empty())
        {
            phdrs[1].p_type = PT_NOTE;
            phdrs[1].p_flags = PF_R;
            phdrs[1].p_offset = noteOff;
            phdrs[1].p_vaddr = noteOff;
            phdrs[1].p_filesz = notePayload.size();
            phdrs[1].p_memsz = notePayload.size();
            phdrs[1].p_align = noteAlign;
            phCount = 2;
        }
        std::memcpy(bytes.data() + sizeof(Elf64_Ehdr), phdrs, phCount * sizeof(Elf64_Phdr));

        std::vector<Elf64_Shdr> shdrs(2);
        shdrs[1].sh_name = shShstr;
        shdrs[1].sh_type = SHT_STRTAB;
        shdrs[1].sh_offset = shstrOff;
        shdrs[1].sh_size = shstrtab.size();

        if(!notePayload.empty())
        {
            Elf64_Shdr noteSh{};
            noteSh.sh_name = shNote;
            noteSh.sh_type = SHT_NOTE;
            noteSh.sh_flags = SHF_ALLOC;
            noteSh.sh_addr = noteOff;
            noteSh.sh_offset = noteOff;
            noteSh.sh_size = notePayload.size();
            noteSh.sh_addralign = noteAlign;
            shdrs.push_back(noteSh);
        }
        if(debugLinkPayload.has_value())
        {
            Elf64_Shdr linkSh{};
            linkSh.sh_name = shDebugLink;
            linkSh.sh_type = debugLinkNobits ? SHT_NOBITS : SHT_PROGBITS;
            linkSh.sh_offset = linkOff;
            linkSh.sh_size = debugLinkPayload->size();
            linkSh.sh_addralign = 4;
            shdrs.push_back(linkSh);
        }

        const uint64_t shOff = append(shdrs.data(), shdrs.size() * sizeof(Elf64_Shdr));
        Elf64_Ehdr ehdr{};
        std::memcpy(ehdr.e_ident, ELFMAG, SELFMAG);
        ehdr.e_ident[EI_CLASS] = ELFCLASS64;
        ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
        ehdr.e_ident[EI_VERSION] = EV_CURRENT;
        ehdr.e_type = ET_DYN;
        ehdr.e_machine = EM_X86_64;
        ehdr.e_version = EV_CURRENT;
        ehdr.e_ehsize = sizeof(Elf64_Ehdr);
        ehdr.e_phoff = sizeof(Elf64_Ehdr);
        ehdr.e_phentsize = sizeof(Elf64_Phdr);
        ehdr.e_phnum = phCount;
        ehdr.e_shoff = shOff;
        ehdr.e_shentsize = sizeof(Elf64_Shdr);
        ehdr.e_shnum = static_cast<uint16_t>(shdrs.size());
        ehdr.e_shstrndx = 1;
        WriteAt(bytes, 0, ehdr);
        return bytes;
    }

    void AppendNote(std::vector<std::byte> & out,
                    const uint32_t type,
                    const std::string_view nameWithNul,
                    const std::vector<uint8_t> & desc,
                    const size_t align)
    {
        auto padTo = [&](const size_t alignment)
        {
            while(out.size() % alignment != 0)
                out.push_back(std::byte{0});
        };
        Elf64_Nhdr nhdr{};
        nhdr.n_namesz = static_cast<uint32_t>(nameWithNul.size());
        nhdr.n_descsz = static_cast<uint32_t>(desc.size());
        nhdr.n_type = type;
        const size_t base = out.size();
        out.resize(base + sizeof(nhdr));
        std::memcpy(out.data() + base, &nhdr, sizeof(nhdr));
        for(const char c : nameWithNul)
            out.push_back(static_cast<std::byte>(c));
        padTo(align);
        for(const uint8_t b : desc)
            out.push_back(static_cast<std::byte>(b));
        padTo(align);
    }

    std::vector<std::byte> MakeDebugLinkSection(const std::string_view filename, const uint32_t crc)
    {
        std::vector<std::byte> out;
        for(const char c : filename)
            out.push_back(static_cast<std::byte>(c));
        out.push_back(std::byte{0});
        while(out.size() % 4 != 0)
            out.push_back(std::byte{0});
        const size_t off = out.size();
        out.resize(off + sizeof(crc));
        std::memcpy(out.data() + off, &crc, sizeof(crc));
        return out;
    }
}

TEST_CASE("ElfImage parses NT_GNU_BUILD_ID (SHT_NOTE and PT_NOTE) and validates .gnu_debuglink", "[symbols]")
{
    SECTION("real binary extracts lowercase hex build-id via both SHT_NOTE and PT_NOTE")
    {
        auto bytes = ReadFileBytes(FIXTURE("symbols_target"));
        const auto full = ParseBytes(bytes, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(full.has_value());
        REQUIRE(full->HasSymtab());
        REQUIRE(full->BuildId().size() >= 4);
        REQUIRE(full->BuildId().size() % 2 == 0);
        for(const char c : full->BuildId())
            REQUIRE(((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')));

        const ElfReader reader = [&bytes](const uint64_t off, void* out, const size_t size)
        {
            if(off > bytes.size() || size > bytes.size() - off)
                return false;
            std::memcpy(out, bytes.data() + off, size);
            return true;
        };
        REQUIRE(ElfImage::ReadBuildId(reader) == full->BuildId());

        // Section-header-stripped binary still extracts the identical build-id from PT_NOTE.
        auto ehdr = ReadAt<Elf64_Ehdr>(bytes, 0);
        ehdr.e_shoff = 0;
        ehdr.e_shnum = 0;
        ehdr.e_shstrndx = 0;
        WriteAt(bytes, 0, ehdr);
        const auto shless = ParseBytes(bytes, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(shless.has_value());
        REQUIRE_FALSE(shless->HasSymtab());
        REQUIRE(shless->BuildId() == full->BuildId());
        REQUIRE(ElfImage::ReadBuildId(reader) == full->BuildId());
    }

    SECTION("multi-note 4-byte and 8-byte aligned sections and build-id size limits")
    {
        const std::string_view gnuName("GNU\0", 4);
        for(const uint64_t align : {uint64_t{4}, uint64_t{8}})
        {
            CAPTURE(align);
            std::vector<std::byte> notes;
            AppendNote(notes, NT_GNU_ABI_TAG, gnuName, {0, 0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, align);
            AppendNote(notes, NT_GNU_BUILD_ID, gnuName, {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x23}, align);
            const auto elf = BuildSyntheticNoteAndDebugLinkElf(notes, align, std::nullopt);
            const auto img = ParseBytes(elf, ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->BuildId() == "deadbeef0123");
        }

        // Mixed 4-byte-aligned note (n_descsz = 9, non-8-multiple) preceding NT_GNU_BUILD_ID in p_align == 8 section.
        {
            std::vector<std::byte> mixed;
            AppendNote(mixed, 1, gnuName, {1, 2, 3, 4, 5, 6, 7, 8, 9}, 4);
            AppendNote(mixed, NT_GNU_BUILD_ID, gnuName, {0xCA, 0xFE, 0xBA, 0xBE}, 4);
            const auto img = ParseBytes(BuildSyntheticNoteAndDebugLinkElf(mixed, 8, std::nullopt),
                                        ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->BuildId() == "cafebabe");
        }

        // align > 8 (e.g. ALIGN(16)) section containing 8-byte-aligned notes.
        {
            std::vector<std::byte> align16;
            AppendNote(align16, 1, gnuName, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}, 8);
            AppendNote(align16, NT_GNU_BUILD_ID, gnuName, {0xFE, 0xED, 0xFA, 0xCE}, 8);
            const auto img = ParseBytes(BuildSyntheticNoteAndDebugLinkElf(align16, 16, std::nullopt),
                                        ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->BuildId() == "feedface");
        }

        // Undersized (1 byte) and oversized (65 bytes) build-IDs are rejected.
        {
            std::vector<std::byte> tooSmall;
            AppendNote(tooSmall, NT_GNU_BUILD_ID, gnuName, {0xAB}, 4);
            const auto img = ParseBytes(BuildSyntheticNoteAndDebugLinkElf(tooSmall, 4, std::nullopt),
                                        ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->BuildId().empty());
        }
        {
            std::vector<std::byte> tooLarge;
            AppendNote(tooLarge, NT_GNU_BUILD_ID, gnuName, std::vector<uint8_t>(65, 0xCC), 4);
            const auto img = ParseBytes(BuildSyntheticNoteAndDebugLinkElf(tooLarge, 4, std::nullopt),
                                        ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->BuildId().empty());
        }

        // In-memory ParseFromTraceeMemory ignores PT_NOTE with p_memsz == 0 or outside PT_LOAD.
        {
            std::vector<std::byte> notes;
            AppendNote(notes, NT_GNU_BUILD_ID, gnuName, {0x11, 0x22, 0x33, 0x44}, 4);

            auto zeroMemsz = BuildSyntheticNoteAndDebugLinkElf(notes, 4, std::nullopt);
            const size_t notePhOff = sizeof(Elf64_Ehdr) + sizeof(Elf64_Phdr);
            auto notePh = ReadAt<Elf64_Phdr>(zeroMemsz, notePhOff);
            notePh.p_memsz = 0;
            WriteAt(zeroMemsz, notePhOff, notePh);
            const auto hdrZero = ParseBytes(zeroMemsz, ElfImage::Parts::Headers);
            REQUIRE(hdrZero.has_value());
            REQUIRE_FALSE(ElfImage::ParseFromTraceeMemory(getpid(), 0, *hdrZero).has_value());

            auto oobNote = BuildSyntheticNoteAndDebugLinkElf(notes, 4, std::nullopt);
            auto oobPh = ReadAt<Elf64_Phdr>(oobNote, notePhOff);
            oobPh.p_vaddr = 0x900000;
            WriteAt(oobNote, notePhOff, oobPh);
            const auto hdrOob = ParseBytes(oobNote, ElfImage::Parts::Headers);
            REQUIRE(hdrOob.has_value());
            REQUIRE_FALSE(ElfImage::ParseFromTraceeMemory(getpid(), 0, *hdrOob).has_value());
        }
    }

    SECTION(".gnu_debuglink parses all padding remainders and rejects traversal, non-PROGBITS, and truncated payloads")
    {
        for(const std::string name : {"a", "ab", "abc", "abcd", "libc.so.6.debug"})
        {
            CAPTURE(name);
            const auto link = MakeDebugLinkSection(name, 0x12345678u);
            const auto img = ParseBytes(BuildSyntheticNoteAndDebugLinkElf({}, 4, link),
                                        ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(img.has_value());
            REQUIRE(img->DebugLink().has_value());
            REQUIRE(img->DebugLink()->filename == name);
            REQUIRE(img->DebugLink()->crc32 == 0x12345678u);
        }

        const auto validLink = MakeDebugLinkSection("libc.so.6.debug", 0x12345678u);
        for(const std::string badName : {"../evil.debug", "sub/evil.debug", "sub\\evil.debug", "..", ".", ""})
        {
            CAPTURE(badName);
            const auto badImg = ParseBytes(
                                    BuildSyntheticNoteAndDebugLinkElf({}, 4, MakeDebugLinkSection(badName, 0xAABBCCDDu)),
                                    ElfImage::Parts::HeadersSectionsAndSymbols);
            REQUIRE(badImg.has_value());
            REQUIRE_FALSE(badImg->DebugLink().has_value());
        }

        // Truncated CRC (missing final byte) is rejected.
        auto truncated = validLink;
        truncated.pop_back();
        const auto truncImg = ParseBytes(BuildSyntheticNoteAndDebugLinkElf({}, 4, truncated),
                                         ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(truncImg.has_value());
        REQUIRE_FALSE(truncImg->DebugLink().has_value());

        // SHT_NOBITS and SHT_NULL .gnu_debuglink are rejected.
        const auto nobitsImg = ParseBytes(BuildSyntheticNoteAndDebugLinkElf({}, 4, validLink, true),
                                          ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(nobitsImg.has_value());
        REQUIRE_FALSE(nobitsImg->DebugLink().has_value());

        auto nullTypeElf = BuildSyntheticNoteAndDebugLinkElf({}, 4, validLink, false);
        const auto ehdr = ReadAt<Elf64_Ehdr>(nullTypeElf, 0);
        const size_t linkShOff = ehdr.e_shoff + (ehdr.e_shnum - 1) * sizeof(Elf64_Shdr);
        auto linkSh = ReadAt<Elf64_Shdr>(nullTypeElf, linkShOff);
        linkSh.sh_type = SHT_NULL;
        WriteAt(nullTypeElf, linkShOff, linkSh);
        const auto nullTypeImg = ParseBytes(nullTypeElf, ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(nullTypeImg.has_value());
        REQUIRE_FALSE(nullTypeImg->DebugLink().has_value());
    }
}

TEST_CASE("MergeSeparateDebugSymbols merges SHT_NOBITS .debug symtab without clobbering VERSYM_HIDDEN or PLT/GOT", "[symbols]")
{
    // Main binary: BuildSyntheticElfWithSpecialSymbols with .symtab stripped out (only .dynsym + VERSYM_HIDDEN + .plt.got).
    auto mainBytes = BuildSyntheticElfWithSpecialSymbols();
    const auto mainEhdr = ReadAt<Elf64_Ehdr>(mainBytes, 0);
    for(uint16_t i = 0; i < mainEhdr.e_shnum; ++i)
    {
        const size_t off = mainEhdr.e_shoff + i * sizeof(Elf64_Shdr);
        auto shdr = ReadAt<Elf64_Shdr>(mainBytes, off);
        if(shdr.sh_type == SHT_SYMTAB)
        {
            shdr.sh_type = SHT_NULL;
            WriteAt(mainBytes, off, shdr);
        }
    }
    auto mainImg = ParseBytes(mainBytes, ElfImage::Parts::HeadersSectionsAndSymbols);
    REQUIRE(mainImg.has_value());
    REQUIRE_FALSE(mainImg->HasSymtab());
    REQUIRE(mainImg->Symbols().FindByName("sym_xindex_fn") == nullptr);
    REQUIRE(mainImg->Symbols().FindByName("pltgot_target", ElfSymbolKind::PltStub) != nullptr);
    REQUIRE(mainImg->Symbols().FindByName("pltgot_target", ElfSymbolKind::Import) != nullptr);

    // Separate .debug file: copy of BuildSyntheticElfWithSpecialSymbols where allocated PROGBITS sections become SHT_NOBITS
    // (exactly like objcopy --only-keep-debug) and .dynsym/.rela.dyn/.plt.got have no file bytes.
    auto debugBytes = BuildSyntheticElfWithSpecialSymbols();
    const auto debugEhdr = ReadAt<Elf64_Ehdr>(debugBytes, 0);
    for(uint16_t i = 0; i < debugEhdr.e_shnum; ++i)
    {
        const size_t off = debugEhdr.e_shoff + i * sizeof(Elf64_Shdr);
        auto shdr = ReadAt<Elf64_Shdr>(debugBytes, off);
        if(shdr.sh_flags & SHF_ALLOC)
            shdr.sh_type = SHT_NOBITS;
        WriteAt(debugBytes, off, shdr);
    }

    auto makeReader = [](const std::vector<std::byte> & buf) -> ElfReader
    {
        return [&buf](const uint64_t off, void* out, const size_t size)
        {
            if(off > buf.size() || size > buf.size() - off)
                return false;
            std::memcpy(out, buf.data() + off, size);
            return true;
        };
    };

    // Mismatched e_type is rejected cleanly without mutating mainImg.
    auto wrongTypeDebug = debugBytes;
    auto wrongEhdr = ReadAt<Elf64_Ehdr>(wrongTypeDebug, 0);
    wrongEhdr.e_type = ET_EXEC;
    WriteAt(wrongTypeDebug, 0, wrongEhdr);
    REQUIRE_FALSE(mainImg->MergeSeparateDebugSymbols(makeReader(wrongTypeDebug)));
    REQUIRE_FALSE(mainImg->HasSymtab());

    // Valid SHT_NOBITS .debug merges .symtab cleanly while keeping VERSYM_HIDDEN and PLT/GOT intact.
    REQUIRE(mainImg->MergeSeparateDebugSymbols(makeReader(debugBytes)));
    REQUIRE(mainImg->HasSymtab());

    const ElfSymbolTable & syms = mainImg->Symbols();
    REQUIRE(syms.FindByName("sym_xindex_fn") != nullptr);
    REQUIRE(syms.FindByName("sym_xindex_fn")->fromSymtab);
    REQUIRE(syms.FindByName("sym_abs_const") == nullptr);
    REQUIRE(syms.FindByName("sym_tls_obj") == nullptr);
    REQUIRE(syms.FindByName("sym_non_alloc") == nullptr);

    // VERSYM_HIDDEN on "old" from main binary's .dynsym is preserved after merging .debug .symtab.
    const auto ver = syms.FindByAddress(0x1080, true, mainImg->Sections(), mainImg->Segments());
    REQUIRE(ver.has_value());
    REQUIRE(syms.NameOf(*ver->symbol) == "default_versioned_fn");

    // PLT stub and GOT import from main binary remain intact.
    const ElfSymbol* pltStub = syms.FindByName("pltgot_target", ElfSymbolKind::PltStub);
    const ElfSymbol* gotImport = syms.FindByName("pltgot_target", ElfSymbolKind::Import);
    REQUIRE(pltStub != nullptr);
    REQUIRE(pltStub->vaddr == 0x1100);
    REQUIRE(gotImport != nullptr);
    REQUIRE(gotImport->vaddr == 0x1180);
}

TEST_CASE("ElfImageCache loads separate debuginfo via build-id, debuginfod cache, and .gnu_debuglink", "[symbols][api]")
{
    namespace fs = std::filesystem;
    const fs::path base = fs::path(ELFBUG_TESTS_TARGETS_DIR) / ("elfbug_sepdebug_" + std::to_string(getpid()));
    const RemoveOnExit cleanup{base};
    fs::create_directories(base);

    const fs::path origBin = base / "symbols_target";
    const fs::path debugFile = base / "symbols_target.debug";
    const fs::path strippedNoLink = base / "stripped_no_link";
    const fs::path strippedWithLink = base / "stripped_with_link";
    fs::copy_file(FIXTURE("symbols_target"), origBin, fs::copy_options::overwrite_existing);

    REQUIRE(RunTool({"objcopy", "--only-keep-debug", origBin.string(), debugFile.string()}));
    fs::copy_file(origBin, strippedNoLink, fs::copy_options::overwrite_existing);
    REQUIRE(RunTool({"objcopy", "--strip-all", strippedNoLink.string()}));
    fs::copy_file(strippedNoLink, strippedWithLink, fs::copy_options::overwrite_existing);
    REQUIRE(RunTool({"objcopy", "--add-gnu-debuglink=symbols_target.debug", strippedWithLink.string()}, base));

    const auto bareStripped = ParseBytes(ReadFileBytes(strippedNoLink.string()), ElfImage::Parts::HeadersSectionsAndSymbols);
    REQUIRE(bareStripped.has_value());
    REQUIRE_FALSE(bareStripped->HasSymtab());
    REQUIRE(bareStripped->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") == nullptr);
    REQUIRE(bareStripped->Symbols().FindByName("puts", ElfSymbolKind::PltStub) != nullptr);
    const std::string buildId = bareStripped->BuildId();
    REQUIRE(buildId.size() >= 4);

    const auto linkedParsed = ParseBytes(ReadFileBytes(strippedWithLink.string()), ElfImage::Parts::HeadersSectionsAndSymbols);
    REQUIRE(linkedParsed.has_value());
    REQUIRE(linkedParsed->DebugLink().has_value());
    REQUIRE(linkedParsed->DebugLink()->filename == "symbols_target.debug");

    auto makeReq = [](const fs::path & path, const ino_t syntheticIno) -> ImageRequest
    {
        auto hdrs = ParseBytes(ReadFileBytes(path.string()), ElfImage::Parts::Headers);
        REQUIRE(hdrs.has_value());
        return {{0, syntheticIno}, path.string(), 0, 0, false,
                                           std::make_shared<const ElfImage>(std::move(*hdrs)), 0};
    };

    // Isolate debugger env caches for deterministic unit sub-tests.
    const ScopedEnvVar clearDebuginfod("DEBUGINFOD_CACHE_PATH", nullptr);
    const ScopedEnvVar clearXdg("XDG_CACHE_HOME", nullptr);
    const ScopedEnvVar clearHome("HOME", (base / "empty_home").c_str());

    SECTION("build-id lookup in <debugRoot>/.build-id/<xx>/<rest>.debug (via symlink) and mismatch rejection")
    {
        const fs::path debugRoot = base / "usr_lib_debug";
        const fs::path buildDir = debugRoot / ".build-id" / buildId.substr(0, 2);
        fs::create_directories(buildDir);
        const fs::path targetCopy = debugRoot / "symbols_target.debug";
        fs::copy_file(debugFile, targetCopy, fs::copy_options::overwrite_existing);
        fs::create_symlink("../../symbols_target.debug", buildDir / (buildId.substr(2) + ".debug"));

        ElfImageCache cache(debugRoot.string());
        const auto req = makeReq(strippedNoLink, 1001);
        const auto loaded = cache.Load(getpid(), cache.Generation(), {req});
        REQUIRE(loaded.size() == 1);
        REQUIRE(loaded[0].image);
        REQUIRE(loaded[0].image->HasSymtab());
        REQUIRE(loaded[0].image->Symbols().FindByName("main") != nullptr);
        REQUIRE(loaded[0].image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") != nullptr);
        REQUIRE(loaded[0].image->Symbols().FindByName("puts", ElfSymbolKind::PltStub) != nullptr);
        REQUIRE(loaded[0].image->Symbols().FindByName("puts", ElfSymbolKind::Import) != nullptr);

        // Cache hit preserves enriched image even after the separate .debug file is deleted from disk.
        fs::remove(targetCopy);
        const auto cached = cache.Load(getpid(), cache.Generation(), {req});
        REQUIRE(cached.size() == 1);
        REQUIRE(cached[0].image == loaded[0].image);
        REQUIRE(cached[0].image->HasSymtab());

        // Corrupt build-id byte inside .debug file -> rejected.
        auto badDebug = ReadFileBytes(debugFile.string());
        const auto dbgEhdr = ReadAt<Elf64_Ehdr>(badDebug, 0);
        bool flipped = false;
        for(uint16_t i = 0; i < dbgEhdr.e_shnum; ++i)
        {
            const auto shdr = ReadAt<Elf64_Shdr>(badDebug, dbgEhdr.e_shoff + i * sizeof(Elf64_Shdr));
            if(shdr.sh_type == SHT_NOTE && shdr.sh_size >= sizeof(Elf64_Nhdr) + 8)
            {
                const auto nhdr = ReadAt<Elf64_Nhdr>(badDebug, shdr.sh_offset);
                if(nhdr.n_type == NT_GNU_BUILD_ID && nhdr.n_descsz >= 2)
                {
                    const size_t descOff = shdr.sh_offset + sizeof(Elf64_Nhdr) + 4;
                    badDebug[descOff] ^= std::byte{0xFF};
                    flipped = true;
                    break;
                }
            }
        }
        REQUIRE(flipped);
        const fs::path badRoot = base / "usr_lib_debug_bad";
        const fs::path badBuildDir = badRoot / ".build-id" / buildId.substr(0, 2);
        fs::create_directories(badBuildDir);
        {
            std::ofstream out(badBuildDir / (buildId.substr(2) + ".debug"), std::ios::binary);
            out.write(reinterpret_cast<const char*>(badDebug.data()), static_cast<std::streamsize>(badDebug.size()));
        }
        ElfImageCache badCache(badRoot.string());
        const auto badLoaded = badCache.Load(getpid(), badCache.Generation(), {makeReq(strippedNoLink, 1002)});
        REQUIRE(badLoaded.size() == 1);
        REQUIRE(badLoaded[0].image);
        REQUIRE_FALSE(badLoaded[0].image->HasSymtab());
        REQUIRE(badLoaded[0].image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") == nullptr);

        // .gnu_debuglink with matching CRC32 but mismatched Build-ID is rejected.
        const fs::path badLinkDir = base / "link_bad_buildid";
        fs::create_directories(badLinkDir);
        const fs::path badLinkDebug = badLinkDir / "mismatched.debug";
        {
            std::ofstream out(badLinkDebug, std::ios::binary);
            out.write(reinterpret_cast<const char*>(badDebug.data()), static_cast<std::streamsize>(badDebug.size()));
        }
        const fs::path badLinkBin = badLinkDir / "app";
        fs::copy_file(strippedNoLink, badLinkBin);
        REQUIRE(RunTool({"objcopy", "--add-gnu-debuglink=mismatched.debug", badLinkBin.string()}, badLinkDir));
        ElfImageCache mismatchLinkCache((base / "empty_debug_root").string());
        const auto mismatchLinkLoaded = mismatchLinkCache.Load(getpid(), mismatchLinkCache.Generation(), {makeReq(badLinkBin, 1003)});
        REQUIRE(mismatchLinkLoaded[0].image);
        REQUIRE_FALSE(mismatchLinkLoaded[0].image->HasSymtab());
    }

    SECTION(".gnu_debuglink resolves <dir>/<name>, <dir>/.debug/<name>, and <debugRoot><dir>/<name> and rejects bad CRC or FIFO")
    {
        // Use an empty debugRoot without .build-id so lookup goes strictly through .gnu_debuglink + CRC32.
        const fs::path noBuildRoot = base / "debug_link_root";
        fs::create_directories(noBuildRoot);

        // 1. <dir>/<name>
        const fs::path dir1 = base / "link_same_dir";
        fs::create_directories(dir1);
        fs::copy_file(strippedWithLink, dir1 / "app");
        fs::copy_file(debugFile, dir1 / "symbols_target.debug");
        {
            ElfImageCache cache(noBuildRoot.string());
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(dir1 / "app", 2001)});
            REQUIRE(loaded[0].image);
            REQUIRE(loaded[0].image->HasSymtab());
            REQUIRE(loaded[0].image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") != nullptr);
            REQUIRE(loaded[0].image->Symbols().FindByName("puts", ElfSymbolKind::PltStub) != nullptr);
        }

        // 2. <dir>/.debug/<name>
        const fs::path dir2 = base / "link_dotdebug_dir";
        fs::create_directories(dir2 / ".debug");
        fs::copy_file(strippedWithLink, dir2 / "app");
        fs::copy_file(debugFile, dir2 / ".debug" / "symbols_target.debug");
        {
            ElfImageCache cache(noBuildRoot.string());
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(dir2 / "app", 2002)});
            REQUIRE(loaded[0].image);
            REQUIRE(loaded[0].image->HasSymtab());
            REQUIRE(loaded[0].image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") != nullptr);
        }

        // 3. <debugRoot><dir>/<name>
        const fs::path dir3 = base / "link_root_dir";
        fs::create_directories(dir3);
        fs::copy_file(strippedWithLink, dir3 / "app");
        const fs::path mirroredDir = noBuildRoot / dir3.relative_path();
        fs::create_directories(mirroredDir);
        fs::copy_file(debugFile, mirroredDir / "symbols_target.debug");
        {
            ElfImageCache cache(noBuildRoot.string());
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(dir3 / "app", 2003)});
            REQUIRE(loaded[0].image);
            REQUIRE(loaded[0].image->HasSymtab());
            REQUIRE(loaded[0].image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") != nullptr);
        }

        // 4. 1-byte corruption fails CRC32 validation and is rejected.
        const fs::path dirBadCrc = base / "link_bad_crc";
        fs::create_directories(dirBadCrc);
        fs::copy_file(strippedWithLink, dirBadCrc / "app");
        auto corruptDebug = ReadFileBytes(debugFile.string());
        REQUIRE_FALSE(corruptDebug.empty());
        corruptDebug.back() ^= std::byte{0x01};
        {
            std::ofstream out(dirBadCrc / "symbols_target.debug", std::ios::binary);
            out.write(reinterpret_cast<const char*>(corruptDebug.data()), static_cast<std::streamsize>(corruptDebug.size()));
        }
        {
            ElfImageCache cache(noBuildRoot.string());
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(dirBadCrc / "app", 2004)});
            REQUIRE(loaded[0].image);
            REQUIRE_FALSE(loaded[0].image->HasSymtab());
            REQUIRE(loaded[0].image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") == nullptr);
        }

        // 5. FIFO at .debug path never blocks.
        const fs::path dirFifo = base / "link_fifo";
        fs::create_directories(dirFifo);
        fs::copy_file(strippedWithLink, dirFifo / "app");
        REQUIRE(mkfifo((dirFifo / "symbols_target.debug").c_str(), 0600) == 0);
        {
            ElfImageCache cache(noBuildRoot.string());
            const auto started = std::chrono::steady_clock::now();
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(dirFifo / "app", 2005)});
            REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
            REQUIRE(loaded[0].image);
            REQUIRE_FALSE(loaded[0].image->HasSymtab());
        }

        // 6. Self-referencing .gnu_debuglink (filename matches the binary itself) is safely skipped.
        const fs::path dirSelf = base / "link_self";
        fs::create_directories(dirSelf);
        fs::copy_file(strippedWithLink, dirSelf / "symbols_target.debug");
        {
            ElfImageCache cache(noBuildRoot.string());
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(dirSelf / "symbols_target.debug", 2006)});
            REQUIRE(loaded[0].image);
            REQUIRE_FALSE(loaded[0].image->HasSymtab());
        }
    }

    SECTION("XDG_CACHE_HOME precedence, 0-byte negative cache, and stripped build-id fallthrough")
    {
        const fs::path xdgDir = base / "xdg_cache";
        const fs::path entryDir = xdgDir / "debuginfod_client" / buildId;
        fs::create_directories(entryDir);
        fs::copy_file(debugFile, entryDir / "debuginfo");
        const ScopedEnvVar setXdg("XDG_CACHE_HOME", xdgDir.c_str());

        {
            ElfImageCache cache((base / "no_sys_debug").string());
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(strippedNoLink, 3001)});
            REQUIRE(loaded[0].image);
            REQUIRE(loaded[0].image->HasSymtab());
            REQUIRE(loaded[0].image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") != nullptr);
        }

        // Setting DEBUGINFOD_CACHE_PATH overrides XDG_CACHE_HOME (no leakage from XDG/HOME).
        {
            const ScopedEnvVar setOverride("DEBUGINFOD_CACHE_PATH", (base / "empty_override_cache").c_str());
            ElfImageCache cache((base / "no_sys_debug").string());
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(strippedNoLink, 3002)});
            REQUIRE(loaded[0].image);
            REQUIRE_FALSE(loaded[0].image->HasSymtab());
        }

        // 0-byte debuginfod negative cache + stripped .build-id file both fall through cleanly to .gnu_debuglink.
        {
            const fs::path fallDir = base / "fallthrough";
            fs::create_directories(fallDir);
            fs::copy_file(strippedWithLink, fallDir / "app");
            fs::copy_file(debugFile, fallDir / "symbols_target.debug");

            const fs::path strippedBuildRoot = base / "stripped_build_root";
            const fs::path strippedBuildDir = strippedBuildRoot / ".build-id" / buildId.substr(0, 2);
            fs::create_directories(strippedBuildDir);
            // Matching Build-ID but NO .symtab (stripped copy).
            fs::copy_file(strippedNoLink, strippedBuildDir / (buildId.substr(2) + ".debug"));

            const fs::path negCache = base / "neg_cache";
            fs::create_directories(negCache / buildId);
            {
                std::ofstream emptyNeg(negCache / buildId / "debuginfo", std::ios::binary);
            }
            const ScopedEnvVar setNeg("DEBUGINFOD_CACHE_PATH", negCache.c_str());

            ElfImageCache cache(strippedBuildRoot.string());
            const auto loaded = cache.Load(getpid(), cache.Generation(), {makeReq(fallDir / "app", 3003)});
            REQUIRE(loaded[0].image);
            REQUIRE(loaded[0].image->HasSymtab());
            REQUIRE(loaded[0].image->Symbols().FindByName("(anonymous namespace)::sym_static_local(int)") != nullptr);
        }
    }

    SECTION("deleted static binary resolves .symtab via tracee-memory PT_NOTE build-id without PT_DYNAMIC")
    {
        const fs::path staticDir = base / "static_sepdebug";
        fs::create_directories(staticDir);
        const fs::path staticBin = staticDir / "static_stripped";
        const fs::path staticDbg = staticDir / "static_target.debug";
        fs::copy_file(FIXTURE("static_target"), staticBin);
        REQUIRE(RunTool({"objcopy", "--only-keep-debug", staticBin.string(), staticDbg.string()}));
        REQUIRE(RunTool({"objcopy", "--strip-all", staticBin.string()}));

        const auto staticParsed = ParseBytes(ReadFileBytes(staticBin.string()), ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(staticParsed.has_value());
        REQUIRE_FALSE(staticParsed->HasDynamic());
        REQUIRE_FALSE(staticParsed->HasSymtab());
        const std::string staticId = staticParsed->BuildId();
        REQUIRE(staticId.size() >= 4);

        const fs::path staticCache = base / "static_cache";
        fs::create_directories(staticCache / staticId);
        fs::copy_file(staticDbg, staticCache / staticId / "debuginfo");
        const ScopedEnvVar setCache("DEBUGINFOD_CACHE_PATH", staticCache.c_str());

        ApiSession s(staticBin.string());
        REQUIRE(s.Started());
        REQUIRE(s.WaitForSystemBreakpoint());
        const pid_t pid = ElfBugGetPid(s.dbg);

        // Locate the first mapped region of static_stripped and query ElfImageCache with a nonexistent path
        // (and mainProgram = false, synthetic inode) so map_files/exe/path all miss and ParseFromTraceeMemory runs.
        uint64_t modBase = 0;
        REQUIRE(ElfBugModBaseFromName(s.dbg, "static_stripped", &modBase));
        uint64_t firstEnd = 0;
        const std::string maps = procfs::ReadFile(procfs::Path(pid, "maps"));
        for(const std::string_view line : procfs::Split(maps, '\n'))
        {
            const auto entry = procfs::ParseMapsLine(line);
            if(entry && entry->start == modBase)
            {
                firstEnd = entry->end;
                break;
            }
        }
        REQUIRE(firstEnd > modBase);

        auto hdrs = ParseBytes(ReadFileBytes(staticBin.string()), ElfImage::Parts::Headers);
        REQUIRE(hdrs.has_value());
        const auto bias = hdrs->LoadBias(modBase, 0);
        REQUIRE(bias.has_value());
        const ImageRequest req{{0, 999999}, "/nonexistent/deleted_static", modBase, firstEnd, false,
            std::make_shared<const ElfImage>(std::move(*hdrs)), *bias};

        ElfImageCache cache((base / "no_sys_debug").string());
        const auto loaded = cache.Load(pid, cache.Generation(), {req});
        REQUIRE(loaded.size() == 1);
        REQUIRE(loaded[0].image);
        REQUIRE(loaded[0].image->HasSymtab());
        REQUIRE(loaded[0].image->Symbols().FindByName("main") != nullptr);
    }

    SECTION("live ApiSession resolves stripped binary via DEBUGINFOD_CACHE_PATH and .gnu_debuglink")
    {
        // 1. Live stripped binary with build-id in DEBUGINFOD_CACHE_PATH.
        const fs::path cacheDir = base / "debuginfod_cache";
        fs::create_directories(cacheDir / buildId);
        fs::copy_file(debugFile, cacheDir / buildId / "debuginfo");
        {
            const ScopedEnvVar setCache("DEBUGINFOD_CACHE_PATH", cacheDir.c_str());
            ApiSession s(strippedNoLink.string());
            REQUIRE(s.Started());
            REQUIRE(s.WaitForSystemBreakpoint());
            REQUIRE(ElfBugResolveImages(s.dbg, true));

            uint64_t staticLocal = 0;
            uint64_t mainAddr = 0;
            uint64_t pltPuts = 0;
            REQUIRE(ElfBugResolveSymbol(s.dbg, "(anonymous namespace)::sym_static_local(int)", &staticLocal));
            REQUIRE(ElfBugResolveSymbol(s.dbg, "main", &mainAddr));
            REQUIRE(ElfBugResolveSymbol(s.dbg, "JMP.&puts", &pltPuts));
            REQUIRE(staticLocal != 0);
            REQUIRE(mainAddr != 0);
            REQUIRE(pltPuts != 0);
        }

        // 2. Live stripped binary with .gnu_debuglink in <dir>/.debug/<name>.
        const fs::path liveDir = base / "live_debuglink";
        fs::create_directories(liveDir / ".debug");
        const fs::path liveBin = liveDir / "stripped_target";
        fs::copy_file(strippedWithLink, liveBin);
        fs::copy_file(debugFile, liveDir / ".debug" / "symbols_target.debug");
        {
            ApiSession s(liveBin.string());
            REQUIRE(s.Started());
            REQUIRE(s.WaitForSystemBreakpoint());
            REQUIRE(ElfBugResolveImages(s.dbg, true));

            uint64_t staticLocal = 0;
            uint64_t pltPuts = 0;
            REQUIRE(ElfBugResolveSymbol(s.dbg, "(anonymous namespace)::sym_static_local(int)", &staticLocal));
            REQUIRE(ElfBugResolveSymbol(s.dbg, "JMP.&puts", &pltPuts));
            REQUIRE(staticLocal != 0);
            REQUIRE(pltPuts != 0);
        }
    }

    SECTION("deleted stripped dlopen library resolves .symtab via tracee-memory PT_NOTE build-id")
    {
        const fs::path dlDir = base / "deleted_stripped_so";
        fs::create_directories(dlDir);
        const fs::path target = dlDir / "mem_map_target";
        const fs::path lib = dlDir / "libmm_gap.so";
        const fs::path libDebug = dlDir / "libmm_gap.so.debug";
        fs::copy_file(FIXTURE("mem_map_target"), target);
        fs::copy_file(FIXTURE("libmm_gap.so"), lib);
        REQUIRE(RunTool({"objcopy", "--only-keep-debug", lib.string(), libDebug.string()}));
        REQUIRE(RunTool({"objcopy", "--strip-all", lib.string()}));

        const auto libImg = ParseBytes(ReadFileBytes(lib.string()), ElfImage::Parts::HeadersSectionsAndSymbols);
        REQUIRE(libImg.has_value());
        REQUIRE_FALSE(libImg->HasSymtab());
        REQUIRE(libImg->Symbols().FindByName("deregister_tm_clones") == nullptr);
        const std::string libBuildId = libImg->BuildId();
        REQUIRE(libBuildId.size() >= 4);

        const fs::path cacheDir = base / "deleted_so_cache";
        fs::create_directories(cacheDir / libBuildId);
        fs::copy_file(libDebug, cacheDir / libBuildId / "debuginfo");
        const ScopedEnvVar setCache("DEBUGINFOD_CACHE_PATH", cacheDir.c_str());

        ApiSession s(target.string());
        RunMemMapToParked(s);
        RequestMemMap(s, "mm_load_gap", 1);
        REQUIRE(s.Pause());

        // Delete the stripped library before symbol resolution so ElfImageCache uses ParseFromTraceeMemory + PT_NOTE build-id.
        fs::remove(lib);

        REQUIRE(ElfBugResolveImages(s.dbg, true));
        uint64_t exported = 0;
        uint64_t localSym = 0;
        REQUIRE(ElfBugResolveSymbol(s.dbg, "libmm_gap:mm_gap_code", &exported));
        REQUIRE(ElfBugResolveSymbol(s.dbg, "libmm_gap:deregister_tm_clones", &localSym));
        REQUIRE(exported != 0);
        REQUIRE(localSym != 0);
    }
}
