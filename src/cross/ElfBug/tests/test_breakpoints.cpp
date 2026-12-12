#include "TestSupport.h"
#include <tuple>

namespace
{
    struct ResolvedBreakpoint
    {
        std::optional<uint64_t> address;
        std::uint8_t originalByte = 0;
    };

    struct BreakpointPatchRoundTrip
    {
        std::optional<uint64_t> address;
        std::uint8_t originalByte = 0;
        std::optional<std::uint8_t> patchedByte;
        std::optional<std::uint8_t> restoredByte;
        bool setSucceeded = false;
        bool deleteSucceeded = false;
        bool listedBeforeSet = true;
        bool listedAfterSet = false;
        bool listedAfterDelete = true;
    };
}

TEST_CASE("Software breakpoint: persistent hits twice", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("hello_elfbug");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<ResolvedBreakpoint> bpPromise;
    auto bpFuture = bpPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        ResolvedBreakpoint bp;
        const auto resolved = ResolveRuntimeAddress(path, dbg.process()->pid, "hit_me");
        if(resolved)
        {
            bp.address = resolved;
            const auto originalByte = ReadProcessByte(dbg.process(), *resolved);
            if(originalByte)
                bp.originalByte = *originalByte;
            dbg.process()->SetBreakpoint(*resolved, /*singleshot=*/false);
        }
        bpPromise.set_value(bp);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto bp = bpFuture.get();
    REQUIRE(bp.address.has_value());
    REQUIRE(WaitForProcessByte(dbg.process(), *bp.address, 0xCC));

    dbg.Continue();
    const auto firstHit = dbg.WaitForBreakpointAt(*bp.address);
    REQUIRE(firstHit.pid != 0);
    REQUIRE(firstHit.instructionPointer == *bp.address);
    REQUIRE(WaitForProcessByte(dbg.process(), *bp.address, 0xCC));

    dbg.Continue();
    const auto secondHit = dbg.WaitForBreakpointAt(*bp.address, std::chrono::seconds(5));
    REQUIRE(secondHit.pid != 0);
    REQUIRE(secondHit.instructionPointer == *bp.address);
    REQUIRE(WaitForProcessByte(dbg.process(), *bp.address, 0xCC));

    dbg.Continue();
    const auto exit_ev = dbg.WaitForExit();
    dbg.JoinThread();

    REQUIRE(exit_ev.exitCode == 0);
    REQUIRE(dbg.count(EventType::Breakpoint) == 2);
}

TEST_CASE("Software breakpoint patches and restores instruction byte", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("hello_elfbug");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<BreakpointPatchRoundTrip> bpPromise;
    auto bpFuture = bpPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        BreakpointPatchRoundTrip bp;
        const auto resolved = ResolveRuntimeAddress(path, dbg.process()->pid, "hit_me");
        if(resolved)
        {
            bp.address = resolved;
            const auto originalByte = ReadProcessByte(dbg.process(), *resolved);
            if(originalByte)
                bp.originalByte = *originalByte;
            bp.listedBeforeSet = dbg.process()->HasBreakpoint(*resolved);
            bp.setSucceeded = dbg.process()->SetBreakpoint(*resolved, /*singleshot=*/false);
            bp.listedAfterSet = dbg.process()->HasBreakpoint(*resolved);
            bp.patchedByte = ReadProcessByte(dbg.process(), *resolved);
            bp.deleteSucceeded = dbg.process()->DeleteBreakpoint(*resolved);
            bp.listedAfterDelete = dbg.process()->HasBreakpoint(*resolved);
            bp.restoredByte = ReadProcessByte(dbg.process(), *resolved);
        }
        bpPromise.set_value(bp);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto bp = bpFuture.get();
    REQUIRE(bp.address.has_value());
    REQUIRE(bp.originalByte != 0xCC);
    REQUIRE(bp.setSucceeded);
    REQUIRE(bp.patchedByte.has_value());
    REQUIRE(*bp.patchedByte == 0xCC);
    REQUIRE(bp.deleteSucceeded);
    REQUIRE(bp.restoredByte.has_value());
    REQUIRE(*bp.restoredByte == bp.originalByte);
    REQUIRE_FALSE(bp.listedBeforeSet);
    REQUIRE(bp.listedAfterSet);
    REQUIRE_FALSE(bp.listedAfterDelete);

    dbg.Continue();
    const auto exit_ev = dbg.WaitForExit();
    dbg.JoinThread();

    REQUIRE(exit_ev.exitCode == 0);
}

