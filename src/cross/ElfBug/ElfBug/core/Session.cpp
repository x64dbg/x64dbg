#include <ElfBug/core/Session.h>
#include <ElfBug/process/ProcFs.h>
#include <algorithm>
#include <cstring>

namespace ElfBug
{
    Arch Session::GetArch() const
    {
        std::shared_lock lock(mProcessMutex);
        return mProcess ? mProcess->arch : Arch::Unknown;
    }

    pid_t Session::CurrentTid() const
    {
        std::shared_lock lock(mProcessMutex);
        if(!mActive.load(std::memory_order_acquire) || !IsPaused() || !mThread)
            return 0;
        return mThread->tid;
    }

    bool Session::ReadRegisters(user_regs_struct & out) const
    {
        std::shared_lock lock(mProcessMutex);
        if(!mActive.load(std::memory_order_acquire) || !mThread)
            return false;
        out = mThread->registers.Native();
        return true;
    }

    bool Session::MemRead(const uint64_t addr, void* dest, const size_t size) const
    {
        if(!dest)
            return false;
        std::shared_lock lock(mProcessMutex);
        if(!mActive.load(std::memory_order_acquire) || !mProcess)
        {
            std::memset(dest, 0, size);
            return false;
        }
        return mProcess->MemRead(addr, dest, size);
    }

    bool Session::MemWrite(const uint64_t addr, const void* src, const size_t size) const
    {
        if(!src)
            return false;
        std::shared_lock lock(mProcessMutex);
        if(!mActive.load(std::memory_order_acquire) || !mProcess)
            return false;
        return mProcess->MemWrite(addr, src, size);
    }

    std::vector<MemoryPage> Session::MemoryPages(const bool sectionView) const
    {
        if(!IsActive())
            return {};

        if(!IsPaused())
        {
            const pid_t pid = Pid();
            if(pid > 0)
            {
                std::unique_lock lock(mMapMutex);
                if(IsActive() && Pid() == pid)
                    mMemoryMap.Rebuild(pid, mThreadPointers);
            }
        }
        ResolveImages(false);
        std::shared_lock lock(mMapMutex);
        return mMemoryMap.Pages(sectionView);
    }

    bool Session::FindBaseAddr(const uint64_t addr, uint64_t & base, uint64_t & size) const
    {
        if(!IsActive())
            return false;

        std::shared_lock lock(mMapMutex);
        const auto* region = mMemoryMap.FindRegion(addr);
        if(!region)
            return false;

        base = region->start;
        size = region->end - region->start;
        return true;
    }

    bool Session::IsCodePtr(const uint64_t addr) const
    {
        if(!IsActive())
            return false;

        std::shared_lock lock(mMapMutex);
        const auto* region = mMemoryMap.FindRegion(addr);
        return region && region->Executable();
    }

    bool Session::IsValidPtr(const uint64_t addr) const
    {
        if(!IsActive())
            return false;

        std::shared_lock lock(mMapMutex);
        const auto* region = mMemoryMap.FindRegion(addr);
        return region && region->Readable();
    }

    bool Session::ModBase(const uint64_t addr, uint64_t & base) const
    {
        if(!IsActive())
            return false;

        std::shared_lock lock(mMapMutex);
        const auto* module = mMemoryMap.FindModule(addr);
        if(!module)
            return false;
        base = module->base;
        return true;
    }

    bool Session::ModName(const uint64_t addr, std::string & name, const bool extension) const
    {
        if(!IsActive())
            return false;

        std::shared_lock lock(mMapMutex);
        const auto* module = mMemoryMap.FindModule(addr);
        if(!module)
            return false;
        name = extension ? std::string(module->FileName()) : module->ShortName();
        return true;
    }

    bool Session::ModBaseFromName(const std::string_view name, uint64_t & base) const
    {
        if(!IsActive())
            return false;

        std::shared_lock lock(mMapMutex);
        return mMemoryMap.ModBaseFromName(name, base);
    }

