#include "owo/model/stanza_backend.h"

#ifdef _WIN32
#include "stanza_tree.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <mutex>
#include <thread>

namespace owo::model {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using namespace stanza_detail;

struct Handle {
    HANDLE value{};
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (*this) CloseHandle(value); }
    explicit operator bool() const noexcept { return value && value != INVALID_HANDLE_VALUE; }
};

enum class Read { ready, timeout, cancelled, broken };
constexpr std::size_t pipe_bytes = 8192;

std::wstring quote(std::wstring_view value) {
    std::wstring result(1, L'"');
    std::size_t slashes = 0;
    for (const auto ch : value) {
        if (ch == L'\\') { ++slashes; continue; }
        result.append(ch == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        slashes = 0;
        result += ch;
    }
    result.append(2 * slashes, L'\\');
    return result + L'"';
}

class StanzaBackend final : public IModelBackend {
public:
    bool start(const std::filesystem::path& python, const std::filesystem::path& worker,
               const std::filesystem::path& models) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        Handle child_in, child_out;
        Handle null_log(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!null_log || !CreatePipe(&child_in.value, &input_.value, &sa, pipe_bytes) ||
            !CreatePipe(&output_.value, &child_out.value, &sa, pipe_bytes) ||
            !SetHandleInformation(input_.value, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(output_.value, HANDLE_FLAG_INHERIT, 0)) return false;

        job_.value = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job_ || !SetInformationJobObject(job_.value, JobObjectExtendedLimitInformation,
                                             &limits, sizeof(limits))) return false;

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = child_in.value;
        startup.StartupInfo.hStdOutput = child_out.value;
        startup.StartupInfo.hStdError = null_log.value;
        HANDLE inherit[]{child_in.value, child_out.value, null_log.value};
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) return false;
        std::vector<unsigned char> memory(bytes);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) return false;
        auto command = quote(python.native()) + L" -I -u " + quote(worker.native()) +
                       L" --models " + quote(models.native());
        PROCESS_INFORMATION info{};
        const bool launched = UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr) &&
            CreateProcessW(python.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW |
                         CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                         worker.parent_path().c_str(), &startup.StartupInfo, &info);
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (!launched) return false;
        process_.value = info.hProcess;
        Handle thread(info.hThread);
        if (!AssignProcessToJobObject(job_.value, process_.value) || ResumeThread(thread.value) == DWORD(-1)) {
            TerminateProcess(process_.value, 1);
            return false;
        }
        std::string hello;
        return read_line(hello, Clock::now() + 30s, {}) == Read::ready && hello == "OWOSYN1";
    }

    [[nodiscard]] std::string_view id() const noexcept override { return kStanzaBackendId; }

    ModelResult rank(const ModelRequest& request, std::stop_token stop) override {
        const auto deadline = Clock::now() + request.timeout;
        auto failure = [&](Read value) -> ModelResult {
            if (value == Read::cancelled) return {request.request_id, ModelStatus::cancelled, {}, "cancelled"};
            if (value == Read::timeout) return {request.request_id, ModelStatus::timeout, {}, "syntax budget exceeded"};
            return {request.request_id, ModelStatus::backend_error, {}, "invalid or unavailable syntax worker"};
        };
        if (stop.stop_requested()) return failure(Read::cancelled);
        if (request.timeout <= 0ms) return failure(Read::timeout);
        std::vector<std::size_t> slots;
        const auto length = request.candidates.empty() ? 0 : han_length(request.candidates.front());
        const auto& same_boundary = request.stanza_same_boundary_pairs;
        if (length >= 3 && !same_boundary.empty()) {
            if (same_boundary.size() == request.candidates.size())
                for (std::size_t i = 1; i < same_boundary.size() && slots.size() < max_candidates; ++i) {
                    if (same_boundary[i] != '1') continue;
                    const auto left = han_length(request.candidates[i - 1]);
                    const auto right = han_length(request.candidates[i]);
                    if (left != right || left < 3 || (left != length && left + 1 != length && left != length + 1)) continue;
                    const bool reuse_left = !slots.empty() && slots.back() == i - 1;
                    if (slots.size() + (reuse_left ? 1 : 2) > max_candidates) break;
                    if (!reuse_left) slots.push_back(i - 1);
                    slots.push_back(i);
                }
        } else if (length >= 3) {
            for (std::size_t i = 0; i < request.candidates.size() && slots.size() < max_candidates; ++i) {
                const auto other = han_length(request.candidates[i]);
                if (other >= 3 && (other == length || other + 1 == length || other == length + 1))
                    slots.push_back(i);
            }
        }
        if (slots.size() < 2) return {request.request_id, ModelStatus::success, request.candidates, {}};
        if (length == 3 && std::none_of(slots.begin(), slots.end(), [&](auto i) {
                return han_length(request.candidates[i]) != length;
            })) return {request.request_id, ModelStatus::success, request.candidates, {}};
        std::unique_lock lock(mutex_, std::defer_lock);
        while (!lock.try_lock_for(1ms)) {
            if (stop.stop_requested()) return failure(Read::cancelled);
            if (Clock::now() >= deadline) return failure(Read::timeout);
        }
        std::string reply;
        if (pending_) {
            // Do not confuse a late answer with the next request, or queue
            // fresh text behind a parser which has not finished yet.
            const auto result = read_line(reply, deadline, stop);
            if (result != Read::ready) return failure(result);
            pending_ = false;
        }
        if (stop.stop_requested()) return failure(Read::cancelled);
        if (Clock::now() >= deadline) return failure(Read::timeout);
        std::string line;
        for (const auto index : slots) {
            if (!line.empty()) line += '\t';
            line += hex(request.candidates[index]);
        }
        line += '\n'; // One in flight, far smaller than the empty input pipe.
        DWORD written{};
        if (!WriteFile(input_.value, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) ||
            written != line.size()) return failure(Read::broken);
        pending_ = true;
        const auto received = read_line(reply, deadline, stop);
        if (received != Read::ready) return failure(received);
        pending_ = false;
        const auto fields = split(reply, '\t');
        if (fields.size() != slots.size() + 1 || fields.front() != "OK") return failure(Read::broken);
        std::vector<std::pair<std::size_t, std::int64_t>> scores;
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const auto score = tree_score(fields[i + 1], request.candidates[slots[i]]);
            if (!score) return failure(Read::broken);
            scores.emplace_back(slots[i], *score);
        }
        // Only one adjacent promotion per result, with minimum typed-corpus
        // evidence. Unknown arcs are neutral; the base engine owns recall.
        constexpr std::int64_t promotion_margin = 160;
        auto ranked = request.candidates;
        for (std::size_t i = 1; i < scores.size(); ++i) {
            if (!same_boundary.empty() &&
                (slots[i] != slots[i - 1] + 1 || same_boundary[slots[i]] != '1')) continue;
            const auto left = han_length(request.candidates[slots[i - 1]]);
            const auto right = han_length(request.candidates[slots[i]]);
            const auto scale = static_cast<std::int64_t>((std::min)(left, right));
            const auto left_score = scores[i - 1].second * scale / static_cast<std::int64_t>(left);
            const auto right_score = scores[i].second * scale / static_cast<std::int64_t>(right);
            // More characters can provide more edges even without clearer
            // syntax. Compare evidence density on the shorter reading's scale.
            if (right_score < left_score + promotion_margin) continue;
            std::swap(ranked[slots[i]], ranked[slots[i - 1]]);
            break;
        }
        return {request.request_id, ModelStatus::success, std::move(ranked), {}};
    }

