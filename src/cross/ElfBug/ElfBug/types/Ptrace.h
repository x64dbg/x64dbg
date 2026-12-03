#pragma once

#include <cerrno>
#include <cstdint>
#include <sys/wait.h>

namespace ElfBug
{
    constexpr int PtraceEvent(const int status)
    {
        return (status >> 16) & 0xffff;
    }

    inline void* PtraceData(const uintptr_t value)
    {
        return reinterpret_cast<void*>(value);
    }

    inline pid_t WaitPidNoIntr(const pid_t pid, int* status, const int options)
    {
        pid_t result = -1;
        do
        {
            result = waitpid(pid, status, options);
        }
        while(result == -1 && errno == EINTR);
        return result;
    }
}
