#include "core/DbgAdapter.h"

#include "core/SignalInfo.h"
#include <Configuration.h>
#include <QFile>
#include <QTimer>
#include <StringUtil.h>
#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstring>
#include <vector>

namespace
{
    constexpr duint kMemoryDumpChunkSize = 1024 * 1024;
    constexpr duint kPageSize = 0x1000;
    // How often a visible memory map is re-read while the target runs, as Windows does.
    constexpr int kRunningMemoryMapIntervalMs = 2000;

    QString dumpWriteError(const QFile & file)
    {
        return DbgAdapter::tr("Failed to write file \"%1\": %2").arg(file.fileName(), file.errorString());
    }

    REGDUMP toRegDump(const ElfBugRegisters & regs)
    {
        REGDUMP dump{};
        dump.regcontext.cax = regs.rax;
        dump.regcontext.cbx = regs.rbx;
        dump.regcontext.ccx = regs.rcx;
        dump.regcontext.cdx = regs.rdx;
        dump.regcontext.cbp = regs.rbp;
        dump.regcontext.csp = regs.rsp;
        dump.regcontext.csi = regs.rsi;
        dump.regcontext.cdi = regs.rdi;
        dump.regcontext.r8  = regs.r8;
        dump.regcontext.r9  = regs.r9;
        dump.regcontext.r10 = regs.r10;
        dump.regcontext.r11 = regs.r11;
        dump.regcontext.r12 = regs.r12;
        dump.regcontext.r13 = regs.r13;
        dump.regcontext.r14 = regs.r14;
        dump.regcontext.r15 = regs.r15;
        dump.regcontext.cip = regs.rip;
        dump.regcontext.eflags = regs.eflags;
        dump.regcontext.cs = regs.cs;
        dump.regcontext.ds = regs.ds;
        dump.regcontext.es = regs.es;
        dump.regcontext.fs = regs.fs;
        dump.regcontext.gs = regs.gs;
        dump.regcontext.ss = regs.ss;
        dump.flags.c = (regs.eflags & 1) != 0;
        dump.flags.p = (regs.eflags & (1 << 2)) != 0;
        dump.flags.a = (regs.eflags & (1 << 4)) != 0;
        dump.flags.z = (regs.eflags & (1 << 6)) != 0;
        dump.flags.s = (regs.eflags & (1 << 7)) != 0;
        dump.flags.t = (regs.eflags & (1 << 8)) != 0;
        dump.flags.i = (regs.eflags & (1 << 9)) != 0;
        dump.flags.d = (regs.eflags & (1 << 10)) != 0;
        dump.flags.o = (regs.eflags & (1 << 11)) != 0;
        return dump;
    }
}

std::atomic<DbgAdapter*> DbgAdapter::sInstance{nullptr};

DbgAdapter::DbgAdapter(QObject* parent)
    : QObject(parent)
{
    assert(!sInstance.load() && "Only one DbgAdapter instance is allowed");
    sInstance.store(this);
    DbgSetBreakpointQuery(&DbgAdapter::queryBreakpoint);
    mUndecorateSymbols.store(ConfigBool("Engine", "UndecorateSymbolNames"), std::memory_order_relaxed);
    connect(Config(), &Configuration::guiOptionsUpdated, this, [this]
    {
        const bool undecorate = ConfigBool("Engine", "UndecorateSymbolNames");
        if(mUndecorateSymbols.exchange(undecorate, std::memory_order_relaxed) != undecorate)
            emit symbolsUpdated();
    });
    mWorker.moveToThread(&mWorkerThread);
    mWorkerThread.start();

    mRunningMemoryMapTimer = new QTimer(this);
    mRunningMemoryMapTimer->setInterval(kRunningMemoryMapIntervalMs);
    connect(mRunningMemoryMapTimer, &QTimer::timeout, this, [this]
    {
        if(isActive() && !isPaused())
            scheduleMemoryMapRefresh();
    });
}

DbgAdapter::~DbgAdapter()
{
    mDumpCancelled = true;
    mWorkerThread.quit();
    mWorkerThread.wait();
    DbgSetBreakpointQuery(nullptr);
    sInstance.store(nullptr);
    if(mDebugger)
        ElfBugDestroy(mDebugger);
}

bool DbgAdapter::loadEngine()
{
    if(mDebugger)
        return true;

    ElfBugCallbacks cb = {};
    cb.onCreateProcess = &DbgAdapter::onCreateProcess;
    cb.onExitProcess = &DbgAdapter::onExitProcess;
    cb.onCreateThread = &DbgAdapter::onCreateThread;
    cb.onExitThread = &DbgAdapter::onExitThread;
    cb.onSystemBreakpoint = &DbgAdapter::onSystemBreakpoint;
    cb.onAttachBreakpoint = &DbgAdapter::onAttachBreakpoint;
    cb.onDetach = &DbgAdapter::onDetach;
    cb.onExec = &DbgAdapter::onExec;
    cb.onBreakpoint = &DbgAdapter::onBreakpoint;
    cb.onStep = &DbgAdapter::onStep;
    cb.onPaused = &DbgAdapter::onPaused;
    cb.onException = &DbgAdapter::onException;
    cb.onSignalFiltered = &DbgAdapter::onSignalFiltered;
    cb.onError = &DbgAdapter::onError;
    cb.onDebugString = &DbgAdapter::onDebugString;
    cb.userdata = this;

    mDebugger = ElfBugCreate(&cb);
    if(!mDebugger)
    {
        emit logMessage("[x64dbg] ElfBugCreate failed");
        return false;
    }
    reloadSignalFilters();

    emit logMessage("[x64dbg] Engine loaded");
    return true;
}

