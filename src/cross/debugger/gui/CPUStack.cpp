#include "gui/CPUStack.h"

#include <Configuration.h>
#include <Disassembler/QZydis.h>
#include <Gui/WordEditDialog.h>
#include <Memory/MemoryPage.h>
#include <MiscUtil.h>
#include <QAction>
#include <QContextMenuEvent>
#include <QMenu>
#include <QPainter>
#include <StringUtil.h>
#include <vector>

namespace
{
    QString formatStackTarget(DbgAdapter* adapter, const duint addr, const char* knownModule = nullptr)
    {
        if(addr == 0)
            return QStringLiteral("???");

        DbgSymbolInfo sym;
        if(adapter && adapter->symbolFromAddr(addr, sym))
        {
            QString label = sym.offset == 0
                            ? sym.name
                            : QStringLiteral("%1+%2").arg(sym.name, ToHexString(sym.offset));
            if(sym.isPltStub)
                return QStringLiteral("<%1>").arg(label);
            if(!sym.moduleName.isEmpty())
                return QStringLiteral("%1.%2").arg(sym.moduleName, label);
            return label;
        }

        QString addrStr = ToPtrString(addr);
        if(knownModule && knownModule[0] != '\0')
            return QStringLiteral("%1.%2").arg(QString::fromUtf8(knownModule), addrStr);
        char modName[MAX_MODULE_SIZE] = {};
        if(adapter && adapter->modNameFromAddr(addr, modName, sizeof(modName), false))
            return QStringLiteral("%1.%2").arg(QString::fromUtf8(modName), addrStr);
        return addrStr;
    }
}

CPUStack::CPUStack(Architecture* architecture, DbgAdapter* adapter, QWidget* parent)
    : HexDump(architecture, parent)
    , mDisasm(std::make_unique<QZydis>(MAX_MODULE_SIZE, architecture))
    , mAdapter(adapter)
{
    setWindowTitle("Stack");
    setShowHeader(false);

    CPUStack::updateColors();

    setupColumns();
    setupContextMenu();

    connect(mAdapter, &DbgAdapter::registersUpdated,
            this, &CPUStack::onRegistersUpdated,
            Qt::QueuedConnection);

    connect(mAdapter, &DbgAdapter::processCreated,
            this, &CPUStack::onProcessStarted,
            Qt::QueuedConnection);
}

void CPUStack::setupColumns()
{
    const int charwidth = getCharWidth();

    mForceColumn = 1;

    ColumnDescriptor colDesc{};

    colDesc.isData = true;
    colDesc.itemCount = 1;
    colDesc.separator = 0;
    if constexpr(sizeof(duint) == 8)
    {
        colDesc.data.itemSize = Qword;
        colDesc.data.qwordMode = HexQword;
    }
    else
    {
        colDesc.data.itemSize = Dword;
        colDesc.data.dwordMode = HexDword;
    }
    appendDescriptor(24 + charwidth * 2 * static_cast<int>(sizeof(duint)), "void*", false, colDesc);

    colDesc.isData = false;
    colDesc.itemCount = 0;
    colDesc.separator = 0;
    appendDescriptor(2000, tr("Comments"), false, colDesc);
}

void CPUStack::setupContextMenu()
{
    mContextMenu = new QMenu(this);

    mRealignAction = mContextMenu->addAction(tr("Align Stack Pointer"), this, &CPUStack::onRealign);
    mModifyAction = mContextMenu->addAction(tr("Modify"), this, &CPUStack::onModify);

    mContextMenu->addSeparator();

    mGotoCspAction = mContextMenu->addAction(tr("Go to RSP"), this, &CPUStack::onGotoCsp);
    mGotoCbpAction = mContextMenu->addAction(tr("Go to RBP"), this, &CPUStack::onGotoCbp);

    mContextMenu->addSeparator();

    mFollowDisasmAction = mContextMenu->addAction(tr("Follow in Disassembly"), this, &CPUStack::onFollowDisasm);
    mFollowMemoryMapAction = mContextMenu->addAction(DIcon("memmap_find_address_page"), tr("Follow in Memory Map"), this, &CPUStack::onFollowMemoryMap);

    QMenu* copyMenu = mContextMenu->addMenu(tr("&Copy"));
    copyMenu->addAction(tr("&Selection"), this, &HexDump::copySelectionSlot);
    copyMenu->addAction(tr("&Address"), this, &HexDump::copyAddressSlot);
    const QString ptrName = sizeof(duint) == 8 ? tr("&QWORD") : tr("&DWORD");
    copyMenu->addAction(ptrName, this, &CPUStack::onCopyPtrColumn);
    copyMenu->addAction(tr("&Comments"), this, &CPUStack::onCopyCommentsColumn);

    mContextMenu->addSeparator();

    mFreezeAction = mContextMenu->addAction(tr("Freeze Stack"), this, &CPUStack::onFreezeStack);
    mFreezeAction->setCheckable(true);
}

