#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef ELFBUG_BUILDING
#define ELFBUG_EXPORT __attribute__((visibility("default")))
#else
#define ELFBUG_EXPORT
#endif

typedef struct ElfBugDebugger ElfBugDebugger;

typedef enum
{
    ElfBugArch_Unknown = 0,
    ElfBugArch_X86_64 = 1,
    ElfBugArch_I386 = 2,
} ElfBugArch;

typedef struct
{
    uint64_t rax, rbx, rcx, rdx;
    uint64_t rbp, rsp, rsi, rdi;
    uint64_t r8, r9, r10, r11;
    uint64_t r12, r13, r14, r15;
    uint64_t rip;
    uint64_t eflags;
    uint16_t cs, ds, es, fs, gs, ss;
    uint64_t fs_base, gs_base;
} ElfBugRegisters;

#define ELFBUG_THREAD_NAME_SIZE 16
#define ELFBUG_WAIT_REASON_SIZE 32
#define ELFBUG_PROC_NAME_SIZE 16
#define ELFBUG_PATH_SIZE 512
#define ELFBUG_CMDLINE_SIZE 512
#define ELFBUG_PERMS_SIZE 5
#define ELFBUG_SECTION_NAME_SIZE 64
#define ELFBUG_MEMORY_INFO_SIZE 256
#define ELFBUG_SYMBOL_NAME_SIZE 256
#define ELFBUG_MODULE_NAME_SIZE 256

typedef struct
{
    pid_t tid;
    uint32_t number; // 0 for the main thread, then creation order
    uint64_t rip;
    uint64_t fs_base; // thread pointer
    uint64_t user_time_ms;
    uint64_t kernel_time_ms;
    uint64_t start_time_ms; // unix epoch milliseconds, 0 if unknown
    int32_t nice;
    int32_t policy; // SCHED_* value, -1 if unknown
    int32_t rt_priority; // 1..99 for FIFO and RR, 0 otherwise
    uint32_t suspend_count; // nesting count; 0 means running
    char name[ELFBUG_THREAD_NAME_SIZE]; // /proc/<pid>/task/<tid>/comm, empty if unreadable
    char wait_reason[ELFBUG_WAIT_REASON_SIZE];
    // TODO: entry needs the start routine recorded at clone; last error needs errno
    // located through libc symbols. Both are Windows thread-list columns.
} ElfBugThreadInfo;

typedef struct
{
    pid_t pid;
    ElfBugArch arch;                        // lets a caller refuse i386 before attaching
    bool traced;                            // TracerPid != 0: already being debugged
    char name[ELFBUG_PROC_NAME_SIZE];       // /proc/<pid>/comm
    char path[ELFBUG_PATH_SIZE];            // readlink /proc/<pid>/exe
    char command_line[ELFBUG_CMDLINE_SIZE]; // /proc/<pid>/cmdline, NULs replaced by spaces
} ElfBugProcessInfo;

typedef enum
{
    ElfBugRegionType_Private = 0,
    ElfBugRegionType_Image = 1,
    ElfBugRegionType_Mapped = 2,
} ElfBugRegionType;

typedef enum
{
    ElfBugParty_User = 0,
    ElfBugParty_System = 1,
} ElfBugParty;

// One memory map row, in the Windows MEMPAGE shape.
typedef struct
{
    uint64_t base;
    uint64_t size;
    uint64_t module_base; // 0 outside modules
    ElfBugRegionType type;
    ElfBugParty party;
    char perms[ELFBUG_PERMS_SIZE]; // "r-xp"
    char section[ELFBUG_SECTION_NAME_SIZE]; // largest section in the row, empty outside module images
    char sections[ELFBUG_MEMORY_INFO_SIZE]; // quoted sections overlapping the row, empty if none
    char info[ELFBUG_MEMORY_INFO_SIZE];
} ElfBugMemoryPage;

typedef enum
{
    ElfBugSymbol_Other = 0,
    ElfBugSymbol_Function = 1,
    ElfBugSymbol_Object = 2,
    ElfBugSymbol_PltStub = 3,
    ElfBugSymbol_Import = 4,
} ElfBugSymbolKind;

typedef struct
{
    uint64_t address;
    uint64_t size;
    uint64_t offset;
    ElfBugSymbolKind kind;
    char name[ELFBUG_SYMBOL_NAME_SIZE];
    char decorated_name[ELFBUG_SYMBOL_NAME_SIZE];
    char module_name[ELFBUG_MODULE_NAME_SIZE];
} ElfBugSymbolInfo;

typedef struct
{
    uint64_t base;
    uint64_t size;
    uint64_t code_base;
    ElfBugParty party;
    uint32_t symbol_count;
    char name[ELFBUG_MODULE_NAME_SIZE];
    char path[ELFBUG_PATH_SIZE];
} ElfBugModuleInfo;

