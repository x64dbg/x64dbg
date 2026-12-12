#pragma once

#include <ElfBug/types/Arch.h>
#include <ElfBug/types/ImageId.h>
#include <sys/types.h>

namespace ElfBug
{
    Arch DetectArchFromElfPath(const char* path);
    Arch DetectArchFromProcExe(pid_t pid);

    ImageId ReadImageIdFromProcExe(pid_t pid);
    bool AddressesRandomized(pid_t pid);
}
