#include <ElfBug/core/Debugger.h>
#include <ElfBug/core/StepOver.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>

namespace ElfBug
{
    void Debugger::maskPushedTrapFlag(const Thread* thread)
    {
        if(!thread || !mProcess)
            return;

        // TF is bit 8 of EFLAGS: bit 0 of the second pushed byte for pushf and pushfq alike.
        const uint64_t flagsHigh = thread->regs.rsp + 1;
        uint8_t byte = 0;
        if(!mProcess->MemRead(flagsHigh, &byte, 1))
            return;
        byte &= static_cast<uint8_t>(~0x01);
        mProcess->MemWrite(flagsHigh, &byte, 1);
    }

    void Debugger::liftBreakpointForStep(Thread* thread, const uint64_t address)
    {
        if(mProcess && thread && mProcess->DisarmBreakpointByte(address))
            thread->SetLiftedBreakpoint(address);
    }

    // Only the lifting thread may re-arm; anyone else would re-trap it in place.
    void Debugger::restoreSourceByte(const pid_t tid)
    {
        std::optional<uint64_t> lifted;
        {
            std::shared_lock lock(mProcessMutex);
            if(Thread* thread = mProcess ? mProcess->FindThread(tid) : nullptr)
                lifted = thread->TakeLiftedBreakpoint();
        }
        if(lifted && mProcess)
            mProcess->RearmBreakpointByte(*lifted);
    }

    void Debugger::abandonSingleStep(const pid_t tid)
    {
        if(mThread)
            mThread->ClearSingleStep();

        restoreSourceByte(tid);
    }

