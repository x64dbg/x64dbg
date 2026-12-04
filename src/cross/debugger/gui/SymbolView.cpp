#include "gui/SymbolView.h"

#include <BasicView/StdIconSearchListView.h>
#include <BasicView/StdSearchListView.h>
#include <Configuration.h>
#include <Gui/DisassemblyPopup.h>
#include <MiscUtil.h>
#include <QAction>
#include <QCheckBox>
#include <QCoreApplication>
#include <QEvent>
#include <QLineEdit>
#include <QMenu>
#include <QSplitter>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <StringUtil.h>
#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace
{
    enum ModuleColumn
    {
        ColModBase = 0,
        ColModName,
        ColModParty,
        ColModSymbols,
        ColModPath,
    };

    enum SymbolColumn
    {
        ColSymAddress = 0,
        ColSymType,
        ColSymName,
        ColSymDecorated,
    };

    void clampTableOffset(AbstractStdTable* table)
    {
        const duint rowCount = table->getRowCount();
        if(rowCount == 0)
        {
            table->setTableOffset(0);
            return;
        }
        const duint viewable = table->getViewableRowsCount();
        const duint maxOffset = (viewable > 0 && rowCount > viewable) ? (rowCount - viewable + 1) : 0;
        if(table->getTableOffset() > maxOffset)
            table->setTableOffset(maxOffset);
    }

    void resetTable(StdTable* table)
    {
        table->setRowCount(0);
        table->setSingleSelection(0);
        table->setTableOffset(0);
        table->reloadData();
    }

    void stopSearchTimers(SearchListView* view)
    {
        for(auto* timer : view->findChildren<QTimer*>(QString(), Qt::FindDirectChildrenOnly))
            timer->stop();
    }

    void unlockSearchBox(SearchListView* view)
    {
        if(!view->isSearchBoxLocked())
            return;
        for(auto* check : view->findChildren<QCheckBox*>())
        {
            if(!check->isTristate() && check->isChecked())
                check->setChecked(false);
        }
    }

    template<typename Selection>
    void remapSelectionAfterSort(Selection & selection, const std::vector<size_t> & index)
    {
        const size_t n = index.size();
        if(selection.firstSelectedIndex >= n)
            return;

        std::vector<duint> inv(n);
        for(size_t i = 0; i < n; ++i)
            inv[index[i]] = static_cast<duint>(i);

        const duint newFirst = inv[selection.firstSelectedIndex];
        const duint lo = std::min(selection.fromIndex, selection.toIndex);
        const duint hi = std::max(selection.fromIndex, selection.toIndex);
        if(lo == hi || hi >= n)
        {
            selection.firstSelectedIndex = newFirst;
            selection.fromIndex = newFirst;
            selection.toIndex = newFirst;
            return;
        }

        duint newMin = inv[lo];
        duint newMax = inv[lo];
        for(duint r = lo + 1; r <= hi; ++r)
        {
            newMin = std::min(newMin, inv[r]);
            newMax = std::max(newMax, inv[r]);
        }
        selection.firstSelectedIndex = newFirst;
        if(newMax - newMin == hi - lo)
        {
            selection.fromIndex = newMin;
            selection.toIndex = newMax;
        }
        else
        {
            selection.fromIndex = newFirst;
            selection.toIndex = newFirst;
        }
    }

    class ModuleTable final : public StdIconTable
    {
    public:
        ModuleTable()
        {
            setIconColumn(ColModParty);
            ModuleTable::updateColors();
        }

        void updateColors() override
        {
            StdIconTable::updateColors();
            mSymbolUserTextColor = ConfigColor("SymbolUserTextColor");
            mSymbolSystemTextColor = ConfigColor("SymbolSystemTextColor");
            mSymbolUnloadedTextColor = ConfigColor("SymbolUnloadedTextColor");
            mSymbolLoadedTextColor = ConfigColor("SymbolLoadedTextColor");
        }

        QColor getCellColor(const duint row, const duint col) override
        {
            if(col == ColModParty || col == ColModPath)
                return getCellUserdata(row, ColModParty) == ElfBugParty_System
                       ? mSymbolSystemTextColor
                       : mSymbolUserTextColor;
            if(col == ColModName || col == ColModSymbols)
                return getCellUserdata(row, ColModSymbols) > 0
                       ? mSymbolLoadedTextColor
                       : mSymbolUnloadedTextColor;
            return mTextColor;
        }

        QString paintContent(QPainter* painter, const duint row, const duint col,
                             const int x, const int y, const int w, const int h) override
        {
            if(row >= getRowCount())
                return {};
            return StdIconTable::paintContent(painter, row, col, x, y, w, h);
        }

        void sortRows(const duint column, const bool ascending) override
        {
            if(column >= mColumnSortFunctions.size() || mData.size() < 2)
                return;

            const auto & sortFn = mColumnSortFunctions[column];
            auto rowLess = [column, ascending, &sortFn](const std::vector<CellData> & a,
                           const std::vector<CellData> & b) -> bool
            {
                if(column == ColModBase || column == ColModSymbols)
                {
                    return ascending
                    ? a[column].userdata < b[column].userdata
                    : b[column].userdata < a[column].userdata;
                }
                return ascending
                ? sortFn(a[column].text, b[column].text)
                : sortFn(b[column].text, a[column].text);
            };
            if(std::is_sorted(mData.begin(), mData.end(), rowLess))
                return;

            std::vector<size_t> index(mData.size());
            for(size_t i = 0; i < index.size(); ++i)
                index[i] = i;
            std::stable_sort(index.begin(), index.end(), [this, &rowLess](const size_t a, const size_t b)
            {
                return rowLess(mData[a], mData[b]);
            });

            auto prevData = std::move(mData);
            auto prevIcons = std::move(mIcon);
            mData.resize(index.size());
            mIcon.resize(index.size());
            for(size_t i = 0; i < index.size(); ++i)
            {
                mData[i] = std::move(prevData[index[i]]);
                mIcon[i] = std::move(prevIcons[index[i]]);
            }
            remapSelectionAfterSort(mSelection, index);
        }

    private:
        QColor mSymbolUserTextColor;
        QColor mSymbolSystemTextColor;
        QColor mSymbolUnloadedTextColor;
        QColor mSymbolLoadedTextColor;
    };

    class SymbolTable final : public StdTable
    {
    public:
        QString paintContent(QPainter* painter, const duint row, const duint col,
                             const int x, const int y, const int w, const int h) override
        {
            if(row >= getRowCount())
                return {};
            return StdTable::paintContent(painter, row, col, x, y, w, h);
        }

        void sortRows(const duint column, const bool ascending) override
        {
            if(column >= mColumnSortFunctions.size() || mData.size() < 2)
                return;

            const auto & sortFn = mColumnSortFunctions[column];
            auto rowLess = [column, ascending, &sortFn](const std::vector<CellData> & a,
                           const std::vector<CellData> & b) -> bool
            {
                if(column == ColSymAddress)
                {
                    return ascending
                    ? a[column].userdata < b[column].userdata
                    : b[column].userdata < a[column].userdata;
                }
                return ascending
                ? sortFn(a[column].text, b[column].text)
                : sortFn(b[column].text, a[column].text);
            };
            if(std::is_sorted(mData.begin(), mData.end(), rowLess))
                return;

            std::vector<size_t> index(mData.size());
            for(size_t i = 0; i < index.size(); ++i)
                index[i] = i;
            std::stable_sort(index.begin(), index.end(), [this, &rowLess](const size_t a, const size_t b)
            {
                return rowLess(mData[a], mData[b]);
            });

            auto prevData = std::move(mData);
            mData.resize(index.size());
            for(size_t i = 0; i < index.size(); ++i)
                mData[i] = std::move(prevData[index[i]]);
            remapSelectionAfterSort(mSelection, index);
        }

    protected:
        duint getAddressForPosition(const int x, const int y) override
        {
            if(getColumnIndexFromX(x) != ColSymAddress)
                return 0;
            const duint row = getTableOffset() + getIndexOffsetFromY(transY(y));
            if(row >= getRowCount())
                return 0;
            return getCellUserdata(row, ColSymAddress);
        }
    };

    QString symbolKindText(const ElfBugSymbolKind kind)
    {
        switch(kind)
        {
        case ElfBugSymbol_Function:
            return SymbolView::tr("Function");
        case ElfBugSymbol_Object:
            return SymbolView::tr("Object");
        case ElfBugSymbol_PltStub:
            return SymbolView::tr("PLT");
        case ElfBugSymbol_Import:
            return SymbolView::tr("Import");
        case ElfBugSymbol_Other:
        default:
            return SymbolView::tr("Symbol");
        }
    }

    bool moduleEqual(const ElfBugModuleInfo & a, const ElfBugModuleInfo & b)
    {
        return a.base == b.base &&
               a.size == b.size &&
               a.party == b.party &&
               a.symbol_count == b.symbol_count &&
               std::strcmp(a.name, b.name) == 0 &&
               std::strcmp(a.path, b.path) == 0;
    }

    bool modulesEqual(const std::vector<ElfBugModuleInfo> & a, const std::vector<ElfBugModuleInfo> & b)
    {
        if(a.size() != b.size())
            return false;
        for(size_t i = 0; i < a.size(); ++i)
        {
            if(!moduleEqual(a[i], b[i]))
                return false;
        }
        return true;
    }

    const ElfBugModuleInfo* findModuleByBase(const std::vector<ElfBugModuleInfo> & modules, const duint base)
    {
        for(const auto & mod : modules)
        {
            if(mod.base == base)
                return &mod;
        }
        return nullptr;
    }

    // Prefer the module's first executable segment when following a module in Disassembly,
    // since ELF load bases typically begin with the read-only ELF header (and may have
    // alignment holes or PROT_NONE guard pages between PT_LOAD[0] and .text).
    duint moduleCodeAddress(DbgAdapter* adapter, const duint modBase, const duint modSize)
    {
        if(!adapter || modBase == 0)
            return modBase;

        const duint modEnd = (modSize != 0 && modBase <= ~static_cast<duint>(0) - modSize)
                             ? (modBase + modSize)
                             : 0;
        constexpr duint kPageSize = 0x1000;
        duint addr = modBase;
        for(int step = 0; step < 64; ++step)
        {
            if(adapter->isCodePtr(addr))
                return addr;

            duint segBase = 0;
            duint segSize = 0;
            duint next = 0;
            if(adapter->getRange(addr, segBase, segSize) && segSize != 0)
            {
                next = segBase + segSize;
            }
            else if(modEnd != 0)
            {
                next = addr + kPageSize;
            }
            else
            {
                break;
            }
            if(next <= addr)
                break;
            if(modEnd != 0)
            {
                if(next >= modEnd)
                    break;
            }
            else
            {
                duint nextModBase = 0;
                if(!adapter->modBaseFromAddr(next, nextModBase) || nextModBase != modBase)
                    break;
            }
            addr = next;
        }
        return modBase;
    }
}

