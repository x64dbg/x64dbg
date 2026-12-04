#include "gui/MainWindow.h"

#include <Bridge.h>
#include <Gui/ReleaseNotesDialog.h>
#include <Memory/MemoryPage.h>
#include <MiscUtil.h>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QMenuBar>
#include <QMessageBox>
#include <QRegularExpression>
#include <QShowEvent>
#include <QSplitter>
#include <QStatusBar>
#include <QStyle>
#include <QTextCursor>
#include <QThread>
#include <QTime>
#include <QTimeZone>
#include <QTimer>
#include <QToolBar>
#include <StringUtil.h>

#include "core/LinuxArchitecture.h"
#include "core/SettingsStore.h"
#include "core/SignalInfo.h"
#include "gui/AttachDialog.h"
#include "gui/BreakpointsView.h"
#include "gui/CPUStack.h"
#include "gui/GotoDialog.h"
#include "gui/MemoryMapView.h"
#include "gui/SettingsDialog.h"
#include "gui/SymbolView.h"
#include "gui/ThreadView.h"

namespace
{
    constexpr int kDetachWaitMs = 10000;
    constexpr int kRequestRetryMs = 10;

    LinuxArchitecture gArch;

    qint64 utcStartOfDayEpoch(const QDate & date)
    {
        return QDateTime(date, QTime(0, 0), QTimeZone::utc()).toSecsSinceEpoch();
    }
}

MainWindow::MainWindow(const QString & settingsPath, QWidget* parent)
    : QMainWindow(parent),
      mSettingsPath(settingsPath.isEmpty() ? SettingsStore::defaultFilePath() : settingsPath)
{
    setWindowTitle("x64dbg");
    setWindowIcon(DIcon("bug"));
    resize(1200, 800);

    // Reparent mAdapter after child views are created so Qt destroys views before mAdapter.
    mAdapter = new DbgAdapter();
    Bridge::getBridge()->setDebugState(stopped);

    setupActions();
    setupToolBar();
    setupTabs();
    setupMenus();
    mAdapter->setParent(this);

    connect(mAdapter, &DbgAdapter::processCreated, this, &MainWindow::onProcessCreated, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::processExited, this, &MainWindow::onProcessExited, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::processDetached, this, &MainWindow::onProcessDetached, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::sessionEnded, this, &MainWindow::onSessionEnded, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::registersUpdated, this, [this](const REGDUMP & dump)
    {
        mRegisters->setRegisters(&dump);
        if(dump.regcontext.cip != 0 && mAdapter->isActive() && !mRunning &&
                !Bridge::getBridge()->mIsRunning && dump.regcontext.cip != Bridge::getBridge()->mLastCip)
        {
            Bridge::getBridge()->setDebugState(paused, dump.regcontext.cip);
            mDisassembly->disassembleAtSlot(dump.regcontext.cip, dump.regcontext.cip);
            mDisassembly->gotoAddress(dump.regcontext.cip);
        }
    }, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::logMessage, this, &MainWindow::onLogMessage, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::errorMessage, this, &MainWindow::onEngineError, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::stopped, this, &MainWindow::onStopped, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::breakpointsChanged, mDisassembly, &Disassembly::reloadData, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::symbolsUpdated, this, &MainWindow::onSymbolsUpdated, Qt::QueuedConnection);

    updateWindowTitle();
    updateSessionActions();
    statusBar()->showMessage(tr("Ready"));
}

MainWindow::~MainWindow()
{
    if(mAttachedSession)
        detachDebugThread();
    else
        stopDebugThread();

    if(mRetiringThread && !mRetiringThread->wait(kDetachWaitMs))
        mAdapter->setParent(nullptr);
}

void MainWindow::showEvent(QShowEvent* event)
{
    QMainWindow::showEvent(event);
    if(!mFirstShow)
        return;
    mFirstShow = false;
#ifdef X64DBG_RELEASE
    QTimer::singleShot(0, this, [this]
    {
        const qint64 compileEpoch = utcStartOfDayEpoch(GetCompileDate());
        duint releaseNotesEpoch = 0;
        BridgeSettingGetUint("Gui", "ReleaseNotesEpoch", &releaseNotesEpoch);
        if(compileEpoch > 0 && releaseNotesEpoch < static_cast<duint>(compileEpoch) &&
                showReleaseNotes(releaseNotesEpoch, false))
        {
            BridgeSettingSetUint("Gui", "ReleaseNotesPrevEpoch", releaseNotesEpoch);
            BridgeSettingSetUint("Gui", "ReleaseNotesEpoch", static_cast<duint>(compileEpoch));
            BridgeSettingFlush();
        }
    });
#endif // X64DBG_RELEASE
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    if(!endCurrentSession())
    {
        event->ignore();
        return;
    }
    Config()->saveWindowGeometry(this);
    QMainWindow::closeEvent(event);
}

