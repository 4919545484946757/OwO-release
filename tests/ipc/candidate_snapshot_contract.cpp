#include "owo/config/config_monitor.h"
#include "owo/config/config_store.h"
#include "owo/engine/lexicon.h"
#include "owo/engine/candidate_generator.h"
#include "owo/engine/full_pinyin_schema.h"
#include "owo/ipc/named_pipe.h"
#include "owo/ipc/contextual_candidate_order.h"
#include "owo/model/model_protocol.h"
#include "owo/model/stanza_backend.h"
#include "owo/protocol/messages.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <set>
#include <thread>

namespace {
using namespace owo;
class HiddenFirst final : public model::IModelBackend {
public:
    std::atomic<bool> syntax_trial{};
    std::atomic<bool> received_blocked_boundary_hint{};
    std::atomic<unsigned> stanza_calls{};
    std::atomic<unsigned> other_calls{};
    std::string_view id() const noexcept override {
        return syntax_trial ? model::kStanzaBackendId : "owo.test.snapshot";
    }
    model::ModelResult rank(const model::ModelRequest& request, std::stop_token) override {
        auto candidates = request.candidates;
        if (syntax_trial) {
            ++stanza_calls;
            if (request.stanza_same_boundary_pairs.size() == candidates.size() && candidates.size() >= 2 &&
                request.stanza_same_boundary_pairs[1] == '0') received_blocked_boundary_hint = true;
            if (candidates.size() >= 2) std::swap(candidates[0], candidates[1]);
            return {request.request_id, model::ModelStatus::success, std::move(candidates), {}};
        }
        ++other_calls;
        const auto target = request.input == "mingtianshangwushidianqian" ? "明天上午十点前" :
            request.input == "rgs" ? "如果是" :
            request.input == "xianjiedao" ? "衔接到" :
            request.input == "houxuanzhi" ? "候选只" :
            request.input == "yihuowuyunshudesudu" ? "以货物运输的速度" :
            request.input == "weiyonghutigongfuwu" ? "为用户提供服务" :
            request.input == "xiufuleisiwenti" ? "朽腐类似问题" :
            request.input == "biandeyouyisima" ? "变得有意思吗" :
            request.context == "伸手" ? "接过" : "你号世界";
        const auto found = std::find(candidates.begin(), candidates.end(), target);
        if (found != candidates.end()) std::rotate(candidates.begin(), found, found + 1);
        if (request.input == "rgs") {
            const auto alternative = std::find(candidates.begin(), candidates.end(), "如果说");
            if (alternative != candidates.end() && alternative > candidates.begin())
                std::rotate(candidates.begin() + 1, alternative, alternative + 1);
        }
        return {request.request_id, model::ModelStatus::success, std::move(candidates), {}};
    }
};
std::string character(unsigned code) {
    return {char(0xe0 | (code >> 12)), char(0x80 | ((code >> 6) & 63)), char(0x80 | (code & 63))};
}
bool same(const protocol::Message& left, const protocol::Message& right) {
    return left.candidates == right.candidates && left.candidate_consumed == right.candidate_consumed && left.candidate_groups == right.candidate_groups;
}
template <class T>
bool is_prefix_of(const std::vector<T>& prefix, const std::vector<T>& values) {
    return prefix.size() <= values.size() && std::equal(prefix.begin(), prefix.end(), values.begin());
}
}

