#pragma once

#include <BasicView/HexDump.h>
#include <QHash>
#include <memory>

#include "core/DbgAdapter.h"

class QMenu;
class QAction;
class QContextMenuEvent;
class QMouseEvent;
class QPainter;
class QZydis;

class CPUStack : public HexDump
{
    Q_OBJECT
public:
    CPUStack(Architecture* architecture, DbgAdapter* adapter, QWidget* parent = nullptr);

    QString paintContent(QPainter* painter, duint row, duint column, int x, int y, int w, int h) override;
    void getColumnRichText(duint col, duint rva, RichTextPainter::List & richText) const override;
    void updateColors() override;

signals:
    void followDisasmRequested(duint addr);
    void followMemoryMapRequested(duint addr);

public slots:
    void stackDumpAt(duint addr, duint csp);
    void onRegistersUpdated(const REGDUMP & regs);
    void onProcessStarted();
    void onSessionEnded();
    void onSymbolsUpdated();
    void onGotoCsp();
    void onGotoCbp();
    void onFollowDisasm();
    void onFollowMemoryMap();
    void onFreezeStack();
    void onRealign() const;
    void onModify();
    void onCopyPtrColumn() const;
    void onCopyCommentsColumn() const;

public:
    void contextMenuEvent(QContextMenuEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;

private:
    struct SlotComment
    {
        bool valid = false;
        bool isReturnTo = false;
        QString text;
    };

    void setupColumns();
    void setupContextMenu();
    void refreshActionState() const;
    bool resolveSlotComment(duint rva, QString & out, bool & isReturnTo) const;
    bool resolveReturnTo(duint returnAddress, duint & fromAddress) const;

    std::unique_ptr<QZydis> mDisasm;
    DbgAdapter* mAdapter = nullptr;
    mutable QHash<duint, SlotComment> mCommentCache;
    duint mCsp = 0;
    duint mCbp = 0;
    bool mStackFrozen = false;

    QColor mStackReturnToColor;
    QColor mStackCspColor;
    QColor mStackCspBackgroundColor;
    QColor mStackAddressColor;
    QColor mStackAddressBackgroundColor;
    QColor mStackSelectedAddressColor;
    QColor mStackSelectedAddressBackgroundColor;
    QColor mStackInactiveTextColor;

    QMenu* mContextMenu = nullptr;
    QAction* mGotoCspAction = nullptr;
    QAction* mGotoCbpAction = nullptr;
    QAction* mFollowDisasmAction = nullptr;
    QAction* mFollowMemoryMapAction = nullptr;
    QAction* mFreezeAction = nullptr;
    QAction* mRealignAction = nullptr;
    QAction* mModifyAction = nullptr;
};
