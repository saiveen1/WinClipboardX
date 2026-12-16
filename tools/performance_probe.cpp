#include <windows.h>
#include <commctrl.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>
#include <zstd.h>

#include "app/AppPaths.h"
#include "app/DataRootLocator.h"
#include "app/BackgroundPageLoader.h"
#include "app/ClipboardCaptureService.h"
#include "storage/Database.h"
#include "storage/HistoryRepository.h"
#include "storage/HistoryProjection.h"
#include "storage/SearchCandidates.h"
#include "prefix_first_page_experiment.h"
#include "ui/MainWindow.h"
#include "ui/PreviewWindow.h"
#ifdef WINCLIPBOARDX_CAPTURE_WORKLOAD
#include "performance_workloads.h"
#endif

namespace {
using namespace winclipboardx;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
constexpr int kRows = 17000;
constexpr int kSamples = 7;
constexpr auto kWaitBudget = std::chrono::seconds(5);

double Milliseconds(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

double Milliseconds(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

double CpuMilliseconds(bool process) {
    FILETIME created{}, exited{}, kernel{}, user{};
    const auto measured = process
        ? ::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user)
        : ::GetThreadTimes(::GetCurrentThread(), &created, &exited, &kernel, &user);
    Require(measured != FALSE, "CPU time measurement failed");
    const auto ticks = [](const FILETIME& time) {
        return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 10000.0;
}

struct QueryCase {
    const char* name;
    const wchar_t* text;
    const char* utf8;
    int expectedCount;
};

const QueryCase kQueries[] = {
    {"rare_ascii", L"selective-marker", "selective-marker", kRows / 500},
    {"rare_cjk", L"中文稀有", "中文稀有", kRows / 500},
    {"common", L"common", "common", kRows},
    {"no_match", L"missing-marker-xyz", "missing-marker-xyz", 0},
};

struct QuerySamples {
    std::vector<double> repository, repositoryCpu, endToEnd, endToEndCpu;
    std::vector<double> dispatch, firstResult, afterDispatch, settle, paint;
};

template<class Predicate>
void PumpUntil(Predicate ready) {
    const auto deadline = Clock::now() + kWaitBudget;
    while (!ready()) {
        Require(Clock::now() < deadline, "Native UI operation exceeded its five-second deadline");
        MSG message{};
        if (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            Require(message.message != WM_QUIT, "Unexpected WM_QUIT during benchmark");
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        } else {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            ::MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(std::max<long long>(1, remaining)),
                                         QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
    }
}

struct NativeList {
    std::unique_ptr<ClipboardPageLoader> commands;
    MainWindowContentModel model;
    MainWindow window;
    HWND list = nullptr;
    HWND edit = nullptr;
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ previousBitmap = nullptr;

    explicit NativeList(const std::wstring& path)
        : commands(CreateBackgroundPageLoader(path)), model(*commands, ClipboardPageRequest{0, 50}) {
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
        Require(::InitCommonControlsEx(&controls) != FALSE, "Common controls unavailable");
        window.SetImagePreviewEnabled(false);
        window.SetAutoHideOnFocusLoss(false);
        Require(window.Create(::GetModuleHandleW(nullptr)), "Native window creation failed");
        list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
        edit = ::FindWindowExW(window.Handle(), nullptr, L"EDIT", nullptr);
        Require(list && edit, "Native list/search controls unavailable");
        dc = ::CreateCompatibleDC(nullptr);
        const auto screen = ::GetDC(nullptr);
        bitmap = ::CreateCompatibleBitmap(screen, 800, 800);
        ::ReleaseDC(nullptr, screen);
        Require(dc && bitmap, "Native rendering surface unavailable");
        previousBitmap = ::SelectObject(dc, bitmap);
        model.EnableAsync([path] { return CreateBackgroundPageLoader(path); },
            [hwnd = window.Handle()] { ::PostMessageW(hwnd, MainWindow::kContentReadyMessage, 0, 0); });
        window.AttachContentModel(&model);
        AwaitQuery(L"");
    }

    ~NativeList() {
        model.StopAsync();
        window.AttachContentModel(nullptr);
        if (window.Handle()) ::DestroyWindow(window.Handle());
        if (previousBitmap) ::SelectObject(dc, previousBitmap);
        if (bitmap) ::DeleteObject(bitmap);
        if (dc) ::DeleteDC(dc);
    }

    void AwaitQuery(const std::wstring& query) {
        PumpUntil([&] { return model.Search() == query && !model.IsLoading(); });
        Require(model.LastError().empty(), "Background query failed");
        Require(model.RowCount() == 0 || model.ActivePageItemAt(0).has_value(), "First result page is missing");
    }

    void AwaitFirstQuery(const std::wstring& query) {
        Require(!query.empty(), "First-result timing requires a non-empty query");
        PumpUntil([&] {
            // A cleared cache also has zero rows. The applied page request proves
            // that an empty result actually belongs to this search generation.
            return !model.LastError().empty() ||
                (model.Search() == query && model.HistoryPage().request.query == query &&
                 (model.RowCount() == 0 || model.ActivePageItemAt(0).has_value()));
        });
        Require(model.LastError().empty(), "Background query failed before its first result");
    }

    void Paint() {
        RECT bounds{};
        Require(::GetClientRect(list, &bounds) != FALSE && bounds.right > 0 && bounds.bottom > 0,
                "Native list has no drawable area");
        const auto brush = ::CreateSolidBrush(RGB(255, 0, 255));
        ::FillRect(dc, &bounds, brush);
        ::DeleteObject(brush);
        ::SendMessageW(list, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
        Require(::GetPixel(dc, 2, 2) != RGB(255, 0, 255), "Native list did not paint its client area");
    }
};

void Prepare(const std::filesystem::path& root) {
    Require(!std::filesystem::exists(root), "Dataset directory already exists; refusing to overwrite it");
    std::filesystem::create_directories(root);
    const auto db = Database::OpenFile((root / L"synthetic.db").wstring());
    HistoryRepository history(*db);
    db->Execute("BEGIN");
    for (int index = 0; index < kRows; ++index) {
        auto text = L"Synthetic clipboard row " + std::to_wstring(index) + L" common token ";
        text += std::wstring(index % 1000 == 0 ? 65536 : 256, L'x');
        if (index % 500 == 0) text += L" selective-marker 中文稀有匹配";
        history.InsertText(text, L"", false, index + 1);
        if ((index + 1) % 1000 == 0) std::cerr << "prepared_rows=" << index + 1 << '/' << kRows << std::endl;
    }
    db->Execute("COMMIT");
    db->Execute("PRAGMA wal_checkpoint(TRUNCATE)");
    std::ofstream marker(root / L"dataset.json");
    marker << Json{{"format", "winclipboardx-performance-v1"}, {"rows", kRows},
                   {"samples", kSamples}, {"content", "synthetic text only; every 1000th row has 64 Ki characters"}}.dump(2);
    Require(marker.good(), "Unable to write dataset metadata");
}

Json Distribution(std::vector<double> samples, const char* unit = "ms") {
    Require(!samples.empty(), "Measurement produced no samples");
    const auto raw = samples;
    std::sort(samples.begin(), samples.end());
    const auto p95 = samples[static_cast<size_t>(std::ceil(samples.size() * 0.95)) - 1];
    return {{"samples", raw}, {"sample_count", samples.size()},
            {"p50", samples[samples.size() / 2]}, {"p95", p95},
            {"maximum", samples.back()}, {"unit", unit}};
}

Json Metric(std::vector<double> samples, double budget, const char* unit = "ms") {
    auto result = Distribution(std::move(samples), unit);
    result["budget"] = budget;
    result["within_budget"] = result["p95"].get<double>() <= budget;
    return result;
}

// Deliberately in-memory: measure indexing/lookup, not clipboard ownership or disk sync.
Json MeasureTextCapture() {
    auto db = Database::OpenInMemory();
    ClipboardCaptureService capture(*db);
    std::wstring text;
    constexpr size_t units = 1024 * 1024;
    text.reserve(units + 128);
    while (text.size() < units) text += L"Clipboard path/to-file C++ 中文索引与查找 ＡＢＣ repeated words\n";
    text.resize(units);
    std::vector<double> inserts, duplicates;
    for (int i = 0; i < kSamples; ++i) {
        std::cerr << "phase=text_capture sample=" << i + 1 << '/' << kSamples << std::endl;
        text.back() = static_cast<wchar_t>(L'a' + i);
        auto start = Clock::now();
        const auto inserted = capture.IngestText(text, i * 2 + 1);
        inserts.push_back(Milliseconds(start));
        start = Clock::now();
        const auto duplicate = capture.IngestText(text, i * 2 + 2);
        duplicates.push_back(Milliseconds(start));
        Require(inserted.inserted && duplicate.updatedExisting && duplicate.historyId == inserted.historyId,
                "Capture benchmark did not exercise both insert and exact duplicate");
    }
    return {{"utf16_code_units", units}, {"insert", Distribution(inserts)},
            {"exact_duplicate", Distribution(duplicates)}};
}

Json Measure(const std::filesystem::path& root, const QueryCase* selectedQuery) {
    std::ifstream marker(root / L"dataset.json");
    Json dataset;
    marker >> dataset;
    Require(dataset.value("format", "") == "winclipboardx-performance-v1" && dataset.value("rows", 0) == kRows,
            "Not a dataset created by this performance probe");
    const auto path = (root / L"synthetic.db").wstring();
    Json metrics;
    std::cerr << "phase=native_initialization" << std::endl;
    const auto initialization = Clock::now();
    NativeList fixture(path);
    Require(fixture.model.RowCount() == kRows, "Dataset row count differs from the fixed benchmark");
    fixture.Paint();
    metrics["database_and_hidden_ui_first_result"] = Metric({Milliseconds(initialization)}, 500);

    std::vector<double> paints, selections, firstPages, searches, inputs;
    std::map<std::string, QuerySamples> querySamples;
    for (int sample = 0; sample < kSamples; ++sample) {
        const auto& query = selectedQuery ? *selectedQuery : kQueries[sample % std::size(kQueries)];
        auto& samples = querySamples[query.name];
        std::cerr << "phase=sample query=" << query.name << " completed=" << sample << '/' << kSamples << std::endl;
        fixture.window.SetSearch(L"");
        fixture.AwaitQuery(L"");
        auto start = Clock::now();
        fixture.Paint();
        paints.push_back(Milliseconds(start));

        start = Clock::now();
        fixture.window.SetSelectedIndex(sample + 1);
        fixture.Paint();
        Require(fixture.window.State().SelectedIndex() == sample + 1, "Selection did not move");
        selections.push_back(Milliseconds(start));

        // A fresh repository prevents its count cache from turning every sample into a cache hit.
        auto loader = CreateBackgroundPageLoader(path);
        start = Clock::now();
        const auto page = loader->LoadHistoryPage({0, 50});
        firstPages.push_back(Milliseconds(start));
        Require(page.totalCount == kRows && page.items.size() == 50, "First page result is incorrect");

        const auto queryCpuStart = CpuMilliseconds(false);
        start = Clock::now();
        const auto result = loader->LoadHistoryPage({0, 50, query.text});
        const auto queryTime = Milliseconds(start);
        const auto queryCpu = CpuMilliseconds(false) - queryCpuStart;
        Require(queryCpu >= 0, "Thread CPU time moved backwards");
        searches.push_back(queryTime);
        samples.repository.push_back(queryTime);
        samples.repositoryCpu.push_back(queryCpu);
        Require(result.totalCount == query.expectedCount,
                "Search result count is incorrect");

        const auto inputCpuStart = CpuMilliseconds(true);
        start = Clock::now();
        ::SetWindowTextW(fixture.edit, query.text);
        fixture.window.RouteControlNotification(fixture.edit, EN_CHANGE);
        PumpUntil([&] { return fixture.model.Search() == query.text; });
        const auto dispatched = Clock::now();
        fixture.AwaitFirstQuery(query.text);
        const auto firstResult = Clock::now();
        fixture.AwaitQuery(query.text);
        const auto settled = Clock::now();
        fixture.Paint();
        const auto painted = Clock::now();
        const auto inputCpu = CpuMilliseconds(true) - inputCpuStart;
        Require(inputCpu >= 0, "Process CPU time moved backwards");
        const auto total = Milliseconds(start, painted);
        inputs.push_back(total);
        samples.endToEnd.push_back(total);
        samples.endToEndCpu.push_back(inputCpu);
        samples.dispatch.push_back(Milliseconds(start, dispatched));
        samples.firstResult.push_back(Milliseconds(start, firstResult));
        samples.afterDispatch.push_back(Milliseconds(dispatched, firstResult));
        samples.settle.push_back(Milliseconds(firstResult, settled));
        samples.paint.push_back(Milliseconds(settled, painted));
        Require(fixture.model.RowCount() == result.totalCount, "Native search differs from repository results");
    }
    metrics["cached_hidden_list_paint"] = Metric(paints, 50);
    metrics["selection_and_hidden_list_paint"] = Metric(selections, 70);
    metrics["repository_first_page"] = Metric(firstPages, 20);
    metrics["repository_search_first_page"] = Metric(searches, 40);
    metrics["search_input_to_hidden_result_paint_including_debounce"] = Metric(inputs, 40);

    fixture.window.SetSearch(L"");
    fixture.AwaitQuery(L"");
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    Require(::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                                  sizeof(memory)) != FALSE, "Process memory measurement failed");
    metrics["settled_probe_working_set"] = Metric({memory.WorkingSetSize / (1024.0 * 1024.0)}, 60, "MiB");
    bool withinBudgets = true;
    for (const auto& entry : metrics.items()) withinBudgets &= entry.value()["within_budget"].get<bool>();
    Json perQuery = Json::object();
    for (const auto& query : kQueries) {
        const auto found = querySamples.find(query.name);
        if (found == querySamples.end()) continue;
        const auto& samples = found->second;
        perQuery[query.name] = {
            {"query", query.utf8}, {"expected_count", query.expectedCount},
            {"repository_search_first_page", Metric(samples.repository, 40)},
            {"search_input_to_hidden_result_paint_including_debounce", Metric(samples.endToEnd, 40)},
            {"first_result_available_including_debounce", Distribution(samples.firstResult)},
            {"stages", {{"input_to_dispatch", Distribution(samples.dispatch)},
                        {"dispatch_to_first_result", Distribution(samples.afterDispatch)},
                        {"first_result_to_all_settled", Distribution(samples.settle)},
                        {"final_paint", Distribution(samples.paint)}}},
            {"cpu", {{"repository_thread", Distribution(samples.repositoryCpu)},
                      {"end_to_end_process", Distribution(samples.endToEndCpu)}}},
        };
    }
    return {{"dataset", dataset}, {"build", "Release"}, {"metrics", metrics},
            {"measurement_format", "winclipboardx-performance-v2"},
            {"query_selection", selectedQuery ? selectedQuery->name : "mixed"},
            {"query_metrics", perQuery},
            {"all_measured_budgets_met", withinBudgets},
            {"full_product_acceptance", "not measured"},
            {"limitations", {"The OS file cache is not flushed; initialization is not process cold start.",
                             "Hidden HWND rendering excludes global hotkeys, tray setup, activation and desktop composition.",
                             "Input timing includes the actual search debounce; its 40 ms design target is not relaxed.",
                             "The original input metric waits for all pending pages, then paints. First-result availability is reported separately and does not add an intermediate paint.",
                             "CPU counters have operating-system accounting granularity; short measurements may report zero and process CPU can exceed wall time across threads.",
                             "Working set belongs to this isolated text-only probe, not the complete resident application.",
                             "Seven samples are a regression signal, not a statistically strong latency distribution."}}};
}

bool RepositoryTimingsEnabled() {
    static const bool enabled = [] {
        wchar_t value[2]{};
        return ::GetEnvironmentVariableW(L"WCX_REPOSITORY_PHASES", value, 2) != 1 || value[0] != L'0';
    }();
    return enabled;
}

Json RepositoryPhases(const HistoryPageTimings& t, Clock::time_point returned) {
    using Path = HistoryPageTimings::CountPath;
    Require(t.began != Clock::time_point{} && t.began <= t.snapshotReady && t.snapshotReady <= t.countReady &&
            t.countReady <= returned, "Missing or out-of-order first-page timing boundary");
    Json result = {{"plan_snapshot_token_ms", Milliseconds(t.began, t.snapshotReady)},
                   {"exact_count_ms", Milliseconds(t.snapshotReady, t.countReady)},
                   {"ordered_page_and_projection_ms", Milliseconds(t.countReady, returned)},
                   {"count_path", t.countPath == Path::Full ? "full" : t.countPath == Path::Narrow ? "narrow" : "cache"}};
    result["ascii_body_prefilter"] = t.asciiBodyPrefilter;
    if (t.countPath == Path::Narrow) result["input_candidates"] = t.candidateCount;
    if (t.sparse.measured) {
        const auto& s = t.sparse;
        HistoryPageTimings::SparseRowTimings totals;
        const auto zero = Clock::duration::zero();
        Require(s.setup >= zero && s.orderedIds >= zero, "Negative sparse-page setup or ordering time");
        for (const auto* row : {&s.fullLarge, &s.fullOther, &s.cachedLarge, &s.cachedOther}) {
            Require(row->acceptedPrefixes <= row->rows && row->prefix >= zero && row->boundStep >= zero &&
                    row->materialize >= zero && row->cacheReset >= zero, "Invalid sparse-page row timings");
            totals.rows += row->rows;
            totals.acceptedPrefixes += row->acceptedPrefixes;
            totals.prefix += row->prefix;
            totals.boundStep += row->boundStep;
            totals.materialize += row->materialize;
            totals.cacheReset += row->cacheReset;
        }
        Require(totals.rows == s.pageRows && s.verifiedCreatedRows <= s.fullLarge.rows &&
                s.sharedFrameRows + s.sharedInlineRows <= s.fullOther.rows &&
                s.reusedFrameExcerpts + s.reusedInlineExcerpts <= s.cachedOther.rows &&
                s.fullOther.acceptedPrefixes == 0 && s.cachedOther.acceptedPrefixes == 0,
                "Sparse-page row counts do not reconcile");
        Require(s.setup + s.orderedIds + totals.prefix + totals.boundStep + totals.materialize + totals.cacheReset <=
                    returned - t.countReady, "Sparse-page timings exceed the enclosing phase");
        Require(s.sideFrameRead >= zero && s.sideFrameProjection >= zero &&
                s.sideFrameRead + s.sideFrameProjection <= s.fullOther.boundStep,
                "Side-frame timings exceed full-row work");
        const auto ms = [](Clock::duration duration) { return std::chrono::duration<double, std::milli>(duration).count(); };
        const auto rowJson = [&](const HistoryPageTimings::SparseRowTimings& row) -> Json {
            return {{"rows", row.rows}, {"accepted_bounded_prefix_rows", row.acceptedPrefixes},
                    {"blob_prefix_check_ms", ms(row.prefix)}, {"row_bind_step_ms", ms(row.boundStep)},
                    {"materialize_ms", ms(row.materialize)}, {"cache_and_reset_ms", ms(row.cacheReset)}};
        };
        result[s.filteredOrder ? "filtered_page" : "sparse_page"] = {
            {"setup_ms", ms(s.setup)}, {"ordered_id_iteration_ms", ms(s.orderedIds)},
            {"reused_list_order", s.reusedOrder},
            {"matched_id_scan", s.matchedIdScan},
            {"large_rows", s.fullLarge.rows + s.cachedLarge.rows},
            {"large_rows_with_accepted_prefix", s.fullLarge.acceptedPrefixes + s.cachedLarge.acceptedPrefixes},
            {"index_verified_created_rows", s.verifiedCreatedRows},
            {"shared_frame_rows", s.sharedFrameRows},
            {"shared_inline_rows", s.sharedInlineRows},
            {"bounded_frame_rows", s.boundedFrameRows},
            {"side_frame_read_ms", ms(s.sideFrameRead)},
            {"side_frame_projection_ms", ms(s.sideFrameProjection)},
            {"reused_frame_excerpts", s.reusedFrameExcerpts},
            {"reused_inline_excerpts", s.reusedInlineExcerpts},
            {"totals", rowJson(totals)},
            {"full_row", {{"large", rowJson(s.fullLarge)}, {"other_or_unchecked", rowJson(s.fullOther)}}},
            {"cached_excerpt", {{"large", rowJson(s.cachedLarge)}, {"other_or_unchecked", rowJson(s.cachedOther)}}}};
    }
    return result;
}

long long RequiredPragma(Database& db, const wchar_t* sql) {
    auto statement = db.Prepare(sql);
    Require(statement.Step() && !statement.ColumnText(0).empty(), "Required inspection setting unavailable");
    const auto value = statement.ColumnInt64(0);
    Require(value >= 0, "Invalid inspection setting");
    return value;
}

PROCESS_MEMORY_COUNTERS_EX FreshPageMemory() {
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    Require(::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                                   sizeof(memory)) != FALSE, "Fresh page process memory measurement failed");
    return memory;
}

Json MeasureUncachedPreview(Database& db, HistoryRepository& repository, const HistoryQueryPage& page) {
    Require(!page.empty() && page.front().kind == ItemKind::Text, "Fresh preview requires a bounded long text selection");
    const auto id = page.front().id;
    {
        auto type = db.Prepare(L"SELECT typeof(text_content)='text' FROM main.history_items WHERE id=?");
        type.Bind(1, id);
        const auto bytes = db.HistoryTextByteCount(id); // Header only: do not pre-read the reference before timing.
        Require(type.Step() && type.ColumnInt(0) && bytes && *bytes > 64 * 1024 && *bytes <= 64 * 1024 * 1024,
                "Fresh preview requires a bounded long text selection");
    }
    IO_COUNTERS before{}, after{};
    HistoryPreviewReadTimings phases;
    Require(::GetProcessIoCounters(::GetCurrentProcess(), &before) != FALSE, "Fresh page process I/O measurement failed");
    const auto began = Clock::now();
    const auto body = repository.LoadSharedPreviewText(id, &phases);
    const auto returned = Clock::now();
    Require(::GetProcessIoCounters(::GetCurrentProcess(), &after) != FALSE, "Fresh page process I/O measurement failed");
    const auto mem = FreshPageMemory();
    Require(body && (phases.path == HistoryPreviewReadTimings::Path::Column ||
                     phases.path == HistoryPreviewReadTimings::Path::IncrementalUtf16le) &&
            phases.lookup + phases.materialize <= returned - began &&
            after.ReadOperationCount >= before.ReadOperationCount && after.ReadTransferCount >= before.ReadTransferCount,
            "Invalid fresh preview measurement");
    auto reference = db.Prepare(L"SELECT text_content FROM main.history_items WHERE id=?");
    reference.Bind(1, id);
    Require(reference.Step() && *body == reference.ColumnText(0), "Fresh preview differs from native SQL");
    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    return {{"reference_equal", true}, {"read_path", phases.path == HistoryPreviewReadTimings::Path::Column ? "column" : "incremental_utf16le"},
            {"elapsed_ms", Milliseconds(began, returned)}, {"lookup_ms", ms(phases.lookup)}, {"materialize_ms", ms(phases.materialize)},
            {"read_calls", after.ReadOperationCount - before.ReadOperationCount}, {"read_bytes", after.ReadTransferCount - before.ReadTransferCount},
            {"working_set_bytes", mem.WorkingSetSize}, {"private_bytes", mem.PrivateUsage},
            {"peak_working_set_bytes", mem.PeakWorkingSetSize}, {"peak_private_bytes", mem.PeakPagefileUsage}};
}

Json MeasureFreshPage(const std::wstring& path, const std::wstring& term, std::optional<int> mappingMiB, bool previewMiss) {
    std::error_code error;
    Require(std::filesystem::is_regular_file(std::filesystem::path(path), error) && !error,
            "Real database is missing or inaccessible; no database was created");
    Json samples = Json::array();
    std::cerr << "phase=fresh_page completed=0/" << kSamples << std::endl;
    for (int sample = 1; sample <= kSamples; ++sample) {
        Json result;
        bool timedOut = false;
        try {
            const auto openStart = Clock::now();
            std::unique_ptr<Database> db;
            try { db = Database::OpenForInspection(path); }
            catch (...) { throw std::runtime_error("Real database open failed (strict read-only inspection)"); }
            const auto opened = Clock::now();
            const auto deadline = Clock::now() + std::chrono::seconds(10);
            db->SetCancellationCheck([deadline, &timedOut] {
                if (Clock::now() >= deadline) { timedOut = true; return true; }
                return false;
            });
            if (mappingMiB) {
                switch (*mappingMiB) {
                case 0: db->Execute("PRAGMA main.mmap_size=0"); break;
                case 128: db->Execute("PRAGMA main.mmap_size=134217728"); break;
                case 256: db->Execute("PRAGMA main.mmap_size=268435456"); break;
                case 512: db->Execute("PRAGMA main.mmap_size=536870912"); break;
                default: throw std::runtime_error("Invalid or duplicate real-mode option");
                }
            }
            Json effectiveMapping = nullptr;
            {
                auto mapping = db->Prepare(L"PRAGMA main.mmap_size");
                if (mapping.Step() && !mapping.ColumnText(0).empty()) {
                    const auto value = mapping.ColumnInt64(0);
                    Require(value >= 0, "Invalid inspection setting");
                    effectiveMapping = value;
                }
            }
            Require(RequiredPragma(*db, L"PRAGMA query_only") == 1, "Read-only inspection guard unavailable");
            const auto snapshot = PinPageSnapshot(*db);
            const auto pageSize = RequiredPragma(*db, L"PRAGMA main.page_size");
            const auto pageCount = RequiredPragma(*db, L"PRAGMA main.page_count");
            Require(pageSize > 0 && pageCount <= std::numeric_limits<long long>::max() / pageSize,
                    "Invalid inspection database footprint");
            HistoryPageTimings phases;
            HistoryRepository repository(*db, &phases);
            IO_COUNTERS before{}, after{};
            const auto beforePage = FreshPageMemory();
            Require(::GetProcessIoCounters(::GetCurrentProcess(), &before) != FALSE, "Fresh page process I/O measurement failed");
            const auto pageStart = Clock::now();
            const auto page = repository.ListPage(0, 50, term, {}, 512);
            const auto returned = Clock::now();
            const auto memory = FreshPageMemory();
            Require(::GetProcessIoCounters(::GetCurrentProcess(), &after) != FALSE, "Fresh page process I/O measurement failed");
            Require(after.ReadOperationCount >= before.ReadOperationCount && after.ReadTransferCount >= before.ReadTransferCount,
                    "Fresh page process I/O counters moved backwards");
            Require(page.totalCount >= 0 && page.size() == static_cast<size_t>(std::min(50, page.totalCount)) &&
                    phases.countPath == HistoryPageTimings::CountPath::Full, "Invalid fresh page result");
            result = {{"sample", sample}, {"total_count", page.totalCount}, {"page_rows", page.size()},
                      {"database_bytes", pageSize * pageCount}, {"effective_mapping_bytes", effectiveMapping},
                      {"open_ms", Milliseconds(openStart, opened)}, {"page_ms", Milliseconds(pageStart, returned)},
                      {"working_set_bytes", memory.WorkingSetSize}, {"private_bytes", memory.PrivateUsage},
                      {"working_set_before_bytes", beforePage.WorkingSetSize}, {"private_before_bytes", beforePage.PrivateUsage},
                      {"peak_working_set_bytes", memory.PeakWorkingSetSize},
                      {"read_calls", after.ReadOperationCount - before.ReadOperationCount},
                      {"read_bytes", after.ReadTransferCount - before.ReadTransferCount},
                      {"repository", RepositoryPhases(phases, returned)}};
            if (previewMiss) result["preview_miss"] = MeasureUncachedPreview(*db, repository, page);
#ifdef WINCLIPBOARDX_CAPTURE_WORKLOAD
            result["capture"] = MeasureCaptureWorkload(*db, repository);
#endif
        } catch (...) {
            if (timedOut) throw std::runtime_error("Real fresh page exceeded the 10-second SQLite deadline");
            throw;
        }
        const auto closed = FreshPageMemory();
        result["after_close_working_set_bytes"] = closed.WorkingSetSize;
        result["after_close_private_bytes"] = closed.PrivateUsage;
        samples.push_back(std::move(result));
        std::cerr << "phase=fresh_page completed=" << sample << '/' << kSamples << std::endl;
    }
    return {{"mode", "fresh_page"},
#ifdef WINCLIPBOARDX_CAPTURE_WORKLOAD
            {"diagnostic", "capture-v1"},
#endif
            {"requested_mapping_mib", mappingMiB ? Json(*mappingMiB) : Json(nullptr)},
            {"samples", std::move(samples)}};
}

struct SupersessionTrace {
    HWND window{};
    std::atomic<bool> armNext{false}, ready{false};
    std::vector<std::weak_ptr<const std::wstring>> shows; // UI thread; never holds a preview alive.
    bool tracking = false, sawCancellation = false; // Only the serial worker changes these fields.
    ULONGLONG beforeBytes{}, signalBytes{};
    Clock::time_point signal{};

    void Checkpoint(bool cancelled) {
        if (!tracking) return;
        sawCancellation |= cancelled;
        if (signalBytes) return;
        IO_COUNTERS io{};
        if (::GetProcessIoCounters(::GetCurrentProcess(), &io) && io.ReadTransferCount >= beforeBytes &&
            io.ReadTransferCount - beforeBytes >= 1024 * 1024) {
            signalBytes = io.ReadTransferCount - beforeBytes;
            signal = Clock::now();
            ready.store(true, std::memory_order_release);
            ::PostMessageW(window, WM_NULL, 0, 0); // Wake the UI; never pause the old worker for the switch.
        }
    }
};

struct FirstPageTrace {
    const std::wstring term;
    const std::wstring initialPrefix; // Only the queued-suffix diagnostic traces these page returns.
    const bool selectionPreview = false;
    SupersessionTrace* switching = nullptr;
    Clock::time_point scheduled{}, applying{}, dispatched{}; // UI thread, final edit.
    UINT requestedWaitMs = 0;
    unsigned modelDispatches = 0; // UI thread, all nonempty searches in the sample.
    std::atomic<unsigned> workerFirstPageStarts{0}, workerCountOnlyStarts{0};
    std::atomic<unsigned> workerPrimeStarts{0}, workerPrimedFrames{0};
    std::atomic<unsigned> workerPrimeReturns{0}, workerPrimeCountHits{0}, workerPrimeSelectionHits{0};
    std::atomic<long long> workerPrimeCountMicros{0}, workerPrimeMicros{0};
    std::mutex mutex;
    std::pair<Clock::time_point, HistoryPageTimings> workerPage;
    struct PrefixRead { bool first; size_t rows; Clock::time_point returned; HistoryPageTimings repository; };
    std::vector<PrefixRead> prefixReads;
    struct PreviewRead {
        Clock::time_point began, returned;
        bool samePrevious, reusedObject;
        long long id; // Only for matching the selected row in memory.
        std::weak_ptr<const std::wstring> object;
        ULONGLONG readCalls, readBytes;
        bool cancelled;
    };
    std::vector<PreviewRead> previewReads;

    auto TakePrefixReads() {
        const std::lock_guard lock(mutex);
        std::pair<std::vector<PrefixRead>, std::vector<PreviewRead>> reads;
        reads.first.swap(prefixReads);
        reads.second.swap(previewReads);
        return reads;
    }

    auto ReadPage() {
        const std::lock_guard lock(mutex);
        return workerPage;
    }
    void Reset() {
        scheduled = applying = dispatched = {};
        requestedWaitMs = modelDispatches = 0;
        workerFirstPageStarts.store(0, std::memory_order_relaxed);
        workerCountOnlyStarts.store(0, std::memory_order_relaxed);
        workerPrimeStarts.store(0, std::memory_order_relaxed);
        workerPrimedFrames.store(0, std::memory_order_relaxed);
        workerPrimeReturns.store(0, std::memory_order_relaxed);
        workerPrimeCountHits.store(0, std::memory_order_relaxed);
        workerPrimeSelectionHits.store(0, std::memory_order_relaxed);
        workerPrimeCountMicros.store(0, std::memory_order_relaxed);
        workerPrimeMicros.store(0, std::memory_order_relaxed);
        RecordPage({}, {});
    }
    void RecordPage(Clock::time_point returned, const HistoryPageTimings& timings) {
        const std::lock_guard lock(mutex);
        workerPage = {returned, timings};
    }
};

// The model installs its own generation cancellation; retain it and add a per-job deadline.
class BoundedRealLoader : public ClipboardPageLoader {
public:
    HistoryPageTimings repository;
    BoundedRealLoader(const std::wstring& path, std::shared_ptr<std::atomic<bool>> timedOut,
                      FirstPageTrace* trace = nullptr)
        : timedOut_(std::move(timedOut)), trace_(trace) {
        try { loader_ = CreateInspectionPageLoader(path, RepositoryTimingsEnabled() ? &repository : nullptr); }
        catch (...) { throw std::runtime_error("Real database open failed (strict read-only inspection)"); }
    }
    void SetCancellationCheck(std::function<bool()> check) override {
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        loader_->SetCancellationCheck([check = std::move(check), deadline, flag = timedOut_, switching = trace_ ? trace_->switching : nullptr] {
            const bool cancelled = check && check();
            if (switching) switching->Checkpoint(cancelled);
            if (cancelled) return true;
            if (Clock::now() >= deadline) { *flag = true; return true; }
            return false;
        });
    }
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& r) const override {
        if (trace_ && !r.query.empty()) {
            if (r.offset == 0 && r.limit > 0) trace_->workerFirstPageStarts.fetch_add(1, std::memory_order_relaxed);
            else if (r.primeHistoryRows > 0) trace_->workerPrimeStarts.fetch_add(1, std::memory_order_relaxed);
            else if (r.limit == 0) trace_->workerCountOnlyStarts.fetch_add(1, std::memory_order_relaxed);
        }
        auto page = loader_->LoadHistoryPage(r);
        if (trace_ && r.primeHistoryRows > 0 && RepositoryTimingsEnabled()) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - repository.countReady);
            const auto count = std::chrono::duration_cast<std::chrono::microseconds>(repository.countReady - repository.snapshotReady);
            trace_->workerPrimeReturns.fetch_add(1, std::memory_order_relaxed);
            if (repository.countPath == HistoryPageTimings::CountPath::ExactCache)
                trace_->workerPrimeCountHits.fetch_add(1, std::memory_order_relaxed);
            if (repository.reusedPrimeSelection) trace_->workerPrimeSelectionHits.fetch_add(1, std::memory_order_relaxed);
            trace_->workerPrimeCountMicros.fetch_add(count.count(), std::memory_order_relaxed);
            trace_->workerPrimeMicros.fetch_add(elapsed.count(), std::memory_order_relaxed);
            if (repository.primedFrame) trace_->workerPrimedFrames.fetch_add(1, std::memory_order_relaxed);
        }
        if (trace_ && r.offset == 0 && r.limit > 0 && r.query == trace_->term) {
            const auto returned = Clock::now();
            trace_->RecordPage(returned, repository);
        }
        if (trace_ && r.limit > 0 && !trace_->initialPrefix.empty() && r.query == trace_->initialPrefix) {
            const auto returned = Clock::now();
            const std::lock_guard lock(trace_->mutex);
            trace_->prefixReads.push_back({r.offset == 0, page.items.size(), returned, repository});
        }
        return page;
    }
    HistoryPageResult LoadImagePage(const ClipboardPageRequest& r) const override { return loader_->LoadImagePage(r); }
    FavoritesPageResult LoadFavoritesPage(const ClipboardPageRequest& r) const override { return loader_->LoadFavoritesPage(r); }
    std::optional<int> FindHistoryItemIndex(long long id, const ClipboardPageRequest& r, bool images) const override {
        return loader_->FindHistoryItemIndex(id, r, images);
    }
    std::optional<HistoryItem> GetHistoryItemById(long long id) const override { return loader_->GetHistoryItemById(id); }
    std::optional<FavoriteItem> GetFavoriteItemById(const std::wstring& id) const override { return loader_->GetFavoriteItemById(id); }
    std::optional<std::wstring> LoadPreviewText(long long id) const override { return loader_->LoadPreviewText(id); }
    std::shared_ptr<const std::wstring> LoadSharedHistoryPreviewText(long long id) const override {
        if (!trace_ || (trace_->initialPrefix.empty() && !trace_->selectionPreview)) return loader_->LoadSharedHistoryPreviewText(id);
        IO_COUNTERS before{}, after{};
        if (trace_->selectionPreview) Require(::GetProcessIoCounters(::GetCurrentProcess(), &before), "Selection preview I/O counters unavailable");
        auto* switching = trace_->switching;
        const bool trackOld = switching && switching->armNext.exchange(false);
        if (trackOld) {
            switching->beforeBytes = before.ReadTransferCount;
            switching->signalBytes = 0;
            switching->sawCancellation = false;
            switching->tracking = true;
        }
        const auto began = Clock::now();
        std::shared_ptr<const std::wstring> text;
        std::exception_ptr cancelled;
        try { text = loader_->LoadSharedHistoryPreviewText(id); }
        catch (const std::exception& e) {
            if (!trackOld) throw;
            switching->tracking = false;
            if (!switching->sawCancellation || std::string_view(e.what()) != "History preview read cancelled") throw;
            cancelled = std::current_exception();
        }
        const auto returned = Clock::now();
        if (trackOld) {
            switching->tracking = false;
            Require(text || cancelled, "Superseded old preview missing");
        }
        if (trace_->selectionPreview) Require(::GetProcessIoCounters(::GetCurrentProcess(), &after) &&
            after.ReadOperationCount >= before.ReadOperationCount && after.ReadTransferCount >= before.ReadTransferCount,
            "Selection preview I/O counters unavailable");
        const bool samePrevious = text && lastPreviewId_ == id;
        const bool reusedObject = text && lastPreviewObject_.lock() == text;
        lastPreviewObject_ = text;
        lastPreviewId_ = text ? std::optional<long long>{id} : std::nullopt;
        const std::lock_guard lock(trace_->mutex);
        trace_->previewReads.push_back({began, returned, samePrevious, reusedObject, id, text,
            after.ReadOperationCount - before.ReadOperationCount, after.ReadTransferCount - before.ReadTransferCount, bool(cancelled)});
        if (cancelled) std::rethrow_exception(cancelled);
        return text;
    }
    std::optional<std::wstring> LoadPreviewText(const std::wstring& id) const override { return loader_->LoadPreviewText(id); }
    bool PasteHistoryItem(long long, bool, long long) override { return false; }
    FavoriteToggleResult ToggleFavoriteFromHistory(long long, long long) override { return {}; }
private:
    std::shared_ptr<std::atomic<bool>> timedOut_;
    FirstPageTrace* trace_;
    mutable std::optional<long long> lastPreviewId_; // Worker-only; no ID is serialized.
    mutable std::weak_ptr<const std::wstring> lastPreviewObject_; // Does not keep the body alive for the next sample.
    std::unique_ptr<ClipboardPageLoader> loader_;
};

