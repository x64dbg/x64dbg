#include <ElfBug/core/Debugger.h>
#include <ElfBug/process/ProcFs.h>
#include <ElfBug/process/ProcessList.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <thread>

namespace ElfBug
{
    namespace
    {
        bool isFaultSignal(const int signal)
        {
            switch(signal)
            {
            case SIGSEGV:
            case SIGBUS:
            case SIGILL:
            case SIGFPE:
                return true;
            default:
                return false;
            }
        }

        // Raised by the kernel for the instruction at RIP, not sent by a process.
        bool kernelFault(const int signal, const siginfo_t & info)
        {
            return info.si_code > 0 && isFaultSignal(signal);
        }

        // With no siginfo kept, any fault signal counts.
        bool owedFault(const OwedSignal & owed)
        {
            const siginfo_t* info = owed.Info();
            return info && info->si_signo == owed.Signal() ? kernelFault(owed.Signal(), *info) : isFaultSignal(owed.Signal());
        }
    }

    bool HidesHandler(const OwedSignal & owed)
    {
        return owed.Signal() != 0 && owed.State() == ParkedSignal::Filtered && !owedFault(owed);
    }

    uint64_t FaultAddress(const int signal, const siginfo_t & info)
    {
        if(info.si_code <= 0 || (!isFaultSignal(signal) && signal != SIGTRAP))
            return 0;
        return reinterpret_cast<uint64_t>(info.si_addr);
    }

    bool SweepShouldQueue(const int signal, const bool hardware)
    {
        switch(signal)
        {
        case SIGSEGV:
        case SIGBUS:
        case SIGFPE:
        case SIGILL:
        case SIGSYS:
        case SIGTRAP:
            return !hardware;
        default:
            return true;
        }
    }

    bool ForeignTrapShouldQueue(const int signal, const siginfo_t & info)
    {
        if(signal != SIGTRAP || info.si_code <= 0)
            return false;
        return info.si_code == SI_KERNEL || info.si_code == TRAP_BRKPT;
    }

    WaitResult WaitForStop(const pid_t tid, int & status)
    {
        const auto deadline = std::chrono::steady_clock::now() + kStopWaitTimeout;
        std::chrono::microseconds backoff = kStopPollMin;
        for(int attempt = 0;; ++attempt)
        {
            const pid_t waited = waitpid(tid, &status, __WALL | WNOHANG);
            if(waited == tid)
                return WaitResult::Stopped;
            if(waited == -1 && errno == EINTR)
                continue;
            if(waited == -1)
                return WaitResult::Gone;
            if(std::chrono::steady_clock::now() >= deadline)
                return WaitResult::TimedOut;
            if(attempt < kStopPollYields)
            {
                std::this_thread::yield();
                continue;
            }
            std::this_thread::sleep_for(backoff);
            backoff = std::min<std::chrono::microseconds>(backoff * 2, kPollInterval);
        }
    }

    bool StopInfo::IsForeignTrap() const
    {
        return kind == StopKind::Trap && haveSiginfo && ForeignTrapShouldQueue(code, siginfo);
    }

    bool StopInfo::ShouldQueueOnSweep() const
    {
        return kind == StopKind::Signal && haveSiginfo && SweepShouldQueue(code, siginfo.si_code > 0);
    }

    StopInfo DecodeStop(const int status, const bool haveSiginfo, const siginfo_t & info, const int siginfoErrno)
    {
        StopInfo stop;
        if(WIFEXITED(status))
        {
            stop.kind = StopKind::Exited;
            stop.code = WEXITSTATUS(status);
            return stop;
        }
        if(WIFSIGNALED(status))
        {
            stop.kind = StopKind::Terminated;
            stop.code = -WTERMSIG(status);
            return stop;
        }
        if(!WIFSTOPPED(status))
            return stop;

        stop.code = WSTOPSIG(status);
        stop.ptraceEvent = PtraceEvent(status);
        if(stop.ptraceEvent == PTRACE_EVENT_STOP)
        {
            stop.kind = stop.code == SIGTRAP ? StopKind::Interrupt : StopKind::GroupStop;
            return stop;
        }
        if(stop.ptraceEvent != 0)
        {
            stop.kind = StopKind::PtraceEvent;
            return stop;
        }

        if(haveSiginfo)
        {
            stop.haveSiginfo = true;
            stop.siginfo = info;
            stop.kernelFault = kernelFault(stop.code, stop.siginfo);
            stop.faultAddress = FaultAddress(stop.code, stop.siginfo);
            stop.kind = (stop.code == SIGTRAP && stop.siginfo.si_code > 0) ? StopKind::Trap : StopKind::Signal;
            return stop;
        }

        if(siginfoErrno == EINVAL)
        {
            stop.kind = StopKind::GroupStop;
            return stop;
        }

        stop.kind = stop.code == SIGTRAP ? StopKind::Trap : StopKind::Signal;
        return stop;
    }

