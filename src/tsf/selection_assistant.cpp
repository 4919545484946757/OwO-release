#include "selection_assistant.h"
#include "activation_trace.h"
#include "text_service.h"
#include "owo/config/config_paths.h"
#include "owo/ipc/named_pipe.h"
#include "owo/protocol/messages.h"
#include "owo/tsf/input_method_context.h"
#include "owo/tsf/language_context.h"
#include <algorithm>
#include <array>
#include <filesystem>
#include <functional>
#include <vector>

namespace owo::tsf {
namespace {
using Microsoft::WRL::ComPtr;
constexpr const wchar_t* labels[]{L"语言翻译", L"语言润色", L"代码纠错", L"内容生成"};
constexpr const char* operations[]{"translate", "polish", "code", "generate"};
class Session final : public ITfEditSession {
public:
    explicit Session(std::function<HRESULT(TfEditCookie)> fn) : fn_(std::move(fn)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER; *out = nullptr;
        if (id != IID_IUnknown && id != IID_ITfEditSession) return E_NOINTERFACE;
        *out = static_cast<ITfEditSession*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override { const auto refs = InterlockedDecrement(&refs_); if (!refs) delete this; return refs; }
    HRESULT STDMETHODCALLTYPE DoEditSession(TfEditCookie cookie) override { return fn_(cookie); }
private:
    LONG refs_{1}; std::function<HRESULT(TfEditCookie)> fn_;
};
bool edit(ITfContext* context, TfClientId client, bool write, std::function<HRESULT(TfEditCookie)> fn) {
    if (!context) return false;
    auto* session = new (std::nothrow) Session(std::move(fn));
    if (!session) return false;
    HRESULT result = E_FAIL;
    const auto hr = context->RequestEditSession(client, session, TF_ES_SYNC | (write ? TF_ES_READWRITE : TF_ES_READ), &result);
    session->Release();
    return SUCCEEDED(hr) && SUCCEEDED(result);
}
std::filesystem::path models_root() {
    wchar_t override_path[32768]{};
    const auto length = GetEnvironmentVariableW(L"OWO_CONFIG_PATH", override_path, 32768);
    const auto path = length != 0 && length < 32768 ? std::filesystem::path(override_path) : config::default_config_path();
    return path.parent_path().parent_path() / L"models";
}
bool gate(const wchar_t* name) {
    const auto path = models_root() / name;
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}
bool key_repeated(LPARAM flags) noexcept {
    return (static_cast<ULONG_PTR>(flags) & (1ULL << 30)) != 0;
}
bool unmodified_action(WPARAM key) noexcept {
    return (key == VK_SPACE || (key >= '1' && key <= '4') || (key >= VK_NUMPAD1 && key <= VK_NUMPAD4)) &&
        GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_MENU) >= 0 && GetKeyState(VK_SHIFT) >= 0 &&
        GetKeyState(VK_LWIN) >= 0 && GetKeyState(VK_RWIN) >= 0;
}
HWND focus() { GUITHREADINFO info{sizeof(info)}; return GetGUIThreadInfo(GetCurrentThreadId(), &info) ? info.hwndFocus : nullptr; }
struct Snapshot {
    ComPtr<ITfRange> range;
    std::wstring text, context;
    EditWindowIdentity window{};
    bool needs_trust{};
};
std::optional<Snapshot> capture(ITfContext* context, TfClientId client, bool with_context,
                               bool metadata_only = false, const EditWindowIdentity& trusted = {},
                               ITfRange* expected = nullptr, HWND game_surface = nullptr) {
    wchar_t executable[32768]{};
    GetModuleFileNameW(nullptr, executable, 32768);
    auto application = std::filesystem::path(executable).filename().wstring();
    std::transform(application.begin(), application.end(), application.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    for (const auto* blocked : {L"windowsterminal.exe", L"cmd.exe", L"powershell.exe", L"pwsh.exe", L"conhost.exe", L"wsl.exe"})
        if (application == blocked) return std::nullopt;
    Snapshot snapshot;
    const auto ok = edit(context, client, false, [&](TfEditCookie cookie) {
        const auto resolution = resolve_input_context(context, cookie, game_surface);
        if (!resolution.ordinary_input || resolution.game_typing_only) return E_ACCESSDENIED;
        snapshot.window = edit_window_identity(resolution);
        if (expected && snapshot.window != trusted) return E_ACCESSDENIED;
        snapshot.needs_trust = !advanced_edit_allowed(resolution, trusted);
        TF_SELECTION selected{}; ULONG count{};
        if (FAILED(context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selected, &count)) || count != 1 || !selected.range) return E_FAIL;
        snapshot.range.Attach(selected.range);
        if (selected.style.fInterimChar) return E_FAIL;
        BOOL empty = TRUE;
        if (FAILED(snapshot.range->IsEmpty(cookie, &empty)) || empty) return E_FAIL;
        if (expected) {
            LONG start{}, end{};
            if (FAILED(snapshot.range->CompareStart(cookie, expected, TF_ANCHOR_START, &start)) || start ||
                FAILED(snapshot.range->CompareEnd(cookie, expected, TF_ANCHOR_END, &end)) || end) return E_ABORT;
        }
        // Neither the key probe nor the trust prompt reads protected text.
        if (metadata_only || (snapshot.needs_trust && !expected)) return S_OK;
        if (snapshot.needs_trust) return E_ACCESSDENIED;
        wchar_t buffer[8193]{}; ULONG read{};
        if (FAILED(snapshot.range->GetText(cookie, 0, buffer, 8193, &read)) || read == 0 || read > 8192) return E_FAIL;
        snapshot.text.assign(buffer, read);
        if (snapshot.text.find(L'\0') != std::wstring::npos ||
            std::all_of(snapshot.text.begin(), snapshot.text.end(), [](wchar_t c) { return iswspace(c) != 0; })) return E_FAIL;
        if (with_context) {
            const auto nearby = [&](bool before) {
                ComPtr<ITfRange> range;
                if (FAILED(snapshot.range->Clone(&range))) return std::wstring{};
                range->Collapse(cookie, before ? TF_ANCHOR_START : TF_ANCHOR_END);
                LONG moved{};
                const auto hr = before ? range->ShiftStart(cookie, -1000, &moved, nullptr) : range->ShiftEnd(cookie, 1000, &moved, nullptr);
                wchar_t text[1000]{}; ULONG size{};
                if (FAILED(hr) || FAILED(range->GetText(cookie, 0, text, 1000, &size))) return std::wstring{};
                return std::wstring(text, size);
            };
            snapshot.context = nearby(true) + L"\n[选区]\n" + nearby(false);
        }
        return S_OK;
    });
    return ok ? std::optional<Snapshot>(std::move(snapshot)) : std::nullopt;
}
std::string encode_utf8(const std::wstring& text) {
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size < 0 || (!text.empty() && size == 0)) return {};
    std::string utf8(size, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), utf8.data(), size, nullptr, nullptr);
    return utf8;
}
std::string hex(const std::wstring& text) {
    const auto utf8 = encode_utf8(text);
    constexpr char digits[] = "0123456789ABCDEF";
    std::string output; output.reserve(utf8.size() * 2);
    for (const auto byte : utf8) { output += digits[static_cast<unsigned char>(byte) >> 4]; output += digits[byte & 15]; }
    return output;
}
std::wstring decode_utf8(std::string_view bytes) {
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (length <= 0 || length > 16384) return {};
    std::wstring output(length, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), output.data(), length);
    if (output.find(L'\0') != std::wstring::npos) return {};
    return output;
}
std::wstring unhex(std::string_view text) {
    if (text.size() % 2 != 0 || text.size() > 131072) return {};
    const auto digit = [](char c) { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'A' && c <= 'F') return c - 'A' + 10; if (c >= 'a' && c <= 'f') return c - 'a' + 10; return -1; };
    std::string bytes;
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int high = digit(text[i]), low = digit(text[i + 1]);
        if (high < 0 || low < 0) return {};
        bytes += static_cast<char>((high << 4) | low);
    }
    return decode_utf8(bytes);
}
std::filesystem::path host_path_for_module(const std::filesystem::path& module_path) {
    const auto directory = module_path.parent_path();
    auto root = directory.parent_path();
    const auto layout_name_is = [](const std::filesystem::path& path, const wchar_t* name) {
        return CompareStringOrdinal(path.filename().c_str(), -1, name, -1, TRUE) == CSTR_EQUAL;
    };
    // The x86 TIP is shipped one level deeper than the x64 TIP. Both must
    // launch the same installed settings executable, not a helper under bin.
    if (layout_name_is(directory, L"x86") && layout_name_is(root, L"bin"))
        root = root.parent_path();
    for (const auto& candidate : {root / L"settings" / L"OwO.Settings.exe",
                                  root / L"settings-publish" / L"win-x64" / L"OwO.Settings.exe"}) {
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate, error)) return candidate;
    }
    return {};
}