TEST_CASE("Software breakpoint: singleshot hits once", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("hello_elfbug");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<ResolvedBreakpoint> bpPromise;
    auto bpFuture = bpPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        ResolvedBreakpoint bp;
        const auto resolved = ResolveRuntimeAddress(path, dbg.process()->pid, "hit_me");
        if(resolved)
        {
            bp.address = resolved;
            const auto originalByte = ReadProcessByte(dbg.process(), *resolved);
            if(originalByte)
                bp.originalByte = *originalByte;
            dbg.process()->SetBreakpoint(*resolved, /*singleshot=*/true);
        }
        bpPromise.set_value(bp);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto bp = bpFuture.get();
    REQUIRE(bp.address.has_value());
    REQUIRE(WaitForProcessByte(dbg.process(), *bp.address, 0xCC));

    dbg.Continue();
    const auto hit = dbg.WaitForBreakpointAt(*bp.address);
    REQUIRE(hit.pid != 0);
    REQUIRE(hit.instructionPointer == *bp.address);
    REQUIRE(WaitForProcessByte(dbg.process(), *bp.address, bp.originalByte));

    dbg.Continue();
    const auto exit_ev = dbg.WaitForExit();
    dbg.JoinThread();

    REQUIRE(exit_ev.exitCode == 0);
    REQUIRE(dbg.count(EventType::Breakpoint) == 1);
}

TEST_CASE("Continuing past a breakpoint preserves its callback", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    REQUIRE(dbg.Init(path.c_str()));

    std::atomic<int> callbackHits{0};
    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const auto site = ResolveRuntimeAddress(path, dbg.process()->pid, "so_recurse");
        if(site)
        {
            const ElfBug::BreakpointCallback onHit = [&](const ElfBug::BreakpointInfo &) { ++callbackHits; };
            dbg.process()->SetBreakpoint(*site, onHit, false);
        }
        sitePromise.set_value(site);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    for(int expected = 1; expected <= 3; ++expected)
    {
        dbg.Continue();
        dbg.WaitForBreakpointAt(*site);
        REQUIRE(callbackHits.load() == expected);
        REQUIRE(WaitForProcessByte(dbg.process(), *site, 0xCC));
    }

    dbg.Continue();
    dbg.WaitForExit();
    dbg.JoinThread();
    REQUIRE(callbackHits.load() == 3);
}

TEST_CASE("MemRead and MemWrite touch only the breakpoints inside their range", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    REQUIRE(dbg.Init(path.c_str()));

    struct Bytes
    {
        std::optional<uint64_t> site;
        std::uint8_t original[6] = {};
        std::uint8_t guarded[8] = {};
        std::uint8_t raw[6] = {};
        std::uint8_t written[6] = {};
        std::uint8_t shownAfterWrite[4] = {};
        std::uint8_t after[6] = {};
    };

    std::promise<Bytes> promise;
    auto future = promise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        Bytes b;
        b.site = ResolveRuntimeAddress(path, dbg.process()->pid, "so_call_site");
        if(b.site)
        {
            auto* process = dbg.process();
            const uint64_t first = *b.site - 1;
            (void)process->MemRead(first, b.original, sizeof(b.original));
            const uint64_t offsets[] = {0, 1, 4, 5};
            for(const uint64_t offset : offsets)
                process->SetBreakpoint(first + offset, false);

            std::memset(b.guarded, 0x5A, sizeof(b.guarded));
            (void)process->MemRead(first + 1, b.guarded + 2, 4);
            (void)process->MemReadRaw(first, b.raw, sizeof(b.raw));

            std::uint8_t replacement[4] = {0x90, 0x90, 0x90, 0x90};
            (void)process->MemWrite(first + 1, replacement, sizeof(replacement));
            (void)process->MemReadRaw(first, b.written, sizeof(b.written));
            (void)process->MemRead(first + 1, b.shownAfterWrite, sizeof(b.shownAfterWrite));
            for(const uint64_t offset : offsets)
                process->DeleteBreakpoint(first + offset);
            (void)process->MemReadRaw(first, b.after, sizeof(b.after));
            (void)process->MemWriteRaw(first, b.original, sizeof(b.original));
        }
        promise.set_value(b);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto b = future.get();
    REQUIRE(b.site.has_value());
    REQUIRE(b.original[1] == 0xe8);

    CHECK(b.guarded[0] == 0x5A);
    CHECK(b.guarded[1] == 0x5A);
    CHECK(std::equal(b.original + 1, b.original + 5, b.guarded + 2));
    CHECK(b.guarded[6] == 0x5A);
    CHECK(b.guarded[7] == 0x5A);

    CHECK(b.raw[0] == 0xCC);
    CHECK(b.raw[1] == 0xCC);
    CHECK(b.raw[4] == 0xCC);
    CHECK(b.raw[5] == 0xCC);
    CHECK(std::equal(b.original + 2, b.original + 4, b.raw + 2));

    CHECK(b.written[0] == 0xCC);
    CHECK(b.written[1] == 0xCC);
    CHECK(b.written[2] == 0x90);
    CHECK(b.written[3] == 0x90);
    CHECK(b.written[4] == 0xCC);
    CHECK(b.written[5] == 0xCC);
    CHECK(std::all_of(b.shownAfterWrite, b.shownAfterWrite + 4, [](const std::uint8_t byte) { return byte == 0x90; }));

    const std::uint8_t expected[6] = {b.original[0], 0x90, 0x90, 0x90, 0x90, b.original[5]};
    CHECK(std::equal(expected, expected + 6, b.after));

    dbg.Continue();
    dbg.WaitForExit();
    dbg.JoinThread();
}

