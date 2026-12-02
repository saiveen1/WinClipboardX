#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <windows.h>

#include "core/Models.h"

namespace winclipboardx {

struct FavoriteEditDialogState {
    std::wstring title;
    std::wstring note;
    std::wstring textContent;
    std::wstring groupName;
    ItemKind kind = ItemKind::Text;
};

struct FavoriteEditDialogIntent {
    HWND ownerWindow = nullptr;
    FavoriteEditDialogState initialState{};
    std::vector<std::wstring> availableGroups;
};

struct FavoriteEditResult {
    std::wstring title;
    std::wstring note;
    std::wstring textContent;
    std::wstring groupName;
};

class FavoriteEditDialog {
public:
    using ShowHandler = std::function<bool(const FavoriteEditDialogIntent&, FavoriteEditDialogState&)>;

    explicit FavoriteEditDialog(ShowHandler showHandler = {});

    std::optional<FavoriteEditResult> ShowModal(
        HWND ownerWindow,
        const std::wstring& title,
        const std::wstring& note,
        const std::wstring& textContent = L"",
        const std::wstring& groupName = L"全部",
        ItemKind kind = ItemKind::Text,
        std::vector<std::wstring> availableGroups = {});

    bool HasIntent() const noexcept;
    const FavoriteEditDialogIntent& LastIntent() const noexcept;

    static FavoriteEditDialogState StateFromValues(
        const std::wstring& title,
        const std::wstring& note,
        const std::wstring& textContent = L"",
        const std::wstring& groupName = L"全部",
        ItemKind kind = ItemKind::Text);
    static FavoriteEditResult ResultFromState(const FavoriteEditDialogState& state);

private:
    ShowHandler showHandler_;
    bool hasIntent_ = false;
    FavoriteEditDialogIntent lastIntent_{};
};

}  // namespace winclipboardx
