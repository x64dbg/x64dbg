#pragma once

#include <ElfBug/core/StepOver.h>
#include <ElfBug/process/TraceeMemory.h>
#include <ElfBug/thread/Thread.h>
#include <ElfBug/types/Arch.h>
#include <ElfBug/types/Breakpoint.h>
#include <sys/types.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace ElfBug
{
    class Process
    {
    public:
        pid_t pid = 0;
        Arch arch = Arch::Unknown;
        std::unordered_map<pid_t, std::unique_ptr<Thread>> threads;

        explicit Process(pid_t processPid);
        ~Process();

        Process(const Process &) = delete;
        Process & operator=(const Process &) = delete;
        Process(Process &&) = delete;
        Process & operator=(Process &&) = delete;

        [[nodiscard]] Thread* FindThread(pid_t tid) const;

        [[nodiscard]] bool MemRead(uint64_t address, void* buffer, size_t size, size_t* bytesRead = nullptr) const;
        [[nodiscard]] bool MemReadRaw(uint64_t address, void* buffer, size_t size, size_t* bytesRead = nullptr) const;
        bool MemWrite(uint64_t address, const void* buffer, size_t size, size_t* bytesWritten = nullptr);
        bool MemWriteRaw(uint64_t address, const void* buffer, size_t size, size_t* bytesWritten = nullptr);
        [[nodiscard]] bool MemIsValidPtr(uint64_t address) const;

        bool SetBreakpoint(uint64_t address, bool singleshot = false, bool armNow = true);
        bool SetBreakpoint(uint64_t address, const BreakpointCallback & cbBreakpoint, bool singleshot = false, bool armNow = true);
        bool SetInternalBreakpoint(uint64_t address, bool armNow = true);
        bool ReleaseInternalBreakpoint(uint64_t address);
        bool ForgetInternalBreakpoint(uint64_t address);
        bool SetBreakpointEnabled(uint64_t address, bool enabled, bool armNow = true);
        bool ResetBreakpointHitCount(uint64_t address);
        bool DeleteBreakpoint(uint64_t address);

        bool DisarmBreakpointByte(uint64_t address);
        bool RearmBreakpointByte(uint64_t address);
        // Unpatches every armed software breakpoint. Teardown only: the records stay.
        bool DisarmAllBreakpointBytes();
        // Drops the record without touching tracee memory (post-exec cleanup).
        bool ForgetBreakpoint(uint64_t address);
        // Re-reads and re-arms each enabled breakpoint at addresses the new image still maps.
        void ReseatBreakpointsAfterExec();
        void ForgetBreakpointsAfterExec();

        // True when an active trap (enabled user or internal) exists at address.
        [[nodiscard]] bool HasBreakpoint(uint64_t address) const;
        // True when any user breakpoint record exists at address (enabled or disabled).
        [[nodiscard]] bool HasUserBreakpoint(uint64_t address) const;
        [[nodiscard]] bool IsUserBreakpointEnabled(uint64_t address) const;
        // True when disabling or deleting the user breakpoint at address will unpatch an armed byte.
        [[nodiscard]] bool WillDisarmOnUserDisable(uint64_t address) const;
        [[nodiscard]] bool HasBreakpointCallback(uint64_t address) const;
        [[nodiscard]] size_t UserBreakpointCount() const;
        [[nodiscard]] std::vector<BreakpointInfo> UserBreakpoints() const;
        // Increments hitCount and copies out what a hit needs so the callback runs without holding the lock.
        [[nodiscard]] bool TakeBreakpointDispatch(uint64_t address, BreakpointInfo & info, BreakpointCallback & callback);
        [[nodiscard]] StepOverKind ClassifyStepOverAt(uint64_t rip, uint64_t & nextAddr) const;

        // Drops the /proc/pid/mem descriptor; it is reopened lazily. Needed after execve.
        void ResetMemFd() const;

    private:
        // Guards mBreakpoints; accessed from both the tracer and caller threads.
        mutable std::shared_mutex mBreakpointMutex;
        SoftwareBreakpointMap mBreakpoints;
        SoftwareBreakpoint* setBreakpointLocked(uint64_t address, bool singleshot, bool internal, bool armNow);
        bool pokeByte(uint64_t address, uint8_t byte);
        BreakpointInfo* findSoftwareBreakpoint(uint64_t address);
        void unpatchBreakpointBytesLocked(uint64_t address, void* buffer, size_t size) const;

        int memFdLocked() const;
        ssize_t memPread(void* buffer, size_t size, off_t offset) const;
        ssize_t memPwrite(const void* buffer, size_t size, off_t offset) const;
        mutable std::mutex mMemFdMutex;
        mutable int mMemFd = -1;
    };
}
