#pragma once

#include "owo/tsf/game_window_policy.h"
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <iterator>

namespace owo::tsf {

namespace game_window_detail {
using game_window_policy::Display;

// Shell can cross process boundaries. Never consult it synchronously from a
// TSF keyboard callback. At most one probe per process is in flight, with no
// queue. A real module reference keeps the callback valid across TIP teardown;
// it retains no TextService, apartment pointer, text, or window ownership.
class ShellProbe {
    inline static SRWLOCK lock_ = SRWLOCK_INIT;
    inline static HWND sampled_{}, pending_{};
    inline static ULONGLONG sampled_at_{};
    inline static Display state_{Display::unverified};

    static void CALLBACK run(PTP_CALLBACK_INSTANCE instance, void* module) noexcept {
        FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
        AcquireSRWLockShared(&lock_);
        const HWND window = pending_;
        ReleaseSRWLockShared(&lock_);
        Display result = Display::unverified;
        if (GetForegroundWindow() == window) {
            const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            QUERY_USER_NOTIFICATION_STATE shell{};
            if ((SUCCEEDED(initialized) || initialized == RPC_E_CHANGED_MODE) &&
                SUCCEEDED(SHQueryUserNotificationState(&shell))) {
                switch (shell) {
                case QUNS_RUNNING_D3D_FULL_SCREEN: result = Display::direct3d_exclusive; break;
                case QUNS_PRESENTATION_MODE: result = Display::presentation; break;
                // BUSY is the typical *non-exclusive* fullscreen application.
                // It is not game evidence by itself. This is user-invoked IME
                // input UI, not a shell notification or unsolicited balloon.
                case QUNS_BUSY: case QUNS_ACCEPTS_NOTIFICATIONS: case QUNS_APP:
                case QUNS_QUIET_TIME: result = Display::desktop; break;
                default: break; // Locked, unavailable or unknown: no overlays.
                }
            }
            if (SUCCEEDED(initialized)) CoUninitialize();
        }
        AcquireSRWLockExclusive(&lock_);
        sampled_ = window;
        state_ = GetForegroundWindow() == window ? result : Display::unverified;
        sampled_at_ = GetTickCount64();
        pending_ = nullptr;
        ReleaseSRWLockExclusive(&lock_);
    }
public:
    static Display sample(HWND window, ULONGLONG now) noexcept {
        if (!TryAcquireSRWLockExclusive(&lock_)) return Display::unverified;
        const bool same = sampled_ == window && now >= sampled_at_;
        // Expire the last result if Shell hangs; a momentarily stale desktop
        // result is never trusted indefinitely after a display mode change.
        const auto display = same && now - sampled_at_ < 1'200 ? state_ : Display::unverified;
        if (!pending_ && (!same || now - sampled_at_ >= 700)) {
            HMODULE module{};
            pending_ = window;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                    reinterpret_cast<LPCWSTR>(&lock_), &module) ||
                !TrySubmitThreadpoolCallback(run, module, nullptr)) {
                if (module) FreeLibrary(module);
                pending_ = nullptr;
                sampled_ = window; state_ = Display::unverified; sampled_at_ = now;
            }
        }
        ReleaseSRWLockExclusive(&lock_);
        return display;
    }
};

inline bool covers_current_monitor(HWND window) noexcept {
    // The TIP runs inside possibly DPI-unaware or system-DPI-aware games. Do
    // not change process DPI awareness or mix virtualized and physical rects.
    const auto before = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RECT client{};
    MONITORINFO info{sizeof(info)};
    const bool measured = GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONULL), &info) &&
        GetClientRect(window, &client);
    POINT origin{client.left, client.top}, end{client.right, client.bottom};
    const bool valid = measured && ClientToScreen(window, &origin) && ClientToScreen(window, &end);
    if (before) SetThreadDpiAwarenessContext(before);
    return valid && game_window_policy::covers_monitor(
        {origin.x, origin.y, end.x, end.y},
        {info.rcMonitor.left, info.rcMonitor.top, info.rcMonitor.right, info.rcMonitor.bottom});
}

inline game_window_policy::Identity identify(HWND window) noexcept {
    wchar_t image[1024]{}, window_class[256]{};
    auto length = GetModuleFileNameW(nullptr, image, static_cast<DWORD>(std::size(image)));
    if (length == std::size(image)) length = 0; // Never classify a truncated path.
    auto cls = GetClassNameW(window, window_class, static_cast<int>(std::size(window_class)));
    const auto lower = [](wchar_t* buffer, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) {
            if (buffer[i] >= L'A' && buffer[i] <= L'Z') buffer[i] += L'a' - L'A';
        }
    };
    lower(image, length); lower(window_class, cls);
    const auto id = game_window_policy::identify({image, length},
        {window_class, static_cast<std::size_t>(cls)}, false);
    if (id != game_window_policy::Identity::unknown) return id;
    // Only inspect our own already-loaded known engine modules, never load
    // anything into a game or enumerate/open other processes.
    if (GetModuleHandleW(L"UnityPlayer.dll") || GetModuleHandleW(L"CrySystem.dll") ||
        GetModuleHandleW(L"steam_api64.dll") || GetModuleHandleW(L"steam_api.dll"))
        return game_window_policy::Identity::game;
    return id;
}
} // namespace game_window_detail

class GameWindowDetector {
    using Identity = game_window_policy::Identity;
    using Display = game_window_policy::Display;
    HWND last_{}, game_{};
    ULONGLONG checked_{};
    Identity identity_{Identity::unknown};
    Display display_{Display::unverified};
    bool classified_{}, was_exclusive_game_{};
public:
    void invalidate() noexcept { *this = GameWindowDetector{}; }
    bool system_exclusive() const noexcept {
        return game_ && game_window_policy::suppress_desktop_overlay(display_);
    }
    HWND foreground_game(bool refresh = false) noexcept {
        const auto window = GetForegroundWindow();
        if (!window) { invalidate(); return nullptr; }
        const auto now = GetTickCount64();
        if (!refresh && window == last_ && now - checked_ < 200) return game_;
        if (window != last_) { invalidate(); last_ = window; }
        checked_ = now;
        game_ = nullptr;
        DWORD pid{};
        GetWindowThreadProcessId(window, &pid);
        if (pid != GetCurrentProcessId() || GetAncestor(window, GA_ROOT) != window ||
            !IsWindowVisible(window) || IsIconic(window) ||
            (GetWindowLongPtrW(window, GWL_EXSTYLE) & (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW)) ||
            !game_window_detail::covers_current_monitor(window)) {
            was_exclusive_game_ = false;
            return nullptr;
        }
        if (!classified_) {
            identity_ = game_window_detail::identify(window);
            classified_ = true;
        }
        if (identity_ == Identity::excluded) return nullptr;
        display_ = game_window_detail::ShellProbe::sample(window, now);
        // Once an otherwise unknown fullscreen window has positive D3D
        // evidence, don't reset chat while the shell sample is being refreshed
        // or the same game switches to borderless. Stop on actual focus/size loss.
        if (display_ == Display::direct3d_exclusive) was_exclusive_game_ = true;
        if (was_exclusive_game_ || game_window_policy::auto_enter(identity_, display_)) game_ = window;
        return game_;
    }
};
} // namespace owo::tsf