void CPUStack::updateColors()
{
    HexDump::updateColors();

    mBackgroundColor = ConfigColor("StackBackgroundColor");
    mTextColor = ConfigColor("StackTextColor");
    mSelectionColor = ConfigColor("StackSelectionColor");
    mStackReturnToColor = ConfigColor("StackReturnToColor");
    mStackCspColor = ConfigColor("StackCspColor");
    mStackCspBackgroundColor = ConfigColor("StackCspBackgroundColor");
    mStackAddressColor = ConfigColor("StackAddressColor");
    mStackAddressBackgroundColor = ConfigColor("StackAddressBackgroundColor");
    mStackSelectedAddressColor = ConfigColor("StackSelectedAddressColor");
    mStackSelectedAddressBackgroundColor = ConfigColor("StackSelectedAddressBackgroundColor");
    mStackInactiveTextColor = ConfigColor("StackInactiveTextColor");
}

void CPUStack::refreshActionState() const
{
    const bool debugging = mCsp != 0;

    mRealignAction->setEnabled(debugging && (mCsp & (sizeof(duint) - 1)) != 0);
    mModifyAction->setEnabled(debugging);
    mGotoCspAction->setEnabled(debugging);
    mGotoCbpAction->setEnabled(debugging && mCbp != 0);
    mFollowDisasmAction->setEnabled(debugging);
    mFollowMemoryMapAction->setEnabled(debugging);
    mFreezeAction->setEnabled(debugging);
    mFreezeAction->setChecked(mStackFrozen);
}

void CPUStack::stackDumpAt(const duint addr, const duint csp)
{
    mCsp = csp;
    if(!addr)
        return;

    const duint viewStartVa = mMemPage->va(static_cast<dsint>(getTableOffsetRva()));
    const duint viewEndVa = mMemPage->va(static_cast<dsint>(getTableOffsetRva() + getViewableRowsCount() * getBytePerRowCount()));
    const bool isInvisible = (addr < viewStartVa) || (addr >= viewEndVa);

    printDumpAt(addr, true, true, isInvisible || addr == csp);
}

void CPUStack::onRegistersUpdated(const REGDUMP & regs)
{
    mCommentCache.clear();
    mCbp = regs.regcontext.cbp;

    if(mStackFrozen && regs.regcontext.csp != 0)
    {
        // Keep mCsp live so "Go to RSP" still targets the live value.
        mCsp = regs.regcontext.csp;
        return;
    }

    stackDumpAt(regs.regcontext.csp, regs.regcontext.csp);
}

void CPUStack::onProcessStarted()
{
    mCommentCache.clear();
    mStackFrozen = false;
    if(mFreezeAction)
        mFreezeAction->setChecked(false);
    if(mCsp != 0)
        stackDumpAt(mCsp, mCsp);
}

void CPUStack::onSessionEnded()
{
    mCommentCache.clear();
    mCsp = 0;
    mCbp = 0;
    mStackFrozen = false;
    if(mFreezeAction)
        mFreezeAction->setChecked(false);
    reloadData();
}

void CPUStack::onSymbolsUpdated()
{
    mCommentCache.clear();
    reloadData();
}

void CPUStack::onGotoCsp()
{
    if(mCsp != 0)
        stackDumpAt(mCsp, mCsp);
}

void CPUStack::onGotoCbp()
{
    if(mCbp != 0)
        stackDumpAt(mCbp, mCsp);
}

void CPUStack::onFollowMemoryMap()
{
    emit followMemoryMapRequested(mMemPage->va(static_cast<dsint>(getInitialSelection())));
}

void CPUStack::onFollowDisasm()
{
    const duint selection = getInitialSelection();
    const duint alignedRva = selection - (selection % sizeof(duint));

    duint ptr = 0;
    if(!mMemPage->read(&ptr, static_cast<dsint>(alignedRva), sizeof(duint)))
        return;

    if(!mAdapter->isCodePtr(ptr))
        return;

    emit followDisasmRequested(ptr);
}

