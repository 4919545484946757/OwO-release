#include "owo/engine/candidate_generator.h"
#include "owo/engine/compact_collocations.h"
#include "owo/engine/syntax_collocations.h"
#include "owo/engine/rime_lmdg.h"
#include "owo/engine/candidate_partition.h"
#include "owo/engine/user_lexicon_alignment.h"
#include "owo/engine/candidate_scoring.h"
#include "owo/engine/sentence_quality.h"
#include "owo/engine/full_pinyin_schema.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <deque>
#include <iterator>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace owo::engine {
namespace {

struct SearchState {
    std::string text;
    std::string previous;
    std::vector<std::string> syllables;
    std::size_t segment_count{};
    std::int64_t score{};
    std::vector<std::size_t> segment_lengths;
    std::int64_t collocation_bonus{};
    std::int64_t syntax_bonus{};
    std::int64_t lmdg_bonus{};
    // A tentative object may instead be the possessor in [X 的 Y].
    std::int64_t lmdg_object_bonus{};
    std::int64_t lmdg_held_object_bonus{};
    // An independently licensed predicate+object can also be a relative clause.
    std::int64_t lmdg_relative_bonus{};
    // A surface N + possible V adjacency, not a confirmed object relation.
    std::int64_t lmdg_untyped_predicate_bonus{};
    std::uint8_t attached_aspect{};
    std::uint8_t attached_disposal{};
    std::uint8_t pending_disposal{};
    std::uint8_t attached_result{};
    bool pending_aspect{};
    syntax_collocations::History syntax_history;
};

struct OrderedParsePath {
    const ParsePath* path{};
    std::uint32_t full_span_frequency{};
    std::size_t phrase_covered_syllables{};
    std::uint64_t phrase_frequency_evidence{};
};

// Raw corpus frequencies are attached to entries of different lengths. Without
// a token transition cost, summing several high-frequency characters always
// overwhelms a valid multi-syllable word and rewards pathological over-segmentation.
constexpr std::int64_t kAdditionalSegmentPenalty = kCandidateAdditionalSegmentPenalty;
constexpr std::int64_t kIncompleteCharacterPenalty =
    kCandidateIncompleteCharacterPenalty;
constexpr std::int64_t kAbbreviationBasePenalty =
    kCandidateAbbreviationBasePenalty;
constexpr std::int64_t kMixedAbbreviationPhraseBonus = 8'000;
constexpr std::int64_t kPreferredInitialBonus = 6'000;
constexpr std::int64_t kCommonInitialSeedBonus = 100'000;
constexpr std::int64_t kMaximumBoundaryCoherenceBonus = 12'000;
constexpr std::int64_t kUncoveredBoundaryCharacterPenalty = 12'000;
constexpr std::int64_t kPreferredExactSegmentationBonus =
    kCandidatePreferredExactSegmentationBonus;
constexpr std::int64_t kAlternativeSegmentationPromotionMargin = 16'000;
constexpr std::int64_t kSecondSentenceCoherenceMargin = 2'000;
constexpr std::int64_t kSecondSentenceScoreMargin = 4'000;
constexpr std::int64_t kHighConfidenceAlternativeScore = 12'000;

// A request-local snapshot: nothing survives a dictionary/config/user update.
// Keep full lookup rows; beam-specific trimming must never poison a later
// prefix/coherence lookup needing more entries from the same reading.
class RequestLexiconCache {
    using Reading = std::vector<std::string>;
    struct ReadingHash {
        using is_transparent = void;
        template<class R> std::size_t operator()(const R& reading) const {
            std::size_t hash = reading.size();
            for (const auto& syllable : reading)
                hash ^= std::hash<std::string_view>{}(syllable) +
                    std::size_t{0x9e3779b9} + (hash << 6) + (hash >> 2);
            return hash;
        }
    };
    struct ReadingEqual {
        using is_transparent = void;
        template<class L, class R> bool operator()(const L& left, const R& right) const {
            return left.size() == right.size() &&
                std::equal(left.begin(), left.end(), right.begin());
        }
    };
    struct PhraseKey { Reading reading; std::string text; };
    struct PhraseView { std::span<const std::string_view> reading; std::string_view text; };
    struct PhraseHash {
        using is_transparent = void;
        template<class P> std::size_t operator()(const P& phrase) const {
            return ReadingHash{}(phrase.reading) ^ (std::hash<std::string_view>{}(phrase.text) << 1);
        }
    };
    struct PhraseEqual {
        using is_transparent = void;
        template<class L, class R> bool operator()(const L& left, const R& right) const {
            return left.text == right.text && ReadingEqual{}(left.reading, right.reading);
        }
    };
public:
    RequestLexiconCache(const Lexicon& lexicon, CandidateGenerationMetrics* metrics)
        : lexicon_(lexicon), metrics_(metrics) {}

    const std::vector<LexiconTextEntry>& lookup(std::span<const std::string_view> reading) {
        auto found = rows_.find(reading);
        if (found != rows_.end()) {
            if (metrics_) ++metrics_->exact_lookup_cache_hits;
            return found->second;
        }
        const auto started = std::chrono::steady_clock::now();
        auto entries = lexicon_.lookup_texts(reading);
        record_lookup(started);
        if (rows_.size() < 1024 && cached_entries_ + entries.size() <= 32768) {
            cached_entries_ += entries.size();
            return rows_.emplace(own_reading(reading), std::move(entries)).first->second;
        }
        scratch_ = std::move(entries);
        return scratch_;
    }

    std::uint32_t maximum(std::span<const std::string_view> reading) {
        if (const auto found = maxima_.find(reading); found != maxima_.end()) {
            if (metrics_) ++metrics_->exact_lookup_cache_hits;
            return found->second;
        }
        const auto started = std::chrono::steady_clock::now();
        const auto value = lexicon_.lookup_max_frequency(reading);
        record_lookup(started);
        if (maxima_.size() < 1024) maxima_.emplace(own_reading(reading), value);
        return value;
    }

    std::optional<std::int64_t> phrase_score(std::span<const std::string_view> reading,
                                           std::string_view text) {
        const PhraseView key{reading, text};
        if (const auto found = phrases_.find(key); found != phrases_.end()) {
            if (metrics_) ++metrics_->coherence_cache_hits;
            return found->second;
        }
        std::optional<std::int64_t> score;
        for (const auto& entry : lookup(reading)) {
            if (entry.text != text) continue;
            // This pass measures dictionary coverage, not another unigram
            // likelihood. Frequencies and token-transition costs have already
            // been counted in the beam score. Counting frequency again per
            // phrase rewards re-tokenizing a coherent long word into several
            // popular short words when a suffix is appended. Give equal
            // covered lengths equal evidence; let the original score decide
            // between fully backed chains. No suffix/character whitelist.
            const auto value = kMaximumBoundaryCoherenceBonus *
                static_cast<std::int64_t>(reading.size()) / 2;
            score = score ? std::max(*score, value) : value;
        }
        if (phrases_.size() < 4096)
            phrases_.emplace(PhraseKey{own_reading(reading), std::string(text)}, score);
        return score;
    }

    bool dominant(std::span<const std::string_view> reading, std::string_view text) {
        std::uint32_t frequency = 0, maximum = 0;
        for (const auto& entry : lookup(reading)) {
            maximum = std::max(maximum, entry.frequency);
            if (entry.text == text) frequency = std::max(frequency, entry.frequency);
        }
        return frequency != 0 && frequency == maximum;
    }

private:
    static Reading own_reading(std::span<const std::string_view> reading) {
        Reading key;
        key.reserve(reading.size());
        for (const auto syllable : reading) key.emplace_back(syllable);
        return key;
    }
    void record_lookup(std::chrono::steady_clock::time_point started) {
        if (!metrics_) return;
        ++metrics_->lexicon_lookup_count;
        metrics_->lexicon_lookup_us += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count());
    }
    const Lexicon& lexicon_;
    CandidateGenerationMetrics* metrics_;
    std::size_t cached_entries_{};
    std::unordered_map<Reading, std::vector<LexiconTextEntry>, ReadingHash, ReadingEqual> rows_;
    std::unordered_map<Reading, std::uint32_t, ReadingHash, ReadingEqual> maxima_;
    std::unordered_map<PhraseKey, std::optional<std::int64_t>, PhraseHash, PhraseEqual> phrases_;
    std::vector<LexiconTextEntry> scratch_;
};

std::int64_t common_initial_seed_bonus(const char initial,
                                       const std::string_view text) {
    // Raw dictionary counts mix several corpora and otherwise put 大/多 ahead
    // of the conventional high-utility d shortcuts. Keep a very small seed
    // list for the default single-initial experience; all remaining characters
    // still follow learned and dictionary frequency.
    if (initial != 'd') return 0;
    constexpr std::array<std::string_view, 6> seeds{
        "的", "都", "对", "等", "到", "但"};
    const auto found = std::find(seeds.begin(), seeds.end(), text);
    if (found == seeds.end()) return 0;
    return kCommonInitialSeedBonus -
           static_cast<std::int64_t>(found - seeds.begin()) * 10'000;
}

std::string_view preferred_initial_syllable(const char initial) {
    switch (initial) {
        case 'n': return "ni";
        case 'm': return "ma";
        default: return {};
    }
}

std::int64_t source_initial_bonus(const ParseResult& parsed, const ParsePath& path) {
    if (!parsed.phonetic_assistance) return 0;
    std::int64_t bonus = 0;
    for (const auto& syllable : path.syllables) {
        if (syllable.end != syllable.begin + 1 ||
            syllable.end > parsed.normalized_input.size()) continue;
        if (preferred_initial_syllable(parsed.normalized_input[syllable.begin]) ==
            syllable.text)
            bonus += kPreferredInitialBonus;
    }
    return bonus;
}

bool search_state_better(const SearchState& left, const SearchState& right) {
    if (left.score != right.score) return left.score > right.score;
    return left.text < right.text;
}

void prune(std::vector<SearchState>& states, const std::size_t width) {
    if (states.size() > width)
        std::partial_sort(states.begin(), states.begin() + width, states.end(),
                          search_state_better);
    else
        std::sort(states.begin(), states.end(), search_state_better);
    if (states.size() > width) states.resize(width);
}

// Future chart cells stay as worst-first heaps, bounded by the existing beam
// width. Reject losing transitions BEFORE copying strings and syllable vectors.
// A cell is sorted only when consumed, preserving score/text iteration order.
template <class Extend>
void append_successor(std::vector<SearchState>& destination, const std::size_t width,
                      const SearchState& source, const std::string_view text,
                      const std::int64_t score, const std::size_t extra_syllables, Extend&& extend,
                      CandidateGenerationMetrics* metrics) {
    if (metrics != nullptr) ++metrics->beam_transitions;
    if (destination.size() == width && score < destination.front().score) return;
    std::string joined_text;
    joined_text.reserve(source.text.size() + text.size());
    joined_text = source.text;
    joined_text += text;
    if (destination.size() == width && score == destination.front().score &&
        joined_text >= destination.front().text) return;
    SearchState next;
    next.text = std::move(joined_text);
    next.score = score;
    next.segment_count = source.segment_count;
    next.collocation_bonus = source.collocation_bonus;
    next.syntax_bonus = source.syntax_bonus;
    next.lmdg_bonus = source.lmdg_bonus;
    next.segment_lengths.reserve(source.segment_lengths.size() + 1);
    next.segment_lengths.insert(next.segment_lengths.end(),
        source.segment_lengths.begin(), source.segment_lengths.end());
    next.syllables.reserve(source.syllables.size() + extra_syllables);
    next.syllables.insert(next.syllables.end(), source.syllables.begin(), source.syllables.end());
    extend(next);
    if (metrics != nullptr) ++metrics->beam_materialized;
    if (destination.size() == width) {
        std::pop_heap(destination.begin(), destination.end(), search_state_better);
        destination.back() = std::move(next);
    } else {
        destination.push_back(std::move(next));
    }
    std::push_heap(destination.begin(), destination.end(), search_state_better);
}

void retain_frequent_entries(std::vector<LexiconEntry>& entries,
                             const std::size_t limit) {
    if (entries.size() <= limit) return;
    const auto better = [](const LexiconEntry& left, const LexiconEntry& right) {
        if (left.frequency != right.frequency) return left.frequency > right.frequency;
        return left.text < right.text;
    };
    std::nth_element(entries.begin(), entries.begin() + limit, entries.end(), better);
    entries.resize(limit);
    std::sort(entries.begin(), entries.end(), better);
}

void retain_frequent_entries(std::vector<LexiconTextEntry>& entries,
                             const std::size_t limit) {
    if (entries.size() <= limit) return;
    const auto better = [](const LexiconTextEntry& left,
                           const LexiconTextEntry& right) {
        if (left.frequency != right.frequency) return left.frequency > right.frequency;
        return left.text < right.text;
    };
    std::nth_element(entries.begin(), entries.begin() + limit, entries.end(), better);
    entries.resize(limit);
    std::sort(entries.begin(), entries.end(), better);
}

std::vector<std::string> own_syllables(
    const std::span<const std::string_view> reading) {
    std::vector<std::string> result;
    result.reserve(reading.size());
    for (const auto syllable : reading) result.emplace_back(syllable);
    return result;
}

std::size_t mixed_completion_characters(
    const std::span<const std::string_view> syllables,
    const std::span<const std::string> source_segments,
    const bool penalize_initials = true) {
    std::size_t result = 0;
    const auto shared = std::min(syllables.size(), source_segments.size());
    for (std::size_t index = 0; index < shared; ++index) {
        // A consonant initial deliberately abbreviates a syllable. Missing
        // letters are not evidence that shorter pinyin is a better word.
        if (!penalize_initials && source_segments[index].size() == 1 &&
            std::string_view("aeiouv").find(source_segments[index].front()) == std::string_view::npos)
            continue;
        result += syllables[index].size() - source_segments[index].size();
    }
    return result;
}

std::vector<std::string> source_segments(const ParseResult& parsed,
                                         const ParsePath& path) {
    std::vector<std::string> segments;
    segments.reserve(path.syllables.size());
    for (const auto& syllable : path.syllables) {
        if (syllable.begin >= syllable.end ||
            syllable.end > parsed.normalized_input.size()) return {};
        segments.push_back(parsed.normalized_input.substr(
            syllable.begin, syllable.end - syllable.begin));
    }
    return segments;
}

std::string candidate_structure_key(const Candidate& candidate) {
    std::string key;
    for (const auto& segment : candidate.source_segments) {
        key += segment;
        key.push_back('\'');
    }
    key.push_back('#');
    for (const auto length : candidate.segment_lengths) {
        key += std::to_string(length);
        key.push_back(',');
    }
    return key;
}

bool candidate_better(const Candidate& candidate, const Candidate& existing) {
    if (candidate.consumed_input_bytes != existing.consumed_input_bytes)
        return candidate.consumed_input_bytes > existing.consumed_input_bytes;
    if (candidate.user_preferred() != existing.user_preferred())
        return candidate.user_preferred();
    // A remembered word remains a word after its one-off priority expires.
    // A native whole-word match can replace its stale duplicate below, but
    // an arbitrary composition must not erase the user-lexicon identity.
    if ((candidate.segment_count == 1) != (existing.segment_count == 1))
        return candidate.segment_count == 1;
    if (candidate.provisional_user_word != existing.provisional_user_word)
        return !candidate.provisional_user_word;
    if (candidate.score != existing.score) return candidate.score > existing.score;
    return candidate.match_kind < existing.match_kind;
}

void replace_candidate_payload(Candidate& existing, Candidate replacement) {
    // The accumulator's string_view key points at existing.text. Equal-text
    // candidates can replace every other field without allocating a second
    // owning hash key or invalidating that view.
    existing.syllables = std::move(replacement.syllables);
    existing.score = replacement.score;
    existing.match_kind = replacement.match_kind;
    existing.source_segments = std::move(replacement.source_segments);
    existing.consumed_input_bytes = replacement.consumed_input_bytes;
    existing.segment_count = replacement.segment_count;
    existing.coherence_score = replacement.coherence_score;
    existing.segment_lengths = std::move(replacement.segment_lengths);
    existing.model_only = replacement.model_only;
    existing.user_lexicon = replacement.user_lexicon;
    existing.provisional_user_word = replacement.provisional_user_word;
    existing.joint_phrase_partition = replacement.joint_phrase_partition;
    existing.partition_slot = replacement.partition_slot;
    existing.qualified_sentence_reading = replacement.qualified_sentence_reading;
    existing.shortest_segmentation_bonus = replacement.shortest_segmentation_bonus;
    existing.lmdg_bonus = replacement.lmdg_bonus;
    existing.attached_aspect = replacement.attached_aspect;
    existing.attached_disposal = replacement.attached_disposal;
    existing.attached_result = replacement.attached_result;
}

class CandidateAccumulator {
public:
    explicit CandidateAccumulator(const std::size_t expected = 64) {
        index_.reserve(expected);
    }

    void store(Candidate candidate) {
        const auto found = index_.find(candidate.text);
        if (found != index_.end()) {
            if (candidate_better(candidate, *found->second))
                replace_candidate_payload(*found->second, std::move(candidate));
            return;
        }
        candidates_.push_back(std::move(candidate));
        auto& stored = candidates_.back();
        index_.emplace(stored.text, &stored);
    }

    [[nodiscard]] std::size_t size() const noexcept { return candidates_.size(); }

    [[nodiscard]] bool contains(const std::string_view text) const {
        return index_.contains(text);
    }

    [[nodiscard]] std::vector<Candidate> take() {
        std::vector<Candidate> output;
        output.reserve(candidates_.size());
        for (auto& candidate : candidates_)
            output.push_back(std::move(candidate));
        index_.clear();
        candidates_.clear();
        return output;
    }

private:
    std::deque<Candidate> candidates_;
    std::unordered_map<std::string_view, Candidate*> index_;
};

bool score_less(const Candidate& left, const Candidate& right) {
    if (left.user_preferred() != right.user_preferred())
        return left.user_preferred();
    if (left.score != right.score) return left.score > right.score;
    if (left.match_kind != right.match_kind) return left.match_kind < right.match_kind;
    if (left.syllables.size() != right.syllables.size())
        return left.syllables.size() < right.syllables.size();
    return left.text < right.text;
}

std::size_t utf8_character_count(const std::string_view text) {
    return static_cast<std::size_t>(std::count_if(
        text.begin(), text.end(), [](const unsigned char byte) {
            return (byte & 0xc0U) != 0x80U;
        }));
}

std::vector<std::size_t> utf8_boundaries(const std::string_view text) {
    std::vector<std::size_t> result{0};
    for (std::size_t offset = 1; offset < text.size(); ++offset) {
        if ((static_cast<unsigned char>(text[offset]) & 0xc0U) != 0x80U)
            result.push_back(offset);
    }
    result.push_back(text.size());
    return result;
}

std::size_t utf8_difference_count(const std::string_view left,
                                  const std::string_view right) {
    const auto character_bytes = [](const unsigned char lead) {
        if ((lead & 0x80U) == 0) return std::size_t{1};
        if ((lead & 0xe0U) == 0xc0U) return std::size_t{2};
        if ((lead & 0xf0U) == 0xe0U) return std::size_t{3};
        return std::size_t{4};
    };
    std::size_t left_offset = 0;
    std::size_t right_offset = 0;
    std::size_t differences = 0;
    while (left_offset < left.size() && right_offset < right.size()) {
        const auto left_size = character_bytes(
            static_cast<unsigned char>(left[left_offset]));
        const auto right_size = character_bytes(
            static_cast<unsigned char>(right[right_offset]));
        if (left.substr(left_offset, left_size) !=
            right.substr(right_offset, right_size))
            ++differences;
        left_offset += left_size;
        right_offset += right_size;
    }
    differences += utf8_character_count(left.substr(left_offset));
    differences += utf8_character_count(right.substr(right_offset));
    return differences;
}

