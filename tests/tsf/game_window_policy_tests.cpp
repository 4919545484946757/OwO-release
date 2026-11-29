#include "owo/tsf/game_window_policy.h"
#include <iostream>

using namespace owo::tsf::game_window_policy;

int main() {
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::cerr << #__VA_ARGS__ << '\n'; return 1; } } while (false)
    constexpr Bounds primary{0, 0, 1920, 1080}, secondary{-2560, -240, 0, 1200};
    CHECK(covers_monitor(primary, primary));
    CHECK(covers_monitor({0, 0, 2561, 1440}, {0, 0, 2560, 1440})); // observed SDL fullscreen
    CHECK(covers_monitor({-2559, -240, 0, 1199}, secondary));
    CHECK(!covers_monitor({0, 0, 1920, 1039}, primary)); // work area above taskbar
    CHECK(!covers_monitor({-2560, -240, 1920, 1200}, secondary)); // spans two displays
    CHECK(!covers_monitor({0, 30, 1920, 1080}, primary)); // maximized client with caption
    CHECK(!covers_monitor({}, {}));
    CHECK(!covers_monitor({0, 0, 1280, 720}, primary));

    CHECK(identify(LR"(c:\other\game.exe)", L"unrealwindow", false) == Identity::game);
    CHECK(identify(LR"(e:\games\steamapps\common\demo\main.exe)", L"sdl_app", false) == Identity::game);
    CHECK(identify(LR"(c:\xboxgames\example\content\game.exe)", L"example", false) == Identity::game);
    CHECK(identify(L"indie.exe", L"example", true) == Identity::game);
    CHECK(identify(LR"(e:\games\steamapps\common\blender\blender.exe)", L"ghost_windowclass", true) == Identity::excluded);
    CHECK(identify(L"msedge.exe", L"chrome_widgetwin_1", false) == Identity::excluded);
    CHECK(identify(L"powerpnt.exe", L"screenclass", false) == Identity::excluded);
    CHECK(identify(L"mstsc.exe", L"tscshellcontainerclass", false) == Identity::excluded);
    CHECK(identify(L"indie.exe", L"owo.schemepickerwindow", true) == Identity::excluded);
    CHECK(identify(L"kiosk.exe", L"example", false) == Identity::unknown);
    CHECK(identify(LR"(c:\x\not-steamapps\common\demo.exe)", L"example", false) == Identity::unknown);
    CHECK(identify(L"java.exe", L"sdl_app", false, minecraft_caption_prefix(L"minecraft ")) == Identity::game);
    CHECK(identify(L"javaw.exe", L"glfw30", false, minecraft_caption_prefix(L"minecraft*")) == Identity::game);
    CHECK(identify(L"javaw.exe", L"glfw30", false, minecraft_caption_prefix(L"minecraftx")) == Identity::unknown);
    CHECK(identify(L"java.exe", L"sdl_app", false) == Identity::unknown);
    CHECK(identify(L"java.exe", L"sunawtframe", false, true) == Identity::unknown);
    CHECK(identify(L"editor.exe", L"glfw30", false, true) == Identity::unknown);
    CHECK(identify(LR"(c:\user\.minecraft\runtime\java-runtime-gamma\bin\javaw.exe)", L"sdl_app", false) == Identity::game);
    CHECK(identify(LR"(c:\not.minecraft\runtime\bin\java.exe)", L"sdl_app", false) == Identity::unknown);
    CHECK(identify(L"java.exe", L"sdl_app", false, minecraft_native_location(
        LR"(d:\instances\demo\.minecraft\versions\test\natives\lwjgl.dll)")) == Identity::game);
    CHECK(!minecraft_native_location(LR"(d:\dev\simulator\bin\lwjgl.dll)"));
    CHECK(identify(L"minecraft.windows.exe", L"windows.ui.core.corewindow", false) == Identity::game);
    CHECK(identify(L"minecraft.windows.exe", L"#32770", false) == Identity::excluded);

    CHECK(auto_enter(Identity::game, Display::desktop));
    CHECK(auto_enter(Identity::game, Display::unverified)); // default pass-through, no unsafe UI
    CHECK(auto_enter(Identity::unknown, Display::direct3d_exclusive));
    CHECK(!auto_enter(Identity::unknown, Display::presentation));
    CHECK(!auto_enter(Identity::unknown, Display::desktop)); // F11 alone is not a game
    CHECK(!auto_enter(Identity::excluded, Display::direct3d_exclusive));
    CHECK(suppress_desktop_overlay(Display::direct3d_exclusive));
    CHECK(suppress_desktop_overlay(Display::presentation));
    CHECK(suppress_desktop_overlay(Display::unverified));
    CHECK(!suppress_desktop_overlay(Display::desktop));
}