typedef struct
{
    uint64_t address;
    uint64_t size;
    ElfBugSymbolKind kind;
    char name[ELFBUG_SYMBOL_NAME_SIZE];
    char decorated_name[ELFBUG_SYMBOL_NAME_SIZE];
} ElfBugModuleSymbol;

typedef enum
{
    ElfBugBreakpoint_Software = 0,
} ElfBugBreakpointType;

typedef struct
{
    uint64_t address;
    ElfBugBreakpointType type;
    bool enabled;
    bool singleshot;
    uint32_t hit_count;
} ElfBugBreakpointInfo;

typedef struct
{
    bool stop;
    bool log;
    bool pass;
} ElfBugSignalFilter;

typedef void (*ElfBugCbCreateProcess)(pid_t pid, uint64_t entryPoint, void* userdata);
typedef void (*ElfBugCbExitProcess)(int exitCode, void* userdata);
typedef void (*ElfBugCbCreateThread)(pid_t tid, void* userdata);
typedef void (*ElfBugCbExitThread)(pid_t tid, void* userdata);
typedef void (*ElfBugCbSystemBreakpoint)(void* userdata);
typedef void (*ElfBugCbAttachBreakpoint)(void* userdata);
typedef void (*ElfBugCbBreakpoint)(uint64_t address, void* userdata);
typedef void (*ElfBugCbStep)(void* userdata);
typedef void (*ElfBugCbPaused)(void* userdata);
typedef void (*ElfBugCbException)(int signal, uint64_t address, void* userdata);
// A signal that did not stop and has log on.
typedef void (*ElfBugCbSignalFiltered)(int signal, pid_t tid, bool passed, void* userdata);
typedef void (*ElfBugCbError)(const char* error, void* userdata);
typedef void (*ElfBugCbDebugString)(const char* text, void* userdata);
typedef void (*ElfBugCbDetach)(void* userdata);
typedef void (*ElfBugCbExec)(void* userdata);

typedef struct
{
    ElfBugCbCreateProcess onCreateProcess;
    ElfBugCbExitProcess onExitProcess;
    ElfBugCbCreateThread onCreateThread;
    ElfBugCbExitThread onExitThread;
    ElfBugCbSystemBreakpoint onSystemBreakpoint;
    ElfBugCbAttachBreakpoint onAttachBreakpoint;
    ElfBugCbBreakpoint onBreakpoint;
    ElfBugCbStep onStep;
    ElfBugCbPaused onPaused;
    ElfBugCbException onException;
    ElfBugCbSignalFiltered onSignalFiltered;
    ElfBugCbDetach onDetach;
    ElfBugCbExec onExec;
    ElfBugCbError onError;
    ElfBugCbDebugString onDebugString;
    void* userdata;
} ElfBugCallbacks;

ELFBUG_EXPORT uint32_t ElfBugEnumProcesses(ElfBugProcessInfo* list, uint32_t capacity);

ELFBUG_EXPORT ElfBugDebugger* ElfBugCreate(const ElfBugCallbacks* callbacks);
ELFBUG_EXPORT void ElfBugDestroy(ElfBugDebugger* dbg);

// Init/Attach and Start must run on the same thread (ptrace tracer affinity); Start blocks until the session ends.
// Every other call on a live debugger is thread-safe.
ELFBUG_EXPORT bool ElfBugInit(ElfBugDebugger* dbg, const char* path);
ELFBUG_EXPORT bool ElfBugInitEx(ElfBugDebugger* dbg, const char* path,
                                const char* const* argv, const char* workingDirectory);
ELFBUG_EXPORT bool ElfBugAttach(ElfBugDebugger* dbg, pid_t pid);
ELFBUG_EXPORT void ElfBugStart(ElfBugDebugger* dbg);
ELFBUG_EXPORT bool ElfBugContinue(ElfBugDebugger* dbg);
ELFBUG_EXPORT bool ElfBugStepInto(ElfBugDebugger* dbg);
ELFBUG_EXPORT bool ElfBugStepOver(ElfBugDebugger* dbg);
ELFBUG_EXPORT void ElfBugPause(ElfBugDebugger* dbg);
ELFBUG_EXPORT bool ElfBugStop(ElfBugDebugger* dbg);

ELFBUG_EXPORT bool ElfBugDetach(ElfBugDebugger* dbg);

ELFBUG_EXPORT bool ElfBugIsPaused(const ElfBugDebugger* dbg);

ELFBUG_EXPORT bool ElfBugGetRegisters(const ElfBugDebugger* dbg, ElfBugRegisters* regs);
ELFBUG_EXPORT pid_t ElfBugGetPid(const ElfBugDebugger* dbg);
ELFBUG_EXPORT pid_t ElfBugGetCurrentTid(const ElfBugDebugger* dbg);

