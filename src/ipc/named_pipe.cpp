#include "owo/ipc/named_pipe.h"
#include "owo/agent/agent_protocol.h"
#include "owo/core/plugin_executor.h"
#include "owo/ipc/contextual_candidate_order.h"
#include "owo/ipc/model_candidate_confidence.h"
#include "owo/ipc/user_lexicon_management.h"
#include "owo/config/config_monitor.h"
#include "owo/diagnostics/candidate_timing.h"
#include "owo/model/model_backend.h"
#include "owo/model/model_protocol.h"
#include "owo/model/stanza_backend.h"

#include "owo/engine/candidate_generator.h"
#include "owo/engine/candidate_partition.h"
#include "owo/engine/exact_code_schema.h"
#include "owo/engine/full_pinyin_schema.h"
#include "owo/engine/lexicon.h"
#include "owo/engine/binary_lexicon.h"
#include "owo/engine/user_frequency.h"
#include "owo/engine/managed_dictionary.h"
#include "owo/engine/user_lexicon_alignment.h"
#include "owo/engine/symbol_composition.h"
#include "owo/engine/rime_lmdg.h"
#include "owo/engine/ranking_context.h"

#include "owo/protocol/messages.h"
#include "owo/protocol/candidate_pages.h"

#include <Windows.h>
#include <sddl.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <iostream>
#include <list>
#include <limits>
#include <mutex>
#include <numeric>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace owo::ipc {
namespace {

void trim_utf8_tail(std::string& text, const std::size_t maximum_bytes) {
    if (text.size() <= maximum_bytes) return;
    std::size_t begin = text.size() - maximum_bytes;
    while (begin < text.size() &&
           (static_cast<unsigned char>(text[begin]) & 0xc0U) == 0x80U) ++begin;
    text.erase(0, begin);
}

void record_agent_context(std::deque<agent::ContextEntry>& history,
                          agent::ContextEntry entry) {
    if (entry.context_id.empty() || entry.text.empty() ||
        entry.application.sensitive_input) return;
    const auto existing = std::find_if(history.begin(), history.end(), [&](const auto& value) {
        return value.context_id == entry.context_id;
    });
    if (existing != history.end()) {
        if (existing->text.size() >= entry.text.size() &&
            existing->text.ends_with(entry.text)) {
            entry.text = existing->text;
        } else if (entry.text.size() < existing->text.size() ||
                   !entry.text.starts_with(existing->text)) {
            entry.text = existing->text + entry.text;
        }
        history.erase(existing);
    }
    trim_utf8_tail(entry.text, agent::kMaximumAgentContextEntryBytes);
    if (entry.created_at_ms == 0) {
        entry.created_at_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
    }
    history.push_back(std::move(entry));
    std::size_t total = 0;
    for (const auto& value : history) total += value.text.size();
    while (history.size() > agent::kMaximumAgentContextEntries ||
           total > agent::kMaximumAgentContextBytes) {
        total -= history.front().text.size();
        history.pop_front();
    }
}

std::string encode_agent_response_for(const agent::Request& request,
                                      agent::Response response) {
    if (response.request_id.empty()) response.request_id = request.request_id.empty()
        ? "req-unknown" : request.request_id;
    if (response.capabilities.empty()) {
        response.capabilities = {"protocol.negotiation", "input.structured",
                                 "context.entries", "context.privacy",
                                 "commands.risk", "errors.structured", "state.progress",
                                 "tasks.slots", "tasks.incremental"};
    }
    if (!response.error_code.empty() && response.error_message.empty())
        response.error_message = response.message;
    if (response.status == agent::Status::disconnected ||
        response.status == agent::Status::timeout) response.retryable = true;
    response.can_cancel = response.status == agent::Status::connecting ||
        response.status == agent::Status::submitting ||
        response.status == agent::Status::thinking ||
        response.status == agent::Status::executing;
    if (response.status == agent::Status::completed ||
        response.status == agent::Status::cancelled) response.progress = 100;
    response.schema_version = request.schema_version;
    return request.schema_version == 2 ? agent::encode_response_v2(response)
                                       : agent::encode_response(response);
}

class CurrentUserPipeSecurity final {
public:
    CurrentUserPipeSecurity() {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return;
        DWORD bytes = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
        std::vector<std::byte> storage(bytes);
        if (bytes == 0 || !GetTokenInformation(token, TokenUser, storage.data(), bytes, &bytes)) {
            CloseHandle(token);
            return;
        }
        const auto* user = reinterpret_cast<const TOKEN_USER*>(storage.data());
        LPWSTR sid_text = nullptr;
        if (!ConvertSidToStringSidW(user->User.Sid, &sid_text)) {
            CloseHandle(token);
            return;
        }
        CloseHandle(token);

        // Restrict the pipe to this Windows user, SYSTEM and administrators.
        // The low mandatory label is intentional: Core may be launched once by
        // the elevated installer, while TSF clients normally run at medium or
        // low integrity in browsers and other sandboxed text hosts.
        const std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sid_text) +
            L")(A;;GA;;;SY)(A;;GA;;;BA)S:(ML;;NW;;;LW)";
        LocalFree(sid_text);
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl.c_str(), SDDL_REVISION_1, &descriptor_, nullptr)) return;
        attributes_.nLength = sizeof(attributes_);
        attributes_.lpSecurityDescriptor = descriptor_;
        attributes_.bInheritHandle = FALSE;
    }

    CurrentUserPipeSecurity(const CurrentUserPipeSecurity&) = delete;
    CurrentUserPipeSecurity& operator=(const CurrentUserPipeSecurity&) = delete;
    ~CurrentUserPipeSecurity() {
        if (descriptor_ != nullptr) LocalFree(descriptor_);
    }

    [[nodiscard]] SECURITY_ATTRIBUTES* get() noexcept {
        return descriptor_ == nullptr ? nullptr : &attributes_;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return descriptor_ != nullptr; }

private:
    PSECURITY_DESCRIPTOR descriptor_{};
    SECURITY_ATTRIBUTES attributes_{};
};

bool lexicon_editor_peer_allowed(HANDLE pipe) {
    if (!ImpersonateNamedPipeClient(pipe)) return false;
    HANDLE token{};
    const bool opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token) != FALSE;
    if (!RevertToSelf()) {
        // Never continue store/file operations under an untrusted client token.
        if (token != nullptr) CloseHandle(token);
        TerminateProcess(GetCurrentProcess(), ERROR_ACCESS_DENIED);
        return false;
    }
    if (!opened) return false;
    DWORD appcontainer{}, bytes{};
    bool allowed = GetTokenInformation(token, TokenIsAppContainer, &appcontainer,
        sizeof(appcontainer), &bytes) && appcontainer == 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &bytes);
    std::vector<std::byte> storage(bytes);
    if (bytes == 0 || !GetTokenInformation(token, TokenIntegrityLevel, storage.data(), bytes, &bytes)) allowed = false;
    else {
        const auto label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(storage.data());
        const auto count = *GetSidSubAuthorityCount(label->Label.Sid);
        allowed = allowed && count != 0 &&
            *GetSidSubAuthority(label->Label.Sid, count - 1) >= SECURITY_MANDATORY_MEDIUM_RID;
    }
    CloseHandle(token);
    return allowed;
}

protocol::ValidationResult io_error(const char* operation) {
    const DWORD error = GetLastError();
    const auto code = error == ERROR_SEM_TIMEOUT || error == ERROR_TIMEOUT
                          ? protocol::ErrorCode::timeout
                          : protocol::ErrorCode::transport_unavailable;
    return {code,
            std::string(operation) + " failed with Win32 error " +
                std::to_string(error)};
}

using Deadline = std::chrono::steady_clock::time_point;

DWORD remaining_milliseconds(const Deadline deadline) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining.count() <= 0) return 0;
    return static_cast<DWORD>((std::min)(remaining.count(),
                                        static_cast<long long>(INFINITE - 1)));
}

bool overlapped_transfer(const HANDLE pipe,
                         void* buffer,
                         const DWORD size,
                         const bool write,
                         const Deadline deadline,
                         DWORD& transferred) {
    OVERLAPPED operation{};
    operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (operation.hEvent == nullptr) return false;
    transferred = 0;
    const BOOL started = write
                             ? WriteFile(pipe, buffer, size, &transferred, &operation)
                             : ReadFile(pipe, buffer, size, &transferred, &operation);
    if (!started && GetLastError() != ERROR_IO_PENDING) {
        CloseHandle(operation.hEvent);
        return false;
    }
    if (!started) {
        const DWORD remaining = remaining_milliseconds(deadline);
        const DWORD wait = remaining == 0 ? WAIT_TIMEOUT
                                          : WaitForSingleObject(operation.hEvent, remaining);
        if (wait != WAIT_OBJECT_0) {
            CancelIoEx(pipe, &operation);
            GetOverlappedResult(pipe, &operation, &transferred, TRUE);
            CloseHandle(operation.hEvent);
            SetLastError(wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_OPERATION_ABORTED);
            return false;
        }
        if (!GetOverlappedResult(pipe, &operation, &transferred, FALSE)) {
            CloseHandle(operation.hEvent);
            return false;
        }
    }
    CloseHandle(operation.hEvent);
    return transferred != 0;
}

bool write_all_with_deadline(const HANDLE pipe,
                             const std::string_view bytes,
                             const Deadline deadline) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto remaining = bytes.size() - offset;
        const auto chunk = static_cast<DWORD>((std::min)(
            remaining, static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
        DWORD written = 0;
        if (!overlapped_transfer(pipe, const_cast<char*>(bytes.data() + offset),
                                 chunk, true, deadline, written)) return false;
        offset += written;
    }
    return true;
}

bool read_exact_with_deadline(const HANDLE pipe,
                              char* output,
                              const DWORD size,
                              const Deadline deadline) {
    DWORD offset = 0;
    while (offset < size) {
        DWORD read = 0;
        if (!overlapped_transfer(pipe, output + offset, size - offset,
                                 false, deadline, read)) return false;
        offset += read;
    }
    return true;
}

std::string read_frame_with_deadline(const HANDLE pipe, const Deadline deadline) {
    std::array<unsigned char, 4> prefix{};
    if (!read_exact_with_deadline(pipe, reinterpret_cast<char*>(prefix.data()), 4,
                                  deadline)) return {};
    const std::uint32_t size = static_cast<std::uint32_t>(prefix[0]) |
                               (static_cast<std::uint32_t>(prefix[1]) << 8U) |
                               (static_cast<std::uint32_t>(prefix[2]) << 16U) |
                               (static_cast<std::uint32_t>(prefix[3]) << 24U);
    if (size == 0 || size > protocol::kMaximumPayloadBytes) {
        SetLastError(ERROR_INVALID_DATA);
        return {};
    }
    std::string payload(size, '\0');
    if (!read_exact_with_deadline(pipe, payload.data(), size, deadline)) return {};
    return payload;
}

