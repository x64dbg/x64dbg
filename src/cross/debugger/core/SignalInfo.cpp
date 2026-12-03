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
}

bool signalFiltersEqual(const ElfBugSignalFilter & a, const ElfBugSignalFilter & b)
{
    return a.stop == b.stop && a.log == b.log && a.pass == b.pass;
}

// sigabbrev_np needs glibc 2.32 and the AppImage builds on 2.31.
QString linuxSignalName(const int signal)
{
    switch(signal)
    {
#define SIGNAL_NAME(name) case name: return QStringLiteral(#name);
        SIGNAL_NAME(SIGHUP)
        SIGNAL_NAME(SIGINT)
        SIGNAL_NAME(SIGQUIT)
        SIGNAL_NAME(SIGILL)
        SIGNAL_NAME(SIGTRAP)
        SIGNAL_NAME(SIGABRT)
        SIGNAL_NAME(SIGBUS)
        SIGNAL_NAME(SIGFPE)
        SIGNAL_NAME(SIGKILL)
        SIGNAL_NAME(SIGUSR1)
        SIGNAL_NAME(SIGSEGV)
        SIGNAL_NAME(SIGUSR2)
        SIGNAL_NAME(SIGPIPE)
        SIGNAL_NAME(SIGALRM)
        SIGNAL_NAME(SIGTERM)
#ifdef SIGSTKFLT
        SIGNAL_NAME(SIGSTKFLT)
#endif
        SIGNAL_NAME(SIGCHLD)
        SIGNAL_NAME(SIGCONT)
        SIGNAL_NAME(SIGSTOP)
        SIGNAL_NAME(SIGTSTP)
        SIGNAL_NAME(SIGTTIN)
        SIGNAL_NAME(SIGTTOU)
        SIGNAL_NAME(SIGURG)
        SIGNAL_NAME(SIGXCPU)
        SIGNAL_NAME(SIGXFSZ)
        SIGNAL_NAME(SIGVTALRM)
        SIGNAL_NAME(SIGPROF)
        SIGNAL_NAME(SIGWINCH)
        SIGNAL_NAME(SIGIO)
#ifdef SIGPWR
        SIGNAL_NAME(SIGPWR)
#endif
        SIGNAL_NAME(SIGSYS)
#undef SIGNAL_NAME
    default:
        if(signal == SIGRTMIN)
            return QStringLiteral("SIGRTMIN");
        if(signal > SIGRTMIN && signal <= SIGRTMAX)
            return QStringLiteral("SIGRTMIN+%1").arg(signal - SIGRTMIN);
        return QStringLiteral("SIG%1").arg(signal);
    }
}

QString linuxSignalDescription(const int signal)
{
    auto trDesc = [](const char* text)
    {
        return QCoreApplication::translate("SignalInfo", text);
    };

    switch(signal)
    {
    case SIGHUP:
        return trDesc("Hangup");
    case SIGINT:
        return trDesc("Interrupt");
    case SIGQUIT:
        return trDesc("Quit");
    case SIGILL:
        return trDesc("Illegal instruction");
    case SIGTRAP:
        return trDesc("Trace/breakpoint trap");
    case SIGABRT:
        return trDesc("Aborted");
    case SIGBUS:
        return trDesc("Bus error");
    case SIGFPE:
        return trDesc("Floating-point exception");
    case SIGKILL:
        return trDesc("Killed (cannot be filtered)");
    case SIGUSR1:
        return trDesc("User-defined signal 1");
    case SIGSEGV:
        return trDesc("Segmentation fault");
    case SIGUSR2:
        return trDesc("User-defined signal 2");
    case SIGPIPE:
        return trDesc("Broken pipe");
    case SIGALRM:
        return trDesc("Alarm clock");
    case SIGTERM:
        return trDesc("Terminated");
#ifdef SIGSTKFLT
    case SIGSTKFLT:
        return trDesc("Stack fault");
#endif
    case SIGCHLD:
        return trDesc("Child status changed");
    case SIGCONT:
        return trDesc("Continued");
    case SIGSTOP:
        return trDesc("Stopped (cannot be filtered)");
    case SIGTSTP:
        return trDesc("Stopped (terminal)");
    case SIGTTIN:
        return trDesc("Stopped (tty input)");
    case SIGTTOU:
        return trDesc("Stopped (tty output)");
    case SIGURG:
        return trDesc("Urgent I/O condition");
    case SIGXCPU:
        return trDesc("CPU time limit exceeded");
    case SIGXFSZ:
        return trDesc("File size limit exceeded");
    case SIGVTALRM:
        return trDesc("Virtual timer expired");
    case SIGPROF:
        return trDesc("Profiling timer expired");
    case SIGWINCH:
        return trDesc("Window size changed");
    case SIGIO:
        return trDesc("I/O possible");
#ifdef SIGPWR
    case SIGPWR:
        return trDesc("Power failure");
#endif
    case SIGSYS:
        return trDesc("Bad system call");
    default:
        if(signal >= 32 && signal < SIGRTMIN)
            return trDesc("C library internal signal");
        if(signal == 34 && signal >= SIGRTMIN)
            return trDesc("Real-time signal (quiet by default; reserved by musl)");
        if(signal >= SIGRTMIN && signal <= SIGRTMAX)
            return trDesc("Real-time signal");
        return {};
    }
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