bool MainWindow::canStartSession()
{
    if(!mRetiringThread)
        return true;
    onLogMessage(tr("[x64dbg] Still releasing the previous debuggee, try again in a moment"));
    return false;
}

bool MainWindow::endCurrentSession()
{
    if(!mDebugThread)
        return true;

    if(!mAdapter->isActive())
    {
        stopDebugThread();
        return true;
    }

    bool detachOnAttach = false;
    if(ConfigBool("Gui", "ShowAttachConfirmation"))
    {
        const auto remember = new QCheckBox(tr("Remember my choice"));
        QMessageBox msgbox(this);
        msgbox.setIcon(QMessageBox::Question);
        msgbox.setWindowTitle(tr("Already debugging"));
        msgbox.setText(tr("You are already debugging a process. What would you like to do with the current process?"));

        msgbox.addButton(QMessageBox::Yes)->setText(tr("&Terminate"));
        msgbox.addButton(QMessageBox::No)->setText(tr("&Detach"));
        msgbox.addButton(QMessageBox::Cancel)->setText(tr("&Cancel"));
        msgbox.setDefaultButton(QMessageBox::Cancel);
        msgbox.setEscapeButton(QMessageBox::Cancel);
        msgbox.setCheckBox(remember);

        const int code = msgbox.exec();
        if(code == QMessageBox::Cancel)
            return false;

        detachOnAttach = code == QMessageBox::No;
        if(remember->isChecked())
        {
            Config()->setBool("Engine", "DetachOnAttach", detachOnAttach);
            Config()->setBool("Gui", "ShowAttachConfirmation", false);
            BridgeSettingSetUint("Engine", "DetachOnAttach", detachOnAttach ? 1 : 0);
            BridgeSettingSetUint("Gui", "ShowAttachConfirmation", 0);
            BridgeSettingFlush();
        }
    }
    else
        detachOnAttach = mAttachedSession || ConfigBool("Engine", "DetachOnAttach");

    if(detachOnAttach)
        detachDebugThread();
    else
        stopDebugThread();
    return true;
}

void MainWindow::stopDebugThread()
{
    if(!mDebugThread)
        return;

    mSessionCancelled->store(true);
    requestUntilAccepted([this] { return mAdapter->stop(); });
    finishDebugThread();
}

void MainWindow::detachDebugThread()
{
    if(!mDebugThread)
        return;

    mSessionCancelled->store(true);
    requestUntilAccepted([this] { return mAdapter->detach(); });
    finishDebugThread();
}

// The engine refuses requests until the worker is inside its debug loop.
void MainWindow::requestUntilAccepted(const std::function<bool()> & request)
{
    QElapsedTimer timer;
    timer.start();
    while(!request())
    {
        if(mDebugThread->wait(kRequestRetryMs) || timer.elapsed() >= kDetachWaitMs)
            return;
    }
}

void MainWindow::finishDebugThread()
{
    if(!mDebugThread->wait(kDetachWaitMs))
    {
        mRetiringThread = mDebugThread;
        const QPointer<QThread> retiring(mDebugThread);
        connect(mDebugThread, &QThread::finished, this, [this, retiring] { retireThread(retiring); });
        if(retiring->isFinished())
            retireThread(retiring);
        else
            onLogMessage(tr("[x64dbg] The debug thread is still releasing the debuggee"));
    }
    else
    {
        delete mDebugThread;
    }
    mDebugThread = nullptr;
    mSessionStartPending = false;
    mAttachedSession = false;

    // Drain stale queued signals from the finished session before resetting the views.
    QCoreApplication::sendPostedEvents(this, QEvent::MetaCall);
    QCoreApplication::sendPostedEvents(mDisassembly, QEvent::MetaCall);
    QCoreApplication::sendPostedEvents(mStack, QEvent::MetaCall);
    QCoreApplication::sendPostedEvents(mBreakpointsView, QEvent::MetaCall);
    QCoreApplication::sendPostedEvents(mMemoryMapView, QEvent::MetaCall);
    QCoreApplication::sendPostedEvents(mSymbolView, QEvent::MetaCall);
    QCoreApplication::sendPostedEvents(mThreadView, QEvent::MetaCall);

    DbgSetMemoryProvider(nullptr);
    clearDebuggeeViews();
}

void MainWindow::onDebugThreadFinished(const QPointer<QThread> & thread)
{
    if(!thread || thread != mDebugThread)
        return;

    mDebugThread = nullptr;
    thread->deleteLater();
    mSessionStartPending = false;
    mAttachedSession = false;
    DbgSetMemoryProvider(nullptr);
    clearDebuggeeViews();
}

void MainWindow::retireThread(const QPointer<QThread> & thread)
{
    if(!thread || thread != mRetiringThread)
        return;
    mRetiringThread = nullptr;
    thread->deleteLater();
    updateSessionActions();
}

