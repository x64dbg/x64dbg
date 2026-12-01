#pragma once

#include <sys/types.h>
#include <sys/user.h>
#include <cstdint>

namespace ElfBug
{
    class Registers
    {
    public:
        Registers() = default;
        explicit Registers(pid_t tid);

        bool Read();
        bool Write();

        [[nodiscard]] uint64_t Rax() const { return mRegs.rax; }
        [[nodiscard]] uint64_t Rbx() const { return mRegs.rbx; }
        [[nodiscard]] uint64_t Rcx() const { return mRegs.rcx; }
        [[nodiscard]] uint64_t Rdx() const { return mRegs.rdx; }
        [[nodiscard]] uint64_t Rsi() const { return mRegs.rsi; }
        [[nodiscard]] uint64_t Rdi() const { return mRegs.rdi; }
        [[nodiscard]] uint64_t Rbp() const { return mRegs.rbp; }
        [[nodiscard]] uint64_t Rsp() const { return mRegs.rsp; }
        [[nodiscard]] uint64_t Rip() const { return mRegs.rip; }
        [[nodiscard]] uint64_t R8() const { return mRegs.r8; }
        [[nodiscard]] uint64_t R9() const { return mRegs.r9; }
        [[nodiscard]] uint64_t R10() const { return mRegs.r10; }
        [[nodiscard]] uint64_t R11() const { return mRegs.r11; }
        [[nodiscard]] uint64_t R12() const { return mRegs.r12; }
        [[nodiscard]] uint64_t R13() const { return mRegs.r13; }
        [[nodiscard]] uint64_t R14() const { return mRegs.r14; }
        [[nodiscard]] uint64_t R15() const { return mRegs.r15; }

        void SetRip(const uint64_t value) { mRegs.rip = value; }

        [[nodiscard]] const user_regs_struct & Native() const { return mRegs; }

    private:
        pid_t mTid = 0;
        user_regs_struct mRegs = {};
    };
}