std::string_view utf8_first_character(const std::string_view text) {
    if (text.empty()) return {};
    std::size_t end = 1;
    while (end < text.size() &&
           (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U)
        ++end;
    return text.substr(0, end);
}

void prioritize_two_character_words(std::vector<Candidate>& candidates) {
    std::vector<std::size_t> positions;
    std::vector<Candidate> two_character;
    std::vector<Candidate> single_character;
    const bool preserve_leading_whole_input = !candidates.empty() &&
        utf8_character_count(candidates.front().text) == 2 &&
        std::all_of(candidates.begin() + 1, candidates.end(),
                    [&candidates](const Candidate& candidate) {
                        return candidate.consumed_input_bytes <=
                               candidates.front().consumed_input_bytes;
                    });
    const std::size_t begin = preserve_leading_whole_input ? 1 : 0;
    for (std::size_t index = begin; index < candidates.size(); ++index) {
        const auto characters = utf8_character_count(candidates[index].text);
        if (characters != 1 && characters != 2) continue;
        positions.push_back(index);
    }
    const auto two_count = static_cast<std::size_t>(std::count_if(
        positions.begin(), positions.end(), [&candidates](const std::size_t index) {
            return utf8_character_count(candidates[index].text) == 2;
        }));
    if (two_count == 0 || two_count == positions.size()) return;
    two_character.reserve(two_count);
    single_character.reserve(positions.size() - two_count);
    for (const auto index : positions) {
        if (utf8_character_count(candidates[index].text) == 2)
            two_character.push_back(std::move(candidates[index]));
        else
            single_character.push_back(std::move(candidates[index]));
    }
    std::sort(two_character.begin(), two_character.end(), score_less);
    std::sort(single_character.begin(), single_character.end(), score_less);

    constexpr std::int64_t kPreferredTwoCharacterMinimumScore = 5'000;
    constexpr std::size_t kMaximumPreferredTwoCharacterWords = 10;
    std::size_t preferred = 0;
    while (preferred < two_character.size() &&
           preferred < kMaximumPreferredTwoCharacterWords &&
           two_character[preferred].score >= kPreferredTwoCharacterMinimumScore)
        ++preferred;

    std::vector<Candidate> reordered;
    reordered.reserve(positions.size());
    for (std::size_t index = 0; index < preferred; ++index)
        reordered.push_back(std::move(two_character[index]));
    for (auto& candidate : single_character)
        reordered.push_back(std::move(candidate));
    for (std::size_t index = preferred; index < two_character.size(); ++index)
        reordered.push_back(std::move(two_character[index]));
    for (std::size_t index = 0; index < positions.size(); ++index)
        candidates[positions[index]] = std::move(reordered[index]);
}

void promote_alternative_exact_segmentation(std::vector<Candidate>& candidates,
                                            const std::size_t full_input_bytes) {
    if (candidates.size() <= 2 ||
        candidates.front().match_kind != InputMatchKind::exact) return;
    const auto preferred_segments = candidates.front().source_segments;
    // A composed fallback and a whole dictionary word use different scoring
    // scales: the former pays a segment transition penalty while the latter
    // does not.  Comparing their totals with a small relative margin buries a
    // strong alternative boundary such as kuan'gao behind every kuang'ao word.
    // Require a useful absolute composition score instead; only one best
    // alternative segmentation is promoted, so weak Cartesian products still
    // remain outside the early candidate slots.
    constexpr std::int64_t kPrimaryCompositionMinimumScore = 12'000;
    const auto alternative = std::find_if(
        candidates.begin() + 1, candidates.end(), [&](const Candidate& candidate) {
            if (candidate.match_kind != InputMatchKind::exact ||
                candidate.consumed_input_bytes != full_input_bytes ||
                candidate.source_segments == preferred_segments) return false;
            const bool dictionary_word = candidate.segment_count == 1 &&
                candidate.score >= kHighConfidenceAlternativeScore &&
                candidate.score + kAlternativeSegmentationPromotionMargin >=
                    candidates.front().score;
            const bool primary_character_composition =
                candidate.segment_count == candidate.syllables.size() &&
                utf8_character_count(candidate.text) == candidate.syllables.size() &&
                candidate.score >= kPrimaryCompositionMinimumScore;
            return dictionary_word || primary_character_composition;
        });
    const auto destination = candidates.begin() +
        static_cast<std::ptrdiff_t>(std::min<std::size_t>(2, candidates.size() - 1));
    if (alternative != candidates.end() && alternative > destination)
        std::rotate(destination, alternative, alternative + 1);
}

void promote_full_candidate_heads(const std::vector<Candidate>& sentences,
                                  const std::vector<Candidate>& dictionary,
                                  const std::size_t full_input_bytes,
                                  std::vector<Candidate>& single_characters) {
    if (single_characters.size() < 2) return;
    std::vector<std::string> preferred;
    preferred.reserve(2);
    const auto collect = [&](const std::vector<Candidate>& source) {
        for (const auto& candidate : source) {
            if (preferred.size() == 2) break;
            if (candidate.consumed_input_bytes != full_input_bytes) continue;
            const auto head = std::string(utf8_first_character(candidate.text));
            if (head.empty() || std::find(preferred.begin(), preferred.end(), head) !=
                                    preferred.end()) continue;
            preferred.push_back(head);
        }
    };
    collect(sentences);
    collect(dictionary);
    if (preferred.empty()) return;
    std::vector<Candidate> promoted;
    promoted.reserve(single_characters.size());
    std::vector<bool> used(single_characters.size());
    // Explicit source-bound learning outranks a sentence/dictionary head hint.
    // Keep its score order; the structural hint only reorders the remainder.
    for (std::size_t index = 0; index < single_characters.size(); ++index) {
        if (!single_characters[index].user_preferred()) continue;
        used[index] = true;
        promoted.push_back(std::move(single_characters[index]));
    }
    for (const auto& head : preferred) {
        const auto found = std::find_if(
            single_characters.begin(), single_characters.end(),
            [&](const Candidate& candidate) { return candidate.text == head; });
        if (found == single_characters.end()) continue;
        const auto index = static_cast<std::size_t>(found - single_characters.begin());
        if (used[index]) continue;
        used[index] = true;
        promoted.push_back(std::move(*found));
    }
    for (std::size_t index = 0; index < single_characters.size(); ++index)
        if (!used[index]) promoted.push_back(std::move(single_characters[index]));
    single_characters = std::move(promoted);
}

void limit_two_syllable_full_candidates(std::vector<Candidate>& candidates) {
    const auto is_composed = [](const Candidate& candidate) {
        return candidate.syllables.size() == 2 && candidate.segment_count > 1;
    };
    const bool has_dictionary_word = std::any_of(
        candidates.begin(), candidates.end(), [](const Candidate& candidate) {
            return candidate.syllables.size() == 2 && candidate.segment_count == 1;
        });
    constexpr std::size_t kMaximumTwoSyllableDictionaryWords = 2;
    std::size_t dictionary_words_kept = 0;
    bool fallback_kept = false;
    candidates.erase(std::remove_if(
        candidates.begin(), candidates.end(), [&](const Candidate& candidate) {
            if (candidate.syllables.size() == 2 && candidate.segment_count == 1) {
                if (dictionary_words_kept >= kMaximumTwoSyllableDictionaryWords)
                    return true;
                ++dictionary_words_kept;
                return false;
            }
            if (!is_composed(candidate)) return false;
            if (has_dictionary_word || fallback_kept) return true;
            fallback_kept = true;
            return false;
        }), candidates.end());
}

// Whole-input abbreviation words can fill the entire bounded pool before a
// real leading word is reached. Preserve a small partial-commit source inside
// that same quota, rather than adding extra candidates after quota enforcement.
void retain_initial_prefix_words(std::vector<Candidate>& candidates,
                                 const std::size_t full_input_bytes,
                                 const std::size_t page_size,
                                 const std::size_t leading_slots) {
    if (page_size == 0) return;
    const auto count = std::min<std::size_t>(2, page_size / 2);
    auto destination = candidates.begin() + static_cast<std::ptrdiff_t>(
        std::min(leading_slots, candidates.size()));
    for (std::size_t kept = 0; kept < count; ++kept) {
        const auto found = std::find_if(destination, candidates.end(),
            [full_input_bytes](const Candidate& candidate) {
                return !candidate.model_only && candidate.segment_count == 1 &&
                    candidate.consumed_input_bytes > 0 &&
                    candidate.consumed_input_bytes < full_input_bytes &&
                    candidate.syllables.size() >= 2 &&
                    utf8_character_count(candidate.text) >= 2;
            });
        if (found == candidates.end()) break;
        std::rotate(destination, found, found + 1);
        ++destination;
    }
}

std::vector<ParsePath> dictionary_boundary_paths(const ParseResult& parsed,
    RequestLexiconCache& cache, const std::function<bool()>& cancelled) {
    std::vector<ParsePath> result;
    if (!parsed.phonetic_assistance || parsed.normalized_input.size() > 32 ||
        parsed.normalized_input.find('\'') != std::string::npos) return result;
    const auto preferred = std::find_if(parsed.paths.begin(), parsed.paths.end(), [](const auto& path) {
        return path.match_kind == InputMatchKind::exact;
    });
    if (preferred == parsed.paths.end() || preferred->syllables.size() < 3) return result;
    for (std::size_t index = 0; index < preferred->syllables.size(); ++index) {
        if ((cancelled && cancelled()) || result.size() == 2) break;
        const auto& syllable = preferred->syllables[index];
        if (syllable.text.size() < 3 || !syllable.complete ||
            std::string_view(parsed.normalized_input).substr(syllable.begin, syllable.end - syllable.begin) != syllable.text) continue;
        const auto local = FullPinyinSchema{}.parse(syllable.text, 8, false, nullptr, cancelled);
        for (const auto& split : local.paths) {
            if (split.match_kind != InputMatchKind::exact || split.syllables.size() != 2 ||
                split.syllables.back().text.size() < 2 ||
                std::string_view("aeo").find(split.syllables.back().text.front()) == std::string_view::npos) continue;
            auto alternative = *preferred;
            alternative.syllables.erase(alternative.syllables.begin() + static_cast<std::ptrdiff_t>(index));
            auto parts = split.syllables;
            for (auto& part : parts) { part.begin += syllable.begin; part.end += syllable.begin; }
            alternative.syllables.insert(alternative.syllables.begin() + static_cast<std::ptrdiff_t>(index), parts.begin(), parts.end());
            if (std::any_of(parsed.paths.begin(), parsed.paths.end(), [&](const auto& path) {
                return path.syllables == alternative.syllables;
            }) || std::any_of(result.begin(), result.end(), [&](const auto& path) {
                return path.syllables == alternative.syllables;
            })) continue;
            // Only complete chains of real multi-character words may recover
            // an extra vowel boundary. No one-character filler or extra Beam
            // enumeration is used to justify a speculative split.
            std::vector<bool> covered(alternative.syllables.size() + 1, false);
            covered[0] = true;
            for (std::size_t begin = 0; begin < alternative.syllables.size(); ++begin) {
                if (!covered[begin]) continue;
                if (cancelled && cancelled()) return {};
                std::vector<std::string_view> reading;
                for (std::size_t end = begin + 1; end <= alternative.syllables.size() && end - begin <= 4; ++end) {
                    reading.push_back(alternative.syllables[end - 1].text);
                    if (reading.size() >= 2 && cache.maximum(reading) != 0) covered[end] = true;
                }
            }
            if (covered.back()) result.push_back(std::move(alternative));
            if (result.size() == 2) break;
        }
    }
    return result;
}

// A syllabic consonant can also be an initial inside a mixed-pinyin word.
// Recover only dictionary-backed local readings, keeping every other source
// boundary intact. Never enumerate independent syllable completions.
std::vector<ParsePath> dictionary_initial_paths(const ParseResult& parsed,
    const Lexicon& lexicon, const std::function<bool()>& cancelled) {
    std::vector<ParsePath> result;
    if (!parsed.phonetic_assistance) return result;
    const auto exact = std::find_if(parsed.paths.begin(), parsed.paths.end(), [](const auto& path) {
        return path.match_kind == InputMatchKind::exact;
    });
    std::optional<ParsePath> mixed_anchor;
    if (exact == parsed.paths.end() && parsed.normalized_input.size() <= 18) {
        // A leading abbreviation does not always have an exact parser path
        // to anchor dictionary recovery. Recover the typed spans from a
        // no-edit path with a fully typed tail, discarding the parser's
        // arbitrary early initial completions (including syllabic m/n).
        for (const auto& source : parsed.paths) {
            if (source.match_kind != InputMatchKind::abbreviated_completion ||
                source.edit_count != 0 || source.syllables.size() < 3 || source.syllables.size() > 6) continue;
            const auto raw = source_segments(parsed, source);
            if (raw.size() != source.syllables.size() || raw.back().size() < 2 ||
                raw.back() != source.syllables.back().text ||
                !source.syllables.back().complete) continue;
            auto candidate = source;
            bool leading_initial = false, valid = true;
            for (std::size_t i = 0; i < raw.size(); ++i) {
                if (raw[i].empty() || raw[i].find('\'') != std::string::npos) { valid = false; break; }
                const bool initial = raw[i].size() == 1 &&
                    std::string_view("bcdfghjklmnpqrstvwxyz").find(raw[i].front()) != std::string_view::npos;
                leading_initial |= initial;
                auto& syllable = candidate.syllables[i];
                syllable.complete = !initial && syllable.complete && syllable.text == raw[i];
                syllable.text = raw[i];
            }
            if (valid && leading_initial) { mixed_anchor = std::move(candidate); break; }
        }
    }
    const auto* anchor = exact != parsed.paths.end() ? &*exact : mixed_anchor ? &*mixed_anchor : nullptr;
    if (!anchor) return result;
    const auto ambiguous = [](const Syllable& s) {
        return s.complete && s.text.size() == 1 && std::string_view("bcdfghjklmnpqrstvwxyz").find(s.text[0]) != std::string_view::npos;
    };
    // Reuse each local lookup across a bounded set of word-backed states.
    // Recovering one initial must not require all other initials to be complete.
    std::unordered_map<std::size_t, std::vector<AbbreviatedLexiconTextMatch>> matches;
    std::vector<ParsePath> pending{*anchor};
    // A typed tail such as hu is both a complete syllable and a prefix of
    // hua. Preserve its exact interpretation while allowing the same
    // dictionary-backed recovery to cooperate with parser tail completions.
    if (!anchor->syllables.empty() && anchor->syllables.back().complete &&
        std::any_of(parsed.paths.begin(), parsed.paths.end(), [&](const auto& path) {
            return path.match_kind == InputMatchKind::incomplete_completion &&
                path.syllables.size() == anchor->syllables.size() &&
                std::equal(path.syllables.begin(), path.syllables.end() - 1, anchor->syllables.begin()) &&
                path.syllables.back().begin == anchor->syllables.back().begin &&
                path.syllables.back().end == anchor->syllables.back().end &&
                path.syllables.back().text != anchor->syllables.back().text;
        })) {
        auto unfinished_tail = *anchor;
        unfinished_tail.syllables.back().complete = false;
        pending.push_back(std::move(unfinished_tail));
    }
    for (std::size_t round = 0; round <= anchor->syllables.size() && !pending.empty(); ++round) {
        std::vector<ParsePath> next;
        for (const auto& state : pending) {
            const auto unresolved = std::find_if(state.syllables.begin(), state.syllables.end(), [&](const auto& s) {
                return !s.complete || ambiguous(s);
            });
            if (unresolved == state.syllables.end()) {
                if (state.match_kind == InputMatchKind::abbreviated_completion &&
                    std::find(result.begin(), result.end(), state) == result.end()) result.push_back(state);
                if (result.size() == 16) return result;
                continue;
            }
            const auto position = static_cast<std::size_t>(unresolved - state.syllables.begin());
            for (auto begin = position > 3 ? position - 3 : 0; begin <= position; ++begin) {
                for (auto end = std::max(begin + 2, position + 1);
                     end <= state.syllables.size() && end - begin <= 4; ++end) {
                    if (cancelled && cancelled()) return {};
                    std::string input;
                    for (auto i = begin; i < end; ++i) {
                        const auto& syllable = state.syllables[i];
                        input.append(std::string_view(parsed.normalized_input).substr(
                            syllable.begin, syllable.end - syllable.begin));
                    }
                    const auto key = begin * (state.syllables.size() + 1) + end;
                    auto found = matches.find(key);
                    if (found == matches.end()) {
                        if (matches.size() == 16) continue;
                        found = matches.emplace(key, lexicon.lookup_mixed_abbreviation_texts(input, 32)).first;
                    }
                    for (const auto& match : found->second) {
                        if (cancelled && cancelled()) return {};
                        if (match.syllables.size() != end - begin || match.source_segments.size() != end - begin ||
                            utf8_character_count(match.text) != end - begin) continue;
                        // Every transition resolves the selected site, so state
                        // expansion is acyclic even for legal nasal interjections.
                        if (unresolved->complete && match.syllables[position - begin] == unresolved->text) continue;
                        auto path = state;
                        bool fits = true;
                        for (auto i = begin; i < end; ++i) {
                            const auto& original = state.syllables[i];
                            const auto raw = std::string_view(parsed.normalized_input).substr(original.begin, original.end - original.begin);
                            const auto j = i - begin;
                            if (raw != match.source_segments[j] ||
                                (original.complete && !ambiguous(original) && match.syllables[j] != original.text) ||
                                !std::string_view(match.syllables[j]).starts_with(raw)) { fits = false; break; }
                            path.syllables[i].text = match.syllables[j];
                            path.syllables[i].complete = true;
                        }
                        if (!fits) continue;
                        path.match_kind = InputMatchKind::abbreviated_completion;
                        path.completion_characters = 0;
                        for (const auto& s : path.syllables)
                            path.completion_characters += static_cast<std::uint32_t>(s.text.size() - (s.end - s.begin));
                        if (next.size() < 16 && std::find(next.begin(), next.end(), path) == next.end()) next.push_back(std::move(path));
                    }
                }
            }
        }
        pending = std::move(next);
    }
    return result;
}

// Recover [abbreviated verb] + [typed complement?] + [typed nominal modifier?]
// + [typed object] only when the active dictionary independently attests V, O and VO.
// Probing VO directly avoids both the Cartesian parser's initial cap and
// preferring a more frequent but unrelated verb from the same initials.
std::optional<Candidate> abbreviated_object_bridge(const ParseResult& parsed,
    const Lexicon& lexicon, RequestLexiconCache& cache, const std::function<bool()>& cancelled) {
    using syntax_collocations::Role;
    using syntax_collocations::has;
    using syntax_collocations::atomic_role;
    const std::string_view input = parsed.normalized_input;
    constexpr std::string_view initials = "bcdfghjklmnpqrstvwxyz";
    if (input.size() < 8 || input.size() > 40 || input.back() == '\'') return {};

    struct Complement { std::string_view first, second, text; };
    // Productive grammatical markers, not a table of input/output phrases.
    constexpr std::array complements{Complement{"yi", "xia", "一下"},
        Complement{"le", {}, "了"}, Complement{"guo", {}, "过"}, Complement{"zhe", {}, "着"}};
    const auto consume = [input](std::size_t& offset, const std::string_view token) {
        if (!input.substr(offset).starts_with(token)) return false;
        offset += token.size();
        if (offset < input.size() && input[offset] == '\'') ++offset;
        return true;
    };
    const auto frequency = [&cache](std::span<const std::string_view> reading, std::string_view text) {
        const auto& entries = cache.lookup(reading);
        const auto entry = std::find_if(entries.begin(), entries.end(),
            [&](const auto& value) { return value.text == text; });
        return entry == entries.end() ? 0U : entry->frequency;
    };
    struct Modifier {
        std::string text;
        std::vector<Syllable> syllables;
        std::size_t tail_begin{};
        std::uint32_t frequency{};
    };
    const auto is_possessor = [](const std::string_view text) {
        const auto role = atomic_role(text);
        if (has(role, Role::nominal) && !has(role, Role::verb)) return true;
        // A dictionary plural (e.g. 你们) can inherit the noun's role even
        // if the compact POS corpus only contains its singular form.
        return role == Role::none && text.size() > 3 && text.ends_with("们") &&
            has(atomic_role(text.substr(0, text.size() - 3)), Role::nominal);
    };

    std::optional<Candidate> best;
    std::int64_t best_evidence = std::numeric_limits<std::int64_t>::min();
    ParsePath prefix;
    prefix.match_kind = InputMatchKind::abbreviated_completion;
    std::string probe;
    std::size_t offset = 0;
    for (std::size_t head = 1; head <= 3 && offset < input.size() &&
            initials.find(input[offset]) != std::string_view::npos; ++head) {
        const auto begin = offset++;
        prefix.syllables.push_back({std::string(input.substr(begin, 1)), begin, offset, false});
        probe += input[begin];
        if (offset < input.size() && input[offset] == '\'') ++offset;
        if (head < 2 || input.size() - offset < 6) continue;
        if (std::any_of(parsed.paths.begin(), parsed.paths.end(), [](const auto& path) {
                return path.match_kind == InputMatchKind::exact && std::all_of(path.syllables.begin(),
                    path.syllables.end(), [](const auto& syllable) { return syllable.complete; });
            })) return {};
        if (cancelled && cancelled()) return {};
        std::vector<Modifier> verb_modifiers;
        for (const auto& complement : complements) {
            auto tail_begin = offset;
            if (!consume(tail_begin, complement.first)) continue;
            const auto second_begin = tail_begin;
            if (!complement.second.empty() && !consume(tail_begin, complement.second)) continue;
            if (input.size() - tail_begin < 4) continue;
            const std::array marker_reading{complement.first, complement.second};
            const auto marker_length = complement.second.empty() ? 1U : 2U;
            const auto marker_frequency = frequency(std::span(marker_reading).first(marker_length), complement.text);
            if (marker_frequency == 0) continue;
            Modifier modifier{std::string(complement.text),
                {{std::string(complement.first), offset, offset + complement.first.size(), true}}, tail_begin, marker_frequency};
            if (marker_length == 2) modifier.syllables.push_back({std::string(complement.second), second_begin,
                second_begin + complement.second.size(), true});
            verb_modifiers.push_back(std::move(modifier));
        }
        auto modifiers = verb_modifiers;
        if (input.size() - offset >= 8) {
            // Read only fully typed suffixes, independently of the bounded
            // initial-expansion beam. The existing POS data also recognizes
            // compound numeral/classifier chunks such as 两张 and 这份.
            const auto typed = FullPinyinSchema{}.parse_spelling(input.substr(offset), 4, cancelled);
            const auto collect_nominal_modifiers = [&](const std::span<const Syllable> tail,
                    const Modifier* verb_modifier, std::vector<std::array<std::string_view, 4>>& checked) {
                for (std::size_t length = 2; length <= 4 && length + 2 <= tail.size(); ++length) {
                    const bool has_link = tail[length - 1].text == "de";
                    if (length > 3 && !has_link) continue;
                    const auto syllables = tail.first(length);
                    if (std::any_of(syllables.begin(), syllables.end(), [](const auto& syllable) { return !syllable.complete; })) break;
                    std::array<std::string_view, 4> reading{};
                    for (std::size_t i = 0; i < length; ++i) reading[i] = syllables[i].text;
                    if (std::find(checked.begin(), checked.end(), reading) != checked.end()) continue;
                    checked.push_back(reading);
                    const auto tail_begin = offset + tail[length].begin;
                    if (input.size() - tail_begin < 4) continue;
                    Modifier modifier{{}, {}, tail_begin, 0};
                    const auto consider = [&](const std::string_view text, const std::uint32_t weight) {
                        if (weight > modifier.frequency || (weight != 0 && weight == modifier.frequency && text < modifier.text)) {
                            modifier.text = text;
                            modifier.frequency = weight;
                        }
                    };
                    const auto full_reading = std::span(reading).first(length);
                    if (length <= 3) {
                        for (const auto& entry : cache.lookup(full_reading)) {
                            if (entry.text.size() != 3 * length || utf8_character_count(entry.text) != length) continue;
                            // Allow a packed demonstrative/quantity/classifier
                            // such as 那几个 only if each atom is a quantity.
                            const bool stacked = length == 3 && has(atomic_role(entry.text.substr(0, 3)), Role::quantity) &&
                                has(atomic_role(entry.text.substr(3, 3)), Role::quantity) &&
                                has(atomic_role(entry.text.substr(6, 3)), Role::quantity);
                            // 一些/不少 have an adjectival POS annotation but
                            // function as prenominal quantifiers here.
                            if (stacked || has(syntax_collocations::classify(entry.text), Role::quantity) ||
                                entry.text == "一些" || entry.text == "不少") consider(entry.text, entry.frequency);
                        }
                    }
                    if (has_link && frequency(full_reading.last(1), "的") > 0) {
                        // The explicit linker allows a lexicon-backed owner
                        // and noun to remain separate. The dictionary needn't
                        // contain every inflected surface phrase X 的.
                        auto owners = cache.lookup(full_reading.first(length - 1));
                        std::erase_if(owners, [&](const auto& entry) {
                            return entry.text.size() != 3 * (length - 1) ||
                                utf8_character_count(entry.text) != length - 1 || !is_possessor(entry.text);
                        });
                        retain_frequent_entries(owners, 6);
                        for (const auto& owner : owners) {
                            const auto surface = std::string(owner.text) + "的";
                            const auto packed = frequency(full_reading, surface);
                            // Missing packed rows remain competitive, but 的
                            // itself must not donate its very high unigram weight.
                            const auto fallback = owner.frequency > 0 ? std::max(1U, owner.frequency / 8) : 0U;
                            consider(surface, std::max(packed, fallback));
                        }
                    }
                    if (modifier.frequency == 0) continue;
                    if (verb_modifier) {
                        // A verb complement and one contiguous noun modifier
                        // can coexist. Keep a single nominal frequency: a
                        // frequent aspect particle is not a new lexical vote.
                        modifier.text.insert(0, verb_modifier->text);
                        modifier.syllables = verb_modifier->syllables;
                    }
                    for (const auto& syllable : syllables) modifier.syllables.push_back(
                        {syllable.text, offset + syllable.begin, offset + syllable.end, true});
                    modifiers.push_back(std::move(modifier));
                }
            };
            std::vector<std::vector<std::array<std::string_view, 4>>> checked(verb_modifiers.size() + 1);
            for (const auto& path : typed.paths) {
                if (cancelled && cancelled()) return {};
                if (path.match_kind != InputMatchKind::exact) continue;
                const std::span<const Syllable> syllables(path.syllables);
                collect_nominal_modifiers(syllables, nullptr, checked.front());
                for (std::size_t index = 0; index < verb_modifiers.size(); ++index) {
                    const auto& verb_modifier = verb_modifiers[index];
                    const auto used = verb_modifier.syllables.size();
                    if (used + 4 > syllables.size() || offset + syllables[used].begin != verb_modifier.tail_begin ||
                        !std::equal(verb_modifier.syllables.begin(), verb_modifier.syllables.end(), syllables.begin(),
                            [offset](const auto& absolute, const auto& relative) {
                                return relative.complete && relative.text == absolute.text &&
                                    offset + relative.begin == absolute.begin && offset + relative.end == absolute.end;
                            })) continue;
                    collect_nominal_modifiers(syllables.subspan(used), &verb_modifier, checked[index + 1]);
                }
            }
        }
        // A split can have multiple surface homophones, but each is backed
        // by the same outer V–O lookup. All search limits stay local.
        std::unordered_map<std::size_t, std::vector<AbbreviatedLexiconTextMatch>> outer_matches;
        for (const auto& modifier : modifiers) {
            const auto tail_begin = modifier.tail_begin;
            const auto marker_length = modifier.syllables.size();
            auto found = outer_matches.find(tail_begin);
            if (found == outer_matches.end()) {
                std::string outer = probe;
                for (const auto byte : input.substr(tail_begin)) if (byte != '\'') outer += byte;
                found = outer_matches.emplace(tail_begin, lexicon.lookup_mixed_abbreviation_texts(outer, 32)).first;
            }
            for (const auto& match : found->second) {
                if (cancelled && cancelled()) return {};
                const auto count = match.syllables.size();
                if (count < head + 2 || count > head + 4 || match.source_segments.size() != count ||
                    match.text.size() != count * 3 || utf8_character_count(match.text) != count) continue;
                if (!std::equal(match.source_segments.begin(), match.source_segments.begin() + head,
                        prefix.syllables.begin(), [](const auto& src, const auto& syllable) { return src == syllable.text; })) continue;
                // The dictionary supplies the exact object reading. Verify
                // every typed byte and manual separator without re-parsing it.
                auto cursor = tail_begin;
                std::vector<Syllable> object;
                for (auto i = head; i < count; ++i) {
                    const auto syllable = match.syllables[i];
                    const auto object_begin = cursor;
                    if (syllable != match.source_segments[i] || !consume(cursor, syllable)) break;
                    object.push_back({std::string(syllable), object_begin, object_begin + syllable.size(), true});
                }
                if (object.size() != count - head || cursor != input.size()) continue;
                const auto verb = match.text.substr(0, head * 3);
                const auto noun = match.text.substr(head * 3);
                const auto verb_role = atomic_role(verb), noun_role = atomic_role(noun);
                // The small POS corpus is incomplete. Allow an untagged
                // predicate only with an identified noun and a dictionary VO.
                if ((!has(verb_role, Role::verb) && !(verb_role == Role::none && has(noun_role, Role::nominal))) ||
                    (noun_role != Role::none && !has(noun_role, Role::nominal))) continue;
                const auto reading = std::span<const std::string_view>(match.syllables);
                const auto verb_frequency = frequency(reading.first(head), verb);
                const auto noun_frequency = frequency(reading.subspan(head), noun);
                if (verb_frequency == 0 || noun_frequency == 0) continue;
                auto path = prefix;
                for (std::size_t i = 0; i < head; ++i) {
                    path.syllables[i].text = match.syllables[i];
                    path.syllables[i].complete = true;
                    path.completion_characters += static_cast<std::uint32_t>(match.syllables[i].size() - 1);
                }
                path.syllables.insert(path.syllables.end(), modifier.syllables.begin(), modifier.syllables.end());
                path.syllables.insert(path.syllables.end(), object.begin(), object.end());
                std::vector<std::string> syllables;
                for (const auto& syllable : path.syllables) syllables.push_back(syllable.text);
                constexpr std::int64_t kAttestedBoundaryBonus = 4'500;
                const auto score = candidate_unigram_score(verb_frequency) + candidate_unigram_score(noun_frequency) +
                    candidate_unigram_score(modifier.frequency) - 2 * kAdditionalSegmentPenalty -
                    candidate_input_match_penalty(path) + source_initial_bonus(parsed, path) + kAttestedBoundaryBonus;
                Candidate candidate{std::string(verb) + modifier.text + std::string(noun),
                    std::move(syllables), score, path.match_kind, source_segments(parsed, path), input.size(), 3};
                candidate.segment_lengths = {head, marker_length, count - head};
                const auto evidence = score + candidate_unigram_score(match.frequency) / 2;
                if (!best || evidence > best_evidence || (evidence == best_evidence && score_less(candidate, *best))) {
                    best = std::move(candidate);
                    best_evidence = evidence;
                }
            }
        }
    }
    return best;
}

// Grammar role vocabulary, independent of any specific input or prefix.
// A prefix earns this alternative only if the active lexicon attests the
// same word in a sentence-final particle frame. A carrier syllable alone
// is not enough to generate e.g. a catalog of unrelated noun + particle pairs.
std::optional<Candidate> mixed_particle_alternative(
    const ParseResult& parsed, std::span<const ParsePath> recovered, RequestLexiconCache& cache,
    const std::function<bool()>& cancelled) {
    struct Particle { std::string_view reading, text; bool frame; };
    constexpr std::array particles{
        Particle{"ne", "呢", true}, Particle{"ma", "吗", true}, Particle{"ba", "吧", true},
        Particle{"a", "啊", true}, Particle{"ya", "呀", true}, Particle{"la", "啦", true},
        Particle{"o", "哦", false}, Particle{"ma", "嘛", false}, Particle{"li", "哩", false},
        Particle{"lie", "咧", false}, Particle{"lei", "嘞", false}
    };
    std::optional<Candidate> best;
    for (const auto& path : recovered) {
        if (cancelled && cancelled()) return {};
        const auto count = path.syllables.size();
        if (count < 3 || count > 5 || path.syllables.back().end != parsed.normalized_input.size()) continue;
        auto raw = source_segments(parsed, path);
        if (raw.size() != count || raw.back() != path.syllables.back().text ||
            std::none_of(particles.begin(), particles.end(),
                [&](const auto& p) { return p.reading == raw.back(); })) continue;
        std::vector<std::string_view> reading;
        for (const auto& syllable : path.syllables) reading.push_back(syllable.text);
        const auto head_reading = std::span<const std::string_view>(reading).first(count - 1);
        const auto tail_reading = std::span<const std::string_view>(reading).last(1);
        auto heads = cache.lookup(head_reading);
        retain_frequent_entries(heads, 2);
        for (const auto& head : heads) {
            if (utf8_character_count(head.text) != count - 1) continue;
            auto probe = reading;
            const auto supported = std::any_of(particles.begin(), particles.end(), [&](const auto& particle) {
                if (!particle.frame) return false;
                probe.back() = particle.reading;
                return cache.phrase_score(probe, std::string(head.text) + std::string(particle.text)).has_value();
            });
            if (!supported) continue;
            for (const auto& ending : cache.lookup(tail_reading)) {
                if (std::none_of(particles.begin(), particles.end(), [&](const auto& particle) {
                    return particle.reading == raw.back() && particle.text == ending.text;
                })) continue;
                const auto score = candidate_unigram_score(head.frequency) + candidate_unigram_score(ending.frequency) -
                    kAdditionalSegmentPenalty - candidate_input_match_penalty(path) + source_initial_bonus(parsed, path);
                Candidate candidate{std::string(head.text) + std::string(ending.text), own_syllables(reading),
                    score, path.match_kind, raw, parsed.normalized_input.size(), 2};
                candidate.segment_lengths = {count - 1, 1};
                if (!best || score_less(candidate, *best)) best = std::move(candidate);
            }
        }
    }
    return best;
}

// Keep one exact reading backed by a common bound head and intact words.
// Corpus frequency alone undervalues the independent head, while a dictionary
// homophone spanning it can prevent the composition from reaching the UI.
std::optional<Candidate> bound_head_alternative(
    const ParseResult& parsed, const ParsePath& path, RequestLexiconCache& cache) {
    using namespace syntax_collocations;
    constexpr std::size_t kMaximumWordLength = 4;
    const auto count = path.syllables.size();
    if (count < 3 || count > 2 * kMaximumWordLength + 2 ||
        path.syllables.back().end != parsed.normalized_input.size()) return {};

    const auto& first = path.syllables.front().text;
    // This table describes grammar, not full inputs or expected phrases.
    // Restrict it to productive unambiguous frames rather than rescuing every
    // homophone followed by a common word.
    const bool negative = first == "wei";
    if (!negative && first != "yi") return {};
    const std::string_view head = negative ? "未" : "以";
    std::vector<std::string_view> reading;
    for (const auto& syllable : path.syllables) reading.push_back(syllable.text);
    const std::span<const std::string_view> span(reading);
    const auto& head_entries = cache.lookup(span.first(1));
    const auto head_entry = std::find_if(head_entries.begin(), head_entries.end(),
        [&](const auto& entry) { return entry.text == head; });
    if (head_entry == head_entries.end()) return {};
    const auto head_score = candidate_unigram_score(head_entry->frequency);

    const auto dominant_word = [&](std::size_t begin, std::size_t end, Role role)
        -> std::optional<LexiconTextEntry> {
        const auto length = end - begin;
        if (length < 2 || length > kMaximumWordLength) return {};
        const auto& entries = cache.lookup(span.subspan(begin, length));
        const auto best = std::max_element(entries.begin(), entries.end(),
            [](const auto& left, const auto& right) { return left.frequency < right.frequency; });
        if (best == entries.end() || best->frequency == 0 || best->text.size() != length * 3 ||
            utf8_character_count(best->text) != length) return {};
        const auto roles = atomic_role(best->text);
        if (!has(roles, role) || (role == Role::verb && has(roles, Role::nominal))) return {};
        return *best;
    };
    std::optional<Candidate> best;
    const auto consider = [&](const LexiconTextEntry& modifier, std::size_t modifier_length,
                              const std::optional<LexiconTextEntry>& object, std::size_t object_length,
                              const std::optional<std::int64_t> link = {}) {
        std::string text(head);
        text += modifier.text;
        auto score = head_score + candidate_unigram_score(modifier.frequency) - kAdditionalSegmentPenalty;
        std::vector<std::size_t> lengths{1, modifier_length};
        if (link) {
            text += "的";
            lengths.push_back(1);
            score += *link - kAdditionalSegmentPenalty;
        }
        if (object) {
            text += object->text;
            lengths.push_back(object_length);
            score += candidate_unigram_score(object->frequency) - kAdditionalSegmentPenalty;
        }
        if (best && score <= best->score) return;
        Candidate candidate{std::move(text), own_syllables(reading), score, InputMatchKind::exact,
            source_segments(parsed, path), parsed.normalized_input.size(), lengths.size()};
        candidate.segment_lengths = std::move(lengths);
        best = std::move(candidate);
    };
    // 未 + V, or 未 + V + O. 以 + Adj + (的) + N. Every content
    // word must be the dominant entry for its exact syllables in this lexicon.
    if (negative) {
        if (const auto verb = dominant_word(1, count, Role::verb))
            consider(*verb, count - 1, {}, 0);
    }
    for (std::size_t split = 3; split <= 1 + kMaximumWordLength && split + 2 <= count; ++split) {
        const auto modifier = dominant_word(1, split, negative ? Role::verb : Role::adjective);
        if (!modifier) continue;
        if (const auto object = dominant_word(split, count, Role::nominal))
            consider(*modifier, split - 1, object, count - split);
        if (negative || split + 3 > count || reading[split] != "de") continue;
        const auto& entries = cache.lookup(span.subspan(split, 1));
        const auto link = std::find_if(entries.begin(), entries.end(),
            [](const auto& entry) { return entry.text == "的"; });
        if (link == entries.end()) continue;
        const auto link_score = candidate_unigram_score(link->frequency);
        if (const auto object = dominant_word(split + 1, count, Role::nominal))
            consider(*modifier, split - 1, object, count - split - 1, link_score);
    }
    return best;
}

}  // namespace

