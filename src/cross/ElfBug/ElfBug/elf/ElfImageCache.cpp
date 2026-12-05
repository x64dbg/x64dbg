#include <ElfBug/elf/ElfImageCache.h>
#include <ElfBug/process/ProcFs.h>
#include <ElfBug/process/TraceeMemory.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>

namespace ElfBug
{
    namespace
    {
        // O_NONBLOCK so a FIFO at a module's path can't hang the open.
        constexpr int kOpenFlags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY;
        constexpr uint64_t kMaxDebugLinkFileBytes = 256ull * 1024 * 1024;
        constexpr size_t kCrcChunkBytes = 64 * 1024;

        struct ScopedFd
        {
            int fd = -1;
            explicit ScopedFd(const int value = -1) : fd(value) {}
            ~ScopedFd() { reset(); }
            void reset(const int value = -1)
            {
                if(fd != -1)
                    close(fd);
                fd = value;
            }
            ScopedFd(const ScopedFd &) = delete;
            ScopedFd & operator=(const ScopedFd &) = delete;
        };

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

        constexpr std::array<uint32_t, 256> makeCrc32Table()
        {
            std::array<uint32_t, 256> table{};
            for(uint32_t i = 0; i < 256; ++i)
            {
                uint32_t c = i;
                for(int bit = 0; bit < 8; ++bit)
                    c = (c & 1u) != 0 ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                table[i] = c;
            }
            return table;
        }

        std::optional<uint32_t> computeFileCrc32(const int fd)
        {
            static constexpr auto kTable = makeCrc32Table();
            std::vector<uint8_t> buffer(kCrcChunkBytes);
            uint32_t crc = 0xFFFFFFFFu;
            uint64_t offset = 0;
            while(true)
            {
                if(offset > kMaxDebugLinkFileBytes)
                    return std::nullopt;
                const size_t remaining = static_cast<size_t>(kMaxDebugLinkFileBytes - offset) + 1;
                const size_t toRead = std::min(buffer.size(), remaining);
                const ssize_t n = pread(fd, buffer.data(), toRead, static_cast<off_t>(offset));
                if(n == -1 && errno == EINTR)
                    continue;
                if(n < 0)
                    return std::nullopt;
                if(n == 0)
                    break;
                offset += static_cast<uint64_t>(n);
                if(offset > kMaxDebugLinkFileBytes)
                    return std::nullopt;
                for(ssize_t i = 0; i < n; ++i)
                    crc = kTable[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8);
            }
            if(offset == 0)
                return std::nullopt;
            return ~crc;
        }

        std::string normalizeAbsDir(std::string path)
        {
            if(!path.starts_with('/'))
                return {};
            while(path.size() > 1 && path.back() == '/')
                path.pop_back();
            return path;
        }

        std::string joinPath(const std::string_view dir, const std::string_view rel)
        {
            std::string out(dir);
            if(out.empty() || out.back() != '/')
                out.push_back('/');
            out.append(rel);
            return out;
        }

        std::string envAbsPath(const char* name)
        {
            const char* value = std::getenv(name);
            if(!value || value[0] != '/')
                return {};
            return normalizeAbsDir(value);
        }

        // Standard debuginfod-client / XDG precedence: DEBUGINFOD_CACHE_PATH > XDG_CACHE_HOME > HOME/.cache.
        std::string resolveDebuginfodCacheDir()
        {
            if(std::string cache = envAbsPath("DEBUGINFOD_CACHE_PATH"); !cache.empty())
                return cache;
            if(const std::string xdg = envAbsPath("XDG_CACHE_HOME"); !xdg.empty())
                return joinPath(xdg, "debuginfod_client");
            if(const std::string home = envAbsPath("HOME"); !home.empty())
                return joinPath(home, ".cache/debuginfod_client");
            return {};
        }

        int openWithTraceeRoot(const pid_t pid, const std::string & path, const bool tryTraceeRoot)
        {
            if(tryTraceeRoot && pid > 0 && pid != getpid() && path.starts_with('/'))
            {
                const int fd = open((procfs::Path(pid, "root") + path).c_str(), kOpenFlags);
                if(fd != -1)
                    return fd;
                if(errno != ENOENT && errno != EACCES && errno != EPERM && errno != ENOTDIR && errno != ENAMETOOLONG)
                    return -1;
            }
            return open(path.c_str(), kOpenFlags);
        }

