#pragma once

#include <string>
#include <string_view>

namespace winclipboardx {

// One speculative history job, one possible successor. Only the worker sees the
// provisional hit. This is a scheduling hint, never a substitute for validation.
class HistoryPrimeHandoff {
public:
    // UI thread, once, before publishing the next generation.
    void SetSuccessor(std::wstring_view query) {
        if (query.size() >= 4 && query.size() <= 64) successor_ = query;
    }

    // Worker thread, only after finding a complete first-hit window in block one.
    void NoteHit(std::wstring_view hit) {
        hit = hit.substr(0, 64);
        hitWord_ = hit.substr(0, hit.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"));
    }

    // Worker thread, only after acquiring the next generation.
    bool CanFinish() const noexcept {
        if (successor_.empty() || successor_.size() > hitWord_.size()) return false;
        const auto fold = [](wchar_t c) { return c >= L'A' && c <= L'Z' ? c + (L'a' - L'A') : c; };
        for (size_t i = 0; i < successor_.size(); ++i) {
            if (fold(successor_[i]) != fold(hitWord_[i])) return false;
        }
        return true;
    }

private:
    std::wstring successor_, hitWord_;
};

} // namespace winclipboardx
