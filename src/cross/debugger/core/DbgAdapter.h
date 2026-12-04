#pragma once

#include <Bridge.h>
#include <ElfBug/api/elfbug_api.h>
#include <QHash>
#include <QStringList>
#include <QThread>
#include <QVector>
#include <RegisterContext.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

Q_DECLARE_METATYPE(REGDUMP)

struct DbgThreadInfo
{
    pid_t tid = 0;
    uint32_t number = 0;
    duint rip = 0;
    duint fsBase = 0;
    uint64_t userTimeMs = 0;
    uint64_t kernelTimeMs = 0;
    uint64_t startTimeMs = 0;
    int32_t nice = 0;
    int32_t policy = -1;
    int32_t rtPriority = 0;
    uint32_t suspendCount = 0;
    QString name;
    QString waitReason;
};

Q_DECLARE_METATYPE(QVector<DbgThreadInfo>)

struct DbgMemoryPage
{
    duint base = 0;
    duint size = 0;
    duint moduleBase = 0;
    ElfBugRegionType type = ElfBugRegionType_Private;
    ElfBugParty party = ElfBugParty_User;
    QString perms;
    QString section;
    QString sections;
    QString info;
};

Q_DECLARE_METATYPE(QVector<DbgMemoryPage>)

struct DbgBreakpointInfo
{
    duint address = 0;
    ElfBugBreakpointType type = ElfBugBreakpoint_Software;
    bool enabled = true;
    bool singleshot = false;
    uint32_t hitCount = 0;
    QString module;
    QString name;
};

Q_DECLARE_METATYPE(QVector<DbgBreakpointInfo>)

class QTimer;

class DbgAdapter : public QObject, public MemoryProvider
{
    Q_OBJECT

public:
    explicit DbgAdapter(QObject* parent = nullptr);
    ~DbgAdapter() override;

    bool read(duint addr, void* dest, duint size) override;
    bool write(duint addr, const void* src, duint size) override;
    bool getRange(duint addr, duint & base, duint & size) override;
    bool isCodePtr(duint addr) override;
    bool isValidPtr(duint addr) override;
    bool readRegister(const char* name, duint & value) override;
    bool writeRegister(const char* name, duint value) override;
    bool modBaseFromAddr(duint addr, duint & base) override;
    bool modNameFromAddr(duint addr, char* buf, duint bufSize, bool extension) override;
    bool modBaseFromName(const char* name, duint & base) override;
    int modPartyFromAddr(duint addr) override;
    bool labelFromAddr(duint addr, char* buf, duint bufSize) override;
    bool symbolFromAddr(duint addr, DbgSymbolInfo & out) override;
    bool symbolFromName(const char* expr, duint & addr) override;

    bool loadEngine();
    // Re-reads [Signals] Filters; a missing key restores the defaults.
    void reloadSignalFilters();
    bool launch(const char* path, const QStringList & args = {});
    bool attach(pid_t pid);
    bool detach();
    [[nodiscard]] static std::vector<ElfBugProcessInfo> enumProcesses();
    void start();
    bool run();
    bool stepInto();
    bool stepOver();
    void pause();
    bool stop();

    [[nodiscard]] bool isActive() const;
    [[nodiscard]] bool isPaused() const;
    [[nodiscard]] std::vector<ElfBugModuleInfo> moduleList() const;
    [[nodiscard]] std::vector<ElfBugModuleSymbol> moduleSymbols(duint modBase) const;
    [[nodiscard]] bool isEngineLoaded() const { return mDebugger != nullptr; }
    [[nodiscard]] int lastSignal() const { return mLastSignal.load(std::memory_order_relaxed); }

    bool toggleBreakpoint(duint addr);
    bool deleteBreakpoint(duint addr);
    bool setBreakpointEnabled(duint addr, bool enabled);
    bool resetBreakpointHitCount(duint addr);
    // Empty name clears the label.
    bool setBreakpointName(duint addr, const QString & name);
    void setAllBreakpointsEnabled(bool enabled);
    void deleteAllBreakpoints();
    [[nodiscard]] bool hasBreakpoint(duint addr) const;
    [[nodiscard]] bool isBreakpointEffective(duint addr) const;
    void setBreakpointListVisible(bool visible);
    void setThreadListVisible(bool visible);
    bool switchThread(pid_t tid);

