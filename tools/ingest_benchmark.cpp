#include <doctest/doctest.h>

#include "app/ClipboardCaptureService.h"
#include "core/SearchNormalizer.h"
#include "storage/BodyCodec.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>

#ifdef WINCLIPBOARDX_FILE_INGEST
#include <filesystem>
#include <stdexcept>
#include <vector>

TEST_CASE("performance replay isolated file ingest") {
#else
#include <psapi.h>

TEST_CASE("performance replay isolated ingest") {
#endif
    using namespace winclipboardx;
    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::duration<double, std::milli>;
    using Samples = std::array<double, 7>;
    struct Group { std::size_t units; int texts; };
#ifdef WINCLIPBOARDX_FILE_INGEST
    // A durable commit can dominate the process budget. Keep the normal
    // connection settings and reduce only the number of generated writes.
    constexpr Group groups[]{{128, 4}, {8192, 2}};
    int synchronous = -1;
    const auto cycles = [] {
        ULONG64 value = 0;
        if (!::QueryThreadCycleTime(::GetCurrentThread(), &value))
            throw std::runtime_error("Cannot read the ingest thread cycle counter");
        return value;
    };
    namespace fs = std::filesystem;
    // test_main's TestProfile owns this private working directory and all cleanup.
    std::error_code error;
    const auto temp = fs::current_path(error);
    REQUIRE((!error && temp.is_absolute() && temp.filename() == L"Temp"));
    const auto profileTemp = fs::temp_directory_path(error);
    REQUIRE((!error && fs::equivalent(temp, profileTemp, error)));
    const auto root = temp / L"ingest";
    REQUIRE(fs::create_directory(root, error));
    const auto openFile = [](const fs::path& path, DatabaseOpenOptions options) {
        try { return Database::OpenFile(path.wstring(), options); }
        catch (...) { throw std::runtime_error("Isolated ingest database open failed"); }
    };
#else
    constexpr Group groups[]{{128, 64}, {8192, 8}, {262144, 1}, {2097152, 1}};
    PROCESS_MEMORY_COUNTERS peak{};
    peak.cb = sizeof(peak);
#endif

    std::ostringstream json;
    json.imbue(std::locale::classic());
    json << std::fixed << std::setprecision(6);
    const char* separator = "";
    const auto append = [&](const char* operation, std::size_t units, const Samples& samples, const char* unit = "ms") {
        json << separator << '"' << operation << '_' << units << '_' << unit << "\":[" << samples.front();
        for (std::size_t i = 1; i < samples.size(); ++i) json << ',' << samples[i];
        json << ']';
        separator = ",";
    };

    for (const auto group : groups) {
        const auto units = group.units;
        const auto texts = group.texts;
        std::wstring base;
        for (unsigned i = 0; base.size() < units; ++i) {
            base += L"AbC/DEF\tTESTcode-3.14_file" + std::to_wstring(i) +
                    L".cpp 文件名测试 C++ Ｆoo-bar C.# abcXYZ end\r\n";
        }
        base.resize(units);
        base[units / 2] = L'\0';
        const auto makeText = [&base](int index) {
            auto value = base;
            value.front() = static_cast<wchar_t>(0x4e00 + index);
            return value;
        };
#ifdef WINCLIPBOARDX_FILE_INGEST
        std::vector<long long> ids(texts);
        Samples insertCycles{}, repeatCycles{};
#endif
        const auto verifyRow = [](Database& db, HistoryRepository& history, long long id, const std::wstring& value) {
            const auto expected = SearchNormalizer::BuildIndexTerms(value);
            auto row = db.Prepare(L"SELECT search_terms, created_at, updated_at FROM history_items WHERE id=?");
            row.Bind(1, id);
            REQUIRE(row.Step());
            REQUIRE((row.ColumnText(0) == expected));
            REQUIRE((row.ColumnInt64(1) == 100 && row.ColumnInt64(2) == 200));
            REQUIRE_FALSE(row.Step());
            if (value.size() > 131072) {
                // A raw fallback would silently skip both the codec and the streamed lookup.
                auto packed = db.Prepare(L"SELECT 1 FROM history_items h JOIN history_bodies b ON b.doc=h.id "
                                         L"WHERE h.id=? AND h.text_content IS NULL AND h.text_z=X'' AND length(b.frame)>0");
                packed.Bind(1, id);
                REQUIRE(packed.Step());
            }
            REQUIRE((history.ReadPreviewText(id) == value));
        };

        // P190 reports each operation's total across the group in a fresh database.
        Samples insertMs{}, repeatMs{};
        const auto ingest = [&](Database& db, std::size_t rep) {
            ClipboardCaptureService capture(db);
            HistoryRepository history(db);
            for (int index = 0; index < texts; ++index) {
                const auto value = makeText(index);
#ifdef WINCLIPBOARDX_FILE_INGEST
                // Separate work on this thread from wall time waiting for durable commits.
                const auto before = cycles();
#endif
                const auto start = Clock::now();
                const auto first = capture.IngestText(value, 100);
                const auto middle = Clock::now();
#ifdef WINCLIPBOARDX_FILE_INGEST
                const auto between = cycles();
                const auto repeatStart = Clock::now();
#else
                const auto repeatStart = middle;
#endif
                const auto second = capture.IngestText(value, 200);
                const auto end = Clock::now();
#ifdef WINCLIPBOARDX_FILE_INGEST
                const auto after = cycles();
                REQUIRE((before <= between && between <= after));
                insertCycles[rep] += static_cast<double>(between - before) / 1'000'000.0;
                repeatCycles[rep] += static_cast<double>(after - between) / 1'000'000.0;
#endif
                insertMs[rep] += Milliseconds(middle - start).count();
                repeatMs[rep] += Milliseconds(end - repeatStart).count();

                REQUIRE((first.inserted && !first.updatedExisting && !first.replacedRecentDuplicate));
                REQUIRE((!second.inserted && second.updatedExisting && second.replacedRecentDuplicate));
                REQUIRE((first.historyId > 0 && first.historyId == second.historyId));
#ifdef WINCLIPBOARDX_FILE_INGEST
                ids[index] = first.historyId;
#else
                // Read process peaks once, before the first independent
                // verification of a large body allocates its own full copies.
                if (rep == 0 && index == 0 && units == 2097152) {
                    REQUIRE(::GetProcessMemoryInfo(::GetCurrentProcess(), &peak, sizeof(peak)) != FALSE);
                }
#endif
                verifyRow(db, history, first.historyId, value);
            }
        };
        for (std::size_t rep = 0; rep < insertMs.size(); ++rep) {
#ifdef WINCLIPBOARDX_FILE_INGEST
            const auto path = root / (std::to_wstring(units) + L"-" + std::to_wstring(rep) + L".db");
            {
                auto writer = openFile(path, {});
                {
                    auto mode = writer->Prepare(L"PRAGMA journal_mode");
                    REQUIRE((mode.Step() && mode.ColumnText(0) == L"wal"));
                    auto sync = writer->Prepare(L"PRAGMA synchronous");
                    REQUIRE(sync.Step());
                    const int current = sync.ColumnInt(0);
                    REQUIRE((current >= 0 && current <= 3));
                    if (synchronous < 0) synchronous = current;
                    REQUIRE(current == synchronous);
                }
                ingest(*writer, rep);
            }
            const auto bytes = fs::file_size(path, error);
            REQUIRE((!error && bytes > 0));
            auto db = openFile(path, {DatabaseOpenMode::ReadOnly, false});
            HistoryRepository history(*db);
            for (int index = 0; index < texts; ++index)
                verifyRow(*db, history, ids[index], makeText(index));
#else
            auto db = Database::OpenInMemory();
            ingest(*db, rep);
#endif
            auto count = db->Prepare(L"SELECT count(*) FROM history_items");
            REQUIRE(count.Step());
            REQUIRE((count.ColumnInt64(0) == texts));
        }
        append("insert", units, insertMs);
        append("repeat", units, repeatMs);
#ifdef WINCLIPBOARDX_FILE_INGEST
        append("insert", units, insertCycles, "mcycles");
        append("repeat", units, repeatCycles, "mcycles");
#endif
    }
#ifdef WINCLIPBOARDX_FILE_INGEST
    std::printf("[ingest-file-profile] wal %d %d %d\n", synchronous, groups[0].texts, groups[1].texts);
    std::printf("[ingest-file-samples] {%s}\n", json.str().c_str());
#else
    json << ",\"peak_working_set_bytes\":[" << peak.PeakWorkingSetSize
         << "],\"peak_commit_bytes\":[" << peak.PeakPagefileUsage << ']';
    std::printf("[ingest-samples] {%s}\n", json.str().c_str());
#endif
}

#ifndef WINCLIPBOARDX_FILE_INGEST
TEST_CASE("performance replay isolated pack") {
    using namespace winclipboardx;
    using Clock = std::chrono::steady_clock;
    constexpr int units = 8 * 1024 * 1024;
    std::wstring original;
    original.reserve(units);
    for (unsigned i = 0; original.size() < units; ++i) {
        const auto line = L"if (row_" + std::to_wstring(i % 257) + L".ready) total += items[" +
                          std::to_wstring(i) + L"].value * " + std::to_wstring(i % 31) + L";\r\n";
        original.append(line, 0, units - original.size());
    }
    // The first four-byte scalar straddles a 16 KiB UTF-8 cut. Every fourth pair
    // straddles a 128 KiB UTF-16 output boundary during frame verification.
    for (int cut = 16 * 1024; cut < units; cut += 16 * 1024) {
        original.replace(cut - 1, 2, L"\U0001f642");
        original[cut + 1] = L'\u00e9';
        original[cut + 2] = L'\u4e2d';
    }
    original[units / 2 + 3] = L'\0';
    REQUIRE(original.size() == units);
    const auto encode = [&](char* out, int capacity) {
        return ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, original.data(), units, out, capacity, nullptr, nullptr);
    };
    const int bytes = encode(nullptr, 0);
    REQUIRE(bytes > units);
    std::string utf8(static_cast<std::size_t>(bytes), '\0');
    REQUIRE(encode(utf8.data(), bytes) == bytes);

    auto db = Database::OpenInMemory({DatabaseOpenMode::ReadWriteCreate, false});
    db->Execute("PRAGMA encoding='UTF-8'");
    {
        auto encoding = db->Prepare(L"PRAGMA encoding");
        REQUIRE((encoding.Step() && encoding.ColumnText(0) == L"UTF-8"));
    }
    PROCESS_MEMORY_COUNTERS peak{};
    peak.cb = sizeof(peak);
    std::array<double, 7> ms{}, cycles{};
    std::size_t frameBytes = 0;
    const auto thread = ::GetCurrentThread();
    for (std::size_t rep = 0; rep < ms.size(); ++rep) {
        auto pack = db->Prepare(L"SELECT wc_pack(CAST(?1 AS TEXT))");
        pack.BindBlob(1, utf8);
        ULONG64 before = 0, after = 0;
        const auto counted = ::QueryThreadCycleTime(thread, &before);
        const auto start = Clock::now();
        const bool row = pack.Step();
        const auto end = Clock::now();
        const auto finished = ::QueryThreadCycleTime(thread, &after);
        if (rep == 0) {
            REQUIRE(::GetProcessMemoryInfo(::GetCurrentProcess(), &peak, sizeof(peak)) != FALSE);
            REQUIRE((peak.PeakWorkingSetSize > 0 && peak.PeakPagefileUsage > 0));
        }
        REQUIRE((row && counted && finished && after >= before));
        ms[rep] = std::chrono::duration<double, std::milli>(end - start).count();
        cycles[rep] = static_cast<double>(after - before) / 1'000'000.0;
        const auto frame = pack.ColumnBlob(0);
        if (rep == 0) frameBytes = frame.size();
        REQUIRE((!frame.empty() && frame.size() == frameBytes));
        REQUIRE((frameBytes < utf8.size() && frameBytes < original.size() * sizeof(wchar_t)));
        // Keep the common fixture buildable before streamed equality was introduced.
        REQUIRE(bool(DecodeBodyPreview(frame, {}) == original));
        REQUIRE_FALSE(pack.Step());
    }

    std::ostringstream json;
    json.imbue(std::locale::classic());
    json << std::fixed << std::setprecision(6)
         << "{\"units\":" << units << ",\"bytes\":" << bytes << ",\"frame\":" << frameBytes;
    const auto append = [&](const char* key, const auto& values) {
        json << ",\"" << key << "\":[" << values.front();
        for (std::size_t i = 1; i < values.size(); ++i) json << ',' << values[i];
        json << ']';
    };
    append("pack_ms", ms);
    append("pack_mcycles", cycles);
    json << ",\"peak_working_set_bytes\":[" << peak.PeakWorkingSetSize
         << "],\"peak_commit_bytes\":[" << peak.PeakPagefileUsage << "]}";
    std::printf("[pack-samples] %s\n", json.str().c_str());
}
#endif