void DbgAdapter::reloadSignalFilters()
{
    if(!mDebugger)
        return;
    char setting[MAX_SETTING_SIZE] = "";
    BridgeSettingGet("Signals", "Filters", setting);
    const SignalFilterTable filters = parseSignalFilterSetting(setting);
    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
    {
        if(ElfBugIsSignalFilterable(sig))
            ElfBugSetSignalFilter(mDebugger, sig, &filters[sig]);
    }
}

bool DbgAdapter::read(const duint addr, void* dest, const duint size)
{
    return ElfBugMemRead(mDebugger, addr, dest, size);
}

bool DbgAdapter::write(const duint addr, const void* src, const duint size)
{
    return ElfBugMemWrite(mDebugger, addr, src, size);
}

bool DbgAdapter::getRange(const duint addr, duint & base, duint & size)
{
    uint64_t b, s;
    if(!ElfBugMemFindBaseAddr(mDebugger, addr, &b, &s))
        return false;
    base = b;
    size = s;
    return true;
}

bool DbgAdapter::isCodePtr(const duint addr)
{
    return ElfBugMemIsCodePtr(mDebugger, addr);
}

bool DbgAdapter::isValidPtr(const duint addr)
{
    return ElfBugMemIsValidPtr(mDebugger, addr);
}

bool DbgAdapter::readRegister(const char* name, duint & value)
{
    if(!mDebugger || !name || name[0] == '\0')
        return false;

    char lower[16];
    size_t len = 0;
    while(name[len] != '\0')
    {
        if(len + 1 >= sizeof(lower))
            return false;
        lower[len] = static_cast<char>(std::tolower(static_cast<unsigned char>(name[len])));
        ++len;
    }
    lower[len] = '\0';

    struct RegDesc
    {
        const char* name;
        uint64_t (*extract)(const ElfBugRegisters &);
    };
    static constexpr RegDesc kRegs[] =
    {
        {"rip", [](const ElfBugRegisters & r) -> uint64_t { return r.rip; }},
        {"cip", [](const ElfBugRegisters & r) -> uint64_t { return r.rip; }},
        {"eip", [](const ElfBugRegisters & r) -> uint64_t { return r.rip & 0xffffffffu; }},
        {"rsp", [](const ElfBugRegisters & r) -> uint64_t { return r.rsp; }},
        {"csp", [](const ElfBugRegisters & r) -> uint64_t { return r.rsp; }},
        {"esp", [](const ElfBugRegisters & r) -> uint64_t { return r.rsp & 0xffffffffu; }},
        {"rbp", [](const ElfBugRegisters & r) -> uint64_t { return r.rbp; }},
        {"cbp", [](const ElfBugRegisters & r) -> uint64_t { return r.rbp; }},
        {"ebp", [](const ElfBugRegisters & r) -> uint64_t { return r.rbp & 0xffffffffu; }},
        {"rax", [](const ElfBugRegisters & r) -> uint64_t { return r.rax; }},
        {"cax", [](const ElfBugRegisters & r) -> uint64_t { return r.rax; }},
        {"eax", [](const ElfBugRegisters & r) -> uint64_t { return r.rax & 0xffffffffu; }},
        {"rbx", [](const ElfBugRegisters & r) -> uint64_t { return r.rbx; }},
        {"cbx", [](const ElfBugRegisters & r) -> uint64_t { return r.rbx; }},
        {"ebx", [](const ElfBugRegisters & r) -> uint64_t { return r.rbx & 0xffffffffu; }},
        {"rcx", [](const ElfBugRegisters & r) -> uint64_t { return r.rcx; }},
        {"ccx", [](const ElfBugRegisters & r) -> uint64_t { return r.rcx; }},
        {"ecx", [](const ElfBugRegisters & r) -> uint64_t { return r.rcx & 0xffffffffu; }},
        {"rdx", [](const ElfBugRegisters & r) -> uint64_t { return r.rdx; }},
        {"cdx", [](const ElfBugRegisters & r) -> uint64_t { return r.rdx; }},
        {"edx", [](const ElfBugRegisters & r) -> uint64_t { return r.rdx & 0xffffffffu; }},
        {"rsi", [](const ElfBugRegisters & r) -> uint64_t { return r.rsi; }},
        {"csi", [](const ElfBugRegisters & r) -> uint64_t { return r.rsi; }},
        {"esi", [](const ElfBugRegisters & r) -> uint64_t { return r.rsi & 0xffffffffu; }},
        {"rdi", [](const ElfBugRegisters & r) -> uint64_t { return r.rdi; }},
        {"cdi", [](const ElfBugRegisters & r) -> uint64_t { return r.rdi; }},
        {"edi", [](const ElfBugRegisters & r) -> uint64_t { return r.rdi & 0xffffffffu; }},
        {"r8", [](const ElfBugRegisters & r) -> uint64_t { return r.r8; }},
        {"r8d", [](const ElfBugRegisters & r) -> uint64_t { return r.r8 & 0xffffffffu; }},
        {"r9", [](const ElfBugRegisters & r) -> uint64_t { return r.r9; }},
        {"r9d", [](const ElfBugRegisters & r) -> uint64_t { return r.r9 & 0xffffffffu; }},
        {"r10", [](const ElfBugRegisters & r) -> uint64_t { return r.r10; }},
        {"r10d", [](const ElfBugRegisters & r) -> uint64_t { return r.r10 & 0xffffffffu; }},
        {"r11", [](const ElfBugRegisters & r) -> uint64_t { return r.r11; }},
        {"r11d", [](const ElfBugRegisters & r) -> uint64_t { return r.r11 & 0xffffffffu; }},
        {"r12", [](const ElfBugRegisters & r) -> uint64_t { return r.r12; }},
        {"r12d", [](const ElfBugRegisters & r) -> uint64_t { return r.r12 & 0xffffffffu; }},
        {"r13", [](const ElfBugRegisters & r) -> uint64_t { return r.r13; }},
        {"r13d", [](const ElfBugRegisters & r) -> uint64_t { return r.r13 & 0xffffffffu; }},
        {"r14", [](const ElfBugRegisters & r) -> uint64_t { return r.r14; }},
        {"r14d", [](const ElfBugRegisters & r) -> uint64_t { return r.r14 & 0xffffffffu; }},
        {"r15", [](const ElfBugRegisters & r) -> uint64_t { return r.r15; }},
        {"r15d", [](const ElfBugRegisters & r) -> uint64_t { return r.r15 & 0xffffffffu; }},
        {"eflags", [](const ElfBugRegisters & r) -> uint64_t { return r.eflags; }},
        {"rflags", [](const ElfBugRegisters & r) -> uint64_t { return r.eflags; }},
        {"fs_base", [](const ElfBugRegisters & r) -> uint64_t { return r.fs_base; }},
        {"gs_base", [](const ElfBugRegisters & r) -> uint64_t { return r.gs_base; }},
        {"cs", [](const ElfBugRegisters & r) -> uint64_t { return r.cs; }},
        {"ds", [](const ElfBugRegisters & r) -> uint64_t { return r.ds; }},
        {"es", [](const ElfBugRegisters & r) -> uint64_t { return r.es; }},
        {"fs", [](const ElfBugRegisters & r) -> uint64_t { return r.fs; }},
        {"gs", [](const ElfBugRegisters & r) -> uint64_t { return r.gs; }},
        {"ss", [](const ElfBugRegisters & r) -> uint64_t { return r.ss; }},
    };
    for(const auto & entry : kRegs)
    {
        if(std::strcmp(lower, entry.name) == 0)
        {
            ElfBugRegisters regs = {};
            if(!ElfBugGetRegisters(mDebugger, &regs))
                return false;
            value = entry.extract(regs);
            return true;
        }
    }
    return false;
}

