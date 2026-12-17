#include "owo/engine/user_frequency.h"
#include "owo/engine/ranking_context.h"

#ifdef _WIN32
#include <Windows.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <vector>

namespace owo::engine {
namespace {

constexpr std::array<unsigned char, 4> kMagic{'O', 'W', 'U', 'F'};
constexpr std::uint32_t kVersion = 5;
using ObservationTimes = std::unordered_map<std::string, UserFrequencyObservation>;
constexpr auto kConfirmedObservation = (std::numeric_limits<std::uint64_t>::max)();
constexpr std::uint64_t kSecondsPerAgeUnit = 2 * 60 * 60;
constexpr std::uint64_t kForgottenAge = 1000;
constexpr std::uint64_t kMaximumSingletonLifetime = kSecondsPerAgeUnit * kForgottenAge;
constexpr std::uint64_t kHighAge = 12;
constexpr std::uint32_t kMediumMaximum = 60;

std::uint64_t observation_age(std::uint64_t now, std::uint64_t sequence,
                              const UserFrequencyObservation observed) {
    // No timestamp (legacy), invalid sequence or a clock rollback cannot
    // resurrect an old one-off preference.
    if (!observed.time || now < observed.time || sequence < observed.input_sequence)
        return kForgottenAge;
    const auto elapsed = (std::min)(kForgottenAge, (now - observed.time) / kSecondsPerAgeUnit);
    const auto typed = (std::min)(kForgottenAge, sequence - observed.input_sequence);
    return (std::min)(kForgottenAge, elapsed + typed);
}

std::uint64_t singleton_percent(std::uint64_t age) {
    // Preserve immediate preference, then spend much longer in the medium
    // and low stages. Only excessive inactivity removes the learning bonus.
    if (age <= 4) return 100;
    if (age < kHighAge) return 100 - (age - 4) * 40 / 8;
    if (age < 120) return kMediumMaximum - (age - 12) * 25 / 108;
    if (age < 600) return 35 - (age - 120) * 27 / 480;
    if (age < kForgottenAge) return (8 * (kForgottenAge - age) + 399) / 400;
    return 0;
}
void observe_singleton(ObservationTimes& times, const std::string& key,
                       const std::uint32_t previous, const std::uint32_t amount,
                       const UserFrequencyObservation now) {
    if (previous == 0 && amount == 1) times[key] = now;
    else times.erase(key);
}
void prune_singletons(ObservationTimes& times,
                      const std::unordered_map<std::string, std::uint32_t>& counts) {
    std::erase_if(times, [&counts](const auto& entry) {
        const auto found = counts.find(entry.first);
        return found == counts.end() || found->second != 1;
    });
}
constexpr std::size_t kHeaderSize = 20;
constexpr std::size_t kMaximumFileBytes = 16U * 1024U * 1024U;
constexpr std::uint32_t kGlobalCountCeiling = 256;
constexpr std::uint32_t kInputCountCeiling = 128;
constexpr std::uint32_t kLanguageContextCountCeiling = 64;
constexpr std::uint32_t kDecayNumerator = 3;
constexpr std::uint32_t kDecayDenominator = 4;

template <typename Predicate>
bool decay_matching_counts(
    std::unordered_map<std::string, std::uint32_t>& counts,
    Predicate matches) {
    bool changed = false;
    for (auto iterator = counts.begin(); iterator != counts.end();) {
        if (!matches(iterator->first)) {
            ++iterator;
            continue;
        }
        const auto reduced = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(iterator->second) * kDecayNumerator /
            kDecayDenominator);
        changed = changed || reduced != iterator->second;
        if (reduced == 0)
            iterator = counts.erase(iterator);
        else {
            iterator->second = reduced;
            ++iterator;
        }
    }
    return changed;
}

template <typename Predicate>
bool record_bounded(
    std::unordered_map<std::string, std::uint32_t>& counts,
    const std::string& key, const std::uint32_t amount,
    const std::uint32_t ceiling, Predicate same_competition_group) {
    const auto found = counts.find(key);
    const auto current = found == counts.end() ? 0U : found->second;
    if (static_cast<std::uint64_t>(current) + amount <= ceiling) {
        counts[key] = current + amount;
        return false;
    }

    // Reaching the ceiling is treated as an adaptive ageing epoch. Decay the
    // candidates that compete in the same scope, then add the newest evidence.
    // This preserves ordering while eventually removing stale one-off choices.
    const auto decayed = decay_matching_counts(counts, same_competition_group);
    auto& value = counts[key];
    value = static_cast<std::uint32_t>((std::min)(
        static_cast<std::uint64_t>(ceiling),
        static_cast<std::uint64_t>(value) + amount));
    return decayed;
}

std::int64_t bounded_learning_score(const std::uint32_t count,
                                    const std::int64_t gain,
                                    const std::uint32_t saturation_knee) {
    if (count == 0) return 0;
    // The first observation is worth exactly one gain unit. Later evidence
    // keeps helping, but approaches (knee + 1) units instead of growing
    // without bound.
    const auto numerator = static_cast<std::int64_t>(count) *
                           static_cast<std::int64_t>(saturation_knee + 1U) * gain;
    return numerator /
           (static_cast<std::int64_t>(count) + saturation_knee);
}

void append_u32(std::vector<unsigned char>& out, const std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) out.push_back(static_cast<unsigned char>(value >> shift));
}
void append_u64(std::vector<unsigned char>& out, const std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) out.push_back(static_cast<unsigned char>(value >> shift));
}
std::uint64_t checksum(const std::span<const unsigned char> bytes) {
    std::uint64_t value = 14695981039346656037ULL;
    for (const auto byte : bytes) { value ^= byte; value *= 1099511628211ULL; }
    return value;
}
bool read_u32(const std::span<const unsigned char> bytes, std::size_t& offset, std::uint32_t& value) {
    if (offset + 4 > bytes.size()) return false;
    value = 0;
    for (unsigned index = 0; index < 4; ++index) value |= static_cast<std::uint32_t>(bytes[offset + index]) << (index * 8U);
    offset += 4;
    return true;
}
bool read_u64(const std::span<const unsigned char> bytes, std::size_t& offset, std::uint64_t& value) {
    if (offset + 8 > bytes.size()) return false;
    value = 0;
    for (unsigned index = 0; index < 8; ++index) value |= static_cast<std::uint64_t>(bytes[offset + index]) << (index * 8U);
    offset += 8;
    return true;
}