    std::optional<Party> Session::ModParty(const uint64_t addr) const
    {
        if(!IsActive())
            return std::nullopt;

        std::shared_lock lock(mMapMutex);
        return mMemoryMap.ModParty(addr);
    }

    bool Session::HasPendingImages(const bool userOnly) const
    {
        if(!IsActive())
            return false;

        std::shared_lock lock(mMapMutex);
        return mMemoryMap.HasPendingImages(userOnly);
    }

    bool Session::ResolveImages(const bool userOnly) const
    {
        if(!IsActive())
            return false;

        std::vector<ImageRequest> requests;
        pid_t pid = 0;
        uint64_t generation = 0;
        {
            std::shared_lock lock(mMapMutex);
            requests = mMemoryMap.PendingImages(userOnly);
            pid = Pid();
            generation = mImages.Generation();
        }
        if(requests.empty() || pid <= 0)
            return false;
        const auto images = mImages.Load(pid, generation, requests);
        std::unique_lock lock(mMapMutex);
        if(generation == mImages.Generation())
            return mMemoryMap.AttachImages(images);
        return false;
    }

    std::optional<ResolvedSymbol> Session::ResolveAddress(const uint64_t addr,
            const bool exactOnly,
            const bool undecorate) const
    {
        if(!IsActive())
            return std::nullopt;

        std::shared_ptr<const ElfImage> image;
        uint64_t bias = 0;
        std::string moduleName;
        {
            std::shared_lock lock(mMapMutex);
            const MemoryModule* mod = mMemoryMap.FindModule(addr);
            if(!mod || !mod->image)
                return std::nullopt;
            image = mod->image;
            bias = mod->bias;
            moduleName = mod->ShortName();
        }
        return MemoryMap::ResolveAddressInModule(*image, bias, std::move(moduleName), addr, exactOnly, undecorate);
    }

    std::optional<uint64_t> Session::ResolveSymbol(const std::string_view expr) const
    {
        if(!IsActive())
            return std::nullopt;

        std::vector<MemoryModule> snapshot;
        {
            std::shared_lock lock(mMapMutex);
            snapshot = mMemoryMap.Modules();
        }
        return MemoryMap::ResolveSymbolInModules(snapshot, expr);
    }

    size_t Session::ModuleCount() const
    {
        if(!IsActive())
            return 0;

        std::shared_lock lock(mMapMutex);
        return mMemoryMap.Modules().size();
    }

    std::vector<ModuleInfo> Session::Modules() const
    {
        if(!IsActive())
            return {};

        std::shared_lock lock(mMapMutex);
        return mMemoryMap.ModuleList();
    }

    size_t Session::ModuleSymbolCount(const uint64_t modBase) const
    {
        if(!IsActive())
            return 0;

        std::shared_lock lock(mMapMutex);
        return mMemoryMap.ModuleSymbolCount(modBase);
    }

    std::vector<ModuleSymbol> Session::ModuleSymbols(const uint64_t modBase, const bool undecorate) const
    {
        if(!IsActive())
            return {};

        std::shared_ptr<const ElfImage> image;
        uint64_t bias = 0;
        {
            std::shared_lock lock(mMapMutex);
            for(const auto & mod : mMemoryMap.Modules())
            {
                if(mod.base == modBase)
                {
                    image = mod.image;
                    bias = mod.bias;
                    break;
                }
            }
        }
        if(!image)
            return {};
        return MemoryMap::FormatModuleSymbols(*image, bias, undecorate);
    }

    size_t Session::ThreadCount() const
    {
        std::lock_guard lock(mThreadMutex);
        return mThreadList.size();
    }

