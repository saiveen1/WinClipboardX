#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace winclipboardx {

enum class DedupActionKind {
    InsertNew,
    ReplaceExisting,
};

struct RecentWindow {
    std::size_t limit = 100;
    std::vector<std::wstring> keys;
};

struct DedupDecision {
    DedupActionKind kind = DedupActionKind::InsertNew;
    int existingIndex = -1;
};

class DedupPolicy {
public:
    static DedupDecision Evaluate(const RecentWindow& recent, const std::wstring& key);
};

}  // namespace winclipboardx
