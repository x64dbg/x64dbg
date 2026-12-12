#include "ApiSession.h"
#include <memory>
#include <set>
#include <mutex>
#include <sched.h>
#include <sys/resource.h>
#include "targets/TargetUtil.h"

namespace
{
    namespace procfs = ElfBug::procfs;
    using namespace ElfBug::test;
}

TEST_CASE("C API reports a signal stop with the faulting registers", "[api][exception]")
{
    ApiSession s(FIXTURE("segfault"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    const auto site = s.Symbol("sf_fault_site");

    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.exceptionSignal.has_value(); }));

    ElfBugRegisters regs = {};
    REQUIRE(ElfBugGetRegisters(s.dbg, &regs));
    {
        std::lock_guard lock(s.events.mutex);
        REQUIRE(*s.events.exceptionSignal == SIGSEGV);
        REQUIRE(s.events.exceptionAddress == kSegfaultAddress);
    }
    REQUIRE(regs.rip == site);
    REQUIRE(ElfBugMemIsCodePtr(s.dbg, regs.rip));

    ElfBugContinue(s.dbg);
    REQUIRE(s.WaitForExit());
    REQUIRE(*s.events.exitCode == -SIGSEGV);
}

TEST_CASE("Module lookups report the lowest mapping of the image", "[api][memory]")
{
    ApiSession s(FIXTURE("segfault"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    const auto site = s.Symbol("sf_fault_site");

    const pid_t pid = ElfBugGetPid(s.dbg);
    const std::string exe = procfs::ReadLink(procfs::Path(pid, "exe"));
    const std::string maps = procfs::ReadFile(procfs::Path(pid, "maps"));

    uint64_t lowest = UINT64_MAX;
    for(const std::string_view line : procfs::Split(maps, '\n'))
    {
        const auto entry = procfs::ParseMapsLine(line);
        if(entry && entry->path == exe)
            lowest = std::min<uint64_t>(lowest, entry->start);
    }
    REQUIRE(lowest != UINT64_MAX);
    REQUIRE(lowest < site);

    uint64_t base = 0;
    REQUIRE(ElfBugModBaseFromAddr(s.dbg, site, &base));
    REQUIRE(base == lowest);

    char name[64] = {};
    REQUIRE(ElfBugModNameFromAddr(s.dbg, site, name, sizeof(name), false));
    REQUIRE(std::string(name) == "segfault");
    REQUIRE_FALSE(ElfBugModBaseFromAddr(s.dbg, 0x10, &base));
}

TEST_CASE("Module lookups name an image whose path is longer than a maps line", "[api][memory]")
{
    namespace fs = std::filesystem;

    const fs::path root = fs::path(ELFBUG_TESTS_TARGETS_DIR) / "elfbug_long_path";
    const RemoveOnExit cleanup{root};
    fs::path dir = root;
    for(int i = 0; i < 4; i++)
        dir /= std::string(150, 'd');
    fs::create_directories(dir);
    const fs::path target = dir / "long_module";
    fs::copy_file(FIXTURE("segfault"), target, fs::copy_options::overwrite_existing);

    ApiSession s(target.string());
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    const auto site = s.Symbol("sf_fault_site");

    char name[64] = {};
    REQUIRE(ElfBugModNameFromAddr(s.dbg, site, name, sizeof(name), false));
    REQUIRE(std::string(name) == "long_module");
}

TEST_CASE("C API builds the memory map at the stop before the first lookup", "[memorymap][api]")
{
    namespace fs = std::filesystem;

    const fs::path dir = fs::path(ELFBUG_TESTS_TARGETS_DIR) / "elfbug_preload";
    const RemoveOnExit cleanup{dir};
    fs::create_directories(dir);
    const fs::path target = dir / "before_rename";
    fs::copy_file(FIXTURE("segfault"), target, fs::copy_options::overwrite_existing);

    ApiSession s(target.string());
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    const auto site = s.Symbol("sf_fault_site");

    fs::rename(target, dir / "after_rename");

    char name[64] = {};
    REQUIRE(ElfBugModNameFromAddr(s.dbg, site, name, sizeof(name), false));
    REQUIRE(std::string(name) == "before_rename");
}

TEST_CASE("C API arms a breakpoint queued right before Continue", "[api][breakpoint]")
{
    ApiSession s(FIXTURE("segfault"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    const auto site = s.Symbol("sf_fault_site");

    REQUIRE(ElfBugSetBreakpoint(s.dbg, site));
    ElfBugContinue(s.dbg);

    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress.has_value() || s.events.exceptionSignal.has_value(); }));
    {
        std::lock_guard lock(s.events.mutex);
        REQUIRE(s.events.breakpointAddress == site);
        REQUIRE_FALSE(s.events.exceptionSignal.has_value());
    }

    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.exceptionSignal.has_value(); }));
    ElfBugContinue(s.dbg);
    REQUIRE(s.WaitForExit());
}

