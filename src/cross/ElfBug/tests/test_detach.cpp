#include "TestSupport.h"

TEST_CASE("Detach leaves an attached process running", "[detach]")
{
    ElfBug::test::UntracedProcess target(FIXTURE("threads_spin"));
    REQUIRE(target.pid > 0);
    REQUIRE(ElfBug::test::WaitForExeced(target.pid, FIXTURE("threads_spin")));
    REQUIRE(target.WaitForThreads(5));

    ElfBug::test::RecordingDebugger dbg;
    std::optional<std::vector<pid_t>> stillTraced;
    dbg.OnDetach([&] { stillTraced = ElfBug::test::TracedTasks(target.pid); });
    REQUIRE(dbg.Attach(target.pid));
    dbg.StartOnThread();
    dbg.WaitForAttachBreakpoint();

    dbg.Detach();
    dbg.WaitForDetach();
    dbg.JoinThread();

    REQUIRE(stillTraced.has_value());
    REQUIRE(stillTraced->empty());
    REQUIRE(ElfBug::test::StaysRunning(target.pid));
}

TEST_CASE("Detach restores every patched breakpoint byte", "[detach]")
{
    ElfBug::test::UntracedProcess target(FIXTURE("threads_spin"));
    REQUIRE(target.pid > 0);
    REQUIRE(ElfBug::test::WaitForExeced(target.pid, FIXTURE("threads_spin")));
    REQUIRE(target.WaitForThreads(5));

    ElfBug::test::RecordingDebugger dbg;
    REQUIRE(dbg.Attach(target.pid));
    dbg.StartOnThread();
    dbg.WaitForAttachBreakpoint();

    const auto site = ElfBug::test::ResolveRuntimeAddress(FIXTURE("threads_spin"),
                      dbg.process()->pid, "ts_tick");
    REQUIRE(site.has_value());

    std::uint8_t original = 0;
    REQUIRE(dbg.process()->MemReadRaw(*site, &original, 1));
    REQUIRE(original != 0xCC);
    REQUIRE(dbg.process()->SetBreakpoint(*site));

    std::uint8_t patched = 0;
    REQUIRE(dbg.process()->MemReadRaw(*site, &patched, 1));
    REQUIRE(patched == 0xCC);

    dbg.Detach();
    dbg.WaitForDetach();
    dbg.JoinThread();

    const auto restored = ElfBug::test::ReadTraceeValue<std::uint8_t>(target.pid, *site);
    REQUIRE(restored.has_value());
    REQUIRE(*restored == original);
}

TEST_CASE("A signal parked at detach is delivered to the process", "[detach]")
{
    ElfBug::test::UntracedProcess target(FIXTURE("signal_pending"));
    REQUIRE(target.pid > 0);
    REQUIRE(ElfBug::test::WaitForExeced(target.pid, FIXTURE("signal_pending")));
    const auto ready = ElfBug::test::ResolveRuntimeAddress(FIXTURE("signal_pending"), target.pid, "sp_ready");
    REQUIRE(ready.has_value());
    REQUIRE(ElfBug::test::WaitForTraceeValue(target.pid, *ready, 1));

    ElfBug::test::RecordingDebugger dbg;
    REQUIRE(dbg.Attach(target.pid));
    dbg.StartOnThread();
    dbg.WaitForAttachBreakpoint();

    const auto handled = ElfBug::test::ResolveRuntimeAddress(FIXTURE("signal_pending"),
                         dbg.process()->pid, "sp_handled");
    REQUIRE(handled.has_value());

    dbg.Continue();

    kill(target.pid, SIGUSR1);
    dbg.WaitForException(SIGUSR1);

    int atException = 0;
    REQUIRE(dbg.process()->MemReadRaw(*handled, &atException, sizeof(atException)));
    REQUIRE(atException == 0);

    dbg.Detach();
    dbg.WaitForDetach();
    dbg.JoinThread();

    REQUIRE(ElfBug::test::WaitForTraceeValue(target.pid, *handled, 1));
}

TEST_CASE("Detach requested while running arrives as a pause and then detaches", "[detach]")
{
    ElfBug::test::UntracedProcess target(FIXTURE("threads_spin"));
    REQUIRE(target.pid > 0);
    REQUIRE(ElfBug::test::WaitForExeced(target.pid, FIXTURE("threads_spin")));
    REQUIRE(target.WaitForThreads(5));

    ElfBug::test::RecordingDebugger dbg;
    std::optional<std::vector<pid_t>> stillTraced;
    dbg.OnDetach([&] { stillTraced = ElfBug::test::TracedTasks(target.pid); });
    REQUIRE(dbg.Attach(target.pid));
    dbg.StartOnThread();
    dbg.WaitForAttachBreakpoint();

    dbg.Continue();
    REQUIRE(dbg.WaitForRunning());

    dbg.Detach();
    dbg.WaitForDetach();
    dbg.JoinThread();

    const auto log = dbg.events();
    const auto paused = std::find_if(log.begin(), log.end(),
    [](const ElfBug::test::Event & e) { return e.type == ElfBug::test::EventType::Paused; });
    const auto detached = std::find_if(log.begin(), log.end(),
    [](const ElfBug::test::Event & e) { return e.type == ElfBug::test::EventType::Detach; });
    REQUIRE(paused != log.end());
    REQUIRE(detached != log.end());
    REQUIRE(paused < detached);

    REQUIRE(stillTraced.has_value());
    REQUIRE(stillTraced->empty());
    REQUIRE(ElfBug::test::StaysRunning(target.pid));
}