    std::vector<ThreadSnapshot> Session::Threads() const
    {
        std::vector<ThreadSnapshot> list;
        {
            std::lock_guard lock(mThreadMutex);
            list = mThreadList;
        }

        const pid_t pid = Pid();
        if(pid <= 0)
            return list;

        for(auto & info : list)
        {
            const procfs::ThreadStat stat = procfs::ReadThreadStat(pid, info.tid);
            info.userTimeMs = stat.userTimeMs;
            info.kernelTimeMs = stat.kernelTimeMs;
            info.startTimeMs = stat.startTimeMs;
            info.nice = stat.nice;
            info.policy = stat.policy;
            info.rtPriority = stat.rtPriority;
            info.name = procfs::ReadThreadName(pid, info.tid);
        }
        return list;
    }

    std::vector<pid_t> Session::ThreadIds() const
    {
        std::lock_guard lock(mThreadMutex);
        std::vector<pid_t> tids;
        tids.reserve(mThreadList.size());
        for(const auto & info : mThreadList)
            tids.push_back(info.tid);
        return tids;
    }

    bool Session::SwitchThread(const pid_t tid)
    {
        if(!IsActive())
            return false;
        return Debugger::SwitchThread(tid);
    }

    bool Session::SetThreadSuspended(const pid_t tid, const bool suspended)
    {
        if(!IsActive())
            return false;
        if(!Debugger::SetThreadSuspended(tid, suspended))
            return false;

        uint32_t count = 0;
        std::string reason;
        bool found = false;
        {
            std::shared_lock lock(mProcessMutex);
            if(mProcess)
            {
                if(const auto* thread = mProcess->FindThread(tid))
                {
                    count = thread->SuspendCount();
                    reason = thread->WaitReason();
                    found = true;
                }
            }
        }
        if(found)
        {
            std::lock_guard lock(mThreadMutex);
            for(auto & info : mThreadList)
            {
                if(info.tid == tid)
                {
                    info.suspendCount = count;
                    info.waitReason = reason;
                }
            }
        }
        return true;
    }

    bool Session::SetBreakpoint(const uint64_t address)
    {
        if(!IsActive())
            return false;
        return Debugger::SetBreakpoint(address);
    }

    bool Session::DeleteBreakpoint(const uint64_t address)
    {
        if(!IsActive())
            return false;
        return Debugger::DeleteBreakpoint(address);
    }

    bool Session::SetBreakpointEnabled(const uint64_t address, const bool enabled)
    {
        if(!IsActive())
            return false;
        return Debugger::SetBreakpointEnabled(address, enabled);
    }

    bool Session::ResetBreakpointHitCount(const uint64_t address)
    {
        if(!IsActive())
            return false;
        return Debugger::ResetBreakpointHitCount(address);
    }

    bool Session::HasBreakpoint(const uint64_t address) const
    {
        if(!IsActive())
            return false;
        return Debugger::HasBreakpoint(address);
    }

    bool Session::IsBreakpointEnabled(const uint64_t address) const
    {
        if(!IsActive())
            return false;
        return Debugger::IsBreakpointEnabled(address);
    }

    std::vector<BreakpointInfo> Session::Breakpoints() const
    {
        if(!IsActive())
            return {};
        return Debugger::Breakpoints();
    }

    bool Session::SetRegister(const size_t offset, const uint64_t value)
    {
        if(!IsActive())
            return false;
        if(!Debugger::SetRegister(offset, value))
            return false;
        refreshThreadList(false);
        return true;
    }

    void Session::cbCreateProcess(const pid_t pid, const uint64_t entryPoint)
    {
        mActivePid.store(pid, std::memory_order_release);
        {
            std::lock_guard lock(mThreadMutex);
            mThreadNumbers.clear();
            mThreadNumbers[pid] = 0;
            mNextThreadNumber = 1;
        }
        snapshotStop(false);
        mActive.store(true, std::memory_order_release);
        onCreateProcess(pid, entryPoint);
    }

    void Session::cbExitProcess(const int exitCode)
    {
        clearSessionSnapshot();
        onExitProcess(exitCode);
    }

    void Session::cbCreateThread(const pid_t tid)
    {
        {
            std::lock_guard lock(mThreadMutex);
            mThreadNumbers[tid] = mNextThreadNumber++;
        }
        refreshThreadList(false);
        onCreateThread(tid);
    }

