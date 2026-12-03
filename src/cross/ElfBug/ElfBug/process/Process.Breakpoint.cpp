#include <ElfBug/process/Process.h>

namespace ElfBug
{
    BreakpointInfo* Process::findSoftwareBreakpoint(const uint64_t address)
    {
        const auto it = mBreakpoints.find(address);
        return it == mBreakpoints.end() ? nullptr : &it->second.info;
    }

    bool Process::pokeByte(const uint64_t address, const uint8_t byte)
    {
        return MemWriteRaw(address, &byte, 1);
    }

    bool Process::SetBreakpoint(const uint64_t address, const bool singleshot)
    {
        std::unique_lock lock(mBreakpointMutex);
        return setBreakpointLocked(address, singleshot, false) != nullptr;
    }

    bool Process::SetInternalBreakpoint(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        return setBreakpointLocked(address, false, true) != nullptr;
    }

    bool Process::MarkBreakpointInternal(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end())
            return false;
        it->second.internal = true;
        it->second.info.singleshot = false;
        it->second.callback = {};
        return true;
    }

    SoftwareBreakpoint* Process::setBreakpointLocked(const uint64_t address, const bool singleshot, const bool internal)
    {
        if(const auto it = mBreakpoints.find(address); it != mBreakpoints.end())
        {
            if(!internal && it->second.internal)
            {
                it->second.internal = false;
                it->second.info.singleshot = singleshot;
                return &it->second;
            }
            return nullptr;
        }

        uint8_t savedByte = 0;
        if(!MemReadRaw(address, &savedByte, 1))
            return nullptr;

        if(!pokeByte(address, kInt3))
            return nullptr;

        SoftwareBreakpoint & bp = mBreakpoints[address];
        bp.info.address = address;
        bp.info.singleshot = singleshot;
        bp.info.armed = true;
        bp.info.savedByte = savedByte;
        bp.internal = internal;
        return &bp;
    }

    bool Process::SetBreakpoint(const uint64_t address, const BreakpointCallback & cbBreakpoint, const bool singleshot)
    {
        std::unique_lock lock(mBreakpointMutex);
        SoftwareBreakpoint* bp = setBreakpointLocked(address, singleshot, false);
        if(!bp)
            return false;

        bp->callback = cbBreakpoint;
        return true;
    }

    bool Process::DeleteBreakpoint(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end())
            return false;

        const BreakpointInfo & info = it->second.info;
        if(info.armed && !pokeByte(address, info.savedByte))
            return false;

        mBreakpoints.erase(it);
        return true;
    }

    bool Process::DisarmBreakpointByte(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        BreakpointInfo* info = findSoftwareBreakpoint(address);
        if(!info || !info->armed)
            return false;

        if(!pokeByte(address, info->savedByte))
            return false;

        info->armed = false;
        return true;
    }

    bool Process::DisarmAllBreakpointBytes()
    {
        std::unique_lock lock(mBreakpointMutex);
        bool all = true;
        for(auto & [address, bp] : mBreakpoints)
        {
            if(!bp.info.armed)
                continue;
            if(pokeByte(address, bp.info.savedByte))
                bp.info.armed = false;
            else
                all = false;
        }
        return all;
    }

    bool Process::RearmBreakpointByte(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        BreakpointInfo* info = findSoftwareBreakpoint(address);
        if(!info || info->armed)
            return false;

        if(!pokeByte(address, kInt3))
            return false;

        info->armed = true;
        return true;
    }

    bool Process::ForgetBreakpoint(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        return mBreakpoints.erase(address) != 0;
    }

    void Process::ReseatBreakpointsAfterExec()
    {
        std::unique_lock lock(mBreakpointMutex);
        for(auto & [address, bp] : mBreakpoints)
        {
            bp.info.armed = false;
            bp.info.savedByte = 0;

            uint8_t savedByte = 0;
            if(!MemReadRaw(address, &savedByte, 1))
                continue;
            if(!pokeByte(address, kInt3))
                continue;

            bp.info.savedByte = savedByte;
            bp.info.armed = true;
        }
    }

    void Process::ForgetBreakpointsAfterExec()
    {
        std::unique_lock lock(mBreakpointMutex);
        mBreakpoints.clear();
    }

    bool Process::TakeBreakpointDispatch(const uint64_t address, BreakpointInfo & info,
                                         BreakpointCallback & callback) const
    {
        std::shared_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end())
            return false;

        info = it->second.info;
        callback = it->second.callback;
        return true;
    }

    bool Process::HasBreakpoint(const uint64_t address) const
    {
        std::shared_lock lock(mBreakpointMutex);
        return mBreakpoints.count(address) != 0;
    }

    bool Process::HasUserBreakpoint(const uint64_t address) const
    {
        std::shared_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        return it != mBreakpoints.end() && !it->second.internal;
    }

    bool Process::HasBreakpointCallback(const uint64_t address) const
    {
        std::shared_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        return it != mBreakpoints.end() && it->second.callback;
    }
}
