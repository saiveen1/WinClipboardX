#include <doctest/doctest.h>

#include "core/ContentFingerprint.h"

#include <set>
#include <string>
#include <string_view>
#include <vector>

using winclipboardx::ContentFingerprint;

TEST_CASE("content SHA256 matches standard byte test vectors and padding boundaries") {
    CHECK(ContentFingerprint::Sha256("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(ContentFingerprint::Sha256("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(ContentFingerprint::Sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(ContentFingerprint::Sha256(std::string(1000000, 'a')) ==
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST_CASE("fingerprint formatting matches independent byte and embedded NUL digests") {
    std::string bytes;
    for (unsigned int b = 0; b < 256; ++b) bytes.push_back(static_cast<char>(b));
    CHECK(ContentFingerprint::Sha256(bytes) ==
          "40aff2e9d2d8922e47afd4648e6967497158785fbd1da870e7110266bf944880");
    constexpr wchar_t text[] = L"WinClipboardX\0C++";
    CHECK(ContentFingerprint::ForText({text, sizeof(text) / sizeof(*text) - 1}) ==
          L"text:sha256:1edad610e9e6585eef867ebdbc216395a82b859e530e38f70054dc734341cca2");
}

TEST_CASE("text fingerprints use exact UTF8 for CJK and supplementary Unicode") {
    const auto expected = [](const std::string& utf8) {
        const auto hash = ContentFingerprint::Sha256(utf8);
        return L"text:sha256:" + std::wstring(hash.begin(), hash.end());
    };
    CHECK(ContentFingerprint::ForText(L"") == expected(""));
    CHECK(ContentFingerprint::ForText(L"abc") == expected("abc"));
    CHECK(ContentFingerprint::ForText(L"糖果") == expected("\xe7\xb3\x96\xe6\x9e\x9c"));
    CHECK(ContentFingerprint::ForText(L"\U0001f600\U00020bb7") == expected("\xf0\x9f\x98\x80\xf0\xa0\xae\xb7"));
    CHECK(ContentFingerprint::ForText(std::wstring(L"a\0b", 3)) == expected(std::string("a\0b", 3)));
}

TEST_CASE("text fingerprints never normalize distinct case whitespace or Unicode forms") {
    const std::vector<std::wstring> distinct{
        L"abc", L"ABC", L" abc", L"abc ", L"a bc", L"a  bc", L"a\tbc",
        L"a\nbc", L"a\r\nbc", L"a\rbc", L"ａｂｃ", L"a\u3000bc", L"é", L"e\u0301",
        std::wstring(L"abc\0", 4), L"", L"\ufffd",
        std::wstring(1, static_cast<wchar_t>(0xd800)),
        std::wstring(1, static_cast<wchar_t>(0xd801)),
        std::wstring(1, static_cast<wchar_t>(0xdc00)),
    };
    std::set<std::wstring> keys;
    for (const auto& text : distinct) {
        const auto key = ContentFingerprint::ForText(text);
        CHECK(key.size() == 76);
        CHECK(key == ContentFingerprint::ForText(text));
        CHECK(keys.insert(key).second);
    }
}

TEST_CASE("large text fingerprints are bounded and include differences past the list preview") {
    auto first = std::wstring(1024 * 1024, L'糖');
    auto second = first;
    second.back() = L'果';
    CHECK(ContentFingerprint::ForText(first).size() == 76);
    CHECK(ContentFingerprint::ForText(first) != ContentFingerprint::ForText(second));
}

TEST_CASE("streamed fingerprints match across UTF8 chunk and surrogate boundaries") {
    for (const size_t boundary : {4092, 4093, 4094, 4095, 4096, 8193}) {
        const std::wstring prefix(boundary, L'a');
        const std::string raw(boundary, 'a');
        std::wstring text = prefix + L"\U0001f600中";
        text.push_back(0xd800);
        text.push_back(L'\0');
        text.push_back(0xdc00);
        const auto digest = ContentFingerprint::Sha256(raw + "\xf0\x9f\x98\x80\xe4\xb8\xad\xed\xa0\x80" +
            std::string(1, '\0') + "\xed\xb0\x80");
        CHECK(ContentFingerprint::ForText(text) == L"text:sha256:" + std::wstring(digest.begin(), digest.end()));
    }
}

static void CheckFingerprintBytes(std::wstring_view text, std::string_view bytes) {
    const auto digest = ContentFingerprint::Sha256(bytes);
    CHECK(ContentFingerprint::ForText(text) == L"text:sha256:" + std::wstring(digest.begin(), digest.end()));
}

TEST_CASE("streamed fingerprints keep every ASCII lane and mixed block boundary exact") {
    std::wstring ascii;
    std::string bytes;
    for (size_t i = 0; i < 3 * 4096 + 7; ++i) {
        ascii.push_back(static_cast<wchar_t>(i % 128));
        bytes.push_back(static_cast<char>(i % 128));
    }
    for (size_t n : {4095u, 4096u, 4097u, 8192u, 8193u, 12295u}) {
        CAPTURE(n);
        CheckFingerprintBytes(ascii.substr(0, n), bytes.substr(0, n));
    }
    // Include both valid and unpaired surrogates. The latter keep their WTF-8 encoding.
    std::wstring mixed = L"\U0001f600\u0080\u07ff\u0800\uffff";
    mixed.push_back(0xd800);
    mixed.push_back(0);
    mixed.push_back(0xdc00);
    const auto encoded = std::string("\xf0\x9f\x98\x80\xc2\x80\xdf\xbf\xe0\xa0\x80\xef\xbf\xbf\xed\xa0\x80") +
        char{} + "\xed\xb0\x80";
    for (size_t block : {0u, 4080u, 4096u, 8176u}) {
        for (size_t lane = 0; lane < 16; ++lane) {
            CAPTURE(block);
            CAPTURE(lane);
            const auto at = block + lane;
            CheckFingerprintBytes(ascii.substr(0, at) + mixed + ascii.substr(at),
                                  bytes.substr(0, at) + encoded + bytes.substr(at));
        }
    }
}

TEST_CASE("streamed fingerprints resume ASCII runs after isolated Unicode and lone surrogates") {
    const struct {
        std::wstring units;
        const char* bytes;
    } interruptions[] = {
        {L"\U0001f600", "\xf0\x9f\x98\x80"},
        {L"\u0080", "\xc2\x80"},
        {L"\u4e2d", "\xe4\xb8\xad"},
        {std::wstring(1, 0xd800), "\xed\xa0\x80"},
        {std::wstring(1, 0xdc00), "\xed\xb0\x80"},
        {L"\U0010ffff", "\xf4\x8f\xbf\xbf"},
    };
    for (size_t lane = 0; lane < 16; ++lane) {
        CAPTURE(lane);
        std::wstring text(lane, L'a');
        std::string bytes(lane, 'a');
        for (size_t repeat = 0; repeat < 32; ++repeat) {
            for (const auto& item : interruptions) {
                text += item.units;
                bytes += item.bytes;
                // Three full groups and a partial one, with embedded NULs.
                for (size_t j = 0; j < 48 + lane; ++j) {
                    const auto c = (j * 13 + repeat) % 128;
                    text.push_back(static_cast<wchar_t>(c));
                    bytes.push_back(static_cast<char>(c));
                }
            }
        }
        CheckFingerprintBytes(text, bytes);
    }

    // Start with a full ASCII group so the first mixed group enters recovery.
    // Put the next group at byte 4059, 4060 or 4061, straddling the last
    // retry boundary, then check scalar flush positions around byte 4096.
    for (size_t offset : {4059u, 4060u, 4061u, 4092u, 4093u, 4094u, 4095u, 4096u}) {
        for (size_t gap : {0u, 15u, 16u, 17u}) {
            CAPTURE(offset);
            CAPTURE(gap);
            const auto lead = 16 + (offset - 3) % 16;
            const auto run = offset - lead - 3; // Multiple of 16, so the emoji starts the failed group.
            auto text = std::wstring(lead, L'a') + L'\u4e2d' + std::wstring(run, L'b') +
                        L"\U0001f600" + std::wstring(gap, L'c');
            auto bytes = std::string(lead, 'a') + "\xe4\xb8\xad" + std::string(run, 'b') +
                         "\xf0\x9f\x98\x80" + std::string(gap, 'c');
            text.append(4096, L'\u7cd6');
            for (size_t j = 0; j < 4096; ++j) bytes += "\xe7\xb3\x96";
            CheckFingerprintBytes(text, bytes);
        }
    }

    // The low surrogate is in the backing string, outside the hashed view.
    const auto backing = L"\u0080" + std::wstring(4094, L'a') + L"\U0001f600";
    CheckFingerprintBytes(std::wstring_view(backing).substr(0, 4096),
                          "\xc2\x80" + std::string(4094, 'a') + "\xed\xa0\xbd");
}
