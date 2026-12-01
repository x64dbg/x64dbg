#pragma once

#include <cstddef>
#include <cstdint>

namespace ElfBug
{
    enum class StepOverKind
    {
        None,
        Call,
        Rep,
        Pushf
    };

    // Sets nextAddr to rip + instructionLength on a non-None result, 0 otherwise.
    StepOverKind ClassifyStepOver(const uint8_t* bytes, size_t n, uint64_t rip, uint64_t & nextAddr);
}
