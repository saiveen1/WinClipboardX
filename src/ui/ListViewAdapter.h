#pragma once

#include "core/Models.h"

#include <string>
#include <vector>

namespace winclipboardx {

struct ListViewColumn {
    std::wstring title;
    int width = 0;
};

struct ListViewRow {
    std::wstring primaryText;
    std::wstring secondaryText;
    ItemKind kind = ItemKind::Text;
    std::wstring imagePath;
    std::wstring thumbPath;
};

struct ListViewContentSnapshot {
    std::vector<ListViewColumn> columns;
    std::vector<ListViewRow> rows;
    std::vector<std::wstring> rowTexts;
    int selectedIndex = 0;
    int rowCount = 0;
};

class ListViewAdapter {
public:
    void SetItems(std::vector<ListViewRow> rows);
    void SetRowCount(int rowCount);
    void SetVirtualRowCount(int rowCount);
    void ApplySelectedIndex(int selectedIndex);

    int RowCount() const noexcept;
    int SelectedIndex() const noexcept;
    const std::vector<ListViewColumn>& Columns() const noexcept;
    const std::vector<ListViewRow>& Rows() const noexcept;
    const std::vector<std::wstring>& RowTexts() const noexcept;
    ListViewContentSnapshot Snapshot() const;

private:
    int ClampIndex(int requestedIndex) const noexcept;
    void SyncRowTexts();

    std::vector<ListViewColumn> columns_{
        ListViewColumn{L"Clipboard", 0},
    };
    std::vector<ListViewRow> rows_{};
    std::vector<std::wstring> rowTexts_{};
    int rowCount_ = 0;
    int selectedIndex_ = 0;
};

}  // namespace winclipboardx