TEST_CASE("C API breakpoint operations return real errors synchronously", "[api][breakpoint]")
{
    ApiSession s(FIXTURE("segfault"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    const auto site = s.Symbol("sf_fault_site");

    REQUIRE_FALSE(ElfBugSetBreakpoint(s.dbg, 0));
    REQUIRE_FALSE(ElfBugIsBreakpointEffective(s.dbg, 0));
    REQUIRE_FALSE(ElfBugDeleteBreakpoint(s.dbg, site));

    REQUIRE(ElfBugSetBreakpoint(s.dbg, site));
    REQUIRE(ElfBugIsBreakpointEffective(s.dbg, site));
    REQUIRE_FALSE(ElfBugSetBreakpoint(s.dbg, site));

    REQUIRE(ElfBugDeleteBreakpoint(s.dbg, site));
    REQUIRE_FALSE(ElfBugIsBreakpointEffective(s.dbg, site));
    REQUIRE_FALSE(ElfBugDeleteBreakpoint(s.dbg, site));
}

TEST_CASE("C API sets and deletes breakpoints synchronously while the target runs", "[api][breakpoint]")
{
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    const auto site = s.Symbol("ts_worker_tick");
    const auto idleSite = s.Symbol("ts_fault_site");

    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.createdTids.size() == 4; }, std::chrono::seconds(10)));
    REQUIRE_FALSE(ElfBugIsPaused(s.dbg));

    REQUIRE_FALSE(ElfBugSetRegister(s.dbg, "r15", 0x1234));
    REQUIRE_FALSE(ElfBugSetBreakpoint(s.dbg, 0));
    REQUIRE(ElfBugSetBreakpoint(s.dbg, idleSite));
    REQUIRE(ElfBugIsBreakpointEffective(s.dbg, idleSite));
    REQUIRE_FALSE(ElfBugIsPaused(s.dbg));
    REQUIRE(ElfBugDeleteBreakpoint(s.dbg, idleSite));
    REQUIRE_FALSE(ElfBugIsBreakpointEffective(s.dbg, idleSite));
    REQUIRE_FALSE(ElfBugIsPaused(s.dbg));

    REQUIRE(ElfBugSetBreakpoint(s.dbg, site));
    REQUIRE(ElfBugIsBreakpointEffective(s.dbg, site));

    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress == site; }, std::chrono::seconds(10)));
    REQUIRE(ElfBugDeleteBreakpoint(s.dbg, site));
    REQUIRE_FALSE(ElfBugIsBreakpointEffective(s.dbg, site));

    REQUIRE(ElfBugStop(s.dbg));
    REQUIRE(s.WaitForExit(std::chrono::seconds(10)));

    REQUIRE_FALSE(ElfBugSetBreakpoint(s.dbg, site));
    REQUIRE_FALSE(ElfBugDeleteBreakpoint(s.dbg, site));
    REQUIRE_FALSE(ElfBugSetRegister(s.dbg, "r15", 0x5678));
}

TEST_CASE("C API breakpoint set works from inside a stop callback", "[api][breakpoint]")
{
    bool setOk = false;
    bool effective = false;
    uint64_t site = 0;

    ApiSession s(FIXTURE("segfault"), [&](ElfBugDebugger* dbg)
    {
        const auto resolved = ResolveRuntimeAddress(FIXTURE("segfault"), ElfBugGetPid(dbg), "sf_fault_site");
        if(resolved)
        {
            site = *resolved;
            setOk = ElfBugSetBreakpoint(dbg, site);
            effective = ElfBugIsBreakpointEffective(dbg, site);
        }
    });
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    REQUIRE(setOk);
    REQUIRE(effective);

    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress == site; }));
}