MainWindowPlatformHooks HiddenMainHooks(FirstPageTrace& trace) {
    MainWindowPlatformHooks hooks;
    hooks.onSearchScheduled = [&trace](const std::wstring& query, UINT waitMs) {
        if (query == trace.term) { trace.scheduled = Clock::now(); trace.requestedWaitMs = waitMs; }
    };
    hooks.onSearchApplying = [&trace](const std::wstring& query) {
        if (query == trace.term) trace.applying = Clock::now();
    };
    hooks.onSearchDispatch = [&trace](const std::wstring& query) {
        if (query == trace.term) trace.dispatched = Clock::now();
        if (!query.empty()) ++trace.modelDispatches;
    };
    hooks.applyVisibilityRequest = [](const MainWindowVisibilityRequest& r) {
        return ::SetWindowPos(r.window, nullptr, r.x, r.y, r.width, r.height,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW) != FALSE;
    };
    return hooks;
}

PreviewWindowPlatformHooks HiddenPreviewHooks() {
    PreviewWindowPlatformHooks hooks;
    hooks.applyVisibilityRequest = [](const PreviewWindowVisibilityRequest& r) {
        return ::SetWindowPos(r.window, nullptr, r.x, r.y, r.width, r.height,
            (r.setWindowPosFlags & ~(SWP_SHOWWINDOW | SWP_NOZORDER)) | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW) != FALSE;
    };
    return hooks;
}

