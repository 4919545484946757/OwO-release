#include "owo/engine/user_frequency.h"
#include "owo/engine/candidate_generator.h"
#include "owo/engine/full_pinyin_schema.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <span>
#include <vector>

namespace {

void append_u32(std::vector<unsigned char>& bytes, const std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8)
        bytes.push_back(static_cast<unsigned char>(value >> shift));
}

void append_u64(std::vector<unsigned char>& bytes, const std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8)
        bytes.push_back(static_cast<unsigned char>(value >> shift));
}

std::uint64_t checksum(const std::span<const unsigned char> bytes) {
    std::uint64_t value = 14695981039346656037ULL;
    for (const auto byte : bytes) { value ^= byte; value *= 1099511628211ULL; }
    return value;
}

void write_v1(const std::filesystem::path& path, std::uint32_t count = 4) {
    constexpr std::string_view text = "legacy";
    std::vector<unsigned char> payload;
    append_u32(payload, static_cast<std::uint32_t>(text.size()));
    payload.insert(payload.end(), text.begin(), text.end());
    append_u32(payload, count);
    std::vector<unsigned char> bytes{'O', 'W', 'U', 'F'};
    append_u32(bytes, 1);
    append_u32(bytes, 1);
    append_u64(bytes, checksum(payload));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
}

void write_v2(const std::filesystem::path& path) {
    constexpr std::string_view input = "nihao";
    constexpr std::string_view text = "legacy-context";
    std::vector<unsigned char> payload;
    append_u32(payload, static_cast<std::uint32_t>(input.size()));
    append_u32(payload, static_cast<std::uint32_t>(text.size()));
    payload.insert(payload.end(), input.begin(), input.end());
    payload.insert(payload.end(), text.begin(), text.end());
    append_u32(payload, 3);
    std::vector<unsigned char> bytes{'O', 'W', 'U', 'F'};
    append_u32(bytes, 2);
    append_u32(bytes, 1);
    append_u64(bytes, checksum(payload));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
}