std::filesystem::path host_path() {
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&host_path), &module)) return {};
    wchar_t path[32768]{};
    const auto length = GetModuleFileNameW(module, path, 32768);
    if (length == 0 || length >= std::size(path)) return {};
    return host_path_for_module(path);
}
bool transfer(HANDLE pipe, void* buffer, DWORD count, bool write, std::stop_token stop) {
    DWORD offset{};
    const auto deadline = GetTickCount64() + 125000;
    while (offset < count && !stop.stop_requested()) {
        OVERLAPPED overlapped{}; overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!overlapped.hEvent) return false;
        DWORD actual{};
        const BOOL ok = write ? WriteFile(pipe, static_cast<char*>(buffer) + offset, count - offset, &actual, &overlapped)
                              : ReadFile(pipe, static_cast<char*>(buffer) + offset, count - offset, &actual, &overlapped);
        bool pending = !ok && GetLastError() == ERROR_IO_PENDING;
        bool success = ok != FALSE;
        if (pending) {
            while (!stop.stop_requested() && GetTickCount64() < deadline && WaitForSingleObject(overlapped.hEvent, 50) == WAIT_TIMEOUT) {}
            if (stop.stop_requested() || GetTickCount64() >= deadline) CancelIoEx(pipe, &overlapped);
            success = GetOverlappedResult(pipe, &overlapped, &actual, TRUE) != FALSE && !stop.stop_requested();
        }
        CloseHandle(overlapped.hEvent);
        if (!success || actual == 0) return false;
        offset += actual;
    }
    return offset == count && !stop.stop_requested();
}
std::pair<bool, std::wstring> request(const std::filesystem::path& exe, const std::string& payload,
                                     std::stop_token stop, bool shortlist_only = false) {
    GUID guid{}; if (FAILED(CoCreateGuid(&guid))) return {false, L"无法创建请求标识"};
    wchar_t id[40]{}; StringFromGUID2(guid, id, 40);
    std::wstring nonce; for (wchar_t c : std::wstring(id)) if (iswxdigit(c)) nonce += c;
    const auto name = L"OwO.TextAssistant." + nonce;
    auto command = L"\"" + exe.wstring() + L"\" --text-assistant-host " + name + L" --parent-pid " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW startup{sizeof(startup)}; PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, exe.parent_path().c_str(), &startup, &process)) {
        return {false, L"无法启动模型辅助进程，请更新设置中心"};
    }
    CloseHandle(process.hThread);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    const auto deadline = GetTickCount64() + (shortlist_only ? 3500 : 15000);
    const auto full_name = L"\\\\.\\pipe\\" + name;
    while (!stop.stop_requested() && GetTickCount64() < deadline && WaitForSingleObject(process.hProcess, 0) == WAIT_TIMEOUT) {
        pipe = CreateFileW(full_name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    bool ok = false; std::wstring text = L"模型辅助进程连接失败，原文未修改";
    if (pipe != INVALID_HANDLE_VALUE) {
        ULONG server{};
        if (GetNamedPipeServerProcessId(pipe, &server) && server == process.dwProcessId) {
            std::uint32_t size = static_cast<std::uint32_t>(payload.size());
            if (transfer(pipe, &size, 4, true, stop) && transfer(pipe, const_cast<char*>(payload.data()), size, true, stop) &&
                transfer(pipe, &size, 4, false, stop) && size <= 128 * 1024 && size != 0) {
                std::string response(size, '\0');
                if (transfer(pipe, response.data(), size, false, stop)) {
                    const auto split = response.find('\n', 9);
                    if (response.starts_with("OWOTEXT1\n") && split != std::string::npos && response.back() == '\n' &&
                        response.find('\n', split + 1) == response.size() - 1) {
                        text = unhex(std::string_view(response).substr(split + 1, response.size() - split - 2));
                        const auto status = response.substr(9, split - 9);
                        ok = status == "OK" && !text.empty();
                        if (status != "OK" && status != "ERROR") text.clear();
                    }
                }
            }
        }
        CloseHandle(pipe);
    }
    if (WaitForSingleObject(process.hProcess, 100) == WAIT_TIMEOUT) TerminateProcess(process.hProcess, 1);
    CloseHandle(process.hProcess);
    if (text.empty()) text = L"模型返回格式无效，原文未修改";
    return {ok, text};
}
std::string read_zero_candidate_mode() {
    const auto path = models_root() / L"zero-candidate.mode";
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    char data[48]{}; DWORD read{};
    const bool ok = GetFileInformationByHandle(file, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        ReadFile(file, data, sizeof(data), &read, nullptr);
    CloseHandle(file);
    if (!ok) return {};
    const std::string_view value(data, read);
    // Only the new TSF interprets lattice markers; old versions cannot use
    // them to send a composition to their text-generation helper.
    if (value == "lattice-eco") return "eco:";
    if (value == "lattice-performance") return "performance:";
    if (value == "lattice-pinyin") return "pinyin:";
    const auto delimiter = value.find(':');
    if (delimiter == value.npos) return {};
    const auto mode = value.substr(0, delimiter), approval = value.substr(delimiter + 1);
    if ((mode != "eco" && mode != "performance" && mode != "pinyin") || approval.size() != 32 ||
        !std::ranges::all_of(approval, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })) return {};
    return std::string(value);
}

std::pair<bool, std::wstring> request_zero_candidate(const std::string_view mode,
    const std::wstring& pinyin, const std::wstring& context, const bool correction,
    const std::uint64_t generation, std::stop_token stop) {
    if (stop.stop_requested()) return {};
    static std::atomic<std::uint32_t> sequence{0};
    protocol::Message request;
    request.type = protocol::MessageType::zero_candidate_request;
    request.request_id = (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) | ++sequence;
    request.context_generation = generation;
    request.input_scheme = "full_pinyin";
    request.text = encode_utf8(pinyin);
    request.input = mode.substr(0, mode.find(':'));
    request.context = encode_utf8(context);
    request.correction_enabled = correction;
    const auto receive = [&](const auto wait) -> std::optional<protocol::Message> {
        if (stop.stop_requested()) return std::nullopt;
        const auto exchanged = ipc::exchange(ipc::kCorePipeName, protocol::encode_message(request), wait);
        if (!exchanged.status) return std::nullopt;
        auto result = protocol::decode_message(exchanged.response);
        if (!result.validation || result.message.type != protocol::MessageType::zero_candidate_response ||
            result.message.request_id != request.request_id || result.message.context_generation != generation)
            return std::nullopt;
        return std::move(result.message);
    };
    const auto first = receive(std::chrono::milliseconds(180));
    if (!first || first->text.empty() || stop.stop_requested()) {
        activation_trace("ZERO_LATTICE_UNAVAILABLE");
        return {};
    }
    if (first->candidates.size() > 1) {
        const auto host = host_path();
        if (!host.empty() && !stop.stop_requested()) {
            // The helper accepts only a bounded lattice and replies with one
            // candidate. Validate it against the current composition again.
            std::string payload = "OWORANK1\n" + request.input + '\n' + hex(pinyin) + '\n' + hex(context) + '\n';
            for (const auto& row : first->candidates) {
                const auto decoded = decode_utf8(row);
                if (decoded.empty()) return {true, decode_utf8(first->text)};
                payload += hex(decoded) + '\n';
            }
            auto [ok, ranked] = ::owo::tsf::request(host, payload, stop, true);
            if (!stop.stop_requested() && ok &&
                std::ranges::find(first->candidates, encode_utf8(ranked)) != first->candidates.end()) {
                activation_trace("ZERO_QWEN_RERANKED");
                return {true, std::move(ranked)};
            }
        }
        if (!stop.stop_requested()) activation_trace("ZERO_QWEN_FALLBACK");
    }
    if (stop.stop_requested()) return {};
    return {true, decode_utf8(first->text)};
}
} // namespace

