#pragma once

#include <windows.h>
#include <string>

struct sqlite3;

namespace winclipboardx {
class Database;

void RegisterBodyScreen(sqlite3* db, HMODULE sqliteModule);
// One-time v6 migration, inside its write transaction, while all bodies are raw.
void CreateBodyScreen(Database& db);
// Prepend to the history packer's INSERT/UPDATE trigger bodies. Run for each
// logical replacement (including NULL/non-text), not its internal clearing UPDATE.
std::string BodyScreenRefreshSql();
// SQL expressions, not values. Qualify the outer history id; supply the actual
// literal (not a LIKE pattern). False rules out the BODY only; true needs exact checking.
std::wstring BodyScreenMayContainSql(const std::wstring& idExpr, const std::wstring& literalExpr);
} // namespace winclipboardx
