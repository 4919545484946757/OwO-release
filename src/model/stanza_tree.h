#pragma once

#include "owo/engine/syntax_collocations.h"
#include <charconv>
#include <optional>
#include <string>
#include <vector>

namespace owo::model::stanza_detail {
inline constexpr std::size_t max_candidates = 6, max_characters = 24;

inline auto split(std::string_view text, char separator) {
    std::vector<std::string_view> fields;
    for (;;) {
        const auto pos = text.find(separator);
        fields.push_back(text.substr(0, pos));
        if (pos == text.npos) return fields;
        text.remove_prefix(pos + 1);
    }
}

inline std::string hex(std::string_view text) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    for (const unsigned char byte : text) {
        out += digits[byte >> 4]; out += digits[byte & 15];
    }
    return out;
}

inline std::size_t han_length(std::string_view text) noexcept {
    if (text.empty() || text.size() > max_characters * 3 || text.size() % 3) return 0;
    for (std::size_t i = 0; i < text.size(); i += 3) {
        const auto a = static_cast<unsigned char>(text[i]);
        const auto b = static_cast<unsigned char>(text[i + 1]);
        const auto c = static_cast<unsigned char>(text[i + 2]);
        if ((a & 0xf0) != 0xe0 || (b & 0xc0) != 0x80 || (c & 0xc0) != 0x80) return 0;
        const unsigned cp = ((a & 15u) << 12) | ((b & 63u) << 6) | (c & 63u);
        if (cp < 0x3400 || cp > 0x9fff) return 0;
    }
    return text.size() / 3;
}

inline std::optional<std::int64_t> tree_score(std::string_view tree, std::string_view candidate) {
    using namespace engine::syntax_collocations;
    struct Arc { std::size_t head; std::string_view relation, word; };
    std::vector<Arc> arcs;
    std::size_t roots = 0;
    for (const auto row : split(tree, ';')) {
        if (arcs.size() == max_characters) return std::nullopt;
        const auto columns = split(row, ',');
        if (columns.size() != 3 || columns[2].empty() || columns[2].size() % 6) return std::nullopt;
        const auto length = columns[2].size() / 2;
        if (length > candidate.size() || hex(candidate.substr(0, length)) != columns[2]) return std::nullopt;
        std::size_t head = 0;
        const auto parsed = std::from_chars(columns[0].data(), columns[0].data() + columns[0].size(), head);
        if (parsed.ec != std::errc{} || parsed.ptr != columns[0].data() + columns[0].size() ||
            columns[1].empty() || columns[1].size() > 30 ||
            !std::all_of(columns[1].begin(), columns[1].end(), [](char ch) {
                return (ch >= 'a' && ch <= 'z') || ch == ':' || ch == '_';
            }) || (head == 0) != (columns[1] == "root")) return std::nullopt;
        roots += head == 0;
        arcs.push_back({head, columns[1].substr(0, columns[1].find(':')), candidate.substr(0, length)});
        candidate.remove_prefix(length);
    }
    if (!candidate.empty() || roots != 1) return std::nullopt;
    for (const auto& arc : arcs) {
        auto head = arc.head;
        std::size_t steps = 0;
        for (; head && steps < arcs.size(); ++steps) {
            if (head > arcs.size()) return std::nullopt;
            head = arcs[head - 1].head;
        }
        if (head) return std::nullopt; // A cycle, including a self loop.
    }
    std::int64_t total = 0;
    for (std::size_t dependent = 0; dependent < arcs.size(); ++dependent) {
        const auto& arc = arcs[dependent];
        if (arc.head == 0) continue;
        const auto head = arc.head - 1;
        const auto relation = [&]() -> std::optional<Relation> {
            if (arc.relation == "nsubj") return Relation::subject;
            if (arc.relation == "obj" || arc.relation == "iobj") return Relation::object;
            if (arc.relation == "amod" || arc.relation == "acl" || arc.relation == "nmod") return Relation::adnominal;
            if (arc.relation == "advmod") return Relation::adverbial;
            if (arc.relation == "compound") return Relation::compound;
            if (arc.relation == "ccomp" || arc.relation == "xcomp") return Relation::complement;
            if (arc.relation == "clf") return Relation::classifier;
            return std::nullopt;
        }();
        if (!relation) continue;
        const auto left = arcs[std::min(dependent, head)].word;
        const auto right = arcs[std::max(dependent, head)].word;
        const auto key = std::pair{left, right};
        const auto first = std::lower_bound(std::begin(kRecords), std::end(kRecords), key,
            [](const Record& row, const auto& look) { return std::pair{row.left, row.right} < look; });
        std::int64_t best = 0;
        for (auto row = first; row != std::end(kRecords) && row->left == left && row->right == right; ++row) {
            if (row->relation != *relation || row->head_on_right != (head > dependent)) continue;
            // Use full parser arcs first, not a surrogate sliding window.
            // Distance changes the bonus, but does not forbid the arc.
            const auto gap = std::max(dependent, head) - std::min(dependent, head) - 1;
            const auto count = std::min<unsigned>(row->adjacent + row->separated, 10);
            const auto discount = gap ? (row->separated ? 12 : 48) + std::min<std::size_t>(gap - 1, 4) * 12 : 0;
            best = std::max(best, 112 + count * std::int64_t{24} - static_cast<std::int64_t>(discount));
        }
        total += std::min(best, kMaximumPairBonus);
    }
    return std::min(total, kMaximumPathBonus);
}
} // namespace owo::model::stanza_detail