std::string compact_input_key(const std::string_view input) {
    std::string result;
    result.reserve(input.size());
    std::copy_if(input.begin(), input.end(), std::back_inserter(result),
                 [](const char value) { return value != '\''; });
    return result;
}

std::string_view relevant_language_context(std::string_view context) {
    while (!context.empty()) {
        const auto value = static_cast<unsigned char>(context.back());
        if (value != ' ' && value != '\t') break;
        context.remove_suffix(1);
    }
    std::size_t sentence_begin = 0;
    constexpr std::array<std::string_view, 5> boundaries{
        "。", "！", "？", "\n", "\r"};
    for (const auto boundary : boundaries) {
        const auto position = context.rfind(boundary);
        if (position != std::string_view::npos)
            sentence_begin = (std::max)(sentence_begin,
                                        position + boundary.size());
    }
    context.remove_prefix((std::min)(sentence_begin, context.size()));
    while (!context.empty() &&
           (context.front() == ' ' || context.front() == '\t'))
        context.remove_prefix(1);
    return context;
}

std::vector<std::size_t> utf8_boundaries(const std::string_view text) {
    std::vector<std::size_t> boundaries;
    boundaries.reserve(text.size() + 1);
    for (std::size_t offset = 0; offset < text.size(); ++offset) {
        if ((static_cast<unsigned char>(text[offset]) & 0xc0U) != 0x80U)
            boundaries.push_back(offset);
    }
    boundaries.push_back(text.size());
    return boundaries;
}

struct ContextSuffix {
    std::string_view text;
    std::size_t character_count{};
};

