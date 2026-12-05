#include "core/SignalInfo.h"

#include <QCoreApplication>
#include <QStringList>
#include <charconv>
#include <csignal>
#include <optional>

namespace
{
    std::string_view trimWs(std::string_view text)
    {
        while(!text.empty() && (text.front() == ' ' || text.front() == '\t'))
            text.remove_prefix(1);
        while(!text.empty() && (text.back() == ' ' || text.back() == '\t'))
            text.remove_suffix(1);
        return text;
    }

    std::optional<int> parseHexInt(std::string_view text)
    {
        text = trimWs(text);
        int value = 0;
        const char* end = text.data() + text.size();
        const auto [ptr, ec] = std::from_chars(text.data(), end, value, 16);
        if(ec != std::errc{} || ptr != end)
            return std::nullopt;
        return value;
    }
    struct SignalEntry
    {
        int signal;
        const char* name;
        const char* desc;
    };

    // sigabbrev_np needs glibc 2.32 and the AppImage builds on 2.31.
    constexpr SignalEntry kStandardSignals[] =
    {
        {SIGHUP, "SIGHUP", QT_TRANSLATE_NOOP("SignalInfo", "Hangup")},
        {SIGINT, "SIGINT", QT_TRANSLATE_NOOP("SignalInfo", "Interrupt")},
        {SIGQUIT, "SIGQUIT", QT_TRANSLATE_NOOP("SignalInfo", "Quit")},
        {SIGILL, "SIGILL", QT_TRANSLATE_NOOP("SignalInfo", "Illegal instruction")},
        {SIGTRAP, "SIGTRAP", QT_TRANSLATE_NOOP("SignalInfo", "Trace/breakpoint trap")},
        {SIGABRT, "SIGABRT", QT_TRANSLATE_NOOP("SignalInfo", "Aborted")},
        {SIGBUS, "SIGBUS", QT_TRANSLATE_NOOP("SignalInfo", "Bus error")},
        {SIGFPE, "SIGFPE", QT_TRANSLATE_NOOP("SignalInfo", "Floating-point exception")},
        {SIGKILL, "SIGKILL", QT_TRANSLATE_NOOP("SignalInfo", "Killed (cannot be filtered)")},
        {SIGUSR1, "SIGUSR1", QT_TRANSLATE_NOOP("SignalInfo", "User-defined signal 1")},
        {SIGSEGV, "SIGSEGV", QT_TRANSLATE_NOOP("SignalInfo", "Segmentation fault")},
        {SIGUSR2, "SIGUSR2", QT_TRANSLATE_NOOP("SignalInfo", "User-defined signal 2")},
        {SIGPIPE, "SIGPIPE", QT_TRANSLATE_NOOP("SignalInfo", "Broken pipe")},
        {SIGALRM, "SIGALRM", QT_TRANSLATE_NOOP("SignalInfo", "Alarm clock")},
        {SIGTERM, "SIGTERM", QT_TRANSLATE_NOOP("SignalInfo", "Terminated")},
#ifdef SIGSTKFLT
        {SIGSTKFLT, "SIGSTKFLT", QT_TRANSLATE_NOOP("SignalInfo", "Stack fault")},
#endif
        {SIGCHLD, "SIGCHLD", QT_TRANSLATE_NOOP("SignalInfo", "Child status changed")},
        {SIGCONT, "SIGCONT", QT_TRANSLATE_NOOP("SignalInfo", "Continued")},
        {SIGSTOP, "SIGSTOP", QT_TRANSLATE_NOOP("SignalInfo", "Stopped (cannot be filtered)")},
        {SIGTSTP, "SIGTSTP", QT_TRANSLATE_NOOP("SignalInfo", "Stopped (terminal)")},
        {SIGTTIN, "SIGTTIN", QT_TRANSLATE_NOOP("SignalInfo", "Stopped (tty input)")},
        {SIGTTOU, "SIGTTOU", QT_TRANSLATE_NOOP("SignalInfo", "Stopped (tty output)")},
        {SIGURG, "SIGURG", QT_TRANSLATE_NOOP("SignalInfo", "Urgent I/O condition")},
        {SIGXCPU, "SIGXCPU", QT_TRANSLATE_NOOP("SignalInfo", "CPU time limit exceeded")},
        {SIGXFSZ, "SIGXFSZ", QT_TRANSLATE_NOOP("SignalInfo", "File size limit exceeded")},
        {SIGVTALRM, "SIGVTALRM", QT_TRANSLATE_NOOP("SignalInfo", "Virtual timer expired")},
        {SIGPROF, "SIGPROF", QT_TRANSLATE_NOOP("SignalInfo", "Profiling timer expired")},
        {SIGWINCH, "SIGWINCH", QT_TRANSLATE_NOOP("SignalInfo", "Window size changed")},
        {SIGIO, "SIGIO", QT_TRANSLATE_NOOP("SignalInfo", "I/O possible")},
#ifdef SIGPWR
        {SIGPWR, "SIGPWR", QT_TRANSLATE_NOOP("SignalInfo", "Power failure")},
#endif
        {SIGSYS, "SIGSYS", QT_TRANSLATE_NOOP("SignalInfo", "Bad system call")},
    };

