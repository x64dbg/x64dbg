#pragma once

#include <cstdint>

namespace ElfBug
{
    enum class Arch : uint32_t
    {
        Unknown = 0,
        X86_64 = 1,
        I386 = 2,
    };
}
