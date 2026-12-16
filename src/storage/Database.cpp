#include "storage/Database.h"

#include "storage/BodyCodec.h"
#include "storage/BodyScreen.h"
#include "storage/Schema.h"
#include "storage/SearchMatchWindow.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <windows.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace winclipboardx {

namespace {

using SqliteDestructor = void (*)(void*);
struct sqlite3_backup;
struct sqlite3_context;
struct sqlite3_value;
using SqliteScalar = void (*)(sqlite3_context*, int, sqlite3_value**);
constexpr auto kSqliteOk = 0;
constexpr auto kSqliteRow = 100;
constexpr auto kSqliteDone = 101;
constexpr auto kSqliteBusy = 5;
constexpr auto kSqliteLocked = 6;
constexpr auto kSqliteNoMem = 7;
constexpr auto kSqliteOpenReadOnly = 0x00000001;
constexpr auto kSqliteOpenReadWrite = 0x00000002;
constexpr auto kSqliteOpenCreate = 0x00000004;
constexpr auto kSqliteOpenUri = 0x00000040;
constexpr auto kSqliteReadOnly = 8;
constexpr auto kSqliteFilePointer = 7;
constexpr auto kSqliteNoCheckpointOnClose = 1006;
constexpr auto kSqliteLockShared = 1;
constexpr auto kWalIndexPageSize = 32768;

// SQLite's public sqlite3_file/sqlite3_io_methods ABI (the loader uses no SQLite SDK).
struct SqliteFile;
struct SqliteIoMethods {
    int version;
    int (*close)(SqliteFile*);
    int (*read)(SqliteFile*, void*, int, long long);
    int (*write)(SqliteFile*, const void*, int, long long);
    int (*truncate)(SqliteFile*, long long);
    int (*sync)(SqliteFile*, int);
    int (*fileSize)(SqliteFile*, long long*);
    int (*lock)(SqliteFile*, int);
    int (*unlock)(SqliteFile*, int);
    int (*checkReservedLock)(SqliteFile*, int*);
    int (*fileControl)(SqliteFile*, int, void*);
    int (*sectorSize)(SqliteFile*);
    int (*deviceCharacteristics)(SqliteFile*);
    int (*shmMap)(SqliteFile*, int, int, int, void volatile**);
    int (*shmLock)(SqliteFile*, int, int, int);
    void (*shmBarrier)(SqliteFile*);
    int (*shmUnmap)(SqliteFile*, int);
};
struct SqliteFile { const SqliteIoMethods* methods; };

struct PinnedFile {
    HANDLE handle = INVALID_HANDLE_VALUE;

    ~PinnedFile() { if (handle != INVALID_HANDLE_VALUE) ::CloseHandle(handle); }