std::vector<Candidate> CandidateGenerator::generate(const ParseResult& parsed,
                                                    const std::size_t limit,
                                                    const bool contextual_ranking,
                                                    const std::string_view language_context,
                                                    CandidateGenerationMetrics* const metrics,
                                                    const std::function<bool()>& cancelled,
                                                    const bool include_model_alternatives,
                                                    const std::size_t partition_page_size,
                                                    const bool user_completion_enabled,
                                                    const std::size_t user_completion_max_syllables,
                                                    const std::size_t incomplete_candidate_page_size,
                                                    const bool zero_lattice,
                                                    const bool syntax_collocation_enabled,
                                                    const RimeLmdg* const lmdg) const {
    if (!parsed.valid || limit == 0 || (cancelled && cancelled())) return {};
    // A normal first page needs only page_size + one look-ahead candidate.
    // Keeping a small quality margin avoids the former 32-result floor, which
    // expanded every beam to at least 128 states even when only five results
    // were visible.
    constexpr std::size_t kMinimumSearchLimit = 12;
    const auto search_limit = std::max(kMinimumSearchLimit, limit);
    const auto explicit_mappings = user_frequency_ != nullptr
        ? user_frequency_->lookup_explicit(parsed.normalized_input, search_limit) : std::vector<UserLexiconEntry>{};
    const auto explicit_candidate = [this, &parsed, contextual_ranking, language_context](const UserLexiconEntry& entry) {
        Candidate candidate{entry.text, {parsed.normalized_input},
            8'000 + candidate_unigram_score(entry.count), InputMatchKind::exact,
            {parsed.normalized_input}, parsed.normalized_input.size(), 1};
        if (user_frequency_ != nullptr) {
            candidate.score += user_frequency_->score(entry.text) +
                user_frequency_->contextual_score(parsed.normalized_input, entry.text);
            if (contextual_ranking && !language_context.empty())
                candidate.score += user_frequency_->language_context_score(language_context, parsed.normalized_input, entry.text);
            candidate.user_lexicon = user_frequency_->preferred(parsed.normalized_input, entry.text);
        }
        candidate.segment_lengths = {1};
        return candidate;
    };
    RequestLexiconCache lookup_cache(lexicon_, metrics);
    const auto reading_matches_text = [&lookup_cache, &cancelled, this](const ParsePath& path, std::string_view text) {
        const auto boundaries = utf8_boundaries(text);
        if (boundaries.size() != path.syllables.size() + 1) return false;
        std::vector<std::string_view> whole;
        for (const auto& syllable : path.syllables) whole.push_back(syllable.text);
        const auto& words = lookup_cache.lookup(whole);
        if (std::any_of(words.begin(), words.end(), [&](const auto& entry) { return entry.text == text; })) return true;
        std::vector<bool> matched(boundaries.size(), false);
        matched[0] = true;
        for (std::size_t begin = 0; begin < path.syllables.size(); ++begin) {
            if (cancelled && cancelled()) return false;
            if (!matched[begin]) continue;
            std::vector<std::string_view> reading;
            for (auto end = begin + 1; end <= path.syllables.size() &&
                 end - begin <= std::min<std::size_t>(4, lexicon_.maximum_reading_length()); ++end) {
                reading.push_back(path.syllables[end - 1].text);
                const auto expected = text.substr(boundaries[begin], boundaries[end] - boundaries[begin]);
                const auto& entries = lookup_cache.lookup(reading);
                if (std::any_of(entries.begin(), entries.end(), [&](const auto& entry) { return entry.text == expected; }))
                    matched[end] = true;
            }
        }
        return static_cast<bool>(matched.back());
    };
    const auto apply_learned_preference = [this, &parsed](Candidate& candidate) {
        if (user_frequency_ == nullptr || candidate.consumed_input_bytes == 0 ||
            candidate.consumed_input_bytes > parsed.normalized_input.size()) return;
        const auto source = std::string_view(parsed.normalized_input).substr(
            0, candidate.consumed_input_bytes);
        if (user_frequency_->preferred(source, candidate.text)) {
            candidate.user_lexicon = true;
            candidate.provisional_user_word = false;
        }
    };
    const bool phonetic_assistance = parsed.phonetic_assistance;
    // A correction-only parse is an isolated fallback source. Looking up
    // abbreviations from the raw typo here can overwrite a full corrected
    // character with a higher-scoring, one-letter prefix of the same text.
    const bool correction_only = !parsed.paths.empty() &&
        std::all_of(parsed.paths.begin(), parsed.paths.end(), [](const ParsePath& path) {
            return path.match_kind == InputMatchKind::corrected;
        });

    const auto related_user_candidates = [&]() -> std::vector<Candidate> {
        std::vector<Candidate> result;
        // Share one observed preference across validated syllable-prefix
        // spellings. This is not prediction: every output syllable must have
        // a source segment, even when trailing-syllable completion is disabled.
        if (user_frequency_ != nullptr && phonetic_assistance && !correction_only) {
            std::string lookup_input;
            for (const auto value : parsed.normalized_input) if (value != '\'') lookup_input += value;
            std::unordered_map<std::string, ParseResult> readings;
            const auto related = user_frequency_->lookup_related(lookup_input, std::max<std::size_t>(32, search_limit));
            for (const auto& entry : related) {
                if (cancelled && cancelled()) return {};
                auto [cached, inserted] = readings.try_emplace(entry.input);
                if (inserted) cached->second = FullPinyinSchema{}.parse(entry.input, 32, false);
                // Compact learning keys lose apostrophes. For a known word,
                // dictionary-backed pronunciation wins over another same-
                // length parse of that key; private unknown words keep the
                // source-aligned fallback rather than losing recall.
                const bool known_reading = std::any_of(cached->second.paths.begin(), cached->second.paths.end(),
                    [&](const auto& path) { return path.match_kind == InputMatchKind::exact &&
                        reading_matches_text(path, entry.text); });
                for (const auto& path : cached->second.paths) {
                    if (path.match_kind != InputMatchKind::exact ||
                        !user_word_matches_source_path(cached->second, path, entry.text) ||
                        (known_reading && !reading_matches_text(path, entry.text))) continue;
                    const auto segments = abbreviated_user_reading(path, parsed.normalized_input);
                    if (!segments) continue;
                    std::vector<std::string> syllables;
                    for (const auto& value : path.syllables) syllables.push_back(value.text);
                    // Transfer the observation's own score/time, never create
                    // a fresh alias observation or multiply its frequency.
                    auto score = (entry.preferred ? 12'000 : 0) + candidate_unigram_score(entry.count) +
                        user_frequency_->score(entry.text) + user_frequency_->contextual_score(entry.input, entry.text);
                    if (contextual_ranking && !language_context.empty())
                        score += user_frequency_->language_context_score(language_context, entry.input, entry.text);
                    const auto kind = std::string_view(entry.input).starts_with(lookup_input)
                        ? InputMatchKind::incomplete_completion : InputMatchKind::abbreviated_completion;
                    Candidate candidate{entry.text, std::move(syllables), score,
                        kind, *segments, parsed.normalized_input.size(), 1};
                    candidate.segment_lengths = {path.syllables.size()};
                    candidate.user_lexicon = true;
                    candidate.provisional_user_word = !entry.preferred;
                    result.push_back(std::move(candidate));
                    break;
                }
            }
        }

        return result;
    };

    // A lone consonant is a request for common characters across every valid
    // final, not for the first parser completion bucket (da, dai, dan, ...).
    // The lexicon's prebuilt initial index is globally frequency ordered, so
    // use it directly and retain only single-syllable, single-character
    // entries. This gives d -> 的/都/对/等/到/但... instead of allowing one
    // completion path to fill the whole result budget.
    constexpr std::string_view vowels = "aeiouv";
    const bool trailing_separator = parsed.normalized_input.ends_with('\'');
    const auto initial_sequence_input = std::string_view(parsed.normalized_input).substr(
        0, parsed.normalized_input.size() - (trailing_separator ? 1 : 0));
    const bool pure_initial_sequence = phonetic_assistance && !correction_only &&
        initial_sequence_input.size() >= 2 &&
        initial_sequence_input.size() <= 256 &&
        std::all_of(initial_sequence_input.begin(), initial_sequence_input.end(),
                    [vowels](const char value) {
            return value >= 'a' && value <= 'z' &&
                   vowels.find(value) == std::string_view::npos;
        });
    const bool single_initial = phonetic_assistance && !correction_only &&
        initial_sequence_input.size() == 1 &&
        initial_sequence_input.front() >= 'a' &&
        initial_sequence_input.front() <= 'z' &&
        vowels.find(initial_sequence_input.front()) == std::string_view::npos;
    if (single_initial) {
        const auto lookup_started = std::chrono::steady_clock::now();
        auto entries = lexicon_.lookup_initial_texts(
            initial_sequence_input.front(), std::max<std::size_t>(256, search_limit * 16));
        if (metrics != nullptr) {
            metrics->lexicon_lookup_us += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - lookup_started).count());
            ++metrics->lexicon_lookup_count;
        }
        CandidateAccumulator initial_candidates(entries.size());
        for (const auto& entry : entries) {
            if (cancelled && cancelled()) return {};
            if (utf8_character_count(entry.text) != 1)
                continue;
            auto score = candidate_unigram_score(entry.frequency) +
                         common_initial_seed_bonus(parsed.normalized_input.front(),
                                                   entry.text);
            if (user_frequency_ != nullptr) {
                score += user_frequency_->score(entry.text);
                if (contextual_ranking)
                    score += user_frequency_->contextual_score(
                        parsed.normalized_input, entry.text);
                if (contextual_ranking && !language_context.empty())
                    score += user_frequency_->language_context_score(
                        language_context, parsed.normalized_input, entry.text);
            }
            Candidate candidate{std::string(entry.text), {std::string(entry.syllable)}, score,
                                InputMatchKind::incomplete_completion,
                                {std::string(initial_sequence_input)},
                                parsed.normalized_input.size()};
            apply_learned_preference(candidate);
            initial_candidates.store(std::move(candidate));
        }
        for (const auto& entry : explicit_mappings) initial_candidates.store(explicit_candidate(entry));
        auto candidates = initial_candidates.take();
        const auto sort_started = std::chrono::steady_clock::now();
        std::sort(candidates.begin(), candidates.end(), score_less);
        limit_incomplete_candidates(candidates,
            incomplete_candidate_page_size != 0 ? incomplete_candidate_page_size : partition_page_size,
            requires_incomplete_candidate_limit(parsed, candidates));
        if (candidates.size() > limit) candidates.resize(limit);
        if (metrics != nullptr)
            metrics->sort_us += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - sort_started).count());
        return candidates;
    }

    const bool double_initial = pure_initial_sequence &&
                                initial_sequence_input.size() == 2;
    if (double_initial) {
        // A double-initial request has two distinct candidate sources:
        // real two-character dictionary words and common characters for the
        // first initial. Never synthesize the first group by combining
        // arbitrary characters. Alternation derives the ratio from the
        // requested result count, so no candidate page size is hard-coded.
        CandidateAccumulator dictionary_unique;
        CandidateAccumulator prefix_unique;
        for (const auto& entry : explicit_mappings) dictionary_unique.store(explicit_candidate(entry));
        for (auto candidate : related_user_candidates()) dictionary_unique.store(std::move(candidate));

        const auto lookup_started = std::chrono::steady_clock::now();
        auto dictionary_matches = lexicon_.lookup_mixed_abbreviation_texts(
            initial_sequence_input, std::max<std::size_t>(64, search_limit * 16));
        auto prefix_entries = lexicon_.lookup_initial_texts(
            initial_sequence_input.front(),
            std::max<std::size_t>(64, search_limit * 8));
        if (metrics != nullptr) {
            metrics->lexicon_lookup_us += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - lookup_started).count());
            metrics->lexicon_lookup_count += 2;
        }

        for (auto& match : dictionary_matches) {
            if (cancelled && cancelled()) return {};
            if (match.syllables.size() != 2 ||
                match.source_segments.size() != 2 ||
                utf8_character_count(match.text) != 2)
                continue;
            auto score = candidate_unigram_score(match.frequency) +
                         kMixedAbbreviationPhraseBonus - kAbbreviationBasePenalty -
                         static_cast<std::int64_t>(
                             match.syllables[0].size() +
                             match.syllables[1].size() - 2) *
                             kIncompleteCharacterPenalty;
            if (user_frequency_ != nullptr) {
                score += user_frequency_->score(match.text);
                if (contextual_ranking)
                    score += user_frequency_->contextual_score(
                        parsed.normalized_input, match.text);
                if (contextual_ranking && !language_context.empty())
                    score += user_frequency_->language_context_score(
                        language_context, parsed.normalized_input,
                        match.text);
            }
            Candidate candidate{std::string(match.text), own_syllables(match.syllables), score,
                                InputMatchKind::abbreviated_completion,
                                std::move(match.source_segments),
                                parsed.normalized_input.size()};
            apply_learned_preference(candidate);
            dictionary_unique.store(std::move(candidate));
        }

        for (const auto& entry : prefix_entries) {
            if (cancelled && cancelled()) return {};
            if (utf8_character_count(entry.text) != 1)
                continue;
            auto score = candidate_unigram_score(entry.frequency);
            if (user_frequency_ != nullptr) {
                score += user_frequency_->score(entry.text);
                if (contextual_ranking)
                    score += user_frequency_->contextual_score(
                        std::string_view(parsed.normalized_input).substr(0, 1),
                        entry.text);
                if (contextual_ranking && !language_context.empty())
                    score += user_frequency_->language_context_score(
                        language_context,
                        std::string_view(parsed.normalized_input).substr(0, 1),
                        entry.text);
            }
            Candidate candidate{std::string(entry.text), {std::string(entry.syllable)}, score,
                                InputMatchKind::abbreviated_completion,
                                {std::string(initial_sequence_input.substr(0, 1))}, 1};
            apply_learned_preference(candidate);
            prefix_unique.store(std::move(candidate));
        }

        auto dictionary = dictionary_unique.take();
        auto prefixes = prefix_unique.take();
        std::sort(dictionary.begin(), dictionary.end(), score_less);
        std::sort(prefixes.begin(), prefixes.end(), score_less);
        limit_incomplete_candidates(dictionary,
            incomplete_candidate_page_size != 0 ? incomplete_candidate_page_size : partition_page_size, true);

        std::vector<Candidate> candidates;
        candidates.reserve(std::min(limit, dictionary.size() + prefixes.size()));
        std::size_t dictionary_index = 0;
        std::size_t prefix_index = 0;
        bool dictionary_turn = true;
        while (candidates.size() < limit &&
               (dictionary_index < dictionary.size() ||
                prefix_index < prefixes.size())) {
            if (dictionary_turn && dictionary_index < dictionary.size())
                candidates.push_back(std::move(dictionary[dictionary_index++]));
            else if (!dictionary_turn && prefix_index < prefixes.size())
                candidates.push_back(std::move(prefixes[prefix_index++]));
            else if (dictionary_index < dictionary.size())
                candidates.push_back(std::move(dictionary[dictionary_index++]));
            else
                candidates.push_back(std::move(prefixes[prefix_index++]));
            dictionary_turn = !dictionary_turn;
        }
        return candidates;
    }

    CandidateAccumulator unique(std::max<std::size_t>(64, search_limit * 2));
    for (const auto& entry : explicit_mappings) unique.store(explicit_candidate(entry));
    const auto store_candidate = [&unique, &apply_learned_preference](Candidate candidate) {
        apply_learned_preference(candidate);
        unique.store(std::move(candidate));
    };
    if (user_frequency_ != nullptr && !correction_only) {
        std::string lookup_input;
        lookup_input.reserve(parsed.normalized_input.size());
        std::copy_if(parsed.normalized_input.begin(), parsed.normalized_input.end(),
                     std::back_inserter(lookup_input),
                     [](const char value) { return value != '\''; });
        const auto exact_path = std::find_if(
            parsed.paths.begin(), parsed.paths.end(), [](const ParsePath& value) {
                return value.match_kind == InputMatchKind::exact;
            });
        if (exact_path != parsed.paths.end()) {
            std::optional<ParseResult> compact_readings;
            const auto learned_entries = user_frequency_->lookup(
                lookup_input, search_limit);
            for (const auto& entry : learned_entries) {
                // Old prefix-completion selections may have left a long word
                // bound to a short exact spelling. Ignore that alias without
                // deleting user data. Check every exact segmentation so a
                // legitimate ambiguous spelling such as xian -> xi'an survives.
                auto learned_path = std::find_if(
                    parsed.paths.begin(), parsed.paths.end(), [&](const ParsePath& path) {
                        return path.match_kind == InputMatchKind::exact &&
                               user_word_matches_source_path(parsed, path, entry.text);
                    });
                if (learned_path == parsed.paths.end()) continue;
                // A compact learning key loses apostrophes. Recover a known
                // reading from dictionary evidence before assigning the word
                // to the caller's path. Unknown private words retain fallback.
                if (phonetic_assistance && (parsed.normalized_input.find('\'') != std::string::npos ||
                    std::count_if(parsed.paths.begin(), parsed.paths.end(), [](const auto& path) {
                        return path.match_kind == InputMatchKind::exact;
                    }) > 1)) {
                    const auto supported = std::find_if(parsed.paths.begin(), parsed.paths.end(), [&](const auto& path) {
                        return path.match_kind == InputMatchKind::exact && reading_matches_text(path, entry.text);
                    });
                    if (supported != parsed.paths.end()) learned_path = supported;
                    else if (parsed.normalized_input.find('\'') != std::string::npos) {
                        if (!compact_readings) compact_readings = FullPinyinSchema{}.parse(lookup_input, 32, false);
                        if (std::any_of(compact_readings->paths.begin(), compact_readings->paths.end(), [&](const auto& path) {
                            return path.match_kind == InputMatchKind::exact && reading_matches_text(path, entry.text);
                        })) continue; // Known word, but only across a forbidden manual boundary.
                    }
                }
                const auto learned_segments = source_segments(parsed, *learned_path);
                std::vector<std::string> learned_syllables;
                learned_syllables.reserve(learned_path->syllables.size());
                for (const auto& syllable : learned_path->syllables)
                    learned_syllables.push_back(syllable.text);
                auto score = (entry.preferred ? 12'000 : 0) + candidate_unigram_score(entry.count) +
                             user_frequency_->score(entry.text) +
                             user_frequency_->contextual_score(lookup_input,
                                                                entry.text);
                if (contextual_ranking && !language_context.empty())
                    score += user_frequency_->language_context_score(
                        language_context, lookup_input, entry.text);
                Candidate candidate{entry.text, learned_syllables, score,
                                    InputMatchKind::exact, learned_segments,
                                    parsed.normalized_input.size(), 1};
                candidate.segment_lengths = {learned_syllables.size()};
                candidate.user_lexicon = true;
                candidate.provisional_user_word = !entry.preferred;
                store_candidate(std::move(candidate));
            }
        }

        for (auto candidate : related_user_candidates()) store_candidate(std::move(candidate));

        const auto prefix_path = std::find_if(
            parsed.paths.begin(), parsed.paths.end(), [](const ParsePath& value) {
                return value.match_kind == InputMatchKind::exact ||
                       value.match_kind == InputMatchKind::incomplete_completion;
            });
        if (phonetic_assistance && user_completion_enabled &&
            prefix_path != parsed.paths.end()) {
            const auto learned_prefixes = user_frequency_->lookup_prefix(
                lookup_input, search_limit);
            const auto learned_segments = source_segments(parsed, *prefix_path);
            std::vector<std::string> learned_syllables;
            learned_syllables.reserve(prefix_path->syllables.size());
            for (const auto& syllable : prefix_path->syllables)
                learned_syllables.push_back(syllable.text);
            std::unordered_map<std::string, ParseResult> prefix_reading_cache;
            for (const auto& entry : learned_prefixes) {
                // Keep distant user-lexicon predictions out of ordinary
                // candidates unless the user explicitly raises the completion
                // range. Zero still allows completing the current syllable.
                if (utf8_character_count(entry.text) >
                    learned_syllables.size() + user_completion_max_syllables)
                    continue;
                if (parsed.normalized_input.find('\'') != std::string::npos) {
                    auto [reading_entry, inserted] = prefix_reading_cache.try_emplace(entry.input);
                    if (inserted) reading_entry->second = FullPinyinSchema{}.parse(entry.input, 32, false);
                    const auto& known_readings = reading_entry->second;
                    bool known = false, compatible = false;
                    for (const auto& path : known_readings.paths) {
                        if (path.match_kind != InputMatchKind::exact || !reading_matches_text(path, entry.text)) continue;
                        known = true;
                        std::size_t offset = 0;
                        bool fits = true;
                        for (const auto value : parsed.normalized_input) {
                            if (value != '\'') { ++offset; continue; }
                            if (std::none_of(path.syllables.begin(), path.syllables.end(),
                                [offset](const auto& syllable) { return syllable.end == offset; })) { fits = false; break; }
                        }
                        compatible |= fits;
                    }
                    if (known && !compatible) continue;
                }
                const auto completion_characters =
                    entry.input.size() - lookup_input.size();
                auto score = (entry.preferred ? 12'000 : 0) + candidate_unigram_score(entry.count) +
                             user_frequency_->score(entry.text) - 1'500 -
                             static_cast<std::int64_t>(completion_characters) *
                                 kIncompleteCharacterPenalty;
                Candidate candidate{
                    entry.text, learned_syllables, score,
                    InputMatchKind::incomplete_completion, learned_segments,
                    parsed.normalized_input.size(), 1};
                candidate.segment_lengths = {learned_syllables.size()};
                candidate.user_lexicon = true;
                candidate.provisional_user_word = !entry.preferred;
                store_candidate(std::move(candidate));
            }
        }
    }
    const auto mixed_limit = search_limit > 32 ? std::size_t{256}
                                               : std::max<std::size_t>(64, search_limit * 8);
    bool direct_mixed_candidate_found = false;
    const auto has_consonant_tail = [&] {
        if (!phonetic_assistance || correction_only) return false;
        if (parsed.normalized_input.size() < 4 ||
            parsed.normalized_input.size() > 12 ||
            parsed.normalized_input.find('\'') != std::string::npos)
            return false;
        const auto maximum_prefix = std::min<std::size_t>(
            6, parsed.normalized_input.size() - 2);
        for (std::size_t prefix_size = 2; prefix_size <= maximum_prefix;
             ++prefix_size) {
            const auto tail = std::string_view(parsed.normalized_input).substr(
                prefix_size);
            if (std::all_of(tail.begin(), tail.end(), [vowels](const char value) {
                    return value >= 'a' && value <= 'z' &&
                           vowels.find(value) == std::string_view::npos;
                }))
                return true;
        }
        return false;
    }();
    if (has_consonant_tail) {
        const auto direct_matches = lexicon_.lookup_mixed_abbreviation_texts(
            parsed.normalized_input, mixed_limit);
        for (const auto& match : direct_matches) {
            if (match.source_segments.size() < 3 ||
                match.source_segments.front().size() < 2)
                continue;
            const bool consonant_tail = std::all_of(
                match.source_segments.begin() + 1, match.source_segments.end(),
                [vowels](const std::string& segment) {
                    return segment.size() == 1 &&
                           vowels.find(segment.front()) == std::string_view::npos;
                });
            if (!consonant_tail) continue;
            auto score = candidate_unigram_score(match.frequency) +
                         kMixedAbbreviationPhraseBonus -
                         static_cast<std::int64_t>(mixed_completion_characters(
                             match.syllables, match.source_segments, false)) *
                             kIncompleteCharacterPenalty;
            if (user_frequency_ != nullptr) {
                score += user_frequency_->score(match.text);
                if (contextual_ranking)
                    score += user_frequency_->contextual_score(
                        parsed.normalized_input, match.text);
                if (contextual_ranking && !language_context.empty())
                    score += user_frequency_->language_context_score(
                        language_context, parsed.normalized_input, match.text);
            }
            store_candidate(Candidate{
                std::string(match.text), own_syllables(match.syllables), score,
                InputMatchKind::abbreviated_completion, match.source_segments,
                parsed.normalized_input.size()});
            direct_mixed_candidate_found = true;
        }
    }
    const auto boundary_paths = dictionary_boundary_paths(parsed, lookup_cache, cancelled);
    const auto initial_paths = dictionary_initial_paths(parsed, lexicon_, cancelled);
    std::optional<std::string> mixed_particle_text;
    if (!correction_only && !pure_initial_sequence && parsed.normalized_input.size() <= 18 &&
        std::none_of(parsed.paths.begin(), parsed.paths.end(),
            [](const auto& path) {
                return path.match_kind == InputMatchKind::exact &&
                    std::all_of(path.syllables.begin(), path.syllables.end(), [](const auto& syllable) {
                        return syllable.complete;
                    });
            })) {
        if (auto alternative = mixed_particle_alternative(parsed, initial_paths, lookup_cache, cancelled)) {
            mixed_particle_text = alternative->text;
            store_candidate(std::move(*alternative));
        }
    }
    std::vector<ParsePath> phrase_tail_paths;
    // Recover word-backed consonant tails before the generic completion list
    // spends its bounded path budget on Cartesian initial expansions.
    if (phonetic_assistance && !correction_only && !parsed.paths.empty() && parsed.paths.front().edit_count == 0 && parsed.normalized_input.size() <= 64) {
        const auto& anchor = parsed.paths.front();
        const auto sources = source_segments(parsed, anchor);
        for (std::size_t tail = 2; tail <= 4 && tail < sources.size(); ++tail) {
            const auto start = sources.size() - tail;
            if (!std::equal(sources.begin(), sources.begin() + start, anchor.syllables.begin(),
                    [](const auto& source, const auto& syllable) { return source == syllable.text; })) continue;
            if (!std::all_of(sources.begin() + start, sources.end(), [](const auto& value) {
                return value.size() == 1 && std::string_view("bcdfghjklmnpqrstvwxyz").find(value[0]) != std::string_view::npos;
            })) break;
            if (cancelled && cancelled()) return {};
            const auto offset = anchor.syllables[start].begin;
            const auto suffix = std::string_view(parsed.normalized_input).substr(offset);
            for (const auto& match : lexicon_.lookup_mixed_abbreviation_texts(suffix, 64)) {
                if (match.source_segments.size() != tail || match.syllables.size() != tail ||
                    utf8_character_count(match.text) != tail) continue;
                ParsePath path = anchor;
                path.match_kind = InputMatchKind::abbreviated_completion;
                path.syllables.resize(start);
                auto cursor = offset;
                for (std::size_t i = 0; i < tail; ++i) {
                    path.syllables.push_back({std::string(match.syllables[i]), cursor, cursor + match.source_segments[i].size(), true});
                    cursor += match.source_segments[i].size();
                }
                if (cursor != parsed.normalized_input.size()) continue; // Do not cross manual apostrophes.
                path.completion_characters = 0;
                for (const auto& syllable : path.syllables)
                    path.completion_characters += static_cast<std::uint32_t>(syllable.text.size() - (syllable.end - syllable.begin));
                if (std::find(phrase_tail_paths.begin(), phrase_tail_paths.end(), path) == phrase_tail_paths.end())
                    phrase_tail_paths.push_back(std::move(path));
                if (phrase_tail_paths.size() == 32) break;
            }
            if (phrase_tail_paths.size() == 32) break;
        }
    }
    CompactCollocations collocations;
    std::uint32_t syntax_queries = 0;
    std::uint32_t lmdg_queries = 0;
    std::chrono::nanoseconds lmdg_time{};
    constexpr auto kLmdgTimeBudget = std::chrono::milliseconds(3);
    std::vector<const ParsePath*> source_paths;
    source_paths.reserve(parsed.paths.size() + boundary_paths.size() + initial_paths.size() + phrase_tail_paths.size());
    const auto first_exact = std::find_if(parsed.paths.begin(), parsed.paths.end(), [](const auto& path) {
        return path.match_kind == InputMatchKind::exact;
    });
    if (first_exact != parsed.paths.end()) source_paths.push_back(&*first_exact);
    for (const auto& path : boundary_paths) source_paths.push_back(&path);
    for (const auto& path : initial_paths) source_paths.push_back(&path);
    for (const auto& path : phrase_tail_paths) source_paths.push_back(&path);
    for (const auto& path : parsed.paths)
        if (first_exact == parsed.paths.end() || &path != &*first_exact) source_paths.push_back(&path);
    std::vector<OrderedParsePath> ordered_paths;
    ordered_paths.reserve(source_paths.size());
    const bool long_ambiguous_input = phonetic_assistance &&
                                      parsed.normalized_input.size() >= 12 &&
                                      parsed.normalized_input.find('\'') ==
                                          std::string::npos;
    // Short input also evaluates a small exact-path set: min'gan must not be
    // hidden merely because ming'an is the parser's first legal split.
    const auto exact_path_count = static_cast<std::size_t>(std::count_if(
        source_paths.begin(), source_paths.end(), [](const ParsePath* path) {
            return path->match_kind == InputMatchKind::exact;
        }));
    const std::size_t exact_path_limit = long_ambiguous_input
        ? std::min(exact_path_count,
                   std::max<std::size_t>(8, search_limit / 2))
        : 4;
    const ParsePath* preferred_exact_path = nullptr;
    for (const auto& path : parsed.paths) {
        if (path.match_kind == InputMatchKind::exact) {
            preferred_exact_path = &path;
            break;
        }
    }
    std::size_t exact_paths_added = 0;
    for (const auto kind : {InputMatchKind::exact,
                            InputMatchKind::incomplete_completion,
                            InputMatchKind::corrected,
                            InputMatchKind::abbreviated_completion}) {
        for (const auto* path_pointer : source_paths) {
            const auto& path = *path_pointer;
            if (cancelled && cancelled()) return {};
            if (path.match_kind != kind) continue;
            // The first exact path is also the segmentation shown by the
            // pinyin preview. Evaluating other equally valid segmentations
            // lets corpus frequency silently replace wan'an with wa'nan (and
            // nan'an with na'nan), making the candidates contradict the UI.
            // Assisted paths remain plural because they intentionally offer
            // alternative completions and corrections.
            if (kind == InputMatchKind::exact) {
                if (exact_paths_added >= exact_path_limit) continue;
                ++exact_paths_added;
            }
            std::uint32_t full_span_frequency = 0;
            if (std::all_of(path.syllables.begin(), path.syllables.end(),
                            [](const Syllable& syllable) {
                                return syllable.complete;
                            })) {
                std::vector<std::string_view> reading;
                reading.reserve(path.syllables.size());
                for (const auto& syllable : path.syllables)
                    reading.push_back(syllable.text);
                full_span_frequency = lookup_cache.maximum(reading);
            }
            ordered_paths.push_back({&path, full_span_frequency, 0, 0});
        }
    }
    const bool assisted_full_span_found = std::any_of(
        ordered_paths.begin(), ordered_paths.end(), [](const OrderedParsePath& value) {
            return value.path->match_kind != InputMatchKind::exact &&
                   value.full_span_frequency != 0;
        });
    // Whole-phrase matches outrank partial phrase coverage. Only run the more
    // expensive dynamic-programming evidence pass when no assisted path has a
    // whole dictionary match. Exact path ordering intentionally follows the
    // preview segmentation and never consumes this evidence.
    if (!assisted_full_span_found) {
        for (auto& ordered : ordered_paths) {
            if (cancelled && cancelled()) return {};
            const auto& path = *ordered.path;
            if (path.match_kind == InputMatchKind::exact) continue;
            std::vector<std::size_t> covered(path.syllables.size() + 1);
            std::vector<std::uint64_t> phrase_evidence(path.syllables.size() + 1);
            const auto maximum_phrase_length = std::min<std::size_t>(
                4, lexicon_.maximum_reading_length());
            for (std::size_t begin = 0; begin < path.syllables.size(); ++begin) {
                if (cancelled && cancelled()) return {};
                if (begin != 0 && covered[begin] == 0) continue;
                if (covered[begin + 1] < covered[begin]) {
                    covered[begin + 1] = covered[begin];
                    phrase_evidence[begin + 1] = phrase_evidence[begin];
                }
                std::vector<std::string_view> reading;
                reading.reserve(maximum_phrase_length);
                for (std::size_t end = begin + 1;
                     end <= path.syllables.size() &&
                     end - begin <= maximum_phrase_length; ++end) {
                    reading.push_back(path.syllables[end - 1].text);
                    if (end - begin < 2) continue;
                    const auto best_frequency =
                        lookup_cache.maximum(reading);
                    if (best_frequency == 0) continue;
                    const auto next_covered = covered[begin] + end - begin;
                    const auto next_evidence = phrase_evidence[begin] + best_frequency;
                    if (next_covered > covered[end] ||
                        (next_covered == covered[end] &&
                         next_evidence > phrase_evidence[end])) {
                        covered[end] = next_covered;
                        phrase_evidence[end] = next_evidence;
                    }
                }
            }
            ordered.phrase_covered_syllables = covered.back();
            ordered.phrase_frequency_evidence = phrase_evidence.back();
        }
    }
    // Parser ordering is deliberately independent from a concrete lexicon.
    // Before applying the assisted-path budget, use dictionary evidence to
    // prevent an alphabetically early completion family from starving a
    // complete word. Exact paths keep their preview-defined order.
    std::stable_sort(
        ordered_paths.begin(), ordered_paths.end(),
        [](const OrderedParsePath& left, const OrderedParsePath& right) {
            if (left.path->match_kind != right.path->match_kind)
                return left.path->match_kind < right.path->match_kind;
            if (left.path->match_kind == InputMatchKind::exact) return false;
            if ((left.full_span_frequency != 0) !=
                (right.full_span_frequency != 0))
                return left.full_span_frequency != 0;
            if (left.full_span_frequency != right.full_span_frequency)
                return left.full_span_frequency > right.full_span_frequency;
            if (left.phrase_covered_syllables != right.phrase_covered_syllables)
                return left.phrase_covered_syllables > right.phrase_covered_syllables;
            if (left.phrase_frequency_evidence != right.phrase_frequency_evidence)
                return left.phrase_frequency_evidence > right.phrase_frequency_evidence;
            if (left.path->completion_characters !=
                right.path->completion_characters)
                return left.path->completion_characters <
                       right.path->completion_characters;
            return false;
        });
    const bool expose_long_alternatives =
        long_ambiguous_input && exact_paths_added > 1;
    bool exact_candidate_found = false;
    std::size_t evaluated_exact_paths = 0;
    const std::size_t maximum_assisted_paths_per_kind =
        direct_mixed_candidate_found ? 2 : 16;
    std::array<std::size_t,
               static_cast<std::size_t>(InputMatchKind::abbreviated_completion) + 1>
        evaluated_paths{};
    for (const auto& ordered_path : ordered_paths) {
        if (cancelled && cancelled()) return {};
        const auto& path = *ordered_path.path;
        // Corrections are a fallback for spellings not covered by the lexicon.
        // Prefix completions remain available beside exact candidates.
        if (path.match_kind == InputMatchKind::corrected && exact_candidate_found) continue;
        if (std::any_of(path.syllables.begin(), path.syllables.end(),
                        [](const Syllable& value) { return !value.complete; })) continue;

        const auto raw_segments = source_segments(parsed, path);
        if (raw_segments.size() != path.syllables.size()) continue;
        const auto kind_index = static_cast<std::size_t>(path.match_kind);
        if (path.match_kind != InputMatchKind::exact &&
            evaluated_paths[kind_index] >= maximum_assisted_paths_per_kind) continue;
        ++evaluated_paths[kind_index];
        if (path.match_kind == InputMatchKind::exact) ++evaluated_exact_paths;

        std::vector<std::vector<SearchState>> chart(path.syllables.size() + 1);
        SearchState initial;
        std::int64_t exact_path_prior = 0;
        initial.score = -candidate_input_match_penalty(path) +
                        source_initial_bonus(parsed, path);
        if (exact_path_count > 1 && &path == preferred_exact_path) {
            // Parser order is a useful short-reading prior, not lexical
            // evidence for every word in a sentence. Taper it for longer
            // readings so a shifted vowel boundary cannot pin a weak chain
            // above a much stronger alternative for the entire composition.
            // Up to a four-character phrase plus a standalone character keeps
            // the existing short-input policy, including wan'an/xian'jie'dao.
            const auto scale = path.syllables.size() > 5 ? path.syllables.size() - 4 : 1;
            exact_path_prior = kPreferredExactSegmentationBonus / static_cast<std::int64_t>(scale);
            initial.score += exact_path_prior;
        }
        chart[0].push_back(std::move(initial));
        const std::size_t beam_width = long_ambiguous_input
            ? path.match_kind == InputMatchKind::exact
                  ? std::max<std::size_t>(32, search_limit * 4)
                  : std::max<std::size_t>(24, search_limit * 3)
            : path.match_kind == InputMatchKind::exact
                  ? std::max<std::size_t>(16, search_limit * 4)
                  : std::max<std::size_t>(12, search_limit * 2);
        const std::size_t maximum_reading_length = lexicon_.maximum_reading_length();
        const bool syntax_path = syntax_collocation_enabled &&
            (path.match_kind == InputMatchKind::exact || path.match_kind == InputMatchKind::abbreviated_completion);
        const bool lmdg_path = lmdg != nullptr && lmdg->ready() && !zero_lattice &&
            path.match_kind == InputMatchKind::exact && path.syllables.size() >= 4 &&
            path.syllables.size() <= 24;
        for (std::size_t begin = 0; begin < path.syllables.size(); ++begin) {
            if (cancelled && cancelled()) return {};
            if (chart[begin].empty()) continue;
            prune(chart[begin], beam_width);
            const auto maximum_end = std::min(path.syllables.size(),
                                              begin + maximum_reading_length);
            for (std::size_t end = begin + 1; end <= maximum_end; ++end) {
                std::vector<std::string_view> reading;
                reading.reserve(end - begin);
                for (std::size_t index = begin; index < end; ++index)
                    reading.push_back(path.syllables[index].text);
                auto entries = lookup_cache.lookup(reading);
                retain_frequent_entries(entries, beam_width);
                std::vector<std::int64_t> entry_scores;
                entry_scores.reserve(entries.size());
                for (const auto& entry : entries)
                    entry_scores.push_back(candidate_unigram_score(entry.frequency));
                // Resolve a dictionary entry's syntax role once per chart span,
                // even if it extends several surviving beam states.
                constexpr std::uint16_t unknown_role = 256;
                std::vector<std::uint16_t> entry_roles;
                if (syntax_path || lmdg_path) entry_roles.resize(entries.size(), unknown_role);
                const auto entry_role = [&](std::size_t index) {
                    auto& role = entry_roles[index];
                    if (role == unknown_role) {
                        const auto word = std::string_view(entries[index].text);
                        role = static_cast<std::uint8_t>(word.size() <= 12 && word.size() % 3 == 0
                            ? syntax_collocations::classify(word) : syntax_collocations::Role::boundary);
                    }
                    return static_cast<syntax_collocations::Role>(role);
                };
                for (const auto& state : chart[begin]) {
                    if (cancelled && cancelled()) return {};
                    using namespace syntax_collocations;
                    const bool syntax_budget = syntax_path && syntax_queries < syntax_collocations::kMaximumQueries &&
                            state.syntax_bonus < syntax_collocations::kMaximumPathBonus;
                    const bool lmdg_budget = lmdg_path && state.lmdg_bonus < RimeLmdg::kMaximumPathBonus &&
                            lmdg_queries < RimeLmdg::kMaximumQueries && lmdg_time < kLmdgTimeBudget;
                    const auto syntax_context = syntax_budget
                        ? syntax_collocations::context(state.text, state.syntax_history) : syntax_collocations::Context{};
                    const auto lmdg_context = lmdg_budget && reading.size() >= 2 && reading.size() <= 4
                        ? syntax_collocations::context(state.text, state.syntax_history, true) : syntax_collocations::Context{};
                    std::string_view disposal_object;
                    std::uint8_t disposal_position = 0;
                    if (lmdg_path && !state.attached_disposal && reading.size() >= 2 && reading.size() <= 4 &&
                        !state.segment_lengths.empty() && state.segment_lengths.back() >= 2 &&
                        state.previous.size() == state.segment_lengths.back() * 3 && state.previous.size() <= 15) {
                        const auto last = std::string_view(state.previous);
                        const auto length = state.segment_lengths.back();
                        if (length >= 3 && disposal_marker(last.substr(0, 3)) &&
                            has(classify(last.substr(3)), Role::nominal)) {
                            disposal_object = last.substr(3);
                            disposal_position = static_cast<std::uint8_t>(begin - length + 1);
                        } else if (state.segment_lengths.size() >= 2 &&
                            state.segment_lengths[state.segment_lengths.size() - 2] == 1 &&
                            state.text.size() >= last.size() + 3 &&
                            disposal_marker(std::string_view(state.text).substr(state.text.size() - last.size() - 3, 3)) &&
                            has(classify(last), Role::nominal)) {
                            disposal_object = last;
                            disposal_position = static_cast<std::uint8_t>(begin - length);
                        }
                    }
                    for (std::size_t entry_index = 0; entry_index < entries.size(); ++entry_index) {
                        const auto& entry = entries[entry_index];
                        auto score = state.score + entry_scores[entry_index];
                        if (!state.previous.empty()) score -= kAdditionalSegmentPenalty;
                        if (bigram_ != nullptr && !state.previous.empty())
                            score += bigram_->score(state.previous, entry.text);
                        auto attached_aspect = state.attached_aspect;
                        auto attached_disposal = state.attached_disposal;
                        auto attached_result = state.attached_result;
                        std::uint8_t pending_disposal = 0;
                        const bool disposal_frame = disposal_position != 0 && entry.text.size() == reading.size() * 3 &&
                            disposal_predicate(entry.text, entry_role(entry_index));
                        const bool completes_disposal = state.pending_disposal != 0 && reading.size() == 1 &&
                            resultative_marker(entry.text);
                        if (disposal_frame || completes_disposal) {
                            attached_disposal = disposal_frame ? disposal_position : state.pending_disposal;
                            if (completes_disposal) attached_result = static_cast<std::uint8_t>(end);
                            // A verified object-fronting marker is a bound
                            // grammatical component, not an isolated word.
                            constexpr std::int64_t kDisposalFrameBonus = 2'500;
                            score += kDisposalFrameBonus;
                        } else if (disposal_position != 0 && end < path.syllables.size() &&
                            entry.text.size() == reading.size() * 3 && entry_role(entry_index) == Role::none &&
                            resultative_stem(entry.text)) {
                            // E.g. a packed compound stem may only be licensed
                            // by a separate resultative character on the next edge.
                            pending_disposal = disposal_position;
                        }
                        bool pending_aspect = false;
                        if (lmdg_path && !attached_aspect) {
                            if (state.pending_aspect && reading.size() >= 2 && reading.size() <= 4 &&
                                entry.text.size() == reading.size() * 3) {
                                const auto role = entry_role(entry_index);
                                if (role == Role::none || has(role, Role::nominal)) {
                                    // An independently verified, bound aspect marker is
                                    // not another free-standing lexical segment.
                                    attached_aspect = static_cast<std::uint8_t>(begin);
                                    constexpr std::int64_t kAspectAttachmentPenaltyRelief = 1'500;
                                    score += kAspectAttachmentPenaltyRelief;
                                }
                            } else if (reading.size() == 1 && end + 2 <= path.syllables.size() &&
                                state.previous.size() >= 6 && state.previous.size() <= 12 &&
                                has(entry_role(entry_index), Role::aspect)) {
                                const auto predicate_role = state.syntax_history.tokens.front().role;
                                pending_aspect = has(predicate_role, Role::verb) ||
                                    (predicate_role == Role::none &&
                                     state.lmdg_untyped_predicate_bonus >= RimeLmdg::kConfirmedSentenceBonus);
                            }
                        }
                        std::int64_t collocation = 0;
                        if (path.match_kind == InputMatchKind::abbreviated_completion &&
                            !state.segment_lengths.empty() && state.segment_lengths.back() >= 2 && reading.size() >= 2 &&
                            state.segment_lengths.back() + reading.size() <= 4 && state.collocation_bonus < 2000) {
                            std::string previous_key = state.previous, current_key(entry.text);
                            for (auto i = begin - state.segment_lengths.back(); i < begin; ++i) previous_key += '/' + path.syllables[i].text;
                            for (auto i = begin; i < end; ++i) current_key += '/' + path.syllables[i].text;
                            collocation = collocations.score(previous_key, current_key, [&] {
                                std::vector<std::string_view> combined;
                                for (auto i = begin - state.segment_lengths.back(); i < end; ++i) combined.push_back(path.syllables[i].text);
                                return lookup_cache.phrase_score(combined, state.previous + std::string(entry.text)).has_value();
                            });
                            score += collocation;
                        }
                        std::int64_t syntax_bonus = 0;
                        if (syntax_budget && syntax_queries < syntax_collocations::kMaximumQueries &&
                            !syntax_context.front().word.empty() && reading.size() <= 4 &&
                            entry.text.size() == reading.size() * 3) {
                            const auto room = std::min(syntax_collocations::kMaximumPairBonus,
                                syntax_collocations::kMaximumPathBonus - state.syntax_bonus);
                            if ((chart[end].size() < beam_width || score + room >= chart[end].front().score) &&
                                !syntax_collocations::has(entry_role(entry_index), syntax_collocations::Role::boundary)) {
                                const auto started = metrics ? std::chrono::steady_clock::now() :
                                    std::chrono::steady_clock::time_point{};
                                const auto before = syntax_queries;
                                const auto match = syntax_collocations::score(syntax_context, entry.text, syntax_queries);
                                syntax_bonus = std::min(room, match.bonus);
                                if (metrics) {
                                    metrics->syntax_collocation_ns += static_cast<std::uint64_t>(
                                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - started).count());
                                    metrics->syntax_collocation_queries += syntax_queries - before;
                                    if (syntax_bonus != 0) ++metrics->syntax_collocation_hits;
                                    if (syntax_bonus != 0 && match.gap != 0) ++metrics->syntax_cross_word_hits;
                                }
                                score += syntax_bonus;
                            }
                        }
                        // Apply n-gram evidence on dictionary transitions, before
                        // either the beam or the visible sentence quota can prune them.
                        auto lmdg_total = state.lmdg_bonus;
                        std::int64_t lmdg_object_bonus = 0, held_object_bonus = 0, relative_bonus = 0;
                        std::int64_t untyped_predicate_bonus = 0;
                        std::int64_t qualified_relative = 0;
                        const auto can_be_nominal = [](const Role role) {
                            return role == Role::none || has(role, Role::nominal);
                        };
                        if (lmdg_path && (state.lmdg_object_bonus || state.lmdg_held_object_bonus ||
                                state.lmdg_untyped_predicate_bonus)) {
                            const auto role = entry_role(entry_index);
                            if (state.lmdg_untyped_predicate_bonus && role == Role::quantity &&
                                end < path.syllables.size()) {
                                // N + homophone is compatible with either a verbal
                                // reading or a nominal compound. A new quantified
                                // object must be scored independently of that prefix.
                                lmdg_total -= state.lmdg_untyped_predicate_bonus * 3 / 4;
                            }
                            if (state.lmdg_object_bonus && end < path.syllables.size() && has(role, Role::link)) {
                                // Compare competing paths neutrally while the nominal head is
                                // unresolved. A sentence-final linker may instead nominalize X.
                                held_object_bonus = state.lmdg_object_bonus;
                                lmdg_total -= held_object_bonus;
                                // 的, unlike possessive 之, also links a modifying clause.
                                if (entry.text == "的") relative_bonus = state.lmdg_relative_bonus;
                            }
                            if (state.lmdg_held_object_bonus) {
                                if (can_be_nominal(role)) qualified_relative = state.lmdg_relative_bonus;
                                else lmdg_total += state.lmdg_held_object_bonus;
                            }
                            score += lmdg_total - state.lmdg_bonus;
                        }
                        if (lmdg_budget && reading.size() >= 2 && reading.size() <= 4 &&
                            !state.segment_lengths.empty() && entry.text.size() == reading.size() * 3 &&
                            lmdg_queries < RimeLmdg::kMaximumQueries && lmdg_time < kLmdgTimeBudget) {
                            const auto room = RimeLmdg::kMaximumPathBonus - lmdg_total;
                            if (room > 0 && (chart[end].size() < beam_width || score + room >= chart[end].front().score)) {
                                constexpr std::int64_t kMinimumVerbObjectBonus = 1'800;
                                std::int64_t lmdg_bonus = 0;
                                const auto probe = [&](const std::string_view left) {
                                    if (left.size() < 6 || left.size() > 12 || left.size() + entry.text.size() > 18 ||
                                        lmdg_queries >= RimeLmdg::kMaximumQueries || lmdg_time >= kLmdgTimeBudget)
                                        return std::int64_t{0};
                                    ++lmdg_queries;
                                    const auto started = std::chrono::steady_clock::now();
                                    const auto bonus = lmdg->boundary_bonus(left, entry.text);
                                    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - started);
                                    lmdg_time += elapsed;
                                    if (metrics) {
                                        metrics->lmdg_ns += static_cast<std::uint64_t>(elapsed.count());
                                        ++metrics->lmdg_queries;
                                        if (bonus) ++metrics->lmdg_hits;
                                    }
                                    return bonus;
                                };
                                if (state.segment_lengths.back() >= 2 &&
                                    state.previous.size() == state.segment_lengths.back() * 3) {
                                    // A determiner can be a standalone object at the end of input.
                                    // Inside a longer sentence, "verb + these" is not evidence for
                                    // the verb's compatibility with the noun that comes afterward.
                                    const auto role = entry_role(entry_index);
                                    if (end == path.syllables.size() || role != Role::quantity)
                                        lmdg_bonus = std::min(room, probe(state.previous));
                                    const auto left_role = lmdg_context.front().role;
                                    if (can_be_nominal(role)) {
                                        if (has(left_role, Role::verb) && lmdg_bonus >= kMinimumVerbObjectBonus)
                                            relative_bonus = lmdg_bonus;
                                        if (relative_bonus || (left_role == Role::none &&
                                            lmdg_bonus >= RimeLmdg::kConfirmedSentenceBonus))
                                            lmdg_object_bonus = lmdg_bonus;
                                    }
                                    if (can_be_nominal(left_role) && (role == Role::none || has(role, Role::verb)))
                                        untyped_predicate_bonus = lmdg_bonus;
                                }
                                // A packed marker+object must get the same
                                // ordered object–predicate check as separate words.
                                if (disposal_frame && disposal_object != state.previous)
                                    lmdg_bonus = std::max(lmdg_bonus, std::min(room, probe(disposal_object)));
                                // The n-gram is contiguous corpus evidence for the two endpoints,
                                // not a parser. Only project it over a syntactically licensed
                                // object gap (e.g. a determiner, classifier, or aspect particle).
                                // Unknown endpoints are allowed only with a strong corpus attestation.
                                std::int64_t best_cross = 0;
                                bool best_cross_can_be_relative = false;
                                for (std::size_t gap = 0; gap < lmdg_context.size() && lmdg_bonus < room; ++gap) {
                                    auto anchor = lmdg_context[gap];
                                    if (anchor.word.empty()) break;
                                    // A dictionary word may package the grammar marker
                                    // with its verb. Probe the same lemma in both layouts.
                                    const bool packed_aspect = anchor.word.size() >= 9 &&
                                        has(atomic_role(anchor.word.substr(anchor.word.size() - 3)), Role::aspect) &&
                                        has(atomic_role(anchor.word.substr(0, anchor.word.size() - 3)), Role::verb);
                                    if (packed_aspect) {
                                        anchor.word.remove_suffix(3);
                                        anchor.role = Role::verb;
                                    } else if (gap == 0) continue;
                                    if (!(anchor.allowed & flag(Relation::object)) ||
                                        (anchor.role != Role::none && !has(anchor.role, Role::verb))) continue;
                                    if (!can_be_nominal(entry_role(entry_index))) break;
                                    const auto attestation = probe(anchor.word);
                                    // Known verb POS plus a licensed gap is independent
                                    // evidence; unknown predicates still require a strong hit.
                                    const bool known_verb = has(anchor.role, Role::verb);
                                    const bool overt_possessive = gap >= 2 && has(lmdg_context.front().role, Role::link);
                                    const bool aspect_only = gap == 0 || (gap == 1 && has(lmdg_context.front().role, Role::aspect));
                                    const auto minimum = known_verb ? kMinimumVerbObjectBonus : RimeLmdg::kConfirmedSentenceBonus;
                                    if (attestation < minimum) continue;
                                    auto projected = known_verb && (overt_possessive || aspect_only) ? attestation :
                                        attestation * 85 / 100 - 250 * (static_cast<std::int64_t>(gap) - 1);
                                    if (gap == 0) projected = std::max<std::int64_t>(0, projected - lmdg_bonus);
                                    if (projected > best_cross ||
                                        (projected == best_cross && known_verb)) {
                                        best_cross = projected;
                                        best_cross_can_be_relative = known_verb;
                                    }
                                }
                                if (best_cross) {
                                    const auto added = std::min(room - lmdg_bonus, best_cross);
                                    lmdg_bonus += added;
                                    lmdg_object_bonus += added;
                                    if (best_cross_can_be_relative) relative_bonus += added;
                                    if (metrics && added) ++metrics->lmdg_cross_word_hits;
                                }
                                score += lmdg_bonus;
                                lmdg_total += lmdg_bonus;
                            }
                        }
                        // Do not sum incompatible analyses: keep the better
                        // of [V X] 的 Y and V [X 的 Y] for this output path.
                        if (qualified_relative > lmdg_object_bonus && lmdg_total < RimeLmdg::kMaximumPathBonus) {
                            const auto relative_gain = std::min(RimeLmdg::kMaximumPathBonus - lmdg_total,
                                qualified_relative - lmdg_object_bonus);
                            score += relative_gain;
                            lmdg_total += relative_gain;
                            lmdg_object_bonus = 0;
                            relative_bonus = 0;
                        }
                        append_successor(chart[end], beam_width, state, entry.text, score, 0,
                            [&](SearchState& next) {
                                next.collocation_bonus += collocation;
                                next.syntax_bonus += syntax_bonus;
                                next.lmdg_bonus = lmdg_total;
                                next.lmdg_object_bonus = lmdg_object_bonus;
                                next.lmdg_held_object_bonus = held_object_bonus;
                                next.lmdg_relative_bonus = relative_bonus;
                                next.lmdg_untyped_predicate_bonus = untyped_predicate_bonus;
                                next.attached_aspect = attached_aspect;
                                next.attached_disposal = attached_disposal;
                                next.pending_disposal = pending_disposal;
                                next.attached_result = attached_result;
                                next.pending_aspect = pending_aspect;
                                if ((syntax_path && syntax_queries < syntax_collocations::kMaximumQueries) ||
                                    (lmdg_path && lmdg_queries < RimeLmdg::kMaximumQueries && lmdg_time < kLmdgTimeBudget)) {
                                    next.syntax_history = state.syntax_history;
                                    next.syntax_history.push(entry.text.size(), entry_role(entry_index));
                                }
                                next.previous.assign(entry.text);
                                ++next.segment_count;
                                next.segment_lengths.push_back(reading.size());
                            }, metrics);
                    }
                }
            }
        }

        prune(chart.back(), beam_width);
        // Every exact/assisted path has one fixed reading, independent of
        // which word transitions won. Materialize it only for final results,
        // not in every intermediate beam state.
        std::vector<std::string> full_reading;
        full_reading.reserve(path.syllables.size());
        for (const auto& syllable : path.syllables) full_reading.push_back(syllable.text);
        for (auto& state : chart.back()) {
            if (user_frequency_ != nullptr) {
                state.score += user_frequency_->score(state.text);
                if (contextual_ranking)
                    state.score += user_frequency_->contextual_score(
                        parsed.normalized_input, state.text);
                if (contextual_ranking && !language_context.empty())
                    state.score += user_frequency_->language_context_score(
                        language_context, parsed.normalized_input, state.text);
            }
            Candidate candidate{std::move(state.text), full_reading, state.score,
                                path.match_kind, raw_segments,
                                path.syllables.back().end, state.segment_count};
            candidate.segment_lengths = std::move(state.segment_lengths);
            candidate.lmdg_bonus = state.lmdg_bonus;
            candidate.attached_aspect = state.attached_aspect;
            candidate.attached_disposal = state.attached_disposal;
            candidate.attached_result = state.attached_result;
            if (path.match_kind == InputMatchKind::exact) exact_candidate_found = true;
            store_candidate(std::move(candidate));
        }

        // In addition to whole-input sentences, expose dictionary words that
        // consume a leading range. TSF can commit one of these and request new
        // candidates for the unconsumed suffix.
        const auto maximum_prefix = std::min(path.syllables.size() - 1,
                                             lexicon_.maximum_reading_length());
        for (std::size_t end = 1; end <= maximum_prefix; ++end) {
            std::vector<std::string_view> reading;
            reading.reserve(end);
            for (std::size_t index = 0; index < end; ++index)
                reading.push_back(path.syllables[index].text);
            auto prefix_entries = lookup_cache.lookup(reading);
            retain_frequent_entries(prefix_entries, search_limit);
            for (const auto& entry : prefix_entries) {
                auto score = candidate_unigram_score(entry.frequency) -
                             candidate_input_match_penalty(path) +
                             source_initial_bonus(parsed, path);
                if (user_frequency_ != nullptr) {
                    score += user_frequency_->score(entry.text);
                    if (contextual_ranking)
                        score += user_frequency_->contextual_score(
                            std::string_view(parsed.normalized_input).substr(
                                0, path.syllables[end - 1].end), entry.text);
                    if (contextual_ranking && !language_context.empty())
                        score += user_frequency_->language_context_score(
                            language_context,
                            std::string_view(parsed.normalized_input).substr(
                                0, path.syllables[end - 1].end), entry.text);
                }
                store_candidate(Candidate{std::string(entry.text), own_syllables(reading), score,
                                          path.match_kind, std::vector<std::string>(raw_segments.begin(), raw_segments.begin() + static_cast<std::ptrdiff_t>(end)),
                                          path.syllables[end - 1].end});
                // An absent short word can still be a useful partial commit
                // of a verified longer dictionary word. Expose only its
                // leading two characters, not arbitrary character products.
                if (partition_page_size != 0 && phonetic_assistance && path.match_kind == InputMatchKind::exact && end >= 3 &&
                    utf8_character_count(entry.text) == end) {
                    const std::array<std::string_view, 2> short_reading{reading[0], reading[1]};
                    if (lookup_cache.lookup(short_reading).empty()) {
                        const auto boundaries = utf8_boundaries(entry.text);
                        Candidate fragment{std::string(entry.text.substr(0, boundaries[2])),
                            {std::string(reading[0]), std::string(reading[1])},
                            score - kAdditionalSegmentPenalty, InputMatchKind::exact,
                            {raw_segments[0], raw_segments[1]}, path.syllables[1].end, 2};
                        fragment.segment_lengths = {1, 1};
                        store_candidate(std::move(fragment));
                    }
                }
            }
        }

        // Long input can have dozens of valid pinyin segmentations. Once an
        // exact full-input path has already supplied the requested number of
        // candidates, evaluating every lower-priority segmentation only adds
        // latency and cannot improve paging capacity.
        if (((exact_candidate_found &&
              evaluated_exact_paths >= exact_paths_added) ||
             path.match_kind == InputMatchKind::incomplete_completion) &&
            unique.size() >= search_limit)
            break;
    }

    // A string such as "nm" is technically parseable as two interjection
    // syllables, but users normally intend one abbreviated character per
    // consonant. This lexicon-aware fallback avoids spending the parser's
    // bounded path budget on every possible syllable completion.
    if (pure_initial_sequence) {
        std::vector<std::string> raw_segments;
        raw_segments.reserve(initial_sequence_input.size());
        for (const char initial : initial_sequence_input)
            raw_segments.emplace_back(1, initial);

        const auto beam_width = std::max<std::size_t>(16, search_limit * 2);
        std::vector<std::vector<SearchState>> chart(initial_sequence_input.size() + 1);
        SearchState initial;
        initial.score = -kAbbreviationBasePenalty;
        chart.front().push_back(std::move(initial));
        for (std::size_t offset = 0; offset < initial_sequence_input.size(); ++offset) {
            if (cancelled && cancelled()) return {};
            prune(chart[offset], beam_width);
            const auto lookup_started = std::chrono::steady_clock::now();
            auto entries = lexicon_.lookup_initial_texts(
                initial_sequence_input[offset], beam_width);
            if (metrics != nullptr) {
                metrics->lexicon_lookup_us += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - lookup_started).count());
                ++metrics->lexicon_lookup_count;
            }
            std::vector<std::int64_t> entry_scores;
            entry_scores.reserve(entries.size());
            for (const auto& entry : entries) {
                auto score = candidate_unigram_score(entry.frequency);
                if (preferred_initial_syllable(initial_sequence_input[offset]) == entry.syllable)
                    score += kPreferredInitialBonus;
                entry_scores.push_back(score);
            }
            for (const auto& state : chart[offset]) {
                if (cancelled && cancelled()) return {};
                for (std::size_t entry_index = 0; entry_index < entries.size(); ++entry_index) {
                    const auto& entry = entries[entry_index];
                    auto score = state.score + entry_scores[entry_index];
                    if (!state.previous.empty()) score -= kAdditionalSegmentPenalty;
                    if (bigram_ != nullptr && !state.previous.empty())
                        score += bigram_->score(state.previous, entry.text);
                    append_successor(chart[offset + 1], beam_width, state, entry.text, score, 1,
                        [&](SearchState& next) {
                            next.previous.assign(entry.text);
                            ++next.segment_count;
                            next.segment_lengths.push_back(1);
                            next.syllables.emplace_back(entry.syllable);
                        }, metrics);
                }
            }
            // Also consume two or more initials as one real dictionary word.
            // This lets rw+ky+y form 认为+可以+用 instead of limiting the
            // search graph to arbitrary one-character combinations.
            const auto maximum_word_end = std::min(
                initial_sequence_input.size(), offset + std::size_t{4});
            for (std::size_t end = offset + 2; end <= maximum_word_end; ++end) {
                const auto source = initial_sequence_input.substr(offset, end - offset);
                const auto phrase_started = std::chrono::steady_clock::now();
                auto phrases = lexicon_.lookup_mixed_abbreviation_texts(
                    source, std::max<std::size_t>(64, beam_width));
                if (metrics != nullptr) {
                    metrics->lexicon_lookup_us += static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - phrase_started).count());
                    ++metrics->lexicon_lookup_count;
                }
                for (const auto& phrase : phrases) {
                    if (cancelled && cancelled()) return {};
                    if (phrase.syllables.size() != source.size() ||
                        phrase.source_segments.size() != source.size() ||
                        !std::all_of(phrase.source_segments.begin(),
                                     phrase.source_segments.end(),
                                     [](const std::string& segment) {
                                         return segment.size() == 1;
                                     }))
                        continue;
                    const auto phrase_score = candidate_unigram_score(phrase.frequency) +
                        kMixedAbbreviationPhraseBonus - kAbbreviationBasePenalty -
                        static_cast<std::int64_t>(mixed_completion_characters(
                            phrase.syllables, phrase.source_segments, false)) * kIncompleteCharacterPenalty;
                    for (const auto& state : chart[offset]) {
                        auto score = state.score + phrase_score;
                        if (!state.previous.empty())
                            score -= kAdditionalSegmentPenalty;
                        if (bigram_ != nullptr && !state.previous.empty())
                            score += bigram_->score(state.previous, phrase.text);
                        append_successor(chart[end], beam_width, state, phrase.text, score,
                            phrase.syllables.size(),
                            [&](SearchState& next) {
                                next.previous.assign(phrase.text);
                                ++next.segment_count;
                                next.segment_lengths.push_back(phrase.syllables.size());
                                for (const auto syllable : phrase.syllables)
                                    next.syllables.emplace_back(syllable);
                            }, metrics);
                    }
                }
            }
        }
        prune(chart.back(), beam_width);
        for (std::size_t consumed = 1; consumed < chart.size(); ++consumed) {
            for (auto state : chart[consumed]) {
                if (user_frequency_ != nullptr) {
                    state.score += user_frequency_->score(state.text);
                    if (contextual_ranking)
                        state.score += user_frequency_->contextual_score(
                            std::string_view(parsed.normalized_input).substr(0, consumed),
                            state.text);
                    if (contextual_ranking && !language_context.empty())
                        state.score += user_frequency_->language_context_score(
                            language_context,
                            std::string_view(parsed.normalized_input).substr(0, consumed),
                            state.text);
                }
                Candidate candidate{
                    std::move(state.text), std::move(state.syllables), state.score,
                    InputMatchKind::abbreviated_completion,
                    std::vector<std::string>(raw_segments.begin(),
                        raw_segments.begin() + static_cast<std::ptrdiff_t>(consumed)),
                    trailing_separator && consumed == initial_sequence_input.size()
                        ? parsed.normalized_input.size()
                        : consumed,
                    state.segment_count};
                candidate.segment_lengths = std::move(state.segment_lengths);
                store_candidate(std::move(candidate));
            }
        }
    }

    // If the leading syllable is complete, let the lexicon resolve the
    // remaining compact prefixes as a whole phrase. This covers inputs such
    // as "bugd" -> bu/gan/dang without enumerating and pruning thousands of
    // g*/d* parser combinations before dictionary evidence is available.
    if (cancelled && cancelled()) return {};
    const bool mixed_fallback = unique.size() == 0 || pure_initial_sequence;
    const auto mixed_lookup_started = std::chrono::steady_clock::now();
    const auto mixed_matches = !phonetic_assistance || correction_only ||
                               direct_mixed_candidate_found || exact_candidate_found
                                   ? std::vector<AbbreviatedLexiconTextMatch>{}
                                   : lexicon_.lookup_mixed_abbreviation_texts(
                                         parsed.normalized_input, mixed_limit);
    if (metrics != nullptr && phonetic_assistance && !correction_only &&
        !direct_mixed_candidate_found && !exact_candidate_found) {
        metrics->lexicon_lookup_us += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - mixed_lookup_started).count());
        ++metrics->lexicon_lookup_count;
    }
    bool mixed_abbreviation_candidate_found = direct_mixed_candidate_found ||
                                               pure_initial_sequence;
    for (auto match : mixed_matches) {
        if (cancelled && cancelled()) return {};
        // The initial beam pays its sentence-start penalty even for a whole
        // dictionary edge. Still submit the direct dictionary evidence: a
        // lower-scoring beam duplicate must not suppress the word's normal
        // lookup score merely because it happened to survive this budget.
        if (!pure_initial_sequence && unique.contains(match.text)) continue;
        std::size_t abbreviated_segments = 0;
        std::size_t exact_segments = 0;
        for (std::size_t index = 0; index < match.syllables.size(); ++index)
            if (match.source_segments[index].size() < match.syllables[index].size())
                ++abbreviated_segments;
            else
                ++exact_segments;
        const auto completion_characters = mixed_completion_characters(
            match.syllables, match.source_segments);
        const bool close_mixed_word = exact_segments != 0 &&
                                      completion_characters <= 2;
        if ((mixed_fallback && abbreviated_segments < 2) ||
            (!mixed_fallback && !close_mixed_word))
            continue;
        auto score = candidate_unigram_score(match.frequency) +
                     kMixedAbbreviationPhraseBonus - kAbbreviationBasePenalty -
                     static_cast<std::int64_t>(mixed_completion_characters(
                         match.syllables, match.source_segments, false)) *
                         kIncompleteCharacterPenalty;
        if (user_frequency_ != nullptr) {
            score += user_frequency_->score(match.text);
            if (contextual_ranking)
                score += user_frequency_->contextual_score(
                    parsed.normalized_input, match.text);
            if (contextual_ranking && !language_context.empty())
                score += user_frequency_->language_context_score(
                    language_context, parsed.normalized_input, match.text);
        }
        store_candidate(Candidate{std::string(match.text), own_syllables(match.syllables), score,
                                  InputMatchKind::abbreviated_completion,
                                  std::move(match.source_segments),
                                  parsed.normalized_input.size()});
        mixed_abbreviation_candidate_found = true;
    }

    // Whole-input abbreviation matches are only one candidate source. Keep a
    // leading-character source as well so compact input such as nji, wsm and
    // rwkyy can still populate the single-character side of a partitioned
    // page. Previously those inputs were filled entirely by whole words or
    // sentence compositions before Core had anything it could balance.
    if (mixed_abbreviation_candidate_found && !exact_candidate_found &&
        parsed.normalized_input.size() >= 2 &&
        parsed.normalized_input.find('\'') == std::string::npos &&
        parsed.normalized_input.front() >= 'a' &&
        parsed.normalized_input.front() <= 'z' &&
        vowels.find(parsed.normalized_input.front()) == std::string_view::npos) {
        const auto leading_source = std::string_view(parsed.normalized_input).substr(0, 1);
        const auto lookup_started = std::chrono::steady_clock::now();
        auto leading_entries = lexicon_.lookup_initial_texts(
            parsed.normalized_input.front(),
            std::max<std::size_t>(64, search_limit * 8));
        if (metrics != nullptr) {
            metrics->lexicon_lookup_us += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - lookup_started).count());
            ++metrics->lexicon_lookup_count;
        }
        for (const auto& entry : leading_entries) {
            if (cancelled && cancelled()) return {};
            if (utf8_character_count(entry.text) != 1) continue;
            auto score = candidate_unigram_score(entry.frequency) +
                         common_initial_seed_bonus(parsed.normalized_input.front(),
                                                   entry.text);
            if (user_frequency_ != nullptr) {
                score += user_frequency_->score(entry.text);
                if (contextual_ranking)
                    score += user_frequency_->contextual_score(
                        leading_source, entry.text);
                if (contextual_ranking && !language_context.empty())
                    score += user_frequency_->language_context_score(
                        language_context, leading_source, entry.text);
            }
            store_candidate(Candidate{
                std::string(entry.text), {std::string(entry.syllable)}, score,
                InputMatchKind::abbreviated_completion,
                {std::string(leading_source)}, leading_source.size()});
        }
    }

    auto candidates = unique.take();
    if (parsed.normalized_input.ends_with('\'')) {
        const auto separator = parsed.normalized_input.size() - 1;
        for (auto& candidate : candidates) {
            if (candidate.consumed_input_bytes == separator)
                candidate.consumed_input_bytes = parsed.normalized_input.size();
        }
    }
    const auto sort_started = std::chrono::steady_clock::now();
    const auto full_input_bytes = parsed.normalized_input.size();
    std::optional<Candidate> object_bridge;
    if (phonetic_assistance && !pure_initial_sequence)
        object_bridge = abbreviated_object_bridge(parsed, lexicon_, lookup_cache, cancelled);
    if (cancelled && cancelled()) return {};
    std::vector<Candidate> full;
    std::vector<Candidate> prefixes;
    for (auto& candidate : candidates) {
        if (candidate.consumed_input_bytes == full_input_bytes)
            full.push_back(std::move(candidate));
        else
            prefixes.push_back(std::move(candidate));
    }
    if (object_bridge) {
        apply_learned_preference(*object_bridge);
        const auto existing = std::find_if(full.begin(), full.end(), [&](const auto& row) { return row.text == object_bridge->text; });
        if (existing == full.end()) full.push_back(*object_bridge);
        else if (!existing->user_preferred() && existing->match_kind != InputMatchKind::exact &&
                 existing->score < object_bridge->score) *existing = *object_bridge;
    }
    if (phonetic_assistance)
        apply_shortest_segmentation_bonus(full, full_input_bytes);
    if (partition_page_size != 0)
        apply_exact_dictionary_sentence_penalty(full, full_input_bytes);
    std::sort(full.begin(), full.end(), score_less);
    // Keep no more than two whole dictionary words for one two-syllable
    // reading. A composition assembled from arbitrary single-character entries
    // is not a dictionary word: omit it when any whole word exists, otherwise
    // retain one fallback. This prevents both corpus noise and Beam permutations
    // from filling pages for inputs such as chan+wu or ni+jian.
    if (partition_page_size == 0 && !zero_lattice)
        limit_two_syllable_full_candidates(full);
    const bool preserve_learned_alternative = partition_page_size != 0 &&
        std::any_of(full.begin(), full.end(), [](const auto& candidate) { return candidate.user_preferred(); });
    std::optional<Candidate> coherent_sentence_alternative;
    std::unordered_set<std::string> dominant_endings;
    const auto preferred_source_segments = preferred_exact_path
        ? source_segments(parsed, *preferred_exact_path) : std::vector<std::string>{};
    const auto apply_cross_boundary_coherence = [this, &lookup_cache, preserve_learned_alternative, &object_bridge,
                                                &coherent_sentence_alternative, &dominant_endings,
                                                &preferred_source_segments, exact_path_count](Candidate& candidate) {
        constexpr std::size_t kMaximumPhraseCharacters = 4;
        const auto character_count = candidate.syllables.size();
        if (character_count < 3 ||
            utf8_character_count(candidate.text) != character_count)
            return;

        // A whole dictionary word covers its syllables at least as well as
        // a chain of dictionary fragments. Previously the whole-span edge was
        // always excluded below: exact words had a separate ordering guard,
        // but incomplete/mixed readings lost to arbitrary compositions solely
        // because those compositions received coverage evidence and words did
        // not. Validate against the lexicon (not a learned alias), and retain
        // the original completion/correction penalties in candidate.score.
        if (candidate.segment_count == 1 && !candidate.provisional_user_word) {
            std::vector<std::string_view> reading;
            reading.reserve(character_count);
            for (const auto& syllable : candidate.syllables)
                reading.push_back(syllable);
            if (const auto evidence = lookup_cache.phrase_score(reading, candidate.text)) {
                candidate.coherence_score = *evidence;
                candidate.score += *evidence;
                return;
            }
        }

        std::vector<std::size_t> boundaries;
        boundaries.reserve(character_count + 1);
        boundaries.push_back(0);
        for (std::size_t offset = 1; offset < candidate.text.size(); ++offset) {
            if ((static_cast<unsigned char>(candidate.text[offset]) & 0xc0U) != 0x80U)
                boundaries.push_back(offset);
        }
        boundaries.push_back(candidate.text.size());
        if (boundaries.size() != character_count + 1) return;

        std::vector<std::size_t> dictionary_boundaries;
        if (candidate.match_kind == InputMatchKind::exact && candidate.segment_count > 1) {
            std::size_t offset = 0;
            for (std::size_t index = 0; index + 1 < candidate.segment_lengths.size(); ++index) {
                offset += candidate.segment_lengths[index];
                // Require an existing multi-character fragment on at least
                // one side, not arbitrary all-character permutations.
                if (candidate.segment_lengths[index] >= 2 ||
                    candidate.segment_lengths[index + 1] >= 2)
                    dictionary_boundaries.push_back(offset);
            }
        }
        bool dictionary_bridge = false;
        std::vector<bool> dictionary_covered(character_count, false);
        std::vector<bool> prefix_dictionary_covered(character_count - 1, false);

        // Weighted interval scheduling over dictionary phrases gives a phrase
        // chain such as “以我” + “的想法” a continuity advantage without
        // repeatedly counting overlapping fragments such as every adjacent
        // pair in a noisy character sequence.
        constexpr auto unreachable = (std::numeric_limits<std::int64_t>::min)() / 4;
        std::vector<std::int64_t> best(character_count + 1, unreachable);
        best[0] = 0;
        std::vector<bool> dictionary_chain(character_count + 1, false);
        dictionary_chain[0] = true;
        std::optional<std::size_t> dominant_character;
        if (candidate.match_kind == InputMatchKind::exact && candidate.segment_lengths.size() >= 2 &&
            std::count(candidate.segment_lengths.begin(), candidate.segment_lengths.end(), std::size_t{1}) == 1) {
            std::size_t position = 0;
            for (const auto length : candidate.segment_lengths) {
                if (length == 1) {
                    const std::array<std::string_view, 1> reading{candidate.syllables[position]};
                    if (lookup_cache.dominant(reading, std::string_view(candidate.text).substr(
                            boundaries[position], boundaries[position + 1] - boundaries[position])))
                        dominant_character = position;
                    break;
                }
                position += length;
            }
        }
        const auto maximum_phrase = std::min(
            {kMaximumPhraseCharacters, character_count,
             lexicon_.maximum_reading_length()});
        for (std::size_t begin = 0; begin < character_count; ++begin) {
            if (best[begin] == unreachable) continue;
            // A single dominant standalone character alongside real words
            // is a legitimate construction, even without an overlapping
            // dictionary bigram. Keep half the unsupported-character cost:
            // this is bounded evidence, not a prefix whitelist or a free edge
            // for arbitrary character permutations.
            const bool bound_marker = (candidate.attached_aspect != 0 &&
                static_cast<std::size_t>(candidate.attached_aspect - 1) == begin) ||
                (candidate.attached_disposal != 0 && static_cast<std::size_t>(candidate.attached_disposal - 1) == begin) ||
                (candidate.attached_result != 0 && static_cast<std::size_t>(candidate.attached_result - 1) == begin);
            const auto singleton_score = bound_marker ? kMaximumBoundaryCoherenceBonus / 2 :
                dominant_character == begin ? -kUncoveredBoundaryCharacterPenalty / 2 : -kUncoveredBoundaryCharacterPenalty;
            best[begin + 1] = std::max(
                best[begin + 1],
                best[begin] + singleton_score);
            if (bound_marker) {
                if (dictionary_chain[begin]) dictionary_chain[begin + 1] = true;
                dictionary_covered[begin] = true;
                if (begin < prefix_dictionary_covered.size()) prefix_dictionary_covered[begin] = true;
            }
            std::vector<std::string_view> reading;
            reading.reserve(maximum_phrase);
            for (std::size_t end = begin + 1;
                 end <= character_count && end - begin <= maximum_phrase; ++end) {
                reading.push_back(candidate.syllables[end - 1]);
                if (end - begin < 2 || (begin == 0 && end == character_count))
                    continue;
                const auto expected = std::string_view(candidate.text).substr(
                    boundaries[begin], boundaries[end] - boundaries[begin]);
                const auto phrase_score = lookup_cache.phrase_score(reading, expected);
                // A missing word is not a zero-cost phrase edge: it must
                // retain the uncovered-character penalty instead of letting
                // unrelated fragments jump across unsupported text.
                if (!phrase_score) continue;
                if (dictionary_chain[begin]) dictionary_chain[end] = true;
                std::fill(dictionary_covered.begin() + begin, dictionary_covered.begin() + end, true);
                if (end < character_count)
                    std::fill(prefix_dictionary_covered.begin() + begin, prefix_dictionary_covered.begin() + end, true);
                // A long dictionary word followed by one character can also
                // be connected by a real two-character terminal word. Limit
                // this rescue to that layout: rewarding every two-character
                // overlap favors incidental names and shorter noisy splits.
                const bool terminal_word_overlap = end == character_count && end - begin == 2 &&
                    candidate.segment_lengths.size() >= 2 && candidate.segment_lengths.back() == 1 &&
                    candidate.segment_lengths[candidate.segment_lengths.size() - 2] >= 3;
                if ((end - begin >= 3 || terminal_word_overlap) &&
                    std::any_of(dictionary_boundaries.begin(), dictionary_boundaries.end(),
                        [begin, end](const auto boundary) { return begin < boundary && boundary < end; }))
                    dictionary_bridge = true;
                best[end] = std::max(best[end], best[begin] + *phrase_score);
            }
        }
        candidate.coherence_score = std::max<std::int64_t>(0, best.back());
        bool stable_terminal_prefix = false;
        // A dominant standalone ending must not lose all boundary coverage
        // merely because an incidental overlapping proper name exists only
        // for a weaker homophone. Infer dominance from this reading's actual
        // unigram distribution, not from a particle/character whitelist.
        if (candidate.match_kind == InputMatchKind::exact && candidate.segment_count > 1) {
            const std::array<std::string_view, 1> tail_reading{candidate.syllables.back()};
            const auto& endings = lookup_cache.lookup(tail_reading);
            std::uint32_t maximum = 0, runner_up = 0, frequency = 0;
            const auto tail = std::string_view(candidate.text).substr(boundaries[character_count - 1]);
            for (const auto& entry : endings) {
                if (entry.text == tail) frequency = std::max(frequency, entry.frequency);
                if (entry.frequency >= maximum) { runner_up = maximum; maximum = entry.frequency; }
                else runner_up = std::max(runner_up, entry.frequency);
            }
            if (maximum != 0 && static_cast<std::uint64_t>(maximum) >=
                    4ULL * std::max<std::uint32_t>(1, runner_up)) {
                if (frequency == maximum) dominant_endings.insert(candidate.text);
                stable_terminal_prefix = std::all_of(prefix_dictionary_covered.begin(), prefix_dictionary_covered.end(),
                    [](const bool covered) { return covered; });
                // Keep the original weighted phrase-chain score unchanged.
                // Only suppress the extra overlap rescue below: it must not
                // let a terminal place/name overturn an independently covered
                // prefix. Re-tokenizing that prefix gains no extra bridge.
            }
        }
        // A real overlapping phrase that crosses a selected word boundary
        // provides evidence the two fragments belong together only when the
        // matched multi-character words cover the entire text. A local match
        // must not reward unsupported leading/trailing character permutations.
        // A complete chain of non-overlapping multi-character words already
        // received its phrase scores. Overlapping dictionary substrings must
        // not count as another independent signal and overwhelm a stronger
        // homophone chain. Reserve bridge rescue for text that actually needs
        // overlapping words to cover its isolated characters.
        if (dictionary_bridge && !stable_terminal_prefix && !dictionary_chain.back() &&
            std::all_of(dictionary_covered.begin(), dictionary_covered.end(),
                        [](const bool covered) { return covered; })) {
            // An overlap can recover a coverage gap, but must not provide
            // more evidence than a non-overlapping chain. Otherwise splitting
            // one syllable can manufacture mutually incompatible word edges
            // and win on the strength of counting the same text twice.
            const auto full_coverage_score =
                kMaximumBoundaryCoherenceBonus * static_cast<std::int64_t>(character_count) / 2;
            candidate.coherence_score = std::min(full_coverage_score,
                candidate.coherence_score + kMaximumBoundaryCoherenceBonus * 2);
        }
        if (object_bridge && candidate.text == object_bridge->text && candidate.syllables == object_bridge->syllables &&
            candidate.source_segments == object_bridge->source_segments) {
            // A validated V–O dependency and its typed grammatical marker
            // cover the same positions as a contiguous dictionary chain.
            candidate.coherence_score = std::max(candidate.coherence_score,
                kMaximumBoundaryCoherenceBonus * static_cast<std::int64_t>(character_count) / 2);
        }
        candidate.score += candidate.coherence_score;
        // Only truly uncovered endings weaken the parser prior. A terminal
        // overlapping word (e.g. a verb + complement) is real evidence too.
        if (exact_path_count > 1 && candidate.match_kind == InputMatchKind::exact &&
            candidate.source_segments == preferred_source_segments &&
            candidate.segment_lengths.size() >= 2 && candidate.segment_lengths.front() >= 2 &&
            candidate.segment_lengths.back() == 1 && !dictionary_covered.back()) {
            const auto scale = character_count > 5 ? character_count - 4 : 1;
            candidate.score -= kPreferredExactSegmentationBonus / static_cast<std::int64_t>(scale * 4);
        }
        if (preserve_learned_alternative && candidate.match_kind == InputMatchKind::exact &&
            candidate.segment_count > 1 && candidate.coherence_score > 0 &&
            (!coherent_sentence_alternative || score_less(candidate, *coherent_sentence_alternative)))
            coherent_sentence_alternative = candidate;
    };
    // Only the candidates already close enough to reach the visible/model
    // comparison set need the more detailed phrase-chain pass.
    const auto coherence_limit = std::min(
        full.size(), std::max<std::size_t>(16, limit * 2));
    std::vector<bool> coherence_scored(full.size(), false);
    for (std::size_t index = 0; index < coherence_limit; ++index) {
        if (cancelled && cancelled()) return {};
        apply_cross_boundary_coherence(full[index]);
        coherence_scored[index] = true;
    }
    if (object_bridge) {
        const auto row = std::find_if(full.begin() + static_cast<std::ptrdiff_t>(coherence_limit), full.end(),
            [&](const auto& candidate) { return candidate.text == object_bridge->text; });
        if (row != full.end()) {
            apply_cross_boundary_coherence(*row);
            coherence_scored[static_cast<std::size_t>(row - full.begin())] = true;
        }
    }
    if (expose_long_alternatives) {
        std::vector<std::string> scored_segmentations;
        for (std::size_t index = 0; index < coherence_limit; ++index) {
            if (full[index].match_kind == InputMatchKind::exact)
                scored_segmentations.push_back(candidate_structure_key(full[index]));
        }
        for (std::size_t index = coherence_limit; index < full.size(); ++index) {
            if (cancelled && cancelled()) return {};
            if (full[index].match_kind != InputMatchKind::exact) continue;
            auto key = candidate_structure_key(full[index]);
            if (std::find(scored_segmentations.begin(), scored_segmentations.end(), key) !=
                scored_segmentations.end()) continue;
            scored_segmentations.push_back(std::move(key));
            apply_cross_boundary_coherence(full[index]);
            coherence_scored[index] = true;
            if (scored_segmentations.size() >= exact_path_limit) break;
        }
    }
    if (exact_paths_added > 1 || zero_lattice) {
        // A high-frequency reading can fill the raw top-N pool with character
        // permutations. Reserve a bounded comparison slice for every exact
        // source reading, including short inputs. Otherwise increasing the
        // page/search budget can hide an entire dictionary-backed phrase chain.
        constexpr std::size_t representatives_per_reading = 2;
        std::vector<std::pair<std::vector<std::string>, std::size_t>> readings;
        const auto count_for = [&readings](const Candidate& candidate) -> std::size_t& {
            const auto found = std::find_if(readings.begin(), readings.end(), [&](const auto& item) {
                return item.first == candidate.source_segments;
            });
            if (found != readings.end()) return found->second;
            readings.emplace_back(candidate.source_segments, 0);
            return readings.back().second;
        };
        const auto eligible = [zero_lattice](const Candidate& candidate) {
            return zero_lattice || candidate.match_kind == InputMatchKind::exact;
        };
        for (std::size_t index = 0; index < full.size(); ++index) {
            if (coherence_scored[index] && eligible(full[index]))
                ++count_for(full[index]);
        }
        for (std::size_t index = coherence_limit; index < full.size(); ++index) {
            if (cancelled && cancelled()) return {};
            auto& candidate = full[index];
            if (coherence_scored[index] || !eligible(candidate)) continue;
            auto& count = count_for(candidate);
            if (count >= representatives_per_reading) continue;
            apply_cross_boundary_coherence(candidate);
            ++count;
            if (readings.size() >= (zero_lattice ? 8 : exact_paths_added) &&
                std::all_of(readings.begin(), readings.end(), [](const auto& item) {
                    return item.second >= representatives_per_reading;
                })) break;
        }
    }
    if (zero_lattice) {
        // Collect paths from the bounded, scored beam before display pruning.
        // Assisted input can provide the answer, but cannot displace an exact
        // reading. Reserve room for distinct readings and then fill by score.
        const bool has_exact = std::any_of(full.begin(), full.end(), [](const Candidate& row) {
            return row.match_kind == InputMatchKind::exact;
        });
        std::stable_sort(full.begin(), full.end(), score_less);
        std::vector<std::vector<std::string>> readings;
        std::vector<std::size_t> selected, reserve;
        for (std::size_t i = 0; i < full.size(); ++i) {
            const auto& row = full[i];
            if ((has_exact && row.match_kind != InputMatchKind::exact) ||
                row.text.empty() || utf8_character_count(row.text) > 48 ||
                row.text.find_first_of("\r\n\t") != std::string::npos) continue;
            if (std::find(readings.begin(), readings.end(), row.source_segments) == readings.end() &&
                selected.size() < (limit + 1) / 2) {
                readings.push_back(row.source_segments);
                selected.push_back(i);
            } else if (reserve.size() < limit) reserve.push_back(i);
            if (selected.size() == (limit + 1) / 2 && reserve.size() == limit) break;
        }
        const auto extra = std::min(limit - selected.size(), reserve.size());
        selected.insert(selected.end(), reserve.begin(), reserve.begin() + static_cast<std::ptrdiff_t>(extra));
        std::sort(selected.begin(), selected.end());
        std::vector<Candidate> lattice;
        lattice.reserve(selected.size());
        for (const auto index : selected) lattice.push_back(std::move(full[index]));
        return lattice;
    }
    const auto sentence_less = [](const Candidate& left, const Candidate& right) {
        if (left.user_preferred() != right.user_preferred())
            return left.user_preferred();
        const auto full_dictionary_word = [](const Candidate& candidate) {
            return candidate.match_kind == InputMatchKind::exact &&
                   !candidate.provisional_user_word &&
                   candidate.segment_count == 1 &&
                   utf8_character_count(candidate.text) ==
                       candidate.syllables.size();
        };
        if (full_dictionary_word(left) != full_dictionary_word(right))
            return full_dictionary_word(left);
        constexpr std::int64_t kCoherenceDecisionMargin = 3'000;
        if (left.segment_count > 1 && right.segment_count > 1) {
            // Alternative exact splits may produce different character counts.
            // Equal coverage must not prefer extra characters merely because
            // they can collect more evidence. Retain the previous margin for
            // equal lengths, comparing density on the shorter-length scale.
            const auto left_size = static_cast<std::int64_t>(left.syllables.size());
            const auto right_size = static_cast<std::int64_t>(right.syllables.size());
            const auto difference =
                (left.coherence_score * right_size - right.coherence_score * left_size) /
                std::max<std::int64_t>(1, std::max(left_size, right_size));
            if (difference >= kCoherenceDecisionMargin) return true;
            if (difference <= -kCoherenceDecisionMargin) return false;
        }
        return score_less(left, right);
    };
    std::sort(full.begin(), full.end(), sentence_less);
    // Compare complete alternative readings before sentence pruning as well
    // as after layout. Otherwise a stronger score can be discarded by the
    // coverage-density tier and the final partition merger cannot recover it.
    // Reuse the existing stable scoring band; keep within-reading homophone
    // ordering, hidden-tail handling and destination-slot metadata consistent.
    // Legacy (unpartitioned) long-sentence pruning keeps its stricter quality
    // gate; only short alternative readings need the same early comparison.
    const bool short_exact_reading = std::any_of(full.begin(), full.end(), [](const Candidate& value) {
        return value.match_kind == InputMatchKind::exact && value.syllables.size() <= 5;
    });
    if (phonetic_assistance && (partition_page_size != 0 || short_exact_reading))
        rank_full_input_segmentations(full, full_input_bytes);
    // A pinyin boundary interpretation is a source, not a homophone. Count
    // only word-backed, near-score sources already produced by the bounded
    // search; never turn every parser path or character product into a quota.
    std::unordered_set<std::string> qualified_readings;
    const auto primary_reading = full.empty() ? std::string{} : sentence_reading_key(full.front());
    if (!full.empty()) qualified_readings.insert(primary_reading);
    const auto dominant_leading_character_word = [&lookup_cache](const Candidate& candidate) {
        // A common character followed by an intact word is an independent
        // exact reading too. Requiring a multi-character *first* token (or
        // complete phrase-chain coverage) discards this layout whenever a
        // longer, fully word-covered split wins the coherence comparison.
        // Admit only the strongest character and strongest trailing word of
        // their actual readings, not arbitrary character/word permutations.
        if (candidate.match_kind != InputMatchKind::exact || candidate.segment_count != 2 ||
            candidate.segment_lengths.size() != 2 || candidate.segment_lengths.front() != 1 ||
            candidate.segment_lengths.back() < 2 ||
            candidate.segment_lengths.back() + 1 != candidate.syllables.size()) return false;
        const auto head = utf8_first_character(candidate.text);
        const std::array<std::string_view, 1> head_reading{candidate.syllables.front()};
        if (!lookup_cache.dominant(head_reading, head)) return false;
        std::vector<std::string_view> tail_reading;
        for (std::size_t i = 1; i < candidate.syllables.size(); ++i)
            tail_reading.push_back(candidate.syllables[i]);
        return lookup_cache.dominant(tail_reading, std::string_view(candidate.text).substr(head.size()));
    };
    for (const auto& candidate : full) {
        if (candidate.consumed_input_bytes != full_input_bytes || candidate.syllables.size() < 3 ||
            candidate.source_segments.size() != candidate.syllables.size() ||
            utf8_character_count(candidate.text) != candidate.syllables.size() ||
            candidate.match_kind != full.front().match_kind ||
            candidate.score + kAlternativeSegmentationPromotionMargin < full.front().score) continue;
        const bool anchored_word = candidate.segment_count == 1 || candidate.user_preferred() ||
            (!candidate.segment_lengths.empty() && candidate.segment_lengths.front() >= 2) ||
            candidate.coherence_score >= kMaximumBoundaryCoherenceBonus * static_cast<std::int64_t>(candidate.syllables.size()) / 2 ||
            dominant_leading_character_word(candidate);
        if (!anchored_word) continue;
        if (candidate.segment_count == 1 || candidate.coherence_score > 0 ||
            std::any_of(candidate.segment_lengths.begin(), candidate.segment_lengths.end(), [](const auto length) { return length >= 2; }))
            qualified_readings.insert(sentence_reading_key(candidate));
    }
    for (auto& candidate : full)
        candidate.qualified_sentence_reading = qualified_readings.contains(sentence_reading_key(candidate));
    if (coherent_sentence_alternative)
        coherent_sentence_alternative->qualified_sentence_reading = qualified_readings.contains(sentence_reading_key(*coherent_sentence_alternative));
    std::vector<Candidate> segmentation_alternatives;
    std::unordered_map<std::string, Candidate> reading_leaders;
    std::unordered_map<std::string, std::size_t> reading_counts;
    for (const auto& candidate : full) {
        const auto key = sentence_reading_key(candidate);
        if (key == primary_reading || !candidate.qualified_sentence_reading || candidate.segment_count < 2 ||
            candidate.syllables.size() < 3 || utf8_character_count(candidate.text) != candidate.syllables.size()) continue;
        auto& count = reading_counts[key];
        if (count >= 2) continue;
        if (count != 0) {
            const auto& first = reading_leaders.at(key);
            const auto first_tail = std::string_view(first.text).substr(utf8_first_character(first.text).size());
            const auto other_tail = std::string_view(candidate.text).substr(utf8_first_character(candidate.text).size());
            if (first_tail == other_tail || candidate.segment_count > first.segment_count ||
                std::abs(first.coherence_score - candidate.coherence_score) > kSecondSentenceCoherenceMargin ||
                std::abs(first.score - candidate.score) > kSecondSentenceScoreMargin ||
                (first.syllables.size() >= 5 && redundant_sentence_variant(first.text, candidate.text))) continue;
        } else reading_leaders.emplace(key, candidate);
        segmentation_alternatives.push_back(candidate); ++count;
    }
    std::optional<Candidate> terminal_alternative;
    if (!full.empty() && full.front().segment_count > 1 && full.front().syllables.size() >= 3) {
        const auto head_bounds = utf8_boundaries(full.front().text);
        const auto head = std::string_view(full.front().text).substr(0, head_bounds[head_bounds.size() - 2]);
        for (const auto& candidate : full) {
            if (candidate.text == full.front().text || !dominant_endings.contains(candidate.text) ||
                candidate.score + kSecondSentenceScoreMargin < full.front().score ||
                candidate.coherence_score + kSecondSentenceCoherenceMargin < full.front().coherence_score ||
                candidate.syllables != full.front().syllables || candidate.source_segments != full.front().source_segments) continue;
            const auto bounds = utf8_boundaries(candidate.text);
            if (std::string_view(candidate.text).substr(0, bounds[bounds.size() - 2]) == head) {
                terminal_alternative = candidate; break;
            }
        }
    }
    // Expiring a one-off preference removes its boost, not the user's word.
    // Keep one independently recalled full word available when the sentence
    // budget below discards weaker homophone compositions of the same input.
    const auto recalled_user_word = std::find_if(full.begin(), full.end(), [](const Candidate& value) {
        return value.user_lexicon && value.segment_count == 1 &&
               utf8_character_count(value.text) == value.syllables.size();
    });
    std::optional<Candidate> retained_user_word;
    if (recalled_user_word != full.end()) retained_user_word = *recalled_user_word;
    // Prefer a whole-dictionary correction over generated
    // character/phrase permutations of that same repaired reading. Such
    // permutations otherwise enter the sentence partition ahead of the
    // complete word, undoing the minimal-edit repair during layout. Corpus
    // frequencies of multiple fragments are not comparable to one whole word.
    std::vector<Candidate> corrected_words;
    for (const auto& candidate : full) {
        if (candidate.match_kind == InputMatchKind::corrected &&
            candidate.segment_count == 1 && candidate.syllables.size() >= 3 &&
            utf8_character_count(candidate.text) == candidate.syllables.size())
            corrected_words.push_back(candidate);
    }
    if (!corrected_words.empty()) {
        std::erase_if(full, [&corrected_words](const Candidate& candidate) {
            return candidate.match_kind == InputMatchKind::corrected &&
                candidate.segment_count > 1 && !candidate.user_lexicon &&
                std::any_of(corrected_words.begin(), corrected_words.end(), [&](const auto& word) {
                    return word.syllables == candidate.syllables &&
                           word.source_segments == candidate.source_segments;
                });
        });
    }
    std::vector<Candidate> model_seeds;
    std::optional<Candidate> boundary_sentence_alternative;
    if (!full.empty() &&
        full.front().syllables.size() >= 3) {
        constexpr std::size_t kMaximumModelStructures = 24;
        const auto& reference = full.front();
        std::unordered_set<std::string_view> texts;
        texts.reserve(kMaximumModelStructures);
        if (pure_initial_sequence) {
            // Keep a bounded continuation family of the strongest existing
            // dictionary prefix. A strict all-non-single quota must not keep
            // only unrelated whole words and erase the common prefix's
            // word/phrase+character interpretations before model ranking.
            const Candidate* prefix_anchor = nullptr;
            for (const auto& prefix : prefixes) {
                if (prefix.segment_count != 1 || utf8_character_count(prefix.text) < 2 ||
                    prefix.consumed_input_bytes >= full_input_bytes) continue;
                if (!prefix_anchor || score_less(prefix, *prefix_anchor)) prefix_anchor = &prefix;
            }
            if (prefix_anchor) for (const bool composed : {false, true}) {
                for (const auto& candidate : full) {
                    if (model_seeds.size() >= 2) break;
                    if ((candidate.segment_count > 1) != composed ||
                        candidate.match_kind != InputMatchKind::abbreviated_completion ||
                        candidate.text == prefix_anchor->text || !candidate.text.starts_with(prefix_anchor->text)) continue;
                    if (texts.insert(candidate.text).second) model_seeds.push_back(candidate);
                }
            }
            // A bounded raw-frequency dictionary slice can otherwise erase
            // every phrase+character sentence before the model sees it.
            // Fill remaining reserved slots with generated word-backed
            // compositions; never seed all-character products.
            for (const auto& candidate : full) {
                if (model_seeds.size() >= 2) break;
                if (candidate.match_kind != InputMatchKind::abbreviated_completion ||
                    candidate.segment_count < 2 ||
                    std::none_of(candidate.segment_lengths.begin(), candidate.segment_lengths.end(),
                        [](const auto length) { return length >= 2; }) ||
                    utf8_character_count(candidate.text) != candidate.syllables.size()) continue;
                if (texts.insert(candidate.text).second) model_seeds.push_back(candidate);
                if (model_seeds.size() == 2) break;
            }
        }
        // Recall one representative per exact reading before spending the
        // remaining model budget on homophones of the highest-scoring split.
        // Otherwise a preferred split can consume every hidden slot.
        std::vector<std::vector<std::string>> readings;
        for (const auto& candidate : full) {
            if (candidate.match_kind != InputMatchKind::exact ||
                candidate.consumed_input_bytes != full_input_bytes ||
                std::find(readings.begin(), readings.end(), candidate.source_segments) != readings.end()) continue;
            readings.push_back(candidate.source_segments);
            if (texts.insert(candidate.text).second) model_seeds.push_back(candidate);
            if (readings.size() >= exact_path_limit) break;
        }
        // Word-boundary ambiguity is not a homophone permutation. A pair of
        // names/words can otherwise exhaust the pool before a common
        // character + word + character reading reaches the language model.
        // Reserve only the strongest representative of each different token
        // layout; keep ordinary same-layout lexical confidence checks below.
        // The bounded, hidden pool does not increase visible sentence quotas.
        std::vector<std::vector<std::size_t>> layouts{reference.segment_lengths};
        std::vector<std::size_t> reference_boundaries;
        std::size_t reference_offset = 0;
        for (const auto length : reference.segment_lengths) {
            reference_offset += length;
            reference_boundaries.push_back(reference_offset);
        }
        for (const auto& candidate : full) {
            if (layouts.size() >= 8) break;
            if (candidate.match_kind != InputMatchKind::exact ||
                candidate.source_segments != reference.source_segments ||
                candidate.syllables != reference.syllables ||
                candidate.segment_count < 2 ||
                candidate.segment_count > reference.segment_count + 1 ||
                std::none_of(candidate.segment_lengths.begin(), candidate.segment_lengths.end(),
                    [](const auto length) { return length >= 2; }) ||
                std::find(layouts.begin(), layouts.end(), candidate.segment_lengths) != layouts.end())
                continue;
            std::size_t offset = 0;
            bool crosses_boundary = false;
            for (const auto length : candidate.segment_lengths) {
                const auto end = offset + length;
                crosses_boundary |= std::any_of(reference_boundaries.begin(), reference_boundaries.end(),
                    [offset, end](const auto boundary) { return offset < boundary && boundary < end; });
                offset = end;
            }
            // The text accumulator may have kept a higher-unigram spelling
            // of the same text using smaller tokens. Validate overlapping
            // words against the dictionary rather than trusting that one
            // retained tokenization as the only possible explanation.
            if (!crosses_boundary && utf8_character_count(candidate.text) == candidate.syllables.size()) {
                const auto boundaries = utf8_boundaries(candidate.text);
                for (std::size_t begin = 0; begin < candidate.syllables.size() && !crosses_boundary; ++begin) {
                    std::vector<std::string_view> reading;
                    for (std::size_t end = begin + 1; end <= candidate.syllables.size() && end - begin <= 4; ++end) {
                        reading.push_back(candidate.syllables[end - 1]);
                        if (end - begin < 2 || (begin == 0 && end == candidate.syllables.size()) ||
                            std::none_of(reference_boundaries.begin(), reference_boundaries.end(),
                                [begin, end](const auto boundary) { return begin < boundary && boundary < end; })) continue;
                        if (lookup_cache.phrase_score(reading, std::string_view(candidate.text).substr(
                                boundaries[begin], boundaries[end] - boundaries[begin]))) {
                            crosses_boundary = true;
                            break;
                        }
                    }
                }
            }
            // Merely splitting an intact phrase into smaller tokens is not
            // independent evidence and must not undo the noise filter.
            if (!crosses_boundary) continue;
            layouts.push_back(candidate.segment_lengths);
            if (!boundary_sentence_alternative && candidate.segment_count > reference.segment_count)
                boundary_sentence_alternative = candidate;
            if (texts.insert(candidate.text).second) model_seeds.push_back(candidate);
        }
        for (const auto& candidate : full) {
            if (candidate.consumed_input_bytes != full_input_bytes) continue;
            // A model rank is not evidence that an arbitrarily fragmented
            // homophone sequence is a valid alternative. Keep genuine source
            // readings and learned words, but do not let a much weaker split
            // of the same exact reading bypass the visible sentence budget.
            if (!candidate.user_preferred() && reference.match_kind == InputMatchKind::exact &&
                reference.score - candidate.score >= kAlternativeSegmentationPromotionMargin &&
                (candidate.match_kind != InputMatchKind::exact ||
                 (candidate.source_segments == reference.source_segments &&
                  candidate.syllables == reference.syllables &&
                  candidate.segment_count > reference.segment_count)))
                continue;
            if (!texts.insert(candidate.text).second) continue;
            model_seeds.push_back(candidate);
            if (model_seeds.size() == kMaximumModelStructures) break;
        }
    }
    if (pure_initial_sequence && partition_page_size == 0) {
        std::size_t composed = 0;
        std::erase_if(full, [&composed](const Candidate& candidate) {
            return candidate.segment_count > 1 && ++composed > 2;
        });
    }
    // Long compact input may expose a second segmentation, but a noisier
    // composition from the winning segmentation must not consume that slot.
    // Preserve equal-complexity dictionary variants such as 自定/自订; skip a
    // candidate such as 一宽高度自定义 when it needs more lexicon fragments
    // than 一款高度自定义.
    if (expose_long_alternatives && full.size() > 1) {
        const auto first_segments = full.front().source_segments;
        const auto first_segment_count = full.front().segment_count;
        const auto first_segment_lengths = full.front().segment_lengths;
        const auto first_text = full.front().text;
        std::vector<Candidate> selected;
        selected.reserve(2);
        selected.push_back(std::move(full.front()));
        const auto lexical_variant = std::find_if(
            full.begin() + 1, full.end(), [&](const Candidate& candidate) {
                return candidate.source_segments == first_segments &&
                       candidate.segment_lengths == first_segment_lengths &&
                       candidate.segment_count == first_segment_count &&
                       utf8_difference_count(first_text, candidate.text) == 1;
            });
        auto alternative = lexical_variant;
        if (alternative == full.end()) {
            alternative = std::find_if(
                full.begin() + 1, full.end(), [&](const Candidate& candidate) {
                    return candidate.source_segments != first_segments &&
                           candidate.segment_lengths != first_segment_lengths;
                });
        }
        if (alternative == full.end()) {
            alternative = std::find_if(
                full.begin() + 1, full.end(), [&](const Candidate& candidate) {
                    return candidate.source_segments != first_segments;
                });
        }
        if (alternative == full.end()) {
            alternative = std::find_if(
                full.begin() + 1, full.end(), [&](const Candidate& candidate) {
                    return candidate.segment_count <= first_segment_count;
                });
        }
        if (alternative != full.end())
            selected.push_back(std::move(*alternative));
        full = std::move(selected);
    }
    std::sort(prefixes.begin(), prefixes.end(), [](const Candidate& left,
                                                   const Candidate& right) {
        if (left.consumed_input_bytes != right.consumed_input_bytes)
            return left.consumed_input_bytes > right.consumed_input_bytes;
        return score_less(left, right);
    });
    const auto exact = std::find_if(full.begin(), full.end(), [](const Candidate& candidate) {
        return candidate.match_kind == InputMatchKind::exact;
    });
    if (exact != full.end() && exact != full.begin() &&
        (full.empty() || !full.front().user_preferred()))
        std::rotate(full.begin(), exact, exact + 1);

    std::vector<Candidate> ordered;
    ordered.reserve(full.size() + prefixes.size());
    const bool multiword_input = !pure_initial_sequence && !full.empty() &&
                                 full.front().syllables.size() >= 3;
    if (multiword_input) {
        auto bound_head = preferred_exact_path && !zero_lattice &&
                full.front().match_kind == InputMatchKind::exact
            ? bound_head_alternative(parsed, *preferred_exact_path, lookup_cache)
            : std::nullopt;
        if (bound_head) {
            // Reuse an existing candidate's score (including user evidence)
            // when the beam already produced this exact reading.
            const auto existing = std::find_if(full.begin(), full.end(), [&](const auto& candidate) {
                return candidate.text == bound_head->text && candidate.source_segments == bound_head->source_segments &&
                       candidate.match_kind == InputMatchKind::exact && candidate.consumed_input_bytes == full_input_bytes;
            });
            if (existing != full.end()) *bound_head = *existing;
            else apply_cross_boundary_coherence(*bound_head);
            bound_head->validated_bound_head = true;
            bound_head->qualified_sentence_reading = true;
        }
        // Long input is not evidence that an arbitrary second composition is
        // useful. Apply the same quality gate after selecting long alternatives.
        std::size_t sentence_count = 1;
        if (full.size() >= 2) {
            const auto& first = full[0];
            const auto& second = full[1];
            const auto exact_full_dictionary_word = [](const Candidate& candidate) {
                return candidate.match_kind == InputMatchKind::exact &&
                       !candidate.provisional_user_word &&
                       candidate.segment_count == 1 &&
                       utf8_character_count(candidate.text) ==
                           candidate.syllables.size();
            };
            const auto coherence_gap = first.coherence_score >= second.coherence_score
                ? first.coherence_score - second.coherence_score
                : second.coherence_score - first.coherence_score;
            const auto score_gap = first.score >= second.score
                ? first.score - second.score : second.score - first.score;
            const auto first_head = utf8_first_character(first.text);
            const auto second_head = utf8_first_character(second.text);
            const auto first_tail = std::string_view(first.text).substr(first_head.size());
            const auto second_tail = std::string_view(second.text).substr(second_head.size());
            // A homophone substitution followed by the identical suffix is a
            // generated variant, not a useful second sentence. A genuinely
            // different sentence may occupy the second slot when both scores
            // remain close enough.
            if ((exact_full_dictionary_word(first) &&
                 exact_full_dictionary_word(second)) ||
                (first_tail != second_tail &&
                 (first.syllables.size() < 5 || !redundant_sentence_variant(first.text, second.text)) &&
                 second.segment_count <= first.segment_count &&
                 coherence_gap <= kSecondSentenceCoherenceMargin &&
                 score_gap <= kSecondSentenceScoreMargin))
                sentence_count = 2;
        }
        for (std::size_t index = 0; index < sentence_count; ++index)
            ordered.push_back(std::move(full[index]));
        if (terminal_alternative) {
            if (ordered.size() == 1) ordered.push_back(std::move(*terminal_alternative));
            else if (!ordered[1].user_preferred()) ordered[1] = std::move(*terminal_alternative);
        }
        if (mixed_particle_text && std::none_of(ordered.begin(), ordered.end(), [&](const auto& value) {
                return value.text == *mixed_particle_text;
            })) {
            const auto particle = std::find_if(full.begin() + static_cast<std::ptrdiff_t>(sentence_count), full.end(),
                [&](const auto& value) { return value.text == *mixed_particle_text; });
            if (particle != full.end()) {
                // A full dictionary word uses the word pool, not the
                // composition reserve. Preserve it alongside the alternative.
                if (ordered.size() == 1 || ordered[1].segment_count == 1)
                    ordered.push_back(std::move(*particle));
                else if (!ordered[1].user_preferred() && ordered[1].segment_count > 1)
                    ordered[1] = std::move(*particle);
            }
        }

        // Keep one independently supported boundary interpretation selectable
        // even without an external model. Do not displace an existing second
        // coherent sentence here; other qualified readings are added below.
        if (ordered.size() == 1 && boundary_sentence_alternative &&
            boundary_sentence_alternative->text != ordered.front().text)
            ordered.push_back(std::move(*boundary_sentence_alternative));

        if (retained_user_word && std::none_of(ordered.begin(), ordered.end(),
                [&](const Candidate& value) { return value.text == retained_user_word->text; })) {
            // Do not restore a permanent first-place preference or enlarge the
            // two-item long-candidate budget. The current leading result stays.
            if (ordered.size() == 2) ordered.back() = std::move(*retained_user_word);
            else ordered.push_back(std::move(*retained_user_word));
        }

        if (bound_head) {
            const auto already_visible = std::find_if(ordered.begin(), ordered.end(), [&](const auto& candidate) {
                return candidate.text == bound_head->text &&
                    candidate.source_segments == bound_head->source_segments;
            });
            const auto& first = ordered.front();
            const auto same_body = first.source_segments == bound_head->source_segments &&
                std::string_view(first.text).substr(utf8_first_character(first.text).size()) ==
                std::string_view(bound_head->text).substr(utf8_first_character(bound_head->text).size());
            // Correct a standalone head homophone in an otherwise identical
            // sentence, but don't demote a real whole word or a learned entry.
            if (already_visible != ordered.end()) {
                if (already_visible->segment_count > 1) {
                    already_visible->validated_bound_head = true;
                    already_visible->qualified_sentence_reading = true;
                }
            } else if (same_body && first.segment_count > 1 &&
                !first.segment_lengths.empty() && first.segment_lengths.front() == 1 &&
                !first.user_lexicon) {
                ordered.front() = std::move(*bound_head);
            } else if (ordered.size() == 1) {
                ordered.push_back(std::move(*bound_head));
            } else if (ordered[1].segment_count > 1 && !ordered[1].user_lexicon) {
                ordered[1] = std::move(*bound_head);
            }
        }

        std::unordered_map<std::string, std::size_t> visible_readings;
        for (const auto& candidate : ordered)
            if (candidate.segment_count > 1) ++visible_readings[sentence_reading_key(candidate)];
        for (auto& candidate : segmentation_alternatives) {
            auto& count = visible_readings[sentence_reading_key(candidate)];
            if (count >= 2 || std::any_of(ordered.begin(), ordered.end(), [&](const auto& existing) {
                return existing.text == candidate.text && existing.consumed_input_bytes == candidate.consumed_input_bytes;
            })) continue;
            ordered.push_back(std::move(candidate)); ++count;
        }

        const auto leading_text = utf8_first_character(ordered.front().text);
        std::vector<Candidate> initial_characters;
        std::vector<Candidate> repeated_initial;
        std::vector<Candidate> matching_prefixes;
        std::vector<Candidate> other_prefixes;
        for (auto& candidate : prefixes) {
            if (candidate.syllables.size() == 1 &&
                utf8_character_count(candidate.text) == 1) {
                if (candidate.text == leading_text)
                    repeated_initial.push_back(std::move(candidate));
                else
                    initial_characters.push_back(std::move(candidate));
            } else if (candidate.syllables.size() == 2 &&
                       std::string_view(ordered.front().text).starts_with(
                           candidate.text)) {
                matching_prefixes.push_back(std::move(candidate));
            } else {
                other_prefixes.push_back(std::move(candidate));
            }
        }
        std::sort(initial_characters.begin(), initial_characters.end(), score_less);
        // Put the most useful partial commit from the winning sentence near
        // that sentence, followed by its first character. This keeps 这款/这
        // reachable without allowing every nested prefix to fill the page.
        const bool promoted_leading_word = !matching_prefixes.empty();
        if (promoted_leading_word) {
            ordered.push_back(std::move(matching_prefixes.front()));
            matching_prefixes.erase(matching_prefixes.begin());
        }
        if (promoted_leading_word && !repeated_initial.empty()) {
            ordered.push_back(std::move(repeated_initial.front()));
            repeated_initial.erase(repeated_initial.begin());
        }
        std::size_t initial_index = 0;
        if (!promoted_leading_word && !repeated_initial.empty()) {
            // The caller asks for one look-ahead candidate beyond its visible
            // page. Preserve the normal frequency order, but reserve the last
            // visible position for the character already used by the winning
            // sentence so it cannot disappear behind every homophone.
            const auto before_leading = limit > ordered.size() + 2
                ? std::min(initial_characters.size(),
                           limit - ordered.size() - 2)
                : std::size_t{0};
            while (initial_index < before_leading)
                ordered.push_back(std::move(initial_characters[initial_index++]));
            ordered.push_back(std::move(repeated_initial.front()));
            repeated_initial.erase(repeated_initial.begin());
        }
        while (initial_index < initial_characters.size())
            ordered.push_back(std::move(initial_characters[initial_index++]));
        for (auto& candidate : matching_prefixes)
            ordered.push_back(std::move(candidate));
        for (auto& candidate : other_prefixes)
            ordered.push_back(std::move(candidate));
    } else {
        for (auto& candidate : full) ordered.push_back(std::move(candidate));
        for (auto& candidate : prefixes) ordered.push_back(std::move(candidate));
    }
    // The pure-initial branch already groups complete abbreviation matches
    // ahead of prefix commits. The general word-length reorder intentionally
    // preserves only its first leading whole-input candidate, which would
    // recreate the old one-double-initial-candidate limit.
    if (!pure_initial_sequence && !multiword_input)
        prioritize_two_character_words(ordered);
    // Reserve one early dictionary slot for the strongest alternative exact
    // segmentation. Otherwise a valid high-frequency word such as min'gan can
    // be generated but buried behind every ming'an word and composition. Keep
    // the preferred split at index zero so the preview and first candidate stay
    // stable for inputs such as wan'an and nan'an.
    if (!pure_initial_sequence && !multiword_input)
        promote_alternative_exact_segmentation(ordered, full_input_bytes);
    if (partition_page_size != 0) {
        const auto sentence_capacity = sentence_candidate_limit(ordered, full_input_bytes);
        // A learned whole-input phrase belongs to the dictionary source. It
        // must not consume the only sentence slot and hide every independently
        // dictionary-backed coherent alternative to a selected composition.
        // Keep one such alternative without deleting or demoting learned data.
        if (!ordered.empty() && ordered.front().user_preferred() &&
            coherent_sentence_alternative &&
            std::none_of(ordered.begin(), ordered.end(), [&](const auto& candidate) {
                return candidate.text == coherent_sentence_alternative->text &&
                    candidate.consumed_input_bytes == coherent_sentence_alternative->consumed_input_bytes;
            }))
            ordered.push_back(std::move(*coherent_sentence_alternative));
        std::vector<Candidate> sentences;
        std::vector<Candidate> dictionary_words;
        std::vector<Candidate> compositions;
        std::vector<Candidate> single_characters;
        std::vector<Candidate> other;
        for (auto& candidate : ordered) {
            const auto characters = utf8_character_count(candidate.text);
            const bool sentence = candidate.consumed_input_bytes ==
                                      parsed.normalized_input.size() &&
                                  candidate.syllables.size() >= 3 &&
                                  characters == candidate.syllables.size() &&
                                  candidate.segment_count > 1;
            if (sentence)
                sentences.push_back(std::move(candidate));
            else if (characters >= 2 && candidate.segment_count == 1)
                dictionary_words.push_back(std::move(candidate));
            else if (characters >= 2)
                compositions.push_back(std::move(candidate));
            else if (characters == 1)
                single_characters.push_back(std::move(candidate));
            else
                other.push_back(std::move(candidate));
        }
        const auto composition_capacity = partition_page_size * 2;
        const auto composition_limit =
            dictionary_words.size() < composition_capacity
                ? composition_capacity - dictionary_words.size()
                : std::size_t{0};
        if (compositions.size() > composition_limit)
            compositions.resize(composition_limit);
        std::vector<Candidate> dictionary;
        dictionary.reserve(dictionary_words.size() + compositions.size());
        for (auto& candidate : dictionary_words)
            dictionary.push_back(std::move(candidate));
        for (auto& candidate : compositions)
            dictionary.push_back(std::move(candidate));
        std::stable_sort(dictionary.begin(), dictionary.end(),
            [full_input_bytes](const Candidate& left, const Candidate& right) {
                const auto complete_word = [full_input_bytes](const Candidate& candidate) {
                    return candidate.match_kind == InputMatchKind::exact &&
                           !candidate.provisional_user_word &&
                           candidate.segment_count == 1 &&
                           candidate.consumed_input_bytes == full_input_bytes &&
                           utf8_character_count(candidate.text) ==
                               candidate.syllables.size();
                };
                if (complete_word(left) != complete_word(right))
                    return complete_word(left);
                if (left.consumed_input_bytes != right.consumed_input_bytes)
                    return left.consumed_input_bytes > right.consumed_input_bytes;
                return score_less(left, right);
            });
        promote_alternative_exact_segmentation(dictionary, full_input_bytes);
        if (pure_initial_sequence)
            retain_initial_prefix_words(dictionary, full_input_bytes,
                incomplete_candidate_page_size != 0 ? incomplete_candidate_page_size : partition_page_size, 0);
        promote_full_candidate_heads(
            sentences, dictionary, full_input_bytes, single_characters);
        prioritize_complete_characters(single_characters, full_input_bytes);
        // Preserve every source in the bounded pool passed to Core. Appending
        // all sentences, then all dictionary words, and only then characters
        // meant the final `limit` truncation could erase entire groups. Core's
        // page arranger cannot reconstruct candidates it never receives.
        // Reserve the qualified readings' sentence slots, then split the pool with
        // the same dictionary-floor / character-ceiling rule used by visible
        // pages. A short source may borrow unused capacity from another source.
        ordered.clear();
        ordered.reserve(std::min(
            limit, sentences.size() + dictionary.size() +
                       single_characters.size() + other.size()));
        const auto reserved = limit >= 3 ? static_cast<std::size_t>(!dictionary.empty()) +
            static_cast<std::size_t>(!single_characters.empty()) : 0;
        const auto sentence_count = std::min({sentence_capacity, sentences.size(), limit - reserved});
        for (std::size_t index = 0; index < sentence_count; ++index)
            ordered.push_back(std::move(sentences[index]));

        const auto remaining = limit > ordered.size() ? limit - ordered.size() : 0;
        auto dictionary_count = std::min(remaining / 2, dictionary.size());
        auto single_count = std::min((remaining + 1) / 2, single_characters.size());
        auto unfilled = remaining - dictionary_count - single_count;
        const auto extra_dictionary = std::min(
            unfilled, dictionary.size() - dictionary_count);
        dictionary_count += extra_dictionary;
        unfilled -= extra_dictionary;
        single_count += std::min(
            unfilled, single_characters.size() - single_count);

        for (std::size_t index = 0; index < dictionary_count; ++index)
            ordered.push_back(std::move(dictionary[index]));
        for (std::size_t index = 0; index < single_count; ++index)
            ordered.push_back(std::move(single_characters[index]));
        for (auto& candidate : other) {
            if (ordered.size() == limit) break;
            ordered.push_back(std::move(candidate));
        }
    }
    if (partition_page_size != 0)
        rank_full_input_segmentations(ordered, full_input_bytes);
    // Source-bound explicit preferences survive source-pool packing too.
    // A dictionary word must not remain behind the sentence reserve solely
    // because it was placed there before the final scoring-band comparison.
    std::stable_partition(ordered.begin(), ordered.end(), [full_input_bytes](const Candidate& value) {
        // Learning is a preference among whole-input interpretations, not a
        // reason to move a partial commit ahead of the completed input.
        return value.user_preferred() && value.consumed_input_bytes == full_input_bytes;
    });
    // All non-single areas share the incomplete-input quota. Reserve room
    // for a bounded model comparison before low-value dictionary alternatives
    // consume it; visible and hidden candidates still share the final cap.
    const auto incomplete_input = requires_incomplete_candidate_limit(parsed, ordered);
    const auto quota_page_size = incomplete_candidate_page_size != 0 ? incomplete_candidate_page_size : partition_page_size;
    if (pure_initial_sequence && partition_page_size == 0)
        retain_initial_prefix_words(ordered, full_input_bytes, quota_page_size, 2);
    limit_incomplete_candidates(ordered, quota_page_size, incomplete_input,
                                include_model_alternatives && !model_seeds.empty() ? 2 : 0);
    if (ordered.size() > limit) ordered.resize(limit);
    if (include_model_alternatives && !model_seeds.empty()) {
        constexpr std::size_t kMaximumModelAlternatives = 64;
        constexpr std::size_t kAlternativesPerReading = 32;
        ordered.reserve(limit + kMaximumModelAlternatives);
        std::unordered_set<std::string_view> known_texts;
        known_texts.reserve(ordered.size() + kMaximumModelAlternatives);
        for (const auto& candidate : ordered)
            known_texts.insert(candidate.text);

        // Keep a small hidden pool of already generated whole-input variants
        // for sentence-level ranking. They never occupy the basic candidate
        // page, but allow the external language model to choose a coherent
        // homophone sequence that raw single-character frequency would prune.
        for (auto seed : model_seeds) {
            if (cancelled && cancelled()) return {};
            if (ordered.size() >= limit + kMaximumModelAlternatives) break;
            if (known_texts.contains(seed.text)) continue;
            seed.model_only = true;
            ordered.push_back(std::move(seed));
            known_texts.insert(ordered.back().text);
        }

        for (const auto& seed : model_seeds) {
            if (cancelled && cancelled()) return {};
            if (ordered.size() >= limit + kMaximumModelAlternatives) break;
            if (seed.syllables.size() < 5 ||
                utf8_character_count(seed.text) != seed.syllables.size())
                continue;
            const auto boundaries = utf8_boundaries(seed.text);
            std::size_t syllable_offset = 0;
            for (std::size_t segment_index = 0;
                 segment_index < seed.segment_lengths.size(); ++segment_index) {
                const auto segment_length = seed.segment_lengths[segment_index];
                const bool bridge_segment =
                    segment_length == 1 && segment_index > 0 &&
                    segment_index + 1 < seed.segment_lengths.size() &&
                    seed.segment_lengths[segment_index - 1] >= 2 &&
                    seed.segment_lengths[segment_index + 1] >= 2;
                if (bridge_segment && syllable_offset > 0 &&
                    syllable_offset + 1 < seed.syllables.size()) {
                    const std::array<std::string_view, 1> reading{
                        seed.syllables[syllable_offset]};
                    auto entries = lookup_cache.lookup(reading);
                    retain_frequent_entries(entries, kAlternativesPerReading);
                    for (const auto& entry : entries) {
                        if (utf8_character_count(entry.text) != 1) continue;
                        auto text = seed.text;
                        text.replace(boundaries[syllable_offset],
                                     boundaries[syllable_offset + 1] -
                                         boundaries[syllable_offset],
                                     entry.text);
                        if (known_texts.contains(text)) continue;
                        auto alternative = seed;
                        alternative.text = std::move(text);
                        alternative.model_only = true;
                        ordered.push_back(std::move(alternative));
                        known_texts.insert(ordered.back().text);
                        if (ordered.size() >= limit + kMaximumModelAlternatives)
                            break;
                    }
                }
                syllable_offset += segment_length;
                if (ordered.size() >= limit + kMaximumModelAlternatives) break;
            }
        }
    }
    limit_incomplete_candidates(ordered, quota_page_size, incomplete_input);
    if (metrics != nullptr)
        metrics->sort_us += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - sort_started).count());
    return ordered;
}

}  // namespace owo::engine
