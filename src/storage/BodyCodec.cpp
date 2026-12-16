#include "storage/BodyCodec.h"
#include "core/HistoryPrimeHandoff.h"
#include "storage/Database.h"
#include "storage/SearchMatchWindow.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif
// Stable input is exposed by the pinned static zstd headers.
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

namespace winclipboardx {
namespace {
static_assert(sizeof(wchar_t) == 2, "Body frames contain Windows UTF-16LE");
constexpr size_t kMaxBytes = 1'000'000'000; // Same value limit as P40, before allocation.
constexpr size_t kMaxWindow = 8 * 1024 * 1024; // More than the level-3 encoder needs.
constexpr size_t kDirectProjectionBytes = 2 * 1024 * 1024;
constexpr int kMaxPrefix = 4096;

void Require(bool ok, const char* error) { if (!ok) throw std::runtime_error(error); }
template<class T> T Symbol(HMODULE dll, const char* name) {
    const auto proc = GetProcAddress(dll, name);
    Require(proc != nullptr, "Required body codec API is unavailable");
    return reinterpret_cast<T>(proc);
}

#define Z(name) ZSTD_##name
using InputBuffer = ZSTD_inBuffer;
using OutputBuffer = ZSTD_outBuffer;
constexpr auto kLevel = ZSTD_c_compressionLevel, kSize = ZSTD_c_contentSizeFlag, kChecksum = ZSTD_c_checksumFlag;

size_t Checked(size_t result) {
    Require(!Z(isError)(result), "Body frame codec error");
    return result;
}
struct Frame {
    const unsigned char* p;
    size_t n;
    const BodyFrameRefill* refill = nullptr; // Only for cancellable streaming reads.
};
size_t RawSize(Frame frame) {
    Require(frame.p && frame.n >= 6 && frame.n <= kMaxBytes && !std::memcmp(frame.p, "\x28\xb5\x2f\xfd", 4) &&
            (frame.p[4] & 0x1f) == 4, "Invalid body frame header"); // checksum required, no dictionary/reserved bits
    const auto raw = Z(getFrameContentSize)(frame.p, frame.n);
    Require(raw <= kMaxBytes && !(raw & 1), "Invalid UTF-16 body frame size"); // includes unknown/error sentinels
    const auto base = 1ULL << (10 + (frame.p[5] >> 3));
    const auto window = (frame.p[4] & 0x20) ? raw : base + (base / 8) * (frame.p[5] & 7);
    Require(window <= kMaxWindow, "Body frame window exceeds codec limit");
    // With partial input, DecodeChunks must prove exact end-of-frame and EOF together.
    if (!frame.refill)
        Require(Checked(Z(findFrameCompressedSize)(frame.p, frame.n)) == frame.n, "Trailing or truncated body frame");
    return static_cast<size_t>(raw);
}

// Distinguish unrepresentable legacy TEXT from engine, memory and frame integrity errors.
struct InvalidText : std::runtime_error { using std::runtime_error::runtime_error; };
void RequireText(bool ok, const char* error) { if (!ok) throw InvalidText(error); }

// Preserve all Unicode scalars (including BOM and embedded NUL); reject isolated surrogate units.
// A pending high surrogate may straddle streamed output chunks.
template<class Visit> void Scalars(std::wstring_view text, wchar_t& high, Visit visit) {
    for (wchar_t c : text) {
        if (high) {
            RequireText(c >= 0xdc00 && c <= 0xdfff, "Invalid UTF-16 body");
            visit(high, c);
            high = 0;
        } else if (c >= 0xd800 && c <= 0xdbff) {
            high = c;
        } else {
            RequireText(c < 0xdc00 || c > 0xdfff, "Invalid UTF-16 body");
            visit(c, 0);
        }
    }
}
template<bool DetectNul = false> bool ValidateChunk(std::wstring_view text, wchar_t& high) {
    bool hasNul = false;
    const auto ignore = [](wchar_t, wchar_t) {};
#if defined(__SSE2__) || defined(_M_X64)
    // Only D800-DFFF need pairing. A high surrogate from the previous block
    // must be consumed even when the next block contains no surrogates.
    constexpr size_t units = sizeof(__m128i) / sizeof(wchar_t);
    auto zeroLanes = _mm_setzero_si128();
    while (text.size() >= units) {
        __m128i block;
        std::memcpy(&block, text.data(), sizeof(block));
        if constexpr (DetectNul) zeroLanes = _mm_or_si128(zeroLanes, _mm_cmpeq_epi16(block, _mm_setzero_si128()));
        const auto pairs = _mm_cmpeq_epi16(_mm_srli_epi16(block, 11), _mm_set1_epi16(0xd800 >> 11));
        if (high || _mm_movemask_epi8(pairs)) Scalars(text.substr(0, units), high, ignore);
        text.remove_prefix(units);
    }
    if constexpr (DetectNul) hasNul = _mm_movemask_epi8(zeroLanes) != 0;
#endif
    Scalars(text, high, ignore);
    return DetectNul && (hasNul || text.find(L'\0') != text.npos);
}
void Validate(std::wstring_view text) {
    wchar_t high = 0;
    ValidateChunk(text, high);
    RequireText(!high, "Invalid trailing UTF-16 surrogate");
}

struct PackedFrame {
    std::unique_ptr<unsigned char[]> data;
    size_t used = 0;
};

PackedFrame Pack(std::wstring_view text, size_t sourceBytes) {
    const size_t bytes = text.size() * 2;
    RequireText(bytes <= kMaxBytes, "Body text exceeds codec limit");
    Validate(text);
    if (!bytes) return {};
    using Context = std::remove_pointer_t<decltype(Z(createCCtx)())>;
    auto deleter = Z(freeCCtx);
    std::unique_ptr<Context, decltype(deleter)> ctx(Z(createCCtx)(), deleter);
    if (!ctx) throw std::bad_alloc();
    Checked(Z(CCtx_setParameter)(ctx.get(), kLevel, 3));
    Checked(Z(CCtx_setParameter)(ctx.get(), kSize, 1));
    Checked(Z(CCtx_setParameter)(ctx.get(), kChecksum, 1));
    // Stream only when limiting the destination saves at least 3 MiB.
    const bool bounded = bytes >= sourceBytes + 3u * 1024 * 1024;
    const size_t capacity = bounded ? sourceBytes : Checked(Z(compressBound)(bytes));
    // Leave the buffer uninitialized. Only the prefix written by zstd goes to SQLite.
    std::unique_ptr<unsigned char[]> frame(new unsigned char[capacity]);
    if (bounded) {
        // Keep the input alive and unchanged across calls. Buffering copied
        // chunks instead can change the encoded bytes at window boundaries.
        Checked(Z(CCtx_setParameter)(ctx.get(), ZSTD_c_stableInBuffer, 1));
        InputBuffer src{text.data(), bytes, 0};
        OutputBuffer dst{frame.get(), capacity, 0};
        for (;;) {
            const auto before = src.pos + dst.pos;
            const auto more = Checked(Z(compressStream2)(ctx.get(), &dst, &src, ZSTD_e_end));
            if (dst.pos == capacity) return {}; // Keep raw TEXT without recompressing.
            if (!more) break;
            Require(src.pos + dst.pos > before, "Stalled body frame encoder");
        }
        Require(src.pos == bytes && dst.pos, "Incomplete body frame");
        return {std::move(frame), dst.pos};
    }
    const auto used = Checked(Z(compress2)(ctx.get(), frame.get(), capacity, text.data(), bytes));
    if (used >= std::min(bytes, sourceBytes)) return {};
    return {std::move(frame), used};
}
std::wstring_view DecodeInto(Frame frame, wchar_t* output, size_t bytes) {
    Require(Checked(Z(decompress)(output, bytes, frame.p, frame.n)) == bytes, "Body frame size mismatch");
    const std::wstring_view body(output, bytes / sizeof(wchar_t));
    Validate(body);
    return body;
}
std::wstring Unpack(Frame frame, size_t n) {
    std::wstring out(n / 2, L'\0');
    DecodeInto(frame, out.data(), n);
    return out;
}
template<class Visit> bool DecodeChunks(Frame frame, size_t expected, wchar_t* scratch, size_t capacity, Visit visit) {
    using Stream = std::remove_pointer_t<decltype(Z(createDStream)())>;
    auto deleter = Z(freeDStream);
    std::unique_ptr<Stream, decltype(deleter)> stream(Z(createDStream)(), deleter);
    if (!stream) throw std::bad_alloc();
    Checked(Z(initDStream)(stream.get()));
    InputBuffer src{frame.p, frame.n, 0};
    size_t supplied = frame.n;
    auto* bytes = reinterpret_cast<unsigned char*>(scratch);
    size_t total = 0, carry = 0;
    for (;;) {
        const size_t prev = src.pos;
        OutputBuffer dst{bytes + carry, capacity - carry, 0};
        const auto left = Checked(Z(decompressStream)(stream.get(), &dst, &src));
        Require(dst.pos <= expected - total, "Body frame expands past declared size");
        total += dst.pos;
        const size_t used = carry + dst.pos;
        if (!visit(std::wstring_view(scratch, used / sizeof(wchar_t)))) return false;
        carry = used % 2;
        if (carry) bytes[0] = bytes[used - 1];
        if (!left) break;
        Require(prev != src.pos || dst.pos, "Stalled body frame decoder");
        if (frame.refill && src.pos == src.size) {
            const auto next = (*frame.refill)();
            if (next.empty()) frame.refill = nullptr; // The decoder can still have buffered output.
            else {
                Require(next.size() <= kMaxBytes - supplied, "Body frame exceeds codec limit");
                supplied += next.size();
                src = {next.data(), next.size(), 0};
            }
        }
    }
    Require(src.pos == src.size && total == expected && !carry, "Incomplete UTF-16 body frame");
    Require(!frame.refill || (*frame.refill)().empty(), "Trailing body frame data");
    return true;
}
std::wstring Prefix(Frame frame, size_t bytes, int chars, const DatabaseCancellation* cancellation) {
    std::array<wchar_t, 16 * 1024> scratch;
    std::wstring out;
    wchar_t high = 0;
    DecodeChunks(frame, bytes, scratch.data(), sizeof(scratch), [&](std::wstring_view chunk) {
        if (cancellation && cancellation->Requested()) throw std::runtime_error("Body prefix cancelled");
        // Once the prefix is complete, validate the tail without extracting scalars.
        if (!chars) {
            ValidateChunk(chunk, high);
            return true;
        }
        Scalars(chunk, high, [&](wchar_t first, wchar_t low) {
            if (!first) chars = 0; // SQLite substr/length stop at the first NUL.
            if (chars) { out += first; if (low) out += low; --chars; }
        });
        return true;
    });
    RequireText(!high, "Invalid trailing UTF-16 surrogate");
    return out;
}
#undef Z

wchar_t Fold(wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c; }
#if defined(__SSE2__) || defined(_M_X64)
template<bool StopAtNul>
const wchar_t* FindPackedHit(std::wstring_view body, std::wstring_view word, bool* stopped = nullptr) {
    const auto n = word.size();
    const auto* end = body.data() + body.size();
    // Check eight starts at once. ORing 0x20 is a filter only: it can turn a
    // control character into a digit, so verify all units of each candidate.
    const auto first = _mm_set1_epi16(word[0] | 0x20);
    const auto last = _mm_set1_epi16(word[n - 1] | 0x20);
    const auto bit = _mm_set1_epi16(0x20);
    const auto matches = [&](const wchar_t* p) {
        for (size_t i = 0; i < n; ++i) if (Fold(p[i]) != word[i]) return false;
        return true;
    };
    while (body.size() >= n + 7) {
        __m128i starts, ends;
        std::memcpy(&starts, body.data(), sizeof(starts));
        // LIKE stops at NUL. Leave this group for the scalar tail. A match
        // starting in an earlier group cannot straddle NUL in an ASCII word.
        if (StopAtNul && _mm_movemask_epi8(_mm_cmpeq_epi16(starts, _mm_setzero_si128()))) break;
        std::memcpy(&ends, body.data() + n - 1, sizeof(ends));
        const auto candidates = _mm_and_si128(_mm_cmpeq_epi16(_mm_or_si128(starts, bit), first),
                                              _mm_cmpeq_epi16(_mm_or_si128(ends, bit), last));
        auto p = body.data();
        for (int mask = _mm_movemask_epi8(candidates); mask; mask >>= 2, ++p)
            if ((mask & 1) && matches(p)) return p;
        body.remove_prefix(8);
    }
    while (body.size() >= n && (!StopAtNul || body.front())) {
        if (matches(body.data())) return body.data();
        body.remove_prefix(1);
    }
    // On a miss the remaining starts either begin at NUL or are too short.
    // Inspect just this suffix so the next chunk cannot match past a NUL.
    if (stopped) *stopped = body.find(L'\0') != body.npos;
    return end;
}
#endif

bool Contains(std::wstring_view body, std::wstring_view literal, bool* stopped = nullptr) {
    Require(!literal.empty() && literal.size() <= 64, "Invalid body search literal length");
    std::array<wchar_t, 64> word{};
    const auto n = literal.size();
    for (size_t i = 0; i < n; ++i) {
        const wchar_t c = word[i] = Fold(literal[i]);
        Require((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9'), "Body search requires an ASCII alphanumeric literal");
    }
#if defined(__SSE2__) || defined(_M_X64)
    return FindPackedHit<true>(body, {word.data(), n}, stopped) != body.data() + body.size();
#else
    std::array<size_t, 128> shift;
    shift.fill(n);
    for (size_t i = 0; i + 1 < n; ++i) shift[word[i]] = n - 1 - i;
    const size_t length = std::min(body.size(), body.find(L'\0'));
    if (stopped) *stopped = length != body.size();
    for (size_t end = n; end <= length;) {
        size_t k = n;
        while (k && Fold(body[end - n + k - 1]) == word[k - 1]) --k;
        if (!k) return true;
        const auto last = Fold(body[end - 1]);
        end += last < 128 ? shift[last] : n;
    }
    return false;
#endif
}

bool ContainsLargeFrame(Frame frame, size_t bytes, std::wstring_view word, const DatabaseCancellation* cancellation) {
    Require(!word.empty() && word.size() <= 64, "Invalid body search literal length");
    // Preserve only starts which could still finish in the next output chunk.
    // LIKE stops at NUL, but checksum and UTF-16 validation must reach EOF.
    constexpr size_t chunkBytes = 128 * 1024;
    const auto overlap = word.size() - 1;
    std::unique_ptr<wchar_t[]> buffer(new wchar_t[overlap + chunkBytes / sizeof(wchar_t)]);
    auto* const scratch = buffer.get() + overlap;
    size_t carry = 0;
    wchar_t high = 0;
    bool matched = false, stopped = false;
    DecodeChunks(frame, bytes, scratch, chunkBytes, [&](std::wstring_view part) {
        if (cancellation && cancellation->Requested()) throw std::runtime_error("Body search cancelled");
        ValidateChunk(part, high);
        if (matched || stopped || part.empty()) return true;
        const std::wstring_view block(scratch - carry, carry + part.size());
        matched = Contains(block, word, &stopped);
        if (!matched && !stopped) {
            carry = std::min(overlap, block.size());
            if (carry)
                std::memmove(scratch - carry, block.data() + block.size() - carry, carry * sizeof(wchar_t));
        }
        return true;
    });
    RequireText(!high, "Invalid trailing UTF-16 surrogate");
    return matched;
}

// Use only symbols from Database's already selected SQLite implementation. No sqlite import library.
struct sqlite3_context;
struct sqlite3_value;
using CancellationSlot = std::weak_ptr<const DatabaseCancellation>;
using Destroy = void (*)(void*);
using Scalar = void (*)(sqlite3_context*, int, sqlite3_value**);
struct SqlApi {
    HMODULE module;
#define ENTRY(ret, name, sig) ret (__cdecl *name) sig = Symbol<decltype(name)>(module, "sqlite3_" #name)
    ENTRY(int, create_function_v2, (sqlite3*, const char*, int, int, void*, Scalar, Scalar, void (*)(sqlite3_context*), Destroy));
    ENTRY(int, value_type, (sqlite3_value*));
    ENTRY(void*, user_data, (sqlite3_context*));
    ENTRY(sqlite3_value*, value_dup, (const sqlite3_value*));
    ENTRY(void, value_free, (sqlite3_value*));
    ENTRY(const unsigned char*, value_text, (sqlite3_value*));
    // Optional since SQLite 3.40; older winsqlite3 also supports lossless packing below.
    int (*value_encoding)(sqlite3_value*) = reinterpret_cast<decltype(value_encoding)>(GetProcAddress(module, "sqlite3_value_encoding"));
    ENTRY(const void*, value_text16, (sqlite3_value*));
    ENTRY(int, value_bytes16, (sqlite3_value*));
    ENTRY(const void*, value_blob, (sqlite3_value*));
    ENTRY(int, value_bytes, (sqlite3_value*));
    ENTRY(long long, value_int64, (sqlite3_value*));
    ENTRY(void, result_int, (sqlite3_context*, int));
    ENTRY(void, result_blob, (sqlite3_context*, const void*, int, Destroy));
    ENTRY(void, result_text16, (sqlite3_context*, const void*, int, Destroy));
    ENTRY(void, result_error, (sqlite3_context*, const char*, int));
    ENTRY(void, result_error_nomem, (sqlite3_context*));
#undef ENTRY
};
const SqlApi& Sql(HMODULE module = nullptr) {
    static const SqlApi api{module}; // First call is registration, before any SQL evaluation.
    return api;
}
std::wstring_view Text(sqlite3_value* value) {
    const auto& api = Sql();
    Require(api.value_type(value) == 3, "Body codec requires TEXT");
    const auto* text = static_cast<const wchar_t*>(api.value_text16(value));
    if (!text) throw std::bad_alloc();
    const int bytes = api.value_bytes16(value);
    RequireText(bytes >= 0 && bytes % 2 == 0, "Invalid SQLite UTF-16 byte count");
    return {text, static_cast<size_t>(bytes / 2)};
}
auto CopyValue(sqlite3_value* value) {
    const auto& api = Sql();
    std::unique_ptr<sqlite3_value, decltype(api.value_free)> copy(api.value_dup(value), api.value_free);
    if (!copy) throw std::bad_alloc();
    return copy;
}
void CheckUtf8Projection(const char* p, int n, std::wstring_view remaining) {
    // The strict sizing pass validated the whole input. A byte produces at most
    // one UTF-16 unit, so a 16 KiB input slice fits in 32 KiB of uninitialized scratch.
    constexpr int sliceBytes = 16 * 1024;
    std::unique_ptr<wchar_t[]> scratch(new wchar_t[sliceBytes]);
    while (n > 0) {
        int count = std::min(n, sliceBytes);
        // If the next slice would start on a continuation byte, defer that whole scalar.
        if (count < n) {
            while (count > 0 && (static_cast<unsigned char>(p[count]) & 0xc0) == 0x80) --count;
        }
        Require(count > 0, "Invalid UTF-8 body");
        const int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, count, scratch.get(), sliceBytes);
        Require(written > 0 && written <= count && static_cast<size_t>(written) <= remaining.size(), "Invalid UTF-8 body");
        RequireText(std::memcmp(scratch.get(), remaining.data(), written * sizeof(wchar_t)) == 0,
                    "Lossy SQLite UTF-8 body conversion");
        remaining.remove_prefix(static_cast<size_t>(written));
        p += count;
        n -= count;
    }
    Require(remaining.empty(), "Invalid UTF-8 body");
}
PackedFrame PackUtf8(sqlite3_value* value, const char* p, int n) {
    if (!n) return {};
    const int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, n, nullptr, 0);
    if (!units && GetLastError() != ERROR_NO_UNICODE_TRANSLATION) throw std::runtime_error("UTF-8 conversion failed");
    RequireText(units > 0 && static_cast<size_t>(units) <= kMaxBytes / 2, "Invalid or oversized UTF-8 body");
    // Some SQLite transcoders normalize noncharacters. Convert a copy so the
    // original trigger argument stays intact if we must fall back to raw TEXT.
    if (units > 128 * 1024) { // Above 256 KiB of UTF-16, avoid a second full-sized copy.
        auto projection = CopyValue(value);
        const auto wide = Text(projection.get());
        RequireText(wide.size() == static_cast<size_t>(units), "Lossy SQLite UTF-8 body conversion");
        CheckUtf8Projection(p, n, wide);
        return Pack(wide, static_cast<size_t>(n));
    }
    std::wstring text(static_cast<size_t>(units), L'\0');
    Require(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, n, text.data(), units) == units, "Invalid UTF-8 body");
    auto projection = CopyValue(value);
    RequireText(Text(projection.get()) == std::wstring_view(text), "Lossy SQLite UTF-8 body conversion");
    return Pack(text, static_cast<size_t>(n));
}
PackedFrame PackValue(sqlite3_value* value) {
    const auto& api = Sql();
    Require(api.value_type(value) == 3, "Body codec requires TEXT");
    const int enc = api.value_encoding ? api.value_encoding(value) : 0;
    if (enc == 1) {
        const auto* p = api.value_text(value);
        if (!p) throw std::bad_alloc();
        return PackUtf8(value, reinterpret_cast<const char*>(p), api.value_bytes(value));
    }
    // Keep the original bytes before requesting SQLite conversions (which may normalize
    // malformed UTF-8 or discard an odd trailing UTF-16 byte). Never pack a lossy view.
    auto original = CopyValue(value);
    const auto* raw = static_cast<const unsigned char*>(api.value_blob(original.get()));
    const auto n = api.value_bytes(original.get());
    if (!raw && n) throw std::bad_alloc();
    if (!n) return {};
    if (!enc) {
        auto asUtf8 = CopyValue(value);
        const auto* utf8 = api.value_text(asUtf8.get());
        if (!utf8) throw std::bad_alloc();
        if (n == api.value_bytes(asUtf8.get()) && !std::memcmp(raw, utf8, n))
            return PackUtf8(value, reinterpret_cast<const char*>(raw), n);
    }
    RequireText(!(n & 1), "Odd UTF-16 body byte count");
    auto projection = CopyValue(value);
    const auto wide = Text(projection.get());
    RequireText(wide.size() == static_cast<size_t>(n / 2), "Lossy UTF-16 body conversion");
    if (enc == 3 || std::memcmp(wide.data(), raw, n)) {
        for (size_t i = 0; i < wide.size(); ++i)
            RequireText(wide[i] == (raw[2*i] << 8 | raw[2*i+1]), "Lossy UTF-16 body conversion");
    }
    return Pack(wide, static_cast<size_t>(n));
}
Frame Blob(sqlite3_value* value) {
    const auto& api = Sql();
    Require(api.value_type(value) == 4, "Body codec requires a non-missing BLOB frame");
    const auto* p = static_cast<const unsigned char*>(api.value_blob(value));
    const int n = api.value_bytes(value);
    Require(p && n > 0, "Missing body frame");
    return {p, static_cast<size_t>(n)};
}
bool NeedsBomEscape(std::wstring_view text) {
    return !text.empty() && (text.front() == 0xfeff || text.front() == 0xfffe);
}
void ReturnText(sqlite3_context* ctx, std::wstring_view text) {
    // sqlite3_result_text16 interprets a leading BOM. Escape a literal BOM or swapped BOM as data.
    std::wstring escaped;
    if (NeedsBomEscape(text)) {
        escaped.reserve(text.size() + 1);
        escaped += static_cast<wchar_t>(0xfeff);
        escaped += text;
        text = escaped;
    }
    Sql().result_text16(ctx, text.data(), static_cast<int>(2 * text.size()), reinterpret_cast<Destroy>(-1));
}
extern "C" {
static void __cdecl FreeUnpackedText(void* data) noexcept {
    delete[] static_cast<wchar_t*>(data);
}
}
void ReturnUnpackedText(sqlite3_context* ctx, Frame frame) {
    const auto bytes = RawSize(frame);
    if (bytes <= 256 * 1024) {
        ReturnText(ctx, Unpack(frame, bytes));
        return;
    }
    const auto units = bytes / sizeof(wchar_t);
    std::unique_ptr<wchar_t[]> output(new wchar_t[units + 1]);
    const auto text = DecodeInto(frame, output.get(), bytes);
    Require(text.data() == output.get() && text.size() == units, "Invalid unpacked body range");
    output[units] = L'\0';
    if (NeedsBomEscape(text)) {
        ReturnText(ctx, text);
        return;
    }
    // Pass only the allocation base and the explicit byte count (embedded NULs).
    // SQLite may call the destructor before returning, including on error.
    Sql().result_text16(ctx, output.release(), static_cast<int>(bytes), FreeUnpackedText);
}
std::wstring_view BodyMatchWindow(std::wstring_view body, std::wstring_view literal, std::wstring_view* firstHit = nullptr) {
    const auto* first = body.data();
    const auto* end = first + body.size();
    const int n = static_cast<int>(literal.size());
    // SQLite instr, unlike LIKE, can match across an embedded NUL.
    const wchar_t* hit;
#if defined(__SSE2__) || defined(_M_X64)
    if (n > 0 && n <= 64 && body.size() >= 4096) hit = FindPackedHit<false>(body, literal);
    else
#endif
        hit = FindFoldedHit(first, end, literal.data(), n);
    if (firstHit) *firstHit = {hit, static_cast<size_t>(end - hit)};
    return hit == end ? std::wstring_view{} : MatchWindow(first, end, hit, n);
}
std::wstring ListPrefix(std::wstring_view body, int chars) {
    size_t end = 0;
    while (chars-- > 0 && end < body.size() && body[end]) {
        ++end;
        if (end < body.size() && IsContinuation(body[end])) ++end;
    }
    return std::wstring(body.substr(0, end));
}

// Only inspect the head we already decoded. The first different alphanumeric
// continuation is necessarily the first hit of that longer word. Include overlaps.
void FindContinuation(BodyProjection& result, std::wstring_view head, std::wstring_view hit, std::wstring_view word) {
    const auto n = word.size();
    if (n < 3 || n >= 64 || hit.size() <= n || head.find(L'\0') != head.npos) return;
    const auto original = Fold(hit[n]);
    const auto* end = head.data() + head.size();
    for (auto p = hit.data() + 1; p + n < end; ++p) {
        if (Fold(*p) != word.front()) continue;
        const auto next = Fold(p[n]);
        if (next == original || !((next >= L'a' && next <= L'z') || (next >= L'0' && next <= L'9'))) continue;
        if (FindFoldedHit(p, p + n, word.data(), static_cast<int>(n)) != p) continue;
        const auto window = MatchWindow(head.data(), end, p, static_cast<int>(n + 1));
        if (window.data() + window.size() < end) {
            result.continuation = next;
            result.continuationWindow = window;
        }
        return;
    }
}

enum class ProjectionMode { Normal, WithContinuation, Prime };
BodyProjection StreamProjection(Frame frame, size_t bytes, int chars, std::wstring_view literal,
                                const std::function<bool()>& cancelled = {}, ProjectionMode mode = ProjectionMode::Normal,
                                HistoryPrimeHandoff* handoff = nullptr) {
    constexpr size_t chunkBytes = 128 * 1024;
    std::unique_ptr<wchar_t[]> chunk(new wchar_t[chunkBytes / sizeof(wchar_t)]), full;
    BodyProjection result;
    size_t copied = 0;
    wchar_t high = 0;
    const bool complete = DecodeChunks(frame, bytes, chunk.get(), chunkBytes, [&](std::wstring_view part) {
        if (cancelled && cancelled()) return false;
        ValidateChunk(part, high);
        if (result.boundedScratch || part.empty()) return true;
        if (!full) {
            // A chunk may end halfway through a surrogate pair or the context window.
            // Keep only a proven complete hit; still validate every byte of the tail.
            const auto head = part.substr(0, part.size() - (high != 0));
            std::wstring_view hit;
            const auto window = BodyMatchWindow(head, literal, &hit);
            if (head.size() >= 2u * chars && !window.empty() &&
                window.data() + window.size() < head.data() + head.size()) {
                result = {ListPrefix(head, chars), std::wstring(window), true};
                if (mode == ProjectionMode::WithContinuation) FindContinuation(result, head, hit, literal);
                if (handoff) handoff->NoteHit(hit);
                return true;
            }
            if (mode == ProjectionMode::Prime) return false;
            // Continue the same stream, including the first chunk, for misses and deep hits.
            full.reset(new wchar_t[bytes / sizeof(wchar_t)]);
        }
        std::memcpy(full.get() + copied, part.data(), part.size() * sizeof(wchar_t));
        copied += part.size();
        return true;
    });
    if (!complete) {
        if (mode == ProjectionMode::Prime) return {};
        throw std::runtime_error("History page read cancelled");
    }
    RequireText(!high, "Invalid trailing UTF-16 surrogate");
    if (result.boundedScratch || !copied) return result;
    const std::wstring_view body(full.get(), copied);
    return {ListPrefix(body, chars), std::wstring(BodyMatchWindow(body, literal))};
}
// For replayable input keep enough of each validated chunk to finish
// any pending window (13 preceding and 221 following scalars, plus a split pair).
BodyProjection RollingProjection(Frame frame, size_t bytes, int chars, std::wstring_view literal,
                                 const std::function<bool()>& cancelled, const std::function<void()>& rewind = {}) {
    if (literal.empty() || literal.size() > kWindowFromHit || (frame.refill && !rewind))
        return StreamProjection(frame, bytes, chars, literal, cancelled);
    constexpr size_t overlap = 2 * (kWindowBeforeHit + kWindowFromHit + 1);
    constexpr size_t chunkBytes = 128 * 1024;
    std::unique_ptr<wchar_t[]> buffer(new wchar_t[overlap + chunkBytes / sizeof(wchar_t)]);
    auto* const scratch = buffer.get() + overlap;
    BodyProjection result;
    size_t carry = 0, decoded = 0;
    wchar_t high = 0;
    bool sawNul = false;
    const bool complete = DecodeChunks(frame, bytes, scratch, chunkBytes, [&](std::wstring_view part) {
        if (cancelled && cancelled()) throw std::runtime_error("History page read cancelled");
        if (!result.window.empty() || part.empty()) {
            ValidateChunk(part, high);
            return true;
        }
        // Unlike LIKE, a window can match past NUL. Validate even if a prior
        // chunk already requires the original prefix on a hit.
        sawNul = ValidateChunk<true>(part, high) || sawNul;
        const std::wstring_view block(scratch - carry, carry + part.size());
        const auto valid = block.substr(0, block.size() - (high != 0));
        if (!decoded && chars) {
            if (valid.size() < 2u * chars) return false;
            result.prefix = ListPrefix(valid, chars);
        }
        decoded += part.size();
        const auto window = BodyMatchWindow(valid, literal);
        if (!window.empty() && (decoded == bytes / sizeof(wchar_t) ||
            window.data() + window.size() < valid.data() + valid.size())) {
            // instr sees past NUL but substr may require the discarded prefix.
            if (sawNul && decoded > block.size()) return false;
            result.window = window;
        } else {
            carry = std::min(overlap, block.size());
            if (IsContinuation(block[block.size() - carry])) --carry;
            std::memmove(scratch - carry, block.data() + block.size() - carry, carry * sizeof(wchar_t));
        }
        return true;
    });
    if (!complete) {
        if (cancelled && cancelled()) throw std::runtime_error("History page read cancelled");
        if (frame.refill) {
            rewind();
            const auto first = (*frame.refill)();
            frame = {reinterpret_cast<const unsigned char*>(first.data()), first.size(), frame.refill};
            Require(RawSize(frame) == bytes, "Body frame size changed on replay");
        }
        return StreamProjection(frame, bytes, chars, literal, cancelled);
    }
    RequireText(!high, "Invalid trailing UTF-16 surrogate");
    result.boundedScratch = true;
    return result;
}

enum class Op { Pack, PackLegacy, Utf16Bytes, Unpack, MatchWindow, Contains, Prefix };
template<Op op> void Evaluate(sqlite3_context* ctx, int, sqlite3_value** argv) noexcept {
    const auto& api = Sql();
    try {
        if constexpr (op == Op::Pack || op == Op::PackLegacy) {
            const auto frame = PackValue(argv[0]);
            if (frame.used) api.result_blob(ctx, frame.data.get(), static_cast<int>(frame.used), reinterpret_cast<Destroy>(-1));
            // Unset scalar result is SQL NULL: leave the original SQLite value alone.
        } else if constexpr (op == Op::Utf16Bytes) {
            // Text() obtains value_text16 before value_bytes16, so NUL is data, not a terminator.
            api.result_int(ctx, static_cast<int>(Text(argv[0]).size() * sizeof(wchar_t)));
        } else if constexpr (op == Op::Unpack) {
            ReturnUnpackedText(ctx, Blob(argv[0]));
        } else if constexpr (op == Op::MatchWindow) {
            const auto frame = Blob(argv[0]);
            const auto bytes = RawSize(frame);
            const auto literal = Text(argv[1]);
            // Excerpt-only queries need no list prefix. Validate the entire stream even
            // when the first chunk already holds the complete window. Misses stay NULL.
            if (bytes > kDirectProjectionBytes) {
                const auto check = static_cast<const CancellationSlot*>(api.user_data(ctx))->lock();
                const auto result = RollingProjection(frame, bytes, 0, literal, [&] { return check && check->Requested(); });
                if (!result.window.empty()) ReturnText(ctx, result.window);
            } else {
                const auto body = Unpack(frame, bytes);
                const auto window = BodyMatchWindow(body, literal);
                if (!window.empty()) ReturnText(ctx, window);
            }
        } else if constexpr (op == Op::Contains) {
            const auto word = Text(argv[1]);
            const auto frame = Blob(argv[0]);
            const auto bytes = RawSize(frame);
            if (bytes <= kDirectProjectionBytes) {
                api.result_int(ctx, Contains(Unpack(frame, bytes), word));
            } else {
                // SQLite's VM progress handler cannot run inside this scalar function.
                const auto check = static_cast<const CancellationSlot*>(api.user_data(ctx))->lock();
                api.result_int(ctx, ContainsLargeFrame(frame, bytes, word, check.get()));
            }
        } else {
            Require(api.value_type(argv[1]) == 1, "Body preview length must be INTEGER");
            const auto chars = api.value_int64(argv[1]);
            Require(chars >= 0 && chars <= kMaxPrefix, "Body preview length out of range");
            const auto frame = Blob(argv[0]);
            const auto bytes = RawSize(frame);
            std::shared_ptr<const DatabaseCancellation> check;
            if (bytes > kDirectProjectionBytes) check = static_cast<const CancellationSlot*>(api.user_data(ctx))->lock();
            ReturnText(ctx, Prefix(frame, bytes, static_cast<int>(chars), check.get()));
        }
    } catch (const std::bad_alloc&) { api.result_error_nomem(ctx); }
      catch (const InvalidText& e) { if constexpr (op != Op::PackLegacy) api.result_error(ctx, e.what(), -1); }
      catch (const std::runtime_error& e) { api.result_error(ctx, e.what(), -1); }
      catch (...) { api.result_error(ctx, "Body codec failed", -1); }
}

// Check the complete stream even when the consumer already knows its result.
template<class Check, class Consume>
void VisitBodyChunks(Frame packed, size_t bytes, Check check, Consume consume) {
    constexpr size_t chunkBytes = 128 * 1024;
    std::unique_ptr<wchar_t[]> chunk(new wchar_t[chunkBytes / sizeof(wchar_t)]);
    wchar_t high = 0;
    DecodeChunks(packed, bytes, chunk.get(), chunkBytes, [&](std::wstring_view part) {
        check();
        ValidateChunk(part, high);
        consume(part);
        return true;
    });
    RequireText(!high, "Invalid trailing UTF-16 surrogate");
    check();
}

// ReturnText escapes a leading BOM. Some SQLite builds normalize noncharacters
// on conversion. This text has already passed the full UTF-16 validation.
bool NeedsSqlTextConversion(std::wstring_view text) {
    if (!text.empty() && text.front() == 0xfeff) return true;
    size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64)
    for (; text.size() - i >= 8; i += 8) {
        __m128i block;
        std::memcpy(&block, text.data() + i, sizeof(block));
        // Only DFFE, DFFF, FFFE and FFFF become FFFF when bits 13 and 0
        // are set. Also test the 32 consecutive noncharacters at FDD0.
        const auto ends = _mm_cmpeq_epi16(_mm_or_si128(block, _mm_set1_epi16(0x2001)), _mm_set1_epi16(-1));
        const auto range = _mm_sub_epi16(block, _mm_set1_epi16(static_cast<short>(0xfdd0)));
        const auto reserved = _mm_cmpeq_epi16(_mm_srli_epi16(range, 5), _mm_setzero_si128());
        if (_mm_movemask_epi8(_mm_or_si128(ends, reserved))) break;
    }
#endif
    for (; i < text.size(); ++i) {
        const auto ch = text[i];
        if (ch < 0xdffe) continue;
        if (ch >= 0xfffe || (ch >= 0xfdd0 && ch <= 0xfdef)) return true;
        // The last two scalars of each supplementary plane end in FFFE/FFFF.
        if (ch <= 0xdfff && i && (text[i - 1] & 0x3f) == 0x3f) return true;
    }
    return false;
}

} // namespace

