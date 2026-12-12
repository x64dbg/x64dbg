
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <string>
#include <QGuiApplication>
#include <QClipboard>
#include <QThread>
#include <QCoreApplication>

#include "Bridge.h"
#include "Types.h"
#include <zydis_wrapper.h>

struct InvalidMemoryProvider : MemoryProvider
{
    bool read(duint addr, void* dest, duint size) override
    {
        return false;
    }

    bool getRange(duint addr, duint & base, duint & size) override
    {
        return false;
    }

    bool isCodePtr(duint addr) override
    {
        return false;
    }

    bool isValidPtr(duint addr) override
    {
        return false;
    }
} gInvalidMemoryProvider;

static std::atomic<MemoryProvider*> gMemory{&gInvalidMemoryProvider};

void DbgSetMemoryProvider(MemoryProvider* provider)
{
    gMemory.store(provider ? provider : &gInvalidMemoryProvider);
}

// BRIDGE

static std::atomic<SettingsProvider*> gSettings{nullptr};

void BridgeSetSettingsProvider(SettingsProvider* provider)
{
    gSettings.store(provider, std::memory_order_release);
}

bool BridgeSettingGet(const char* section, const char* key, char* value)
{
    if(!section || section[0] == '\0' || !key || key[0] == '\0' || !value)
        return false;
    auto* provider = gSettings.load(std::memory_order_acquire);
    if(!provider)
        return false;
    return provider->get(section, key, value, MAX_SETTING_SIZE);
}

bool BridgeSettingSet(const char* section, const char* key, const char* value)
{
    if(!section || section[0] == '\0')
        return false;
    if(key && key[0] == '\0')
        return false;
    auto* provider = gSettings.load(std::memory_order_acquire);
    if(!provider)
        return false;
    return provider->set(section, key, value);
}

bool BridgeSettingGetUint(const char* section, const char* key, duint* value)
{
    if(!section || section[0] == '\0' || !key || key[0] == '\0' || !value)
        return false;
    char setting[MAX_SETTING_SIZE] = "";
    if(!BridgeSettingGet(section, key, setting))
        return false;
    const char* begin = setting;
    const char* end = setting + std::strlen(setting);
    while(begin < end && (*begin == ' ' || *begin == '\t'))
        ++begin;
    while(end > begin && (end[-1] == ' ' || end[-1] == '\t'))
        --end;
    if(end - begin >= 2 && begin[0] == '0' && (begin[1] == 'x' || begin[1] == 'X'))
        begin += 2;
    if(begin == end)
        return false;
    duint parsed = 0;
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, 16);
    if(ec != std::errc{} || ptr != end)
        return false;
    *value = parsed;
    return true;
}

bool BridgeSettingSetUint(const char* section, const char* key, duint value)
{
    if(!section || section[0] == '\0' || !key || key[0] == '\0')
        return false;
    char setting[32] = "";
    std::snprintf(setting, sizeof(setting), "%llX", static_cast<unsigned long long>(value));
    return BridgeSettingSet(section, key, setting);
}

bool BridgeSettingFlush()
{
    auto* provider = gSettings.load(std::memory_order_acquire);
    if(!provider)
        return false;
    return provider->flush();
}

const wchar_t* BridgeUserDirectory()
{
    return L".";
}

void* BridgeAlloc(size_t size)
{
    return malloc(size);
}

void BridgeFree(void* ptr)
{
    free(ptr);
}

// DBG

bool DbgIsDebugging()
{
    return gMemory.load() != &gInvalidMemoryProvider;
}