bool write_all(const HANDLE pipe, const std::string_view bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto remaining = bytes.size() - offset;
        const auto chunk = static_cast<DWORD>((std::min)(
            remaining, static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
        DWORD written = 0;
        if (!WriteFile(pipe, bytes.data() + offset, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
}

bool read_exact(const HANDLE pipe, char* output, const DWORD size) {
    DWORD offset = 0;
    while (offset < size) {
        DWORD read = 0;
        if (!ReadFile(pipe, output + offset, size - offset, &read, nullptr) || read == 0) {
            return false;
        }
        offset += read;
    }
    return true;
}

bool write_frame(const HANDLE pipe, const std::string_view payload) {
    if (payload.empty() || payload.size() > protocol::kMaximumPayloadBytes) return false;
    return write_all(pipe, protocol::frame(payload));
}

std::string read_frame(const HANDLE pipe) {
    std::array<unsigned char, 4> prefix{};
    if (!read_exact(pipe, reinterpret_cast<char*>(prefix.data()), 4)) return {};
    const std::uint32_t size = static_cast<std::uint32_t>(prefix[0]) |
                               (static_cast<std::uint32_t>(prefix[1]) << 8U) |
                               (static_cast<std::uint32_t>(prefix[2]) << 16U) |
                               (static_cast<std::uint32_t>(prefix[3]) << 24U);
    if (size == 0 || size > protocol::kMaximumPayloadBytes) return {};
    std::string payload(size, '\0');
    if (!read_exact(pipe, payload.data(), size)) return {};
    return payload;
}

std::vector<std::string> preferred_source_segmentation(
    const engine::ParseResult& parsed,
    const std::vector<std::string>& candidate_segments,
    const bool correction_enabled,
    const engine::Candidate* const winning_candidate) {
    const auto source_segments = [&parsed](const engine::ParsePath& path) {
        std::vector<std::string> segments;
        segments.reserve(path.syllables.size());
        for (const auto& syllable : path.syllables) {
            if (syllable.begin >= syllable.end ||
                syllable.end > parsed.normalized_input.size()) return std::vector<std::string>{};
            const auto source = std::string_view(parsed.normalized_input).substr(
                syllable.begin, syllable.end - syllable.begin);
            if (source.empty() || source.find('\'') != std::string_view::npos)
                return std::vector<std::string>{};
            segments.emplace_back(source);
        }
        return segments;
    };
    const auto raw_segments = [&parsed] {
        std::vector<std::string> segments;
        std::size_t begin = 0;
        while (begin < parsed.normalized_input.size()) {
            const auto end = parsed.normalized_input.find('\'', begin);
            const auto length = end == std::string::npos
                                    ? parsed.normalized_input.size() - begin
                                    : end - begin;
            if (length != 0) segments.push_back(parsed.normalized_input.substr(begin, length));
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        return segments;
    };
    const auto exact = std::find_if(
        parsed.paths.begin(), parsed.paths.end(), [](const engine::ParsePath& path) {
            return path.match_kind == engine::InputMatchKind::exact && !path.syllables.empty();
        });
    // Use lexical evidence only for a complete exact candidate whose raw
    // source boundaries are present in the parse graph or validated by a
    // dictionary-backed exact split. Never let a prefix,
    // abbreviation or completed spelling replace the user's actual input.
    const bool winning_exact_source = winning_candidate != nullptr &&
        winning_candidate->match_kind == engine::InputMatchKind::exact &&
        winning_candidate->consumed_input_bytes == parsed.normalized_input.size() &&
        (std::any_of(parsed.paths.begin(), parsed.paths.end(), [&](const auto& path) {
            if (path.match_kind != engine::InputMatchKind::exact ||
                path.syllables.size() != candidate_segments.size()) return false;
            for (std::size_t index = 0; index < path.syllables.size(); ++index) {
                const auto& syllable = path.syllables[index];
                if (!syllable.complete || syllable.end > parsed.normalized_input.size() ||
                    syllable.begin >= syllable.end ||
                    std::string_view(parsed.normalized_input).substr(syllable.begin, syllable.end - syllable.begin) != candidate_segments[index])
                    return false;
            }
            return true;
        }) || [&] {
            if (candidate_segments != winning_candidate->syllables) return false;
            std::string source;
            for (const auto& segment : candidate_segments) source += segment;
            return source == parsed.normalized_input;
        }());
    // Exact full-input evidence can choose a different source boundary even
    // for short input; keep it aligned with the candidate. Retain the existing
    // long-input policy, and never reinterpret user-authored apostrophes.
    if ((parsed.normalized_input.size() >= 12 || winning_exact_source) &&
        parsed.normalized_input.find('\'') == std::string::npos &&
        !candidate_segments.empty())
        return candidate_segments;
    // A complete exact reading is authoritative for short and medium input.
    // Candidate partitioning may place a mixed-abbreviation phrase or an
    // initial-only fallback first, but that must never shorten or rewrite the
    // pinyin preview (heng must remain heng rather than following an h* item).
    if (exact != parsed.paths.end() &&
        std::all_of(exact->syllables.begin(), exact->syllables.end(),
                    [](const engine::Syllable& syllable) {
                        return syllable.complete;
                    }))
        return source_segments(*exact);
    if (!correction_enabled)
        return exact != parsed.paths.end() ? source_segments(*exact) : raw_segments();

    const auto preferred = std::find_if(
        parsed.paths.begin(), parsed.paths.end(), [](const engine::ParsePath& path) {
            return path.match_kind == engine::InputMatchKind::exact &&
                   !path.syllables.empty() &&
                   std::any_of(path.syllables.begin(), path.syllables.end(),
                               [](const engine::Syllable& syllable) {
                                   return !syllable.complete;
                               });
        });
    if (preferred == parsed.paths.end())
        return candidate_segments.empty() ? raw_segments() : std::vector<std::string>{};

    auto segments = source_segments(*preferred);
    if (segments.empty()) return {};
    if (candidate_segments.empty()) return segments;

    std::size_t divergence = 0;
    while (divergence < segments.size() && divergence < candidate_segments.size() &&
           segments[divergence] == candidate_segments[divergence])
        ++divergence;
    if (divergence == segments.size() && divergence == candidate_segments.size()) return {};
    if (divergence >= preferred->syllables.size() ||
        !preferred->syllables[divergence].complete ||
        segments[divergence].size() < 2)
        return {};
    return segments;
}

// Model ranking is latency-sensitive but never worth an unbounded thread per
// keystroke. Keep at most one queued task; a newer composition supersedes a
// task that has not started yet. One already-running model IPC can finish, but
// its result is discarded by the generation/request map below.
class LatestModelTaskQueue {
public:
    using Task = std::function<model::ModelMessage()>;

    LatestModelTaskQueue()
        : worker_([this](const std::stop_token stop) { run(stop); }) {}

    ~LatestModelTaskQueue() {
        worker_.request_stop();
        ready_.notify_all();
    }

    std::future<model::ModelMessage> submit(Task task) {
        Job next{std::move(task), {}};
        auto future = next.completion.get_future();
        {
            std::lock_guard lock(mutex_);
            if (pending_) pending_->completion.set_value({});
            pending_ = std::move(next);
        }
        ready_.notify_one();
        return future;
    }

private:
    struct Job {
        Task task;
        std::promise<model::ModelMessage> completion;
    };

    void run(const std::stop_token stop) {
        while (!stop.stop_requested()) {
            std::optional<Job> job;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, stop, [this] { return pending_.has_value(); });
                if (stop.stop_requested()) break;
                job = std::move(pending_);
                pending_.reset();
            }
            try {
                job->completion.set_value(job->task());
            } catch (...) {
                job->completion.set_value({});
            }
        }
        std::lock_guard lock(mutex_);
        if (pending_) {
            pending_->completion.set_value({});
            pending_.reset();
        }
    }

    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::optional<Job> pending_;
    std::jthread worker_;
};

struct CandidateCacheKey {
    std::string input;
    std::string context_input;
    std::string context;
    std::uint64_t config_generation{};
    std::uint64_t learning_generation{};
    std::uint64_t learning_epoch{};
    std::size_t parse_path_limit{};
    bool correction_enabled{};
    bool contextual_ranking{};
    std::string symbol_layout;
    bool full_pinyin{true};

    bool operator==(const CandidateCacheKey&) const = default;
};

struct CandidateCacheKeyHash {
    std::size_t operator()(const CandidateCacheKey& key) const noexcept {
        auto value = std::hash<std::string>{}(key.input);
        const auto combine = [&value](const std::size_t next) {
            value ^= next + 0x9e3779b9U + (value << 6U) + (value >> 2U);
        };
        combine(std::hash<std::string>{}(key.context_input));
        combine(std::hash<std::string>{}(key.context));
        combine(std::hash<std::uint64_t>{}(key.config_generation));
        combine(std::hash<std::uint64_t>{}(key.learning_generation));
        combine(std::hash<std::uint64_t>{}(key.learning_epoch));
        combine(key.parse_path_limit);
        combine(key.correction_enabled);
        combine(key.contextual_ranking);
        combine(std::hash<std::string>{}(key.symbol_layout));
        combine(key.full_pinyin);
        return value;
    }
};

struct CachedCandidateResult {
    engine::ParseResult parsed;
    std::vector<engine::Candidate> candidates;
    std::size_t generated_limit{};
    bool exhausted{};
    bool model_refined{};
    bool correction_fallback{};
};

std::size_t visible_candidate_count(const std::vector<engine::Candidate>& candidates) {
    return static_cast<std::size_t>(std::find_if(candidates.begin(), candidates.end(),
        [](const auto& value) { return value.model_only; }) - candidates.begin());
}

void preserve_candidate_pool_prefix(
    const std::vector<engine::Candidate>& previous,
    std::vector<engine::Candidate>& expanded, std::size_t full_input_bytes,
    const bool model_refined) {
    if (previous.empty() || expanded.empty()) return;
    std::vector<engine::Candidate> stable;
    stable.reserve(expanded.size());
    std::vector<bool> used(expanded.size());
    std::vector<engine::Candidate> hidden;
    std::size_t sentences = 0;
    std::unordered_map<std::string, std::size_t> reading_counts;
    std::unordered_set<std::string> qualified_readings;
    const auto sentence = [full_input_bytes](const auto& value) {
        return value.consumed_input_bytes == full_input_bytes && value.segment_count > 1 &&
            value.syllables.size() >= 3 && utf8_character_count(value.text) == value.syllables.size();
    };
    for (const auto& existing : previous) {
        if (existing.model_only) continue;
        const auto found = std::find_if(
            expanded.begin(), expanded.end(), [&existing](const auto& candidate) {
                return candidate.text == existing.text &&
                       candidate.consumed_input_bytes == existing.consumed_input_bytes;
            });
        if (found != expanded.end()) {
            const auto index = static_cast<std::size_t>(found - expanded.begin());
            if (used[index]) continue;
            used[index] = true;
        }
        // Already exposed text/ranges/groups must survive a larger beam even
        // when the wider search no longer materializes that exact candidate.
        if (stable.size() >= protocol::kMaximumCandidateCount) break;
        stable.push_back(existing);
        sentences += sentence(existing);
        if (sentence(existing)) ++reading_counts[engine::sentence_reading_key(existing)];
        if (existing.qualified_sentence_reading) qualified_readings.insert(engine::sentence_reading_key(existing));
    }
    const auto original_counts = reading_counts;
    for (const auto& candidate : expanded)
        if (candidate.qualified_sentence_reading && candidate.consumed_input_bytes == full_input_bytes)
            qualified_readings.insert(engine::sentence_reading_key(candidate));
    const auto sentence_limit = std::max(sentences, std::max<std::size_t>(1, qualified_readings.size()) * 2);
    for (std::size_t index = 0; index < expanded.size(); ++index) {
        if (used[index]) continue;
        auto& value = expanded[index];
        if (value.model_only) { hidden.push_back(std::move(value)); continue; }
        if (stable.size() >= protocol::kMaximumCandidateCount) continue;
        if (sentence(value)) {
            const auto reading = engine::sentence_reading_key(value);
            const auto old_reading = original_counts.find(reading);
            const auto source_limit = model_refined && old_reading != original_counts.end() ? old_reading->second : 2;
            if (sentences >= sentence_limit || reading_counts[reading] >= source_limit || !value.qualified_sentence_reading) {
                value.model_only = true; hidden.push_back(std::move(value)); continue;
            }
            ++reading_counts[reading];
        }
        sentences += sentence(value);
        stable.push_back(std::move(value));
    }
    // A hidden item in the middle used to truncate expanded/page slices at
    // that item, even though more visible dictionary/character rows followed.
    stable.insert(stable.end(), std::make_move_iterator(hidden.begin()), std::make_move_iterator(hidden.end()));
    expanded = std::move(stable);
}

std::uint64_t candidate_group(const engine::Candidate& candidate, std::size_t full_input_bytes);

class CandidateResultCache {
public:
    [[nodiscard]] const CachedCandidateResult* peek_existing(const CandidateCacheKey& key) const {
        const auto found = entries_.find(key);
        return found == entries_.end() ? nullptr : &found->second->second;
    }

    [[nodiscard]] std::optional<CachedCandidateResult> get_existing(
        const CandidateCacheKey& key) {
        const auto found = entries_.find(key);
        if (found == entries_.end()) return std::nullopt;
        values_.splice(values_.begin(), values_, found->second);
        return found->second->second;
    }

    [[nodiscard]] std::optional<CachedCandidateResult> get(
        const CandidateCacheKey& key, const std::size_t required_limit) {
        const auto found = entries_.find(key);
        if (found == entries_.end()) return std::nullopt;
        if (!found->second->second.exhausted &&
            visible_candidate_count(found->second->second.candidates) < required_limit) return std::nullopt;
        values_.splice(values_.begin(), values_, found->second);
        return found->second->second;
    }

    bool publish_model_prefix(const CandidateCacheKey& key,
                              const std::vector<std::string>& text,
                              const std::vector<std::uint64_t>& consumed,
                              const std::vector<std::uint64_t>& groups,
                              const std::size_t replaced_count,
                              const std::size_t full_input_bytes,
                              const bool abbreviation_recall,
                              const bool sentence_recall,
                              const bool diversify_sentence_pages) {
        const auto found = entries_.find(key);
        if (found == entries_.end() || text.size() != consumed.size() || text.empty() ||
            (!groups.empty() && groups.size() != text.size())) return false;
        auto& value = found->second->second;
        const auto visible = visible_candidate_count(value.candidates);
        if (text.size() > replaced_count || replaced_count > visible) return false;
        std::vector<engine::Candidate> ordered;
        std::vector<bool> used(value.candidates.size());
        ordered.reserve(visible);
        for (std::size_t index = 0; index < text.size(); ++index) {
            auto match = value.candidates.size();
            for (std::size_t source = 0; source < value.candidates.size(); ++source)
                if (!used[source] && value.candidates[source].text == text[index] &&
                    value.candidates[source].consumed_input_bytes == consumed[index]) { match = source; break; }
            // Only explicit bounded recall may swap an item from another page.
            if (match == value.candidates.size()) return false;
            const auto& source = value.candidates[match];
            const bool recalled_sentence = sentence_recall && source.qualified_sentence_reading &&
                source.segment_count > 1 && source.syllables.size() >= 3 &&
                source.consumed_input_bytes == full_input_bytes;
            if (match >= replaced_count && match < visible && !recalled_sentence &&
                (!abbreviation_recall || !abbreviated_model_alternative(source, full_input_bytes))) return false;
            used[match] = true;
            auto candidate = value.candidates[match]; candidate.model_only = false;
            if (candidate.joint_phrase_partition && !groups.empty())
                candidate.partition_slot = groups[index] == 0 ? engine::CandidatePartitionSlot::sentence
                    : engine::CandidatePartitionSlot::dictionary;
            ordered.push_back(std::move(candidate));
        }
        for (std::size_t index = replaced_count; index < visible; ++index) {
            if (!used[index]) { ordered.push_back(value.candidates[index]); continue; }
            // Bounded word/sentence recall may swap a later item into page
            // one. Fill its old slot from the same displaced display group,
            // preserving page layout, total membership and uniqueness.
            for (std::size_t displaced = 0; displaced < replaced_count; ++displaced) {
                const auto& candidate = value.candidates[displaced];
                if (used[displaced] ||
                    (!sentence_recall && candidate.segment_count > 1 && candidate.consumed_input_bytes == full_input_bytes &&
                     candidate.syllables.size() >= 3) ||
                    (candidate_group(candidate, full_input_bytes) != candidate_group(value.candidates[index], full_input_bytes) &&
                     !(candidate.joint_phrase_partition && value.candidates[index].joint_phrase_partition))) continue;
                used[displaced] = true;
                auto replacement = candidate;
                replacement.partition_slot = value.candidates[index].partition_slot;
                ordered.push_back(std::move(replacement));
                break;
            }
        }
        // One authoritative presentation snapshot per input/context/config key.
        // Displaced/unused hidden alternatives are not additional visible pages.
        value.candidates = std::move(ordered);
        if (diversify_sentence_pages) {
            std::vector<std::size_t> slots;
            std::vector<engine::Candidate> sentences;
            for (std::size_t index = 0; index < value.candidates.size(); ++index) {
                if (candidate_group(value.candidates[index], full_input_bytes) != 0) continue;
                slots.push_back(index);
                sentences.push_back(std::move(value.candidates[index]));
            }
            engine::arrange_sentence_reading_pages(sentences);
            for (std::size_t index = 0; index < slots.size(); ++index) {
                sentences[index].partition_slot = engine::CandidatePartitionSlot::sentence;
                value.candidates[slots[index]] = std::move(sentences[index]);
            }
        }
        value.model_refined = true;
        return true;
    }

    void put(CandidateCacheKey key, CachedCandidateResult value) {
        if (const auto found = entries_.find(key); found != entries_.end()) {
            found->second->second = std::move(value);
            values_.splice(values_.begin(), values_, found->second);
            return;
        }
        values_.emplace_front(std::move(key), std::move(value));
        entries_.emplace(values_.front().first, values_.begin());
        if (values_.size() <= kCapacity) return;
        entries_.erase(values_.back().first);
        values_.pop_back();
    }

private:
    static constexpr std::size_t kCapacity = 128;
    using ValueList = std::list<std::pair<CandidateCacheKey, CachedCandidateResult>>;
    ValueList values_;
    std::unordered_map<CandidateCacheKey, ValueList::iterator,
                       CandidateCacheKeyHash> entries_;
};

bool is_double_initial_input(const std::string_view input) {
    if (input.size() != 2) return false;
    constexpr std::string_view vowels = "aeiouv";
    return std::all_of(input.begin(), input.end(), [vowels](char value) {
        if (value >= 'A' && value <= 'Z')
            value = static_cast<char>(value - 'A' + 'a');
        return value >= 'a' && value <= 'z' &&
               vowels.find(value) == std::string_view::npos;
    });
}

std::vector<std::size_t> utf8_boundaries(const std::string_view text) {
    std::vector<std::size_t> boundaries{0};
    for (std::size_t index = 0; index < text.size(); ++index) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if ((byte & 0xc0U) != 0x80U && index != 0) boundaries.push_back(index);
    }
    boundaries.push_back(text.size());
    return boundaries;
}

std::string_view utf8_prefix(const std::string_view text,
                             const std::size_t characters) {
    const auto boundaries = utf8_boundaries(text);
    if (boundaries.size() <= 1) return {};
    const auto count = std::min(characters, boundaries.size() - 1);
    return text.substr(0, boundaries[count]);
}

std::string_view utf8_suffix(const std::string_view text,
                             const std::size_t characters) {
    const auto boundaries = utf8_boundaries(text);
    if (boundaries.size() <= 1) return {};
    const auto count = std::min(characters, boundaries.size() - 1);
    return text.substr(boundaries[boundaries.size() - 1 - count]);
}

struct ContextualLexiconMatch {
    std::string candidate;
    std::size_t combined_syllables{};
    std::uint32_t frequency{};
    std::size_t original_index{};
};

std::vector<std::string> contextual_lexicon_preferences(
    const engine::Lexicon& lexicon,
    const engine::ParseResult& previous,
    const std::string_view context,
    const std::vector<engine::Candidate>& candidates,
    const std::size_t limit = 2) {
    if (!previous.valid || context.empty() || candidates.empty() || limit == 0)
        return {};
    const auto previous_path = std::find_if(
        previous.paths.begin(), previous.paths.end(),
        [](const engine::ParsePath& path) {
            return path.match_kind == engine::InputMatchKind::exact &&
                   !path.syllables.empty();
        });
    if (previous_path == previous.paths.end()) return {};

    std::vector<ContextualLexiconMatch> matches;
    for (std::size_t candidate_index = 0; candidate_index < candidates.size();
         ++candidate_index) {
        const auto& candidate = candidates[candidate_index];
        if (candidate.model_only || candidate.text.empty() ||
            candidate.syllables.empty()) continue;
        const auto candidate_count = utf8_character_count(candidate.text);
        // Evidence for the first character is not evidence for an entire
        // homophone word. Match the complete current word, with at most four
        // syllables across the boundary; single-character adaptation remains.
        if (candidate_count != candidate.syllables.size() || candidate_count > 3) continue;
        std::optional<ContextualLexiconMatch> best;
        const auto previous_limit = std::min<std::size_t>(
            2, previous_path->syllables.size());
        for (std::size_t previous_count = 1; previous_count <= previous_limit;
             ++previous_count) {
            if (previous_count + candidate_count > 4) continue;
            const auto previous_text = utf8_suffix(context, previous_count);
            if (utf8_character_count(previous_text) != previous_count) continue;
            {
                std::vector<std::string_view> reading;
                reading.reserve(previous_count + candidate_count);
                const auto previous_begin =
                    previous_path->syllables.size() - previous_count;
                for (std::size_t index = previous_begin;
                     index < previous_path->syllables.size(); ++index)
                    reading.push_back(previous_path->syllables[index].text);
                for (std::size_t index = 0; index < candidate_count; ++index)
                    reading.push_back(candidate.syllables[index]);
                const std::string expected = std::string(previous_text) +
                    std::string(utf8_prefix(candidate.text, candidate_count));
                for (const auto& entry : lexicon.lookup(reading)) {
                    if (entry.text != expected) continue;
                    const ContextualLexiconMatch current{
                        candidate.text, reading.size(), entry.frequency,
                        candidate_index};
                    if (!best || current.combined_syllables > best->combined_syllables ||
                        (current.combined_syllables == best->combined_syllables &&
                         current.frequency > best->frequency))
                        best = current;
                }
            }
        }
        if (best) matches.push_back(std::move(*best));
    }
    std::stable_sort(matches.begin(), matches.end(),
                     [](const auto& left, const auto& right) {
        if (left.combined_syllables != right.combined_syllables)
            return left.combined_syllables > right.combined_syllables;
        if (left.frequency != right.frequency)
            return left.frequency > right.frequency;
        return left.original_index < right.original_index;
    });
    std::vector<std::string> preferences;
    for (const auto& match : matches) {
        if (std::find(preferences.begin(), preferences.end(), match.candidate) !=
            preferences.end()) continue;
        preferences.push_back(match.candidate);
        if (preferences.size() == limit) break;
    }
    return preferences;
}

std::vector<std::string> numeric_suffix_preferences(const std::vector<engine::Candidate>& candidates,
                                                     const std::size_t input_bytes) {
    // Chinese number followers: ordinals/identifiers, classifiers, time,
    // money and measurement. Match candidate text, never a particular pinyin
    // spelling or number. Do not create candidates or move incomplete rivals.
    constexpr std::string_view units[]{"号", "号楼", "号线", "楼", "层", "栋", "座", "页", "章", "节", "集", "段",
        "个", "位", "名", "人", "只", "条", "张", "本", "件", "份", "套", "对", "双", "辆", "台", "部", "间", "瓶", "杯",
        "次", "遍", "场", "局", "组", "批", "班", "站", "门", "课", "期", "分", "秒", "点", "时", "分钟", "小时",
        "天", "日", "周", "星期", "月", "个月", "年", "岁", "毫米", "厘米", "米", "公里", "千米", "平方米", "立方米",
        "升", "毫升", "克", "公斤", "千克", "斤", "吨", "度", "摄氏度", "元", "角", "块", "万元", "亿", "万", "倍", "成"};
    std::vector<std::string> preferences;
    for (const auto& candidate : candidates) {
        if (candidate.model_only || candidate.match_kind != engine::InputMatchKind::exact ||
            candidate.consumed_input_bytes != input_bytes || candidate.segment_count != 1 ||
            std::ranges::find(units, std::string_view(candidate.text)) == std::end(units)) continue;
        if (std::ranges::find(preferences, candidate.text) == preferences.end())
            preferences.push_back(candidate.text);
        if (preferences.size() == 2) break;
    }
    return preferences;
}

void promote_contextual_preferences(
    const std::vector<std::string>& preferences,
    std::vector<engine::Candidate>& candidates) {
    for (auto preference = preferences.rbegin(); preference != preferences.rend();
         ++preference) {
        const auto found = std::find_if(
            candidates.begin(), candidates.end(), [&preference](const engine::Candidate& candidate) {
                return candidate.text == *preference;
            });
        if (found == candidates.end()) continue;
        const auto consumed = found->consumed_input_bytes;
        auto tier_begin = std::find_if(
            candidates.begin(), found, [consumed](const engine::Candidate& candidate) {
                return candidate.consumed_input_bytes == consumed;
            });
        if (tier_begin == found) continue;
        auto promoted = std::move(*found);
        candidates.erase(found);
        candidates.insert(tier_begin, std::move(promoted));
    }
}

// Compatibility layout used before candidate partitioning was introduced.
// Double-initial input keeps full-input dictionary candidates on the left and
// prefix characters on the right, with the odd slot assigned to the left.
void arrange_double_initial_pages(std::vector<engine::Candidate>& candidates,
                                  const std::size_t page_size,
                                  const std::size_t full_input_bytes) {
    if (page_size == 0 || candidates.empty()) return;
    std::vector<engine::Candidate> dictionary;
    std::vector<engine::Candidate> prefixes;
    dictionary.reserve(candidates.size());
    prefixes.reserve(candidates.size());
    for (auto& candidate : candidates) {
        if (candidate.consumed_input_bytes == full_input_bytes)
            dictionary.push_back(std::move(candidate));
        else
            prefixes.push_back(std::move(candidate));
    }
    const auto left_count = (page_size + 1) / 2;
    const auto right_count = page_size / 2;
    std::vector<engine::Candidate> paged;
    paged.reserve(candidates.size());
    std::size_t dictionary_index = 0;
    std::size_t prefix_index = 0;
    while (dictionary_index < dictionary.size() || prefix_index < prefixes.size()) {
        const auto dictionary_end = std::min(dictionary.size(), dictionary_index + left_count);
        while (dictionary_index < dictionary_end)
            paged.push_back(std::move(dictionary[dictionary_index++]));
        const auto prefix_end = std::min(prefixes.size(), prefix_index + right_count);
        while (prefix_index < prefix_end)
            paged.push_back(std::move(prefixes[prefix_index++]));
        const auto remainder = paged.size() % page_size;
        if (remainder != 0 &&
            (dictionary_index == dictionary.size() || prefix_index == prefixes.size())) {
            auto missing = page_size - remainder;
            while (missing != 0 && dictionary_index < dictionary.size()) {
                paged.push_back(std::move(dictionary[dictionary_index++]));
                --missing;
            }
            while (missing != 0 && prefix_index < prefixes.size()) {
                paged.push_back(std::move(prefixes[prefix_index++]));
                --missing;
            }
        }
    }
    candidates = std::move(paged);
}

std::uint64_t candidate_group(const engine::Candidate& candidate,
                              const std::size_t full_input_bytes) {
    const auto characters = utf8_character_count(candidate.text);
    if (candidate.user_preferred() && candidate.segment_count == 1 && characters >= 2)
        return static_cast<std::uint64_t>(protocol::CandidateGroup::dictionary);
    // A common scoring band may exchange words/sentences, but cannot turn
    // every member into a sentence display slot or inflate per-page quotas.
    if (candidate.partition_slot == engine::CandidatePartitionSlot::sentence)
        return static_cast<std::uint64_t>(protocol::CandidateGroup::sentence);
    if (candidate.partition_slot == engine::CandidatePartitionSlot::dictionary)
        return static_cast<std::uint64_t>(protocol::CandidateGroup::dictionary);
    const bool sentence = candidate.consumed_input_bytes == full_input_bytes &&
                          candidate.syllables.size() >= 3 &&
                          characters == candidate.syllables.size() &&
                          candidate.segment_count > 1;
    if (sentence)
        return static_cast<std::uint64_t>(protocol::CandidateGroup::sentence);
    // Multi-character compositions are allowed in the dictionary area after
    // arrange_partitioned_candidate_pages applies its bounded fallback quota.
    if (characters >= 2)
        return static_cast<std::uint64_t>(protocol::CandidateGroup::dictionary);
    if (characters == 1)
        return static_cast<std::uint64_t>(protocol::CandidateGroup::single_character);
    return (std::numeric_limits<std::uint64_t>::max)();
}

void arrange_partitioned_candidate_pages(
    std::vector<engine::Candidate>& candidates,
    const std::size_t page_size,
    const std::size_t full_input_bytes,
    const bool single_syllable_input,
    const bool corrected_single_syllable) {
    if (page_size < 4 || candidates.empty()) return;
    std::vector<engine::Candidate> sentences;
    std::vector<engine::Candidate> dictionary_candidates;
    std::vector<engine::Candidate> single_characters;
    const auto sentence_capacity = engine::sentence_candidate_limit(candidates, full_input_bytes);
    std::unordered_map<std::string, std::size_t> source_sentences;
    sentences.reserve(sentence_capacity);
    dictionary_candidates.reserve(candidates.size());
    single_characters.reserve(candidates.size());
    for (auto& candidate : candidates) {
        const auto group = static_cast<protocol::CandidateGroup>(
            candidate_group(candidate, full_input_bytes));
        switch (group) {
            case protocol::CandidateGroup::sentence:
                if (sentences.size() < sentence_capacity &&
                    source_sentences[engine::sentence_reading_key(candidate)]++ < 2)
                    sentences.push_back(std::move(candidate));
                break;
            case protocol::CandidateGroup::dictionary:
                dictionary_candidates.push_back(std::move(candidate));
                break;
            case protocol::CandidateGroup::single_character:
                single_characters.push_back(std::move(candidate));
                break;
        }
    }

    engine::arrange_sentence_reading_pages(sentences);
    const auto exact_learned_whole_word = [full_input_bytes](const engine::Candidate& candidate) {
        return candidate.user_preferred() && candidate.segment_count == 1 &&
            candidate.match_kind == engine::InputMatchKind::exact &&
            candidate.consumed_input_bytes == full_input_bytes &&
            utf8_character_count(candidate.text) == candidate.syllables.size();
    };
    // The generator works with an internal pool that is intentionally much
    // larger than one visible page. Its pool-relative placement can therefore
    // bury the first character of the best sentence behind every homophone.
    // Within the optional partitioned layout, keep that character first in the
    // single-character area; the configured page split then determines its
    // exact visible slot without relying on a hard-coded page size.
    if (!single_characters.empty() && !corrected_single_syllable) {
        std::vector<std::string> preferred_heads;
        preferred_heads.reserve(2);
        const auto collect_head = [&](const engine::Candidate& candidate) {
            if (preferred_heads.size() == 2 ||
                candidate.consumed_input_bytes != full_input_bytes) return;
            const auto head = std::string(utf8_prefix(candidate.text, 1));
            if (head.empty() ||
                std::find(preferred_heads.begin(), preferred_heads.end(), head) !=
                    preferred_heads.end()) return;
            preferred_heads.push_back(head);
        };
        for (const auto& candidate : dictionary_candidates)
            if (exact_learned_whole_word(candidate)) collect_head(candidate);
        for (const auto& sentence : sentences) collect_head(sentence);
        for (const auto& candidate : dictionary_candidates) {
            if (preferred_heads.size() == 2) break;
            if (candidate.segment_count == 1) collect_head(candidate);
        }
        std::vector<engine::Candidate> reordered;
        reordered.reserve(single_characters.size());
        std::vector<bool> used(single_characters.size());
        for (std::size_t index = 0; index < single_characters.size(); ++index) {
            if (!single_characters[index].user_preferred()) continue;
            used[index] = true;
            reordered.push_back(std::move(single_characters[index]));
        }
        for (const auto& head : preferred_heads) {
            const auto found = std::find_if(
                single_characters.begin(), single_characters.end(),
                [&](const engine::Candidate& candidate) {
                    return candidate.text == head;
                });
            if (found == single_characters.end()) continue;
            const auto index = static_cast<std::size_t>(found - single_characters.begin());
            if (used[index]) continue;
            used[index] = true;
            reordered.push_back(std::move(*found));
        }
        for (std::size_t index = 0; index < single_characters.size(); ++index)
            if (!used[index]) reordered.push_back(std::move(single_characters[index]));
        single_characters = std::move(reordered);
    }

    // A phrase head such as qi in qi+an must not displace a complete qian
    // character, even when the whole-input phrase was strongly ranked.
    engine::prioritize_complete_characters(single_characters, full_input_bytes);

    // Real multi-character dictionary entries have no quota. Compositions
    // only fill the unused capacity of two configured pages:
    // page_size * 2 - real dictionary entries. Single characters are excluded
    // from both sides of this calculation.
    const auto real_dictionary_count = static_cast<std::size_t>(std::count_if(
        dictionary_candidates.begin(), dictionary_candidates.end(),
        [](const engine::Candidate& candidate) { return candidate.segment_count == 1; }));
    const auto dictionary_capacity = page_size * 2;
    const auto composition_limit = real_dictionary_count < dictionary_capacity
                                       ? dictionary_capacity - real_dictionary_count
                                       : std::size_t{0};
    std::vector<engine::Candidate> dictionary;
    dictionary.reserve(dictionary_candidates.size());
    std::size_t compositions_kept = 0;
    for (auto& candidate : dictionary_candidates) {
        if (candidate.segment_count > 1 && compositions_kept >= composition_limit)
            continue;
        if (candidate.segment_count > 1) ++compositions_kept;
        dictionary.push_back(std::move(candidate));
    }

    // A generated sentence is normally the most useful whole-input result,
    // but compact abbreviations can also produce weak character combinations
    // beside a much stronger real phrase. Do not let the fixed group order put
    // “我市吗” ahead of the dictionary-backed “为什么”. This is score-driven
    // and applies to every input: sentence-first remains the default unless a
    // real whole-input dictionary entry has stronger evidence AND the
    // competing sentences lack a verified exact-reading phrase chain. An
    // exact learned whole word preserves the generator's personalization
    // precedence even when it also has a compositional sentence spelling.
    const bool coherent_exact_sentence = std::any_of(
        sentences.begin(), sentences.end(), [](const engine::Candidate& candidate) {
            return candidate.match_kind == engine::InputMatchKind::exact &&
                   candidate.coherence_score > 0;
        });
    const auto best_sentence_score = sentences.empty()
        ? (std::numeric_limits<std::int64_t>::min)()
        : std::max_element(sentences.begin(), sentences.end(),
                           [](const engine::Candidate& left,
                              const engine::Candidate& right) {
                               return left.score < right.score;
                           })->score;
    const auto best_whole_dictionary = std::max_element(
        dictionary.begin(), dictionary.end(),
        [full_input_bytes, &exact_learned_whole_word](const engine::Candidate& left,
                           const engine::Candidate& right) {
            const auto evidence = [full_input_bytes, &exact_learned_whole_word](const engine::Candidate& value) {
                const bool whole = value.segment_count == 1 &&
                    value.consumed_input_bytes == full_input_bytes;
                return std::pair{whole && exact_learned_whole_word(value), whole
                    ? value.score : (std::numeric_limits<std::int64_t>::min)()};
            };
            return evidence(left) < evidence(right);
        });
    // An original abbreviation sentence remains available beside a repaired
    // whole syllable, but must not take over its leading character partition.
    const bool dictionary_before_sentences = corrected_single_syllable || (
        !sentences.empty() && best_whole_dictionary != dictionary.end() &&
        best_whole_dictionary->segment_count == 1 &&
        best_whole_dictionary->consumed_input_bytes == full_input_bytes &&
        // Learning an existing sentence turns it into a whole user word. It
        // must not become LESS preferred merely because its structural group
        // changes from sentence to dictionary after the first commit.
        (exact_learned_whole_word(*best_whole_dictionary) ||
         (!coherent_exact_sentence && best_whole_dictionary->score > best_sentence_score)));

    std::vector<engine::Candidate> paged;
    paged.reserve(sentences.size() + dictionary.size() + single_characters.size());
    std::size_t dictionary_index = 0;
    std::size_t single_index = 0;
    std::size_t sentence_index = 0;
    bool first_page = true;
    while (first_page || sentence_index < sentences.size() || dictionary_index < dictionary.size() ||
           single_index < single_characters.size()) {
        const auto reserved = static_cast<std::size_t>(dictionary_index < dictionary.size()) +
            static_cast<std::size_t>(single_index < single_characters.size());
        const auto sentence_count = std::min({std::size_t{2}, sentences.size() - sentence_index,
                                              page_size - reserved});
        const auto sentence_end = sentence_index + sentence_count;
        if (!dictionary_before_sentences) {
            while (sentence_index < sentence_end)
                paged.push_back(std::move(sentences[sentence_index++]));
        }
        const auto available = page_size - std::min(page_size, sentence_count);
        // For an odd remaining count, dictionary is the left-hand floor and
        // single characters are the right-hand ceiling (5 -> 2 + 3).
        auto dictionary_count = std::min(
            available / 2, dictionary.size() - dictionary_index);
        auto single_count = std::min(
            (available + 1) / 2,
            single_characters.size() - single_index);
        auto unfilled = available - dictionary_count - single_count;
        const auto extra_dictionary = std::min(
            unfilled, dictionary.size() - dictionary_index - dictionary_count);
        dictionary_count += extra_dictionary;
        unfilled -= extra_dictionary;
        single_count += std::min(
            unfilled, single_characters.size() - single_index - single_count);

        const auto single_end = single_index + single_count;
        const auto dictionary_end = dictionary_index + dictionary_count;
        // A compact input that is itself one complete syllable expresses a
        // stronger single-character intent than an alternative cross-boundary
        // parse (for example liang versus li'ang). Use the same area order on
        // every page, including the rows returned by the expanded view. Keep
        // each area's quota unchanged (odd pages still give characters one more).
        if (single_syllable_input) {
            while (single_index < single_end)
                paged.push_back(std::move(single_characters[single_index++]));
            while (dictionary_index < dictionary_end)
                paged.push_back(std::move(dictionary[dictionary_index++]));
            if (dictionary_before_sentences)
                while (sentence_index < sentence_end)
                    paged.push_back(std::move(sentences[sentence_index++]));
        } else if (dictionary_before_sentences) {
            while (dictionary_index < dictionary_end)
                paged.push_back(std::move(dictionary[dictionary_index++]));
            while (sentence_index < sentence_end)
                paged.push_back(std::move(sentences[sentence_index++]));
            while (single_index < single_end)
                paged.push_back(std::move(single_characters[single_index++]));
        } else {
            while (dictionary_index < dictionary_end)
                paged.push_back(std::move(dictionary[dictionary_index++]));
            while (single_index < single_end)
                paged.push_back(std::move(single_characters[single_index++]));
        }

        first_page = false;
        if (sentence_count + dictionary_count + single_count == 0) break;
    }
    candidates = std::move(paged);
}

std::vector<std::uint64_t> candidate_groups_for_order(
    const std::vector<std::string>& candidates,
    const std::vector<std::uint64_t>& consumed,
    const std::vector<std::string>& original_candidates,
    const std::vector<std::uint64_t>& original_consumed,
    const std::vector<std::uint64_t>& original_groups) {
    if (candidates.size() != consumed.size() ||
        original_candidates.size() != original_consumed.size() ||
        original_candidates.size() != original_groups.size()) return {};
    std::vector<std::uint64_t> groups;
    groups.reserve(candidates.size());
    std::vector<bool> used(original_candidates.size());
    for (std::size_t index = 0; index < candidates.size(); ++index) {
        std::size_t match = original_candidates.size();
        for (std::size_t original = 0; original < original_candidates.size(); ++original) {
            if (used[original] || candidates[index] != original_candidates[original] ||
                consumed[index] != original_consumed[original]) continue;
            match = original;
            break;
        }
        if (match == original_candidates.size()) return {};
        used[match] = true;
        groups.push_back(original_groups[match]);
    }
    return groups;
}

void restore_candidate_group_order(std::vector<std::string>& candidates,
                                   std::vector<std::uint64_t>& consumed,
                                   std::vector<std::uint64_t>& groups,
                                   const std::vector<std::uint64_t>& layout,
                                   const std::vector<bool>& joint,
                                   const std::vector<bool>& layout_joint,
                                   const std::vector<std::uint64_t>& layout_consumed) {
    if (candidates.size() != consumed.size() || candidates.size() != groups.size()) return;
    std::vector<std::size_t> indices;
    indices.reserve(candidates.size());
    std::vector<bool> used(candidates.size());
    std::vector<std::uint64_t> destinations;
    const auto desired_count = std::min(layout.size(), candidates.size());
    for (std::size_t slot = 0; slot < desired_count; ++slot) {
        for (std::size_t index = 0; index < groups.size(); ++index) {
            const bool joint_slot = slot < layout_joint.size() && layout_joint[slot] &&
                layout[slot] <= 1;
            const bool joint_candidate = index < joint.size() && joint[index] && groups[index] <= 1;
            if (used[index] || (joint_slot ? !joint_candidate : groups[index] != layout[slot])) continue;
            // A dictionary display slot may hold a partial commit. An
            // expanded model update must not replace every such prefix with
            // whole-input words merely because both use the dictionary group.
            if (!joint_slot && layout[slot] == 1 && slot < layout_consumed.size() &&
                consumed[index] != layout_consumed[slot]) continue;
            used[index] = true;
            indices.push_back(index);
            destinations.push_back(layout[slot]);
            break;
        }
    }
    for (std::size_t index = 0; index < candidates.size(); ++index)
        if (!used[index]) { indices.push_back(index); destinations.push_back(groups[index]); }
    std::vector<std::string> ordered_candidates;
    std::vector<std::uint64_t> ordered_consumed;
    std::vector<std::uint64_t> ordered_groups;
    ordered_candidates.reserve(indices.size());
    ordered_consumed.reserve(indices.size());
    ordered_groups.reserve(indices.size());
    for (const auto index : indices) {
        ordered_candidates.push_back(std::move(candidates[index]));
        ordered_consumed.push_back(consumed[index]);
        ordered_groups.push_back(destinations[ordered_groups.size()]);
    }
    candidates = std::move(ordered_candidates);
    consumed = std::move(ordered_consumed);
    groups = std::move(ordered_groups);
}

HANDLE open_pipe_with_deadline(const wchar_t* pipe_name,
                               const std::chrono::steady_clock::time_point deadline) {
    for (;;) {
        const DWORD remaining = remaining_milliseconds(deadline);
        if (remaining == 0) {
            SetLastError(ERROR_SEM_TIMEOUT);
            return INVALID_HANDLE_VALUE;
        }
        if (!WaitNamedPipeW(pipe_name, remaining)) {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND) return INVALID_HANDLE_VALUE;
            Sleep((std::min)(remaining, 2UL));
            continue;
        }
        const HANDLE pipe = CreateFileW(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) return pipe;
        const DWORD error = GetLastError();
        if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND)
            return INVALID_HANDLE_VALUE;
        Sleep((std::min)(remaining, 2UL));
    }
}

}  // namespace