SymbolView::SymbolView(Architecture* architecture, DbgAdapter* adapter, QWidget* parent)
    : QWidget(parent)
    , mAdapter(adapter)
    , mUndecorate(ConfigBool("Engine", "UndecorateSymbolNames"))
{
    mModuleList = new StdIconSearchListView(
        this, true, false, new StdTableSearchList(new ModuleTable(), new ModuleTable()));
    mModuleList->setAccessibleName(tr("Modules"));
    mModuleList->enableMultiSelection(true);
    mModuleList->setAddressColumn(ColModBase, true);
    mModuleList->stdList()->setAddressLabel(false);
    mModuleList->stdSearchList()->setAddressLabel(false);
    mModuleList->setSearchStartCol(ColModBase);
    {
        const int charwidth = mModuleList->getCharWidth();
        mModuleList->addColumnAt(8 + charwidth * 2 * static_cast<int>(sizeof(duint)), tr("Base"), true, "", StdTable::SortBy::AsHex);
        mModuleList->addColumnAt(8 + charwidth * 24, tr("Module"), true);
        mModuleList->addColumnAt(charwidth * 9 + 16, tr("Party"), true);
        mModuleList->addColumnAt(8 + charwidth * 8, tr("Symbols"), true, "", StdTable::SortBy::AsInt);
        mModuleList->addColumnAt(8 + charwidth * 48, tr("Path"), true);
    }

    mSymbolList = new StdSearchListView(
        this, true, true, new StdTableSearchList(new SymbolTable(), new SymbolTable()));
    mSymbolList->setAccessibleName(tr("Symbols"));
    mSymbolList->enableMultiSelection(true);
    mSymbolList->setAddressColumn(ColSymAddress, false);
    mSymbolList->stdList()->setAddressLabel(false);
    mSymbolList->stdSearchList()->setAddressLabel(false);
    {
        const int charwidth = mSymbolList->getCharWidth();
        mSymbolList->addColumnAt(8 + charwidth * 2 * static_cast<int>(sizeof(duint)), tr("Address"), true, "", StdTable::SortBy::AsHex);
        mSymbolList->addColumnAt(8 + charwidth * 9, tr("Type"), true);
        mSymbolList->addColumnAt(8 + charwidth * 56, tr("Symbol"), true);
        mSymbolList->addColumnAt(8 + charwidth * 48, tr("Decorated"), true);
    }
    mSymbolList->setSearchStartCol(ColSymType);

    new DisassemblyPopup(mSymbolList->stdList(), architecture);
    new DisassemblyPopup(mSymbolList->stdSearchList(), architecture);

    if(auto* searchBox = mSymbolList->findChild<QLineEdit*>())
        connect(searchBox, &QLineEdit::textEdited, this, [this] { dismissPopups(); });

    mSelectionTimer = new QTimer(this);
    mSelectionTimer->setSingleShot(true);
    mSelectionTimer->setInterval(0);
    connect(mSelectionTimer, &QTimer::timeout, this, [this]
    {
        if(!mUpdatingModules && selectedModuleBases() != mLoadedBases)
            loadSymbolsForSelection(true);
    });

    const auto splitter = new QSplitter(Qt::Horizontal, this);
    splitter->addWidget(mModuleList);
    splitter->addWidget(mSymbolList);
    splitter->setStretchFactor(0, 40);
    splitter->setStretchFactor(1, 100);
    splitter->setChildrenCollapsible(false);

    const auto layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(splitter);

    setupActions();

    connect(mModuleList, &SearchListView::selectionChanged, this, &SymbolView::onModuleSelectionChanged);
    connect(mModuleList, &SearchListView::emptySearchResult, this, &SymbolView::onModuleEmptySearch);
    connect(mModuleList, &SearchListView::listContextMenuSignal, this, &SymbolView::onModuleContextMenu);
    connect(mModuleList, &SearchListView::enterPressedSignal, this, &SymbolView::onFollowModule);
    connect(mModuleList->stdList(), &AbstractStdTable::sortChangedSignal, this, &SymbolView::onModuleSortChanged);
    connect(mModuleList->stdSearchList(), &AbstractStdTable::sortChangedSignal, this, &SymbolView::onModuleSortChanged);

    connect(mSymbolList, &SearchListView::listContextMenuSignal, this, &SymbolView::onSymbolContextMenu);
    connect(mSymbolList, &SearchListView::enterPressedSignal, this, &SymbolView::onSymbolActivated);
    connect(mSymbolList->stdList(), &AbstractStdTable::sortChangedSignal, this, [this] { dismissPopups(); });
    connect(mSymbolList->stdSearchList(), &AbstractStdTable::sortChangedSignal, this, [this] { dismissPopups(); });

    connect(mAdapter, &DbgAdapter::breakpointsChanged, this, &SymbolView::onBreakpointsChanged, Qt::QueuedConnection);
}

