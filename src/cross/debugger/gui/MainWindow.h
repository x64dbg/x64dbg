#pragma once

#include <BasicView/Disassembly.h>
#include <BasicView/HexDump.h>
#include <Gui/RegistersView.h>
#include <QMainWindow>
#include <QPointer>
#include <QStringList>
#include <QTabWidget>
#include <QTextBrowser>
#include <atomic>
#include <functional>
#include <memory>

#include "core/DbgAdapter.h"

class QAction;
class QThread;
class BreakpointsView;
class CPUStack;
class GotoDialog;
class MemoryMapView;
class SymbolView;
class ThreadView;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(const QString & settingsPath = {}, QWidget* parent = nullptr);
    ~MainWindow() override;

    void openTarget(const QString & path, const QStringList & args = {});

protected:
    void showEvent(QShowEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private slots:
    void onOpen();
    void onRestart();
    void onClose();
    void onAttach();
    void onDetach();
    void onPreferences();
    void onContinue();
    void onPause();
    void onStepInto();
    void onStepOver();
    void onToggleBreakpoint();
    void onGotoExpression();
    void onGotoOrigin();
    void onReleaseNotes();
    void onAbout();
    void onProcessCreated(duint entryPoint);
    void onProcessExited(int exitCode);
    void onProcessDetached();
    void onStopped(duint rip, const QString & reason);
    void onLogMessage(const QString & msg);
    void onEngineError(const QString & error);
    void onSessionEnded();
    void onSymbolsUpdated();

private:
    bool endCurrentSession();
    bool canStartSession();
    void launchTarget(const QString & path, const QStringList & args);
    void startDebugSession(bool attached, std::function<bool()> init);
    void endDebugThread(bool detach);
    void finishDebugThread();
    void requestUntilAccepted(const std::function<bool()> & request);
    void onDebugThreadFinished(const QPointer<QThread> & thread);
    void retireThread(const QPointer<QThread> & thread);
    void resumeExecution(bool (DbgAdapter::*action)(), const char* logMsg = nullptr);
    void followInDisasm(duint address);
    void followInDump(duint address);
    void followInMemoryMap(duint address);
    void setupActions();
    void setupMenus();
    void setupToolBar();
    void setupTabs();
    QWidget* createCpuTab();
    void clearDebuggeeViews();
    void updateWindowTitle();
    void updateSessionActions();
    bool showReleaseNotes(duint cutoffEpoch, bool showMissingError);
    void showInCpu(QWidget* focus);

    DbgAdapter* mAdapter = nullptr;
    QString mSettingsPath;
    QString mLastTargetPath;
    QStringList mLastTargetArgs;
    QString mSessionTitle;
    QThread* mDebugThread = nullptr;
    QThread* mRetiringThread = nullptr;
    std::shared_ptr<std::atomic<bool>> mSessionCancelled;
    QAction* mActionOpen = nullptr;
    QAction* mActionAttach = nullptr;
    QAction* mActionDetach = nullptr;
    QAction* mActionRestart = nullptr;
    QAction* mActionClose = nullptr;
    QAction* mActionRun = nullptr;
    QAction* mActionPause = nullptr;
    QAction* mActionStepInto = nullptr;
    QAction* mActionStepOver = nullptr;
    QAction* mActionToggleBp = nullptr;
    QAction* mActionGotoExpression = nullptr;
    QAction* mActionGotoOrigin = nullptr;
    GotoDialog* mGotoDialog = nullptr;
    QTabWidget* mTabWidget = nullptr;
    QWidget* mCpuTab = nullptr;
    Disassembly* mDisassembly = nullptr;
    HexDump* mHexDump = nullptr;
    CPUStack* mStack = nullptr;
    BreakpointsView* mBreakpointsView = nullptr;
    ThreadView* mThreadView = nullptr;
    MemoryMapView* mMemoryMapView = nullptr;
    SymbolView* mSymbolView = nullptr;
    RegistersView* mRegisters = nullptr;
    QTextBrowser* mLog = nullptr;
    bool mSessionStartPending = false;
    // Terminating a process we only attached to is not ours to do by default.
    bool mAttachedSession = false;
    bool mFirstShow = true;
};
