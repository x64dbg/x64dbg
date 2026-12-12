#include <ElfBug/thread/Registers.h>
#include <sys/ptrace.h>

namespace ElfBug
{
    Registers::Registers(const pid_t tid)
        : mTid(tid)
    {
    }

    bool Registers::Read()
    {
        return ptrace(PTRACE_GETREGS, mTid, nullptr, &mRegs) != -1;
    }

    bool Registers::Write()
    {
        return ptrace(PTRACE_SETREGS, mTid, nullptr, &mRegs) != -1;
    }
}