void write_v3_singletons(const std::filesystem::path& path, std::uint64_t observed = 0) {
    std::vector<unsigned char> payload;
    for (const auto context : {std::string_view{}, std::string_view{"旧上下文"}}) {
        constexpr std::string_view input = "nihao", text = "旧单次词";
        append_u32(payload, static_cast<std::uint32_t>(context.size()));
        append_u32(payload, static_cast<std::uint32_t>(input.size()));
        append_u32(payload, static_cast<std::uint32_t>(text.size()));
        payload.insert(payload.end(), context.begin(), context.end());
        payload.insert(payload.end(), input.begin(), input.end());
        payload.insert(payload.end(), text.begin(), text.end());
        append_u32(payload, 1);
        if (observed) append_u64(payload, observed);
    }
    std::vector<unsigned char> bytes{'O', 'W', 'U', 'F'};
    append_u32(bytes, observed ? 4 : 3);
    append_u32(bytes, 2);
    append_u64(bytes, checksum(payload));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

int main() {
    auto path = std::filesystem::temp_directory_path() / "owo-user-frequency-test.bin";
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path.wstring() + L".bak", ignored);

    owo::engine::UserFrequencyStore store;
    if (!store.load(path).success) return 1;
    store.record("你好", 2);
    store.record("nihao", "你好", 2);
    if (!store.flush().success) return 1;
    store.record("你好", 3);
    store.record("西安");
    store.record("我喜欢", "pingguo", "苹果", 2);
    if (!store.flush().success) return 1;

    owo::engine::UserFrequencyStore loaded;
    if (!loaded.load(path).success || loaded.count("你好") != 7 ||
        loaded.count("西安") != 1 || loaded.score("你好") <= loaded.score("西安"))
        return 1;
    if (loaded.contextual_count("nihao", "你好") != 2 ||
        loaded.contextual_count("xian", "你好") != 0) return 2;
    const auto persisted_learned = loaded.lookup("nihao", 4);
    if (persisted_learned.size() != 1 ||
        persisted_learned[0].text != "你好" ||
        persisted_learned[0].count != 2) return 8;
    loaded.record("xi'an", "西安", 2);
    const auto compact_boundary = loaded.lookup("xian", 4);
    if (compact_boundary.size() != 1 || compact_boundary[0].text != "西安")
        return 9;
    loaded.record("zidingyici", "自定义词", 3);
    loaded.record("zidingyici", "自订义词", 1);
    const auto learned = loaded.lookup("zidingyici", 1);
    if (learned.size() != 1 || learned[0].text != "自定义词" ||
        learned[0].count != 3 || !loaded.lookup("missing", 4).empty()) return 7;
    const auto learned_prefix = loaded.lookup_prefix("zidingyic", 4);
    if (learned_prefix.size() != 2 ||
        learned_prefix[0].text != "自定义词" ||
        learned_prefix[0].input != "zidingyici" ||
        !loaded.lookup_prefix("z", 4).empty()) return 10;
    const auto exact_preference =
        loaded.language_context_score("我喜欢", "pingguo", "苹果");
    const auto generalized_preference =
        loaded.language_context_score("他喜欢", "pingguo", "苹果");
    if (exact_preference <= generalized_preference || generalized_preference <= 0)
        return 5;
    if (loaded.language_context_score("昨天我喜欢", "pingguo", "苹果") <= 0 ||
        loaded.language_context_score("昨天我讨厌", "pingguo", "苹果") != 0)
        return 15;
    loaded.record("我不喜欢", "pingguo", "香蕉", 2);
    const auto apple_after_like =
        loaded.language_context_score("昨天我喜欢", "pingguo", "苹果");
    const auto banana_after_like =
        loaded.language_context_score("昨天我喜欢", "pingguo", "香蕉");
    const auto banana_after_dislike =
        loaded.language_context_score("大家都不喜欢", "pingguo", "香蕉");
    const auto apple_after_dislike =
        loaded.language_context_score("大家都不喜欢", "pingguo", "苹果");
    if (apple_after_like <= banana_after_like ||
        banana_after_dislike <= apple_after_dislike) {
        std::cerr << "context specificity failed: "
                  << apple_after_like << ',' << banana_after_like << ','
                  << banana_after_dislike << ',' << apple_after_dislike << '\n';
        return 16;
    }
    loaded.record("旧句。现在", "ceshi", "跨句隔离");
    if (loaded.language_context_score("别的句子。现在", "ceshi", "跨句隔离") <= 0 ||
        loaded.language_context_score("别的句子。", "ceshi", "跨句隔离") != 0)
        return 17;
    loaded.set_sensitivity(10);
    const auto sensitive = loaded.score("你好");
    loaded.set_sensitivity(1);
    if (loaded.score("你好") >= sensitive ||
        loaded.contextual_score("nihao", "你好") <= 0) return 3;

    owo::engine::UserFrequencyStore ageing;
    if (!ageing.load(path.wstring() + L".ageing").success) return 11;
    ageing.set_sensitivity(10);
    ageing.record("旧词");
    ageing.record("热点", (std::numeric_limits<std::uint32_t>::max)());
    const auto maximum_global_score = ageing.score("热点");
    if (ageing.count("旧词") != 1 || ageing.score("旧词") <= 0 || ageing.count("热点") > 256 ||
        maximum_global_score <= 0) return 11;
    ageing.record("热点");
    if (ageing.count("热点") >= 256 ||
        ageing.score("热点") >= maximum_global_score) return 12;

    ageing.record("ceshi", "旧测试");
    ageing.record("ceshi", "新测试",
                  (std::numeric_limits<std::uint32_t>::max)());
    const auto aged_input_entries = ageing.lookup("ceshi", 4);
    if (aged_input_entries.size() != 2 ||
        aged_input_entries.front().text != "新测试" ||
        aged_input_entries.front().count > 128) return 13;
    ageing.record("同一上下文", "ceshi", "旧上下文");
    ageing.record("同一上下文", "ceshi", "新上下文",
                  (std::numeric_limits<std::uint32_t>::max)());
    if (ageing.language_context_score("同一上下文", "ceshi", "旧上下文") <= 0 ||
        ageing.language_context_score("同一上下文", "ceshi", "新上下文") <= 0)
        return 14;
    std::filesystem::remove(path.wstring() + L".ageing", ignored);

    { std::ofstream corrupt(path, std::ios::binary | std::ios::trunc); corrupt << "broken"; }
    owo::engine::UserFrequencyStore recovered;
    const auto recovery = recovered.load(path);
    if (!recovery.success || !recovery.recovered_from_backup ||
        recovered.count("你好") != 4 ||
        recovered.contextual_count("nihao", "你好") != 2) {
        std::cerr << "backup recovery failed\n";
        return 1;
    }
    const auto legacy_path = path.wstring() + L".v1";
    write_v1(legacy_path);
    owo::engine::UserFrequencyStore legacy;
    if (!legacy.load(legacy_path).success || legacy.count("legacy") != 4 ||
        legacy.contextual_count("legacy", "legacy") != 0) return 4;
    std::filesystem::remove(legacy_path, ignored);
    const auto version_two_path = path.wstring() + L".v2";
    write_v2(version_two_path);
    owo::engine::UserFrequencyStore version_two;
    if (!version_two.load(version_two_path).success ||
        version_two.contextual_count("nihao", "legacy-context") != 3 ||
        version_two.language_context_score("context", "nihao", "legacy-context") != 0)
        return 6;
    std::filesystem::remove(version_two_path, ignored);
    std::uint64_t now = 1'000'000;
    const auto timed_path = path.wstring() + L".timed";
    std::filesystem::remove(timed_path, ignored);
    owo::engine::UserFrequencyStore timed([&] { return now; });
    if (!timed.load(timed_path).success) return 18;
    timed.record("上下文", "ceshi", "单次词");
    const auto initial_global = timed.score("单次词");
    const auto initial_input = timed.contextual_score("ceshi", "单次词");
    const auto initial_language = timed.language_context_score("上下文", "ceshi", "单次词");
    const auto epoch = timed.ranking_epoch();
    if (initial_global <= 0 || initial_input <= 0 || initial_language <= 0 ||
        !timed.lookup("ceshi", 1).front().preferred ||
        !timed.preferred("ce'shi", "单次词") || timed.preferred("ce", "单次词")) return 19;
    now += 60; // Old timeout would already have erased this preference.
    if (!timed.preferred("ceshi", "单次词") || timed.score("单次词") != initial_global ||
        timed.ranking_epoch() == epoch) return 20;
    for (int n = 0; n < 8; ++n) timed.complete_input();
    now += 4 * 7200; // 8 completed inputs + 4 time units = medium stage.
    if (timed.preferred("ceshi", "单次词") ||
        timed.score("单次词") != initial_global * 60 / 100 ||
        timed.contextual_score("ceshi", "单次词") != initial_input * 60 / 100 ||
        timed.language_context_score("上下文", "ceshi", "单次词") != initial_language * 60 / 100)
        return 21;
    if (!timed.flush().success) return 22;
    owo::engine::UserFrequencyStore restarted([&] { return now; });
    if (!restarted.load(timed_path).success || restarted.completed_inputs() != 8 ||
        restarted.score("单次词") != initial_global * 60 / 100)
        return 23;
    for (int n = 0; n < 108; ++n) restarted.complete_input(); // low stage
    if (restarted.score("单次词") != initial_global * 35 / 100 ||
        restarted.lookup("ceshi", 1).front().preferred) return 38;
    for (int n = 0; n < 480; ++n) restarted.complete_input(); // excess decay
    if (restarted.score("单次词") != initial_global * 8 / 100) return 39;
    for (int n = 0; n < 400; ++n) restarted.complete_input();
    if (restarted.score("单次词") != 0 || restarted.contextual_score("ceshi", "单次词") != 0 ||
        restarted.language_context_score("上下文", "ceshi", "单次词") != 0 ||
        restarted.count("单次词") != 1 || restarted.lookup("ceshi", 1).size() != 1 ||
        restarted.lookup_prefix("cesh", 1).front().preferred) return 24;
    restarted.record("上下文", "ceshi", "单次词");
    const auto repeated_score = restarted.score("单次词");
    now += 86400;
    if (restarted.score("单次词") != repeated_score || repeated_score <= 0 ||
        !restarted.lookup("ceshi", 1).front().preferred) return 25;
    if (!restarted.flush().success) return 32;
    owo::engine::UserFrequencyStore confirmed([&] { return now; });
    if (!confirmed.load(timed_path).success || confirmed.score("单次词") != repeated_score ||
        !confirmed.lookup("ceshi", 1).front().preferred ||
        !confirmed.preferred("ce'shi", "单次词")) return 33;
    restarted.record("xi'an", "别名词");
    restarted.record("xian", "别名词");
    now += 1000 * 7200;
    if (!restarted.lookup("xian", 1).front().preferred ||
        restarted.lookup("xian", 1).front().count != 2) return 26;

    const owo::engine::MemoryLexicon lexicon({
        {{"ni", "hao"}, "你好", 50000}, {{"ni", "hao"}, "你号", 1},
        {{"ni"}, "你", 10000}, {{"hao"}, "好", 10000}});
    restarted.record("nihao", "你号");
    restarted.record("nihao", "你豪");
    const owo::engine::CandidateGenerator generator(lexicon, nullptr, &restarted);
    const auto parsed = owo::engine::FullPinyinSchema{}.parse("nihao", 32, false);
    const auto fresh = generator.generate(parsed, 32, true, {}, nullptr, {}, true, 7);
    if (fresh.empty() || !fresh.front().user_preferred()) return 27;
    now += 1000 * 7200;
    const auto expired = generator.generate(parsed, 32, true, {}, nullptr, {}, true, 7);
    if (expired.empty() || expired.front().text != "你好") return 28;
    const auto custom = std::find_if(expired.begin(), expired.end(), [](const auto& candidate) {
        return candidate.text == "你豪";
    });
    if (custom == expired.end() || custom->user_preferred()) return 29;
    restarted.record("hui", "回");
    --now;
    if (restarted.score("回") != 0) return 30;

    write_v1(legacy_path, 1);
    owo::engine::UserFrequencyStore old_singleton([&] { return now; });
    if (!old_singleton.load(legacy_path).success || old_singleton.count("legacy") != 1 ||
        old_singleton.score("legacy") != 0) return 31;
    const auto v3_path = path.wstring() + L".v3";
    write_v3_singletons(v3_path);
    owo::engine::UserFrequencyStore v3([&] { return now; });
    if (!v3.load(v3_path).success || v3.contextual_count("nihao", "旧单次词") != 1 ||
        v3.lookup("nihao", 1).front().preferred ||
        v3.contextual_score("nihao", "旧单次词") != 0 ||
        v3.language_context_score("旧上下文", "nihao", "旧单次词") != 0 || !v3.flush().success) return 34;
    owo::engine::UserFrequencyStore migrated([&] { return now; });
    if (!migrated.load(v3_path).success || migrated.lookup("nihao", 1).front().preferred) return 35;
    const auto v4_path = path.wstring() + L".v4";
    write_v3_singletons(v4_path, now - 60);
    owo::engine::UserFrequencyStore v4([&] { return now; });
    if (!v4.load(v4_path).success || !v4.preferred("nihao", "旧单次词") ||
        v4.completed_inputs() != 0 || v4.contextual_score("nihao", "旧单次词") <= 0) return 40;
    for (int n = 0; n < 12; ++n) v4.complete_input();
    if (!v4.flush().success) return 41;
    owo::engine::UserFrequencyStore v5([&] { return now; });
    if (!v5.load(v4_path).success || v5.completed_inputs() != 12 ||
        v5.preferred("nihao", "旧单次词") ||
        v5.contextual_score("nihao", "旧单次词") != v4.contextual_score("nihao", "旧单次词")) return 42;
    owo::engine::UserFrequencyStore recall([&] { return now; });
    recall.record("zidingyi", "A");
    for (int n = 0; n < 120; ++n) recall.complete_input();
    recall.record("zidingyi", "Z");
    for (int n = 0; n < 12; ++n) recall.complete_input();
    if (recall.lookup("zidingyi", 1).front().text != "Z" ||
        recall.lookup_prefix("zidingy", 1).front().text != "Z" ||
        recall.lookup_related("zdy", 1).front().text != "Z") return 43;
    owo::engine::UserFrequencyStore cap([&] { return now; });
    cap.record("ceshi", "过期词");
    for (int n = 0; n < 1000; ++n) cap.complete_input();
    if (cap.lookup("ceshi", 1).empty() || cap.score("过期词") != 0) return 44;
    cap.record("ceshi", "热词", (std::numeric_limits<std::uint32_t>::max)());
    if (cap.count("过期词") != 0 || cap.contextual_count("ceshi", "过期词") != 0) return 45;
    cap.clear_learning();
    if (cap.completed_inputs() != 0) return 46;
    std::filesystem::remove(v4_path, ignored);
    std::filesystem::remove(v4_path + L".bak", ignored);
    std::filesystem::remove(v3_path, ignored);
    restarted.record("ejirenyuan", "俄籍人员", 4);
    if (!restarted.flush().success) return 36;
    owo::engine::UserFrequencyStore related_reload([&] { return now; });
    if (!related_reload.load(timed_path).success || related_reload.lookup_related("ejry", 8).empty() ||
        related_reload.lookup_related("ejry", 8).front().text != "俄籍人员") return 37;
    const auto numeric_path = path.wstring() + L".numeric";
    owo::engine::UserFrequencyStore numeric;
    if (!numeric.load(numeric_path).success) return 92;
    numeric.record("订单９８７６５", "hao", "号", 2);
    const auto numeric_score = numeric.language_context_score("订单0", "hao", "号");
    if (numeric_score <= 0 || numeric.language_context_score("订单⑤", "hao", "号") != numeric_score ||
        numeric.language_context_score("订单456。", "hao", "号") != 0 ||
        numeric.language_context_score("订单456\n", "hao", "号") != 0 || !numeric.flush().success) return 93;
    std::ifstream saved_numeric(numeric_path, std::ios::binary);
    const std::string saved_numeric_bytes((std::istreambuf_iterator<char>(saved_numeric)), {});
    saved_numeric.close();
    if (saved_numeric_bytes.find("订单0") == saved_numeric_bytes.npos ||
        saved_numeric_bytes.find("９８７６５") != saved_numeric_bytes.npos) return 94;
    owo::engine::UserFrequencyStore restored_numeric;
    if (!restored_numeric.load(numeric_path).success ||
        restored_numeric.language_context_score("订单12345", "hao", "号") != numeric_score) return 95;
    std::filesystem::remove(numeric_path, ignored);
    std::filesystem::remove(v3_path + L".bak", ignored);
    std::filesystem::remove(legacy_path, ignored);
    std::filesystem::remove(timed_path, ignored);
    std::filesystem::remove(timed_path + L".bak", ignored);
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path.wstring() + L".bak", ignored);
    return 0;
}