private:
    Read read_line(std::string& output, Clock::time_point deadline, std::stop_token stop) {
        for (;;) {
            if (stop.stop_requested()) return Read::cancelled;
            if (Clock::now() >= deadline) return Read::timeout;
            const auto end = received_.find('\n');
            if (end != std::string::npos) {
                if (end >= 16384) return Read::broken;
                output = received_.substr(0, end);
                received_.erase(0, end + 1);
                return Read::ready;
            }
            if (received_.size() >= 16384 || WaitForSingleObject(process_.value, 0) != WAIT_TIMEOUT)
                return Read::broken;
            DWORD available = 0;
            if (!PeekNamedPipe(output_.value, nullptr, 0, nullptr, &available, nullptr)) return Read::broken;
            if (available == 0) { std::this_thread::sleep_for(1ms); continue; }
            char buffer[4096];
            DWORD count{};
            if (!ReadFile(output_.value, buffer, (std::min)(available, static_cast<DWORD>(sizeof(buffer))),
                          &count, nullptr) || !count) return Read::broken;
            received_.append(buffer, count);
        }
    }
    Handle input_, output_, process_, job_;
    std::timed_mutex mutex_;
    std::string received_;
    bool pending_{};
};
} // namespace

StanzaBackendLoadResult load_stanza_backend(const std::filesystem::path& python,
        const std::filesystem::path& worker, const std::filesystem::path& models) {
    std::error_code error;
    if (!python.is_absolute() || !worker.is_absolute() || !models.is_absolute() ||
        !std::filesystem::is_regular_file(python, error) ||
        !std::filesystem::is_regular_file(worker, error) ||
        !std::filesystem::is_regular_file(models / "resources.json", error))
        return {{}, "Stanza requires explicitly trusted absolute Python, worker and local resource paths"};
    auto backend = std::make_unique<StanzaBackend>();
    if (!backend->start(python, worker, models)) return {{}, "Stanza worker failed to initialize offline"};
    return {std::move(backend), {}};
}
} // namespace owo::model
#else
owo::model::StanzaBackendLoadResult owo::model::load_stanza_backend(const std::filesystem::path&,
        const std::filesystem::path&, const std::filesystem::path&) {
    return {{}, "Stanza ModelHost adapter is supported on Windows only"};
}
#endif
