#include <ElfBug/process/ProcFs.h>
#include <fcntl.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>

namespace ElfBug::procfs
{
    namespace
    {
        constexpr std::string_view kWhitespace = " \t\n";

        uint64_t bootTimeMs()
        {
            static std::atomic<uint64_t> cached{0};
            const uint64_t known = cached.load(std::memory_order_relaxed);
            if(known != 0)
                return known;

            const std::string stat = ReadFile("/proc/stat");
            const uint64_t btime = ParseNumber<uint64_t>(FindValue(stat, "btime")).value_or(0);
            if(btime == 0)
                return 0;
            const uint64_t result = btime * 1000u;
            cached.store(result, std::memory_order_relaxed);
            return result;
        }

        std::string_view takeToken(std::string_view & text)
        {
            text.remove_prefix(std::min(text.find_first_not_of(kWhitespace), text.size()));
            const size_t end = std::min(text.find_first_of(kWhitespace), text.size());
            const std::string_view token = text.substr(0, end);
            text.remove_prefix(end);
            return token;
        }

        std::string_view takePiece(std::string_view & text, const char separator)
        {
            const size_t end = std::min(text.find(separator), text.size());
            const std::string_view piece = text.substr(0, end);
            text.remove_prefix(std::min(end + 1, text.size()));
            return piece;
        }
    }

    std::string Path(const pid_t pid, const std::string_view name)
    {
        std::string path = "/proc/" + std::to_string(pid) + "/";
        path += name;
        return path;
    }

    std::string TaskPath(const pid_t pid, const pid_t tid, const std::string_view name)
    {
        std::string path = "/proc/" + std::to_string(pid) + "/task/" + std::to_string(tid) + "/";
        path += name;
        return path;
    }

    std::string ReadFile(const std::string & path)
    {
        std::string text;
        const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if(fd == -1)
            return text;

        // /proc files report a size of zero, so read until EOF.
        char chunk[4096];
        for(;;)
        {
            const ssize_t n = read(fd, chunk, sizeof(chunk));
            if(n == -1 && errno == EINTR)
                continue;
            if(n == -1)
                text.clear();
            if(n <= 0)
                break;
            text.append(chunk, static_cast<size_t>(n));
        }

        close(fd);
        return text;
    }

    std::string ReadLine(const std::string & path)
    {
        std::string text = ReadFile(path);
        if(const size_t newline = text.find('\n'); newline != std::string::npos)
            text.resize(newline);
        return text;
    }

    // The kernel fails with ENAMETOOLONG rather than return a path longer than PATH_MAX.
    std::string ReadLink(const std::string & path)
    {
        char buffer[PATH_MAX];
        const ssize_t n = readlink(path.c_str(), buffer, sizeof(buffer));
        if(n <= 0 || static_cast<size_t>(n) >= sizeof(buffer))
            return {};
        return std::string(StripDeletedSuffix({buffer, static_cast<size_t>(n)}));
    }

    std::string_view Trim(const std::string_view text)
    {
        const size_t first = text.find_first_not_of(kWhitespace);
        if(first == std::string_view::npos)
            return {};
        return text.substr(first, text.find_last_not_of(kWhitespace) - first + 1);
    }

    std::vector<std::string_view> Split(std::string_view text, const char separator)
    {
        std::vector<std::string_view> pieces;
        while(!text.empty())
        {
            if(const std::string_view piece = takePiece(text, separator); !piece.empty())
                pieces.push_back(piece);
        }
        return pieces;
    }

    std::string_view FindValue(std::string_view text, const std::string_view key)
    {
        while(!text.empty())
        {
            const std::string_view line = takePiece(text, '\n');
            if(line.starts_with(key))
                return Trim(line.substr(key.size()));
        }
        return {};
    }

    std::string_view StripDeletedSuffix(std::string_view path)
    {
        constexpr std::string_view deleted = " (deleted)";
        if(path.ends_with(deleted))
            path.remove_suffix(deleted.size());
        return path;
    }

