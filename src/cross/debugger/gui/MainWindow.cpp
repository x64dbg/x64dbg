#include "gui/MainWindow.h"

#include <Memory/MemoryPage.h>
#include <MiscUtil.h>
#include <QCheckBox>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QLabel>
#include <QMenuBar>
#include <QMessageBox>
#include <QSplitter>
#include <QStatusBar>
#include <QThread>
#include <QToolBar>

#include "core/LinuxArchitecture.h"
#include "core/SettingsStore.h"
#include "core/SignalInfo.h"
#include "gui/AttachDialog.h"
#include "gui/BreakpointsView.h"
#include "gui/CPUStack.h"
#include "gui/MemoryMapView.h"
#include "gui/SettingsDialog.h"
#include "gui/ThreadView.h"

namespace
{
    constexpr int kDetachWaitMs = 10000;
    constexpr int kRequestRetryMs = 10;

    LinuxArchitecture gArch;
}

MainWindow::MainWindow(const QString & settingsPath, QWidget* parent)
    : QMainWindow(parent),
      mSettingsPath(settingsPath.isEmpty() ? SettingsStore::defaultFilePath() : settingsPath)
{
    setWindowTitle("x64dbg");
    setWindowIcon(DIcon("bug"));
    resize(1200, 800);

    mAdapter = new DbgAdapter(this);

    setupToolBar();
    setupTabs();

    connect(mAdapter, &DbgAdapter::processCreated, this, &MainWindow::onProcessCreated, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::processExited, this, &MainWindow::onProcessExited, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::processDetached, this, &MainWindow::onProcessDetached, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::sessionEnded, this, &MainWindow::onSessionEnded, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::registersUpdated, this, [this](const REGDUMP & dump)
    {
        mRegisters->setRegisters(&dump);
    }, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::logMessage, this, &MainWindow::onLogMessage, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::errorMessage, this, &MainWindow::onEngineError, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::stopped, this, &MainWindow::onStopped, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::breakpointsChanged, mDisassembly, &Disassembly::reloadData, Qt::QueuedConnection);

    const auto menuFile = menuBar()->addMenu(tr("&File"));
    const auto actionOpen = menuFile->addAction(tr("&Open..."), this, &MainWindow::onOpen);
    actionOpen->setShortcut(QKeySequence::Open);
    const auto actionAttach = menuFile->addAction(DIcon("attach"), tr("&Attach..."), this, &MainWindow::onAttach);
    actionAttach->setShortcut(ConfigShortcut("FileAttach"));
    const auto actionDetach = menuFile->addAction(DIcon("detach"), tr("&Detach"), this, &MainWindow::onDetach);
    actionDetach->setShortcut(ConfigShortcut("FileDetach"));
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
    const auto actionThreads = menuView->addAction(DIcon("arrow-threads"), tr("&Threads"), this, [this]
    {
        mTabWidget->setCurrentWidget(mThreadView);
    });
    actionThreads->setShortcut(ConfigShortcut("ViewThreads"));

    const auto menuDebug = menuBar()->addMenu(tr("&Debug"));
    const auto actionRun = menuDebug->addAction(tr("&Run"), this, &MainWindow::onContinue);
    actionRun->setShortcut(Qt::Key_F9);

    menuDebug->addSeparator();
    const auto actionBp = menuDebug->addAction(tr("Toggle &Breakpoint"), this, &MainWindow::onToggleBreakpoint);
    actionBp->setShortcut(Qt::Key_F2);
    actionBp->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    mCpuTab->addAction(actionBp);

    const auto menuOptions = menuBar()->addMenu(tr("&Options"));
    const auto actionPreferences = menuOptions->addAction(DIcon("settings"), tr("&Preferences"), this, &MainWindow::onPreferences);
    actionPreferences->setShortcut(ConfigShortcut("OptionsPreferences"));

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
    QCoreApplication::sendPostedEvents(mThreadView, QEvent::MetaCall);

    DbgSetMemoryProvider(nullptr);
    clearDebuggeeViews();
}

void MainWindow::retireThread(const QPointer<QThread> & thread)
{
    if(!thread || thread != mRetiringThread)
        return;
    mRetiringThread = nullptr;
    thread->deleteLater();
}

