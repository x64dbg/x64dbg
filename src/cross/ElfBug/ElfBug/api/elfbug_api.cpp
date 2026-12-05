#include <ElfBug/api/elfbug_api.h>
#include <ElfBug/core/Session.h>
#include <ElfBug/process/ProcessList.h>
#include <ElfBug/types/Utf8.h>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

namespace
{
    constexpr size_t kNoRegister = static_cast<size_t>(-1);

    size_t registerOffset(const char* name)
    {
        struct RegisterName
        {
            const char* name;
            size_t offset;
        };
        static constexpr RegisterName offsets[] =
        {
            {"csp", offsetof(user_regs_struct, rsp)}, {"rsp", offsetof(user_regs_struct, rsp)},
            {"cip", offsetof(user_regs_struct, rip)}, {"rip", offsetof(user_regs_struct, rip)},
            {"rax", offsetof(user_regs_struct, rax)}, {"rbx", offsetof(user_regs_struct, rbx)},
            {"rcx", offsetof(user_regs_struct, rcx)}, {"rdx", offsetof(user_regs_struct, rdx)},
            {"rsi", offsetof(user_regs_struct, rsi)}, {"rdi", offsetof(user_regs_struct, rdi)},
            {"rbp", offsetof(user_regs_struct, rbp)},
            {"r8", offsetof(user_regs_struct, r8)},   {"r9", offsetof(user_regs_struct, r9)},
            {"r10", offsetof(user_regs_struct, r10)}, {"r11", offsetof(user_regs_struct, r11)},
            {"r12", offsetof(user_regs_struct, r12)}, {"r13", offsetof(user_regs_struct, r13)},
            {"r14", offsetof(user_regs_struct, r14)}, {"r15", offsetof(user_regs_struct, r15)},
        };
        for(const auto & entry : offsets)
        {
            if(std::strcmp(entry.name, name) == 0)
                return entry.offset;
        }
        return kNoRegister;
    }

    void copyString(char* dest, const size_t size, const std::string_view source)
    {
        if(size == 0)
            return;
        const std::string_view kept = ElfBug::Utf8Prefix(source, size - 1);
        if(!kept.empty())
            std::memcpy(dest, kept.data(), kept.size());
        dest[kept.size()] = '\0';
    }

    ElfBugArch toApiArch(const ElfBug::Arch arch)
    {
        switch(arch)
        {
        case ElfBug::Arch::X86_64:
            return ElfBugArch_X86_64;
        case ElfBug::Arch::I386:
            return ElfBugArch_I386;
        default:
            return ElfBugArch_Unknown;
        }
    }

    ElfBugRegionType toApiRegionType(const ElfBug::RegionType type)
    {
        switch(type)
        {
        case ElfBug::RegionType::Image:
            return ElfBugRegionType_Image;
        case ElfBug::RegionType::Mapped:
            return ElfBugRegionType_Mapped;
        default:
            return ElfBugRegionType_Private;
        }
    }

    ElfBugParty toApiParty(const ElfBug::Party party)
    {
        return party == ElfBug::Party::System ? ElfBugParty_System : ElfBugParty_User;
    }

    ElfBugSymbolKind toApiSymbolKind(const ElfBug::ElfSymbolKind kind)
    {
        switch(kind)
        {
        case ElfBug::ElfSymbolKind::Function:
            return ElfBugSymbol_Function;
        case ElfBug::ElfSymbolKind::Object:
            return ElfBugSymbol_Object;
        case ElfBug::ElfSymbolKind::PltStub:
            return ElfBugSymbol_PltStub;
        case ElfBug::ElfSymbolKind::Import:
            return ElfBugSymbol_Import;
        case ElfBug::ElfSymbolKind::Other:
        default:
            return ElfBugSymbol_Other;
        }
    }

    ElfBugSymbolInfo toApiSymbolInfo(const ElfBug::ResolvedSymbol & sym)
    {
        ElfBugSymbolInfo info = {};
        info.address = sym.address;
        info.size = sym.size;
        info.offset = sym.offset;
        info.kind = toApiSymbolKind(sym.kind);
        copyString(info.name, sizeof(info.name), sym.name);
        copyString(info.decorated_name, sizeof(info.decorated_name), sym.decoratedName);
        copyString(info.module_name, sizeof(info.module_name), sym.moduleName);
        return info;
    }