std::vector<ContextSuffix> context_suffixes_for_record(
    const std::string_view raw_context) {
    const auto context = relevant_language_context(raw_context);
    if (context.empty()) return {};
    const auto boundaries = utf8_boundaries(context);
    if (boundaries.size() <= 1) return {};
    const auto characters = boundaries.size() - 1;
    constexpr std::array<std::size_t, 6> requested{1, 2, 3, 4, 8, 16};
    std::vector<ContextSuffix> result;
    result.reserve(requested.size() + 1);
    for (const auto length : requested) {
        const auto kept = (std::min)(length, characters);
        if (!result.empty() && result.back().character_count == kept) continue;
        result.push_back({context.substr(boundaries[characters - kept]), kept});
    }
    if (result.back().character_count != characters)
        result.push_back({context, characters});
    return result;
}

bool decode(const std::filesystem::path& path,
            std::unordered_map<std::string, std::uint32_t>& counts,
            std::unordered_map<std::string, std::uint32_t>& contextual_counts,
            std::unordered_map<std::string, std::uint32_t>& language_context_counts,
            ObservationTimes& singles, ObservationTimes& contextual_singles,
            ObservationTimes& language_singles, std::uint64_t& input_sequence) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(input)), {});
    if (bytes.size() < kHeaderSize || bytes.size() > kMaximumFileBytes ||
        !std::equal(kMagic.begin(), kMagic.end(), bytes.begin())) return false;
    std::size_t offset = 4;
    std::uint32_t version{}, entry_count{};
    std::uint64_t expected{};
    if (!read_u32(bytes, offset, version) || version < 1 || version > kVersion ||
        !read_u32(bytes, offset, entry_count) || !read_u64(bytes, offset, expected) ||
        checksum(std::span(bytes).subspan(offset)) != expected) return false;
    std::uint64_t parsed_sequence{};
    if (version >= 5 && !read_u64(bytes, offset, parsed_sequence)) return false;
    std::unordered_map<std::string, std::uint32_t> parsed;
    std::unordered_map<std::string, std::uint32_t> parsed_contextual;
    std::unordered_map<std::string, std::uint32_t> parsed_language_context;
    ObservationTimes parsed_singles, parsed_contextual_singles, parsed_language_singles;
    for (std::uint32_t index = 0; index < entry_count; ++index) {
        std::uint32_t context_size{}, input_size{}, size{}, count{};
        if (version >= 3 && !read_u32(bytes, offset, context_size)) return false;
        if (version >= 2 && !read_u32(bytes, offset, input_size)) return false;
        if (!read_u32(bytes, offset, size) || size == 0 || offset + size > bytes.size()) return false;
        std::string context_text;
        if (context_size != 0) {
            if (offset + context_size + input_size + size > bytes.size()) return false;
            context_text.assign(reinterpret_cast<const char*>(bytes.data() + offset), context_size);
            offset += context_size;
        }
        std::string input_text;
        if (input_size != 0) {
            if (offset + input_size + size > bytes.size()) return false;
            input_text.assign(reinterpret_cast<const char*>(bytes.data() + offset), input_size);
            offset += input_size;
        }
        std::string text(reinterpret_cast<const char*>(bytes.data() + offset), size);
        offset += size;
        if (!read_u32(bytes, offset, count) || count == 0) return false;
        std::uint64_t observed = count == 1 ? 0 : kConfirmedObservation;
        if (version >= 4 && !read_u64(bytes, offset, observed)) return false;
        std::uint64_t observed_sequence{};
        if (version >= 5 && (!read_u64(bytes, offset, observed_sequence) ||
            observed_sequence > parsed_sequence)) return false;
        const UserFrequencyObservation observation{observed, observed_sequence};
        if (!context_text.empty() && !input_text.empty()) {
            redact_ranking_numbers(context_text);
            context_text.push_back('\0');
            context_text += input_text;
            context_text.push_back('\0');
            context_text += text;
            const auto [entry, added] = parsed_language_context.try_emplace(std::move(context_text), count);
            if (added) {
                if (count == 1 && observed != kConfirmedObservation) parsed_language_singles.emplace(entry->first, observation);
            } else {
                // Legacy raw-number keys can coalesce, including suffixes from
                // the same observation. Do not sum and amplify their evidence.
                entry->second = (std::max)(entry->second, count);
                if (entry->second > 1 || observed == kConfirmedObservation) parsed_language_singles.erase(entry->first);
                else if (auto time = parsed_language_singles.find(entry->first); time != parsed_language_singles.end())
                    if (time->second.time < observed) time->second = observation;
            }
        } else if (input_text.empty()) {
            if (count == 1 && observed != kConfirmedObservation) parsed_singles.emplace(text, observation);
            if (!parsed.emplace(std::move(text), count).second) return false;
        } else {
            input_text.push_back('\0');
            input_text += text;
            if (count == 1 && observed != kConfirmedObservation) parsed_contextual_singles.emplace(input_text, observation);
            if (!parsed_contextual.emplace(std::move(input_text), count).second) return false;
        }
    }
    if (offset != bytes.size()) return false;
    counts = std::move(parsed);
    contextual_counts = std::move(parsed_contextual);
    language_context_counts = std::move(parsed_language_context);
    singles = std::move(parsed_singles);
    contextual_singles = std::move(parsed_contextual_singles);
    language_singles = std::move(parsed_language_singles);
    input_sequence = parsed_sequence;
    return true;
}