TEST_CASE("Detach during a signal storm leaves the target running and untraced", "[detach]")
{
    ElfBug::test::UntracedProcess target(FIXTURE("signal_storm"));
    REQUIRE(target.pid > 0);
    REQUIRE(ElfBug::test::WaitForExeced(target.pid, FIXTURE("signal_storm")));
    REQUIRE(target.WaitForThreads(9));
    const auto handled = ElfBug::test::ResolveRuntimeAddress(FIXTURE("signal_storm"), target.pid, "ss_handled");
    REQUIRE(handled.has_value());

    for(int attempt = 0; attempt < 20; ++attempt)
    {
        ElfBug::test::RecordingDebugger dbg;
        std::optional<std::vector<pid_t>> stillTraced;
        dbg.OnDetach([&] { stillTraced = ElfBug::test::TracedTasks(target.pid); });

        REQUIRE(dbg.Attach(target.pid));
        dbg.StartOnThread();
        dbg.WaitForAttachBreakpoint();

        if(attempt % 2 == 1)
        {
            dbg.Signals().Set(SIGUSR1, {false, false, true});
            const int beforeRun = ElfBug::test::ReadTraceeValue<int>(target.pid, *handled).value_or(-1);
            REQUIRE(beforeRun >= 0);
            dbg.Continue();
            REQUIRE(ElfBug::test::WaitUntil([&]
            {
                const auto now = ElfBug::test::ReadTraceeValue<int>(target.pid, *handled);
                return now.has_value() && *now > beforeRun;
            }));
        }

        const int beforeDetach = ElfBug::test::ReadTraceeValue<int>(target.pid, *handled).value_or(-1);
        REQUIRE(beforeDetach >= 0);

        dbg.Detach();
        dbg.WaitForDetach();
        dbg.JoinThread();

        REQUIRE(stillTraced.has_value());
        REQUIRE(stillTraced->empty());
        REQUIRE(ElfBug::test::StaysRunning(target.pid));
        REQUIRE(ElfBug::test::WaitUntil([&]
        {
            const auto now = ElfBug::test::ReadTraceeValue<int>(target.pid, *handled);
            return now.has_value() && *now > beforeDetach;
        }));
    }
}

TEST_CASE("Detach releases a thread the user suspended", "[detach]")
{
    ElfBug::test::UntracedProcess target(FIXTURE("threads_spin"));
    REQUIRE(target.pid > 0);
    REQUIRE(ElfBug::test::WaitForExeced(target.pid, FIXTURE("threads_spin")));
    REQUIRE(target.WaitForThreads(5));

    ElfBug::test::RecordingDebugger dbg;

    pid_t worker = 0;
    dbg.OnAttachBreakpoint([&]
    {
        for(const auto & [tid, thread] : dbg.process()->threads)
        {
            if(tid != dbg.process()->pid)
                worker = tid;
        }
    });
    std::optional<std::vector<pid_t>> stillTraced;
    dbg.OnDetach([&] { stillTraced = ElfBug::test::TracedTasks(target.pid); });

    REQUIRE(dbg.Attach(target.pid));
    dbg.StartOnThread();
    dbg.WaitForAttachBreakpoint();

    REQUIRE(worker != 0);
    REQUIRE(dbg.SetThreadSuspended(worker, true));

    dbg.Detach();
    dbg.WaitForDetach();
    dbg.JoinThread();

    REQUIRE(stillTraced.has_value());
    REQUIRE(stillTraced->empty());
    REQUIRE(ElfBug::test::StaysRunning(target.pid));
    REQUIRE(ElfBug::test::WaitForTaskRunning(target.pid, worker));
}

TEST_CASE("Detach releases a thread suspended while the process runs", "[detach]")
{
    ElfBug::test::UntracedProcess target(FIXTURE("threads_spin"));
    REQUIRE(target.pid > 0);
    REQUIRE(ElfBug::test::WaitForExeced(target.pid, FIXTURE("threads_spin")));
    REQUIRE(target.WaitForThreads(5));

    ElfBug::test::RecordingDebugger dbg;

    pid_t worker = 0;
    dbg.OnAttachBreakpoint([&]
    {
        for(const auto & [tid, thread] : dbg.process()->threads)
        {
            if(tid != dbg.process()->pid)
                worker = tid;
        }
    });
    std::optional<std::vector<pid_t>> stillTraced;
    dbg.OnDetach([&] { stillTraced = ElfBug::test::TracedTasks(target.pid); });

    REQUIRE(dbg.Attach(target.pid));
    dbg.StartOnThread();
    dbg.WaitForAttachBreakpoint();

    REQUIRE(worker != 0);

    dbg.Continue();
    REQUIRE(dbg.WaitForRunning());
    REQUIRE(dbg.SetThreadSuspended(worker, true));
    REQUIRE(ElfBug::test::WaitForTaskStopped(target.pid, worker));

    dbg.Detach();
    dbg.WaitForDetach();
    dbg.JoinThread();

    REQUIRE(stillTraced.has_value());
    REQUIRE(stillTraced->empty());
    REQUIRE(ElfBug::test::StaysRunning(target.pid));
    REQUIRE(ElfBug::test::WaitForTaskRunning(target.pid, worker));
}