void MainWindow::setupActions()
{
    mActionOpen = new QAction(DIcon("folder-horizontal-open"), tr("&Open..."), this);
    mActionOpen->setShortcuts({QKeySequence::Open, ConfigShortcut("FileOpen")});
    mActionOpen->setToolTip(tr("Open (Ctrl+O)"));
    connect(mActionOpen, &QAction::triggered, this, &MainWindow::onOpen);

    mActionAttach = new QAction(DIcon("attach"), tr("&Attach..."), this);
    mActionAttach->setShortcut(ConfigShortcut("FileAttach"));
    connect(mActionAttach, &QAction::triggered, this, &MainWindow::onAttach);

    mActionDetach = new QAction(DIcon("detach"), tr("&Detach"), this);
    mActionDetach->setShortcut(ConfigShortcut("FileDetach"));
    connect(mActionDetach, &QAction::triggered, this, &MainWindow::onDetach);

    mActionRestart = new QAction(DIcon("arrow-restart"), tr("&Restart"), this);
    mActionRestart->setShortcut(ConfigShortcut("DebugRestart"));
    mActionRestart->setToolTip(tr("Restart (Ctrl+F2)"));
    connect(mActionRestart, &QAction::triggered, this, &MainWindow::onRestart);

    mActionClose = new QAction(DIcon("control-stop"), tr("&Close"), this);
    mActionClose->setShortcut(ConfigShortcut("DebugClose"));
    mActionClose->setToolTip(tr("Close (Alt+F2)"));
    connect(mActionClose, &QAction::triggered, this, &MainWindow::onClose);

    mActionRun = new QAction(DIcon("arrow-run"), tr("&Run"), this);
    mActionRun->setShortcut(ConfigShortcut("DebugRun"));
    mActionRun->setToolTip(tr("Run (F9)"));
    connect(mActionRun, &QAction::triggered, this, &MainWindow::onContinue);

    mActionPause = new QAction(DIcon("control-pause"), tr("&Pause"), this);
    mActionPause->setShortcut(ConfigShortcut("DebugPause"));
    mActionPause->setToolTip(tr("Pause (F12)"));
    connect(mActionPause, &QAction::triggered, this, &MainWindow::onPause);

    mActionStepInto = new QAction(DIcon("arrow-step-into"), tr("Step &Into"), this);
    mActionStepInto->setShortcut(ConfigShortcut("DebugStepInto"));
    mActionStepInto->setToolTip(tr("Step Into (F7)"));
    connect(mActionStepInto, &QAction::triggered, this, &MainWindow::onStepInto);

    mActionStepOver = new QAction(DIcon("arrow-step-over"), tr("Step &Over"), this);
    mActionStepOver->setShortcut(ConfigShortcut("DebugStepOver"));
    mActionStepOver->setToolTip(tr("Step Over (F8)"));
    connect(mActionStepOver, &QAction::triggered, this, &MainWindow::onStepOver);

    mActionToggleBp = new QAction(DIcon("breakpoint"), tr("Toggle &Breakpoint"), this);
    mActionToggleBp->setShortcut(Qt::Key_F2);
    mActionToggleBp->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(mActionToggleBp, &QAction::triggered, this, &MainWindow::onToggleBreakpoint);

    mActionGotoExpression = new QAction(DIcon("geolocation-goto"), tr("&Go to Expression..."), this);
    mActionGotoExpression->setShortcut(ConfigShortcut("ActionGotoExpression"));
    mActionGotoExpression->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(mActionGotoExpression, &QAction::triggered, this, &MainWindow::onGotoExpression);

    mActionGotoOrigin = new QAction(DIcon("cbp"), tr("Go to &Origin (RIP)"), this);
    mActionGotoOrigin->setShortcut(ConfigShortcut("ActionGotoOrigin"));
    mActionGotoOrigin->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(mActionGotoOrigin, &QAction::triggered, this, &MainWindow::onGotoOrigin);
}