void CPUStack::onFreezeStack()
{
    mStackFrozen = !mStackFrozen;
    mFreezeAction->setChecked(mStackFrozen);
}

void CPUStack::onRealign() const
{
    const duint aligned = mCsp & ~(sizeof(duint) - 1);
    mAdapter->writeRegister("csp", aligned);
}

void CPUStack::onModify()
{
    const duint selection = getInitialSelection();
    const duint alignedRva = selection - (selection % sizeof(duint));

    duint currentValue = 0;
    if(!mMemPage->read(&currentValue, static_cast<dsint>(alignedRva), sizeof(duint)))
        return;

    WordEditDialog editDialog(this);
    editDialog.setup(tr("Modify"), currentValue, sizeof(duint));
    if(editDialog.exec() != QDialog::Accepted)
        return;

    const duint newValue = editDialog.getVal();
    mMemPage->write(&newValue, static_cast<dsint>(alignedRva), sizeof(duint));
    mCommentCache.clear();
    reloadData();
    GuiUpdateAllViews();
}

void CPUStack::onCopyPtrColumn() const
{
    constexpr duint wordSize = sizeof(duint);
    const duint selStart = getSelectionStart();
    const duint selLen = getSelectionEnd() - selStart + 1;
    const duint wordCount = selLen / wordSize;
    if(wordCount == 0)
        return;

    std::vector<duint> words(wordCount);
    mMemPage->read(words.data(), static_cast<dsint>(selStart), wordCount * wordSize);

    QString clipboard;
    for(duint i = 0; i < wordCount; i++)
    {
        if(i > 0)
            clipboard += QLatin1Char('\n');
        clipboard += ToPtrString(words[i]);
    }
    Bridge::CopyToClipboard(clipboard);
}

void CPUStack::onCopyCommentsColumn() const
{
    constexpr duint wordSize = sizeof(duint);
    const duint selStart = getSelectionStart();
    const duint selLen = getSelectionEnd() - selStart + 1;

    QString clipboard;
    for(duint i = 0; i < selLen; i += wordSize)
    {
        constexpr duint commentsColumn = 2;
        RichTextPainter::List richText;
        getColumnRichText(commentsColumn, selStart + i, richText);
        QString colText;
        for(const auto & r : richText)
            colText += r.text;

        if(i > 0)
            clipboard += QLatin1Char('\n');
        clipboard += colText;
    }
    Bridge::CopyToClipboard(clipboard);
}

void CPUStack::contextMenuEvent(QContextMenuEvent* event)
{
    refreshActionState();
    mContextMenu->popup(event->globalPos());
}

void CPUStack::mouseDoubleClickEvent(QMouseEvent* event)
{
    HexDump::mouseDoubleClickEvent(event);

    if(event->button() != Qt::LeftButton || !mAdapter->isActive())
        return;

    switch(getColumnIndexFromX(event->pos().x()))
    {
    case 0:
        break;
    case 1:
        onModify();
        break;
    default:
    {
        const duint selection = getInitialSelection();
        const duint alignedRva = selection - (selection % sizeof(duint));
        QString commentText;
        bool isReturnTo = false;
        if(resolveSlotComment(alignedRva, commentText, isReturnTo) && isReturnTo)
            onFollowDisasm();
        break;
    }
    }
}

QString CPUStack::paintContent(QPainter* painter, const duint row, const duint column, const int x, const int y,
                               const int w, const int h)
{
    const auto bytePerRowCount = getBytePerRowCount();
    const dsint rva = static_cast<dsint>(row) * static_cast<dsint>(bytePerRowCount) - mByteOffset;
    const duint va = rvaToVa(static_cast<duint>(rva));
    const bool rowSelected = isSelected(rva);

    if(rowSelected)
        painter->fillRect(QRect(x, y, w, h), QBrush(mSelectionColor));

    if(column == 0)
    {
        QColor background;
        QColor textColor;
        if(va == mCsp && mCsp != 0)
        {
            background = mStackCspBackgroundColor;
            textColor = mStackCspColor;
        }
        else if(rowSelected)
        {
            background = mStackSelectedAddressBackgroundColor;
            textColor = mStackSelectedAddressColor;
        }
        else
        {
            background = mStackAddressBackgroundColor;
            textColor = mStackAddressColor;
        }
        if(background.alpha())
            painter->fillRect(QRect(x, y, w, h), QBrush(background));
        painter->setPen(QPen(textColor));
        painter->drawText(QRect(x + 4, y, w - 4, h), Qt::AlignVCenter | Qt::AlignLeft, makeAddrText(va));
        return {};
    }

    return HexDump::paintContent(painter, row, column, x, y, w, h);
}

