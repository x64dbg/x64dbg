#include <ElfBug/core/Debugger.h>
#include <ElfBug/process/ProcessArch.h>
#include <ElfBug/process/ProcessList.h>
#include <ElfBug/process/ProcFs.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <csignal>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ElfBug
{
    namespace
    {
        void collectClonedChild(const pid_t parent, const int status, std::vector<pid_t> & clones)
        {
            if(PtraceEvent(status) != PTRACE_EVENT_CLONE)
                return;
            unsigned long child = 0;
            if(ptrace(PTRACE_GETEVENTMSG, parent, nullptr, &child) != -1 && child != 0)
                clones.push_back(static_cast<pid_t>(child));
        }

        void addReleaseSignal(std::vector<OwedSignal> & signals, const OwedSignal & signal)
        {
            const auto same = [&signal](const OwedSignal & kept) { return kept.Signal() == signal.Signal(); };
            if(signal.Signal() != 0 && std::none_of(signals.begin(), signals.end(), same))
                signals.push_back(signal);
        }

        bool rewindOwnTrap(const pid_t tid, const Process* process)
        {
            if(!process)
                return false;
            constexpr auto ripOffset = offsetof(user_regs_struct, rip);
            errno = 0;
            const long rip = ptrace(PTRACE_PEEKUSER, tid, reinterpret_cast<void*>(ripOffset), nullptr);
            if(errno != 0 || !process->HasBreakpoint(static_cast<uint64_t>(rip) - 1))
                return false;
            return ptrace(PTRACE_POKEUSER, tid, reinterpret_cast<void*>(ripOffset),
                          reinterpret_cast<void*>(rip - 1)) != -1;
        }

        void keepReleaseSignal(const pid_t tid, const int status, const Process* process, std::vector<OwedSignal> & signals)
        {
            const StopInfo stop = InspectStop(tid, status);
            if(stop.ShouldQueueOnSweep())
                addReleaseSignal(signals, OwedSignal(stop.code, ParkedSignal::Unreported, stop.Info()));
            else if(stop.IsForeignTrap() && !rewindOwnTrap(tid, process))
                addReleaseSignal(signals, OwedSignal(SIGTRAP, ParkedSignal::Unreported, stop.Info()));
        }
    }

    std::string PtraceErrorMessage(const int err, const int ptraceScope)
    {
        std::string message = std::strerror(err);
        if(err == EPERM && ptraceScope > 0)
            message += " (kernel.yama.ptrace_scope is " + std::to_string(ptraceScope) + ")";
        return message;
    }

    std::string ArchRejectMessage(const Arch arch)
    {
        const char* name = arch == Arch::I386 ? "i386" : "unknown";
        return "unsupported architecture (" + std::string(name) + "); only x86_64 is supported";
    }

    bool Debugger::attachToProcess()
    {
        const pid_t pid = mAttachPid;
        std::vector<pid_t> attached;
        std::vector<pid_t> acquired;
        std::vector<pid_t> unstopped;
        std::unordered_map<pid_t, OwedSignal> attachPendingSignals;

        auto rollback = [&]
        {
            const std::unordered_set<pid_t> leftRunning(unstopped.begin(), unstopped.end());
            for(const pid_t tid : attached)
            {
                std::vector<OwedSignal> signals;
                const auto pending = attachPendingSignals.find(tid);
                if(pending != attachPendingSignals.end())
                    addReleaseSignal(signals, pending->second);

                if(leftRunning.count(tid) > 0)
                    releaseRunningThread(tid, pid, false, std::move(signals));
                else
                    releaseThread(tid, pid, signals);
            }
        };

        // Rescan until a pass finds nothing new. Only a running thread can clone and every pass
        // stops the ones it finds, so this terminates.
        std::unordered_set<pid_t> seen;
        bool added = true;
        while(added)
        {
            added = false;

            std::vector<pid_t> tids;
            if(!ReadTaskList(pid, tids))
            {
                rollback();
                cbInternalError("cannot attach to pid " + std::to_string(pid) + ": the process exited");
                return false;
            }

            for(const pid_t tid : tids)
            {
                if(!seen.insert(tid).second)
                    continue;
                added = true;

                // Seize with no options first so clone/exec/exit events cannot fire before every task is acquired.
                if(ptrace(PTRACE_SEIZE, tid, nullptr, nullptr) == -1)
                {
                    const int err = errno;
                    if(err == ESRCH)
                        continue;
                    std::string message = "cannot attach to pid " + std::to_string(pid) + ": " +
                                          PtraceErrorMessage(err, procfs::ReadPtraceScope());
                    if(tid != pid)
                        message += " (thread " + std::to_string(tid) + ")";
                    rollback();
                    cbInternalError(message);
                    return false;
                }
                attached.push_back(tid);

                if(ptrace(PTRACE_INTERRUPT, tid, nullptr, nullptr) == -1)
                {
                    const int err = errno;
                    if(err == ESRCH)
                        continue;
                    rollback();
                    cbInternalError("PTRACE_INTERRUPT failed for thread " +
                                    std::to_string(tid) + ": " + std::string(strerror(err)));
                    return false;
                }

                int status = 0;
                const WaitResult waited = WaitForStop(tid, status);
                if(waited == WaitResult::TimedOut)
                {
                    unstopped.push_back(tid);
                    rollback();
                    cbInternalError("cannot attach to pid " + std::to_string(pid) +
                                    ": thread " + std::to_string(tid) +
                                    " did not stop; it may be stuck in uninterruptible I/O");
                    return false;
                }
                if(waited == WaitResult::Gone || !WIFSTOPPED(status))
                    continue;

                if(ptrace(PTRACE_SETOPTIONS, tid, nullptr, PtraceData(kPtraceOptions)) == -1)
                {
                    const int err = errno;
                    if(err == ESRCH)
                        continue;
                    rollback();
                    cbInternalError("PTRACE_SETOPTIONS failed for thread " +
                                    std::to_string(tid) + ": " + std::string(strerror(err)));
                    return false;
                }

                acquired.push_back(tid);

                const StopInfo stop = InspectStop(tid, status);
                if(stop.ShouldQueueOnSweep() || stop.IsForeignTrap())
                    attachPendingSignals[tid] = OwedSignal(stop.code, ParkedSignal::Unreported, stop.Info(), stop.faultAddress);
            }
        }

        if(std::find(acquired.begin(), acquired.end(), pid) == acquired.end())
        {
            rollback();
            cbInternalError("cannot attach to pid " + std::to_string(pid) +
                            ": the main thread exited during attach");
            return false;
        }

        if(mDetachRequested.load(std::memory_order_acquire))
        {
            rollback();
            cbDetach();
            return false;
        }

        const Arch arch = DetectArchFromProcExe(pid);
        if(arch != Arch::X86_64)
        {
            rollback();
            cbInternalError("cannot attach to pid " + std::to_string(pid) + ": " +
                            ArchRejectMessage(arch));
            return false;
        }

        mMainPid.store(pid, std::memory_order_release);
        createProcessEvent(pid, arch);

        for(const pid_t tid : acquired)
        {
            if(tid != pid)
                createThreadEvent(tid, pid, false);
        }

        if(!attachPendingSignals.empty())
        {
            std::unique_lock lock(mProcessMutex);
            for(const auto & [tid, pending] : attachPendingSignals)
            {
                if(Thread* thread = mProcess->FindThread(tid))
                    thread->SetPendingSignal(pending);
            }
        }

        return true;
    }

    WaitResult Debugger::restopForDetach(const pid_t tid, const bool sendInterrupt,
                                         std::vector<OwedSignal> & signals,
                                         std::vector<pid_t> & clones)
    {
        if(sendInterrupt && ptrace(PTRACE_INTERRUPT, tid, nullptr, nullptr) == -1)
            return WaitResult::Gone;

        int status = 0;
        const WaitResult waited = WaitForStop(tid, status);
        if(waited != WaitResult::Stopped)
            return waited;
        if(WIFEXITED(status) || WIFSIGNALED(status) || !WIFSTOPPED(status))
            return WaitResult::Gone;

        collectClonedChild(tid, status, clones);
        keepReleaseSignal(tid, status, mProcess, signals);
        return WaitResult::Stopped;
    }

    void Debugger::releaseRunningThread(const pid_t tid, const pid_t tgid, const bool sendInterrupt, std::vector<OwedSignal> signals)
    {
        struct PendingRelease
        {
            pid_t tid = 0;
            bool sendInterrupt = false;
            bool stopped = false;
            std::vector<OwedSignal> signals;
        };

        std::vector<PendingRelease> pending;
        pending.push_back({tid, sendInterrupt, false, std::move(signals)});

        while(!pending.empty())
        {
            PendingRelease current = std::move(pending.back());
            pending.pop_back();
            if(current.stopped)
            {
                releaseThread(current.tid, tgid, current.signals);
                continue;
            }

            bool sendInt = current.sendInterrupt;
            bool reported = false;
            std::vector<pid_t> clones;
            for(;;)
            {
                const WaitResult result = restopForDetach(current.tid, sendInt, current.signals, clones);
                if(result == WaitResult::Gone)
                    break;
                if(result == WaitResult::Stopped)
                {
                    current.stopped = true;
                    break;
                }
                sendInt = false;
                if(!reported)
                {
                    cbDebugString("thread " + std::to_string(current.tid) + " has not stopped yet, "
                                  "it may be in uninterruptible I/O; waiting for it before releasing it");
                    reported = true;
                }
            }

            if(!current.stopped)
                continue;

            if(clones.empty())
            {
                releaseThread(current.tid, tgid, current.signals);
                continue;
            }

            // Release newly cloned children before detaching the parent thread.
            pending.push_back(std::move(current));
            std::reverse(clones.begin(), clones.end());
            for(const pid_t child : clones)
                pending.push_back({child, false, false, {}});
        }
    }

    void Debugger::releaseThread(const pid_t tid, const pid_t tgid, const std::vector<OwedSignal> & signals)
    {
        const OwedSignal first = signals.empty() ? OwedSignal() : signals.front();
        restoreSignalInfo(tid, first);
        if(ptrace(PTRACE_DETACH, tid, nullptr, PtraceData(first.Signal())) == -1)
        {
            reportPtraceError("PTRACE_DETACH", errno);
            return;
        }
        for(size_t i = 1; i < signals.size(); i++)
            tgkill(tgid, tid, signals[i].Signal());
    }

    void Debugger::releaseForeignClone(const pid_t tid, const pid_t tgid, const bool running)
    {
        releaseRunningThread(tid, tgid, running, {});
    }

    void Debugger::detachFromProcess()
    {
        mDetachRequested.store(false, std::memory_order_release);
        mPendingStops.clear();
        mPendingPauseTid = 0;

        if(!mProcess)
        {
            mPaused.store(false, std::memory_order_release);
            mIsRunning.store(false, std::memory_order_release);
            cbDetach();
            return;
        }

        const pid_t pid = mProcess->pid;

        {
            std::unique_lock lock(mProcessMutex);
            for(const auto & [tid, thread] : mProcess->threads)
                thread->ClearLiftedBreakpoint();
        }
        if(!mProcess->DisarmAllBreakpointBytes())
            cbInternalError("could not restore every breakpoint byte before detaching");

        for(const pid_t tid : mUnregisteredRunning)
        {
            const pid_t tgid = ThreadGroupId(tid);
            releaseForeignClone(tid, tgid != 0 ? tgid : pid, true);
        }
        mUnregisteredRunning.clear();

        struct DetachTarget
        {
            pid_t tid = 0;
            OwedSignal signal;
            bool running = false;
        };
        std::vector<DetachTarget> targets;
        {
            std::shared_lock lock(mProcessMutex);
            for(const auto & [tid, thread] : mProcess->threads)
                targets.push_back({tid, resolveForDelivery(thread->Owed()), thread->IsRunning()});
        }

        mMainPid.store(0, std::memory_order_release);

        for(const DetachTarget & target : targets)
        {
            std::vector<OwedSignal> signals;
            addReleaseSignal(signals, target.signal);
            if(target.running)
                releaseRunningThread(target.tid, pid, true, std::move(signals));
            else
                releaseThread(target.tid, pid, signals);
        }

        mStepOver = {};
        mStepResume = {};
        mSilentStepOffs.clear();

        {
            std::unique_lock lock(mProcessMutex);
            mProcess = nullptr;
            mThread = nullptr;
            mProcesses.clear();
        }

        if(mAttachPid == 0)
            mDetachedChildren.push_back(pid);

        mPaused.store(false, std::memory_order_release);
        mIsRunning.store(false, std::memory_order_release);

        cbDetach();
    }
}
