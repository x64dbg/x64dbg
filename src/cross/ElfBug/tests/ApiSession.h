#pragma once

#include "TestSupport.h"
#include <ElfBug/api/elfbug_api.h>
#include <csignal>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ElfBug::test
{
    struct FilteredSignal
    {
        int signal = 0;
        pid_t tid = 0;
        bool passed = false;
    };

    struct ApiEvents
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool systemBreakpoint = false;
        bool attachBreakpoint = false;
        bool paused = false;
        std::size_t stepCount = 0;
        std::optional<std::uint64_t> breakpointAddress;
        std::optional<int> exceptionSignal;
        std::uint64_t exceptionAddress = 0;
        std::vector<FilteredSignal> filteredSignals;
        std::vector<std::string> errors;
        pid_t pid = 0;
        bool detached = false;
        std::optional<int> exitCode;
        std::vector<pid_t> createdTids;
        std::vector<pid_t> exitedTids;
        ElfBugDebugger* dbg = nullptr;
        std::function<void(ElfBugDebugger*)> atSystemBreakpoint;

        template<class Pred>
        bool WaitFor(Pred pred, const std::chrono::milliseconds timeout = std::chrono::seconds(5))
        {
            std::unique_lock lock(mutex);
            const bool matched = cv.wait_for(lock, timeout, [&]
            {
                return !errors.empty() || pred();
            });
            if(!errors.empty())
                throw std::runtime_error("InternalError: " + errors.front());
            return matched;
        }
    };

    inline ElfBugCallbacks MakeApiCallbacks(ApiEvents & events)
    {
        ElfBugCallbacks cb = {};
        cb.userdata = &events;
        cb.onCreateProcess = [](const pid_t pid, std::uint64_t, void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->pid = pid;
        };
        cb.onPaused = [](void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->paused = true;
            ev->cv.notify_all();
        };
        cb.onStep = [](void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ++ev->stepCount;
            ev->cv.notify_all();
        };
        cb.onSystemBreakpoint = [](void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            if(ev->atSystemBreakpoint)
                ev->atSystemBreakpoint(ev->dbg);
            std::lock_guard lock(ev->mutex);
            ev->systemBreakpoint = true;
            ev->cv.notify_all();
        };
        cb.onAttachBreakpoint = [](void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->attachBreakpoint = true;
            ev->cv.notify_all();
        };
        cb.onBreakpoint = [](const std::uint64_t address, void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->breakpointAddress = address;
            ev->cv.notify_all();
        };
        cb.onException = [](const int signal, const std::uint64_t address, void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->exceptionSignal = signal;
            ev->exceptionAddress = address;
            ev->cv.notify_all();
        };
        cb.onSignalFiltered = [](const int signal, const pid_t tid, const bool passed, void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->filteredSignals.push_back({signal, tid, passed});
            ev->cv.notify_all();
        };
        cb.onError = [](const char* error, void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->errors.emplace_back(error ? error : "");
            ev->cv.notify_all();
        };
        cb.onCreateThread = [](const pid_t tid, void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->createdTids.push_back(tid);
            ev->cv.notify_all();
        };
        cb.onExitThread = [](const pid_t tid, void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->exitedTids.push_back(tid);
            ev->cv.notify_all();
        };
        cb.onDetach = [](void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->detached = true;
            ev->cv.notify_all();
        };
        cb.onExitProcess = [](const int exitCode, void* userdata)
        {
            auto* ev = static_cast<ApiEvents*>(userdata);
            std::lock_guard lock(ev->mutex);
            ev->exitCode = exitCode;
            ev->cv.notify_all();
        };
        return cb;
    }

    struct ApiSession
    {
        std::string path;
        ApiEvents events;
        ElfBugDebugger* dbg = nullptr;
        pid_t targetPid = 0;
        std::thread loop;
        std::future<void> loopDone;

        explicit ApiSession(std::string fixturePath, std::function<void(ElfBugDebugger*)> atSystemBreakpoint = {})
            : path(std::move(fixturePath))
        {
            events.atSystemBreakpoint = std::move(atSystemBreakpoint);
            const ElfBugCallbacks cb = MakeApiCallbacks(events);
            dbg = ElfBugCreate(&cb);
            events.dbg = dbg;
            if(dbg && ElfBugInit(dbg, path.c_str()))
                startLoop();
        }

        ApiSession(std::string fixturePath, const pid_t attachPid)
            : path(std::move(fixturePath))
            , targetPid(attachPid)
        {
            const ElfBugCallbacks cb = MakeApiCallbacks(events);
            dbg = ElfBugCreate(&cb);
            if(dbg && ElfBugAttach(dbg, attachPid))
                startLoop();
        }

        [[nodiscard]] bool Started() const
        {
            return loop.joinable();
        }

        ~ApiSession()
        {
            if(loop.joinable())
            {
                forceStop();
                loop.join();
            }
            ElfBugDestroy(dbg);
        }

        bool WaitForSystemBreakpoint()
        {
            return events.WaitFor([this] { return events.systemBreakpoint; });
        }

        bool WaitForAttachBreakpoint()
        {
            return events.WaitFor([this] { return events.attachBreakpoint; });
        }

        bool WaitForStep(const std::size_t afterCount, const std::chrono::milliseconds timeout = std::chrono::seconds(5))
        {
            return events.WaitFor([this, afterCount] { return events.stepCount > afterCount; }, timeout);
        }

        bool WaitForExit(const std::chrono::milliseconds timeout = std::chrono::seconds(5))
        {
            if(!events.WaitFor([this] { return events.exitCode.has_value(); }, timeout))
                return false;
            return joinLoop(timeout);
        }

        bool WaitForDetach(const std::chrono::milliseconds timeout = std::chrono::seconds(5))
        {
            if(!events.WaitFor([this] { return events.detached; }, timeout))
                return false;
            return joinLoop(timeout);
        }

        bool Pause()
        {
            {
                std::lock_guard lock(events.mutex);
                events.paused = false;
            }
            ElfBugPause(dbg);
            return events.WaitFor([this] { return events.paused; });
        }

        [[nodiscard]] uint64_t Symbol(const std::string & symbol)
        {
            std::lock_guard lock(events.mutex);
            const auto address = ResolveRuntimeAddress(path, events.pid, symbol);
            REQUIRE(address.has_value());
            return *address;
        }

    private:
        void startLoop()
        {
            std::packaged_task<void()> task([this] { ElfBugStart(dbg); });
            loopDone = task.get_future();
            loop = std::thread(std::move(task));
        }

        void forceStop()
        {
            if(ElfBugStop(dbg))
                return;
            pid_t pid = targetPid;
            if(pid <= 0)
            {
                std::lock_guard lock(events.mutex);
                pid = events.pid;
            }
            if(pid > 0)
                kill(pid, SIGKILL);
        }

        bool joinLoop(const std::chrono::milliseconds timeout)
        {
            if(!loop.joinable())
                return true;
            const bool finished = !loopDone.valid() || loopDone.wait_for(timeout) == std::future_status::ready;
            if(!finished)
                forceStop();
            loop.join();
            if(!finished)
                return false;
            if(loopDone.valid())
                loopDone.get();
            std::lock_guard lock(events.mutex);
            if(!events.errors.empty())
                throw std::runtime_error("InternalError: " + events.errors.front());
            return true;
        }
    };
}
