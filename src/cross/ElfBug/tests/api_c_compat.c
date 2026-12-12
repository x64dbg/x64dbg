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
    bool (*pBaseFromName)(const ElfBugDebugger*, const char*, uint64_t*) = ElfBugModBaseFromName;
    bool (*pPartyFromAddr)(const ElfBugDebugger*, uint64_t, ElfBugParty*) = ElfBugModPartyFromAddr;
    bool (*pHasPending)(const ElfBugDebugger*, bool) = ElfBugHasPendingImages;
    bool (*pResolveImages)(const ElfBugDebugger*, bool) = ElfBugResolveImages;
    bool (*pResolveAddr)(const ElfBugDebugger*, uint64_t, bool, bool, ElfBugSymbolInfo*) = ElfBugResolveAddress;
    bool (*pResolveSym)(const ElfBugDebugger*, const char*, uint64_t*) = ElfBugResolveSymbol;
    uint32_t (*pModList)(const ElfBugDebugger*, ElfBugModuleInfo*, uint32_t) = ElfBugGetModuleList;
    uint32_t (*pModSyms)(const ElfBugDebugger*, uint64_t, bool, ElfBugModuleSymbol*, uint32_t) = ElfBugGetModuleSymbols;
    const int fns = (pBaseFromName != 0) + (pPartyFromAddr != 0) + (pHasPending != 0) +
                    (pResolveImages != 0) + (pResolveAddr != 0) + (pResolveSym != 0) +
                    (pModList != 0) + (pModSyms != 0);
    return (int)sizeof(info) + (int)sizeof(callbacks) + (int)sizeof(page) + (int)sizeof(bp) +
           (int)sizeof(filter) + (int)sizeof(sym) + (int)sizeof(mod) + (int)sizeof(modSym) +
           (int)bp.type + (int)sym.kind + fns;
}