SymbolView::~SymbolView()
{
    // Wait for any SearchListView FlickerThread before child destruction.
    for(auto* thread : findChildren<QThread*>())
        thread->wait();
}

void SymbolView::focusModuleList()
{
    mModuleList->setFocus();
}

void SymbolView::setupActions()
{
    const QIcon disasmIcon = DIcon("processor64");

    mFollowModuleAction = new QAction(disasmIcon, tr("&Follow in Disassembler"), this);
    connect(mFollowModuleAction, &QAction::triggered, this, &SymbolView::onFollowModule);

    mFollowModuleDumpAction = new QAction(DIcon("dump"), tr("Follow in &Dump"), this);
    connect(mFollowModuleDumpAction, &QAction::triggered, this, &SymbolView::onFollowModuleDump);

    mFollowModuleMemMapAction = new QAction(DIcon("memmap_find_address_page"), tr("Follow in &Memory Map"), this);
    mFollowModuleMemMapAction->setShortcut(ConfigShortcut("ActionFollowMemMap"));
    mFollowModuleMemMapAction->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    mModuleList->addAction(mFollowModuleMemMapAction);
    connect(mFollowModuleMemMapAction, &QAction::triggered, this, &SymbolView::onFollowModuleMemoryMap);

    mCopyModulePathAction = new QAction(DIcon("copyfilepath"), tr("Copy File &Path"), this);
    connect(mCopyModulePathAction, &QAction::triggered, this, &SymbolView::onCopyModulePath);

    mFollowSymbolAction = new QAction(disasmIcon, tr("&Follow in Disassembler"), this);
    connect(mFollowSymbolAction, &QAction::triggered, this, &SymbolView::onFollowSymbol);

    mFollowSymbolDumpAction = new QAction(DIcon("dump"), tr("Follow in &Dump"), this);
    connect(mFollowSymbolDumpAction, &QAction::triggered, this, &SymbolView::onFollowSymbolDump);

    mFollowSymbolImportAction = new QAction(DIcon("import"), tr("Follow &Imported Address"), this);
    connect(mFollowSymbolImportAction, &QAction::triggered, this, &SymbolView::onFollowSymbolImport);

    mToggleBreakpointAction = new QAction(DIcon("breakpoint"), tr("Toggle &Breakpoint"), this);
    mToggleBreakpointAction->setShortcut(ConfigShortcut("ActionToggleBreakpoint"));
    mToggleBreakpointAction->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    mSymbolList->addAction(mToggleBreakpointAction);
    connect(mToggleBreakpointAction, &QAction::triggered, this, &SymbolView::onToggleBreakpoint);
}

