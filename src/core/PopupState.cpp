#include "core/PopupState.h"

#include <utility>

namespace winclipboardx {

namespace {

int ClampNonNegative(int value) {
    return value < 0 ? 0 : value;
}

}  // namespace

bool PopupState::IsVisible() const noexcept {
    return isVisible_;
}

PopupTab PopupState::ActiveTab() const noexcept {
    return activeTab_;
}

int PopupState::SelectedIndex() const noexcept {
    return selectedIndex_;
}

const std::wstring& PopupState::Search() const noexcept {
    return search_;
}

PopupFocusTarget PopupState::FocusTarget() const noexcept {
    return focusTarget_;
}

bool PopupState::ToggleVisible() {
    isVisible_ = !isVisible_;
    focusTarget_ = isVisible_ ? PopupFocusTarget::List : PopupFocusTarget::None;
    return isVisible_;
}

void PopupState::OpenFresh() {
    isVisible_ = true;
    selectedIndex_ = 0;
    focusTarget_ = PopupFocusTarget::List;
}

void PopupState::Hide() {
    isVisible_ = false;
    focusTarget_ = PopupFocusTarget::None;
}

void PopupState::SwitchTab(PopupTab tab) {
    activeTab_ = tab;
    selectedIndex_ = 0;
    if (isVisible_) {
        focusTarget_ = PopupFocusTarget::List;
    }
}

void PopupState::SetSearch(std::wstring value) {
    search_ = std::move(value);
    selectedIndex_ = 0;
    if (isVisible_) {
        focusTarget_ = PopupFocusTarget::Search;
    }
}

void PopupState::SetFocusTarget(const PopupFocusTarget focusTarget) {
    if (!isVisible_) {
        focusTarget_ = PopupFocusTarget::None;
        return;
    }

    focusTarget_ = focusTarget;
}

void PopupState::SetSelectedIndex(int index) {
    selectedIndex_ = ClampNonNegative(index);
}

}  // namespace winclipboardx