TEST_CASE("C API reports no current thread while the debuggee runs", "[api][thread]")
{
    ApiSession s(FIXTURE("run_endlessly"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    REQUIRE(ElfBugGetCurrentTid(s.dbg) == ElfBugGetPid(s.dbg));

    ElfBugContinue(s.dbg);
    REQUIRE(ElfBugGetCurrentTid(s.dbg) == 0);

    REQUIRE(s.Pause());
    REQUIRE(ElfBugGetCurrentTid(s.dbg) == ElfBugGetPid(s.dbg));
}

TEST_CASE("C API reports thread creation and exit", "[api][thread]")
{
    ApiSession s(FIXTURE("multi_threaded"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    ElfBugContinue(s.dbg);
    REQUIRE(s.WaitForExit());

    REQUIRE(*s.events.exitCode == 5);
    REQUIRE(ElfBugGetThreadList(s.dbg, nullptr, 0) == 0);
    const std::set<pid_t> created(s.events.createdTids.begin(), s.events.createdTids.end());
    const std::set<pid_t> exited(s.events.exitedTids.begin(), s.events.exitedTids.end());
    REQUIRE(s.events.createdTids.size() == 5);
    REQUIRE(s.events.exitedTids.size() == 5);
    REQUIRE(created.size() == 5);
    REQUIRE(exited == created);
    REQUIRE(created.count(s.events.pid) == 0);
}

TEST_CASE("C API reports which thread stopped", "[api][thread]")
{
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    REQUIRE(ElfBugGetCurrentTid(s.dbg) == ElfBugGetPid(s.dbg));

    const auto site = s.Symbol("ts_worker_started");
    REQUIRE(ElfBugSetBreakpoint(s.dbg, site));

    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress.has_value(); }, std::chrono::seconds(10)));

    {
        const pid_t stoppedTid = ElfBugGetCurrentTid(s.dbg);
        std::lock_guard lock(s.events.mutex);
        REQUIRE(*s.events.breakpointAddress == site);
        REQUIRE(stoppedTid != s.events.pid);
        REQUIRE(std::find(s.events.createdTids.begin(), s.events.createdTids.end(), stoppedTid) != s.events.createdTids.end());
    }

    REQUIRE(ElfBugStop(s.dbg));
    REQUIRE(s.WaitForExit(std::chrono::seconds(10)));
}

TEST_CASE("C API lists every thread of a paused process", "[api][thread]")
{
    const auto nowMs = []
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch()).count());
    };
    const std::uint64_t before = nowMs();
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    ElfBugThreadInfo main = {};
    REQUIRE(ElfBugGetThreadList(s.dbg, &main, 1) == 1);
    REQUIRE(main.tid == ElfBugGetPid(s.dbg));
    REQUIRE(main.number == 0);
    ElfBugRegisters regs = {};
    REQUIRE(ElfBugGetRegisters(s.dbg, &regs));
    REQUIRE(main.rip == regs.rip);
    REQUIRE(main.fs_base == regs.fs_base);
    REQUIRE(std::string(main.name) == "threads_spin");
    REQUIRE(main.policy == sched_getscheduler(0));
    REQUIRE(main.nice == getpriority(PRIO_PROCESS, 0));
    REQUIRE(main.start_time_ms + 2000 >= before);
    REQUIRE(main.start_time_ms <= nowMs() + 2000);

    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.createdTids.size() == 4; }, std::chrono::seconds(10)));
    const auto workerCpuTime = [&]
    {
        std::uint64_t total = 0;
        for(const auto & info : ElfBugThreadList(s.dbg))
        {
            if(info.number != 0)
                total += info.user_time_ms + info.kernel_time_ms;
        }
        return total;
    };
    REQUIRE(WaitUntil([&] { return workerCpuTime() != 0; }));
    REQUIRE(s.Pause());

    const pid_t niced = [&]
    {
        std::lock_guard lock(s.events.mutex);
        return s.events.createdTids.front();
    }();
    REQUIRE(setpriority(PRIO_PROCESS, niced, 5) == 0);

    REQUIRE(ElfBugGetThreadList(s.dbg, nullptr, 0) == 5);
    ElfBugThreadInfo three[3] = {};
    three[2].tid = -1;
    REQUIRE(ElfBugGetThreadList(s.dbg, three, 2) == 5);
    REQUIRE(three[0].number == 0);
    REQUIRE(three[1].number == 1);
    REQUIRE(three[2].tid == -1);

    ElfBugThreadInfo all[5] = {};
    REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
    const auto tids = ElfBugThreadIds(s.dbg);
    REQUIRE(tids.size() == 5);
    for(uint32_t i = 0; i < 5; ++i)
        REQUIRE(tids[i] == all[i].tid);
    std::uint64_t workerCpuMs = 0;
    std::lock_guard lock(s.events.mutex);
    for(uint32_t i = 0; i < 5; ++i)
    {
        CAPTURE(i);
        REQUIRE(all[i].number == i);
        REQUIRE(all[i].rip != 0);
        REQUIRE(all[i].fs_base != 0);
        REQUIRE(std::string(all[i].name) == "threads_spin");
        REQUIRE(all[i].policy == sched_getscheduler(0));
        REQUIRE(all[i].start_time_ms >= all[0].start_time_ms);
        if(i == 0)
            REQUIRE(all[i].tid == s.events.pid);
        else
        {
            REQUIRE(all[i].tid == s.events.createdTids[i - 1]);
            workerCpuMs += all[i].user_time_ms + all[i].kernel_time_ms;
        }
    }
    REQUIRE(workerCpuMs > 0);
    REQUIRE(all[1].tid == niced);
    REQUIRE(all[1].nice == 5);
}

