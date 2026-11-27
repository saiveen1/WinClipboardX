#include "storage/Database.h"
#include "storage/DataMaintenance.h"
#include "storage/Schema.h"
#include "storage/HistoryBodySql.h"
#include <filesystem>
#include <iostream>
#include <stdexcept>

using namespace winclipboardx;
namespace {
long long Scalar(Database& db, const std::wstring& sql) {
    auto statement = db.Prepare(sql);
    if (!statement.Step()) throw std::runtime_error("Expected an aggregate result");
    return statement.ColumnInt64(0);
}
void Integrity(Database& db) {
    auto check = db.Prepare(L"PRAGMA integrity_check");
    if (!check.Step() || check.ColumnText(0) != L"ok") throw std::runtime_error("Database integrity check failed");
}
}

// Run only with WinClipboardX stopped. The mandatory backup is created before
// migrations or merging. Reports counts/sizes only, never clipboard contents.
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc != 3) {
            std::cerr << "Usage: compact_text_history.exe <database> <new-backup-file>\n";
            return 2;
        }
        const std::filesystem::path path(argv[1]), backup(argv[2]);
        if (std::filesystem::exists(backup)) throw std::runtime_error("Backup path must be new");
        auto db = Database::OpenFile(path.wstring(), {DatabaseOpenMode::ReadWrite, false});
        Integrity(*db);
        db->BackupToFile(backup.wstring());
        {
            auto saved = Database::OpenFile(backup.wstring(), {DatabaseOpenMode::ReadOnly, false});
            Integrity(*saved);
        }
        const auto before = std::filesystem::file_size(path);
        const auto initialRows = Scalar(*db, L"SELECT count(*) FROM history_items");
        // Verify distinct text bodies and user-edited favorite fields survive.
        const auto texts = [&] { return L"SELECT DISTINCT " + LogicalBodySql(HasPackedBodies(*db), BodyStore::History) +
            L" COLLATE BINARY AS content FROM history_items WHERE item_kind='text'"; };
        const auto favorites = [&] { return L"SELECT id,title,note,item_kind," + LogicalBodySql(HasPackedBodies(*db), BodyStore::Favorite) +
            L" AS text_content,image_rel_path,thumb_rel_path,group_name,search_terms,order_rank,paste_count,created_at,updated_at FROM favorites"; };
        db->Prepare(L"CREATE TEMP TABLE compact_unique_before AS " + texts()).Execute();
        db->Prepare(L"CREATE TEMP TABLE compact_favorites_before AS " + favorites()).Execute();
        EnsureSchema(*db);
        const auto merged = DataMaintenanceService(*db).MergeExactTextHistory();
        const auto differs = [&](const std::wstring& left, const std::wstring& right) {
            return Scalar(*db, L"SELECT EXISTS(" + left + L" EXCEPT " + right + L")") != 0;
        };
        if (differs(L"SELECT content FROM compact_unique_before", texts()) ||
            differs(texts(), L"SELECT content FROM compact_unique_before") ||
            differs(L"SELECT * FROM compact_favorites_before", favorites()) ||
            differs(favorites(), L"SELECT * FROM compact_favorites_before")) {
            throw std::runtime_error("Post-merge content verification failed; original database is backed up");
        }
        db->Execute("DROP TABLE compact_unique_before");
        db->Execute("DROP TABLE compact_favorites_before");
        db->Execute("INSERT INTO history_fts(history_fts,rank) VALUES('integrity-check',1)");
        db->Execute("INSERT INTO favorites_fts(favorites_fts,rank) VALUES('integrity-check',1)");
        db->Execute("INSERT INTO history_fts(history_fts) VALUES('optimize')");
        db->Execute("PRAGMA wal_checkpoint(TRUNCATE)");
        db->Execute("VACUUM");
        db->Execute("PRAGMA wal_checkpoint(TRUNCATE)");
        Integrity(*db);
        const auto finalRows = Scalar(*db,L"SELECT count(*) FROM history_items");
        db.reset();
        std::cout << "before_bytes=" << before << " after_bytes=" << std::filesystem::file_size(path)
                  << " before_rows=" << initialRows << " after_rows=" << finalRows
                  << " removed_exact_duplicates=" << merged.removedRows
                  << " merged_groups=" << merged.mergedGroups
                  << " relinked_favorites=" << merged.relinkedFavorites
                  << " integrity=ok unique_texts=preserved favorites=preserved\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
