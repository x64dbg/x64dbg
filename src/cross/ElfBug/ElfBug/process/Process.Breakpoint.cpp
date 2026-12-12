#include <ElfBug/process/Process.h>
#include <limits>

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

    bool Process::SetBreakpoint(const uint64_t address, const bool singleshot, const bool armNow)
    {
        std::unique_lock lock(mBreakpointMutex);
        return setBreakpointLocked(address, singleshot, false, armNow) != nullptr;
    }

    bool Process::SetInternalBreakpoint(const uint64_t address, const bool armNow)
    {
        std::unique_lock lock(mBreakpointMutex);
        return setBreakpointLocked(address, false, true, armNow) != nullptr;
    }

    bool Process::ReleaseInternalBreakpoint(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || it->second.internalRefs == 0)
            return false;

        SoftwareBreakpoint & bp = it->second;
        const bool keepArmed = bp.internalRefs > 1 || (bp.user && bp.info.enabled);
        if(!keepArmed && bp.info.armed)
        {
            if(!pokeByte(address, bp.info.savedByte))
                return false;
            bp.info.armed = false;
        }
        --bp.internalRefs;
        if(!bp.user && bp.internalRefs == 0)
            mBreakpoints.erase(it);
        return true;
    }

    bool Process::ForgetInternalBreakpoint(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || it->second.internalRefs == 0)
            return false;
        --it->second.internalRefs;
        if(!it->second.user && it->second.internalRefs == 0)
            mBreakpoints.erase(it);
        return true;
    }

    bool Process::SetBreakpointEnabled(const uint64_t address, const bool enabled, const bool armNow)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || !it->second.user)
            return false;

        SoftwareBreakpoint & bp = it->second;
        if(enabled)
        {
            if(bp.info.enabled)
                return true;
            if(!bp.info.armed)
            {
                uint8_t savedByte = 0;
                if(!MemReadRaw(address, &savedByte, 1))
                    return false;
                if(armNow)
                {
                    if(!pokeByte(address, kInt3))
                        return false;
                    bp.info.armed = true;
                }
                bp.info.savedByte = savedByte;
            }
            bp.info.enabled = true;
            return true;
        }

        if(!bp.info.enabled)
            return true;

        if(bp.internalRefs == 0 && bp.info.armed)
        {
            if(!pokeByte(address, bp.info.savedByte))
                return false;
            bp.info.armed = false;
        }
        bp.info.enabled = false;
        return true;
    }

    bool Process::ResetBreakpointHitCount(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || !it->second.user)
            return false;
        it->second.info.hitCount = 0;
        return true;
    }

    SoftwareBreakpoint* Process::setBreakpointLocked(const uint64_t address, const bool singleshot,
            const bool internal, const bool armNow)
    {
        if(const auto it = mBreakpoints.find(address); it != mBreakpoints.end())
        {
            SoftwareBreakpoint & bp = it->second;
            if(internal)
            {
                if(!bp.info.armed)
                {
                    uint8_t savedByte = 0;
                    if(!MemReadRaw(address, &savedByte, 1))
                        return nullptr;
                    if(armNow)
                    {
                        if(!pokeByte(address, kInt3))
                            return nullptr;
                        bp.info.armed = true;
                    }
                    bp.info.savedByte = savedByte;
                }
                ++bp.internalRefs;
                return &bp;
            }

            if(bp.user)
                return nullptr;

            if(!bp.info.armed)
            {
                uint8_t savedByte = 0;
                if(!MemReadRaw(address, &savedByte, 1))
                    return nullptr;
                if(armNow)
                {
                    if(!pokeByte(address, kInt3))
                        return nullptr;
                    bp.info.armed = true;
                }
                bp.info.savedByte = savedByte;
            }
            bp.user = true;
            bp.info.enabled = true;
            bp.info.singleshot = singleshot;
            bp.info.hitCount = 0;
            return &bp;
        }

        uint8_t savedByte = 0;
        if(!MemReadRaw(address, &savedByte, 1))
            return nullptr;

        if(armNow && !pokeByte(address, kInt3))
            return nullptr;

        SoftwareBreakpoint & bp = mBreakpoints[address];
        bp.info.address = address;
        bp.info.type = BreakpointType::Software;
        bp.info.singleshot = singleshot;
        bp.info.enabled = !internal;
        bp.info.armed = armNow;
        bp.info.hitCount = 0;
        bp.info.savedByte = savedByte;
        bp.user = !internal;
        bp.internalRefs = internal ? 1u : 0u;
        return &bp;
    }

    bool Process::SetBreakpoint(const uint64_t address, const BreakpointCallback & cbBreakpoint,
                                const bool singleshot, const bool armNow)
    {
        std::unique_lock lock(mBreakpointMutex);
        SoftwareBreakpoint* bp = setBreakpointLocked(address, singleshot, false, armNow);
        if(!bp)
            return false;

        bp->callback = cbBreakpoint;
        return true;
    }

    bool Process::DeleteBreakpoint(const uint64_t address)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || !it->second.user)
            return false;

        SoftwareBreakpoint & bp = it->second;
        if(bp.internalRefs > 0)
        {
            bp.user = false;
            bp.info.enabled = false;
            bp.info.singleshot = false;
            bp.info.hitCount = 0;
            bp.callback = {};
            return true;
        }

        if(bp.info.armed && !pokeByte(address, bp.info.savedByte))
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
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || it->second.info.armed || !it->second.Active())
            return false;

        uint8_t savedByte = 0;
        if(!MemReadRaw(address, &savedByte, 1))
            return false;

        if(!pokeByte(address, kInt3))
            return false;

        it->second.info.savedByte = savedByte;
        it->second.info.armed = true;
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
        for(auto it = mBreakpoints.begin(); it != mBreakpoints.end();)
        {
            SoftwareBreakpoint & bp = it->second;
            bp.internalRefs = 0;
            bp.info.armed = false;
            bp.info.savedByte = 0;

            if(!bp.user)
            {
                it = mBreakpoints.erase(it);
                continue;
            }
            if(!bp.info.enabled)
            {
                ++it;
                continue;
            }

            uint8_t savedByte = 0;
            if(MemReadRaw(it->first, &savedByte, 1) && pokeByte(it->first, kInt3))
            {
                bp.info.savedByte = savedByte;
                bp.info.armed = true;
            }
            else
            {
                bp.info.enabled = false;
            }
            ++it;
        }
    }

    void Process::ForgetBreakpointsAfterExec()
    {
        std::unique_lock lock(mBreakpointMutex);
        mBreakpoints.clear();
    }

    bool Process::TakeBreakpointDispatch(const uint64_t address, BreakpointInfo & info,
                                         BreakpointCallback & callback)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || !it->second.user || !it->second.info.enabled)
            return false;

        if(it->second.info.hitCount < std::numeric_limits<uint32_t>::max())
            ++it->second.info.hitCount;
        info = it->second.info;
        callback = it->second.callback;
        return true;
    }

    bool Process::HasBreakpoint(const uint64_t address) const
    {
        std::shared_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        return it != mBreakpoints.end() && it->second.Active();
    }

    bool Process::HasUserBreakpoint(const uint64_t address) const
    {
        std::shared_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        return it != mBreakpoints.end() && it->second.user;
    }

    bool Process::IsUserBreakpointEnabled(const uint64_t address) const
    {
        std::shared_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        return it != mBreakpoints.end() && it->second.user && it->second.info.enabled;
    }

    bool Process::WillDisarmOnUserDisable(const uint64_t address) const
    {
        std::shared_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        return it != mBreakpoints.end() && it->second.user && it->second.info.armed && it->second.internalRefs == 0;
    }

    bool Process::HasBreakpointCallback(const uint64_t address) const
    {
        std::shared_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        return it != mBreakpoints.end() && it->second.user && it->second.callback;
    }

    size_t Process::UserBreakpointCount() const
    {
        std::shared_lock lock(mBreakpointMutex);
        size_t count = 0;
        for(const auto & [address, bp] : mBreakpoints)
        {
            (void)address;
            if(bp.user)
                ++count;
        }
        return count;
    }

    std::vector<BreakpointInfo> Process::UserBreakpoints() const
    {
        std::shared_lock lock(mBreakpointMutex);
        std::vector<BreakpointInfo> result;
        result.reserve(mBreakpoints.size());
        for(const auto & [address, bp] : mBreakpoints)
        {
            (void)address;
            if(bp.user)
                result.push_back(bp.info);
        }
        return result;
    }
}
