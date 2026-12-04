#include "gui/BreakpointsView.h"

#include <Configuration.h>
#include <Gui/DisassemblyPopup.h>
#include <MiscUtil.h>
#include <QAction>
#include <QMenu>
#include <QPainter>
#include <StringUtil.h>
#include <Utils/MenuBuilder.h>
#include <algorithm>

namespace
{
    QString stateText(const DbgBreakpointInfo & bp)
    {
        if(!bp.enabled)
            return BreakpointsView::tr("Disabled");
        return bp.singleshot ? BreakpointsView::tr("One-time") : BreakpointsView::tr("Enabled");
    }

    QString formatModuleLabel(const duint address, const QString & module)
    {
        char label[MAX_LABEL_SIZE] = "";
        if(DbgGetLabelAt(address, SEG_DEFAULT, label) && label[0] != '\0')
        {
            const QString labelStr = QString::fromUtf8(label);
            if(!module.isEmpty() && !labelStr.startsWith(QLatin1String("JMP.&")))
                return QStringLiteral("<%1.%2>").arg(module, labelStr);
            return QStringLiteral("<%1>").arg(labelStr);
        }
        return module;
    }
}

BreakpointsView::BreakpointsView(Architecture* architecture, DbgAdapter* adapter, QWidget* parent)
    : StdTable(parent)
    , mAdapter(adapter)
    , mDisasm(std::make_unique<QZydis>(static_cast<int>(ConfigUint("Disassembler", "MaxModuleSize")), architecture))
{
    auto charWidth = [this](const int count)
    {
        return getCharWidth() * count + 8;
    };
    addColumnAt(charWidth(10), tr("Type"), false);
    addColumnAt(charWidth(static_cast<int>(sizeof(duint)) * 2 + 2), tr("Address"), true, "", SortBy::AsHex);
    addColumnAt(charWidth(20), tr("Module"), true);
    addColumnAt(charWidth(10), tr("State"), true);
    addColumnAt(charWidth(32), tr("Disassembly"), true);
    addColumnAt(charWidth(6), tr("Hits"), true, "", SortBy::AsInt);
    addColumnAt(charWidth(20), tr("Name"), true);
    enableMultiSelection(true);

    setupContextMenu();

    connect(mAdapter, &DbgAdapter::breakpointsUpdated, this, &BreakpointsView::onBreakpointsUpdated, Qt::QueuedConnection);
    connect(mAdapter, &DbgAdapter::registersUpdated, this, [this](const REGDUMP & regs)
    {
        mRip = regs.regcontext.cip;
        updateViewport();
    }, Qt::QueuedConnection);
    connect(Config(), &Configuration::tokenizerConfigUpdated, this, &BreakpointsView::onTokenizerConfigUpdated);
    connect(this, &AbstractStdTable::contextMenuSignal, this, &BreakpointsView::onContextMenu);
    connect(this, &AbstractStdTable::doubleClickedSignal, this, &BreakpointsView::onFollow);
    connect(this, &AbstractTableView::enterPressedSignal, this, &BreakpointsView::onFollow);
    connect(this, &AbstractStdTable::selectionChanged, this, &BreakpointsView::onSelectionChanged);
    connect(this, &AbstractStdTable::sortChangedSignal, this, &BreakpointsView::onSortChanged);

    Initialize();

    mDisassemblyPopup = new DisassemblyPopup(this, architecture);
}

