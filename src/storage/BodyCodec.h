#pragma once

#include <windows.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

struct sqlite3;

namespace winclipboardx {

class HistoryPrimeHandoff;
class Database;
struct DatabaseCancellation;

// Only the two packing-trigger helpers, wc_pack_legacy and wc_utf16_bytes,
// are schema-callable; all other codec functions are DIRECTONLY.
// wc_pack(TEXT): checked UTF-16LE zstd frame, or NULL unless strictly smaller
// than both the original TEXT representation and its UTF-16LE representation.
// wc_pack_legacy(TEXT): same encoder, but returns NULL if a legacy TEXT value is
// oversized or cannot be represented losslessly. Type, OOM and codec errors still fail.
// wc_utf16_bytes(TEXT): UTF-16 byte count including embedded NULs, excluding the terminator.
// wc_unpack(BLOB): the complete checked TEXT, including embedded NULs.
// wc_match_window(BLOB,TEXT): checked first-hit context for a normalized preview literal,
// or NULL on a miss. Unlike LIKE, preview matching can see past an embedded NUL.
// wc_contains(BLOB,TEXT): default LIKE '%literal%' for 1..64 ASCII letters/digits.
// wc_prefix(BLOB,INTEGER): first 0..4096 Unicode scalars up to (excluding) NUL,
// like substr(text,1,n). Bounded preview output, NOT an integrity shortcut: even
// for n=0 the entire frame, checksum and UTF-16 stream must validate.
// Wrong storage classes, missing frames and invalid input are SQL errors.
void RegisterBodyFunctions(sqlite3* db, HMODULE sqliteModule,
                           std::weak_ptr<const DatabaseCancellation> cancellation = {});

// For incremental input, frame must include the complete header. Each refill
// returns the next borrowed slice (empty at EOF) and can reuse the previous buffer.
using BodyFrameRefill = std::function<std::string_view()>;

// Compare literal UTF-16, including embedded NUL. Validate the entire frame even on a mismatch.
bool BodyFrameEquals(std::string_view frame, std::wstring_view expected,
                     const std::function<bool()>& cancelled, const BodyFrameRefill& refill = {});

// Full row reads only. The frame is borrowed until this call returns.
// Preserve the same UTF-16 result as selecting wc_unpack on this connection.
std::wstring DecodeStoredBody(Database& db, std::string_view frame);

// Decode a complete preview directly into its owner, validating every chunk.
// Cancellation or a malformed frame throws; no partial text is returned.
std::wstring DecodeBodyPreview(std::string_view frame, const std::function<bool()>& cancelled,
                               const BodyFrameRefill& refill = {});

// Both fields come from one fully validated frame. An empty window means no literal hit.
struct BodyProjection {
    std::wstring prefix, window;
    bool boundedScratch = false; // No full-sized decoded buffer was needed.
    // Optional first hit of the same ASCII word followed by a different letter or digit.
    wchar_t continuation = 0;
    std::wstring continuationWindow;
};
// A cancelled visible projection throws. If supplied, rewind makes the next
// refill return the first slice of the same frame for NUL-sensitive windows.
BodyProjection ProjectBodyFrame(std::string_view frame, int chars, std::wstring_view literal,
                                const std::function<bool()>& cancelled = {}, const BodyFrameRefill& refill = {},
                                bool includeContinuation = false, const std::function<void()>& rewind = {});
inline constexpr int kMaxPrimeFrameBytes = 12 * 1024 * 1024;
// Optional work only: abandon deep hits or obsolete requests without returning partial data.
std::optional<BodyProjection> TryPrimeBodyFrame(std::string_view frame, int chars, std::wstring_view literal,
                                               const std::function<bool()>& cancelled,
                                               HistoryPrimeHandoff* handoff = nullptr,
                                               const BodyFrameRefill& refill = {});

} // namespace winclipboardx