void MainWindow::setupMenus()
{
    const auto menuFile = menuBar()->addMenu(tr("&File"));
    menuFile->addAction(mActionOpen);
    menuFile->addAction(mActionAttach);
    menuFile->addAction(mActionDetach);
    menuFile->addSeparator();
    menuFile->addAction(tr("E&xit"), this, &QWidget::close);

    const auto menuView = menuBar()->addMenu(tr("&View"));
    const auto actionCpu = menuView->addAction(DIcon("processor-cpu"), tr("&CPU"), this, [this]
    {
        mTabWidget->setCurrentWidget(mCpuTab);
    });
    actionCpu->setShortcut(ConfigShortcut("ViewCpu"));
    const auto actionLog = menuView->addAction(DIcon("log"), tr("&Log"), this, [this]
    {
        mTabWidget->setCurrentWidget(mLog);
    });
    actionLog->setShortcut(ConfigShortcut("ViewLog"));
    const auto actionBreakpoints = menuView->addAction(DIcon("breakpoint"), tr("&Breakpoints"), this, [this]
    {
        mTabWidget->setCurrentWidget(mBreakpointsView);
    });
    actionBreakpoints->setShortcut(ConfigShortcut("ViewBreakpoints"));
    const auto actionMemoryMap = menuView->addAction(DIcon("memory-map"), tr("&Memory Map"), this, [this]
    {
        mTabWidget->setCurrentWidget(mMemoryMapView);
    });
    actionMemoryMap->setShortcut(ConfigShortcut("ViewMemoryMap"));
    const auto actionSymbols = menuView->addAction(DIcon("pdb"), tr("&Symbols"), this, [this]
    {
        mTabWidget->setCurrentWidget(mSymbolView);
        mSymbolView->focusModuleList();
    });
    actionSymbols->setShortcut(ConfigShortcut("ViewModules"));
    const auto actionThreads = menuView->addAction(DIcon("arrow-threads"), tr("&Threads"), this, [this]
    {
        mTabWidget->setCurrentWidget(mThreadView);
    });
    actionThreads->setShortcut(ConfigShortcut("ViewThreads"));

    const auto menuDebug = menuBar()->addMenu(tr("&Debug"));
    menuDebug->addAction(mActionRun);
    menuDebug->addAction(mActionPause);
    menuDebug->addAction(mActionRestart);
    menuDebug->addAction(mActionClose);
    menuDebug->addSeparator();
    menuDebug->addAction(mActionStepInto);
    menuDebug->addAction(mActionStepOver);
    menuDebug->addSeparator();
    menuDebug->addAction(mActionToggleBp);
    mCpuTab->addAction(mActionToggleBp);
    mCpuTab->addAction(mActionGotoExpression);
    mDisassembly->addAction(mActionGotoOrigin);

    const auto menuOptions = menuBar()->addMenu(tr("&Options"));
    const auto actionPreferences = menuOptions->addAction(DIcon("settings"), tr("&Preferences"), this, &MainWindow::onPreferences);
    actionPreferences->setShortcut(ConfigShortcut("OptionsPreferences"));

    const auto menuHelp = menuBar()->addMenu(tr("&Help"));
    const auto actionAbout = menuHelp->addAction(DIcon("information"), tr("&About"), this, &MainWindow::onAbout);
    actionAbout->setShortcut(ConfigShortcut("HelpAbout"));
    menuHelp->addAction(DIcon("bug"), tr("&Release Notes"), this, &MainWindow::onReleaseNotes);
    menuHelp->addAction(QApplication::style()->standardIcon(QStyle::SP_TitleBarMenuButton),
                        tr("About &Qt"), this, [this] { QMessageBox::aboutQt(this); });
}

void MainWindow::setupToolBar()
{
    const auto toolBar = new QToolBar(tr("Main Toolbar"), this);
    toolBar->setMovable(false);
    toolBar->setIconSize(QSize(16, 16));
    toolBar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    addToolBar(toolBar);

    toolBar->addAction(mActionOpen);
    toolBar->addAction(mActionRestart);
    toolBar->addAction(mActionClose);
    toolBar->addSeparator();
    toolBar->addAction(mActionRun);
    toolBar->addAction(mActionPause);
    toolBar->addSeparator();
    toolBar->addAction(mActionStepInto);
    toolBar->addAction(mActionStepOver);
}

void MainWindow::setupTabs()
{
    mTabWidget = new QTabWidget(this);
    mTabWidget->setDocumentMode(true);
    setCentralWidget(mTabWidget);

    mCpuTab = createCpuTab();
    mTabWidget->addTab(mCpuTab, DIcon("processor-cpu"), tr("CPU"));

    mLog = new QTextBrowser(this);
    mLog->setAccessibleName(tr("Log"));
    mLog->setFont(ConfigFont("Log"));
    mTabWidget->addTab(mLog, DIcon("log"), tr("Log"));

    mBreakpointsView = new BreakpointsView(&gArch, mAdapter, this);
    mBreakpointsView->setAccessibleName(tr("Breakpoints"));
    mTabWidget->addTab(mBreakpointsView, DIcon("breakpoint"), tr("Breakpoints"));
    connect(mBreakpointsView, &BreakpointsView::followDisasmRequested, this, [this](const duint address)
    {
        mDisassembly->gotoAddress(address);
        showInCpu(mDisassembly);
    });
    mMemoryMapView = new MemoryMapView(mAdapter, this);
    mMemoryMapView->setAccessibleName(tr("Memory Map"));
    mTabWidget->addTab(mMemoryMapView, DIcon("memory-map"), tr("Memory Map"));
    connect(mMemoryMapView, &MemoryMapView::followDisasmRequested, this, [this](const duint address)
    {
        mDisassembly->gotoAddress(address);
        showInCpu(mDisassembly);
    });
    connect(mStack, &CPUStack::followMemoryMapRequested, this, [this](const duint address)
    {
        mTabWidget->setCurrentWidget(mMemoryMapView);
        mMemoryMapView->selectAddress(address);
    });
    connect(mMemoryMapView, &MemoryMapView::followDumpRequested, this, [this](const duint address)
    {
        mHexDump->printDumpAt(address);
        showInCpu(mHexDump);
    });
    mSymbolView = new SymbolView(&gArch, mAdapter, this);
    mSymbolView->setAccessibleName(tr("Symbols"));
    mTabWidget->addTab(mSymbolView, DIcon("pdb"), tr("Symbols"));
    connect(mSymbolView, &SymbolView::followDisasmRequested, this, [this](const duint address)
    {
        mDisassembly->gotoAddress(address);
        showInCpu(mDisassembly);
    });
    connect(mSymbolView, &SymbolView::followDumpRequested, this, [this](const duint address)
    {
        mHexDump->printDumpAt(address);
        showInCpu(mHexDump);
    });
    connect(mSymbolView, &SymbolView::followMemoryMapRequested, this, [this](const duint address)
    {
        mTabWidget->setCurrentWidget(mMemoryMapView);
        mMemoryMapView->selectAddress(address);
    });
    mThreadView = new ThreadView(mAdapter, this);
    mThreadView->setAccessibleName(tr("Threads"));
    mTabWidget->addTab(mThreadView, DIcon("arrow-threads"), tr("Threads"));

    onLogMessage("[x64dbg] Ready. Open an ELF binary to begin debugging.");
}