bool DbgAdapter::writeRegister(const char* name, const duint value)
{
    if(!ElfBugSetRegister(mDebugger, name, value))
        return false;

    ElfBugRegisters regs = {};
    if(ElfBugGetRegisters(mDebugger, &regs))
        emit registersUpdated(toRegDump(regs));
    scheduleThreadRefresh();
    return true;
}

bool DbgAdapter::modBaseFromAddr(const duint addr, duint & base)
{
    uint64_t b = 0;
    if(!ElfBugModBaseFromAddr(mDebugger, addr, &b))
        return false;
    base = b;
    return true;
}

bool DbgAdapter::modNameFromAddr(const duint addr, char* buf, const duint bufSize, const bool extension)
{
    return ElfBugModNameFromAddr(mDebugger, addr, buf, bufSize, extension);
}

bool DbgAdapter::modBaseFromName(const char* name, duint & base)
{
    uint64_t b = 0;
    if(!ElfBugModBaseFromName(mDebugger, name, &b))
        return false;
    base = b;
    return true;
}

int DbgAdapter::modPartyFromAddr(const duint addr)
{
    ElfBugParty party = ElfBugParty_User;
    if(!ElfBugModPartyFromAddr(mDebugger, addr, &party))
        return 0;
    return party == ElfBugParty_System ? 1 : 0;
}

bool DbgAdapter::labelFromAddr(const duint addr, char* buf, const duint bufSize)
{
    if(!mDebugger || !buf || bufSize == 0)
        return false;
    ElfBugSymbolInfo info = {};
    const bool undecorate = mUndecorateSymbols.load(std::memory_order_relaxed);
    if(!ElfBugResolveAddress(mDebugger, addr, true, undecorate, &info) || info.name[0] == '\0')
        return false;
    const size_t len = std::min<size_t>(std::strlen(info.name), static_cast<size_t>(bufSize - 1));
    std::memcpy(buf, info.name, len);
    buf[len] = '\0';
    return len > 0;
}

bool DbgAdapter::symbolFromAddr(const duint addr, DbgSymbolInfo & out)
{
    if(!mDebugger)
        return false;
    ElfBugSymbolInfo info = {};
    const bool undecorate = mUndecorateSymbols.load(std::memory_order_relaxed);
    if(!ElfBugResolveAddress(mDebugger, addr, false, undecorate, &info) || info.name[0] == '\0')
        return false;
    out.offset = info.offset;
    out.isPltStub = info.kind == ElfBugSymbol_PltStub;
    out.name = QString::fromUtf8(info.name);
    out.moduleName = QString::fromUtf8(info.module_name);
    return true;
}

