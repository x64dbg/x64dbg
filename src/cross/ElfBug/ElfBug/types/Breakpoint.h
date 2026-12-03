#pragma once

#include <cstdint>
#include <functional>
#include <map>

namespace ElfBug
{
    constexpr uint8_t kInt3 = 0xCC;

    struct BreakpointInfo
    {
        uint64_t address = 0;
        bool singleshot = false;
        // False while the patch byte is temporarily lifted.
        bool armed = false;
        // The tracee's own byte under the int3.
        uint8_t savedByte = 0;
    };

    using BreakpointCallback = std::function<void(const BreakpointInfo &)>;

    struct SoftwareBreakpoint
    {
        BreakpointInfo info;
        BreakpointCallback callback;
        // True for temporary engine breakpoints (step-over, step-resume) hidden from user queries.
        bool internal = false;
    };

    // Ordered so a memory access can visit only the breakpoints inside its range.
    using SoftwareBreakpointMap = std::map<uint64_t, SoftwareBreakpoint>;
}