std::wstring DecodeStoredBody(Database& db, std::string_view frame) {
    const Frame packed{reinterpret_cast<const unsigned char*>(frame.data()), frame.size()};
    const auto bytes = RawSize(packed);
    // Leave extreme sizes to SQLite's result limits (up to three UTF-8 bytes per unit).
    if (bytes / sizeof(wchar_t) <= kMaxBytes / 3) {
        auto text = Unpack(packed, bytes);
        if (!NeedsSqlTextConversion(text)) return text;
    }
    // Drop the temporary before the rare fallback. Use the same pinned bytes,
    // without looking up the row again or guessing the engine's conversion rules.
    auto original = db.Prepare(L"SELECT wc_unpack(?)");
    original.BindBlob(1, frame);
    Require(original.Step(), "Missing decoded body");
    return original.ColumnText(0);
}

bool BodyFrameEquals(std::string_view frame, std::wstring_view expected,
                     const std::function<bool()>& cancelled, const BodyFrameRefill& refill) {
    const auto check = [&] {
        if (cancelled && cancelled()) throw std::runtime_error("History comparison cancelled");
    };
    check();
    const Frame packed{reinterpret_cast<const unsigned char*>(frame.data()), frame.size(), refill ? &refill : nullptr};
    const auto bytes = RawSize(packed);
    if (!refill && bytes <= 256 * 1024) return Unpack(packed, bytes) == expected;

    bool equal = bytes / sizeof(wchar_t) == expected.size();
    VisitBodyChunks(packed, bytes, check, [&](std::wstring_view part) {
        if (!equal || part.empty()) return;
        // Both views are native UTF-16. Only equality matters, so compare the
        // entire byte span, including NULs, without ordering wide characters.
        equal = part.size() <= expected.size() &&
                std::memcmp(part.data(), expected.data(), part.size() * sizeof(wchar_t)) == 0;
        if (equal) expected.remove_prefix(part.size());
    });
    return equal && expected.empty();
}