    const SignalEntry* findStandardSignal(const int signal)
    {
        for(const auto & entry : kStandardSignals)
        {
            if(entry.signal == signal)
                return &entry;
        }
        return nullptr;
    }
}

bool signalFiltersEqual(const ElfBugSignalFilter & a, const ElfBugSignalFilter & b)
{
    return a.stop == b.stop && a.log == b.log && a.pass == b.pass;
}

QString linuxSignalName(const int signal)
{
    if(const auto* entry = findStandardSignal(signal))
        return QString::fromLatin1(entry->name);
    if(signal == SIGRTMIN)
        return QStringLiteral("SIGRTMIN");
    if(signal > SIGRTMIN && signal <= SIGRTMAX)
        return QStringLiteral("SIGRTMIN+%1").arg(signal - SIGRTMIN);
    return QStringLiteral("SIG%1").arg(signal);
}

QString linuxSignalDescription(const int signal)
{
    if(const auto* entry = findStandardSignal(signal))
        return QCoreApplication::translate("SignalInfo", entry->desc);
    if(signal >= 32 && signal < SIGRTMIN)
        return QCoreApplication::translate("SignalInfo", "C library internal signal");
    if(signal == 34 && signal >= SIGRTMIN)
        return QCoreApplication::translate("SignalInfo", "Real-time signal (quiet by default; reserved by musl)");
    if(signal >= SIGRTMIN && signal <= SIGRTMAX)
        return QCoreApplication::translate("SignalInfo", "Real-time signal");
    return {};
}

bool isSynchronousFaultSignal(const int signal)
{
    switch(signal)
    {
    case SIGSEGV:
    case SIGBUS:
    case SIGILL:
    case SIGFPE:
        return true;
    default:
        return false;
    }
}

ElfBugSignalFilter defaultSignalFilter(const int signal)
{
    ElfBugSignalFilter filter{true, true, true};
    ElfBugGetDefaultSignalFilter(signal, &filter);
    return filter;
}

SignalFilterTable defaultSignalFilterTable()
{
    SignalFilterTable table{};
    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
        table[sig] = defaultSignalFilter(sig);
    return table;
}

SignalFilterTable parseSignalFilterSetting(std::string_view text)
{
    SignalFilterTable table = defaultSignalFilterTable();

    while(!text.empty())
    {
        const size_t comma = text.find(',');
        std::string_view entry = text.substr(0, comma);
        text = comma == std::string_view::npos ? std::string_view{} :
               text.substr(comma + 1);
        if(entry.empty())
            continue;

        std::string_view parts[4];
        size_t count = 0;
        bool extraColon = false;
        while(count < 4)
        {
            const size_t colon = entry.find(':');
            parts[count++] = trimWs(entry.substr(0, colon));
            if(colon == std::string_view::npos)
                break;
            entry.remove_prefix(colon + 1);
            if(count == 4)
                extraColon = true;
        }
        if(count != 4 || extraColon)
            continue;

        const size_t dash = parts[0].find('-');
        if(dash == std::string_view::npos)
            continue;

        const auto first = parseHexInt(parts[0].substr(0, dash));
        const auto last = parseHexInt(parts[0].substr(dash + 1));
        if(!first || !last || *first < 1 || *first > *last || *last > kMaxLinuxSignal)
            continue;

        const bool breakValid = parts[1] == "first" || parts[1] == "second" || parts[1] == "nobreak";
        const bool logValid = parts[2] == "log" || parts[2] == "nolog";
        const bool handledValid = parts[3] == "debuggee" || parts[3] == "debugger";
        if(!breakValid || !logValid || !handledValid)
            continue;

        ElfBugSignalFilter filter{};
        filter.stop = parts[1] != "nobreak";
        filter.log = parts[2] == "log";
        filter.pass = parts[3] == "debuggee";

        for(int sig = *first; sig <= *last; ++sig)
        {
            if(ElfBugIsSignalFilterable(sig))
                table[sig] = filter;
        }
    }

    return table;
}

QString formatSignalFilterSetting(const SignalFilterTable & filters)
{
    QStringList entries;
    for(int sig = 1; sig <= kMaxLinuxSignal; ++sig)
    {
        if(!ElfBugIsSignalFilterable(sig))
            continue;

        const ElfBugSignalFilter rule = filters[sig];
        if(signalFiltersEqual(rule, defaultSignalFilter(sig)))
            continue;

        int last = sig;
        while(last + 1 <= kMaxLinuxSignal &&
                ElfBugIsSignalFilterable(last + 1) &&
                !signalFiltersEqual(filters[last + 1], defaultSignalFilter(last + 1)) &&
                signalFiltersEqual(filters[last + 1], rule))
        {
            ++last;
        }

        entries.push_back(QString::asprintf("%08X-%08X:%s:%s:%s",
                                            static_cast<unsigned int>(sig),
                                            static_cast<unsigned int>(last),
                                            rule.stop ? "first" : "nobreak",
                                            rule.log ? "log" : "nolog",
                                            rule.pass ? "debuggee" : "debugger"));
        sig = last;
    }
    return entries.join(QLatin1Char(','));
}