        ElfReader makeFdReader(const int fd)
        {
            return [fd](const uint64_t offset, void* buffer, const size_t size)
            {
                return readFully(fd, buffer, size, offset);
            };
        }

        template<typename ValidateFn>
        bool tryMergeDebugCandidate(const pid_t pid,
                                    const std::string & path,
                                    const bool tryTraceeRoot,
                                    const uint64_t maxFileBytes,
                                    const struct stat* mainStat,
                                    const ValidateFn & validate,
                                    ElfImage & image)
        {
            const ScopedFd fd(openWithTraceeRoot(pid, path, tryTraceeRoot));
            if(fd.fd == -1)
                return false;
            struct stat st = {};
            if(fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
                return false;
            if(maxFileBytes != 0 && static_cast<uint64_t>(st.st_size) > maxFileBytes)
                return false;
            if(mainStat && st.st_dev == mainStat->st_dev && st.st_ino == mainStat->st_ino)
                return false;
            const ElfReader debugRead = makeFdReader(fd.fd);
            return validate(fd.fd, debugRead) && image.MergeSeparateDebugSymbols(debugRead);
        }

        bool loadSeparateDebugInfo(const pid_t pid,
                                   const ImageRequest & request,
                                   const std::string & debugRoot,
                                   const std::string & debuginfodCacheDir,
                                   const struct stat* mainStat,
                                   ElfImage & image)
        {
            // 1. Build-ID lookup: /usr/lib/debug/.build-id/<xx>/<rest>.debug and local debuginfod cache.
            const std::string & buildId = image.BuildId();
            if(buildId.size() >= 4)
            {
                auto matchBuildId = [&](const int, const ElfReader & debugRead)
                {
                    return ElfImage::ReadBuildId(debugRead) == buildId;
                };
                if(!debugRoot.empty())
                {
                    const std::string rel = ".build-id/" + buildId.substr(0, 2) + "/" + buildId.substr(2) + ".debug";
                    if(tryMergeDebugCandidate(pid, joinPath(debugRoot, rel), true, 0, mainStat, matchBuildId, image))
                        return true;
                }
                if(!debuginfodCacheDir.empty())
                {
                    const std::string rel = buildId + "/debuginfo";
                    if(tryMergeDebugCandidate(pid, joinPath(debuginfodCacheDir, rel), false, 0, mainStat, matchBuildId, image))
                        return true;
                }
            }

            // 2. .gnu_debuglink lookup: <dir>/<name>, <dir>/.debug/<name>, /usr/lib/debug<dir>/<name>.
            if(image.DebugLink().has_value() && request.path.starts_with('/') && request.path.back() != '/')
            {
                const ElfDebugLink & link = *image.DebugLink();
                const size_t slash = request.path.find_last_of('/');
                const std::string_view dir = slash == 0
                                             ? std::string_view("/")
                                             : std::string_view(request.path.data(), slash);
                auto matchDebugLink = [&](const int fd, const ElfReader & debugRead)
                {
                    if(!image.IsCompatibleDebugElf(debugRead))
                        return false;
                    if(!buildId.empty())
                    {
                        const std::string candId = ElfImage::ReadBuildId(debugRead);
                        if(!candId.empty() && candId != buildId)
                            return false;
                    }
                    const auto crc = computeFileCrc32(fd);
                    return crc.has_value() && *crc == link.crc32;
                };

                if(tryMergeDebugCandidate(pid, joinPath(dir, link.filename), true, kMaxDebugLinkFileBytes, mainStat, matchDebugLink, image))
                    return true;
                if(tryMergeDebugCandidate(pid, joinPath(dir, ".debug/" + link.filename), true, kMaxDebugLinkFileBytes, mainStat, matchDebugLink, image))
                    return true;
                if(!debugRoot.empty())
                {
                    const std::string_view relDir = dir.size() > 1 ? dir.substr(1) : std::string_view{};
                    const std::string dbgDir = relDir.empty() ? debugRoot : joinPath(debugRoot, relDir);
                    if(tryMergeDebugCandidate(pid, joinPath(dbgDir, link.filename), true, kMaxDebugLinkFileBytes, mainStat, matchDebugLink, image))
                        return true;
                }
            }

            return false;
        }

        std::optional<ElfImage> parseFile(const int fd, struct stat & outStat)
        {
            if(fstat(fd, &outStat) != 0 || !S_ISREG(outStat.st_mode))
                return std::nullopt;
            return ElfImage::Parse(makeFdReader(fd), ElfImage::Parts::HeadersSectionsAndSymbols);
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

        // Verify a path-opened disk file against the live mapped image so a same-layout replacement
        // (matching ELF/program headers but different build-id or inode) falls back to tracee memory.
        bool diskMatchesLiveMapping(const pid_t pid,
                                    const ImageRequest & request,
                                    const ElfImage & diskImage,
                                    const struct stat & diskStat)
        {
            if(!request.headers || request.start == 0 || request.end <= request.start)
                return true;

            const uint64_t bias = request.bias != 0 ? request.bias : request.headers->LoadBias(request.start, 0).value_or(0);
            const std::string liveBuildId = ElfImage::ReadBuildIdFromTraceeMemory(pid, bias, *request.headers);
            const std::string & diskBuildId = diskImage.BuildId();
            if(!liveBuildId.empty() || !diskBuildId.empty())
                return !liveBuildId.empty() && liveBuildId == diskBuildId;

            return request.file.Known() && diskStat.st_ino == request.file.ino;
        }

        ResolvedImage openImage(const pid_t pid,
                                const ImageRequest & request,
                                const std::string & debugRoot,
                                const std::string & debuginfodCacheDir,
                                bool & mapFilesDenied)
        {
            ResolvedImage result;
            result.file = request.file;
            ScopedFd fd;
            if(!mapFilesDenied)
            {
                char name[64];
                std::snprintf(name, sizeof(name), "map_files/%" PRIx64 "-%" PRIx64, request.start, request.end);
                fd.reset(open(procfs::Path(pid, name).c_str(), kOpenFlags));
                if(fd.fd == -1)
                    mapFilesDenied = errno == EPERM;
                else if(holdsInode(fd.fd, request.file))
                    result.exact = true;
                else
                    fd.reset();
            }
            if(fd.fd == -1 && request.mainProgram)
                fd.reset(open(procfs::Path(pid, "exe").c_str(), kOpenFlags));
            if(fd.fd == -1 && request.path.starts_with('/'))
                fd.reset(openWithTraceeRoot(pid, request.path, true));

            std::optional<ElfImage> parsed;
            struct stat mainStat = {};
            bool hasMainStat = false;
            if(fd.fd != -1)
            {
                parsed = parseFile(fd.fd, mainStat);
                hasMainStat = parsed.has_value();
                fd.reset();
            }
            // Fall back to reading PT_DYNAMIC symbols and PT_NOTE build-id from tracee memory for unopenable/deleted/replaced modules.
            const bool usableDiskImage = parsed && (!request.headers || result.exact ||
                                                    (matches(*parsed, request) &&
                                                        diskMatchesLiveMapping(pid, request, *parsed, mainStat)));
            bool fromTraceeMemory = false;
            if(!usableDiskImage)
            {
                parsed.reset();
                hasMainStat = false;
                result.exact = false;
                if(request.headers && request.start != 0 && request.end > request.start)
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
                            parsed = std::move(*memImage);
                            result.exact = true;
                            fromTraceeMemory = true;
                        }
                    }
                }
            }
            if(parsed && !parsed->HasSymtab() && (!parsed->BuildId().empty() || parsed->DebugLink().has_value()))
                loadSeparateDebugInfo(pid, request, debugRoot, debuginfodCacheDir, hasMainStat ? &mainStat : nullptr, *parsed);
            if(fromTraceeMemory && parsed && parsed->Symbols().Empty())
            {
                parsed.reset();
                result.exact = false;
            }
            if(parsed)
                result.image = std::make_shared<const ElfImage>(std::move(*parsed));
            return result;
        }
    }

    ElfImageCache::ElfImageCache(std::string debugRoot)
        : mDebugRoot(normalizeAbsDir(std::move(debugRoot))),
          mDebuginfodCacheDir(resolveDebuginfodCacheDir())
    {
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
            ResolvedImage image = openImage(pid, request, mDebugRoot, mDebuginfodCacheDir, mapFilesDenied);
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