TEST_CASE("An execve reseats breakpoint records onto the new image", "[stepover][exec]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("exec_target");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const auto site = ResolveRuntimeAddress(path, dbg.process()->pid, "eo_exec_site");
        if(site)
            dbg.process()->SetBreakpoint(*site, false);
        sitePromise.set_value(site);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);

    uint8_t originalByte = 0;
    REQUIRE(dbg.process()->MemRead(*site, &originalByte, 1));

    const auto scratchVar = ResolveRuntimeAddress(path, dbg.process()->pid, "eo_scratch");
    REQUIRE(scratchVar.has_value());
    uint64_t scratch = 0;
    REQUIRE(dbg.process()->MemRead(*scratchVar, &scratch, sizeof(scratch)));
    REQUIRE(scratch != 0);
    REQUIRE(dbg.process()->SetBreakpoint(scratch, false));

    std::promise<std::pair<bool, bool>> scratchPromise;
    auto scratchFuture = scratchPromise.get_future();
    dbg.OnExec([&]
    {
        const bool deleted = dbg.process()->DeleteBreakpoint(scratch);
        scratchPromise.set_value({deleted, dbg.process()->HasBreakpoint(scratch)});
    });

    dbg.StepOver();

    dbg.WaitForExec();

    const auto [scratchDeleted, scratchStillSet] = scratchFuture.get();
    CHECK(scratchDeleted);
    CHECK_FALSE(scratchStillSet);

    const auto second = dbg.WaitForBreakpointAt(*site, std::chrono::seconds(10));
    CAPTURE(second.address);

    uint8_t raw = 0;
    REQUIRE(dbg.process()->MemReadRaw(*site, &raw, 1));
    CHECK(raw == 0xCC);

    uint8_t shown = 0;
    REQUIRE(dbg.process()->MemRead(*site, &shown, 1));
    CHECK(shown == originalByte);

    dbg.Continue();
    const auto exit_ev = dbg.WaitFor(EventType::ExitProcess, std::chrono::seconds(10));
    dbg.JoinThread();

    REQUIRE(exit_ev.exitCode == 7);
    REQUIRE(dbg.count(EventType::InternalError) == 0);
    REQUIRE(dbg.count(EventType::Exec) == 1);
    REQUIRE(dbg.count(EventType::Breakpoint) == 2);
}

TEST_CASE("An execve into a different image does not carry breakpoints over", "[exec]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("exec_peer_a");
    const std::string peer = FIXTURE("exec_peer_b");
    const char* argv[] = {path.c_str(), peer.c_str(), nullptr};
    REQUIRE(dbg.Init(path.c_str(), argv, nullptr));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const auto site = ResolveRuntimeAddress(path, dbg.process()->pid, "ep_site");
        if(site)
            dbg.process()->SetBreakpoint(*site, false);
        sitePromise.set_value(site);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);

    std::promise<std::tuple<std::optional<uint64_t>, bool, uint8_t, bool>> afterPromise;
    auto afterFuture = afterPromise.get_future();
    dbg.OnExec([&]
    {
        const auto peerSite = ResolveRuntimeAddress(peer, dbg.process()->pid, "ep_site");
        uint8_t raw = 0;
        const bool read = dbg.process()->MemReadRaw(*site, &raw, 1);
        afterPromise.set_value({peerSite, read, raw, dbg.process()->HasBreakpoint(*site)});
    });

    dbg.Continue();
    dbg.WaitForExec();

    const auto [peerSite, rawRead, raw, stillListed] = afterFuture.get();

    REQUIRE(peerSite.has_value());
    REQUIRE(*peerSite == *site);
    REQUIRE(rawRead);

    CHECK(raw != 0xCC);

    CHECK_FALSE(stillListed);

    dbg.Continue();
    const auto exit_ev = dbg.WaitFor(EventType::ExitProcess, std::chrono::seconds(10));
    dbg.JoinThread();

    REQUIRE(exit_ev.exitCode == 9);
    REQUIRE(dbg.count(EventType::Breakpoint) == 1);
    REQUIRE(dbg.count(EventType::Exec) == 1);
    REQUIRE(dbg.count(EventType::InternalError) == 0);
}