int main() {
    using namespace std::chrono_literals;
    struct QuietLog {
        struct Buffer : std::streambuf { int_type overflow(int_type c) override { return traits_type::not_eof(c); } } sink;
        std::streambuf* previous{std::clog.rdbuf(&sink)};
        ~QuietLog() { std::clog.rdbuf(previous); }
    } quiet;
    const auto nonce = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() / ("owo-candidate-snapshot-" + nonce);
    std::filesystem::create_directories(root);
    config::ConfigStore writer;
    if (!writer.load(root / "owo.conf").success) return 2;
    auto settings = writer.snapshot(); settings.model_ranking_enabled = true; settings.model_timeout_ms = 500;
    if (!writer.save(settings).success) return 2;
    config::ConfigMonitor monitor;
    if (!monitor.start(root / "owo.conf", 10ms).success) return 2;
    std::vector<engine::LexiconEntry> entries{
        {{"ni", "hao"}, "你好", 10000}, {{"ni", "hao"}, "你号", 9000},
        {{"shi", "jie"}, "世界", 10000}, {{"ni"}, "你", 100000}, {{"hao"}, "好", 100000},
        {{"shi"}, "世", 100000}, {{"jie"}, "界", 100000},
        {{"jie", "guo"}, "结果", 500000}, {{"jie", "guo"}, "接过", 128000},
        {{"jie", "guo"}, "解过", 100}, {{"jie"}, "结", 100000}, {{"jie"}, "解", 1000},
        {{"shou", "xuan"}, "首选", 234000}, {{"shou", "xuan"}, "手癣", 94},
        {{"shou"}, "首", 100000}, {{"shou"}, "手", 1000},
        {{"kai", "jie"}, "开解", 10000000}, {{"zai", "shou"}, "在手", 10000000},
        {{"zuo", "an"}, "作案", 900000}, {{"xian", "chang"}, "现场", 900000},
        {{"xi", "an", "chang"}, "西安厂", 900000},
        {{"kuang", "wang"}, "狂妄", 10000}, {{"wang"}, "王", 1000000}, {{"wang"}, "妄", 100}};
    entries.insert(entries.end(), {
        {{"ming", "tian", "shang", "wu"}, "明天上午", 500000},
        {{"shi"}, "十", 1000000}, {{"dian", "qian"}, "点钱", 500000},
        {{"shi", "dian"}, "十点", 20000}, {{"qian"}, "前", 1000000},
        {{"shang", "wu", "shi"}, "上午十", 100},
        {{"bian", "de"}, "变得", 10000000}, {{"bian", "de"}, "变的", 10000000},
        {{"you", "yi"}, "有一", 10000000}, {{"si", "ma"}, "司马", 10000000},
        {{"you", "yi", "si", "ma"}, "有意思吗", 100},
        {{"bian"}, "变", 100000}, {{"bian"}, "边", 100000},
        {{"bian"}, "便", 100000}, {{"bian"}, "编", 100000},
        {{"qian"}, "前", 10000}, {{"qian"}, "钱", 9000},
        {{"qi", "an"}, "奇案", 1000000}, {{"qi", "an"}, "起岸", 900000},
        {{"qi"}, "奇", 100000}, {{"qi"}, "起", 90000},
        {{"yi"}, "以", 1000000}, {{"yi"}, "易", 700000},
        {{"wei"}, "为", 1000000}, {{"wei"}, "位", 700000},
        {{"yi", "huo"}, "易货", 1}, {{"wei", "yong", "hu"}, "位用户", 1},
        {{"huo", "wu", "yun", "shu"}, "货物运输", 500000},
        {{"huo", "wu"}, "货物", 500000}, {{"yun", "shu"}, "运输", 500000},
        {{"de"}, "的", 1000000}, {{"de", "su", "du"}, "的速度", 1},
        {{"su", "du"}, "速度", 500000},
        {{"yong", "hu", "ti", "gong"}, "用户提供", 500000},
        {{"yong", "hu"}, "用户", 500000},
        {{"ti", "gong", "fu", "wu"}, "提供服务", 500000},
        {{"fu", "wu"}, "服务", 500000},
        {{"xiu", "fu"}, "修复", 100000000}, {{"xiu", "fu"}, "朽腐", 1},
        {{"lei", "si", "wen", "ti"}, "类似问题", 50000},
        {{"ru"}, "如", 100000}, {{"ren"}, "人", 200000}, {{"ge"}, "个", 1000000},
        {{"shi"}, "是", 10000000}, {{"ru", "guo"}, "如果", 100000},
        {{"ru", "guo", "shuo"}, "如果说", 20},
        {{"ma"}, "吗", 1000000}, {{"men"}, "们", 900000}, {{"mei"}, "每", 800000},
        {{"ni", "men"}, "你们", 1000000},
        {{"hou", "xu"}, "后续", 100000}, {{"an", "zhi"}, "安置", 100000},
        {{"hou", "xuan"}, "候选", 100000}, {{"hou"}, "后", 1000000},
        {{"zhi"}, "只", 5000000}, {{"zhi"}, "值", 900000},
        {{"xu"}, "续", 100000}, {{"an"}, "安", 100000},
        {{"cuo", "bie", "zi"}, "错别字", 100000},
        {{"xi", "an"}, "西安", 1000000}, {{"jie", "dao"}, "街道", 1000000},
        {{"jie", "dao"}, "接到", 800000}, {{"xian", "jie"}, "衔接", 1000000},
        {{"xian", "jie"}, "仙界", 100000}, {{"xian"}, "先", 500000},
        {{"xi"}, "西", 1000000}, {{"dao"}, "到", 11000000},
        {{"cuo"}, "错", 1000000}, {{"bie"}, "别", 1000000},
        {{"zi", "mu"}, "字母", 100000}, {{"zi"}, "字", 1000000}, {{"mu"}, "母", 1000000},
    });
    for (unsigned index = 0; index < 14; ++index)
        entries.push_back({{"jie", "guo"}, character(0x4e00 + index) + "过", 90 - index});
    for (unsigned index = 0; index < 16; ++index)
        entries.push_back({{"ru", "gu", "si"}, character(0x5100 + index) + "故事", 1000 - index});
    for (unsigned index = 0; index < 120; ++index) {
        const auto text = character(0x4e00 + index);
        entries.push_back({{"zi"}, text, 200000 - index * 1000});
        entries.push_back({{"zi", "ji"}, text + "己", 200000 - index * 1000});
        entries.push_back({{"ni"}, text, 2000 - index});
        entries.push_back({{"ni", "hao"}, text + "好", 2000 - index});
    }
    const engine::MemoryLexicon lexicon(std::move(entries));
    const auto suffix = std::wstring(nonce.begin(), nonce.end());
    const auto pipe = LR"(\\.\pipe\OwO.Test.Snapshot.Core.)" + suffix;
    const auto model_pipe = pipe + L".Model";
    HiddenFirst backend;
    std::thread model_server([&] { static_cast<void>(ipc::run_model_server(model_pipe.c_str(), backend)); });
    std::thread server([&] { static_cast<void>(ipc::run_core_server(pipe.c_str(), lexicon, nullptr, model_pipe.c_str(), &monitor)); });
    ipc::PersistentPipeClient client(pipe);
    bool ok = true; std::uint64_t id = 0;
    const auto exchange = [&](const protocol::Message& request) {
        const auto reply = client.exchange(protocol::encode_message(request), 2s);
        const auto decoded = reply.status ? protocol::decode_message(reply.response) : protocol::DecodeResult{};
        if (!decoded.validation || decoded.message.type == protocol::MessageType::error_response) ok = false;
        return decoded.message;
    };
    const auto send = [&](protocol::Message request, bool correlated = false) {
        request.request_id = correlated ? id : ++id; request.context_generation = 771;
        return exchange(request);
    };
    const auto settle = [&](protocol::Message base) {
        if (!base.model_pending) return base;
        for (unsigned retry = 0; retry < 12; ++retry) {
            protocol::Message update; update.type = protocol::MessageType::candidate_update_request;
            auto ranked = send(update, true);
            if (ranked.model_pending) continue;
            if (ranked.candidates.empty()) { ok = false; return base; }
            base.candidates = std::move(ranked.candidates); base.candidate_consumed = std::move(ranked.candidate_consumed); base.candidate_groups = std::move(ranked.candidate_groups); base.model_pending = false;
            if (!ranked.syllables.empty()) base.syllables = std::move(ranked.syllables);
            return base;
        }
        ok = false; return base;
    };
    for (const bool model_enabled : {false, true})
    for (const bool partition : {false, true}) for (const auto size : {5U, 7U, 9U}) {
        const auto generation = monitor.generation();
        settings.candidate_partition_enabled = partition; settings.candidate_page_size = size;
        settings.model_ranking_enabled = model_enabled;
        ok &= writer.save(settings).success && monitor.wait_for_generation(generation, 2s);
        for (const auto& input : {"zj", "nihaoshijie", "biandeyouyisima",
                                 "yihuowuyunshudesudu", "weiyonghutigongfuwu", "rgs", "nmnmnm",
                                 "houxuanzhi", "cuobiezimu", "xianjiedao"}) for (const bool expanded_first : {false, true}) {
            const auto verify = [&](bool value, const char* stage) {
                if (!value) std::cerr << stage << ": " << input << " size=" << size << " partition=" << partition << " expanded_first=" << expanded_first << '\n';
                ok &= value;
            };
            protocol::Message request; request.type = protocol::MessageType::candidate_request; request.text = input;
            request.context = expanded_first ? "expanded-first" : "paged-first";
            protocol::Message expanded;
            if (expanded_first) { request.expanded = true; expanded = settle(send(request)); request.expanded = false; }
            auto first = settle(send(request));
            if (partition) {
                if (std::count(first.candidate_groups.begin(), first.candidate_groups.end(), 0) > 2)
                    std::cerr << protocol::encode_message(first) << '\n';
                verify(std::count(first.candidate_groups.begin(), first.candidate_groups.end(), 0) <= 2,
                       "first page exceeded two sentence slots");
            }
            if (request.text == "houxuanzhi")
                verify(!first.candidates.empty() && first.candidates.front() == "后续安置", "model erased a dictionary-covered recovered boundary");
            if (partition && request.text == "xianjiedao")
                verify(std::find(first.candidates.begin(), first.candidates.end(), "衔接到") != first.candidates.end() &&
                       std::find(first.candidates.begin(), first.candidates.end(), "西安街道") != first.candidates.end(),
                       "first page did not diversify qualified sentence readings");
            if (model_enabled && request.text == "rgs")
                verify(first.candidates.size() >= 2 && first.candidates[0] == "如果是" &&
                       first.candidates[1] == "如果说" && first.candidate_consumed[0] == 3 &&
                       first.candidate_consumed[1] == 3, "off-page abbreviation candidates not recalled");
            if (request.text == "rgs" && partition) {
                const auto sentences = std::count(first.candidate_groups.begin(), first.candidate_groups.end(), 0);
                const auto words = std::count(first.candidate_groups.begin(), first.candidate_groups.end(), 1);
                const auto singles = std::count(first.candidate_groups.begin(), first.candidate_groups.end(), 2);
                verify(sentences <= 2 && words > 0 && singles > 0 &&
                       std::is_sorted(first.candidate_groups.begin(), first.candidate_groups.end()),
                       "joint scoring inflated or reordered display partitions");
                if (size >= 7) {
                    bool prefix_on_first_page = false;
                    for (std::size_t index = 0; index < first.candidates.size(); ++index)
                        prefix_on_first_page |= first.candidates[index] == "如果" && first.candidate_consumed[index] == 2;
                    verify(prefix_on_first_page, "whole-word model recall displaced the partial dictionary slot");
                }
            }
            if (model_enabled && request.text == "yihuowuyunshudesudu")
                verify(!first.candidates.empty() && first.candidates.front() == "以货物运输的速度", "standalone head model choice was blocked");
            if (model_enabled && request.text == "weiyonghutigongfuwu")
                verify(!first.candidates.empty() && first.candidates.front() == "为用户提供服务", "standalone head model choice was blocked");
            if (model_enabled && request.text == "nihaoshijie") verify(!first.candidates.empty() && first.candidates.front() == "你号世界", "model did not promote hidden target");
            // The adversarial model requests the second reading first. Its
            // existing lexical confidence guard may still reject promotion;
            // page quota, uniqueness and retention are checked independently.
            if (model_enabled && request.text == "biandeyouyisima") {
                verify(!first.candidates.empty() && first.candidates.front() == "变得有意思吗", "model did not replace fragmented sentence");
                verify(std::find(first.candidates.begin(), first.candidates.end(), "变得有一司马") == first.candidates.end(), "weak second sentence survived model update");
            }
            auto paged = first; std::set<std::pair<std::string, std::uint64_t>> unique;
            std::size_t incomplete_non_singles = 0;
            const auto record = [&](const protocol::Message& row) {
                for (std::size_t i = 0; i < row.candidates.size(); ++i) {
                    verify(unique.emplace(row.candidates[i], row.candidate_consumed[i]).second, "duplicate");
                    if ((request.text == "nmnmnm" || request.text == "rgs" || request.text == "zj") &&
                        ipc::utf8_character_count(row.candidates[i]) >= 2) ++incomplete_non_singles;
                }
            };
            record(first);
            for (unsigned page = 1; paged.has_more && page <= 100; ++page) {
                request.page = page; const auto row = send(request);
                if (row.candidates.empty()) { ok = false; break; }
                if (partition) {
                    const auto sentences = std::count(row.candidate_groups.begin(), row.candidate_groups.end(), 0);
                    verify(sentences <= 2, "later page exceeded two sentence slots");
                    if (request.text == "xianjiedao" && page == 1)
                        verify(sentences >= 1, "sentence overflow did not continue on the next page");
                    if (request.text == "xianjiedao" && page == 1) {
                        std::vector<bool> first_readings, next_readings;
                        for (std::size_t index = 0; index < first.candidates.size(); ++index)
                            if (first.candidate_groups[index] == 0) first_readings.push_back(first.candidates[index].starts_with("西安"));
                        for (std::size_t index = 0; index < row.candidates.size(); ++index)
                            if (row.candidate_groups[index] == 0) next_readings.push_back(row.candidates[index].starts_with("西安"));
                        verify(first_readings.size() == 2 && first_readings[0] != first_readings[1] &&
                                (next_readings.size() < 2 || next_readings[0] == next_readings[1] || first_readings == next_readings),
                                "next page did not continue the previous reading order while both readings remain");
                    }
                }
                if (request.text == "rgs" && partition)
                    verify(std::count(row.candidate_groups.begin(), row.candidate_groups.end(), 0) == 0 &&
                           std::is_sorted(row.candidate_groups.begin(), row.candidate_groups.end()),
                           "sentence slots leaked to later candidate pages");
                record(row); paged.has_more = row.has_more;
                paged.candidates.insert(paged.candidates.end(), row.candidates.begin(), row.candidates.end());
                paged.candidate_consumed.insert(paged.candidate_consumed.end(), row.candidate_consumed.begin(), row.candidate_consumed.end());
                paged.candidate_groups.insert(paged.candidate_groups.end(), row.candidate_groups.begin(), row.candidate_groups.end());
            }
            request.page = 0; const auto revisited = send(request);
            if (request.text == "xianjiedao") {
                verify(std::find(paged.candidates.begin(), paged.candidates.end(), "衔接到") != paged.candidates.end(),
                       "a second qualified reading was dropped instead of paged");
                if (partition) {
                    std::vector<bool> readings;
                    for (std::size_t index = 0; index < paged.candidates.size(); ++index)
                        if (paged.candidate_groups[index] == 0) readings.push_back(paged.candidates[index].starts_with("西安"));
                    std::array<std::size_t, 2> remaining{};
                    for (const bool reading : readings) ++remaining[reading];
                    std::vector<bool> previous_pair;
                    for (std::size_t index = 0; index < readings.size(); index += 2) {
                        const bool both_available = remaining[0] != 0 && remaining[1] != 0;
                        if (both_available) {
                            verify(index + 1 < readings.size() && readings[index] != readings[index + 1],
                                "available sentence reading was not diversified");
                            if (previous_pair.size() == 2 && previous_pair[0] != previous_pair[1])
                                verify(readings[index] == previous_pair[0] && readings[index + 1] == previous_pair[1],
                                    "available readings changed their preceding page order");
                        }
                        previous_pair.clear();
                        for (std::size_t slot = index; slot < std::min(index + 2, readings.size()); ++slot) {
                            --remaining[readings[slot]]; previous_pair.push_back(readings[slot]);
                        }
                    }
                }
            }
            if (request.text == "rgs") {
                bool prefix_retained = false;
                for (std::size_t index = 0; index < paged.candidates.size(); ++index)
                    prefix_retained |= paged.candidates[index] == "如果" && paged.candidate_consumed[index] == 2;
                verify(prefix_retained, "leading two-initial dictionary word removed by quota/model");
            }
            if (request.text == "nmnmnm" || request.text == "rgs" || request.text == "zj")
                verify(incomplete_non_singles <= size * 2, "non-single quota exceeded across candidate pages");
            verify(same(first, revisited) && !revisited.model_pending, "revisit");
            request.expanded = true; const auto latest_expanded = settle(send(request));
            if (!same(paged, latest_expanded)) {
                std::cerr << "counts " << paged.candidates.size() << '/' << latest_expanded.candidates.size() << '\n';
                for (const auto& text : paged.candidates) std::cerr << text << '/';
                std::cerr << '\n';
                for (const auto& text : latest_expanded.candidates) std::cerr << text << '/';
                std::cerr << '\n';
            }
            verify(same(paged, latest_expanded), "paged vs expanded");
            if (request.text == "nihaoshijie")
                verify(std::count(latest_expanded.candidate_consumed.begin(), latest_expanded.candidate_consumed.end(), request.text.size()) <= 2,
                       "model exceeded original sentence quota");
            if (expanded_first) verify(same(expanded, latest_expanded), "expanded before vs after");
            request.expanded = false; verify(same(first, send(request)), "collapsed");
        }
    }
    const auto expect = [&](std::string input, std::string previous, std::string context, std::string word) {
        protocol::Message request; request.type = protocol::MessageType::candidate_request; request.text = input; request.input = previous; request.context = context;
        const auto first = settle(send(request));
        const bool matched = !first.candidates.empty() && first.candidates.front() == word;
        if (!matched) std::cerr << "context mismatch: " << input << ' '
                                << protocol::encode_message(first) << '\n';
        if (!matched) for (const auto& item : engine::CandidateGenerator(lexicon).generate(
            engine::FullPinyinSchema{}.parse(input), 48, false, {}, nullptr, {}, true, 7))
            if (item.consumed_input_bytes == input.size()) std::cerr << "context fixture: " << item.text << " score=" << item.score
                << " coherence=" << item.coherence_score << " hidden=" << item.model_only << '\n';
        ok &= matched;
    };
    expect("jieguo", "zhankai", "展开", "结果");
    expect("shouxuan", "buzai", "不在", "首选");
    expect("wang", "kuang", "狂", "妄");
    expect("jieguo", "shenshou", "伸手", "接过"); // The model may still choose a credible homophone.
    expect("mingtianshangwushidianqian", "", "", "明天上午十点前");
    expect("qian", "fenge", "分隔", "前");
    expect("xiufuleisiwenti", "", "", "修复类似问题"); // An intact leading word keeps its lexical guard.
    {
        protocol::Message request;
        request.type = protocol::MessageType::candidate_request;
        request.text = "jieguo";
        request.input = "shen'shou";
        request.context = "伸手";
        auto base = send(request);
        const auto first = settle(base);
        request.page = 1;
        const auto second = send(request);
        request.page = 0;
        const auto revisited = send(request);
        request.expanded = true;
        const auto expanded = settle(send(request));
        if (!base.model_pending || base.candidates.empty() || first.candidates.empty() ||
            base.candidates.front() == first.candidates.front() || first.candidates.front() != "接过" ||
            second.candidates.empty() || !same(first, revisited) || revisited.model_pending ||
            !is_prefix_of(first.candidates, expanded.candidates) ||
            !is_prefix_of(first.candidate_consumed, expanded.candidate_consumed) ||
            !is_prefix_of(first.candidate_groups, expanded.candidate_groups)) {
            std::cerr << "Contextually ranked page one changed across pagination/expansion.\n"
                      << protocol::encode_message(base) << '\n' << protocol::encode_message(first) << '\n'
                      << protocol::encode_message(revisited) << '\n';
            ok = false;
        }
    }
    {
        protocol::Message initial;
        initial.type = protocol::MessageType::candidate_request;
        initial.text = "nihaoshijie";
        initial.context = "evicted-model-prefix";
        const auto calls = backend.other_calls.load();
        const auto base = send(initial);
        // Each different context gets its own LRU entry. Double initials do
        // not schedule model work, so they leave the original future alive.
        for (unsigned index = 0; index < 130; ++index) {
            protocol::Message unrelated;
            unrelated.type = protocol::MessageType::candidate_request;
            unrelated.text = "zj";
            unrelated.context = {char('a' + index / 26), char('a' + index % 26)};
            static_cast<void>(send(unrelated));
        }
        protocol::Message update;
        update.type = protocol::MessageType::candidate_update_request;
        update.request_id = base.request_id;
        update.context_generation = base.context_generation;
        protocol::Message ranked;
        for (unsigned attempt = 0; attempt < 12; ++attempt) {
            ranked = exchange(update);
            if (!ranked.model_pending) break;
        }
        if (!base.model_pending || base.candidates.empty() || backend.other_calls.load() != calls + 1 ||
            ranked.model_pending || ranked.type != protocol::MessageType::candidate_update_response ||
            !ranked.candidates.empty()) {
            std::cerr << "Published a model reorder after its authoritative snapshot was evicted.\n"
                      << protocol::encode_message(base) << '\n' << protocol::encode_message(ranked) << '\n';
            ok = false;
        }
    }
    backend.syntax_trial = true;
    protocol::Message boundary_request;
    boundary_request.type = protocol::MessageType::candidate_request;
    boundary_request.text = "zuoanxianchang";
    boundary_request.context = "syntax-stanza-default-off";
    const auto default_base = send(boundary_request);
    const auto default_final = settle(default_base);
    if (default_base.candidates.empty() || !same(default_base, default_final) ||
        default_base.syllables != default_final.syllables || backend.stanza_calls.load() != 0) {
        std::cerr << "A loaded Stanza backend was used without an explicit opt-in\n";
        ok = false;
    }
    const auto opt_in_generation = monitor.generation();
    settings.stanza_enabled = true;
    ok &= writer.save(settings).success && monitor.wait_for_generation(opt_in_generation, 2s);
    for (const bool manual : {false, true}) {
        protocol::Message request;
        request.type = protocol::MessageType::candidate_request;
        request.text = manual ? "zuo'an'xian'chang" : "zuoanxianchang";
        request.context = "syntax-boundary-fixture";
        const auto base = send(request);
        const auto final = settle(base);
        if (manual) {
            if (!same(base, final) || base.syllables != final.syllables) {
                std::cerr << "Syntax rewrote a manual boundary\n";
                ok = false;
            }
            continue;
        }
        const std::vector<std::string> compact{"zuo", "an", "xian", "chang"};
        const std::vector<std::string> split{"zuo", "an", "xi", "an", "chang"};
        if (base.candidates.size() < 2 || final.candidates.size() != base.candidates.size() ||
            final.candidates[0] != base.candidates[1] || final.candidates[1] != base.candidates[0] ||
            final.syllables != (final.candidates[0] == "作案现场" ? compact : split) ||
            final.candidate_consumed != base.candidate_consumed || final.candidate_groups != base.candidate_groups) {
            std::cerr << "Cross-boundary model update did not atomically replace the leader and preview\n"
                      << protocol::encode_message(base) << '\n' << protocol::encode_message(final) << '\n';
            ok = false;
        }
        request.expanded = true;
        const auto expanded = settle(send(request));
        if (expanded.candidates.size() < 2 || final.candidates.size() < 2 ||
            expanded.candidates[0] != final.candidates[0] || expanded.syllables != final.syllables) {
            std::cerr << "Expanded snapshot did not reuse cross-boundary ranking and preview\n";
            ok = false;
        }
    }
    boundary_request.context = "syntax-boundary-toggle-live";
    const auto before_toggle = send(boundary_request);
    const auto syntax_generation = monitor.generation();
    settings.stanza_boundary_comparison_enabled = false;
    ok &= writer.save(settings).success && monitor.wait_for_generation(syntax_generation, 2s);
    const auto disabled_pending = settle(before_toggle);
    if (!before_toggle.model_pending || !same(before_toggle, disabled_pending) ||
        before_toggle.syllables != disabled_pending.syllables) {
        std::cerr << "In-flight Stanza update ignored the new disabled boundary setting\n";
        ok = false;
    }
    const auto disabled_base = send(boundary_request);
    const auto disabled_final = settle(disabled_base);
    if (!disabled_base.model_pending || !same(disabled_base, disabled_final) ||
        disabled_base.syllables != disabled_final.syllables || !backend.received_blocked_boundary_hint) {
        std::cerr << "Disabled Stanza boundary comparison changed the leader or spelling\n";
        ok = false;
    }
    const auto disabled_generation = monitor.generation();
    settings.stanza_boundary_comparison_enabled = true;
    ok &= writer.save(settings).success && monitor.wait_for_generation(disabled_generation, 2s);
    const auto enabled_base = send(boundary_request);
    const auto enabled_final = settle(enabled_base);
    if (!enabled_base.model_pending || enabled_base.candidates.size() < 2 || enabled_final.candidates.size() < 2 ||
        enabled_base.candidates[1] != enabled_final.candidates[0] || enabled_base.syllables == enabled_final.syllables) {
        std::cerr << "Re-enabled Stanza comparison did not update the leader and spelling\n";
        ok = false;
    }
    boundary_request.context = "stanza-master-on-before-toggle";
    const auto queued_before_off = send(boundary_request);
    auto master_generation = monitor.generation();
    settings.stanza_enabled = false;
    ok &= writer.save(settings).success && monitor.wait_for_generation(master_generation, 2s);
    const auto dropped_after_off = settle(queued_before_off);
    if (!queued_before_off.model_pending || !same(queued_before_off, dropped_after_off) ||
        queued_before_off.syllables != dropped_after_off.syllables) {
        std::cerr << "A delayed Stanza response changed candidates after the master switch was disabled\n";
        ok = false;
    }
    const auto calls_before_off = backend.stanza_calls.load();
    boundary_request.context = "stanza-master-disabled-fresh";
    const auto bypass_base = send(boundary_request);
    const auto bypass_final = settle(bypass_base);
    if (bypass_base.candidates.empty() || !same(bypass_base, bypass_final) ||
        bypass_base.syllables != bypass_final.syllables || backend.stanza_calls.load() != calls_before_off) {
        std::cerr << "Disabled Stanza still reached the parser or changed the base snapshot\n";
        ok = false;
    }
    backend.syntax_trial = false;
    const auto other_calls_before = backend.other_calls.load();
    expect("jieguo", "shenshou", "伸手", "接过");
    if (backend.other_calls.load() <= other_calls_before) {
        std::cerr << "Disabling Stanza also disabled a non-Stanza ranking backend\n";
        ok = false;
    }
    backend.syntax_trial = true;
    boundary_request.context = "stanza-master-disabled-before-reenable";
    const auto queued_while_off = send(boundary_request);
    master_generation = monitor.generation();
    settings.stanza_enabled = true;
    ok &= writer.save(settings).success && monitor.wait_for_generation(master_generation, 2s);
    const auto dropped_after_on = settle(queued_while_off);
    if (!same(queued_while_off, dropped_after_on) || queued_while_off.syllables != dropped_after_on.syllables ||
        backend.stanza_calls.load() != calls_before_off) {
        std::cerr << "A request queued while Stanza was off did not remain bypassed\n";
        ok = false;
    }
    boundary_request.context = "stanza-master-reenabled";
    const auto resumed_base = send(boundary_request);
    const auto resumed_final = settle(resumed_base);
    if (!resumed_base.model_pending || resumed_base.candidates.size() < 2 || resumed_final.candidates.size() < 2 ||
        resumed_base.candidates[1] != resumed_final.candidates[0] || backend.stanza_calls.load() <= calls_before_off) {
        std::cerr << "Re-enabling Stanza did not resume the parser and cross-boundary checks\n";
        ok = false;
    }
    protocol::Message stop; stop.type = protocol::MessageType::shutdown_request; static_cast<void>(send(stop));
    client.reset(); server.join();
    model::ModelMessage model_stop; model_stop.type = model::ModelMessageType::shutdown_request;
    static_cast<void>(ipc::exchange(model_pipe.c_str(), model::encode_model_message(model_stop), 2s)); model_server.join(); monitor.stop();
    std::filesystem::remove_all(root);
    return ok ? 0 : 1;
}