#ifdef OWO_TSF_TEST_ACCESS
std::filesystem::path test_selection_host_path(const std::filesystem::path& module_path) {
    return host_path_for_module(module_path);
}

std::pair<bool, std::wstring> test_selection_worker(const wchar_t* executable) {
    return request(executable, "OWOTEXT1\ntranslate\n68656C6C6F\n\n46697874757265\n", {});
}
#endif

bool ZeroCandidate::eligible() const noexcept {
    const auto& input = owner_.input_buffer_;
    if (!owner_.foreground_focus_ || !owner_.chinese_mode_ || owner_.shortcut_config_.input_scheme != "full_pinyin" ||
        owner_.is_agent_mode() || owner_.selection_assistant_.active() || owner_.agent_trust_pending_ ||
        owner_.unicode_palette_visible_ || owner_.alt_code_preview_active_ || input.size() < 2 || input.size() > 96)
        return false;
    unsigned letters = 0;
    const bool apostrophe_is_separator = owner_.apostrophe_is_separator();
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto c = input[i];
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z')) ++letters;
        else if (c != L'\'' || (!apostrophe_is_separator &&
            !std::binary_search(owner_.manual_breaks_.begin(), owner_.manual_breaks_.end(), i))) return false;
    }
    return letters >= 2;
}

