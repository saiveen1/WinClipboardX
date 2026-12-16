#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

struct sqlite3;
struct sqlite3_blob;
struct sqlite3_stmt;

namespace winclipboardx {

enum class DatabaseOpenMode {
    ReadWriteCreate,
    ReadWrite,
    ReadOnly,
};

struct DatabaseOpenOptions {
    DatabaseOpenMode mode = DatabaseOpenMode::ReadWriteCreate;
    bool ensureSchema = true;
};

struct DatabaseCancellation {
    std::function<bool()> check;
    bool Requested() const noexcept {
        try { return check && check(); }
        catch (...) { return true; }
    }
};

struct DatabaseChangeToken {
    long long dataVersion = 0;
    long long totalChanges = 0;
    unsigned long long connectionSerial = 0; // SQLite counters alone are not comparable across open handles.

    bool operator==(const DatabaseChangeToken& other) const noexcept {
        return connectionSerial == other.connectionSerial && dataVersion == other.dataVersion && totalChanges == other.totalChanges;
    }
};

class Database {
    struct InspectionFiles;

public:
    class HistoryFrame {
    public:
        HistoryFrame(HistoryFrame&&) noexcept = default;
        HistoryFrame& operator=(HistoryFrame&&) = delete;
        int Size() const noexcept { return bytes_; }
        std::string_view Next(); // Borrowed until the next read or destruction, empty at EOF.
        void Rewind() noexcept { offset_ = 0; } // Restart the same pinned BLOB, not a new lookup.

    private:
        friend class Database;
        HistoryFrame(const Database& db, sqlite3_blob* blob);
        std::shared_ptr<InspectionFiles> inspection_; // Release only after closing the BLOB.
        std::unique_ptr<sqlite3_blob, int (*)(sqlite3_blob*)> blob_;
        std::unique_ptr<char[]> buffer_;
        int bytes_ = 0, offset_ = 0;
    };

    class Statement {
    public:
        Statement(Statement&& other) noexcept;
        Statement& operator=(Statement&& other) noexcept;
        ~Statement();

        Statement(const Statement&) = delete;
        Statement& operator=(const Statement&) = delete;

        void Bind(int index, const std::wstring& value);
        void BindBlob(int index, std::string_view value); // Copies the bytes, including embedded NULs.
        void Bind(int index, std::nullptr_t);
        void Bind(int index, long long value);
        void Bind(int index, int value);
        void Bind(int index, bool value);

        bool Step();
        void Execute();
        int ExecuteChanges(); // Number of rows directly affected by this DML statement.
        void Reset();

        std::wstring ColumnText(int index) const;
        // Borrowed until the column is converted, stepped, reset or finalized. Reject non-BLOBs.
        std::string_view ColumnBlob(int index) const;
        long long ColumnInt64(int index) const;
        int ColumnInt(int index) const;

    private:
        friend class Database;

        Statement(const Database& db, sqlite3_stmt* handle);

        sqlite3* databaseHandle_{nullptr};
        sqlite3_stmt* handle_{nullptr};
        std::shared_ptr<InspectionFiles> inspection_;
    };

    ~Database();
    Database(Database&& other) noexcept;
    Database& operator=(Database&& other) noexcept;

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    static std::unique_ptr<Database> OpenFile(
        const std::wstring& path,
        DatabaseOpenOptions options = {});
    // Refuses a store unless it can read without modifying the main file or its sidecars.
    static std::unique_ptr<Database> OpenForInspection(const std::wstring& path);
    static std::unique_ptr<Database> OpenInMemory(DatabaseOpenOptions options = {});

    std::unique_ptr<Database> Clone(
        DatabaseOpenOptions options = {DatabaseOpenMode::ReadWrite, false}) const;

    Statement Prepare(const std::wstring& sql) const;
    std::optional<int> HistoryTextByteCount(long long id) const; // Read the storage size without materializing the field.
    // The caller pins the read snapshot. Nullopt means use native SQLite column decoding instead.
    std::optional<std::wstring> TryReadLargeHistoryText(long long id, std::chrono::steady_clock::time_point* loadStart) const;
    std::optional<HistoryFrame> OpenHistoryFrame(long long id) const;
    std::wstring TryHistoryProjectionPrefix(long long id, int chars, const std::wstring& query,
                                            const std::wstring& encoding, bool* largeBody = nullptr) const;
    void Execute(const char* sql) const;
    long long LastInsertRowId() const;
    DatabaseChangeToken ChangeToken() const;
    bool IsAutocommit() const;
    void SetCancellationCheck(std::function<bool()> check);
    bool IsCancellationRequested() const noexcept;
    void BackupToFile(const std::wstring& path) const;
    const std::wstring& ConnectionLocation() const noexcept;
    bool UsesUriLocation() const noexcept;

private:
    friend class HistoryRepository;
    enum class HistorySql { InsertText, RefreshCapturedText, FingerprintCandidates, SetBodyFrame };
    struct PendingHistoryStatement {
        const HistorySql kind;
        Statement statement;
    };
    PendingHistoryStatement TakeHistoryStatement(HistorySql kind);
    static constexpr size_t kMinPackedCaptureUnits = 128u * 1024 / sizeof(wchar_t);
    // The source must outlive the checked-out insert and stay unchanged until its bindings are cleared.
    static void BindHistoryInsertBody(Statement& insert, const std::wstring& body);
    static void BindHistoryInsertBody(Statement&, const std::wstring&&) = delete;
    void ReturnHistoryStatement(PendingHistoryStatement pending) noexcept;

    static std::unique_ptr<Database> OpenAndInitialize(
        const std::wstring& location,
        const char* failureContext,
        const DatabaseOpenOptions& options,
        bool uriLocation,
        std::shared_ptr<InspectionFiles> inspection = {});

    Database(sqlite3* handle, std::wstring location, bool uriLocation);
    void Close() noexcept;
    static int CheckCancellation(void* context) noexcept;

    sqlite3* handle_{nullptr};
    unsigned long long connectionSerial_ = 0;
    std::wstring location_{};
    bool uriLocation_ = false;
    // Keep the callback slot stable across moves and replacement of the active job.
    std::shared_ptr<DatabaseCancellation> cancellation_ = std::make_shared<DatabaseCancellation>();
    std::shared_ptr<InspectionFiles> inspection_;
    std::mutex historyStatementMutex_;
    std::array<std::optional<Statement>, 4> idleHistoryStatements_{};
};

}  // namespace winclipboardx