    Debugger::StepOff Debugger::stepPastBreakpointByte(Thread* thread, const uint64_t addr)
    {
        if(!mProcess || !thread)
            return StepOff::Consumed;

        const pid_t tid = thread->tid;
        const uint64_t rsp = thread->regs.rsp;

        OwedSignal owed;
        {
            std::unique_lock lock(mProcessMutex);
            owed = thread->TakeDecidedSignal();
        }
        if(HidesHandler(owed))
            return deferStepOff(thread, addr, owed.Signal(), owed.Info());

        uint64_t next = 0;
        const bool stepsPushf = mProcess->ClassifyStepOverAt(addr, next) == StepOverKind::Pushf;
        const bool lifted = mProcess->DisarmBreakpointByte(addr);

        struct ScopedStepOff
        {
            Debugger & self;
            bool prevInStepWait = false;
            std::optional<uint64_t> prevAddr;
            ScopedStepOff(Debugger & dbg, const uint64_t address)
                : self(dbg), prevInStepWait(dbg.mInStepWait), prevAddr(dbg.mStepOffAddress)
            {
                self.mInStepWait = true;
                self.mStepOffAddress = address;
            }
            ~ScopedStepOff()
            {
                self.mInStepWait = prevInStepWait;
                self.mStepOffAddress = prevAddr;
            }
        } scopedStepOff(*this, addr);

        for(;;)
        {
            bool leftStopped = false;
            int stepErrno = 0;
            {
                std::unique_lock lock(mProcessMutex);
                if(thread->IsSuspended())
                {
                    leftStopped = true;
                    thread->SetAtBreakpoint(thread->regs.rip == addr);
                    if(owed.Signal() != 0)
                        thread->SetPendingSignal(owed);
                }
                else
                {
                    owed = resolveForDelivery(owed);
                    restoreSignalInfo(tid, owed);
                    if(!thread->StepInto(owed.Signal()))
                        stepErrno = errno;
                }
            }
            if(leftStopped)
            {
                if(lifted)
                    mProcess->RearmBreakpointByte(addr);
                return StepOff::Parked;
            }

            if(stepErrno != 0)
            {
                reportPtraceError("PTRACE_SINGLESTEP", stepErrno);
                if(lifted)
                    mProcess->RearmBreakpointByte(addr);
                if(ptraceCont(tid, owed.Signal()))
                    thread->SetRunning(true);
                return StepOff::Consumed;
            }

            int stepStatus = 0;
            const pid_t waited = waitForStepStop(tid, stepStatus);

            if(waited == -1)
            {
                cbInternalError("waitpid(step) failed: " + std::string(std::strerror(errno)));
                if(lifted)
                    mProcess->RearmBreakpointByte(addr);
                if(ptraceCont(tid))
                    thread->SetRunning(true);
                return StepOff::Consumed;
            }

            thread->ClearSingleStep();

            if(WIFEXITED(stepStatus) || WIFSIGNALED(stepStatus))
            {
                if(lifted && mProcess)
                    mProcess->RearmBreakpointByte(addr);

                const int code = WIFEXITED(stepStatus) ? WEXITSTATUS(stepStatus) : -WTERMSIG(stepStatus);
                if(tid == mMainPid.load(std::memory_order_relaxed))
                {
                    exitProcessEvent(tid, code);
                    mIsRunning.store(false, std::memory_order_release);
                }
                else
                {
                    exitThreadEvent(tid);
                }
                return StepOff::Consumed;
            }

            if(WIFSTOPPED(stepStatus))
            {
                const StopInfo stop = InspectStop(tid, stepStatus);
                readRegisters(thread);

                if(stop.kind == StopKind::PtraceEvent && stop.ptraceEvent == PTRACE_EVENT_EXEC)
                {
                    if(!applyExec(tid))
                    {
                        parkForRejectedExec(tid);
                        return StepOff::Interrupted;
                    }
                    if(ptraceCont(tid))
                    {
                        std::unique_lock lock(mProcessMutex);
                        if(Thread* execed = mProcess ? mProcess->FindThread(tid) : nullptr)
                            execed->SetRunning(true);
                    }
                    return StepOff::Consumed;
                }

                if(stop.kind == StopKind::Interrupt || stop.kind == StopKind::GroupStop)
                {
                    owed = {};
                    bool requestedSuspend = false;
                    bool suspended = false;
                    {
                        std::lock_guard pauseLock(mPauseMutex);
                        requestedSuspend = mPendingSuspend.erase(tid) != 0;
                        if(requestedSuspend && !thread->IsSuspended())
                        {
                            mPendingResume.erase(tid);
                            requestedSuspend = false;
                        }
                    }
                    {
                        std::shared_lock lock(mProcessMutex);
                        suspended = thread->IsSuspended();
                    }
                    if(mPauseRequested.load(std::memory_order_acquire) ||
                            mDetachRequested.load(std::memory_order_acquire))
                    {
                        if(lifted)
                            mProcess->RearmBreakpointByte(addr);
                        {
                            std::unique_lock lock(mProcessMutex);
                            thread->SetAtBreakpoint(thread->regs.rip == addr);
                        }
                        mPendingStops.push_back({tid, stepStatus});
                        return StepOff::Interrupted;
                    }
                    if(requestedSuspend || suspended)
                    {
                        if(lifted)
                            mProcess->RearmBreakpointByte(addr);
                        {
                            std::unique_lock lock(mProcessMutex);
                            thread->SetAtBreakpoint(thread->regs.rip == addr);
                        }
                        return StepOff::Parked;
                    }
                    if(thread->regs.rip == addr)
                        continue;
                    if(lifted)
                        mProcess->RearmBreakpointByte(addr);
                    if(const auto silent = takeSilentStepOff(tid, addr, rsp); silent && silent->ownsInternal)
                        releaseInternalBreakpoint(silent->address);
                    return StepOff::Stepped;
                }

                if(stop.kind == StopKind::Signal)
                {
                    const SignalDecision decision = decideSignal(stop.code, tid, stop.kernelFault);
                    if(!decision.stop)
                    {
                        owed = {};
                        if(decision.deliver == 0)
                            continue;
                        if(stop.kernelFault)
                        {
                            owed = OwedSignal(decision.deliver, ParkedSignal::Filtered, stop.Info());
                            continue;
                        }
                        if(lifted)
                            mProcess->RearmBreakpointByte(addr);
                        return deferStepOff(thread, addr, decision.deliver, stop.Info());
                    }

                    if(lifted)
                        mProcess->RearmBreakpointByte(addr);
                    mPendingStops.push_back({tid, stepStatus});
                    return StepOff::Interrupted;
                }

                if(lifted)
                    mProcess->RearmBreakpointByte(addr);

                if(stop.kind == StopKind::PtraceEvent && stop.ptraceEvent == PTRACE_EVENT_CLONE)
                    registerClone(tid);

                if(stepsPushf && owed.Signal() == 0)
                    maskPushedTrapFlag(thread);
            }

            if(const auto silent = takeSilentStepOff(tid, addr, rsp); silent && silent->ownsInternal)
                releaseInternalBreakpoint(silent->address);
            return StepOff::Stepped;
        }
    }