struct RealFixture {
    FirstPageTrace trace;
    std::shared_ptr<std::atomic<bool>> timedOut = std::make_shared<std::atomic<bool>>(false);
    BoundedRealLoader controller;
    MainWindowContentModel model;
    MainWindow window;
    PreviewWindow preview;
    HWND list = nullptr, edit = nullptr;
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ oldBitmap = nullptr;
    Clock::time_point previewReady{};
    std::vector<double> dispatchTimes;

    RealFixture(const std::wstring& path, const std::wstring& term, const std::wstring& initialPrefix, bool selectionPreview = false,
                SupersessionTrace* switching = nullptr, std::function<std::unique_ptr<ClipboardPageLoader>(FirstPageTrace&, std::shared_ptr<std::atomic<bool>>)> experimentalLoader = {})
        : trace{term, initialPrefix, selectionPreview, switching}, controller(path, timedOut), model(controller, ClipboardPageRequest{0, 50}),
          window({}, HiddenMainHooks(trace)),
          preview(PreviewWindowCallbacks{[this](const PreviewWindowShowRequest& r) {
              if (r.kind == PreviewContentKind::Text && model.HistoryPage().request.query == trace.term) {
                  previewReady = Clock::now();
                  if (trace.switching) trace.switching->shows.emplace_back(r.textBody);
              }
          }}, HiddenPreviewHooks()) {
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
        Require(::InitCommonControlsEx(&controls) != FALSE, "Common controls unavailable");
        window.SetAutoHideOnFocusLoss(false);
        Require(window.Create(::GetModuleHandleW(nullptr)), "Native window creation failed");
        Require(preview.Create(::GetModuleHandleW(nullptr)), "Preview window creation failed");
        list = ::FindWindowExW(window.Handle(), nullptr, WC_LISTVIEWW, nullptr);
        edit = ::FindWindowExW(window.Handle(), nullptr, L"EDIT", nullptr);
        Require(list && edit, "Native controls unavailable");
        dc = ::CreateCompatibleDC(nullptr);
        const auto screen = ::GetDC(nullptr);
        bitmap = ::CreateCompatibleBitmap(screen, 800, 800);
        ::ReleaseDC(nullptr, screen);
        Require(dc && bitmap, "Native rendering surface unavailable");
        oldBitmap = ::SelectObject(dc, bitmap);
        model.EnableAsync([this, path, factory = std::move(experimentalLoader)]() -> std::unique_ptr<ClipboardPageLoader> {
                if (factory) return factory(trace, timedOut);
                return std::make_unique<BoundedRealLoader>(path, timedOut, &trace);
            },
            [hwnd = window.Handle()] { ::PostMessageW(hwnd, MainWindow::kContentReadyMessage, 0, 0); });
        window.AttachContentModel(&model);
        window.ShowPopup();
        Require(!::IsWindowVisible(window.Handle()) && !::IsWindowVisible(preview.Handle()), "Hidden window safety check failed");
    }
    ~RealFixture() {
        model.StopAsync();
        window.AttachPreviewWindow(nullptr);
        window.AttachContentModel(nullptr);
        if (window.Handle()) ::DestroyWindow(window.Handle());
        if (oldBitmap) ::SelectObject(dc, oldBitmap);
        if (bitmap) ::DeleteObject(bitmap);
        if (dc) ::DeleteDC(dc);
    }
    void Check() {
        Require(!timedOut->load(), "Real database stage exceeded the 10-second SQLite deadline");
        Require(model.LastError().empty(), "Real background database operation failed");
        Require(!::IsWindowVisible(window.Handle()) && !::IsWindowVisible(preview.Handle()), "Hidden window safety check failed");
    }
    void Step(Clock::time_point deadline) {
        Check();
        MSG message{};
        if (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            Require(message.message != WM_QUIT, "Unexpected WM_QUIT during real measurement");
            const auto start = Clock::now();
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
            dispatchTimes.push_back(Milliseconds(start));
        } else {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            ::MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(std::max<long long>(1, ms)), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
    }
    template<class Predicate> void Await(Predicate ready) {
        const auto deadline = Clock::now() + std::chrono::seconds(12);
        while (!ready()) {
            Require(Clock::now() < deadline, "Real UI stage exceeded its 12-second deadline");
            Step(deadline);
        }
        Check();
    }
    void Paint() {
        RECT bounds{};
        Require(::GetClientRect(list, &bounds) && bounds.right > 0 && bounds.bottom > 0, "Native list has no drawable area");
        ::SendMessageW(list, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
    }
};

struct PrefixTrial {
    bool deferred;
    bool ordered;
    prefix_first_page_experiment::OrderedPhases segments{}; // Worker writes before the page reaches the UI.
    DWORD uiThread = ::GetCurrentThreadId();
    std::atomic<bool> primeStarted{false};
    std::atomic<int> total{-1};
    Clock::time_point countReady{}; // Published by total.store on the worker.
};

// Both arms give the native list a one-page viewport. It never supplies an estimate to a real history list.
class PrefixTrialLoader final : public BoundedRealLoader {
public:
    PrefixTrialLoader(const std::wstring& path, FirstPageTrace& trace, PrefixTrial& trial, std::shared_ptr<std::atomic<bool>> timeout)
        : BoundedRealLoader(path, timeout, &trace), viewportDb_(Database::OpenForInspection(path)), trial_(trial), timeout_(std::move(timeout)) {}
    void SetCancellationCheck(std::function<bool()> check) override {
        const auto deadline = Clock::now() + std::chrono::seconds(10);
        viewportDb_->SetCancellationCheck([check, deadline, flag = timeout_] {
            if (check && check()) return true;
            if (Clock::now() < deadline) return false;
            *flag = true; return true;
        });
        BoundedRealLoader::SetCancellationCheck(std::move(check));
    }
    HistoryPageResult LoadHistoryPage(const ClipboardPageRequest& r) const override {
        if (r.query != L"con") return BoundedRealLoader::LoadHistoryPage(r);
        Require(r.offset == 0 && (r.limit == 0 || r.limit == 50), "Unexpected prefix viewport request");
        if (trial_.deferred && r.limit) {
            auto rows = prefix_first_page_experiment::PrefixFirstPageExperiment(*viewportDb_, r.query, r.limit, 512,
                trial_.ordered ? &trial_.segments : nullptr);
            return {r, static_cast<int>(rows.size()), std::move(rows)};
        }
        if (!r.limit) trial_.primeStarted = true;
        auto page = BoundedRealLoader::LoadHistoryPage(r);
        trial_.countReady = repository.countReady;
        trial_.total.store(page.totalCount);
        if (!r.limit) ::PostThreadMessageW(trial_.uiThread, WM_NULL, 0, 0);
        page.totalCount = static_cast<int>(page.items.size());
        return page;
    }
private:
    std::unique_ptr<Database> viewportDb_;
    PrefixTrial& trial_;
    std::shared_ptr<std::atomic<bool>> timeout_;
};

Json MeasurePrefixFirst(const std::wstring& path, bool ordered) {
    const char* mode = ordered ? "prefix_ids" : "prefix_first";
    Require(RepositoryTimingsEnabled(), "Prefix experiment requires repository phases");
    auto guard = Database::OpenForInspection(path);
    const auto version = guard->ChangeToken();
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    guard->SetCancellationCheck([deadline] { return Clock::now() >= deadline; });
    const auto v = prefix_first_page_experiment::CompareFixedCohorts(*guard, 512, ordered);
    guard->SetCancellationCheck({});
    Require(v.medium.equal && v.sparse.equal && v.zero.equal && v.mediumCovered && v.sparseCovered && v.zeroCovered,
            "Prefix experiment cohort or projection mismatch");
    Json samples = Json::array();
    for (int pair = 1; pair <= 4; ++pair) for (bool immediate : {false, true}) for (int side = 0; side < 2; ++side) {
        const bool deferred = (pair % 2 == 1) == (side == 1);
        std::cerr << "phase=" << mode << " completed=" << samples.size() << "/16" << std::endl;
        PrefixTrial trial{deferred, ordered};
        RealFixture f(path, L"connect", L"con", false, nullptr, [&](FirstPageTrace& trace, auto timeout) {
            return std::make_unique<PrefixTrialLoader>(path, trace, trial, std::move(timeout));
        });
        f.Await([&] { return !f.model.IsLoading(); });
        const auto start = Clock::now();
        f.window.SetSearch(L"con");
        f.Await([&] { return f.model.HistoryPage().request.query == L"con" && f.model.RowCount() == 50 && f.model.ActivePageItemAt(0).has_value(); });
        f.Paint();
        const auto painted = Clock::now();
        if (deferred) f.model.PrimeSearchCount(L"con");
        if (!immediate) f.Await([&] { return trial.total.load() >= 0; });
        ::SendMessageW(f.edit, EM_SETSEL, 3, 3);
        for (wchar_t c : std::wstring_view(L"nect")) {
            ::SendMessageW(f.edit, WM_CHAR, static_cast<WPARAM>(c), 1);
            f.window.RouteControlNotification(f.edit, EN_CHANGE);
        }
        const auto lastKey = Clock::now();
        f.Await([&] { return f.model.HistoryPage().request.query == L"connect" && f.model.ActivePageItemAt(0).has_value(); });
        f.Paint();
        const auto end = Clock::now();
        const auto [returned, phases] = f.trace.ReadPage();
        const auto total = trial.total.load();
        Require(lastKey <= returned && returned <= end && f.model.RowCount() == v.sparse.baselineCount &&
                (total == v.medium.baselineCount || (deferred && immediate && total == -1)) &&
                guard->ChangeToken() == version, "Prefix experiment result or snapshot changed");
        using Path = HistoryPageTimings::CountPath;
        samples.push_back({{"pair", pair}, {"arm", deferred ? "B" : "A"}, {"immediate", immediate},
            {"prefix_paint_ms", Milliseconds(start, painted)}, {"sequence_ms", Milliseconds(start, end)},
            {"suffix_paint_ms", Milliseconds(lastKey, end)}, {"suffix_total", f.model.RowCount()},
            {"prime_started", trial.primeStarted.load()}, {"prefix_total", total < 0 ? Json(nullptr) : Json(total)},
            {"count_ready_ms", total < 0 ? Json(nullptr) : Json(Milliseconds(start, trial.countReady))},
            {"suffix_count_path", phases.countPath == Path::Narrow ? "narrow" : phases.countPath == Path::Full ? "full" : "cache"}});
        if (ordered && deferred) {
            const auto& seg = trial.segments;
            Require(seg.idsMs > 0 && seg.fieldsMs > 0 && seg.idsMs + seg.fieldsMs <= Milliseconds(start, painted),
                    "Invalid ordered prefix timing");
            samples.back()["ordered_ids_ms"] = seg.idsMs;
            samples.back()["project_fields_ms"] = seg.fieldsMs;
        }
    }
    return {{"mode", mode}, {"samples", std::move(samples)}, {"verification", {
        {"medium_total", v.medium.baselineCount}, {"sparse_total", v.sparse.baselineCount}, {"zero_total", v.zero.baselineCount},
        {"rows_compared", v.medium.baselineRows + v.sparse.baselineRows + v.zero.baselineRows}, {"fields_equal", true}}}};
}

// Observe native page replacement without inspecting message text or changing its result.
struct EditSetTextTrace {
    HWND edit;
    int calls = 0;
    Clock::duration elapsed{};
    static LRESULT CALLBACK Observe(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
        if (msg != WM_SETTEXT) return ::DefSubclassProc(hwnd, msg, w, l);
        auto& trace = *reinterpret_cast<EditSetTextTrace*>(data);
        ++trace.calls;
        const auto began = Clock::now();
        const auto result = ::DefSubclassProc(hwnd, msg, w, l);
        trace.elapsed += Clock::now() - began;
        return result;
    }
    explicit EditSetTextTrace(HWND preview) : edit(::FindWindowExW(preview, nullptr, L"EDIT", nullptr)) {
        Require(edit && ::SetWindowSubclass(edit, Observe, 1, reinterpret_cast<DWORD_PTR>(this)), "Selection preview edit tracing unavailable");
    }
    ~EditSetTextTrace() { ::RemoveWindowSubclass(edit, Observe, 1); }
};

// A packed history body lives in the side table when text_z is an empty BLOB.
// Only inspect its declared size here. Full validation belongs in the timed read
// and the independent SQL comparison after display, not in cohort selection.
std::optional<int> SidePreviewBytes(Database& db, long long id) {
    auto header = db.Prepare(L"SELECT substr(b.frame,1,18) FROM main.history_bodies b "
        L"JOIN main.history_items h ON h.id=b.doc WHERE b.doc=? AND h.item_kind='text' AND length(h.text_z)=0");
    header.Bind(1, id);
    if (!header.Step()) return {};
    const auto frame = header.ColumnBlob(0);
    const auto bytes = ZSTD_getFrameContentSize(frame.data(), frame.size());
    Require(bytes != ZSTD_CONTENTSIZE_ERROR && bytes != ZSTD_CONTENTSIZE_UNKNOWN && !(bytes & 1),
            "Invalid selection preview frame header");
    if (bytes > 64 * 1024 * 1024) return {};
    return static_cast<int>(bytes);
}

void VerifySelectionPreview(Database& db, long long id, const std::wstring& body) {
    auto reference = db.Prepare(HasPackedBodies(db)
        ? L"SELECT CASE WHEN h.text_z IS NULL THEN h.text_content ELSE wc_unpack(b.frame) END "
          L"FROM main.history_items h LEFT JOIN main.history_bodies b ON b.doc=h.id "
          L"WHERE h.id=? AND h.item_kind='text' AND ((h.text_z IS NULL AND typeof(h.text_content)='text') OR length(h.text_z)=0)"
        : L"SELECT text_content FROM main.history_items WHERE id=? AND item_kind='text' AND typeof(text_content)='text'");
    reference.Bind(1, id);
    Require(reference.Step() && body == reference.ColumnText(0), "Selection preview differs from native SQL");
}

Json MeasureSupersededPreview(RealFixture& f, Database& db, int bridge, std::pair<int, long long> from,
                              std::pair<int, long long> to) {
    auto& watch = *f.trace.switching;
    watch.window = f.window.Handle();
    Json samples = Json::array();
    std::cerr << "phase=superseded_preview completed=0/" << kSamples << std::endl;
    for (int sample = 1; sample <= kSamples; ++sample) {
        Json row{{"sample", sample}};
        for (bool switchItem : {sample % 2 != 0, sample % 2 == 0}) {
            const bool replacing = f.window.State().SelectedIndex() != bridge;
            const std::weak_ptr<const std::wstring> previous = f.preview.Content().textBody;
            f.window.SetSelectedIndex(bridge);
            f.Await([&] { return !f.model.IsLoading(); });
            Require(f.window.State().SelectedIndex() == bridge && f.preview.IsVisible() && (!replacing || previous.expired()) &&
                    f.trace.TakePrefixReads().second.empty(), "Selection preview owner was not released");
            db.SetCancellationCheck([deadline = Clock::now() + std::chrono::seconds(10)] { return Clock::now() >= deadline; });
            const auto snapshot = PinPageSnapshot(db);
            watch.shows.clear();
            watch.ready = false;
            watch.armNext = switchItem;
            f.previewReady = {};
            const auto firstSelected = Clock::now();
            auto lastSelected = firstSelected;
            Clock::time_point switchApplied{};
            f.window.SetSelectedIndex(from.first);
            const auto displayedOrFailed = [&] { return f.previewReady != Clock::time_point{} || f.model.TextPreviewFailed(); };
            if (switchItem) {
                f.Await([&] { return watch.ready.load(std::memory_order_acquire) || displayedOrFailed(); });
                Require(watch.ready && !displayedOrFailed(), "Superseded preview did not overlap a witnessed read");
                lastSelected = Clock::now();
                f.window.SetSelectedIndex(to.first);
                switchApplied = Clock::now();
                Require(f.window.State().SelectedIndex() == to.first, "Unexpected superseded preview sequence");
            }
            f.Await(displayedOrFailed);
            const auto shown = f.previewReady;
            const auto reads = f.trace.TakePrefixReads().second;
            const auto [targetRow, targetId] = switchItem ? to : from;
            const auto selectedItem = f.model.ActivePageItemAt(f.window.State().SelectedIndex());
            Require(reads.size() == (switchItem ? 2u : 1u) && f.window.State().SelectedIndex() == targetRow &&
                    selectedItem && selectedItem->historyId == targetId && !f.model.TextPreviewFailed(),
                    "Unexpected superseded preview sequence");
            const auto& last = reads.back();
            const auto& body = f.preview.Content().textBody;
            Require(last.id == targetId && !last.cancelled && !last.reusedObject && body && last.object.lock() == body &&
                    f.preview.IsVisible() && lastSelected <= last.began && last.began <= last.returned && last.returned <= shown,
                    "Unexpected superseded preview sequence");
            const auto stale = std::count_if(watch.shows.begin(), watch.shows.end(), [&](const auto& seen) { return seen.lock() != body; });
            Require(!watch.shows.empty() && stale == 0, "Superseded preview showed a stale result");
            VerifySelectionPreview(db, targetId, *body);
            if (switchItem) {
                const auto& old = reads.front();
                Require(old.id == from.second && !old.reusedObject && firstSelected <= old.began && old.began <= watch.signal &&
                        watch.signal <= lastSelected && lastSelected < old.returned && old.returned <= last.began &&
                        watch.signalBytes >= 1024 * 1024 && watch.signalBytes <= old.readBytes && old.readCalls > 0,
                        "Superseded preview did not overlap a witnessed read");
                // A normal old return must outlast the entire selection call, not just its entry. A real token cancellation
                // is itself a witness of retirement and can return before SetSelectedIndex finishes.
                Require(old.cancelled || switchApplied < old.returned, "Old preview finished before the replacement was applied");
                row.update(Json{{"old_outcome", old.cancelled ? "cancelled" : "completed"}, {"reference_equal", true}, {"stale_shows", stale},
                    {"old_start_to_switch_ms", Milliseconds(old.began, lastSelected)}, {"signal_to_switch_ms", Milliseconds(watch.signal, lastSelected)},
                    {"switch_to_old_exit_ms", Milliseconds(lastSelected, old.returned)}, {"old_exit_to_new_start_ms", Milliseconds(old.returned, last.began)},
                    {"new_read_ms", Milliseconds(last.began, last.returned)}, {"new_return_to_show_ms", Milliseconds(last.returned, shown)},
                    {"switch_to_show_ms", Milliseconds(lastSelected, shown)}, {"old_bytes_at_signal", watch.signalBytes},
                    {"old_read_calls", old.readCalls}, {"old_read_bytes", old.readBytes}});
            } else {
                row.update(Json{{"standalone_reference_equal", true}, {"standalone_read_ms", Milliseconds(last.began, last.returned)},
                    {"standalone_to_show_ms", Milliseconds(firstSelected, shown)}, {"standalone_read_calls", last.readCalls},
                    {"standalone_read_bytes", last.readBytes}});
            }
        }
        samples.push_back(std::move(row));
        std::cerr << "phase=superseded_preview completed=" << sample << '/' << kSamples << std::endl;
    }
    return {{"mode", "superseded_preview"}, {"samples", std::move(samples)}};
}

Json MeasureSelectionPreview(const std::wstring& path, const std::wstring& term, bool superseded = false) {
    SupersessionTrace switching;
    RealFixture fixture(path, term, {}, true, superseded ? &switching : nullptr);
    fixture.window.SetSearch(term); // No preview attached: cohort discovery must not warm any full body.
    fixture.Await([&] { return fixture.model.HistoryPage().request.query == term && !fixture.model.IsLoading(); });
    auto db = Database::OpenForInspection(path);
    const auto boundReference = [&] {
        db->SetCancellationCheck([deadline = Clock::now() + std::chrono::seconds(10)] { return Clock::now() >= deadline; });
    };
    boundReference();
    std::vector<std::pair<int, long long>> targets;
    std::vector<int> shortRows;
    int largestBytes = 0;
    size_t largestSlot = 0;
    const bool packed = HasPackedBodies(*db);
    size_t sideTargets = 0;
    for (int i = 0; i < std::min(50, fixture.model.RowCount()); ++i) {
        const auto item = fixture.model.ActivePageItemAt(i);
        if (!item || !item->historyId || item->kind != ItemKind::Text || item->textContent.empty()) continue;
        if (item->textContent.size() < 512) { shortRows.push_back(i); continue; }
        if (targets.size() == 4) continue;
        const auto id = *item->historyId;
        auto bytes = db->HistoryTextByteCount(id);
        const bool side = packed && !bytes;
        if (side) bytes = SidePreviewBytes(*db, id);
        if (!bytes || *bytes <= 64 * 1024 || *bytes > 64 * 1024 * 1024) continue;
        if (side) ++sideTargets;
        else {
            auto type = db->Prepare(L"SELECT 1 FROM main.history_items WHERE id=? AND item_kind='text' AND typeof(text_content)='text'");
            type.Bind(1, id);
            if (!type.Step()) continue;
        }
        Require(std::none_of(targets.begin(), targets.end(), [id](const auto& target) { return target.second == id; }),
                "Selection preview cohort is not distinct");
        if (superseded && *bytes > largestBytes) { largestBytes = *bytes; largestSlot = targets.size(); }
        targets.emplace_back(i, id);
    }
    Require(targets.size() >= 2, "Selection preview requires multiple bounded long texts");
    std::cerr << "phase=preview_cohort side_frames=" << sideTargets << " total=" << targets.size() << std::endl;

    int bridge = -1;
    for (const int i : shortRows) {
        fixture.window.SetSelectedIndex(i);
        if (i == shortRows.front()) fixture.window.AttachPreviewWindow(&fixture.preview);
        const auto selected = fixture.model.ActivePageItemAt(fixture.window.State().SelectedIndex());
        if (selected && fixture.window.State().SelectedIndex() == i && fixture.preview.IsVisible() &&
            fixture.preview.Content().Body() == selected->textContent) {
            bridge = i;
            break;
        }
    }
    Require(bridge >= 0, "Selection preview requires an inline text preview");
    fixture.Await([&] { return !fixture.model.IsLoading(); });
    Require(fixture.trace.TakePrefixReads().second.empty(), "Unexpected selection preview worker read");
    if (superseded) return MeasureSupersededPreview(fixture, *db, bridge, targets[largestSlot], targets[largestSlot == 0 ? 1 : 0]);
    EditSetTextTrace editTrace(fixture.preview.Handle());

    Json samples = Json::array();
    std::cerr << "phase=selection_preview completed=0/" << 3 * targets.size() << std::endl;
    for (size_t slot = 0; slot < targets.size(); ++slot) {
        const auto [row, id] = targets[slot];
        for (const std::string_view scenario : {"first", "held", "released"}) {
            if (scenario == "held") {
                fixture.model.ClearTextPreview(); // The window still owns the previous immutable text.
            } else if (scenario == "released") {
                const std::weak_ptr<const std::wstring> previous = fixture.preview.Content().textBody;
                fixture.window.SetSelectedIndex(bridge); // Inline preview replaces both window owners without a worker read.
                fixture.Await([&] { return !fixture.model.IsLoading(); });
                Require(previous.expired() && fixture.trace.TakePrefixReads().second.empty(), "Selection preview owner was not released");
            }
            boundReference();
            const auto snapshot = PinPageSnapshot(*db); // Independent reference, pinned before selection; read only after onShow.
            editTrace.calls = 0;
            editTrace.elapsed = {};
            fixture.previewReady = {};
            const auto selected = Clock::now();
            fixture.window.SetSelectedIndex(row);
            fixture.Await([&] { return fixture.previewReady != Clock::time_point{} || fixture.model.TextPreviewFailed(); });
            const auto shown = fixture.previewReady;
            const auto reads = fixture.trace.TakePrefixReads().second;
            const auto selectedItem = fixture.model.ActivePageItemAt(fixture.window.State().SelectedIndex());
            Require(reads.size() == 1 && selectedItem && selectedItem->historyId == id && !fixture.model.TextPreviewFailed(),
                    "Unexpected selection preview worker read");
            const auto& read = reads.front();
            const auto& body = fixture.preview.Content().textBody;
            Require(read.id == id && body && read.object.lock() == body && fixture.preview.IsVisible() &&
                    selected <= read.began && read.began <= read.returned && read.returned <= shown &&
                    read.samePrevious == (scenario != "first") && (!read.reusedObject || scenario == "held"),
                    "Invalid selection preview handoff");
            VerifySelectionPreview(*db, id, *body);
            samples.push_back({{"slot", slot + 1}, {"scenario", scenario}, {"same_previous", read.samePrevious},
                {"reused_object", read.reusedObject}, {"reference_equal", true}, {"read_calls", read.readCalls}, {"read_bytes", read.readBytes},
                {"edit_set_text_calls", editTrace.calls}, {"edit_set_text_ms", std::chrono::duration<double, std::milli>(editTrace.elapsed).count()},
                {"select_to_worker_ms", Milliseconds(selected, read.began)}, {"worker_read_ms", Milliseconds(read.began, read.returned)},
                {"worker_to_show_ms", Milliseconds(read.returned, shown)}, {"select_to_show_ms", Milliseconds(selected, shown)}});
            std::cerr << "phase=selection_preview completed=" << samples.size() << '/' << 3 * targets.size() << std::endl;
        }
    }
    return {{"mode", "selection_preview"}, {"samples", std::move(samples)}};
}

// One repository-only comparison. Never serialize SQL, bindings, IDs, or field values.
Json DiagnosePage(const std::wstring& path, const std::wstring& term) {
    auto db = Database::OpenForInspection(path);
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    db->SetCancellationCheck([deadline] { return Clock::now() >= deadline; });
    const auto snapshot = PinPageSnapshot(*db);
    const auto plan = SearchNormalizer::BuildQueryPlan(term);
    const auto& q = plan.normalizedQuery;
    HistoryPageTimings phases;
    auto page = HistoryRepository(*db, &phases).ListPage(0, 50, term, {}, 512);
    const auto returned = Clock::now();
    Json result{{"mode", "page_diagnostic"}, {"rows", page.size()}, {"count", page.totalCount},
                {"production_data_ms", Milliseconds(phases.countReady)}};
    result["repository"] = RepositoryPhases(phases, returned);
    Require(page.totalCount > 50 && page.totalCount <= 512, "Not a bounded sparse page");
    if (term.size() > 1) {
        HistoryRepository typing(*db, &phases);
        typing.ListPage(0, 50, term.substr(0, term.size() - 1), {}, 512);
        const auto next = typing.ListPage(0, 50, term, {}, 512);
        result["after_prefix_data_ms"] = Milliseconds(phases.countReady);
        Require(next.size() == page.size() && next.totalCount == page.totalCount, "Inconsistent narrowed page");
        for (size_t i = 0; i < page.size(); ++i) Require(next[i].id == page[i].id &&
            next[i].searchPreview == page[i].searchPreview && next[i].textContent == page[i].textContent, "Inconsistent narrowed projection");
    }
    // Real-mode needles are ASCII words. Reconstruct the complete small set, then verify order below.
    auto matches = db->Prepare(L"SELECT id FROM history_items WHERE (item_kind='text' AND "
        L"(id IN (SELECT rowid FROM history_fts WHERE history_fts MATCH ?1) OR COALESCE(text_content,'') LIKE ?2)) "
        L"OR image_rel_path LIKE ?2 OR thumb_rel_path LIKE ?2 LIMIT 513");
    matches.Bind(1, plan.ftsQuery); matches.Bind(2, plan.likePattern);
    std::vector<long long> ids;
    while (matches.Step()) ids.push_back(matches.ColumnInt64(0));
    Require(ids.size() == size_t(page.totalCount), "Inconsistent diagnostic count");
    const std::wstring order = L"ORDER BY is_pinned DESC, order_rank DESC, updated_at DESC, id DESC";
    auto idSql = AppendMatchedRowIds(L"SELECT id FROM history_items ", L"id", ids) + order + L" LIMIT ?2 OFFSET ?3";
    const auto full = BaseHistorySelectSql(512, q);
    const auto explain = [&](const std::wstring& sql) {
        Json shape = Json::array();
        auto rows = db->Prepare(L"EXPLAIN QUERY PLAN " + sql);
        while (rows.Step()) {
            auto d = rows.ColumnText(3);
            if (d.find(L"INTEGER PRIMARY KEY") != d.npos) shape.push_back("rowid_search");
            else if (d.find(L"COVERING INDEX") != d.npos) shape.push_back("covering_index");
            else if (d.find(L"SCAN history_items") != d.npos) shape.push_back("history_scan");
            else if (d.find(L"ORDER BY") != d.npos) shape.push_back("order_sort");
        }
        return shape;
    };
    result["nested_plan"] = explain(full + L"WHERE id IN (" + idSql + L") " + order);
    result["id_plan"] = explain(idSql);
    const auto sequential = AppendMatchedRowIds(L"SELECT id FROM history_items ", L"+id", ids) + order + L" LIMIT ? OFFSET ?";
    result["sequential_plan"] = explain(sequential);
    auto start = Clock::now();
    auto ordered = db->Prepare(idSql);
    ordered.Bind(2, 50); ordered.Bind(3, 0);
    ids.clear();
    while (ordered.Step()) ids.push_back(ordered.ColumnInt64(0));
    result["ordered_ids_ms"] = Milliseconds(start);
    Require(ids.size() == page.size(), "Inconsistent diagnostic page");
    start = Clock::now();
    auto scan = db->Prepare(sequential);
    scan.Bind(1, 50); scan.Bind(2, 0);
    size_t position = 0;
    while (scan.Step()) Require(position < ids.size() && scan.ColumnInt64(0) == ids[position++], "Inconsistent sequential order");
    Require(position == ids.size(), "Incomplete sequential order");
    result["sequential_ids_ms"] = Milliseconds(start);
    const auto excerpt = SearchPreviewSql({L"text_content", L"image_rel_path", L"thumb_rel_path"}, q);
    auto encoding = db->Prepare(L"PRAGMA main.encoding");
    const auto storeEncoding = encoding.Step() ? encoding.ColumnText(0) : std::wstring{};
    result["utf8_store"] = storeEncoding == L"UTF-8";
    int hits = 0;
    std::vector<size_t> largeRows;
    start = Clock::now();
    for (size_t i = 0; i < ids.size(); ++i) {
        bool large = false;
        if (!db->TryHistoryProjectionPrefix(ids[i], 512, q, storeEncoding, &large).empty()) ++hits;
        if (large) largeRows.push_back(i);
    }
    result["bounded_body_rows"] = hits;
    result["bounded_body_check_ms"] = Milliseconds(start);
    const std::wstring sqls[]{BaseHistorySelectSql(512), L"SELECT " + excerpt + L" FROM history_items ", full,
        L"SELECT length(CAST(text_content AS BLOB)) FROM history_items ", BaseHistorySelectSql(512, {}, L"''")};
    const char* names[]{"light_prefix_ms", "excerpt_ms", "all_fields_ms", "body_size_query_ms", "metadata_ms"};
    for (int stage = 0; stage < 5; ++stage) {
        const bool bindQuery = stage == 1 || stage == 2;
        start = Clock::now();
        auto row = db->Prepare(sqls[stage] + L"WHERE id=?");
        long long bytes = 0;
        for (size_t i = 0; i < ids.size(); ++i) {
            if (bindQuery) row.Bind(1, q);
            row.Bind(bindQuery ? 2 : 1, ids[i]);
            Require(row.Step() && ids[i] == page[i].id, "Inconsistent diagnostic order");
            if (stage == 1) Require(row.ColumnText(0) == page[i].searchPreview, "Inconsistent excerpt");
            else if (stage == 3) bytes += row.ColumnInt64(0);
            else {
                auto item = ReadHistoryItem(row);
                Require((stage == 4 || item.textContent == page[i].textContent) && (!bindQuery || item.searchPreview == page[i].searchPreview),
                        "Inconsistent diagnostic projection");
                bytes += sizeof(wchar_t) * (item.textContent.size() + item.imageRelPath.size() + item.thumbRelPath.size() +
                    item.legacyContentType.size() + item.sourceApp.size() + item.dedupKey.size() + item.importedLegacyUuid.size() + item.searchPreview.size());
            }
            row.Reset();
        }
        result[names[stage]] = Milliseconds(start);
        if (stage == 2) result["projected_string_bytes"] = bytes;
        if (stage == 3) result["body_bytes"] = bytes;
    }
    if (!largeRows.empty()) {
        // Separate matched, read-only statements; these are not additive parts of the production query.
        const auto group = [&](const std::wstring& columns, auto same) {
            auto row = db->Prepare(L"SELECT " + columns + L" FROM history_items WHERE id=?");
            const auto began = Clock::now();
            for (const auto i : largeRows) {
                row.Bind(1, ids[i]);
                Require(row.Step() && same(row, page[i]), "Inconsistent diagnostic projection");
                row.Reset();
            }
            return Milliseconds(began);
        };
        const std::wstring rest = L"item_kind,image_rel_path,thumb_rel_path,legacy_content_type,source_app,"
                                  L"paste_count,imported_legacy_id,imported_legacy_uuid";
        const auto sameRest = [](Database::Statement& row, const HistoryItem& item) {
            return ItemKindFromStorage(row.ColumnText(0)) == item.kind && row.ColumnText(1) == item.imageRelPath &&
                row.ColumnText(2) == item.thumbRelPath && row.ColumnText(3) == item.legacyContentType &&
                row.ColumnText(4) == item.sourceApp && row.ColumnInt(5) == item.pasteCount &&
                row.ColumnInt64(6) == item.importedLegacyId.value_or(0) && row.ColumnText(7) == item.importedLegacyUuid;
        };
        Json groups{{"rows", largeRows.size()}};
        groups["rank_ms"] = group(L"is_pinned,order_rank,updated_at", [](auto& row, const auto& item) {
            return (row.ColumnInt(0) != 0) == item.pinned && row.ColumnInt64(1) == item.orderRank && row.ColumnInt64(2) == item.updatedAt;
        });
        groups["remaining_with_created_ms"] = group(rest + L",created_at", [&](auto& row, const auto& item) {
            return sameRest(row, item) && row.ColumnInt64(8) == item.createdAt;
        });
        groups["created_only_ms"] = group(L"created_at", [](auto& row, const auto& item) { return row.ColumnInt64(0) == item.createdAt; });
        groups["remaining_without_created_ms"] = group(rest, sameRest);
        result["large_metadata_groups"] = std::move(groups);
    }
    return result;
}

Json MeasureReal(const std::wstring& path, const std::wstring& term, bool queuedSuffix) {
    std::error_code error;
    Require(std::filesystem::is_regular_file(std::filesystem::path(path), error) && !error,
            "Real database is missing or inaccessible; no database was created");
    auto timeout = std::make_shared<std::atomic<bool>>(false);
    Json prefixes = Json::array();
    int repositoryCount = 0;
    BoundedRealLoader loader(path, timeout);
    for (size_t length = 1; length <= term.size(); ++length) {
        std::cerr << "phase=repository_prefix completed=" << length - 1 << '/' << term.size() << std::endl;
        loader.SetCancellationCheck({});
        const auto start = Clock::now();
        try {
            const auto page = loader.LoadHistoryPage({0, 50, term.substr(0, length)});
            const auto returned = Clock::now();
            repositoryCount = page.totalCount;
            prefixes.push_back({{"length", length}, {"count", repositoryCount},
                                {"first_page_items", page.items.size()}, {"elapsed_ms", Milliseconds(start)}});
            if (RepositoryTimingsEnabled()) prefixes.back()["repository"] = RepositoryPhases(loader.repository, returned);
        } catch (...) {
            if (timeout->load()) throw std::runtime_error("Real repository prefix exceeded the 10-second SQLite deadline");
            throw std::runtime_error("Real repository prefix load failed");
        }
    }
    std::cerr << "phase=native_initialization" << std::endl;
    const auto initialQuery = queuedSuffix ? term.substr(0, 3) : std::wstring{};
    RealFixture fixture(path, term, initialQuery);
    fixture.window.AttachPreviewWindow(&fixture.preview);
    fixture.Await([&] { return !fixture.model.IsLoading(); });
    std::vector<double> keyDelay, keyBlocking, firstPaint, previewTimes, prefixSettle;
    Json sampleCounts = Json::array();
    Json firstPagePhases = Json::array();
    bool changed = false;
    Json prefixPhases = Json::array();
    for (int sample = 0; sample < kSamples; ++sample) {
        std::cerr << "phase=typing completed=" << sample << '/' << kSamples << std::endl;
        const auto prefixStart = queuedSuffix ? Clock::now() : Clock::time_point{};
        Clock::time_point firstObserved{};
        fixture.window.SetSearch(initialQuery);
        fixture.Await([&] {
            if (fixture.model.Search() != initialQuery) return false;
            // ResetCaches clears the old page. Observe the applied request, including a genuine empty result,
            // without asking for a row, pumping an extra message, or painting an intermediate frame.
            if (queuedSuffix && firstObserved == Clock::time_point{} && fixture.model.HistoryPage().request.query == initialQuery)
                firstObserved = Clock::now();
            return !fixture.model.IsLoading();
        });
        if (queuedSuffix) {
            const auto settled = Clock::now();
            prefixSettle.push_back(Milliseconds(prefixStart, settled));
            const auto [reads, previews] = fixture.trace.TakePrefixReads();
            Require(!reads.empty() && prefixStart <= reads.front().returned && reads.front().returned <= firstObserved &&
                    firstObserved <= settled, "Missing initial prefix page");
            Json pages = Json::array();
            auto previous = prefixStart;
            for (const auto& read : reads) {
                Require(read.first == pages.empty() && previous <= read.returned && read.returned <= settled,
                        "Invalid initial prefix page sequence");
                pages.push_back({{"first", read.first}, {"rows", read.rows}, {"returned_ms", Milliseconds(prefixStart, read.returned)}});
                if (RepositoryTimingsEnabled()) pages.back()["repository"] = RepositoryPhases(read.repository, read.returned);
                previous = read.returned;
            }
            Json previewReads = Json::array();
            for (const auto& preview : previews) {
                if (preview.began >= prefixStart && preview.returned <= settled)
                    previewReads.push_back({{"began_ms", Milliseconds(prefixStart, preview.began)},
                        {"returned_ms", Milliseconds(prefixStart, preview.returned)}, {"same_previous", preview.samePrevious},
                        {"reused_object", preview.reusedObject}});
            }
            prefixPhases.push_back({{"sample", sample + 1}, {"first_result_observed_ms", Milliseconds(prefixStart, firstObserved)},
                {"observed_to_settled_ms", Milliseconds(firstObserved, settled)}, {"pages", std::move(pages)},
                {"completed_preview_reads", std::move(previewReads)}});
            ::SendMessageW(fixture.edit, EM_SETSEL, initialQuery.size(), initialQuery.size());
        }
        fixture.previewReady = {};
        // The preceding query has settled on this same serial worker; no previous page is in flight.
        fixture.trace.Reset();
        const auto schedule = Clock::now();
        Clock::time_point lastKey{};
        for (size_t index = initialQuery.size(); index < term.size(); ++index) {
            const auto due = queuedSuffix ? schedule : schedule + std::chrono::milliseconds(35 * index);
            while (Clock::now() < due) fixture.Step(due);
            const auto actual = Clock::now();
            keyDelay.push_back(std::max(0.0, Milliseconds(due, actual)));
            ::SendMessageW(fixture.edit, WM_CHAR, static_cast<WPARAM>(term[index]), 1);
            fixture.window.RouteControlNotification(fixture.edit, EN_CHANGE);
            keyBlocking.push_back(Milliseconds(actual));
            lastKey = actual;
        }
        fixture.Await([&] {
            return fixture.model.Search() == term && fixture.model.HistoryPage().request.query == term &&
                (fixture.model.RowCount() == 0 || fixture.model.ActivePageItemAt(0).has_value());
        });
        const auto observed = Clock::now();
        fixture.Paint();
        const auto painted = Clock::now();
        auto& trace = fixture.trace;
        const auto dispatched = trace.dispatched;
        const auto [returned, repository] = trace.ReadPage();
        const auto firstPageStarts = trace.workerFirstPageStarts.load(std::memory_order_relaxed);
        const auto countOnlyStarts = trace.workerCountOnlyStarts.load(std::memory_order_relaxed);
        const auto primeStarts = trace.workerPrimeStarts.load(std::memory_order_relaxed);
        Require(lastKey != Clock::time_point{} && trace.scheduled != Clock::time_point{} &&
                trace.applying != Clock::time_point{} && dispatched != Clock::time_point{} &&
                returned != Clock::time_point{} && lastKey <= trace.scheduled && trace.scheduled <= trace.applying &&
                trace.applying <= dispatched && dispatched <= returned && returned <= observed && observed <= painted &&
                trace.modelDispatches > 0 && firstPageStarts > 0,
                "Missing or out-of-order first-page timing boundary");
        if (queuedSuffix) Require(trace.modelDispatches == 1 && firstPageStarts == 1 && countOnlyStarts == 0 && primeStarts == 0,
                                  "Queued suffix did not issue exactly one complete search");
        firstPaint.push_back(Milliseconds(lastKey, painted));
        firstPagePhases.push_back({{"sample", sample + 1},
            {"last_key_to_model_dispatch_ms", Milliseconds(lastKey, dispatched)},
            {"model_dispatch_to_worker_page_return_ms", Milliseconds(dispatched, returned)},
            {"worker_page_return_to_offscreen_paint_ms", Milliseconds(returned, painted)},
            {"worker_return_to_result_observed_ms", Milliseconds(returned, observed)},
            {"observed_to_offscreen_paint_ms", Milliseconds(observed, painted)},
            {"input_dispatch", {{"key_to_schedule_ms", Milliseconds(lastKey, trace.scheduled)},
                                {"requested_wait_ms", trace.requestedWaitMs},
                                {"schedule_to_apply_ms", Milliseconds(trace.scheduled, trace.applying)},
                                {"apply_to_model_ms", Milliseconds(trace.applying, dispatched)},
                                {"model_dispatches", trace.modelDispatches},
                                {"worker_first_page_starts", firstPageStarts},
                                {"worker_prime_starts", primeStarts},
                                {"worker_prime_returns", trace.workerPrimeReturns.load(std::memory_order_relaxed)},
                                {"worker_prime_count_hits", trace.workerPrimeCountHits.load(std::memory_order_relaxed)},
                                {"worker_prime_selection_hits", trace.workerPrimeSelectionHits.load(std::memory_order_relaxed)},
                                {"worker_prime_count_ms", trace.workerPrimeCountMicros.load(std::memory_order_relaxed) / 1000.0},
                                {"worker_primed_frames", trace.workerPrimedFrames.load(std::memory_order_relaxed)},
                                {"worker_post_count_prime_ms", trace.workerPrimeMicros.load(std::memory_order_relaxed) / 1000.0},
                                {"worker_count_only_starts", countOnlyStarts}}}});
        if (RepositoryTimingsEnabled()) {
            Require(dispatched <= repository.began, "Missing or out-of-order first-page timing boundary");
            firstPagePhases.back()["dispatch_to_repository_entry_ms"] = Milliseconds(dispatched, repository.began);
            firstPagePhases.back()["repository"] = RepositoryPhases(repository, returned);
        }
        fixture.Await([&] { return !fixture.model.IsLoading(); });
        const auto count = fixture.model.RowCount();
        sampleCounts.push_back(count);
        changed |= count != repositoryCount;
        const auto item = fixture.model.ActivePageItemAt(fixture.window.State().SelectedIndex());
        // Only long text guaranteed to trigger the production preview is timed.
        if (item && item->kind == ItemKind::Text && item->textContent.size() >= 512) {
            fixture.Await([&] { return fixture.previewReady != Clock::time_point{}; });
            const auto current = fixture.model.ActivePageItemAt(fixture.window.State().SelectedIndex());
            if (current && current->historyId == item->historyId && fixture.model.Search() == term)
                previewTimes.push_back(Milliseconds(lastKey, fixture.previewReady));
            else changed = true;
        }
    }
    std::cerr << "phase=report" << std::endl;
    if (queuedSuffix) {
        Json result{{"mode", "queued_suffix_diagnostic"}, {"first_page_phases", firstPagePhases},
                    {"initial_prefix_pages_settled", Distribution(prefixSettle)},
                    {"initial_prefix_phases", std::move(prefixPhases)},
                    {"first_page_paint", Distribution(firstPaint)}, {"sample_counts", sampleCounts},
                    {"final_repository_count", repositoryCount}, {"concurrent_change_observed", changed}};
        if (!previewTimes.empty()) result["long_text_preview_ready"] = Distribution(previewTimes);
        return result; // Different delivery pattern: never evaluate the ordinary typing budgets here.
    }
    Json metrics;
    if (!fixture.dispatchTimes.empty()) metrics["message_dispatch_blocking"] = Metric(fixture.dispatchTimes, 50);
    metrics["scheduled_key_delay"] = Metric(keyDelay, 35);
    metrics["key_message_blocking"] = Metric(keyBlocking, 50);
    metrics["last_key_to_first_page_paint"] = Metric(firstPaint, 200);
    if (!previewTimes.empty()) metrics["last_key_to_long_text_preview_ready"] = Metric(previewTimes, 500);
    bool within = true;
    for (const auto& entry : metrics.items()) within &= entry.value()["within_budget"].get<bool>();
    return {{"mode", "real"}, {"metrics", metrics}, {"prefixes", prefixes},
            {"first_page_phases", firstPagePhases},
            {"sample_counts", sampleCounts}, {"concurrent_change_observed", changed},
            {"final_repository_count", repositoryCount}, {"long_text_preview_samples", previewTimes.size()},
            {"all_measured_budgets_met", within},
            {"limitations", {"Read-only live database; prefix counts and UI samples are not a shared snapshot, so differing counts indicate possible concurrent change.",
                "SQLite progress cancellation is per operation and cannot bound opening, filesystem stalls or time inside a blocking OS call.",
                "Seven warm UI samples; typing uses WM_CHAR at 35 ms intervals without system clipboard, physical keyboard or desktop composition.",
                "Preview is measured only for the selected long text (at least 512 UTF-16 units in the loaded page); other selections are not applicable.",
                "The production preview is attached throughout typing; the long-text metric includes retrieval and native EDIT layout.",
                "First-page painting uses WM_PRINTCLIENT on an off-screen bitmap, not screen composition.",
                "Model dispatch is entry to SetSearch; worker page return is the completed first-page loader call. The final phase includes result delivery, UI updates and off-screen paint.",
                "Input phases use the final key and final schedule, apply and model hooks; requested wait is nominal and not additive.",
                "Worker counts are sampled just after first-page paint and include nonempty attempts since the settled clear, including cancellations.",
                "Prime returns, count hits and times include only hints that returned with repository timings. Count and post-count work may overlap typing.",
                "Result observation is the probe's Await return, not necessarily the instant the UI applied the result.",
                "Budgets are probe thresholds: dispatch 50 ms, scheduled delay 35 ms, key blocking 50 ms, first paint 200 ms, preview 500 ms; strict checks only available metrics."}}};
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 1 || std::wstring_view(argv[1]) == L"--measure-real") {
            try {
                std::wstring path, term = L"connect";
                bool strict = false, hasPath = false, hasTerm = false, diagnostic = false, queuedSuffix = false, freshPage = false;
                bool previewMiss = false, selectionPreview = false, supersededPreview = false;
                bool prefixFirst = false, prefixIds = false;
                std::optional<int> mappingMiB;
                for (int i = 2; i < argc; ++i) {
                    const std::wstring option(argv[i]);
                    if (option == L"--strict" && !strict) strict = true;
                    else if (option == L"--prefix-first" && argc == 3) prefixFirst = true;
                    else if (option == L"--prefix-ids" && argc == 3) prefixIds = true;
                    else if (option == L"--page-diagnostic" && !diagnostic && !queuedSuffix) diagnostic = true;
                    else if (option == L"--queued-suffix" && !diagnostic && !queuedSuffix) queuedSuffix = true;
                    else if (option == L"--fresh-page" && !freshPage) freshPage = true;
                    else if (option == L"--preview-miss" && !previewMiss) previewMiss = true;
                    else if (option == L"--selection-preview" && !selectionPreview) selectionPreview = true;
                    else if (option == L"--superseded-preview" && !supersededPreview) supersededPreview = true;
                    else if (option == L"--mapping-mib" && !mappingMiB && i + 1 < argc) {
                        const std::wstring value(argv[++i]);
                        if (value == L"0") mappingMiB = 0;
                        else if (value == L"128") mappingMiB = 128;
                        else if (value == L"256") mappingMiB = 256;
                        else if (value == L"512") mappingMiB = 512;
                        else throw std::runtime_error("Invalid or duplicate real-mode option");
                    }
                    else if (option == L"--database" && !hasPath && i + 1 < argc) {
                        path = argv[++i]; hasPath = true;
                    } else if (option == L"--term" && !hasTerm && i + 1 < argc) {
                        term = argv[++i]; hasTerm = true;
                    } else throw std::runtime_error("Invalid or duplicate real-mode option");
                }
                Require((!freshPage || (!strict && !diagnostic && !queuedSuffix)) && (!mappingMiB || freshPage) &&
                        (!(selectionPreview || supersededPreview) || (!strict && !diagnostic && !queuedSuffix && !freshPage)) &&
                        !(selectionPreview && supersededPreview) &&
                        (!previewMiss || (freshPage && !mappingMiB)),
                        "Invalid or duplicate real-mode option");
                Require(!hasPath || !path.empty(), "Database path must not be empty");
                Require(!term.empty() && term.size() <= 64 && std::all_of(term.begin(), term.end(), [](wchar_t c) {
                    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9');
                }), "Term must contain 1 to 64 ASCII letters or digits");
#ifndef NDEBUG
                throw std::runtime_error("Performance measurements require a Release build");
#endif
                if (!hasPath) path = AppPaths::DatabasePathForTest(DataRootLocator::ResolveActiveDataDirectory(
                    AppPaths::BootstrapPath(), AppPaths::DefaultDataDirectory()));
                Require(std::filesystem::path(path).is_absolute(), "Cannot resolve an absolute real database path; check LocalAppData or --database");
                if (prefixFirst || prefixIds) { std::cout << MeasurePrefixFirst(path, prefixIds).dump(2) << std::endl; return 0; }
                if (selectionPreview || supersededPreview) {
                    std::cout << MeasureSelectionPreview(path, term, supersededPreview).dump(2) << std::endl; return 0;
                }
                if (freshPage) { std::cout << MeasureFreshPage(path, term, mappingMiB, previewMiss).dump(2) << std::endl; return 0; }
                if (diagnostic && !strict) { std::cout << DiagnosePage(path, term).dump(2) << std::endl; return 0; }
                Require(!diagnostic && (!queuedSuffix || (!strict && term.size() >= 5)), "Invalid or duplicate real-mode option");
                const auto result = MeasureReal(path, term, queuedSuffix);
                std::cout << result.dump(2) << std::endl;
                return strict && !result["all_measured_budgets_met"].get<bool>() ? 2 : 0;
            } catch (const std::exception& error) {
                const std::string message = error.what();
                const char* const safe[] = {"Invalid or duplicate real-mode option", "Database path must not be empty",
                    "Term must contain 1 to 64 ASCII letters or digits", "Performance measurements require a Release build",
                    "Cannot resolve an absolute real database path; check LocalAppData or --database",
                    "Real database is missing or inaccessible; no database was created", "Real database open failed (strict read-only inspection)",
                    "Real repository prefix exceeded the 10-second SQLite deadline", "Real repository prefix load failed",
                    "Real database stage exceeded the 10-second SQLite deadline", "Real background database operation failed",
                    "Real fresh page exceeded the 10-second SQLite deadline", "Required inspection setting unavailable",
                    "Invalid inspection setting", "Read-only inspection guard unavailable", "Invalid inspection database footprint",
                    "Fresh page process memory measurement failed", "Fresh page process I/O measurement failed",
                    "Fresh page process I/O counters moved backwards", "Invalid fresh page result",
                    "Fresh preview requires a bounded long text selection", "Invalid fresh preview measurement", "Fresh preview differs from native SQL",
                    "Selection preview edit tracing unavailable",
                    "Prefix experiment requires repository phases", "Prefix experiment cohort or projection mismatch",
                    "Prefix experiment result or snapshot changed", "Unexpected prefix viewport request",
                    "Selection preview cohort is not distinct", "Selection preview requires multiple bounded long texts",
                    "Selection preview requires an inline text preview", "Unexpected selection preview worker read",
                    "Selection preview owner was not released", "Invalid selection preview handoff", "Selection preview differs from native SQL",
                    "Superseded preview did not overlap a witnessed read", "Unexpected superseded preview sequence",
                    "Old preview finished before the replacement was applied",
                    "Superseded preview showed a stale result", "Superseded preview differs from native SQL",
                    "Queued suffix did not issue exactly one complete search",
                    "Missing or out-of-order first-page timing boundary",
                    "Real UI stage exceeded its 12-second deadline", "Hidden window safety check failed"};
                const auto known = std::find_if(std::begin(safe), std::end(safe), [&](const char* s) { return message == s; });
                std::cerr << "performance_probe: " << (known != std::end(safe) ? *known : "Real measurement failed") << std::endl;
                return 1;
            }
        }
        if (argc == 2 && std::wstring_view(argv[1]) == L"--measure-text-capture") {
#ifdef NDEBUG
            std::cout << MeasureTextCapture().dump(2) << std::endl;
            return 0;
#else
            throw std::runtime_error("Performance measurements require a Release build");
#endif
        }
        Require(argc >= 3 && argc <= 6,
                "Usage: performance_probe --measure-text-capture OR --prepare|--measure DATASET_DIRECTORY [--strict] [--query rare_ascii|rare_cjk|common|no_match]");
        const std::wstring mode(argv[1]);
        const auto root = std::filesystem::absolute(argv[2]);
        if (mode == L"--prepare") {
            Require(argc == 3, "--prepare does not accept measurement options");
            Prepare(root);
            return 0;
        }
        Require(mode == L"--measure", "Unknown probe mode");
        bool strict = false;
        const QueryCase* selectedQuery = nullptr;
        for (int index = 3; index < argc; ++index) {
            const std::wstring option(argv[index]);
            if (option == L"--strict" && !strict) strict = true;
            else if (option == L"--query" && selectedQuery == nullptr && index + 1 < argc) {
                const std::wstring name(argv[++index]);
                for (const auto& query : kQueries) {
                    const std::string ascii(query.name);
                    if (name == std::wstring(ascii.begin(), ascii.end())) selectedQuery = &query;
                }
                Require(selectedQuery != nullptr, "Unknown query category");
            } else throw std::runtime_error("Unknown or duplicate probe option");
        }
#ifndef NDEBUG
        throw std::runtime_error("Performance measurements require a Release build");
#endif
        const auto result = Measure(root, selectedQuery);
        std::cout << result.dump(2) << std::endl;
        return strict && !result["all_measured_budgets_met"].get<bool>() ? 2 : 0;
    } catch (const std::exception& error) {
        std::cerr << "performance_probe: " << error.what() << std::endl;
        return 1;
    }
}
