#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace owo::tsf {

// OwO supplies the early repeats only; after Windows sends its first repeat,
// the remaining cadence is the user's usual keyboard speed.
class PinyinCursorHold final {
public:
    static constexpr std::uint64_t delay_ms = 180;
    static constexpr std::uint64_t interval_ms = 40;

    constexpr void start(int direction, std::uint64_t now) noexcept {
        direction_ = direction;
        last_step_ = now;
        due_ = now + delay_ms;
    }
    constexpr void stop() noexcept { direction_ = 0; }
    [[nodiscard]] constexpr int direction() const noexcept { return direction_; }

    [[nodiscard]] constexpr bool take_step(std::uint64_t now) noexcept {
        if (!direction_ || now < due_) return false;
        last_step_ = now;
        due_ = now + interval_ms;
        return true;
    }
    [[nodiscard]] constexpr bool native_step_due(std::uint64_t now) const noexcept {
        // Avoid a double step if the timer just fired on the same hold.
        return !direction_ || now >= last_step_ + interval_ms / 2;
    }

private:
    int direction_{};
    std::uint64_t last_step_{};
    std::uint64_t due_{};
};

// Restore the user's casing and explicit separators around parser-inserted ones.
[[nodiscard]] std::wstring case_preserving_segmented_input(
    std::wstring_view input, std::wstring_view segmented);

// Converts between the raw input buffer and the rendered preview, whose
// apostrophes may have been inserted automatically by the parser.
[[nodiscard]] std::size_t preview_index_for_input_cursor(
    std::wstring_view input, std::wstring_view preview, std::size_t input_cursor) noexcept;
[[nodiscard]] std::size_t input_cursor_for_preview_index(
    std::wstring_view input, std::wstring_view preview, std::size_t preview_index) noexcept;
[[nodiscard]] std::size_t preview_character_for_input_index(
    std::wstring_view input, std::wstring_view preview, std::size_t input_index) noexcept;
void insert_at_pinyin_cursor(std::wstring& input, std::wstring& preview,
                             std::size_t& input_cursor, wchar_t character);
[[nodiscard]] bool erase_before_pinyin_cursor(std::wstring& input,
                                               std::wstring& preview,
                                               std::size_t& input_cursor);

}  // namespace owo::tsf