bool ZeroCandidate::refresh_mode(bool force) {
    const auto now = GetTickCount64();
    if (!force && now < next_mode_check_) return false;
    next_mode_check_ = now + 600;
    auto mode = read_zero_candidate_mode();
    if (mode_ == mode) return false;
    mode_ = std::move(mode);
    return true;
}

bool ZeroCandidate::read_position(bool first, std::wstring* surroundings) {
    if (!context_ || !owner_.plugin_context_is_current(context_.Get())) return false;
    return edit(context_.Get(), owner_.client_id_, false, [&](TfEditCookie cookie) {
        const auto resolution = resolve_input_context(context_.Get(), cookie);
        if (resolution.safety != InputMethodContextSafety::allowed || !resolution.focus || !resolution.view) return E_ACCESSDENIED;
        auto identity = edit_window_identity(resolution);
        if (!first && identity != window_) return E_ABORT;
        ComPtr<ITfRange> composition;
        if (owner_.inline_preedit_ && owner_.inline_preedit_->owns_range(context_.Get())) {
            if (!owner_.inline_preedit_->range_for_context(context_.Get(), cookie, &composition)) return E_ABORT;
        } else {
            TF_SELECTION selection{}; ULONG count{}; BOOL empty{};
            const auto result = context_->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &count);
            composition.Attach(selection.range);
            if (FAILED(result) || count != 1 || !composition || selection.style.fInterimChar ||
                FAILED(composition->IsEmpty(cookie, &empty)) || !empty) return E_ABORT;
        }
        ComPtr<ITfRange> start;
        if (FAILED(composition->Clone(&start)) || FAILED(start->Collapse(cookie, TF_ANCHOR_START))) return E_FAIL;
        if (first) {
            (void)start->SetGravity(cookie, TF_GRAVITY_BACKWARD, TF_GRAVITY_BACKWARD);
            anchor_ = start;
            window_ = identity;
        } else {
            LONG compare{};
            if (!anchor_ || FAILED(start->CompareStart(cookie, anchor_.Get(), TF_ANCHOR_START, &compare)) || compare) return E_ABORT;
        }
        if (!surroundings) return S_OK;
        const auto preceding = [&](const LONG limit) {
            ComPtr<ITfRange> range;
            LONG moved{}; ULONG count{}; wchar_t buffer[256]{};
            if (FAILED(start->Clone(&range)) || FAILED(range->ShiftStart(cookie, -limit, &moved, nullptr)) ||
                FAILED(range->GetText(cookie, 0, buffer, static_cast<ULONG>(limit * 2), &count)) ||
                count > static_cast<ULONG>(limit * 2)) return std::wstring{};
            std::wstring result(buffer, count);
            if (result.find(L'\0') != std::wstring::npos) return std::wstring{};
            std::erase_if(result, [](wchar_t c) { return c < L' ' && c != L'\n' && c != L'\r' && c != L'\t'; });
            engine::redact_ranking_numbers(result);
            append_bounded_language_context(result, {}, static_cast<std::size_t>(limit));
            if (!result.empty() && result.front() >= 0xdc00 && result.front() <= 0xdfff) result.erase(result.begin());
            if (!result.empty() && result.back() >= 0xd800 && result.back() <= 0xdbff) result.pop_back();
            return result;
        };
        // The loaded sequence model consumes the text before the insertion
        // point. Do not include unrelated text to the right or window identity.
        *surroundings = preceding(128);
        return S_OK;
    });
}