QWidget* MainWindow::createCpuTab()
{
    const auto memPage = new MemoryPage(0, 0, this);
    mDisassembly = new Disassembly(&gArch, false, this);
    mDisassembly->setAccessibleName(tr("Disassembly"));
    mHexDump = new HexDump(&gArch, this, memPage);
    mHexDump->setAccessibleName(tr("Dump"));
    mStack = new CPUStack(&gArch, mAdapter, this);
    mStack->setAccessibleName(tr("Stack"));
    mRegisters = new RegistersView(this);

    {
        const int charwidth = mHexDump->getCharWidth();
        HexDump::ColumnDescriptor wColDesc;
        HexDump::DataDescriptor dDesc{};

        wColDesc.isData = true;
        wColDesc.itemCount = 16;
        wColDesc.separator = 4;
        dDesc.itemSize = HexDump::Byte;
        dDesc.byteMode = HexDump::HexByte;
        wColDesc.data = dDesc;
        mHexDump->appendResetDescriptor(8 + charwidth * 47, tr("Hex"), false, wColDesc);

        wColDesc.isData = true;
        wColDesc.itemCount = 16;
        wColDesc.separator = 0;
        dDesc.itemSize = HexDump::Byte;
        dDesc.byteMode = HexDump::AsciiByte;
        wColDesc.data = dDesc;
        mHexDump->appendDescriptor(8 + charwidth * 16, tr("ASCII"), false, wColDesc);

        wColDesc.isData = false;
        wColDesc.itemCount = 0;
        wColDesc.separator = 0;
        wColDesc.data = dDesc;
        mHexDump->appendDescriptor(0, "", false, wColDesc);
    }

    mDisassembly->setMinimumHeight(0);
    mHexDump->setMinimumHeight(0);
    mStack->setMinimumHeight(0);

    const auto topSplitter = new QSplitter(Qt::Horizontal);
    topSplitter->addWidget(mDisassembly);
    topSplitter->addWidget(mRegisters);
    topSplitter->setStretchFactor(0, 70);
    topSplitter->setStretchFactor(1, 30);

    const auto bottomSplitter = new QSplitter(Qt::Horizontal);
    bottomSplitter->addWidget(mHexDump);
    bottomSplitter->addWidget(mStack);
    bottomSplitter->setStretchFactor(0, 60);
    bottomSplitter->setStretchFactor(1, 40);

    const auto mainSplitter = new QSplitter(Qt::Vertical);
    mainSplitter->addWidget(topSplitter);
    mainSplitter->addWidget(bottomSplitter);
    mainSplitter->setStretchFactor(0, 55);
    mainSplitter->setStretchFactor(1, 45);
    mainSplitter->setChildrenCollapsible(false);

    connect(mStack, &CPUStack::followDisasmRequested,
            mDisassembly, &Disassembly::gotoAddress);

    return mainSplitter;
}

void MainWindow::startDebugSession(const bool attached, std::function<bool()> init)
{
    if(!mAdapter->loadEngine())
    {
        mSessionTitle.clear();
        mRunning = false;
        Bridge::getBridge()->setDebugState(stopped);
        updateWindowTitle();
        updateSessionActions();
        return;
    }

    DbgSetMemoryProvider(mAdapter);

    mSessionStartPending = true;
    mAttachedSession = attached;
    mRunning = true;
    Bridge::getBridge()->setDebugState(running);
    mSessionCancelled = std::make_shared<std::atomic<bool>>(false);

    // Init/Attach and Start must run on the same thread (ptrace tracer affinity).
    mDebugThread = QThread::create([adapter = mAdapter, cancelled = mSessionCancelled, init = std::move(init)]()
    {
        if(init() && !cancelled->load())
            adapter->start();
        // A loop that never reached a session fires no terminal event, so nothing
        // else takes the memory provider back down.
        DbgSetMemoryProvider(nullptr);
    });
    const QPointer<QThread> thread(mDebugThread);
    connect(mDebugThread, &QThread::finished, this, [this, thread] { onDebugThreadFinished(thread); });
    updateWindowTitle();
    updateSessionActions();
    mDebugThread->start();
}