    // start-end perms offset major:minor inode [path]
    std::optional<MapsLine> ParseMapsLine(std::string_view line)
    {
        std::string_view range = takeToken(line);
        const std::string_view perms = takeToken(line);
        const auto offset = ParseNumber<uint64_t>(takeToken(line), 16);
        std::string_view device = takeToken(line);
        const auto inode = ParseNumber<ino_t>(takeToken(line));
        const auto major = ParseNumber<unsigned>(takePiece(device, ':'), 16);
        const auto minor = ParseNumber<unsigned>(device, 16);
        const auto start = ParseNumber<uint64_t>(takePiece(range, '-'), 16);
        const auto end = ParseNumber<uint64_t>(range, 16);
        if(perms.size() != 4 || !offset || !inode || !major || !minor || !start || !end)
            return std::nullopt;

        return MapsLine{*start, *end, *offset, {makedev(*major, *minor), *inode}, perms, StripDeletedSuffix(Trim(line))};
    }

    // comm (field 2) can hold spaces and parentheses, so it runs to the last ')'.
    std::vector<std::string_view> StatFields(const std::string_view stat)
    {
        const size_t open = stat.find('(');
        const size_t close = stat.rfind(')');
        if(open == std::string_view::npos || close == std::string_view::npos || close < open)
            return {};

        std::vector<std::string_view> fields = {{}, Trim(stat.substr(0, open)), stat.substr(open + 1, close - open - 1)};
        for(const std::string_view field : Split(Trim(stat.substr(close + 1)), ' '))
            fields.push_back(field);
        return fields;
    }

    ThreadStat ReadThreadStat(const pid_t pid, const pid_t tid)
    {
        ThreadStat result;
        const std::string stat = ReadFile(TaskPath(pid, tid, "stat"));
        const auto fields = StatFields(stat);
        const long ticks = sysconf(_SC_CLK_TCK);
        if(fields.size() <= kStatPolicy || ticks <= 0)
            return result;

        const auto milliseconds = [&](const size_t field)
        {
            return ParseNumber<uint64_t>(fields[field]).value_or(0) * 1000u / static_cast<uint64_t>(ticks);
        };
        const auto number = [&](const size_t field)
        {
            return ParseNumber<int32_t>(fields[field]);
        };

        result.userTimeMs = milliseconds(kStatUtime);
        result.kernelTimeMs = milliseconds(kStatStime);
        const uint64_t boot = bootTimeMs();
        result.startTimeMs = boot ? boot + milliseconds(kStatStartTime) : 0;
        result.nice = number(kStatNice).value_or(0);
        result.rtPriority = number(kStatRtPriority).value_or(0);
        result.policy = number(kStatPolicy).value_or(-1);
        return result;
    }

    std::string ReadThreadName(const pid_t pid, const pid_t tid)
    {
        return ReadLine(TaskPath(pid, tid, "comm"));
    }

    std::string ReadWaitReason(const pid_t pid, const pid_t tid)
    {
        std::string reason = ReadLine(TaskPath(pid, tid, "wchan"));
        if(reason == "0" || reason == "ptrace_stop" || reason == "do_signal_stop")
            return {};
        return reason;
    }

    bool HasPendingSignal(const pid_t pid, const pid_t tid, const int signal)
    {
        if(signal < 1 || signal > 64)
            return false;
        const std::string status = ReadFile(TaskPath(pid, tid, "status"));
        const auto mask = ParseNumber<uint64_t>(FindValue(status, "SigPnd:"), 16);
        if(!mask)
            return false;
        return (*mask & (uint64_t{1} << (signal - 1))) != 0;
    }

    int ReadPtraceScope()
    {
        return ParseNumber<int>(ReadLine("/proc/sys/kernel/yama/ptrace_scope")).value_or(0);
    }
}