TEST_CASE("Continue from a breakpoint on pushfq does not leak the trap flag", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const auto site = ResolveRuntimeAddress(path, dbg.process()->pid, "so_pushf_site");
        if(site)
        {
            // pushfq; popq %rax; ret
            dbg.process()->SetBreakpoint(*site, false);
            dbg.process()->SetBreakpoint(*site + 2, false);
        }
        sitePromise.set_value(site);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);

    dbg.Continue();
    dbg.WaitForBreakpointAt(*site + 2);
    REQUIRE((dbg.currentThread()->registers.Rax() & (1ull << 8)) == 0);

    dbg.Continue();
    dbg.WaitForExit();
    dbg.JoinThread();
}

TEST_CASE("Continue from a breakpoint on a rep instruction reports one hit", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const auto site = ResolveRuntimeAddress(path, dbg.process()->pid, "so_rep_insn");
        if(site)
            dbg.process()->SetBreakpoint(*site, false);
        sitePromise.set_value(site);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);
    REQUIRE(dbg.currentThread()->registers.Rcx() == 64);

    dbg.Continue();
    dbg.WaitForExit();
    dbg.JoinThread();
    REQUIRE(dbg.count(EventType::Breakpoint) == 1);
}

TEST_CASE("MemRead never returns a breakpoint byte while breakpoints change", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        sitePromise.set_value(ResolveRuntimeAddress(path, dbg.process()->pid, "so_call_site"));
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    auto* process = dbg.process();
    std::uint8_t original = 0;
    REQUIRE(process->MemRead(*site, &original, 1));
    REQUIRE(original != 0xCC);

    std::atomic<int> reads{0};
    std::atomic<int> wrong{0};

    std::jthread reader([&](std::stop_token stop)
    {
        while(!stop.stop_requested())
        {
            std::uint8_t byte = 0;
            if(!process->MemRead(*site, &byte, 1) || byte != original)
                wrong.fetch_add(1, std::memory_order_relaxed);
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });

    REQUIRE(WaitUntil([&] { return reads.load(std::memory_order_relaxed) > 0; }));

    for(int i = 0; i < 3000; ++i)
    {
        REQUIRE(process->SetBreakpoint(*site, false));
        REQUIRE(process->DeleteBreakpoint(*site));
    }

    reader.request_stop();
    reader.join();

    REQUIRE(reads.load(std::memory_order_relaxed) > 0);
    REQUIRE(wrong.load(std::memory_order_relaxed) == 0);

    dbg.Continue();
    dbg.WaitForExit();
    dbg.JoinThread();
}

TEST_CASE("Pause and breakpoint commands wake a step-off blocked in a syscall", "[breakpoint][pause]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    const char* argv[] = {path.c_str(), "block", nullptr};
    REQUIRE(dbg.Init(path.c_str(), argv));

    struct Sites
    {
        std::optional<uint64_t> block;
        std::optional<uint64_t> plain;
    };
    std::promise<Sites> sitesPromise;
    auto sitesFuture = sitesPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const pid_t pid = dbg.process()->pid;
        const auto block = ResolveRuntimeAddress(path, pid, "so_block_syscall");
        const auto plain = ResolveRuntimeAddress(path, pid, "so_plain_site");
        if(block)
            dbg.process()->SetBreakpoint(*block, false);
        sitesPromise.set_value({block, plain});
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto sites = sitesFuture.get();
    REQUIRE(sites.block.has_value());
    REQUIRE(sites.plain.has_value());

    dbg.Continue();
    dbg.WaitForBreakpointAt(*sites.block);
    const pid_t pid = dbg.process()->pid;

    // Continuing steps off the breakpoint right into read() on an empty pipe.
    dbg.Continue();
    REQUIRE(WaitUntil([&] { return TaskState(pid, pid) == 'S'; }));

    // Synchronous tracer commands must still execute instead of deadlocking while the step-off blocks.
    REQUIRE(dbg.SetBreakpoint(*sites.plain));
    REQUIRE(dbg.HasBreakpoint(*sites.plain));
    REQUIRE(dbg.DeleteBreakpoint(*sites.plain));
    REQUIRE_FALSE(dbg.HasBreakpoint(*sites.plain));

    // Pause must interrupt the blocking step-off and re-arm the breakpoint byte.
    dbg.Pause();
    dbg.WaitForPaused();
    REQUIRE(dbg.IsPaused());
    REQUIRE(ReadProcessByte(dbg.process(), *sites.block) == 0xCC);

    REQUIRE(dbg.Stop());
    dbg.WaitForExit();
    dbg.JoinThread();
}

TEST_CASE("Disabled software breakpoint restores byte and skips later hits", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("hello_elfbug");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<ResolvedBreakpoint> bpPromise;
    auto bpFuture = bpPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        ResolvedBreakpoint bp;
        if(const auto resolved = ResolveRuntimeAddress(path, dbg.process()->pid, "hit_me"))
        {
            bp.address = resolved;
            if(const auto original = ReadProcessByte(dbg.process(), *resolved))
                bp.originalByte = *original;
        }
        bpPromise.set_value(bp);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto bp = bpFuture.get();
    REQUIRE(bp.address.has_value());
    REQUIRE(bp.originalByte != 0xCC);

    REQUIRE(dbg.SetBreakpoint(*bp.address));
    REQUIRE(dbg.HasBreakpoint(*bp.address));
    REQUIRE(dbg.IsBreakpointEnabled(*bp.address));
    REQUIRE(ReadProcessByte(dbg.process(), *bp.address) == 0xCC);

    const auto listedInitial = dbg.Breakpoints();
    REQUIRE(listedInitial.size() == 1);
    REQUIRE(listedInitial[0].address == *bp.address);
    REQUIRE(listedInitial[0].type == ElfBug::BreakpointType::Software);
    REQUIRE(listedInitial[0].enabled);
    REQUIRE(listedInitial[0].hitCount == 0);

    dbg.Continue();
    dbg.WaitForBreakpointAt(*bp.address);

    // Disable while paused right on the breakpoint; the second call must run past it.
    REQUIRE(dbg.SetBreakpointEnabled(*bp.address, false));
    REQUIRE(dbg.SetBreakpointEnabled(*bp.address, false));
    REQUIRE_FALSE(dbg.SetBreakpointEnabled(*bp.address + 1, false));
    REQUIRE(dbg.HasBreakpoint(*bp.address));
    REQUIRE_FALSE(dbg.IsBreakpointEnabled(*bp.address));
    REQUIRE(ReadProcessByte(dbg.process(), *bp.address) == bp.originalByte);

    const auto listedDisabled = dbg.Breakpoints();
    REQUIRE(listedDisabled.size() == 1);
    REQUIRE_FALSE(listedDisabled[0].enabled);
    REQUIRE(listedDisabled[0].hitCount == 1);

    dbg.Continue();
    const auto exited = dbg.WaitForExit();
    dbg.JoinThread();
    REQUIRE(exited.exitCode == 0);
    REQUIRE(dbg.count(EventType::Breakpoint) == 1);
}

TEST_CASE("Software breakpoint hit count increments, resets, and survives disable/re-enable", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("hello_elfbug");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        sitePromise.set_value(ResolveRuntimeAddress(path, dbg.process()->pid, "hit_me"));
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    REQUIRE(dbg.SetBreakpoint(*site));
    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);

    auto bps = dbg.Breakpoints();
    REQUIRE(bps.size() == 1);
    REQUIRE(bps[0].hitCount == 1);

    REQUIRE(dbg.ResetBreakpointHitCount(*site));
    REQUIRE_FALSE(dbg.ResetBreakpointHitCount(*site + 1));
    bps = dbg.Breakpoints();
    REQUIRE(bps.size() == 1);
    REQUIRE(bps[0].hitCount == 0);

    // Disable and re-enable before continuing; the second call must trap and bump hitCount to 1.
    REQUIRE(dbg.SetBreakpointEnabled(*site, false));
    REQUIRE(dbg.SetBreakpointEnabled(*site, true));
    REQUIRE(dbg.IsBreakpointEnabled(*site));
    REQUIRE(ReadProcessByte(dbg.process(), *site) == 0xCC);

    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);
    bps = dbg.Breakpoints();
    REQUIRE(bps.size() == 1);
    REQUIRE(bps[0].hitCount == 1);

    dbg.Continue();
    const auto exited = dbg.WaitForExit();
    dbg.JoinThread();
    REQUIRE(exited.exitCode == 0);
}

