#pragma once

#include <Windows.h>
#include <bit>
#include <cstdint>
#include <string_view>

struct SDL_Window; // opaque SDL3 public type

namespace owo::tsf {
namespace game_sdl_detail {

// Public SDL 3.2+ C ABI (SDLCALL is __cdecl on Windows). Optional exports:
// using OwO in another application must not load or initialize SDL.
struct TextApi {
    bool (__cdecl* main_thread)();
    SDL_Window* (__cdecl* keyboard_focus)();
    bool (__cdecl* text_active)(SDL_Window*);
    std::uint32_t (__cdecl* window_properties)(SDL_Window*);
    void* (__cdecl* pointer_property)(std::uint32_t, const char*, void*);

    [[nodiscard]] bool active_for(HWND expected) const noexcept {
        if (!expected || !main_thread || !keyboard_focus || !text_active || !window_properties ||
            !pointer_property || !main_thread()) return false;
        auto* window = keyboard_focus();
        if (!window || !text_active(window)) return false;
        const auto props = window_properties(window);
        return props && pointer_property(props, "SDL.window.win32.hwnd", nullptr) == expected;
    }
};

inline TextApi text_api(HMODULE module) noexcept {
    return {
        std::bit_cast<decltype(TextApi::main_thread)>(GetProcAddress(module, "SDL_IsMainThread")),
        std::bit_cast<decltype(TextApi::keyboard_focus)>(GetProcAddress(module, "SDL_GetKeyboardFocus")),
        std::bit_cast<decltype(TextApi::text_active)>(GetProcAddress(module, "SDL_TextInputActive")),
        std::bit_cast<decltype(TextApi::window_properties)>(GetProcAddress(module, "SDL_GetWindowProperties")),
        std::bit_cast<decltype(TextApi::pointer_property)>(GetProcAddress(module, "SDL_GetPointerProperty"))
    };
}
} // namespace game_sdl_detail

// Evidence only that this particular window currently accepts Unicode text.
// Not proof of a non-password control, nor permission to read surrounding text.
inline bool active_sdl3_text_surface(HWND game) noexcept {
    DWORD pid{};
    if (!game || GetForegroundWindow() != game || GetFocus() != game ||
        GetAncestor(game, GA_ROOT) != game ||
        GetWindowThreadProcessId(game, &pid) != GetCurrentThreadId() ||
        pid != GetCurrentProcessId() || !IsWindowEnabled(game) || !IsWindowVisible(game)) return false;
    wchar_t cls[32]{};
    if (!GetClassNameW(game, cls, 32) || std::wstring_view(cls) != L"SDL_app") return false;

    HMODULE module{};
    if (!GetModuleHandleExW(0, L"SDL3.dll", &module)) return false;
    const bool active = game_sdl_detail::text_api(module).active_for(game);
    FreeLibrary(module); // balance this probe's reference; no addresses cached
    return active && GetForegroundWindow() == game && GetFocus() == game;
}
} // namespace owo::tsf
