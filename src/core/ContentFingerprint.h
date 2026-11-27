#pragma once

#include <string>
#include <string_view>

namespace winclipboardx {

class ContentFingerprint {
public:
    // Fixed-size lookup key for exact clipboard text. No case, whitespace,
    // newline, or Unicode normalization is applied. Well-formed text is hashed
    // as UTF-8; lone UTF-16 surrogates are preserved (WTF-8), never replaced.
    // A key match is a candidate: compare the original text before merging.
    static std::wstring ForText(std::wstring_view text);

    // Lowercase SHA-256 hex digest of the bytes, including embedded NUL bytes.
    static std::string Sha256(std::string_view bytes);
};

// Borrow an unchanged body for one capture. A caller-supplied legacy key
// must never be used to store text; compute the lookup and insert key together.
struct FingerprintedText {
    explicit FingerprintedText(const std::wstring& value) : body(value), key(ContentFingerprint::ForText(value)) {}
    FingerprintedText(const std::wstring&&) = delete;
    const std::wstring& body;
    const std::wstring key;
};

}  // namespace winclipboardx
