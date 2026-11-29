#include "owo/tsf/candidate_window_order.h"
#include "owo/tsf/candidate_placement.h"
#include "owo/tsf/game_scene_notice.h"
#include <iostream>

int main() {
    using namespace owo::tsf;
    static_assert(game_scene_rows.size() == 2 && !game_scene_rows[0].input && game_scene_rows[1].input);
    static_assert((scene_notice_show_flags(false) & (SWP_NOACTIVATE | SWP_NOOWNERZORDER)) ==
                  (SWP_NOACTIVATE | SWP_NOOWNERZORDER));
    static_assert(!(candidate_show_flags(true, false) & SWP_NOZORDER) &&
                   (candidate_show_flags(true, true) & SWP_NOZORDER) &&
                  !(candidate_show_flags(false, true) & SWP_NOZORDER));
    GameSceneNoticeLifetime lifetime;
    lifetime.request(100);
    // A busy Shell probe cannot dismiss the gesture. Start the visible
    // timeout only after a successful show, and do not resurrect a stale HUD.
    if (lifetime.try_show(200, false) || !lifetime.try_show(2900, true) ||
        lifetime.try_show(2901, true) || !lifetime.try_show(3300, true) ||
        lifetime.displayed(3400) != 2000 || lifetime.expired(5399) ||
        !lifetime.try_show(4100, true) || lifetime.displayed(4100) != 1300 ||
        !lifetime.expired(5400) || lifetime.try_show(5400, true)) return 4;
    lifetime.request(5500);
    if (lifetime.expired(5500) || !lifetime.try_show(5500, true)) return 5;
    lifetime.clear();
    if (lifetime.try_show(6000, true)) return 6;
    lifetime.request(7000);
    if (lifetime.try_show(12000, true)) return 7;
    const RECT work{-1920, 0, 0, 1040}; // left monitor, 40 px taskbar excluded
    const SIZE size{480, 160};
    const auto point = [&](std::string_view corner) {
        return candidate_placement(work, size, {}, corner, 8, 6).position;
    };
    const auto above = candidate_placement(work, size, RECT{-5,1000,-5,1020}, "top-left", 8, 6);
    const auto below = candidate_placement(work, size, RECT{-1800,100,-1800,120}, "top-left", 8, 6);
    const auto tiny = candidate_placement({2,3,3,4}, size, {}, "bottom-right", 8, 6);
    const RECT monitor{-1920,0,0,1080};
    const auto revealed = exclude_candidate_edge_bar(monitor, monitor, {-1920,1032,0,1080});
    const auto vertical = exclude_candidate_edge_bar(monitor, monitor, {-1920,0,-1860,1080});
    const auto normal = exclude_candidate_edge_bar(work, monitor, {-1920,1040,0,1080});
    const RECT host_bounds{-1825, 55, -520, 450};
    if (valid_candidate_anchor({}) || !valid_candidate_anchor({-5,1000,-5,1020}) ||
        !candidate_anchor_in_host({-1800,100,-1800,120}, host_bounds) ||
        candidate_anchor_in_host({-1920,100,-1920,120}, host_bounds) ||
        !same_candidate_position(point("bottom-right"), {-488,872}) ||
        !same_candidate_position(point("bottom-left"), {-1912,872}) ||
        !same_candidate_position(point("top-right"), {-488,8}) ||
        !same_candidate_position(point("top-left"), {-1912,8}) ||
        !same_candidate_position(above.position, {-488,834}) ||
        !same_candidate_position(below.position, {-1800,126}) ||
        tiny.size.cx != 1 || tiny.size.cy != 1 || !same_candidate_position(tiny.position, {2,3}) ||
        revealed.bottom != 1032 || vertical.left != -1860 || !EqualRect(&normal,&work)) {
        std::cerr << "Candidate placement escaped the work area or chose the wrong edge\n"; return 2;
    }
    CandidatePositionMotion motion;
    motion.reset({-1000,250});
    auto start = motion.retarget({-1000,250},{-800,320},1000,true);
    const auto middle = motion.advance(1040);
    const auto continued = motion.retarget(middle,{-800,320},1050,true);
    if (!same_candidate_position(start, {-1000,250}) || !same_candidate_position(continued,middle) ||
        middle.x <= -1000 || middle.x >= -800 || middle.y <= 250 || middle.y >= 320 ||
        !same_candidate_position(motion.advance(1130),{-800,320}) || motion.active() ||
        !same_candidate_position(motion.retarget({-800,320},{100,50},1140,false),{100,50}) ||
        motion.active()) {
        std::cerr << "Candidate motion did not settle or restarted for an unchanged target\n"; return 3;
    }
    const HWND foreground = GetForegroundWindow();
    const auto create = [] {
        return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
                              L"STATIC", L"OwO Z-order test", WS_POPUP,
                              -30000, -30000, 1, 1, nullptr, nullptr,
                              GetModuleHandleW(nullptr), nullptr);
    };
    const HWND host = create();
    const HWND candidate = create();
    const HWND shadow = create();
    const HWND notice = CreateWindowExW(game_notice_style, L"STATIC", L"OwO game HUD test", WS_POPUP,
        -30000, -30000, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    bool passed = host && candidate && shadow && notice;
    if (passed) {
        ShowWindow(host, SW_SHOWNOACTIVATE);
        ShowWindow(candidate, SW_SHOWNOACTIVATE);
        ShowWindow(shadow, SW_SHOWNOACTIVATE);
        // Reproduce a host reordering after the candidate's last frame.
        SetWindowPos(host, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        passed = owo::tsf::candidate_needs_raise(candidate, host);
        passed = owo::tsf::raise_candidate_windows(candidate, shadow) && passed;
        passed = !owo::tsf::candidate_needs_raise(candidate, host) && passed;
        passed = GetWindow(shadow, GW_HWNDPREV) == candidate && passed;
        owo::tsf::bind_candidate_owner(candidate, shadow, host);
        passed = GetWindow(candidate, GW_OWNER) == host &&
                 GetWindow(shadow, GW_OWNER) == host && passed;
        // A demoted surface must return to the topmost band without activation.
        SetWindowPos(candidate, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        passed = owo::tsf::candidate_needs_raise(candidate, host) && passed;
        passed = owo::tsf::raise_candidate_windows(candidate, shadow) && passed;
        passed = !owo::tsf::candidate_needs_raise(candidate, host) && passed;
        // The game was raised after the TIP created its hidden candidate.
        // Match presenting the actual candidate: bind its owner, show without
        // activation, then verify that painting again leaves other popups alone.
        const auto original_capture = GetCapture();
        ShowWindow(candidate, SW_HIDE);
        SetWindowPos(host, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        passed = SetWindowPos(candidate, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE |
                candidate_show_flags(true, IsWindowVisible(candidate) != FALSE)) &&
            !candidate_needs_raise(candidate, host) && passed;
        SetWindowPos(shadow, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        passed = SetWindowPos(candidate, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE |
                candidate_show_flags(true, IsWindowVisible(candidate) != FALSE)) &&
            candidate_needs_raise(candidate, shadow) && GetCapture() == original_capture && passed;
        // Updating a notice must not change its order relative to the game,
        // nor transfer foreground or capture.
        constexpr DWORD passive = WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT;
        const bool passive_style = (GetWindowLongPtrW(notice, GWL_EXSTYLE) & passive) == passive;
        const bool alpha = SetLayeredWindowAttributes(notice, 0, 255, LWA_ALPHA) != FALSE;
        const bool first_show = SetWindowPos(notice, HWND_TOPMOST, -30000, -30000, 1, 1,
            scene_notice_show_flags(false)) && !candidate_needs_raise(notice, host);
        SetWindowPos(host, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        const HWND capture = GetCapture();
        const bool previous_order = candidate_needs_raise(notice, host);
        const bool redraw = SetWindowPos(notice, HWND_TOPMOST, -30000, -30000, 1, 1,
            scene_notice_show_flags(true)) != FALSE;
        const bool order = candidate_needs_raise(notice, host) == previous_order;
        if (!passive_style || !alpha || !first_show || !redraw || !order || GetCapture() != capture) {
            std::cerr << "Game HUD: passive=" << passive_style << " layered=" << alpha
                      << " first show=" << first_show << " redraw=" << redraw << " unchanged order=" << order << '\n';
            passed = false;
        }
        passed = GetForegroundWindow() == foreground && passed;
    }
    if (candidate) DestroyWindow(candidate);
    if (shadow) DestroyWindow(shadow);
    if (notice) DestroyWindow(notice);
    if (host) DestroyWindow(host);
    std::cout << (passed ? "Candidate Z-order checks passed\n" : "Candidate Z-order checks failed\n");
    return passed ? 0 : 1;
}
