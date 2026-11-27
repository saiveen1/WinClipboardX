// Operator-only v5/v6 -> v7 upgrade; sources are never selected by a caller-supplied path.
#include "app/AppPaths.h"
#include "app/DataRootLocator.h"
#include "platform/SingleInstance.h"
#include "storage/Database.h"
#include "storage/HistoryBodySql.h"
#include "storage/Schema.h"
#include "../tests/LegacySchemaFixture.h"

#include <windows.h>
#include <aclapi.h>
#include <filesystem>
#include <cstdio>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace winclipboardx;
namespace {
static_assert(kCurrentSchemaVersion == 7, "Review the operator helper for the next migration");
void Require(bool condition) { if (!condition) throw std::runtime_error("precondition failed"); }
void Stage(const char* name) {
    SYSTEMTIME t{}; GetSystemTime(&t); char stamp[40]{};
    std::snprintf(stamp,sizeof(stamp),"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
        unsigned(t.wYear),unsigned(t.wMonth),unsigned(t.wDay),unsigned(t.wHour),unsigned(t.wMinute),unsigned(t.wSecond),unsigned(t.wMilliseconds));
    std::cout << name << " utc=" << stamp << std::endl;
}
struct Close { void operator()(HANDLE h) const { CloseHandle(h); } };
using Handle = std::unique_ptr<void, Close>;
constexpr DWORD shared = FILE_SHARE_READ | FILE_SHARE_WRITE; // Never share deletion/rename.
Handle Pin(const fs::path& path, DWORD access, DWORD share, bool directory = false,
           bool optional = false, DWORD creation = OPEN_EXISTING) {
    auto h = CreateFileW(path.c_str(), access, share, nullptr, creation,
        FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr);
    if (h == INVALID_HANDLE_VALUE && optional && GetLastError() == ERROR_FILE_NOT_FOUND) return {};
    Require(h != INVALID_HANDLE_VALUE);
    Handle pin(h);
    BY_HANDLE_FILE_INFORMATION info{};
    Require(GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h, &info) &&
        !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory &&
        (directory || info.nNumberOfLinks == 1));
    return pin;
}
bool Nonempty(const Handle& pin) {
    LARGE_INTEGER size{};
    Require(!pin || GetFileSizeEx(pin.get(), &size));
    return size.QuadPart != 0;
}
// Measure the offline store, not SQLite's page count. Include empty/absent sidecars as zero.
unsigned long long Footprint(const fs::path& source, const char* when) {
    unsigned long long total = 0;
    for (auto suffix : {L"", L"-wal", L"-shm", L"-journal"}) {
        auto pin = Pin(source.wstring()+suffix,FILE_READ_ATTRIBUTES,shared,false,*suffix != 0);
        BY_HANDLE_FILE_INFORMATION info{};
        Require(!pin || GetFileInformationByHandle(pin.get(), &info));
        auto bytes = (static_cast<unsigned long long>(info.nFileSizeHigh)<<32) | info.nFileSizeLow;
        total += bytes;
        std::cout << "footprint=" << when << " file=" << (!*suffix ? "main" : suffix[1]==L'w' ? "wal" : suffix[1]==L's' ? "shm" : "journal")
                  << " present=" << static_cast<bool>(pin) << " bytes=" << bytes << " mtime_filetime="
                  << ((static_cast<unsigned long long>(info.ftLastWriteTime.dwHighDateTime)<<32) | info.ftLastWriteTime.dwLowDateTime) << std::endl;
    }
    return total;
}
// Refuse namespaces, ADS, DOS-normalized components and reparse-point traversal.
// Hold every directory by handle across both SQLite opens, including the handoff to the writer.
std::vector<Handle> PinParents(const fs::path& path) {
    Require(path.is_absolute() && path.root_name().native().size() == 2 &&
            path.root_name().native()[1] == L':' && GetDriveTypeW(path.root_path().c_str()) == DRIVE_FIXED);
    for (const auto& component : path.relative_path()) {
        const auto& s = component.native();
        Require(!s.empty() && s.back() != L'.' && s.back() != L' ' &&
                s.find_first_of(L":*?\"<>|") == std::wstring::npos);
    }
    std::vector<Handle> pins;
    auto parent = path.root_path();
    pins.push_back(Pin(parent, FILE_READ_ATTRIBUTES, shared, true));
    for (const auto& component : path.parent_path().relative_path()) {
        parent /= component;
        pins.push_back(Pin(parent, FILE_READ_ATTRIBUTES | READ_CONTROL, shared, true));
    }
    return pins;
}
bool Below(const fs::path& dir, const fs::path& root) {
    for (auto p = dir;; p = p.parent_path()) {
        if (fs::equivalent(p, root)) return true;
        if (p == p.root_path()) return false;
    }
}
// Destination is provisioned outside sync folders by the operator. Check that
// its ACL and the actually created file grant access only to this user, SYSTEM or administrators.
void Private(HANDLE object) {
    HANDLE raw{};
    Require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw) != FALSE);
    Handle token(raw);
    DWORD bytes{};
    GetTokenInformation(raw, TokenUser, nullptr, 0, &bytes);
    Require(bytes != 0);
    std::vector<BYTE> buffer(bytes);
    Require(GetTokenInformation(raw, TokenUser, buffer.data(), bytes, &bytes) != FALSE);
    auto user = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
    auto trusted = [&](PSID sid) { return sid && (EqualSid(user, sid) ||
        IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid)); };
    PSID owner{}; PACL acl{}; PSECURITY_DESCRIPTOR descriptor{};
    Require(GetSecurityInfo(object, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &owner, nullptr, &acl, nullptr, &descriptor) == ERROR_SUCCESS);
    const auto freeDescriptor = [](void* p) { LocalFree(static_cast<HLOCAL>(p)); };
    std::unique_ptr<void, decltype(freeDescriptor)> release(descriptor, freeDescriptor);
    Require(trusted(owner) && acl && IsValidAcl(acl) && acl->AceCount > 0);
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void* ace{};
        Require(GetAce(acl, i, &ace) != FALSE);
        auto* allow = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        Require(allow->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && trusted(&allow->SidStart));
    }
}
long long Number(Database& db, const std::wstring& sql) {
    auto q = db.Prepare(sql); Require(q.Step()); auto n = q.ColumnInt64(0); Require(!q.Step()); return n;
}
std::wstring SingleText(Database& db, const std::wstring& sql) {
    auto q = db.Prepare(sql); Require(q.Step()); auto s = q.ColumnText(0); Require(!q.Step()); return s;
}
void Integrity(Database& db) {
    Require(SingleText(db, L"PRAGMA main.integrity_check") == L"ok" && !db.Prepare(L"PRAGMA main.foreign_key_check").Step());
}
void CheckFts(Database& db) {
    db.Execute("INSERT INTO history_fts(history_fts,rank) VALUES('integrity-check',1)");
    db.Execute("INSERT INTO favorites_fts(favorites_fts,rank) VALUES('integrity-check',1)");
}
using Fields = std::vector<std::wstring>;
const Fields history{L"id",L"item_kind",L"text_content",L"image_rel_path",L"thumb_rel_path",L"legacy_content_type",
    L"source_app",L"dedup_key",L"search_terms",L"is_pinned",L"paste_count",L"order_rank",L"created_at",L"updated_at",
    L"imported_legacy_id",L"imported_legacy_uuid"};
