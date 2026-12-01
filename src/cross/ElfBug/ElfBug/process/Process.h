#pragma once

#include <sys/types.h>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>
#include <ElfBug/types/ElfBug.h>
#include <ElfBug/types/Global.h>
#include <ElfBug/thread/Thread.h>
#include <ElfBug/process/TraceeMemory.h>

namespace ElfBug
{
    class Process
    {
    public:
        pid_t pid = 0;
        Arch arch = Arch::Unknown;
        std::unordered_map<pid_t, std::unique_ptr<Thread>> threads;

        explicit Process(pid_t pid);
        ~Process();

        Process(const Process &) = delete;
        Process & operator=(const Process &) = delete;
        Process(Process &&) = delete;
        Process & operator=(Process &&) = delete;

        [[nodiscard]] Thread* FindThread(pid_t tid) const;

        [[nodiscard]] bool MemRead(ptr address, void* buffer, ptr size, ptr* bytesRead = nullptr) const;
        [[nodiscard]] bool MemReadRaw(ptr address, void* buffer, ptr size, ptr* bytesRead = nullptr) const;
        bool MemWrite(ptr address, const void* buffer, ptr size, ptr* bytesWritten = nullptr);
        bool MemWriteRaw(ptr address, const void* buffer, ptr size, ptr* bytesWritten = nullptr);
        [[nodiscard]] bool MemIsValidPtr(ptr address) const;
        bool MemProtect(ptr address, ptr size, uint32 newProtect, const uint32* oldProtect = nullptr);

        // Only ShortInt3 is implemented so far (eventually will be parity with Windows)
        bool SetBreakpoint(ptr address, bool singleshot = false, SoftwareType type = SoftwareType::ShortInt3);
        bool SetBreakpoint(ptr address, const BreakpointCallback & cbBreakpoint, bool singleshot = false, SoftwareType type = SoftwareType::ShortInt3);
        bool SetInternalBreakpoint(ptr address);
        bool MarkBreakpointInternal(ptr address);
        bool DeleteBreakpoint(ptr address);

        bool DisarmBreakpointByte(ptr address);
        bool RearmBreakpointByte(ptr address);
        // Unpatches every armed software breakpoint. Teardown only: the records stay.
        bool DisarmAllBreakpointBytes();
        // Drops the record without touching tracee memory (post-exec cleanup).
        bool ForgetBreakpoint(ptr address);
        // Re-reads and re-arms at each address the new image still maps.
        void ReseatBreakpointsAfterExec();
        void ForgetBreakpointsAfterExec();

        // TODO: implement via mprotect + SIGSEGV handling
        bool SetMemoryBreakpoint(ptr address, ptr size, MemoryType type = MemoryType::Access, bool singleshot = true);
        bool SetMemoryBreakpoint(ptr address, ptr size, const BreakpointCallback & cbBreakpoint, MemoryType type = MemoryType::Access, bool singleshot = true);
        bool DeleteMemoryBreakpoint(ptr address);

        [[nodiscard]] bool HasBreakpoint(ptr address) const;
        [[nodiscard]] bool HasUserBreakpoint(ptr address) const;
        [[nodiscard]] bool HasBreakpointCallback(ptr address) const;
        // Copies out what a hit needs so the callback runs without holding the lock.
        [[nodiscard]] bool TakeBreakpointDispatch(ptr address, BreakpointInfo & info, BreakpointCallback & callback) const;
        [[nodiscard]] StepOverKind ClassifyStepOverAt(ptr rip, ptr & nextAddr) const;

        // Drops the /proc/pid/mem descriptor; it is reopened lazily. Needed after execve.
        void ResetMemFd() const;

    private:
        // Guards the breakpoint maps, which any thread touches while the tracee is paused.
        mutable std::shared_mutex mBreakpointMutex;
        SoftwareBreakpointMap mBreakpoints;
        SoftwareBreakpoint* setBreakpointLocked(ptr address, bool singleshot, bool internal);
        bool pokeByte(ptr address, uint8 byte);
        BreakpointInfo* findSoftwareBreakpoint(ptr address);
        void unpatchBreakpointBytesLocked(ptr address, void* buffer, ptr size) const;

        int memFdLocked() const;
        ssize_t memPread(void* buffer, size_t size, off_t offset) const;
        ssize_t memPwrite(const void* buffer, size_t size, off_t offset) const;
        mutable std::mutex mMemFdMutex;
        mutable int mMemFd = -1;
    };
}
