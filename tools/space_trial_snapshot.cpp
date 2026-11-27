// Standalone experiment only. Compile this TU instead of Database.cpp, and link
// Schema.cpp, AppPaths.cpp and DataRootLocator.cpp with the project's usual
// dependencies. The parent owns and cleans the private experiment directory.
#include "../src/storage/Database.cpp"
#include "app/AppPaths.h"
#include "app/DataRootLocator.h"

#include <iostream>
#include <cwctype>

namespace winclipboardx {
namespace {
void Require(bool ok) { if (!ok) throw std::runtime_error("probe failure"); }

struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

std::wstring DirectoryPath(const std::filesystem::path& path, Handle& pin) {
    pin.value = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    Require(pin.value != INVALID_HANDLE_VALUE);
    BY_HANDLE_FILE_INFORMATION info{};
    Require(GetFileInformationByHandle(pin.value, &info) &&
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT));
    return InspectionPath(pin.value);
}

bool EqualPath(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
bool Contains(const std::wstring& parent, const std::wstring& child) {
    if (EqualPath(parent, child)) return true;
    auto prefix = parent;
    if (prefix.back() != L'\\') prefix += L'\\';
    return child.size() >= prefix.size() && EqualPath(prefix, child.substr(0, prefix.size()));
}
bool GuidName(const std::wstring& name) {
    if (name.size() != 48 || name.substr(0, 12) != L"space-trial-") return false;
    for (size_t i = 0; i < 36; ++i) {
        const auto c = name[i + 12];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != L'-') return false; }
        else if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F'))) return false;
    }
    return true;
}

struct Source {
    PinnedFile main, journal, wal, shm;
    sqlite3* db = nullptr;
    sqlite3* probe = nullptr;
    SqliteFile* mapped = nullptr;
    ~Source() {
        const auto& api = GetApi();
        if (db) api.close(db);
        if (mapped) { mapped->methods->shmUnmap(mapped, 0); mapped->methods->unlock(mapped, 0); }
        if (probe) api.close(probe);
    }
    void Open(const std::wstring& path, const std::wstring& expectedDirectory) {
        constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        auto rc = main.Open(path, FILE_SHARE_READ);
        const bool active = rc == ERROR_SHARING_VIOLATION;
        if (active) rc = main.Open(path, share);
        Require(rc == ERROR_SUCCESS);
        const auto resolved = InspectionPath(main.handle);
        Require(EqualPath(std::filesystem::path(resolved).parent_path().wstring(), expectedDirectory));
        rc = journal.Open(resolved + L"-journal", FILE_SHARE_READ);
        Require((rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND) && !journal.NonEmpty());
        rc = wal.Open(resolved + L"-wal", active ? share : FILE_SHARE_READ);
        const auto uri = InspectionUri(resolved, active);
        const auto& api = GetApi();
        Require(LoadProc<int (*)()>(api.module, "sqlite3_libversion_number")() >= 3022000);
        const auto config = LoadProc<int (*)(sqlite3*, int, ...)>(api.module, "sqlite3_db_config");
        if (active) {
            Require(rc == ERROR_SUCCESS && shm.Open(resolved + L"-shm", share) == ERROR_SUCCESS);
            const auto control = LoadProc<int (*)(sqlite3*, const char*, int, void*)>(api.module, "sqlite3_file_control");
            SqliteFile* file = nullptr;
            Require(api.open_v2(WideToUtf8(uri).c_str(), &probe, kSqliteOpenReadOnly | kSqliteOpenUri, "win32") == kSqliteOk && probe);
            Require(config(probe, kSqliteNoCheckpointOnClose, 1, static_cast<int*>(nullptr)) == kSqliteOk);
            Require(control(probe, "main", kSqliteFilePointer, &file) == kSqliteOk && file && file->methods &&
                    file->methods->version >= 2 && file->methods->lock && file->methods->unlock &&
                    file->methods->shmMap && file->methods->shmUnmap);
            Require(file->methods->lock(file, kSqliteLockShared) == kSqliteOk);
            mapped = file;
            void volatile* region = nullptr;
            Require(file->methods->shmMap(file, 0, kWalIndexPageSize, 0, &region) == kSqliteReadOnly && region);
        } else Require((rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND) && !wal.NonEmpty());
        Require(api.open_v2(WideToUtf8(uri).c_str(), &db, kSqliteOpenReadOnly | kSqliteOpenUri, "win32") == kSqliteOk && db);
        Require(config(db, kSqliteNoCheckpointOnClose, 1, static_cast<int*>(nullptr)) == kSqliteOk);
        Require(api.exec(db, "PRAGMA temp_store=MEMORY; PRAGMA query_only=ON; BEGIN", nullptr, nullptr, nullptr) == kSqliteOk);
    }
};

