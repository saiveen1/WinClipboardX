#pragma once

#include <windows.h>
#include <psapi.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <nlohmann/json.hpp>
#include <zstd.h>

#include "core/ContentFingerprint.h"
#include "core/SearchNormalizer.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"

namespace winclipboardx {
namespace capture_workload_detail {

using Clock = std::chrono::steady_clock;
using Target = std::pair<unsigned long long, long long>; // Decoded bytes, then document ID for ties.

inline double Milliseconds(Clock::duration elapsed) {
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

struct InvalidSample {};

inline void Check(bool valid) {
    if (!valid) throw InvalidSample{};
}

inline std::array<Target, 2> LargestBodies(Database& db) {
    static_assert(sizeof(wchar_t) == 2, "Capture measurements require UTF-16");
    constexpr auto mib = 1024ULL * 1024;
    std::array<Target, 2> largest{};
    auto headers = db.Prepare(L"SELECT substr(frame,1,18), doc FROM main.history_bodies");
    while (headers.Step()) {
        const auto header = headers.ColumnBlob(0);
        Check(!header.empty());
        const auto bytes = ZSTD_getFrameContentSize(header.data(), header.size());
        Check(bytes != ZSTD_CONTENTSIZE_ERROR && bytes != ZSTD_CONTENTSIZE_UNKNOWN &&
              bytes > 0 && bytes % sizeof(wchar_t) == 0);
        if (bytes <= 2 * mib || bytes > 64 * mib) continue;
        Target candidate{bytes, headers.ColumnInt64(1)};
        for (auto& slot : largest) {
            if (candidate > slot) std::swap(candidate, slot);
        }
    }
    Check(largest.back().first != 0 && !db.IsCancellationRequested());
    return largest;
}

inline std::shared_ptr<const std::wstring> ReadBody(HistoryRepository& repository, const Target& target) {
    const auto& [bytes, id] = target;
    HistoryPreviewReadTimings read;
    auto body = repository.LoadSharedPreviewText(id, &read);
    Check(body && read.path == HistoryPreviewReadTimings::Path::SideFrame &&
          body->size() == bytes / sizeof(wchar_t));
    return body;
}

inline std::size_t MeasureScreen(Database& db, long long id, const std::wstring& body, double& screenMs) {
    auto summary = db.Prepare(L"SELECT wc_p32_summary(?1, "
                              L"(SELECT spec FROM main.history_body_dictionary WHERE singleton=1))");
    summary.Bind(1, body);
    const auto start = Clock::now();
    const bool row = summary.Step();
    const auto end = Clock::now();
    Check(row && !db.IsCancellationRequested());
    screenMs += Milliseconds(end - start);

    auto saved = db.Prepare(L"SELECT bits, blocks FROM main.history_body_screen WHERE doc=?1");
    saved.Bind(1, id);
    Check(saved.Step());
    const auto actual = summary.ColumnBlob(0);
    const auto bits = saved.ColumnBlob(0);
    const auto blocks = saved.ColumnBlob(1);
    // A leading NUL can leave zero blocks. The marker is still present for a long body.
    Check(bits.size() == 64 && blocks.size() % 64 == 0 && actual.size() == 65 + blocks.size() &&
          actual.substr(0, 64) == bits && actual[64] == '\0' && actual.substr(65) == blocks);
    return actual.size();
}

} // namespace capture_workload_detail

// FreshPage owns the pinned read-only snapshot for both passes.
inline nlohmann::json MeasureCaptureWorkload(Database& db, HistoryRepository& repository) try {
    using namespace capture_workload_detail;
    const auto targets = LargestBodies(db);
    std::size_t units = 0;
    double hashMs = 0, lookupMs = 0;
    for (const auto& target : targets) {
        const auto body = ReadBody(repository, target);
        units += body->size();
        const auto start = Clock::now();
        const FingerprintedText fingerprint(*body);
        const auto hashed = Clock::now();
        const auto found = repository.FindExactTextId(fingerprint);
        const auto end = Clock::now();
        Check(found && *found == target.second && !db.IsCancellationRequested());
        hashMs += Milliseconds(hashed - start);
        lookupMs += Milliseconds(end - hashed);
    }

    // Sample process peaks before binding or building any independent index data.
    PROCESS_MEMORY_COUNTERS peak{};
    peak.cb = sizeof(peak);
    Check(::GetProcessMemoryInfo(::GetCurrentProcess(), &peak, sizeof(peak)) != FALSE);

    std::size_t out = 0, bytes = 0;
    double termsMs = 0, screenMs = 0;
    for (const auto& target : targets) {
        const auto body = ReadBody(repository, target);
        bytes += MeasureScreen(db, target.second, *body, screenMs);
        const auto start = Clock::now();
        const auto terms = SearchNormalizer::BuildIndexTerms(*body);
        const auto end = Clock::now();
        termsMs += Milliseconds(end - start);

        auto saved = db.Prepare(L"SELECT search_terms FROM main.history_items "
                                L"WHERE id=?1 AND typeof(search_terms)='text'");
        saved.Bind(1, target.second);
        Check(saved.Step() && saved.ColumnText(0) == terms && !db.IsCancellationRequested());
        out += terms.size();
    }
    return {{"n", targets.size()}, {"units", units}, {"out", out}, {"bytes", bytes},
            {"hash_ms", hashMs}, {"lookup_ms", lookupMs}, {"combined_ms", hashMs + lookupMs},
            {"terms_ms", termsMs}, {"screen_ms", screenMs},
            {"peak_working_set_bytes", peak.PeakWorkingSetSize}, {"peak_commit_bytes", peak.PeakPagefileUsage}};
} catch (...) {
    // Keep lower-level diagnostics out of the probe report.
    throw std::runtime_error("Capture workload failed");
}

} // namespace winclipboardx
