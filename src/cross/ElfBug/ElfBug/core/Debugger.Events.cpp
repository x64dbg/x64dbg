#include <ElfBug/core/Debugger.h>
#include <ElfBug/process/ProcessArch.h>
#include <ElfBug/process/ProcessList.h>
#include <sys/ptrace.h>
#include <cerrno>

namespace ElfBug
{
    void Debugger::createProcessEvent(const pid_t pid, const Arch arch)
    {
        {
            std::unique_lock lock(mProcessMutex);
            auto [it, inserted] = mProcesses.try_emplace(pid, pid);
            mProcess = &it->second;
            mProcess->arch = arch;
            mProcess->threads.emplace(pid, std::make_unique<Thread>(pid));
            mThread = mProcess->threads.at(pid).get();
        }

        mImageId = ReadImageIdFromProcExe(pid);

        readRegisters(mThread);
        const uint64_t entryPoint = mThread->registers.Rip();
        cbCreateProcess(pid, entryPoint);
    }

    void Debugger::exitProcessEvent(const pid_t pid, const int exitCode)
    {
        cbExitProcess(exitCode);

        {
            std::lock_guard pauseLock(mPauseMutex);
            mPendingSuspend.erase(pid);
            mPendingInterrupts.erase(pid);
            mPendingResume.erase(pid);
        }

        std::unique_lock lock(mProcessMutex);
        mProcesses.erase(pid);

        if(pid == mMainPid.load(std::memory_order_relaxed))
        {
            mProcess = nullptr;
            mThread = nullptr;
            mMainPid.store(0, std::memory_order_release);
        }
    }

    void Debugger::createThreadEvent(const pid_t tid, const pid_t tgid, const bool fromClone)
    {
        if(!mProcess)
            return;

        // Already resumed if its own initial stop was seen before this clone notification.
        const bool alreadyRunning = mUnregisteredRunning.erase(tid) > 0;

        if(tgid != 0 && tgid != mMainPid.load(std::memory_order_relaxed))
        {
            releaseForeignClone(tid, tgid, alreadyRunning);
            return;
        }

        bool inserted = false;
        {
            std::unique_lock lock(mProcessMutex);
            const auto result = mProcess->threads.emplace(tid, std::make_unique<Thread>(tid));
            inserted = result.second;
            if(alreadyRunning || (inserted && fromClone))
            {
                // Not in ptrace-stop until the kernel's initial PTRACE_EVENT_STOP lands.
                result.first->second->SetRunning(true);
            }
        }

        if(inserted)
            cbCreateThread(tid);
    }

    void Debugger::registerClone(const pid_t parent)
    {
        unsigned long newTid = 0;
        if(ptrace(PTRACE_GETEVENTMSG, parent, nullptr, &newTid) == -1)
        {
            reportPtraceError("PTRACE_GETEVENTMSG", errno);
            return;
        }
        const pid_t child = static_cast<pid_t>(newTid);
        createThreadEvent(child, ThreadGroupId(child), true);
    }

    void Debugger::exitThreadEvent(const pid_t tid)
    {
        if(!mProcess)
            return;

        {
            std::shared_lock lock(mProcessMutex);
            if(mProcess->threads.count(tid) == 0)
                return;
        }

        // Settle the dead thread's re-arm here or the breakpoint stays disarmed forever.
        if(mStepOver.active && mStepOver.tid == tid)
            cancelStepOver(tid);
        else
            restoreSourceByte(tid);
        if(mStepResume.active && mStepResume.tid == tid)
            cancelStepResume();
        for(const auto & silent : mSilentStepOffs)
        {
            if(silent.tid == tid && silent.ownsInternal)
                releaseInternalBreakpoint(silent.address);
        }
        std::erase_if(mSilentStepOffs, [tid](const SilentStepOff & silent) { return silent.tid == tid; });

        cbExitThread(tid);

        {
            std::lock_guard pauseLock(mPauseMutex);
            mPendingSuspend.erase(tid);
            mPendingInterrupts.erase(tid);
            mPendingResume.erase(tid);
        }

        std::unique_lock lock(mProcessMutex);
        if(mThread && mThread->tid == tid)
            mThread = nullptr;

        mProcess->threads.erase(tid);
    }

