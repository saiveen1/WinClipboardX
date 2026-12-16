#pragma once

#include "core/Models.h"
#include "storage/Database.h"

#include <chrono>
#include <list>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace winclipboardx {

class HistoryPrimeHandoff;

struct HistoryQueryPage {
    int totalCount = 0;
    std::vector<HistoryItem> items;
    std::shared_ptr<const HistoryListIdentity> listIdentity{};

    bool empty() const noexcept { return items.empty(); }
    size_t size() const noexcept { return items.size(); }
    const HistoryItem& operator[](const size_t index) const { return items[index]; }
    const HistoryItem& front() const { return items.front(); }
    auto begin() const noexcept { return items.begin(); }
    auto end() const noexcept { return items.end(); }
};

// Optional per-connection diagnostics for the read-only performance probe; never stores row data.
struct HistoryPageTimings {
    using Clock = std::chrono::steady_clock;
    struct SparseRowTimings {
        size_t rows = 0, acceptedPrefixes = 0;
        Clock::duration prefix{}, boundStep{}, materialize{}, cacheReset{};
    };
    struct SparsePageTimings {
        bool measured = false;
        bool filteredOrder = false; // Medium and broad ordered cursors, distinct from sparse ID pages.
        bool matchedIdScan = false; // Checked membership in the complete count instead of re-running predicates.
        bool reusedOrder = false;
        Clock::duration setup{}, orderedIds{};
        // Nested inside full-row bind/step. No body sizes, IDs or match positions.
        Clock::duration sideFrameRead{}, sideFrameProjection{};
        size_t pageRows = 0, verifiedCreatedRows = 0, sharedFrameRows = 0, reusedFrameExcerpts = 0;
        size_t sharedInlineRows = 0, reusedInlineExcerpts = 0; // Separate from the side-frame counters.
        size_t boundedFrameRows = 0;
        // Other includes rows whose prefix check did not reach blob_bytes.
        SparseRowTimings fullLarge{}, fullOther{}, cachedLarge{}, cachedOther{};
    } sparse;
    Clock::time_point began{}, snapshotReady{}, countReady{};
    enum class CountPath { Full, ExactCache, Narrow } countPath = CountPath::Full;
    int candidateCount = 0;
    bool asciiBodyPrefilter = false;
    bool primedFrame = false;
    bool reusedPrimeSelection = false;
};

struct HistoryPreviewReadTimings {
    using Clock = std::chrono::steady_clock;
    enum class Path { Column, IncrementalUtf16le, SideFrame, Reused } path = Path::Column;
    Clock::duration lookup{}, materialize{};
};

struct FingerprintedText;

class HistoryRepository {
public:
    explicit HistoryRepository(Database& db, HistoryPageTimings* timings = nullptr);

    long long InsertText(const std::wstring& text, const std::wstring& dedupKey, bool pinned, long long timestamp);
    long long InsertText(const FingerprintedText& text, bool pinned, long long timestamp);
    std::optional<long long> FindExactTextId(const FingerprintedText& text) const;
    std::optional<HistoryItem> FindExactText(const std::wstring& text) const;
    void RefreshCapturedText(long long id, long long timestamp);
    long long InsertImage(
        const std::wstring& imageRelPath,
        const std::wstring& thumbRelPath,
        const std::wstring& dedupKey,
        bool pinned,
        long long timestamp);
    // Called inside the image capture write transaction.
    std::optional<long long> RefreshRecentImage(const std::wstring& dedupKey, const std::wstring& imageRelPath,
        const std::wstring& thumbRelPath, unsigned int window, long long timestamp);
    HistoryQueryPage ListPage(
        int offset,
        int limit,
        const std::wstring& query,
        std::optional<ItemKind> kindFilter = std::nullopt,
        int textPreviewLength = 0,
        HistorySortMode sortMode = HistorySortMode::ListOrder,
        int primeHistoryRows = 0,
        HistoryPrimeHandoff* handoff = nullptr) const;
    std::optional<HistoryItem> SetPinned(long long id, bool pinned, long long now);
    std::optional<HistoryItem> TogglePinned(long long id, long long now);
    std::optional<int> FindIndex(long long id, const std::wstring& query,
                                std::optional<ItemKind> kindFilter = std::nullopt,
                                HistorySortMode sortMode = HistorySortMode::ListOrder) const;
    bool DeleteById(long long id);
    void MoveToTop(long long id, long long timestamp);
    void IncrementPasteCount(long long id, long long timestamp);
    void TrimToLimit(unsigned int limit);
    std::optional<HistoryItem> GetById(long long id) const;
    std::optional<std::wstring> ReadPreviewText(long long id, HistoryPreviewReadTimings* timings = nullptr) const;
    std::shared_ptr<const std::wstring> LoadSharedPreviewText(long long id, HistoryPreviewReadTimings* timings = nullptr) const;

private:
    friend class ClipboardCaptureService;
    // Only the capture service owns the surrounding write transaction.
    long long InsertCapturedText(const FingerprintedText& text, long long timestamp);
    long long InsertTextRow(const FingerprintedText& text, bool pinned, long long timestamp, bool packed);

    struct CountCache {
        DatabaseChangeToken token;
        std::wstring query;
        std::optional<ItemKind> kindFilter;
        int totalCount = 0;
        bool useCjkCandidates = false;
        std::vector<long long> matchedIds;
        std::optional<int> unfilteredTotal = std::nullopt;
        int orderedRows = 0;
        int primeRows = 0;
        size_t primeIndex = 0; // matchedIds.size() if the shortlist had no eligible frame.
        std::shared_ptr<const HistoryListIdentity> listIdentity{};
        void RememberListOrder(int offset, const std::vector<HistoryItem>& rows);
    };

    struct PreviewRef {
        DatabaseChangeToken token;
        long long id = 0;
        std::weak_ptr<const std::wstring> body;
    };
    struct ExcerptHit {
        // Offset and length in the rendered excerpt; never retain a copy of the query.
        size_t offset = 0, units = 0;
        static ExcerptHit Locate(std::wstring_view preview, std::wstring_view word);
        bool Matches(std::wstring_view preview, std::wstring_view word) const;
    };
    struct CachedProjection {
        HistoryItem item;
        ExcerptHit first;
        std::wstring extendedPreview;
        ExcerptHit extended;
        bool inlineHit = false;
        bool multiRead = false;
        unsigned char remainingTurns = 0;
        void RefreshProtection() { remainingTurns = multiRead ? 2 : 0; }
        void RememberExtension(std::wstring_view word, const std::wstring& preview);
    };
    Database& db_;
    HistoryPageTimings* timings_;
    mutable std::optional<CountCache> countCache_;
    mutable std::optional<CountCache> sparseCount_; // One complete unfiltered hint or narrowed word, up to 512 IDs.
    mutable int projectionLength_ = 0;
    mutable std::list<CachedProjection> projections_, largeProjections_;
    mutable PreviewRef lastPreview_{};
};

}  // namespace winclipboardx
