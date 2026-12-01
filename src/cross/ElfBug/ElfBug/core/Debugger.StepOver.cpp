#include <ElfBug/core/Debugger.h>
#include <ElfBug/process/StepOver.h>
#include <algorithm>
#include <cinttypes>
#include <cstring>

namespace ElfBug
{
    void Debugger::maskPushedTrapFlag(const Thread* thread)
    {
        if(!thread || !mProcess)
            return;

        // TF is bit 8 of EFLAGS: bit 0 of the second pushed byte for pushf and pushfq alike.
        const uint64_t flagsHigh = thread->registers.Rsp() + 1;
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

    void Debugger::cancelStepOver(const pid_t tid)
    {
        restoreSourceByte(tid);

        if(!mStepOver.active)
            return;
        if(mStepOver.planted && mProcess)
        {
            if(mStepResume.active && mStepResume.address == mStepOver.target)
                mStepResume.planted = true;
            else
                deleteBreakpoint(mStepOver.target);
        }
        mStepOver = {};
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

        const uint64_t rip = mThread->registers.Rip();

        uint64_t target = 0;
        const StepOverKind kind = mProcess->ClassifyStepOverAt(rip, target);
        if(kind == StepOverKind::None || kind == StepOverKind::Pushf)
        {
            liftBreakpointForStep(mThread, rip);
            return StepOverArm::SingleStep;
        }

        bool planted = false;
        if(!mProcess->HasBreakpoint(target))
        {
            if(!mProcess->SetInternalBreakpoint(target))
            {
                char message[64];
                std::snprintf(message, sizeof(message), "step-over: failed to set breakpoint at 0x%" PRIx64, target);
                cbInternalError(message);
                liftBreakpointForStep(mThread, rip);
                return StepOverArm::SingleStep;
            }
            planted = true;
        }

        mStepOver.active = true;
        mStepOver.target = target;
        mStepOver.tid = tid;
        mStepOver.rspFloor = mThread->registers.Rsp();
        mStepOver.planted = planted;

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
                        mSilentStepOffs.back().stepOver = true;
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
        if(mStepResume.planted && mProcess)
        {
            if(mStepOver.active && mStepOver.target == mStepResume.address)
                mStepOver.planted = true;
            else
                deleteBreakpoint(mStepResume.address);
        }
        mStepResume = {};
        mStepPending.store(false, std::memory_order_release);
    }

    bool Debugger::armStepResume(const pid_t tid, const OwedSignal & owed)
    {
        cancelStepResume();

        if(!mThread || !mProcess || !readRegisters(mThread))
            return false;

        const uint64_t rip = mThread->registers.Rip();
        const bool planted = !mProcess->HasBreakpoint(rip);
        if(planted && !mProcess->SetInternalBreakpoint(rip))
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
            if(planted)
                deleteBreakpoint(rip);
            return false;
        }

        takeSilentStepOff(tid, rip, mThread->registers.Rsp());
        mStepResume.active = true;
        mStepResume.tid = tid;
        mStepResume.address = rip;
        mStepResume.rsp = mThread->registers.Rsp();
        mStepResume.planted = planted;
        return true;
    }

    bool Debugger::takeStepResumeTrap(const pid_t tid, const uint64_t address)
    {
        if(!mStepResume.active || address != mStepResume.address || !mThread || !mProcess)
            return false;

        const bool arrived = tid == mStepResume.tid && mThread->registers.Rsp() == mStepResume.rsp;
        if(!arrived && !mStepResume.planted)
            return false;

        setRip(mThread, address);

        if(!arrived)
        {
            if(!stepOffAndRun(mThread, address))
                abandonAllStop(tid);
            return true;
        }

        const bool planted = mStepResume.planted;
        cancelStepResume();
        mThread->SetAtBreakpoint(!planted);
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
