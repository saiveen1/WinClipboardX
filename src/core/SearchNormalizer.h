#pragma once

#include <string>
#include <vector>

namespace winclipboardx {

struct SearchQueryPlan {
    std::wstring normalizedQuery;
    std::wstring likePattern;
    std::wstring ftsQuery;
};

class SearchNormalizer {
public:
    static std::wstring Normalize(const std::wstring& input);
    static std::wstring BuildIndexTerms(const std::wstring& input);
    static std::wstring BuildCombinedIndexTerms(
        const std::wstring& first,
        const std::wstring& second = L"",
        const std::wstring& third = L"");
    static SearchQueryPlan BuildQueryPlan(const std::wstring& input);
};

}  // namespace winclipboardx