ExchangeResult exchange(const wchar_t* pipe_name,
                        const std::string_view request,
                        const std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const HANDLE pipe = open_pipe_with_deadline(pipe_name, deadline);
    if (pipe == INVALID_HANDLE_VALUE) return {io_error("CreateFileW"), {}};

    if (request.empty() || request.size() > protocol::kMaximumPayloadBytes ||
        !write_all_with_deadline(pipe, protocol::frame(request), deadline)) {
        const auto status = io_error("WriteFile");
        CloseHandle(pipe);
        return {status, {}};
    }
    auto response = read_frame_with_deadline(pipe, deadline);
    if (response.empty()) {
        const auto status = io_error("ReadFile");
        CloseHandle(pipe);
        return {status, {}};
    }
    CloseHandle(pipe);
    return {{}, std::move(response)};
}

PersistentPipeClient::PersistentPipeClient(std::wstring pipe_name)
    : pipe_name_(std::move(pipe_name)) {}

PersistentPipeClient::~PersistentPipeClient() { reset(); }

void PersistentPipeClient::reset() noexcept {
    if (pipe_ == nullptr) return;
    CloseHandle(static_cast<HANDLE>(pipe_));
    pipe_ = nullptr;
}

ExchangeResult PersistentPipeClient::exchange(
    const std::string_view request, const std::chrono::milliseconds timeout) {
    if (request.empty() || request.size() > protocol::kMaximumPayloadBytes)
        return {{protocol::ErrorCode::invalid_payload, "invalid request size"}, {}};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (pipe_ == nullptr) {
            const HANDLE opened = open_pipe_with_deadline(pipe_name_.c_str(), deadline);
            if (opened == INVALID_HANDLE_VALUE) return {io_error("CreateFileW"), {}};
            pipe_ = opened;
        }
        const HANDLE pipe = static_cast<HANDLE>(pipe_);
        if (write_all_with_deadline(pipe, protocol::frame(request), deadline)) {
            auto response = read_frame_with_deadline(pipe, deadline);
            if (!response.empty()) return {{}, std::move(response)};
        }
        const auto status = io_error("persistent pipe exchange");
        reset();
        if (attempt != 0 || remaining_milliseconds(deadline) == 0)
            return {status, {}};
    }
    return {io_error("persistent pipe exchange"), {}};
}

