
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

static bool evalTerm(const char* begin, const char* end, duint & value, bool allowSymbol = true)
{
    while(begin < end && std::isspace(static_cast<unsigned char>(*begin)))
        ++begin;
    while(end > begin && std::isspace(static_cast<unsigned char>(end[-1])))
        --end;
    if(begin == end)
        return false;

    const auto len = static_cast<size_t>(end - begin);

    // 1. Explicit 0x / 0X prefix is always hexadecimal.
    if(len >= 2 && begin[0] == '0' && (begin[1] == 'x' || begin[1] == 'X'))
    {
        const char* hexBegin = begin + 2;
        if(hexBegin == end)
            return false;
        duint parsed = 0;
        const auto [ptr, ec] = std::from_chars(hexBegin, end, parsed, 16);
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

    // 3. Bare hexadecimal before bare symbols (matches Windows x64dbg so "rsp+c", "rbp-10", "main+f"
    //    never resolve hex offsets to local symbols; hex-named symbols still work as "mod:add").
    {
        duint parsed = 0;
        const auto [ptr, ec] = std::from_chars(begin, end, parsed, 16);
        if(ec == std::errc{} && ptr == end)
        {
            value = parsed;
            return true;
        }
    }

    // 4. Symbols and loaded module bases (mod:sym, mod.sym, JMP.&sym, &sym, C++ names, or module name).
    if(len <= MAX_STRING_SIZE)
    {
        const std::string term(begin, len);
        auto* mem = gMemory.load();
        if(allowSymbol && mem->symbolFromName(term.c_str(), value))
            return true;
        if(mem->modBaseFromName(term.c_str(), value))
            return true;
    }

    return false;
}

static bool evalSignedTerm(const char* begin, const char* end, duint & value, bool allowSymbol)
{
    while(begin < end && std::isspace(static_cast<unsigned char>(*begin)))
        ++begin;
    while(end > begin && std::isspace(static_cast<unsigned char>(end[-1])))
        --end;
    if(begin == end)
        return false;
    if(evalTerm(begin, end, value, allowSymbol))
        return true;
    if(*begin == '+' || *begin == '-')
    {
        duint rhs = 0;
        if(evalTerm(begin + 1, end, rhs, allowSymbol))
        {
            value = (*begin == '-') ? (static_cast<duint>(0) - rhs) : rhs;
            return true;
        }
    }
    return false;
}

static bool isOperatorAngle(const char* begin, const char* p)
{
    const char* opStart = p;
    while(opStart > begin && (opStart[-1] == '>' || opStart[-1] == '<' || opStart[-1] == '=' || opStart[-1] == '-'))
        --opStart;
    if(static_cast<size_t>(opStart - begin) < 8 || std::memcmp(opStart - 8, "operator", 8) != 0)
        return false;
    if(opStart - 8 == begin)
        return true;
    const auto prev = static_cast<unsigned char>(opStart[-9]);
    return !std::isalnum(prev) && prev != '_';
}

static bool evalModuleQualifiedFast(const char* begin, const char* end, duint & value)
{
    // If the expression has a single top-level ':' whose left side is a loaded module
    // (e.g. "my-libc:printf"), resolve directly before splitting on '-' in the module name.
    int parenDepth = 0;
    int angleDepth = 0;
    int bracketDepth = 0;
    const char* colon = nullptr;
    for(const char* p = begin; p < end; ++p)
    {
        const char ch = *p;
        if(ch == '(')
            ++parenDepth;
        else if(ch == ')' && parenDepth > 0)
            --parenDepth;
        else if(ch == '[')
            ++bracketDepth;
        else if(ch == ']' && bracketDepth > 0)
            --bracketDepth;
        else if(parenDepth == 0 && ch == '<')
            ++angleDepth;
        else if(parenDepth == 0 && ch == '>' && angleDepth > 0)
            --angleDepth;
        else if(parenDepth == 0 && angleDepth == 0 && bracketDepth == 0 && ch == ':')
        {
            if(p + 1 < end && p[1] == ':')
            {
                ++p;
                continue;
            }
            colon = p;
            break;
        }
    }
    if(!colon)
        return false;

    const char* modEnd = colon;
    while(modEnd > begin && std::isspace(static_cast<unsigned char>(modEnd[-1])))
        --modEnd;
    if(modEnd <= begin || static_cast<size_t>(modEnd - begin) > MAX_MODULE_SIZE)
        return false;

    const std::string mod(begin, static_cast<size_t>(modEnd - begin));
    duint modBase = 0;
    auto* mem = gMemory.load();
    if(!mem->modBaseFromName(mod.c_str(), modBase))
        return false;

    const auto len = static_cast<size_t>(end - begin);
    if(len > MAX_STRING_SIZE)
        return false;
    const std::string full(begin, len);
    return mem->symbolFromName(full.c_str(), value);
}

static bool evalExpr(const char* begin, const char* end, duint & value)
{
    while(begin < end && std::isspace(static_cast<unsigned char>(*begin)))
        ++begin;
    while(end > begin && std::isspace(static_cast<unsigned char>(end[-1])))
        --end;
    if(begin == end)
        return false;

    const char* const origBegin = begin;
    const char* const origEnd = end;
    duint rhsAcc = 0;

    while(true)
    {
        while(begin < end && std::isspace(static_cast<unsigned char>(*begin)))
            ++begin;
        while(end > begin && std::isspace(static_cast<unsigned char>(end[-1])))
            --end;
        if(begin == end)
            break;

        // Try fast terms first (0x hex, registers, bare hex, module names like libstdc++ / ld-linux-x86-64,
        // and loaded module:symbol) before '+' / '-' splitting, avoiding full-symbol demangle scans on "rsp+8".
        duint whole = 0;
        if(evalSignedTerm(begin, end, whole, false) || evalModuleQualifiedFast(begin, end, whole))
        {
            value = whole + rhsAcc;
            return true;
        }

        // Peel off the rightmost top-level '+ term' or '- term' outside (), <>, [].
        const char* split = nullptr;
        duint rhs = 0;
        int parenDepth = 0;
        int angleDepth = 0;
        int bracketDepth = 0;
        for(const char* p = end - 1; p > begin; --p)
        {
            const char ch = *p;
            if(ch == ')')
                ++parenDepth;
            else if(ch == '(' && parenDepth > 0)
                --parenDepth;
            else if(ch == ']')
                ++bracketDepth;
            else if(ch == '[' && bracketDepth > 0)
                --bracketDepth;
            else if(parenDepth == 0 && ch == '>' && !isOperatorAngle(begin, p))
                ++angleDepth;
            else if(parenDepth == 0 && ch == '<' && angleDepth > 0 && !isOperatorAngle(begin, p))
                --angleDepth;
            else if(parenDepth == 0 && angleDepth == 0 && bracketDepth == 0 && (ch == '+' || ch == '-'))
            {
                // If preceded by another '+'/'-' (e.g. "rsp + -8"), keep this sign attached to RHS
                // unless the LHS before p is itself a valid fast term (e.g. "libstdc+++0x1000").
                const char* prev = p;
                while(prev > begin && std::isspace(static_cast<unsigned char>(prev[-1])))
                    --prev;
                if(prev > begin && (prev[-1] == '+' || prev[-1] == '-'))
                {
                    duint lhsProbe = 0;
                    if(!evalTerm(begin, p, lhsProbe, false))
                        continue;
                }

                const char* rhsBegin = p + 1;
                while(rhsBegin < end && std::isspace(static_cast<unsigned char>(*rhsBegin)))
                    ++rhsBegin;
                if(rhsBegin < end && *rhsBegin != '(' && *rhsBegin != ')' && *rhsBegin != '>' && *rhsBegin != ']' &&
                        evalSignedTerm(rhsBegin, end, rhs, true))
                {
                    split = p;
                    break;
                }
            }
        }
        if(split)
        {
            rhsAcc = (*split == '-') ? (rhsAcc - rhs) : (rhsAcc + rhs);
            end = split;
            continue;
        }

        // No binary '+' / '-' split matched: try full symbol lookup on the remaining expression
        // (covers bare symbols, C++ templates, and operator+ / operator-).
        if(evalSignedTerm(begin, end, whole, true))
        {
            value = whole + rhsAcc;
            return true;
        }
        break;
    }

    // Fallback when a greedy split consumed '-' inside a full symbol name (e.g. "non-virtual thunk to ...").
    if(end != origEnd && evalSignedTerm(origBegin, origEnd, value, true))
        return true;
    return false;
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