    DWORD Open(const std::wstring& path, DWORD share) {
        handle = ::CreateFileW(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return ::GetLastError();
        BY_HANDLE_FILE_INFORMATION info{};
        if (::GetFileType(handle) != FILE_TYPE_DISK || !::GetFileInformationByHandle(handle, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
            info.nNumberOfLinks != 1) {
            throw std::runtime_error("SQLite inspection requires ordinary, singly-linked database files");
        }
        return ERROR_SUCCESS;
    }

    bool NonEmpty() const {
        if (handle == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        if (!::GetFileSizeEx(handle, &size)) {
            throw std::runtime_error("Could not determine SQLite sidecar size for inspection");
        }
        return size.QuadPart != 0;
    }
};

std::wstring InspectionPath(HANDLE file) {
    const auto size = ::GetFinalPathNameByHandleW(file, nullptr, 0, FILE_NAME_NORMALIZED);
    std::wstring path(size, L'\0');
    const auto used = size == 0 ? 0 : ::GetFinalPathNameByHandleW(file, path.data(), size, FILE_NAME_NORMALIZED);
    if (used == 0 || used >= size || path.compare(0, 4, L"\\\\?\\") != 0 ||
        used < 7 || path[5] != L':' || path[6] != L'\\') {
        throw std::runtime_error("SQLite inspection requires a resolved drive-letter path");
    }
    path = path.substr(4, used - 4);
    // SQLite reopens the DOS path, not the extended namespace returned by the handle.
    if (path.find(L':', 2) != std::wstring::npos || path.back() == L'.' || path.back() == L' ' ||
        path.find(L".\\", 2) != std::wstring::npos || path.find(L" \\", 2) != std::wstring::npos ||
        ::GetDriveTypeW(path.substr(0, 3).c_str()) == DRIVE_REMOTE) {
        throw std::runtime_error("SQLite inspection requires an ordinary local file path");
    }
    return path;
}

SqliteDestructor SqliteTransient() {
    return reinterpret_cast<SqliteDestructor>(-1);
}

struct Api {
    HMODULE module{nullptr};
    int (*open_v2)(const char*, sqlite3**, int, const char*){nullptr};
    int (*close)(sqlite3*){nullptr};
    int (*blob_open)(sqlite3*, const char*, const char*, const char*, long long, int, sqlite3_blob**);
    int (*blob_close)(sqlite3_blob*);
    int (*blob_bytes)(sqlite3_blob*);
    int (*blob_read)(sqlite3_blob*, void*, int, int);
    const void* (*errmsg16)(sqlite3*){nullptr};
    int (*errcode)(sqlite3*){nullptr};
    int (*exec)(sqlite3*, const char*, int (*)(void*, int, char**, char**), void*, char**){nullptr};
    int (*prepare16_v2)(sqlite3*, const void*, int, sqlite3_stmt**, const void**){nullptr};
    int (*step)(sqlite3_stmt*){nullptr};
    int (*finalize)(sqlite3_stmt*){nullptr};
    int (*reset)(sqlite3_stmt*){nullptr};
    int (*clear_bindings)(sqlite3_stmt*){nullptr};
    int (*get_autocommit)(sqlite3*){nullptr};
    void (*progress_handler)(sqlite3*, int, int (*)(void*), void*){nullptr};
    int (*bind_text16)(sqlite3_stmt*, int, const void*, int, SqliteDestructor){nullptr};
    int (*bind_blob)(sqlite3_stmt*, int, const void*, int, SqliteDestructor){nullptr};
    int (*bind_int64)(sqlite3_stmt*, int, long long){nullptr};
    int (*bind_int)(sqlite3_stmt*, int, int){nullptr};
    int (*bind_null)(sqlite3_stmt*, int){nullptr};
    const void* (*column_text16)(sqlite3_stmt*, int){nullptr};
    int (*column_bytes16)(sqlite3_stmt*, int){nullptr};
    int (*column_type)(sqlite3_stmt*, int){nullptr};
    const void* (*column_blob)(sqlite3_stmt*, int){nullptr};
    int (*column_bytes)(sqlite3_stmt*, int){nullptr};
    long long (*column_int64)(sqlite3_stmt*, int){nullptr};
    int (*column_int)(sqlite3_stmt*, int){nullptr};
    long long (*last_insert_rowid)(sqlite3*){nullptr};
    int (*changes)(sqlite3*){nullptr};
    int (*busy_timeout)(sqlite3*, int){nullptr};
    sqlite3_backup* (*backup_init)(sqlite3*, const char*, sqlite3*, const char*){nullptr};
    int (*backup_step)(sqlite3_backup*, int){nullptr};
    int (*create_function_v2)(sqlite3*, const char*, int, int, void*, SqliteScalar, SqliteScalar,
                              void (*)(sqlite3_context*), SqliteDestructor){nullptr};
    int (*value_type)(sqlite3_value*){nullptr};
    const unsigned char* (*value_text)(sqlite3_value*){nullptr};
    const void* (*value_text16)(sqlite3_value*){nullptr};
    int (*value_bytes16)(sqlite3_value*){nullptr};
    int (*value_bytes)(sqlite3_value*){nullptr};
    void (*result_int)(sqlite3_context*, int){nullptr};
    void (*result_text)(sqlite3_context*, const char*, int, SqliteDestructor){nullptr};
    void (*result_error_nomem)(sqlite3_context*){nullptr};
    int (*backup_finish)(sqlite3_backup*){nullptr};
};

const Api& GetApi();

bool MayContainFoldedWord(const wchar_t* text, const wchar_t* end, const wchar_t* word, int n) noexcept {
    const auto equal = [](wchar_t a, wchar_t b) { return (a | 0x20) == b; }; // Lowercase ASCII word; LIKE handles false positives.
#if defined(__SSE2__) || defined(_M_X64)
    const auto folded = [](const wchar_t* p) {
        __m128i units;
        std::memcpy(&units, p, sizeof(units)); // SQLite's UTF-16 value need not be 16-byte aligned.
        return _mm_or_si128(units, _mm_set1_epi16(0x20));
    };
    const auto first = _mm_set1_epi16(static_cast<short>(word[0]));
    const auto last = _mm_set1_epi16(static_cast<short>(word[n - 1]));
    // Both endpoint loads are in bounds even for the eighth possible start.
    for (; end - text >= n + 7; text += 8) {
        const auto endpoints = _mm_and_si128(_mm_cmpeq_epi16(folded(text), first),
                                             _mm_cmpeq_epi16(folded(text + (n - 1)), last));
        auto p = text;
        for (int mask = _mm_movemask_epi8(endpoints); mask; mask >>= 2, ++p) {
            if ((mask & 1) && std::equal(p + 1, p + (n - 1), word + 1, equal)) return true;
        }
    }
#endif
    return std::search(text, end, word, word + n, equal) != end;
}

// A negative filter only: SQLite's own LIKE still decides every possible match, including NUL and case rules.
void MayContainAsciiWord(sqlite3_context* context, int, sqlite3_value** args) noexcept {
    const auto& api = GetApi();
    constexpr int kSqliteText = 3;
    if (api.value_type(args[0]) != kSqliteText || api.value_type(args[1]) != kSqliteText) {
        api.result_int(context, 1);
        return;
    }
    const auto* text = static_cast<const wchar_t*>(api.value_text16(args[0]));
    const auto* word = static_cast<const wchar_t*>(api.value_text16(args[1]));
    if (!text || !word) { api.result_error_nomem(context); return; }
    const int bytes = api.value_bytes16(args[0]), wordBytes = api.value_bytes16(args[1]);
    if ((bytes & 1) || wordBytes < 6 || wordBytes > 128 || (wordBytes & 1)) { api.result_int(context, 1); return; }
    const auto* end = text + bytes / sizeof(wchar_t);
    api.result_int(context, MayContainFoldedWord(text, end, word, static_cast<int>(wordBytes / sizeof(wchar_t))));
}

// Both results start at the first instr(lower(field), needle) hit. Fold ASCII only.
template<bool ReturnWindow>
void FoldedMatch(sqlite3_context* context, int, sqlite3_value** args) noexcept {
    const auto& api = GetApi();
    constexpr int kSqliteNull = 5;
    if (api.value_type(args[0]) == kSqliteNull || api.value_type(args[1]) == kSqliteNull) return;
    const auto* field = reinterpret_cast<const char*>(api.value_text(args[0]));
    const auto* literal = reinterpret_cast<const char*>(api.value_text(args[1]));
    if (!field || !literal) { api.result_error_nomem(context); return; }
    const char* end = field + api.value_bytes(args[0]);
    const int n = api.value_bytes(args[1]);
    const auto hit = FindFoldedHit(field, end, literal, n);
    if constexpr (ReturnWindow) {
        if (hit == end) return; // NULL lets COALESCE try the next field.
        const auto window = MatchWindow(field, end, hit, n);
        api.result_text(context, window.data(), static_cast<int>(window.size()), SqliteTransient());
    } else {
        if (!n) { api.result_int(context, 1); return; }
        if (hit == end) { api.result_int(context, 0); return; }
        int position = 1;
        for (auto p = field; p < hit; ++position) {
            do { ++p; } while (p < hit && IsContinuation(*p));
        }
        api.result_int(context, position);
    }
}

std::runtime_error MakeError(const sqlite3* db, const std::string& context) {
    const auto& api = GetApi();
    if (db != nullptr && api.errmsg16 != nullptr) {
        if (const auto* message = static_cast<const wchar_t*>(api.errmsg16(const_cast<sqlite3*>(db))); message != nullptr) {
            const std::wstring wideMessage(message);
            return std::runtime_error(context + ": " + std::string(wideMessage.begin(), wideMessage.end()));
        }
    }
    return std::runtime_error(context);
}

auto OpenHistoryTextBlob(sqlite3* db, const long long id) {
    const auto& api = GetApi();
    sqlite3_blob* raw = nullptr;
    const int rc = api.blob_open(db, "main", "history_items", "text_content", id, 0, &raw);
    std::unique_ptr<sqlite3_blob, decltype(api.blob_close)> blob(raw, api.blob_close);
    if (rc != kSqliteOk && rc != 1) throw MakeError(db, "Failed to open history text for reading");
    return blob; // SQLITE_ERROR includes missing rows and non-blob-compatible storage classes.
}

template <typename T>
T LoadProc(const HMODULE module, const char* name) {
    auto* proc = GetProcAddress(module, name);
    if (proc == nullptr) {
        throw std::runtime_error(std::string("Missing SQLite symbol: ") + name);
    }
    return reinterpret_cast<T>(proc);
}

const Api& LoadApi() {
    static Api api = [] {
        const auto load = [](const wchar_t* name) -> HMODULE {
            return LoadLibraryW(name);
        };

        HMODULE module = load(L"winsqlite3.dll");
        if (module == nullptr) {
            module = load(L"sqlite3.dll");
        }
        if (module == nullptr) {
            throw std::runtime_error("Unable to load winsqlite3.dll or sqlite3.dll");
        }

        Api loaded{};
        loaded.module = module;
        loaded.open_v2 = LoadProc<decltype(loaded.open_v2)>(module, "sqlite3_open_v2");
        loaded.close = LoadProc<decltype(loaded.close)>(module, "sqlite3_close");
        loaded.blob_open = LoadProc<decltype(loaded.blob_open)>(module, "sqlite3_blob_open");
        loaded.blob_close = LoadProc<decltype(loaded.blob_close)>(module, "sqlite3_blob_close");
        loaded.blob_bytes = LoadProc<decltype(loaded.blob_bytes)>(module, "sqlite3_blob_bytes");
        loaded.blob_read = LoadProc<decltype(loaded.blob_read)>(module, "sqlite3_blob_read");
        loaded.errmsg16 = LoadProc<decltype(loaded.errmsg16)>(module, "sqlite3_errmsg16");
        loaded.errcode = LoadProc<decltype(loaded.errcode)>(module, "sqlite3_errcode");
        loaded.exec = LoadProc<decltype(loaded.exec)>(module, "sqlite3_exec");
        loaded.prepare16_v2 = LoadProc<decltype(loaded.prepare16_v2)>(module, "sqlite3_prepare16_v2");
        loaded.step = LoadProc<decltype(loaded.step)>(module, "sqlite3_step");
        loaded.finalize = LoadProc<decltype(loaded.finalize)>(module, "sqlite3_finalize");
        loaded.reset = LoadProc<decltype(loaded.reset)>(module, "sqlite3_reset");
        loaded.clear_bindings = LoadProc<decltype(loaded.clear_bindings)>(module, "sqlite3_clear_bindings");
        loaded.get_autocommit = LoadProc<decltype(loaded.get_autocommit)>(module, "sqlite3_get_autocommit");
        loaded.progress_handler = LoadProc<decltype(loaded.progress_handler)>(module, "sqlite3_progress_handler");
        loaded.bind_text16 = LoadProc<decltype(loaded.bind_text16)>(module, "sqlite3_bind_text16");
        loaded.bind_blob = LoadProc<decltype(loaded.bind_blob)>(module, "sqlite3_bind_blob");
        loaded.bind_int64 = LoadProc<decltype(loaded.bind_int64)>(module, "sqlite3_bind_int64");
        loaded.bind_int = LoadProc<decltype(loaded.bind_int)>(module, "sqlite3_bind_int");
        loaded.bind_null = LoadProc<decltype(loaded.bind_null)>(module, "sqlite3_bind_null");
        loaded.column_text16 = LoadProc<decltype(loaded.column_text16)>(module, "sqlite3_column_text16");
        loaded.column_bytes16 = LoadProc<decltype(loaded.column_bytes16)>(module, "sqlite3_column_bytes16");
        loaded.column_type = LoadProc<decltype(loaded.column_type)>(module, "sqlite3_column_type");
        loaded.column_blob = LoadProc<decltype(loaded.column_blob)>(module, "sqlite3_column_blob");
        loaded.column_bytes = LoadProc<decltype(loaded.column_bytes)>(module, "sqlite3_column_bytes");
        loaded.column_int64 = LoadProc<decltype(loaded.column_int64)>(module, "sqlite3_column_int64");
        loaded.column_int = LoadProc<decltype(loaded.column_int)>(module, "sqlite3_column_int");
        loaded.last_insert_rowid = LoadProc<decltype(loaded.last_insert_rowid)>(module, "sqlite3_last_insert_rowid");
        loaded.changes = LoadProc<decltype(loaded.changes)>(module, "sqlite3_changes");
        loaded.busy_timeout = LoadProc<decltype(loaded.busy_timeout)>(module, "sqlite3_busy_timeout");
        loaded.backup_init = LoadProc<decltype(loaded.backup_init)>(module, "sqlite3_backup_init");
        loaded.backup_step = LoadProc<decltype(loaded.backup_step)>(module, "sqlite3_backup_step");
        loaded.backup_finish = LoadProc<decltype(loaded.backup_finish)>(module, "sqlite3_backup_finish");
        loaded.create_function_v2 = LoadProc<decltype(loaded.create_function_v2)>(module, "sqlite3_create_function_v2");
        loaded.value_type = LoadProc<decltype(loaded.value_type)>(module, "sqlite3_value_type");
        loaded.value_text = LoadProc<decltype(loaded.value_text)>(module, "sqlite3_value_text");
        loaded.value_text16 = LoadProc<decltype(loaded.value_text16)>(module, "sqlite3_value_text16");
        loaded.value_bytes16 = LoadProc<decltype(loaded.value_bytes16)>(module, "sqlite3_value_bytes16");
        loaded.value_bytes = LoadProc<decltype(loaded.value_bytes)>(module, "sqlite3_value_bytes");
        loaded.result_int = LoadProc<decltype(loaded.result_int)>(module, "sqlite3_result_int");
        loaded.result_text = LoadProc<decltype(loaded.result_text)>(module, "sqlite3_result_text");
        loaded.result_error_nomem = LoadProc<decltype(loaded.result_error_nomem)>(module, "sqlite3_result_error_nomem");
        return loaded;
    }();

    return api;
}

const Api& GetApi() {
    return LoadApi();
}

// Used for every SQLite handle, including the raw backup destination and WAL inspection probe.
// Foreign-key enforcement is per connection; setting it inside a transaction is a silent no-op.
void InitializeStorage(sqlite3* db, bool writable, std::weak_ptr<const DatabaseCancellation> cancellation = {}) {
    const auto& api = GetApi();
    RegisterBodyFunctions(db, api.module, std::move(cancellation));
    RegisterBodyScreen(db, api.module);
    if (!writable) return;
    if (!api.get_autocommit(db) || api.exec(db, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr) != kSqliteOk)
        throw MakeError(db, "Could not enable SQLite foreign keys before transaction");
    sqlite3_stmt* raw = nullptr;
    const auto rc = api.prepare16_v2(db, L"PRAGMA foreign_keys", -1, &raw, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(api.finalize)> check(raw, api.finalize);
    if (rc != kSqliteOk || !raw || api.step(raw) != kSqliteRow || api.column_int(raw, 0) != 1 || api.step(raw) != kSqliteDone)
        throw MakeError(db, "SQLite foreign-key enforcement is unavailable");
}

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }

    const auto length = ::WideCharToMultiByte(
        CP_UTF8,
        0,
        value.c_str(),
        static_cast<int>(value.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (length <= 0) {
        throw std::runtime_error("Failed to convert database path to UTF-8");
    }

    std::string converted(static_cast<size_t>(length), '\0');
    if (::WideCharToMultiByte(
            CP_UTF8,
            0,
            value.c_str(),
            static_cast<int>(value.size()),
            converted.data(),
            length,
            nullptr,
            nullptr) != length) {
        throw std::runtime_error("Failed to convert database path to UTF-8");
    }

    return converted;
}

std::wstring InspectionUri(const std::wstring& path, const bool active) {
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    std::wstring uri = L"file:";
    for (const unsigned char c : WideToUtf8(path)) {
        if (c == '\\') uri += L'/';
        else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                 c == ':' || c == '/' || c == '.' || c == '-' || c == '_' || c == '~') uri += c;
        else { uri += L'%'; uri += hex[c >> 4]; uri += hex[c & 15]; }
    }
    uri += L"?mode=ro&cache=private&";
    uri += active ? L"readonly_shm=1" : L"immutable=1";
    return uri;
}

int OpenFlagsFor(const DatabaseOpenOptions& options, const bool uriLocation) {
    int flags = uriLocation ? kSqliteOpenUri : 0;
    switch (options.mode) {
        case DatabaseOpenMode::ReadOnly:
            flags |= kSqliteOpenReadOnly;
            break;
        case DatabaseOpenMode::ReadWrite:
            flags |= kSqliteOpenReadWrite;
            break;
        case DatabaseOpenMode::ReadWriteCreate:
        default:
            flags |= kSqliteOpenReadWrite | kSqliteOpenCreate;
            break;
    }
    return flags;
}

std::wstring CreateSharedMemoryLocation() {
    static std::atomic<unsigned long long> sequence{0};
    return L"file:winclipboardx-memory-" + std::to_wstring(++sequence) + L"?mode=memory&cache=shared";
}

}  // namespace

struct Database::InspectionFiles {
    PinnedFile main, journal, wal, shm;
    std::wstring path;
    sqlite3* probe = nullptr;
    SqliteFile* mappedProbe = nullptr;
    int (*closeDeferred)(sqlite3*) = nullptr;

    ~InspectionFiles() {
        if (mappedProbe) {
            mappedProbe->methods->shmUnmap(mappedProbe, 0);
            mappedProbe->methods->unlock(mappedProbe, 0);
        }
        if (probe) GetApi().close(probe);
    }

    void PinReadOnlyShm(const std::wstring& uri) {
        const auto& api = GetApi();
        const auto fileControl = LoadProc<int (*)(sqlite3*, const char*, int, void*)>(
            api.module, "sqlite3_file_control");
        SqliteFile* file = nullptr;
        if (api.open_v2(WideToUtf8(uri).c_str(), &probe, kSqliteOpenReadOnly | kSqliteOpenUri, "win32") != kSqliteOk ||
            fileControl(probe, "main", kSqliteFilePointer, &file) != kSqliteOk || !file || !file->methods ||
            file->methods->version < 2 || !file->methods->lock || !file->methods->unlock ||
            !file->methods->shmMap || !file->methods->shmUnmap) {
            throw std::runtime_error("SQLite inspection could not verify read-only WAL shared memory");
        }
        InitializeStorage(probe, false);
        // Stop SQLite from leaving WAL mode or deleting sidecars while attaching to their index.
        if (file->methods->lock(file, kSqliteLockShared) != kSqliteOk) {
            throw std::runtime_error("SQLite inspection could not acquire the WAL database read lock");
        }
        // Win32 can reuse a writable SHM node in this process even with readonly_shm=1.
        // Keep the verified node mapped so subsequent SQLite reads cannot attach to a different one.
        mappedProbe = file;
        void volatile* region = nullptr;
        if (file->methods->shmMap(file, 0, kWalIndexPageSize, 0, &region) != kSqliteReadOnly || !region) {
            throw std::runtime_error("SQLite inspection requires initialized, read-only WAL shared memory");
        }
    }
};

Database::Database(sqlite3* handle, std::wstring location, const bool uriLocation)
    : handle_(handle),
      location_(std::move(location)),
      uriLocation_(uriLocation) {
    static std::atomic<unsigned long long> nextSerial{1};
    connectionSerial_ = nextSerial.fetch_add(1, std::memory_order_relaxed);
}

Database::~Database() { Close(); }

void Database::Close() noexcept {
    idleHistoryStatements_ = {}; // sqlite3_close requires even idle statements to be finalized.
    if (handle_ != nullptr) {
        GetApi().progress_handler(handle_, 0, nullptr, nullptr);
        cancellation_.reset();
        if (inspection_) {
            inspection_->closeDeferred(handle_);
        } else {
            GetApi().close(handle_);
        }
        handle_ = nullptr;
    }
    inspection_.reset();
}

Database::Database(Database&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)),
      connectionSerial_(std::exchange(other.connectionSerial_, 0)),
      location_(std::move(other.location_)),
      uriLocation_(std::exchange(other.uriLocation_, false)),
      cancellation_(std::move(other.cancellation_)),
      inspection_(std::move(other.inspection_)),
      idleHistoryStatements_(std::exchange(other.idleHistoryStatements_, {})) {}

Database& Database::operator=(Database&& other) noexcept {
    if (this != &other) {
        Close();
        handle_ = std::exchange(other.handle_, nullptr);
        connectionSerial_ = std::exchange(other.connectionSerial_, 0);
        location_ = std::move(other.location_);
        uriLocation_ = std::exchange(other.uriLocation_, false);
        cancellation_ = std::move(other.cancellation_);
        inspection_ = std::move(other.inspection_);
        idleHistoryStatements_ = std::exchange(other.idleHistoryStatements_, {});
    }
    return *this;
}

std::unique_ptr<Database> Database::OpenAndInitialize(
    const std::wstring& location,
    const char* failureContext,
    const DatabaseOpenOptions& options,
    const bool uriLocation,
    std::shared_ptr<InspectionFiles> inspection) {
    const auto utf8Location = WideToUtf8(location);
    // Retain the filesystem location so mmap uses the normal read-only policy.
    auto db = std::unique_ptr<Database>(new Database(
        nullptr, inspection ? inspection->path : location, uriLocation && !inspection));
    db->inspection_ = std::move(inspection);
    const bool inspecting = static_cast<bool>(db->inspection_);
    auto& handle = db->handle_;
    const auto rc = GetApi().open_v2(
        utf8Location.c_str(), &handle, OpenFlagsFor(options, uriLocation), inspecting ? "win32" : nullptr);
    if (rc != kSqliteOk || handle == nullptr) {
        throw inspecting ? std::runtime_error(failureContext) : MakeError(handle, failureContext);
    }
    try {
        InitializeStorage(handle, options.mode != DatabaseOpenMode::ReadOnly, db->cancellation_);
        constexpr int kUtf8DeterministicDirectOnly = 1 | 0x800 | 0x80000;
        constexpr int kUtf16LeDeterministicDirectOnly = 2 | 0x800 | 0x80000;
        if (GetApi().create_function_v2(handle, "wcx_folded_instr", 2, kUtf8DeterministicDirectOnly,
                                        nullptr, FoldedMatch<false>, nullptr, nullptr, nullptr) != kSqliteOk ||
            GetApi().create_function_v2(handle, "wcx_folded_match_window", 2, kUtf8DeterministicDirectOnly,
                                        nullptr, FoldedMatch<true>, nullptr, nullptr, nullptr) != kSqliteOk ||
            GetApi().create_function_v2(handle, "wcx_may_contain_ascii_word", 2, kUtf16LeDeterministicDirectOnly,
                                        nullptr, MayContainAsciiWord, nullptr, nullptr, nullptr) != kSqliteOk)
            throw std::runtime_error("Could not register the search functions");
        if (inspecting) {
            const auto dbConfig = LoadProc<int (*)(sqlite3*, int, ...)>(GetApi().module, "sqlite3_db_config");
            if (dbConfig(handle, kSqliteNoCheckpointOnClose, 1, static_cast<int*>(nullptr)) != kSqliteOk) {
                throw std::runtime_error("Could not disable SQLite checkpoint-on-close for inspection");
            }
            db->Execute("PRAGMA query_only=ON");
        }
        ConfigureDatabaseConnection(*db, options.mode != DatabaseOpenMode::ReadOnly);
        if (options.ensureSchema && options.mode != DatabaseOpenMode::ReadOnly) {
            EnsureSchema(*db);
        }
        if (inspecting) db->Execute("PRAGMA schema_version"); // Force the first actual read before returning.
    } catch (...) {
        if (inspecting) throw std::runtime_error(failureContext);
        throw;
    }
    return db;
}

std::unique_ptr<Database> Database::OpenFile(const std::wstring& path, const DatabaseOpenOptions options) {
    const auto databasePath = std::filesystem::path(path);
    if (options.mode == DatabaseOpenMode::ReadWriteCreate && databasePath.has_parent_path()) {
        std::error_code error;
        std::filesystem::create_directories(databasePath.parent_path(), error);
        if (error) {
            throw std::runtime_error(
                "Failed to create SQLite database directory: " + databasePath.parent_path().string());
        }
    }

    return OpenAndInitialize(path, "Failed to open SQLite database file", options, false);
}

std::unique_ptr<Database> Database::OpenForInspection(const std::wstring& path) {
    if (path.empty() || path.find(L'\0') != std::wstring::npos) {
        throw std::runtime_error("Invalid SQLite inspection path");
    }
    auto files = std::make_shared<InspectionFiles>();
    constexpr DWORD shareActive = FILE_SHARE_READ | FILE_SHARE_WRITE;
    const auto opened = files->main.Open(path, FILE_SHARE_READ);
    const bool active = opened == ERROR_SHARING_VIOLATION;
    if ((active ? files->main.Open(path, shareActive) : opened) != ERROR_SUCCESS) {
        throw std::runtime_error("Could not pin the SQLite database for inspection");
    }
    files->path = InspectionPath(files->main.handle);
    const auto journal = files->journal.Open(files->path + L"-journal", FILE_SHARE_READ);
    if ((journal != ERROR_SUCCESS && journal != ERROR_FILE_NOT_FOUND) || files->journal.NonEmpty()) {
        throw std::runtime_error("SQLite inspection cannot use a database with a pending rollback journal");
    }

    const auto wal = files->wal.Open(files->path + L"-wal", active ? shareActive : FILE_SHARE_READ);
    const auto uri = InspectionUri(files->path, active);
    const auto& api = GetApi();
    const auto version = LoadProc<int (*)()>(api.module, "sqlite3_libversion_number");
    if (version() < 3022000) throw std::runtime_error("SQLite inspection requires read-only WAL support");
    files->closeDeferred = LoadProc<int (*)(sqlite3*)>(api.module, "sqlite3_close_v2");
    if (active) {
        if (wal != ERROR_SUCCESS || files->shm.Open(files->path + L"-shm", shareActive) != ERROR_SUCCESS) {
            throw std::runtime_error("SQLite inspection requires both existing WAL sidecars while a writer is open");
        }
        files->PinReadOnlyShm(uri);
    } else if ((wal != ERROR_SUCCESS && wal != ERROR_FILE_NOT_FOUND) || files->wal.NonEmpty()) {
        throw std::runtime_error("SQLite inspection cannot ignore a nonempty or inaccessible WAL");
    }

    return OpenAndInitialize(uri, "Could not open a safely read-only SQLite inspection connection",
                             {DatabaseOpenMode::ReadOnly, false}, true, std::move(files));
}

std::unique_ptr<Database> Database::OpenInMemory(const DatabaseOpenOptions options) {
    return OpenAndInitialize(
        CreateSharedMemoryLocation(),
        "Failed to open in-memory SQLite database",
        options,
        true);
}

std::unique_ptr<Database> Database::Clone(DatabaseOpenOptions options) const {
    if (location_.empty()) {
        return nullptr;
    }

    if (inspection_) return OpenForInspection(location_);
    if (options.mode == DatabaseOpenMode::ReadWriteCreate) {
        options.mode = DatabaseOpenMode::ReadWrite;
    }
    return OpenAndInitialize(location_, "Failed to clone SQLite database connection", options, uriLocation_);
}

Database::Statement Database::Prepare(const std::wstring& sql) const {
    sqlite3_stmt* statement = nullptr;
    const auto rc = GetApi().prepare16_v2(
        handle_,
        sql.c_str(),
        -1,
        &statement,
        nullptr);
    if (rc != kSqliteOk || statement == nullptr) {
        throw MakeError(handle_, "Failed to prepare SQLite statement");
    }
    return Statement(*this, statement);
}

Database::PendingHistoryStatement Database::TakeHistoryStatement(HistorySql kind) {
    // Transfer ownership before entering SQLite so a nested call can prepare its own statement.
    {
        const std::lock_guard<std::mutex> lock(historyStatementMutex_);
        auto idle = std::exchange(idleHistoryStatements_.at(static_cast<size_t>(kind)), std::nullopt);
        if (idle) return {kind, std::move(*idle)};
    }

    switch (kind) {
    case HistorySql::InsertText:
        return {kind, Prepare(
            L"INSERT INTO history_items ("
            L"item_kind, text_content, image_rel_path, thumb_rel_path, legacy_content_type, source_app, "
            L"dedup_key, search_terms, is_pinned, paste_count, order_rank, created_at, updated_at, "
            L"imported_legacy_id, imported_legacy_uuid"
            L") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, 0, ?, ?, ?, ?, ?)")};
    case HistorySql::RefreshCapturedText:
        return {kind, Prepare(
            L"UPDATE history_items SET order_rank = ?, updated_at = ? WHERE id = ? AND item_kind = 'text'")};
    case HistorySql::SetBodyFrame:
        // Updating text_z also compiles the nested body triggers, even when
        // text_content is already NULL and the trigger does no work.
        return {kind, Prepare(
            L"UPDATE main.history_items SET text_z=?2 "
            L"WHERE id=?1 AND text_content IS NULL AND text_z IS NULL")};
    case HistorySql::FingerprintCandidates:
        return {kind, Prepare(
            L"SELECT id, text_z IS NULL, CASE WHEN text_z IS NULL THEN text_content = ?2 COLLATE BINARY ELSE text_z END "
            L"FROM history_items WHERE item_kind = 'text' AND dedup_key = ?1 LIMIT 2")};
    }
    throw std::logic_error("Unknown history statement");
}

void Database::BindHistoryInsertBody(Statement& insert, const std::wstring& body) {
    // The regular binder handles the local BOM escape buffer and size errors.
    // Borrow the same size range that benefits from prepacking.
    if (body.size() < kMinPackedCaptureUnits || body.front() == 0xfeff || body.front() == 0xfffe ||
        body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) / sizeof(wchar_t)) {
        insert.Bind(2, body);
        return;
    }

