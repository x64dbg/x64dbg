#include "controlflowanalysis.h"
#include "console.h"
#include "module.h"
#include "TitanEngine/TitanEngine.h"
#include "memory.h"
#include "function.h"
#include "database_cb_batcher.h"

#include <algorithm>
#include <cstdint>
#include <utility>

ControlFlowAnalysis::ControlFlowAnalysis(duint base, duint size, bool exceptionDirectory)
    : Analysis(base, size)
{
#ifdef _WIN64
    SHARED_ACQUIRE(LockModules);

    auto modInfo = ModInfoFromAddr(base);
    if(modInfo == nullptr)
        return;

    mModuleBase = modInfo->base;

    if(exceptionDirectory)
    {
        mRuntimeFunctions = modInfo->runtimeFunctions;
    }
#endif //_WIN64
}

void ControlFlowAnalysis::Analyse()
{
    dputs("Starting analysis...");
    auto ticks = GetTickCount();

    BasicBlockStarts();
    dprintf("Basic block starts in %ums!\n", GetTickCount() - ticks);
    ticks = GetTickCount();

    BasicBlocks();
    dprintf("Basic blocks in %ums!\n", GetTickCount() - ticks);
    ticks = GetTickCount();

    Functions();
    dprintf("Functions in %ums!\n", GetTickCount() - ticks);
    ticks = GetTickCount();

    FunctionRanges();
    dprintf("Function ranges in %ums!\n", GetTickCount() - ticks);

    dprintf("Analysis finished!\n");
}

void ControlFlowAnalysis::SetMarkers()
{
    DbCallbackBatcher batcher;

    FunctionDelRange(mBase, mBase + mSize - 1, false);
    auto size = mFunctionRanges.size();
    for(auto i = size - 1; i != -1; i--)
    {
        const auto & range = mFunctionRanges[i];
        FunctionAdd(range.first, range.second, false);
    }
    /*dprintf("digraph ControlFlow {\n");
    int i = 0;
    std::map<duint, int> nodeMap;
    for(const auto & it : mBlocks)
    {
        const auto & block = it.second;
        nodeMap.insert({ block.start, i });
        dprintf("    node%u [label=\"s=%p, e=%p, f=%p\"];\n", i, block.start, block.end, block.function);
        i++;
    }
    for(auto it : mBlocks)
    {
        const auto & block = it.second;
        int startNode = nodeMap[block.start];
        if(block.left)
        {
            if(nodeMap.count(block.left))
                dprintf("    node%u -> node%u;\n", startNode, nodeMap[block.left]);
        }
        else
        {
            dprintf("    node%u [shape=point];\n", i);
            dprintf("    node%u -> node%u;\n", startNode, i);
            i++;
        }
        if(block.right)
        {
            if(nodeMap.count(block.right))
                dprintf("    node%u -> node%u;\n", startNode, nodeMap[block.right]);
        }
        else
        {
            dprintf("    node%u [shape=point];\n", i);
            dprintf("    node%u -> node%u;\n", startNode, i);
            i++;
        }
    }
    dprintf("}\n");*/
}

void ControlFlowAnalysis::BasicBlockStarts()
{
    mBlockStarts.insert(mBase);
    mInstrCache.assign(mSize, 0);
    mBranchCache.reserve(mSize / 16);
    auto bSkipFilling = false;
    for(duint i = 0; i < mSize;)
    {
        auto addr = mBase + i;
        if(mZydis.Decode(addr, translateAddr(addr), MAX_DISASM_BUFFER))
        {
            const auto size = mZydis.Size();
            const bool isRet = mZydis.IsRet();
            const bool isBranch = mZydis.IsJump() || mZydis.IsLoop();
            const bool isCall = !isRet && !isBranch && mZydis.IsCall();
            const bool isFilling = mZydis.IsFilling();

            uint8_t cacheKind = 0;
            CachedBranch branchInfo{ 0, 0 };
            if(isRet)
                cacheKind = CachedRet;
            else if(isBranch)
            {
                cacheKind = CachedJump;
                branchInfo.dest1 = getReferenceOperand();
                branchInfo.dest2 = mZydis.GetId() != ZYDIS_MNEMONIC_JMP ? addr + size : 0;
                mBranchCache.emplace(addr, branchInfo);
            }
            else if(isCall)
                cacheKind = CachedCall;
            if(isFilling)
                cacheKind |= CachedFilling;
            mInstrCache[i] = uint8_t((std::min<size_t>(size, 15) << 4) | cacheKind);

            if(bSkipFilling) //handle filling skip mode
            {
                if(!isFilling) //do nothing until the filling stopped
                {
                    bSkipFilling = false;
                    mBlockStarts.insert(addr);
                }
            }
            else if(isRet) //RET breaks control flow
            {
                bSkipFilling = true; //skip INT3/NOP/whatever filling bytes (those are not part of the control flow)
            }
            else if(isBranch) //branches
            {
                auto dest1 = branchInfo.dest1;
                auto dest2 = branchInfo.dest2;

                if(!dest1 && !dest2) //TODO: better code for this (make sure absolutely no filling is inserted)
                    bSkipFilling = true;
                if(dest1)
                    mBlockStarts.insert(dest1);
                if(dest2)
                    mBlockStarts.insert(dest2);
            }
            else if(isCall)
            {
                auto dest1 = getReferenceOperand();
                if(dest1)
                {
                    mBlockStarts.insert(dest1);
                    mFunctionStarts.insert(dest1);
                }
            }
            else
            {
                auto dest1 = getReferenceOperand();
                if(dest1)
                    mBlockStarts.insert(dest1);
            }
            i += size;
        }
        else
            i++;
    }
}