std::vector<unsigned char> encode(
    const std::unordered_map<std::string, std::uint32_t>& counts,
    const std::unordered_map<std::string, std::uint32_t>& contextual_counts,
    const std::unordered_map<std::string, std::uint32_t>& language_context_counts,
    const ObservationTimes& singles, const ObservationTimes& contextual_singles,
    const ObservationTimes& language_singles, std::uint64_t input_sequence) {
    struct Entry { std::string context; std::string input; std::string text; std::uint32_t count{}; UserFrequencyObservation observed{kConfirmedObservation, 0}; };
    std::vector<Entry> ordered;
    ordered.reserve(counts.size() + contextual_counts.size() + language_context_counts.size());
    const auto observed_at = [](const ObservationTimes& times, const std::string& key, std::uint32_t count) {
        const auto found = times.find(key);
        return count == 1 && found != times.end() ? found->second : UserFrequencyObservation{kConfirmedObservation, 0};
    };
    for (const auto& [text, count] : counts) ordered.push_back({{}, {}, text, count, observed_at(singles, text, count)});
    for (const auto& [key, count] : contextual_counts) {
        const auto separator = key.find('\0');
        if (separator == std::string::npos || separator == 0 || separator + 1 >= key.size()) continue;
        ordered.push_back({{}, key.substr(0, separator), key.substr(separator + 1), count, observed_at(contextual_singles, key, count)});
    }
    for (const auto& [key, count] : language_context_counts) {
        const auto first = key.find('\0');
        const auto second = first == std::string::npos ? std::string::npos
                                                       : key.find('\0', first + 1);
        if (first == std::string::npos || second == std::string::npos || first == 0 ||
            second == first + 1 || second + 1 >= key.size()) continue;
        ordered.push_back({key.substr(0, first), key.substr(first + 1, second - first - 1),
                           key.substr(second + 1), count, observed_at(language_singles, key, count)});
    }
    std::sort(ordered.begin(), ordered.end(), [](const Entry& left, const Entry& right) {
        if (left.context != right.context) return left.context < right.context;
        if (left.input != right.input) return left.input < right.input;
        return left.text < right.text;
    });
    std::vector<unsigned char> payload;
    append_u64(payload, input_sequence);
    for (const auto& entry : ordered) {
        append_u32(payload, static_cast<std::uint32_t>(entry.context.size()));
        append_u32(payload, static_cast<std::uint32_t>(entry.input.size()));
        append_u32(payload, static_cast<std::uint32_t>(entry.text.size()));
        payload.insert(payload.end(), entry.context.begin(), entry.context.end());
        payload.insert(payload.end(), entry.input.begin(), entry.input.end());
        payload.insert(payload.end(), entry.text.begin(), entry.text.end());
        append_u32(payload, entry.count);
        append_u64(payload, entry.observed.time);
        append_u64(payload, entry.observed.input_sequence);
    }
    std::vector<unsigned char> output(kMagic.begin(), kMagic.end());
    append_u32(output, kVersion);
    append_u32(output, static_cast<std::uint32_t>(ordered.size()));
    append_u64(output, checksum(payload));
    output.insert(output.end(), payload.begin(), payload.end());
    return output;
}

}  // namespace