TEST_CASE("C API switches the current thread", "[api][thread]")
{
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.createdTids.size() == 4; }, std::chrono::seconds(10)));
    REQUIRE(s.Pause());

    ElfBugThreadInfo all[5] = {};
    REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
    const pid_t before = ElfBugGetCurrentTid(s.dbg);
    const ElfBugThreadInfo* other = nullptr;
    for(const auto & t : all)
    {
        if(t.tid != before)
        {
            other = &t;
            break;
        }
    }
    REQUIRE(other != nullptr);

    REQUIRE(ElfBugSwitchThread(s.dbg, other->tid));
    REQUIRE(ElfBugGetCurrentTid(s.dbg) == other->tid);
    ElfBugRegisters regs = {};
    REQUIRE(ElfBugGetRegisters(s.dbg, &regs));
    REQUIRE(regs.rip == other->rip);

    REQUIRE_FALSE(ElfBugSwitchThread(s.dbg, 1));

    ElfBugContinue(s.dbg);
    REQUIRE_FALSE(ElfBugSwitchThread(s.dbg, before));
}

TEST_CASE("C API suspends and resumes a thread", "[api][thread][suspend]")
{
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.createdTids.size() == 4; }, std::chrono::seconds(10)));
    REQUIRE(s.Pause());

    ElfBugThreadInfo all[5] = {};
    REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
    const pid_t worker = all[1].tid;

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, true));
    REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
    for(const auto & t : all)
        REQUIRE(t.suspend_count == (t.tid == worker ? 1u : 0u));

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, false));
    REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
    for(const auto & t : all)
        REQUIRE(t.suspend_count == 0);

    REQUIRE_FALSE(ElfBugSetThreadSuspended(s.dbg, 1, true));
    ElfBugContinue(s.dbg);
    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, true));
    REQUIRE_FALSE(ElfBugSetThreadSuspended(s.dbg, 1, true));
}

TEST_CASE("C API nests suspend counts", "[api][thread][suspend]")
{
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.createdTids.size() == 4; }, std::chrono::seconds(10)));
    REQUIRE(s.Pause());

    ElfBugThreadInfo all[5] = {};
    REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
    const pid_t worker = all[1].tid;

    const auto countOf = [&](const pid_t tid)
    {
        ElfBugThreadInfo list[5] = {};
        REQUIRE(ElfBugGetThreadList(s.dbg, list, 5) == 5);
        for(const auto & t : list)
        {
            if(t.tid == tid)
                return t.suspend_count;
        }
        FAIL("tid missing from the thread list");
        return 0u;
    };

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, true));
    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, true));
    REQUIRE(countOf(worker) == 2u);

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, false));
    REQUIRE(countOf(worker) == 1u);

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, false));
    REQUIRE(countOf(worker) == 0u);

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, false));
    REQUIRE(countOf(worker) == 0u);
}

TEST_CASE("C API reports the wait reason at a pause", "[api][thread][waitreason]")
{
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.createdTids.size() == 4; }, std::chrono::seconds(10)));

    std::vector<pid_t> workers;
    pid_t mainTid = 0;
    {
        std::lock_guard lock(s.events.mutex);
        workers = s.events.createdTids;
        mainTid = s.events.pid;
    }
    for(const pid_t tid : workers)
        REQUIRE(ElfBugSetThreadSuspended(s.dbg, tid, true));

    std::string mainReason;
    ElfBugThreadInfo all[5] = {};
    for(int attempt = 0; attempt < 10 && mainReason.find("nanosleep") == std::string::npos; ++attempt)
    {
        if(attempt > 0)
        {
            ElfBugContinue(s.dbg);
            REQUIRE(WaitForTaskRunning(mainTid, mainTid));
        }
        REQUIRE(s.Pause());
        REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
        mainReason = all[0].wait_reason;
    }
    CAPTURE(mainReason);
    REQUIRE(mainReason.find("nanosleep") != std::string::npos);
}

TEST_CASE("C API shows Suspended as the wait reason", "[api][thread][suspend][waitreason]")
{
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.createdTids.size() == 4; }, std::chrono::seconds(10)));
    REQUIRE(s.Pause());

    ElfBugThreadInfo all[5] = {};
    REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
    const pid_t worker = all[1].tid;

    const auto reasonFor = [&](const pid_t tid)
    {
        ElfBugThreadInfo list[5] = {};
        REQUIRE(ElfBugGetThreadList(s.dbg, list, 5) == 5);
        for(const auto & t : list)
        {
            if(t.tid == tid)
                return std::string(t.wait_reason);
        }
        FAIL("tid missing from the thread list");
        return std::string();
    };

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, true));
    REQUIRE(reasonFor(worker) == "Suspended");

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, false));
    REQUIRE(reasonFor(worker) != "Suspended");
}