void BreakpointsView::setupContextMenu()
{
    mMenuBuilder = new MenuBuilder(this, [this](QMenu*)
    {
        return mAdapter->isActive() && !mRows.empty();
    });

    auto hasSelectedBp = [this](QMenu*)
    {
        return primarySelectedBpRow() < getRowCount();
    };

    mMenuBuilder->addAction(makeAction(DIcon("processor64"), tr("Follow in &Disassembler"), [this]
    {
        onFollow();
    }), [this](QMenu*)
    {
        return isValidBp();
    });

    mMenuBuilder->addAction(makeShortcutAction(DIcon("breakpoint_remove"), tr("&Remove"), [this]
    {
        onRemove();
    }, "ActionDeleteBreakpoint"), hasSelectedBp);

    QAction* toggleAction = makeShortcutAction(DIcon("breakpoint_disable"), tr("Disable"), [this]
    {
        onToggleEnabled();
    }, "ActionEnableDisableBreakpoint");
    mMenuBuilder->addAction(toggleAction, [this, toggleAction](QMenu*)
    {
        const duint row = primarySelectedBpRow();
        if(row >= getRowCount())
            return false;
        if(rowEntry(row).bp.enabled)
        {
            toggleAction->setIcon(DIcon("breakpoint_disable"));
            toggleAction->setText(tr("Disable"));
        }
        else
        {
            toggleAction->setIcon(DIcon("breakpoint_enable"));
            toggleAction->setText(tr("Enable"));
        }
        return true;
    });

    mMenuBuilder->addAction(makeAction(DIcon("breakpoint_edit_alt"), tr("Set &Name"), [this]
    {
        onSetName();
    }), [this](QMenu*)
    {
        return isValidBp();
    });

    mMenuBuilder->addAction(makeShortcutAction(DIcon("breakpoint_reset_hitcount"), tr("Reset hit count"), [this]
    {
        onResetHitCount();
    }, "ActionResetHitCountBreakpoint"), [this](QMenu*)
    {
        return hasSelectedWithHits();
    });

    mMenuBuilder->addSeparator();

    QAction* enableAll = makeShortcutAction(DIcon("breakpoint_enable_all"), QString(), [this]
    {
        onEnableAll();
    }, "ActionEnableAllBreakpoints");
    mMenuBuilder->addAction(enableAll, [this, enableAll](QMenu*)
    {
        ElfBugBreakpointType type = ElfBugBreakpoint_Software;
        if(!selectedGroupType(type))
            return false;
        enableAll->setText(tr("Enable all (%1)").arg(bpTypeName(type)));
        return true;
    });

    QAction* disableAll = makeShortcutAction(DIcon("breakpoint_disable_all"), QString(), [this]
    {
        onDisableAll();
    }, "ActionDisableAllBreakpoints");
    mMenuBuilder->addAction(disableAll, [this, disableAll](QMenu*)
    {
        ElfBugBreakpointType type = ElfBugBreakpoint_Software;
        if(!selectedGroupType(type))
            return false;
        disableAll->setText(tr("Disable all (%1)").arg(bpTypeName(type)));
        return true;
    });

    QAction* removeAll = makeShortcutAction(DIcon("breakpoint_remove_all"), QString(), [this]
    {
        onRemoveAll();
    }, "ActionRemoveAllBreakpoints");
    mMenuBuilder->addAction(removeAll, [this, removeAll](QMenu*)
    {
        ElfBugBreakpointType type = ElfBugBreakpoint_Software;
        if(!selectedGroupType(type))
            return false;
        removeAll->setText(tr("Remove all (%1)").arg(bpTypeName(type)));
        return true;
    });

    mMenuBuilder->addSeparator();

    auto* copyMenu = new MenuBuilder(this);
    setupCopyMenu(copyMenu);
    mMenuBuilder->addMenu(makeMenu(DIcon("copy"), tr("&Copy")), copyMenu);
}

void BreakpointsView::updateColors()
{
    StdTable::updateColors();
    mDisasmBackgroundColor = ConfigColor("DisassemblyBackgroundColor");
    mDisasmSelectionColor = ConfigColor("DisassemblySelectionColor");
    mCipBackgroundColor = ConfigColor("ThreadCurrentBackgroundColor");
    mCipColor = ConfigColor("ThreadCurrentColor");
    if(mDisasm)
    {
        ZydisTokenizer::UpdateColors();
        mDisasm->UpdateConfig();
        refreshDisassembly();
    }
}

void BreakpointsView::sortRows(const duint column, const bool ascending)
{
    if(column >= mColumnSortFunctions.size() || mData.empty() || mRows.empty())
        return;

    const auto & sortFn = mColumnSortFunctions.at(column);
    std::stable_sort(mData.begin(), mData.end(), [this, column, ascending, &sortFn](const std::vector<CellData> & a, const std::vector<CellData> & b)
    {
        const auto & aEntry = mRows.at(a.at(ColAddress).userdata);
        const auto & bEntry = mRows.at(b.at(ColAddress).userdata);
        if(aEntry.type != bEntry.type)
            return aEntry.type < bEntry.type;
        if(aEntry.isBreakpoint != bEntry.isBreakpoint)
            return !aEntry.isBreakpoint;
        if(!aEntry.isBreakpoint)
            return false;
        const QString & aText = a.at(column).text;
        const QString & bText = b.at(column).text;
        return ascending ? sortFn(aText, bText) : sortFn(bText, aText);
    });
}

