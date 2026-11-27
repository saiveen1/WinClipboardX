#pragma once

#include <string>

namespace winclipboardx {

enum class PopupTab {
    History,
    Images,
    Favorites,
};

enum class PopupFocusTarget {
    None,
    List,
    Search,
};

class PopupState {
public:
    bool IsVisible() const noexcept;
    PopupTab ActiveTab() const noexcept;
    int SelectedIndex() const noexcept;
    const std::wstring& Search() const noexcept;
    PopupFocusTarget FocusTarget() const noexcept;

    bool ToggleVisible();
    void OpenFresh();
    void Hide();
    void SwitchTab(PopupTab tab);
    void SetSearch(std::wstring value);
    void SetFocusTarget(PopupFocusTarget focusTarget);
    void SetSelectedIndex(int index);

private:
    bool isVisible_ = false;
    PopupTab activeTab_ = PopupTab::History;
    int selectedIndex_ = 0;
    std::wstring search_;
    PopupFocusTarget focusTarget_ = PopupFocusTarget::None;
};

}  // namespace winclipboardx