std::wstring DecodeBodyPreview(std::string_view frame, const std::function<bool()>& cancelled,
                               const BodyFrameRefill& refill) {
    const auto check = [&] {
        if (cancelled && cancelled()) throw std::runtime_error("History preview read cancelled");
    };
    check();
    const Frame packed{reinterpret_cast<const unsigned char*>(frame.data()), frame.size(), refill ? &refill : nullptr};
    const auto bytes = RawSize(packed);
    std::wstring text;
    text.reserve(bytes / sizeof(wchar_t));
    VisitBodyChunks(packed, bytes, check, [&](std::wstring_view part) { text.append(part); });
    return text;
}

BodyProjection ProjectBodyFrame(std::string_view frame, int chars, std::wstring_view literal,
                                const std::function<bool()>& cancelled, const BodyFrameRefill& refill,
                                bool includeContinuation, const std::function<void()>& rewind) {
    Require(chars > 0 && chars <= kMaxPrefix && !literal.empty(), "Invalid search projection");
    if (cancelled && cancelled()) throw std::runtime_error("History page read cancelled");
    const Frame packed{reinterpret_cast<const unsigned char*>(frame.data()), frame.size(), refill ? &refill : nullptr};
    const auto bytes = RawSize(packed);
    if (bytes > kDirectProjectionBytes && !includeContinuation)
        return RollingProjection(packed, bytes, chars, literal, cancelled, rewind);
    if (refill || bytes > kDirectProjectionBytes)
        return StreamProjection(packed, bytes, chars, literal, cancelled,
            includeContinuation ? ProjectionMode::WithContinuation : ProjectionMode::Normal);
    // C++17 make_unique would zero the entire large frame before zstd overwrites it.
    // DecodeInto verifies complete output before reading any of the scratch space.
    std::unique_ptr<wchar_t[]> scratch(new wchar_t[bytes / sizeof(wchar_t)]);
    const auto body = DecodeInto(packed, scratch.get(), bytes);
    return {ListPrefix(body, chars), std::wstring(BodyMatchWindow(body, literal))};
}