    // SQLITE_STATIC borrows the unchanged FingerprintedText body. InsertText
    // clears bindings before caching the statement or finalizes it on failure,
    // both within the caller's lifetime. Keep the explicit length across NULs.
    const auto rc = GetApi().bind_text16(insert.handle_, 2, body.c_str(),
                                        static_cast<int>(body.size() * sizeof(wchar_t)), nullptr);
    if (rc != kSqliteOk) throw MakeError(insert.databaseHandle_, "Failed to bind SQLite text value");
}

void Database::ReturnHistoryStatement(PendingHistoryStatement pending) noexcept {
    try {
        pending.statement.Reset(); // Close any remaining cursor and clear every binding before reuse.
        const std::lock_guard<std::mutex> lock(historyStatementMutex_);
        auto& idle = idleHistoryStatements_.at(static_cast<size_t>(pending.kind));
        if (!idle && pending.statement.databaseHandle_ == handle_)
            idle.emplace(std::move(pending.statement));
    } catch (...) {
        // Discard on cleanup failure without changing a completed result or retrying a write.
    }
}

void Database::Execute(const char* sql) const {
    const auto rc = GetApi().exec(handle_, sql, nullptr, nullptr, nullptr);
    if (rc != kSqliteOk) {
        throw MakeError(handle_, "Failed to execute SQLite SQL");
    }
}

long long Database::LastInsertRowId() const {
    return GetApi().last_insert_rowid(handle_);
}

DatabaseChangeToken Database::ChangeToken() const {
    auto statement = Prepare(L"SELECT data_version, total_changes() FROM pragma_data_version");
    if (!statement.Step()) {
        throw std::runtime_error("Failed to read SQLite change token");
    }
    return {statement.ColumnInt64(0), statement.ColumnInt64(1), connectionSerial_};
}

bool Database::IsAutocommit() const {
    return GetApi().get_autocommit(handle_) != 0;
}

void Database::SetCancellationCheck(std::function<bool()> check) {
    cancellation_->check = std::move(check);
    const bool enabled = static_cast<bool>(cancellation_->check);
    GetApi().progress_handler(handle_, enabled ? 1000 : 0, enabled ? CheckCancellation : nullptr,
                              cancellation_.get());
}

int Database::CheckCancellation(void* context) noexcept {
    return static_cast<const DatabaseCancellation*>(context)->Requested();
}

bool Database::IsCancellationRequested() const noexcept {
    return cancellation_ && cancellation_->Requested();
}

void Database::BackupToFile(const std::wstring& path) const {
    if (inspection_) throw std::runtime_error("SQLite inspection connections do not support backups");
    const auto targetPath = std::filesystem::path(path);
    if (targetPath.has_parent_path()) {
        std::error_code error;
        std::filesystem::create_directories(targetPath.parent_path(), error);
        if (error) {
            throw std::runtime_error(
                "Failed to create SQLite backup directory: " + targetPath.parent_path().string());
        }
    }

    sqlite3* destination = nullptr;
    const auto utf8Path = WideToUtf8(path);
    const auto openRc = GetApi().open_v2(
        utf8Path.c_str(),
        &destination,
        kSqliteOpenReadWrite | kSqliteOpenCreate,
        nullptr);
    if (openRc != kSqliteOk || destination == nullptr) {
        const auto error = MakeError(destination, "Failed to open SQLite backup destination");
        if (destination != nullptr) {
            GetApi().close(destination);
        }
        throw error;
    }

    sqlite3_backup* backup = nullptr;
    try {
        InitializeStorage(destination, true);
        backup = GetApi().backup_init(destination, "main", handle_, "main");
        if (backup == nullptr) {
            throw MakeError(destination, "Failed to initialize SQLite backup");
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        int stepRc = kSqliteOk;
        for (;;) {
            if (IsCancellationRequested()) {
                throw std::runtime_error("SQLite backup cancelled");
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                throw std::runtime_error("SQLite backup timed out");
            }
            stepRc = GetApi().backup_step(backup, 256);
            if (stepRc == kSqliteBusy || stepRc == kSqliteLocked) {
                ::Sleep(10);
                continue;
            }
            if (stepRc != kSqliteOk) {
                break;
            }
        }

        const auto finishRc = GetApi().backup_finish(backup);
        backup = nullptr;
        if (stepRc != kSqliteDone || finishRc != kSqliteOk) {
            throw MakeError(destination, "Failed to copy SQLite backup");
        }
    } catch (...) {
        if (backup != nullptr) {
            (void)GetApi().backup_finish(backup);
        }
        GetApi().close(destination);
        throw;
    }

    GetApi().close(destination);
}

const std::wstring& Database::ConnectionLocation() const noexcept {
    return location_;
}

bool Database::UsesUriLocation() const noexcept {
    return uriLocation_;
}

Database::Statement::Statement(const Database& db, sqlite3_stmt* handle)
    : databaseHandle_(db.handle_),
      handle_(handle),
      inspection_(db.inspection_) {}

Database::Statement::Statement(Statement&& other) noexcept
    : databaseHandle_(std::exchange(other.databaseHandle_, nullptr)),
      handle_(std::exchange(other.handle_, nullptr)),
      inspection_(std::move(other.inspection_)) {}

Database::Statement& Database::Statement::operator=(Statement&& other) noexcept {
    if (this != &other) {
        if (handle_ != nullptr) {
            GetApi().finalize(handle_);
        }
        databaseHandle_ = std::exchange(other.databaseHandle_, nullptr);
        handle_ = std::exchange(other.handle_, nullptr);
        inspection_ = std::move(other.inspection_);
    }
    return *this;
}

Database::Statement::~Statement() {
    if (handle_ != nullptr) {
        GetApi().finalize(handle_);
        handle_ = nullptr;
    }
}

void Database::Statement::Bind(const int index, const std::wstring& value) {
    // sqlite3_bind_text16 treats an initial BOM as metadata, including U+FFFE (swaps endian).
    // Preserve the literal first scalar just as wc_unpack does for SQLite result text.
    const bool bom = !value.empty() && (value.front() == 0xfeff || value.front() == 0xfffe);
    if (value.size() > static_cast<size_t>(std::numeric_limits<int>::max()) / sizeof(wchar_t) - bom)
        throw std::length_error("SQLite text parameter is too large");
    std::wstring escaped;
    if (bom) { escaped.reserve(value.size() + 1); escaped += static_cast<wchar_t>(0xfeff); escaped += value; }
    const auto& text = bom ? escaped : value;
    const auto rc = GetApi().bind_text16(
        handle_,
        index,
        text.c_str(),
        static_cast<int>(text.size() * sizeof(wchar_t)),
        SqliteTransient());
    if (rc != kSqliteOk) {
        throw MakeError(databaseHandle_, "Failed to bind SQLite text value");
    }
}

void Database::Statement::BindBlob(const int index, std::string_view value) {
    if (value.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        throw std::length_error("SQLite BLOB parameter is too large");
    const auto rc = GetApi().bind_blob(handle_, index, value.empty() ? "" : value.data(),
                                       static_cast<int>(value.size()), SqliteTransient());
    if (rc != kSqliteOk) throw MakeError(databaseHandle_, "Failed to bind SQLite BLOB value");
}

void Database::Statement::Bind(const int index, std::nullptr_t) {
    const auto rc = GetApi().bind_null(handle_, index);
    if (rc != kSqliteOk) {
        throw MakeError(databaseHandle_, "Failed to bind SQLite null value");
    }
}

void Database::Statement::Bind(const int index, const long long value) {
    const auto rc = GetApi().bind_int64(handle_, index, value);
    if (rc != kSqliteOk) {
        throw MakeError(databaseHandle_, "Failed to bind SQLite int64 value");
    }
}

void Database::Statement::Bind(const int index, const int value) {
    const auto rc = GetApi().bind_int(handle_, index, value);
    if (rc != kSqliteOk) {
        throw MakeError(databaseHandle_, "Failed to bind SQLite int value");
    }
}

void Database::Statement::Bind(const int index, const bool value) {
    Bind(index, value ? 1 : 0);
}

bool Database::Statement::Step() {
    const auto rc = GetApi().step(handle_);
    if (rc == kSqliteRow) {
        return true;
    }
    if (rc == kSqliteDone) {
        return false;
    }
    throw MakeError(databaseHandle_, "Failed to step SQLite statement");
}

void Database::Statement::Execute() {
    const auto rc = GetApi().step(handle_);
    if (rc != kSqliteDone) {
        throw MakeError(databaseHandle_, "Failed to execute SQLite statement");
    }
}

int Database::Statement::ExecuteChanges() {
    Execute();
    return GetApi().changes(databaseHandle_);
}

void Database::Statement::Reset() {
    const auto resetRc = GetApi().reset(handle_);
    const auto bindingsRc = GetApi().clear_bindings(handle_);
    if (resetRc != kSqliteOk || bindingsRc != kSqliteOk) {
        throw MakeError(databaseHandle_, "Failed to reset SQLite statement");
    }
}

std::optional<int> Database::HistoryTextByteCount(const long long id) const {
    const auto blob = OpenHistoryTextBlob(handle_, id);
    if (!blob) return std::nullopt;
    return GetApi().blob_bytes(blob.get());
}

// Never expose an orphaned side row. The caller pins the same snapshot for
// marker lookup, read-only BLOB access and any subsequent projection.
std::optional<Database::HistoryFrame> Database::OpenHistoryFrame(long long id) const {
    auto marker = Prepare(L"SELECT 1 FROM main.history_items h JOIN main.history_bodies b ON b.doc=h.id "
                          L"WHERE h.id=? AND length(h.text_z)=0 AND typeof(b.frame)='blob'");
    marker.Bind(1, id);
    if (!marker.Step()) return {};
    const auto& api = GetApi();
    sqlite3_blob* raw = nullptr;
    const int rc = api.blob_open(handle_, "main", "history_bodies", "frame", id, 0, &raw);
    if (rc != kSqliteOk || !raw) {
        if (raw) api.blob_close(raw);
        throw MakeError(handle_, "Failed to open history body frame");
    }
    return HistoryFrame(*this, raw);
}

Database::HistoryFrame::HistoryFrame(const Database& db, sqlite3_blob* blob)
    : inspection_(db.inspection_), blob_(blob, GetApi().blob_close), bytes_(GetApi().blob_bytes(blob)) {}

std::string_view Database::HistoryFrame::Next() {
    if (!blob_ || offset_ == bytes_) return {};
    const int length = std::min(256 * 1024, bytes_ - offset_);
    if (!buffer_) buffer_.reset(new char[length]);
    if (GetApi().blob_read(blob_.get(), buffer_.get(), length, offset_) != kSqliteOk)
        throw std::runtime_error("Failed to read history body frame");
    offset_ += length;
    return {buffer_.get(), static_cast<size_t>(length)};
}

std::optional<std::wstring> Database::TryReadLargeHistoryText(
    const long long id, std::chrono::steady_clock::time_point* loadStart) const {
    static_assert(sizeof(wchar_t) == 2, "Native Windows UTF-16 required");
    const auto blob = OpenHistoryTextBlob(handle_, id);
    if (!blob) return std::nullopt;
    const auto& api = GetApi();
    const int bytes = api.blob_bytes(blob.get());
    if (bytes <= 64 * 1024 || bytes > 64 * 1024 * 1024 || (bytes & 1)) return std::nullopt;
    auto encoding = Prepare(L"PRAGMA main.encoding");
    if (!encoding.Step() || encoding.ColumnText(0) != L"UTF-16le") return std::nullopt;
    auto type = Prepare(L"SELECT 1 FROM main.history_items WHERE id=? AND item_kind='text' AND typeof(text_content)='text'");
    type.Bind(1, id);
    if (!type.Step()) return std::nullopt;

    if (loadStart) *loadStart = std::chrono::steady_clock::now();
    constexpr int chunkBytes = 64 * 1024;
    auto chunk = std::make_unique<wchar_t[]>(chunkBytes / sizeof(wchar_t));
    std::wstring text;
    text.reserve(bytes / sizeof(wchar_t));
    bool trailingHigh = false;
    for (int pos = 0; pos < bytes;) {
        if (IsCancellationRequested()) throw std::runtime_error("History preview read cancelled");
        const int count = std::min(chunkBytes, bytes - pos);
        if (api.blob_read(blob.get(), chunk.get(), count, pos) != kSqliteOk)
            throw MakeError(handle_, "Failed to read history preview text");
        auto* unchecked = chunk.get();
        auto* end = unchecked + count / sizeof(wchar_t);
        if (pos == 0 && *unchecked == 0xfeff) return std::nullopt;
        if (trailingHigh && (*unchecked++ & 0xfc00) != 0xdc00) return std::nullopt;
        pos += count;
        trailingHigh = pos < bytes && (end[-1] & 0xfc00) == 0xd800;
        if (trailingHigh) --end; // Validate its low unit at the beginning of the next read.
        while (unchecked != end) {
            auto* blockEnd = end;
            if (end - unchecked >= 32) {
                blockEnd = unchecked + 32;
                // Every surrogate and U+FFFE/U+FFFF has all 0xD800 bits set. A missing bit proves all 32 units ordinary.
                unsigned short bits = 0;
                for (auto* p = unchecked; p != blockEnd; ++p) bits |= *p;
                if ((bits & 0xd800) != 0xd800) { unchecked = blockEnd; continue; }
            }
            do {
                const unsigned u = *unchecked++;
                if (u < 0xd800 || (u >= 0xe000 && u < 0xfffe)) continue;
                if (u >= 0xdc00 || unchecked == end || (*unchecked++ & 0xfc00) != 0xdc00) return std::nullopt;
            } while (unchecked < blockEnd); // A validated pair may consume the first unit of the next block.
        }
        text.append(chunk.get(), count / sizeof(wchar_t)); // No full-size preliminary zero fill.
    }
    if (IsCancellationRequested()) throw std::runtime_error("History preview read cancelled");
    return text;
}

// Caller pins the snapshot and verifies the database encoding and column storage class.
std::wstring Database::TryHistoryProjectionPrefix(long long id, int chars, const std::wstring& query,
                                                 const std::wstring& encoding, bool* largeBody) const {
    constexpr int budget = 64 * 1024;
    if (largeBody) *largeBody = false;
    if (chars <= 0 || chars > (budget - 4) / 4 || query.empty() || query.size() > 220) return {};
    if (query.front() == 0xfeff || query.front() == 0xfffe ||
        !::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, query.data(), static_cast<int>(query.size()), nullptr, 0, nullptr, nullptr)) return {};
    const auto& api = GetApi();
    const auto blob = OpenHistoryTextBlob(handle_, id);
    if (!blob) return {};
    const int bytesInBody = api.blob_bytes(blob.get());
    if (largeBody) *largeBody = bytesInBody > budget;
    if (bytesInBody <= budget) return {};
    std::string bytes(budget + 1, '\0');
    if (api.blob_read(blob.get(), bytes.data(), budget + 1, 0) != kSqliteOk)
        throw MakeError(handle_, "Failed to read history text prefix");
    std::wstring prefix;
    if (encoding == L"UTF-8") {
        int used = budget;
        while (used && (static_cast<unsigned char>(bytes[used]) & 0xc0) == 0x80) --used;
        const int size = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), used, nullptr, 0);
        if (!size) return {};
        prefix.resize(size);
        if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), used, prefix.data(), size) != size) return {};
    } else if (encoding == L"UTF-16le" || encoding == L"UTF-16be") {
        prefix.resize(budget / sizeof(wchar_t));
        std::memcpy(prefix.data(), bytes.data(), budget);
        if (encoding == L"UTF-16be") for (auto& ch : prefix) ch = static_cast<wchar_t>(ch >> 8 | ch << 8);
        if (prefix.back() >= 0xd800 && prefix.back() <= 0xdbff) prefix.pop_back();
        if (!::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, prefix.data(), static_cast<int>(prefix.size()), nullptr, 0, nullptr, nullptr)) return {};
    } else return {};
    if (prefix.size() < 2u * chars || prefix.front() == 0xfeff || prefix.find_first_of(L"\ufffe\uffff") != prefix.npos ||
        prefix.find(L'\0') != prefix.npos) return {};
    const auto hit = std::search(prefix.begin(), prefix.end(), query.begin(), query.end(), [](wchar_t a, wchar_t b) {
        return (a >= L'A' && a <= L'Z' ? a + (L'a' - L'A') : a) == b;
    });
    // Two UTF-16 units per scalar conservatively cover both substr() and its trailing-ellipsis lookahead.
    if (prefix.end() - hit < 2 * 221) return {};
    return prefix;
}

