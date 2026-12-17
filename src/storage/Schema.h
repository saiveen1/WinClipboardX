#pragma once

namespace winclipboardx {

class Database;

extern const char* kSchemaSql;
inline constexpr int kCurrentSchemaVersion = 7;

void ConfigureDatabaseConnection(Database& db, bool writable);
void EnsureSchema(Database& db);
// Verify the unmodified history layout inside a capture write transaction.
bool CanInsertPackedHistory(Database& db);
// Verify the unmodified favorites layout inside a save transaction.
bool CanWritePackedFavorite(Database& db);
// Post-commit only, on a writable v7 connection. False below 256 KiB free;
// true after a verified VACUUM and checkpoint. Errors (including busy) throw.
bool CompactBodyStore(Database& db);

}  // namespace winclipboardx
