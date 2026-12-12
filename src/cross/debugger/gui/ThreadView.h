#pragma once

#include <BasicView/StdTable.h>

#include "core/DbgAdapter.h"

class QShowEvent;
class QHideEvent;

class ThreadView : public StdTable
{
    Q_OBJECT
public:
    explicit ThreadView(DbgAdapter* adapter, QWidget* parent = nullptr);

    QString paintContent(QPainter* painter, duint row, duint col, int x, int y, int w, int h) override;

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

public slots:
    void onThreadsUpdated(const QVector<DbgThreadInfo> & threads, pid_t currentTid);
    void onSessionEnded();

private slots:
    void onSwitchThread();
    void onSetName();
    void onContextMenu(const QPoint & pos);

private:
    enum
    {
        ColNumber = 0,
        ColThreadId,
        ColFsBase,
        ColRip,
        ColSuspendCount,
        ColPriority,
        ColWaitReason,
        ColUserTime,
        ColKernelTime,
        ColCreationTime,
        ColName,
    };

    void setSelectedSuspended(bool suspended);

    DbgAdapter* mAdapter = nullptr;
    pid_t mCurrentThreadId = 0;
};
