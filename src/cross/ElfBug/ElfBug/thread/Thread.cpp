#include <ElfBug/thread/Thread.h>
#include <ElfBug/types/Ptrace.h>
#include <sys/ptrace.h>

namespace ElfBug
{
    Thread::Thread(const pid_t threadId)
        : tid(threadId)
    {
    }

    bool Thread::ReadRegisters()
    {
        return ptrace(PTRACE_GETREGS, tid, nullptr, &regs) != -1;
    }

    bool Thread::WriteRegisters()
    {
        return ptrace(PTRACE_SETREGS, tid, nullptr, &regs) != -1;
    }

    bool Thread::StepInto(const int signal)
    {
        if(ptrace(PTRACE_SINGLESTEP, tid, nullptr, PtraceData(signal)) == -1)
            return false;
        mIsSingleStepping = true;
        mAtBreakpoint = false;
        return true;
    }
}