QString BreakpointsView::paintContent(QPainter* painter, const duint row, const duint col, const int x, const int y, const int w, const int h)
{
    if(isSelected(row))
        painter->fillRect(QRect(x, y, w, h), QBrush(col == ColDisasm ? mDisasmSelectionColor : mSelectionColor));
    else if(col == ColDisasm)
        painter->fillRect(QRect(x, y, w, h), QBrush(mDisasmBackgroundColor));

    if(!hasRowEntry(row))
        return getCellContent(row, col);

    const size_t index = rowEntryIndex(row);
    const RowEntry & entry = mRows.at(index);
    QString cellContent = getCellContent(row, col);

    if(!entry.isBreakpoint)
    {
        if(col != ColType)
        {
            const double mid = h / 2.0;
            painter->setPen(mSeparatorColor);
            painter->drawLine(QPointF(x, y + mid), QPointF(x + w, y + mid));
            return {};
        }
        return cellContent;
    }

    if(col == ColAddress && entry.bp.address == mRip && mRip != 0)
    {
        painter->fillRect(QRect(x, y, w, h), QBrush(mCipBackgroundColor));
        painter->setPen(QPen(mCipColor));
        painter->drawText(QRect(x + 4, y, std::max(0, w - 4), h), Qt::AlignVCenter | Qt::AlignLeft, cellContent);
        return {};
    }

    if(col == ColDisasm)
    {
        RichTextPainter::paintRichText(painter, x + 4, y, std::max(0, w - 4), h, 0, mRichDisasm.at(index), mFontMetrics);
        return {};
    }

    return cellContent;
}

void BreakpointsView::showEvent(QShowEvent* event)
{
    StdTable::showEvent(event);
    mAdapter->setBreakpointListVisible(true);
}

void BreakpointsView::hideEvent(QHideEvent* event)
{
    mAdapter->setBreakpointListVisible(false);
    StdTable::hideEvent(event);
}

duint BreakpointsView::getAddressForPosition(const int x, const int y)
{
    if(y <= getHeaderHeight())
        return 0;
    const duint col = getColumnIndexFromX(x);
    if(col != ColAddress && col != ColDisasm)
        return 0;
    const duint row = getTableOffset() + getIndexOffsetFromY(transY(y));
    if(!isValidBp(row))
        return 0;
    return rowEntry(row).bp.address;
}

