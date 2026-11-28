#pragma once

#include <windows.h>

namespace quickky {

// An input change invalidates only the current proof, not the attachment.
inline HRESULT NativeInputFenceStatus(HANDLE event)
{
    if (!event) return E_ABORT;
    const auto status = WaitForSingleObject(event, 0);
    if (status == WAIT_TIMEOUT) return S_OK;
    return status == WAIT_OBJECT_0 ? E_PENDING : E_ABORT;
}

// Native-transfer input classification used by the message hook and owned tests.
inline bool IsNativeTransferInput(UINT message, WPARAM buttons)
{
    // Windows can synthesize hover during activation/layout. Only button-held
    // motion is an action (for example a selection drag); state is also checked
    // independently before source removal.
    if (message == WM_MOUSEMOVE)
        return (buttons & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)) != 0;
    return (message >= WM_KEYFIRST && message <= WM_KEYLAST) ||
        (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) ||
        (message >= WM_NCLBUTTONDOWN && message <= WM_NCXBUTTONDBLCLK);
}

} // namespace quickky