TEST_CASE("Step over onto a disabled breakpoint preserves it and hides internal traps", "[breakpoint][stepping]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<ResolvedBreakpoint> targetPromise;
    auto targetFuture = targetPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        ResolvedBreakpoint bp;
        if(const auto callSite = ResolveRuntimeAddress(path, dbg.process()->pid, "so_call_site"))
        {
            bp.address = callSite;
            if(const auto afterByte = ReadProcessByte(dbg.process(), *callSite + 5))
                bp.originalByte = *afterByte;
        }
        targetPromise.set_value(bp);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto callBp = targetFuture.get();
    REQUIRE(callBp.address.has_value());
    const uint64_t callSite = *callBp.address;
    const uint64_t afterCall = callSite + 5;

    REQUIRE(dbg.SetBreakpoint(callSite));
    REQUIRE(dbg.SetBreakpoint(afterCall));
    REQUIRE(dbg.SetBreakpointEnabled(afterCall, false));
    REQUIRE(ReadProcessByte(dbg.process(), afterCall) == callBp.originalByte);

    dbg.Continue();
    dbg.WaitForBreakpointAt(callSite);

    // Stepping over callSite must plant an internal trap at afterCall, land there, and
    // restore afterCall to disabled (original byte, hitCount == 0, no second Breakpoint event).
    dbg.StepOver();
    const auto stepEv = dbg.WaitForStep();
    REQUIRE(stepEv.instructionPointer == afterCall);
    REQUIRE(dbg.count(EventType::Breakpoint) == 1);
    REQUIRE(ReadProcessByte(dbg.process(), afterCall) == callBp.originalByte);

    const auto bps = dbg.Breakpoints();
    REQUIRE(bps.size() == 2);
    REQUIRE(bps[0].address == callSite);
    REQUIRE(bps[0].enabled);
    REQUIRE(bps[0].hitCount == 1);
    REQUIRE(bps[1].address == afterCall);
    REQUIRE_FALSE(bps[1].enabled);
    REQUIRE(bps[1].hitCount == 0);

    // Deleting a disabled breakpoint removes it cleanly without touching the restored byte.
    REQUIRE(dbg.DeleteBreakpoint(afterCall));
    REQUIRE_FALSE(dbg.HasBreakpoint(afterCall));
    REQUIRE(dbg.Breakpoints().size() == 1);

    dbg.Continue();
    const auto exited = dbg.WaitForExit();
    dbg.JoinThread();
    REQUIRE(exited.exitCode == 0);
}

