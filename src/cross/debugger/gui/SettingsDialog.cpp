#include "gui/SettingsDialog.h"

#include "core/DbgAdapter.h"
#include <Bridge.h>
#include <Configuration.h>
#include <MiscUtil.h>
#include <QAbstractButton>
#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

namespace
{
    int signalForRow(const int row)
    {
        return row + 1;
    }

    int rowForSignal(const int signal)
    {
        return signal - 1;
    }

    void saveBoolSetting(const char* section, const char* key, const bool value, bool & changed)
    {
        if(ConfigBool(section, key) == value)
            return;
        Config()->setBool(section, key, value);
        BridgeSettingSetUint(section, key, value ? 1 : 0);
        changed = true;
    }

    void saveUintSetting(const char* section, const char* key, const duint value, bool & changed)
    {
        if(ConfigUint(section, key) == value)
            return;
        Config()->setUint(section, key, value);
        BridgeSettingSetUint(section, key, value);
        changed = true;
    }
}

SettingsDialog::SettingsDialog(DbgAdapter* adapter, QString settingsPath, QWidget* parent)
    : QDialog(parent),
      mAdapter(adapter),
      mSettingsPath(std::move(settingsPath))
{
    setWindowTitle(tr("Preferences"));
    setWindowIcon(DIcon("settings"));
    setModal(true);
    resize(760, 540);

    const auto tabs = new QTabWidget(this);
    tabs->addTab(createSignalsTab(), tr("Signals"));
    tabs->addTab(createDisassemblerTab(), tr("Disassembler"));
    tabs->addTab(createGeneralTab(), tr("General"));

    const auto buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Apply | QDialogButtonBox::Cancel, this);
    for(QAbstractButton* btn : buttons->buttons())
    {
        if(auto* push = qobject_cast<QPushButton*>(btn))
        {
            push->setAutoDefault(false);
            push->setDefault(false);
        }
    }
    connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::onAccept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    mApplyButton = buttons->button(QDialogButtonBox::Apply);
    if(mApplyButton)
        connect(mApplyButton, &QPushButton::clicked, this, &SettingsDialog::onApply);

    const auto mainLayout = new QVBoxLayout(this);
    mainLayout->addWidget(tabs);
    mainLayout->addWidget(buttons);

    if(mAdapter)
    {
        connect(mAdapter, &DbgAdapter::stopped, this, &SettingsDialog::updateLastSignalButton, Qt::QueuedConnection);
        connect(mAdapter, &DbgAdapter::sessionEnded, this, &SettingsDialog::updateLastSignalButton, Qt::QueuedConnection);
    }

    loadSettings();
    Config()->loadWindowGeometry(this);
}

SettingsDialog::~SettingsDialog()
{
    Config()->saveWindowGeometry(this);
}