const Fields favorites{L"id",L"source_history_id",L"title",L"note",L"item_kind",L"text_content",L"image_rel_path",
    L"thumb_rel_path",L"group_name",L"search_terms",L"order_rank",L"paste_count",L"created_at",L"updated_at"};
const Fields origins{L"archive_id",L"original_history_id",L"retained_history_id",L"legacy_content_type",L"source_app",
    L"is_pinned",L"paste_count",L"order_rank",L"created_at",L"updated_at",L"imported_legacy_id",L"imported_legacy_uuid"};
void Shape(Database& db, const std::wstring& table, const Fields& fields, bool packed, bool anchored=false) {
    std::set<std::wstring> expected(fields.begin(), fields.end());
    if (packed) expected.insert(L"text_z");
    if (anchored) expected.insert(L"fts_id");
    auto q = db.Prepare(L"PRAGMA main.table_xinfo(" + table + L")");
    while (q.Step()) Require(q.ColumnInt(6) == 0 && expected.erase(q.ColumnText(1)) == 1);
    Require(expected.empty());
}
void Schema(Database& db, int v) {
    Require(Number(db, L"PRAGMA main.user_version") == v);
    Require(v == 5 || v == 6 || v == 7);
    Shape(db,L"history_items",history,v>=6); Shape(db,L"favorites",favorites,v>=6,v==7);
    if (v == 7) Require(Number(db,L"SELECT count(*) FROM pragma_table_info('favorites') WHERE name='fts_id' AND upper(type)='INTEGER' AND pk=1") == 1 &&
                        !Number(db,L"SELECT count(*) FROM pragma_index_list('favorites') WHERE origin='pk'") &&
                        !Number(db,L"SELECT EXISTS(SELECT 1 FROM favorites WHERE rowid IS NOT fts_id)"));
    Require(Number(db,L"SELECT count(*) FROM sqlite_master WHERE type='index' AND name IN "
        L"('idx_history_items_order','idx_history_items_kind_order','idx_history_first_captured','idx_history_last_activity',"
        L"'idx_history_text_dedup','idx_history_items_search_paths','idx_favorites_order','idx_favorites_usage',"
        L"'idx_favorites_group_order','idx_favorites_group_usage','idx_favorites_search_paths','idx_favorites_source_history')") == 12);
    Require(Number(db,L"SELECT count(*) FROM sqlite_master WHERE type='trigger' AND name IN "
        L"('history_items_ai','history_items_ad','history_items_au','favorites_ai','favorites_ad','favorites_au','history_favorite_source_ad')") == 7);
    Require(Number(db,L"SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN('favorites_fts','history_fts')") == 2);
    const std::wstring extraTables = v>=6 ? L",'history_bodies','history_body_dictionary','history_body_screen'" : L"";
    const std::wstring extraTriggers = v>=6 ? L",'history_items_body_frame','history_items_body_ai','history_items_body_au',"
        L"'favorites_body_frame','favorites_body_ai','favorites_body_au','history_body_dictionary_bi','history_body_dictionary_bu',"
        L"'history_body_dictionary_ad','history_body_screen_ad','history_body_screen_id'" : L"";
    Require(!Number(db,L"SELECT count(*) FROM sqlite_master WHERE type='table' AND name NOT IN "
        L"('history_items','favorites','history_duplicate_origins','favorites_fts','history_fts',"
        L"'history_fts_config','history_fts_idx','history_fts_data','history_fts_docsize',"
        L"'favorites_fts_config','favorites_fts_idx','favorites_fts_data','favorites_fts_docsize'" + extraTables + L") AND name NOT GLOB 'sqlite_*'"));
    Require(!Number(db,L"SELECT count(*) FROM sqlite_master WHERE type='trigger' AND name NOT IN "
        L"('history_items_ai','history_items_ad','history_items_au','favorites_ai','favorites_ad','favorites_au',"
        L"'history_favorite_source_ad','history_duplicate_origins_ad'" + extraTriggers + L")"));
    if (v >= 6) {
        Shape(db,L"history_bodies",{L"doc",L"frame"},false);
        Shape(db,L"history_body_dictionary",{L"singleton",L"spec"},false);
        Shape(db,L"history_body_screen",{L"doc",L"bits",L"blocks"},false);
        Require(Number(db,L"SELECT count(*) FROM sqlite_master WHERE type='trigger' AND name IN (''"+extraTriggers+L")") == 11);
    }
}
// Ordered lockstep cursors: no dedup, hashes, collation, plaintext diagnostics or on-disk temp tables.
// Compare the logical body as bytes in the store encoding. Type tags distinguish NULL, BLOB and TEXT;
// refuse unexpected floating-point values rather than certify an inexact decimal conversion.
Database::Statement Rows(Database& db, const std::wstring& table, const Fields& fields, bool packed, const std::wstring& order) {
    std::wstring columns;
    for (const auto& f : fields) {
        auto expr = f == L"text_content" ? LogicalBodySql(packed,table == L"favorites" ? BodyStore::Favorite : BodyStore::History) : f;
        if (!columns.empty()) columns += L",";
        columns += L"typeof(" + expr + L"),hex(CAST(" + expr + L" AS BLOB))";
    }
    return db.Prepare(L"SELECT " + columns + L" FROM " + table + L" NOT INDEXED ORDER BY " + order);
}
void CompareTable(Database& db, Database& saved, const std::wstring& table, Fields fields, bool packed=false, bool savedPacked=false,
                  const std::wstring& order=L"rowid") {
    if (order == L"rowid") fields.insert(fields.begin(),L"rowid");
    auto a = Rows(db,table,fields,packed,order), b = Rows(saved,table,fields,savedPacked,order);
    while (a.Step()) {
        Require(b.Step());
        for (int i = 0; i < static_cast<int>(fields.size()) * 2; i+=2) {
            const auto type = a.ColumnText(i);
            Require(type != L"real" && type == b.ColumnText(i) && a.ColumnText(i+1) == b.ColumnText(i+1));
        }
    }
    Require(!b.Step());
}
// Certify the immutable backup's FTS without issuing FTS5's writable integrity command on it:
// identical content + identical index/config bytes to the rank=1 checked source.
void CompareFtsStorage(Database& db, Database& saved) {
    for (std::wstring prefix : {L"history_fts_", L"favorites_fts_"}) {
        CompareTable(db,saved,prefix+L"data",{L"id",L"block"});
        CompareTable(db,saved,prefix+L"docsize",{L"id",L"sz"});
        CompareTable(db,saved,prefix+L"idx",{L"segid",L"term",L"pgno"},false,false,L"segid,term");
        CompareTable(db,saved,prefix+L"config",{L"k",L"v"},false,false,L"k");
    }
}
void Compare(Database& db, Database& saved, int version, int savedVersion) {
    CompareTable(db,saved,L"history_items",history,version>=6,savedVersion>=6);
    CompareTable(db,saved,L"favorites",favorites,version>=6,savedVersion>=6);
    if (savedVersion>=6 && version>=6) {
        for (auto table : {L"history_items", L"favorites"}) CompareTable(db,saved,table,{L"text_content",L"text_z"});
        CompareTable(db,saved,L"history_bodies",{L"doc",L"frame"});
        CompareTable(db,saved,L"history_body_dictionary",{L"singleton",L"spec"});
        CompareTable(db,saved,L"history_body_screen",{L"doc",L"bits",L"blocks"});
    }
    const auto* hasOrigins = L"SELECT count(*) FROM sqlite_master WHERE type='table' AND name='history_duplicate_origins'";
    auto exist = Number(saved,hasOrigins); Require(exist == Number(db,hasOrigins));
    if (exist) {
        Shape(db,L"history_duplicate_origins",origins,false); Shape(saved,L"history_duplicate_origins",origins,false);
        CompareTable(db,saved,L"history_duplicate_origins",origins,false);
    }
}
void CompareCatalogQuery(Database& a, Database& b, const wchar_t* sql, int columns) {
    auto live = a.Prepare(sql), saved = b.Prepare(sql);
    while (live.Step()) {
        Require(saved.Step());
        for (int i=0; i<columns; ++i) Require(live.ColumnText(i) == saved.ColumnText(i));
    }
    Require(!saved.Step());
}
void CompareIndexes(Database& a, Database& b) {
    // Exact expressions, predicates, uniqueness and collations, not just the named columns.
    CompareCatalogQuery(a,b,L"SELECT tbl_name,name,sql FROM sqlite_master WHERE type='index' AND sql IS NOT NULL ORDER BY name",3);
}
// In rollback-reuse mode the only reference is v5. Logical equality is checked independently.
// Certify the *same bytes* before and after by checking both against the deterministic v6
// representation of that logical reference (including inline/side placement and screen masks).
void CheckCanonicalV6(Database& db, Database& v5, const std::wstring& dictionaryHex) {
    Require(SingleText(db,L"SELECT hex(spec) FROM history_body_dictionary WHERE singleton=1 AND typeof(spec)='text'") == dictionaryHex);
    for (bool hist : {true,false}) {
        std::wstring table = hist ? L"history_items" : L"favorites";
        auto actual = db.Prepare(L"SELECT rowid,typeof(text_z),hex(" + std::wstring(BodyFrameSql(hist ? BodyStore::History : BodyStore::Favorite)) +
            L"),text_z IS X'',text_z IS NULL OR text_content IS NULL FROM " + table + L" NOT INDEXED ORDER BY rowid");
        // Run the original packer on the *original* SQLite value/encoding, not a decoded projection.
        auto expected = v5.Prepare(L"SELECT id,typeof(frame),hex(frame)," + std::wstring(hist ? L"CASE WHEN frame IS NULL THEN 0 ELSE wc_utf16_bytes(raw)>262144 END" : L"0") +
            L" FROM (SELECT rowid id,text_content raw,CASE WHEN item_kind='text' AND typeof(text_content)='text' THEN wc_pack_legacy(text_content) END frame FROM " +
            table + L" NOT INDEXED ORDER BY rowid LIMIT -1 OFFSET 0)");
        while (expected.Step()) {
            Require(actual.Step() && actual.ColumnInt64(0)==expected.ColumnInt64(0) && actual.ColumnText(1)==expected.ColumnText(1) &&
                    actual.ColumnText(2)==expected.ColumnText(2) && actual.ColumnInt(3)==expected.ColumnInt(3) && actual.ColumnInt(4));
        }
        Require(!actual.Step());
        if (hist) Require(!Number(db,L"SELECT EXISTS(SELECT 1 FROM history_bodies b LEFT JOIN history_items h ON h.id=b.doc WHERE h.text_z IS NOT X'' OR typeof(b.frame)!='blob')"));
    }
    auto body = LogicalBodySql(true,BodyStore::History);
    Require(!Number(db,L"SELECT EXISTS(SELECT 1 FROM (SELECT id,CASE WHEN item_kind='text' AND typeof("+body+L")='text' "
        L"THEN wc_p32_summary("+body+L",(SELECT spec FROM history_body_dictionary WHERE singleton=1)) END AS payload "
        L"FROM history_items LIMIT -1 OFFSET 0) h LEFT JOIN history_body_screen s ON s.doc=h.id "
        L"WHERE (s.doc IS NOT NULL) != (payload IS NOT NULL) OR bits IS NOT substr(payload,1,64) "
        L"OR blocks IS NOT CASE WHEN length(payload)=65 THEN X'' WHEN length(payload)>65 THEN substr(payload,66) END) "
        L"OR EXISTS(SELECT 1 FROM history_body_screen s LEFT JOIN history_items h ON h.id=s.doc WHERE h.id IS NULL)"));
}
enum class FixtureCheck { None, Wal, Sparse };
void CheckSparse(Database& db) {
    Require(Number(db,L"SELECT count(*) FROM favorites_fts JOIN favorites f ON f.rowid=favorites_fts.rowid "
        L"WHERE favorites_fts MATCH 'sparsetoken' AND f.rowid=97 AND f.id='sparse' AND length(f.text_z)>0") == 1);
    Require(Number(db,L"SELECT count(*) FROM history_fts WHERE history_fts MATCH 'fixture' AND rowid=43") == 1);
}
// Caller denies new writers; do not allow SQLite to recover a hot journal or create a missing WAL index.
std::unique_ptr<Database> OpenOffline(const fs::path& source, bool haveWal, bool backupSource=false) {
    auto reader = (haveWal || backupSource) ? Database::OpenFile(source.wstring(),{DatabaseOpenMode::ReadOnly,false}) : Database::OpenForInspection(source.wstring());
    reader->Execute("PRAGMA query_only=ON; BEGIN");
    if (haveWal) Require(SingleText(*reader,L"PRAGMA journal_mode") == L"wal");
    return reader;
}
int UpgradeAt(const fs::path& source, const fs::path& backup, bool reuse, FixtureCheck fixture=FixtureCheck::None) {
    Stage("stage=verify-paths-and-private-destination");
    auto liveParents = PinParents(source), backupParents = PinParents(backup);
    const auto dir = backup.parent_path();
    Require(!Below(dir, source.parent_path()) && !Below(source.parent_path(), dir));
    for (auto p = dir;; p = p.parent_path()) {
        Require(!fs::exists(p / L".git"));
        if (p == p.root_path()) break;
    }
    for (const auto* var : {L"OneDrive",L"OneDriveCommercial",L"OneDriveConsumer"}) {
        wchar_t sync[MAX_PATH]{};
        const auto n = GetEnvironmentVariableW(var,sync,MAX_PATH);
        Require(n < MAX_PATH);
        if (n && fs::is_directory(sync)) Require(!Below(dir,sync));
    }
    Private(backupParents.back().get());
    if (!reuse) Require(fs::is_empty(dir)); // No preexisting rollback is ever overwritten.
    auto identity = Pin(source,FILE_READ_ATTRIBUTES,shared);
    Handle backupReadPin;
    std::unique_ptr<Database> saved;
    Handle fresh;
    std::vector<Handle> backupSides;
    int srcVersion=0, backupVersion=0;
    unsigned long long before=0;
    {
        Stage("stage=offline-source");
        // Deny writable main-file opens throughout the backup. SQLite still needs its normal
        // shared-index locks/mapping to read an offline WAL; never read immutable main alone.
        auto offline = Pin(source,GENERIC_READ,FILE_SHARE_READ);
        auto journal = Pin(source.wstring()+L"-journal",GENERIC_READ,FILE_SHARE_READ,false,true);
        auto wal = Pin(source.wstring()+L"-wal",GENERIC_READ,shared,false,true);
        Require(!Nonempty(journal));
        auto shm = Pin(source.wstring()+L"-shm",GENERIC_READ,shared,false,true);
        const bool haveWal = Nonempty(wal);
        Require(!haveWal || shm);
        if (fixture == FixtureCheck::Wal) Require(haveWal);
        before = Footprint(source,"before");
        // A clean v7 no-op does not need to create (even temporarily) a WAL index.
        if (!haveWal) {
            auto probe = Database::OpenForInspection(source.wstring());
            auto v = Number(*probe,L"PRAGMA user_version");
            if (v == 7 && !reuse) { Schema(*probe,7); Stage("already-upgraded schema=7"); return 0; }
            Require(reuse ? v==6 : (v==5 || v==6));
        }
        auto reader = OpenOffline(source,haveWal,true);
        if (reuse) Require(SingleText(*reader,L"PRAGMA journal_mode")==L"wal"); // Writer open must not convert this store.
        srcVersion = static_cast<int>(Number(*reader,L"PRAGMA user_version"));
        if (srcVersion == 7 && !reuse) { Schema(*reader,7); Stage("already-upgraded schema=7"); return 0; }
        Require(reuse ? srcVersion==6 : (srcVersion==5 || srcVersion==6));
        Stage("stage=check-source-integrity");
        Schema(*reader,srcVersion); Integrity(*reader);
        if (fixture==FixtureCheck::Wal) Require(Number(*reader,L"SELECT count(*) FROM history_items WHERE id=43 AND length(CAST(text_content AS BLOB))>262144") == 1);
        if (fixture==FixtureCheck::Sparse) CheckSparse(*reader);
        if (!reuse) {
            Stage("stage=consistent-backup");
            fresh = Pin(backup,READ_CONTROL | FILE_READ_ATTRIBUTES,shared,false,false,CREATE_NEW);
            Private(fresh.get());
            reader->BackupToFile(backup.wstring());
        }
        Stage("stage=verify-closed-backup");
        backupReadPin = Pin(backup,GENERIC_READ|READ_CONTROL,FILE_SHARE_READ);
        Private(backupReadPin.get());
        for (auto suffix : {L"-wal",L"-shm",L"-journal"}) {
            backupSides.push_back(Pin(backup.wstring()+suffix,GENERIC_READ,FILE_SHARE_READ,false,true));
            Require(!Nonempty(backupSides.back()));
        }
        saved = Database::OpenForInspection(backup.wstring());
        backupVersion = reuse ? 5 : srcVersion;
        Schema(*saved,backupVersion); Integrity(*saved);
    }
    Stage("stage=lock-and-verify-backup");
    std::wstring canonicalDictionary;
    auto verifyRows = [&](Database& db, int version) {
        Compare(db,*saved,version,backupVersion); CompareIndexes(db,*saved); CompareFtsStorage(db,*saved);
        if (reuse) CheckCanonicalV6(db,*saved,canonicalDictionary);
        if (fixture==FixtureCheck::Sparse) CheckSparse(db);
    };
    auto writer = Database::OpenFile(source.wstring(),{DatabaseOpenMode::ReadWrite,false});
    Require(SingleText(*writer,L"PRAGMA locking_mode=EXCLUSIVE") == L"exclusive");
    writer->Execute("PRAGMA busy_timeout=0");
    writer->Execute("BEGIN EXCLUSIVE");
    try {
        // The OS deny-write handle must be released to open our own writer. Revalidate under
        // SQLite's actual writer lock; no snapshot observed before this handoff authorizes migration.
        Stage("stage=compare-locked-source-with-backup");
        Schema(*writer,srcVersion); Integrity(*writer);
        if (srcVersion==backupVersion) CompareCatalogQuery(*writer,*saved,
            L"SELECT type,name,tbl_name,coalesce(sql,'') FROM sqlite_master ORDER BY name,type",4);
        else {
            CompareCatalogQuery(*writer,*saved,L"SELECT name,sql FROM sqlite_master WHERE type='table' AND name IN ('history_fts','favorites_fts') ORDER BY name",2);
            canonicalDictionary = SingleText(*writer,L"SELECT hex(spec) FROM history_body_dictionary WHERE singleton=1 AND length(CAST(spec AS BLOB))<=3078");
        }
        verifyRows(*writer,srcVersion); CheckFts(*writer);
        Stage("backup=verified stage=migrate");
        EnsureSchema(*writer); // Nested savepoint: no VACUUM, checkpoint or separate commit.
        Stage("stage=verify-before-commit");
        Schema(*writer,7); Integrity(*writer); CheckFts(*writer); verifyRows(*writer,7);
        Stage("stage=commit");
        writer->Execute("COMMIT");
    } catch (...) {
        if (!writer->IsAutocommit()) {
            try { writer->Execute("ROLLBACK"); Stage("rollback=confirmed"); }
            catch (...) { Stage("rollback=unconfirmed"); }
        }
        throw;
    }
    Stage("upgrade=committed stage=consider-compaction");
    try {
        const bool vacuumed = CompactBodyStore(*writer);
        Stage(vacuumed ? "compaction=complete" : "compaction=not-eligible");
        Stage("stage=postcommit-fts");
        writer->Execute("BEGIN IMMEDIATE"); CheckFts(*writer); writer->Execute("ROLLBACK");
        writer.reset();
        Stage("stage=reopen-committed-store");
        auto offline = Pin(source,GENERIC_READ,FILE_SHARE_READ);
        auto journal = Pin(source.wstring()+L"-journal",GENERIC_READ,FILE_SHARE_READ,false,true);
        auto wal = Pin(source.wstring()+L"-wal",GENERIC_READ,shared,false,true);
        auto shm = Pin(source.wstring()+L"-shm",GENERIC_READ,shared,false,true);
        Require(!Nonempty(journal) && (!Nonempty(wal) || shm));
        auto reopened = OpenOffline(source,Nonempty(wal));
        Schema(*reopened,7); Integrity(*reopened); verifyRows(*reopened,7);
        const auto historyRows = Number(*reopened,L"SELECT count(*) FROM history_items");
        const auto favoriteRows = Number(*reopened,L"SELECT count(*) FROM favorites");
        reopened.reset(); saved.reset();
        const auto after=Footprint(source,"after"), backupBytes=static_cast<unsigned long long>(fs::file_size(backup));
        std::cout << "size_check pre_bytes=" << before << " post_bytes=" << after << " backup_bytes=" << backupBytes << std::endl;
        Require((!vacuumed || after<before) && (!reuse || after<backupBytes) && (fixture!=FixtureCheck::Sparse || vacuumed));
        std::cout << "upgrade=verified schema=7 integrity=ok fk=ok fts=ok logical_rows=identical backup=retained"
                  << " source_schema=" << srcVersion << " backup_schema=" << backupVersion << " history_rows=" << historyRows
                  << " favorite_rows=" << favoriteRows << " pre_bytes=" << before << " post_bytes=" << after
                  << " main_bytes=" << fs::file_size(source) << " backup_bytes=" << backupBytes << std::endl;
        return 0;
    } catch (...) {
        // Never imply that a post-COMMIT failure rolled back. Close normally, then inspect what is actually durable.
        writer.reset(); Stage("upgrade=committed verification=failed stage=reconcile-offline");
        try {
            auto offline = Pin(source,GENERIC_READ,FILE_SHARE_READ);
            auto journal = Pin(source.wstring()+L"-journal",GENERIC_READ,FILE_SHARE_READ,false,true);
            auto wal = Pin(source.wstring()+L"-wal",GENERIC_READ,shared,false,true);
            auto shm = Pin(source.wstring()+L"-shm",GENERIC_READ,shared,false,true);
            Require(!Nonempty(journal) && (!Nonempty(wal) || shm));
            auto observed = OpenOffline(source,Nonempty(wal));
            const auto version=Number(*observed,L"PRAGMA user_version"); observed.reset();
            const auto bytes=Footprint(source,"reconciled");
            std::cout << "reconciled schema=" << version << " pre_bytes=" << before << " post_bytes=" << bytes << " backup=retained" << std::endl;
        } catch (...) { Stage("reconciliation=unconfirmed backup=retained"); }
        throw;
    }
}
int UpgradeCurrent(const fs::path& backup, bool reuse) {
    Stage("stage=acquire-product-mutex");
    SingleInstance instance; Require(instance.Acquire());
    Stage("stage=resolve-current-store");
    auto root = DataRootLocator::ResolveActiveDataDirectory(AppPaths::BootstrapPath(), AppPaths::DefaultDataDirectory());
    return UpgradeAt(AppPaths::DatabasePathForTest(root), backup, reuse);
}

