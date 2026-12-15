#include "core/ContentFingerprint.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <limits>
#include <cstdint>
#include <cstring>
#include <stdexcept>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace winclipboardx {
namespace {

struct Sha256Provider {
    BCRYPT_ALG_HANDLE handle{};
    Sha256Provider() {
        if (!BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
            throw std::runtime_error("Cannot open SHA-256 provider");
    }
    ~Sha256Provider() { ::BCryptCloseAlgorithmProvider(handle, 0); }
};

class Sha256State {
public:
    Sha256State() {
        static const Sha256Provider provider;
        if (!BCRYPT_SUCCESS(::BCryptCreateHash(provider.handle, &hash_, nullptr, 0, nullptr, 0, 0)))
            throw std::runtime_error("Cannot create SHA-256 hash");
    }
    Sha256State(const Sha256State&) = delete;
    Sha256State& operator=(const Sha256State&) = delete;
    ~Sha256State() { ::BCryptDestroyHash(hash_); }

    void Add(const BYTE* bytes, size_t size) {
        while (size != 0) {
            const auto chunk = static_cast<ULONG>(std::min<size_t>(size, std::numeric_limits<ULONG>::max()));
            if (!BCRYPT_SUCCESS(::BCryptHashData(hash_, const_cast<BYTE*>(bytes), chunk, 0)))
                throw std::runtime_error("Cannot hash clipboard content");
            bytes += chunk;
            size -= chunk;
        }
    }
    template<typename Char>
    std::basic_string<Char> Finish(std::basic_string_view<Char> prefix = {}) {
        std::array<BYTE, 32> digest;
        if (!BCRYPT_SUCCESS(::BCryptFinishHash(hash_, digest.data(), digest.size(), 0)))
            throw std::runtime_error("Cannot finish SHA-256 hash");
        constexpr char digits[] = "0123456789abcdef";
        std::basic_string<Char> result(prefix.size() + 2 * digest.size(), Char{});
        auto* out = std::copy(prefix.begin(), prefix.end(), result.data());
        for (const auto b : digest) {
            *out++ = digits[b >> 4];
            *out++ = digits[b & 15];
        }
        return result;
    }
private:
    BCRYPT_HASH_HANDLE hash_{};
};

void AppendUtf8(BYTE*& out, const std::uint32_t codepoint) {
    if (codepoint <= 0x7f) {
        *out++ = static_cast<std::uint8_t>(codepoint);
    } else if (codepoint <= 0x7ff) {
        *out++ = static_cast<std::uint8_t>(0xc0 | (codepoint >> 6));
        *out++ = static_cast<std::uint8_t>(0x80 | (codepoint & 0x3f));
    } else if (codepoint <= 0xffff) {
        *out++ = static_cast<std::uint8_t>(0xe0 | (codepoint >> 12));
        *out++ = static_cast<std::uint8_t>(0x80 | ((codepoint >> 6) & 0x3f));
        *out++ = static_cast<std::uint8_t>(0x80 | (codepoint & 0x3f));
    } else if (codepoint <= 0x10ffff) {
        *out++ = static_cast<std::uint8_t>(0xf0 | (codepoint >> 18));
        *out++ = static_cast<std::uint8_t>(0x80 | ((codepoint >> 12) & 0x3f));
        *out++ = static_cast<std::uint8_t>(0x80 | ((codepoint >> 6) & 0x3f));
        *out++ = static_cast<std::uint8_t>(0x80 | (codepoint & 0x3f));
    } else {
        throw std::invalid_argument("Clipboard text contains an invalid Unicode codepoint");
    }
}

#if defined(__SSE2__) || defined(_M_X64)
// Only fully ASCII lanes have identical UTF-8 bytes. Leave the entire
// first mixed group for the scalar encoder, including any surrogate pair.
size_t PackAsciiPrefix(const wchar_t* input, std::array<BYTE, 4096>& buffer) {
    for (size_t i = 0; i < buffer.size(); i += 16) {
        __m128i lo, hi;
        std::memcpy(&lo, input + i, sizeof(lo));
        std::memcpy(&hi, input + i + 8, sizeof(hi));
        const auto highBits = _mm_srli_epi16(_mm_or_si128(lo, hi), 7);
        if (_mm_movemask_epi8(_mm_cmpeq_epi16(highBits, _mm_setzero_si128())) != 0xffff) return i;
        const auto ascii = _mm_packus_epi16(lo, hi);
        std::memcpy(buffer.data() + i, &ascii, sizeof(ascii));
    }
    return buffer.size();
}
#endif

}  // namespace

std::wstring ContentFingerprint::ForText(const std::wstring_view text) {
    Sha256State state;
    std::array<BYTE, 4096> buffer;
    size_t i = 0;
    while (i < text.size()) {
        auto* out = buffer.data();
#if defined(__SSE2__) || defined(_M_X64)
        if (sizeof(wchar_t) == 2 && text.size() - i >= buffer.size()) {
            const auto used = PackAsciiPrefix(text.data() + i, buffer);
            out += used;
            i += used;
        }
#endif
        // Keep four bytes available for the next complete code point.
        while (i < text.size() && out <= buffer.data() + buffer.size() - 4) {
            auto codepoint = static_cast<std::uint32_t>(text[i++]);
            if constexpr (sizeof(wchar_t) == 2) {
                if (codepoint >= 0xd800 && codepoint <= 0xdbff && i < text.size()) {
                    const auto low = static_cast<std::uint32_t>(text[i]);
                    if (low >= 0xdc00 && low <= 0xdfff) {
                        codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + low - 0xdc00;
                        ++i;
                    }
                }
            }
            AppendUtf8(out, codepoint);
        }
        state.Add(buffer.data(), out - buffer.data());
    }
    return state.Finish<wchar_t>(L"text:sha256:");
}

std::string ContentFingerprint::Sha256(const std::string_view bytes) {
    Sha256State state;
    state.Add(reinterpret_cast<const BYTE*>(bytes.data()), bytes.size());
    return state.Finish<char>();
}

}  // namespace winclipboardx