TEST_CASE("Re-enabling a disabled breakpoint after patching memory keeps the patched byte", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        sitePromise.set_value(ResolveRuntimeAddress(path, dbg.process()->pid, "so_plain_site"));
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    const auto original = ReadProcessByte(dbg.process(), *site);
    REQUIRE(original.has_value());
    const uint8_t replacement = *original == 0x90 ? 0x91 : 0x90;

    REQUIRE(dbg.SetBreakpoint(*site));
    REQUIRE(dbg.SetBreakpointEnabled(*site, false));
    REQUIRE(dbg.process()->MemWrite(*site, &replacement, 1));
    REQUIRE(ReadProcessByte(dbg.process(), *site) == replacement);

    REQUIRE(dbg.SetBreakpointEnabled(*site, true));
    REQUIRE(ReadProcessByte(dbg.process(), *site) == 0xCC);
    uint8_t visible = 0;
    REQUIRE(dbg.process()->MemRead(*site, &visible, 1));
    REQUIRE(visible == replacement);

    REQUIRE(dbg.DeleteBreakpoint(*site));
    REQUIRE(ReadProcessByte(dbg.process(), *site) == replacement);

    REQUIRE(dbg.Stop());
    dbg.WaitForExit();
    dbg.JoinThread();
}

TEST_CASE("Non-zero hit count survives disable/re-enable and rejects duplicate SetBreakpoint", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("hello_elfbug");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        sitePromise.set_value(ResolveRuntimeAddress(path, dbg.process()->pid, "hit_me"));
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    REQUIRE(dbg.SetBreakpoint(*site));
    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);

    REQUIRE(dbg.SetBreakpointEnabled(*site, false));
    REQUIRE_FALSE(dbg.SetBreakpoint(*site));
    auto bps = dbg.Breakpoints();
    REQUIRE(bps.size() == 1);
    REQUIRE_FALSE(bps[0].enabled);
    REQUIRE(bps[0].hitCount == 1);

    REQUIRE(dbg.SetBreakpointEnabled(*site, true));
    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);
    bps = dbg.Breakpoints();
    REQUIRE(bps.size() == 1);
    REQUIRE(bps[0].hitCount == 2);

    REQUIRE(dbg.SetBreakpointEnabled(*site, false));
    REQUIRE(dbg.ResetBreakpointHitCount(*site));
    bps = dbg.Breakpoints();
    REQUIRE(bps[0].hitCount == 0);

    dbg.Continue();
    const auto exited = dbg.WaitForExit();
    dbg.JoinThread();
    REQUIRE(exited.exitCode == 0);
}