std::wstring Database::Statement::ColumnText(const int index) const {
    const auto& api = GetApi();
    const auto* raw = static_cast<const wchar_t*>(api.column_text16(handle_, index));
    if (!raw) {
        // A column conversion can run out of memory after Step succeeded.
        // Check before any other SQLite call can replace the error code.
        if ((api.errcode(databaseHandle_) & 0xff) == kSqliteNoMem) throw std::bad_alloc();
        return {};
    }
    const auto bytes = api.column_bytes16(handle_, index);
    return std::wstring(raw, static_cast<size_t>(bytes) / sizeof(wchar_t));
}

std::string_view Database::Statement::ColumnBlob(const int index) const {
    const auto& api = GetApi();
    constexpr int kSqliteBlob = 4;
    if (api.column_type(handle_, index) != kSqliteBlob) throw std::runtime_error("Expected a BLOB column");
    const auto* p = static_cast<const char*>(api.column_blob(handle_, index));
    if (!p && (api.errcode(databaseHandle_) & 0xff) == kSqliteNoMem) throw std::bad_alloc();
    const int n = api.column_bytes(handle_, index);
    if (!p && n) throw std::bad_alloc();
    return n ? std::string_view(p, static_cast<size_t>(n)) : std::string_view{};
}

long long Database::Statement::ColumnInt64(const int index) const {
    return GetApi().column_int64(handle_, index);
}

int Database::Statement::ColumnInt(const int index) const {
    return GetApi().column_int(handle_, index);
}

}  // namespace winclipboardx
