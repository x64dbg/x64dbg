#pragma once

#include <ElfBug/core/Debugger.h>
#include <ElfBug/elf/ElfImageCache.h>
#include <ElfBug/process/MemoryMap.h>
#include <sys/types.h>
#include <sys/user.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ElfBug
{
    struct ThreadSnapshot
    {
        pid_t tid = 0;
        uint32_t number = 0;
        uint64_t rip = 0;
        uint64_t fsBase = 0;
        uint64_t userTimeMs = 0;
        uint64_t kernelTimeMs = 0;
        uint64_t startTimeMs = 0;
        int32_t nice = 0;
        int32_t policy = -1;
        int32_t rtPriority = 0;
        uint32_t suspendCount = 0;
        std::string name;
        std::string waitReason;
    };

    // Debugger with thread-safe stop-time snapshots of threads and the memory map.
    class Session : public Debugger
    {
    public:
        [[nodiscard]] bool IsActive() const { return mActive.load(std::memory_order_acquire); }
        [[nodiscard]] pid_t Pid() const { return mActivePid.load(std::memory_order_acquire); }
        [[nodiscard]] Arch GetArch() const;
        [[nodiscard]] pid_t CurrentTid() const;

        bool ReadRegisters(user_regs_struct & out) const;
        bool MemRead(uint64_t addr, void* dest, size_t size) const;
        bool MemWrite(uint64_t addr, const void* src, size_t size) const;

        [[nodiscard]] std::vector<MemoryPage> MemoryPages(bool sectionView) const;
        bool FindBaseAddr(uint64_t addr, uint64_t & base, uint64_t & size) const;
        [[nodiscard]] bool IsCodePtr(uint64_t addr) const;
        [[nodiscard]] bool IsValidPtr(uint64_t addr) const;
        bool ModBase(uint64_t addr, uint64_t & base) const;
        bool ModName(uint64_t addr, std::string & name, bool extension) const;
        bool ModBaseFromName(std::string_view name, uint64_t & base) const;
        [[nodiscard]] std::optional<Party> ModParty(uint64_t addr) const;

        [[nodiscard]] bool HasPendingImages(bool userOnly = false) const;
        bool ResolveImages(bool userOnly = false) const;
        [[nodiscard]] std::optional<ResolvedSymbol> ResolveAddress(uint64_t addr, bool exactOnly, bool undecorate) const;
        [[nodiscard]] std::optional<uint64_t> ResolveSymbol(std::string_view expr) const;
        [[nodiscard]] size_t ModuleCount() const;
        [[nodiscard]] std::vector<ModuleInfo> Modules() const;
        [[nodiscard]] size_t ModuleSymbolCount(uint64_t modBase) const;
        [[nodiscard]] std::vector<ModuleSymbol> ModuleSymbols(uint64_t modBase, bool undecorate) const;

        [[nodiscard]] size_t ThreadCount() const;
        [[nodiscard]] std::vector<ThreadSnapshot> Threads() const;
        [[nodiscard]] std::vector<pid_t> ThreadIds() const;

        bool SwitchThread(pid_t tid);
        bool SetThreadSuspended(pid_t tid, bool suspended);
        bool SetBreakpoint(uint64_t address);
        bool DeleteBreakpoint(uint64_t address);
        bool SetBreakpointEnabled(uint64_t address, bool enabled);
        bool ResetBreakpointHitCount(uint64_t address);
        [[nodiscard]] bool HasBreakpoint(uint64_t address) const;
        [[nodiscard]] bool IsBreakpointEnabled(uint64_t address) const;
        [[nodiscard]] std::vector<BreakpointInfo> Breakpoints() const;
        bool SetRegister(size_t offset, uint64_t value);

    protected:
        virtual void onCreateProcess(pid_t pid, uint64_t entryPoint) { (void)pid; (void)entryPoint; }
        virtual void onExitProcess(int exitCode) { (void)exitCode; }
        virtual void onCreateThread(pid_t tid) { (void)tid; }
        virtual void onExitThread(pid_t tid) { (void)tid; }
        virtual void onSystemBreakpoint() {}
        virtual void onAttachBreakpoint() {}
        virtual void onDetach() {}
        virtual void onExec() {}
        virtual void onBreakpoint(const BreakpointInfo & info) { (void)info; }
        virtual void onStep() {}
        virtual void onPaused() {}
        virtual void onException(int signal, uint64_t address) { (void)signal; (void)address; }
        virtual void onSignalFiltered(int signal, pid_t tid, bool passed) { (void)signal; (void)tid; (void)passed; }
        virtual void onInternalError(const std::string & error) { (void)error; }
        virtual void onDebugString(const std::string & text) { (void)text; }

    private:
        void cbCreateProcess(pid_t pid, uint64_t entryPoint) final;
        void cbExitProcess(int exitCode) final;
        void cbCreateThread(pid_t tid) final;
        void cbExitThread(pid_t tid) final;
        void cbSystemBreakpoint() final;
        void cbAttachBreakpoint() final;
        void cbDetach() final;
        void cbExec() final;
        void cbBreakpoint(const BreakpointInfo & info) final;
        void cbStep() final;
        void cbPaused() final;
        void cbException(int signal, uint64_t address) final;
        void cbSignalFiltered(int signal, pid_t tid, bool passed) final;
        void cbInternalError(const std::string & error) final;
        void cbDebugString(const std::string & text) final;

        void refreshThreadList(bool withRegisters);
        void snapshotStop(bool withRegisters);
        void clearSessionSnapshot();

        std::atomic<bool> mActive{false};
        std::atomic<pid_t> mActivePid{0};

        mutable std::shared_mutex mMapMutex;
        mutable MemoryMap mMemoryMap;
        // The last stop's stack and TLS anchors, which label rebuilds while the target runs.
        std::vector<ThreadPointers> mThreadPointers;
        mutable ElfImageCache mImages;

        mutable std::mutex mThreadMutex;
        std::unordered_map<pid_t, uint32_t> mThreadNumbers;
        uint32_t mNextThreadNumber = 0;
        std::vector<ThreadSnapshot> mThreadList;
    };
}
