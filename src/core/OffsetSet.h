#pragma once

#include <cassert>
#include <cstddef>
#include <vector>

namespace winclipboardx {

// Record offsets survive reallocation of the output buffer. Zero marks an
// empty slot. The caller checks the full value on every hash hit.
template<class Size>
class OffsetSet {
    struct Slot {
        Size offset = 0;
        Size hash = 0;
    };

public:
    // Start empty or with a power of two so probing can use a mask.
    explicit OffsetSet(size_t slots = 0) : slots_(slots) {
        assert(!slots || (slots & (slots - 1)) == 0);
    }

    template<class Equal>
    bool Insert(Size hash, Size offset, Equal equal) {
        assert(offset != 0);
        if (slots_.empty()) Grow();
        const auto mask = slots_.size() - 1;
        auto pos = hash & mask;
        while (const auto stored = slots_[pos].offset) {
            if (slots_[pos].hash == hash && equal(stored)) return false;
            pos = (pos + 1) & mask;
        }
        if ((count_ + 1) * 3 > slots_.size() * 2) {
            Grow();
            pos = FreeSlot(slots_, hash);
        }
        slots_[pos] = {offset, hash};
        ++count_;
        return true;
    }

private:
    static size_t FreeSlot(const std::vector<Slot>& table, Size hash) {
        const auto mask = table.size() - 1;
        auto pos = hash & mask;
        while (table[pos].offset) pos = (pos + 1) & mask;
        return pos;
    }

    void Grow() {
        std::vector<Slot> next(slots_.empty() ? 16 : slots_.size() * 2);
        for (const auto& slot : slots_) {
            if (slot.offset) next[FreeSlot(next, slot.hash)] = slot;
        }
        slots_.swap(next);
    }

    std::vector<Slot> slots_;
    size_t count_ = 0;
};

}  // namespace winclipboardx