    // Empty name removes the label and shows comm again.
    void setThreadName(pid_t tid, const QString & name);
    bool setThreadSuspended(pid_t tid, bool suspended);
    void setAllThreadsSuspended(bool suspended);
    // Call from the GUI thread; while visible, the map also refreshes on a timer when the target runs.
    void setMemoryMapVisible(bool visible);
    bool setMemoryMapSectionView(bool sectionView);
    void scheduleMemoryMapRefresh();
    // Writes [start, start + size) to path on the worker, unreadable pages as zeros like Windows savedata; the outcome goes to the log.
    void dumpMemory(duint start, duint size, const QString & path);
    void cancelDump();

signals:
    void processCreated(duint entryPoint);
    void processExited(int exitCode);
    void processDetached();
    // Raised alongside processExited and processDetached; MainWindow resets the debuggee views on it.
    void sessionEnded();
    void registersUpdated(const REGDUMP & regs);
    void logMessage(const QString & msg);
    void errorMessage(const QString & error);
    void stopped(duint rip, const QString & reason);
    void threadsUpdated(const QVector<DbgThreadInfo> & threads, pid_t currentTid);
    void memoryMapUpdated(const QVector<DbgMemoryPage> & pages);
    void breakpointsUpdated(const QVector<DbgBreakpointInfo> & breakpoints);
    // Raised when breakpoints are added, removed, or toggled so Disassembly can repaint.
    void breakpointsChanged();
    // Raised when newly resolved ELF images/symbols become available for loaded modules.
    void symbolsUpdated();
    void dumpProgress(duint done, duint total);
    void dumpFinished();

private:
    static BPXTYPE queryBreakpoint(duint addr);
    static std::atomic<DbgAdapter*> sInstance;

    static void onCreateProcess(pid_t pid, uint64_t entryPoint, void* userdata);
    static void onExitProcess(int exitCode, void* userdata);
    static void onCreateThread(pid_t tid, void* userdata);
    static void onExitThread(pid_t tid, void* userdata);
    static void onSystemBreakpoint(void* userdata);
    static void onAttachBreakpoint(void* userdata);
    static void onDetach(void* userdata);
    static void onExec(void* userdata);
    static void onBreakpoint(uint64_t address, void* userdata);
    static void onStep(void* userdata);
    static void onPaused(void* userdata);
    static void onException(int signal, uint64_t address, void* userdata);
    static void onSignalFiltered(int signal, pid_t tid, bool passed, void* userdata);
    static void onError(const char* error, void* userdata);
    static void onDebugString(const char* text, void* userdata);

    [[nodiscard]] QString threadSuffix() const;
    [[nodiscard]] REGDUMP readRegisters() const;
    void emitStoppedState(const QString & reason);
    void emitStoppedState(const QString & reason, const REGDUMP & dump);

    // A worker refresh that runs only while its view is visible, and is queued at most once.
    struct RefreshGate
    {
        std::atomic<bool> visible{false};
        std::atomic<bool> queued{false};
    };

    void scheduleRefresh(RefreshGate & gate, void (DbgAdapter::*refresh)());
    void refreshThreads();
    void scheduleThreadRefresh();
    void refreshBreakpoints();
    void scheduleBreakpointRefresh();
    void clearBreakpointNames();

    struct DumpJob;

    void refreshMemoryMap();
    void scheduleSymbolResolve();
    void resolveSymbols();
    void dumpChunk(const std::shared_ptr<DumpJob> & job);

    ElfBugDebugger* mDebugger = nullptr;
    std::atomic<int> mLastSignal{0};
    std::atomic<bool> mUndecorateSymbols{true};
    RefreshGate mThreadListGate;
    RefreshGate mMemoryMapGate;
    RefreshGate mBreakpointGate;
    std::atomic<uint64_t> mBreakpointGeneration{0};
    std::atomic<bool> mSymbolResolveQueued{false};
    std::atomic<bool> mMemoryMapSectionView{false};
    QTimer* mRunningMemoryMapTimer = nullptr;
    std::atomic<bool> mDumpCancelled{false};
    QThread mWorkerThread;
    QObject mWorker;

    std::mutex mThreadNameMutex;
    QHash<pid_t, QString> mThreadNames;
    std::mutex mBreakpointNameMutex;
    QHash<duint, QString> mBreakpointNames;
};