DBGFUNCTIONS* DbgFunctions()
{
    static DBGFUNCTIONS f = []
    {
        DBGFUNCTIONS funcs{};
        funcs.GetTraceRecordHitCount = [](duint addr) -> duint
        {
            return 0;
        };
        funcs.GetTraceRecordByteType = [](duint addr)
        {
            return TRACERECORDBYTETYPE::TraceRecordByteTypeUnknown;
        };
        funcs.ModBaseFromAddr = [](duint addr) -> duint
        {
            duint base = 0;
            if(!gMemory.load()->modBaseFromAddr(addr, base))
                return 0;
            return base;
        };
        funcs.ModNameFromAddr = [](duint addr, char* name, bool extension)
        {
            return gMemory.load()->modNameFromAddr(addr, name, MAX_MODULE_SIZE, extension);
        };
        funcs.StringFormatInline = [](const char* format, size_t size, char* dest)
        {
            return false;
        };
        funcs.MemIsCodePage = [](duint addr, bool refresh)
        {
            return gMemory.load()->isCodePtr(addr);
        };
        funcs.GetMnemonicBrief = [](const char* mnem, size_t resultSize, char* result)
        {
            *result = '\0';
        };
        funcs.ModRelocationAtAddr = [](duint addr, DBGRELOCATIONINFO * relocation)
        {
            return false;
        };
        funcs.PatchGetEx = [](duint addr, DBGPATCHINFO * info)
        {
            return false;
        };
        funcs.ValFromString = [](const char* expr, duint * value)
        {
            if(!value)
                return false;
            bool success = false;
            *value = DbgEval(expr, &success);
            return success;
        };
        funcs.ModGetParty = [](duint addr)
        {
            return gMemory.load()->modPartyFromAddr(addr);
        };
        funcs.PatchInRange = [](duint start, duint end)
        {
            return false;
        };
        funcs.MemPatch = [](duint start, const unsigned char* data, duint size)
        {
            return gMemory.load()->write(start, data, size);
        };
        return funcs;
    }();
    return &f;
}

bool DbgGetLabelAt(duint addr, SEGTYPE /*seg*/, char* label)
{
    if(!addr || !label)
        return false;
    return gMemory.load()->labelFromAddr(addr, label, MAX_LABEL_SIZE);
}

bool DbgGetSymbolAt(duint addr, DbgSymbolInfo & out)
{
    if(!addr)
        return false;
    return gMemory.load()->symbolFromAddr(addr, out);
}

bool DbgGetModuleAt(duint addr, char* module)
{
    if(!addr || !module)
        return false;
    return gMemory.load()->modNameFromAddr(addr, module, MAX_MODULE_SIZE, false);
}

bool DbgGetCommentAt(duint addr, char* comment)
{
    return false;
}

// TODO: persist address colors in the cross debugger database.
bool DbgGetAddressColorAt(duint addr, unsigned int* color)
{
    return false;
}

bool DbgSetAddressColorRange(duint start, duint end, unsigned int color)
{
    return false;
}

void DbgDelAddressColorRange(duint start, duint end)
{
}

bool DbgGetBookmarkAt(duint addr)
{
    return false;
}

static std::atomic<BreakpointQueryFunc> gBreakpointQuery{nullptr};

void DbgSetBreakpointQuery(BreakpointQueryFunc func)
{
    gBreakpointQuery.store(func);
}

BPXTYPE DbgGetBpxTypeAt(duint addr)
{
    auto query = gBreakpointQuery.load();
    if(query)
        return query(addr);
    return bp_none;
}

bool DbgMemIsValidReadPtr(duint addr)
{
    return gMemory.load()->isValidPtr(addr);
}

// TODO: detect printable ASCII / UTF-16LE string at addr.
bool DbgGetStringAt(duint addr, char* str)
{
    return false;
}

static void trimRange(const char* & begin, const char* & end)
{
    while(begin < end && std::isspace(static_cast<unsigned char>(*begin)))
        ++begin;
    while(end > begin && std::isspace(static_cast<unsigned char>(end[-1])))
        --end;
}

