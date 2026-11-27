#include "core/DedupPolicy.h"

#include <algorithm>

namespace winclipboardx {

DedupDecision DedupPolicy::Evaluate(const RecentWindow& recent, const std::wstring& key) {
    const auto scanCount = std::min(recent.limit, recent.keys.size());
    for (std::size_t index = 0; index < scanCount; ++index) {
        if (recent.keys[index] == key) {
            return {DedupActionKind::ReplaceExisting, static_cast<int>(index)};
        }
    }

    return {};
}

}  // namespace winclipboardx
