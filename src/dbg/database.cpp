/**
@file database.cpp

@brief Implements runtime database saving and loading.
*/

#include "lz4/lz4.h"
#include "lz4/lz4file.h"
#include "handle.h"
#include "console.h"
#include "breakpoint.h"
#include "patches.h"
#include "comment.h"
#include "label.h"
#include "bookmark.h"
#include "function.h"
#include "loop.h"
#include "watch.h"
#include "commandline.h"
#include "database.h"
#include "threading.h"
#include "filehelper.h"
#include "xrefs.h"
#include "TraceRecord.h"
#include "encodemap.h"
#include "plugin_loader.h"
#include "argument.h"
#include "filemap.h"
#include "debugger.h"
#include "stringformat.h"
#include "addresscolor.h"

/**
\brief Directory where program databases are stored (usually in \db). UTF-8 encoding.
*/
char dbbasepath[deflen];

/**
\brief The hash of the debuggee stored in the database
*/
duint dbhash = 0;

/**
\brief Path of the current program database. UTF-8 encoding.
*/
char dbpath[deflen];

static bool dbWriteExact(HANDLE hFile, const void* buffer, DWORD size)
{
    const auto* ptr = (const char*)buffer;
    while(size > 0)
    {
        DWORD written = 0;
        if(!WriteFile(hFile, ptr, size, &written, nullptr))
            return false;
        if(written == 0)
        {
            SetLastError(ERROR_WRITE_FAULT);
            return false;
        }
        ptr += written;
        size -= written;
    }
    return true;
}