    void Debugger::onExec()
    {
        if(mThread)
            mThread->ClearSingleStep();

        for(const auto & silent : mSilentStepOffs)
        {
            if(silent.ownsInternal && mProcess)
                mProcess->ForgetInternalBreakpoint(silent.address);
        }
        mSilentStepOffs.clear();
        mPendingStops.clear();
        mUnregisteredRunning.clear();

        mAllStopped = false;

        if(mProcess)
        {
            std::unique_lock lock(mProcessMutex);
            for(const auto & entry : mProcess->threads)
            {
                entry.second->ClearLiftedBreakpoint();
                entry.second->ClearPendingBreakpoint();
                entry.second->ClearPendingSignal();
            }
        }

        if(mStepOver.active)
        {
            if(mProcess)
                mProcess->ForgetInternalBreakpoint(mStepOver.target);
            mStepOver = {};
        }

        if(mStepResume.active)
        {
            if(mProcess)
                mProcess->ForgetInternalBreakpoint(mStepResume.address);
            mStepResume = {};
        }

        // The old /proc/pid/mem descriptor is bound to the replaced address space.
        if(mProcess)
            mProcess->ResetMemFd();
    }

    void Debugger::replaceExecedThread(const pid_t formerTid, const pid_t tid)
    {
        bool known = false;
        {
            std::shared_lock lock(mProcessMutex);
            known = mProcess && mProcess->threads.count(formerTid) > 0;
        }
        if(known)
            exitThreadEvent(formerTid);

        // The leader's record, its suspend count above all, describes a dead thread.
        std::unique_lock lock(mProcessMutex);
        if(!mProcess)
            return;
        const auto it = mProcess->threads.find(tid);
        if(it == mProcess->threads.end())
            return;
        it->second = std::make_unique<Thread>(tid);
        mThread = it->second.get();
    }

    bool Debugger::applyExec(const pid_t tid)
    {
        unsigned long formerTid = 0;
        if(ptrace(PTRACE_GETEVENTMSG, tid, nullptr, &formerTid) == -1)
        {
            reportPtraceError("PTRACE_GETEVENTMSG", errno);
            formerTid = 0;
        }

        onExec();

        if(formerTid != 0 && static_cast<pid_t>(formerTid) != tid)
            replaceExecedThread(static_cast<pid_t>(formerTid), tid);

        const ImageId execedImage = ReadImageIdFromProcExe(tid);
        const bool sameImage = mImageId.Known() && execedImage.Known() && mImageId == execedImage;
        mImageId = execedImage;

        if(mProcess)
        {
            // TODO: drop once breakpoints are stored module-relative and re-resolved on module load events.
            if(sameImage && !AddressesRandomized(tid))
                mProcess->ReseatBreakpointsAfterExec();
            else
            {
                mProcess->ForgetBreakpointsAfterExec();
                cbDebugString(sameImage ? "execve reloaded the image at a randomized base, breakpoints did not carry over"
                              : "execve replaced the image, breakpoints did not carry over");
            }
        }

        const Arch arch = DetectArchFromProcExe(tid);
        if(arch != Arch::X86_64)
        {
            // Neither the decoder nor the stack arithmetic is 32-bit aware.
            cbInternalError("cannot follow execve: " + ArchRejectMessage(arch));
            mDetachRequested.store(true, std::memory_order_release);
            return false;
        }

        if(mProcess)
        {
            std::unique_lock lock(mProcessMutex);
            mProcess->arch = arch;
        }

        cbExec();
        return true;
    }

    void Debugger::handleExecEvent(const pid_t tid)
    {
        if(tid != mMainPid.load(std::memory_order_relaxed))
        {
            ptraceCont(tid);
            return;
        }

        if(!applyExec(tid))
        {
            parkForRejectedExec(tid);
            return;
        }

        continueUnlessSuspended(tid);
    }

    void Debugger::parkForRejectedExec(const pid_t tid)
    {
        if(!stopAllThreads(tid))
            return;
        beginPause();
        requestPause(tid);
    }

    void Debugger::handlePtraceEvent(const pid_t tid, const int event)
    {
        switch(event)
        {
        case PTRACE_EVENT_EXEC:
            handleExecEvent(tid);
            return;

        case PTRACE_EVENT_CLONE:
        {
            const bool wasStepping = mThread && mThread->IsSingleStepping();
            abandonSingleStep(tid);
            registerClone(tid);

            if(wasStepping && mThread)
            {
                readRegisters(mThread);
                if(!stopAllThreads(tid))
                    return;
                beginPause();
                cbStep();
                requestPause(tid);
                return;
            }

            continueUnlessSuspended(tid);
            return;
        }

        case PTRACE_EVENT_EXIT:
            abandonSingleStep(tid);
            ptraceCont(tid);
            return;

        default:
            continueUnlessSuspended(tid);
            return;
        }
    }
}
