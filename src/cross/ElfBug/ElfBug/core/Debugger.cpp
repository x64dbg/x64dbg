#include <ElfBug/core/Debugger.h>
#include <ElfBug/process/ProcessArch.h>
#include <ElfBug/process/ProcessList.h>
#include <ElfBug/process/ProcFs.h>
#include <sys/eventfd.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ElfBug
{
    Debugger::Debugger()
        : mCmdEventFd(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC))
    {
    }

    Debugger::~Debugger()
    {
        const pid_t pid = mMainPid.load(std::memory_order_acquire);
        if(pid > 0 && mAttachPid == 0)
        {
            kill(pid, SIGKILL);
            WaitPidNoIntr(pid, nullptr, __WALL);
        }
        reapDetachedChildren();
        if(mCmdEventFd >= 0)
            close(mCmdEventFd);
    }

    void Debugger::reapDetachedChildren()
    {
        auto it = mDetachedChildren.begin();
        while(it != mDetachedChildren.end())
        {
            const pid_t reaped = WaitPidNoIntr(*it, nullptr, WNOHANG | __WALL);
            if(reaped == *it || (reaped == -1 && errno == ECHILD))
                it = mDetachedChildren.erase(it);
            else
                ++it;
        }
    }

    void Debugger::resetSessionState()
    {
        mHasLaunchArgs = false;
        mFilePath.clear();
        mArgv.clear();
        mCwd.clear();

        mPaused.store(false, std::memory_order_release);
        mStepPending.store(false, std::memory_order_release);
        mStepOverPending.store(false, std::memory_order_release);
        mStepOver = {};
        mStepResume = {};
        mSilentStepOffs.clear();
        mPendingStops.clear();
        mPendingPauseTid = 0;
        mUnregisteredRunning.clear();
        {
            std::lock_guard pauseLock(mPauseMutex);
            mPendingSuspend.clear();
            mPendingInterrupts.clear();
            mPendingResume.clear();
        }
        cancelPendingCommands();
        if(mCmdEventFd >= 0)
        {
            uint64_t drained = 0;
            while(read(mCmdEventFd, &drained, sizeof(drained)) == -1 && errno == EINTR)
            {
            }
        }
        mAllStopped = false;
        mInStepWait = false;
        mStepOffAddress.reset();
        mPauseRequested.store(false, std::memory_order_release);
        mStopRequested.store(false, std::memory_order_release);
        mDetachRequested.store(false, std::memory_order_release);
        mAttachPid = 0;
        mImageId = {};
        reapDetachedChildren();
    }

    bool Debugger::Init(const char* path, const char* const* argv, const char* workingDirectory)
    {
        if(mIsRunning.load(std::memory_order_acquire))
        {
            cbInternalError("cannot launch '" + std::string(path ? path : "") +
                            "': the debug loop is still running");
            return false;
        }

        resetSessionState();

        if(!path)
            return false;

        if(!workingDirectory)
        {
            const std::string filePath(path);
            struct stat info = {};
            if(stat(path, &info) != 0)
            {
                cbInternalError("cannot execute '" + filePath + "': " + std::string(strerror(errno)));
                return false;
            }
            if(!S_ISREG(info.st_mode))
            {
                cbInternalError("cannot execute '" + filePath + "': not a regular file");
                return false;
            }
            if(access(path, X_OK) != 0)
            {
                if(errno == EACCES && (info.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0)
                    cbInternalError("cannot execute '" + filePath + "': file is not executable, run chmod +x '" + filePath + "'");
                else
                    cbInternalError("cannot execute '" + filePath + "': " + std::string(strerror(errno)));
                return false;
            }
        }

        mFilePath = path;
        mCwd = workingDirectory ? workingDirectory : "";
        if(argv)
        {
            for(const char* const* p = argv; *p != nullptr; ++p)
                mArgv.emplace_back(*p);
        }
        mHasLaunchArgs = true;
        return true;
    }

    bool Debugger::Attach(const pid_t processId)
    {
        if(mIsRunning.load(std::memory_order_acquire))
        {
            cbInternalError("cannot attach to pid " + std::to_string(processId) +
                            ": the debug loop is still running");
            return false;
        }

        resetSessionState();

        if(processId <= 0 || processId == getpid())
        {
            cbInternalError("cannot attach to pid " + std::to_string(processId) +
                            ": not a debuggable process");
            return false;
        }

        std::vector<pid_t> tids;
        if(!ReadTaskList(processId, tids) || tids.empty())
        {
            cbInternalError("cannot attach to pid " + std::to_string(processId) + ": no such process");
            return false;
        }

        if(TracerPid(processId) != 0)
        {
            cbInternalError("cannot attach to pid " + std::to_string(processId) +
                            ": already being debugged");
            return false;
        }

        const Arch arch = DetectArchFromProcExe(processId);
        if(arch != Arch::X86_64)
        {
            cbInternalError("cannot attach to pid " + std::to_string(processId) + ": " +
                            ArchRejectMessage(arch));
            return false;
        }

        mAttachPid = processId;
        return true;
    }

    void Debugger::Start()
    {
        mIsRunning.store(true, std::memory_order_release);
        debugLoop();
    }

    bool Debugger::Continue()
    {
        {
            std::lock_guard lock(mPauseMutex);
            if(!mPaused.load(std::memory_order_acquire))
                return false;
            mStepPending.store(false, std::memory_order_release);
            mStepOverPending.store(false, std::memory_order_release);
            mPaused.store(false, std::memory_order_release);
        }
        mPauseCv.notify_one();
        return true;
    }

    bool Debugger::StepInto()
    {
        {
            std::lock_guard lock(mPauseMutex);
            if(!mPaused.load(std::memory_order_acquire))
                return false;
            {
                std::shared_lock processLock(mProcessMutex);
                if(mThread && mThread->IsSuspended())
                    return false;
            }
            mStepPending.store(true, std::memory_order_release);
            mPaused.store(false, std::memory_order_release);
        }
        mPauseCv.notify_one();
        return true;
    }

    bool Debugger::StepOver()
    {
        {
            std::lock_guard lock(mPauseMutex);
            if(!mPaused.load(std::memory_order_acquire))
                return false;
            {
                std::shared_lock processLock(mProcessMutex);
                if(mThread && mThread->IsSuspended())
                    return false;
            }
            mStepOverPending.store(true, std::memory_order_release);
            mPaused.store(false, std::memory_order_release);
        }
        mPauseCv.notify_one();
        return true;
    }

    bool Debugger::SwitchThread(const pid_t tid)
    {
        std::lock_guard pauseLock(mPauseMutex);
        if(!mPaused.load(std::memory_order_acquire))
            return false;

        std::unique_lock lock(mProcessMutex);
        if(!mProcess)
            return false;
        Thread* thread = mProcess->FindThread(tid);
        if(!thread || thread->IsRunning())
            return false;
        mThread = thread;
        return true;
    }

    bool Debugger::SetThreadSuspended(const pid_t tid, const bool suspended)
    {
        const pid_t tgid = mMainPid.load(std::memory_order_acquire);
        if(tgid <= 0)
            return false;

        std::lock_guard pauseLock(mPauseMutex);

        std::unique_lock lock(mProcessMutex);
        if(!mProcess)
            return false;
        Thread* thread = mProcess->FindThread(tid);
        if(!thread)
            return false;

        if(!suspended)
        {
            thread->Resume();
            if(!thread->IsSuspended())
            {
                thread->SetWaitReason({});
                mPendingInterrupts.erase(tid);
            }
            if(thread->IsSuspended() || mPaused.load(std::memory_order_acquire))
                return true;

            mPendingResume.insert(tid);
            wakeTracer();
            return true;
        }

        mPendingResume.erase(tid);
        if(!thread->IsRunning())
        {
            thread->Suspend();
            thread->SetWaitReason("Suspended");
            return true;
        }

        thread->Suspend();
        thread->SetWaitReason("Suspended");
        mPendingSuspend.insert(tid);
        mPendingInterrupts.insert(tid);
        wakeTracer();
        return true;
    }

    void Debugger::reportPtraceError(const char* op, const int err)
    {
        if(err != 0 && err != ESRCH)
            cbInternalError(std::string(op) + " failed: " + std::string(std::strerror(err)));
    }

    bool Debugger::ptraceCont(const pid_t tid, const int signal)
    {
        if(ptrace(PTRACE_CONT, tid, nullptr, PtraceData(signal)) != -1)
            return true;
        reportPtraceError("PTRACE_CONT", errno);
        return false;
    }

    void Debugger::dispatchBreakpoint(const uint64_t address)
    {
        BreakpointInfo info;
        BreakpointCallback callback;
        if(!mProcess->TakeBreakpointDispatch(address, info, callback))
            return;

        if(info.singleshot)
            deleteBreakpoint(address);

        if(callback)
            callback(info);

        cbBreakpoint(info);
    }

    void Debugger::clearBreakpointTracking(const uint64_t address)
    {
        std::erase_if(mSilentStepOffs, [address](const SilentStepOff & silent)
        {
            return silent.address == address && !silent.ownsInternal;
        });
        std::unique_lock lock(mProcessMutex);
        if(!mProcess)
            return;
        for(const auto & [tid, thread] : mProcess->threads)
        {
            (void)tid;
            if(thread->HasPendingBreakpoint() && thread->PendingBreakpoint() == address)
            {
                thread->ClearPendingBreakpoint();
                thread->SetAtBreakpoint(false);
            }
        }
    }

    bool Debugger::isAddressLifted(const uint64_t address) const
    {
        if(mStepOffAddress && *mStepOffAddress == address)
            return true;
        std::shared_lock lock(mProcessMutex);
        if(!mProcess)
            return false;
        for(const auto & [tid, thread] : mProcess->threads)
        {
            (void)tid;
            if(thread->LiftedBreakpoint() == address)
                return true;
        }
        return false;
    }

    bool Debugger::disarmUserBreakpointSafely(const uint64_t address, const std::function<bool()> & mutate)
    {
        if(!mProcess)
            return false;

        const bool wasAllStopped = mAllStopped;
        std::vector<pid_t> previouslyRunning;
        const bool willDisarm = !mInStepWait && mProcess->WillDisarmOnUserDisable(address);
        if(willDisarm)
        {
            std::shared_lock lock(mProcessMutex);
            for(const auto & [tid, thread] : mProcess->threads)
            {
                if(thread->IsRunning())
                    previouslyRunning.push_back(tid);
            }
        }
        const bool stopRunning = !previouslyRunning.empty() ||
                                 (willDisarm && !wasAllStopped && !mUnregisteredRunning.empty());
        if(stopRunning && !stopAllThreads(0, true))
            return false;

        const bool ok = mutate();

        if(stopRunning && mProcess && mIsRunning.load(std::memory_order_acquire))
        {
            auto findEnabledPendingBreakpoint = [&]() -> Thread*
            {
                while(Thread* queued = findPendingBreakpointThread())
                {
                    if(mProcess->IsUserBreakpointEnabled(queued->PendingBreakpoint()))
                        return queued;
                    queued->ClearPendingBreakpoint();
                }
                return nullptr;
            };
            auto findStoppingPendingSignal = [&]() -> Thread*
            {
                while(Thread* queued = findPendingSignalThread())
                {
                    const SignalDecision decision = decideParkedSignal(queued);
                    if(decision.stop)
                        return queued;
                    const OwedSignal owed = queued->Owed();
                    std::unique_lock lock(mProcessMutex);
                    queued->SetPendingSignal(OwedSignal(decision.deliver, ParkedSignal::Filtered, owed.Info(), owed.Address()));
                }
                return nullptr;
            };

            if(mStopRequested.load(std::memory_order_acquire) ||
                    mDetachRequested.load(std::memory_order_acquire) ||
                    mPauseRequested.load(std::memory_order_acquire) ||
                    !mPendingStops.empty())
            {
                // Leave threads stopped so debugLoop / drainTracerRequests handles the pending stop or request.
            }
            else if(Thread* queued = findEnabledPendingBreakpoint())
            {
                requestPause(queued->tid);
            }
            else if(Thread* queuedSig = findStoppingPendingSignal())
            {
                requestPause(queuedSig->tid);
            }
            else if(wasAllStopped)
            {
                for(const pid_t tid : previouslyRunning)
                {
                    if(!mProcess || !mIsRunning.load(std::memory_order_acquire))
                        break;

                    bool isSingleStepping = false;
                    {
                        std::shared_lock lock(mProcessMutex);
                        Thread* thread = mProcess->FindThread(tid);
                        if(!thread || thread->IsRunning() || thread->IsSuspended())
                            continue;
                        isSingleStepping = thread->IsSingleStepping();
                    }

                    if(isSingleStepping)
                    {
                        int stepError = 0;
                        {
                            std::unique_lock lock(mProcessMutex);
                            Thread* thread = mProcess ? mProcess->FindThread(tid) : nullptr;
                            if(!thread || thread->IsRunning() || thread->IsSuspended())
                                continue;
                            const OwedSignal delivered = resolveForDelivery(thread->TakePendingSignal());
                            restoreSignalInfo(tid, delivered);
                            if(delivered.Signal() != 0)
                                thread->SetStepsPushf(false);
                            if(thread->StepInto(delivered.Signal()))
                                thread->SetRunning(true);
                            else
                                stepError = errno;
                        }
                        reportPtraceError("PTRACE_SINGLESTEP", stepError);
                    }
                    else if(!resumeStoppedThread(tid))
                    {
                        break;
                    }
                }

                if(mProcess && mIsRunning.load(std::memory_order_acquire) &&
                        mPendingStops.empty() && mPendingPauseTid == 0 && !anyThreadRunning())
                {
                    pid_t pauseTid = 0;
                    {
                        std::unique_lock lock(mProcessMutex);
                        if(mThread && mProcess->FindThread(mThread->tid) == mThread)
                            pauseTid = mThread->tid;
                        else if(!previouslyRunning.empty() && mProcess->FindThread(previouslyRunning.front()))
                        {
                            mThread = mProcess->FindThread(previouslyRunning.front());
                            pauseTid = mThread->tid;
                        }
                        else if(!mProcess->threads.empty())
                        {
                            mThread = mProcess->threads.begin()->second.get();
                            pauseTid = mThread->tid;
                        }
                    }
                    if(pauseTid != 0)
                    {
                        cancelStepOverIfOwner(pauseTid);
                        abandonSingleStep(pauseTid);
                        beginPause();
                        cbPaused();
                        requestPause(pauseTid);
                    }
                }
            }
            else if(resumeAllThreads(0))
            {
                mAllStopped = false;
            }
        }
        return ok;
    }

    bool Debugger::deleteBreakpoint(const uint64_t address)
    {
        if(!mProcess || !mProcess->DeleteBreakpoint(address))
            return false;
        if(!mProcess->HasBreakpoint(address))
            clearBreakpointTracking(address);
        return true;
    }

    bool Debugger::releaseInternalBreakpoint(const uint64_t address)
    {
        if(!mProcess || !mProcess->ReleaseInternalBreakpoint(address))
            return false;
        if(!mProcess->HasBreakpoint(address))
            clearBreakpointTracking(address);
        return true;
    }

    bool Debugger::readRegisters(Thread* thread)
    {
        std::unique_lock lock(mProcessMutex);
        return thread && thread->registers.Read();
    }

    bool Debugger::setRip(Thread* thread, const uint64_t address)
    {
        std::unique_lock lock(mProcessMutex);
        if(!thread)
            return false;
        const uint64_t previous = thread->registers.Rip();
        thread->registers.SetRip(address);
        if(thread->registers.Write())
            return true;
        const int err = errno;
        thread->registers.SetRip(previous);
        errno = err;
        return false;
    }

    void Debugger::wakeTracer() const
    {
        if(mCmdEventFd < 0)
            return;
        constexpr uint64_t one = 1;
        const ssize_t ignored = write(mCmdEventFd, &one, sizeof(one));
        (void)ignored;
    }

    bool Debugger::runOnTracer(std::function<bool()> fn)
    {
        if(!mIsRunning.load(std::memory_order_acquire) ||
                mMainPid.load(std::memory_order_acquire) <= 0)
            return false;

        if(mTracerThread.load(std::memory_order_acquire) == std::this_thread::get_id())
            return fn();

        auto cmd = std::make_shared<TracerCommand>();
        cmd->fn = std::move(fn);

        {
            std::lock_guard lock(mCommandMutex);
            if(!mIsRunning.load(std::memory_order_acquire))
                return false;
            mCommands.push_back(cmd);
        }

        {
            std::lock_guard pauseLock(mPauseMutex);
            mPauseCv.notify_one();
        }
        wakeTracer();

        std::unique_lock lock(mCommandMutex);
        mCommandCv.wait(lock, [&] { return cmd->done; });
        return cmd->ok;
    }

    bool Debugger::hasPendingCommands()
    {
        std::lock_guard lock(mCommandMutex);
        return !mCommands.empty();
    }

    void Debugger::drainCommands()
    {
        std::deque<std::shared_ptr<TracerCommand>> pending;
        {
            std::lock_guard lock(mCommandMutex);
            if(mCommands.empty())
                return;
            pending.swap(mCommands);
        }

        for(const auto & cmd : pending)
        {
            const bool ok = cmd->fn();
            {
                std::lock_guard lock(mCommandMutex);
                cmd->ok = ok;
                cmd->done = true;
            }
            mCommandCv.notify_all();
        }
    }

    void Debugger::cancelPendingCommands()
    {
        std::lock_guard lock(mCommandMutex);
        if(mCommands.empty())
            return;
        for(const auto & cmd : mCommands)
        {
            cmd->ok = false;
            cmd->done = true;
        }
        mCommands.clear();
        mCommandCv.notify_all();
    }

    bool Debugger::SetBreakpoint(const uint64_t address)
    {
        return runOnTracer([this, address]
        {
            if(!mProcess)
                return false;
            return mProcess->SetBreakpoint(address, false, !isAddressLifted(address));
        });
    }

    bool Debugger::DeleteBreakpoint(const uint64_t address)
    {
        return runOnTracer([this, address]
        {
            if(!mProcess || !mProcess->HasUserBreakpoint(address))
                return false;
            return disarmUserBreakpointSafely(address, [this, address]
            {
                return deleteBreakpoint(address);
            });
        });
    }

    bool Debugger::SetBreakpointEnabled(const uint64_t address, const bool enabled)
    {
        return runOnTracer([this, address, enabled]
        {
            if(!mProcess || !mProcess->HasUserBreakpoint(address))
                return false;

            if(enabled)
                return mProcess->SetBreakpointEnabled(address, true, !isAddressLifted(address));

            if(!mProcess->IsUserBreakpointEnabled(address))
                return true;

            return disarmUserBreakpointSafely(address, [this, address]
            {
                if(!mProcess || !mProcess->SetBreakpointEnabled(address, false))
                    return false;
                if(!mProcess->HasBreakpoint(address))
                    clearBreakpointTracking(address);
                return true;
            });
        });
    }

    bool Debugger::ResetBreakpointHitCount(const uint64_t address)
    {
        std::shared_lock lock(mProcessMutex);
        return mProcess && mProcess->ResetBreakpointHitCount(address);
    }

    bool Debugger::HasBreakpoint(const uint64_t address) const
    {
        std::shared_lock lock(mProcessMutex);
        return mProcess && mProcess->HasUserBreakpoint(address);
    }

    bool Debugger::IsBreakpointEnabled(const uint64_t address) const
    {
        std::shared_lock lock(mProcessMutex);
        return mProcess && mProcess->IsUserBreakpointEnabled(address);
    }

    size_t Debugger::BreakpointCount() const
    {
        std::shared_lock lock(mProcessMutex);
        return mProcess ? mProcess->UserBreakpointCount() : 0;
    }

    std::vector<BreakpointInfo> Debugger::Breakpoints() const
    {
        std::shared_lock lock(mProcessMutex);
        return mProcess ? mProcess->UserBreakpoints() : std::vector<BreakpointInfo> {};
    }

    bool Debugger::SetRegister(const size_t offset, const uint64_t value)
    {
        if(!IsPaused())
            return false;

        return runOnTracer([this, offset, value]
        {
            pid_t changedRipTid = 0;
            {
                std::unique_lock lock(mProcessMutex);
                if(!IsPaused() || !mThread || mThread->IsRunning())
                    return false;

                const uint64_t previousRip = mThread->registers.Rip();
                if(ptrace(PTRACE_POKEUSER, mThread->tid, reinterpret_cast<void*>(offset), PtraceData(value)) == -1)
                    return false;

                if(!mThread->registers.Read())
                    return false;

                if(offset == offsetof(user_regs_struct, rip) && value != previousRip)
                {
                    mThread->SetAtBreakpoint(false);
                    mThread->ClearPendingBreakpoint();
                    changedRipTid = mThread->tid;
                }
            }
            if(changedRipTid != 0)
                cancelStepOverIfOwner(changedRipTid);
            return true;
        });
    }

    void Debugger::Pause()
    {
        const pid_t pid = mMainPid.load(std::memory_order_acquire);
        if(pid <= 0)
            return;
        {
            std::lock_guard lock(mPauseMutex);
            if(mPaused.load(std::memory_order_acquire))
                return;
            mPauseRequested.store(true, std::memory_order_release);
        }
        wakeTracer();
    }

    bool Debugger::Stop()
    {
        const pid_t pid = mMainPid.load(std::memory_order_acquire);
        if(pid <= 0)
            return false;

        {
            std::lock_guard lock(mPauseMutex);
            mStopRequested.store(true, std::memory_order_release);
            mPaused.store(false, std::memory_order_release);
        }
        mPauseCv.notify_one();
        wakeTracer();

        return kill(pid, SIGKILL) == 0;
    }

    bool Debugger::Detach()
    {
        const pid_t pid = mMainPid.load(std::memory_order_acquire);
        if(pid <= 0)
        {
            if(!mIsRunning.load(std::memory_order_acquire))
                return false;
            mDetachRequested.store(true, std::memory_order_release);
            wakeTracer();
            return true;
        }

        bool wasPaused = false;
        {
            std::lock_guard lock(mPauseMutex);
            if(mDetachRequested.load(std::memory_order_acquire))
                return false;

            wasPaused = mPaused.load(std::memory_order_acquire);
            if(!wasPaused)
                mPauseRequested.store(true, std::memory_order_release);
            mDetachRequested.store(true, std::memory_order_release);
        }

        if(wasPaused)
            mPauseCv.notify_one();
        else
            wakeTracer();

        return true;
    }

    void Debugger::cbCreateProcess(const pid_t pid, const uint64_t entryPoint) { (void)pid; (void)entryPoint; }
    void Debugger::cbExitProcess(const int exitCode) { (void)exitCode; }
    void Debugger::cbCreateThread(const pid_t tid) { (void)tid; }
    void Debugger::cbExitThread(const pid_t tid) { (void)tid; }
    void Debugger::cbException(const int signal, const uint64_t address) { (void)signal; (void)address; }
    void Debugger::cbBreakpoint(const BreakpointInfo & info) { (void)info; }
    void Debugger::cbStep() {}
    void Debugger::cbSystemBreakpoint() {}
    void Debugger::cbAttachBreakpoint() {}
    void Debugger::cbDetach() {}
    void Debugger::cbExec() {}
    void Debugger::cbInternalError(const std::string & error) { (void)error; }
    void Debugger::cbDebugString(const std::string & text) { (void)text; }
    void Debugger::cbPaused() {}
    void Debugger::cbSignalFiltered(const int signal, const pid_t tid, const bool passed) { (void)signal; (void)tid; (void)passed; }
}