void ZeroCandidate::observe() {
    if (!owner_.message_window_) return;
    if (refresh_mode()) invalidate();
    if (!eligible() || mode_.empty()) { invalidate(); return; }
    if (input_ == owner_.input_buffer_ && composition_generation_ == owner_.context_generation_) return;
    cancel();
    ComPtr<ITfDocumentMgr> document;
    if (!owner_.thread_manager_ || FAILED(owner_.thread_manager_->GetFocus(&document)) || !document ||
        FAILED(document->GetTop(&context_)) || !context_ || !read_position(true)) { cancel(); return; }
    wchar_t executable[32768]{};
    const auto length = GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable));
    if (!length || length >= ARRAYSIZE(executable)) { cancel(); return; }
    application_ = std::filesystem::path(executable).filename().wstring();
    std::transform(application_.begin(), application_.end(), application_.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    for (const auto* blocked : {L"windowsterminal.exe", L"cmd.exe", L"powershell.exe", L"pwsh.exe", L"conhost.exe", L"wsl.exe"})
        if (application_ == blocked) { cancel(); return; }
    input_ = owner_.input_buffer_;
    composition_generation_ = owner_.context_generation_;
    deadline_ = (std::max)(next_request_, GetTickCount64() + (mode_.starts_with("performance:") ? 420 : 750));
    if (!SetTimer(owner_.message_window_, kZeroCandidateTimer, 90, nullptr)) cancel();
}

