#pragma once

#include <windows.h>
#include "platform/ResourceIds.h"

namespace winclipboardx {

inline HICON LoadApplicationIcon(bool small) {
    const auto icon = static_cast<HICON>(::LoadImageW(::GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(WINCLIPBOARDX_ICON_ID), IMAGE_ICON,
        ::GetSystemMetrics(small ? SM_CXSMICON : SM_CXICON),
        ::GetSystemMetrics(small ? SM_CYSMICON : SM_CYICON), LR_SHARED));
    return icon != nullptr ? icon : ::LoadIconW(nullptr, IDI_APPLICATION);
}

}  // namespace winclipboardx
