#pragma once

#include "core/SignalInfo.h"
#include <QDialog>

class DbgAdapter;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;
class QTableWidgetItem;

class SettingsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit SettingsDialog(DbgAdapter* adapter, QString settingsPath, QWidget* parent = nullptr);
    ~SettingsDialog() override;

private slots:
    void onApply();
    void onAccept();
    void onSignalItemChanged(QTableWidgetItem* item);
    void onSignalFilterTextChanged();
    void onSignalSearchReturnPressed();
    void onSelectLastSignal();
    void onResetSignals();
    void onSignalContextMenu(const QPoint & pos);
    void updateLastSignalButton();
    void updateDirtyState();

private:
    enum SignalColumn
    {
        ColNumber = 0,
        ColName = 1,
        ColDescription = 2,
        ColBreak = 3,
        ColLog = 4,
        ColPass = 5,
        ColCount = 6,
    };

    QWidget* createSignalsTab();
    QWidget* createDisassemblerTab();
    QWidget* createGeneralTab();

    void loadSettings();
    bool saveSettings();
    [[nodiscard]] bool signalsModifiedFromSaved() const;
    [[nodiscard]] bool hasUnsavedChanges() const;
    void populateSignalTable();
    void updateSignalRowVisuals(int signal);
    void updateSignalSummary();
    void applySignalTableFilter();
    void applyToSelectedSignals(bool setBreak, bool breakVal, bool setLog, bool logVal, bool setPass, bool passVal);
    void resetSelectedSignals();

    DbgAdapter* mAdapter = nullptr;
    QString mSettingsPath;
    SignalFilterTable mSignalFilters{};
    SignalFilterTable mSavedSignalFilters{};
    int mDisplayedLastSignal = 0;
    bool mFlushFailed = false;

    QPushButton* mApplyButton = nullptr;

    // Signals tab
    QLineEdit* mSignalSearch = nullptr;
    QCheckBox* mModifiedOnly = nullptr;
    QPushButton* mLastSignalButton = nullptr;
    QPushButton* mResetSignalsButton = nullptr;
    QTableWidget* mSignalTable = nullptr;
    QLabel* mSignalSummary = nullptr;

    // Disassembler tab
    QCheckBox* mChkUppercase = nullptr;
    QCheckBox* mChkArgumentSpaces = nullptr;
    QCheckBox* mChkMemorySpaces = nullptr;
    QCheckBox* mChkTabbedMnemonic = nullptr;
    QCheckBox* mChkHidePointerSizes = nullptr;
    QCheckBox* mChkHideNormalSegments = nullptr;
    QComboBox* mComboValueNotation = nullptr;
    QCheckBox* mChkNoHighlightOperands = nullptr;
    QCheckBox* mChkPermanentHighlighting = nullptr;
    QCheckBox* mChkNoBranchPreview = nullptr;

    // General tab
    QCheckBox* mChkShowAttachConfirmation = nullptr;
    QCheckBox* mChkDetachOnAttach = nullptr;
    QCheckBox* mChkListAllPages = nullptr;
    QCheckBox* mChkUndecorateSymbols = nullptr;
};