    StopInfo InspectStop(const pid_t tid, const int status)
    {
        if(!WIFSTOPPED(status) || PtraceEvent(status) != 0)
        {
            const siginfo_t empty{};
            return DecodeStop(status, false, empty, 0);
        }

        siginfo_t info{};
        errno = 0;
        const bool haveInfo = ptrace(PTRACE_GETSIGINFO, tid, nullptr, &info) != -1;
        const int err = haveInfo ? 0 : errno;
        return DecodeStop(status, haveInfo, info, err);
    }

    void Debugger::handleSignal(const pid_t tid, const int status)
    {
        const StopInfo stop = InspectStop(tid, status);

        if(stop.kind == StopKind::Interrupt && mProcess)
        {
            bool known = false;
            {
                std::shared_lock lock(mProcessMutex);
                known = mProcess->threads.count(tid) > 0;
            }
            // A new thread's first stop can beat the clone event that announces it.
            const pid_t tgid = known ? 0 : ThreadGroupId(tid);
            if(!known && tgid == mMainPid.load(std::memory_order_relaxed))
                createThreadEvent(tid, tgid, false);
        }

        bool wasRunning = false;
        bool suspended = false;
        {
            std::unique_lock lock(mProcessMutex);
            mThread = nullptr;
            if(mProcess)
                mThread = mProcess->FindThread(tid);
            if(mThread)
            {
                wasRunning = mThread->IsRunning();
                suspended = mThread->IsSuspended();
                mThread->SetRunning(false);
            }
        }

        switch(stop.kind)
        {
        case StopKind::PtraceEvent:
            handlePtraceEvent(tid, stop.ptraceEvent);
            break;
        case StopKind::Trap:
            handleTrap(tid, stop, wasRunning);
            break;
        case StopKind::Interrupt:
        case StopKind::GroupStop:
            handleInterrupt(tid, wasRunning, suspended);
            break;
        case StopKind::Signal:
            reportSignal(tid, stop, wasRunning);
            break;
        default:
            break;
        }
    }

    void Debugger::handleInterrupt(const pid_t tid, const bool wasRunning, const bool suspended)
    {
        // Linux checks PTRACE_INTERRUPT before dequeue_signal() in get_signal().
        // If this thread already hit our int3, continue it once so handleTrap reaps and rewinds it.
        if(mThread && mProcess && !mThread->IsSingleStepping() && readRegisters(mThread))
        {
            const uint64_t rip = mThread->registers.Rip();
            const pid_t tgid = mMainPid.load(std::memory_order_relaxed);
            if(rip > 0 && tgid > 0 && mProcess->HasBreakpoint(rip - 1) &&
                    procfs::HasPendingSignal(tgid, tid, SIGTRAP))
            {
                if(ptraceCont(tid))
                {
                    std::unique_lock lock(mProcessMutex);
                    if(Thread* live = mProcess->FindThread(tid))
                        live->SetRunning(true);
                    return;
                }
            }
        }
        {
            bool requestedStop = false;
            bool resumedMeanwhile = false;
            {
                std::lock_guard pauseLock(mPauseMutex);
                requestedStop = mPendingSuspend.erase(tid) != 0;
                if(requestedStop && mThread && !mThread->IsSuspended())
                {
                    mPendingResume.erase(tid);
                    requestedStop = false;
                    resumedMeanwhile = true;
                }
            }
            if(requestedStop)
            {
                if(!mPauseRequested.load(std::memory_order_acquire))
                {
                    if(!anyThreadRunning())
                    {
                        readRegisters(mThread);
                        beginPause();
                        cbPaused();
                        requestPause(tid);
                    }
                    return;
                }
            }

            bool hasResumes = false;
            {
                std::lock_guard pauseLock(mPauseMutex);
                hasResumes = !mPendingResume.empty();
            }
            if((hasResumes || resumedMeanwhile) && !mPauseRequested.load(std::memory_order_acquire))
            {
                if(pendingResumeNeedsAllStop())
                {
                    {
                        std::lock_guard pauseLock(mPauseMutex);
                        mPendingResume.clear();
                    }
                    if(!stopAllThreads(tid))
                        return;
                    requestPause(tid);
                    return;
                }
                drainPendingResumes();
                continueUnlessSuspended(tid);
                return;
            }
        }
        if(mPauseRequested.load(std::memory_order_acquire))
        {
            mPauseRequested.store(false, std::memory_order_release);
            if(mThread)
            {
                readRegisters(mThread);
                abandonSingleStep(tid);
                if(!stopAllThreads(tid))
                    return;
                cancelStepOverIfOwner(tid);
                beginPause();
                cbPaused();
                requestPause(tid);
            }
            else if(ptraceCont(tid))
            {
                mUnregisteredRunning.insert(tid);
            }
        }
        else if(mThread && mThread->IsSingleStepping())
        {
            // Leftover interrupt or group-stop before the step ran: re-issue the step.
            reissueStep(tid, 0);
        }
        else if(!suspended && (!mAllStopped || wasRunning || !mThread))
        {
            continueOrPause(tid, {}, false);
        }
    }

