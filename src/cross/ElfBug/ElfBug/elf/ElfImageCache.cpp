#include <ElfBug/elf/ElfImageCache.h>
#include <ElfBug/process/ProcFs.h>
#include <ElfBug/process/TraceeMemory.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <utility>

namespace ElfBug
{
    namespace
    {
        bool readFully(const int fd, void* buffer, const size_t size, const uint64_t offset)
        {
            if(offset > static_cast<uint64_t>(INT64_MAX) || size > static_cast<uint64_t>(INT64_MAX) - offset)
                return false;
            auto* out = static_cast<char*>(buffer);
            size_t done = 0;
            while(done < size)
            {
                const ssize_t n = pread(fd, out + done, size - done, static_cast<off_t>(offset + done));
                if(n == -1 && errno == EINTR)
                    continue;
                if(n <= 0)
                    return false;
                done += static_cast<size_t>(n);
            }
            return true;
        }

        // O_NONBLOCK so a FIFO at a module's path can't hang the open.
        constexpr int kOpenFlags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY;

        std::shared_ptr<const ElfImage> parseFile(const int fd)
        {
            struct stat info = {};
            if(fstat(fd, &info) != 0 || !S_ISREG(info.st_mode))
                return nullptr;
            const ElfReader read = [fd](const uint64_t offset, void* buffer, const size_t size)
            {
                return readFully(fd, buffer, size, offset);
            };
            auto image = ElfImage::Parse(read, ElfImage::Parts::HeadersSectionsAndSymbols);
            return image ? std::make_shared<const ElfImage>(std::move(*image)) : nullptr;
        }

        bool holdsInode(const int fd, const ImageId & file)
        {
            struct stat info = {};
            return fstat(fd, &info) == 0 && info.st_ino == file.ino;
        }

        bool matches(const ElfImage & image, const ImageRequest & request)
        {
            return request.headers && image.SameHeaders(*request.headers);
        }

        ResolvedImage openImage(const pid_t pid, const ImageRequest & request, bool & mapFilesDenied)
        {
            ResolvedImage result;
            result.file = request.file;
            int fd = -1;
            if(!mapFilesDenied)
            {
                char name[64];
                std::snprintf(name, sizeof(name), "map_files/%" PRIx64 "-%" PRIx64, request.start, request.end);
                fd = open(procfs::Path(pid, name).c_str(), kOpenFlags);
                if(fd == -1)
                    mapFilesDenied = errno == EPERM;
                else if(holdsInode(fd, request.file))
                    result.exact = true;
                else
                {
                    close(fd);
                    fd = -1;
                }
            }
            if(fd == -1 && request.mainProgram)
                fd = open(procfs::Path(pid, "exe").c_str(), kOpenFlags);
            if(fd == -1 && request.path.starts_with('/'))
            {
                // Paths in maps are relative to the tracee's root, which differs inside a container or chroot.
                fd = open((procfs::Path(pid, "root") + request.path).c_str(), kOpenFlags);
                if(fd == -1 && errno == ENOENT)
                    fd = open(request.path.c_str(), kOpenFlags);
            }
            if(fd != -1)
            {
                result.image = parseFile(fd);
                close(fd);
            }
            // Fall back to reading PT_DYNAMIC symbols from tracee memory for unopenable/deleted/replaced modules.
            const bool usableDiskImage = result.image && (!request.headers || result.exact || matches(*result.image, request));
            if(!usableDiskImage)
            {
                result.image.reset();
                result.exact = false;
                if(request.headers && request.headers->HasDynamic() && request.start != 0 && request.end > request.start)
                {
                    const uint64_t mappedSize = request.end - request.start;
                    auto liveHeaderRead = [pid, start = request.start, mappedSize](const uint64_t offset, void* buffer, const size_t size)
                    {
                        if(offset > mappedSize || size > mappedSize - offset)
                            return false;
                        return ReadTraceeMemory(pid, start + offset, buffer, size) == static_cast<ssize_t>(size);
                    };
                    const auto live = ElfImage::Parse(liveHeaderRead, ElfImage::Parts::Headers);
                    if(live && live->SameHeaders(*request.headers))
                    {
                        if(auto memImage = ElfImage::ParseFromTraceeMemory(pid, request.bias, *request.headers))
                        {
                            result.image = std::make_shared<const ElfImage>(std::move(*memImage));
                            result.exact = true;
                        }
                    }
                }
            }
            return result;
        }
    }

    std::vector<ResolvedImage> ElfImageCache::Load(const pid_t pid, const uint64_t generation, const std::vector<ImageRequest> & requests)
    {
        std::vector<ResolvedImage> results;
        results.reserve(requests.size());
        for(const auto & request : requests)
        {
            std::unique_lock lock(mMutex);
            if(generation != mGeneration)
                return {};
            const auto found = mImages.find(request.file);
            if(found != mImages.end() && matches(*found->second.image, request))
            {
                results.push_back(found->second);
                continue;
            }
            bool mapFilesDenied = mMapFilesDenied;
            lock.unlock();
            ResolvedImage image = openImage(pid, request, mapFilesDenied);
            lock.lock();
            if(generation != mGeneration)
                return {};
            mMapFilesDenied |= mapFilesDenied;
            if(image.image && matches(*image.image, request))
                mImages.insert_or_assign(request.file, image);
            results.push_back(std::move(image));
        }
        return results;
    }

    void ElfImageCache::Clear()
    {
        std::lock_guard lock(mMutex);
        mImages.clear();
        mMapFilesDenied = false;
        ++mGeneration;
    }

    uint64_t ElfImageCache::Generation() const
    {
        std::lock_guard lock(mMutex);
        return mGeneration;
    }
}