void MainWindow::setupToolBar()
{
    const auto toolBar = new QToolBar(tr("Main Toolbar"), this);
    toolBar->setMovable(false);
    toolBar->setIconSize(QSize(16, 16));
    toolBar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    addToolBar(toolBar);

    const auto actionOpen = toolBar->addAction(DIcon("folder-horizontal-open"), QString(), this, &MainWindow::onOpen);
    actionOpen->setToolTip(tr("Open (Ctrl+O)"));

    const auto actionRestart = toolBar->addAction(DIcon("arrow-restart"), QString());
    actionRestart->setToolTip(tr("Restart"));
    actionRestart->setEnabled(false);

    const auto actionClose = toolBar->addAction(DIcon("control-stop"), QString());
    actionClose->setToolTip(tr("Close"));
    actionClose->setEnabled(false);

    toolBar->addSeparator();

    const auto actionRun = toolBar->addAction(DIcon("arrow-run"), QString(), this, &MainWindow::onContinue);
    actionRun->setToolTip(tr("Run (F9)"));

    const auto actionPause = toolBar->addAction(DIcon("control-pause"), QString(), this, &MainWindow::onPause);
    actionPause->setToolTip(tr("Pause"));

    toolBar->addSeparator();

    const auto actionStepInto = toolBar->addAction(DIcon("arrow-step-into"), QString(), this, &MainWindow::onStepInto);
    actionStepInto->setToolTip(tr("Step Into (F7)"));
    actionStepInto->setShortcut(Qt::Key_F7);

    const auto actionStepOver = toolBar->addAction(DIcon("arrow-step-over"), QString(), this, &MainWindow::onStepOver);
    actionStepOver->setToolTip(tr("Step Over (F8)"));
    actionStepOver->setShortcut(Qt::Key_F8);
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

    auto makePlaceholder = [this](const QString & text)
    {
        const auto label = new QLabel(text, this);
        label->setAlignment(Qt::AlignCenter);
        label->setFont(ConfigFont("Log"));
        return label;
    };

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
    mTabWidget->addTab(makePlaceholder(tr("Call stack view - not yet implemented")), DIcon("callstack"), tr("Call Stack"));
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
        return;

    DbgSetMemoryProvider(mAdapter);

    mSessionStartPending = true;
    mAttachedSession = attached;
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
    mDebugThread->start();
}

void MainWindow::onOpen()
{
    const auto path = QFileDialog::getOpenFileName(this, tr("Open ELF Binary"), QString(), tr("All Files (*)"));
    if(path.isEmpty() || !endCurrentSession() || !canStartSession())
        return;

    onLogMessage(QString("[x64dbg] Launching: %1").arg(path));
    const QByteArray pathBytes = path.toUtf8();
    startDebugSession(false, [adapter = mAdapter, pathBytes]()
    {
        if(adapter->launch(pathBytes.constData()))
            return true;
        emit adapter->logMessage("[x64dbg] Failed to launch process");
        return false;
    });
}

void MainWindow::onAttach()
{
    AttachDialog dialog(this);
    if(dialog.exec() != QDialog::Accepted || dialog.selectedPid() <= 0)
        return;

    const pid_t pid = dialog.selectedPid();
    if(!endCurrentSession() || !canStartSession())
        return;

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
    if(mAdapter && mAdapter->isActive() && mAdapter->isPaused())
    {
        onLogMessage("[x64dbg] Resuming...");
        mAdapter->run();
        statusBar()->showMessage(tr("Running"));
    }
}

void MainWindow::onProcessCreated(const duint entryPoint)
{
    mSessionStartPending = false;
    onLogMessage(QString("[x64dbg] Process attached, entry: 0x%1").arg(entryPoint, 0, 16));
    mHexDump->printDumpAt(entryPoint);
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
    mDisassembly->reloadData();
    mHexDump->reloadData();
    constexpr REGDUMP emptyDump{};
    mRegisters->setRegisters(&emptyDump);
    mStack->onSessionEnded();
    mBreakpointsView->onSessionEnded();
    mThreadView->onSessionEnded();
    mMemoryMapView->onSessionEnded();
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
    mLog->append(msg);
}

void MainWindow::onPause()
{
    if(mAdapter && mAdapter->isActive())
        mAdapter->pause();
}

void MainWindow::onStepInto()
{
    if(mAdapter && mAdapter->isActive())
        mAdapter->stepInto();
}

void MainWindow::onStepOver()
{
    if(mAdapter && mAdapter->isActive())
        mAdapter->stepOver();
}

void MainWindow::onToggleBreakpoint()
{
    if(!mAdapter || !mAdapter->isActive())
        return;

    const duint addr = mDisassembly->rvaToVa(mDisassembly->getInitialSelection());
    if(!mAdapter->toggleBreakpoint(addr))
        onLogMessage(QString("[x64dbg] Failed to toggle breakpoint at 0x%1").arg(addr, 0, 16));
    mDisassembly->reloadData();
}

void MainWindow::showInCpu(QWidget* focus)
{
    mTabWidget->setCurrentWidget(mCpuTab);
    focus->setFocus();
}

void MainWindow::onStopped(const duint rip, const QString & reason)
{
    mDisassembly->gotoAddress(rip);
    mDisassembly->reloadData();
    statusBar()->showMessage(QString("%1 - 0x%2").arg(reason).arg(rip, 0, 16));
    mTabWidget->setCurrentWidget(mCpuTab);
}