void CPUStack::getColumnRichText(const duint col, const duint rva, RichTextPainter::List & richText) const
{
    const duint va = rvaToVa(rva);
    const bool activeStack = (va >= mCsp);

    RichTextPainter::CustomRichText_t curData;
    curData.underline = false;
    curData.flags = RichTextPainter::FlagColor;
    curData.textColor = mTextColor;

    if(col && mDescriptor.at(static_cast<int>(col - 1)).isData)
    {
        HexDump::getColumnRichText(col, rva, richText);
        if(!activeStack)
        {
            for(auto & rt : richText)
            {
                rt.flags = RichTextPainter::FlagColor;
                rt.textColor = mStackInactiveTextColor;
            }
        }
        return;
    }

    QString commentText;
    bool isReturnTo = false;
    if(col && resolveSlotComment(rva, commentText, isReturnTo))
    {
        if(activeStack)
            curData.textColor = isReturnTo ? mStackReturnToColor : mTextColor;
        else
            curData.textColor = mStackInactiveTextColor;
        curData.text = commentText;
        richText.push_back(curData);
        return;
    }

    HexDump::getColumnRichText(col, rva, richText);
}

bool CPUStack::resolveSlotComment(const duint rva, QString & out, bool & isReturnTo) const
{
    isReturnTo = false;

    duint ptr = 0;
    if(!mMemPage->read(&ptr, static_cast<dsint>(rva), sizeof(duint)))
        return false;

    if(const auto cached = mCommentCache.constFind(ptr); cached != mCommentCache.constEnd())
    {
        if(!cached->valid)
            return false;
        out = cached->text;
        isReturnTo = cached->isReturnTo;
        return true;
    }

    SlotComment comment;
    char modName[MAX_MODULE_SIZE] = {};
    if(mAdapter->modNameFromAddr(ptr, modName, sizeof(modName), false))
    {
        duint fromAddr = 0;
        comment.valid = true;
        comment.isReturnTo = resolveReturnTo(ptr, fromAddr);

        const QString target = formatStackTarget(mAdapter, ptr, modName);
        if(!comment.isReturnTo)
            comment.text = target;
        else
            comment.text = QStringLiteral("return to %1 from %2").arg(target, formatStackTarget(mAdapter, fromAddr));
    }

    constexpr int kMaxCommentCache = 4096;
    if(mCommentCache.size() >= kMaxCommentCache)
        mCommentCache.clear();
    mCommentCache.insert(ptr, comment);

    if(!comment.valid)
        return false;
    out = comment.text;
    isReturnTo = comment.isReturnTo;
    return true;
}

bool CPUStack::resolveReturnTo(const duint returnAddress, duint & fromAddress) const
{
    fromAddress = 0;

    if(!mAdapter->isCodePtr(returnAddress))
        return false;

    duint regionBase = 0;
    duint regionSize = 0;
    if(!mAdapter->getRange(returnAddress, regionBase, regionSize) || regionBase == 0)
        return false;

    constexpr size_t kLookback = 64;
    const duint maxBack = returnAddress - regionBase;
    const size_t lookback = maxBack < kLookback ? static_cast<size_t>(maxBack) : kLookback;
    if(lookback < 2)
        return false;

    constexpr size_t kExtra = 16;
    const duint readStart = returnAddress - lookback;
    size_t readSize = lookback + kExtra;
    const duint regionEnd = regionBase + regionSize;
    if(readStart + readSize > regionEnd)
        readSize = regionEnd - readStart;

    uint8_t buf[kLookback + kExtra];
    if(!mAdapter->read(readStart, buf, readSize))
        return false;

    const duint prevOffset = mDisasm->DisassembleBack(buf, readStart, readSize, lookback, 1);
    if(prevOffset >= lookback)
        return false;

    const duint prevVa = readStart + prevOffset;
    const Instruction_t instr = mDisasm->DisassembleAt(buf + prevOffset, readSize - prevOffset,
                                readStart, prevOffset, false);
    if(instr.length <= 0)
        return false;
    if(prevVa + static_cast<duint>(instr.length) != returnAddress)
        return false;
    if(instr.branchType != Instruction_t::Call)
        return false;

    fromAddress = instr.branchDestination;
    return true;
}
