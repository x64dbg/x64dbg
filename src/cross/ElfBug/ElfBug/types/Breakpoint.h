#pragma once

#include <cstdint>
#include <functional>
#include <map>

namespace ElfBug
{
    constexpr uint8_t kInt3 = 0xCC;

    enum class BreakpointType
    {
        Software = 0,
    };

    struct BreakpointInfo
    {
        uint64_t address = 0;
        BreakpointType type = BreakpointType::Software;
        bool singleshot = false;
        bool enabled = true;
        // False while disabled or while the patch byte is temporarily lifted.
        bool armed = false;
        uint32_t hitCount = 0;
        // The tracee's own byte under the int3.
        uint8_t savedByte = 0;
    };

    using BreakpointCallback = std::function<void(const BreakpointInfo &)>;

    struct SoftwareBreakpoint
    {
        BreakpointInfo info;
        BreakpointCallback callback;
        // True when a user-visible breakpoint record exists at this address.
        bool user = false;
        // Number of active engine operations (step-over, step-resume, deferred step-over) holding a trap here.
        uint32_t internalRefs = 0;

        [[nodiscard]] bool Active() const { return (user && info.enabled) || internalRefs > 0; }
    };

    // Ordered so a memory access can visit only the breakpoints inside its range.
    using SoftwareBreakpointMap = std::map<uint64_t, SoftwareBreakpoint>;
}