// Synthetic-only writer: keep committed frames out of the main file after closing the last writer.
// Use the same SQLite DLL already loaded by Database. No such setting is used on the production store.
void SeedOfflineWal(const fs::path& synthetic) {
    auto dll = GetModuleHandleW(L"winsqlite3.dll");
    if (!dll) dll = GetModuleHandleW(L"sqlite3.dll");
    Require(dll != nullptr);
    auto open = reinterpret_cast<int (__cdecl*)(const void*,sqlite3**)>(GetProcAddress(dll,"sqlite3_open16"));
    auto config = reinterpret_cast<int (__cdecl*)(sqlite3*,int,...)>(GetProcAddress(dll,"sqlite3_db_config"));
    using Callback = int (__cdecl*)(void*,int,char**,char**);
    auto exec = reinterpret_cast<int (__cdecl*)(sqlite3*,const char*,Callback,void*,char**)>(GetProcAddress(dll,"sqlite3_exec"));
    auto close = reinterpret_cast<int (__cdecl*)(sqlite3*)>(GetProcAddress(dll,"sqlite3_close"));
    Require(open && config && exec && close);
    sqlite3* raw{};
    const int rc = open(synthetic.c_str(), &raw);
    std::unique_ptr<sqlite3, decltype(close)> handle(raw,close);
    Require(rc == 0 && raw);
    int enabled = 0;
    Require(config(raw,1006 /* SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE */,1,&enabled)==0 && enabled);
    Require(exec(raw,"PRAGMA wal_autocheckpoint=0; BEGIN; INSERT INTO history_items"
        "(id,item_kind,text_content,dedup_key,search_terms,order_rank,created_at,updated_at) "
        "VALUES(43,'text','wal-only'||char(0)||hex(zeroblob(262144)),'fixture','fixture',1,1,1);"
        "INSERT INTO favorites(id,source_history_id,title,item_kind,text_content,search_terms,order_rank,created_at,updated_at) "
        "VALUES('fixture',43,'fixture','text','x'||char(0)||'y','fixture',1,1,1); COMMIT",nullptr,nullptr,nullptr)==0);
}
int Fixture(const fs::path& root) {
    Stage("stage=fixture-owned-temp-directories");
    wchar_t temp[MAX_PATH]{};
    const auto n = GetTempPathW(MAX_PATH,temp); Require(n && n < MAX_PATH);
    auto parents = PinParents(root / L"placeholder");
    Require(Below(root,fs::path(temp)) && !fs::equivalent(root,fs::path(temp)) && fs::is_empty(root));
    Private(parents.back().get());
    auto run = [&](const wchar_t* name, bool sparse, bool reuse) {
        const auto data = root / (std::wstring(name)+L"-store"), recovery = root / (std::wstring(name)+L"-recovery");
        Require(CreateDirectoryW(data.c_str(),nullptr) && CreateDirectoryW(recovery.c_str(),nullptr));
        const auto source = data / L"fixture.db", backup = recovery / L"fixture-backup.db";
        auto dataPins = PinParents(source), recoveryPins = PinParents(backup);
        auto file = Pin(source,READ_CONTROL | FILE_READ_ATTRIBUTES,shared,false,false,CREATE_NEW);
        Private(file.get());
        {
            Stage("stage=fixture-create-v5");
            auto db = Database::OpenFile(source.wstring(),{DatabaseOpenMode::ReadWrite,false});
            test::CreateLegacyV5Fixture(*db);
        }
        Stage("stage=fixture-seed-committed-wal");
        SeedOfflineWal(source);
        if (sparse) {
            Stage("stage=fixture-create-sparse-compressed-v6");
            auto db = Database::OpenFile(source.wstring(),{DatabaseOpenMode::ReadWrite,false});
            db->Execute("INSERT INTO favorites(rowid,id,source_history_id,title,item_kind,text_content,search_terms,order_rank,created_at,updated_at) "
                        "VALUES(97,'sparse',43,'match','text','abc'||char(0)||hex(zeroblob(524288)),'sparsetoken',9,2,3)");
            if (reuse) {
                auto target = Pin(backup,READ_CONTROL | FILE_READ_ATTRIBUTES,shared,false,false,CREATE_NEW);
                Private(target.get()); db->BackupToFile(backup.wstring());
            }
            test::MigrateV5FixtureToV6(*db);
            Schema(*db,6); CheckSparse(*db);
            Require(Number(*db,L"SELECT freelist_count*page_size FROM pragma_freelist_count,pragma_page_size")>=262144);
        }
        Require(UpgradeAt(source,backup,reuse,sparse ? FixtureCheck::Sparse : FixtureCheck::Wal)==0);
    };
    run(L"wal",false,false);
    run(L"sparse",true,false);
    run(L"reuse",true,true);
    Stage("fixture=verified offline_wal=ok sparse_v6=ok reuse_v5=ok positive_fts=ok size=ok");
    return 0;
}
} // namespace
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 3 && std::wstring(argv[1]) == L"--upgrade-current") return UpgradeCurrent(argv[2],false);
        if (argc == 3 && std::wstring(argv[1]) == L"--repair-current") return UpgradeCurrent(argv[2],true);
        if (argc == 3 && std::wstring(argv[1]) == L"--fixture-check") return Fixture(argv[2]);
        std::cerr << "Usage: upgrade_current_store --upgrade-current <new-private-backup-file> | --repair-current <existing-private-v5-backup> | --fixture-check <empty-private-temp-directory>\n";
        return 2;
    } catch (...) { std::cerr << "stopped; inspect last stage; no automatic restore or retry\n"; return 1; }
}
