#pragma once

#include <QWidget>
#include <vector>

#include "core/DbgAdapter.h"

class Architecture;
class QAction;
class QMenu;
class QShowEvent;
class QTimer;
class StdIconSearchListView;
class StdSearchListView;

class SymbolView : public QWidget
{
    Q_OBJECT
public:
    explicit SymbolView(Architecture* architecture, DbgAdapter* adapter, QWidget* parent = nullptr);
    ~SymbolView() override;

    void focusModuleList();

signals:
    void followDisasmRequested(duint address);
    void followDumpRequested(duint address);
    void followMemoryMapRequested(duint address);

public slots:
    void onSymbolsUpdated();
    void onSessionEnded();

protected:
    void showEvent(QShowEvent* event) override;

private slots:
    void onModuleSelectionChanged(duint row);
    void onModuleSortChanged();
    void onModuleEmptySearch();
    void onModuleContextMenu(QMenu* menu);
    void onSymbolContextMenu(QMenu* menu);
    void onFollowModule();
    void onFollowModuleDump();
    void onFollowModuleMemoryMap();
    void onCopyModulePath();
    void onSymbolActivated();
    void onFollowSymbol();
    void onFollowSymbolDump();
    void onFollowSymbolImport();
    void onToggleBreakpoint();
    void onBreakpointsChanged();

private:
    void setupActions();
    void refreshModules();
    void restoreModuleSelection(const std::vector<duint> & wantedBases, bool scrollIntoView);
    void loadSymbolsForSelection(bool clearUnlockedFilter);
    void clearSymbols();
    void dismissPopups();
    [[nodiscard]] duint selectedModuleBase() const;
    [[nodiscard]] std::vector<duint> selectedModuleBases() const;
    [[nodiscard]] bool selectedSymbol(duint & addr, ElfBugSymbolKind & kind) const;
    [[nodiscard]] bool resolveBreakpointTarget(duint row, duint & va) const;
    [[nodiscard]] bool canToggleBreakpointOnSelection() const;

    DbgAdapter* mAdapter = nullptr;
    StdIconSearchListView* mModuleList = nullptr;
    StdSearchListView* mSymbolList = nullptr;
    QTimer* mSelectionTimer = nullptr;

    QAction* mFollowModuleAction = nullptr;
    QAction* mFollowModuleDumpAction = nullptr;
    QAction* mFollowModuleMemMapAction = nullptr;
    QAction* mCopyModulePathAction = nullptr;

    QAction* mFollowSymbolAction = nullptr;
    QAction* mFollowSymbolDumpAction = nullptr;
    QAction* mFollowSymbolImportAction = nullptr;
    QAction* mToggleBreakpointAction = nullptr;

    std::vector<ElfBugModuleInfo> mModules;
    std::vector<duint> mLoadedBases;
    bool mDirty = true;
    bool mUndecorate = true;
    bool mUpdatingModules = false;
};
