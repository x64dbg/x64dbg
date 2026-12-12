#include <ElfBug/process/Process.h>
#include <limits>

namespace ElfBug
{
    bool Process::pokeByte(const uint64_t address, const uint8_t byte)
    {
        return MemWriteRaw(address, &byte, 1);
    }

    bool Process::armByteLocked(const uint64_t address, SoftwareBreakpoint & bp, const bool armNow)
    {
        if(bp.info.armed)
            return true;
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
        return true;
    }

    bool Process::SetBreakpoint(const uint64_t address, const bool armNow)
    {
        std::unique_lock lock(mBreakpointMutex);
        return setBreakpointLocked(address, false, armNow) != nullptr;
    }

    bool Process::SetInternalBreakpoint(const uint64_t address, const bool armNow)
    {
        std::unique_lock lock(mBreakpointMutex);
        return setBreakpointLocked(address, true, armNow) != nullptr;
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
            if(!armByteLocked(address, bp, armNow))
                return false;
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

    SoftwareBreakpoint* Process::setBreakpointLocked(const uint64_t address, const bool internal, const bool armNow)
    {
        if(const auto it = mBreakpoints.find(address); it != mBreakpoints.end())
        {
            SoftwareBreakpoint & bp = it->second;
            if(internal)
            {
                if(!armByteLocked(address, bp, armNow))
                    return nullptr;
                ++bp.internalRefs;
                return &bp;
            }

            if(bp.user)
                return nullptr;

            if(!armByteLocked(address, bp, armNow))
                return nullptr;
            bp.user = true;
            bp.info.enabled = true;
            bp.info.hitCount = 0;
            return &bp;
        }

        SoftwareBreakpoint bp;
        bp.info.address = address;
        bp.info.type = BreakpointType::Software;
        bp.info.enabled = !internal;
        bp.user = !internal;
        bp.internalRefs = internal ? 1u : 0u;
        if(!armByteLocked(address, bp, armNow))
            return nullptr;
        return &mBreakpoints.emplace(address, bp).first->second;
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
            bp.info.hitCount = 0;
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
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || !it->second.info.armed)
            return false;

        if(!pokeByte(address, it->second.info.savedByte))
            return false;

        it->second.info.armed = false;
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
        return armByteLocked(address, it->second, true);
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
            if(bp.info.enabled && !armByteLocked(it->first, bp, true))
                bp.info.enabled = false;
            ++it;
        }
    }

    void Process::ForgetBreakpointsAfterExec()
    {
        std::unique_lock lock(mBreakpointMutex);
        mBreakpoints.clear();
    }

    bool Process::TakeBreakpointDispatch(const uint64_t address, BreakpointInfo & info)
    {
        std::unique_lock lock(mBreakpointMutex);
        const auto it = mBreakpoints.find(address);
        if(it == mBreakpoints.end() || !it->second.user || !it->second.info.enabled)
            return false;

        if(it->second.info.hitCount < std::numeric_limits<uint32_t>::max())
            ++it->second.info.hitCount;
        info = it->second.info;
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
