#pragma once

#include <sys/types.h>
#include <sys/user.h>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace ElfBug
{
    enum class ParkedSignal
    {
        Unreported, // seen by the engine, the decision is still to be made
        Reported,   // the user was shown it; a step after it steps into its handler
        Filtered    // decided not to stop; its handler is hidden from a step
    };

    // A signal held back for a later resume. No signal means no state, no siginfo and no address.
    class OwedSignal
    {
    public:
        OwedSignal() = default;
        OwedSignal(const int signal, const ParkedSignal state, const siginfo_t* info, const uint64_t address = 0)
        {
            if(signal == 0)
                return;
            mSignal = signal;
            mState = state;
            if(info)
                mInfo = *info;
            mAddress = address;
        }

        [[nodiscard]] int Signal() const { return mSignal; }
        [[nodiscard]] ParkedSignal State() const { return mState; }
        [[nodiscard]] const siginfo_t* Info() const { return mInfo ? &*mInfo : nullptr; }
        [[nodiscard]] uint64_t Address() const { return mAddress; }
        [[nodiscard]] bool Undecided() const { return mSignal != 0 && mState == ParkedSignal::Unreported; }
        [[nodiscard]] bool Decided() const { return mSignal != 0 && mState != ParkedSignal::Unreported; }

    private:
        int mSignal = 0;
        ParkedSignal mState = ParkedSignal::Reported;
        std::optional<siginfo_t> mInfo;
        uint64_t mAddress = 0;
    };

    class Thread
    {
    public:
        pid_t tid;
        user_regs_struct regs = {};

        explicit Thread(pid_t threadId);

        bool ReadRegisters();
        bool WriteRegisters();
        bool StepInto(int signal = 0);

        [[nodiscard]] bool IsSingleStepping() const { return mIsSingleStepping; }
        void ClearSingleStep() { mIsSingleStepping = false; mStepsPushf = false; }

        // The stepped instruction pushes EFLAGS, so TF has to be scrubbed from the pushed word.
        void SetStepsPushf(const bool stepsPushf) { mStepsPushf = stepsPushf; }
        [[nodiscard]] bool StepsPushf() const { return mStepsPushf; }

        void SetRunning(const bool running)
        {
            mRunning = running;
            if(running)
            {
                mAtBreakpoint = false;
                std::lock_guard lock(mWaitReasonMutex);
                mWaitReason.clear();
            }
        }
        [[nodiscard]] bool IsRunning() const { return mRunning; }

        // Only a thread rewound onto its own hit is stepped off the byte on resume.
        void SetAtBreakpoint(const bool at) { mAtBreakpoint = at; }
        [[nodiscard]] bool AtBreakpoint() const { return mAtBreakpoint; }

        // Suspends nest. Written under mProcessMutex; atomic for unlocked pre-checks.
        void Suspend()
        {
            mSuspendCount.fetch_add(1, std::memory_order_relaxed);
        }
        void Resume()
        {
            const uint32_t count = mSuspendCount.load(std::memory_order_relaxed);
            if(count > 0)
                mSuspendCount.store(count - 1, std::memory_order_relaxed);
        }
        [[nodiscard]] bool IsSuspended() const { return mSuspendCount.load(std::memory_order_relaxed) > 0; }
        [[nodiscard]] uint32_t SuspendCount() const { return mSuspendCount.load(std::memory_order_relaxed); }

        // Kernel function it was blocked in. Written by caller and tracer, so its own lock.
        void SetWaitReason(std::string reason)
        {
            std::lock_guard lock(mWaitReasonMutex);
            mWaitReason = std::move(reason);
        }
        [[nodiscard]] std::string WaitReason() const
        {
            std::lock_guard lock(mWaitReasonMutex);
            return mWaitReason;
        }

        // Hit just before the sweep froze it; reported on the next resume.
        void SetPendingBreakpoint(const uint64_t address)
        {
            mHasPendingBreakpoint = true;
            mPendingBreakpoint = address;
        }
        void ClearPendingBreakpoint() { mHasPendingBreakpoint = false; mPendingBreakpoint = 0; }
        [[nodiscard]] bool HasPendingBreakpoint() const { return mHasPendingBreakpoint; }
        [[nodiscard]] uint64_t PendingBreakpoint() const { return mPendingBreakpoint; }

        // Software breakpoint byte lifted for this thread's step; re-armed at its next stop.
        void SetLiftedBreakpoint(const uint64_t address) { mLiftedBreakpoint = address; }
        void ClearLiftedBreakpoint() { mLiftedBreakpoint.reset(); }
        [[nodiscard]] std::optional<uint64_t> LiftedBreakpoint() const { return mLiftedBreakpoint; }
        [[nodiscard]] std::optional<uint64_t> TakeLiftedBreakpoint() { return std::exchange(mLiftedBreakpoint, std::nullopt); }

        // Signal held for this thread's next resume (from an exception stop, sweep, or filter).
        void SetPendingSignal(const OwedSignal & signal) { mPendingSignal = signal; }
        void ClearPendingSignal() { mPendingSignal = {}; }
        [[nodiscard]] OwedSignal TakePendingSignal() { return std::exchange(mPendingSignal, {}); }
        [[nodiscard]] OwedSignal TakeDecidedSignal()
        {
            return mPendingSignal.Decided() ? std::exchange(mPendingSignal, {}) : OwedSignal{};
        }
        [[nodiscard]] const OwedSignal & Owed() const { return mPendingSignal; }
        [[nodiscard]] int PendingSignal() const { return mPendingSignal.Signal(); }

    private:
        bool mIsSingleStepping = false;
        bool mStepsPushf = false;
        bool mRunning = false;
        bool mAtBreakpoint = false;
        std::atomic<uint32_t> mSuspendCount{0};
        mutable std::mutex mWaitReasonMutex;
        std::string mWaitReason;
        bool mHasPendingBreakpoint = false;
        uint64_t mPendingBreakpoint = 0;
        std::optional<uint64_t> mLiftedBreakpoint;
        OwedSignal mPendingSignal;
    };
}
