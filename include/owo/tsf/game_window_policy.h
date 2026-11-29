#pragma once

#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace owo::tsf::game_window_policy {

struct Bounds { std::int32_t left, top, right, bottom; };

// Both rectangles are in the same physical desktop coordinate system. Compare
// the client surface, not the outer frame of a maximized window. One physical
// pixel tolerates rounding without swallowing a taskbar or a neighboring monitor.
constexpr bool covers_monitor(Bounds client, Bounds monitor) noexcept {
    const auto same_edge = [](std::int32_t a, std::int32_t b) {
        const auto delta = static_cast<std::int64_t>(a) - b;
        return delta >= -1 && delta <= 1;
    };
    return monitor.right > monitor.left && monitor.bottom > monitor.top &&
        client.right > client.left && client.bottom > client.top &&
        same_edge(client.left, monitor.left) && same_edge(client.top, monitor.top) &&
        same_edge(client.right, monitor.right) && same_edge(client.bottom, monitor.bottom);
}

enum class Identity { excluded, unknown, game };
enum class Display { unverified, desktop, direct3d_exclusive, presentation };

constexpr std::wstring_view executable_name(std::wstring_view image) noexcept {
    const auto slash = image.find_last_of(L"\\/");
    return image.substr(slash == image.npos ? 0 : slash + 1);
}

constexpr bool java_game_surface(std::wstring_view image, std::wstring_view window_class) noexcept {
    const auto name = executable_name(image);
    return (name == L"javaw.exe" || name == L"java.exe") &&
           (window_class == L"sdl_app" || window_class == L"glfw30" || window_class == L"lwjgl");
}

constexpr bool minecraft_java_runtime(std::wstring_view path) noexcept {
    return path.find(L"\\.minecraft\\runtime\\") != path.npos ||
           path.find(L"\\minecraft launcher\\runtime\\") != path.npos;
}

constexpr bool minecraft_native_location(std::wstring_view path) noexcept {
    return path.find(L"\\.minecraft\\versions\\") != path.npos ||
           path.find(L"\\.minecraft\\bin\\") != path.npos;
}

// Only a product-name prefix plus its boundary, never a full window caption.
inline constexpr std::wstring_view minecraft_name = L"minecraft";
constexpr bool minecraft_caption_prefix(std::wstring_view folded_prefix) noexcept {
    if (!folded_prefix.starts_with(minecraft_name)) return false;
    return folded_prefix.size() == minecraft_name.size() ||
           std::wstring_view{L" *:-("}.find(folded_prefix[minecraft_name.size()]) != folded_prefix.npos;
}

// Inputs are ASCII-lowercased by the platform adapter. No edit context or
// keyboard data is needed. Generic D3D/OpenGL/GLFW/SDL alone is not a game.
constexpr Identity identify(std::wstring_view image, std::wstring_view window_class,
                            bool game_runtime, bool minecraft_brand = false) noexcept {
    const auto name = executable_name(image);
    for (const auto excluded : {
        L"explorer.exe", L"searchhost.exe", L"shellexperiencehost.exe", L"startmenuexperiencehost.exe",
        L"applicationframehost.exe", L"lockapp.exe", L"logonui.exe", L"systemsettings.exe",
        L"chrome.exe", L"msedge.exe", L"firefox.exe", L"brave.exe", L"opera.exe", L"vivaldi.exe",
        L"mstsc.exe", L"msrdc.exe", L"vmconnect.exe", L"virtualboxvm.exe", L"vmware.exe",
        L"vmware-view.exe", L"vmware-vmx.exe", L"windowsterminal.exe", L"conhost.exe",
        L"powerpnt.exe", L"soffice.bin", L"vlc.exe", L"mpv.exe", L"mpc-hc64.exe", L"mpc-hc.exe",
        L"microsoft.media.player.exe", L"blender.exe", L"unrealeditor.exe", L"ue4editor.exe",
        L"unity.exe", L"steam.exe", L"steamwebhelper.exe", L"epicgameslauncher.exe", L"owo.settings.exe"}) {
        if (name == excluded) return Identity::excluded;
    }
    for (const auto excluded : {L"progman", L"workerw", L"shell_traywnd", L"shell_secondarytraywnd",
                               L"#32768", L"#32770", L"tscshellcontainerclass", L"consolewindowclass"}) {
        if (window_class == excluded) return Identity::excluded;
    }
    if (window_class.starts_with(L"owo.")) return Identity::excluded;
    if (name == L"minecraft.windows.exe" ||
        (java_game_surface(image, window_class) && (minecraft_brand || minecraft_java_runtime(image))))
        return Identity::game;
    for (const auto game : {L"unitywndclass", L"unrealwindow", L"valve001", L"godot", L"godot_engine",
                           L"cryengine", L"lwjgl", L"minecraft"}) {
        if (window_class == game) return Identity::game;
    }
    if (game_runtime || image.find(L"\\steamapps\\common\\") != image.npos ||
        image.find(L"\\xboxgames\\") != image.npos || image.find(L"\\gog games\\") != image.npos ||
        image.find(L"\\epic games\\") != image.npos) return Identity::game;
    return Identity::unknown;
}

constexpr bool auto_enter(Identity identity, Display display) noexcept {
    return identity != Identity::excluded &&
           (identity == Identity::game || display == Display::direct3d_exclusive);
}
constexpr bool suppress_desktop_overlay(Display display) noexcept {
    return display != Display::desktop;
}
} // namespace owo::tsf::game_window_policy