void SymbolView::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    if(mDirty)
        refreshModules();
}

void SymbolView::onSymbolsUpdated()
{
    if(!isVisible())
    {
        mDirty = true;
        return;
    }
    refreshModules();
}

void SymbolView::onSessionEnded()
{
    mSelectionTimer->stop();
    mDirty = true;
    mModules.clear();
    mLoadedBases.clear();
    dismissPopups();

    mUpdatingModules = true;
    stopSearchTimers(mModuleList);
    mModuleList->clearFilter();
    resetTable(mModuleList->stdList());
    resetTable(mModuleList->stdSearchList());
    mUpdatingModules = false;

    stopSearchTimers(mSymbolList);
    unlockSearchBox(mSymbolList);
    mSymbolList->clearFilter();
    clearSymbols();
}

void SymbolView::onBreakpointsChanged()
{
    if(!isVisible())
    {
        mDirty = true;
        return;
    }
    mSymbolList->mCurList->reloadData();
}

void SymbolView::dismissPopups()
{
    QEvent leave(QEvent::Leave);
    QCoreApplication::sendEvent(mSymbolList->stdList(), &leave);
    QCoreApplication::sendEvent(mSymbolList->stdSearchList(), &leave);
}

void SymbolView::restoreModuleSelection(const std::vector<duint> & wantedBases, const bool scrollIntoView)
{
    AbstractStdTable* curModList = mModuleList->mCurList;
    const duint rowCount = curModList->getRowCount();
    if(rowCount == 0)
        return;

    std::vector<duint> matched;
    if(!wantedBases.empty())
    {
        for(duint row = 0; row < rowCount; ++row)
        {
            const duint base = curModList->getCellUserdata(row, ColModBase);
            if(std::find(wantedBases.begin(), wantedBases.end(), base) != wantedBases.end())
                matched.push_back(row);
        }
    }

    const duint primaryRow = !matched.empty() ? matched.front() : 0;
    if(scrollIntoView)
        curModList->scrollSelect(primaryRow);
    else
        curModList->setSingleSelection(primaryRow);

    if(matched.size() > 1 && matched.back() - matched.front() + 1 == matched.size())
        curModList->expandSelectionUpTo(matched.back());
}