UserFrequencyStore::UserFrequencyStore(Clock clock) : clock_(std::move(clock)) {
    if (!clock_)
        clock_ = [] {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        };
}
std::int64_t UserFrequencyStore::decay_singleton(const std::int64_t score, const std::string_view key,
                                                const ObservationTimes& times) const {
    const auto found = times.find(std::string(key));
    if (found == times.end()) return score;
    const auto percent = singleton_percent(observation_age(clock_(), input_sequence_, found->second));
    return score * static_cast<std::int64_t>(percent) / 100;
}
bool UserFrequencyStore::preferred_observation(const std::string_view key, const ObservationTimes& times) const {
    const auto found = times.find(std::string(key));
    return found == times.end() || observation_age(clock_(), input_sequence_, found->second) < kHighAge;
}
bool UserFrequencyStore::retains_singleton(const std::string& key, const ObservationTimes& times) const {
    const auto found = times.find(key);
    return found != times.end() && observation_age(clock_(), input_sequence_, found->second) < kForgottenAge;
}
std::uint32_t UserFrequencyStore::retention_percent(std::string_view key, const ObservationTimes& times) const {
    const auto found = times.find(std::string(key));
    return found == times.end() ? 100U : static_cast<std::uint32_t>(
        singleton_percent(observation_age(clock_(), input_sequence_, found->second)));
}
void UserFrequencyStore::complete_input() noexcept {
    if (input_sequence_ != (std::numeric_limits<std::uint64_t>::max)()) ++input_sequence_;
}
std::uint64_t UserFrequencyStore::ranking_epoch() const {
    const auto now = clock_();
    if (now >= singleton_expires_at_ || (singleton_times_.empty() &&
        contextual_singleton_times_.empty() && language_singleton_times_.empty())) return 0;
    return (now / 60) ^ (input_sequence_ * 0x9e3779b97f4a7c15ULL);
}

UserFrequencyIoResult UserFrequencyStore::load(const std::filesystem::path& path) {
    path_ = path;
    for (auto& bucket : related_inputs_) bucket.clear();
    counts_.clear();
    contextual_counts_.clear();
    language_context_counts_.clear();
    user_lexicon_.clear();
    user_lexicon_times_.clear();
    singleton_times_.clear(); contextual_singleton_times_.clear(); language_singleton_times_.clear();
    singleton_expires_at_ = 0;
    input_sequence_ = 0;
    if (!std::filesystem::exists(path)) return {true, false, {}};
    if (decode(path, counts_, contextual_counts_, language_context_counts_, singleton_times_, contextual_singleton_times_, language_singleton_times_, input_sequence_)) {
        rebuild_user_lexicon();
        return {true, false, {}};
    }
    auto backup = path; backup += L".bak";
    if (decode(backup, counts_, contextual_counts_, language_context_counts_, singleton_times_, contextual_singleton_times_, language_singleton_times_, input_sequence_)) {
        rebuild_user_lexicon();
        return {true, true, {}};
    }
    return {false, false, "user frequency and backup are invalid"};
}

void UserFrequencyStore::rebuild_user_lexicon() {
    for (auto& bucket : related_inputs_) bucket.clear();
    user_lexicon_.clear();
    user_lexicon_times_.clear();
    singleton_expires_at_ = 0;
    for (const auto* times : {&singleton_times_, &contextual_singleton_times_, &language_singleton_times_})
        for (const auto& [key, observed] : *times)
            if (observed.time && observed.time <= (std::numeric_limits<std::uint64_t>::max)() - kMaximumSingletonLifetime)
                singleton_expires_at_ = (std::max)(singleton_expires_at_, observed.time + kMaximumSingletonLifetime);
    for (const auto& [key, count] : contextual_counts_) {
        const auto separator = key.find('\0');
        if (separator == std::string::npos || separator == 0 ||
            separator + 1 >= key.size())
            continue;
        const auto input = compact_input_key(std::string_view(key).substr(0, separator));
        const auto text = key.substr(separator + 1);
        auto& total = user_lexicon_[input][text];
        total = static_cast<std::uint32_t>(std::min<std::uint64_t>(kInputCountCeiling,
            static_cast<std::uint64_t>(total) + count));
        const auto observed = contextual_singleton_times_.find(key);
        if (total == 1 && observed != contextual_singleton_times_.end())
            user_lexicon_times_[input][text] = observed->second;
        else user_lexicon_times_[input].erase(text);
    }
    for (const auto& [input, words] : user_lexicon_)
        if (!input.empty()) related_inputs_[static_cast<unsigned char>(input.front())].push_back(input);
}

