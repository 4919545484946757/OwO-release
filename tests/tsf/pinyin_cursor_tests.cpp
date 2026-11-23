#include "owo/tsf/pinyin_cursor.h"

#include <cstddef>
#include <iostream>
#include <string>
#include <string_view>

namespace {

bool expect(const std::size_t actual, const std::size_t expected,
            const std::string_view label) {
    if (actual == expected) return true;
    std::cerr << label << ": expected " << expected << ", got " << actual << '\n';
    return false;
}

}  // namespace

int main() {
    using owo::tsf::case_preserving_segmented_input;
    using owo::tsf::input_cursor_for_preview_index;
    using owo::tsf::preview_character_for_input_index;
    using owo::tsf::preview_index_for_input_cursor;

    // A tap is dispatched by TSF. This clock controls only the subsequent
    // steps, with no early move and no replay of missed timer ticks.
    owo::tsf::PinyinCursorHold hold;
    hold.start(-1, 1000);
    if (hold.direction() != -1 || hold.take_step(1179) || !hold.take_step(1180) ||
        hold.take_step(1180) || hold.take_step(1219) || !hold.take_step(1220)) return 8;
    if (hold.native_step_due(1239) || !hold.native_step_due(1240)) return 9;
    if (!hold.take_step(1500) || hold.take_step(1501)) return 10;
    hold.stop();
    if (hold.direction() != 0 || hold.take_step(2000) || !hold.native_step_due(2000)) return 11;
    hold.start(1, 2000);
    if (hold.direction() != 1 || hold.take_step(2179) || !hold.take_step(2180)) return 12;

    struct PreviewCase { std::wstring_view input, segmented, expected; };
    for (const auto& test : {
             PreviewCase{L"nihao'", L"ni'hao", L"ni'hao'"},
             PreviewCase{L"ni'hao''", L"ni'hao", L"ni'hao''"},
             PreviewCase{L"ni'", L"ni'", L"ni'"},
             PreviewCase{L"ni''hao'", L"ni'hao", L"ni''hao'"},
             PreviewCase{L"'NiHao'", L"ni'hao", L"'Ni'Hao'"},
             PreviewCase{L"nihao", L"ni'hao", L"ni'hao"},
             PreviewCase{L"'", L"", L"'"},
             PreviewCase{L"heng'", L"h", L"heng'"}}) {
        const auto shown = case_preserving_segmented_input(test.input, test.segmented);
        if (shown != test.expected ||
            preview_index_for_input_cursor(test.input, shown, test.input.size()) != shown.size() ||
            input_cursor_for_preview_index(test.input, shown, shown.size()) != test.input.size())
            return 5;
    }

    std::wstring trailing_input = L"nihao'";
    auto trailing_preview = case_preserving_segmented_input(trailing_input, L"ni'hao");
    std::size_t trailing_cursor = trailing_input.size();
    if (!owo::tsf::erase_before_pinyin_cursor(trailing_input, trailing_preview, trailing_cursor) ||
        trailing_input != L"nihao" || trailing_preview != L"ni'hao") return 6;
    owo::tsf::insert_at_pinyin_cursor(trailing_input, trailing_preview, trailing_cursor, L'\'');
    if (trailing_input != L"nihao'" || trailing_preview != L"ni'hao'") return 7;

    constexpr std::wstring_view raw = L"nihaoshijie";
    constexpr std::wstring_view preview = L"ni'hao'shi'jie";
    if (!expect(preview_index_for_input_cursor(raw, preview, 0), 0, "start") ||
        !expect(preview_index_for_input_cursor(raw, preview, 2), 2, "before auto separator") ||
        !expect(preview_index_for_input_cursor(raw, preview, 5), 6, "middle") ||
        !expect(preview_index_for_input_cursor(raw, preview, raw.size()), preview.size(), "end") ||
        !expect(input_cursor_for_preview_index(raw, preview, 3), 2, "after auto separator") ||
        !expect(input_cursor_for_preview_index(raw, preview, 9), 7, "clicked middle") ||
        !expect(preview_character_for_input_index(raw, preview, 2), 3, "letter after separator"))
        return 1;

    constexpr std::wstring_view explicit_raw = L"ni'hao";
    constexpr std::wstring_view explicit_preview = L"ni'hao";
    if (!expect(preview_index_for_input_cursor(explicit_raw, explicit_preview, 3), 3,
                "explicit separator cursor") ||
        !expect(input_cursor_for_preview_index(explicit_raw, explicit_preview, 3), 3,
                "explicit separator click") ||
        !expect(preview_character_for_input_index(explicit_raw, explicit_preview, 2), 2,
                "explicit separator character"))
        return 2;

    std::wstring editable_input = L"nihao";
    std::wstring editable_preview = L"ni'hao";
    std::size_t editable_cursor = 2;
    owo::tsf::insert_at_pinyin_cursor(
        editable_input, editable_preview, editable_cursor, L'm');
    if (editable_input != L"nimhao" || editable_preview != L"nim'hao" ||
        editable_cursor != 3)
        return 3;
    if (!owo::tsf::erase_before_pinyin_cursor(
            editable_input, editable_preview, editable_cursor) ||
        editable_input != L"nihao" || editable_preview != L"ni'hao" ||
        editable_cursor != 2)
        return 4;
    return 0;
}
