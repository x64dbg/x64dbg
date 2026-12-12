#include <ElfBug/core/Debugger.h>
#include <ElfBug/process/ProcessArch.h>
#include <ElfBug/process/ProcFs.h>
#include <fcntl.h>
#include <sys/personality.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <vector>

namespace ElfBug
{
    namespace
    {
        struct ChildFailure
        {
            int err;
            char step[60];
        };

        int reapSeizedChild(const pid_t pid)
        {
            kill(pid, SIGKILL);
            int status = 0;
            while(WaitPidNoIntr(pid, &status, __WALL) == pid &&
                    !WIFEXITED(status) && !WIFSIGNALED(status))
                ptrace(PTRACE_CONT, pid, nullptr, nullptr);
            return status;
        }
    }

    bool Debugger::launchChild()
    {
        if(!mHasLaunchArgs)
        {
            cbInternalError("launchChild called without Init");
            return false;
        }

        std::vector<char*> argv;
        if(mArgv.empty())
            argv.push_back(mFilePath.data());
        for(auto & arg : mArgv)
            argv.push_back(arg.data());
        argv.push_back(nullptr);

        int errorPipe[2];
        if(pipe2(errorPipe, O_CLOEXEC) == -1)
        {
            cbInternalError("pipe2() failed: " + std::string(strerror(errno)));
            return false;
        }

        int goPipe[2];
        if(pipe2(goPipe, O_CLOEXEC) == -1)
        {
            const std::string err = strerror(errno);
            close(errorPipe[0]);
            close(errorPipe[1]);
            cbInternalError("pipe2() failed: " + err);
            return false;
        }

        const pid_t pid = fork();
        if(pid == -1)
        {
            const std::string err = strerror(errno);
            close(errorPipe[0]);
            close(errorPipe[1]);
            close(goPipe[0]);
            close(goPipe[1]);
            cbInternalError("fork() failed: " + err);
            return false;
        }

        if(pid == 0)
        {
            close(errorPipe[0]);
            close(goPipe[1]);

            char go = 0;
            ssize_t ready = 0;
            do
            {
                ready = read(goPipe[0], &go, 1);
            }
            while(ready == -1 && errno == EINTR);
            close(goPipe[0]);
            if(ready <= 0)
                _exit(1);

            auto childError = [&](const char* step)
            {
                ChildFailure failure = { errno, {} };
                const size_t len = std::min(std::strlen(step), sizeof(failure.step) - 1);
                std::memcpy(failure.step, step, len);
                const ssize_t ignored = write(errorPipe[1], &failure, sizeof(failure));
                (void)ignored;
                _exit(1);
            };

            if(setpgid(0, 0) < 0)
                childError("setpgid failed");

            if(!mCwd.empty())
            {
                if(chdir(mCwd.c_str()) == -1)
                    childError("chdir failed");
            }

            const int persona = personality(0xffffffff);
            if(persona != -1)
                (void)personality(static_cast<unsigned long>(persona) | ADDR_NO_RANDOMIZE);

            execv(mFilePath.c_str(), argv.data());
            childError("execv failed");
        }

        close(errorPipe[1]);
        close(goPipe[0]);

        if(ptrace(PTRACE_SEIZE, pid, nullptr, PtraceData(kLaunchPtraceOptions)) == -1)
        {
            const int err = errno;
            close(goPipe[1]);
            close(errorPipe[0]);
            kill(pid, SIGKILL);
            WaitPidNoIntr(pid, nullptr, __WALL);
            const int scope = procfs::ReadPtraceScope();
            cbInternalError("PTRACE_SEIZE failed: " + PtraceErrorMessage(err, scope >= 2 ? scope : 0));
            return false;
        }

        const char go = 1;
        ssize_t written = 0;
        do
        {
            written = write(goPipe[1], &go, 1);
        }
        while(written == -1 && errno == EINTR);
        close(goPipe[1]);
        if(written != 1)
        {
            const std::string err = strerror(errno);
            close(errorPipe[0]);
            reapSeizedChild(pid);
            cbInternalError("write() to launch sync pipe failed: " + err);
            return false;
        }

        ChildFailure failure = {};
        ssize_t n;
        do
        {
            n = read(errorPipe[0], &failure, sizeof(failure));
        }
        while(n == -1 && errno == EINTR);
        close(errorPipe[0]);

        if(n == -1)
        {
            const std::string err = strerror(errno);
            reapSeizedChild(pid);
            cbInternalError("read() from child pipe failed: " + err);
            return false;
        }

        if(n > 0)
        {
            reapSeizedChild(pid);
            cbInternalError("child process failed: " + std::string(failure.step) + ": " +
                            std::string(strerror(failure.err)));
            return false;
        }

        mMainPid.store(pid, std::memory_order_release);
        return true;
    }

    bool Debugger::startLaunchedProcess()
    {
        if(!launchChild())
            return false;

        const pid_t mainPid = mMainPid.load(std::memory_order_relaxed);

        int status = 0;
        for(;;)
        {
            if(WaitPidNoIntr(mainPid, &status, __WALL) == -1)
            {
                const std::string err = strerror(errno);
                reapSeizedChild(mainPid);
                mMainPid.store(0, std::memory_order_release);
                cbInternalError("initial waitpid() failed: " + err);
                return false;
            }

            if(!WIFSTOPPED(status))
            {
                const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
                mMainPid.store(0, std::memory_order_release);
                cbInternalError("child exited before reaching first stop (code " + std::to_string(code) + ")");
                cbExitProcess(code);
                return false;
            }

            if(PtraceEvent(status) == PTRACE_EVENT_EXEC)
                break;

            const int sig = PtraceEvent(status) == 0 ? WSTOPSIG(status) : 0;
            if(ptrace(PTRACE_CONT, mainPid, nullptr, PtraceData(sig)) == -1)
            {
                const std::string err = strerror(errno);
                reapSeizedChild(mainPid);
                mMainPid.store(0, std::memory_order_release);
                cbInternalError("initial PTRACE_CONT failed: " + err);
                return false;
            }
        }

        // PTRACE_EVENT_EXEC stops mid-syscall before execve returns; one PTRACE_SINGLESTEP
        // finishes the syscall exit and stops right at the entry point (0 instructions run)
        // so the user's first StepInto executes the entry instruction instead of trapping in place.
        if(ptrace(PTRACE_SINGLESTEP, mainPid, nullptr, nullptr) == -1 ||
                WaitPidNoIntr(mainPid, &status, __WALL) == -1)
        {
            const std::string err = strerror(errno);
            reapSeizedChild(mainPid);
            mMainPid.store(0, std::memory_order_release);
            cbInternalError("post-exec step failed: " + err);
            return false;
        }

        if(!WIFSTOPPED(status))
        {
            const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
            mMainPid.store(0, std::memory_order_release);
            cbInternalError("child exited before reaching entry point (code " + std::to_string(code) + ")");
            cbExitProcess(code);
            return false;
        }

        const Arch detectedArch = DetectArchFromProcExe(mainPid);
        if(detectedArch != Arch::X86_64)
        {
            cbInternalError("cannot debug " + mFilePath + ": " + ArchRejectMessage(detectedArch));
            const int killStatus = reapSeizedChild(mainPid);
            mMainPid.store(0, std::memory_order_release);
            const int exitCode = WIFEXITED(killStatus) ? WEXITSTATUS(killStatus)
                                 : -WTERMSIG(killStatus);
            cbExitProcess(exitCode);
            return false;
        }

        createProcessEvent(mainPid, detectedArch);
        return true;
    }
}