void UserFrequencyStore::record(const std::string_view input, const std::string_view text,
                                const std::uint32_t amount) {
    record(text, amount);
    if (input.empty() || text.empty() || amount == 0) return;
    std::string key(input);
    key.push_back('\0');
    key += text;
    const auto previous = contextual_count(input, text);
    observe_singleton(contextual_singleton_times_, key, previous, amount, {clock_(), input_sequence_});
    if (previous == 0 && amount == 1)
        singleton_expires_at_ = (std::max)(singleton_expires_at_, clock_() + kMaximumSingletonLifetime);
    std::string group(input);
    group.push_back('\0');
    const auto decayed = record_bounded(
        contextual_counts_, key, amount, kInputCountCeiling,
        [this, &group](const std::string& candidate) {
            return candidate.starts_with(group) && !retains_singleton(candidate, contextual_singleton_times_);
        });
    if (decayed) {
        prune_singletons(contextual_singleton_times_, contextual_counts_);
        rebuild_user_lexicon();
    } else {
        const auto compact = compact_input_key(input);
        if (!compact.empty() && !user_lexicon_.contains(compact))
            related_inputs_[static_cast<unsigned char>(compact.front())].push_back(compact);
        const std::string word(text);
        auto& total = user_lexicon_[compact][word];
        total = static_cast<std::uint32_t>(std::min<std::uint64_t>(kInputCountCeiling,
            static_cast<std::uint64_t>(total) + amount));
        if (total == 1) user_lexicon_times_[compact][word] = contextual_singleton_times_.at(key);
        else user_lexicon_times_[compact].erase(word);
    }
}

void UserFrequencyStore::record(const std::string_view context, const std::string_view input,
                                const std::string_view text, const std::uint32_t amount) {
    record(input, text, amount);
    if (context.empty() || input.empty() || text.empty() || amount == 0) return;
    auto masked = std::string(context);
    redact_ranking_numbers(masked);
    for (const auto suffix : context_suffixes_for_record(masked)) {
        std::string group(suffix.text);
        group.push_back('\0');
        group += input;
        group.push_back('\0');
        auto key = group;
        key += text;
        const auto found = language_context_counts_.find(key);
        if (found == language_context_counts_.end() && amount == 1)
            singleton_expires_at_ = (std::max)(singleton_expires_at_, clock_() + kMaximumSingletonLifetime);
        observe_singleton(language_singleton_times_, key,
            found == language_context_counts_.end() ? 0 : found->second, amount, {clock_(), input_sequence_});
        const auto decayed = record_bounded(
            language_context_counts_, key, amount,
            kLanguageContextCountCeiling,
            [this, &group](const std::string& candidate) {
                return candidate.starts_with(group) && !retains_singleton(candidate, language_singleton_times_);
            });
        if (decayed) prune_singletons(language_singleton_times_, language_context_counts_);
    }
}

void UserFrequencyStore::set_sensitivity(const std::uint32_t sensitivity) noexcept {
    sensitivity_ = std::clamp(sensitivity, 1U, 10U);
}

void UserFrequencyStore::record(const std::string_view text, const std::uint32_t amount) {
    if (text.empty() || amount == 0) return;
    const std::string key(text);
    if (count(text) == 0 && amount == 1)
        singleton_expires_at_ = (std::max)(singleton_expires_at_, clock_() + kMaximumSingletonLifetime);
    observe_singleton(singleton_times_, key, count(text), amount, {clock_(), input_sequence_});
    if (record_bounded(counts_, key, amount, kGlobalCountCeiling,
                       [this](const std::string& candidate) { return !retains_singleton(candidate, singleton_times_); }))
        prune_singletons(singleton_times_, counts_);
}

