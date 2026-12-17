#pragma once

#include "owo/protocol/envelope.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace owo::protocol {

inline constexpr std::size_t kMaximumCandidateCount = 256;
inline constexpr std::size_t kMaximumSyllableBytes = 16;

enum class CandidateGroup : std::uint64_t {
    sentence = 0,
    dictionary = 1,
    single_character = 2,
};

enum class MessageType {
    candidate_request,
    candidate_response,
    candidate_update_request,
    candidate_update_response,
    zero_candidate_request,
    zero_candidate_response,
    candidate_committed,
    user_lexicon_request,
    user_lexicon_response,
    agent_context_recorded,
    agent_request,
    agent_response,
    acknowledgement,
    shutdown_request,
    error_response,
};

struct Message {
    MessageType type{MessageType::error_response};
    std::uint64_t request_id{};
    std::uint64_t context_generation{};
    std::string text;
    std::vector<std::string> candidates;
    std::uint64_t page{};
    bool has_more{};
    bool model_pending{};
    bool defer_expensive_candidates{};
    bool candidate_refinement_pending{};
    std::vector<std::string> syllables;
    std::vector<std::uint64_t> candidate_consumed;
    std::vector<std::uint64_t> candidate_groups;
    bool expanded{};
    std::uint64_t page_size{};
    bool correction_enabled{true};
    std::string input;
    std::string context;
    std::string application_context_id;
    std::uint64_t application_process_id{};
    std::uint64_t application_thread_id{};
    std::string application_executable;
    std::string application_window_class;
    std::string application_focus_window_class;
    bool application_sensitive_input{};
    bool symbol_composition{};
    std::vector<std::uint64_t> manual_breaks;
    std::string symbol_preview;
    std::vector<std::vector<std::string>> following_previews;
    std::vector<std::vector<std::uint64_t>> following_groups;
    // Optional for legacy clients; only native candidate providers use this lane.
    std::string input_scheme;
    // Legacy feedback is a completed input; newer TSF sends fragment learning
    // separately from a text-free completion marker. On the wire, commit-only
    // feedback reuses the previously unused has_more bit for continuation.
    bool composition_complete{true};
};

struct DecodeResult {
    Message message;
    ValidationResult validation;
};

/// 将内部消息编码为 UTF-8 JSON。该表示尚不是稳定公共协议。
[[nodiscard]] std::string encode_message(const Message& message);

/// 严格解析内部消息；拒绝未知字段、重复字段和非法转义。
[[nodiscard]] DecodeResult decode_message(std::string_view json);

}  // namespace owo::protocol