TEST_CASE("C API shows Suspended as the wait reason for a thread suspended while running", "[api][thread][suspend][waitreason]")
{
    ApiSession s(FIXTURE("threads_spin"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.createdTids.size() == 4; }, std::chrono::seconds(10)));

    ElfBugThreadInfo all[5] = {};
    REQUIRE(ElfBugGetThreadList(s.dbg, all, 5) == 5);
    const pid_t worker = all[1].tid;

    const auto reasonFor = [&](const pid_t tid) -> std::string
    {
        ElfBugThreadInfo list[5] = {};
        REQUIRE(ElfBugGetThreadList(s.dbg, list, 5) == 5);
        for(const auto & t : list)
        {
            if(t.tid == tid)
                return t.wait_reason;
        }
        FAIL("tid missing from the thread list");
        return {};
    };

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, true));
    REQUIRE(WaitUntil([&] { return reasonFor(worker) == "Suspended"; }));

    REQUIRE(ElfBugSetThreadSuspended(s.dbg, worker, false));
    REQUIRE(WaitUntil([&] { return reasonFor(worker).empty(); }));
}

TEST_CASE("EnumProcesses reports a spawned process with its name, path and arch", "[api][attach]")
{
    UntracedProcess target(FIXTURE("run_endlessly"));
    REQUIRE(target.pid > 0);
    REQUIRE(WaitForExeced(target.pid, FIXTURE("run_endlessly")));

    const auto list = ElfBugProcessList();
    REQUIRE(!list.empty());

    const auto it = std::find_if(list.begin(), list.end(),
    [&](const ElfBugProcessInfo & p) { return p.pid == target.pid; });
    REQUIRE(it != list.end());
    REQUIRE(std::string(it->name) == "run_endlessly");
    REQUIRE(std::filesystem::canonical(it->path) == std::filesystem::canonical(FIXTURE("run_endlessly")));
    REQUIRE(it->arch == ElfBugArch_X86_64);
    REQUIRE(it->traced == false);
}

TEST_CASE("EnumProcesses truncates at capacity and still reports the total", "[api][attach]")
{
    std::vector<ElfBugProcessInfo> list(2);
    list[1].pid = -1234;

    const uint32_t total = ElfBugEnumProcesses(list.data(), 1);
    REQUIRE(total > 1);
    REQUIRE(list[1].pid == -1234);
}

TEST_CASE("ElfBugSetRegister reaches the tracee", "[api][registers]")
{
    ApiSession s(FIXTURE("run_endlessly"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    ElfBugRegisters before{};
    REQUIRE(ElfBugGetRegisters(s.dbg, &before));

    constexpr uint64_t kValue = 0x1234567890abcdefULL;
    REQUIRE(kValue != before.r15);
    REQUIRE(ElfBugSetRegister(s.dbg, "r15", kValue));

    ElfBugRegisters after{};
    REQUIRE(ElfBugGetRegisters(s.dbg, &after));
    CHECK(after.r15 == kValue);

    CHECK_FALSE(ElfBugSetRegister(s.dbg, "nonesuch", 1));

    // Sequential writes should wake the tracer immediately instead of waiting on a pause tick.
    const auto start = std::chrono::steady_clock::now();
    for(uint64_t i = 0; i < 20; ++i)
        REQUIRE(ElfBugSetRegister(s.dbg, "r15", kValue + i));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < std::chrono::milliseconds(100));

    REQUIRE(ElfBugGetRegisters(s.dbg, &after));
    CHECK(after.r15 == kValue + 19);
}

TEST_CASE("ElfBugSetRegister works from inside a stop callback", "[api][registers]")
{
    constexpr uint64_t kValue = 0x1234567890abcdefULL;
    bool ok = false;
    std::chrono::steady_clock::duration took{};

    ApiSession s(FIXTURE("run_endlessly"), [&](ElfBugDebugger* dbg)
    {
        const auto start = std::chrono::steady_clock::now();
        ok = ElfBugSetRegister(dbg, "r15", kValue);
        took = std::chrono::steady_clock::now() - start;
    });
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    CHECK(ok);
    CHECK(took < std::chrono::milliseconds(500));
    ElfBugRegisters regs{};
    REQUIRE(ElfBugGetRegisters(s.dbg, &regs));
    CHECK(regs.r15 == kValue);
}

TEST_CASE("Redirecting RIP from one breakpoint onto another still hits the second breakpoint", "[api][registers][breakpoint]")
{
    ApiSession s(FIXTURE("step_over_targets"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    const auto first = s.Symbol("so_call_site");
    const auto second = s.Symbol("so_plain_site");
    const auto recurseDepth = s.Symbol("so_recurse_depth");

    REQUIRE(ElfBugSetBreakpoint(s.dbg, first));
    REQUIRE(ElfBugSetBreakpoint(s.dbg, second));
    ElfBugContinue(s.dbg);

    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress == first; }));
    {
        std::lock_guard lock(s.events.mutex);
        s.events.breakpointAddress.reset();
    }

    REQUIRE(ElfBugSetRegister(s.dbg, "rip", second));
    const auto threads = ElfBugThreadList(s.dbg);
    REQUIRE(threads.size() == 1);
    REQUIRE(threads[0].rip == second);
    ElfBugContinue(s.dbg);

    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress.has_value(); }));
    {
        std::lock_guard lock(s.events.mutex);
        REQUIRE(s.events.breakpointAddress == second);
    }

    // Hitting second immediately means so_recurse (which runs between them in so_run_all) did not run yet.
    int depth = -1;
    REQUIRE(ElfBugMemRead(s.dbg, recurseDepth, &depth, sizeof(depth)));
    REQUIRE(depth == 0);
}

