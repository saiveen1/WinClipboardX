#include <doctest/doctest.h>

#include "app/ClipboardCaptureService.h"
#include "core/SearchNormalizer.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>

TEST_CASE("performance replay isolated ingest") {
    using namespace winclipboardx;
    using Clock = std::chrono::steady_clock;
    using Milliseconds = std::chrono::duration<double, std::milli>;
    using Samples = std::array<double, 7>;
    struct Group { std::size_t units; int texts; };
    constexpr Group groups[]{{128, 64}, {8192, 8}, {262144, 1}, {2097152, 1}};

    std::ostringstream json;
    json.imbue(std::locale::classic());
    json << std::fixed << std::setprecision(6);
    const char* separator = "";
    const auto append = [&](const char* operation, std::size_t units, const Samples& samples) {
        json << separator << '"' << operation << '_' << units << "_ms\":[" << samples.front();
        for (std::size_t i = 1; i < samples.size(); ++i) json << ',' << samples[i];
        json << ']';
        separator = ",";
    };

    for (const auto [units, texts] : groups) {
        std::wstring base;
        for (unsigned i = 0; base.size() < units; ++i) {
            base += L"AbC/DEF\tTESTcode-3.14_file" + std::to_wstring(i) +
                    L".cpp 文件名测试 C++ Ｆoo-bar C.# abcXYZ end\r\n";
        }
        base.resize(units);
        base[units / 2] = L'\0';

        // P190 reports each operation's total across the group in a fresh database.
        Samples insertMs{}, repeatMs{};
        for (std::size_t rep = 0; rep < insertMs.size(); ++rep) {
            auto db = Database::OpenInMemory();
            ClipboardCaptureService capture(*db);
            HistoryRepository history(*db);
            for (int index = 0; index < texts; ++index) {
                auto value = base;
                value.front() = static_cast<wchar_t>(0x4e00 + index);
                const auto start = Clock::now();
                const auto first = capture.IngestText(value, 100);
                const auto middle = Clock::now();
                const auto second = capture.IngestText(value, 200);
                const auto end = Clock::now();
                insertMs[rep] += Milliseconds(middle - start).count();
                repeatMs[rep] += Milliseconds(end - middle).count();

                REQUIRE((first.inserted && !first.updatedExisting && !first.replacedRecentDuplicate));
                REQUIRE((!second.inserted && second.updatedExisting && second.replacedRecentDuplicate));
                REQUIRE((first.historyId > 0 && first.historyId == second.historyId));
                const auto expected = SearchNormalizer::BuildIndexTerms(value);
                auto row = db->Prepare(L"SELECT search_terms, created_at, updated_at FROM history_items WHERE id=?");
                row.Bind(1, first.historyId);
                REQUIRE(row.Step());
                REQUIRE((row.ColumnText(0) == expected));
                REQUIRE((row.ColumnInt64(1) == 100 && row.ColumnInt64(2) == 200));
                REQUIRE_FALSE(row.Step());
                REQUIRE((history.ReadPreviewText(first.historyId) == value));
            }
            auto count = db->Prepare(L"SELECT count(*) FROM history_items");
            REQUIRE(count.Step());
            REQUIRE((count.ColumnInt64(0) == texts));
        }
        append("insert", units, insertMs);
        append("repeat", units, repeatMs);
    }
    std::printf("[ingest-samples] {%s}\n", json.str().c_str());
}