QWidget* SettingsDialog::createSignalsTab()
{
    const auto tab = new QWidget(this);

    mSignalSearch = new QLineEdit(tab);
    mSignalSearch->setPlaceholderText(tr("Filter by number, name, or description..."));
    mSignalSearch->setClearButtonEnabled(true);
    connect(mSignalSearch, &QLineEdit::textChanged, this, &SettingsDialog::applySignalTableFilter);
    connect(mSignalSearch, &QLineEdit::returnPressed, this, &SettingsDialog::onSignalSearchReturnPressed);

    mModifiedOnly = new QCheckBox(tr("Modified only"), tab);
    connect(mModifiedOnly, &QCheckBox::toggled, this, &SettingsDialog::applySignalTableFilter);

    mLastSignalButton = new QPushButton(tr("Last signal"), tab);
    connect(mLastSignalButton, &QPushButton::clicked, this, &SettingsDialog::onSelectLastSignal);
    updateLastSignalButton();

    mResetSignalsButton = new QPushButton(tr("Reset defaults"), tab);
    connect(mResetSignalsButton, &QPushButton::clicked, this, &SettingsDialog::onResetSignals);

    const auto topBar = new QHBoxLayout();
    topBar->addWidget(mSignalSearch, 1);
    topBar->addWidget(mModifiedOnly);
    topBar->addWidget(mLastSignalButton);
    topBar->addWidget(mResetSignalsButton);

    mSignalTable = new QTableWidget(kMaxLinuxSignal, ColCount, tab);
    mSignalTable->setHorizontalHeaderLabels({tr("#"), tr("Signal"), tr("Description"), tr("Break"), tr("Log"), tr("Pass")});
    mSignalTable->verticalHeader()->setVisible(false);
    mSignalTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    mSignalTable->setSelectionMode(QAbstractItemView::ExtendedSelection);
    mSignalTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    mSignalTable->setAlternatingRowColors(true);
    mSignalTable->setContextMenuPolicy(Qt::CustomContextMenu);

    auto* header = mSignalTable->horizontalHeader();
    header->setStretchLastSection(false);
    header->setSectionResizeMode(ColNumber, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(ColName, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(ColDescription, QHeaderView::Stretch);
    header->setSectionResizeMode(ColBreak, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(ColLog, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(ColPass, QHeaderView::ResizeToContents);

    connect(mSignalTable, &QTableWidget::itemChanged, this, &SettingsDialog::onSignalItemChanged);
    connect(mSignalTable, &QWidget::customContextMenuRequested, this, &SettingsDialog::onSignalContextMenu);

    mSignalSummary = new QLabel(tab);
    const auto faultHint = new QLabel(
        tr("Synchronous faults (SIGSEGV, SIGBUS, SIGILL, SIGFPE) are still passed to the debuggee when Break is unchecked."),
        tab);
    faultHint->setWordWrap(true);
    faultHint->setEnabled(false);

    const auto layout = new QVBoxLayout(tab);
    layout->addLayout(topBar);
    layout->addWidget(mSignalTable, 1);
    layout->addWidget(mSignalSummary);
    layout->addWidget(faultHint);
    return tab;
}

QCheckBox* SettingsDialog::addBoolCheck(QBoxLayout* layout, QWidget* parent, const QString & label,
                                        const char* section, const char* key, const bool tokenizer)
{
    auto* chk = new QCheckBox(label, parent);
    layout->addWidget(chk);
    connect(chk, &QCheckBox::toggled, this, &SettingsDialog::updateDirtyState);
    mBoolSettings.push_back({chk, section, key, tokenizer});
    return chk;
}

QWidget* SettingsDialog::createDisassemblerTab()
{
    const auto tab = new QWidget(this);

    const auto formattingGroup = new QGroupBox(tr("Formatting"), tab);
    const auto formattingLayout = new QVBoxLayout(formattingGroup);
    addBoolCheck(formattingLayout, formattingGroup, tr("Uppercase disassembly"), "Disassembler", "Uppercase", true);
    addBoolCheck(formattingLayout, formattingGroup, tr("Spaces after argument commas"), "Disassembler", "ArgumentSpaces", true);
    addBoolCheck(formattingLayout, formattingGroup, tr("Spaces inside memory brackets"), "Disassembler", "MemorySpaces", true);
    addBoolCheck(formattingLayout, formattingGroup, tr("Tab between mnemonic and arguments"), "Disassembler", "TabbedMnemonic", true);
    addBoolCheck(formattingLayout, formattingGroup, tr("Hide pointer sizes (qword ptr, etc.)"), "Disassembler", "HidePointerSizes", true);
    addBoolCheck(formattingLayout, formattingGroup, tr("Hide default segment prefixes"), "Disassembler", "HideNormalSegments", true);

    mComboValueNotation = new QComboBox(formattingGroup);
    mComboValueNotation->addItem(tr("None (FF)"), static_cast<int>(DisasmValueNotationNone));
    mComboValueNotation->addItem(tr("C (0xFF)"), static_cast<int>(DisasmValueNotationC));
    mComboValueNotation->addItem(tr("MASM (FFh)"), static_cast<int>(DisasmValueNotationMASM));
    connect(mComboValueNotation, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &SettingsDialog::updateDirtyState);

    const auto notationLayout = new QFormLayout();
    notationLayout->setContentsMargins(0, 4, 0, 0);
    notationLayout->addRow(tr("Value notation:"), mComboValueNotation);
    formattingLayout->addLayout(notationLayout);

    const auto interactionGroup = new QGroupBox(tr("Interaction"), tab);
    const auto interactionLayout = new QVBoxLayout(interactionGroup);
    addBoolCheck(interactionLayout, interactionGroup, tr("Do not highlight operands"), "Disassembler", "NoHighlightOperands", true);
    addBoolCheck(interactionLayout, interactionGroup, tr("Permanent highlighting mode"), "Disassembler", "PermanentHighlightingMode", true);
    addBoolCheck(interactionLayout, interactionGroup, tr("Disable branch disassembly preview popup"), "Disassembler", "NoBranchDisasmPreview");

    const auto layout = new QVBoxLayout(tab);
    layout->addWidget(formattingGroup);
    layout->addWidget(interactionGroup);
    layout->addStretch(1);
    return tab;
}

QWidget* SettingsDialog::createGeneralTab()
{
    const auto tab = new QWidget(this);

    const auto sessionGroup = new QGroupBox(tr("Session"), tab);
    const auto sessionLayout = new QVBoxLayout(sessionGroup);
    mChkShowAttachConfirmation = addBoolCheck(
                                     sessionLayout, sessionGroup,
                                     tr("Ask whether to terminate or detach when switching or closing a debuggee"),
                                     "Gui", "ShowAttachConfirmation");
    mChkDetachOnAttach = addBoolCheck(
                             sessionLayout, sessionGroup,
                             tr("Detach instead of terminating launched processes when confirmation is disabled"),
                             "Engine", "DetachOnAttach");
    connect(mChkShowAttachConfirmation, &QCheckBox::toggled, this, [this](const bool checked)
    {
        mChkDetachOnAttach->setEnabled(!checked);
    });

    const auto memMapGroup = new QGroupBox(tr("Memory Map"), tab);
    const auto memMapLayout = new QVBoxLayout(memMapGroup);
    addBoolCheck(memMapLayout, memMapGroup, tr("Show region view instead of section view"), "Engine", "ListAllPages");

    const auto symbolsGroup = new QGroupBox(tr("Symbols"), tab);
    const auto symbolsLayout = new QVBoxLayout(symbolsGroup);
    addBoolCheck(symbolsLayout, symbolsGroup, tr("Undecorate C++ symbol names"), "Engine", "UndecorateSymbolNames");

    const auto storageGroup = new QGroupBox(tr("Settings File"), tab);
    const auto pathEdit = new QLineEdit(mSettingsPath, storageGroup);
    pathEdit->setReadOnly(true);
    const auto storageLayout = new QFormLayout(storageGroup);
    storageLayout->addRow(tr("INI path:"), pathEdit);

    const auto layout = new QVBoxLayout(tab);
    layout->addWidget(sessionGroup);
    layout->addWidget(memMapGroup);
    layout->addWidget(symbolsGroup);
    layout->addWidget(storageGroup);
    layout->addStretch(1);
    return tab;
}

void SettingsDialog::loadSettings()
{
    char setting[MAX_SETTING_SIZE] = "";
    BridgeSettingGet("Signals", "Filters", setting);
    mSignalFilters = parseSignalFilterSetting(setting);
    mSavedSignalFilters = mSignalFilters;
    populateSignalTable();

    for(const auto & entry : mBoolSettings)
        entry.box->setChecked(ConfigBool(entry.section, entry.key));
    mChkDetachOnAttach->setEnabled(!mChkShowAttachConfirmation->isChecked());

    const duint notation = ConfigUint("Disassembler", "0xPrefixValues");
    const int notationIndex = notation <= static_cast<duint>(DisasmValueNotationMASM)
                              ? mComboValueNotation->findData(static_cast<int>(notation))
                              : -1;
    mComboValueNotation->setCurrentIndex(notationIndex >= 0 ? notationIndex : 0);

    updateDirtyState();
}

bool SettingsDialog::signalsModifiedFromSaved() const
{
    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
    {
        if(ElfBugIsSignalFilterable(sig) && !signalFiltersEqual(mSignalFilters[sig], mSavedSignalFilters[sig]))
            return true;
    }
    return false;
}

bool SettingsDialog::hasUnsavedChanges() const
{
    if(mFlushFailed || signalsModifiedFromSaved())
        return true;

    const duint notation = ConfigUint("Disassembler", "0xPrefixValues");
    const duint selectedNotation = static_cast<duint>(mComboValueNotation->currentData().toInt());
    if(selectedNotation != notation)
        return true;

    return std::any_of(mBoolSettings.begin(), mBoolSettings.end(), [](const BoolSetting & entry)
    {
        return entry.box->isChecked() != ConfigBool(entry.section, entry.key);
    });
}

void SettingsDialog::updateDirtyState()
{
    if(mApplyButton)
        mApplyButton->setEnabled(hasUnsavedChanges());
}

bool SettingsDialog::saveSettings()
{
    bool tokenizerChanged = false;
    bool guiOptionsChanged = false;
    const bool signalsChanged = signalsModifiedFromSaved();

    for(const auto & entry : mBoolSettings)
        saveBoolSetting(entry.section, entry.key, entry.box->isChecked(), entry.tokenizer ? tokenizerChanged : guiOptionsChanged);
    saveUintSetting("Disassembler", "0xPrefixValues",
                    static_cast<duint>(mComboValueNotation->currentData().toInt()), tokenizerChanged);

    if(signalsChanged)
    {
        const QString serializedSignals = formatSignalFilterSetting(mSignalFilters);
        BridgeSettingSet("Signals", "Filters", serializedSignals.toUtf8().constData());
        mSavedSignalFilters = mSignalFilters;
    }

    if(signalsChanged && mAdapter)
        mAdapter->reloadSignalFilters();

    if(tokenizerChanged)
    {
        emit Config()->tokenizerConfigUpdated();
        emit Bridge::getBridge()->updateDisassembly();
    }
    if(guiOptionsChanged)
        emit Config()->guiOptionsUpdated();
    if(tokenizerChanged || guiOptionsChanged)
        GuiUpdateAllViews();

    if(tokenizerChanged || guiOptionsChanged || signalsChanged || mFlushFailed)
    {
        mFlushFailed = !BridgeSettingFlush();
        if(mFlushFailed)
        {
            updateDirtyState();
            QMessageBox::warning(this, tr("Cannot save settings"),
                                 tr("Failed to write settings to \"%1\".").arg(mSettingsPath));
            return false;
        }
    }

    updateDirtyState();
    return true;
}

void SettingsDialog::populateSignalTable()
{
    const QSignalBlocker blocker(mSignalTable);
    const QString unfilterableTip = tr("Cannot be caught, blocked, or filtered by the debugger");
    const QString faultTip = tr("When Break is unchecked, hardware faults are still passed to the debuggee");

    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
    {
        const int row = rowForSignal(sig);
        const bool filterable = ElfBugIsSignalFilterable(sig);
        const ElfBugSignalFilter filter = mSignalFilters[sig];

        const auto numItem = new QTableWidgetItem(QString::number(sig));
        numItem->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);

        const auto nameItem = new QTableWidgetItem(linuxSignalName(sig));
        const auto descItem = new QTableWidgetItem(linuxSignalDescription(sig));

        const auto breakItem = new QTableWidgetItem();
        const auto logItem = new QTableWidgetItem();
        const auto passItem = new QTableWidgetItem();

        const Qt::ItemFlags textFlags = filterable ? (Qt::ItemIsSelectable | Qt::ItemIsEnabled) : Qt::ItemIsSelectable;
        const Qt::ItemFlags checkFlags = filterable
                                         ? (Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsUserCheckable)
                                         : Qt::ItemIsSelectable;

        numItem->setFlags(textFlags);
        nameItem->setFlags(textFlags);
        descItem->setFlags(textFlags);
        breakItem->setFlags(checkFlags);
        logItem->setFlags(checkFlags);
        passItem->setFlags(checkFlags);

        breakItem->setCheckState(filter.stop ? Qt::Checked : Qt::Unchecked);
        logItem->setCheckState(filter.log ? Qt::Checked : Qt::Unchecked);
        passItem->setCheckState(filter.pass ? Qt::Checked : Qt::Unchecked);

        if(!filterable)
        {
            for(auto* item : {numItem, nameItem, descItem, breakItem, logItem, passItem})
                item->setToolTip(unfilterableTip);
        }
        else if(isSynchronousFaultSignal(sig))
        {
            passItem->setToolTip(faultTip);
        }

        mSignalTable->setItem(row, ColNumber, numItem);
        mSignalTable->setItem(row, ColName, nameItem);
        mSignalTable->setItem(row, ColDescription, descItem);
        mSignalTable->setItem(row, ColBreak, breakItem);
        mSignalTable->setItem(row, ColLog, logItem);
        mSignalTable->setItem(row, ColPass, passItem);

        updateSignalRowVisuals(sig);
    }

    updateSignalSummary();
    applySignalTableFilter();
}

void SettingsDialog::updateSignalRowVisuals(const int signal)
{
    const int row = rowForSignal(signal);
    const bool modified = ElfBugIsSignalFilterable(signal) &&
                          !signalFiltersEqual(mSignalFilters[signal], defaultSignalFilter(signal));

    for(const int col : {ColNumber, ColName})
    {
        if(auto* item = mSignalTable->item(row, col))
        {
            QFont font = item->font();
            font.setBold(modified);
            item->setFont(font);
        }
    }
}

void SettingsDialog::updateSignalSummary()
{
    int modified = 0;
    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
    {
        if(ElfBugIsSignalFilterable(sig) && !signalFiltersEqual(mSignalFilters[sig], defaultSignalFilter(sig)))
            ++modified;
    }

    mResetSignalsButton->setEnabled(modified > 0);
    if(modified == 0)
        mSignalSummary->setText(tr("All signals are using default filters."));
    else
        mSignalSummary->setText(tr("%1 signal(s) modified from defaults. Right-click selected rows for bulk changes.").arg(modified));
}

void SettingsDialog::applySignalTableFilter()
{
    const QString query = mSignalSearch->text().trimmed();
    const bool modifiedOnly = mModifiedOnly->isChecked();

    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
    {
        const int row = rowForSignal(sig);
        bool visible = true;
        if(modifiedOnly)
        {
            visible = ElfBugIsSignalFilterable(sig) &&
                      !signalFiltersEqual(mSignalFilters[sig], defaultSignalFilter(sig));
        }
        if(visible && !query.isEmpty())
        {
            const bool matchNum = QString::number(sig).contains(query, Qt::CaseInsensitive);
            const bool matchName = linuxSignalName(sig).contains(query, Qt::CaseInsensitive);
            const bool matchDesc = linuxSignalDescription(sig).contains(query, Qt::CaseInsensitive);
            visible = matchNum || matchName || matchDesc;
        }
        mSignalTable->setRowHidden(row, !visible);
    }
}

void SettingsDialog::updateLastSignalButton()
{
    const int lastSig = mAdapter ? mAdapter->lastSignal() : 0;
    const bool usable = lastSig > 0 && ElfBugIsSignalFilterable(lastSig);
    mDisplayedLastSignal = usable ? lastSig : 0;
    mLastSignalButton->setText(usable ? tr("Last: %1").arg(linuxSignalName(lastSig)) : tr("Last signal"));
    mLastSignalButton->setEnabled(usable);
    mLastSignalButton->setToolTip(usable
                                  ? tr("Jump to the last signal that stopped the debugger (%1)").arg(linuxSignalName(lastSig))
                                  : tr("No signal has stopped the debugger yet"));
}

void SettingsDialog::onSignalItemChanged(QTableWidgetItem* item)
{
    if(!item)
        return;

    const int sig = signalForRow(item->row());
    if(!ElfBugIsSignalFilterable(sig))
        return;

    const bool checked = item->checkState() == Qt::Checked;
    switch(item->column())
    {
    case ColBreak:
        mSignalFilters[sig].stop = checked;
        break;
    case ColLog:
        mSignalFilters[sig].log = checked;
        break;
    case ColPass:
        mSignalFilters[sig].pass = checked;
        break;
    default:
        return;
    }

    const QSignalBlocker blocker(mSignalTable);
    updateSignalRowVisuals(sig);
    updateSignalSummary();
    updateDirtyState();
}

void SettingsDialog::onSignalSearchReturnPressed()
{
    for(int row = 0; row < mSignalTable->rowCount(); ++row)
    {
        if(!mSignalTable->isRowHidden(row))
        {
            mSignalTable->selectRow(row);
            if(auto* item = mSignalTable->item(row, ColName))
                mSignalTable->scrollToItem(item, QAbstractItemView::PositionAtCenter);
            mSignalTable->setFocus();
            return;
        }
    }
}

void SettingsDialog::onSelectLastSignal()
{
    const int lastSig = mDisplayedLastSignal;
    if(lastSig < 1 || lastSig > kMaxLinuxSignal)
        return;

    const int row = rowForSignal(lastSig);
    if(mSignalTable->isRowHidden(row))
    {
        mSignalSearch->clear();
        mModifiedOnly->setChecked(false);
    }

    mSignalTable->selectRow(row);
    if(auto* item = mSignalTable->item(row, ColName))
        mSignalTable->scrollToItem(item, QAbstractItemView::PositionAtCenter);
    mSignalTable->setFocus();
}

void SettingsDialog::syncSignalRow(const int signal)
{
    const int row = rowForSignal(signal);
    const ElfBugSignalFilter filter = mSignalFilters[signal];
    mSignalTable->item(row, ColBreak)->setCheckState(filter.stop ? Qt::Checked : Qt::Unchecked);
    mSignalTable->item(row, ColLog)->setCheckState(filter.log ? Qt::Checked : Qt::Unchecked);
    mSignalTable->item(row, ColPass)->setCheckState(filter.pass ? Qt::Checked : Qt::Unchecked);
    updateSignalRowVisuals(signal);
}

std::vector<int> SettingsDialog::selectedFilterableSignals() const
{
    std::vector<int> result;
    for(const QModelIndex & idx : mSignalTable->selectionModel()->selectedRows())
    {
        if(mSignalTable->isRowHidden(idx.row()))
            continue;
        const int sig = signalForRow(idx.row());
        if(ElfBugIsSignalFilterable(sig))
            result.push_back(sig);
    }
    return result;
}

void SettingsDialog::onResetSignals()
{
    mSignalFilters = defaultSignalFilterTable();
    const QSignalBlocker blocker(mSignalTable);
    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
    {
        if(ElfBugIsSignalFilterable(sig))
            syncSignalRow(sig);
    }
    updateSignalSummary();
    applySignalTableFilter();
    updateDirtyState();
}

void SettingsDialog::setSelectedSignalColumn(const SignalColumn col, const bool value)
{
    const QSignalBlocker blocker(mSignalTable);
    for(const int sig : selectedFilterableSignals())
    {
        if(col == ColBreak)
            mSignalFilters[sig].stop = value;
        else if(col == ColLog)
            mSignalFilters[sig].log = value;
        else if(col == ColPass)
            mSignalFilters[sig].pass = value;
        syncSignalRow(sig);
    }
    updateSignalSummary();
    updateDirtyState();
}

void SettingsDialog::resetSelectedSignals()
{
    const QSignalBlocker blocker(mSignalTable);
    for(const int sig : selectedFilterableSignals())
    {
        mSignalFilters[sig] = defaultSignalFilter(sig);
        syncSignalRow(sig);
    }
    updateSignalSummary();
    applySignalTableFilter();
    updateDirtyState();
}

void SettingsDialog::onSignalContextMenu(const QPoint & pos)
{
    if(selectedFilterableSignals().empty())
        return;

    QMenu menu(this);
    menu.addAction(tr("Break"), this, [this] { setSelectedSignalColumn(ColBreak, true); });
    menu.addAction(tr("Do not break"), this, [this] { setSelectedSignalColumn(ColBreak, false); });
    menu.addSeparator();
    menu.addAction(tr("Log"), this, [this] { setSelectedSignalColumn(ColLog, true); });
    menu.addAction(tr("Do not log"), this, [this] { setSelectedSignalColumn(ColLog, false); });
    menu.addSeparator();
    menu.addAction(tr("Pass to debuggee"), this, [this] { setSelectedSignalColumn(ColPass, true); });
    menu.addAction(tr("Swallow (handled by debugger)"), this, [this] { setSelectedSignalColumn(ColPass, false); });
    menu.addSeparator();
    menu.addAction(tr("Reset selected to defaults"), this, &SettingsDialog::resetSelectedSignals);
    menu.exec(mSignalTable->viewport()->mapToGlobal(pos));
}

void SettingsDialog::onApply()
{
    if(hasUnsavedChanges())
        saveSettings();
}

void SettingsDialog::onAccept()
{
    if(hasUnsavedChanges() && !saveSettings())
        return;
    accept();
}