void ControlFlowAnalysis::BasicBlocks()
{
    mBlocks.reserve(mBlockStarts.size());
    mEdges.reserve(mBlockStarts.size());

    // Snapshot block starts in iteration order to avoid hash-node chasing on
    // iterator increment and std::next() while keeping the historical order.
    std::vector<duint> blockOrder;
    blockOrder.reserve(mBlockStarts.size());
    for(auto start : mBlockStarts)
        blockOrder.push_back(start);
    mBlockStarts.clear();

    for(size_t blockIndex = 0; blockIndex < blockOrder.size(); blockIndex++)
    {
        auto start = blockOrder[blockIndex];
        if(!inRange(start))
            continue;
        auto nextStart = mBase + mSize;
        if(blockIndex + 1 < blockOrder.size())
            nextStart = blockOrder[blockIndex + 1];
        for(duint addr = start, prevaddr; addr < mBase + mSize;)
        {
            prevaddr = addr;
            size_t size = 0;
            uint8_t kind = 0;
            if(addr >= mBase && addr - mBase < mSize)
            {
                const auto packed = mInstrCache[size_t(addr - mBase)];
                size = size_t(packed >> 4);
                kind = uint8_t(packed & 0xF);
            }
            if(!size)
            {
                if(mZydis.Decode(addr, translateAddr(addr), MAX_DISASM_BUFFER))
                {
                    size = mZydis.Size();
                    if(mZydis.IsRet())
                        kind = CachedRet;
                    else if(mZydis.IsJump() || mZydis.IsLoop())
                    {
                        kind = CachedJump;
                        CachedBranch branchInfo;
                        branchInfo.dest1 = getReferenceOperand();
                        branchInfo.dest2 = mZydis.GetId() != ZYDIS_MNEMONIC_JMP ? addr + size : 0;
                        mBranchCache.emplace(addr, branchInfo);
                    }
                    if(addr >= mBase && addr - mBase < mSize)
                        mInstrCache[size_t(addr - mBase)] = uint8_t((std::min<size_t>(size, 15) << 4) | kind);
                }
            }
            if(size)
            {
                if(kind & CachedRet)
                {
                    insertBlock(BasicBlock(start, addr, 0, 0)); //leaf block
                    break;
                }
                else if(kind & CachedJump)
                {
                    duint dest1 = 0, dest2 = 0;
                    auto cached = mBranchCache.find(addr);
                    if(cached != mBranchCache.end())
                    {
                        dest1 = cached->second.dest1;
                        dest2 = cached->second.dest2;
                    }
                    else if(mZydis.Decode(addr, translateAddr(addr), MAX_DISASM_BUFFER))
                    {
                        dest1 = getReferenceOperand();
                        dest2 = mZydis.GetId() != ZYDIS_MNEMONIC_JMP ? addr + mZydis.Size() : 0;
                    }
                    insertBlock(BasicBlock(start, addr, dest1, dest2));
                    insertParent(dest1, start);
                    insertParent(dest2, start);
                    break;
                }
                addr += size;
            }
            else
                addr++;
            if(addr == nextStart) //special case handling overlapping blocks
            {
                insertBlock(BasicBlock(start, prevaddr, 0, nextStart));
                insertParent(nextStart, start);
                break;
            }
        }
    }
    mInstrCache.clear();
    mInstrCache.shrink_to_fit();
    mBranchCache.clear();

#ifdef _WIN64
    auto count = 0;
    for(const auto & Function : mRuntimeFunctions)
    {
        auto funcAddr = mModuleBase + Function.BeginAddress;
        auto funcEnd = mModuleBase + Function.EndAddress;

        // If within limits...
        if(inRange(funcAddr) && inRange(funcEnd))
            mFunctionStarts.insert(funcAddr);
    };
    dprintf("%d functions from the exception directory...\n", (int)mRuntimeFunctions.size());
#endif // _WIN64

    dprintf("%d basic blocks, %d function starts detected...\n", int(mBlocks.size()), int(mFunctionStarts.size()));
}