static bool evalNumericOrReg(const char* begin, const char* end, duint & value)
{
    trimRange(begin, end);
    if(begin == end)
        return false;

    const auto len = static_cast<size_t>(end - begin);

    // 1. Explicit 0x / 0X prefix is always hexadecimal.
    if(len >= 2 && begin[0] == '0' && (begin[1] == 'x' || begin[1] == 'X'))
    {
        if(len == 2)
            return false;
        duint parsed = 0;
        const auto [ptr, ec] = std::from_chars(begin + 2, end, parsed, 16);
        if(ec != std::errc{} || ptr != end)
            return false;
        value = parsed;
        return true;
    }

    // 2. Register names.
    if(std::isalpha(static_cast<unsigned char>(begin[0])) && len <= 15)
    {
        char regName[16];
        bool validIdent = true;
        for(size_t i = 0; i < len; ++i)
        {
            const auto ch = static_cast<unsigned char>(begin[i]);
            if(!std::isalnum(ch) && ch != '_')
            {
                validIdent = false;
                break;
            }
            regName[i] = static_cast<char>(std::tolower(ch));
        }
        if(validIdent)
        {
            regName[len] = '\0';
            if(gMemory.load()->readRegister(regName, value))
                return true;
        }
    }

    // 3. Bare hexadecimal (matches Windows x64dbg so "rsp+c", "main+f" parse as hex offsets).
    duint parsed = 0;
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, 16);
    if(ec == std::errc{} && ptr == end)
    {
        value = parsed;
        return true;
    }
    return false;
}

static bool evalAtom(const char* begin, const char* end, duint & value, bool allowSymbol, bool allowModule)
{
    trimRange(begin, end);
    if(begin == end)
        return false;
    if(evalNumericOrReg(begin, end, value))
        return true;

    const auto len = static_cast<size_t>(end - begin);
    if((allowSymbol || allowModule) && len <= MAX_STRING_SIZE)
    {
        const std::string term(begin, len);
        auto* mem = gMemory.load();
        if(allowSymbol && mem->symbolFromName(term.c_str(), value))
            return true;
        if(allowModule && mem->modBaseFromName(term.c_str(), value))
            return true;
    }
    return false;
}

static bool evalSignedAtom(const char* begin, const char* end, duint & value, bool allowSymbol, bool allowModule)
{
    trimRange(begin, end);
    if(begin == end)
        return false;
    if(evalAtom(begin, end, value, allowSymbol, allowModule))
        return true;
    if(*begin == '+' || *begin == '-')
    {
        duint rhs = 0;
        if(evalAtom(begin + 1, end, rhs, allowSymbol, allowModule))
        {
            value = (*begin == '-') ? (static_cast<duint>(0) - rhs) : rhs;
            return true;
        }
    }
    return false;
}

static bool evalExpr(const char* begin, const char* end, duint & value)
{
    trimRange(begin, end);
    if(begin == end)
        return false;

    // Peel trailing "+/- <hex|register>" terms from the right so hyphenated modules and
    // C++ names ("ld-linux-x86-64:malloc+10", "Foo::operator<<(int)+8") stay intact.
    duint rhsAcc = 0;
    while(true)
    {
        trimRange(begin, end);
        if(begin == end)
            return false;

        duint whole = 0;
        if(evalSignedAtom(begin, end, whole, false, false))
        {
            value = whole + rhsAcc;
            return true;
        }

        const char* split = nullptr;
        duint rhs = 0;
        for(const char* p = end - 1; p > begin; --p)
        {
            if(*p != '+' && *p != '-')
                continue;

            // Keep the second sign in "rsp + -8" attached to RHS unless LHS is itself a
            // complete atom such as "libstdc++" or "Foo::operator++".
            const char* prev = p;
            while(prev > begin && std::isspace(static_cast<unsigned char>(prev[-1])))
                --prev;
            if(prev > begin && (prev[-1] == '+' || prev[-1] == '-'))
            {
                duint lhsProbe = 0;
                if(!evalSignedAtom(begin, p, lhsProbe, false, true) &&
                        !evalSignedAtom(begin, p, lhsProbe, true, false))
                    continue;
            }

            if(evalSignedAtom(p + 1, end, rhs, false, false))
            {
                split = p;
                break;
            }
        }
        if(split)
        {
            // Keep hyphenated module names like "ld-linux-x86-64" intact before peeling "-64".
            if(evalSignedAtom(begin, end, whole, false, true))
            {
                value = whole + rhsAcc;
                return true;
            }
            rhsAcc = (*split == '-') ? (rhsAcc - rhs) : (rhsAcc + rhs);
            end = split;
            continue;
        }

        if(evalSignedAtom(begin, end, whole, true, true))
        {
            value = whole + rhsAcc;
            return true;
        }
        return false;
    }
}