long long Scalar(sqlite3* db, const wchar_t* sql) {
    const auto& api = GetApi();
    sqlite3_stmt* stmt = nullptr;
    Require(api.prepare16_v2(db, sql, -1, &stmt, nullptr) == kSqliteOk && stmt);
    const int rc = api.step(stmt);
    const auto value = rc == kSqliteRow ? api.column_int64(stmt, 0) : 0;
    const int end = rc == kSqliteRow ? api.step(stmt) : rc;
    const int fin = api.finalize(stmt);
    Require(rc == kSqliteRow && end == kSqliteDone && fin == kSqliteOk);
    return value;
}
struct Counts { long long history, favorites, sources, pages, pageSize; };
Counts Measure(sqlite3* db) {
    return {Scalar(db, L"SELECT count(*) FROM main.history_items"),
            Scalar(db, L"SELECT count(*) FROM main.favorites"),
            Scalar(db, L"SELECT count(DISTINCT source_app) FROM main.history_items WHERE source_app IS NOT NULL AND source_app<>''"),
            Scalar(db, L"PRAGMA main.page_count"), Scalar(db, L"PRAGMA main.page_size")};
}
void Integrity(sqlite3* db) {
    const auto& api = GetApi();
    sqlite3_stmt* stmt = nullptr;
    Require(api.prepare16_v2(db, L"PRAGMA main.integrity_check", -1, &stmt, nullptr) == kSqliteOk && stmt);
    const int rc = api.step(stmt);
    const auto text = rc == kSqliteRow ? static_cast<const wchar_t*>(api.column_text16(stmt, 0)) : nullptr;
    const bool ok = text && std::wstring(text) == L"ok";
    const int end = rc == kSqliteRow ? api.step(stmt) : rc;
    const int fin = api.finalize(stmt);
    Require(ok && end == kSqliteDone && fin == kSqliteOk);
}
struct Destination {
    sqlite3* db = nullptr;
    ~Destination() { if (db) GetApi().close(db); }
};

void Run(const wchar_t* arg) {
    const auto length = GetEnvironmentVariableW(L"PI_SCRATCH_DIR", nullptr, 0);
    Require(length > 1);
    std::wstring scratch(length, L'\0');
    const auto used = GetEnvironmentVariableW(L"PI_SCRATCH_DIR", scratch.data(), length);
    Require(used && used < length); scratch.resize(used);
    const std::filesystem::path input(arg), scratchInput(scratch);
    Require(input.is_absolute() && scratchInput.is_absolute() && GuidName(input.filename().wstring()));
    Handle parent, directory, sourceDirectory;
    const auto parentPath = DirectoryPath(scratchInput, parent);
    const auto targetPath = DirectoryPath(input, directory);
    Require(EqualPath(input.wstring(), targetPath));
    Require(EqualPath(std::filesystem::path(targetPath).parent_path().wstring(), parentPath));
    Require(std::filesystem::is_empty(input));
    const auto activeRoot = DataRootLocator::ResolveActiveDataDirectory(AppPaths::BootstrapPath(), AppPaths::DefaultDataDirectory());
    Require(!activeRoot.empty());
    const auto sourcePath = DirectoryPath(activeRoot, sourceDirectory);
    Require(!Contains(sourcePath, targetPath) && !Contains(targetPath, sourcePath));
    const wchar_t* grant = _wgetenv(L"WCX_SPACE_TRIAL_RUN");
    Require(grant && input.filename().wstring() == std::wstring(L"space-trial-") + grant);
    Require(std::filesystem::is_regular_file(std::filesystem::path(parentPath) / L"space-priority.spent"));
    Handle claim;
    claim.value = CreateFileW((std::filesystem::path(parentPath) / L"space-priority.claimed").c_str(),
                              GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    Require(claim.value != INVALID_HANDLE_VALUE);
    Source source;
    source.Open(AppPaths::DatabasePathForTest(sourcePath), sourcePath);
    Require(Scalar(source.db, L"PRAGMA query_only") == 1 && GetApi().get_autocommit(source.db) == 0);
    const auto before = Measure(source.db); // First read fixes the transaction snapshot.
    std::cout << "snapshot_stage=source_pinned" << std::endl;
    const auto output = (std::filesystem::path(targetPath) / L"snapshot.db").wstring();
    Handle created;
    created.value = CreateFileW(output.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    Require(created.value != INVALID_HANDLE_VALUE);
    const auto& api = GetApi();
    Destination dest;
    Require(api.open_v2(WideToUtf8(output).c_str(), &dest.db, kSqliteOpenReadWrite, "win32") == kSqliteOk && dest.db);
    Require(api.exec(dest.db, "PRAGMA temp_store=MEMORY", nullptr, nullptr, nullptr) == kSqliteOk);
    auto* backup = api.backup_init(dest.db, "main", source.db, "main");
    Require(backup != nullptr);
    const int step = api.backup_step(backup, -1);
    const int finish = api.backup_finish(backup);
    Require(step == kSqliteDone && finish == kSqliteOk);
    Require(api.exec(source.db, "ROLLBACK", nullptr, nullptr, nullptr) == kSqliteOk);
    // Rollback journal mode on the disposable destination only; hand off a self-contained closed file.
    Require(api.exec(dest.db, "PRAGMA journal_mode=DELETE", nullptr, nullptr, nullptr) == kSqliteOk);
    std::cout << "snapshot_stage=backup_complete" << std::endl;
    Integrity(dest.db);
    const auto after = Measure(dest.db);
    Require(before.history == after.history && before.favorites == after.favorites &&
            before.sources == after.sources && before.pages == after.pages && before.pageSize == after.pageSize);
    Require(api.close(dest.db) == kSqliteOk); dest.db = nullptr;
    std::cout << "history_count=" << before.history << " favorite_count=" << before.favorites
              << " distinct_source_count=" << before.sources << " main_pages=" << before.pages
              << " page_size=" << before.pageSize << " integrity=ok counts=match receipt=success\n";
}
} // namespace
} // namespace winclipboardx

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc != 2) { std::cerr << "receipt=invalid_arguments\n"; return 2; }
        winclipboardx::Run(argv[1]);
        return 0;
    } catch (...) {
        std::cout << "receipt=snapshot_failure\n";
        return 1;
    }
}