    void Session::cbExitThread(const pid_t tid)
    {
        {
            std::lock_guard lock(mThreadMutex);
            mThreadNumbers.erase(tid);
        }
        refreshThreadList(false);
        onExitThread(tid);
    }

    void Session::cbSystemBreakpoint()
    {
        if(mThread)
            snapshotStop(true);
        onSystemBreakpoint();
    }

    void Session::cbAttachBreakpoint()
    {
        if(mThread)
            snapshotStop(true);
        onAttachBreakpoint();
    }

    void Session::cbDetach()
    {
        clearSessionSnapshot();
        onDetach();
    }

    void Session::cbExec()
    {
        {
            std::unique_lock lock(mMapMutex);
            mMemoryMap.Clear();
            mThreadPointers.clear();
            mImages.Clear();
        }
        snapshotStop(false);
        onExec();
    }

    void Session::cbBreakpoint(const BreakpointInfo & info)
    {
        snapshotStop(true);
        onBreakpoint(info);
    }

    void Session::cbStep()
    {
        snapshotStop(true);
        onStep();
    }

    void Session::cbPaused()
    {
        snapshotStop(true);
        onPaused();
    }

    void Session::cbException(const int signal, const uint64_t address)
    {
        snapshotStop(true);
        onException(signal, address);
    }

    void Session::cbSignalFiltered(const int signal, const pid_t tid, const bool passed)
    {
        onSignalFiltered(signal, tid, passed);
    }

    void Session::cbInternalError(const std::string & error)
    {
        onInternalError(error);
    }

    void Session::cbDebugString(const std::string & text)
    {
        onDebugString(text);
    }

    void Session::refreshThreadList(const bool withRegisters)
    {
        std::lock_guard threads(mThreadMutex);
        std::vector<ThreadSnapshot> list;
        {
            std::unique_lock lock(mProcessMutex);
            if(mProcess)
            {
                for(auto & [tid, thread] : mProcess->threads)
                {
                    const auto number = mThreadNumbers.find(tid);
                    if(number == mThreadNumbers.end())
                        continue;
                    if(withRegisters && !thread->IsRunning())
                        thread->registers.Read();
                    const auto & native = thread->registers.Native();
                    ThreadSnapshot info;
                    info.tid = tid;
                    info.number = number->second;
                    info.rip = native.rip;
                    info.fsBase = native.fs_base;
                    info.suspendCount = thread->SuspendCount();
                    info.waitReason = thread->WaitReason();
                    list.push_back(std::move(info));
                }
            }
        }
        std::sort(list.begin(), list.end(), [](const ThreadSnapshot & a, const ThreadSnapshot & b)
        {
            return a.number < b.number;
        });
        mThreadList = std::move(list);
    }

    void Session::snapshotStop(const bool withRegisters)
    {
        refreshThreadList(withRegisters);
        std::vector<ThreadPointers> threads;
        {
            std::shared_lock lock(mProcessMutex);
            if(mProcess)
            {
                for(const auto & [tid, thread] : mProcess->threads)
                {
                    const auto & native = thread->registers.Native();
                    threads.push_back({tid, native.rsp, native.fs_base});
                }
            }
        }
        std::sort(threads.begin(), threads.end(), [](const ThreadPointers & a, const ThreadPointers & b)
        {
            return a.tid < b.tid;
        });
        std::unique_lock lock(mMapMutex);
        mThreadPointers = std::move(threads);
        mMemoryMap.Rebuild(Pid(), mThreadPointers);
    }

    void Session::clearSessionSnapshot()
    {
        mActivePid.store(0, std::memory_order_release);
        mActive.store(false, std::memory_order_release);
        {
            std::unique_lock lock(mMapMutex);
            mMemoryMap.Clear();
            mThreadPointers.clear();
            mImages.Clear();
        }
        {
            std::lock_guard lock(mThreadMutex);
            mThreadNumbers.clear();
            mThreadList.clear();
        }
    }
}