    ElfBugModuleInfo toApiModuleInfo(const ElfBug::ModuleInfo & mod)
    {
        ElfBugModuleInfo info = {};
        info.base = mod.base;
        info.size = mod.size;
        info.code_base = mod.codeBase;
        info.party = toApiParty(mod.party);
        info.symbol_count = mod.symbolCount;
        copyString(info.name, sizeof(info.name), mod.name);
        copyString(info.path, sizeof(info.path), mod.path);
        return info;
    }

    ElfBugModuleSymbol toApiModuleSymbol(const ElfBug::ModuleSymbol & sym)
    {
        ElfBugModuleSymbol info = {};
        info.address = sym.address;
        info.size = sym.size;
        info.kind = toApiSymbolKind(sym.kind);
        copyString(info.name, sizeof(info.name), sym.name);
        copyString(info.decorated_name, sizeof(info.decorated_name), sym.decoratedName);
        return info;
    }

    ElfBugMemoryPage toApiPage(const ElfBug::MemoryPage & row)
    {
        ElfBugMemoryPage page = {};
        page.base = row.base;
        page.size = row.size;
        page.module_base = row.moduleBase;
        page.type = toApiRegionType(row.type);
        page.party = toApiParty(row.party);
        copyString(page.perms, sizeof(page.perms), row.perms);
        copyString(page.section, sizeof(page.section), row.section);
        copyString(page.sections, sizeof(page.sections), row.sections);
        copyString(page.info, sizeof(page.info), row.info);
        return page;
    }

    ElfBugBreakpointType toApiBreakpointType(const ElfBug::BreakpointType type)
    {
        switch(type)
        {
        case ElfBug::BreakpointType::Software:
        default:
            return ElfBugBreakpoint_Software;
        }
    }

    ElfBugBreakpointInfo toApiBreakpoint(const ElfBug::BreakpointInfo & bp)
    {
        ElfBugBreakpointInfo info = {};
        info.address = bp.address;
        info.type = toApiBreakpointType(bp.type);
        info.enabled = bp.enabled;
        info.singleshot = bp.singleshot;
        info.hit_count = bp.hitCount;
        return info;
    }

    ElfBugThreadInfo toApiThread(const ElfBug::ThreadSnapshot & thread)
    {
        ElfBugThreadInfo info = {};
        info.tid = thread.tid;
        info.number = thread.number;
        info.rip = thread.rip;
        info.fs_base = thread.fsBase;
        info.user_time_ms = thread.userTimeMs;
        info.kernel_time_ms = thread.kernelTimeMs;
        info.start_time_ms = thread.startTimeMs;
        info.nice = thread.nice;
        info.policy = thread.policy;
        info.rt_priority = thread.rtPriority;
        info.suspend_count = thread.suspendCount;
        copyString(info.name, sizeof(info.name), thread.name);
        copyString(info.wait_reason, sizeof(info.wait_reason), thread.waitReason);
        return info;
    }

    void toApiRegisters(const user_regs_struct & native, ElfBugRegisters & out)
    {
        out.rax = native.rax;
        out.rbx = native.rbx;
        out.rcx = native.rcx;
        out.rdx = native.rdx;
        out.rbp = native.rbp;
        out.rsp = native.rsp;
        out.rsi = native.rsi;
        out.rdi = native.rdi;
        out.r8  = native.r8;
        out.r9  = native.r9;
        out.r10 = native.r10;
        out.r11 = native.r11;
        out.r12 = native.r12;
        out.r13 = native.r13;
        out.r14 = native.r14;
        out.r15 = native.r15;
        out.rip = native.rip;
        out.eflags = native.eflags;
        out.cs = static_cast<uint16_t>(native.cs);
        out.ds = static_cast<uint16_t>(native.ds);
        out.es = static_cast<uint16_t>(native.es);
        out.fs = static_cast<uint16_t>(native.fs);
        out.gs = static_cast<uint16_t>(native.gs);
        out.ss = static_cast<uint16_t>(native.ss);
        out.fs_base = native.fs_base;
        out.gs_base = native.gs_base;
    }
}