    Debugger::StepOff Debugger::deferStepOff(Thread* thread, const uint64_t addr, const int signal, const siginfo_t* info)
    {
        const OwedSignal deferred(signal, ParkedSignal::Filtered, info);

        const bool onByte = thread->regs.rip == addr;
        if(onByte)
        {
            const uint64_t rsp = thread->regs.rsp;
            bool prevStepOver = false;
            bool prevOwnsInternal = false;
            if(const auto prev = takeSilentStepOff(thread->tid, addr, rsp))
            {
                prevStepOver = prev->stepOver;
                prevOwnsInternal = prev->ownsInternal;
            }
            mSilentStepOffs.push_back({thread->tid, addr, rsp, prevStepOver, prevOwnsInternal});
        }

        int contError = 0;
        {
            std::unique_lock lock(mProcessMutex);
            thread->SetAtBreakpoint(onByte);
            if(thread->PendingSignal() == 0)
            {
                thread->SetPendingSignal(deferred);
                return StepOff::Deferred;
            }
            // Slot already holds an earlier signal; continue now so neither is lost.
            if(continueWith(thread->tid, deferred))
            {
                thread->SetRunning(true);
                return StepOff::Continued;
            }
            contError = errno;
        }
        reportPtraceError("PTRACE_CONT", contError);
        return StepOff::Consumed;
    }

    Debugger::StepOff Debugger::stepOffAlone(Thread* thread, const uint64_t addr)
    {
        const StepOff stepped = stepPastBreakpointByte(thread, addr);
        if(stepped != StepOff::Deferred)
            return stepped;

        int contError = 0;
        {
            std::unique_lock lock(mProcessMutex);
            if(thread->IsSuspended())
                return StepOff::Parked;
            if(continueWith(thread->tid, thread->TakePendingSignal()))
            {
                thread->SetRunning(true);
                return StepOff::Continued;
            }
            contError = errno;
        }
        reportPtraceError("PTRACE_CONT", contError);
        return StepOff::Consumed;
    }

    bool Debugger::stepOffAndRun(Thread* thread, const uint64_t addr)
    {
        switch(stepOffAlone(thread, addr))
        {
        case StepOff::Stepped:
            continueUnlessSuspended(thread->tid);
            return true;
        case StepOff::Parked:
            leaveParked(thread->tid);
            return true;
        case StepOff::Deferred:
        case StepOff::Continued:
            return true;
        case StepOff::Interrupted:
        case StepOff::Consumed:
            break;
        }
        return false;
    }

    void Debugger::cancelStepOver(const pid_t tid)
    {
        restoreSourceByte(tid);

        if(!mStepOver.active)
            return;
        const uint64_t target = mStepOver.target;
        mStepOver = {};
        releaseInternalBreakpoint(target);
    }

    void Debugger::cancelStepOverIfOwner(const pid_t tid)
    {
        if(mStepOver.active && mStepOver.tid != tid)
        {
            restoreSourceByte(tid);
            return;
        }
        cancelStepOver(tid);
    }