void BreakpointsView::onBreakpointsUpdated(const QVector<DbgBreakpointInfo> & breakpoints)
{
    if(!mAdapter->isActive())
    {
        onSessionEnded();
        return;
    }

    const bool wasEmpty = mRows.empty();
    const bool singleSelection = mSelection.fromIndex == mSelection.toIndex;
    const bool hadSelectedBp = singleSelection && isValidBp();
    const duint prevAddr = hadSelectedBp ? rowEntry(getInitialSelection()).bp.address : 0;
    const ElfBugBreakpointType prevType = hadSelectedBp ? rowEntry(getInitialSelection()).type : ElfBugBreakpoint_Software;

    QVector<DbgBreakpointInfo> grouped = breakpoints;
    std::stable_sort(grouped.begin(), grouped.end(), [](const DbgBreakpointInfo & a, const DbgBreakpointInfo & b)
    {
        return a.type < b.type;
    });

    mRows.clear();
    mRichDisasm.clear();
    mRows.reserve(static_cast<size_t>(grouped.size()) + 1);
    mRichDisasm.reserve(static_cast<size_t>(grouped.size()) + 1);

    bool hasGroup = false;
    ElfBugBreakpointType lastType = ElfBugBreakpoint_Software;
    for(const DbgBreakpointInfo & bp : grouped)
    {
        if(!hasGroup || lastType != bp.type)
        {
            hasGroup = true;
            lastType = bp.type;

            RowEntry header;
            header.isBreakpoint = false;
            header.type = bp.type;
            mRows.push_back(header);
            mRichDisasm.emplace_back();
        }

        RowEntry item;
        item.isBreakpoint = true;
        item.type = bp.type;
        item.bp = bp;
        mRows.push_back(item);
        mRichDisasm.emplace_back();
    }

    setRowCount(mRows.size());
    for(size_t i = 0; i < mRows.size(); ++i)
    {
        const auto row = static_cast<duint>(i);
        const RowEntry & entry = mRows[i];
        if(!entry.isBreakpoint)
        {
            setCellContent(row, ColType, bpTypeName(entry.type), static_cast<duint>(entry.type));
            setCellContent(row, ColAddress, QString(), row);
            setCellContent(row, ColModule, QString());
            setCellContent(row, ColState, QString());
            setCellContent(row, ColDisasm, QString());
            setCellContent(row, ColHits, QString());
            setCellContent(row, ColName, QString());
        }
        else
        {
            const QString disasmText = disassembleAt(entry.bp.address, mRichDisasm[i]);
            setCellContent(row, ColType, QString(), static_cast<duint>(entry.type));
            setCellContent(row, ColAddress, ToPtrString(entry.bp.address), row);
            setCellContent(row, ColModule, formatModuleLabel(entry.bp.address, entry.bp.module));
            setCellContent(row, ColState, stateText(entry.bp));
            setCellContent(row, ColDisasm, disasmText);
            setCellContent(row, ColHits, QString::number(entry.bp.hitCount));
            setCellContent(row, ColName, entry.bp.name);
        }
    }

    const duint rowCount = getRowCount();
    if(rowCount == 0)
    {
        setTableOffset(0);
    }
    else
    {
        const duint viewable = getViewableRowsCount();
        const duint maxOffset = (viewable > 0 && rowCount > viewable) ? (rowCount - viewable + 1) : 0;
        if(getTableOffset() > maxOffset)
            setTableOffset(maxOffset);
    }

    reloadData();

    if(mDisassemblyPopup && mDisassemblyPopup->getAddress() != 0)
    {
        const duint popupAddr = mDisassemblyPopup->getAddress();
        const bool stillPresent = std::any_of(mRows.begin(), mRows.end(), [popupAddr](const RowEntry & e)
        {
            return e.isBreakpoint && e.bp.address == popupAddr;
        });
        if(!stillPresent)
            mDisassemblyPopup->hide();
    }

    if(rowCount == 0)
    {
        mHasSelectedBp = false;
        setSingleSelection(0);
    }
    else
    {
        if(hadSelectedBp)
        {
            duint found = rowCount;
            for(duint r = 0; r < rowCount; ++r)
            {
                const RowEntry & entry = rowEntry(r);
                if(entry.isBreakpoint && entry.type == prevType && entry.bp.address == prevAddr)
                {
                    found = r;
                    break;
                }
            }
            if(found < rowCount)
                setSingleSelection(found);
            else if(getInitialSelection() >= rowCount)
                setSingleSelection(rowCount - 1);
            else
                onSelectionChanged();
        }
        else if(wasEmpty && rowCount > 1)
        {
            setSingleSelection(1);
        }
        else if(singleSelection)
        {
            if(getInitialSelection() >= rowCount)
                setSingleSelection(rowCount - 1);
            else
                onSelectionChanged();
        }
        else
        {
            const duint lastRow = rowCount - 1;
            mSelection.fromIndex = std::min(mSelection.fromIndex, lastRow);
            mSelection.toIndex = std::min(mSelection.toIndex, lastRow);
            mSelection.firstSelectedIndex = std::min(mSelection.firstSelectedIndex, lastRow);
            onSelectionChanged();
        }
    }

    updateViewport();
}

void BreakpointsView::onSessionEnded()
{
    if(mDisassemblyPopup)
        mDisassemblyPopup->hide();
    mRip = 0;
    mHasSelectedBp = false;
    mSelectedAddr = 0;
    mRows.clear();
    mRichDisasm.clear();
    setRowCount(0);
    setTableOffset(0);
    setSingleSelection(0);
    reloadData();
}

void BreakpointsView::onTokenizerConfigUpdated()
{
    mDisasm->UpdateConfig();
    refreshDisassembly();
}

