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
#include <unordered_set>
#include <vector>

namespace ElfBug
{
    bool Debugger::shouldDeferStepStop(Thread* thread, const StopInfo & stop)
    {
        if(!thread)
            return false;
        if(thread->IsSingleStepping())
            return true;
        if(stop.kind != StopKind::Trap || !mProcess || !readRegisters(thread))
            return false;

        const uint64_t rip = thread->registers.Rip();
        if(rip == 0)
            return false;
        const uint64_t bpAddr = rip - 1;
        if(mStepOver.active && thread->tid == mStepOver.tid && bpAddr == mStepOver.target)
            return true;
        if(mStepResume.active && thread->tid == mStepResume.tid && bpAddr == mStepResume.address)
            return true;

        const uint64_t rsp = thread->registers.Rsp();
        return std::any_of(mSilentStepOffs.begin(), mSilentStepOffs.end(), [&](const SilentStepOff & silent)
        {
            return silent.stepOver && silent.tid == thread->tid && silent.address == bpAddr && silent.rsp == rsp;
        });
    }

    bool Debugger::claimBreakpointTrap(Thread* thread, const StopInfo & stop,
                                       std::vector<std::pair<pid_t, uint64_t>> & deferredSilentReleases)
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
        if(const auto silent = takeSilentStepOff(thread->tid, bpAddr, thread->registers.Rsp()))
        {
            if(silent->ownsInternal)
                deferredSilentReleases.emplace_back(thread->tid, bpAddr);
        }
        else
        {
            thread->SetPendingBreakpoint(bpAddr);
        }
        return true;
    }

    void Debugger::repairStoppedThread(Thread* thread, const int status,
                                       std::vector<std::pair<pid_t, uint64_t>> & deferredSilentReleases)
    {
        if(!thread || !readRegisters(thread))
            return;

        const StopInfo stop = InspectStop(thread->tid, status);
        if(thread->IsSingleStepping() && thread->StepsPushf() && stop.kind == StopKind::Trap)
            maskPushedTrapFlag(thread);

        const bool ours = claimBreakpointTrap(thread, stop, deferredSilentReleases);

        if(stop.ShouldQueueOnSweep())
            thread->SetPendingSignal(OwedSignal(stop.code, ParkedSignal::Unreported, stop.Info(), stop.faultAddress));
        else if(!ours && !thread->IsSingleStepping() && stop.IsForeignTrap())
            thread->SetPendingSignal(OwedSignal(SIGTRAP, ParkedSignal::Unreported, stop.Info()));
    }

    void Debugger::reportLeaderExit(const int exitCode)
    {
        exitProcessEvent(mMainPid.load(std::memory_order_relaxed), exitCode);
        mIsRunning.store(false, std::memory_order_release);
    }

    bool Debugger::stopAllThreads(const pid_t except, const bool preserveStepTraps)
    {
        if(!mProcess)
            return true;

        const pid_t tgid = mMainPid.load(std::memory_order_relaxed);
        if(tgid <= 0)
            return true;

        std::unordered_set<pid_t> timedOut;
        std::unordered_set<pid_t> drainedTraps;
        std::vector<std::pair<pid_t, uint64_t>> deferredSilentReleases;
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
                for(const auto & [silentTid, bpAddr] : deferredSilentReleases)
                {
                    releaseInternalBreakpoint(bpAddr);
                    if(mProcess && !mProcess->HasBreakpoint(bpAddr))
                    {
                        std::unique_lock lock(mProcessMutex);
                        if(Thread* silentThread = mProcess->FindThread(silentTid))
                            silentThread->SetAtBreakpoint(false);
                    }
                }
                if(rejectedExec)
                {
                    beginPause();
                    requestPause(tgid);
                    return false;
                }
                return true;
            }

            // Interrupt every running thread up front and reap with waitpid(-1) so dying
            // non-leader threads are reaped before the group leader (delay_group_leader).
            std::unordered_set<pid_t> waiting;
            for(const pid_t tid : running)
            {
                Thread* thread = nullptr;
                {
                    std::shared_lock lock(mProcessMutex);
                    thread = mProcess->FindThread(tid);
                }
                if(!thread)
                    continue;

                {
                    const std::string reason = procfs::ReadWaitReason(tgid, tid);
                    std::unique_lock lock(mProcessMutex);
                    if(!thread->IsSuspended())
                        thread->SetWaitReason(reason);
                }
                if(ptrace(PTRACE_INTERRUPT, tid, nullptr, nullptr) == -1)
                {
                    reportPtraceError("PTRACE_INTERRUPT", errno);
                    std::unique_lock lock(mProcessMutex);
                    if(Thread* stopped = mProcess->FindThread(tid))
                        stopped->SetRunning(false);
                    continue;
                }
                waiting.insert(tid);
            }

            auto deadline = std::chrono::steady_clock::now() + kStopWaitTimeout;
            std::chrono::microseconds backoff = kStopPollMin;
            int idlePolls = 0;

            while(!waiting.empty())
            {
                int status = 0;
                const pid_t tid = waitpid(-1, &status, __WALL | __WNOTHREAD | WNOHANG);
                if(tid == -1 && errno == EINTR)
                    continue;
                if(tid == -1 && errno == ECHILD)
                {
                    std::unique_lock lock(mProcessMutex);
                    for(const pid_t gone : waiting)
                    {
                        if(Thread* stopped = mProcess->FindThread(gone))
                            stopped->SetRunning(false);
                    }
                    waiting.clear();
                    break;
                }
                if(tid == 0)
                {
                    if(std::chrono::steady_clock::now() >= deadline)
                    {
                        for(const pid_t stuck : waiting)
                        {
                            timedOut.insert(stuck);
                            cbInternalError("thread " + std::to_string(stuck) +
                                            " did not stop; it may be stuck in uninterruptible I/O");
                        }
                        break;
                    }
                    if(idlePolls++ < kStopPollYields)
                    {
                        std::this_thread::yield();
                        continue;
                    }
                    std::this_thread::sleep_for(backoff);
                    backoff = std::min<std::chrono::microseconds>(backoff * 2, kPollInterval);
                    continue;
                }

                deadline = std::chrono::steady_clock::now() + kStopWaitTimeout;
                backoff = kStopPollMin;
                idlePolls = 0;
                waiting.erase(tid);

                if(WIFEXITED(status) || WIFSIGNALED(status))
                {
                    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
                    if(tid == tgid)
                    {
                        reportLeaderExit(code);
                        return false;
                    }
                    bool ours = false;
                    {
                        std::shared_lock lock(mProcessMutex);
                        ours = mProcess && mProcess->FindThread(tid) != nullptr;
                    }
                    if(ours)
                        exitThreadEvent(tid);
                    continue;
                }

                Thread* thread = nullptr;
                {
                    std::shared_lock lock(mProcessMutex);
                    thread = mProcess ? mProcess->FindThread(tid) : nullptr;
                }
                if(!thread)
                {
                    if(ThreadGroupId(tid) == tgid)
                    {
                        createThreadEvent(tid, tgid, false);
                        std::shared_lock lock(mProcessMutex);
                        thread = mProcess ? mProcess->FindThread(tid) : nullptr;
                    }
                    else
                    {
                        mPendingStops.push_back({tid, status});
                        continue;
                    }
                }
                if(!thread)
                    continue;

                const auto markStopped = [&]
                {
                    std::unique_lock lock(mProcessMutex);
                    if(Thread* stopped = mProcess->FindThread(tid))
                        stopped->SetRunning(false);
                };

                const StopInfo stop = InspectStop(tid, status);
                if(stop.kind == StopKind::PtraceEvent)
                {
                    if(stop.ptraceEvent == PTRACE_EVENT_CLONE)
                        registerClone(tid);
                    else if(stop.ptraceEvent == PTRACE_EVENT_EXEC && tid == tgid)
                    {
                        deferredSilentReleases.clear();
                        if(!applyExec(tid))
                            rejectedExec = true;
                        std::unique_lock lock(mProcessMutex);
                        if(Thread* execed = mProcess->FindThread(tid))
                            execed->SetRunning(false);
                        continue;
                    }

                    if(!ptraceCont(tid))
                        markStopped();
                    else if(stop.ptraceEvent == PTRACE_EVENT_EXIT)
                        waiting.insert(tid);
                    continue;
                }

                if(tid == except)
                {
                    mPendingStops.push_back({tid, status});
                    continue;
                }

                // Linux checks PTRACE_INTERRUPT before dequeue_signal() in get_signal().
                // If this thread already hit our int3, continue it once inside get_signal()
                // so the queued SIGTRAP is reaped and rewound before any breakpoint disarm.
                if(stop.kind == StopKind::Interrupt && !thread->IsSingleStepping() &&
                        drainedTraps.count(tid) == 0 && readRegisters(thread))
                {
                    const uint64_t rip = thread->registers.Rip();
                    if(rip > 0 && mProcess->HasBreakpoint(rip - 1) &&
                            procfs::HasPendingSignal(tgid, tid, SIGTRAP))
                    {
                        drainedTraps.insert(tid);
                        if(ptraceCont(tid))
                        {
                            waiting.insert(tid);
                            continue;
                        }
                    }
                }

                const bool ownReason = stop.kind == StopKind::Trap || stop.kind == StopKind::Signal;
                {
                    std::unique_lock lock(mProcessMutex);
                    thread->SetRunning(false);
                    if(ownReason && !thread->IsSuspended())
                        thread->SetWaitReason({});
                }
                if(ownReason)
                {
                    if(preserveStepTraps && shouldDeferStepStop(thread, stop))
                        mPendingStops.push_back({tid, status});
                    else
                        repairStoppedThread(thread, status, deferredSilentReleases);
                }
            }
        }
    }

    bool Debugger::anyThreadRunningLocked() const
    {
        if(!mProcess)
            return false;
        for(const auto & entry : mProcess->threads)
        {
            if(entry.second->IsRunning())
                return true;
        }
        return false;
    }

    bool Debugger::anyThreadRunning() const
    {
        std::shared_lock lock(mProcessMutex);
        return anyThreadRunningLocked();
    }

    bool Debugger::resumeAllThreads(const pid_t except)
    {
        mAllStopped = false;

        if(!mProcess)
            return true;

        std::vector<pid_t> stopped;
        {
            std::shared_lock lock(mProcessMutex);
            for(const auto & [tid, thread] : mProcess->threads)
            {
                if(tid == except || thread->IsRunning() || thread->IsSuspended())
                    continue;
                stopped.push_back(tid);
            }
        }

        // Pass one: every thread steps off its own breakpoint while the rest stay frozen.
        std::vector<pid_t> parked;
        for(const pid_t tid : stopped)
        {
            if(!mProcess || !mIsRunning.load(std::memory_order_acquire))
                return false;

            Thread* thread = nullptr;
            {
                std::shared_lock lock(mProcessMutex);
                thread = mProcess->FindThread(tid);
                if(!thread || thread->IsRunning() || thread->IsSuspended())
                    continue;
            }

            // A thread frozen just before the byte has not hit it; stepping it off would
            // skip the hit. Only a rewound thread owes a step.
            if(!thread->AtBreakpoint() || !readRegisters(thread))
                continue;

            const uint64_t rip = thread->registers.Rip();
            if(!mProcess->HasBreakpoint(rip))
                continue;

            const StepOff stepped = stepPastBreakpointByte(thread, rip);
            if(stepped == StepOff::Interrupted)
            {
                mAllStopped = true;
                return false;
            }
            if(stepped == StepOff::Consumed && (!mProcess || !mIsRunning.load(std::memory_order_acquire)))
                return false;
            if(stepped == StepOff::Parked)
                parked.push_back(tid);
        }

        // Pass two: only now is anything actually running.
        for(const pid_t tid : stopped)
        {
            if(!mProcess || !mIsRunning.load(std::memory_order_acquire))
                return false;

            if(std::find(parked.begin(), parked.end(), tid) != parked.end())
                continue;

            int contError = 0;
            {
                std::unique_lock lock(mProcessMutex);
                Thread* thread = mProcess->FindThread(tid);
                // Pass one can leave a thread running, and it is no longer in ptrace-stop.
                if(!thread || thread->IsRunning() || thread->IsSuspended())
                    continue;

                if(thread->IsSingleStepping())
                {
                    const OwedSignal delivered = resolveForDelivery(thread->TakePendingSignal());
                    restoreSignalInfo(tid, delivered);
                    if(delivered.Signal() != 0)
                        thread->SetStepsPushf(false);
                    if(thread->StepInto(delivered.Signal()))
                        thread->SetRunning(true);
                    else
                        contError = errno;
                }
                else if(continueWith(tid, thread->TakePendingSignal()))
                    thread->SetRunning(true);
                else
                    contError = errno;
            }
            reportPtraceError("PTRACE_CONT", contError);
        }

        // A resume that landed after the park found nothing running to poke, so no drain
        // would pick it up; give each parked thread its step-off and continue now.
        return std::all_of(parked.begin(), parked.end(), [this](const pid_t tid)
        {
            return mIsRunning.load(std::memory_order_acquire) && resumeStoppedThread(tid);
        });
    }

    void Debugger::abandonAllStop(const pid_t except)
    {
        if(!mAllStopped || !mPendingStops.empty() || mPendingPauseTid != 0)
            return;

        if(anyThreadRunning())
            return;

        resumeAllThreads(except);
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
        return std::any_of(mPendingResume.begin(), mPendingResume.end(), [this](const pid_t tid)
        {
            Thread* thread = mProcess->FindThread(tid);
            if(!thread || thread->IsSuspended() || thread->IsRunning())
                return false;
            return thread->Owed().Undecided() || (thread->AtBreakpoint() && mProcess->HasBreakpoint(thread->registers.Rip()));
        });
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
        reportPtraceError("PTRACE_CONT", contError);
        return true;
    }

    Debugger::ContinueResult Debugger::continueOrPark(const pid_t tid, const OwedSignal & signal, const bool forcePark)
    {
        bool parked = false;
        bool alone = false;
        bool untracked = false;
        int contError = 0;
        {
            std::unique_lock lock(mProcessMutex);
            if(mThread && (forcePark || mThread->IsSuspended()))
            {
                if(signal.Signal() != 0)
                    mThread->SetPendingSignal(signal);
                parked = true;
                alone = !anyThreadRunningLocked();
            }
            else
            {
                if(!continueWith(tid, signal))
                    contError = errno;
                else if(mThread)
                    mThread->SetRunning(true);
                else
                    untracked = true;
            }
        }
        reportPtraceError("PTRACE_CONT", contError);

        if(parked)
            return alone ? ContinueResult::ParkedAlone : ContinueResult::Parked;
        return untracked ? ContinueResult::ContinuedUntracked : ContinueResult::Continued;
    }

    void Debugger::continueUnlessSuspended(const pid_t tid)
    {
        const ContinueResult continued = continueOrPark(tid, {}, false);
        if(continued == ContinueResult::Parked || continued == ContinueResult::ParkedAlone)
            leaveParked(tid);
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
}