    Debugger::StepOverArm Debugger::armStepOver(const pid_t tid)
    {
        cancelStepOver(tid);

        if(!mThread || !mProcess)
            return StepOverArm::SingleStep;

        const uint64_t rip = mThread->regs.rip;

        uint64_t target = 0;
        const StepOverKind kind = mProcess->ClassifyStepOverAt(rip, target);
        if(kind == StepOverKind::None || kind == StepOverKind::Pushf)
        {
            liftBreakpointForStep(mThread, rip);
            return StepOverArm::SingleStep;
        }

        if(!mProcess->SetInternalBreakpoint(target, !isAddressLifted(target)))
        {
            char message[64];
            std::snprintf(message, sizeof(message), "step-over: failed to set breakpoint at 0x%" PRIx64, target);
            cbInternalError(message);
            liftBreakpointForStep(mThread, rip);
            return StepOverArm::SingleStep;
        }

        mStepOver.active = true;
        mStepOver.target = target;
        mStepOver.tid = tid;
        mStepOver.rspFloor = mThread->regs.rsp;

        if(mProcess->HasBreakpoint(rip))
        {
            if(kind == StepOverKind::Rep)
            {
                liftBreakpointForStep(mThread, rip);
            }
            else
            {
                switch(stepOffAlone(mThread, rip))
                {
                case StepOff::Stepped:
                    break;
                case StepOff::Parked:
                    cancelStepOver(tid);
                    return StepOverArm::Parked;
                case StepOff::Interrupted:
                    cancelStepOver(tid);
                    return StepOverArm::Interrupted;
                case StepOff::Consumed:
                    cancelStepOver(tid);
                    return StepOverArm::Consumed;
                case StepOff::Deferred:
                case StepOff::Continued:
                    cancelStepOver(tid);
                    if(!mSilentStepOffs.empty() && mSilentStepOffs.back().tid == tid && mSilentStepOffs.back().address == rip)
                    {
                        mSilentStepOffs.back().stepOver = true;
                        if(!mSilentStepOffs.back().ownsInternal && mProcess &&
                                mProcess->SetInternalBreakpoint(rip, !isAddressLifted(rip)))
                            mSilentStepOffs.back().ownsInternal = true;
                    }
                    return StepOverArm::Consumed;
                }
            }
        }

        return StepOverArm::Armed;
    }

    void Debugger::cancelStepResume()
    {
        if(!mStepResume.active)
            return;
        const uint64_t address = mStepResume.address;
        mStepResume = {};
        releaseInternalBreakpoint(address);
        mStepPending.store(false, std::memory_order_release);
    }

    bool Debugger::armStepResume(const pid_t tid, const OwedSignal & owed)
    {
        cancelStepResume();

        if(!mThread || !mProcess || !readRegisters(mThread))
            return false;

        const uint64_t rip = mThread->regs.rip;
        if(!mProcess->SetInternalBreakpoint(rip, !isAddressLifted(rip)))
        {
            char message[64];
            std::snprintf(message, sizeof(message), "step: failed to set breakpoint at 0x%" PRIx64, rip);
            cbInternalError(message);
            return false;
        }

        bool resumed = false;
        {
            std::unique_lock lock(mProcessMutex);
            if(!mThread->IsSuspended())
            {
                mThread->ClearPendingBreakpoint();
                if(continueWith(tid, owed))
                {
                    mThread->SetRunning(true);
                    resumed = true;
                }
            }
        }
        if(!resumed)
        {
            releaseInternalBreakpoint(rip);
            return false;
        }

        if(const auto silent = takeSilentStepOff(tid, rip, mThread->regs.rsp); silent && silent->ownsInternal)
            releaseInternalBreakpoint(silent->address);
        mStepResume.active = true;
        mStepResume.tid = tid;
        mStepResume.address = rip;
        mStepResume.rsp = mThread->regs.rsp;
        return true;
    }

    bool Debugger::takeStepResumeTrap(const pid_t tid, const uint64_t address)
    {
        if(!mStepResume.active || address != mStepResume.address || !mThread || !mProcess)
            return false;

        const bool arrived = tid == mStepResume.tid && mThread->regs.rsp == mStepResume.rsp;
        if(!arrived && mProcess->IsUserBreakpointEnabled(address))
            return false;

        setRip(mThread, address);

        if(!arrived)
        {
            if(!stepOffAndRun(mThread, address))
                abandonAllStop(tid);
            return true;
        }

        if(!stopAllThreads(tid))
            return true;
        cancelStepResume();
        mThread->SetAtBreakpoint(mProcess->HasBreakpoint(address));
        mStepPending.store(true, std::memory_order_release);
        requestPause(tid);
        return true;
    }

    std::optional<Debugger::SilentStepOff> Debugger::takeSilentStepOff(const pid_t tid, const uint64_t address, const uint64_t rsp)
    {
        const auto it = std::find_if(mSilentStepOffs.begin(), mSilentStepOffs.end(), [&](const SilentStepOff & silent) { return silent.tid == tid && silent.address == address && silent.rsp == rsp; });
        if(it == mSilentStepOffs.end())
            return std::nullopt;
        const SilentStepOff taken = *it;
        mSilentStepOffs.erase(it);
        return taken;
    }
}