bool DbgAdapter::symbolFromName(const char* expr, duint & addr)
{
    uint64_t resolved = 0;
    if(!ElfBugResolveSymbol(mDebugger, expr, &resolved))
        return false;
    addr = resolved;
    return true;
}


bool DbgAdapter::launch(const char* path, const QStringList & args)
{
    if(!path || path[0] == '\0')
        return false;

    bool ok = false;
    if(args.isEmpty())
    {
        ok = ElfBugInit(mDebugger, path);
    }
    else
    {
        std::vector<QByteArray> utf8Args;
        utf8Args.reserve(static_cast<size_t>(args.size()) + 1);
        utf8Args.emplace_back(path);
        for(const QString & arg : args)
            utf8Args.push_back(arg.toUtf8());

        std::vector<const char*> argv;
        argv.reserve(utf8Args.size() + 1);
        for(const QByteArray & arg : utf8Args)
            argv.push_back(arg.constData());
        argv.push_back(nullptr);

        ok = ElfBugInitEx(mDebugger, path, argv.data(), nullptr);
    }
    if(!ok)
        return false;

    mLastSignal.store(0, std::memory_order_relaxed);
    clearBreakpointNames();
    mBreakpointGeneration.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

bool DbgAdapter::attach(const pid_t pid)
{
    if(!ElfBugAttach(mDebugger, pid))
        return false;
    mLastSignal.store(0, std::memory_order_relaxed);
    clearBreakpointNames();
    mBreakpointGeneration.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

bool DbgAdapter::detach()
{
    return ElfBugDetach(mDebugger);
}

std::vector<ElfBugProcessInfo> DbgAdapter::enumProcesses()
{
    return ElfBugProcessList();
}

void DbgAdapter::start()
{
    ElfBugStart(mDebugger);
}

bool DbgAdapter::run()
{
    return ElfBugContinue(mDebugger);
}

bool DbgAdapter::stepInto()
{
    return ElfBugStepInto(mDebugger);
}

bool DbgAdapter::stepOver()
{
    return ElfBugStepOver(mDebugger);
}

void DbgAdapter::pause()
{
    ElfBugPause(mDebugger);
}

bool DbgAdapter::stop()
{
    return ElfBugStop(mDebugger);
}

bool DbgAdapter::isActive() const
{
    return ElfBugGetPid(mDebugger) > 0;
}

bool DbgAdapter::isPaused() const
{
    return ElfBugIsPaused(mDebugger);
}

std::vector<ElfBugModuleInfo> DbgAdapter::moduleList() const
{
    if(!mDebugger || !isActive())
        return {};
    return ElfBugModuleList(mDebugger);
}

std::vector<ElfBugModuleSymbol> DbgAdapter::moduleSymbols(const duint modBase) const
{
    if(!mDebugger || !isActive())
        return {};
    return ElfBugModuleSymbolList(mDebugger, modBase, mUndecorateSymbols.load(std::memory_order_relaxed));
}

bool DbgAdapter::toggleBreakpoint(const duint addr)
{
    if(!isActive())
        return false;

    if(ElfBugHasBreakpoint(mDebugger, addr))
    {
        if(ElfBugIsBreakpointEffective(mDebugger, addr))
            return deleteBreakpoint(addr);
        return setBreakpointEnabled(addr, true);
    }

    if(!ElfBugSetBreakpoint(mDebugger, addr))
        return false;
    emit logMessage(QStringLiteral("[x64dbg] Breakpoint set: %1").arg(ToPtrString(addr)));
    emit breakpointsChanged();
    scheduleBreakpointRefresh();
    return true;
}

bool DbgAdapter::deleteBreakpoint(const duint addr)
{
    if(!isActive())
        return false;
    if(!ElfBugDeleteBreakpoint(mDebugger, addr))
    {
        emit logMessage(QStringLiteral("[x64dbg] Failed to remove breakpoint at %1").arg(ToPtrString(addr)));
        scheduleBreakpointRefresh();
        return false;
    }
    {
        std::lock_guard lock(mBreakpointNameMutex);
        mBreakpointNames.remove(addr);
    }
    emit logMessage(QStringLiteral("[x64dbg] Breakpoint removed: %1").arg(ToPtrString(addr)));
    emit breakpointsChanged();
    scheduleBreakpointRefresh();
    return true;
}

bool DbgAdapter::setBreakpointEnabled(const duint addr, const bool enabled)
{
    if(!isActive() || !ElfBugSetBreakpointEnabled(mDebugger, addr, enabled))
    {
        emit logMessage(QStringLiteral("[x64dbg] Failed to %1 breakpoint at %2")
                        .arg(enabled ? tr("enable") : tr("disable"), ToPtrString(addr)));
        scheduleBreakpointRefresh();
        return false;
    }
    emit logMessage(QStringLiteral("[x64dbg] Breakpoint %1 %2")
                    .arg(ToPtrString(addr), enabled ? tr("enabled") : tr("disabled")));
    emit breakpointsChanged();
    scheduleBreakpointRefresh();
    return true;
}

bool DbgAdapter::resetBreakpointHitCount(const duint addr)
{
    if(!isActive())
        return false;
    if(!ElfBugResetBreakpointHitCount(mDebugger, addr))
    {
        emit logMessage(QStringLiteral("[x64dbg] Failed to reset hit count for breakpoint %1").arg(ToPtrString(addr)));
        scheduleBreakpointRefresh();
        return false;
    }
    emit logMessage(QStringLiteral("[x64dbg] Breakpoint %1 hit count reset").arg(ToPtrString(addr)));
    scheduleBreakpointRefresh();
    return true;
}

bool DbgAdapter::setBreakpointName(const duint addr, const QString & name)
{
    {
        std::lock_guard lock(mBreakpointNameMutex);
        if(!isActive() || !ElfBugHasBreakpoint(mDebugger, addr))
            return false;
        if(name.isEmpty())
            mBreakpointNames.remove(addr);
        else
            mBreakpointNames.insert(addr, name);
    }
    if(name.isEmpty())
        emit logMessage(QStringLiteral("[x64dbg] Breakpoint %1 name cleared").arg(ToPtrString(addr)));
    else
        emit logMessage(QStringLiteral("[x64dbg] Breakpoint %1 named \"%2\"").arg(ToPtrString(addr), name));
    scheduleBreakpointRefresh();
    return true;
}

void DbgAdapter::setAllBreakpointsEnabled(const bool enabled)
{
    if(!isActive())
        return;
    const auto list = ElfBugBreakpointList(mDebugger);
    uint32_t attempted = 0;
    uint32_t changed = 0;
    for(const auto & entry : list)
    {
        if(entry.enabled == enabled)
            continue;
        ++attempted;
        if(ElfBugSetBreakpointEnabled(mDebugger, entry.address, enabled))
            ++changed;
    }
    if(attempted == 0)
        return;
    emit logMessage(QStringLiteral("[x64dbg] %1/%2 breakpoint(s) %3")
                    .arg(changed).arg(attempted).arg(enabled ? tr("enabled") : tr("disabled")));
    if(changed > 0)
        emit breakpointsChanged();
    scheduleBreakpointRefresh();
}

void DbgAdapter::deleteAllBreakpoints()
{
    if(!isActive())
        return;
    const auto list = ElfBugBreakpointList(mDebugger);
    if(list.empty())
        return;
    uint32_t removed = 0;
    for(const auto & entry : list)
    {
        if(ElfBugDeleteBreakpoint(mDebugger, entry.address))
        {
            ++removed;
            std::lock_guard lock(mBreakpointNameMutex);
            mBreakpointNames.remove(entry.address);
        }
    }
    emit logMessage(QStringLiteral("[x64dbg] %1/%2 breakpoint(s) removed").arg(removed).arg(list.size()));
    if(removed > 0)
        emit breakpointsChanged();
    scheduleBreakpointRefresh();
}

bool DbgAdapter::hasBreakpoint(const duint addr) const
{
    return ElfBugHasBreakpoint(mDebugger, addr);
}

bool DbgAdapter::isBreakpointEffective(const duint addr) const
{
    return ElfBugIsBreakpointEffective(mDebugger, addr);
}

void DbgAdapter::refreshThreads()
{
    const auto list = ElfBugThreadList(mDebugger);
    QVector<DbgThreadInfo> threads;
    threads.reserve(static_cast<int>(list.size()));
    for(const auto & entry : list)
    {
        DbgThreadInfo info;
        info.tid = entry.tid;
        info.number = entry.number;
        info.rip = entry.rip;
        info.fsBase = entry.fs_base;
        info.userTimeMs = entry.user_time_ms;
        info.kernelTimeMs = entry.kernel_time_ms;
        info.startTimeMs = entry.start_time_ms;
        info.nice = entry.nice;
        info.policy = entry.policy;
        info.rtPriority = entry.rt_priority;
        info.suspendCount = entry.suspend_count;
        info.waitReason = QString::fromUtf8(entry.wait_reason);
        info.name = QString::fromUtf8(entry.name);
        {
            std::lock_guard lock(mThreadNameMutex);
            const auto label = mThreadNames.constFind(info.tid);
            if(label != mThreadNames.constEnd())
                info.name = label.value();
        }
        threads.push_back(info);
    }
    emit threadsUpdated(threads, ElfBugGetCurrentTid(mDebugger));
}

bool DbgAdapter::switchThread(const pid_t tid)
{
    const bool changed = tid != ElfBugGetCurrentTid(mDebugger);
    if(!ElfBugSwitchThread(mDebugger, tid))
        return false;
    if(changed)
        emit logMessage(QString("[x64dbg] Thread switched") + threadSuffix());
    emitStoppedState(tr("Thread switched"));
    return true;
}

void DbgAdapter::setThreadName(const pid_t tid, const QString & name)
{
    {
        std::lock_guard lock(mThreadNameMutex);
        if(name.isEmpty())
            mThreadNames.remove(tid);
        else
            mThreadNames.insert(tid, name);
    }
    emit logMessage(QString("[x64dbg] Thread %1 named \"%2\"").arg(tid).arg(name));
    scheduleThreadRefresh();
}

bool DbgAdapter::setThreadSuspended(const pid_t tid, const bool suspended)
{
    if(!ElfBugSetThreadSuspended(mDebugger, tid, suspended))
    {
        emit logMessage(QString("[x64dbg] Failed to %1 thread %2")
                        .arg(suspended ? tr("suspend") : tr("resume")).arg(tid));
        return false;
    }
    emit logMessage(QString("[x64dbg] Thread %1 %2").arg(tid).arg(suspended ? tr("suspended") : tr("resumed")));
    scheduleThreadRefresh();
    return true;
}

void DbgAdapter::setAllThreadsSuspended(const bool suspended)
{
    const auto tids = ElfBugThreadIds(mDebugger);
    uint32_t changed = 0;
    for(const pid_t tid : tids)
    {
        if(ElfBugSetThreadSuspended(mDebugger, tid, suspended))
            ++changed;
    }
    emit logMessage(QString("[x64dbg] %1/%2 thread(s) %3").arg(changed).arg(tids.size())
                    .arg(suspended ? tr("suspended") : tr("resumed")));
    scheduleThreadRefresh();
}

BPXTYPE DbgAdapter::queryBreakpoint(const duint addr)
{
    auto* instance = sInstance.load();
    if(!instance)
        return bp_none;
    return instance->isBreakpointEffective(addr) ? bp_normal : bp_none;
}

QString DbgAdapter::threadSuffix() const
{
    return QString(" [thread %1]").arg(ElfBugGetCurrentTid(mDebugger));
}

REGDUMP DbgAdapter::readRegisters() const
{
    ElfBugRegisters regs = {};
    ElfBugGetRegisters(mDebugger, &regs);
    return toRegDump(regs);
}

void DbgAdapter::emitStoppedState(const QString & reason)
{
    emitStoppedState(reason, readRegisters());
}

void DbgAdapter::emitStoppedState(const QString & reason, const REGDUMP & dump)
{
    emit registersUpdated(dump);
    emit stopped(dump.regcontext.cip, reason + threadSuffix());
    scheduleSymbolResolve();
    scheduleThreadRefresh();
    scheduleMemoryMapRefresh();
    scheduleBreakpointRefresh();
}

void DbgAdapter::scheduleRefresh(RefreshGate & gate, void (DbgAdapter::*refresh)())
{
    if(!mDebugger || !gate.visible || gate.queued.exchange(true))
        return;
    QMetaObject::invokeMethod(&mWorker, [this, &gate, refresh]
    {
        gate.queued = false;
        (this->*refresh)();
    }, Qt::QueuedConnection);
}

void DbgAdapter::setThreadListVisible(const bool visible)
{
    mThreadListGate.visible = visible;
    if(visible)
        scheduleThreadRefresh();
}

void DbgAdapter::scheduleThreadRefresh()
{
    scheduleRefresh(mThreadListGate, &DbgAdapter::refreshThreads);
}

void DbgAdapter::setBreakpointListVisible(const bool visible)
{
    mBreakpointGate.visible = visible;
    if(visible)
        scheduleBreakpointRefresh();
}

void DbgAdapter::scheduleBreakpointRefresh()
{
    scheduleRefresh(mBreakpointGate, &DbgAdapter::refreshBreakpoints);
}

void DbgAdapter::clearBreakpointNames()
{
    std::lock_guard lock(mBreakpointNameMutex);
    mBreakpointNames.clear();
}

void DbgAdapter::refreshBreakpoints()
{
    const uint64_t generation = mBreakpointGeneration.load(std::memory_order_acquire);
    const auto list = ElfBugBreakpointList(mDebugger);
    QVector<DbgBreakpointInfo> breakpoints;
    breakpoints.reserve(static_cast<int>(list.size()));
    for(const auto & entry : list)
    {
        DbgBreakpointInfo info;
        info.address = entry.address;
        info.type = entry.type;
        info.enabled = entry.enabled;
        info.singleshot = entry.singleshot;
        info.hitCount = entry.hit_count;

        char modBuf[MAX_MODULE_SIZE] = "";
        if(ElfBugModNameFromAddr(mDebugger, entry.address, modBuf, sizeof(modBuf), true))
            info.module = QString::fromUtf8(modBuf);

        {
            std::lock_guard lock(mBreakpointNameMutex);
            const auto label = mBreakpointNames.constFind(info.address);
            if(label != mBreakpointNames.constEnd())
                info.name = label.value();
        }
        breakpoints.push_back(std::move(info));
    }
    if(mBreakpointGeneration.load(std::memory_order_acquire) != generation)
        return;
    emit breakpointsUpdated(breakpoints);
}

void DbgAdapter::setMemoryMapVisible(const bool visible)
{
    mMemoryMapGate.visible = visible;
    if(visible)
    {
        mRunningMemoryMapTimer->start();
        scheduleMemoryMapRefresh();
    }
    else
        mRunningMemoryMapTimer->stop();
}

bool DbgAdapter::setMemoryMapSectionView(const bool sectionView)
{
    if(mMemoryMapSectionView.exchange(sectionView) == sectionView)
        return false;
    scheduleMemoryMapRefresh();
    return true;
}

void DbgAdapter::scheduleMemoryMapRefresh()
{
    scheduleRefresh(mMemoryMapGate, &DbgAdapter::refreshMemoryMap);
}

void DbgAdapter::refreshMemoryMap()
{
    const auto prevModules = isActive() ? ElfBugModuleList(mDebugger) : std::vector<ElfBugModuleInfo> {};
    const auto rows = ElfBugMemoryMap(mDebugger, mMemoryMapSectionView);
    QVector<DbgMemoryPage> pages;
    pages.reserve(static_cast<int>(rows.size()));
    for(const auto & row : rows)
    {
        DbgMemoryPage page;
        page.base = row.base;
        page.size = row.size;
        page.moduleBase = row.module_base;
        page.type = row.type;
        page.party = row.party;
        page.perms = QString::fromLatin1(row.perms);
        page.section = QString::fromUtf8(row.section);
        page.sections = QString::fromUtf8(row.sections);
        page.info = QString::fromUtf8(row.info);
        pages.push_back(page);
    }
    emit memoryMapUpdated(pages);
    if(isActive())
    {
        const auto curModules = ElfBugModuleList(mDebugger);
        const bool modulesChanged = curModules.size() != prevModules.size() ||
                                    !std::equal(curModules.begin(), curModules.end(), prevModules.begin(),
                                                [](const ElfBugModuleInfo & a, const ElfBugModuleInfo & b)
        {
            return a.base == b.base && a.size == b.size && a.party == b.party &&
                   a.symbol_count == b.symbol_count &&
                   std::strcmp(a.name, b.name) == 0 && std::strcmp(a.path, b.path) == 0;
        });
        if(modulesChanged)
            emit symbolsUpdated();
    }
}

void DbgAdapter::scheduleSymbolResolve()
{
    if(!mDebugger || !isActive() || !ElfBugHasPendingImages(mDebugger, false))
        return;
    if(mSymbolResolveQueued.exchange(true, std::memory_order_acq_rel))
        return;
    QMetaObject::invokeMethod(&mWorker, [this] { resolveSymbols(); }, Qt::QueuedConnection);
}

void DbgAdapter::resolveSymbols()
{
    mSymbolResolveQueued.store(false, std::memory_order_release);
    if(!mDebugger || !isActive())
        return;
    if(ElfBugResolveImages(mDebugger, true))
        emit symbolsUpdated();
    if(isActive() && ElfBugResolveImages(mDebugger, false))
        emit symbolsUpdated();
}

struct DbgAdapter::DumpJob
{
    QFile file;
    duint start = 0;
    duint size = 0;
    duint done = 0;
    bool unreadable = false;
};

void DbgAdapter::dumpMemory(const duint start, const duint size, const QString & path)
{
    mDumpCancelled = false;
    QMetaObject::invokeMethod(&mWorker, [this, start, size, path]
    {
        auto job = std::make_shared<DumpJob>();
        job->file.setFileName(path);
        job->start = start;
        job->size = size;
        if(!job->file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        {
            emit logMessage(QStringLiteral("[x64dbg] %1").arg(dumpWriteError(job->file)));
            emit dumpFinished();
            return;
        }
        dumpChunk(job);
    }, Qt::QueuedConnection);
}

void DbgAdapter::cancelDump()
{
    mDumpCancelled = true;
}

void DbgAdapter::dumpChunk(const std::shared_ptr<DumpJob> & job)
{
    const auto fail = [&](const QString & message)
    {
        job->file.remove();
        emit logMessage(QStringLiteral("[x64dbg] %1").arg(message));
        emit dumpFinished();
    };

    if(mDumpCancelled)
    {
        fail(tr("Memory dump cancelled"));
        return;
    }

    const duint address = job->start + job->done;
    const duint chunk = std::min(kMemoryDumpChunkSize, job->size - job->done);
    std::vector<char> buffer(chunk);
    if(!ElfBugMemRead(mDebugger, address, buffer.data(), chunk))
    {
        if(!isActive())
        {
            fail(tr("Failed to read memory at %1").arg(ToPtrString(address)));
            return;
        }
        for(duint offset = 0; offset < chunk;)
        {
            const duint size = std::min(kPageSize - (address + offset) % kPageSize, chunk - offset);
            if(!ElfBugMemRead(mDebugger, address + offset, buffer.data() + offset, size))
                job->unreadable = true;
            offset += size;
        }
    }
    if(job->file.write(buffer.data(), static_cast<qint64>(chunk)) != static_cast<qint64>(chunk))
    {
        fail(dumpWriteError(job->file));
        return;
    }
    job->done += chunk;
    emit dumpProgress(job->done, job->size);

    if(job->done < job->size)
    {
        QMetaObject::invokeMethod(&mWorker, [this, job] { dumpChunk(job); }, Qt::QueuedConnection);
        return;
    }
    if(!job->file.flush())
    {
        fail(dumpWriteError(job->file));
        return;
    }
    job->file.close();
    if(job->unreadable)
        emit logMessage(QStringLiteral("[x64dbg] %1").arg(tr("Failed to read (all) memory...")));
    emit logMessage(QStringLiteral("[x64dbg] %1").arg(tr("%1[%2] written to \"%3\" !")
                    .arg(ToPtrString(job->start), ToHexString(job->size), job->file.fileName())));
    emit dumpFinished();
}

void DbgAdapter::onCreateProcess(const pid_t pid, const uint64_t /*entryPoint*/, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    {
        std::lock_guard lock(self->mThreadNameMutex);
        self->mThreadNames.clear();
    }
    self->clearBreakpointNames();
    self->mBreakpointGeneration.fetch_add(1, std::memory_order_acq_rel);
    emit self->logMessage(QStringLiteral("[x64dbg] Process created: PID %1").arg(pid));
}

void DbgAdapter::onExitProcess(const int exitCode, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    if(exitCode < 0)
        emit self->logMessage(QString("[x64dbg] Process terminated by signal %1").arg(linuxSignalName(-exitCode)));
    else
        emit self->logMessage(QString("[x64dbg] Process exited: %1").arg(exitCode));
    {
        std::lock_guard lock(self->mThreadNameMutex);
        self->mThreadNames.clear();
    }
    self->clearBreakpointNames();
    self->mBreakpointGeneration.fetch_add(1, std::memory_order_acq_rel);
    emit self->processExited(exitCode);
    emit self->sessionEnded();
    self->scheduleThreadRefresh();
    self->scheduleMemoryMapRefresh();
    self->scheduleBreakpointRefresh();
}

void DbgAdapter::onCreateThread(const pid_t tid, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    emit self->logMessage(QString("[x64dbg] Thread %1 created").arg(tid));
    self->scheduleThreadRefresh();
}

void DbgAdapter::onExitThread(const pid_t tid, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    emit self->logMessage(QString("[x64dbg] Thread %1 exited").arg(tid));
    {
        std::lock_guard lock(self->mThreadNameMutex);
        self->mThreadNames.remove(tid);
    }
    self->scheduleThreadRefresh();
}

void DbgAdapter::onSystemBreakpoint(void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    const REGDUMP dump = self->readRegisters();
    const duint entryPoint = dump.regcontext.cip;

    emit self->logMessage(QStringLiteral("[x64dbg] Entry point: 0x%1").arg(entryPoint, 0, 16));
    emit self->processCreated(entryPoint);
    self->emitStoppedState(tr("System breakpoint"), dump);
}

void DbgAdapter::onAttachBreakpoint(void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    emit self->logMessage(QStringLiteral("[x64dbg] %1").arg(tr("Attached to process!")));
    const REGDUMP dump = self->readRegisters();
    emit self->processCreated(dump.regcontext.cip);
    self->emitStoppedState(tr("Attached"), dump);
}

void DbgAdapter::onExec(void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    {
        std::lock_guard lock(self->mBreakpointNameMutex);
        for(auto it = self->mBreakpointNames.begin(); it != self->mBreakpointNames.end();)
        {
            if(!ElfBugHasBreakpoint(self->mDebugger, it.key()))
                it = self->mBreakpointNames.erase(it);
            else
                ++it;
        }
    }
    self->mBreakpointGeneration.fetch_add(1, std::memory_order_acq_rel);
    emit self->logMessage(QStringLiteral("[x64dbg] %1").arg(tr("The debuggee replaced its image with execve")));
    emit self->breakpointsChanged();
    emit self->symbolsUpdated();
    self->scheduleSymbolResolve();
    self->scheduleThreadRefresh();
    self->scheduleMemoryMapRefresh();
    self->scheduleBreakpointRefresh();
}

void DbgAdapter::onDetach(void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    {
        std::lock_guard lock(self->mThreadNameMutex);
        self->mThreadNames.clear();
    }
    self->clearBreakpointNames();
    self->mBreakpointGeneration.fetch_add(1, std::memory_order_acq_rel);
    emit self->logMessage(QStringLiteral("[x64dbg] %1").arg(tr("Detached!")));
    emit self->processDetached();
    emit self->sessionEnded();
    self->scheduleThreadRefresh();
    self->scheduleMemoryMapRefresh();
    self->scheduleBreakpointRefresh();
}

void DbgAdapter::onBreakpoint(const uint64_t address, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    bool removed = false;
    {
        std::lock_guard lock(self->mBreakpointNameMutex);
        if(!ElfBugHasBreakpoint(self->mDebugger, address))
        {
            self->mBreakpointNames.remove(address);
            removed = true;
        }
    }
    if(removed)
        emit self->breakpointsChanged();
    emit self->logMessage(QString("[x64dbg] Breakpoint hit: 0x%1").arg(address, 0, 16) + self->threadSuffix());
    self->emitStoppedState(QString("Breakpoint at 0x%1").arg(address, 0, 16));
}

void DbgAdapter::onStep(void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    self->emitStoppedState(tr("Step"));
}

void DbgAdapter::onPaused(void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    self->emitStoppedState(tr("Paused"));
}

void DbgAdapter::onException(const int signal, const uint64_t address, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    self->mLastSignal.store(signal, std::memory_order_relaxed);
    const REGDUMP dump = self->readRegisters();
    const QString name = linuxSignalName(signal);

    ElfBugSignalFilter filter = {};
    if(!ElfBugGetSignalFilter(self->mDebugger, signal, &filter) || filter.log)
    {
        QString msg = QString("[x64dbg] %1 (%2) at 0x%3").arg(name).arg(signal).arg(dump.regcontext.cip, 0, 16);
        if(address)
            msg += QString(", address 0x%1").arg(address, 0, 16);
        emit self->logMessage(msg + self->threadSuffix());
    }
    self->emitStoppedState(name, dump);
}

void DbgAdapter::onSignalFiltered(const int signal, const pid_t tid, const bool passed, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    const QString outcome = passed ? QStringLiteral("passed to") : QStringLiteral("discarded for");
    emit self->logMessage(QString("[x64dbg] %1 (%2) %3 thread %4").arg(linuxSignalName(signal)).arg(signal).arg(outcome).arg(tid));
}

void DbgAdapter::onError(const char* error, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    const QString message = QString::fromUtf8(error);
    emit self->logMessage(QStringLiteral("[x64dbg] Error: %1").arg(message));
    emit self->errorMessage(message);
}

void DbgAdapter::onDebugString(const char* text, void* userdata)
{
    auto* self = static_cast<DbgAdapter*>(userdata);
    emit self->logMessage(QStringLiteral("[dbg] %1").arg(QString::fromUtf8(text)));
}
