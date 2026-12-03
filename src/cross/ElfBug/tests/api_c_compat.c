// Keeps the public header valid C.
#include <ElfBug/api/elfbug_api.h>

int elfbug_api_compiles_as_c(void)
{
    ElfBugThreadInfo info = {0};
    ElfBugCallbacks callbacks = {0};
    ElfBugMemoryPage page = {0};
    ElfBugBreakpointInfo bp = {0};
    ElfBugSignalFilter filter = {0};
    return (int)sizeof(info) + (int)sizeof(callbacks) + (int)sizeof(page) + (int)sizeof(bp) + (int)sizeof(filter);
}