void MainWindow::launchTarget(const QString & path, const QStringList & args)
{
    mLastTargetPath = path;
    mLastTargetArgs = args;
    mSessionTitle = QFileInfo(path).fileName();
    if(args.isEmpty())
        onLogMessage(QString("[x64dbg] Launching: %1").arg(path));
    else
        onLogMessage(QString("[x64dbg] Launching: %1 %2").arg(path, args.join(' ')));

    const QByteArray pathBytes = path.toUtf8();
    startDebugSession(false, [adapter = mAdapter, pathBytes, args]()
    {
        if(adapter->launch(pathBytes.constData(), args))
            return true;
        emit adapter->logMessage("[x64dbg] Failed to launch process");
        return false;
    });
}

void MainWindow::openTarget(const QString & path, const QStringList & args)
{
    if(path.isEmpty() || !endCurrentSession() || !canStartSession())
        return;

    launchTarget(path, args);
}

void MainWindow::onOpen()
{
    const auto path = QFileDialog::getOpenFileName(this, tr("Open ELF Binary"), QString(), tr("All Files (*)"));
    openTarget(path);
}

void MainWindow::onRestart()
{
    if(mLastTargetPath.isEmpty() || !canStartSession())
        return;

    if(mDebugThread)
        stopDebugThread();
    if(!canStartSession())
        return;

    launchTarget(mLastTargetPath, mLastTargetArgs);
}

void MainWindow::onClose()
{
    if(!mDebugThread)
        return;

    if(mAttachedSession)
    {
        endCurrentSession();
        return;
    }
    stopDebugThread();
    statusBar()->showMessage(tr("Stopped"));
}

void MainWindow::onAttach()
{
    AttachDialog dialog(this);
    if(dialog.exec() != QDialog::Accepted || dialog.selectedPid() <= 0)
        return;

    const pid_t pid = dialog.selectedPid();
    if(!endCurrentSession() || !canStartSession())
        return;

    mLastTargetPath.clear();
    mLastTargetArgs.clear();
    mSessionTitle = tr("PID %1").arg(pid);
    startDebugSession(true, [adapter = mAdapter, pid]()
    {
        return adapter->attach(pid);
    });
}

void MainWindow::onDetach()
{
    if(!mDebugThread || !mAdapter->isActive())
    {
        onLogMessage(QString("[x64dbg] %1").arg(tr("Not debugging anything")));
        return;
    }
    detachDebugThread();
}

void MainWindow::onPreferences()
{
    SettingsDialog dialog(mAdapter, mSettingsPath, this);
    dialog.exec();
}

void MainWindow::onContinue()
{
    if(!mDebugThread && !mLastTargetPath.isEmpty())
    {
        onRestart();
        return;
    }
    if(mAdapter && mAdapter->isActive() && mAdapter->isPaused())
    {
        if(!mAdapter->run())
            return;
        onLogMessage("[x64dbg] Resuming...");
        mRunning = true;
        Bridge::getBridge()->setDebugState(running);
        mDisassembly->reloadData();
        statusBar()->showMessage(tr("Running"));
        updateSessionActions();
    }
}

void MainWindow::onProcessCreated(const duint entryPoint)
{
    mSessionStartPending = false;
    onLogMessage(QString("[x64dbg] Process attached, entry: 0x%1").arg(entryPoint, 0, 16));
    mHexDump->printDumpAt(entryPoint);
    updateSessionActions();
}

void MainWindow::onProcessExited(const int exitCode)
{
    if(exitCode < 0)
    {
        statusBar()->showMessage(tr("Process terminated by signal %1").arg(linuxSignalName(-exitCode)));
        return;
    }
    statusBar()->showMessage(tr("Process exited with code %1").arg(exitCode));
}

void MainWindow::onProcessDetached()
{
    statusBar()->showMessage(tr("Detached"));
}

void MainWindow::onSessionEnded()
{
    mSessionStartPending = false;
    mAttachedSession = false;
    DbgSetMemoryProvider(nullptr);
    clearDebuggeeViews();
}

void MainWindow::clearDebuggeeViews()
{
    mRunning = false;
    mSessionTitle.clear();
    Bridge::getBridge()->setDebugState(stopped);
    constexpr REGDUMP emptyDump{};
    mRegisters->setRegisters(&emptyDump);
    mStack->onSessionEnded();
    mBreakpointsView->onSessionEnded();
    mThreadView->onSessionEnded();
    mMemoryMapView->onSessionEnded();
    mSymbolView->onSessionEnded();
    updateWindowTitle();
    updateSessionActions();
}

