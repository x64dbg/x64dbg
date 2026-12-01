#include <ElfBug/process/Process.h>
#include <sys/uio.h>
#include <cstring>
#include <shared_mutex>
#include <vector>

namespace ElfBug
{
    bool Process::MemRead(const uint64_t address, void* buffer, const size_t size, size_t* bytesRead) const
    {
        size_t read = 0;
        bool complete = false;
        {
            std::shared_lock lock(mBreakpointMutex);
            complete = MemReadRaw(address, buffer, size, &read);
            unpatchBreakpointBytesLocked(address, buffer, read);
        }

        if(bytesRead)
            *bytesRead = read;
        return complete;
    }

    bool Process::MemReadRaw(const uint64_t address, void* buffer, const size_t size, size_t* bytesRead) const
    {
        if(!buffer || !size)
            return false;

        ssize_t result = ReadTraceeVm(pid, address, buffer, size);
        if(result == -1)
            result = memPread(buffer, size, static_cast<off_t>(address));
        const size_t done = result == -1 ? 0 : static_cast<size_t>(result);
        if(bytesRead)
            *bytesRead = done;
        std::memset(static_cast<char*>(buffer) + done, 0, size - done);
        return done == size;
    }

    void Process::unpatchBreakpointBytesLocked(const uint64_t address, void* buffer, const size_t size) const
    {
        if(!buffer || !size)
            return;

        auto* bytes = static_cast<uint8_t*>(buffer);
        for(auto it = mBreakpoints.lower_bound(address); it != mBreakpoints.end() && it->first - address < size; ++it)
        {
            if(it->second.info.armed)
                bytes[it->first - address] = it->second.info.savedByte;
        }
    }

    // A write over an armed breakpoint keeps the trap; the new byte becomes the restore byte.
    bool Process::MemWrite(const uint64_t address, const void* buffer, const size_t size, size_t* bytesWritten)
    {
        if(!buffer || !size)
            return false;

        std::unique_lock lock(mBreakpointMutex);
        const auto first = mBreakpoints.lower_bound(address);
        const auto inRange = [&](const SoftwareBreakpointMap::iterator & it, const size_t limit)
        {
            return it != mBreakpoints.end() && it->first - address < limit;
        };
        if(!inRange(first, size))
            return MemWriteRaw(address, buffer, size, bytesWritten);

        std::vector<uint8_t> patched(size);
        std::memcpy(patched.data(), buffer, size);
        for(auto it = first; inRange(it, size); ++it)
        {
            if(it->second.info.armed)
                patched[it->first - address] = kInt3;
        }

        size_t written = 0;
        const bool complete = MemWriteRaw(address, patched.data(), size, &written);

        for(auto it = first; inRange(it, written); ++it)
            it->second.info.savedByte = static_cast<const uint8_t*>(buffer)[it->first - address];

        if(bytesWritten)
            *bytesWritten = written;
        return complete;
    }

    bool Process::MemWriteRaw(const uint64_t address, const void* buffer, const size_t size, size_t* bytesWritten)
    {
        if(!buffer || !size)
            return false;

        iovec local{};
        local.iov_base = const_cast<void*>(buffer);
        local.iov_len = size;

        iovec remote{};
        remote.iov_base = reinterpret_cast<void*>(address);
        remote.iov_len = size;

        ssize_t result = process_vm_writev(pid, &local, 1, &remote, 1, 0);
        if(result == -1)
        {
            result = memPwrite(buffer, size, static_cast<off_t>(address));
            if(result == -1)
                return false;
        }

        if(bytesWritten)
            *bytesWritten = static_cast<size_t>(result);
        return static_cast<size_t>(result) == size;
    }

    bool Process::MemIsValidPtr(const uint64_t address) const
    {
        uint8_t byte = 0;
        return MemRead(address, &byte, 1);
    }
}