    Debugger::SignalDecision Debugger::decideSignal(const int signal, const pid_t tid, const bool fault)
    {
        const SignalFilter filter = mSignals.Get(signal);
        const bool deliver = filter.pass || (fault && !filter.stop);
        if(!filter.stop && filter.log)
            cbSignalFiltered(signal, tid, deliver);
        return {filter.stop, deliver ? signal : 0};
    }

    Debugger::SignalDecision Debugger::decideParkedSignal(const Thread* thread)
    {
        return decideSignal(thread->PendingSignal(), thread->tid, false);
    }

    void Debugger::resolveUndecidedSignal(Thread* thread)
    {
        if(!thread || !thread->Owed().Undecided())
            return;

        const SignalDecision decision = decideParkedSignal(thread);
        if(decision.stop)
            return;

        std::unique_lock lock(mProcessMutex);
        const OwedSignal owed = thread->TakePendingSignal();
        thread->SetPendingSignal(OwedSignal(decision.deliver, ParkedSignal::Filtered, owed.Info()));
    }

    void Debugger::reportSignal(const pid_t tid, const StopInfo & stop, const bool wasRunning)
    {
        const int sig = stop.code;
        const SignalDecision decision = decideSignal(sig, tid, stop.kernelFault);
        const int deliver = decision.deliver;
        const siginfo_t* info = stop.Info();
        if(!decision.stop)
        {
            resumeFilteredSignal(tid, OwedSignal(deliver, ParkedSignal::Filtered, info), stop.kernelFault, wasRunning);
            return;
        }

        if(mThread)
        {
            readRegisters(mThread);
            {
                std::unique_lock lock(mProcessMutex);
                mThread->SetPendingSignal(OwedSignal(sig, ParkedSignal::Reported, info));
            }
            abandonSingleStep(tid);
            if(!stopAllThreads(tid))
                return;
            cancelStepOverIfOwner(tid);
            beginPause();
            cbException(sig, stop.faultAddress);
            requestPause(tid);
        }
        else
        {
            cbException(sig, stop.faultAddress);
            ptraceCont(tid, mSignals.Get(sig).pass ? sig : 0);
        }
    }

    OwedSignal Debugger::resolveForDelivery(const OwedSignal & owed) const
    {
        if(owed.Signal() == 0)
            return {};
        if(owed.State() == ParkedSignal::Reported && !mSignals.Get(owed.Signal()).pass)
            return {};
        return owed;
    }

    void Debugger::restoreSignalInfo(const pid_t tid, const OwedSignal & owed) const
    {
        const siginfo_t* info = owed.Info();
        if(!info || info->si_signo != owed.Signal())
            return;
        siginfo_t restored = *info;
        ptrace(PTRACE_SETSIGINFO, tid, nullptr, &restored);
    }

    bool Debugger::continueWith(const pid_t tid, const OwedSignal & owed) const
    {
        const OwedSignal delivered = resolveForDelivery(owed);
        restoreSignalInfo(tid, delivered);
        return ptrace(PTRACE_CONT, tid, nullptr, PtraceData(delivered.Signal())) != -1;
    }

    void Debugger::resumeFilteredSignal(const pid_t tid, const OwedSignal & owed, const bool fault, const bool wasRunning)
    {
        if(!mThread || !mThread->IsSingleStepping())
        {
            continueOrPause(tid, owed, mAllStopped && !wasRunning);
            return;
        }

        if(mThread->IsSuspended())
        {
            abandonSingleStep(tid);
            continueOrPause(tid, owed, true);
            return;
        }

        if(owed.Signal() != 0 && !fault)
        {
            abandonSingleStep(tid);
            if(armStepResume(tid, owed))
                return;
        }
        reissueStep(tid, owed.Signal());
    }

    void Debugger::reissueStep(const pid_t tid, const int signal)
    {
        if(signal != 0)
            mThread->SetStepsPushf(false);
        if(mThread->StepInto(signal))
        {
            mThread->SetRunning(true);
            return;
        }

        abandonSingleStep(tid);
        if(ptraceCont(tid, signal))
            mThread->SetRunning(true);
    }