duint DbgEval(const char* expr, bool* success)
{
    if(success)
        *success = false;
    if(!expr)
        return 0;

    duint total = 0;
    if(!evalExpr(expr, expr + std::strlen(expr), total))
        return 0;

    if(success)
        *success = true;
    return total;
}

duint DbgValFromString(const char* expr)
{
    return DbgEval(expr, nullptr);
}

bool DbgCmdExec(const char* cmd)
{
    printf("DbgCmdExec(\"%s\")\n", cmd);
    return false;
}

bool DbgCmdExecDirect(const char* cmd)
{
    printf("DbgCmdExecDirect(\"%s\")\n", cmd);
    return false;
}

bool DbgCmdExec(const QString & cmd)
{
    return DbgCmdExec(cmd.toUtf8().constData());
}

bool DbgCmdExecDirect(const QString & cmd)
{
    return DbgCmdExecDirect(cmd.toUtf8().constData());
}

duint DbgMemFindBaseAddr(duint addr, duint* size)
{
    duint rangeBase = 0;
    duint rangeSize = 0;
    if(!gMemory.load()->getRange(addr, rangeBase, rangeSize))
        return 0;

    if(size != nullptr)
        *size = rangeSize;

    return rangeBase;
}

bool DbgMemRead(duint addr, void* dest, size_t size)
{
    return gMemory.load()->read(addr, dest, size);
}

FUNCTYPE DbgGetFunctionTypeAt(duint addr)
{
    return FUNC_NONE;
}

XREFTYPE DbgGetXrefTypeAt(duint addr)
{
    return XREF_NONE;
}

ARGTYPE DbgGetArgTypeAt(duint addr)
{
    return ARG_NONE;
}

LOOPTYPE DbgGetLoopTypeAt(duint addr, int depth)
{
    return LOOP_NONE;
}

duint DbgGetBranchDestination(duint addr)
{
    uint8_t data[MAX_DISASM_BUFFER];
    if(!DbgMemRead(addr, data, sizeof(data)))
        return 0;
    Zydis zydis(sizeof(duint) == 8); // TODO: architecture plumbed per-caller
    if(!zydis.Disassemble(addr, data))
        return 0;
    return zydis.BranchDestination();
}

bool DbgIsJumpGoingToExecute(duint addr)
{
    return false; // TODO
}

bool DbgXrefGet(duint addr, XREF_INFO* info)
{
    return false;
}

void DbgReleaseEncodeTypeBuffer(void* buffer)
{
    BridgeFree(buffer);
}

void* DbgGetEncodeTypeBuffer(duint addr, duint* size)
{
    return nullptr;
}

bool DbgSetEncodeType(duint addr, duint size, ENCODETYPE type)
{
    return false;
}

void DbgDelEncodeTypeRange(duint start, duint end)
{
}

void DbgDelEncodeTypeSegment(duint start)
{
}

// GUI

void GuiExecuteOnGuiThreadEx(GuiCallback callback, void* data)
{
    if(QThread::currentThread() == QCoreApplication::instance()->thread())
    {
        callback(data);
        return;
    }
    QMetaObject::invokeMethod(QCoreApplication::instance(), [callback, data]()
    {
        callback(data);
    }, Qt::QueuedConnection);
}

void GuiAddLogMessage(const char* msg)
{
    Bridge::getBridge()->addMsgToLog(msg);
}

void GuiUpdateAllViews()
{
    Bridge::getBridge()->repaintTableView();
}

void GuiUpdatePatches()
{
}

Bridge* Bridge::getBridge()
{
    static Bridge i;
    return &i;
}

void Bridge::CopyToClipboard(const QString & str)
{
    QGuiApplication::clipboard()->setText(str);
}

void Bridge::addMsgToLog(const QByteArray & bytes)
{
    printf("addMsgToLog: %s\n", bytes.data());
}

void Bridge::setDebugState(DBGSTATE state, duint cip)
{
    switch(state)
    {
    case paused:
        mIsRunning = false;
        mLastCip = cip;
        break;
    case running:
        mIsRunning = true;
        break;
    case stopped:
    case initialized:
        mIsRunning = false;
        mLastCip = 0;
        break;
    }
    emit dbgStateChanged(state);
}
