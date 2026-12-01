#pragma once

#include <sys/types.h>
#include <cstddef>
#include <cstdint>

namespace ElfBug
{
    // Returns the bytes read, or -1.
    ssize_t ReadTraceeVm(pid_t pid, uint64_t address, void* buffer, size_t size);

    // Falls back to /proc/<pid>/mem when process_vm_readv can't read the first page, such as a PROT_NONE one.
    ssize_t ReadTraceeMemory(pid_t pid, uint64_t address, void* buffer, size_t size);
}