namespace
{
    const size_t NoBlock = size_t(-1);

    class BlockIndex
    {
    public:
        void reset(duint base, duint size, size_t blockCount)
        {
            mBase = base;
            mSize = size;
            size_t capacity = 16;
            while(capacity < blockCount * 2)
                capacity <<= 1;
            mKeys.assign(capacity, 0);
            mValues.assign(capacity, NoBlock);
            mMask = capacity - 1;
        }

        void insert(duint address, size_t index)
        {
            const duint key = toKey(address);
            if(!key)
                return;
            size_t slot = size_t(mix(key)) & mMask;
            while(mKeys[slot])
                slot = (slot + 1) & mMask;
            mKeys[slot] = key;
            mValues[slot] = index;
        }

        size_t find(duint address) const
        {
            const duint key = toKey(address);
            if(!key)
                return NoBlock;
            size_t slot = size_t(mix(key)) & mMask;
            while(mKeys[slot])
            {
                if(mKeys[slot] == key)
                    return mValues[slot];
                slot = (slot + 1) & mMask;
            }
            return NoBlock;
        }

    private:
        duint toKey(duint address) const
        {
            if(address < mBase || address - mBase >= mSize)
                return 0; //0 never matches: valid keys are RVA + 1
            return (address - mBase) + 1;
        }

        static duint mix(duint key)
        {
            key ^= key >> 16;
            return key * duint(0x9E3779B1u);
        }

        duint mBase = 0;
        duint mSize = 0;
        std::vector<duint> mKeys;
        std::vector<size_t> mValues;
        size_t mMask = 0;
    };

    struct ViewBlock
    {
        duint start;
        duint function;
        size_t left;
        size_t right;
        size_t firstParent;
        size_t parentCount;
        bool isFunctionStart;
        bool hasParents;
    };

    duint resolveFunctionStart(const std::vector<ViewBlock> & view, const std::vector<size_t> & edges, const ViewBlock & block)
    {
        if(block.function)
            return block.function;
        if(block.left != NoBlock && view[block.left].function)
            return view[block.left].function;
        if(block.right != NoBlock && view[block.right].function)
            return view[block.right].function;
        for(size_t i = 0; i < block.parentCount; i++)
        {
            auto function = view[edges[block.firstParent + i]].function;
            if(function)
                return function;
        }
        return 0;
    }
}