static bool dbCompressFileW(const wchar_t* inputPath, const wchar_t* outputPath, DWORD* lastError)
{
    constexpr DWORD chunkSize = 8 << 20;
    constexpr uint32_t archiveMagic = 0x184C2102;

    Handle hInput = CreateFileW(inputPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if(!hInput)
    {
        *lastError = GetLastError();
        return false;
    }

    Handle hOutput = CreateFileW(outputPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if(!hOutput)
    {
        *lastError = GetLastError();
        return false;
    }

    std::vector<char> inBuff(chunkSize);
    std::vector<char> outBuff(size_t(LZ4_compressBound(chunkSize)) + 4);

    if(!dbWriteExact(hOutput, &archiveMagic, sizeof(archiveMagic)))
    {
        *lastError = GetLastError();
        return false;
    }

    for(;;)
    {
        DWORD inSize = 0;
        if(!ReadFile(hInput, inBuff.data(), chunkSize, &inSize, nullptr))
        {
            *lastError = GetLastError();
            return false;
        }
        if(inSize == 0)
            break;

        int outSize = LZ4_compress(inBuff.data(), outBuff.data() + 4, int(inSize));
        if(outSize <= 0)
        {
            *lastError = ERROR_WRITE_FAULT;
            return false;
        }

        uint32_t blockSize = uint32_t(outSize);
        memcpy(outBuff.data(), &blockSize, sizeof(blockSize));
        if(!dbWriteExact(hOutput, outBuff.data(), DWORD(outSize) + 4))
        {
            *lastError = GetLastError();
            return false;
        }
    }

    return true;
}

void DbSave(DbLoadSaveType saveType, const char* dbfile, bool disablecompression)
{
    EXCLUSIVE_ACQUIRE(LockDatabase);

    auto file = dbfile ? dbfile : dbpath;
    auto filename = strrchr(file, '\\');
    auto cmdlinepath = filename ? StringUtils::sprintf("%s%s.cmdline", dbbasepath, filename) : file + String(".cmdline");
    dprintf(QT_TRANSLATE_NOOP("DBG", "Saving database to %s "), file);
    DWORD ticks = GetTickCount();
    JSON root = json_object();

    // Save only command line
    if(saveType == DbLoadSaveType::CommandLine || saveType == DbLoadSaveType::All)
    {
        CmdLineCacheSave(root, cmdlinepath);
    }

    if(saveType == DbLoadSaveType::DebugData || saveType == DbLoadSaveType::All)
    {
        AddressColorCacheSave(root);
        CommentCacheSave(root);
        LabelCacheSave(root);
        BookmarkCacheSave(root);
        FunctionCacheSave(root);
        ArgumentCacheSave(root);
        LoopCacheSave(root);
        XrefCacheSave(root);
        EncodeMapCacheSave(root);
        TraceRecord.saveToDb(root);
        BpCacheSave(root);
        ModCacheSave(root);
        WatchCacheSave(root);

        //save notes
        char* text = nullptr;
        GuiGetDebuggeeNotes(&text);
        if(text)
        {
            json_object_set_new(root, "notes", json_string(text));
            BridgeFree(text);
        }

        //save initialization script
        const char* initscript = dbggetdebuggeeinitscript();
        if(initscript[0] != 0)
        {
            json_object_set_new(root, "initscript", json_string(initscript));
        }

        //plugin data
        PLUG_CB_LOADSAVEDB pluginSaveDb;
        // Some plugins may wish to change this value so that all plugins after their plugin will save data into plugin-supplied storage instead of the system's.
        // We back up this value so that the debugger is not fooled by such plugins.
        JSON pluginRoot = json_object();
        pluginSaveDb.root = pluginRoot;
        switch(saveType)
        {
        case DbLoadSaveType::DebugData:
            pluginSaveDb.loadSaveType = PLUG_DB_LOADSAVE_DATA;
            break;
        case DbLoadSaveType::All:
            pluginSaveDb.loadSaveType = PLUG_DB_LOADSAVE_ALL;
            break;
        default:
            pluginSaveDb.loadSaveType = 0;
            break;
        }
        plugincbcall(CBTYPE::CB_SAVEDB, &pluginSaveDb);
        if(json_object_size(pluginRoot))
            json_object_set(root, "plugins", pluginRoot);
        json_decref(pluginRoot);

        //store the file hash only if other data is saved in the database
        if(dbhash != 0 && json_object_size(root))
        {
            json_object_set_new(root, "hashAlgorithm", json_string("murmurhash"));
            json_object_set_new(root, "hash", json_hex(dbhash));
        }
    }

    auto wdbpath = StringUtils::Utf8ToUtf16(file);
    auto wbakpath = wdbpath + L".bak";
    if(json_object_size(root))
    {
        auto reportWriteError = [&root](DWORD lastError)
        {
            String error = stringformatinline(StringUtils::sprintf("{winerror@%x}", lastError));
            dprintf(QT_TRANSLATE_NOOP("DBG", "\nFailed to write database file !(GetLastError() = %s)\n"), error.c_str());
            json_decref(root);
        };

        auto wtmppath = wdbpath + L".tmp";
        auto dumpSuccess = false;
        DWORD lastError = ERROR_SUCCESS;
        {
            auto hFile = CreateFileW(wtmppath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if(hFile != INVALID_HANDLE_VALUE)
            {
                BufferedWriter bufWriter(hFile);
                dumpSuccess = !json_dump_callback(root, [](const char* buffer, size_t size, void* data) -> int
                {
                    return ((BufferedWriter*)data)->Write(buffer, size) ? 0 : -1;
                }, &bufWriter, JSON_INDENT(1));
                if(dumpSuccess)
                    dumpSuccess = bufWriter.Flush();
                if(!dumpSuccess)
                    lastError = GetLastError();
            }
            else
            {
                lastError = GetLastError();
            }
        }

        if(!dumpSuccess)
        {
            DeleteFileW(wtmppath.c_str());
            reportWriteError(lastError);
            return;
        }

        auto wcommitpath = wtmppath;
        if(!disablecompression && !settingboolget("Engine", "DisableDatabaseCompression", false))
        {
            auto wcomppath = wdbpath + L".lz4.tmp";
            if(!dbCompressFileW(wtmppath.c_str(), wcomppath.c_str(), &lastError))
            {
                DeleteFileW(wtmppath.c_str());
                DeleteFileW(wcomppath.c_str());
                reportWriteError(lastError);
                return;
            }
            DeleteFileW(wtmppath.c_str());
            wcommitpath = wcomppath;
        }

        bool commitSuccess = false;
        if(!dbfile && GetFileAttributesW(wdbpath.c_str()) != INVALID_FILE_ATTRIBUTES)
            commitSuccess = !!ReplaceFileW(wdbpath.c_str(), wcommitpath.c_str(), wbakpath.c_str(), REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr);
        else
            commitSuccess = !!MoveFileExW(wcommitpath.c_str(), wdbpath.c_str(), MOVEFILE_REPLACE_EXISTING);

        if(!commitSuccess)
        {
            lastError = GetLastError();
            if(lastError != ERROR_UNABLE_TO_REMOVE_REPLACED)
                DeleteFileW(wcommitpath.c_str());
            reportWriteError(lastError);
            return;
        }
    }
    else //remove database when nothing is in there
    {
        if(!dbfile && GetFileAttributesW(wdbpath.c_str()) != INVALID_FILE_ATTRIBUTES)
            MoveFileExW(wdbpath.c_str(), wbakpath.c_str(), MOVEFILE_REPLACE_EXISTING);
        else
            DeleteFileW(wdbpath.c_str());
        DeleteFileW(StringUtils::Utf8ToUtf16(cmdlinepath).c_str());
    }

    dprintf(QT_TRANSLATE_NOOP("DBG", "%ums\n"), GetTickCount() - ticks);
    json_decref(root); //free root
}

void DbLoad(DbLoadSaveType loadType, const char* dbfile)
{
    EXCLUSIVE_ACQUIRE(LockDatabase);

    auto file = dbfile ? dbfile : dbpath;
    // If the file is "bak", load from database backup instead
    if(_stricmp(file, "bak") == 0)
    {
        String dbpath_backup(dbpath);
        dbpath_backup.append(".bak");
        DbLoad(loadType, dbpath_backup.c_str());
        return;
    }
    // If the file doesn't exist, there is no DB to load
    if(!FileExists(file))
        return;

    if(loadType == DbLoadSaveType::CommandLine)
    {
        dputs(QT_TRANSLATE_NOOP("DBG", "Loading commandline..."));
        String content;
        if(FileHelper::ReadAllText(file + String(".cmdline"), content))
        {
            copyCommandLine(content.c_str());
            return;
        }
    }
    else
        dprintf(QT_TRANSLATE_NOOP("DBG", "Loading database from %s "), file);
    DWORD ticks = GetTickCount();

    // Multi-byte (UTF8) file path converted to UTF16
    WString databasePathW = StringUtils::Utf8ToUtf16(file);

    // Check if we should migrate the breakpoints
    bool migrateBreakpoints = false;
    {
        HANDLE hFile = CreateFileW(databasePathW.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, 0);
        if(hFile != INVALID_HANDLE_VALUE)
        {
            FILETIME written;
            if(GetFileTime(hFile, nullptr, nullptr, &written))
            {
                // On 2023-06-10 the default of the command condition was changed
                SYSTEMTIME smigration = {};
                smigration.wYear = 2023;
                smigration.wMonth = 6;
                smigration.wDay = 10;
                FILETIME migration = {};
                if(SystemTimeToFileTime(&smigration, &migration))
                {
                    if(CompareFileTime(&written, &migration) < 0)
                    {
                        dprintf(QT_TRANSLATE_NOOP("DBG", "(migrating breakpoints) "));
                        migrateBreakpoints = true;
                    }
                }
            }
            CloseHandle(hFile);
        }
    }

    // Decompress the file to a temporary copy so the database is never mutated on load
    bool useCompression = !settingboolget("Engine", "DisableDatabaseCompression", false);
    WString tempPathW = databasePathW + L".tmp";
    WString readPathW = databasePathW;
    {
        LZ4_STATUS lzmaStatus = LZ4_decompress_fileW(databasePathW.c_str(), tempPathW.c_str());

        // Check return code
        if(useCompression && lzmaStatus != LZ4_SUCCESS && lzmaStatus != LZ4_INVALID_ARCHIVE)
        {
            DeleteFileW(tempPathW.c_str());
            dputs(QT_TRANSLATE_NOOP("DBG", "\nInvalid database file!"));
            return;
        }

        if(lzmaStatus == LZ4_SUCCESS)
            readPathW = tempPathW;
        else
            DeleteFileW(tempPathW.c_str());
    }

    // Map the database file
    FileMap<char> dbMap;
    if(!dbMap.Map(readPathW.c_str()))
    {
        DWORD lastError = GetLastError();
        if(readPathW == tempPathW)
            DeleteFileW(tempPathW.c_str());
        String error = stringformatinline(StringUtils::sprintf("{winerror@%x}", lastError));
        dprintf(QT_TRANSLATE_NOOP("DBG", "\nFailed to read database file !(GetLastError() = %s)\n"), error.c_str());
        return;
    }

    // Deserialize JSON and validate
    JSON root = json_loadb(dbMap.Data(), dbMap.Size(), 0, 0);

    // Unmap the database file
    dbMap.Unmap();

    // Remove the temporary decompressed copy
    if(readPathW == tempPathW)
        DeleteFileW(tempPathW.c_str());

    if(!root)
    {
        dputs(QT_TRANSLATE_NOOP("DBG", "\nInvalid database file (JSON)!"));
        return;
    }

    // Load only command line
    if(loadType == DbLoadSaveType::CommandLine || loadType == DbLoadSaveType::All)
    {
        CmdLineCacheLoad(root);
    }

    if(loadType == DbLoadSaveType::DebugData || loadType == DbLoadSaveType::All)
    {
        auto hashalgo = json_string_value(json_object_get(root, "hashAlgorithm"));
        if(hashalgo && strcmp(hashalgo, "murmurhash") == 0) //Checking checksum of the debuggee.
            dbhash = duint(json_hex_value(json_object_get(root, "hash")));
        else
            dbhash = 0;

        // Finally load all structures
        AddressColorCacheLoad(root);
        CommentCacheLoad(root);
        LabelCacheLoad(root);
        BookmarkCacheLoad(root);
        FunctionCacheLoad(root);
        ArgumentCacheLoad(root);
        LoopCacheLoad(root);
        XrefCacheLoad(root);
        EncodeMapCacheLoad(root);
        TraceRecord.loadFromDb(root);
        BpCacheLoad(root, migrateBreakpoints);
        ModCacheLoad(root);
        WatchCacheLoad(root);

        // Load notes
        const char* text = json_string_value(json_object_get(root, "notes"));
        GuiSetDebuggeeNotes(text);

        // Initialization script
        text = json_string_value(json_object_get(root, "initscript"));
        dbgsetdebuggeeinitscript(text);

        // Plugins
        JSON pluginRoot = json_object_get(root, "plugins");
        if(pluginRoot)
        {
            PLUG_CB_LOADSAVEDB pluginLoadDb;
            pluginLoadDb.root = pluginRoot;
            switch(loadType)
            {
            case DbLoadSaveType::DebugData:
                pluginLoadDb.loadSaveType = PLUG_DB_LOADSAVE_DATA;
                break;
            case DbLoadSaveType::All:
                pluginLoadDb.loadSaveType = PLUG_DB_LOADSAVE_ALL;
                break;
            default:
                pluginLoadDb.loadSaveType = 0;
                break;
            }
            plugincbcall(CB_LOADDB, &pluginLoadDb);
        }
    }

    // Free root
    json_decref(root);

    if(loadType != DbLoadSaveType::CommandLine)
        dprintf(QT_TRANSLATE_NOOP("DBG", "%ums\n"), GetTickCount() - ticks);
}

void DbClose()
{
    DbSave(DbLoadSaveType::All);
    DbClear(true);
}

void DbClear(bool terminating)
{
    AddressColorClear(terminating);
    CommentClear(terminating);
    LabelClear(terminating);
    BookmarkClear(terminating);
    FunctionClear(terminating);
    ArgumentClear(terminating);
    LoopClear(terminating);
    XrefClear(terminating);
    EncodeMapClear(terminating);
    TraceRecord.clear();
    BpClear(terminating);
    ModCacheClear(terminating);
    WatchClear(terminating);
    GuiSetDebuggeeNotes("");

    if(terminating)
    {
        PatchClear();
        dbhash = 0;
    }
}

void DbSetPath(const char* Directory, const char* ModulePath)
{
    EXCLUSIVE_ACQUIRE(LockDatabase);

    // Initialize directory only if it was supplied
    if(Directory)
    {
        ASSERT_TRUE(strlen(Directory) > 0);

        // Copy to global
        strcpy_s(dbbasepath, Directory);

        // Create directory
        if(!CreateDirectoryW(StringUtils::Utf8ToUtf16(Directory).c_str(), nullptr))
        {
            if(GetLastError() != ERROR_ALREADY_EXISTS)
            {
                String error = stringformatinline(StringUtils::sprintf("{winerror@%x}", GetLastError()));
                dprintf(QT_TRANSLATE_NOOP("DBG", "Warning: Failed to create database folder '%s'. GetLastError() = %s\n"), Directory, error.c_str());
            }
        }
    }

    // The database file path may be relative (dbbasepath) or a full path
    if(ModulePath)
    {
        ASSERT_TRUE(strlen(ModulePath) > 0);

#ifdef _WIN64
        const char* dbType = "dd64";
#else
        const char* dbType = "dd32";
#endif // _WIN64

        // Get the module name and directory
        char dbName[deflen];
        char fileDir[deflen];
        {
            // Dir <- file path
            strcpy_s(fileDir, ModulePath);

            // Find the last instance of a path delimiter (slash)
            char* fileStart = strrchr(fileDir, '\\');

            if(fileStart)
            {
                strcpy_s(dbName, fileStart + 1);
                fileStart[0] = '\0';
            }
            else
            {
                // Directory or file with no extension
                strcpy_s(dbName, fileDir);
            }
        }

        auto checkWritable = [](const char* fileDir)
        {
            auto testfile = StringUtils::Utf8ToUtf16(StringUtils::sprintf("%s\\%X.x64dbg", fileDir, GetTickCount()));
            auto hFile = CreateFileW(testfile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if(hFile == INVALID_HANDLE_VALUE)
            {
                String error = stringformatinline(StringUtils::sprintf("{winerror@%x}", GetLastError()));
                dprintf(QT_TRANSLATE_NOOP("DBG", "Cannot write to the program directory (GetLastError() = %s), try running x64dbg as admin...\n"), error.c_str());
                return false;
            }
            CloseHandle(hFile);
            DeleteFileW(testfile.c_str());
            return true;
        };

        if(settingboolget("Engine", "SaveDatabaseInProgramDirectory", false) && checkWritable(fileDir))
        {
            // Absolute path in the program directory
            sprintf_s(dbpath, "%s\\%s.%s", fileDir, dbName, dbType);
        }
        else
        {
            // Relative path in debugger directory
            sprintf_s(dbpath, "%s\\%s.%s", dbbasepath, dbName, dbType);
        }

        dprintf(QT_TRANSLATE_NOOP("DBG", "Database file: %s\n"), dbpath);
    }
}

/**
\brief Warn the user if the hash in the database and the executable mismatch.
*/
bool DbCheckHash(duint currentHash)
{
    if(dbhash != 0 && currentHash != 0 && dbhash != currentHash)
    {
        dputs(QT_TRANSLATE_NOOP("DBG", "WARNING: The database has a checksum that is different from the module you are debugging. It is possible that your debuggee has been modified since last session. The content of this database may be incorrect."));
        dbhash = currentHash;
        return false;
    }
    else
    {
        dbhash = currentHash;
        return true;
    }
}

duint DbGetHash()
{
    return dbhash;
}
