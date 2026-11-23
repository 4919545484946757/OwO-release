#pragma once

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <optional>
#include <string_view>

namespace owo::tsf {

inline bool valid_candidate_anchor(const RECT& rect) noexcept {
    return rect.left <= rect.right && rect.top < rect.bottom;
}

inline bool candidate_anchor_in_host(const RECT& anchor, const RECT& host) noexcept {
    // IntersectRect treats the usual zero-width caret as empty; use inclusive X.
    return valid_candidate_anchor(anchor) && !IsRectEmpty(&host) &&
           anchor.left >= host.left && anchor.right <= host.right &&
           anchor.top >= host.top && anchor.bottom <= host.bottom;
}

// An auto-hidden taskbar can slide into rcWork without resizing the work
// area. Only exclude monitor-edge bars; an unrelated overlap is not an inset.
inline RECT exclude_candidate_edge_bar(RECT work, const RECT& monitor,
                                      const RECT& bar) noexcept {
    RECT overlap{};
    if (!IntersectRect(&overlap, &work, &bar)) return work;
    auto inset = work;
    const LONG width = monitor.right - monitor.left, height = monitor.bottom - monitor.top;
    if (overlap.right - overlap.left >= width * 3 / 4 && bar.bottom - bar.top < height / 2) {
        if (bar.top <= monitor.top) inset.top = overlap.bottom;
        else if (bar.bottom >= monitor.bottom) inset.bottom = overlap.top;
    } else if (overlap.bottom - overlap.top >= height * 3 / 4 && bar.right - bar.left < width / 2) {
        if (bar.left <= monitor.left) inset.left = overlap.right;
        else if (bar.right >= monitor.right) inset.right = overlap.left;
    }
    return IsRectEmpty(&inset) ? work : inset;
}

inline POINT constrain_candidate(POINT point, SIZE size, const RECT& area) noexcept {
    const LONG max_x = (std::max)(area.left, area.right - size.cx);
    const LONG max_y = (std::max)(area.top, area.bottom - size.cy);
    return {std::clamp(point.x, area.left, max_x), std::clamp(point.y, area.top, max_y)};
}

struct CandidatePlacement {
    RECT area{};
    SIZE size{};
    POINT position{};
};

inline CandidatePlacement candidate_placement(const RECT& work, SIZE desired,
        const std::optional<RECT>& anchor, std::string_view corner, LONG edge, LONG gap) noexcept {
    RECT area = work;
    const LONG dx = std::clamp(edge, 0L, (std::max)(0L, (work.right - work.left - 1) / 2));
    const LONG dy = std::clamp(edge, 0L, (std::max)(0L, (work.bottom - work.top - 1) / 2));
    area.left += dx; area.right -= dx;
    area.top += dy; area.bottom -= dy;
    const SIZE size{std::clamp(desired.cx, 1L, (std::max)(1L, area.right - area.left)),
        std::clamp(desired.cy, 1L, (std::max)(1L, area.bottom - area.top))};
    POINT point{};
    if (!anchor) {
        point.x = corner.ends_with("-left") ? area.left : area.right - size.cx;
        point.y = corner.starts_with("top-") ? area.top : area.bottom - size.cy;
    } else {
        const LONG below = anchor->bottom + gap;
        const LONG above = anchor->top - gap;
        point.x = anchor->left;
        if (below <= area.bottom - size.cy) point.y = below;
        else if (above >= area.top + size.cy) point.y = above - size.cy;
        else {
            point.y = below;
            if (anchor->right + gap <= area.right - size.cx) point.x = anchor->right + gap;
            else if (anchor->left - gap >= area.left + size.cx) point.x = anchor->left - gap - size.cx;
            else if (above - area.top > area.bottom - below) point.y = above - size.cy;
        }
    }
    return {area, size, constrain_candidate(point, size, area)};
}

inline bool same_candidate_position(POINT a, POINT b) noexcept {
    return a.x == b.x && a.y == b.y;
}

// Position only: reuse the current layered bitmap instead of making a series
// of intermediate candidate frames (or repeatedly sampling an acrylic backdrop).
class CandidatePositionMotion {
public:
    static constexpr ULONGLONG duration_ms = 130;
    void reset(POINT point = {}) noexcept { from_ = target_ = point; active_ = false; }
    bool active() const noexcept { return active_; }
    POINT retarget(POINT current, POINT target, ULONGLONG now, bool animate) noexcept {
        if (!animate) { reset(target); return target; }
        if (!same_candidate_position(target, target_)) {
            from_ = current;
            target_ = target;
            began_ = now;
            active_ = !same_candidate_position(current, target);
            return current;
        }
        return active_ ? current : target_;
    }
    POINT advance(ULONGLONG now) noexcept {
        if (!active_) return target_;
        const auto elapsed = now - began_;
        if (elapsed >= duration_ms) { active_ = false; return target_; }
        const double rest = 1.0 - static_cast<double>(elapsed) / duration_ms;
        const double t = 1.0 - rest * rest * rest;
        const auto mix = [t](LONG a, LONG b) {
            return std::lround(static_cast<double>(a) + (static_cast<double>(b) - a) * t);
        };
        return {mix(from_.x, target_.x), mix(from_.y, target_.y)};
    }
private:
    POINT from_{}, target_{};
    ULONGLONG began_{};
    bool active_{};
};

} // namespace owo::tsf
