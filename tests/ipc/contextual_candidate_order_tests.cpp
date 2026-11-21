#include "owo/ipc/contextual_candidate_order.h"
#include "owo/ipc/model_candidate_confidence.h"

#include <cstdint>
#include <string>
#include <vector>

int main() {
    std::vector<std::string> ordered;
    std::vector<std::uint64_t> consumed;
    ordered = {"学生证在参加", "学生正在参加", "学生"};
    owo::ipc::apply_visible_sentence_swap(
        {"学生正在参假", "学生正在参加", "学生证在参加", "学生"},
        ordered, {16, 16, 7}, {0, 0, 1}, {true, true, false}, {0, 0, 0}, 16, {}, {});
    if (ordered != std::vector<std::string>{"学生正在参加", "学生证在参加", "学生"}) return 51;
    owo::ipc::apply_visible_sentence_swap(
        {"学生证在参加", "学生正在参假", "学生正在参加", "学生"},
        ordered, {16, 16, 7}, {0, 0, 1}, {true, true, false}, {0, 0, 0}, 16, {}, {"学生正在参加"});
    if (ordered.front() != "学生正在参加") return 52;
    owo::ipc::apply_visible_sentence_swap(
        {"学生正在参假", "学生正在参加", "学生"},
        ordered, {16, 16, 7}, {0, 0, 1}, {true, true, false}, {0, 0, 0}, 16, {}, {});
    if (ordered != std::vector<std::string>{"学生正在参加", "学生证在参加", "学生"}) return 53;

    using owo::engine::Candidate;
    using owo::engine::InputMatchKind;
    using owo::ipc::SyntaxBoundaryPair;
    const std::string input = "tingbujiannideshengyin";
    const std::vector<std::string> compact{"ting","bu","jian","ni","de","sheng","yin"};
    const std::vector<std::string> expanded{"ting","bu","ji","an","ni","de","sheng","yin"};
    Candidate longer{"听不及按你的声音", expanded, 26'000, InputMatchKind::exact, expanded, input.size(), 3};
    Candidate shorter{"听不见你的声音", compact, 24'000, InputMatchKind::exact, compact, input.size(), 2};
    longer.qualified_sentence_reading = shorter.qualified_sentence_reading = true;
    const auto allowed = owo::ipc::syntax_can_compare_boundaries(longer, shorter, input);
    if (!allowed || owo::ipc::syntax_can_compare_boundaries(longer, shorter, "tingbu'jiannideshengyin")) return 54;
    auto weak = shorter;
    weak.score = 1;
    if (owo::ipc::syntax_can_compare_boundaries(longer, weak, input)) return 55;
    weak = shorter;
    weak.match_kind = InputMatchKind::incomplete_completion;
    if (owo::ipc::syntax_can_compare_boundaries(longer, weak, input)) return 56;
    weak = shorter;
    weak.source_segments[2] = "jiang";
    if (owo::ipc::syntax_can_compare_boundaries(longer, weak, input)) return 57;
    ordered = {longer.text, shorter.text, "听"};
    const std::vector<std::string> model{shorter.text, longer.text, "听"};
    const std::vector<std::uint64_t> complete{input.size(), input.size(), 4};
    const std::vector<SyntaxBoundaryPair> no_cross{SyntaxBoundaryPair::unchanged, SyntaxBoundaryPair::blocked};
    const std::vector<SyntaxBoundaryPair> allow_cross{SyntaxBoundaryPair::unchanged, SyntaxBoundaryPair::allowed};
    if (owo::ipc::apply_visible_sentence_swap(model, ordered, complete, {0, 0, 2}, {true, true, false},
        {0, 0, 0}, input.size(), {}, {}, no_cross) || ordered[0] != longer.text) return 58;
    if (owo::ipc::apply_visible_sentence_swap(model, ordered, complete, {0, 1, 2}, {true, true, false},
        {0, 0, 0}, input.size(), {}, {}, allow_cross) || ordered[0] != longer.text) return 59;
    if (owo::ipc::apply_visible_sentence_swap(model, ordered, complete, {0, 0, 2}, {true, true, false},
        {0, 0, 0}, input.size(), {}, {}, allow_cross) != 0 ||
        ordered != std::vector<std::string>{shorter.text, longer.text, "听"}) return 60;

    owo::ipc::apply_contextual_candidate_order(
        {"问题", "工作", "世界", "问"}, 8,
        {"工作", "世界", "问题", "问"}, {8, 8, 8, 2}, ordered, consumed);
    if (ordered != std::vector<std::string>{"问题", "工作", "世界", "问"} ||
        consumed != std::vector<std::uint64_t>{8, 8, 8, 2}) return 1;

    owo::ipc::apply_contextual_candidate_order(
        {"字", "较长词", "另一整句", "整句"}, 10,
        {"整句", "较长词", "字", "另一整句"}, {10, 6, 2, 10}, ordered, consumed);
    if (ordered != std::vector<std::string>{"另一整句", "整句", "较长词", "字"} ||
        consumed != std::vector<std::uint64_t>{10, 10, 6, 2}) return 2;

    owo::ipc::apply_contextual_candidate_order(
        {"已知"}, 8, {"未知一", "未知二", "已知"}, {8, 8, 8}, ordered, consumed);
    if (ordered != std::vector<std::string>{"已知", "未知一", "未知二"}) return 3;

    owo::ipc::apply_contextual_candidate_order(
        {"第一页一", "第二页二", "第一页二", "第二页一"}, 8,
        {"第二页一", "第二页二"}, {8, 8}, ordered, consumed);
    if (ordered != std::vector<std::string>{"第二页二", "第二页一"} ||
        consumed != std::vector<std::uint64_t>{8, 8}) return 4;

    ordered = {"可以", "刻意", "可", "克", "刻"};
    consumed = {4, 4, 2, 2, 2};
    owo::ipc::promote_preferred_candidates({"刻意"}, ordered, consumed);
    if (ordered != std::vector<std::string>{"刻意", "可以", "可", "克", "刻"} ||
        consumed != std::vector<std::uint64_t>{4, 4, 2, 2, 2}) return 5;

    ordered = {"刻意", "可以", "可", "克", "刻"};
    consumed = {4, 4, 2, 2, 2};
    owo::ipc::restore_preferred_candidate_positions(
        {"刻意"}, {"可以", "刻意", "可", "刻", "克"},
        {4, 4, 2, 2, 2}, ordered, consumed);
    if (ordered != std::vector<std::string>{"可以", "刻意", "可", "克", "刻"} ||
        consumed != std::vector<std::uint64_t>{4, 4, 2, 2, 2}) return 6;

    ordered = {"可以", "刻意", "可", "克", "刻"};
    owo::ipc::restore_preferred_candidate_positions(
        {"刻意"}, {"刻意", "可以", "可", "刻", "克"},
        {4, 4, 2, 2, 2}, ordered, consumed);
    if (ordered.front() != "刻意" || consumed.front() != 4) return 7;

    ordered = {"进保留", "仅保留", "仅", "今"};
    consumed = {10, 10, 3, 3};
    owo::ipc::restore_preferred_candidate_positions(
        {"进保留", "仅"}, {"进保留", "仅", "今", "仅保留"},
        {10, 3, 3, 10}, ordered, consumed);
    if (ordered != std::vector<std::string>{"进保留", "仅保留", "仅", "今"} ||
        consumed != std::vector<std::uint64_t>{10, 10, 3, 3}) return 8;
    // Strong dictionary evidence survives an adversarial rank-only model;
    // equally credible alternatives still follow the model's contextual order.
    owo::ipc::apply_contextual_candidate_order(
        {"朽腐类似问题", "修复类似文体", "修复类似问题", "修复", "修"}, 15,
        {"修复类似问题", "朽腐类似问题", "修复", "修", "修复类似文体"},
        {15, 15, 5, 3, 15}, ordered, consumed, {0, 2, 0, 0, 0});
    if (ordered != std::vector<std::string>{"修复类似文体", "修复类似问题",
                                          "朽腐类似问题", "修复", "修"}) return 9;
    owo::ipc::apply_contextual_candidate_order(
        {"朽腐类似问题", "修复类似问题"}, 15,
        {"修复类似问题", "朽腐类似问题"}, {15, 15}, ordered, consumed, {0, 2});
    if (ordered.front() != "修复类似问题" || consumed != std::vector<std::uint64_t>{15, 15}) return 10;
    ordered = {"家里的牛奶已经喝完了", "家里的牛奶已经合完了", "家里"};
    consumed = {26, 26, 5};
    owo::ipc::limit_model_sentence_candidates(ordered, consumed, {true, true, false}, 2,
        ordered, consumed, {5, 6, 1});
    if (ordered != std::vector<std::string>{"家里的牛奶已经喝完了", "家里"} ||
        consumed != std::vector<std::uint64_t>{26, 5}) return 11;
    ordered = {"这款高度自定", "这款高度自订", "这款"};
    consumed = {17, 17, 7};
    owo::ipc::limit_model_sentence_candidates(ordered, consumed, {true, true, false}, 2,
        ordered, consumed, {3, 3, 1});
    if (ordered.size() != 3) return 12;
    if (!owo::engine::redundant_sentence_variant("家里的牛奶已经喝完了", "佳丽的牛奶已经喝完了") ||
        !owo::engine::redundant_sentence_variant("家里的牛奶已经喝完了", "家里的牛奶意境喝完了") ||
        owo::engine::redundant_sentence_variant("这款高度自定", "这款高度自订") ||
        owo::engine::redundant_sentence_variant("将与概率", "降雨概率")) return 13;
    ordered = {"价值大妈", "价值大码", "价值大吗", "价值"};
    consumed = {10, 10, 10, 6};
    owo::ipc::retain_base_sentence_ending({"价值大妈", "价值大吗", "价值"}, {10, 10, 6},
        {true, true, false}, 10, ordered, consumed);
    if (ordered != std::vector<std::string>{"价值大妈", "价值大吗", "价值大码", "价值"}) return 14;
    ordered = {"价值大妈", "价值大码", "价值大吗", "价值"};
    owo::ipc::retain_base_sentence_ending({"价值大吗", "价值打吗", "价值"}, {10, 10, 6},
        {true, true, false}, 10, ordered, consumed);
    if (ordered[0] != "价值大妈" || ordered[1] != "价值大吗" || consumed[1] != 10) return 15;
    const auto unchanged = ordered;
    owo::ipc::retain_base_sentence_ending({"换个前文吗"}, {10}, {true}, 10, ordered, consumed);
    if (ordered != unchanged) return 16;
    owo::engine::Candidate head{
        "易货物运输的速度", {"yi", "huo", "wu", "yun", "shu", "de", "su", "du"},
        60000, owo::engine::InputMatchKind::exact,
        {"yi", "huo", "wu", "yun", "shu", "de", "su", "du"}, 18, 4};
    head.segment_lengths = {1, 4, 1, 2};
    auto alternative = head;
    alternative.text = "以货物运输的速度";
    alternative.score = 37000;
    if (!owo::ipc::standalone_head_alternative(head, alternative, 18)) return 17;
    const auto head_key = owo::ipc::standalone_head_identity(head, 18);
    if (head_key.empty() || head_key != owo::ipc::standalone_head_identity(alternative, 18)) return 30;
    ordered = {head.text, alternative.text, "易货物运输得速度"}; consumed = {18, 18, 18};
    const auto head_original = ordered;
    owo::ipc::limit_model_sentence_candidates(head_original, std::vector<std::uint64_t>{18,18,18},
        {true,true,true}, 2, ordered, consumed, {4,4,4}, {"reading","reading","reading"}, true,
        {head_key,head_key,{}});
    if (ordered != std::vector<std::string>{head.text, alternative.text}) return 31;
    const auto rejected = [&](auto change) {
        auto changed = alternative;
        change(changed);
        return !owo::ipc::standalone_head_alternative(head, changed, 18);
    };
    if (!rejected([](auto& value) { value.text = "以货物运输得速度"; }) ||
        !rejected([](auto& value) { value.text = "以货物运输的速"; }) ||
        !rejected([](auto& value) { value.segment_lengths = {2, 3, 1, 2}; }) ||
        !rejected([](auto& value) { value.consumed_input_bytes = 17; }) ||
        !rejected([](auto& value) { value.match_kind = owo::engine::InputMatchKind::corrected; }) ||
        !rejected([](auto& value) { value.source_segments.front() = "y"; }) ||
        !rejected([](auto& value) { value.user_lexicon = true; })) return 18;
    auto learned_head = head;
    learned_head.user_lexicon = true;
    if (owo::ipc::standalone_head_alternative(learned_head, alternative, 18)) return 19;
    head.segment_lengths = alternative.segment_lengths = {1, 1, 1, 1, 1, 1, 1, 1};
    head.segment_count = alternative.segment_count = 8;
    if (owo::ipc::standalone_head_alternative(head, alternative, 18)) return 20;
    owo::engine::Candidate abbreviation{"如果是", {"ru", "guo", "shi"}, 0,
        owo::engine::InputMatchKind::abbreviated_completion, {"r", "g", "s"}, 3, 2};
    abbreviation.segment_lengths = {2, 1};
    if (!owo::ipc::abbreviated_model_alternative(abbreviation, 3)) return 21;
    for (const auto size : {2U, 13U})
        if (owo::ipc::abbreviated_model_alternative(abbreviation, size)) return 22;
    abbreviation.segment_count = 3;
    abbreviation.segment_lengths = {1, 1, 1};
    if (owo::ipc::abbreviated_model_alternative(abbreviation, 3)) return 23;
    abbreviation.segment_count = 1;
    abbreviation.segment_lengths = {3};
    abbreviation.source_segments[1] = "x";
    if (owo::ipc::abbreviated_model_alternative(abbreviation, 3)) return 24;
    abbreviation.source_segments = {"ru", "guo", "s"};
    if (owo::ipc::abbreviated_model_alternative(abbreviation, 6)) return 25;
    return 0;
}
