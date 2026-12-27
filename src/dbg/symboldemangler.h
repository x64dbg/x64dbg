#pragma once

#include <malloc.h>
#include <string.h>
#include <windows.h>
#include <string>

#include "LLVMDemangle/LLVMDemangle.h"

// LLVMDemangle is recursive, very long names overflow the stack
constexpr size_t MAX_DEMANGLE_LENGTH = 4096;

inline char* demangleNameUnsafe(const char* decoratedName)
{
#ifdef __GNUC__
    return LLVMDemangle(decoratedName);
#else
    __try
    {
        return LLVMDemangle(decoratedName);
    }
    __except(GetExceptionCode() == EXCEPTION_STACK_OVERFLOW ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
    {
        // restore the guard page
        _resetstkoflw();
        return nullptr;
    }
#endif // __GNUC__
}

inline bool demangleName(const std::string & decoratedName, std::string & undecoratedName)
{
    if(decoratedName.empty() || decoratedName.length() > MAX_DEMANGLE_LENGTH)
        return false;

    auto demangled = demangleNameUnsafe(decoratedName.c_str());
    if(demangled == nullptr)
        return false;

    const auto changed = decoratedName != demangled;
    if(changed)
        undecoratedName = demangled;
    LLVMDemangleFree(demangled);
    return changed;
}