int run_core_server(const wchar_t* pipe_name, const engine::Lexicon& base_lexicon,
                    engine::UserFrequencyStore* user_frequency,
                    const wchar_t* model_pipe_name,
                    const config::ConfigMonitor* config_monitor,
                    core::PluginExecutor* plugin_executor,
                    const engine::RimeLmdg* lmdg) {
    const engine::FullPinyinSchema full_pinyin_schema;
    const engine::ExactCodeSchema exact_code_schema;
    auto dictionary_root = user_frequency != nullptr && !user_frequency->storage_path().empty()
        ? user_frequency->storage_path().parent_path() / "dictionaries" : std::filesystem::path{};
    const auto override_size = GetEnvironmentVariableW(L"OWO_DICTIONARY_STORE_PATH", nullptr, 0);
    if (override_size > 1 && override_size < 32768) {
        std::wstring override_path(override_size, L'\0');
        const auto copied = GetEnvironmentVariableW(L"OWO_DICTIONARY_STORE_PATH", override_path.data(), override_size);
        if (copied > 0 && copied < override_size) { override_path.resize(copied); dictionary_root = override_path; }
    }
    engine::ManagedDictionaryModel dictionary_sources(user_frequency, dictionary_root);
    // Prepare/map imported dictionaries while the server finishes startup.
    // refresh() only polls a single worker; no source parsing on key requests.
    dictionary_sources.refresh();
    const engine::MemoryLexicon empty_lexicon({});
    const engine::CombinedLexicon combined_lexicon(base_lexicon, dictionary_sources.phonetic_lexicon());
    const engine::CandidateGenerator base_generator(base_lexicon, nullptr,
        user_frequency != nullptr || !dictionary_root.empty() ? &dictionary_sources : nullptr);
    const engine::CandidateGenerator empty_generator(empty_lexicon, nullptr,
        user_frequency != nullptr || !dictionary_root.empty() ? &dictionary_sources : nullptr);
    const engine::CandidateGenerator combined_generator(combined_lexicon, nullptr, &dictionary_sources);
    const engine::CandidateGenerator imported_generator(dictionary_sources.phonetic_lexicon(), nullptr, &dictionary_sources);
    std::size_t unflushed_selections = 0;
    int exit_code = 0;
    bool running = true;
    struct PendingModelRequest {
        CandidateCacheKey cache_key;
        std::future<model::ModelMessage> future;
        std::chrono::steady_clock::time_point created;
        std::vector<std::string> candidates;
        std::vector<std::uint64_t> candidate_consumed;
        std::vector<std::uint64_t> candidate_groups;
        std::vector<std::uint64_t> candidate_confidence;
        std::vector<bool> joint_phrase_partition;
        std::vector<bool> generated_sentences;
        std::vector<std::uint64_t> sentence_segments;
        std::vector<std::string> sentence_readings;
        std::vector<std::string> sentence_head_identities;
        std::size_t sentence_limit{};
        std::size_t full_input_bytes{};
        std::size_t visible_count{};
        std::size_t page_size{};
        bool expanded{};
        bool partitioned{};
        bool sentence_recall{};
        bool abbreviation_recall{};
        bool stanza_enabled{};
        bool syntax_boundaries_enabled{};
        std::vector<std::string> contextual_preferences;
        std::vector<std::string> learned_preferences;
    };
    std::unordered_map<std::string, PendingModelRequest> model_requests;
    struct PendingAgentRequest {
        std::future<core::PluginExecutionResult> future;
        std::stop_source cancellation;
        std::chrono::steady_clock::time_point created;
    };
    std::unordered_map<std::string, PendingAgentRequest> agent_requests;
    std::deque<agent::ContextEntry> agent_context_history;
    std::uint64_t agent_context_sequence{};
    LatestModelTaskQueue model_queue;
    struct SymbolRequestState {
        engine::SymbolComposition composition;
        CandidateCacheKey identity;
        std::vector<std::optional<protocol::Message>> first_pages;
        std::unordered_map<std::string, std::vector<std::string>> source_segments;
        std::vector<std::string> preview_segments;
        std::vector<std::vector<std::string>> following;
        std::vector<std::vector<std::uint64_t>> following_groups;
        std::string preview;
    };
    std::unordered_map<std::string, std::shared_ptr<SymbolRequestState>> symbol_requests;
    CandidateResultCache candidate_cache;
    struct PendingCandidateRefinement {
        std::uint64_t request_id{};
        std::uint64_t context_generation{};
        CandidateCacheKey cache_key;
        engine::ParseResult parsed;
    };
    std::optional<PendingCandidateRefinement> pending_candidate_refinement;
    engine::FullPinyinIncrementalState incremental_parse_state;
    std::uint64_t learning_generation = 0;
    const auto lexicon_revision_base = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count()) ^
        (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32);
    const auto model_key = [](const std::uint64_t request_id, const std::uint64_t generation) {
        return std::to_string(request_id) + ':' + std::to_string(generation);
    };
    CurrentUserPipeSecurity pipe_security;
    if (!pipe_security) return 2;
    const HANDLE ready_event = std::wstring_view(pipe_name) == kCorePipeName
                                   ? CreateEventW(nullptr, TRUE, FALSE,
                                                  L"Local\\OwO.InputMethod.Core.Ready.P1")
                                   : nullptr;
    bool ready_signalled = false;
    std::uint64_t preview_request_id = std::numeric_limits<std::uint64_t>::max();
    while (running) {
        const HANDLE pipe = CreateNamedPipeW(
            pipe_name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, protocol::kMaximumPayloadBytes + 4U, protocol::kMaximumPayloadBytes + 4U,
            5000, pipe_security.get());
        if (pipe == INVALID_HANDLE_VALUE) {
            if (ready_event != nullptr) CloseHandle(ready_event);
            return 2;
        }
        if (!ready_signalled) {
            if (ready_event != nullptr) SetEvent(ready_event);
            ready_signalled = true;
        }

        const BOOL connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (!connected) {
            CloseHandle(pipe);
            continue;
        }

        while (running) {
        const auto request_json = read_frame(pipe);
        if (request_json.empty()) break;
        auto incoming = protocol::decode_message(request_json);
        diagnostics::CandidateTiming::instance().refresh();
        const auto diagnostic_started = diagnostics::timing_now_us();
        const bool diagnostic_candidate = incoming.validation &&
            (incoming.message.type == protocol::MessageType::candidate_request ||
             incoming.message.type == protocol::MessageType::candidate_update_request);
        if (diagnostic_candidate)
            diagnostics::candidate_timing(incoming.message.request_id, "core", "received", {
                {"update", incoming.message.type == protocol::MessageType::candidate_update_request}});
        const auto composition_symbol_key = model_key(incoming.message.request_id, incoming.message.context_generation);
        const auto cancel_name = candidate_cancellation_event_name(
            incoming.message.request_id, incoming.message.context_generation);
        const HANDLE composition_cancel = incoming.validation &&
            incoming.message.type == protocol::MessageType::candidate_request
            ? CreateEventW(nullptr, TRUE, FALSE, cancel_name.c_str()) : nullptr;
        // Auxiliary rows use the same request evaluator as real first pages:
        // parsing, correction, learning, partitions, cache and model application.
        // No recursive pipe connection or separate reduced candidate algorithm.
        const auto evaluate = [&](auto&& self, protocol::DecodeResult decoded,
                                   const bool auxiliary) -> protocol::Message {
        const auto prepare_started = diagnostics::timing_now_us();
        std::optional<engine::FullPinyinIncrementalState> saved_parse_state;
        if (auxiliary) saved_parse_state = incremental_parse_state;
        std::shared_ptr<SymbolRequestState> symbol_state;
        const auto now = std::chrono::steady_clock::now();
        for (auto pending = model_requests.begin(); pending != model_requests.end();) {
            if (now - pending->second.created > std::chrono::seconds(5) &&
                pending->second.future.wait_for(std::chrono::milliseconds(0)) ==
                    std::future_status::ready)
                pending = model_requests.erase(pending);
            else
                ++pending;
        }
        protocol::Message response{};
        response.request_id = decoded.message.request_id;
        response.context_generation = decoded.message.context_generation;
        if (!decoded.validation) {
            std::clog << R"({"process":"core_service","module":"ipc","level":"error","event_id":"invalid_request"})"
                      << '\n';
            response.type = protocol::MessageType::error_response;
            response.text = decoded.validation.message;
        } else {
            if (!auxiliary && (decoded.message.type == protocol::MessageType::candidate_request ||
                              decoded.message.type == protocol::MessageType::candidate_committed))
                engine::redact_ranking_numbers(decoded.message.context);
            const auto runtime_config = config_monitor != nullptr
                                            ? config_monitor->snapshot()
                                            : std::shared_ptr<const config::AppConfig>{};
            const bool stanza_enabled = runtime_config != nullptr && runtime_config->stanza_enabled;
            const bool stanza_cross_boundary_enabled = stanza_enabled &&
                (runtime_config == nullptr || runtime_config->stanza_boundary_comparison_enabled);
            const bool adaptive_ranking_enabled = runtime_config != nullptr &&
                runtime_config->model_ranking_enabled;
            const bool full_pinyin_scheme = decoded.message.input_scheme.empty()
                ? runtime_config == nullptr || runtime_config->input_scheme != "exact_code"
                : decoded.message.input_scheme == "full_pinyin";
            dictionary_sources.set_enabled(full_pinyin_scheme);
            if (dictionary_sources.refresh()) {
                ++learning_generation;
                model_requests.clear();
                pending_candidate_refinement.reset();
                if (!dictionary_sources.diagnostic().empty())
                    std::clog << "managed_dictionary: " << dictionary_sources.diagnostic() << '\n';
            }
            const bool imported = dictionary_sources.has_phonetic_entries();
            const engine::Lexicon& lexicon = imported
                ? (dictionary_sources.base_enabled() ? static_cast<const engine::Lexicon&>(combined_lexicon) : dictionary_sources.phonetic_lexicon())
                : (dictionary_sources.base_enabled() ? base_lexicon : empty_lexicon);
            const auto& generator = imported
                ? (dictionary_sources.base_enabled() ? combined_generator : imported_generator)
                : (dictionary_sources.base_enabled() ? base_generator : empty_generator);
            if (decoded.message.type == protocol::MessageType::candidate_request ||
                decoded.message.type == protocol::MessageType::candidate_update_request)
                diagnostics::candidate_timing(decoded.message.request_id, "core", "prepare", {
                    {"duration_us", static_cast<std::int64_t>(diagnostics::timing_now_us() - prepare_started)},
                    {"auxiliary", auxiliary},
                    {"update", decoded.message.type == protocol::MessageType::candidate_update_request},
                    {"full_pinyin", full_pinyin_scheme},
                    {"page_size", runtime_config ? runtime_config->candidate_page_size : 7},
                    {"partition", runtime_config && runtime_config->candidate_partition_enabled},
                    {"model_enabled", adaptive_ranking_enabled},
                    {"model_timeout_ms", runtime_config ? runtime_config->model_timeout_ms : 50},
                    {"base_dictionary", dictionary_sources.base_enabled()}, {"imported_dictionary", imported}});
            const auto symbol_key = model_key(decoded.message.request_id, decoded.message.context_generation);
            if (decoded.message.type == protocol::MessageType::candidate_update_request) {
                if (const auto found = symbol_requests.find(symbol_key); found != symbol_requests.end())
                    symbol_state = found->second;
            } else if (decoded.message.type == protocol::MessageType::candidate_request &&
                       decoded.message.symbol_composition && full_pinyin_scheme && runtime_config &&
                       runtime_config->pinyin_symbol_compatibility_enabled) {
                const bool quote_separator = runtime_config->separator_shortcut_enabled &&
                    std::find(runtime_config->separator_shortcuts.begin(), runtime_config->separator_shortcuts.end(),
                        "Quote") != runtime_config->separator_shortcuts.end();
                auto composition = engine::split_symbol_composition(
                    decoded.message.text, quote_separator, decoded.message.manual_breaks);
                if (composition.valid) {
                    CandidateCacheKey identity{composition.source, decoded.message.input, decoded.message.context,
                        config_monitor->generation(), learning_generation,
                        user_frequency ? user_frequency->ranking_epoch() : 0, 32,
                        decoded.message.correction_enabled, adaptive_ranking_enabled};
                    const auto existing = symbol_requests.find(symbol_key);
                    if (existing != symbol_requests.end() && existing->second->identity == identity)
                        symbol_state = existing->second;
                    else {
                        std::unordered_map<std::string, std::size_t> lengths;
                        const auto stop = [&] { return composition_cancel && WaitForSingleObject(composition_cancel, 0) == WAIT_OBJECT_0; };
                        engine::coalesce_symbol_segments(composition, [&](const std::string_view query) {
                            const auto known = lengths.find(std::string(query));
                            if (known != lengths.end()) return known->second;
                            if (stop()) return std::size_t{7};
                            const auto parsed = full_pinyin_schema.parse(query, 8, decoded.message.correction_enabled, nullptr, stop);
                            const auto page_size = static_cast<std::size_t>(runtime_config->candidate_page_size);
                            const auto candidates = generator.generate(parsed, page_size + 1, adaptive_ranking_enabled,
                                decoded.message.context, nullptr, stop, false,
                                runtime_config->candidate_partition_enabled ? page_size : 0,
                                runtime_config->user_lexicon_completion_enabled,
                                runtime_config->user_lexicon_completion_max_syllables, page_size,
                                false, runtime_config->syntax_collocation_enabled, lmdg);
                            std::size_t maximum = 0;
                            for (const auto& candidate : candidates)
                                maximum = std::max(maximum, utf8_character_count(candidate.text));
                            // Unknown/unfinished fragments remain separate until
                            // a bounded base page can establish their size.
                            if (maximum == 0 && !query.empty()) maximum = 7;
                            lengths.emplace(query, maximum);
                            return maximum;
                        });
                        symbol_state = std::make_shared<SymbolRequestState>();
                        symbol_state->identity = std::move(identity);
                        symbol_state->composition = std::move(composition);
                        symbol_state->first_pages.resize(symbol_state->composition.segments.size() - 1);
                    }
                    const auto& first = symbol_state->composition.segments.front();
                    if (adaptive_ranking_enabled && first.letters > 0) {
                        const auto first_phonetic_end = std::ranges::find_if(first.symbols,
                            [](const engine::CompositionSymbol& symbol) { return symbol.letters != 0; });
                        if (first_phonetic_end != first.symbols.begin() && engine::ranking_context_ends_in_number(
                                std::string_view(std::prev(first_phonetic_end)->text))) {
                            if (!engine::ranking_context_ends_in_number(std::string_view(decoded.message.context)))
                                decoded.message.context += '0';
                            decoded.message.input.clear();
                        } else if (first_phonetic_end != first.symbols.begin() &&
                                   engine::ranking_context_ends_in_number(std::string_view(decoded.message.context))) {
                            decoded.message.context.clear();
                            decoded.message.input.clear();
                        }
                    }
                    decoded.message.text = first.query;
                    if (symbol_requests.size() >= 64) {
                        const auto stale = std::find_if(symbol_requests.begin(), symbol_requests.end(),
                            [&](const auto& entry) { return entry.first != composition_symbol_key &&
                                entry.first != symbol_key && !model_requests.contains(entry.first); });
                        if (stale != symbol_requests.end()) symbol_requests.erase(stale);
                    }
                    symbol_requests.insert_or_assign(symbol_key, symbol_state);
                }
            }
            const bool external_model_ranking_enabled = model_pipe_name != nullptr &&
                (runtime_config == nullptr || runtime_config->model_ranking_enabled);
            const bool user_learning_enabled = dictionary_sources.user_enabled() &&
                (runtime_config == nullptr || runtime_config->user_learning_enabled);
            if (user_frequency != nullptr)
                user_frequency->set_sensitivity(runtime_config != nullptr
                    ? runtime_config->user_learning_sensitivity : 10U);
            const auto model_timeout = runtime_config != nullptr
                                           ? runtime_config->model_timeout_ms
                                           : 50U;
            const auto candidate_page_size = runtime_config != nullptr
                                                 ? runtime_config->candidate_page_size
                                                 : 7U;
            const bool user_completion_enabled = runtime_config == nullptr ||
                runtime_config->user_lexicon_completion_enabled;
            const auto user_completion_max_syllables = runtime_config != nullptr
                ? runtime_config->user_lexicon_completion_max_syllables : 1U;
            const bool candidate_partition_enabled = runtime_config == nullptr ||
                runtime_config->candidate_partition_enabled;
            if (decoded.message.type == protocol::MessageType::zero_candidate_request) {
                const auto& request = decoded.message;
                response.type = protocol::MessageType::zero_candidate_response;
                const auto started = std::chrono::steady_clock::now();
                const bool performance = request.input == "performance";
                const auto deadline = started + std::chrono::milliseconds(performance ? 45 : 25);
                const auto cancelled = [&] { return std::chrono::steady_clock::now() >= deadline; };
                const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
                if (full_pinyin_scheme && request.request_id != 0 && !request.application_sensitive_input &&
                    request.text.size() <= 96 && std::count_if(request.text.begin(), request.text.end(), letter) >= 2 &&
                    (performance || request.input == "eco" || request.input == "pinyin") &&
                    std::all_of(request.text.begin(), request.text.end(), [&](char c) { return letter(c) || c == '\''; })) {
                    auto context = request.context;
                    engine::redact_ranking_numbers(context);
                    const auto parsed = full_pinyin_schema.parse(request.text, performance ? 24 : 12,
                        request.correction_enabled, nullptr, cancelled);
                    const auto lattice = generator.generate(parsed, performance ? 24 : 12, !context.empty(),
                        context, nullptr, cancelled, false, 0, false, 0, 0, true);
                    for (const auto& path : lattice) response.candidates.push_back(path.text);
                    if (!response.candidates.empty()) response.text = response.candidates.front();
                }
                diagnostics::candidate_timing(request.request_id, "core", "zero_lattice", {
                    {"duration_us", std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - started).count()},
                    {"paths", static_cast<std::int64_t>(response.candidates.size())}});
            } else if (decoded.message.type == protocol::MessageType::shutdown_request) {
                std::clog << R"({"process":"core_service","module":"lifecycle","level":"info","event_id":"shutdown_requested"})"
                          << '\n';
                if (user_frequency != nullptr && unflushed_selections != 0) {
                    const auto flushed = user_frequency->flush();
                    if (!flushed.success) {
                        response.type = protocol::MessageType::error_response;
                        response.text = flushed.error;
                        exit_code = 3;
                    } else {
                        response.type = protocol::MessageType::acknowledgement;
                        response.text = "shutdown_ack";
                    }
                } else {
                    response.type = protocol::MessageType::acknowledgement;
                    response.text = "shutdown_ack";
                }
                running = false;
            } else if (decoded.message.type == protocol::MessageType::user_lexicon_request) {
                if (user_frequency == nullptr || !lexicon_editor_peer_allowed(pipe)) {
                    response.type = protocol::MessageType::error_response;
                    response.text = "词库管理不可用，或客户端权限不足。请从普通桌面设置中心操作。";
                } else if (decoded.message.text == "base-file\n") {
                    const auto* binary = dynamic_cast<const engine::BinaryLexicon*>(&base_lexicon);
                    if (binary == nullptr || binary->storage_path().empty()) {
                        response.type = protocol::MessageType::error_response;
                        response.text = "当前 Core 没有可导出的基础词典文件。";
                    } else {
                        response.type = protocol::MessageType::user_lexicon_response;
                        const auto path = binary->storage_path().u8string();
                        response.text.assign(reinterpret_cast<const char*>(path.data()), path.size());
                    }
                } else {
                    try {
                        auto lexicon_revision = lexicon_revision_base + learning_generation;
                        const auto managed = manage_user_lexicon(*user_frequency,
                            decoded.message.text, lexicon_revision);
                        response.type = managed.ok ? protocol::MessageType::user_lexicon_response
                                                   : protocol::MessageType::error_response;
                        response.text = managed.text;
                        if (managed.mutated) {
                            ++learning_generation;
                            unflushed_selections = 0;
                            model_requests.clear();
                            pending_candidate_refinement.reset();
                        }
                    } catch (const std::exception&) {
                        ++learning_generation;
                        model_requests.clear();
                        pending_candidate_refinement.reset();
                        response.type = protocol::MessageType::error_response;
                        response.text = "词库操作未能正常完成，请刷新确认结果后重试；不会自动重复提交。";
                    }
                }
            } else if (decoded.message.type == protocol::MessageType::agent_request) {
                response.type = protocol::MessageType::agent_response;
                auto agent_request = agent::decode_request(decoded.message.text);
                if (!agent_request.ok || plugin_executor == nullptr) {
                    const std::string session = agent_request.ok
                        ? agent_request.value.session_id : std::string(32, '0');
                    response.text = encode_agent_response_for(agent_request.value, {
                        session, plugin_executor == nullptr
                            ? "Agent 插件服务不可用" : "Agent 请求格式错误",
                        {}, {}, plugin_executor == nullptr
                            ? agent::Status::disconnected : agent::Status::error,
                        0, false, plugin_executor == nullptr
                            ? "plugin_unavailable" : "invalid_request"});
                } else if (agent_request.value.action == agent::Action::poll) {
                    const auto found = agent_requests.find(agent_request.value.session_id);
                    if (found == agent_requests.end()) {
                        response.text = encode_agent_response_for(agent_request.value, {
                            agent_request.value.session_id, "Agent 会话不存在或已经结束",
                            {}, {}, agent::Status::error, 0, false, "session_not_found"});
                    } else if (found->second.future.wait_for(std::chrono::milliseconds(0)) !=
                               std::future_status::ready) {
                        response.text = encode_agent_response_for(agent_request.value, {
                            agent_request.value.session_id, {}, {}, {},
                            agent::Status::thinking, 0, false, {}});
                    } else {
                        auto completed = found->second.future.get();
                        agent_requests.erase(found);
                        const auto decoded_response = completed.ok
                            ? agent::decode_response(completed.payload)
                            : agent::ResponseDecodeResult{};
                        if (!decoded_response.ok ||
                            decoded_response.value.session_id != agent_request.value.session_id) {
                            response.text = encode_agent_response_for(agent_request.value, {
                                agent_request.value.session_id,
                                completed.status == core::PluginExecutionStatus::timeout
                                    ? "Agent 请求超时" : "Agent 插件返回异常",
                                {}, {}, agent::Status::error, 0, false,
                                completed.status == core::PluginExecutionStatus::timeout
                                    ? "timeout" : "invalid_plugin_response"});
                        } else {
                            response.text = encode_agent_response_for(
                                agent_request.value, decoded_response.value);
                            if (decoded_response.value.status == agent::Status::thinking ||
                                decoded_response.value.status == agent::Status::executing) {
                                agent::Request external_poll;
                                external_poll.action = agent::Action::poll;
                                external_poll.session_id = agent_request.value.session_id;
                                external_poll.page = decoded_response.value.page;
                                external_poll.request_id = agent_request.value.request_id + ".poll." +
                                    std::to_string(decoded_response.value.state_revision + 1);
                                external_poll.parent_request_id = agent_request.value.request_id;
                                external_poll.idempotency_key = external_poll.request_id;
                                external_poll.capabilities = agent_request.value.capabilities;
                                PendingAgentRequest pending;
                                pending.created = std::chrono::steady_clock::now();
                                core::PluginExecutionRequest invocation;
                                invocation.plugin_id = std::string(agent::kAgentPluginId);
                                invocation.service = std::string(agent::kAgentPluginService);
                                invocation.payload = agent::encode_request(external_poll);
                                invocation.required_permissions = {"agent.ipc", "input.context"};
                                invocation.source = core::PluginCallSource::trusted_user_action;
                                invocation.timeout = std::chrono::seconds(30);
                                invocation.cancellation = pending.cancellation.get_token();
                                auto submitted = plugin_executor->submit(std::move(invocation));
                                pending.future = std::move(submitted.completion);
                                agent_requests.emplace(external_poll.session_id,
                                                       std::move(pending));
                            }
                        }
                    }
                } else if (agent_request.value.action == agent::Action::cancel) {
                    const auto found = agent_requests.find(agent_request.value.session_id);
                    if (found != agent_requests.end()) {
                        found->second.cancellation.request_stop();
                        agent_requests.erase(found);
                    }
                    response.text = encode_agent_response_for(agent_request.value, {
                        agent_request.value.session_id, {}, {}, {},
                        agent::Status::completed, 0, false, {}});
                } else {
                    if (agent_request.value.action == agent::Action::submit &&
                        !agent_request.value.application.sensitive_input) {
                        for (auto entry : agent_request.value.context_entries) {
                            entry.sequence = ++agent_context_sequence;
                            record_agent_context(agent_context_history, std::move(entry));
                        }
                        agent_request.value.context_entries.assign(
                            agent_context_history.begin(), agent_context_history.end());
                        for (auto& entry : agent_request.value.context_entries) {
                            entry.is_current = !agent_request.value.application.context_id.empty() &&
                                entry.context_id == agent_request.value.application.context_id;
                            entry.relevance_milli = entry.is_current ? 1000U :
                                (!entry.application.executable.empty() &&
                                 entry.application.executable ==
                                     agent_request.value.application.executable) ? 800U : 500U;
                        }
                    } else if (agent_request.value.application.sensitive_input) {
                        agent_request.value.session_context.clear();
                        agent_request.value.context_entries.clear();
                    }
                    const auto existing = agent_requests.find(agent_request.value.session_id);
                    if (existing != agent_requests.end()) {
                        existing->second.cancellation.request_stop();
                        agent_requests.erase(existing);
                    }
                    PendingAgentRequest pending;
                    pending.created = std::chrono::steady_clock::now();
                    core::PluginExecutionRequest invocation;
                    invocation.plugin_id = std::string(agent::kAgentPluginId);
                    invocation.service = std::string(agent::kAgentPluginService);
                    invocation.payload = agent::encode_request(agent_request.value);
                    invocation.required_permissions = {"agent.ipc", "input.context"};
                    invocation.source = core::PluginCallSource::trusted_user_action;
                    invocation.timeout = std::chrono::seconds(30);
                    invocation.cancellation = pending.cancellation.get_token();
                    auto submitted = plugin_executor->submit(std::move(invocation));
                    pending.future = std::move(submitted.completion);
                    agent_requests.emplace(agent_request.value.session_id, std::move(pending));
                    response.text = encode_agent_response_for(agent_request.value, {
                        agent_request.value.session_id, {}, {}, {},
                        agent::Status::thinking, agent_request.value.page, false, {}});
                }
            } else if (decoded.message.type == protocol::MessageType::candidate_update_request) {
                response.type = protocol::MessageType::candidate_update_response;
                if (!external_model_ranking_enabled) {
                    const auto key = model_key(decoded.message.request_id,
                                               decoded.message.context_generation);
                    const auto found = model_requests.find(key);
                    if (found != model_requests.end() &&
                        found->second.future.wait_for(std::chrono::milliseconds(0)) ==
                            std::future_status::ready)
                        model_requests.erase(found);
                } else {
                const auto key = model_key(decoded.message.request_id,
                                           decoded.message.context_generation);
                const auto found = model_requests.find(key);
                const auto cancellation = candidate_cancellation_event_name(
                    decoded.message.request_id, decoded.message.context_generation);
                const HANDLE event = found != model_requests.end()
                    ? OpenEventW(SYNCHRONIZE, FALSE, cancellation.c_str()) : nullptr;
                const auto cancelled = [&] {
                    return (event && WaitForSingleObject(event, 0) == WAIT_OBJECT_0) ||
                        (composition_cancel && WaitForSingleObject(composition_cancel, 0) == WAIT_OBJECT_0);
                };
                bool update_cancelled = false;
                if (found != model_requests.end()) {
                    const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::min<std::uint32_t>(model_timeout, 60U));
                    // Keep the same total model budget, but never hold the
                    // serial candidate service for an already superseded UI.
                    // This cancels waiting/publication, not in-flight libime.
                    while (!(update_cancelled = cancelled()) &&
                           found->second.future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
                        const auto wait_now = std::chrono::steady_clock::now();
                        if (wait_now >= deadline) break;
                        found->second.future.wait_for(std::min(deadline - wait_now,
                            std::chrono::steady_clock::duration(std::chrono::milliseconds(2))));
                    }
                }
                if (update_cancelled) {
                    model_requests.erase(found);
                    diagnostics::candidate_timing(decoded.message.request_id, "core", "model_wait_cancelled");
                } else if (found != model_requests.end() &&
                    found->second.future.wait_for(std::chrono::milliseconds(0)) !=
                        std::future_status::ready) {
                    response.model_pending = true;
                } else if (found != model_requests.end()) {
                    auto pending = std::move(found->second);
                    model_requests.erase(found);
                    auto update = pending.future.get();
                    const bool visible_only = update.model_id == model::kStanzaBackendId;
                    // A queued Stanza reply must not mutate the visible page
                    // after a hot toggle, nor become eligible after an off/on
                    // cycle. This does not affect non-Stanza backends.
                    const bool stanza_reply_allowed = stanza_enabled && pending.stanza_enabled &&
                        (config_monitor == nullptr || pending.cache_key.config_generation == config_monitor->generation());
                    if (update.type == model::ModelMessageType::rank_response &&
                        update.status == model::ModelStatus::success) {
                        if (visible_only) {
                            const auto copy_visible = [&pending](auto& output, const auto& input) {
                                output.assign(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(
                                    std::min(pending.visible_count, input.size())));
                            };
                            copy_visible(response.candidates, pending.candidates);
                            copy_visible(response.candidate_consumed, pending.candidate_consumed);
                            copy_visible(response.candidate_groups, pending.candidate_groups);
                            if (stanza_reply_allowed) {
                                const auto cached = candidate_cache.peek_existing(pending.cache_key);
                                std::vector<SyntaxBoundaryPair> boundaries;
                                if (!stanza_cross_boundary_enabled)
                                    boundaries.resize(pending.visible_count, SyntaxBoundaryPair::blocked);
                                if (cached && cached->candidates.size() >= pending.visible_count) {
                                    const auto& rows = cached->candidates;
                                    boundaries.resize(pending.visible_count, SyntaxBoundaryPair::blocked);
                                    for (std::size_t i = 1; i < pending.visible_count; ++i) {
                                        const auto& left = rows[i - 1];
                                        const auto& right = rows[i];
                                        if (left.text != response.candidates[i - 1] || right.text != response.candidates[i])
                                            continue;
                                        if (left.source_segments == right.source_segments ||
                                            (stanza_cross_boundary_enabled &&
                                             (left.match_kind != engine::InputMatchKind::exact ||
                                              right.match_kind != engine::InputMatchKind::exact))) {
                                            boundaries[i] = SyntaxBoundaryPair::unchanged;
                                        } else if (pending.syntax_boundaries_enabled && stanza_cross_boundary_enabled &&
                                                   syntax_can_compare_boundaries(left, right, cached->parsed.normalized_input)) {
                                            boundaries[i] = SyntaxBoundaryPair::allowed;
                                        }
                                    }
                                }
                                const auto swapped = apply_visible_sentence_swap(update.candidates, response.candidates,
                                    response.candidate_consumed, response.candidate_groups,
                                    pending.generated_sentences, pending.candidate_confidence,
                                    pending.full_input_bytes, pending.contextual_preferences, pending.learned_preferences,
                                    boundaries);
                                if (cached && swapped == 0 && boundaries.size() > 1 && boundaries[1] == SyntaxBoundaryPair::allowed)
                                    response.syllables = cached->candidates[1].source_segments;
                            }
                        } else {
                        apply_contextual_candidate_order(
                            update.candidates, pending.full_input_bytes,
                            pending.candidates, pending.candidate_consumed,
                            response.candidates, response.candidate_consumed,
                            pending.candidate_confidence, pending.joint_phrase_partition);
                        promote_preferred_candidates(
                            pending.contextual_preferences, response.candidates,
                            response.candidate_consumed);
                        restore_preferred_candidate_positions(
                            pending.learned_preferences, pending.candidates,
                            pending.candidate_consumed, response.candidates,
                            response.candidate_consumed, pending.joint_phrase_partition);
                        // If the leader is unchanged, retain a quality-gated
                        // alternative with the same leading phrase and a
                        // different ending. A hidden homophone echo must not
                        // erase the base page's only distinct completion.
                        if (pending.visible_count >= 2 && pending.sentence_limit >= 2 &&
                            pending.generated_sentences[0] && pending.generated_sentences[1] &&
                            !response.candidates.empty() && response.candidates.front() == pending.candidates[0] &&
                            utf8_character_count(pending.candidates[0]) == 4 &&
                            utf8_character_count(pending.candidates[1]) == 4) {
                            const auto first_boundaries = utf8_boundaries(pending.candidates[0]);
                            const auto other_boundaries = utf8_boundaries(pending.candidates[1]);
                            if (std::string_view(pending.candidates[0]).substr(0, first_boundaries[2]) ==
                                std::string_view(pending.candidates[1]).substr(0, other_boundaries[2])) {
                                const auto alternative = std::find(response.candidates.begin(),
                                    response.candidates.end(), pending.candidates[1]);
                                if (alternative != response.candidates.end()) {
                                    const auto index = static_cast<std::size_t>(alternative - response.candidates.begin());
                                    auto text = std::move(response.candidates[index]);
                                    const auto consumed = response.candidate_consumed[index];
                                    response.candidates.erase(response.candidates.begin() + static_cast<std::ptrdiff_t>(index));
                                    response.candidate_consumed.erase(response.candidate_consumed.begin() + static_cast<std::ptrdiff_t>(index));
                                    response.candidates.insert(response.candidates.begin() + 1, std::move(text));
                                    response.candidate_consumed.insert(response.candidate_consumed.begin() + 1, consumed);
                                }
                            }
                        }
                        if (pending.sentence_limit >= 2)
                            retain_base_sentence_ending(pending.candidates, pending.candidate_consumed,
                                pending.generated_sentences, pending.full_input_bytes,
                                response.candidates, response.candidate_consumed);
                        if (!pending.generated_sentences.empty())
                            limit_model_sentence_candidates(
                                pending.candidates, pending.candidate_consumed,
                                pending.generated_sentences, pending.sentence_limit,
                                response.candidates, response.candidate_consumed, pending.sentence_segments, pending.sentence_readings,
                                pending.partitioned, pending.sentence_head_identities);
                        response.candidate_groups = candidate_groups_for_order(
                            response.candidates, response.candidate_consumed,
                            pending.candidates, pending.candidate_consumed,
                            pending.candidate_groups);
                        if (!pending.candidate_groups.empty() &&
                            response.candidate_groups.empty()) {
                            // An invalid model permutation must never erase a
                            // structural candidate source. Fall back to the
                            // deterministic base pool instead of publishing a
                            // partially classified update.
                            response.candidates = pending.candidates;
                            response.candidate_consumed = pending.candidate_consumed;
                            response.candidate_groups = pending.candidate_groups;
                        } else {
                            // Model ranking is authoritative inside each
                            // candidate group, including a joined word/sentence
                            // band. Reapply the visible base layout
                            // before truncation so hidden whole-input words
                            // cannot consume every sentence slot (wsm used to
                            // lose both short sentences at this point).
                            const auto visible_layout_size = std::min(
                                pending.visible_count,
                                pending.candidate_groups.size());
                            std::vector<std::uint64_t> visible_layout(
                                pending.candidate_groups.begin(),
                                pending.candidate_groups.begin() +
                                    static_cast<std::ptrdiff_t>(visible_layout_size));
                            std::vector<bool> ranked_joint(response.candidates.size(), false);
                            for (std::size_t index = 0; index < response.candidates.size(); ++index)
                                for (std::size_t source = 0; source < pending.candidates.size(); ++source)
                                    if (response.candidates[index] == pending.candidates[source] &&
                                        response.candidate_consumed[index] == pending.candidate_consumed[source]) {
                                        ranked_joint[index] = pending.joint_phrase_partition[source];
                                        break;
                                    }
                            restore_candidate_group_order(
                                response.candidates, response.candidate_consumed,
                                response.candidate_groups, visible_layout, ranked_joint,
                                pending.joint_phrase_partition, pending.candidate_consumed);
                        }
                        if (response.candidates.size() > pending.visible_count) {
                            response.candidates.resize(pending.visible_count);
                            response.candidate_consumed.resize(pending.visible_count);
                            if (!response.candidate_groups.empty())
                                response.candidate_groups.resize(pending.visible_count);
                        }
                        }
                        // An update is a replacement for the shared composition
                        // snapshot, not a separate overlay on the visible row.
                        // If it cannot be published (expired/changed pool or a
                        // rejected cross-page promotion), let TSF keep its base
                        // result rather than showing an unreproducible order.
                        const bool should_publish = !visible_only || stanza_reply_allowed;
                        const bool superseded = cancelled();
                        if (!superseded && should_publish && candidate_cache.publish_model_prefix(pending.cache_key,
                            response.candidates, response.candidate_consumed, response.candidate_groups, pending.visible_count,
                            pending.full_input_bytes, !visible_only && pending.abbreviation_recall,
                            !visible_only && pending.sentence_recall, !visible_only && pending.partitioned)) {
                            // Filtering a weak second sentence can leave one
                            // slot empty. Fill it from the same canonical tail,
                            // not by resurrecting the rejected composition.
                            if (auto snapshot = candidate_cache.get_existing(pending.cache_key)) {
                                response.candidates.clear(); response.candidate_consumed.clear();
                                response.candidate_groups.clear();
                                auto count = std::min(pending.visible_count,
                                    visible_candidate_count(snapshot->candidates));
                                if (!pending.expanded && pending.partitioned) {
                                    std::vector<std::uint64_t> groups;
                                    for (std::size_t index = 0; index < visible_candidate_count(snapshot->candidates); ++index)
                                        groups.push_back(candidate_group(snapshot->candidates[index], pending.full_input_bytes));
                                    const auto boundaries = protocol::candidate_page_boundaries(groups.size(), pending.page_size, groups);
                                    if (boundaries.size() > 1) count = std::min(count, boundaries[1]);
                                }
                                for (std::size_t index = 0; index < count; ++index) {
                                    const auto& candidate = snapshot->candidates[index];
                                    response.candidates.push_back(candidate.text);
                                    response.candidate_consumed.push_back(candidate.consumed_input_bytes);
                                    if (!pending.candidate_groups.empty())
                                        response.candidate_groups.push_back(candidate_group(candidate, pending.full_input_bytes));
                                }
                            }
                        } else if (should_publish || superseded) {
                            response.candidates.clear();
                            response.candidate_consumed.clear();
                            response.candidate_groups.clear();
                            response.syllables.clear();
                        }
                    }
                }
                if (event) CloseHandle(event);
                }
            } else if (decoded.message.type == protocol::MessageType::candidate_request) {
                const auto request_started = std::chrono::steady_clock::now();
                const auto cancellation_name = candidate_cancellation_event_name(
                    decoded.message.request_id, decoded.message.context_generation);
                const HANDLE cancellation_event = CreateEventW(
                    nullptr, TRUE, FALSE, cancellation_name.c_str());
                bool client_disconnected = false;
                auto next_connection_check = request_started;
                const auto cancelled = [cancellation_event, composition_cancel, pipe,
                                        &client_disconnected, &next_connection_check] {
                    if (client_disconnected || (composition_cancel != nullptr &&
                        WaitForSingleObject(composition_cancel, 0) == WAIT_OBJECT_0) || (cancellation_event != nullptr &&
                        WaitForSingleObject(cancellation_event, 0) == WAIT_OBJECT_0))
                        return true;
                    // A timed-out client closes its pipe without necessarily
                    // issuing a new keystroke/cancellation event. Do not keep
                    // the serial Core occupied by that abandoned composition.
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= next_connection_check) {
                        next_connection_check = now + std::chrono::milliseconds(8);
                        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, nullptr, nullptr)) {
                            const auto error = GetLastError();
                            client_disconnected = error == ERROR_BROKEN_PIPE ||
                                error == ERROR_PIPE_NOT_CONNECTED || error == ERROR_NO_DATA;
                        }
                    }
                    return client_disconnected;
                };
                response.type = protocol::MessageType::candidate_response;
                constexpr std::uint64_t maximum_page = 100;
                std::size_t full_input_bytes = 0;
                bool request_cancelled = false;
                std::vector<std::string> model_candidate_pool;
                std::vector<std::uint64_t> model_candidate_confidence;
                std::vector<bool> model_candidate_joint_partition;
                std::vector<bool> model_candidate_generated_sentence;
                std::vector<std::uint64_t> model_candidate_segments;
                std::vector<std::string> model_candidate_readings;
                std::vector<std::string> model_candidate_head_identities;
                std::size_t model_sentence_capacity = 2;
                bool sentence_recall = false;
                std::vector<std::string> model_hidden_candidates;
                std::vector<std::uint64_t> model_hidden_consumed;
                std::vector<std::uint64_t> model_hidden_groups;
                std::vector<std::size_t> model_hidden_sources;
                std::vector<std::size_t> model_visible_sources;
                std::string stanza_same_boundary_pairs;
                std::vector<std::string> contextual_preferences;
                std::vector<std::string> learned_preferences;
                CandidateCacheKey model_cache_key;
                bool model_refined = false;
                bool model_metadata_prepared = false;
                bool lmdg_precedes_external = false;
                std::uint64_t model_prepare_us = 0;
                std::size_t model_visible_count = 0;
                std::size_t abbreviation_sentence_limit = 0;
                bool abbreviation_recall = false;
                const bool numeric_context = full_pinyin_scheme && adaptive_ranking_enabled &&
                    engine::ranking_context_ends_in_number(std::string_view(decoded.message.context));
                if (decoded.message.page > maximum_page ||
                    (decoded.message.expanded && decoded.message.page != 0)) {
                    response.type = protocol::MessageType::error_response;
                    response.text = decoded.message.expanded
                                        ? "expanded candidate request must start at page zero"
                                        : "candidate page exceeds limit";
                } else {
                    const auto page = static_cast<std::size_t>(decoded.message.page);
                    const auto page_size = static_cast<std::size_t>(candidate_page_size);
                    const bool partitioned_layout = candidate_partition_enabled &&
                        page_size >= 4;
                    const bool legacy_double_initial = full_pinyin_scheme &&
                        !candidate_partition_enabled &&
                        is_double_initial_input(decoded.message.text);
                    const auto result_size = decoded.message.expanded
                                                 ? protocol::kMaximumCandidateCount
                                                 : page_size;
                    auto begin = decoded.message.expanded ? 0 : page * page_size;
                    std::uint64_t parse_phase_us = 0;
                    std::uint64_t generation_phase_us = 0;
                    // Expanded mode is a view of the same candidate session,
                    // not a separate higher-depth parse.
                    // Broad initial completions need enough alternatives for
                    // dictionary evidence to select a useful family (for
                    // example sh -> sheng in shqiyishi). Candidate generation
                    // still applies its own bounded assisted-path budget.
                    const auto parse_path_limit = std::size_t{32};
                    engine::FullPinyinParseMetrics parse_metrics;
                    engine::CandidateGenerationMetrics generation_metrics;
                    // Paged requests need one look-ahead candidate for
                    // has_more. Expanded requests expose their complete
                    // generated set, so do not create one hidden result that
                    // the list can never render.
                    auto result_limit = decoded.message.expanded
                                            ? result_size
                                            : begin + result_size + 1;
                    if (numeric_context || (adaptive_ranking_enabled && !decoded.message.input.empty() &&
                        !decoded.message.context.empty()))
                        result_limit = std::max<std::size_t>(result_limit, 16);
                    if (partitioned_layout)
                        result_limit = std::min(
                            protocol::kMaximumCandidateCount,
                            std::max(result_limit, (begin + result_size + 1) * 4 + 16));
                    if (legacy_double_initial) {
                        const auto requested_pages = decoded.message.expanded
                                                         ? (protocol::kMaximumCandidateCount +
                                                            page_size - 1) / page_size
                                                         : page + 1;
                        const auto left_per_page = (page_size + 1) / 2;
                        result_limit = std::max(
                            result_limit, (requested_pages * left_per_page + 1) * 2);
                    }
                    // Cache a composition-wide candidate pool. Page requests
                    // only need enough material to slice the requested row;
                    // partition generation already produces a wider pool, so
                    // later pages normally reuse it without increasing first-
                    // page latency.
                    const auto required_pool_size = decoded.message.expanded
                        ? result_size : begin + result_size + 1;
                    const auto full_generation_limit = result_limit;
                    const auto fast_generation_limit = std::max<std::size_t>(
                        numeric_context ? 16 : result_size + 1, result_size * 2 + 4);
                    auto generation_limit =
                        decoded.message.defer_expensive_candidates
                            ? std::min(full_generation_limit, fast_generation_limit)
                            : full_generation_limit;
                    CandidateCacheKey cache_key{
                        decoded.message.text,
                        decoded.message.input,
                        decoded.message.context,
                        config_monitor != nullptr ? config_monitor->generation() : 0,
                        learning_generation,
                        user_frequency != nullptr ? user_frequency->ranking_epoch() : 0,
                        parse_path_limit,
                        decoded.message.correction_enabled,
                        adaptive_ranking_enabled};
                    if (symbol_state && !symbol_state->composition.segments.front().weak_spans.empty())
                        cache_key.symbol_layout = symbol_state->composition.source;
                    cache_key.full_pinyin = full_pinyin_scheme;
                    model_cache_key = cache_key;
                    std::optional<engine::ParseResult> refinement_parse;
                    if (decoded.message.defer_expensive_candidates) {
                        pending_candidate_refinement.reset();
                    } else if (pending_candidate_refinement &&
                               pending_candidate_refinement->request_id ==
                                   decoded.message.request_id &&
                               pending_candidate_refinement->context_generation ==
                                   decoded.message.context_generation &&
                               pending_candidate_refinement->cache_key == cache_key) {
                        refinement_parse = std::move(
                            pending_candidate_refinement->parsed);
                        pending_candidate_refinement.reset();
                    }
                    std::optional<CachedCandidateResult> previous_pool;
                    std::optional<CachedCandidateResult> cached;
                    if (decoded.message.expanded) {
                        previous_pool = candidate_cache.get_existing(cache_key);
                        if (previous_pool && previous_pool->exhausted)
                            cached = std::move(previous_pool);
                    } else {
                        cached = candidate_cache.get(cache_key, required_pool_size);
                        if (!cached) previous_pool = candidate_cache.get_existing(cache_key);
                    }
                    const bool cache_hit = cached.has_value();
                    model_refined = cached ? cached->model_refined : previous_pool && previous_pool->model_refined;
                    // Model filtering may reject two sentences per qualified
                    // reading, not just two abbreviation sentences globally.
                    // When growing a plain pool, reserve those slots as well
                    // as the normal look-ahead; rejected compositions must not
                    // hide the prefix/character tail behind a false last page.
                    if (!cached && previous_pool && previous_pool->model_refined && !partitioned_layout)
                        generation_limit = std::min<std::size_t>(protocol::kMaximumCandidateCount,
                            generation_limit + engine::sentence_candidate_limit(
                                previous_pool->candidates, decoded.message.text.size()));
                    engine::ParseResult parsed;
                    std::vector<engine::Candidate> candidates;
                    bool correction_fallback = false;
                    bool correction_deferred = false;
                    bool incremental_reused = false;
                    bool refinement_parse_reused = false;
                    bool candidate_pool_exhausted = false;
                    if (cached) {
                        parsed = std::move(cached->parsed);
                        candidates = std::move(cached->candidates);
                    } else {
                        const auto strict_parse_started = std::chrono::steady_clock::now();
                        const auto long_compact_input = full_pinyin_scheme &&
                            decoded.message.text.size() >= 12 &&
                            decoded.message.text.find('\'') == std::string::npos;
                        const auto strict_path_limit = long_compact_input
                            ? std::size_t{16} : std::size_t{32};
                        if (!full_pinyin_scheme) {
                            parsed = exact_code_schema.parse(
                                decoded.message.text, strict_path_limit);
                            incremental_parse_state = {};
                        } else if (refinement_parse) {
                            parsed = std::move(*refinement_parse);
                            incremental_reused = true;
                            refinement_parse_reused = true;
                        } else if (long_compact_input) {
                            // Long ambiguous input must be deterministic for a
                            // given string. Reusing a boundary fixed by an
                            // earlier prefix can lock kuang'ao and poison the
                            // candidate cache even after kuan'gao becomes the
                            // stronger complete sentence.
                            parsed = full_pinyin_schema.parse(
                                decoded.message.text, strict_path_limit, false,
                                &parse_metrics, cancelled);
                            incremental_parse_state = {
                                decoded.message.text, parsed, strict_path_limit};
                        } else {
                            parsed = full_pinyin_schema.parse_incremental(
                                decoded.message.text, strict_path_limit,
                                incremental_parse_state, &parse_metrics, cancelled,
                                &incremental_reused);
                        }
                        parse_phase_us += static_cast<std::uint64_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - strict_parse_started).count());
                        const auto strict_generation_started = std::chrono::steady_clock::now();
                        candidates = generator.generate(
                            parsed, generation_limit, adaptive_ranking_enabled,
                            decoded.message.context, &generation_metrics, cancelled,
                            external_model_ranking_enabled,
                            partitioned_layout ? page_size : 0,
                            user_completion_enabled, user_completion_max_syllables, page_size,
                            false, full_pinyin_scheme && runtime_config && runtime_config->syntax_collocation_enabled,
                            full_pinyin_scheme ? lmdg : nullptr);
                        generation_phase_us += static_cast<std::uint64_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() -
                                strict_generation_started).count());
                        const bool single_syllable_typo = full_pinyin_scheme &&
                            decoded.message.correction_enabled &&
                            full_pinyin_schema.is_single_syllable_transposition(
                                parsed.normalized_input) &&
                            std::none_of(parsed.paths.begin(), parsed.paths.end(),
                                [](const auto& path) {
                                    return path.match_kind == engine::InputMatchKind::exact &&
                                        std::all_of(path.syllables.begin(), path.syllables.end(),
                                            [](const auto& syllable) { return syllable.complete; });
                                });
                        const auto strict_evidence = std::any_of(
                            candidates.begin(), candidates.end(),
                            [&parsed, &full_pinyin_schema, single_syllable_typo](const auto& candidate) {
                                if (candidate.consumed_input_bytes !=
                                    parsed.normalized_input.size()) return false;
                                if (candidate.match_kind == engine::InputMatchKind::exact)
                                    return true;
                                // Broad abbreviation expansions must not hide a
                                // one-swap whole syllable (chnag -> chang).
                                // Genuine complete exact readings still win.
                                if (single_syllable_typo) return false;
                                // A full-input dictionary phrase is conclusive
                                // evidence even when only one source segment is
                                // abbreviated, such as sh -> sheng in
                                // shqiyishi -> 升旗仪式.
                                if (candidate.segment_count == 1) return true;
                                std::size_t abbreviated_segments = 0;
                                const auto shared = std::min(
                                    candidate.source_segments.size(),
                                    candidate.syllables.size());
                                for (std::size_t index = 0; index < shared; ++index) {
                                    if (candidate.source_segments[index].size() <
                                        candidate.syllables[index].size())
                                        ++abbreviated_segments;
                                }
                                // A short trailing prefix (nih -> ni+hao) is
                                // already useful. Longer compact forms require
                                // at least two dictionary-backed abbreviation
                                // matches before they suppress typo correction.
                                // Expanding isolated letters into unrelated
                                // characters is not lexical evidence: nneg can
                                // become n+ne+g and hide the local neng repair.
                                if (candidate.source_segments.size() <= 2) return true;
                                if (abbreviated_segments < 2 || abbreviated_segments > 4)
                                    return false;
                                // A bounded group of expanded fragments is weak
                                // evidence when it is one invalid, repairable
                                // syllable (x+a, f+na+g, qi+g+n). Keep genuine
                                // all-initial abbreviations and whole dictionary
                                // matches; never use fragmentation to veto repair.
                                if (shared == candidate.source_segments.size() && shared >= 3) {
                                    for (std::size_t begin = 0; begin + 1 < shared; ++begin) {
                                        std::string fragment;
                                        fragment.reserve(7);
                                        std::size_t expansions = 0;
                                        for (auto end = begin; end < shared; ++end) {
                                            const auto& source = candidate.source_segments[end];
                                            if (source.size() > 7 - fragment.size()) break;
                                            fragment += source;
                                            if (source.size() < candidate.syllables[end].size()) ++expansions;
                                            if (end > begin && expansions >= 2 &&
                                                fragment.find_first_of("aeiouv") != std::string::npos &&
                                                full_pinyin_schema.has_initial_preserving_syllable_repair(fragment))
                                                return false;
                                        }
                                    }
                                }
                                std::size_t dictionary_abbreviations = 0;
                                std::size_t begin = 0;
                                for (const auto length : candidate.segment_lengths) {
                                    if (begin >= shared || length > shared - begin) return false;
                                    if (length >= 2) {
                                        for (auto index = begin; index < begin + length; ++index) {
                                            if (candidate.source_segments[index].size() <
                                                candidate.syllables[index].size())
                                                ++dictionary_abbreviations;
                                        }
                                    }
                                    begin += length;
                                }
                                return begin == shared && dictionary_abbreviations >= 2;
                            });
                        correction_fallback = full_pinyin_scheme &&
                                              decoded.message.correction_enabled &&
                                              (candidates.size() < result_size ||
                                               !strict_evidence) &&
                                              !cancelled();
                        // A larger page/expanded budget must not introduce a
                        // new correction family after the same composition
                        // already established a word-backed strict snapshot.
                        if (previous_pool) correction_fallback = previous_pool->correction_fallback;
                        correction_deferred = correction_fallback &&
                            decoded.message.defer_expensive_candidates;
                        response.candidate_refinement_pending =
                            correction_deferred || generation_limit < full_generation_limit;
                        if (correction_fallback && !correction_deferred) {
                            engine::FullPinyinParseMetrics corrected_parse_metrics;
                            engine::CandidateGenerationMetrics corrected_generation_metrics;
                            const auto corrected_parse_started =
                                std::chrono::steady_clock::now();
                            auto corrected = full_pinyin_schema.parse(
                                decoded.message.text, parse_path_limit, true,
                                &corrected_parse_metrics, cancelled);
                            engine::ParseResult correction_only = corrected;
                            std::erase_if(correction_only.paths, [single_syllable_typo](const auto& path) {
                                return path.match_kind !=
                                           engine::InputMatchKind::corrected ||
                                       (single_syllable_typo && path.syllables.size() != 1);
                            });
                            correction_only.valid = !correction_only.paths.empty();
                            parse_phase_us += static_cast<std::uint64_t>(
                                std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() -
                                    corrected_parse_started).count());
                            const auto corrected_generation_started =
                                std::chrono::steady_clock::now();
                            auto corrected_candidates = generator.generate(
                                correction_only, generation_limit,
                                adaptive_ranking_enabled,
                                decoded.message.context, &corrected_generation_metrics,
                                cancelled, external_model_ranking_enabled,
                                partitioned_layout ? page_size : 0,
                                user_completion_enabled, user_completion_max_syllables, page_size);
                            generation_phase_us += static_cast<std::uint64_t>(
                                std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() -
                                    corrected_generation_started).count());
                            parse_metrics.normalization_us +=
                                corrected_parse_metrics.normalization_us;
                            parse_metrics.segmentation_us +=
                                corrected_parse_metrics.segmentation_us;
                            parse_metrics.correction_us +=
                                corrected_parse_metrics.correction_us;
                            parse_metrics.assistance_us +=
                                corrected_parse_metrics.assistance_us;
                            generation_metrics.lexicon_lookup_us +=
                                corrected_generation_metrics.lexicon_lookup_us;
                            generation_metrics.lexicon_lookup_count +=
                                corrected_generation_metrics.lexicon_lookup_count;
                            generation_metrics.sort_us +=
                                corrected_generation_metrics.sort_us;
                            generation_metrics.beam_transitions +=
                                corrected_generation_metrics.beam_transitions;
                            generation_metrics.beam_materialized +=
                                corrected_generation_metrics.beam_materialized;
                            generation_metrics.exact_lookup_cache_hits +=
                                corrected_generation_metrics.exact_lookup_cache_hits;
                            generation_metrics.coherence_cache_hits +=
                                corrected_generation_metrics.coherence_cache_hits;
                            const bool complete_correction = std::any_of(
                                corrected_candidates.begin(),
                                corrected_candidates.end(),
                                [&correction_only](const auto& candidate) {
                                    return candidate.match_kind ==
                                               engine::InputMatchKind::corrected &&
                                           candidate.consumed_input_bytes ==
                                               correction_only.normalized_input.size();
                                });
                            if (complete_correction) {
                                std::vector<engine::Candidate> correction_tail;
                                if (single_syllable_typo && !candidates.empty()) {
                                    // Reserve bounded pool capacity for the
                                    // unmodified segmentation as well as the
                                    // repaired syllable. Otherwise common
                                    // corrected characters can fill the whole
                                    // budget before original alternatives enter.
                                    const auto base_reserve = std::min(
                                        candidates.size(), generation_limit / 2);
                                    const auto correction_prefix = std::min(
                                        corrected_candidates.size(), generation_limit - base_reserve);
                                    correction_tail.assign(
                                        std::make_move_iterator(corrected_candidates.begin() + correction_prefix),
                                        std::make_move_iterator(corrected_candidates.end()));
                                    corrected_candidates.resize(correction_prefix);
                                }
                                for (auto& candidate : candidates) {
                                    if (corrected_candidates.size() >= generation_limit)
                                        break;
                                    const auto duplicate = std::any_of(
                                        corrected_candidates.begin(),
                                        corrected_candidates.end(),
                                        [&candidate](const auto& existing) {
                                            return existing.text == candidate.text &&
                                                   existing.consumed_input_bytes ==
                                                       candidate.consumed_input_bytes;
                                        });
                                    if (!duplicate)
                                        corrected_candidates.push_back(
                                            std::move(candidate));
                                }
                                for (auto& candidate : correction_tail) {
                                    if (corrected_candidates.size() >= generation_limit) break;
                                    const auto duplicate = std::any_of(
                                        corrected_candidates.begin(), corrected_candidates.end(),
                                        [&candidate](const auto& existing) {
                                            return existing.text == candidate.text &&
                                                existing.consumed_input_bytes == candidate.consumed_input_bytes;
                                        });
                                    if (!duplicate) corrected_candidates.push_back(std::move(candidate));
                                }
                                parsed = std::move(correction_only);
                                candidates = std::move(corrected_candidates);
                            }
                        }
                        if (!cancelled() && legacy_double_initial)
                            arrange_double_initial_pages(
                                candidates, page_size, parsed.normalized_input.size());
                        candidate_pool_exhausted = candidates.size() < generation_limit;
                    }
                    if (!cancelled() && numeric_context && parsed.valid) {
                        contextual_preferences = numeric_suffix_preferences(candidates, parsed.normalized_input.size());
                    } else if (!cancelled() && adaptive_ranking_enabled && !decoded.message.input.empty() &&
                               !decoded.message.context.empty() && !candidates.empty()) {
                        const auto previous = full_pinyin_scheme
                            ? full_pinyin_schema.parse(decoded.message.input, 8, false)
                            : exact_code_schema.parse(decoded.message.input, 8);
                        contextual_preferences = contextual_lexicon_preferences(
                            lexicon, previous, decoded.message.context, candidates);
                    }
                    if (!cache_hit && !contextual_preferences.empty())
                        promote_contextual_preferences(contextual_preferences, candidates);
                    if (symbol_state && !cache_hit && !cancelled()) {
                        const auto weak_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
                        engine::refine_weak_symbol_candidates(symbol_state->composition.segments.front(), candidates,
                            [&](const std::string_view query) {
                                const auto stop = [&] { return cancelled() || std::chrono::steady_clock::now() >= weak_deadline; };
                                if (stop()) return std::vector<engine::Candidate>{};
                                auto local = full_pinyin_schema.parse(query, 8, decoded.message.correction_enabled, nullptr, stop);
                                return generator.generate(local, page_size, false, decoded.message.context,
                                    &generation_metrics, stop, false, 0, false, 0, 0, false,
                                    runtime_config && runtime_config->syntax_collocation_enabled, lmdg);
                            }, page_size);
                    }
                    full_input_bytes = parsed.normalized_input.size();
                    engine::limit_incomplete_candidates(candidates, page_size,
                        engine::requires_incomplete_candidate_limit(parsed, candidates));
                    if (partitioned_layout && !cache_hit && !cancelled()) {
                        const auto model_begin = std::find_if(
                            candidates.begin(), candidates.end(),
                            [](const engine::Candidate& candidate) {
                                return candidate.model_only;
                            });
                        std::vector<engine::Candidate> hidden(
                            std::make_move_iterator(model_begin),
                            std::make_move_iterator(candidates.end()));
                        candidates.erase(model_begin, candidates.end());
                        // A multi-syllable repair may also contain a weaker
                        // single-syllable deletion (niaho -> niao). That alone
                        // must not turn the request into single-character mode.
                        const bool corrected_single_syllable = !parsed.paths.empty() &&
                            std::all_of(parsed.paths.begin(), parsed.paths.end(),
                                [&parsed](const engine::ParsePath& path) {
                                    return path.match_kind == engine::InputMatchKind::corrected &&
                                        path.syllables.size() == 1 && path.syllables.front().complete &&
                                        path.syllables.front().begin == 0 &&
                                        path.syllables.front().end == parsed.normalized_input.size();
                                });
                        const bool single_syllable_input =
                            (runtime_config == nullptr ||
                             runtime_config->candidate_single_character_first_enabled) &&
                            (corrected_single_syllable || std::any_of(
                            parsed.paths.begin(), parsed.paths.end(),
                            [&parsed](const engine::ParsePath& path) {
                                return path.match_kind == engine::InputMatchKind::exact &&
                                       path.syllables.size() == 1 &&
                                       path.syllables.front().complete &&
                                       path.syllables.front().begin == 0 &&
                                       path.syllables.front().end ==
                                           parsed.normalized_input.size();
                            }));
                        arrange_partitioned_candidate_pages(
                            candidates, page_size, full_input_bytes,
                            single_syllable_input, corrected_single_syllable);
                        candidates.insert(candidates.end(),
                                          std::make_move_iterator(hidden.begin()),
                                          std::make_move_iterator(hidden.end()));
                        if (!single_syllable_input && !corrected_single_syllable) {
                            engine::merge_similar_length_partitions(candidates, full_input_bytes);
                            // Joint score merging must not undo the reading
                            // diversity promised by successive sentence pages.
                            std::vector<std::size_t> sentence_slots;
                            std::vector<engine::Candidate> reading_sentences;
                            const auto reading_visible = visible_candidate_count(candidates);
                            for (std::size_t index = 0; index < reading_visible; ++index)
                                if (candidate_group(candidates[index], full_input_bytes) == 0) {
                                    sentence_slots.push_back(index);
                                    reading_sentences.push_back(std::move(candidates[index]));
                                }
                            engine::arrange_sentence_reading_pages(reading_sentences);
                            for (std::size_t index = 0; index < sentence_slots.size(); ++index)
                                candidates[sentence_slots[index]] = std::move(reading_sentences[index]);
                            // Joint scores may move whole words into sentence
                            // slots while a shorter prefix remains outside the
                            // band. Normalize each page's display order, not
                            // its membership or quotas, before publishing it.
                            const auto visible = visible_candidate_count(candidates);
                            std::vector<std::uint64_t> groups;
                            for (std::size_t index = 0; index < visible; ++index)
                                groups.push_back(candidate_group(candidates[index], full_input_bytes));
                            const auto boundaries = protocol::candidate_page_boundaries(visible, page_size, groups);
                            for (std::size_t row = 0; row + 1 < boundaries.size(); ++row) {
                                const auto page_begin = boundaries[row], page_end = boundaries[row + 1];
                                const auto first = candidates.begin() + static_cast<std::ptrdiff_t>(page_begin);
                                const auto last = candidates.begin() + static_cast<std::ptrdiff_t>(page_end);
                                if (std::any_of(first, last, [](const auto& candidate) { return candidate.joint_phrase_partition; })) {
                                    std::vector<std::uint64_t> slots;
                                    for (auto item = first; item != last; ++item) slots.push_back(candidate_group(*item, full_input_bytes));
                                    std::sort(slots.begin(), slots.end());
                                    std::stable_sort(first, last, [full_input_bytes](const auto& left, const auto& right) {
                                        const auto whole_preference = [full_input_bytes](const auto& value) {
                                            return value.user_preferred() && value.consumed_input_bytes == full_input_bytes;
                                        };
                                        if (whole_preference(left) != whole_preference(right)) return whole_preference(left);
                                        const auto key = [full_input_bytes](const auto& value) {
                                            return value.joint_phrase_partition ? std::uint64_t{0} : candidate_group(value, full_input_bytes);
                                        };
                                        return key(left) < key(right);
                                    });
                                    if (std::none_of(first, last, [full_input_bytes](const auto& value) {
                                            return value.user_preferred() && value.consumed_input_bytes == full_input_bytes;
                                        }))
                                        for (auto item = first; item != last; ++item)
                                            if (item->joint_phrase_partition)
                                                item->partition_slot = slots[static_cast<std::size_t>(item - first)] == 0
                                                    ? engine::CandidatePartitionSlot::sentence : engine::CandidatePartitionSlot::dictionary;
                                }
                            }
                        }
                    }
                    if (!cache_hit && previous_pool)
                        preserve_candidate_pool_prefix(
                            previous_pool->candidates, candidates, full_input_bytes, previous_pool->model_refined);
                    engine::limit_incomplete_candidates(candidates, page_size,
                        engine::requires_incomplete_candidate_limit(parsed, candidates));
                    if (!cache_hit && !cancelled() &&
                        !response.candidate_refinement_pending)
                        candidate_cache.put(
                            cache_key,
                            {parsed, candidates, generation_limit,
                             candidate_pool_exhausted, model_refined, correction_fallback});
                    if (!cache_hit && !cancelled() &&
                        response.candidate_refinement_pending) {
                        pending_candidate_refinement = PendingCandidateRefinement{
                            decoded.message.request_id,
                            decoded.message.context_generation,
                            cache_key,
                            parsed};
                    }
                    request_cancelled = cancelled();
                    if (request_cancelled) {
                        candidates.clear();
                        response.candidate_refinement_pending = false;
                    }
                    const auto generation_finished = std::chrono::steady_clock::now();
                    const auto first_model_only = std::find_if(
                        candidates.begin(), candidates.end(),
                        [](const engine::Candidate& candidate) {
                            return candidate.model_only;
                        });
                    const auto visible_candidate_count = static_cast<std::size_t>(
                        first_model_only - candidates.begin());
                    // Symbol projection is presentation state, not model state:
                    // retain it even when no model request will be submitted.
                    if (symbol_state) for (const auto& candidate : candidates)
                        symbol_state->source_segments.insert_or_assign(
                            candidate.text + ':' + std::to_string(candidate.consumed_input_bytes),
                            candidate.source_segments);
                    // The asynchronous Libime ranker lacks the graph evidence
                    // which produced an LMDG winner: a large hidden homophone
                    // pool otherwise evicts it at the model's sentence quota.
                    // Leave the existing ranker and user/context ranking alone
                    // when an opt-in model did not yield a strong exact leader.
                    lmdg_precedes_external = visible_candidate_count != 0 &&
                        candidates.front().match_kind == engine::InputMatchKind::exact &&
                        candidates.front().consumed_input_bytes == full_input_bytes &&
                        candidates.front().lmdg_bonus >= engine::RimeLmdg::kConfirmedSentenceBonus;
                    model_metadata_prepared = !request_cancelled && !response.candidate_refinement_pending &&
                        external_model_ranking_enabled && !lmdg_precedes_external && !model_refined && page == 0 &&
                        visible_candidate_count != 0 && model_requests.size() < 128 &&
                        (!full_pinyin_scheme || !is_double_initial_input(decoded.message.text));
                    if (model_metadata_prepared) {
                        const auto model_prepare_started = std::chrono::steady_clock::now();
                        model_visible_count = visible_candidate_count;
                        model_sentence_capacity = engine::sentence_candidate_limit(candidates, full_input_bytes);
                        model_candidate_pool.reserve(candidates.size());
                        model_candidate_joint_partition.reserve(candidates.size());
                        model_candidate_generated_sentence.reserve(candidates.size());
                        model_candidate_segments.reserve(candidates.size());
                        model_candidate_head_identities.reserve(candidates.size());
                        model_candidate_readings.reserve(candidates.size());
                        model_candidate_confidence.reserve(candidates.size());
                        // Preserve lexical evidence when a rank-only backend
                        // returns an arbitrary permutation. This is not a pinned
                        // first candidate: alternatives within one confidence band
                        // remain free to respond to context/model evidence.
                        constexpr std::int64_t kModelLexicalConfidenceBand = 8'000;
                        const auto reference = std::find_if(candidates.begin(), candidates.end(),
                            [full_input_bytes](const engine::Candidate& candidate) {
                                return !candidate.model_only && !candidate.user_preferred() &&
                                    candidate.match_kind == engine::InputMatchKind::exact &&
                                    candidate.segment_count > 1 &&
                                    candidate.consumed_input_bytes == full_input_bytes;
                            });
                        const engine::Candidate* joint_reference = nullptr;
                        for (const auto& candidate : candidates) {
                            if (candidate.joint_phrase_partition && !candidate.model_only &&
                                !candidate.user_preferred() &&
                                (joint_reference == nullptr || candidate.score > joint_reference->score))
                                joint_reference = &candidate;
                        }
                        const bool has_validated_bound_head = std::any_of(candidates.begin(),
                            candidates.begin() + static_cast<std::ptrdiff_t>(visible_candidate_count),
                            [](const auto& candidate) { return candidate.validated_bound_head; });
                        for (const auto& candidate : candidates) {
                            model_candidate_pool.push_back(candidate.text);
                            model_candidate_joint_partition.push_back(candidate.joint_phrase_partition);
                            model_candidate_generated_sentence.push_back(
                                candidate.segment_count > 1 && candidate.syllables.size() >= 3 &&
                                candidate.consumed_input_bytes == full_input_bytes &&
                                utf8_character_count(candidate.text) == candidate.syllables.size());
                            model_candidate_segments.push_back(candidate.segment_count);
                            model_candidate_head_identities.push_back(standalone_head_identity(candidate, full_input_bytes));
                            model_candidate_readings.push_back(candidate.qualified_sentence_reading
                                ? engine::sentence_reading_key(candidate) : std::string{});
                            std::uint64_t confidence = 0;
                            if (reference != candidates.end() && !candidate.user_preferred() &&
                                !standalone_head_alternative(*reference, candidate, full_input_bytes) &&
                                candidate.match_kind == engine::InputMatchKind::exact &&
                                candidate.segment_count > 1 &&
                                candidate.consumed_input_bytes == full_input_bytes &&
                                candidate.source_segments == reference->source_segments &&
                                candidate.syllables == reference->syllables &&
                                // A different word boundary is a genuine model
                                // alternative, not a low-confidence character swap.
                                candidate.segment_lengths == reference->segment_lengths &&
                                candidate.coherence_score <= reference->coherence_score &&
                                candidate.score < reference->score)
                                confidence = static_cast<std::uint64_t>(
                                    (reference->score - candidate.score) / kModelLexicalConfidenceBand);
                            model_candidate_confidence.push_back(confidence);
                            // A recovered vowel boundary backed by complete real
                            // word coverage must not disappear behind unsupported
                            // character combinations of another reading. Preserve
                            // explicit learning and the within-reading LM order.
                            if (reference != candidates.end() && !candidate.user_preferred() &&
                                candidate.match_kind == engine::InputMatchKind::exact &&
                                candidate.segment_count > 1 &&
                                candidate.consumed_input_bytes == full_input_bytes &&
                                candidate.source_segments != reference->source_segments &&
                                reference->segment_lengths.size() >= 2 &&
                                std::all_of(reference->segment_lengths.begin(), reference->segment_lengths.end(),
                                    [](const auto length) { return length >= 2; }) &&
                                candidate.coherence_score < reference->coherence_score / 2 &&
                                reference->coherence_score >= kModelLexicalConfidenceBand)
                                model_candidate_confidence.back() = std::max<std::uint64_t>(confidence, 1);
                            if (candidate.joint_phrase_partition && !candidate.user_preferred() &&
                                joint_reference != nullptr && candidate.score < joint_reference->score &&
                                candidate.source_segments == joint_reference->source_segments &&
                                candidate.syllables == joint_reference->syllables &&
                                (candidate.segment_count == 1 ||
                                 !abbreviated_model_alternative(candidate, full_input_bytes)) &&
                                !standalone_head_alternative(*joint_reference, candidate, full_input_bytes))
                                model_candidate_confidence.back() = std::max(model_candidate_confidence.back(),
                                    static_cast<std::uint64_t>((joint_reference->score - candidate.score) /
                                        kModelLexicalConfidenceBand));
                            // A rank-only model may compare this frame with
                            // real whole words, but hidden homophone chains
                            // must not take away its verified sentence slot.
                            if (has_validated_bound_head && !candidate.user_preferred() &&
                                model_candidate_generated_sentence.back()) {
                                if (candidate.validated_bound_head) model_candidate_confidence.back() = 0;
                                else ++model_candidate_confidence.back();
                            }
                        }
                        // Reserve bounded model slots for hidden alternatives even
                        // when expanded mode already has 256 visible entries.
                        // Metadata for unscored visible entries stays available.
                        const auto hidden_count = candidates.size() - visible_candidate_count;
                        const auto ranked_hidden_count = model_candidate_pool.size() > protocol::kMaximumCandidateCount
                            ? std::min<std::size_t>(64, hidden_count) : hidden_count;
                        if (begin == 0) {
                            // Abbreviations have many equally valid readings.
                            // Allow a bounded slice of existing off-page whole
                            // matches to compete, not just the accidental first
                            // page and generator's model-only tail. Reserve the
                            // already generated sentence alternatives before
                            // dictionary words can exhaust the recall budget.
                            if (external_model_ranking_enabled && full_pinyin_scheme) {
                                std::size_t recalled = 0;
                                for (const bool composed : {true, false}) {
                                    for (std::size_t index = 0; index < visible_candidate_count; ++index) {
                                        const auto& candidate = candidates[index];
                                        if ((candidate.segment_count > 1) != composed ||
                                            !abbreviated_model_alternative(candidate, full_input_bytes)) continue;
                                        if (composed)
                                            abbreviation_sentence_limit = std::min(model_sentence_capacity, abbreviation_sentence_limit + 1);
                                        if (index < result_size || recalled >= 24) continue;
                                        model_hidden_candidates.push_back(candidate.text);
                                        model_hidden_sources.push_back(index);
                                        model_hidden_consumed.push_back(candidate.consumed_input_bytes);
                                        model_hidden_groups.push_back(candidate_group(candidate, full_input_bytes));
                                        abbreviation_recall = true;
                                        ++recalled;
                                    }
                                }
                            }
                            for (std::size_t index = visible_candidate_count;
                                 index < candidates.size() && index - visible_candidate_count < ranked_hidden_count; ++index) {
                                if (!candidates[index].model_only) continue;
                                if (model_hidden_candidates.size() >= 64) break;
                                if (model_candidate_generated_sentence[index] &&
                                    abbreviated_model_alternative(candidates[index], full_input_bytes))
                                    abbreviation_sentence_limit = std::min(model_sentence_capacity, abbreviation_sentence_limit + 1);
                                model_hidden_candidates.push_back(candidates[index].text);
                                model_hidden_sources.push_back(index);
                                model_hidden_consumed.push_back(
                                    candidates[index].consumed_input_bytes);
                                model_hidden_groups.push_back(candidate_group(
                                    candidates[index], full_input_bytes));
                            }
                        }
                        model_prepare_us = static_cast<std::uint64_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - model_prepare_started).count());
                    }
                    auto end = std::min(visible_candidate_count, begin + result_size);
                    if (partitioned_layout && !decoded.message.expanded) {
                        std::vector<std::uint64_t> groups;
                        for (std::size_t index = 0; index < visible_candidate_count; ++index)
                            groups.push_back(candidate_group(candidates[index], full_input_bytes));
                        const auto boundaries = protocol::candidate_page_boundaries(visible_candidate_count, page_size, groups);
                        begin = page + 1 < boundaries.size() ? boundaries[page] : visible_candidate_count;
                        end = page + 1 < boundaries.size() ? boundaries[page + 1] : visible_candidate_count;
                    }
                    if (partitioned_layout && !decoded.message.expanded && page == 0 && model_metadata_prepared) {
                        // Page membership is presentation, not a model quality
                        // barrier. Let qualified later-page sentences compete
                        // for the same two slots, then swap displaced entries
                        // into the recalled entries' old positions in the cache.
                        for (std::size_t index = end; index < visible_candidate_count; ++index) {
                            const auto& candidate = candidates[index];
                            if (!candidate.qualified_sentence_reading || candidate.segment_count < 2 ||
                                candidate.consumed_input_bytes != full_input_bytes || candidate.syllables.size() < 3 ||
                                utf8_character_count(candidate.text) != candidate.syllables.size()) continue;
                            if (model_hidden_candidates.size() >= 64) break;
                            if (std::find(model_hidden_candidates.begin(), model_hidden_candidates.end(), candidate.text) != model_hidden_candidates.end()) continue;
                            model_hidden_candidates.push_back(candidate.text);
                            model_hidden_sources.push_back(index);
                            model_hidden_consumed.push_back(candidate.consumed_input_bytes);
                            model_hidden_groups.push_back(candidate_group(candidate, full_input_bytes));
                            sentence_recall = true;
                        }
                    }
                    response.page = decoded.message.expanded ? 0 : decoded.message.page;
                    response.expanded = decoded.message.expanded;
                    response.page_size = candidate_page_size;
                    response.correction_enabled = decoded.message.correction_enabled;
                    response.has_more = !decoded.message.expanded &&
                                        visible_candidate_count > end;
                    // Preview the parser's preferred source structure. Auxiliary
                    // abbreviation/correction paths may generate candidates, but
                    // must not rewrite xing+b as xin+g+b or xing+ba+f as xing+baf.
                    if (!request_cancelled) {
                        const auto candidate_segments = candidates.empty()
                                                            ? std::vector<std::string>{}
                                                            : candidates.front().source_segments;
                        response.syllables = preferred_source_segmentation(
                            parsed, candidate_segments, decoded.message.correction_enabled,
                            candidates.empty() ? nullptr : &candidates.front());
                        if (response.syllables.empty())
                            response.syllables = candidate_segments;
                        if (symbol_state) symbol_state->preview_segments = response.syllables;
                        // An unresolved raw chunk can be the entire long input.
                        // It is NOT a protocol-sized syllable. Leave preview
                        // segmentation unspecified (TSF owns the original input)
                        // rather than inventing boundaries or dropping the reply.
                        if (std::any_of(response.syllables.begin(), response.syllables.end(),
                            [](const auto& part) { return part.size() > protocol::kMaximumSyllableBytes; }))
                            response.syllables.clear();
                    }
                    if (begin < candidates.size()) {
                        response.candidates.reserve(end - begin);
                        response.candidate_consumed.reserve(end - begin);
                        response.candidate_groups.reserve(end - begin);
                        if (model_metadata_prepared) model_visible_sources.reserve(end - begin);
                        const auto append_candidate = [
                            &response, &candidates, partitioned_layout,
                            &model_visible_sources, model_metadata_prepared,
                            full_input_bytes](const std::size_t index) {
                            if (model_metadata_prepared) model_visible_sources.push_back(index);
                            response.candidates.push_back(candidates[index].text);
                            response.candidate_consumed.push_back(
                                candidates[index].consumed_input_bytes);
                            if (partitioned_layout)
                                response.candidate_groups.push_back(candidate_group(
                                    candidates[index], full_input_bytes));
                        };
                        for (std::size_t index = begin; index < end; ++index)
                            append_candidate(index);
                    }
                    if (stanza_enabled && !stanza_cross_boundary_enabled && model_metadata_prepared && !response.candidates.empty()) {
                        stanza_same_boundary_pairs.resize(std::min(end,
                            static_cast<std::size_t>(protocol::kMaximumCandidateCount)), '0');
                        for (auto i = begin + 1; i < stanza_same_boundary_pairs.size(); ++i) {
                            if (model_candidate_generated_sentence[i - 1] && model_candidate_generated_sentence[i] &&
                                model_candidate_confidence[i - 1] == model_candidate_confidence[i] &&
                                candidates[i - 1].source_segments == candidates[i].source_segments &&
                                (!partitioned_layout || response.candidate_groups[i - begin - 1] ==
                                    response.candidate_groups[i - begin]))
                                stanza_same_boundary_pairs[i] = '1';
                        }
                    }
                    const auto parse_us = parse_phase_us;
                    const auto generation_us = generation_phase_us;
                    const auto total_us = std::chrono::duration_cast<std::chrono::microseconds>(
                        generation_finished - request_started).count();
                    diagnostics::candidate_timing(decoded.message.request_id, "core", "generation", {
                        {"parse_us", static_cast<std::int64_t>(parse_us)},
                        {"normalization_us", static_cast<std::int64_t>(parse_metrics.normalization_us)},
                        {"segmentation_us", static_cast<std::int64_t>(parse_metrics.segmentation_us)},
                        {"correction_us", static_cast<std::int64_t>(parse_metrics.correction_us)},
                        {"assistance_us", static_cast<std::int64_t>(parse_metrics.assistance_us)},
                        {"generation_us", static_cast<std::int64_t>(generation_us)},
                        {"lookup_us", static_cast<std::int64_t>(generation_metrics.lexicon_lookup_us)},
                        {"sort_us", static_cast<std::int64_t>(generation_metrics.sort_us)},
                        {"lookup_count", static_cast<std::int64_t>(generation_metrics.lexicon_lookup_count)},
                        {"beam_transitions", static_cast<std::int64_t>(generation_metrics.beam_transitions)},
                        {"beam_materialized", static_cast<std::int64_t>(generation_metrics.beam_materialized)},
                        {"syntax_collocation_ns", static_cast<std::int64_t>(generation_metrics.syntax_collocation_ns)},
                        {"syntax_collocation_queries", static_cast<std::int64_t>(generation_metrics.syntax_collocation_queries)},
                        {"syntax_collocation_hits", static_cast<std::int64_t>(generation_metrics.syntax_collocation_hits)},
                        {"syntax_cross_word_hits", static_cast<std::int64_t>(generation_metrics.syntax_cross_word_hits)},
                        {"lmdg_ns", static_cast<std::int64_t>(generation_metrics.lmdg_ns)},
                        {"lmdg_queries", static_cast<std::int64_t>(generation_metrics.lmdg_queries)},
                        {"lmdg_hits", static_cast<std::int64_t>(generation_metrics.lmdg_hits)},
                        {"lmdg_cross_word_hits", static_cast<std::int64_t>(generation_metrics.lmdg_cross_word_hits)},
                        {"lmdg_precedes_external", lmdg_precedes_external},
                        {"model_prepare_us", static_cast<std::int64_t>(model_prepare_us)},
                        {"model_prepared", model_metadata_prepared},
                        {"search_us", total_us},
                        {"layout_us", std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - generation_finished).count()},
                        {"cache_hit", cache_hit}, {"cancelled", request_cancelled},
                        {"auxiliary", auxiliary}, {"correction_fallback", correction_fallback},
                        {"parse_paths", static_cast<std::int64_t>(parsed.paths.size())},
                        {"candidate_count", static_cast<std::int64_t>(candidates.size())}});
                    std::clog
                        << R"({"process":"core_service","module":"candidate","level":"info","event_id":"candidate_generated","request_id":)"
                        << decoded.message.request_id
                        << R"(,"generation":)" << decoded.message.context_generation
                        << R"(,"input_bytes":)" << decoded.message.text.size()
                        << R"(,"parse_paths":)" << parsed.paths.size()
                        << R"(,"candidate_count":)" << candidates.size()
                        << R"(,"parse_us":)" << parse_us
                        << R"(,"normalization_us":)" << parse_metrics.normalization_us
                        << R"(,"segmentation_us":)" << parse_metrics.segmentation_us
                        << R"(,"correction_us":)" << parse_metrics.correction_us
                        << R"(,"assistance_us":)" << parse_metrics.assistance_us
                        << R"(,"generation_us":)" << generation_us
                        << R"(,"lexicon_lookup_us":)" << generation_metrics.lexicon_lookup_us
                        << R"(,"lexicon_lookup_count":)" << generation_metrics.lexicon_lookup_count
                        << R"(,"sort_us":)" << generation_metrics.sort_us
                        << R"(,"beam_transitions":)" << generation_metrics.beam_transitions
                        << R"(,"beam_materialized":)" << generation_metrics.beam_materialized
                        << R"(,"syntax_collocation_ns":)" << generation_metrics.syntax_collocation_ns
                        << R"(,"syntax_collocation_queries":)" << generation_metrics.syntax_collocation_queries
                        << R"(,"syntax_collocation_hits":)" << generation_metrics.syntax_collocation_hits
                        << R"(,"syntax_cross_word_hits":)" << generation_metrics.syntax_cross_word_hits
                        << R"(,"lmdg_ns":)" << generation_metrics.lmdg_ns
                        << R"(,"lmdg_queries":)" << generation_metrics.lmdg_queries
                        << R"(,"lmdg_hits":)" << generation_metrics.lmdg_hits
                        << R"(,"lmdg_cross_word_hits":)" << generation_metrics.lmdg_cross_word_hits
                        << R"(,"exact_lookup_cache_hits":)" << generation_metrics.exact_lookup_cache_hits
                        << R"(,"coherence_cache_hits":)" << generation_metrics.coherence_cache_hits
                        << R"(,"total_us":)" << total_us
                        << R"(,"correction_enabled":)"
                        << (decoded.message.correction_enabled ? "true" : "false")
                        << R"(,"expanded":)" << (decoded.message.expanded ? "true" : "false")
                        << R"(,"cancelled":)" << (request_cancelled ? "true" : "false")
                        << R"(,"client_disconnected":)" << (client_disconnected ? "true" : "false")
                        << R"(,"cache_hit":)" << (cache_hit ? "true" : "false")
                        << R"(,"correction_fallback":)"
                        << (correction_fallback ? "true" : "false")
                        << R"(,"correction_deferred":)"
                        << (correction_deferred ? "true" : "false")
                        << R"(,"fast_generation_limit":)" << generation_limit
                        << R"(,"full_generation_limit":)" << full_generation_limit
                        << R"(,"incremental_reused":)"
                        << (incremental_reused ? "true" : "false")
                        << R"(,"refinement_parse_reused":)"
                        << (refinement_parse_reused ? "true" : "false")
                        << "}\n";
                }
                // Transitional compatibility for the P1 TSF consumer. It is removed when
                // TSF owns a paged candidate list later in P2.1.
                if (!response.candidates.empty()) response.text = response.candidates.front();
                // No preference rescoring, response copies or hidden metadata
                // are needed for disabled/already-refined/off-page requests.
                if (model_metadata_prepared) {
                    if (user_frequency != nullptr && user_learning_enabled &&
                        !response.candidates.empty()) {
                        struct LearnedPreference {
                            std::string text;
                            std::int64_t score{};
                            std::size_t index{};
                        };
                        std::vector<LearnedPreference> learned;
                        learned.reserve(response.candidates.size());
                        for (std::size_t index = 0; index < response.candidates.size(); ++index) {
                            const auto& text = response.candidates[index];
                            const auto score = user_frequency->score(text) +
                                user_frequency->contextual_score(
                                    decoded.message.text, text) +
                                user_frequency->language_context_score(
                                    decoded.message.context, decoded.message.text, text);
                            if (score > 0) learned.push_back({text, score, index});
                        }
                        std::stable_sort(learned.begin(), learned.end(),
                                         [](const auto& left, const auto& right) {
                            if (left.score != right.score) return left.score > right.score;
                            return left.index < right.index;
                        });
                        for (const auto& preference : learned) {
                            learned_preferences.push_back(preference.text);
                            if (learned_preferences.size() == 2) break;
                        }
                    }
                    auto model_update_candidates = response.candidates;
                    auto model_update_consumed = response.candidate_consumed;
                    auto model_update_groups = response.candidate_groups;
                    auto model_update_sources = std::move(model_visible_sources);
                    model_update_sources.insert(model_update_sources.end(),
                        model_hidden_sources.begin(), model_hidden_sources.end());
                    // Normal candidates remain page-local so a delayed model
                    // result cannot replace page N with page zero. Hidden
                    // whole-input alternatives are the deliberate exception:
                    // they exist only to let sentence-level scoring replace a
                    // raw-frequency composition on the first page.
                    model_update_candidates.insert(model_update_candidates.end(),
                                                   model_hidden_candidates.begin(),
                                                   model_hidden_candidates.end());
                    model_update_consumed.insert(model_update_consumed.end(),
                                                 model_hidden_consumed.begin(),
                                                 model_hidden_consumed.end());
                    if (!model_update_groups.empty())
                        model_update_groups.insert(model_update_groups.end(),
                                                   model_hidden_groups.begin(),
                                                   model_hidden_groups.end());
                    if (!request_cancelled && !response.candidate_refinement_pending &&
                        external_model_ranking_enabled && !model_refined && response.page == 0 &&
                        !response.candidates.empty() &&
                        (!full_pinyin_scheme ||
                         !is_double_initial_input(decoded.message.text)) &&
                        model_requests.size() < 128) {
                        model::ModelMessage model_request;
                        model_request.type = model::ModelMessageType::rank_request;
                        model_request.status = model::ModelStatus::success;
                        model_request.request_id = decoded.message.request_id;
                        model_request.timeout_ms = model_timeout;
                        // An empty identifier selects the active ModelHost backend. Explicit
                        // identifiers remain available to diagnostic clients.
                        model_request.model_id.clear();
                        model_request.input = decoded.message.text;
                        model_request.context = decoded.message.context;
                        model_request.candidates = model_candidate_pool;
                        if (model_request.candidates.size() > protocol::kMaximumCandidateCount) {
                            const auto visible_keep = std::min(model_visible_count,
                                protocol::kMaximumCandidateCount - model_hidden_candidates.size());
                            model_request.candidates.erase(model_request.candidates.begin() + static_cast<std::ptrdiff_t>(visible_keep),
                                model_request.candidates.begin() + static_cast<std::ptrdiff_t>(model_visible_count));
                            model_request.candidates.resize(visible_keep + model_hidden_candidates.size());
                            if (stanza_same_boundary_pairs.size() > visible_keep)
                                stanza_same_boundary_pairs.resize(visible_keep);
                        }
                        if (!stanza_enabled) {
                            model_request.diagnostic = model::kStanzaDisabledHint;
                        } else if (!stanza_cross_boundary_enabled) {
                            stanza_same_boundary_pairs.resize(model_request.candidates.size(), '0');
                            model_request.diagnostic = model::kStanzaSameBoundaryMaskPrefix;
                            model_request.diagnostic += stanza_same_boundary_pairs;
                        }
                        const std::wstring model_pipe(model_pipe_name);
                        // Only the newest composition can affect the active TSF
                        // window. Drop mappings for older generations before the
                        // latest-only worker accepts the new ranking task.
                        if (!auxiliary) model_requests.clear();
                        PendingModelRequest pending_model;
                        pending_model.cache_key = model_cache_key;
                        diagnostics::candidate_timing(decoded.message.request_id, "core", "model_queued", {
                            {"auxiliary", auxiliary}});
                        auto rank = [model_pipe, request = std::move(model_request), model_timeout] {
                                const auto started = diagnostics::timing_now_us();
                                diagnostics::candidate_timing(request.request_id, "core", "model_begin");
                                const auto exchanged = exchange(
                                    model_pipe.c_str(), model::encode_model_message(request),
                                    std::chrono::milliseconds(model_timeout + 25U));
                                diagnostics::candidate_timing(request.request_id, "core", "model_end", {
                                    {"duration_us", static_cast<std::int64_t>(diagnostics::timing_now_us() - started)},
                                    {"ok", static_cast<bool>(exchanged.status)}});
                                diagnostics::CandidateTiming::instance().flush();
                                if (!exchanged.status) return model::ModelMessage{};
                                const auto decoded_model =
                                    model::decode_model_message(exchanged.response);
                                return decoded_model.validation ? decoded_model.message
                                                                : model::ModelMessage{};
                            };
                        if (auxiliary) {
                            // Resolve this page's model through the same update
                            // path without replacing/cancelling the active row's
                            // latest-only ranking task.
                            std::promise<model::ModelMessage> ready;
                            pending_model.future = ready.get_future();
                            ready.set_value(rank());
                        } else pending_model.future = model_queue.submit(std::move(rank));
                        pending_model.created = std::chrono::steady_clock::now();
                        pending_model.candidates = std::move(model_update_candidates);
                        pending_model.candidate_consumed = std::move(model_update_consumed);
                        pending_model.candidate_groups = std::move(model_update_groups);
                        pending_model.joint_phrase_partition.reserve(pending_model.candidates.size());
                        pending_model.candidate_confidence.reserve(pending_model.candidates.size());
                        pending_model.generated_sentences.reserve(pending_model.candidates.size());
                        // Keep each candidate's original row while slicing and
                        // recalling it. No text hashing, allocations per key or
                        // repeated full-pool scans are needed to find metadata.
                        for (std::size_t index = 0; index < pending_model.candidates.size(); ++index) {
                            const auto match = index < model_update_sources.size()
                                ? model_update_sources[index] : model_candidate_pool.size();
                            pending_model.joint_phrase_partition.push_back(
                                match < model_candidate_pool.size() && model_candidate_joint_partition[match]);
                            pending_model.candidate_confidence.push_back(match < model_candidate_pool.size()
                                ? model_candidate_confidence[match] : 0);
                            const bool sentence = match < model_candidate_pool.size() && model_candidate_generated_sentence[match];
                            pending_model.generated_sentences.push_back(sentence);
                            pending_model.sentence_segments.push_back(match < model_candidate_pool.size()
                                ? model_candidate_segments[match] : 0);
                            pending_model.sentence_readings.push_back(match < model_candidate_pool.size()
                                ? model_candidate_readings[match] : std::string{});
                            pending_model.sentence_head_identities.push_back(match < model_candidate_pool.size()
                                ? model_candidate_head_identities[match] : std::string{});
                            if (index < response.candidates.size() && sentence) ++pending_model.sentence_limit;
                        }
                        pending_model.full_input_bytes = full_input_bytes;
                        pending_model.sentence_limit = std::max(
                            pending_model.sentence_limit, abbreviation_sentence_limit);
                        pending_model.visible_count = response.candidates.size();
                        pending_model.page_size = static_cast<std::size_t>(candidate_page_size);
                        pending_model.expanded = response.expanded;
                        pending_model.partitioned = candidate_partition_enabled && candidate_page_size >= 4;
                        pending_model.sentence_recall = sentence_recall;
                        pending_model.abbreviation_recall = abbreviation_recall;
                        pending_model.stanza_enabled = stanza_enabled;
                        pending_model.syntax_boundaries_enabled = full_pinyin_scheme && !symbol_state &&
                            stanza_cross_boundary_enabled &&
                            decoded.message.manual_breaks.empty() && decoded.message.text.find('\'') == std::string::npos;
                        pending_model.contextual_preferences =
                            std::move(contextual_preferences);
                        pending_model.learned_preferences = std::move(learned_preferences);
                        model_requests.insert_or_assign(
                            model_key(decoded.message.request_id,
                                      decoded.message.context_generation),
                            std::move(pending_model));
                        response.model_pending = true;
                    }
                }
                if (cancellation_event != nullptr) CloseHandle(cancellation_event);
            } else if (decoded.message.type ==
                       protocol::MessageType::agent_context_recorded) {
                response.type = protocol::MessageType::acknowledgement;
                response.text = "agent_context_ack";
                agent::ApplicationContext application;
                application.process_id = static_cast<std::uint32_t>(
                    decoded.message.application_process_id);
                application.thread_id = static_cast<std::uint32_t>(
                    decoded.message.application_thread_id);
                application.executable = decoded.message.application_executable;
                application.window_class = decoded.message.application_window_class;
                application.focus_window_class =
                    decoded.message.application_focus_window_class;
                application.context_id = decoded.message.application_context_id;
                application.sensitive_input =
                    decoded.message.application_sensitive_input;
                record_agent_context(agent_context_history,
                    {application.context_id, std::move(application),
                     decoded.message.text, ++agent_context_sequence});
            } else if (decoded.message.type == protocol::MessageType::candidate_committed) {
                response.type = protocol::MessageType::acknowledgement;
                response.text = "commit_ack";
                if (user_frequency != nullptr && user_learning_enabled &&
                    !decoded.message.text.empty()) {
                    auto feedback = full_pinyin_scheme
                        ? full_pinyin_schema.parse(decoded.message.input, 1, false)
                        : exact_code_schema.parse(decoded.message.input, 1);
                    const auto has_aligned_source = [&] {
                        return feedback.valid && std::any_of(
                            feedback.paths.begin(), feedback.paths.end(), [&](const auto& path) {
                                return engine::user_word_matches_source_path(
                                    feedback, path, decoded.message.text);
                            });
                    };
                    bool aligned_source = has_aligned_source();
                    // Most commits fit the first path. Only inspect alternate
                    // segmentations on a mismatch (e.g. xian -> xi'an).
                    if (full_pinyin_scheme && !aligned_source) {
                        feedback = full_pinyin_schema.parse(decoded.message.input, 32, false);
                        aligned_source = has_aligned_source();
                    }
                    // Keep global usage evidence for a selected completion,
                    // but never promote its short typed prefix to an exact
                    // user-word spelling. Code-based schemes remain unrestricted.
                    if (aligned_source)
                        user_frequency->record(decoded.message.context,
                                               feedback.normalized_input,
                                               decoded.message.text);
                    else
                        user_frequency->record(decoded.message.text);
                    ++learning_generation;
                    ++unflushed_selections;
                }
                if (user_frequency != nullptr && user_learning_enabled &&
                    decoded.message.composition_complete) {
                    user_frequency->complete_input();
                    ++learning_generation;
                    ++unflushed_selections;
                }
                if (unflushed_selections >= 32) {
                    const auto flushed = user_frequency->flush();
                    if (flushed.success) unflushed_selections = 0;
                    else {
                        response.type = protocol::MessageType::error_response;
                        response.text = flushed.error;
                    }
                }
            } else {
                response.type = protocol::MessageType::error_response;
                response.text = "unsupported request type";
            }
        }

        // Symbols belong to the composition adapter, not the phonetic parser,
        // candidate cache or external ranker. Project only at the IPC boundary.
        if (symbol_state && (response.type == protocol::MessageType::candidate_response ||
                             response.type == protocol::MessageType::candidate_update_response)) {
            const auto& segment = symbol_state->composition.segments.front();
            if (response.type == protocol::MessageType::candidate_response) {
                symbol_state->preview = engine::symbol_segment_preview(segment, symbol_state->preview_segments);
                symbol_state->following.clear();
                symbol_state->following_groups.clear();
                // Complete pages are retained across refinements. A slow page
                // may finish this slice, but subsequent pages wait for another
                // response rather than multiplying model timeouts in one IPC.
                const auto slice_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(25);
                for (std::size_t i = 1; i < symbol_state->composition.segments.size(); ++i) {
                    const auto& next = symbol_state->composition.segments[i];
                    if (response.expanded) continue;
                    if (symbol_state->following.size() >= 16 || (composition_cancel &&
                        WaitForSingleObject(composition_cancel, 0) == WAIT_OBJECT_0)) {
                        symbol_state->preview += engine::symbol_segment_preview(next, {});
                        continue;
                    }
                    auto& cached_page = symbol_state->first_pages[i - 1];
                    if (!cached_page && std::chrono::steady_clock::now() >= slice_deadline) {
                        const auto parsed = full_pinyin_schema.parse(next.query, 1, false);
                        const auto parts = preferred_source_segmentation(parsed, {}, false, nullptr);
                        symbol_state->preview += engine::symbol_segment_preview(next, parts);
                        symbol_state->following.emplace_back();
                        symbol_state->following_groups.emplace_back();
                        response.candidate_refinement_pending = true;
                        continue;
                    }
                    protocol::DecodeResult page;
                    page.message.type = protocol::MessageType::candidate_request;
                    page.message.request_id = preview_request_id--;
                    page.message.context_generation = decoded.message.context_generation;
                    page.message.text = symbol_state->composition.source.substr(next.source_begin,
                        next.source_end - next.source_begin);
                    page.message.input = decoded.message.input;
                    // A strong delimiter breaks adjacency with a number before
                    // the leading segment. A numeric literal inside this row
                    // can establish its own context when the row is evaluated.
                    if (!engine::ranking_context_ends_in_number(std::string_view(decoded.message.context)))
                        page.message.context = decoded.message.context;
                    page.message.correction_enabled = decoded.message.correction_enabled;
                    page.message.symbol_composition = true;
                    for (const auto offset : decoded.message.manual_breaks)
                        if (offset >= next.source_begin && offset < next.source_end)
                            page.message.manual_breaks.push_back(offset - next.source_begin);
                    auto first_page = cached_page ? *cached_page : self(self, page, true);
                    if (!cached_page && first_page.model_pending) {
                        protocol::DecodeResult update;
                        update.message.type = protocol::MessageType::candidate_update_request;
                        update.message.request_id = page.message.request_id;
                        update.message.context_generation = page.message.context_generation;
                        auto ranked = self(self, std::move(update), true);
                        if (!ranked.candidates.empty()) {
                            first_page.candidates = std::move(ranked.candidates);
                            first_page.candidate_groups = std::move(ranked.candidate_groups);
                        }
                    }
                    if (!cached_page) {
                        first_page.model_pending = false;
                        cached_page = first_page;
                    }
                    symbol_state->preview += first_page.symbol_preview.empty()
                        ? engine::symbol_segment_preview(next, {}) : first_page.symbol_preview;
                    symbol_state->following.push_back(std::move(first_page.candidates));
                    symbol_state->following_groups.push_back(std::move(first_page.candidate_groups));
                    symbol_requests.erase(model_key(page.message.request_id, page.message.context_generation));
                }
            }
            for (std::size_t i = 0; i < response.candidates.size(); ++i) {
                const auto found = symbol_state->source_segments.find(
                    response.candidates[i] + ':' + std::to_string(response.candidate_consumed[i]));
                const auto projected = engine::project_symbol_candidate(segment, response.candidates[i],
                    found == symbol_state->source_segments.end() ? symbol_state->preview_segments : found->second,
                    static_cast<std::size_t>(response.candidate_consumed[i]));
                response.candidates[i] = projected.text;
                response.candidate_consumed[i] = projected.consumed;
            }
            if (segment.query.empty() && response.type == protocol::MessageType::candidate_response &&
                response.candidates.empty() && response.page == 0 && segment.source_end > 0) {
                response.candidates = {symbol_state->composition.source.substr(0, segment.source_end)};
                response.candidate_consumed = {segment.source_end};
                response.candidate_groups.clear();
            }
            response.symbol_preview = symbol_state->preview;
            if (!response.expanded) {
                response.following_previews = symbol_state->following;
                response.following_groups = symbol_state->following_groups;
            }
        }
        if (saved_parse_state) incremental_parse_state = std::move(*saved_parse_state);
        return response;
        };
        auto response = evaluate(evaluate, std::move(incoming), false);
        if (diagnostic_candidate)
            diagnostics::candidate_timing(response.request_id, "core", "response_ready", {
                {"duration_us", static_cast<std::int64_t>(diagnostics::timing_now_us() - diagnostic_started)},
                {"update", response.type == protocol::MessageType::candidate_update_response},
                {"refinement_pending", response.candidate_refinement_pending},
                {"model_pending", response.model_pending},
                {"candidate_count", static_cast<std::int64_t>(response.candidates.size())}});
        if (composition_cancel) CloseHandle(composition_cancel);
        const auto encoding_started = diagnostics::timing_now_us();
        auto encoded = protocol::encode_message(response);
        if (encoded.empty()) {
            std::clog << R"({"process":"core_service","module":"ipc","level":"error","event_id":"response_encoding_failed","request_id":)"
                      << response.request_id << "}\n";
            protocol::Message error;
            error.type = protocol::MessageType::error_response;
            error.request_id = response.request_id;
            error.context_generation = response.context_generation;
            error.text = "invalid service response";
            encoded = protocol::encode_message(error);
        }
        if (diagnostic_candidate)
            diagnostics::candidate_timing(response.request_id, "core", "encoded", {
                {"duration_us", static_cast<std::int64_t>(diagnostics::timing_now_us() - encoding_started)},
                {"update", response.type == protocol::MessageType::candidate_update_response}});
        const auto writing_started = diagnostics::timing_now_us();
        const bool written = !encoded.empty() && static_cast<bool>(write_frame(pipe, encoded));
        if (diagnostic_candidate)
            diagnostics::candidate_timing(response.request_id, "core", "written", {
                {"duration_us", static_cast<std::int64_t>(diagnostics::timing_now_us() - writing_started)},
                {"update", response.type == protocol::MessageType::candidate_update_response},
                {"ok", written}});
        FlushFileBuffers(pipe);
        diagnostics::CandidateTiming::instance().flush();
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    if (ready_event != nullptr) CloseHandle(ready_event);
    return exit_code;
}

