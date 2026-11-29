#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace owo::tsf {

struct GameSceneRow { bool input; std::wstring_view label; };
inline constexpr std::array game_scene_rows{
    GameSceneRow{false, L"游戏操作 · 纯净键盘"},
    GameSceneRow{true, L"游戏输入 · 输入法已启用"},
};

// The Shell display-mode probe is asynchronous. A bounded wait for a safe
// desktop is separate from how long the user can actually see the scene list.
class GameSceneNoticeLifetime {
    std::uint64_t pending_until_{}, next_attempt_{}, visible_until_{};
public:
    void clear() noexcept { *this = {}; }
    void request(std::uint64_t now) noexcept {
        pending_until_ = now + 5000;
        next_attempt_ = now;
        visible_until_ = 0;
    }
    bool try_show(std::uint64_t now, bool desktop_allowed) noexcept {
        const auto deadline = visible_until_ ? visible_until_ : pending_until_;
        if (!desktop_allowed || now < next_attempt_ || now >= deadline) return false;
        next_attempt_ = now + 300;
        return true;
    }
    unsigned displayed(std::uint64_t now) noexcept {
        if (!visible_until_) visible_until_ = now + 2000;
        return now < visible_until_ ? static_cast<unsigned>(visible_until_ - now) : 0;
    }
    bool expired(std::uint64_t now) const noexcept {
        return visible_until_ && now >= visible_until_;
    }
};

} // namespace owo::tsf