void BreakpointsView::onSelectionChanged()
{
    if(mSelection.fromIndex == mSelection.toIndex && isValidBp())
    {
        const RowEntry & entry = rowEntry(getInitialSelection());
        mHasSelectedBp = true;
        mSelectedAddr = entry.bp.address;
        mSelectedType = entry.type;
    }
    else
    {
        mHasSelectedBp = false;
    }
}

void BreakpointsView::onSortChanged()
{
    if(!mHasSelectedBp)
        return;
    const duint rowCount = getRowCount();
    for(duint r = 0; r < rowCount; ++r)
    {
        const RowEntry & entry = rowEntry(r);
        if(entry.isBreakpoint && entry.type == mSelectedType && entry.bp.address == mSelectedAddr)
        {
            scrollSelect(r);
            updateViewport();
            return;
        }
    }
}

void BreakpointsView::onContextMenu(const QPoint & pos)
{
    QMenu menu(this);
    mMenuBuilder->build(&menu);
    if(!menu.actions().isEmpty())
        menu.exec(mapToGlobal(pos));
}

void BreakpointsView::onFollow()
{
    if(!mAdapter->isActive() || !isValidBp())
        return;
    const duint addr = rowEntry(getInitialSelection()).bp.address;
    if(!mAdapter->isValidPtr(addr))
        return;
    emit followDisasmRequested(addr);
}

void BreakpointsView::onRemove()
{
    if(!mAdapter->isActive() || mRows.empty())
        return;
    QVector<duint> addresses;
    for(const duint row : selectedBpRows())
        addresses.push_back(rowEntry(row).bp.address);
    for(const duint addr : addresses)
        mAdapter->deleteBreakpoint(addr);
}

void BreakpointsView::onToggleEnabled()
{
    if(!mAdapter->isActive() || mRows.empty())
        return;
    const duint primaryRow = primarySelectedBpRow();
    if(primaryRow >= getRowCount())
        return;
    const bool targetEnabled = !rowEntry(primaryRow).bp.enabled;
    QVector<duint> addresses;
    for(const duint row : selectedBpRows())
    {
        if(rowEntry(row).bp.enabled != targetEnabled)
            addresses.push_back(rowEntry(row).bp.address);
    }
    for(const duint addr : addresses)
        mAdapter->setBreakpointEnabled(addr, targetEnabled);
}

void BreakpointsView::onSetName()
{
    if(!mAdapter->isActive() || !isValidBp())
        return;
    const duint row = getInitialSelection();
    const duint addr = rowEntry(row).bp.address;
    QString name = rowEntry(row).bp.name;
    if(!SimpleInputBox(this, tr("Breakpoint name - %1").arg(ToPtrString(addr)), name, name, QString()))
        return;
    if(!mAdapter->isActive() || !mAdapter->hasBreakpoint(addr))
        return;
    mAdapter->setBreakpointName(addr, name);
}

void BreakpointsView::onResetHitCount()
{
    if(!mAdapter->isActive() || mRows.empty())
        return;
    QVector<duint> addresses;
    for(const duint row : selectedBpRows())
    {
        if(rowEntry(row).bp.hitCount > 0)
            addresses.push_back(rowEntry(row).bp.address);
    }
    for(const duint addr : addresses)
        mAdapter->resetBreakpointHitCount(addr);
}

void BreakpointsView::onEnableAll()
{
    if(!mAdapter->isActive() || mRows.empty())
        return;
    mAdapter->setAllBreakpointsEnabled(true);
}

void BreakpointsView::onDisableAll()
{
    if(!mAdapter->isActive() || mRows.empty())
        return;
    mAdapter->setAllBreakpointsEnabled(false);
}

void BreakpointsView::onRemoveAll()
{
    if(!mAdapter->isActive() || mRows.empty())
        return;
    mAdapter->deleteAllBreakpoints();
}