void ControlFlowAnalysis::Functions()
{
    const auto blockCount = mBlocks.size();
    std::vector<ViewBlock> view(blockCount);
    std::vector<duint> leftAddresses(blockCount);
    std::vector<duint> rightAddresses(blockCount);
    BlockIndex index;
    index.reset(mBase, mSize, blockCount);
    size_t slot = 0;
    for(const auto & it : mBlocks)
    {
        auto & block = view[slot];
        block.start = it.first;
        block.function = 0;
        block.left = NoBlock;
        block.right = NoBlock;
        block.firstParent = 0;
        block.parentCount = 0;
        block.isFunctionStart = false;
        block.hasParents = false;
        leftAddresses[slot] = it.second.left;
        rightAddresses[slot] = it.second.right;
        index.insert(it.first, slot);
        slot++;
    }

    for(slot = 0; slot < blockCount; slot++)
    {
        view[slot].left = index.find(leftAddresses[slot]);
        view[slot].right = leftAddresses[slot] == rightAddresses[slot] ? view[slot].left : index.find(rightAddresses[slot]);
    }
    leftAddresses.clear();
    leftAddresses.shrink_to_fit();
    rightAddresses.clear();
    rightAddresses.shrink_to_fit();

    for(auto start : mFunctionStarts)
    {
        auto found = index.find(start);
        if(found != NoBlock)
            view[found].isFunctionStart = true;
    }

    // Group incoming parent edges into a CSR array preserving insertion order.
    std::vector<size_t> cursor(blockCount, 0);
    std::vector<size_t> resolvedChild(mEdges.size());
    size_t edgeCount = 0;
    for(size_t i = 0; i < mEdges.size(); i++)
    {
        auto child = index.find(mEdges[i].first);
        resolvedChild[i] = child;
        if(child == NoBlock)
            continue;
        view[child].hasParents = true;
        cursor[child]++;
        edgeCount++;
    }
    std::vector<size_t> edges(edgeCount);
    size_t offset = 0;
    for(size_t i = 0; i < blockCount; i++)
    {
        view[i].firstParent = offset;
        offset += cursor[i];
        cursor[i] = view[i].firstParent;
    }
    for(size_t i = 0; i < mEdges.size(); i++)
    {
        auto child = resolvedChild[i];
        if(child == NoBlock)
            continue;
        auto parent = index.find(mEdges[i].second);
        if(parent != NoBlock)
            edges[cursor[child]++] = parent;
    }
    resolvedChild.clear();
    resolvedChild.shrink_to_fit();
    for(size_t i = 0; i < blockCount; i++)
        view[i].parentCount = cursor[i] - view[i].firstParent;

    std::vector<size_t> delayed;
    delayed.reserve(view.size() / 4);
    for(size_t i = 0; i < view.size(); i++)
    {
        auto & block = view[i];
        if(block.function)
        {
            DebugBreak(); //this should not happen
            continue;
        }
        if(!block.hasParents || block.isFunctionStart) //no parents = function start
        {
            block.function = block.start;
            auto & functionBlocks = mFunctions[block.start];
            functionBlocks.reserve(16);
            functionBlocks.push_back(block.start);
        }
        else //in function
        {
            auto function = resolveFunctionStart(view, edges, block);
            if(!function) //this happens with loops / unreferenced blocks sometimes
                delayed.push_back(i);
            else
                block.function = function;
        }
    }

    auto delayedCount = int(delayed.size());
    dprintf("%d/%d delayed blocks...\n", delayedCount, int(view.size()));
    auto resolved = 0;
    for(auto i : delayed)
    {
        auto & block = view[i];
        auto function = resolveFunctionStart(view, edges, block);
        if(!function)
            continue;
        block.function = function;
        resolved++;
    }
    dprintf("%d/%d delayed blocks resolved (%d/%d still left, probably unreferenced functions)\n", resolved, delayedCount, delayedCount - resolved, int(view.size()));
    auto unreferencedCount = 0;
    for(const auto & block : view)
    {
        auto found = mFunctions.find(block.function);
        if(found == mFunctions.end()) //unreferenced block
        {
            unreferencedCount++;
            continue;
        }
        if(block.start != block.function)
            found->second.push_back(block.start);
    }
    dprintf("%d/%u unreferenced blocks\n", unreferencedCount, DWORD(view.size()));
    dprintf("%u functions found!\n", DWORD(mFunctions.size()));
}

void ControlFlowAnalysis::FunctionRanges()
{
    //iterate over the functions and then find the deepest block = function end
    for(const auto & function : mFunctions)
    {
        auto start = function.first;
        auto end = start;
        for(auto blockstart : function.second)
        {
            auto block = findBlock(blockstart);
            if(!block)
                __debugbreak(); //this shouldn't happen
            if(block->end > end)
                end = block->end;
        }
        mFunctionRanges.push_back({ start, end });
    }
}

void ControlFlowAnalysis::insertBlock(const BasicBlock & block)
{
    if(mBlocks.find(block.start) != mBlocks.end())
        DebugBreak();
    mBlocks[block.start] = block;
}

const ControlFlowAnalysis::BasicBlock* ControlFlowAnalysis::findBlock(duint start) const
{
    if(!start)
        return nullptr;
    auto found = mBlocks.find(start);
    return found != mBlocks.end() ? &found->second : nullptr;
}

void ControlFlowAnalysis::insertParent(duint child, duint parent)
{
    if(!child || !parent)
        return;
    mEdges.emplace_back(child, parent);
}

String ControlFlowAnalysis::blockToString(const BasicBlock* block)
{
    if(!block)
        return String("null");
    return block->toString();
}

duint ControlFlowAnalysis::getReferenceOperand() const
{
    for(auto i = 0; i < mZydis.OpCount(); i++)
    {
        const auto & op = mZydis[i];
        if(op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        {
            auto dest = duint(op.imm.value.u);
            if(inRange(dest))
                return dest;
        }
        else if(op.type == ZYDIS_OPERAND_TYPE_MEMORY)
        {
            auto dest = duint(op.mem.disp.value);
            if(op.mem.base == ZYDIS_REGISTER_RIP) //rip-relative
                dest += (duint)mZydis.Address() + mZydis.Size();
            if(inRange(dest))
                return dest;
        }
    }
    return 0;
}