struct ElfBugDebugger : ElfBug::Session
{
    void SetCallbacks(const ElfBugCallbacks & callbacks) { mCb = callbacks; }

protected:
    void onCreateProcess(const pid_t pid, const uint64_t ep) override
    {
        if(mCb.onCreateProcess)
            mCb.onCreateProcess(pid, ep, mCb.userdata);
    }

    void onExitProcess(const int exitCode) override
    {
        if(mCb.onExitProcess)
            mCb.onExitProcess(exitCode, mCb.userdata);
    }

    void onCreateThread(const pid_t tid) override
    {
        if(mCb.onCreateThread)
            mCb.onCreateThread(tid, mCb.userdata);
    }

    void onExitThread(const pid_t tid) override
    {
        if(mCb.onExitThread)
            mCb.onExitThread(tid, mCb.userdata);
    }

    void onSystemBreakpoint() override
    {
        if(mCb.onSystemBreakpoint)
            mCb.onSystemBreakpoint(mCb.userdata);
    }

    void onAttachBreakpoint() override
    {
        if(mCb.onAttachBreakpoint)
            mCb.onAttachBreakpoint(mCb.userdata);
    }

    void onDetach() override
    {
        if(mCb.onDetach)
            mCb.onDetach(mCb.userdata);
    }

    void onExec() override
    {
        if(mCb.onExec)
            mCb.onExec(mCb.userdata);
    }

    void onBreakpoint(const ElfBug::BreakpointInfo & info) override
    {
        if(mCb.onBreakpoint)
            mCb.onBreakpoint(info.address, mCb.userdata);
    }

    void onStep() override
    {
        if(mCb.onStep)
            mCb.onStep(mCb.userdata);
    }

    void onPaused() override
    {
        if(mCb.onPaused)
            mCb.onPaused(mCb.userdata);
    }

    void onException(const int signal, const uint64_t address) override
    {
        if(mCb.onException)
            mCb.onException(signal, address, mCb.userdata);
    }

    void onSignalFiltered(const int signal, const pid_t tid, const bool passed) override
    {
        if(mCb.onSignalFiltered)
            mCb.onSignalFiltered(signal, tid, passed, mCb.userdata);
    }

    void onInternalError(const std::string & error) override
    {
        if(mCb.onError)
            mCb.onError(error.c_str(), mCb.userdata);
    }

    void onDebugString(const std::string & text) override
    {
        if(mCb.onDebugString)
            mCb.onDebugString(text.c_str(), mCb.userdata);
    }

private:
    ElfBugCallbacks mCb = {};
};