int run_core_server(const wchar_t* pipe_name, const engine::Lexicon& lexicon,
                    engine::UserFrequencyStore* user_frequency,
                    const wchar_t* model_pipe_name) {
    return run_core_server(pipe_name, lexicon, user_frequency, model_pipe_name,
                           nullptr, nullptr);
}

int run_core_server(const wchar_t* pipe_name, const engine::Lexicon& lexicon,
                    engine::UserFrequencyStore* user_frequency) {
    return run_core_server(pipe_name, lexicon, user_frequency, nullptr);
}

int run_core_server(const wchar_t* pipe_name, const engine::Lexicon& lexicon) {
    return run_core_server(pipe_name, lexicon, nullptr);
}

int run_core_server(const wchar_t* pipe_name) {
    const engine::MemoryLexicon fallback({
        {{"ni", "hao"}, "你好", 1000},
        {{"ni", "hao"}, "你号", 50},
        {{"xian"}, "先", 800},
        {{"xian"}, "线", 700},
        {{"xi", "an"}, "西安", 900},
    });
    return run_core_server(pipe_name, fallback);
}

int run_model_server(const wchar_t* pipe_name, model::IModelBackend& backend) {
    bool running = true;
    bool ready_logged = false;
    CurrentUserPipeSecurity pipe_security;
    if (!pipe_security) return 2;
    while (running) {
        const HANDLE pipe = CreateNamedPipeW(
            pipe_name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1, protocol::kMaximumPayloadBytes + 4U, protocol::kMaximumPayloadBytes + 4U,
            5000, pipe_security.get());
        if (pipe == INVALID_HANDLE_VALUE) return 2;
        if (!ready_logged) {
            std::clog << R"({"process":"model_host","module":"startup","level":"info","event_id":"model_pipe_ready"})"
                      << '\n';
            ready_logged = true;
        }
        const BOOL connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (!connected) {
            CloseHandle(pipe);
            continue;
        }

        while (running) {
        const auto request_json = read_frame(pipe);
        if (request_json.empty()) break;
        const auto decoded = model::decode_model_message(request_json);
        diagnostics::CandidateTiming::instance().refresh();
        if (decoded.validation && decoded.message.type == model::ModelMessageType::rank_request)
            diagnostics::candidate_timing(decoded.message.request_id, "model", "begin");
        model::ModelMessage response;
        if (!decoded.validation) {
            response.type = model::ModelMessageType::error_response;
            response.status = model::ModelStatus::backend_error;
            response.diagnostic = decoded.validation.message;
        } else {
            response.request_id = decoded.message.request_id;
            if (decoded.message.type == model::ModelMessageType::shutdown_request) {
                response.type = model::ModelMessageType::acknowledgement;
                response.status = model::ModelStatus::success;
                running = false;
            } else if (decoded.message.type == model::ModelMessageType::rank_request) {
                if (!decoded.message.model_id.empty() &&
                    decoded.message.model_id != backend.id()) {
                    response.type = model::ModelMessageType::error_response;
                    response.status = model::ModelStatus::backend_error;
                    response.diagnostic = "model backend is unavailable";
                } else if (backend.id() == model::kStanzaBackendId && decoded.message.diagnostic == model::kStanzaDisabledHint) {
                    // The loaded worker remains warm for quick A/B toggles,
                    // but disabled IME requests never reach its parser.
                    response.type = model::ModelMessageType::rank_response;
                    response.status = model::ModelStatus::success;
                    response.model_id = backend.id();
                } else {
                    const auto rank_started = std::chrono::steady_clock::now();
                    model::ModelRequest request;
                    request.request_id = decoded.message.request_id;
                    request.model_id = decoded.message.model_id.empty()
                                           ? std::string(backend.id())
                                           : decoded.message.model_id;
                    request.input = decoded.message.input;
                    request.context = decoded.message.context;
                    request.candidates = decoded.message.candidates;
                    request.timeout = std::chrono::milliseconds(decoded.message.timeout_ms);
                    std::string_view hint = decoded.message.diagnostic;
                    if (backend.id() == model::kStanzaBackendId && hint.starts_with(model::kStanzaSameBoundaryMaskPrefix)) {
                        hint.remove_prefix(model::kStanzaSameBoundaryMaskPrefix.size());
                        // A malformed mask must not enable unrestricted analysis.
                        request.stanza_same_boundary_pairs = hint.size() == request.candidates.size() &&
                            !hint.empty() && hint.front() == '0' && hint.find_first_not_of("01") == hint.npos
                            ? std::string(hint) : std::string(request.candidates.size(), '0');
                    }
                    auto result = backend.rank(request, {});
                    const auto rank_us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - rank_started).count();
                    diagnostics::candidate_timing(decoded.message.request_id, "model", "ranked", {
                        {"duration_us", rank_us},
                        {"candidate_count", static_cast<std::int64_t>(request.candidates.size())},
                        {"status", static_cast<std::int64_t>(result.status)}});
                    std::clog
                        << R"({"process":"model_host","module":"ranking","level":"info","event_id":"candidates_ranked","request_id":)"
                        << decoded.message.request_id
                        << R"(,"candidate_count":)" << decoded.message.candidates.size()
                        << R"(,"rank_us":)" << rank_us
                        << R"(,"status":)" << static_cast<unsigned>(result.status)
                        << "}\n";
                    response.type = model::ModelMessageType::rank_response;
                    response.status = result.status;
                    if (backend.id() == model::kStanzaBackendId) response.model_id = backend.id();
                    response.candidates = std::move(result.candidates);
                    response.diagnostic = std::move(result.diagnostic);
                }
            } else {
                response.type = model::ModelMessageType::error_response;
                response.status = model::ModelStatus::backend_error;
                response.diagnostic = "unsupported model message type";
            }
        }
        const auto encoded = model::encode_model_message(response);
        if (!encoded.empty()) write_frame(pipe, encoded);
        FlushFileBuffers(pipe);
        diagnostics::CandidateTiming::instance().flush();
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    return 0;
}

}  // namespace owo::ipc
