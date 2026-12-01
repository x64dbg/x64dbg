#include <ElfBug/core/Debugger.h>
#include <ElfBug/process/ProcessArch.h>
#include <ElfBug/process/ProcessList.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

namespace ElfBug
{
    namespace
    {
        bool IsFaultSignal(const int signal)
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
        bool KernelFault(const int signal, const siginfo_t & info)
        {
            return info.si_code > 0 && IsFaultSignal(signal);
        }

        // With no siginfo kept, any fault signal counts.
        bool OwedFault(const OwedSignal & owed)
        {
            const siginfo_t* info = owed.Info();
            return info && info->si_signo == owed.Signal() ? KernelFault(owed.Signal(), *info) : IsFaultSignal(owed.Signal());
        }
    }

    bool HidesHandler(const OwedSignal & owed)
    {
        return owed.Signal() != 0 && owed.State() == ParkedSignal::Filtered && !OwedFault(owed);
    }

    uint64_t FaultAddress(const int signal, const siginfo_t & info)
    {
        if(info.si_code <= 0 || (!IsFaultSignal(signal) && signal != SIGTRAP))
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
            stop.kernelFault = KernelFault(stop.code, stop.siginfo);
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

    bool Debugger::claimBreakpointTrap(Thread* thread, const StopInfo & stop)
    {
        if(!mProcess || !thread || stop.kind != StopKind::Trap)
            return false;
        if(thread->IsSingleStepping())
            return false;

        const uint64_t bpAddr = thread->registers.Rip() - 1;
        if(!mProcess->HasBreakpoint(bpAddr))
            return false;

        // A thread killed by exit_group refuses the write, but the trap is still ours.
        if(!setRip(thread, bpAddr))
            return errno == ESRCH;
        thread->SetAtBreakpoint(true);
        if(!takeSilentStepOff(thread->tid, bpAddr, thread->registers.Rsp()))
            thread->SetPendingBreakpoint(bpAddr);
        return true;
    }

    void Debugger::repairStoppedThread(Thread* thread, const int status)
    {
        if(!thread || !readRegisters(thread))
            return;

        const StopInfo stop = InspectStop(thread->tid, status);
        if(thread->IsSingleStepping() && thread->StepsPushf() && stop.kind == StopKind::Trap)
            maskPushedTrapFlag(thread);

        const bool ours = claimBreakpointTrap(thread, stop);

        if(stop.ShouldQueueOnSweep())
            thread->SetPendingSignal(OwedSignal(stop.code, ParkedSignal::Unreported, stop.Info(), stop.faultAddress));
        else if(!ours && !thread->IsSingleStepping() && stop.IsForeignTrap())
            thread->SetPendingSignal(OwedSignal(SIGTRAP, ParkedSignal::Unreported, stop.Info()));
    }

    void Debugger::registerClone(const pid_t parent)
    {
        unsigned long newTid = 0;
        if(ptrace(PTRACE_GETEVENTMSG, parent, nullptr, &newTid) == -1)
        {
            if(errno != ESRCH)
                cbInternalError("PTRACE_GETEVENTMSG failed: " + std::string(strerror(errno)));
            return;
        }
        const pid_t child = static_cast<pid_t>(newTid);
        createThreadEvent(child, ThreadGroupId(child), true);
    }

    void Debugger::reportLeaderExit(const int exitCode)
    {
        exitProcessEvent(mMainPid.load(std::memory_order_relaxed), exitCode);
        mIsRunning.store(false, std::memory_order_release);
    }

    bool Debugger::stopAllThreads(const pid_t except)
    {
        if(!mProcess)
            return true;

        const pid_t tgid = mMainPid.load(std::memory_order_relaxed);
        if(tgid <= 0)
            return true;

        std::unordered_set<pid_t> timedOut;
        bool rejectedExec = false;

        for(;;)
        {
            std::vector<pid_t> running;
            {
                std::shared_lock lock(mProcessMutex);
                for(const auto & [tid, thread] : mProcess->threads)
                {
                    if(tid != except && thread->IsRunning() && timedOut.count(tid) == 0)
                        running.push_back(tid);
                }
            }

            if(running.empty())
            {
                if(rejectedExec)
                {
                    beginPause();
                    requestPause(tgid);
                    return false;
                }
                return true;
            }

            for(const pid_t tid : running)
            {
                Thread* thread = nullptr;
                {
                    std::shared_lock lock(mProcessMutex);
                    thread = mProcess->FindThread(tid);
                }
                if(!thread)
                    continue;

                const auto markStopped = [&]
                {
                    std::unique_lock lock(mProcessMutex);
                    if(Thread* stopped = mProcess->FindThread(tid))
                        stopped->SetRunning(false);
                };

                {
                    const std::string reason = readWaitReason(tgid, tid);
                    std::unique_lock lock(mProcessMutex);
                    if(!thread->IsSuspended())
                        thread->SetWaitReason(reason);
                }
                if(ptrace(PTRACE_INTERRUPT, tid, nullptr, nullptr) == -1)
                {
                    if(errno != ESRCH)
                        cbInternalError("PTRACE_INTERRUPT failed: " + std::string(strerror(errno)));
                    markStopped();
                    continue;
                }

                int status = 0;
                const WaitResult waited = WaitForStop(tid, status);
                if(waited == WaitResult::TimedOut)
                {
                    timedOut.insert(tid);
                    cbInternalError("thread " + std::to_string(tid) +
                                    " did not stop; it may be stuck in uninterruptible I/O");
                    continue;
                }
                if(waited == WaitResult::Gone)
                {
                    markStopped();
                    continue;
                }

                if(WIFEXITED(status) || WIFSIGNALED(status))
                {
                    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
                    if(tid == tgid)
                    {
                        reportLeaderExit(code);
                        return false;
                    }
                    exitThreadEvent(tid);
                    continue;
                }

                const StopInfo stop = InspectStop(tid, status);
                if(stop.kind == StopKind::PtraceEvent)
                {
                    if(stop.ptraceEvent == PTRACE_EVENT_CLONE)
                        registerClone(tid);
                    else if(stop.ptraceEvent == PTRACE_EVENT_EXEC && tid == tgid)
                    {
                        if(!applyExec(tid))
                            rejectedExec = true;
                        std::unique_lock lock(mProcessMutex);
                        if(Thread* execed = mProcess->FindThread(tid))
                            execed->SetRunning(false);
                        continue;
                    }

                    if(ptrace(PTRACE_CONT, tid, nullptr, nullptr) == -1)
                    {
                        if(errno != ESRCH)
                            cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
                        markStopped();
                    }
                    else if(stop.ptraceEvent == PTRACE_EVENT_EXIT)
                    {
                        markStopped();
                    }
                    continue;
                }

                const bool ownReason = stop.kind == StopKind::Trap || stop.kind == StopKind::Signal;
                {
                    std::unique_lock lock(mProcessMutex);
                    thread->SetRunning(false);
                    if(ownReason && !thread->IsSuspended())
                        thread->SetWaitReason({});
                }
                if(ownReason)
                    repairStoppedThread(thread, status);
            }
        }
    }

    void Debugger::drainPendingResumes()
    {
        std::vector<pid_t> resuming;
        {
            std::lock_guard pauseLock(mPauseMutex);
            resuming.assign(mPendingResume.begin(), mPendingResume.end());
            mPendingResume.clear();
        }

        for(const pid_t tid : resuming)
        {
            if(!resumeStoppedThread(tid))
                return;
        }
    }

    bool Debugger::pendingResumeNeedsAllStop()
    {
        std::lock_guard pauseLock(mPauseMutex);
        std::shared_lock lock(mProcessMutex);
        if(!mProcess)
            return false;
        for(const pid_t tid : mPendingResume)
        {
            Thread* thread = mProcess->FindThread(tid);
            if(!thread || thread->IsSuspended() || thread->IsRunning())
                continue;
            if(thread->Owed().Undecided() || (thread->AtBreakpoint() && mProcess->HasBreakpoint(thread->registers.Rip())))
                return true;
        }
        return false;
    }

    bool Debugger::resumeStoppedThread(const pid_t tid)
    {
        Thread* thread = nullptr;
        {
            std::shared_lock lock(mProcessMutex);
            if(!mProcess)
                return false;
            thread = mProcess->FindThread(tid);
            if(!thread || thread->IsSuspended() || thread->IsRunning())
                return true;
        }

        if(thread->AtBreakpoint() && readRegisters(thread) &&
                mProcess->HasBreakpoint(thread->registers.Rip()))
        {
            const uint64_t rip = thread->registers.Rip();
            const StepOff stepped = stepPastBreakpointByte(thread, rip);
            if(stepped == StepOff::Consumed && (!mProcess || !mIsRunning.load(std::memory_order_acquire)))
                return false;
            if(stepped == StepOff::Parked || stepped == StepOff::Continued || stepped == StepOff::Interrupted)
                return true;
        }

        int contError = 0;
        {
            std::unique_lock lock(mProcessMutex);
            if(!mProcess)
                return false;
            thread = mProcess->FindThread(tid);
            if(!thread || thread->IsSuspended() || thread->IsRunning())
                return true;

            if(continueWith(tid, thread->TakePendingSignal()))
                thread->SetRunning(true);
            else
                contError = errno;
        }
        if(contError != 0 && contError != ESRCH)
            cbInternalError("PTRACE_CONT failed: " + std::string(strerror(contError)));
        return true;
    }

    void Debugger::continueUnlessSuspended(const pid_t tid)
    {
        const ContinueResult continued = continueOrPark(tid, {}, false);
        if(continued == ContinueResult::Parked || continued == ContinueResult::ParkedAlone)
            leaveParked(tid);
    }

    void Debugger::leaveParked(const pid_t tid)
    {
        {
            std::shared_lock lock(mProcessMutex);
            if(!mProcess || !mThread)
                return;
            if(anyThreadRunningLocked())
                return;
        }

        mPauseRequested.store(false, std::memory_order_release);
        readRegisters(mThread);
        beginPause();
        cbPaused();
        requestPause(tid);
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
                cancelStepOverIfOwner(tid);
                if(!stopAllThreads(tid))
                    return;
                beginPause();
                cbPaused();
                requestPause(tid);
            }
            else
            {
                if(ptrace(PTRACE_CONT, tid, nullptr, nullptr) == -1)
                {
                    if(errno != ESRCH)
                        cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
                }
                else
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
                mThread->SetPendingSignal(OwedSignal(deliver, ParkedSignal::Reported, info));
            }
            abandonSingleStep(tid);
            cancelStepOverIfOwner(tid);
            if(!stopAllThreads(tid))
                return;
            beginPause();
            cbException(sig, stop.faultAddress);
            requestPause(tid);
        }
        else
        {
            cbException(sig, stop.faultAddress);
            if(ptrace(PTRACE_CONT, tid, nullptr, PtraceData(deliver)) == -1)
            {
                if(errno != ESRCH)
                    cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
            }
        }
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
        restoreSignalInfo(tid, owed);
        return ptrace(PTRACE_CONT, tid, nullptr, PtraceData(owed.Signal())) != -1;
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
        if(ptrace(PTRACE_CONT, tid, nullptr, PtraceData(signal)) == -1)
        {
            if(errno != ESRCH)
                cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
        }
        else
            mThread->SetRunning(true);
    }

    void Debugger::continueOrPause(const pid_t tid, const OwedSignal & signal, const bool forcePark)
    {
        const ContinueResult continued = continueOrPark(tid, signal, forcePark);
        if(continued == ContinueResult::ContinuedUntracked)
            mUnregisteredRunning.insert(tid);
        else if(continued == ContinueResult::ParkedAlone)
        {
            mPauseRequested.store(false, std::memory_order_release);
            beginPause();
            cbPaused();
            requestPause(tid);
        }
    }

    Debugger::StepOff Debugger::stepPastBreakpointByte(Thread* thread, const uint64_t addr)
    {
        if(!mProcess || !thread)
            return StepOff::Consumed;

        const pid_t tid = thread->tid;
        const uint64_t rsp = thread->registers.Rsp();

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

        for(;;)
        {
            bool leftStopped = false;
            int stepErrno = 0;
            {
                std::unique_lock lock(mProcessMutex);
                if(thread->IsSuspended())
                {
                    leftStopped = true;
                    thread->SetAtBreakpoint(thread->registers.Rip() == addr);
                    if(owed.Signal() != 0)
                        thread->SetPendingSignal(owed);
                }
                else
                {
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
                if(stepErrno != ESRCH)
                    cbInternalError("PTRACE_SINGLESTEP failed: " + std::string(strerror(stepErrno)));
                if(lifted)
                    mProcess->RearmBreakpointByte(addr);
                if(ptrace(PTRACE_CONT, tid, nullptr, PtraceData(owed.Signal())) == -1)
                {
                    if(errno != ESRCH)
                        cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
                }
                else
                {
                    thread->SetRunning(true);
                }
                return StepOff::Consumed;
            }

            int stepStatus = 0;
            const pid_t waited = WaitPidNoIntr(tid, &stepStatus, __WALL);

            if(waited == -1)
            {
                cbInternalError("waitpid(step) failed: " + std::string(strerror(errno)));
                if(lifted)
                    mProcess->RearmBreakpointByte(addr);
                if(ptrace(PTRACE_CONT, tid, nullptr, nullptr) == -1)
                {
                    if(errno != ESRCH)
                        cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
                }
                else
                {
                    thread->SetRunning(true);
                }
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
                    if(ptrace(PTRACE_CONT, tid, nullptr, nullptr) == -1)
                    {
                        if(errno != ESRCH)
                            cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
                    }
                    else
                    {
                        thread->SetRunning(true);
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
                    if(mPauseRequested.load(std::memory_order_acquire))
                    {
                        if(lifted)
                            mProcess->RearmBreakpointByte(addr);
                        {
                            std::unique_lock lock(mProcessMutex);
                            thread->SetAtBreakpoint(thread->registers.Rip() == addr);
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
                            thread->SetAtBreakpoint(thread->registers.Rip() == addr);
                        }
                        return StepOff::Parked;
                    }
                    if(thread->registers.Rip() == addr)
                        continue;
                    if(lifted)
                        mProcess->RearmBreakpointByte(addr);
                    takeSilentStepOff(tid, addr, rsp);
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

            takeSilentStepOff(tid, addr, rsp);
            return StepOff::Stepped;
        }
    }

    Debugger::StepOff Debugger::deferStepOff(Thread* thread, const uint64_t addr, const int signal, const siginfo_t* info)
    {
        const OwedSignal deferred(signal, ParkedSignal::Filtered, info);

        const bool onByte = thread->registers.Rip() == addr;
        if(onByte)
        {
            const uint64_t rsp = thread->registers.Rsp();
            takeSilentStepOff(thread->tid, addr, rsp);
            mSilentStepOffs.push_back({thread->tid, addr, rsp});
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
        if(contError != ESRCH)
            cbInternalError("PTRACE_CONT failed: " + std::string(strerror(contError)));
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
        if(contError != ESRCH)
            cbInternalError("PTRACE_CONT failed: " + std::string(strerror(contError)));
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

    void Debugger::abandonSingleStep(const pid_t tid)
    {
        if(mThread)
            mThread->ClearSingleStep();

        restoreSourceByte(tid);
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
            if(errno != ESRCH)
                cbInternalError("PTRACE_GETEVENTMSG failed: " + std::string(strerror(errno)));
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
            if(ptrace(PTRACE_CONT, tid, nullptr, nullptr) == -1 && errno != ESRCH)
                cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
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
            if(ptrace(PTRACE_CONT, tid, nullptr, nullptr) == -1 && errno != ESRCH)
                cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
            return;

        default:
            continueUnlessSuspended(tid);
            return;
        }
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
            if(ptrace(PTRACE_CONT, tid, nullptr, nullptr) == -1 && errno != ESRCH)
                cbInternalError("PTRACE_CONT failed: " + std::string(strerror(errno)));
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
                    const bool planted = mStepOver.planted;
                    const uint64_t target = mStepOver.target;
                    mStepOver = {};

                    if(planted)
                        deleteBreakpoint(target);
                    mThread->SetAtBreakpoint(!planted);

                    restoreSourceByte(tid);

                    if(!stopAllThreads(tid))
                        return;
                    beginPause();
                    if(!planted)
                        dispatchBreakpoint(target);
                    cbStep();
                    requestPause(tid);
                    return;
                }

                if(mStepOver.planted)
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
                setRip(mThread, bpAddr);
                mThread->SetAtBreakpoint(true);

                if(const auto silent = takeSilentStepOff(tid, bpAddr, mThread->registers.Rsp()))
                {
                    if(!stopAllThreads(tid))
                        return;
                    if(silent->stepOver)
                        mStepOverPending.store(true, std::memory_order_release);
                    requestPause(tid);
                    return;
                }

                cancelStepOverIfOwner(tid);
                if(!stopAllThreads(tid))
                    return;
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