void MainWindow::updateWindowTitle()
{
    if(mSessionTitle.isEmpty())
        setWindowTitle(QStringLiteral("x64dbg"));
    else
        setWindowTitle(QStringLiteral("x64dbg - %1").arg(mSessionTitle));
}

void MainWindow::updateSessionActions()
{
    const bool hasSession = (mDebugThread != nullptr);
    const bool active = hasSession && mAdapter && mAdapter->isActive();
    const bool paused = active && !mRunning;
    const bool running = active && mRunning;
    const bool canRestart = !mLastTargetPath.isEmpty() && !mRetiringThread;

    mActionRestart->setEnabled(canRestart);
    mActionClose->setEnabled(hasSession);
    mActionDetach->setEnabled(active);
    mActionRun->setEnabled(paused || (!hasSession && canRestart));
    mActionPause->setEnabled(running);
    mActionStepInto->setEnabled(paused);
    mActionStepOver->setEnabled(paused);
    mActionToggleBp->setEnabled(active);
    mActionGotoExpression->setEnabled(active);
    mActionGotoOrigin->setEnabled(active);
}

void MainWindow::onEngineError(const QString & error)
{
    if(!mSessionStartPending)
        return;
    mSessionStartPending = false;
    QMessageBox::warning(this, tr("Cannot start debugging"), error);
}

void MainWindow::onLogMessage(const QString & msg)
{
    QTextCursor cursor = mLog->textCursor();
    cursor.movePosition(QTextCursor::End);
    if(!mLog->document()->isEmpty())
        cursor.insertBlock();
    cursor.insertText(msg);
    mLog->setTextCursor(cursor);
    mLog->ensureCursorVisible();
}

void MainWindow::onPause()
{
    if(mAdapter && mAdapter->isActive())
        mAdapter->pause();
}

void MainWindow::onStepInto()
{
    if(mAdapter && mAdapter->isActive() && mAdapter->isPaused())
    {
        if(!mAdapter->stepInto())
            return;
        mRunning = true;
        Bridge::getBridge()->setDebugState(running);
        mDisassembly->reloadData();
        statusBar()->showMessage(tr("Running"));
        updateSessionActions();
    }
}

void MainWindow::onStepOver()
{
    if(mAdapter && mAdapter->isActive() && mAdapter->isPaused())
    {
        if(!mAdapter->stepOver())
            return;
        mRunning = true;
        Bridge::getBridge()->setDebugState(running);
        mDisassembly->reloadData();
        statusBar()->showMessage(tr("Running"));
        updateSessionActions();
    }
}

void MainWindow::onToggleBreakpoint()
{
    if(!mAdapter || !mAdapter->isActive())
        return;

    const duint addr = mDisassembly->rvaToVa(mDisassembly->getInitialSelection());
    if(!mAdapter->toggleBreakpoint(addr))
        onLogMessage(QString("[x64dbg] Failed to toggle breakpoint at 0x%1").arg(addr, 0, 16));
}

void MainWindow::onGotoExpression()
{
    if(!mAdapter || !mAdapter->isActive())
        return;

    QWidget* focused = focusWidget();
    const bool targetDump = focused && (focused == mHexDump || mHexDump->isAncestorOf(focused));
    const bool targetStack = focused && (focused == mStack || mStack->isAncestorOf(focused));

    if(!mGotoDialog)
        mGotoDialog = new GotoDialog(this);

    duint initialVa = 0;
    if(targetDump)
    {
        mGotoDialog->setWindowTitle(tr("Enter expression to follow in Dump..."));
        initialVa = mHexDump->rvaToVa(mHexDump->getInitialSelection());
    }
    else if(targetStack)
    {
        mGotoDialog->setWindowTitle(tr("Enter expression to follow in Stack..."));
        initialVa = mStack->rvaToVa(mStack->getInitialSelection());
    }
    else
    {
        mGotoDialog->setWindowTitle(tr("Enter expression to follow..."));
        initialVa = mDisassembly->rvaToVa(mDisassembly->getInitialSelection());
    }
    if(initialVa != 0)
        mGotoDialog->setInitialExpression(ToPtrString(initialVa));

    if(mGotoDialog->exec() != QDialog::Accepted || !mAdapter->isActive())
        return;

    const duint addr = mGotoDialog->address();
    if(targetDump)
    {
        mHexDump->printDumpAt(addr);
        showInCpu(mHexDump);
    }
    else if(targetStack)
    {
        mStack->printDumpAt(addr);
        showInCpu(mStack);
    }
    else
    {
        mDisassembly->gotoAddress(addr);
        showInCpu(mDisassembly);
    }
}

void MainWindow::onGotoOrigin()
{
    if(!mAdapter || !mAdapter->isActive())
        return;

    duint rip = 0;
    if(!mAdapter->readRegister("rip", rip) || rip == 0)
        return;

    mDisassembly->gotoAddress(rip);
    showInCpu(mDisassembly);
}