void SymbolView::refreshModules()
{
    if(!mAdapter || !mAdapter->isActive())
        return;
    mSelectionTimer->stop();
    mDirty = false;

    const bool undecorate = ConfigBool("Engine", "UndecorateSymbolNames");
    const bool undecorateChanged = undecorate != mUndecorate;
    mUndecorate = undecorate;

    std::vector<ElfBugModuleInfo> modules = mAdapter->moduleList();
    if(modulesEqual(modules, mModules))
    {
        const bool selectionChanged = selectedModuleBases() != mLoadedBases;
        if(undecorateChanged || selectionChanged)
            loadSymbolsForSelection(selectionChanged);
        else
        {
            mModuleList->mCurList->reloadData();
            mSymbolList->mCurList->reloadData();
        }
        return;
    }

    const std::vector<duint> prevSelected = selectedModuleBases();
    const std::vector<ElfBugModuleInfo> prevModules = std::move(mModules);
    mModules = std::move(modules);

    const QString userText = tr("User");
    const QString systemText = tr("System");
    const QIcon userIcon = DIcon("markasuser");
    const QIcon systemIcon = DIcon("markassystem");

    mUpdatingModules = true;
    StdTable* modTable = mModuleList->stdList();
    modTable->setRowCount(static_cast<duint>(mModules.size()));
    clampTableOffset(modTable);
    for(duint i = 0; i < mModules.size(); ++i)
    {
        const ElfBugModuleInfo & mod = mModules[i];
        const bool isSystem = mod.party == ElfBugParty_System;
        modTable->setCellContent(i, ColModBase, ToPtrString(mod.base), mod.base);
        modTable->setCellContent(i, ColModName, QString::fromUtf8(mod.name));
        modTable->setCellContent(i, ColModParty, isSystem ? systemText : userText, static_cast<duint>(mod.party));
        mModuleList->setRowIcon(static_cast<int>(i), isSystem ? systemIcon : userIcon);
        modTable->setCellContent(i, ColModSymbols, QString::number(mod.symbol_count), mod.symbol_count);
        modTable->setCellContent(i, ColModPath, QString::fromUtf8(mod.path));
    }

    modTable->reloadData();
    if(mModuleList->mCurList == mModuleList->stdSearchList())
    {
        mModuleList->refreshSearchList();
        clampTableOffset(mModuleList->stdSearchList());
    }

    restoreModuleSelection(prevSelected, false);
    mUpdatingModules = false;

    const std::vector<duint> curSelected = selectedModuleBases();
    bool selectedModuleChanged = false;
    for(const duint base : curSelected)
    {
        const ElfBugModuleInfo* prevMod = findModuleByBase(prevModules, base);
        const ElfBugModuleInfo* curMod = findModuleByBase(mModules, base);
        if(!prevMod || !curMod || !moduleEqual(*prevMod, *curMod))
        {
            selectedModuleChanged = true;
            break;
        }
    }

    if(undecorateChanged || selectedModuleChanged || curSelected != mLoadedBases)
        loadSymbolsForSelection(false);
    else
        mSymbolList->mCurList->reloadData();
}

