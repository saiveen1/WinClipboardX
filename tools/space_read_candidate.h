#pragma once

// Independent C++17/Windows experiment. The codec is loaded dynamically from
// cabinet.dll; no compression SDK header or import library is required.
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace space_read {

static_assert(sizeof(wchar_t) == 2, "space_read requires Windows UTF-16 wchar_t");

struct Codec {
    using Create = BOOL (WINAPI *)(DWORD, void*, void**);
    using Transform = BOOL (WINAPI *)(void*, const void*, SIZE_T, void*, SIZE_T, PSIZE_T);
    using Close = BOOL (WINAPI *)(void*);

    HMODULE module = nullptr;
    void* compressor = nullptr;
    void* decompressor = nullptr;
    Transform compress = nullptr;
    Transform decompress = nullptr;
    Close closeCompressor = nullptr;
    Close closeDecompressor = nullptr;

    Codec() {
        module = LoadLibraryExW(L"cabinet.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) throw std::runtime_error("cannot load cabinet.dll");
        try {
            auto createCompressor = symbol<Create>("CreateCompressor");
            auto createDecompressor = symbol<Create>("CreateDecompressor");
            compress = symbol<Transform>("Compress");
            decompress = symbol<Transform>("Decompress");
            closeCompressor = symbol<Close>("CloseCompressor");
            closeDecompressor = symbol<Close>("CloseDecompressor");
            constexpr DWORD xpress = 3;
            if (!createCompressor(xpress, nullptr, &compressor) ||
                !createDecompressor(xpress, nullptr, &decompressor))
                throw std::runtime_error("cannot create XPRESS codec");
        } catch (...) {
            release();
            throw;
        }
    }
    ~Codec() { release(); }
    Codec(const Codec&) = delete;
    Codec& operator=(const Codec&) = delete;

private:
    template<class T> T symbol(const char* name) {
        auto p = GetProcAddress(module, name);
        if (!p) throw std::runtime_error("missing Windows compression API");
        return reinterpret_cast<T>(p);
    }
    void release() noexcept {
        if (decompressor && closeDecompressor) closeDecompressor(decompressor);
        if (compressor && closeCompressor) closeCompressor(compressor);
        if (module) FreeLibrary(module);
        decompressor = compressor = nullptr;
        module = nullptr;
    }
};

struct Packed {
    // Base blocks are 4096 UTF-16 bytes. Up to seven extra code units are
    // stored on the right, so indexed queries of length 2..8 cross boundaries.
    static constexpr size_t blockUnits = 2048;
    static constexpr size_t overlap = 7;
    static constexpr size_t filterSize = 640;
    struct Block {
        uint32_t units = 0; // base units, excluding right overlap
        uint32_t decodedUnits = 0; // includes right overlap
        bool compressed = false;
        std::vector<unsigned char> data;
        std::array<unsigned char, filterSize> filter{};
    };
    std::vector<Block> blocks;
    bool indexed = false;

    static wchar_t fold(wchar_t c) {
        return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
    }
    static uint32_t gram(wchar_t a, wchar_t b) {
        uint32_t x = static_cast<uint16_t>(fold(a));
        x = (x << 16) | static_cast<uint16_t>(fold(b));
        x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15;
        x *= 0x846ca68bU; x ^= x >> 16;
        return x;
    }
    // Separate gram families: common ASCII pairs must not saturate the CJK filter.
    template<class Visit> static bool grams(std::wstring_view text, Visit visit) {
        for (size_t i = 0; i < text.size(); ++i) {
            wchar_t c = fold(text[i]);
            if (!visit(0, 1023, gram(0,c))) return false;
            if (i && (c > 127 || text[i-1] > 127) && !visit(1024,2047,gram(text[i-1],c))) return false;
            if (i >= 2 && c <= 127 && text[i-1] <= 127 && text[i-2] <= 127 &&
                !visit(3072,2047,gram(text[i-2],text[i-1]) ^ (uint32_t(c)*0x9e3779b9U))) return false;
        }
        return true;
    }
    static bool matches(std::wstring_view text, std::wstring_view needle) {
        if (needle.size() > text.size()) return false;
        if (std::none_of(needle.begin(), needle.end(), [](wchar_t c) {
                return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
            })) return text.find(needle) != std::wstring_view::npos;
        for (size_t i = 0; i <= text.size() - needle.size(); ++i) {
            size_t j = 0;
            while (j < needle.size() && fold(text[i + j]) == fold(needle[j])) ++j;
            if (j == needle.size()) return true;
        }
        return false;
    }

    static Packed make(Codec& codec, std::wstring_view text) {
        Packed result;
        // Omit index bytes entirely for short records.
        result.indexed = text.size() >= 128;
        size_t count = text.size() / blockUnits + (text.size() % blockUnits != 0);
        if (count > (std::numeric_limits<uint32_t>::max)())
            throw std::length_error("too many blocks");
        result.blocks.reserve(count);
        for (size_t pos = 0; pos < text.size();) {
            Block b;
            size_t base = (std::min)(blockUnits, text.size() - pos);
            size_t extra = (std::min)(overlap, text.size() - pos - base);
            size_t n = base + extra;
            b.units = static_cast<uint32_t>(base);
            b.decodedUnits = static_cast<uint32_t>(n);
            if (result.indexed) grams(text.substr(pos,n), [&](unsigned offset,unsigned mask,uint32_t h){
                for (auto p : {offset+(h&mask),offset+((h>>16)&mask)})
                    b.filter[p>>3] |= static_cast<unsigned char>(1U<<(p&7));
                return true;
            });
            size_t bytes = n * sizeof(wchar_t);
            b.data.resize(bytes);
            SIZE_T written = 0;
            if (codec.compress(codec.compressor, text.data() + pos, bytes,
                               b.data.data(), bytes, &written)) {
                if (written > bytes) throw std::runtime_error("invalid compressed size");
                if (written < bytes) {
                    b.compressed = true;
                    b.data.resize(written);
                } else {
                    std::memcpy(b.data.data(), text.data() + pos, bytes);
                }
            } else {
                if (GetLastError() != ERROR_INSUFFICIENT_BUFFER)
                    throw std::runtime_error("compression failed");
                std::memcpy(b.data.data(), text.data() + pos, bytes);
            }
            result.blocks.push_back(std::move(b));
            pos += base;
        }
        return result;
    }

    std::wstring decode(const Block& b, Codec& codec, size_t* decodedBlocks) const {
        if (b.units > b.decodedUnits || b.decodedUnits > blockUnits + overlap)
            throw std::runtime_error("invalid block lengths");
        std::wstring text(b.decodedUnits, L'\0');
        size_t bytes = text.size() * sizeof(wchar_t);
        if (b.compressed) {
            SIZE_T written = 0;
            if (!codec.decompress(codec.decompressor, b.data.data(), b.data.size(),
                                  text.data(), bytes, &written) || written != bytes)
                throw std::runtime_error("decompression failed or size mismatch");
            if (decodedBlocks) ++*decodedBlocks;
        } else {
            if (b.data.size() != bytes) throw std::runtime_error("invalid raw block size");
            if (bytes) std::memcpy(text.data(), b.data.data(), bytes);
        }
        return text;
    }
    std::wstring full(Codec& codec) const {
        size_t units = 0;
        for (const auto& b : blocks) units += b.units;
        if (!units) return {};
        std::wstring result(units + overlap, L'\0');
        size_t pos = 0;
        for (const auto& b : blocks) {
            const size_t bytes = size_t(b.decodedUnits) * sizeof(wchar_t);
            if (b.units > b.decodedUnits || b.decodedUnits - b.units > overlap || b.units > blockUnits)
                throw std::runtime_error("invalid block lengths");
            if (b.compressed) {
                SIZE_T written = 0;
                if (!codec.decompress(codec.decompressor, b.data.data(), b.data.size(), result.data() + pos, bytes, &written) || written != bytes)
                    throw std::runtime_error("incomplete decode");
            } else {
                if (b.data.size() != bytes) throw std::runtime_error("invalid raw block size");
                std::memcpy(result.data() + pos, b.data.data(), bytes);
            }
            pos += b.units; // The next block overwrites the duplicated boundary.
        }
        result.resize(units);
        return result;
    }
    // units counts UTF-16 code units; a partial surrogate pair is preserved.
    std::wstring prefix(Codec& codec, size_t units) const {
        std::wstring result;
        for (const auto& b : blocks) {
            if (units == 0) break;
            auto text = decode(b, codec, nullptr);
            size_t take = (std::min)(units, static_cast<size_t>(b.units));
            result.append(text.data(), take);
            units -= take;
        }
        return result;
    }
    bool contains(Codec& codec, std::wstring_view needle, size_t& decodedBlocks) const {
        decodedBlocks = 0;
        if (needle.empty()) return true;
        if (!indexed || needle.size() > overlap + 1) {
            std::wstring text;
            for (const auto& b : blocks) {
                auto part = decode(b, codec, &decodedBlocks);
                text.append(part.data(), b.units);
            }
            return matches(text, needle);
        }
        std::array<unsigned, 6*(overlap+1)> bits{};
        size_t count=0;
        grams(needle,[&](unsigned offset,unsigned mask,uint32_t h){
            bits[count++]=offset+(h&mask); bits[count++]=offset+((h>>16)&mask); return true;
        });
        for (const auto& b : blocks) {
            const bool possible = std::all_of(bits.begin(),bits.begin()+count,[&](unsigned p){return b.filter[p>>3] & (1U<<(p&7));});
            if (possible && matches(decode(b, codec, &decodedBlocks), needle)) return true;
        }
        return false;
    }
    size_t payloadBytes() const {
        size_t n = 0;
        for (const auto& b : blocks) n += b.data.size();
        return n;
    }
    size_t filterBytes() const { return indexed ? blocks.size() * filterSize : 0; }
    // Logical persistent encoding: 4-byte block count + 1-byte index flag;
    // per block: three 4-byte lengths (base, decoded, payload) + 1-byte
    // compression flag, payload, and optional filterSize-byte filter. Overlap is included
    // in the encoded payload.
    // This is not sizeof(Packed): vector capacity/object and allocator overhead
    // are runtime costs and are deliberately excluded. No serializer is implied.
    size_t storedBytes() const { return 5 + blocks.size() * 13 + payloadBytes() + filterBytes(); }
};

inline void selfTest(Codec& codec) {
    auto require = [](bool ok) { if (!ok) throw std::runtime_error("space_read selfTest failed"); };
    size_t decoded = 0;
    auto empty = Packed::make(codec, L"");
    require(empty.full(codec).empty() && empty.contains(codec, L"", decoded) && decoded == 0);
    require(!empty.contains(codec, L"x", decoded));
    require(empty.prefix(codec, 512).empty());
    const wchar_t smallData[] = {L'A', L'\0', L'中', L'文', L'z'};
    std::wstring small(smallData, 5);
    auto shortRecord = Packed::make(codec, small);
    require(!shortRecord.indexed && shortRecord.full(codec) == small);
    require(shortRecord.contains(codec, std::wstring_view(small.data() + 1, 3), decoded));
    require(shortRecord.contains(codec, L"a", decoded));
    require(!shortRecord.contains(codec, L"missing", decoded));
    Packed raw;
    Packed::Block rawBlock;
    rawBlock.units = rawBlock.decodedUnits = static_cast<uint32_t>(small.size());
    rawBlock.data.resize(small.size() * sizeof(wchar_t));
    std::memcpy(rawBlock.data.data(), small.data(), rawBlock.data.size());
    raw.blocks.push_back(std::move(rawBlock));
    require(raw.full(codec) == small && raw.contains(codec, L"a", decoded) && decoded == 0);
    require(raw.prefix(codec, 0).empty() && raw.prefix(codec, 3) == small.substr(0, 3));
    require(raw.prefix(codec, 100) == small);
    std::wstring source(Packed::blockUnits - 1, L'a');
    source += L"中文ABC";
    source += std::wstring(Packed::blockUnits, L'b');
    source.push_back(L'\0');
    source += L"tail";
    auto packed = Packed::make(codec, source);
    require(packed.indexed && packed.full(codec) == source);
    require(packed.prefix(codec, 0).empty());
    require(packed.prefix(codec, 512) == source.substr(0, 512));
    require(packed.prefix(codec, Packed::blockUnits + 2) == source.substr(0, Packed::blockUnits + 2));
    require(packed.prefix(codec, source.size() + 1) == source);
    require(packed.contains(codec, L"a中文ab", decoded));
    require(packed.contains(codec, L"中文", decoded));
    require(packed.contains(codec, L"abc", decoded));
    require(packed.contains(codec,L"文",decoded) && !packed.contains(codec,L"泉",decoded));
    require(!packed.contains(codec, L"不存在", decoded));
    require(packed.contains(codec, L"中文ABCbbbb", decoded)); // long-query fallback
    require(packed.contains(codec, std::wstring_view(source.data() + source.size() - 5, 5), decoded));
    require(packed.storedBytes() == 5 + packed.blocks.size() * 13 + packed.payloadBytes() + packed.filterBytes());
}

} // namespace space_read