void ZeroCandidate::poll() {
    if (refresh_mode() || !eligible() || input_ != owner_.input_buffer_ || composition_generation_ != owner_.context_generation_ || mode_.empty() ||
        !context_ || !owner_.plugin_context_is_current(context_.Get())) { invalidate(); return; }
    const auto now = GetTickCount64();
    if (!text_.empty()) {
        if (now >= hide_at_ || !read_position(false)) invalidate();
        return;
    }
    if (worker_.joinable()) {
        if (!job_->finished.load(std::memory_order_acquire)) return;
        worker_.join();
        auto result = std::exchange(job_, {});
        if (result->generation == generation_ && result->succeeded && !result->result.empty()) {
            if (refresh_mode(true) || !read_position(false)) {
                activation_trace("ZERO_RESULT_POSITION_CHANGED");
                invalidate(); return;
            }
            text_ = std::move(result->result);
            hide_at_ = now + 20000;
            SetTimer(owner_.message_window_, kZeroCandidateTimer, 250, nullptr);
            owner_.update_candidate_window();
            activation_trace("ZERO_CANDIDATE_PRESENTED");
            return;
        }
    }
    if (submitted_) { KillTimer(owner_.message_window_, kZeroCandidateTimer); return; }
    if (now < deadline_) return;
    if (refresh_mode(true) || !owner_.candidate_window_ || !IsWindowVisible(owner_.candidate_window_)) {
        invalidate(); return;
    }
    const auto performance = mode_.starts_with("performance:");
    std::wstring surroundings;
    if (!read_position(false, performance ? &surroundings : nullptr)) { invalidate(); return; }
    if (mode_.starts_with("eco:")) {
        surroundings = owner_.recent_language_context_;
        append_ranking_language_context(surroundings, owner_.staged_text());
        append_bounded_language_context(surroundings, {}, 16);
    }
    submitted_ = true;
    activation_trace("ZERO_CANDIDATE_REQUESTED");
    next_request_ = now + 650;
    auto job = job_ = std::make_shared<Job>();
    job->generation = generation_;
    try {
        worker_ = std::jthread([job, policy = mode_, pinyin = input_, surroundings = std::move(surroundings),
                correction = owner_.correction_enabled_, generation = composition_generation_](std::stop_token stop) {
            try {
                auto [ok, result] = request_zero_candidate(policy, pinyin, surroundings, correction, generation, stop);
                job->succeeded = ok && !stop.stop_requested() && !result.empty() && result.size() <= 48;
                if (job->succeeded) job->result = std::move(result);
            } catch (...) { /* A failed model does not disturb normal candidates. */ }
            job->finished.store(true, std::memory_order_release);
        });
    } catch (...) { job_.reset(); }
}

void ZeroCandidate::cancel() noexcept {
    if (input_.empty() && !context_) return;
    ++generation_;
    worker_.request_stop();
    if (owner_.message_window_) KillTimer(owner_.message_window_, kZeroCandidateTimer);
    input_.clear(); text_.clear(); application_.clear(); anchor_.Reset(); context_.Reset();
    window_ = {}; submitted_ = false; hide_at_ = 0;
}

void ZeroCandidate::invalidate() {
    const bool was_visible = !text_.empty();
    cancel();
    if (was_visible) owner_.update_candidate_window();
}

std::wstring_view ZeroCandidate::text() const noexcept {
    return !text_.empty() && eligible() && input_ == owner_.input_buffer_ &&
        composition_generation_ == owner_.context_generation_ && GetTickCount64() < hide_at_
        ? std::wstring_view(text_) : std::wstring_view{};
}

bool ZeroCandidate::handles(WPARAM key) const noexcept {
    return key == static_cast<WPARAM>(owner_.shortcut_config_.candidate_selection_numpad ? VK_NUMPAD0 : '0') &&
        GetKeyState(VK_SHIFT) >= 0 && GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_MENU) >= 0 &&
        GetKeyState(VK_LWIN) >= 0 && GetKeyState(VK_RWIN) >= 0 && !text().empty() &&
        owner_.candidate_window_ && IsWindowVisible(owner_.candidate_window_);
}

HRESULT ZeroCandidate::choose(ITfContext* expected) {
    if (refresh_mode(true) || text().empty() || (expected && expected != context_.Get()) || !read_position(false)) {
        invalidate(); return S_FALSE;
    }
    auto context = context_;
    auto undo_input = owner_.collect_candidate_undo_input();
    std::optional<CandidateUndoEvidence> undo;
    auto output = owner_.staged_text() + text_;
    const auto status = owner_.commit_text(context.Get(), std::move(output), nullptr, undo_input ? &undo : nullptr);
    if (SUCCEEDED(status)) {
        owner_.clear_composition();
        owner_.remember_candidate_undo(context.Get(), std::move(undo_input), std::move(undo));
    }
    return status;
}

