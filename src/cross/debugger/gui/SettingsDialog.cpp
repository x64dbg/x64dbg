#include "gui/SettingsDialog.h"

#include "core/DbgAdapter.h"
#include <Bridge.h>
#include <Configuration.h>
#include <MiscUtil.h>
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
#include <QPushButton>
#include <QSignalBlocker>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>
#include <vector>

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
        if(ConfigBool(section, key) != value)
        {
            Config()->setBool(section, key, value);
            changed = true;
        }
        BridgeSettingSetUint(section, key, value ? 1 : 0);
    }

    void saveUintSetting(const char* section, const char* key, const duint value, bool & changed)
    {
        if(ConfigUint(section, key) != value)
        {
            Config()->setUint(section, key, value);
            changed = true;
        }
        BridgeSettingSetUint(section, key, value);
    }
}

SettingsDialog::SettingsDialog(DbgAdapter* adapter, const QString & settingsPath, QWidget* parent)
    : QDialog(parent),
      mAdapter(adapter)
{
    setWindowTitle(tr("Preferences"));
    setWindowIcon(DIcon("settings"));
    setModal(true);
    resize(760, 540);

    const auto tabs = new QTabWidget(this);
    tabs->addTab(createSignalsTab(), tr("Signals"));
    tabs->addTab(createDisassemblerTab(), tr("Disassembler"));
    tabs->addTab(createGeneralTab(settingsPath), tr("General"));

    const auto buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Apply | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &SettingsDialog::onAccept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    if(auto* applyButton = buttons->button(QDialogButtonBox::Apply))
        connect(applyButton, &QPushButton::clicked, this, &SettingsDialog::onApply);

    const auto mainLayout = new QVBoxLayout(this);
    mainLayout->addWidget(tabs);
    mainLayout->addWidget(buttons);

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
    connect(mSignalSearch, &QLineEdit::textChanged, this, &SettingsDialog::onSignalFilterTextChanged);

    mModifiedOnly = new QCheckBox(tr("Modified only"), tab);
    connect(mModifiedOnly, &QCheckBox::toggled, this, &SettingsDialog::onSignalFilterTextChanged);

    const int lastSig = mAdapter ? mAdapter->lastSignal() : 0;
    const bool hasLastSig = lastSig > 0 && ElfBugIsSignalFilterable(lastSig);
    mLastSignalButton = new QPushButton(
        hasLastSig ? tr("Last: %1").arg(linuxSignalName(lastSig)) : tr("Last signal"), tab);
    mLastSignalButton->setEnabled(hasLastSig);
    mLastSignalButton->setToolTip(hasLastSig
                                  ? tr("Jump to the last signal that stopped the debugger (%1)").arg(linuxSignalName(lastSig))
                                  : tr("No signal has stopped the debugger in the current session"));
    connect(mLastSignalButton, &QPushButton::clicked, this, &SettingsDialog::onSelectLastSignal);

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

QWidget* SettingsDialog::createDisassemblerTab()
{
    const auto tab = new QWidget(this);

    const auto formattingGroup = new QGroupBox(tr("Formatting"), tab);
    mChkUppercase = new QCheckBox(tr("Uppercase disassembly"), formattingGroup);
    mChkArgumentSpaces = new QCheckBox(tr("Spaces after argument commas"), formattingGroup);
    mChkMemorySpaces = new QCheckBox(tr("Spaces inside memory brackets"), formattingGroup);
    mChkTabbedMnemonic = new QCheckBox(tr("Tab between mnemonic and arguments"), formattingGroup);
    mChkHidePointerSizes = new QCheckBox(tr("Hide pointer sizes (qword ptr, etc.)"), formattingGroup);
    mChkHideNormalSegments = new QCheckBox(tr("Hide default segment prefixes"), formattingGroup);

    mComboValueNotation = new QComboBox(formattingGroup);
    mComboValueNotation->addItem(tr("None (FF)"), static_cast<int>(DisasmValueNotationNone));
    mComboValueNotation->addItem(tr("C (0xFF)"), static_cast<int>(DisasmValueNotationC));
    mComboValueNotation->addItem(tr("MASM (FFh)"), static_cast<int>(DisasmValueNotationMASM));

    const auto notationLayout = new QFormLayout();
    notationLayout->setContentsMargins(0, 4, 0, 0);
    notationLayout->addRow(tr("Value notation:"), mComboValueNotation);

    const auto formattingLayout = new QVBoxLayout(formattingGroup);
    formattingLayout->addWidget(mChkUppercase);
    formattingLayout->addWidget(mChkArgumentSpaces);
    formattingLayout->addWidget(mChkMemorySpaces);
    formattingLayout->addWidget(mChkTabbedMnemonic);
    formattingLayout->addWidget(mChkHidePointerSizes);
    formattingLayout->addWidget(mChkHideNormalSegments);
    formattingLayout->addLayout(notationLayout);

    const auto interactionGroup = new QGroupBox(tr("Interaction"), tab);
    mChkNoHighlightOperands = new QCheckBox(tr("Do not highlight operands"), interactionGroup);
    mChkPermanentHighlighting = new QCheckBox(tr("Permanent highlighting mode"), interactionGroup);
    mChkNoBranchPreview = new QCheckBox(tr("Disable branch disassembly preview popup"), interactionGroup);

    const auto interactionLayout = new QVBoxLayout(interactionGroup);
    interactionLayout->addWidget(mChkNoHighlightOperands);
    interactionLayout->addWidget(mChkPermanentHighlighting);
    interactionLayout->addWidget(mChkNoBranchPreview);

    const auto layout = new QVBoxLayout(tab);
    layout->addWidget(formattingGroup);
    layout->addWidget(interactionGroup);
    layout->addStretch(1);
    return tab;
}

QWidget* SettingsDialog::createGeneralTab(const QString & settingsPath)
{
    const auto tab = new QWidget(this);

    const auto sessionGroup = new QGroupBox(tr("Session"), tab);
    mChkShowAttachConfirmation = new QCheckBox(
        tr("Ask whether to terminate or detach when opening or attaching while debugging"), sessionGroup);
    mChkDetachOnAttach = new QCheckBox(
        tr("Detach instead of terminating when confirmation is disabled"), sessionGroup);

    const auto sessionLayout = new QVBoxLayout(sessionGroup);
    sessionLayout->addWidget(mChkShowAttachConfirmation);
    sessionLayout->addWidget(mChkDetachOnAttach);

    const auto memMapGroup = new QGroupBox(tr("Memory Map"), tab);
    mChkListAllPages = new QCheckBox(tr("Show region view instead of section view"), memMapGroup);

    const auto memMapLayout = new QVBoxLayout(memMapGroup);
    memMapLayout->addWidget(mChkListAllPages);

    const auto storageGroup = new QGroupBox(tr("Settings File"), tab);
    const auto pathEdit = new QLineEdit(settingsPath, storageGroup);
    pathEdit->setReadOnly(true);
    const auto storageLayout = new QFormLayout(storageGroup);
    storageLayout->addRow(tr("INI path:"), pathEdit);

    const auto layout = new QVBoxLayout(tab);
    layout->addWidget(sessionGroup);
    layout->addWidget(memMapGroup);
    layout->addWidget(storageGroup);
    layout->addStretch(1);
    return tab;
}

void SettingsDialog::loadSettings()
{
    char setting[MAX_SETTING_SIZE] = "";
    BridgeSettingGet("Signals", "Filters", setting);
    mSignalFilters = parseSignalFilterSetting(setting);
    populateSignalTable();

    mChkUppercase->setChecked(ConfigBool("Disassembler", "Uppercase"));
    mChkArgumentSpaces->setChecked(ConfigBool("Disassembler", "ArgumentSpaces"));
    mChkMemorySpaces->setChecked(ConfigBool("Disassembler", "MemorySpaces"));
    mChkTabbedMnemonic->setChecked(ConfigBool("Disassembler", "TabbedMnemonic"));
    mChkHidePointerSizes->setChecked(ConfigBool("Disassembler", "HidePointerSizes"));
    mChkHideNormalSegments->setChecked(ConfigBool("Disassembler", "HideNormalSegments"));
    const int notationIndex = mComboValueNotation->findData(static_cast<int>(ConfigUint("Disassembler", "0xPrefixValues")));
    mComboValueNotation->setCurrentIndex(notationIndex >= 0 ? notationIndex : 0);
    mChkNoHighlightOperands->setChecked(ConfigBool("Disassembler", "NoHighlightOperands"));
    mChkPermanentHighlighting->setChecked(ConfigBool("Disassembler", "PermanentHighlightingMode"));
    mChkNoBranchPreview->setChecked(ConfigBool("Disassembler", "NoBranchDisasmPreview"));

    mChkShowAttachConfirmation->setChecked(ConfigBool("Gui", "ShowAttachConfirmation"));
    mChkDetachOnAttach->setChecked(ConfigBool("Engine", "DetachOnAttach"));
    mChkListAllPages->setChecked(ConfigBool("Engine", "ListAllPages"));
}

void SettingsDialog::saveSettings()
{
    bool tokenizerChanged = false;
    bool guiOptionsChanged = false;

    saveBoolSetting("Disassembler", "Uppercase", mChkUppercase->isChecked(), tokenizerChanged);
    saveBoolSetting("Disassembler", "ArgumentSpaces", mChkArgumentSpaces->isChecked(), tokenizerChanged);
    saveBoolSetting("Disassembler", "MemorySpaces", mChkMemorySpaces->isChecked(), tokenizerChanged);
    saveBoolSetting("Disassembler", "TabbedMnemonic", mChkTabbedMnemonic->isChecked(), tokenizerChanged);
    saveBoolSetting("Disassembler", "HidePointerSizes", mChkHidePointerSizes->isChecked(), tokenizerChanged);
    saveBoolSetting("Disassembler", "HideNormalSegments", mChkHideNormalSegments->isChecked(), tokenizerChanged);
    saveUintSetting("Disassembler", "0xPrefixValues",
                    static_cast<duint>(mComboValueNotation->currentData().toInt()), tokenizerChanged);
    saveBoolSetting("Disassembler", "NoHighlightOperands", mChkNoHighlightOperands->isChecked(), tokenizerChanged);
    saveBoolSetting("Disassembler", "PermanentHighlightingMode", mChkPermanentHighlighting->isChecked(), tokenizerChanged);
    saveBoolSetting("Disassembler", "NoBranchDisasmPreview", mChkNoBranchPreview->isChecked(), guiOptionsChanged);

    saveBoolSetting("Gui", "ShowAttachConfirmation", mChkShowAttachConfirmation->isChecked(), guiOptionsChanged);
    saveBoolSetting("Engine", "DetachOnAttach", mChkDetachOnAttach->isChecked(), guiOptionsChanged);
    saveBoolSetting("Engine", "ListAllPages", mChkListAllPages->isChecked(), guiOptionsChanged);

    const QString serializedSignals = formatSignalFilterSetting(mSignalFilters);
    BridgeSettingSet("Signals", "Filters", serializedSignals.toUtf8().constData());
    BridgeSettingFlush();

    if(mAdapter)
        mAdapter->reloadSignalFilters();

    if(tokenizerChanged)
    {
        emit Config()->tokenizerConfigUpdated();
        emit Bridge::getBridge()->updateDisassembly();
    }
    if(guiOptionsChanged)
        emit Config()->guiOptionsUpdated();

    GuiUpdateAllViews();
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
}

void SettingsDialog::onSignalFilterTextChanged()
{
    applySignalTableFilter();
}

void SettingsDialog::onSelectLastSignal()
{
    const int lastSig = mAdapter ? mAdapter->lastSignal() : 0;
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

void SettingsDialog::onResetSignals()
{
    mSignalFilters = defaultSignalFilterTable();
    const QSignalBlocker blocker(mSignalTable);
    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
    {
        if(!ElfBugIsSignalFilterable(sig))
            continue;
        const int row = rowForSignal(sig);
        const ElfBugSignalFilter filter = mSignalFilters[sig];
        mSignalTable->item(row, ColBreak)->setCheckState(filter.stop ? Qt::Checked : Qt::Unchecked);
        mSignalTable->item(row, ColLog)->setCheckState(filter.log ? Qt::Checked : Qt::Unchecked);
        mSignalTable->item(row, ColPass)->setCheckState(filter.pass ? Qt::Checked : Qt::Unchecked);
        updateSignalRowVisuals(sig);
    }
    updateSignalSummary();
    applySignalTableFilter();
}

void SettingsDialog::applyToSelectedSignals(const bool setBreak, const bool breakVal,
        const bool setLog, const bool logVal,
        const bool setPass, const bool passVal)
{
    const auto selectedRows = mSignalTable->selectionModel()->selectedRows();
    const QSignalBlocker blocker(mSignalTable);
    for(const QModelIndex & idx : selectedRows)
    {
        const int row = idx.row();
        if(mSignalTable->isRowHidden(row))
            continue;
        const int sig = signalForRow(row);
        if(!ElfBugIsSignalFilterable(sig))
            continue;
        if(setBreak)
        {
            mSignalFilters[sig].stop = breakVal;
            mSignalTable->item(row, ColBreak)->setCheckState(breakVal ? Qt::Checked : Qt::Unchecked);
        }
        if(setLog)
        {
            mSignalFilters[sig].log = logVal;
            mSignalTable->item(row, ColLog)->setCheckState(logVal ? Qt::Checked : Qt::Unchecked);
        }
        if(setPass)
        {
            mSignalFilters[sig].pass = passVal;
            mSignalTable->item(row, ColPass)->setCheckState(passVal ? Qt::Checked : Qt::Unchecked);
        }
        updateSignalRowVisuals(sig);
    }
    updateSignalSummary();
}

void SettingsDialog::resetSelectedSignals()
{
    const auto selectedRows = mSignalTable->selectionModel()->selectedRows();
    const QSignalBlocker blocker(mSignalTable);
    for(const QModelIndex & idx : selectedRows)
    {
        const int row = idx.row();
        if(mSignalTable->isRowHidden(row))
            continue;
        const int sig = signalForRow(row);
        if(!ElfBugIsSignalFilterable(sig))
            continue;
        const ElfBugSignalFilter def = defaultSignalFilter(sig);
        mSignalFilters[sig] = def;
        mSignalTable->item(row, ColBreak)->setCheckState(def.stop ? Qt::Checked : Qt::Unchecked);
        mSignalTable->item(row, ColLog)->setCheckState(def.log ? Qt::Checked : Qt::Unchecked);
        mSignalTable->item(row, ColPass)->setCheckState(def.pass ? Qt::Checked : Qt::Unchecked);
        updateSignalRowVisuals(sig);
    }
    updateSignalSummary();
}

void SettingsDialog::onSignalContextMenu(const QPoint & pos)
{
    std::vector<int> targets;
    for(const QModelIndex & idx : mSignalTable->selectionModel()->selectedRows())
    {
        if(!mSignalTable->isRowHidden(idx.row()) && ElfBugIsSignalFilterable(signalForRow(idx.row())))
            targets.push_back(signalForRow(idx.row()));
    }
    if(targets.empty())
        return;

    QMenu menu(this);
    menu.addAction(tr("Break"), this, [this] { applyToSelectedSignals(true, true, false, false, false, false); });
    menu.addAction(tr("Do not break"), this, [this] { applyToSelectedSignals(true, false, false, false, false, false); });
    menu.addSeparator();
    menu.addAction(tr("Log"), this, [this] { applyToSelectedSignals(false, false, true, true, false, false); });
    menu.addAction(tr("Do not log"), this, [this] { applyToSelectedSignals(false, false, true, false, false, false); });
    menu.addSeparator();
    menu.addAction(tr("Pass to debuggee"), this, [this] { applyToSelectedSignals(false, false, false, false, true, true); });
    menu.addAction(tr("Swallow (handled by debugger)"), this, [this] { applyToSelectedSignals(false, false, false, false, true, false); });
    menu.addSeparator();
    menu.addAction(tr("Reset selected to defaults"), this, &SettingsDialog::resetSelectedSignals);
    menu.exec(mSignalTable->viewport()->mapToGlobal(pos));
}

void SettingsDialog::onApply()
{
    saveSettings();
}

void SettingsDialog::onAccept()
{
    saveSettings();
    accept();
}