ELFBUG_EXPORT uint32_t ElfBugGetThreadList(const ElfBugDebugger* dbg, ElfBugThreadInfo* list, uint32_t capacity);
// Same order as ElfBugGetThreadList, without the /proc reads for names and times.
ELFBUG_EXPORT uint32_t ElfBugGetThreadIds(const ElfBugDebugger* dbg, pid_t* tids, uint32_t capacity);
ELFBUG_EXPORT bool ElfBugSwitchThread(ElfBugDebugger* dbg, pid_t tid);

ELFBUG_EXPORT bool ElfBugSetThreadSuspended(ElfBugDebugger* dbg, pid_t tid, bool suspended);

ELFBUG_EXPORT ElfBugArch ElfBugGetArch(const ElfBugDebugger* dbg);

ELFBUG_EXPORT bool ElfBugMemRead(const ElfBugDebugger* dbg, uint64_t addr, void* dest, uint64_t size);
ELFBUG_EXPORT bool ElfBugMemWrite(const ElfBugDebugger* dbg, uint64_t addr, const void* src, uint64_t size);
ELFBUG_EXPORT bool ElfBugMemFindBaseAddr(const ElfBugDebugger* dbg, uint64_t addr, uint64_t* base, uint64_t* size);
ELFBUG_EXPORT bool ElfBugMemIsCodePtr(const ElfBugDebugger* dbg, uint64_t addr);
ELFBUG_EXPORT bool ElfBugMemIsValidPtr(const ElfBugDebugger* dbg, uint64_t addr);
// Returns the total and fills up to capacity; sectionView splits module regions per section.
ELFBUG_EXPORT uint32_t ElfBugGetMemoryMap(const ElfBugDebugger* dbg, bool sectionView,
        ElfBugMemoryPage* pages, uint32_t capacity);

ELFBUG_EXPORT bool ElfBugModBaseFromAddr(const ElfBugDebugger* dbg, uint64_t addr, uint64_t* base);

ELFBUG_EXPORT bool ElfBugModNameFromAddr(const ElfBugDebugger* dbg, uint64_t addr,
        char* buf, uint64_t bufSize, bool extension);

ELFBUG_EXPORT bool ElfBugModBaseFromName(const ElfBugDebugger* dbg, const char* name, uint64_t* base);
ELFBUG_EXPORT bool ElfBugModPartyFromAddr(const ElfBugDebugger* dbg, uint64_t addr, ElfBugParty* party);

ELFBUG_EXPORT bool ElfBugHasPendingImages(const ElfBugDebugger* dbg, bool userOnly);
// Resolves pending ELF images (disk or tracee memory); returns true if any newly resolved image attached.
ELFBUG_EXPORT bool ElfBugResolveImages(const ElfBugDebugger* dbg, bool userOnly);

// Resolves an address to its canonical symbol (or enclosing symbol when exactOnly is false).
ELFBUG_EXPORT bool ElfBugResolveAddress(const ElfBugDebugger* dbg, uint64_t addr,
                                        bool exactOnly, bool undecorate, ElfBugSymbolInfo* out);
// Resolves "sym", "mod:sym", "mod.sym", "JMP.&sym", or "&sym" to a runtime address.
ELFBUG_EXPORT bool ElfBugResolveSymbol(const ElfBugDebugger* dbg, const char* expr, uint64_t* outAddr);

// Returns the total and fills up to capacity; list == NULL or capacity == 0 queries the count only.
ELFBUG_EXPORT uint32_t ElfBugGetModuleList(const ElfBugDebugger* dbg,
        ElfBugModuleInfo* list, uint32_t capacity);
ELFBUG_EXPORT uint32_t ElfBugGetModuleSymbols(const ElfBugDebugger* dbg, uint64_t modBase,
        bool undecorate, ElfBugModuleSymbol* list, uint32_t capacity);

ELFBUG_EXPORT bool ElfBugSetRegister(ElfBugDebugger* dbg, const char* name, uint64_t value);

ELFBUG_EXPORT bool ElfBugSetBreakpoint(ElfBugDebugger* dbg, uint64_t addr);
ELFBUG_EXPORT bool ElfBugDeleteBreakpoint(ElfBugDebugger* dbg, uint64_t addr);
ELFBUG_EXPORT bool ElfBugSetBreakpointEnabled(ElfBugDebugger* dbg, uint64_t addr, bool enabled);
ELFBUG_EXPORT bool ElfBugResetBreakpointHitCount(ElfBugDebugger* dbg, uint64_t addr);
// True when any user breakpoint exists at addr (enabled or disabled).
ELFBUG_EXPORT bool ElfBugHasBreakpoint(const ElfBugDebugger* dbg, uint64_t addr);
// True when an enabled user breakpoint exists at addr.
ELFBUG_EXPORT bool ElfBugIsBreakpointEffective(const ElfBugDebugger* dbg, uint64_t addr);
// Returns the total and fills up to capacity.
ELFBUG_EXPORT uint32_t ElfBugGetBreakpoints(const ElfBugDebugger* dbg,
        ElfBugBreakpointInfo* list, uint32_t capacity);