TEST_CASE("Disable and re-enable during a blocking step-off defers arming until stop", "[breakpoint][pause]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    const char* argv[] = {path.c_str(), "block", nullptr};
    REQUIRE(dbg.Init(path.c_str(), argv));

    std::promise<std::optional<uint64_t>> blockPromise;
    auto blockFuture = blockPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const auto block = ResolveRuntimeAddress(path, dbg.process()->pid, "so_block_syscall");
        if(block)
            dbg.process()->SetBreakpoint(*block, false);
        blockPromise.set_value(block);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto block = blockFuture.get();
    REQUIRE(block.has_value());

    dbg.Continue();
    dbg.WaitForBreakpointAt(*block);
    const pid_t pid = dbg.process()->pid;

    dbg.Continue();
    REQUIRE(WaitUntil([&] { return TaskState(pid, pid) == 'S'; }));

    // Disabling then re-enabling the currently-lifted step-off address must NOT poke 0xCC yet.
    REQUIRE(dbg.SetBreakpointEnabled(*block, false));
    REQUIRE(dbg.SetBreakpointEnabled(*block, true));
    REQUIRE(dbg.IsBreakpointEnabled(*block));
    REQUIRE(ReadProcessByte(dbg.process(), *block) != 0xCC);

    // Pausing interrupts the step-off and re-arms 0xCC cleanly.
    dbg.Pause();
    dbg.WaitForPaused();
    REQUIRE(ReadProcessByte(dbg.process(), *block) == 0xCC);

    REQUIRE(dbg.Stop());
    dbg.WaitForExit();
    dbg.JoinThread();
}