QString BreakpointsView::disassembleAt(const duint address, RichTextPainter::List & rich)
{
    rich.clear();
    uint8_t buffer[MAX_DISASM_BUFFER] = {};
    duint readSize = sizeof(buffer);
    bool ok = mAdapter->read(address, buffer, readSize);
    if(!ok)
    {
        duint rangeBase = 0;
        duint rangeSize = 0;
        if(mAdapter->getRange(address, rangeBase, rangeSize) && address >= rangeBase)
        {
            const duint avail = rangeSize - (address - rangeBase);
            if(avail > 0 && avail < readSize)
            {
                readSize = avail;
                ok = mAdapter->read(address, buffer, readSize);
            }
        }
    }

    if(!ok)
    {
        RichTextPainter::CustomRichText_t err;
        err.underline = false;
        err.flags = RichTextPainter::FlagColor;
        err.textColor = mTextColor;
        err.text = tr("Failed to read: %1").arg(ToPtrString(address));
        rich.push_back(err);
        return err.text;
    }

    const Instruction_t instr = mDisasm->DisassembleAt(buffer, readSize, 0, address);
    ZydisTokenizer::TokenToRichText(instr.tokens, rich, nullptr);
    QString text;
    for(const auto & token : rich)
        text += token.text;
    return text;
}

void BreakpointsView::refreshDisassembly()
{
    if(mRows.empty())
        return;
    for(duint r = 0; r < getRowCount(); ++r)
    {
        if(!isValidBp(r))
            continue;
        const size_t idx = rowEntryIndex(r);
        const DbgBreakpointInfo & bp = mRows.at(idx).bp;
        RichTextPainter::List rich;
        const QString text = disassembleAt(bp.address, rich);
        mRichDisasm[idx] = std::move(rich);
        setCellContent(r, ColModule, formatModuleLabel(bp.address, bp.module));
        setCellContent(r, ColDisasm, text);
    }
    reloadData();
    if(mSort.column == ColDisasm || mSort.column == ColModule)
    {
        if(mHasSelectedBp)
            onSortChanged();
        else
            onSelectionChanged();
    }
}

bool BreakpointsView::hasRowEntry(const duint row) const
{
    if(row >= mData.size() || ColAddress >= mData.at(row).size())
        return false;
    return mData.at(row).at(ColAddress).userdata < mRows.size();
}

size_t BreakpointsView::rowEntryIndex(const duint row) const
{
    return static_cast<size_t>(mData.at(row).at(ColAddress).userdata);
}

const BreakpointsView::RowEntry & BreakpointsView::rowEntry(const duint row) const
{
    return mRows.at(rowEntryIndex(row));
}

bool BreakpointsView::isValidBp(const duint row) const
{
    return hasRowEntry(row) && rowEntry(row).isBreakpoint;
}

bool BreakpointsView::isValidBp() const
{
    return isValidBp(getInitialSelection());
}

QVector<duint> BreakpointsView::selectedBpRows() const
{
    QVector<duint> rows;
    const duint rowCount = getRowCount();
    if(rowCount == 0 || mRows.empty() || mSelection.fromIndex >= rowCount)
        return rows;
    const duint last = std::min(mSelection.toIndex, rowCount - 1);
    if(last < mSelection.fromIndex)
        return rows;
    rows.reserve(static_cast<int>(last - mSelection.fromIndex + 1));
    for(duint r = mSelection.fromIndex; r <= last; ++r)
    {
        if(isValidBp(r))
            rows.push_back(r);
    }
    return rows;
}

duint BreakpointsView::primarySelectedBpRow() const
{
    if(isValidBp())
        return getInitialSelection();
    const QVector<duint> rows = selectedBpRows();
    return rows.isEmpty() ? getRowCount() : rows.first();
}

bool BreakpointsView::hasSelectedWithHits() const
{
    const QVector<duint> rows = selectedBpRows();
    return std::any_of(rows.begin(), rows.end(), [this](const duint row)
    {
        return rowEntry(row).bp.hitCount > 0;
    });
}

bool BreakpointsView::selectedGroupType(ElfBugBreakpointType & type) const
{
    const duint sel = getInitialSelection();
    if(hasRowEntry(sel))
    {
        type = rowEntry(sel).type;
        return true;
    }
    if(!mRows.empty())
    {
        type = mRows.front().type;
        return true;
    }
    return false;
}

QString BreakpointsView::bpTypeName(const ElfBugBreakpointType type)
{
    switch(type)
    {
    case ElfBugBreakpoint_Software:
        return tr("Software");
    default:
        return tr("Unknown");
    }
}
