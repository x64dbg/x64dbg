#include "xrefsanalysis.h"
#include "xrefs.h"
#include "console.h"
#include <module.h>

XrefsAnalysis::XrefsAnalysis(duint base, duint size)
    : Analysis(base, size)
{
    modbase = ModBaseFromAddr(base);
    modsize = ModSizeFromAddr(modbase);
    modhash = ModHashFromAddr(modbase);
}

void XrefsAnalysis::Analyse()
{
    dputs("Starting xref analysis...");
    auto ticks = GetTickCount();

    mXrefs.reserve(mSize / 16);
    for(auto addr = mBase; addr < mBase + mSize;)
    {
        if(!mZydis.Decode(addr, translateAddr(addr)))
        {
            addr++;
            continue;
        }
        addr += mZydis.Size();

        XREF xref;
        xref.addr = 0;
        xref.from = (duint)mZydis.Address();
        if(mZydis.IsCall())
            xref.type = XREF_CALL;
        else if(mZydis.IsJump() || mZydis.IsLoop())
            xref.type = XREF_JMP;
        else
            xref.type = XREF_DATA;
        for(auto i = 0; i < mZydis.OpCount(); i++)
        {
            auto dest = (duint)mZydis.ResolveOpValue(i, [](ZydisRegister) -> uint64_t
            {
                return 0;
            });
            if(inModRange(dest))
            {
                xref.addr = dest;
                break;
            }
        }
        if(xref.addr)
            mXrefs.push_back(xref);
    }

    dprintf("%u xrefs found in %ums!\n", DWORD(mXrefs.size()), GetTickCount() - ticks);
}

void XrefsAnalysis::SetMarkers()
{
    XrefDelRange(mBase, mBase + mSize - 1);
    const size_t total = mXrefs.size();
    const size_t batch = 32768;
    std::vector<XREF_EDGE> edges;
    std::vector<XREFTYPE> types;
    edges.reserve(std::min(total, batch));
    types.reserve(std::min(total, batch));
    for(size_t offset = 0; offset < total; offset += batch)
    {
        const size_t count = std::min(batch, total - offset);
        edges.clear();
        types.clear();
        for(size_t i = 0; i < count; i++)
        {
            const auto & xref = mXrefs[offset + i];
            edges.push_back({ xref.addr, xref.from });
            types.push_back(xref.type);
        }
        XrefAddMultiTyped(modbase, modsize, modhash, edges.data(), types.data(), duint(count));
    }
}