TEST_CASE("Singleshot breakpoint is deleted before callback and allows persistent replacement", "[breakpoint]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("hello_elfbug");
    REQUIRE(dbg.Init(path.c_str()));

    std::promise<std::optional<uint64_t>> sitePromise;
    auto siteFuture = sitePromise.get_future();
    std::atomic<bool> sawDeletedBeforeCallback{false};
    std::atomic<bool> readdedPersistent{false};
    uint64_t resolvedSite = 0;

    dbg.OnSystemBreakpoint([&]
    {
        const auto site = ResolveRuntimeAddress(path, dbg.process()->pid, "hit_me");
        if(site)
        {
            resolvedSite = *site;
            const ElfBug::BreakpointCallback cb = [&](const ElfBug::BreakpointInfo & info)
            {
                if(info.singleshot)
                {
                    sawDeletedBeforeCallback.store(!dbg.HasBreakpoint(resolvedSite));
                    readdedPersistent.store(dbg.SetBreakpoint(resolvedSite));
                }
            };
            dbg.process()->SetBreakpoint(*site, cb, true);
        }
        sitePromise.set_value(site);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto site = siteFuture.get();
    REQUIRE(site.has_value());

    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);
    REQUIRE(sawDeletedBeforeCallback.load());
    REQUIRE(readdedPersistent.load());
    REQUIRE(dbg.HasBreakpoint(*site));
    REQUIRE(dbg.IsBreakpointEnabled(*site));

    // The replacement persistent breakpoint must fire on the second call to hit_me.
    dbg.Continue();
    dbg.WaitForBreakpointAt(*site);
    REQUIRE(dbg.count(EventType::Breakpoint) == 2);

    dbg.Continue();
    const auto exited = dbg.WaitForExit();
    dbg.JoinThread();
    REQUIRE(exited.exitCode == 0);
}

TEST_CASE("Disabling or deleting a breakpoint while spinning threads run leaves no stray trap", "[breakpoint][multithread]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("threads_spin");
    REQUIRE(dbg.Init(path.c_str()));

    struct Sites
    {
        std::optional<uint64_t> tick;
        std::optional<uint64_t> stopFlag;
    };
    std::promise<Sites> sitesPromise;
    auto sitesFuture = sitesPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const pid_t pid = dbg.process()->pid;
        sitesPromise.set_value({
            ResolveRuntimeAddress(path, pid, "ts_worker_tick"),
            ResolveRuntimeAddress(path, pid, "ts_stop"),
        });
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto sites = sitesFuture.get();
    REQUIRE(sites.tick.has_value());
    REQUIRE(sites.stopFlag.has_value());

    REQUIRE(dbg.SetBreakpoint(*sites.tick));
    dbg.Continue();
    dbg.WaitForBreakpointAt(*sites.tick);

    // Hammer live enable/disable and final delete while all 4 worker threads call ts_worker_tick.
    for(int round = 0; round < 5; ++round)
    {
        dbg.Continue();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        REQUIRE(dbg.SetBreakpointEnabled(*sites.tick, false));
        if(dbg.IsPaused())
            dbg.Continue();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        REQUIRE(dbg.SetBreakpointEnabled(*sites.tick, true));
        dbg.WaitForBreakpointAt(*sites.tick);
    }

    dbg.Continue();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(dbg.DeleteBreakpoint(*sites.tick));
    if(dbg.IsPaused())
        dbg.Continue();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    dbg.Pause();
    dbg.WaitForPaused();
    const int stop = 1;
    REQUIRE(dbg.process()->MemWrite(*sites.stopFlag, &stop, sizeof(stop)));
    dbg.Continue();
    const auto exited = dbg.WaitForExit();
    dbg.JoinThread();

    REQUIRE(exited.exitCode == 0);
    REQUIRE(dbg.count(EventType::Exception) == 0);
}

TEST_CASE("Step over cancelled before landing restores disabled breakpoint cleanly", "[breakpoint][stepping]")
{
    using namespace ElfBug::test;
    RecordingDebugger dbg;
    const std::string path = FIXTURE("step_over_targets");
    REQUIRE(dbg.Init(path.c_str()));

    struct Sites
    {
        std::optional<uint64_t> callSite;
        std::optional<uint64_t> callee;
        uint8_t afterOriginal = 0;
    };
    std::promise<Sites> sitesPromise;
    auto sitesFuture = sitesPromise.get_future();
    dbg.OnSystemBreakpoint([&]
    {
        const pid_t pid = dbg.process()->pid;
        Sites s;
        s.callSite = ResolveRuntimeAddress(path, pid, "so_call_site");
        s.callee = ResolveRuntimeAddress(path, pid, "so_callee");
        if(s.callSite)
        {
            if(const auto orig = ReadProcessByte(dbg.process(), *s.callSite + 5))
                s.afterOriginal = *orig;
        }
        sitesPromise.set_value(s);
    });

    dbg.StartOnThread();
    dbg.WaitForSystemBreakpoint();
    const auto sites = sitesFuture.get();
    REQUIRE(sites.callSite.has_value());
    REQUIRE(sites.callee.has_value());
    const uint64_t afterCall = *sites.callSite + 5;

    REQUIRE(dbg.SetBreakpoint(*sites.callSite));
    REQUIRE(dbg.SetBreakpoint(*sites.callee));
    REQUIRE(dbg.SetBreakpoint(afterCall));
    REQUIRE(dbg.SetBreakpointEnabled(afterCall, false));

    dbg.Continue();
    dbg.WaitForBreakpointAt(*sites.callSite);

    // StepOver plants an internal trap over disabled afterCall, then hits callee instead -> cancels StepOver.
    dbg.StepOver();
    dbg.WaitForBreakpointAt(*sites.callee);

    // afterCall must be restored to its original byte and remain a disabled user breakpoint with 0 hits.
    REQUIRE(ReadProcessByte(dbg.process(), afterCall) == sites.afterOriginal);
    REQUIRE(dbg.HasBreakpoint(afterCall));
    REQUIRE_FALSE(dbg.IsBreakpointEnabled(afterCall));

    // Continuing must run cleanly past disabled afterCall without trapping.
    dbg.Continue();
    const auto exited = dbg.WaitForExit();
    dbg.JoinThread();
    REQUIRE(exited.exitCode == 0);
    REQUIRE(dbg.count(EventType::Breakpoint) == 2);
}
