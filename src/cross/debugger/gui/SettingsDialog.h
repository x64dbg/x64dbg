#pragma once

#include "core/SignalInfo.h"
#include <QDialog>
#include <vector>

class DbgAdapter;
class QBoxLayout;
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

    struct BoolSetting
    {
        QCheckBox* box = nullptr;
        const char* section = nullptr;
        const char* key = nullptr;
        bool tokenizer = false;
    };

    QWidget* createSignalsTab();
    QWidget* createDisassemblerTab();
    QWidget* createGeneralTab();
    QCheckBox* addBoolCheck(QBoxLayout* layout, QWidget* parent, const QString & label,
                            const char* section, const char* key, bool tokenizer = false);

    void loadSettings();
    bool saveSettings();
    [[nodiscard]] bool signalsModifiedFromSaved() const;
    [[nodiscard]] bool hasUnsavedChanges() const;
    void populateSignalTable();
    void syncSignalRow(int signal);
    void updateSignalRowVisuals(int signal);
    void updateSignalSummary();
    void applySignalTableFilter();
    [[nodiscard]] std::vector<int> selectedFilterableSignals() const;
    void setSelectedSignalColumn(SignalColumn col, bool value);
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

    // Disassembler & General tabs
    std::vector<BoolSetting> mBoolSettings;
    QComboBox* mComboValueNotation = nullptr;
    QCheckBox* mChkShowAttachConfirmation = nullptr;
    QCheckBox* mChkDetachOnAttach = nullptr;
};
