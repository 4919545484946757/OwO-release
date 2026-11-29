#pragma once

#include <windows.h>
#include <initializer_list>

namespace owo::tsf {

inline constexpr DWORD game_notice_style = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
    WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST;

// Showing a HUD must neither activate the surface nor reorder a game/owner.
// Don't promote an overlay every frame in a compositor-managed game.
inline constexpr UINT overlay_show_flags(bool game) noexcept {
    return SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW | (game ? SWP_NOZORDER : 0);
}

// Once, on the verified desktop, put only the newly shown HUD in front of
// its possibly topmost game. Repainting a visible HUD never changes z-order.
inline constexpr UINT scene_notice_show_flags(bool already_visible) noexcept {
    return overlay_show_flags(already_visible);
}

// The candidate HWND is created when the TIP activates, potentially before
// the game moves its own window into the topmost band. On a verified desktop,
// raise the candidate on its first visible frame, but not on subsequent frames.
inline constexpr UINT candidate_show_flags(bool game, bool already_visible) noexcept {
    return overlay_show_flags(game && already_visible);
}

// An owned popup follows its input host, but must never activate that host.
inline void bind_candidate_owner(HWND candidate, HWND shadow, HWND host) noexcept {
    if (!host || host == candidate || host == shadow) return;
    DWORD process = 0;
    GetWindowThreadProcessId(host, &process);
    if (process != GetCurrentProcessId()) return;
    for (const HWND window : {candidate, shadow}) {
        if (window && GetWindow(window, GW_OWNER) != host) {
            SetWindowLongPtrW(window, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(host));
        }
    }
}

inline bool candidate_needs_raise(HWND candidate, HWND host) noexcept {
    if (!candidate || !host) return false;
    if (!(GetWindowLongPtrW(candidate, GWL_EXSTYLE) & WS_EX_TOPMOST)) return true;
    // The foreground host can reorder itself after the last rendered frame.
    for (HWND above = GetWindow(candidate, GW_HWNDPREV); above;
         above = GetWindow(above, GW_HWNDPREV)) {
        if (above == host) return true;
    }
    return false;
}

inline bool raise_candidate_windows(HWND candidate, HWND shadow) noexcept {
    constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    if (!SetWindowPos(candidate, HWND_TOPMOST, 0, 0, 0, 0, flags)) return false;
    if (shadow && IsWindowVisible(shadow)) {
        SetWindowPos(shadow, candidate, 0, 0, 0, 0, flags);
    }
    return true;
}

} // namespace owo::tsf