ELFBUG_EXPORT bool ElfBugIsSignalFilterable(int signal);
// False for a signal outside 1 to 64, or when filter is null.
ELFBUG_EXPORT bool ElfBugGetDefaultSignalFilter(int signal, ElfBugSignalFilter* filter);
ELFBUG_EXPORT void ElfBugResetSignalFilters(ElfBugDebugger* dbg);
// False if dbg or filter is null, or the signal is not filterable.
ELFBUG_EXPORT bool ElfBugSetSignalFilter(ElfBugDebugger* dbg, int signal, const ElfBugSignalFilter* filter);
// False for a signal outside 1 to 64, or when dbg or filter is null.
ELFBUG_EXPORT bool ElfBugGetSignalFilter(const ElfBugDebugger* dbg, int signal, ElfBugSignalFilter* filter);

#ifdef __cplusplus
}

#include <vector>

inline std::vector<ElfBugProcessInfo> ElfBugProcessList()
{
    std::vector<ElfBugProcessInfo> list;
    for(uint32_t capacity = 512; capacity <= (1u << 20); capacity *= 2)
    {
        list.resize(capacity);
        const uint32_t total = ElfBugEnumProcesses(list.data(), capacity);
        if(total <= capacity)
        {
            list.resize(total);
            break;
        }
    }
    return list;
}

// Calls fill(items, capacity), which returns the total, with a bigger buffer until everything fits.
template<typename T, typename Fill>
std::vector<T> ElfBugCollect(uint32_t capacity, Fill fill)
{
    std::vector<T> items;
    while(capacity != 0)
    {
        items.resize(capacity);
        const uint32_t total = fill(items.data(), capacity);
        if(total <= capacity)
        {
            items.resize(total);
            break;
        }
        capacity = total;
    }
    return items;
}

inline std::vector<ElfBugThreadInfo> ElfBugThreadList(const ElfBugDebugger* dbg)
{
    return ElfBugCollect<ElfBugThreadInfo>(ElfBugGetThreadList(dbg, nullptr, 0), [dbg](ElfBugThreadInfo* list, const uint32_t capacity)
    {
        return ElfBugGetThreadList(dbg, list, capacity);
    });
}

inline std::vector<pid_t> ElfBugThreadIds(const ElfBugDebugger* dbg)
{
    return ElfBugCollect<pid_t>(ElfBugGetThreadIds(dbg, nullptr, 0), [dbg](pid_t* tids, const uint32_t capacity)
    {
        return ElfBugGetThreadIds(dbg, tids, capacity);
    });
}

inline std::vector<ElfBugMemoryPage> ElfBugMemoryMap(const ElfBugDebugger* dbg, const bool sectionView)
{
    // Counting builds every row anyway, so start from a guess instead of asking for the count first.
    constexpr uint32_t kFirstGuess = 1024;
    return ElfBugCollect<ElfBugMemoryPage>(kFirstGuess, [dbg, sectionView](ElfBugMemoryPage* pages, const uint32_t capacity)
    {
        return ElfBugGetMemoryMap(dbg, sectionView, pages, capacity);
    });
}

inline std::vector<ElfBugBreakpointInfo> ElfBugBreakpointList(const ElfBugDebugger* dbg)
{
    return ElfBugCollect<ElfBugBreakpointInfo>(ElfBugGetBreakpoints(dbg, nullptr, 0), [dbg](ElfBugBreakpointInfo* list, const uint32_t capacity)
    {
        return ElfBugGetBreakpoints(dbg, list, capacity);
    });
}

inline std::vector<ElfBugModuleInfo> ElfBugModuleList(const ElfBugDebugger* dbg)
{
    return ElfBugCollect<ElfBugModuleInfo>(ElfBugGetModuleList(dbg, nullptr, 0), [dbg](ElfBugModuleInfo* list, const uint32_t capacity)
    {
        return ElfBugGetModuleList(dbg, list, capacity);
    });
}

inline std::vector<ElfBugModuleSymbol> ElfBugModuleSymbolList(const ElfBugDebugger* dbg, const uint64_t modBase, const bool undecorate)
{
    return ElfBugCollect<ElfBugModuleSymbol>(ElfBugGetModuleSymbols(dbg, modBase, undecorate, nullptr, 0),
            [dbg, modBase, undecorate](ElfBugModuleSymbol* list, const uint32_t capacity)
    {
        return ElfBugGetModuleSymbols(dbg, modBase, undecorate, list, capacity);
    });
}
#endif