SelectionAssistant::~SelectionAssistant() { cancel(); }
bool SelectionAssistant::matches_trigger(WPARAM key) const {
    const auto& bindings = service_.shortcut_config_.selection_assistant_shortcuts;
    if (key != 'V' && bindings.size() == 1 && bindings.front() == "V") return false;
    return GetKeyState(VK_LWIN) >= 0 && GetKeyState(VK_RWIN) >= 0 &&
        service_.shortcut_matches(bindings, key);
}
bool SelectionAssistant::test(ITfContext* context, WPARAM key, LPARAM flags) {
    if (active_) return key == VK_ESCAPE || (key == trigger_key_ && key_repeated(flags)) ||
        unmodified_action(key) || matches_trigger(key);
    return !key_repeated(flags) && matches_trigger(key) && !service_.has_composition() &&
        focus() && gate(L"selection-assistant.enabled") &&
        service_.plugin_context_is_current(context) &&
        capture(context, service_.client_id_, false, true, {}, nullptr, service_.game_typing_surface()).has_value();
}
bool SelectionAssistant::key(ITfContext* context, WPARAM key, LPARAM flags) {
    if (active_) {
        if (!test(context, key, flags)) { service_.clear_composition(); return false; }
        if (key == trigger_key_ && key_repeated(flags)) return true;
        if (key == VK_ESCAPE) { service_.clear_composition(); return true; }
        if (key_repeated(flags)) return true; // Trust and actions need distinct presses.
        if (unmodified_action(key)) {
            if (awaiting_trust_ && key == VK_SPACE) return true; // Never accept by default.
            const auto index = key == VK_SPACE ? 0U : key >= VK_NUMPAD1 ? key - VK_NUMPAD1 : key - '1';
            choose(index);
        }
        return true; // Pressing a non-action binding again leaves the menu open.
    }
    if (key_repeated(flags) || !matches_trigger(key) || service_.has_composition() || !gate(L"selection-assistant.enabled") ||
        !service_.plugin_context_is_current(context)) return false;
    const auto selected_focus = focus();
    if (!selected_focus) return false;
    auto selected = capture(context, service_.client_id_, gate(L"context.enabled"), false, {}, nullptr,
                            service_.game_typing_surface());
    if (!selected || focus() != selected_focus) return false;
    service_.clear_composition(); // Invalidate any late ordinary-candidate update.
    context_ = context; range_ = selected->range; selection_ = std::move(selected->text); surrounding_ = std::move(selected->context);
    focus_ = selected_focus; trigger_key_ = key;
    awaiting_trust_ = selected->needs_trust;
    if (awaiting_trust_) trust_window_ = selected->window;
    wchar_t executable[32768]{};
    GetModuleFileNameW(nullptr, executable, 32768); application_ = std::filesystem::path(executable).filename().wstring();
    active_ = true; busy_ = false; failed_ = false;
    service_.update_candidate_anchor(context);
    SetTimer(service_.message_window_, kSelectionAssistantTimer, 75, nullptr);
    show(); return true;
}
void SelectionAssistant::show() {
    service_.candidates_ = awaiting_trust_ ? std::vector<std::wstring>{L"仅本次信任", L"取消"}
        : busy_ ? std::vector<std::wstring>{L"正在请求模型 · Esc 取消"}
        : failed_ ? std::vector<std::wstring>{L"重试", L"取消"} : std::vector<std::wstring>(std::begin(labels), std::end(labels));
    service_.candidate_consumed_.assign(service_.candidates_.size(), 0);
    service_.candidate_groups_.clear(); service_.candidate_page_ = 0; service_.has_more_candidates_ = false;
    service_.candidate_request_pending_ = false; service_.candidates_expanded_ = false;
    service_.update_candidate_window();
}
std::wstring SelectionAssistant::header() const {
    if (awaiting_trust_) return L"v：无法验证当前窗口。信任后允许读取选区并发送给所选模型？";
    return failed_ ? error_ : busy_ ? L"v模式原文保留中" : L"v模式：选择功能";
}
void SelectionAssistant::confirm_window() {
    if (!service_.plugin_context_is_current(context_.Get()) || focus() != focus_ ||
        !gate(L"selection-assistant.enabled")) { service_.clear_composition(); return; }
    auto selected = capture(context_.Get(), service_.client_id_, gate(L"context.enabled"),
                            false, trust_window_, range_.Get(), service_.game_typing_surface());
    if (!selected) { service_.clear_composition(); return; }
    range_ = selected->range;
    selection_ = std::move(selected->text);
    surrounding_ = std::move(selected->context);
    awaiting_trust_ = false;
    // Trust opens the menu only. The user must separately select an operation.
    show();
}
void SelectionAssistant::choose(std::size_t index) {
    if (!active_ || busy_) return;
    if (awaiting_trust_) {
        if (index == 0) confirm_window();
        else if (index == 1) service_.clear_composition();
        return;
    }
    if (failed_) { if (index == 0) start(operation_); else if (index == 1) service_.clear_composition(); }
    else if (index < 4) start(index);
}
bool SelectionAssistant::unchanged(bool write, const std::wstring& replacement) {
    if (!active_ || !context_ || !range_ || !focus_ || focus() != focus_ ||
        !service_.plugin_context_is_current(context_.Get())) return false;
    DWORD process{}; const auto foreground = edit_foreground_window();
    if (foreground && (GetWindowThreadProcessId(foreground, &process), process != GetCurrentProcessId())) return false;
    return edit(context_.Get(), service_.client_id_, write, [&](TfEditCookie cookie) {
        const auto resolution = resolve_input_context(context_.Get(), cookie);
        if ((trust_window_.focus && trust_window_ != edit_window_identity(resolution)) ||
            !advanced_edit_allowed(resolution, trust_window_)) return E_ACCESSDENIED;
        TF_SELECTION selected{}; ULONG count{};
        if (FAILED(context_->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selected, &count)) || count != 1 || !selected.range) return E_FAIL;
        ComPtr<ITfRange> current; current.Attach(selected.range); LONG start{}, end{};
        if (FAILED(current->CompareStart(cookie, range_.Get(), TF_ANCHOR_START, &start)) || start != 0 ||
            FAILED(current->CompareEnd(cookie, range_.Get(), TF_ANCHOR_END, &end)) || end != 0) return E_FAIL;
        wchar_t buffer[8193]{}; ULONG read{};
        if (FAILED(current->GetText(cookie, 0, buffer, 8193, &read)) || std::wstring_view(buffer, read) != selection_) return E_FAIL;
        if (!write) return S_OK;
        const auto hr = current->SetText(cookie, 0, replacement.data(), static_cast<LONG>(replacement.size()));
        if (FAILED(hr)) return hr;
        current->Collapse(cookie, TF_ANCHOR_END);
        selected.range = current.Get(); selected.style.ase = TF_AE_NONE; selected.style.fInterimChar = FALSE;
        // Replacement already succeeded: do not retry it if caret placement fails.
        (void)context_->SetSelection(cookie, 1, &selected);
        return S_OK;
    });
}
void SelectionAssistant::start(std::size_t index) {
    if (!unchanged(false) || !gate(L"selection-assistant.enabled")) { service_.clear_composition(); return; }
    operation_ = index;
    const auto exe = host_path();
    if (exe.empty()) { failed_ = true; error_ = L"找不到模型助手，请检查设置中心是否完整安装；原文未修改"; show(); return; }
    failed_ = false; busy_ = true;
    const auto payload = std::string("OWOTEXT1\n") + operations[index] + '\n' + hex(selection_) + '\n' + hex(surrounding_) + '\n' + hex(application_) + '\n';
    if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
    { std::lock_guard lock(mutex_); result_.reset(); }
    try { worker_ = std::jthread([this, exe, payload](std::stop_token stop) {
        try {
            auto [ok, text] = request(exe, payload, stop);
            if (!stop.stop_requested()) { std::lock_guard lock(mutex_); result_ = Result{ok, std::move(text)}; }
        } catch (...) {
            if (!stop.stop_requested()) { std::lock_guard lock(mutex_); result_ = Result{false, L"模型请求失败，原文未修改"}; }
        }
    }); } catch (...) { busy_ = false; failed_ = true; error_ = L"无法启动请求线程，原文未修改"; }
    show();
}
void SelectionAssistant::poll() {
    if (!active_) return;
    if (!unchanged(false)) { service_.clear_composition(); return; }
    std::optional<Result> value;
    { std::lock_guard lock(mutex_); value = std::move(result_); result_.reset(); }
    if (!value) return;
    busy_ = false;
    if (value->ok) {
        if (gate(L"selection-assistant.enabled") && unchanged(true, value->text)) service_.clear_composition();
        else { failed_ = true; error_ = L"选区或权限已变化，未替换原文"; show(); }
    } else { failed_ = true; error_ = std::move(value->text); show(); }
}
void SelectionAssistant::cancel() {
    active_ = false; busy_ = false; failed_ = false;
    trigger_key_ = 0;
    if (service_.message_window_) KillTimer(service_.message_window_, kSelectionAssistantTimer);
    if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
    { std::lock_guard lock(mutex_); result_.reset(); }
    context_.Reset(); range_.Reset(); selection_.clear(); surrounding_.clear(); application_.clear(); error_.clear(); focus_ = nullptr;
    awaiting_trust_ = false; trust_window_ = {};
}
} // namespace owo::tsf