extern "C" {

    uint32_t ElfBugEnumProcesses(ElfBugProcessInfo* list, const uint32_t capacity)
    {
        const auto entries = ElfBug::EnumProcesses();
        const auto count = static_cast<uint32_t>(entries.size());
        if(list)
        {
            const uint32_t n = std::min(count, capacity);
            for(uint32_t i = 0; i < n; ++i)
            {
                const auto & entry = entries[i];
                ElfBugProcessInfo & info = list[i];
                info = {};
                info.pid = entry.pid;
                info.arch = toApiArch(entry.arch);
                info.traced = entry.traced;
                copyString(info.name, sizeof(info.name), entry.name);
                copyString(info.path, sizeof(info.path), entry.path);
                copyString(info.command_line, sizeof(info.command_line), entry.commandLine);
            }
        }
        return count;
    }

    ElfBugDebugger* ElfBugCreate(const ElfBugCallbacks* callbacks)
    {
        auto* dbg = new ElfBugDebugger();
        if(callbacks)
            dbg->SetCallbacks(*callbacks);
        return dbg;
    }

    void ElfBugDestroy(ElfBugDebugger* dbg)
    {
        delete dbg;
    }

    bool ElfBugInit(ElfBugDebugger* dbg, const char* path)
    {
        return dbg && dbg->Init(path);
    }

    bool ElfBugInitEx(ElfBugDebugger* dbg, const char* path,
                      const char* const* argv, const char* workingDirectory)
    {
        return dbg && dbg->Init(path, argv, workingDirectory);
    }

    bool ElfBugAttach(ElfBugDebugger* dbg, const pid_t pid)
    {
        return dbg && dbg->Attach(pid);
    }

    void ElfBugStart(ElfBugDebugger* dbg)
    {
        if(dbg)
            dbg->Start();
    }

    bool ElfBugContinue(ElfBugDebugger* dbg)
    {
        return dbg && dbg->Continue();
    }

    bool ElfBugStepInto(ElfBugDebugger* dbg)
    {
        return dbg && dbg->StepInto();
    }

    bool ElfBugStepOver(ElfBugDebugger* dbg)
    {
        return dbg && dbg->StepOver();
    }

    void ElfBugPause(ElfBugDebugger* dbg)
    {
        if(dbg)
            dbg->Pause();
    }

    bool ElfBugStop(ElfBugDebugger* dbg)
    {
        return dbg && dbg->Stop();
    }

    bool ElfBugDetach(ElfBugDebugger* dbg)
    {
        return dbg && dbg->Detach();
    }

    bool ElfBugGetRegisters(const ElfBugDebugger* dbg, ElfBugRegisters* regs)
    {
        if(!dbg || !regs)
            return false;
        user_regs_struct native{};
        if(!dbg->ReadRegisters(native))
            return false;
        toApiRegisters(native, *regs);
        return true;
    }

    pid_t ElfBugGetPid(const ElfBugDebugger* dbg)
    {
        return dbg ? dbg->Pid() : 0;
    }

    bool ElfBugIsPaused(const ElfBugDebugger* dbg)
    {
        return dbg && dbg->IsPaused();
    }

    pid_t ElfBugGetCurrentTid(const ElfBugDebugger* dbg)
    {
        return dbg ? dbg->CurrentTid() : 0;
    }

    uint32_t ElfBugGetThreadList(const ElfBugDebugger* dbg, ElfBugThreadInfo* list, const uint32_t capacity)
    {
        if(!dbg)
            return 0;
        if(!list || capacity == 0)
            return static_cast<uint32_t>(dbg->ThreadCount());
        const auto threads = dbg->Threads();
        const auto count = static_cast<uint32_t>(threads.size());
        const uint32_t n = std::min(count, capacity);
        for(uint32_t i = 0; i < n; ++i)
            list[i] = toApiThread(threads[i]);
        return count;
    }

    uint32_t ElfBugGetThreadIds(const ElfBugDebugger* dbg, pid_t* tids, const uint32_t capacity)
    {
        if(!dbg)
            return 0;
        const auto ids = dbg->ThreadIds();
        const auto count = static_cast<uint32_t>(ids.size());
        if(tids)
        {
            const uint32_t n = std::min(count, capacity);
            for(uint32_t i = 0; i < n; ++i)
                tids[i] = ids[i];
        }
        return count;
    }

    bool ElfBugSwitchThread(ElfBugDebugger* dbg, const pid_t tid)
    {
        return dbg && dbg->SwitchThread(tid);
    }

    bool ElfBugSetThreadSuspended(ElfBugDebugger* dbg, const pid_t tid, const bool suspended)
    {
        return dbg && dbg->SetThreadSuspended(tid, suspended);
    }

    ElfBugArch ElfBugGetArch(const ElfBugDebugger* dbg)
    {
        return dbg ? toApiArch(dbg->GetArch()) : ElfBugArch_Unknown;
    }

    bool ElfBugMemRead(const ElfBugDebugger* dbg, const uint64_t addr, void* dest, const uint64_t size)
    {
        return dbg && dbg->MemRead(addr, dest, static_cast<size_t>(size));
    }

    bool ElfBugMemWrite(const ElfBugDebugger* dbg, const uint64_t addr, const void* src, const uint64_t size)
    {
        return dbg && dbg->MemWrite(addr, src, static_cast<size_t>(size));
    }

    bool ElfBugSetRegister(ElfBugDebugger* dbg, const char* name, const uint64_t value)
    {
        if(!dbg || !name)
            return false;
        const size_t offset = registerOffset(name);
        if(offset == kNoRegister)
            return false;
        return dbg->SetRegister(offset, value);
    }

    bool ElfBugMemFindBaseAddr(const ElfBugDebugger* dbg, const uint64_t addr, uint64_t* base, uint64_t* size)
    {
        if(!dbg || !base || !size)
            return false;
        return dbg->FindBaseAddr(addr, *base, *size);
    }

    bool ElfBugMemIsCodePtr(const ElfBugDebugger* dbg, const uint64_t addr)
    {
        return dbg && dbg->IsCodePtr(addr);
    }

    bool ElfBugMemIsValidPtr(const ElfBugDebugger* dbg, const uint64_t addr)
    {
        return dbg && dbg->IsValidPtr(addr);
    }

    uint32_t ElfBugGetMemoryMap(const ElfBugDebugger* dbg, const bool sectionView, ElfBugMemoryPage* pages, const uint32_t capacity)
    {
        if(!dbg)
            return 0;
        const auto rows = dbg->MemoryPages(sectionView);
        const auto count = static_cast<uint32_t>(rows.size());
        if(pages)
        {
            const uint32_t n = std::min(count, capacity);
            for(uint32_t i = 0; i < n; ++i)
                pages[i] = toApiPage(rows[i]);
        }
        return count;
    }

    bool ElfBugModBaseFromAddr(const ElfBugDebugger* dbg, const uint64_t addr, uint64_t* base)
    {
        if(!dbg || !base)
            return false;
        return dbg->ModBase(addr, *base);
    }

    bool ElfBugModNameFromAddr(const ElfBugDebugger* dbg, const uint64_t addr,
                               char* buf, const uint64_t bufSize, const bool extension)
    {
        if(!dbg || !buf || bufSize == 0)
            return false;

        std::string name;
        if(!dbg->ModName(addr, name, extension) || name.size() + 1 > bufSize)
            return false;

        copyString(buf, bufSize, name);
        return true;
    }

    bool ElfBugModBaseFromName(const ElfBugDebugger* dbg, const char* name, uint64_t* base)
    {
        if(!dbg || !name || !base)
            return false;
        return dbg->ModBaseFromName(name, *base);
    }

    bool ElfBugModPartyFromAddr(const ElfBugDebugger* dbg, const uint64_t addr, ElfBugParty* party)
    {
        if(!dbg || !party)
            return false;
        const auto found = dbg->ModParty(addr);
        if(!found)
            return false;
        *party = toApiParty(*found);
        return true;
    }

    bool ElfBugHasPendingImages(const ElfBugDebugger* dbg, const bool userOnly)
    {
        return dbg && dbg->HasPendingImages(userOnly);
    }

    bool ElfBugResolveImages(const ElfBugDebugger* dbg, const bool userOnly)
    {
        return dbg && dbg->ResolveImages(userOnly);
    }

    bool ElfBugResolveAddress(const ElfBugDebugger* dbg, const uint64_t addr,
                              const bool exactOnly, const bool undecorate, ElfBugSymbolInfo* out)
    {
        if(!dbg || !out)
            return false;
        const auto resolved = dbg->ResolveAddress(addr, exactOnly, undecorate);
        if(!resolved)
            return false;
        *out = toApiSymbolInfo(*resolved);
        return true;
    }

    bool ElfBugResolveSymbol(const ElfBugDebugger* dbg, const char* expr, uint64_t* outAddr)
    {
        if(!dbg || !expr || !outAddr)
            return false;
        const auto resolved = dbg->ResolveSymbol(expr);
        if(!resolved)
            return false;
        *outAddr = *resolved;
        return true;
    }

    uint32_t ElfBugGetModuleList(const ElfBugDebugger* dbg, ElfBugModuleInfo* list, const uint32_t capacity)
    {
        if(!dbg)
            return 0;
        if(!list || capacity == 0)
            return static_cast<uint32_t>(dbg->ModuleCount());
        const auto modules = dbg->Modules();
        const auto count = static_cast<uint32_t>(modules.size());
        const uint32_t n = std::min(count, capacity);
        for(uint32_t i = 0; i < n; ++i)
            list[i] = toApiModuleInfo(modules[i]);
        return count;
    }

    uint32_t ElfBugGetModuleSymbols(const ElfBugDebugger* dbg, const uint64_t modBase,
                                    const bool undecorate, ElfBugModuleSymbol* list, const uint32_t capacity)
    {
        if(!dbg)
            return 0;
        if(!list || capacity == 0)
            return static_cast<uint32_t>(dbg->ModuleSymbolCount(modBase));
        const auto symbols = dbg->ModuleSymbols(modBase, undecorate);
        const auto count = static_cast<uint32_t>(symbols.size());
        const uint32_t n = std::min(count, capacity);
        for(uint32_t i = 0; i < n; ++i)
            list[i] = toApiModuleSymbol(symbols[i]);
        return count;
    }

    bool ElfBugSetBreakpoint(ElfBugDebugger* dbg, const uint64_t addr)
    {
        return dbg && dbg->SetBreakpoint(addr);
    }

    bool ElfBugDeleteBreakpoint(ElfBugDebugger* dbg, const uint64_t addr)
    {
        return dbg && dbg->DeleteBreakpoint(addr);
    }

    bool ElfBugSetBreakpointEnabled(ElfBugDebugger* dbg, const uint64_t addr, const bool enabled)
    {
        return dbg && dbg->SetBreakpointEnabled(addr, enabled);
    }

    bool ElfBugResetBreakpointHitCount(ElfBugDebugger* dbg, const uint64_t addr)
    {
        return dbg && dbg->ResetBreakpointHitCount(addr);
    }

    bool ElfBugHasBreakpoint(const ElfBugDebugger* dbg, const uint64_t addr)
    {
        return dbg && dbg->HasBreakpoint(addr);
    }

    bool ElfBugIsBreakpointEffective(const ElfBugDebugger* dbg, const uint64_t addr)
    {
        return dbg && dbg->IsBreakpointEnabled(addr);
    }

    uint32_t ElfBugGetBreakpoints(const ElfBugDebugger* dbg, ElfBugBreakpointInfo* list, const uint32_t capacity)
    {
        if(!dbg)
            return 0;
        if(!list || capacity == 0)
            return static_cast<uint32_t>(dbg->BreakpointCount());
        const auto bps = dbg->Breakpoints();
        const auto count = static_cast<uint32_t>(bps.size());
        const uint32_t n = std::min(count, capacity);
        for(uint32_t i = 0; i < n; ++i)
            list[i] = toApiBreakpoint(bps[i]);
        return count;
    }

    bool ElfBugIsSignalFilterable(const int signal)
    {
        return ElfBug::SignalFilters::Filterable(signal);
    }

    bool ElfBugGetDefaultSignalFilter(const int signal, ElfBugSignalFilter* filter)
    {
        if(!filter || signal < 1 || signal > ElfBug::SignalFilters::kMaxSignal)
            return false;
        const ElfBug::SignalFilter def = ElfBug::SignalFilters::Default(signal);
        filter->stop = def.stop;
        filter->log = def.log;
        filter->pass = def.pass;
        return true;
    }

    void ElfBugResetSignalFilters(ElfBugDebugger* dbg)
    {
        if(dbg)
            dbg->Signals().Reset();
    }

    bool ElfBugSetSignalFilter(ElfBugDebugger* dbg, const int signal, const ElfBugSignalFilter* filter)
    {
        if(!dbg || !filter || !ElfBug::SignalFilters::Filterable(signal))
            return false;
        dbg->Signals().Set(signal, {filter->stop, filter->log, filter->pass});
        return true;
    }

    bool ElfBugGetSignalFilter(const ElfBugDebugger* dbg, const int signal, ElfBugSignalFilter* filter)
    {
        if(!dbg || !filter || signal < 1 || signal > ElfBug::SignalFilters::kMaxSignal)
            return false;
        const ElfBug::SignalFilter effective = dbg->Signals().Get(signal);
        filter->stop = effective.stop;
        filter->log = effective.log;
        filter->pass = effective.pass;
        return true;
    }

} // extern "C"