void MainWindow::onReleaseNotes()
{
    duint cutoffEpoch = 0;
    BridgeSettingGetUint("Gui", "ReleaseNotesPrevEpoch", &cutoffEpoch);
    showReleaseNotes(cutoffEpoch, true);
}

bool MainWindow::showReleaseNotes(const duint cutoffEpoch, const bool showMissingError)
{
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates =
    {
        QStringLiteral("%1/../release-notes.md").arg(appDir),
        QStringLiteral("%1/../share/x64dbg/release-notes.md").arg(appDir),
        QStringLiteral("%1/release-notes.md").arg(appDir),
    };

    QFile file;
    for(const QString & path : candidates)
    {
        file.setFileName(path);
        if(file.open(QIODevice::ReadOnly))
            break;
    }
    if(!file.isOpen())
    {
        if(showMissingError)
        {
            SimpleErrorBox(
                this,
                tr("Error"),
                tr("Release notes are not available, see <a href=\"%1\">%2</a> for the latest updates.")
                .arg(QStringLiteral("https://update.x64dbg.com"), QStringLiteral("update.x64dbg.com"))
            );
        }
        return false;
    }

    QString markdown = QString::fromUtf8(file.readAll());
    file.close();

    if(cutoffEpoch != 0)
    {
        static const QRegularExpression re(QStringLiteral(R"(<!-- *(\d\d\d\d.\d\d.\d\d) *-->)"));
        auto it = re.globalMatch(markdown);
        bool seenCutoff = false;
        while(it.hasNext())
        {
            const QRegularExpressionMatch match = it.next();
            const QDate matchDate = QDate::fromString(match.captured(1), QStringLiteral("yyyy.MM.dd"));
            const qint64 matchEpoch = matchDate.isValid() ? utcStartOfDayEpoch(matchDate) : 0;
            if(matchEpoch > 0 && static_cast<duint>(matchEpoch) <= cutoffEpoch && seenCutoff)
            {
                markdown = markdown.left(match.capturedStart(0));
                break;
            }
            seenCutoff = true;
        }
    }

    ReleaseNotesDialog dialog({}, this);
    const int titleBarHeight = frameGeometry().height() - geometry().height();
    QPoint position = frameGeometry().center() - dialog.frameGeometry().center();
    position.setY(position.y() - titleBarHeight / 2);
    dialog.move(position);
    dialog.setMarkdown(markdown, QStringLiteral("https://github.com/x64dbg/x64dbg/issues/"));
    dialog.setWindowIcon(DIcon("bug"));
    dialog.exec();
    return true;
}

void MainWindow::onAbout()
{
    const QString version = ToDateString(GetCompileDate()) + QStringLiteral(", " __TIME__);
    const QString body = tr(
                             "<p><b>Website:</b><br><a href=\"https://x64dbg.com\">https://x64dbg.com</a></p>"
                             "<p><b>Version:</b><br>%1</p>"
                             "<p><b>Icons:</b><br>"
                             "<a href=\"https://p.yusukekamiyamane.com\">Yusuke Kamiyamane</a><br>"
                             "<a href=\"https://github.com/mrfearless\">mrfearless</a></p>")
                         .arg(version.toHtmlEscaped());

    QMessageBox box(this);
    box.setWindowTitle(tr("About x64dbg"));
    box.setWindowIcon(DIcon("information"));
    box.setIconPixmap(DIcon("bug").pixmap(128, 128));
    box.setTextFormat(Qt::RichText);
    box.setTextInteractionFlags(Qt::TextBrowserInteraction);
    box.setText(body);
    box.setStandardButtons(QMessageBox::Ok);
    box.exec();
}

void MainWindow::showInCpu(QWidget* focus)
{
    mTabWidget->setCurrentWidget(mCpuTab);
    focus->setFocus();
}

void MainWindow::onSymbolsUpdated()
{
    if(!mAdapter || !mAdapter->isActive())
        return;

    mDisassembly->reloadData();
    mHexDump->reloadData();
    mStack->onSymbolsUpdated();
    mRegisters->reload();
    mBreakpointsView->refreshDisassembly();
    mSymbolView->onSymbolsUpdated();
    if(mGotoDialog && mGotoDialog->isVisible())
        mGotoDialog->refresh();
}

void MainWindow::onStopped(const duint rip, const QString & reason)
{
    if(!mAdapter || !mAdapter->isActive())
        return;

    mRunning = false;
    Bridge::getBridge()->setDebugState(paused, rip);
    const bool hadBase = mDisassembly->getBase() != 0;
    mDisassembly->disassembleAtSlot(rip, rip);
    if(hadBase)
        mDisassembly->gotoAddress(rip);
    else
        mDisassembly->reloadData();
    statusBar()->showMessage(QString("%1 - 0x%2").arg(reason).arg(rip, 0, 16));
    mTabWidget->setCurrentWidget(mCpuTab);
    mSymbolView->onSymbolsUpdated();
    updateSessionActions();
}
