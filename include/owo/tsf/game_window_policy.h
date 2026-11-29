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

// Inputs are ASCII-lowercased by the platform adapter. No window title, edit
// context or keyboard data is used. Do not use generic D3D/OpenGL modules as
// evidence: browsers, video players and editors load them too.
constexpr Identity identify(std::wstring_view image, std::wstring_view window_class,
                            bool game_runtime) noexcept {
    const auto separator = image.find_last_of(L"\\/");
    const auto name = image.substr(separator == image.npos ? 0 : separator + 1);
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