std::optional<BodyProjection> TryPrimeBodyFrame(std::string_view frame, int chars, std::wstring_view literal,
                                               const std::function<bool()>& cancelled, HistoryPrimeHandoff* handoff,
                                               const BodyFrameRefill& refill) {
    if (!cancelled || cancelled() || chars <= 0 || chars > kMaxPrefix || literal.empty()) return {};
    const Frame packed{reinterpret_cast<const unsigned char*>(frame.data()), frame.size(), refill ? &refill : nullptr};
    const auto bytes = RawSize(packed);
    if (bytes > 64u * 1024 * 1024) return {};
    auto result = StreamProjection(packed, bytes, chars, literal, cancelled, ProjectionMode::Prime, handoff);
    if (!result.boundedScratch || cancelled()) return {};
    return result;
}

void RegisterBodyFunctions(sqlite3* db, HMODULE sqliteModule, CancellationSlot cancellation) {
    const auto& api = Sql(sqliteModule);
    constexpr int deterministic = 2 | 0x800; // UTF16LE | DETERMINISTIC
    constexpr int directOnly = 0x80000, innocuous = 0x200000;
    struct Function { const char* name; int argc, access; Scalar callback; };
    const Function functions[] = {
        {"wc_pack", 1, directOnly, Evaluate<Op::Pack>},
        {"wc_pack_legacy", 1, innocuous, Evaluate<Op::PackLegacy>}, // retains anomalous TEXT verbatim in packing triggers
        {"wc_utf16_bytes", 1, innocuous, Evaluate<Op::Utf16Bytes>},
        {"wc_unpack", 1, directOnly, Evaluate<Op::Unpack>}
    };
    for (const auto& fn : functions) {
        Require(api.create_function_v2(db, fn.name, fn.argc, deterministic | fn.access, nullptr, fn.callback,
                                       nullptr, nullptr, nullptr) == 0, "Could not register body codec functions");
    }
    // A deferred inspection close can leave statements alive after their owner.
    // SQLite owns only a weak reference, including on registration failure.
    const auto cancellable = [&](const char* name, Scalar evaluate) {
        Require(api.create_function_v2(db, name, 2, deterministic | directOnly,
            new CancellationSlot(cancellation), evaluate, nullptr, nullptr,
            [](void* slot) { delete static_cast<CancellationSlot*>(slot); }) == 0, "Could not register body search");
    };
    cancellable("wc_contains", Evaluate<Op::Contains>);
    cancellable("wc_prefix", Evaluate<Op::Prefix>);
    cancellable("wc_match_window", Evaluate<Op::MatchWindow>);
}
} // namespace winclipboardx
