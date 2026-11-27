#include "ui/ListViewAdapter.h"

#include <utility>

namespace winclipboardx {

void ListViewAdapter::SetItems(std::vector<ListViewRow> rows) {
    rows_ = std::move(rows);
    rowCount_ = static_cast<int>(rows_.size());
    SyncRowTexts();
    selectedIndex_ = ClampIndex(selectedIndex_);
}

void ListViewAdapter::SetRowCount(int rowCount) {
    if (rowCount < 0) {
        rowCount = 0;
    }

    rowCount_ = rowCount;
    rows_.resize(static_cast<size_t>(rowCount));
    SyncRowTexts();
    selectedIndex_ = ClampIndex(selectedIndex_);
}

void ListViewAdapter::SetVirtualRowCount(int rowCount) {
    if (rowCount < 0) {
        rowCount = 0;
    }

    rowCount_ = rowCount;
    rows_.clear();
    rowTexts_.clear();
    selectedIndex_ = ClampIndex(selectedIndex_);
}

void ListViewAdapter::ApplySelectedIndex(int selectedIndex) {
    selectedIndex_ = ClampIndex(selectedIndex);
}

int ListViewAdapter::RowCount() const noexcept {
    return rowCount_;
}

int ListViewAdapter::SelectedIndex() const noexcept {
    return selectedIndex_;
}

const std::vector<ListViewColumn>& ListViewAdapter::Columns() const noexcept {
    return columns_;
}

const std::vector<ListViewRow>& ListViewAdapter::Rows() const noexcept {
    return rows_;
}

const std::vector<std::wstring>& ListViewAdapter::RowTexts() const noexcept {
    return rowTexts_;
}

ListViewContentSnapshot ListViewAdapter::Snapshot() const {
    return {columns_, rows_, rowTexts_, selectedIndex_, rowCount_};
}

int ListViewAdapter::ClampIndex(int requestedIndex) const noexcept {
    if (rowCount_ <= 0) {
        return 0;
    }

    if (requestedIndex < 0) {
        return 0;
    }

    if (requestedIndex >= rowCount_) {
        return rowCount_ - 1;
    }

    return requestedIndex;
}

void ListViewAdapter::SyncRowTexts() {
    rowTexts_.clear();
    rowTexts_.reserve(rows_.size());
    for (const auto& row : rows_) {
        rowTexts_.push_back(row.primaryText);
    }
}

}  // namespace winclipboardx
