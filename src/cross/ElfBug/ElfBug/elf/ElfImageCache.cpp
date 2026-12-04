#include <ElfBug/elf/ElfImageCache.h>
#include <ElfBug/process/ProcFs.h>
#include <ElfBug/process/TraceeMemory.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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

#if defined(__linux__) && defined(SYS_openat2) && __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#define ELFBUG_HAVE_OPENAT2 1
#else
#define ELFBUG_HAVE_OPENAT2 0
#endif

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

        bool isTraceeRootDistinct(const pid_t pid)
        {
            if(pid <= 0 || pid == getpid())
                return false;
            struct stat traceeRoot = {};
            struct stat hostRoot = {};
            if(stat(procfs::Path(pid, "root").c_str(), &traceeRoot) != 0 || stat("/", &hostRoot) != 0)
                return false;
            if(traceeRoot.st_dev != hostRoot.st_dev || traceeRoot.st_ino != hostRoot.st_ino)
                return true;
            struct stat traceeMnt = {};
            struct stat hostMnt = {};
            if(stat(procfs::Path(pid, "ns/mnt").c_str(), &traceeMnt) == 0 &&
                    stat("/proc/self/ns/mnt", &hostMnt) == 0 &&
                    (traceeMnt.st_dev != hostMnt.st_dev || traceeMnt.st_ino != hostMnt.st_ino))
                return true;
            return false;
        }

        int openInTraceeRoot(const pid_t pid, const std::string & path)
        {
            if(pid <= 0 || !path.starts_with('/'))
                return -1;
#if ELFBUG_HAVE_OPENAT2
            const ScopedFd rootFd(open(procfs::Path(pid, "root").c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
            if(rootFd.fd != -1)
            {
                const char* rel = path.c_str();
                while(*rel == '/')
                    ++rel;
                if(*rel == '\0')
                    return -1;
                struct open_how how {};
                how.flags = static_cast<uint64_t>(kOpenFlags);
                how.resolve = RESOLVE_IN_ROOT;
                const long fd = syscall(SYS_openat2, rootFd.fd, rel, &how, sizeof(how));
                if(fd >= 0)
                    return static_cast<int>(fd);
                if(errno != ENOSYS && errno != EPERM)
                    return -1;
            }
#endif
            return open((procfs::Path(pid, "root") + path).c_str(), kOpenFlags);
        }

        struct DebugCandidate
        {
            std::string path;
            bool inTraceeRoot = false;
        };

        void addCandidate(std::vector<DebugCandidate> & out, const std::string & path,
                          const bool tryTraceeRoot, const bool distinctRoot)
        {
            auto pushUnique = [&](const bool inRoot)
            {
                const bool duplicate = std::any_of(out.begin(), out.end(), [&](const DebugCandidate & item)
                {
                    return item.path == path && item.inTraceeRoot == inRoot;
                });
                if(!duplicate)
                    out.push_back({path, inRoot});
            };
            if(tryTraceeRoot && distinctRoot)
                pushUnique(true);
            pushUnique(false);
        }

        int openCandidateFd(const pid_t pid, const DebugCandidate & candidate)
        {
            if(candidate.inTraceeRoot)
                return openInTraceeRoot(pid, candidate.path);
            return open(candidate.path.c_str(), kOpenFlags);
        }

        bool isSameFileStat(const struct stat & a, const struct stat* b)
        {
            return b != nullptr && a.st_dev == b->st_dev && a.st_ino == b->st_ino;
        }

        ElfReader makeFdReader(const int fd)
        {
            return [fd](const uint64_t offset, void* buffer, const size_t size)
            {
                return readFully(fd, buffer, size, offset);
            };
        }

        bool loadSeparateDebugInfo(const pid_t pid,
                                   const ImageRequest & request,
                                   const std::string & debugRoot,
                                   const std::string & debuginfodCacheDir,
                                   const struct stat* mainStat,
                                   ElfImage & image)
        {
            const bool distinctRoot = isTraceeRootDistinct(pid);

            // 1. Build-ID lookup: /usr/lib/debug/.build-id/<xx>/<rest>.debug and local debuginfod cache.
            const std::string & buildId = image.BuildId();
            if(buildId.size() >= 4)
            {
                std::vector<DebugCandidate> candidates;
                if(!debugRoot.empty())
                {
                    const std::string_view prefix(buildId.data(), 2);
                    const std::string rest = buildId.substr(2) + ".debug";
                    addCandidate(candidates, joinPath(joinPath(joinPath(debugRoot, ".build-id"), prefix), rest), true, distinctRoot);
                }
                if(!debuginfodCacheDir.empty())
                    addCandidate(candidates, joinPath(joinPath(debuginfodCacheDir, buildId), "debuginfo"), false, distinctRoot);

                for(const auto & candidate : candidates)
                {
                    const ScopedFd fd(openCandidateFd(pid, candidate));
                    if(fd.fd == -1)
                        continue;
                    struct stat st = {};
                    if(fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || isSameFileStat(st, mainStat))
                        continue;
                    const ElfReader debugRead = makeFdReader(fd.fd);
                    if(ElfImage::ReadBuildId(debugRead) != buildId)
                        continue;
                    if(image.MergeSeparateDebugSymbols(debugRead))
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

                std::vector<DebugCandidate> candidates;
                addCandidate(candidates, joinPath(dir, link.filename), true, distinctRoot);
                addCandidate(candidates, joinPath(joinPath(dir, ".debug"), link.filename), true, distinctRoot);
                if(!debugRoot.empty())
                {
                    const std::string_view relDir = dir.size() > 1 ? dir.substr(1) : std::string_view{};
                    const std::string dbgDir = relDir.empty() ? debugRoot : joinPath(debugRoot, relDir);
                    addCandidate(candidates, joinPath(dbgDir, link.filename), true, distinctRoot);
                }

                for(const auto & candidate : candidates)
                {
                    const ScopedFd fd(openCandidateFd(pid, candidate));
                    if(fd.fd == -1)
                        continue;
                    struct stat st = {};
                    if(fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
                            static_cast<uint64_t>(st.st_size) > kMaxDebugLinkFileBytes ||
                            isSameFileStat(st, mainStat))
                        continue;
                    const ElfReader debugRead = makeFdReader(fd.fd);
                    if(!image.IsCompatibleDebugElf(debugRead))
                        continue;
                    if(!buildId.empty())
                    {
                        const std::string candId = ElfImage::ReadBuildId(debugRead);
                        if(!candId.empty() && candId != buildId)
                            continue;
                    }
                    const auto crc = computeFileCrc32(fd.fd);
                    if(!crc || *crc != link.crc32)
                        continue;
                    if(image.MergeSeparateDebugSymbols(debugRead))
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
            {
                // Paths in maps are relative to the tracee's root, which differs inside a container or chroot.
                fd.reset(open((procfs::Path(pid, "root") + request.path).c_str(), kOpenFlags));
                if(fd.fd == -1 && (errno == ENOENT || errno == ENAMETOOLONG))
                    fd.reset(open(request.path.c_str(), kOpenFlags));
            }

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
            const bool usableDiskImage = parsed && (!request.headers || result.exact || matches(*parsed, request));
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