void SymbolView::onModuleSelectionChanged(const duint /*row*/)
{
    if(mUpdatingModules || selectedModuleBases() == mLoadedBases)
        return;
    mSelectionTimer->start();
}

void SymbolView::onModuleSortChanged()
{
    if(mUpdatingModules)
        return;
    mSelectionTimer->stop();
    mUpdatingModules = true;
    restoreModuleSelection(mLoadedBases, true);
    mUpdatingModules = false;
    if(selectedModuleBases() != mLoadedBases)
        loadSymbolsForSelection(false);
}

void SymbolView::onModuleEmptySearch()
{
    mSelectionTimer->stop();
    if(mLoadedBases.empty() && mSymbolList->stdList()->getRowCount() == 0)
        return;
    mLoadedBases.clear();
    clearSymbols();
}

void SymbolView::clearSymbols()
{
    dismissPopups();
    resetTable(mSymbolList->stdList());
    resetTable(mSymbolList->stdSearchList());
}

void SymbolView::loadSymbolsForSelection(const bool clearUnlockedFilter)
{
    dismissPopups();
    stopSearchTimers(mSymbolList);

    const std::vector<duint> bases = selectedModuleBases();
    mLoadedBases = bases;

    if(!mAdapter || !mAdapter->isActive() || bases.empty())
    {
        clearSymbols();
        return;
    }

    setUpdatesEnabled(false);

    std::vector<ElfBugModuleSymbol> allSymbols;
    for(const duint base : bases)
    {
        std::vector<ElfBugModuleSymbol> modSymbols = mAdapter->moduleSymbols(base);
        if(allSymbols.empty())
            allSymbols = std::move(modSymbols);
        else
            allSymbols.insert(allSymbols.end(), modSymbols.begin(), modSymbols.end());
    }

    StdTable* symTable = mSymbolList->stdList();
    symTable->setRowCount(static_cast<duint>(allSymbols.size()));
    for(duint i = 0; i < allSymbols.size(); ++i)
    {
        const ElfBugModuleSymbol & sym = allSymbols[i];
        const QString name = QString::fromUtf8(sym.name);
        const QString decorated = std::strcmp(sym.decorated_name, sym.name) != 0
                                  ? QString::fromUtf8(sym.decorated_name)
                                  : QString();
        symTable->setCellContent(i, ColSymAddress, ToPtrString(sym.address), sym.address);
        symTable->setCellContent(i, ColSymType, symbolKindText(sym.kind), static_cast<duint>(sym.kind));
        symTable->setCellContent(i, ColSymName, name);
        symTable->setCellContent(i, ColSymDecorated, decorated);
    }
    symTable->reloadData();
    symTable->setSingleSelection(0);
    symTable->setTableOffset(0);
    symTable->updateViewport();

    auto* searchBox = mSymbolList->findChild<QLineEdit*>();
    const bool hasFilterText = searchBox && !searchBox->text().isEmpty();
    if(clearUnlockedFilter && !mSymbolList->isSearchBoxLocked())
        mSymbolList->clearFilter();
    else if(mSymbolList->mCurList == mSymbolList->stdSearchList() || hasFilterText)
    {
        mSymbolList->refreshSearchList();
        StdTable* searchTable = mSymbolList->stdSearchList();
        searchTable->setSingleSelection(0);
        searchTable->setTableOffset(0);
        searchTable->updateViewport();
    }

    setUpdatesEnabled(true);
}

