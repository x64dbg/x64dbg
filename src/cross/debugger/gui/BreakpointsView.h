#pragma once

#include <BasicView/StdTable.h>
#include <Disassembler/QZydis.h>
#include <RichTextPainter.h>
#include <memory>
#include <vector>

#include "core/DbgAdapter.h"

class Architecture;
class DisassemblyPopup;
class MenuBuilder;
class QHideEvent;
class QShowEvent;

class BreakpointsView : public StdTable
{
    Q_OBJECT
public:
    explicit BreakpointsView(Architecture* architecture, DbgAdapter* adapter, QWidget* parent = nullptr);

    void updateColors() override;
    void sortRows(duint column, bool ascending) override;
    QString paintContent(QPainter* painter, duint row, duint col, int x, int y, int w, int h) override;

signals:
    void followDisasmRequested(duint address);

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    duint getAddressForPosition(int x, int y) override;

public slots:
    void onBreakpointsUpdated(const QVector<DbgBreakpointInfo> & breakpoints);
    void onSessionEnded();
    void refreshDisassembly();

private slots:
    void onTokenizerConfigUpdated();
    void onSelectionChanged();
    void onSortChanged();
    void onContextMenu(const QPoint & pos);
    void onFollow();
    void onRemove();
    void onToggleEnabled();
    void onSetName();
    void onResetHitCount();
    void onEnableAll();
    void onDisableAll();
    void onRemoveAll();

private:
    enum
    {
        ColType = 0,
        ColAddress,
        ColModule,
        ColState,
        ColDisasm,
        ColHits,
        ColName,
    };

    struct RowEntry
    {
        bool isBreakpoint = false;
        ElfBugBreakpointType type = ElfBugBreakpoint_Software;
        DbgBreakpointInfo bp;
    };

    void setupContextMenu();
    QString disassembleAt(duint address, RichTextPainter::List & rich);
    [[nodiscard]] bool hasRowEntry(duint row) const;
    [[nodiscard]] size_t rowEntryIndex(duint row) const;
    [[nodiscard]] const RowEntry & rowEntry(duint row) const;
    [[nodiscard]] bool isValidBp(duint row) const;
    [[nodiscard]] bool isValidBp() const;
    [[nodiscard]] QVector<duint> selectedBpRows() const;
    [[nodiscard]] duint primarySelectedBpRow() const;
    [[nodiscard]] bool hasSelectedWithHits() const;
    bool selectedGroupType(ElfBugBreakpointType & type) const;
    static QString bpTypeName(ElfBugBreakpointType type);

    DbgAdapter* mAdapter = nullptr;
    std::unique_ptr<QZydis> mDisasm;
    MenuBuilder* mMenuBuilder = nullptr;
    DisassemblyPopup* mDisassemblyPopup = nullptr;
    std::vector<RowEntry> mRows;
    std::vector<RichTextPainter::List> mRichDisasm;
    duint mRip = 0;
    bool mHasSelectedBp = false;
    duint mSelectedAddr = 0;
    ElfBugBreakpointType mSelectedType = ElfBugBreakpoint_Software;
    QColor mDisasmBackgroundColor;
    QColor mDisasmSelectionColor;
};