std::uint32_t UserFrequencyStore::count(const std::string_view text) const {
    const auto found = counts_.find(std::string(text));
    return found == counts_.end() ? 0 : found->second;
}

std::uint32_t UserFrequencyStore::contextual_count(const std::string_view input,
                                                   const std::string_view text) const {
    std::string key(input);
    key.push_back('\0');
    key += text;
    const auto found = contextual_counts_.find(key);
    return found == contextual_counts_.end() ? 0 : found->second;
}

std::int64_t UserFrequencyStore::score(const std::string_view text) const {
    const auto gain = 250LL + static_cast<std::int64_t>(sensitivity_ - 1U) * 250LL;
    return decay_singleton(bounded_learning_score(count(text), gain, 32), text, singleton_times_);
}

bool UserFrequencyStore::preferred(const std::string_view input,
                                   const std::string_view text) const {
    const auto reading = user_lexicon_.find(compact_input_key(input));
    if (reading == user_lexicon_.end() || !reading->second.contains(std::string(text)))
        return false;
    const auto times = user_lexicon_times_.find(reading->first);
    return times == user_lexicon_times_.end() || preferred_observation(text, times->second);
}

std::int64_t UserFrequencyStore::contextual_score(const std::string_view input,
                                                  const std::string_view text) const {
    const auto gain = 500LL + static_cast<std::int64_t>(sensitivity_ - 1U) * 500LL;
    auto key = std::string(input); key.push_back('\0'); key += text;
    return decay_singleton(bounded_learning_score(contextual_count(input, text), gain, 16), key, contextual_singleton_times_);
}

std::int64_t UserFrequencyStore::language_context_score(
    const std::string_view context, const std::string_view input,
    const std::string_view text) const {
    const auto gain = 1'000LL + static_cast<std::int64_t>(sensitivity_ - 1U) * 1'000LL;
    std::int64_t best = 0;
    std::string masked;
    if (ranking_numbers_need_redaction(context)) {
        masked.assign(context);
        redact_ranking_numbers(masked);
    }
    for (const auto suffix : context_suffixes_for_record(masked.empty() ? context : std::string_view(masked))) {
        std::string key(suffix.text);
        key.push_back('\0');
        key += input;
        key.push_back('\0');
        key += text;
        const auto found = language_context_counts_.find(key);
        if (found == language_context_counts_.end()) continue;
        const auto score = decay_singleton(bounded_learning_score(found->second, gain, 8), key, language_singleton_times_);
        const auto weight = (std::min<std::size_t>)(
            100, 25 + suffix.character_count * 15);
        best = (std::max)(best, score * static_cast<std::int64_t>(weight) / 100);
    }
    return best;
}

std::vector<UserLexiconEntry> UserFrequencyStore::lookup(
    const std::string_view input, const std::size_t limit) const {
    if (input.empty() || limit == 0) return {};
    const auto found = user_lexicon_.find(compact_input_key(input));
    if (found == user_lexicon_.end()) return {};
    std::vector<UserLexiconEntry> entries;
    entries.reserve((std::min)(limit, found->second.size()));
    for (const auto& [text, count] : found->second) {
        const auto times = user_lexicon_times_.find(found->first);
        const auto weight = times == user_lexicon_times_.end() ? 100U : retention_percent(text, times->second);
        entries.push_back({text, count, found->first, weight > kMediumMaximum, weight});
    }
    const auto better = [](const UserLexiconEntry& left,
                           const UserLexiconEntry& right) {
        if (left.preferred != right.preferred) return left.preferred;
        if (left.count != right.count) return left.count > right.count;
        if (left.retention_percent != right.retention_percent) return left.retention_percent > right.retention_percent;
        return left.text < right.text;
    };
    if (entries.size() > limit) {
        std::nth_element(entries.begin(), entries.begin() + limit,
                         entries.end(), better);
        entries.resize(limit);
    }
    std::sort(entries.begin(), entries.end(), better);
    return entries;
}