duint SymbolView::selectedModuleBase() const
{
    AbstractStdTable* list = mModuleList->mCurList;
    const duint row = list->getInitialSelection();
    if(row >= list->getRowCount())
        return 0;
    return list->getCellUserdata(row, ColModBase);
}

std::vector<duint> SymbolView::selectedModuleBases() const
{
    std::vector<duint> bases;
    AbstractStdTable* list = mModuleList->mCurList;
    const duint rowCount = list->getRowCount();
    if(rowCount == 0)
        return bases;

    const QList<duint> selection = list->getSelection();
    bases.reserve(static_cast<size_t>(selection.size()));
    for(const duint row : selection)
    {
        if(row >= rowCount)
            continue;
        const duint base = list->getCellUserdata(row, ColModBase);
        if(base != 0 && std::find(bases.begin(), bases.end(), base) == bases.end())
            bases.push_back(base);
    }
    return bases;
}

bool SymbolView::selectedSymbol(duint & addr, ElfBugSymbolKind & kind) const
{
    AbstractStdTable* list = mSymbolList->mCurList;
    const duint row = list->getInitialSelection();
    if(row >= list->getRowCount())
        return false;
    addr = list->getCellUserdata(row, ColSymAddress);
    kind = static_cast<ElfBugSymbolKind>(list->getCellUserdata(row, ColSymType));
    return addr != 0;
}

bool SymbolView::resolveBreakpointTarget(const duint row, duint & va) const
{
    AbstractStdTable* list = mSymbolList->mCurList;
    if(!mAdapter || !mAdapter->isActive() || row >= list->getRowCount())
        return false;
    va = list->getCellUserdata(row, ColSymAddress);
    if(va == 0)
        return false;
    if(static_cast<ElfBugSymbolKind>(list->getCellUserdata(row, ColSymType)) == ElfBugSymbol_Import)
    {
        duint target = 0;
        if(!mAdapter->read(va, &target, sizeof(target)) || target == 0)
            return false;
        va = target;
    }
    return mAdapter->isCodePtr(va) || mAdapter->hasBreakpoint(va);
}

bool SymbolView::canToggleBreakpointOnSelection() const
{
    AbstractStdTable* list = mSymbolList->mCurList;
    for(const duint row : list->getSelection())
    {
        duint va = 0;
        if(resolveBreakpointTarget(row, va))
            return true;
    }
    return false;
}

void SymbolView::onModuleContextMenu(QMenu* menu)
{
    if(!mAdapter || !mAdapter->isActive() || mModuleList->mCurList->getRowCount() == 0)
        return;

    const duint row = mModuleList->mCurList->getInitialSelection();
    if(row >= mModuleList->mCurList->getRowCount())
        return;

    menu->addAction(mFollowModuleAction);
    menu->addAction(mFollowModuleDumpAction);
    menu->addAction(mFollowModuleMemMapAction);
    if(!mModuleList->mCurList->getCellContent(row, ColModPath).isEmpty())
        menu->addAction(mCopyModulePathAction);
}

