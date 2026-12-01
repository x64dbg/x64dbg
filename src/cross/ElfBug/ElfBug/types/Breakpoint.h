#pragma once

namespace ElfBug
{
    enum class BreakpointType
    {
        Software
    };

    enum class SoftwareType
    {
        ShortInt3
    };

    enum class StepOverKind
    {
        None,
        Call,
        Rep,
        Pushf
    };
}
