#pragma once

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include "lz4.h"
#include "lz4file.h"

namespace Lz4FileMemory
{
    constexpr uint32_t LegacyMagicNumber = 0x184C2102u;
    constexpr size_t BlockSize = 8u * 1024u * 1024u;

    inline bool readAll(HANDLE hFile, void* buffer, size_t size)
    {
        auto* target = static_cast<char*>(buffer);
        while(size)
        {
            const DWORD chunk = DWORD(std::min<size_t>(size, 1u << 20));
            DWORD read = 0;
            if(!::ReadFile(hFile, target, chunk, &read, nullptr) || read != chunk)
                return false;
            target += chunk;
            size -= chunk;
        }
        return true;
    }

    inline bool writeAll(HANDLE hFile, const void* buffer, size_t size)
    {
        auto* source = static_cast<const char*>(buffer);
        while(size)
        {
            const DWORD chunk = DWORD(std::min<size_t>(size, 1u << 20));
            DWORD written = 0;
            if(!::WriteFile(hFile, source, chunk, &written, nullptr) || written != chunk)
                return false;
            source += chunk;
            size -= chunk;
        }
        return true;
    }

    /**
    \brief Reads a database file into memory, decompressing it when it is an LZ4 legacy stream.
    \param pathW Path of the file to read.
    \param data Receives the file content (decompressed if LZ4 legacy format).
    \return LZ4_SUCCESS if decompressed, LZ4_INVALID_ARCHIVE if plain data, or an error status.
    */
    inline LZ4_STATUS ReadIntoMemory(const wchar_t* pathW, std::vector<char> & data)
    {
        data.clear();
        auto hFile = CreateFileW(pathW, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if(hFile == INVALID_HANDLE_VALUE)
            return LZ4_FAILED_OPEN_INPUT;

        LARGE_INTEGER fileSize = {};
        if(!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < 0 || uint64_t(fileSize.QuadPart) > SIZE_MAX)
        {
            const DWORD err = GetLastError();
            CloseHandle(hFile);
            SetLastError(err);
            return LZ4_FAILED_OPEN_INPUT;
        }
        const auto size = size_t(fileSize.QuadPart);
        if(size == 0)
        {
            CloseHandle(hFile);
            return LZ4_INVALID_ARCHIVE;
        }

        std::vector<char> file(size);
        const bool readOk = readAll(hFile, file.data(), file.size());
        const DWORD readErr = readOk ? ERROR_SUCCESS : GetLastError();
        CloseHandle(hFile);
        if(!readOk)
        {
            SetLastError(readErr);
            return LZ4_FAILED_OPEN_INPUT;
        }

        uint32_t magic = 0;
        if(size < sizeof(magic))
        {
            data = std::move(file);
            return LZ4_INVALID_ARCHIVE;
        }
        memcpy(&magic, file.data(), sizeof(magic));
        if(magic != LegacyMagicNumber)
        {
            data = std::move(file);
            return LZ4_INVALID_ARCHIVE;
        }

        struct Block
        {
            size_t offset;
            size_t payload;
        };

        const uint32_t maxCompressedSize = uint32_t(LZ4_compressBound(int(BlockSize)));
        std::vector<Block> blocks;
        size_t pos = sizeof(magic);
        while(pos + sizeof(uint32_t) <= file.size())
        {
            uint32_t blockSize = 0;
            memcpy(&blockSize, file.data() + pos, sizeof(blockSize));
            pos += sizeof(blockSize);
            if(blockSize == 0)
            {
                if(pos != file.size())
                    return LZ4_CORRUPTED_ARCHIVE;
                break;
            }
            if(blockSize > maxCompressedSize || blockSize > uint32_t(INT_MAX) || pos + blockSize > file.size())
                return LZ4_CORRUPTED_ARCHIVE;
            blocks.push_back({ pos, size_t(blockSize) });
            pos += blockSize;
        }
        if(blocks.empty() || pos != file.size())
            return LZ4_CORRUPTED_ARCHIVE;

        if(blocks.size() == 1)
        {
            data.resize(BlockSize);
            const int produced = LZ4_decompress_safe(file.data() + blocks[0].offset, data.data(),
                                 int(blocks[0].payload), int(BlockSize));
            if(produced <= 0)
            {
                data.clear();
                return LZ4_CORRUPTED_ARCHIVE;
            }
            data.resize(size_t(produced));
            return LZ4_SUCCESS;
        }

        std::vector<std::vector<char>> decoded(blocks.size());
        std::atomic<bool> ok(true);
        std::atomic<size_t> next(0);
        unsigned threads = std::thread::hardware_concurrency();
        if(threads == 0)
            threads = 1;
        threads = unsigned(std::min<size_t>(threads, blocks.size()));

        auto worker = [&]()
        {
            for(;;)
            {
                const size_t index = next.fetch_add(1, std::memory_order_relaxed);
                if(index >= blocks.size() || !ok.load(std::memory_order_relaxed))
                    return;
                decoded[index].resize(BlockSize);
                const int produced = LZ4_decompress_safe(file.data() + blocks[index].offset, decoded[index].data(),
                                     int(blocks[index].payload), int(BlockSize));
                if(produced <= 0)
                {
                    ok.store(false, std::memory_order_relaxed);
                    return;
                }
                decoded[index].resize(size_t(produced));
            }
        };

        std::vector<std::thread> pool;
        pool.reserve(threads);
        for(unsigned i = 0; i < threads; i++)
            pool.emplace_back(worker);
        for(auto & thread : pool)
            thread.join();

        if(!ok.load())
            return LZ4_CORRUPTED_ARCHIVE;

        size_t totalSize = 0;
        for(const auto & part : decoded)
            totalSize += part.size();
        data.resize(totalSize);
        size_t outPos = 0;
        for(auto & part : decoded)
        {
            memcpy(data.data() + outPos, part.data(), part.size());
            outPos += part.size();
            part.clear();
            part.shrink_to_fit();
        }
        return LZ4_SUCCESS;
    }

    /**
    \brief Streams raw bytes directly into a legacy LZ4 file without writing an uncompressed copy to disk.
    */
    class StreamWriter
    {
    public:
        explicit StreamWriter(HANDLE hFile)
            : mFile(hFile)
        {
            mBlock.reserve(BlockSize);
        }

        ~StreamWriter()
        {
            if(mFile != INVALID_HANDLE_VALUE)
                CloseHandle(mFile);
        }

        StreamWriter(const StreamWriter &) = delete;
        StreamWriter & operator=(const StreamWriter &) = delete;

        bool Write(const void* buffer, size_t size)
        {
            if(mFailed)
                return false;
            auto source = static_cast<const char*>(buffer);
            while(size)
            {
                const size_t space = BlockSize - mBlock.size();
                const size_t chunk = std::min(size, space);
                mBlock.insert(mBlock.end(), source, source + chunk);
                source += chunk;
                size -= chunk;
                if(mBlock.size() == BlockSize && !flushBlock())
                    return false;
            }
            return true;
        }

        bool Finish()
        {
            if(mFailed)
                return false;
            if(!mBlock.empty() && !flushBlock())
                return false;
            return true;
        }

    private:
        bool flushBlock()
        {
            if(!mHeaderWritten)
            {
                const uint32_t magic = LegacyMagicNumber;
                if(!writeAll(mFile, &magic, sizeof(magic)))
                {
                    mFailed = true;
                    return false;
                }
                mHeaderWritten = true;
            }

            const int inputSize = int(mBlock.size());
            const int maxPacked = LZ4_compressBound(inputSize);
            if(maxPacked <= 0)
            {
                mFailed = true;
                return false;
            }
            mPacked.resize(size_t(maxPacked));
            const int packedSize = LZ4_compress(mBlock.data(), mPacked.data(), inputSize);
            if(packedSize <= 0)
            {
                mFailed = true;
                return false;
            }
            const uint32_t blockHeader = uint32_t(packedSize);
            if(!writeAll(mFile, &blockHeader, sizeof(blockHeader)) || !writeAll(mFile, mPacked.data(), size_t(packedSize)))
            {
                mFailed = true;
                return false;
            }
            mBlock.clear();
            return true;
        }

        HANDLE mFile;
        std::vector<char> mBlock;
        std::vector<char> mPacked;
        bool mHeaderWritten = false;
        bool mFailed = false;
    };
}