void SymbolView::onSymbolContextMenu(QMenu* menu)
{
    duint addr = 0;
    ElfBugSymbolKind kind = ElfBugSymbol_Other;
    if(!mAdapter || !mAdapter->isActive() || !selectedSymbol(addr, kind))
        return;

    menu->addAction(mFollowSymbolAction);
    menu->addAction(mFollowSymbolDumpAction);
    if(kind == ElfBugSymbol_Import)
        menu->addAction(mFollowSymbolImportAction);
    if(canToggleBreakpointOnSelection())
    {
        menu->addSeparator();
        menu->addAction(mToggleBreakpointAction);
    }
}

void SymbolView::onFollowModule()
{
    if(!mAdapter || !mAdapter->isActive())
        return;
    if(const duint base = selectedModuleBase(); base != 0)
    {
        const ElfBugModuleInfo* mod = findModuleByBase(mModules, base);
        const duint target = moduleCodeAddress(mAdapter, base, mod ? mod->size : 0);
        if(mAdapter->isValidPtr(target))
            emit followDisasmRequested(target);
    }
}

void SymbolView::onFollowModuleDump()
{
    if(!mAdapter || !mAdapter->isActive())
        return;
    if(const duint base = selectedModuleBase(); base != 0 && mAdapter->isValidPtr(base))
        emit followDumpRequested(base);
}

void SymbolView::onFollowModuleMemoryMap()
{
    if(!mAdapter || !mAdapter->isActive())
        return;
    if(const duint base = selectedModuleBase(); base != 0)
        emit followMemoryMapRequested(base);
}

void SymbolView::onCopyModulePath()
{
    AbstractStdTable* list = mModuleList->mCurList;
    const duint rowCount = list->getRowCount();
    QString paths;
    for(const duint row : list->getSelection())
    {
        if(row >= rowCount)
            continue;
        const QString path = list->getCellContent(row, ColModPath);
        if(path.isEmpty())
            continue;
        if(!paths.isEmpty())
            paths.append(QLatin1Char('\n'));
        paths.append(path);
    }
    if(!paths.isEmpty())
        Bridge::CopyToClipboard(paths);
}

void SymbolView::onSymbolActivated()
{
    duint addr = 0;
    ElfBugSymbolKind kind = ElfBugSymbol_Other;
    if(!mAdapter || !mAdapter->isActive() || !selectedSymbol(addr, kind))
        return;

    if(kind == ElfBugSymbol_Import)
        onFollowSymbolImport();
    else if(mAdapter->isCodePtr(addr))
        emit followDisasmRequested(addr);
    else if(mAdapter->isValidPtr(addr))
        emit followDumpRequested(addr);
}

void SymbolView::onFollowSymbol()
{
    duint addr = 0;
    ElfBugSymbolKind kind = ElfBugSymbol_Other;
    if(mAdapter && mAdapter->isActive() && selectedSymbol(addr, kind) && mAdapter->isValidPtr(addr))
        emit followDisasmRequested(addr);
}

void SymbolView::onFollowSymbolDump()
{
    duint addr = 0;
    ElfBugSymbolKind kind = ElfBugSymbol_Other;
    if(mAdapter && mAdapter->isActive() && selectedSymbol(addr, kind) && mAdapter->isValidPtr(addr))
        emit followDumpRequested(addr);
}

void SymbolView::onFollowSymbolImport()
{
    duint addr = 0;
    ElfBugSymbolKind kind = ElfBugSymbol_Other;
    if(!mAdapter || !mAdapter->isActive() || !selectedSymbol(addr, kind))
        return;

    duint target = 0;
    if(mAdapter->read(addr, &target, sizeof(target)) && target != 0 && mAdapter->isValidPtr(target))
    {
        if(mAdapter->isCodePtr(target))
            emit followDisasmRequested(target);
        else
            emit followDumpRequested(target);
        return;
    }
    if(mAdapter->isValidPtr(addr))
        emit followDumpRequested(addr);
}

void SymbolView::onToggleBreakpoint()
{
    if(!mAdapter || !mAdapter->isActive())
        return;

    AbstractStdTable* list = mSymbolList->mCurList;
    if(list->getRowCount() == 0)
        return;

    std::unordered_set<duint> seen;
    for(const duint row : list->getSelection())
    {
        duint va = 0;
        if(!resolveBreakpointTarget(row, va) || !seen.insert(va).second)
            continue;
        mAdapter->toggleBreakpoint(va);
    }
}
