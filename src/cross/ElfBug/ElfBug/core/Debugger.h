#pragma once

#include <ElfBug/core/SignalFilters.h>
#include <ElfBug/process/Process.h>
#include <ElfBug/process/ProcessArch.h>
#include <ElfBug/thread/Thread.h>
#include <ElfBug/types/Arch.h>
#include <ElfBug/types/Breakpoint.h>
#include <ElfBug/types/Ptrace.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ElfBug
{
    constexpr long kPtraceOptions =
        PTRACE_O_TRACESYSGOOD |
        PTRACE_O_TRACECLONE |
        PTRACE_O_TRACEEXEC |
        PTRACE_O_TRACEEXIT;

    constexpr long kLaunchPtraceOptions = kPtraceOptions | PTRACE_O_EXITKILL;

    constexpr auto kPollInterval = std::chrono::milliseconds(1);
    constexpr auto kStopPollMin = std::chrono::microseconds(10);
    constexpr int kStopPollYields = 32;
    constexpr auto kStopWaitTimeout = std::chrono::milliseconds(250);

    std::string PtraceErrorMessage(int err, int ptraceScope);

    std::string ArchRejectMessage(Arch arch);

    // si_addr is only a fault address for kernel-raised signals.
    uint64_t FaultAddress(int signal, const siginfo_t & info);

    // Filtered and no fault: a step does not show its handler.
    bool HidesHandler(const OwedSignal & owed);

    bool SweepShouldQueue(int signal, bool hardware);

    bool ForeignTrapShouldQueue(int signal, const siginfo_t & info);

    enum class WaitResult
    {
        Stopped,
        Gone,
        TimedOut,
    };

    WaitResult WaitForStop(pid_t tid, int & status);

    enum class StopKind
    {
        Exited,
        Terminated,
        PtraceEvent,
        Interrupt,
        GroupStop,
        Trap,
        Signal,
        Unknown,
    };

    struct StopInfo
    {
        StopKind kind = StopKind::Unknown;
        int code = 0;        // exit code, -termsig, or WSTOPSIG
        int ptraceEvent = 0; // PTRACE_EVENT_* when kind == PtraceEvent
        bool haveSiginfo = false;
        siginfo_t siginfo{};
        bool kernelFault = false;
        uint64_t faultAddress = 0;

        [[nodiscard]] const siginfo_t* Info() const { return haveSiginfo ? &siginfo : nullptr; }
        [[nodiscard]] bool IsForeignTrap() const;
        [[nodiscard]] bool ShouldQueueOnSweep() const;
    };

    StopInfo DecodeStop(int status, bool haveSiginfo, const siginfo_t & info, int siginfoErrno = 0);
    StopInfo InspectStop(pid_t tid, int status);

    class Debugger
    {
    public:
        Debugger();
        virtual ~Debugger();

        bool Init(const char* path, const char* const* argv = nullptr, const char* workingDirectory = nullptr);

        bool Attach(pid_t processId);
        void Start();
        bool Continue();
        bool StepInto();
        bool StepOver();
        void Pause();
        bool Stop();
        bool Detach();

        [[nodiscard]] bool IsPaused() const { return mPaused.load(std::memory_order_acquire); }

        bool SwitchThread(pid_t tid);
        bool SetThreadSuspended(pid_t tid, bool suspended);

        bool SetBreakpoint(uint64_t address);
        bool DeleteBreakpoint(uint64_t address);
        bool SetBreakpointEnabled(uint64_t address, bool enabled);
        bool ResetBreakpointHitCount(uint64_t address);
        [[nodiscard]] bool HasBreakpoint(uint64_t address) const;
        [[nodiscard]] bool IsBreakpointEnabled(uint64_t address) const;
        [[nodiscard]] size_t BreakpointCount() const;
        [[nodiscard]] std::vector<BreakpointInfo> Breakpoints() const;
        bool SetRegister(size_t offset, uint64_t value);

        [[nodiscard]] SignalFilters & Signals() { return mSignals; }
        [[nodiscard]] const SignalFilters & Signals() const { return mSignals; }

    protected:
        virtual void cbCreateProcess(pid_t pid, uint64_t entryPoint);
        virtual void cbExitProcess(int exitCode);
        virtual void cbCreateThread(pid_t tid);
        virtual void cbExitThread(pid_t tid);
        virtual void cbException(int signal, uint64_t address);
        virtual void cbBreakpoint(const BreakpointInfo & info);
        virtual void cbStep();
        virtual void cbSystemBreakpoint();
        virtual void cbAttachBreakpoint();
        virtual void cbDetach();
        virtual void cbExec();
        virtual void cbInternalError(const std::string & error);
        virtual void cbDebugString(const std::string & text);
        virtual void cbPaused();
        // A signal that did not stop and has log on.
        virtual void cbSignalFiltered(int signal, pid_t tid, bool passed);

        // Also drops any silent step-off or pending-breakpoint record at the address.
        bool deleteBreakpoint(uint64_t address);
        bool releaseInternalBreakpoint(uint64_t address);
        void clearBreakpointTracking(uint64_t address);
        [[nodiscard]] bool isAddressLifted(uint64_t address) const;
        bool disarmUserBreakpointSafely(uint64_t address, const std::function<bool()> & mutate);
        bool readRegisters(Thread* thread);
        bool setRip(Thread* thread, uint64_t address);

        Process* mProcess = nullptr;
        Thread* mThread = nullptr;
        std::unordered_map<pid_t, Process> mProcesses;
        mutable std::shared_mutex mProcessMutex;

    private:
        struct RawStop
        {
            pid_t tid = 0;
            int status = 0;
        };

        struct TracerCommand
        {
            std::function<bool()> fn;
            bool done = false;
            bool ok = false;
        };

        void debugLoop();
        void resetSessionState();
        bool launchChild();
        bool startLaunchedProcess();
        bool attachToProcess();
        void wakeTracer() const;
        bool runOnTracer(std::function<bool()> fn);
        bool hasPendingCommands();
        void drainCommands();
        void cancelPendingCommands();
        void drainTracerRequests();
        pid_t waitForNextEvent(int childEventFd, int & status);
        pid_t waitForStepStop(pid_t tid, int & status);
        void reapDetachedChildren();
        void detachFromProcess();
        void handleSignal(pid_t tid, int status);
        void handleInterrupt(pid_t tid, bool wasRunning, bool suspended);
        void handlePtraceEvent(pid_t tid, int event);
        void handleTrap(pid_t tid, const StopInfo & stop, bool wasRunning);
        void pauseAndResume(pid_t reported);
        void requestPause(pid_t tid);

        enum class StepOff
        {
            Stepped,     // RIP is past the byte and it is armed again
            Parked,      // thread is suspended: byte armed again, RIP still on it
            Deferred,    // filtered non-fault signal parked on thread; caller continues it
            Continued,   // deferred signal already continued (thread's signal slot was occupied)
            Interrupted, // an unrelated stop was queued for debugLoop; caller aborts
            Consumed,    // thread exited, exec'd, or failed and was continued
        };
        StepOff stepPastBreakpointByte(Thread* thread, uint64_t addr);
        StepOff deferStepOff(Thread* thread, uint64_t addr, int signal, const siginfo_t* info);
        // Continues a Deferred thread immediately.
        StepOff stepOffAlone(Thread* thread, uint64_t addr);
        // False when the stop was used up or interrupted.
        bool stepOffAndRun(Thread* thread, uint64_t addr);
        void abandonSingleStep(pid_t tid);
        void onExec();
        bool applyExec(pid_t tid);
        void handleExecEvent(pid_t tid);
        void parkForRejectedExec(pid_t tid);
        void replaceExecedThread(pid_t formerTid, pid_t tid);

        // Stops every running thread other than except. False if the session ended (leader exit or rejected exec).
        // When preserveStepTraps is true, active step completions are queued in mPendingStops instead of repaired.
        bool stopAllThreads(pid_t except, bool preserveStepTraps = false);
        void reportLeaderExit(int exitCode);
        void drainPendingResumes();
        bool pendingResumeNeedsAllStop();
        bool resumeStoppedThread(pid_t tid);
        void continueUnlessSuspended(pid_t tid);
        void leaveParked(pid_t tid);
        enum class ContinueResult
        {
            Continued,
            ContinuedUntracked,
            Parked,
            ParkedAlone
        };
        ContinueResult continueOrPark(pid_t tid, const OwedSignal & signal, bool forcePark);
        [[nodiscard]] bool anyThreadRunning() const;
        [[nodiscard]] bool anyThreadRunningLocked() const;
        // False if a pass-one step-off was interrupted or ended the session.
        bool resumeAllThreads(pid_t except);
        void abandonAllStop(pid_t except);
        Thread* findPendingBreakpointThread() const;
        Thread* findPendingSignalThread() const;
        bool shouldDeferStepStop(Thread* thread, const StopInfo & stop);
        void repairStoppedThread(Thread* thread, int status,
                                 std::vector<std::pair<pid_t, uint64_t>> & deferredSilentReleases);
        bool claimBreakpointTrap(Thread* thread, const StopInfo & stop,
                                 std::vector<std::pair<pid_t, uint64_t>> & deferredSilentReleases);
        void reportSignal(pid_t tid, const StopInfo & stop, bool wasRunning);
        void resumeFilteredSignal(pid_t tid, const OwedSignal & owed, bool fault, bool wasRunning);
        // Single-steps the current thread again, or continues it when the step fails.
        void reissueStep(pid_t tid, int signal);
        // Reports a pause when the park leaves nothing running.
        void continueOrPause(pid_t tid, const OwedSignal & signal, bool forcePark);
        // Re-checks the pass filter for a reported signal so live filter edits affect the parked stop.
        [[nodiscard]] OwedSignal resolveForDelivery(const OwedSignal & owed) const;
        // Injected at a later stop, the kernel would otherwise build an SI_USER siginfo.
        static void restoreSignalInfo(pid_t tid, const OwedSignal & owed);
        // PTRACE_CONT with the signal and its siginfo. False with errno set when it fails.
        bool continueWith(pid_t tid, const OwedSignal & owed) const;
        void reportPtraceError(const char* op, int err);
        bool ptraceCont(pid_t tid, int signal = 0);

        struct SignalDecision
        {
            bool stop = true;
            int deliver = 0; // the signal to inject on resume, or 0
        };
        // Logs a signal that does not stop and has log on.
        [[nodiscard]] SignalDecision decideSignal(int signal, pid_t tid, bool fault);
        // A sweep never parks a kernel fault, so it is decided as no fault.
        [[nodiscard]] SignalDecision decideParkedSignal(const Thread* thread);
        // Before a step, resolves an undecided parked signal in place unless it should stop.
        void resolveUndecidedSignal(Thread* thread);

        struct StepOverRequest
        {
            bool active = false;
            uint64_t target = 0;
            pid_t tid = 0;
            uint64_t rspFloor = 0;
        };

        enum class StepOverArm
        {
            Armed,       // temp breakpoint planted, caller continues the thread
            SingleStep,  // nothing to run to, caller single-steps
            Parked,      // the thread is suspended: nothing armed, nothing stepped, caller drops the step
            Interrupted, // step-off was interrupted by a queued stop; caller returns to debugLoop
            Consumed     // the stop was used up stepping off the source breakpoint
        };
        StepOverArm armStepOver(pid_t tid);
        void cancelStepOver(pid_t tid);
        void cancelStepOverIfOwner(pid_t tid);

        // A thread running a hidden handler back to the instruction a step was interrupted at.
        struct StepResume
        {
            bool active = false;
            pid_t tid = 0;
            uint64_t address = 0;
            uint64_t rsp = 0;
        };
        bool armStepResume(pid_t tid, const OwedSignal & owed);
        void cancelStepResume();
        // sigreturn restores RSP exactly; a handler on an alternate stack can run above it, so no floor test.
        bool takeStepResumeTrap(pid_t tid, uint64_t address);
        void liftBreakpointForStep(Thread* thread, uint64_t address);
        void restoreSourceByte(pid_t tid);
        // A thread returning from a hidden handler to a breakpoint it was already reported at.
        struct SilentStepOff
        {
            pid_t tid = 0;
            uint64_t address = 0;
            uint64_t rsp = 0;
            bool stepOver = false;     // the user's step over is made again after it
            bool ownsInternal = false; // holds an internal trap ref to survive user disable/delete
        };
        std::optional<SilentStepOff> takeSilentStepOff(pid_t tid, uint64_t address, uint64_t rsp);
        // A single-stepped pushf pushes EFLAGS with TF set; clear it from the pushed word.
        void maskPushedTrapFlag(const Thread* thread);
        void dispatchBreakpoint(uint64_t address);
        void beginPause();
        void createProcessEvent(pid_t pid, Arch arch);
        void exitProcessEvent(pid_t pid, int exitCode);
        void createThreadEvent(pid_t tid, pid_t tgid, bool fromClone);
        void registerClone(pid_t parent);
        void exitThreadEvent(pid_t tid);
        void releaseForeignClone(pid_t tid, pid_t tgid, bool running);
        WaitResult restopForDetach(pid_t tid, bool sendInterrupt, std::vector<OwedSignal> & signals,
                                   std::vector<pid_t> & clones);
        // Keeps the thread traced until it reaches a stop it can be detached from.
        void releaseRunningThread(pid_t tid, pid_t tgid, bool sendInterrupt, std::vector<OwedSignal> signals);
        void releaseThread(pid_t tid, pid_t tgid, const std::vector<OwedSignal> & signals);

        std::atomic<bool> mIsRunning{false};
        std::atomic<bool> mPaused{false};
        std::atomic<bool> mStepPending{false};
        std::atomic<bool> mStepOverPending{false};
        StepOverRequest mStepOver;
        StepResume mStepResume;
        std::vector<SilentStepOff> mSilentStepOffs;
        std::deque<RawStop> mPendingStops;
        pid_t mPendingPauseTid = 0;
        std::unordered_set<pid_t> mUnregisteredRunning;
        bool mAllStopped = false;
        bool mInStepWait = false;
        std::optional<uint64_t> mStepOffAddress;
        // Tids whose next PTRACE_INTERRUPT stop came from SetThreadSuspended. Guarded by mPauseMutex.
        std::unordered_set<pid_t> mPendingSuspend;
        // Tids waiting for the tracer thread to issue PTRACE_INTERRUPT. Guarded by mPauseMutex.
        std::unordered_set<pid_t> mPendingInterrupts;
        // Resume requests for a tid whose count reached zero while running. Guarded by mPauseMutex.
        std::unordered_set<pid_t> mPendingResume;
        int mCmdEventFd = -1;
        int mChildEventFd = -1;
        std::atomic<bool> mPauseRequested{false};
        std::atomic<bool> mStopRequested{false};
        std::atomic<bool> mDetachRequested{false};
        std::atomic<pid_t> mMainPid{0};
        pid_t mAttachPid = 0;
        ImageId mImageId;
        std::vector<pid_t> mDetachedChildren;
        // Lock order: mPauseMutex -> mProcessMutex -> mBreakpointMutex, and mPauseMutex -> mCommandMutex.
        std::mutex mPauseMutex;
        std::condition_variable mPauseCv;
        std::mutex mCommandMutex;
        std::condition_variable mCommandCv;
        std::deque<std::shared_ptr<TracerCommand>> mCommands;
        std::atomic<std::thread::id> mTracerThread{};
        SignalFilters mSignals;

        std::string mFilePath;
        std::vector<std::string> mArgv;
        std::string mCwd;
        bool mHasLaunchArgs = false;
    };
}