std::vector<UserLexiconEntry> UserFrequencyStore::lookup_related(
    const std::string_view input, const std::size_t limit) const {
    const auto compact = compact_input_key(input);
    if (compact.size() < 2 || limit == 0) return {};
    std::vector<UserLexiconEntry> result;
    const auto better = [](const auto& a, const auto& b) {
        if (a.preferred != b.preferred) return a.preferred;
        if (a.count != b.count) return a.count > b.count;
        if (a.retention_percent != b.retention_percent) return a.retention_percent > b.retention_percent;
        if (a.input != b.input) return a.input < b.input;
        return a.text < b.text;
    };
    for (const auto& stored : related_inputs_[static_cast<unsigned char>(compact.front())]) {
        if (stored.size() <= compact.size()) continue;
        std::size_t matched = 0;
        for (const auto value : stored)
            if (matched < compact.size() && value == compact[matched]) ++matched;
        if (matched != compact.size()) continue;
        auto entries = lookup(stored, limit);
        result.insert(result.end(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
        if (result.size() > limit) {
            std::partial_sort(result.begin(), result.begin() + limit, result.end(), better);
            result.resize(limit);
        }
    }
    std::sort(result.begin(), result.end(), better);
    return result;
}

std::vector<UserLexiconEntry> UserFrequencyStore::lookup_prefix(
    const std::string_view input, const std::size_t limit) const {
    const auto compact = compact_input_key(input);
    if (compact.size() < 2 || limit == 0) return {};
    std::vector<UserLexiconEntry> entries;
    for (const auto& [learned_input, words] : user_lexicon_) {
        if (learned_input.size() <= compact.size() ||
            !std::string_view(learned_input).starts_with(compact))
            continue;
        for (const auto& [text, count] : words) {
            const auto times = user_lexicon_times_.find(learned_input);
            const auto weight = times == user_lexicon_times_.end() ? 100U : retention_percent(text, times->second);
            entries.push_back({text, count, learned_input, weight > kMediumMaximum, weight});
        }
    }
    const auto better = [](const UserLexiconEntry& left,
                           const UserLexiconEntry& right) {
        if (left.input.size() != right.input.size())
            return left.input.size() < right.input.size();
        if (left.preferred != right.preferred) return left.preferred;
        if (left.count != right.count) return left.count > right.count;
        if (left.retention_percent != right.retention_percent) return left.retention_percent > right.retention_percent;
        if (left.input != right.input) return left.input < right.input;
        return left.text < right.text;
    };
    if (entries.size() > limit) {
        std::nth_element(entries.begin(), entries.begin() + limit,
                         entries.end(), better);
        entries.resize(limit);
    }
    std::sort(entries.begin(), entries.end(), better);
    return entries;
}

UserFrequencyIoResult UserFrequencyStore::flush() const {
    if (path_.empty()) return {false, false, "user frequency path is not set"};
    const auto bytes = encode(counts_, contextual_counts_, language_context_counts_, singleton_times_, contextual_singleton_times_, language_singleton_times_, input_sequence_);
    if (bytes.size() > kMaximumFileBytes) return {false, false, "user frequency exceeds size limit"};
    auto temporary = path_; temporary += L".tmp";
    auto backup = path_; backup += L".bak";
    { std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
      if (!output) return {false, false, "cannot open temporary file"};
      output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
      output.flush();
      if (!output) return {false, false, "cannot write temporary file"}; }
#ifdef _WIN32
    if (std::filesystem::exists(path_) && !CopyFileW(path_.c_str(), backup.c_str(), FALSE))
        return {false, false, "cannot update backup"};
    if (!MoveFileExW(temporary.c_str(), path_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return {false, false, "cannot atomically replace user frequency"};
#else
    std::error_code error;
    if (std::filesystem::exists(path_)) std::filesystem::copy_file(path_, backup, std::filesystem::copy_options::overwrite_existing, error);
    std::filesystem::rename(temporary, path_, error);
    if (error) return {false, false, "cannot replace user frequency"};
#endif
    return {true, false, {}};
}

}  // namespace owo::engine