TEST_CASE("ElfBugGetRegisters is safe to poll concurrently while stepping", "[api][registers]")
{
    ApiSession s(FIXTURE("step_over_targets"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    const auto site = s.Symbol("so_plain_site");
    REQUIRE(ElfBugSetBreakpoint(s.dbg, site));

    std::atomic<int> reads{0};
    std::atomic<int> badReads{0};
    std::jthread reader([&](std::stop_token stop)
    {
        while(!stop.stop_requested())
        {
            ElfBugRegisters regs{};
            if(ElfBugGetRegisters(s.dbg, &regs))
            {
                if(regs.rip == 0)
                    badReads.fetch_add(1, std::memory_order_relaxed);
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    REQUIRE(WaitUntil([&] { return reads.load(std::memory_order_relaxed) > 0; }));

    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress == site; }));

    ElfBugRegisters before{};
    REQUIRE(ElfBugGetRegisters(s.dbg, &before));
    uint64_t previousRip = before.rip;
    for(int i = 0; i < 8; ++i)
    {
        std::size_t beforeSteps = 0;
        {
            std::lock_guard lock(s.events.mutex);
            beforeSteps = s.events.stepCount;
        }
        ElfBugStepInto(s.dbg);
        REQUIRE(s.WaitForStep(beforeSteps));
        REQUIRE(ElfBugIsPaused(s.dbg));

        ElfBugRegisters after{};
        REQUIRE(ElfBugGetRegisters(s.dbg, &after));
        REQUIRE(after.rip != previousRip);
        previousRip = after.rip;
    }

    reader.request_stop();
    reader.join();
    REQUIRE(reads.load(std::memory_order_relaxed) > 0);
    REQUIRE(badReads.load(std::memory_order_relaxed) == 0);

    ElfBugContinue(s.dbg);
    REQUIRE(s.WaitForExit());
}

TEST_CASE("C API attach hands the session over with threads and registers", "[api][attach]")
{
    UntracedProcess target(FIXTURE("threads_spin"));
    REQUIRE(target.pid > 0);
    REQUIRE(WaitForExeced(target.pid, FIXTURE("threads_spin")));
    REQUIRE(target.WaitForThreads(5));

    ApiSession s(FIXTURE("threads_spin"), target.pid);
    REQUIRE(s.Started());
    REQUIRE(s.WaitForAttachBreakpoint());

    REQUIRE(ElfBugIsPaused(s.dbg));
    REQUIRE(ElfBugGetPid(s.dbg) == target.pid);
    REQUIRE(ElfBugGetCurrentTid(s.dbg) != 0);

    const auto count = ElfBugGetThreadList(s.dbg, nullptr, 0);
    REQUIRE(count >= 5);
    std::vector<ElfBugThreadInfo> threads(count);
    REQUIRE(ElfBugGetThreadList(s.dbg, threads.data(), count) == count);
    for(const auto & thread : threads)
    {
        REQUIRE(thread.tid > 0);
        REQUIRE(ElfBugMemIsCodePtr(s.dbg, thread.rip));
    }

    ElfBugRegisters regs = {};
    REQUIRE(ElfBugGetRegisters(s.dbg, &regs));
    REQUIRE(ElfBugMemIsCodePtr(s.dbg, regs.rip));
}

TEST_CASE("C API detach clears the session and leaves the process running", "[api][detach]")
{
    ApiSession s(FIXTURE("run_endlessly"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());
    REQUIRE(ElfBugIsPaused(s.dbg));

    const pid_t pid = ElfBugGetPid(s.dbg);
    REQUIRE(pid > 0);
    REQUIRE(ElfBugGetThreadList(s.dbg, nullptr, 0) > 0);

    ElfBugDetach(s.dbg);
    REQUIRE(s.WaitForDetach());
    const ProcessReaper reaper(pid);

    REQUIRE_FALSE(ElfBugIsPaused(s.dbg));
    REQUIRE(ElfBugGetPid(s.dbg) == 0);
    REQUIRE(ElfBugGetThreadList(s.dbg, nullptr, 0) == 0);

    REQUIRE(StaysRunning(pid));
}

TEST_CASE("C API sets and reads signal filters before a session starts", "[api][signalfilter]")
{
    const std::unique_ptr<ElfBugDebugger, decltype(&ElfBugDestroy)> dbg(ElfBugCreate(nullptr), &ElfBugDestroy);
    REQUIRE(dbg);

    const ElfBugDebugger* readOnly = dbg.get();
    ElfBugSignalFilter filter = {};
    REQUIRE(ElfBugGetSignalFilter(readOnly, SIGCHLD, &filter));
    REQUIRE((!filter.stop && !filter.log && filter.pass));

    const ElfBugSignalFilter logged{false, true, true};
    REQUIRE(ElfBugSetSignalFilter(dbg.get(), SIGUSR1, &logged));
    REQUIRE(ElfBugGetSignalFilter(dbg.get(), SIGUSR1, &filter));
    REQUIRE((!filter.stop && filter.log && filter.pass));

    REQUIRE_FALSE(ElfBugSetSignalFilter(dbg.get(), SIGKILL, &logged));
    REQUIRE_FALSE(ElfBugSetSignalFilter(dbg.get(), SIGSTOP, &logged));
    REQUIRE_FALSE(ElfBugSetSignalFilter(dbg.get(), 0, &logged));
    REQUIRE_FALSE(ElfBugSetSignalFilter(dbg.get(), 65, &logged));
    REQUIRE_FALSE(ElfBugSetSignalFilter(dbg.get(), SIGUSR1, nullptr));
    REQUIRE_FALSE(ElfBugSetSignalFilter(nullptr, SIGUSR1, &logged));

    filter = {};
    REQUIRE(ElfBugGetSignalFilter(dbg.get(), SIGKILL, &filter));
    REQUIRE((filter.stop && filter.log && filter.pass));

    filter = {true, false, true};
    REQUIRE_FALSE(ElfBugGetSignalFilter(dbg.get(), 0, &filter));
    REQUIRE_FALSE(ElfBugGetSignalFilter(dbg.get(), 65, &filter));
    REQUIRE((filter.stop && !filter.log && filter.pass));
    REQUIRE_FALSE(ElfBugGetSignalFilter(dbg.get(), SIGUSR1, nullptr));
    REQUIRE_FALSE(ElfBugGetSignalFilter(nullptr, SIGUSR1, &filter));

    ElfBugResetSignalFilters(dbg.get());
    REQUIRE(ElfBugGetSignalFilter(dbg.get(), SIGUSR1, &filter));
    REQUIRE((filter.stop && filter.log && filter.pass));

    REQUIRE(ElfBugIsSignalFilterable(SIGUSR1));
    REQUIRE_FALSE(ElfBugIsSignalFilterable(SIGKILL));
    REQUIRE_FALSE(ElfBugIsSignalFilterable(SIGSTOP));
    REQUIRE_FALSE(ElfBugIsSignalFilterable(0));
    REQUIRE_FALSE(ElfBugIsSignalFilterable(65));

    REQUIRE(ElfBugGetDefaultSignalFilter(SIGCHLD, &filter));
    REQUIRE((!filter.stop && !filter.log && filter.pass));
    REQUIRE(ElfBugGetDefaultSignalFilter(SIGSEGV, &filter));
    REQUIRE((filter.stop && filter.log && filter.pass));
    REQUIRE_FALSE(ElfBugGetDefaultSignalFilter(0, &filter));
    REQUIRE_FALSE(ElfBugGetDefaultSignalFilter(65, &filter));
    REQUIRE_FALSE(ElfBugGetDefaultSignalFilter(SIGUSR1, nullptr));
}

TEST_CASE("C API reports a filtered signal that is logged", "[api][signalfilter]")
{
    ApiSession s(FIXTURE("signal_filter"));
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    const ElfBugSignalFilter logged{false, true, true};
    REQUIRE(ElfBugSetSignalFilter(s.dbg, SIGUSR1, &logged));
    ElfBugContinue(s.dbg);
    REQUIRE(s.WaitForExit());

    std::lock_guard lock(s.events.mutex);
    REQUIRE(*s.events.exitCode == 0);
    REQUIRE_FALSE(s.events.exceptionSignal.has_value());
    REQUIRE(s.events.filteredSignals.size() == 1);
    REQUIRE(s.events.filteredSignals[0].signal == SIGUSR1);
    REQUIRE(s.events.filteredSignals[0].passed);
    REQUIRE(s.events.filteredSignals[0].tid == s.events.pid);
}

TEST_CASE("C API lists, toggles, and resets hit counts for breakpoints", "[api][breakpoint]")
{
    REQUIRE(ElfBugGetBreakpoints(nullptr, nullptr, 0) == 0);
    REQUIRE(ElfBugBreakpointList(nullptr).empty());
    REQUIRE_FALSE(ElfBugHasBreakpoint(nullptr, 0x1000));
    REQUIRE_FALSE(ElfBugIsBreakpointEffective(nullptr, 0x1000));
    REQUIRE_FALSE(ElfBugSetBreakpointEnabled(nullptr, 0x1000, false));
    REQUIRE_FALSE(ElfBugResetBreakpointHitCount(nullptr, 0x1000));

    const std::string path = FIXTURE("hello_elfbug");
    ApiSession s(path);
    REQUIRE(s.Started());
    REQUIRE(s.WaitForSystemBreakpoint());

    const uint64_t hitMe = s.Symbol("hit_me");
    const uint64_t secondAddr = hitMe + 1;

    REQUIRE(ElfBugBreakpointList(s.dbg).empty());
    REQUIRE(ElfBugSetBreakpoint(s.dbg, hitMe));
    REQUIRE(ElfBugSetBreakpoint(s.dbg, secondAddr));
    REQUIRE(ElfBugHasBreakpoint(s.dbg, hitMe));
    REQUIRE(ElfBugIsBreakpointEffective(s.dbg, hitMe));

    // Count-only queries (null buffer or zero capacity) return total without writing.
    REQUIRE(ElfBugGetBreakpoints(s.dbg, nullptr, 10) == 2);
    ElfBugBreakpointInfo buf[2] = {};
    buf[0].address = 0xDEADBEEFULL;
    buf[1].address = 0xCAFEBABEULL;
    REQUIRE(ElfBugGetBreakpoints(s.dbg, buf, 0) == 2);
    REQUIRE(buf[0].address == 0xDEADBEEFULL);
    REQUIRE(buf[1].address == 0xCAFEBABEULL);

    // Short-buffer query returns total count while leaving sentinel slot untouched.
    REQUIRE(ElfBugGetBreakpoints(s.dbg, buf, 1) == 2);
    REQUIRE(buf[0].address == hitMe);
    REQUIRE(buf[0].type == ElfBugBreakpoint_Software);
    REQUIRE(buf[0].enabled);
    REQUIRE_FALSE(buf[0].singleshot);
    REQUIRE(buf[0].hit_count == 0);
    REQUIRE(buf[1].address == 0xCAFEBABEULL);

    // Disable secondAddr before continuing; setting on an existing disabled BP fails.
    REQUIRE(ElfBugSetBreakpointEnabled(s.dbg, secondAddr, false));
    REQUIRE(ElfBugSetBreakpointEnabled(s.dbg, secondAddr, false));
    REQUIRE_FALSE(ElfBugSetBreakpointEnabled(s.dbg, hitMe + 0x100, false));
    REQUIRE_FALSE(ElfBugSetBreakpoint(s.dbg, secondAddr));
    REQUIRE(ElfBugHasBreakpoint(s.dbg, secondAddr));
    REQUIRE_FALSE(ElfBugIsBreakpointEffective(s.dbg, secondAddr));

    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress == hitMe; }));

    auto list = ElfBugBreakpointList(s.dbg);
    REQUIRE(list.size() == 2);
    REQUIRE(list[0].address == hitMe);
    REQUIRE(list[0].enabled);
    REQUIRE(list[0].hit_count == 1);
    REQUIRE(list[1].address == secondAddr);
    REQUIRE_FALSE(list[1].enabled);
    REQUIRE(list[1].hit_count == 0);

    // Delete a disabled breakpoint and re-enable hitMe after disabling it.
    REQUIRE(ElfBugDeleteBreakpoint(s.dbg, secondAddr));
    REQUIRE_FALSE(ElfBugHasBreakpoint(s.dbg, secondAddr));
    REQUIRE(ElfBugBreakpointList(s.dbg).size() == 1);

    REQUIRE(ElfBugSetBreakpointEnabled(s.dbg, hitMe, false));
    REQUIRE(ElfBugHasBreakpoint(s.dbg, hitMe));
    REQUIRE_FALSE(ElfBugIsBreakpointEffective(s.dbg, hitMe));
    REQUIRE(ElfBugResetBreakpointHitCount(s.dbg, hitMe));
    REQUIRE_FALSE(ElfBugResetBreakpointHitCount(s.dbg, hitMe + 0x100));
    list = ElfBugBreakpointList(s.dbg);
    REQUIRE(list[0].hit_count == 0);

    // Re-enabling via C API makes the second call to hit_me trap again.
    REQUIRE(ElfBugSetBreakpointEnabled(s.dbg, hitMe, true));
    REQUIRE(ElfBugSetBreakpointEnabled(s.dbg, hitMe, true));
    REQUIRE(ElfBugIsBreakpointEffective(s.dbg, hitMe));

    s.events.breakpointAddress = 0;
    ElfBugContinue(s.dbg);
    REQUIRE(s.events.WaitFor([&] { return s.events.breakpointAddress == hitMe; }));
    list = ElfBugBreakpointList(s.dbg);
    REQUIRE(list.size() == 1);
    REQUIRE(list[0].hit_count == 1);

    REQUIRE(ElfBugSetBreakpointEnabled(s.dbg, hitMe, false));
    ElfBugContinue(s.dbg);
    REQUIRE(s.WaitForExit());
    REQUIRE(s.events.exitCode == 0);

    // After session exit, no breakpoints are reported.
    REQUIRE(ElfBugBreakpointList(s.dbg).empty());
    REQUIRE_FALSE(ElfBugHasBreakpoint(s.dbg, hitMe));
    REQUIRE_FALSE(ElfBugIsBreakpointEffective(s.dbg, hitMe));
}
