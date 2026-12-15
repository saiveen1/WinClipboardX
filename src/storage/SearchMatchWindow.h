#pragma once

#include <algorithm>
#include <string_view>

namespace winclipboardx {

// Search SQLite's UTF-8 fields and checked UTF-16 frames in their original encoding.
// As in instr(lower(field), literal), only the field's ASCII letters are folded.
template<class Unit>
const Unit* FindFoldedHit(const Unit* field, const Unit* end, const Unit* literal, int n) noexcept {
    const auto fold = [](Unit c) { return c >= 'A' && c <= 'Z' ? static_cast<Unit>(c + ('a' - 'A')) : c; };
    const auto equal = [fold](Unit a, Unit b) { return fold(a) == b; };
    if (n > end - field) return end;
    if (n < 3 || end - field < 4096) return std::search(field, end, literal, literal + n, equal);

    // Horspool: colliding low bytes keep the shortest shift. Compare full units at each candidate.
    unsigned char shifts[256];
    const int span = n < 255 ? n : 255;
    std::fill_n(shifts, 256, static_cast<unsigned char>(span));
    for (int distance = span - 1; distance > 0; --distance)
        shifts[static_cast<unsigned char>(literal[n - 1 - distance])] = static_cast<unsigned char>(distance);
    for (auto p = field; end - p >= n;) {
        const auto last = fold(p[n - 1]);
        if (last == literal[n - 1] && std::equal(p, p + n - 1, literal, literal + n - 1, equal)) return p;
        p += shifts[static_cast<unsigned char>(last)];
    }
    return end;
}

inline bool IsContinuation(char c) noexcept { return (static_cast<unsigned char>(c) & 0xc0) == 0x80; }
inline bool IsContinuation(wchar_t c) noexcept { return c >= 0xdc00 && c <= 0xdfff; }

// Keep one extra scalar on either side so SQLite can decide both ellipses.
inline constexpr int kWindowBeforeHit = 13;
inline constexpr int kWindowFromHit = 221;

template<class Unit>
std::basic_string_view<Unit> MatchWindow(const Unit* field, const Unit* end, const Unit* hit, int n) noexcept {
    auto start = hit;
    for (int i = 0; i < kWindowBeforeHit && start != field; ++i) {
        do { --start; } while (start != field && IsContinuation(*start));
    }
    // instr sees through embedded NULs, but substr and length stop there. Preserve that prefix.
    if (std::char_traits<Unit>::find(field, start - field, Unit{})) start = field;
    auto stop = hit;
    for (int i = 0; i < kWindowFromHit && stop != end; ++i) {
        do { ++stop; } while (stop != end && IsContinuation(*stop));
    }
    if (stop < hit + n) stop = hit + n; // A long literal must still match in the window.
    return {start, static_cast<size_t>(stop - start)};
}

}  // namespace winclipboardx