    void Debugger::handleTrap(const pid_t tid, const StopInfo & stop, const bool wasRunning)
    {
        if(!mThread)
        {
            mUnregisteredRunning.erase(tid);
            createThreadEvent(tid, ThreadGroupId(tid), false);
            {
                std::shared_lock lock(mProcessMutex);
                if(mProcess)
                    mThread = mProcess->FindThread(tid);
            }
        }
        if(!mThread)
        {
            ptraceCont(tid);
            return;
        }

        if(!readRegisters(mThread))
        {
            abandonSingleStep(tid);
            continueUnlessSuspended(tid);
            return;
        }

        const uint64_t bpAddr = mThread->registers.Rip() - 1;
        const bool stepOverHit = mProcess && mStepOver.active && bpAddr == mStepOver.target;

        if(mThread->IsSingleStepping())
        {
            const bool stepsPushf = mThread->StepsPushf();
            mThread->ClearSingleStep();
            if(stepsPushf)
                maskPushedTrapFlag(mThread);
            restoreSourceByte(tid);
            if(!stopAllThreads(tid))
                return;
            beginPause();
            cbStep();
            requestPause(tid);
            return;
        }

        if(mProcess)
        {
            if(stepOverHit)
            {
                mThread->ClearSingleStep();
                setRip(mThread, bpAddr);

                const bool rightThread = (tid == mStepOver.tid);
                const uint64_t rsp = mThread->registers.Rsp();
                // get-PC idiom: the return address is still pushed when we trap.
                bool completedWithoutReturn = false;
                if(rsp == mStepOver.rspFloor - 8)
                {
                    uint64_t pushed = 0;
                    completedWithoutReturn = mProcess->MemRead(rsp, &pushed, sizeof(pushed)) &&
                                             pushed == mStepOver.target;
                }
                const bool rightFrame = rsp >= mStepOver.rspFloor || completedWithoutReturn;

                if(rightThread && rightFrame)
                {
                    const uint64_t target = mStepOver.target;
                    mStepOver = {};

                    restoreSourceByte(tid);

                    if(!stopAllThreads(tid))
                        return;
                    releaseInternalBreakpoint(target);
                    const bool userEnabled = mProcess->IsUserBreakpointEnabled(target);
                    mThread->SetAtBreakpoint(mProcess->HasBreakpoint(target));
                    beginPause();
                    if(userEnabled)
                        dispatchBreakpoint(target);
                    cbStep();
                    requestPause(tid);
                    return;
                }

                if(takeStepResumeTrap(tid, bpAddr))
                    return;

                if(const auto silent = takeSilentStepOff(tid, bpAddr, rsp))
                {
                    if(!stopAllThreads(tid))
                        return;
                    if(silent->ownsInternal)
                        releaseInternalBreakpoint(bpAddr);
                    mThread->SetAtBreakpoint(mProcess->HasBreakpoint(bpAddr));
                    if(silent->stepOver)
                        mStepOverPending.store(true, std::memory_order_release);
                    requestPause(tid);
                    return;
                }

                if(!mProcess->IsUserBreakpointEnabled(bpAddr))
                {
                    if(!stepOffAndRun(mThread, bpAddr))
                    {
                        cancelStepOver(tid);
                        abandonAllStop(tid);
                    }
                    return;
                }
            }

            if(takeStepResumeTrap(tid, bpAddr))
                return;

            if(mProcess->HasBreakpoint(bpAddr))
            {
                if(const auto silent = takeSilentStepOff(tid, bpAddr, mThread->registers.Rsp()))
                {
                    setRip(mThread, bpAddr);
                    if(!stopAllThreads(tid))
                        return;
                    if(silent->ownsInternal)
                        releaseInternalBreakpoint(bpAddr);
                    mThread->SetAtBreakpoint(mProcess->HasBreakpoint(bpAddr));
                    if(silent->stepOver)
                        mStepOverPending.store(true, std::memory_order_release);
                    requestPause(tid);
                    return;
                }
            }

            if(mProcess->IsUserBreakpointEnabled(bpAddr))
            {
                setRip(mThread, bpAddr);
                mThread->SetAtBreakpoint(true);

                if(!stopAllThreads(tid))
                    return;
                cancelStepOverIfOwner(tid);
                beginPause();
                dispatchBreakpoint(bpAddr);
                requestPause(tid);
                return;
            }

            if(stepOverHit)
                cancelStepOver(tid);
        }

        restoreSourceByte(tid);

        if(mProcess && !stepOverHit && stop.IsForeignTrap())
        {
            reportSignal(tid, stop, wasRunning);
            return;
        }

        continueUnlessSuspended(tid);
    }
}
