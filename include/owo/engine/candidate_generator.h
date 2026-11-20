#pragma once

#include "owo/engine/input_schema.h"
#include "owo/engine/lexicon.h"
#include "owo/engine/language_model.h"
#include "owo/engine/user_frequency.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace owo::engine {

class RimeLmdg;

// A joint scoring band is not a display partition. Preserve the destination
// slot when a word and a sentence exchange positions inside that band.
enum class CandidatePartitionSlot : std::uint8_t { automatic, sentence, dictionary };

struct Candidate {
    std::string text;
    std::vector<std::string> syllables;
    std::int64_t score{};
    InputMatchKind match_kind{InputMatchKind::exact};
    std::vector<std::string> source_segments;
    std::size_t consumed_input_bytes{};
    std::size_t segment_count{1};
    std::int64_t coherence_score{};
    std::vector<std::size_t> segment_lengths;
    bool model_only{};
    bool user_lexicon{};
    bool provisional_user_word{};
    bool joint_phrase_partition{};
    CandidatePartitionSlot partition_slot{CandidatePartitionSlot::automatic};
    bool qualified_sentence_reading{};
    // A once-per-complete-input soft prior, not a per-token reward.
    std::int64_t shortest_segmentation_bonus{};
    // Pre-beam strong n-gram evidence. The rank-only backend must not
    // replace a complete winner selected by the experimental decoder.
    std::int64_t lmdg_bonus{};
    // One-based syllable index of a verified, lexically separate aspect marker.
    std::uint8_t attached_aspect{};
    std::uint8_t attached_disposal{};
    std::uint8_t attached_result{};
    // Exact, dictionary-backed grammatical composition kept in the ordinary
    // sentence reserve; this is not a dictionary entry or a learned word.
    bool validated_bound_head{};
    [[nodiscard]] bool user_preferred() const noexcept {
        return user_lexicon && !provisional_user_word;
    }

    bool operator==(const Candidate&) const = default;
};

struct CandidateGenerationMetrics {
    std::uint64_t lexicon_lookup_us{};
    std::uint64_t sort_us{};
    std::uint64_t lexicon_lookup_count{};
    std::uint64_t beam_transitions{};
    std::uint64_t beam_materialized{};
    std::uint64_t exact_lookup_cache_hits{};
    std::uint64_t coherence_cache_hits{};
    std::uint64_t syntax_collocation_ns{};
    std::uint64_t syntax_collocation_queries{};
    std::uint64_t syntax_collocation_hits{};
    std::uint64_t syntax_cross_word_hits{};
    std::uint64_t lmdg_ns{};
    std::uint64_t lmdg_queries{};
    std::uint64_t lmdg_hits{};
    std::uint64_t lmdg_cross_word_hits{};
};

class CandidateGenerator {
public:
    explicit CandidateGenerator(const Lexicon& lexicon,
                                const BigramModel* bigram = nullptr,
                                const UserFrequencyModel* user_frequency = nullptr)
        : lexicon_(lexicon), bigram_(bigram), user_frequency_(user_frequency) {}
    [[nodiscard]] std::vector<Candidate> generate(const ParseResult& parsed,
                                                  std::size_t limit = 32,
                                                  bool contextual_ranking = false,
                                                  std::string_view language_context = {},
                                                  CandidateGenerationMetrics* metrics = nullptr,
                                                  const std::function<bool()>& cancelled = {},
                                                  bool include_model_alternatives = false,
                                                  std::size_t partition_page_size = 0,
                                                  bool user_completion_enabled = true,
                                                  std::size_t user_completion_max_syllables = 0,
                                                  std::size_t incomplete_candidate_page_size = 0,
                                                  bool zero_lattice = false,
                                                  bool syntax_collocation_enabled = false,
                                                  const RimeLmdg* lmdg = nullptr) const;

private:
    const Lexicon& lexicon_;
    const BigramModel* bigram_{};
    const UserFrequencyModel* user_frequency_{};
};

}  // namespace owo::engine
