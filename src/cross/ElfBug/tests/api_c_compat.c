// Keeps the public header valid C.
#include <ElfBug/api/elfbug_api.h>

int elfbug_api_compiles_as_c(void)
{
    ElfBugThreadInfo info = {0};
    ElfBugCallbacks callbacks = {0};
    ElfBugMemoryPage page = {0};
    ElfBugBreakpointType bpType = ElfBugBreakpoint_Software;
    ElfBugBreakpointInfo bp = {0};
    bp.type = bpType;
    ElfBugSignalFilter filter = {0};
    ElfBugSymbolKind symKind = ElfBugSymbol_PltStub;
    ElfBugSymbolInfo sym = {0};
    sym.kind = symKind;
    ElfBugModuleInfo mod = {0};
    ElfBugModuleSymbol modSym = {0};
    return (int)sizeof(info) + (int)sizeof(callbacks) + (int)sizeof(page) + (int)sizeof(bp) +
           (int)sizeof(filter) + (int)sizeof(sym) + (int)sizeof(mod) + (int)sizeof(modSym) +
           (int)bp.type + (int)sym.kind;
}
