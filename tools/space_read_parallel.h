#pragma once

#include "space_read_candidate.h"
#include <atomic>

namespace space_read {
namespace parallel_detail {

struct Work {
    const Packed* packed;
    std::wstring* result;
    size_t first, last, offset;
    const std::atomic<bool>* cancelled;
    std::atomic<bool>* failed;
};

inline bool stopped(const Work& work) noexcept {
    return work.failed->load(std::memory_order_relaxed) ||
        (work.cancelled && work.cancelled->load(std::memory_order_relaxed));
}

inline void run(Work& work) noexcept {
    try {
        if (stopped(work)) return;
        Codec codec; // Each lane owns its own decoder and its lifetime.
        std::array<wchar_t, Packed::blockUnits + Packed::overlap> buffer{};
        size_t pos = work.offset;
        for (size_t i = work.first; i < work.last; ++i) {
            if (stopped(work)) return;
            const auto& block = work.packed->blocks[i];
            const size_t bytes = size_t(block.decodedUnits) * sizeof(wchar_t);
            if (block.compressed) {
                SIZE_T written = 0;
                if (!codec.decompress(codec.decompressor, block.data.data(), block.data.size(),
                                      buffer.data(), bytes, &written) || written != bytes)
                    throw std::runtime_error("decode failed");
            } else {
                if (block.data.size() != bytes) throw std::runtime_error("decode failed");
                if (bytes) std::memcpy(buffer.data(), block.data.data(), bytes);
            }
            // Never write overlap into another lane's output range.
            if (block.units)
                std::memcpy(&(*work.result)[pos], buffer.data(), size_t(block.units) * sizeof(wchar_t));
            pos += block.units;
        }
    } catch (...) {
        work.failed->store(true, std::memory_order_relaxed);
    }
}

inline DWORD WINAPI threadMain(void* arg) noexcept {
    run(*static_cast<Work*>(arg));
    return 0;
}

struct Threads {
    HANDLE handles[3]{};
    size_t count = 0;
    ~Threads() {
        for (size_t i = 0; i < count; ++i) {
            WaitForSingleObject(handles[i], INFINITE);
            CloseHandle(handles[i]);
        }
    }
};
} // namespace parallel_detail

// lanes is clamped to [1, 4] and to the number of blocks. Cancellation is
// observed between blocks (and before returning), not during a codec call.
// All failures, including cancellation, throw runtime_error with a fixed message.
inline std::wstring parallelFull(const Packed& packed, size_t lanes,
                                 const std::atomic<bool>* cancelled = nullptr) {
    try {
        if (cancelled && cancelled->load(std::memory_order_relaxed))
            throw std::runtime_error("parallel decode failed");
        std::wstring result;
        size_t units = 0;
        for (const auto& block : packed.blocks) {
            if (cancelled && cancelled->load(std::memory_order_relaxed))
                throw std::runtime_error("parallel decode failed");
            if (block.units > Packed::blockUnits || block.units > block.decodedUnits ||
                block.decodedUnits - block.units > Packed::overlap ||
                block.units > result.max_size() - units)
                throw std::runtime_error("parallel decode failed");
            units += block.units;
        }
        if (packed.blocks.empty()) return result;
        result.resize(units);
        lanes = (std::min)((std::max)(lanes, size_t(1)), size_t(4));
        lanes = (std::min)(lanes, packed.blocks.size());
        std::atomic<bool> failed{false};
        parallel_detail::Work work[4]{};
        size_t first = 0, offset = 0;
        for (size_t lane = 0; lane < lanes; ++lane) {
            const size_t count = packed.blocks.size() / lanes +
                (lane < packed.blocks.size() % lanes ? 1 : 0);
            work[lane] = {&packed, &result, first, first + count, offset, cancelled, &failed};
            for (size_t i = first; i < first + count; ++i) offset += packed.blocks[i].units;
            first += count;
        }
        {
            parallel_detail::Threads threads;
            for (size_t lane = 1; lane < lanes; ++lane) {
                HANDLE thread = CreateThread(nullptr, 0, parallel_detail::threadMain,
                                             &work[lane], 0, nullptr);
                if (!thread) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                threads.handles[threads.count++] = thread;
            }
            parallel_detail::run(work[0]);
        } // Join before examining state or destroying any shared data.
        if (failed.load(std::memory_order_relaxed) ||
            (cancelled && cancelled->load(std::memory_order_relaxed)))
            throw std::runtime_error("parallel decode failed");
        return result;
    } catch (...) {
        throw std::runtime_error("parallel decode failed");
    }
}

inline void parallelSelfTest(Codec& codec) {
    auto require = [](bool ok) { if (!ok) throw std::runtime_error("parallel selfTest failed"); };
    auto check = [&](const Packed& packed, const std::wstring& expected) {
        for (size_t lanes : {size_t(0), size_t(1), size_t(2), size_t(3), size_t(4),
                             (std::numeric_limits<size_t>::max)()})
            require(parallelFull(packed, lanes) == expected);
    };
    check(Packed::make(codec, L""), L"");
    const wchar_t smallData[] = {L'A', L'\0', wchar_t(0xd83d), wchar_t(0xde00)};
    std::wstring small(smallData, 4);
    check(Packed::make(codec, small), small);

    std::wstring text(Packed::blockUnits * 5 + 17, L'x');
    text[Packed::blockUnits - 1] = wchar_t(0xd83d);
    text[Packed::blockUnits] = wchar_t(0xde00);
    text[Packed::blockUnits * 2] = L'\0';
    auto packed = Packed::make(codec, text);
    require(packed.blocks.size() > 4 && packed.blocks[0].compressed);
    // Force a raw block while preserving its right overlap.
    auto& raw = packed.blocks[1];
    raw.compressed = false;
    raw.data.resize(size_t(raw.decodedUnits) * sizeof(wchar_t));
    std::memcpy(raw.data.data(), text.data() + Packed::blockUnits, raw.data.size());
    check(packed, text);

    std::atomic<bool> cancelled{true};
    bool threw = false;
    try { (void)parallelFull(packed, 4, &cancelled); }
    catch (const std::runtime_error& e) { threw = std::string(e.what()) == "parallel decode failed"; }
    require(threw);
    threw = false;
    try { (void)parallelFull(Packed{}, 1, &cancelled); }
    catch (const std::runtime_error& e) { threw = std::string(e.what()) == "parallel decode failed"; }
    require(threw);
    Packed invalid;
    invalid.blocks.emplace_back();
    invalid.blocks[0].units = static_cast<uint32_t>(Packed::blockUnits + 1);
    invalid.blocks[0].decodedUnits = invalid.blocks[0].units;
    threw = false;
    try { (void)parallelFull(invalid, 1); }
    catch (const std::runtime_error& e) { threw = std::string(e.what()) == "parallel decode failed"; }
    require(threw);
}
} // namespace space_read
