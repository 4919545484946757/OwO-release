#include "activation_trace.h"
#include "game_sdl_text.h"
#include "owo/tsf/scheme_commit.h"
#include "text_service.h"
#include "owo/tsf/input_method_context.h"
#include "owo/tsf/candidate_ui_element.h"
#include "owo/tsf/candidate_window_order.h"
#include <functional>
#include <fstream>
#include "owo/tsf/language_context.h"
#include "numeric_caret_context.h"
#include "owo/tsf/learning_anchor.h"

#include "owo/tsf/pinyin_cursor.h"
#include "owo/tsf/unicode_palette_scroll.h"

#include "owo/config/config_paths.h"
#include "owo/config/input_scheme_order.h"
#include "owo/config/scheme_shortcuts.h"
#include "owo/diagnostics/candidate_timing.h"
#include "owo/agent/agent_protocol.h"
#include "owo/ipc/named_pipe.h"
#include "owo/protocol/messages.h"
#include "owo/plugin/plugin_store.h"
#include "owo/plugin/plugin_authorization_store.h"

#include <d2d1.h>
#include <d2d1helper.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <ctfutb.h>
#include <ctffunc.h>
#include <olectl.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <chrono>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace owo::tsf {
namespace {
LONG object_count = 0;
LONG lock_count = 0;
std::atomic<unsigned> retired_commit_feedback{};
struct RetiredCommitFeedback {
    std::unique_ptr<ipc::InputMethodAsyncClient> client;
    std::future<ipc::InputMethodClientResult> result;
    HMODULE module{};
};
DWORD WINAPI drain_retired_commit(void* raw) {
    HMODULE module{};
    {
        std::unique_ptr<RetiredCommitFeedback> state(static_cast<RetiredCommitFeedback*>(raw));
        module=state->module;bool confirmed=false;
        try {if(state->result.wait_for(std::chrono::seconds(2))==std::future_status::ready){auto value=state->result.get();confirmed=value.status && value.response && value.response->status==engine::InputMethodStatus::success;}}catch(...){}
        if(!confirmed)OutputDebugStringW(L"OwO: retired commit acknowledgement unavailable; text will not be replayed.\n");
        state->client.reset();retired_commit_feedback.fetch_sub(1);decrement_server_lock();
    } // Destroy every C++ capture while the real module reference is still held.
    FreeLibraryAndExitThread(module,0);
}
// Only captured transactions cross this boundary; never COM/context pointers.
void retire_commit_feedback(std::unique_ptr<ipc::InputMethodAsyncClient> client,
                            std::future<ipc::InputMethodClientResult> result) noexcept {
    if(retired_commit_feedback.fetch_add(1)>=4) {
        retired_commit_feedback.fetch_sub(1);OutputDebugStringW(L"OwO: bounded commit feedback retirement limit reached.\n");return;
    }
    HMODULE module{};
    if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
         reinterpret_cast<LPCWSTR>(&retired_commit_feedback),&module)) {retired_commit_feedback.fetch_sub(1);return;}
    increment_server_lock();
    try {
        auto state=std::make_unique<RetiredCommitFeedback>(RetiredCommitFeedback{std::move(client),std::move(result),module});
        HANDLE thread=CreateThread(nullptr,0,drain_retired_commit,state.get(),0,nullptr);
        if(thread){(void)state.release();CloseHandle(thread);return;}
    }catch(...){}
    retired_commit_feedback.fetch_sub(1);decrement_server_lock();FreeLibrary(module);
}
constexpr wchar_t kMessageClass[] = L"OwO.P1.MessageWindow";
constexpr wchar_t kCandidateShadowClass[] = L"OwO.P1.CandidateShadowWindow";
constexpr wchar_t kCandidateClass[] = L"OwO.P1.CandidateWindow";
constexpr wchar_t kSchemePickerClass[] = L"OwO.SchemePickerWindow";
constexpr wchar_t kCandidateThemeChangedMessageName[] = L"OwO.CandidateTheme.Refresh.v1";
constexpr UINT kCandidateReady = WM_APP + 1;
constexpr UINT kLanguageShortcutPressed = WM_APP + 2;
constexpr WPARAM kSchemePickerGesture = 1;
constexpr WPARAM kSchemeEarlyGesture = 2;
constexpr UINT kAltCodeDigitPressed = WM_APP + 3;
constexpr UINT kAltCodeFinished = WM_APP + 4;
constexpr UINT kAgentReady = WM_APP + 5;
constexpr UINT_PTR kPluginInputTimer = 0x4f57;
constexpr UINT_PTR kCandidateWindowOrderTimer = 0x4f58;
constexpr UINT_PTR kCandidateUndoTimer = 0x4f59;
constexpr UINT kCandidateUndoLifetimeMs = 10'000;
constexpr UINT kCandidateUndoProbeMs = 20;
constexpr UINT kCandidateUndoWaitMs = 800;
constexpr UINT_PTR kSchemePickerTimer = 0x4f5a;
constexpr UINT_PTR kGameSceneNoticeTimer = 0x4f61;
constexpr UINT_PTR kCandidatePositionTimer = 0x4f5b;
constexpr UINT_PTR kPinyinCursorHoldTimer = 0x4f5c;
constexpr UINT kPinyinCursorHoldPollMs = 15;
constexpr UINT kCandidatePlacementChanged = WM_APP + 10;
constexpr UINT kCandidatePlacementReflow = WM_APP + 11;
constexpr UINT kFocusedEditPrefetch = WM_APP + 12;
constexpr UINT kGameSceneGesture = WM_APP + 13;
constexpr UINT_PTR kGameForegroundTimer = 0x4f60;
constexpr ULONGLONG kCandidateAnchorGraceMs = 280;
constexpr UINT kPluginCommitReady = WM_APP + 6;
constexpr UINT kInlinePreeditChanged = WM_APP + 7;
constexpr UINT kSchemePickerRelease = WM_APP + 8;
constexpr UINT kSchemePickerCancel = WM_APP + 9;
constexpr float kCandidateWindowMinWidthDip = 240.0F;
constexpr float kCandidateWindowMaxWidthDip = 1400.0F;
constexpr float kHeaderHeightDip = 40.0F;
constexpr float kCandidateItemHeightDip = 32.0F;
constexpr float kCandidateTextLineHeightDip = 20.0F;
constexpr float kCandidateRowGapDip = 6.0F;
constexpr float kHorizontalPaddingDip = 14.0F;
constexpr float kCandidateGapDip = 6.0F;
constexpr float kCandidateGroupGapDip = 18.0F;
constexpr float kCandidatePillBaseWidthDip = 45.0F;
constexpr float kButtonWidthDip = 30.0F;
constexpr float kExpandButtonWidthDip = 52.0F;
constexpr float kControlGapDip = 6.0F;
constexpr float kCandidateControlGapDip = 10.0F;
constexpr float kCandidateCornerRadiusDip = 10.0F;
constexpr float kPreviewContainerInsetDip = 8.0F;
constexpr float kPreviewContainerGapDip = 8.0F;
constexpr float kPreviewContainerVerticalPaddingDip = 8.0F;
constexpr float kUnicodeEntryWidthDip = 30.0F;
constexpr float kUnicodeCategoryHeightDip = 30.0F;
constexpr float kUnicodeCellSizeDip = 42.0F;
constexpr std::size_t kUnicodeItemsPerRow = 12;
constexpr std::size_t kUnicodeVisibleRows = 6;
constexpr std::size_t kExpandedVisibleRows = 5;
constexpr std::size_t kMaximumPinyinInputLength = 256;
constexpr ULONGLONG kShortcutConfigRefreshIntervalMs = 500;
constexpr auto kCandidateRequestBaseTimeout = std::chrono::milliseconds(900);
constexpr auto kCandidateRequestMaximumTimeout = std::chrono::milliseconds(2500);
constexpr auto kCandidateRefinementDebounce = std::chrono::milliseconds(4);
constexpr auto kFeedbackRequestTimeout = std::chrono::milliseconds(100);
thread_local TextService* keyboard_hook_service = nullptr;

std::string utf8_from_wide(std::wstring_view input);
bool same_context(ITfContext* a, ITfContext* b);

plugin::InstalledPluginVersionResult usable_scheme_plugin(std::string_view id) {
    if (!config::is_plugin_input_scheme(id)) return {};
    const auto data = config::local_data_root();
    if (data.empty()) return {};
    const auto owner = id.substr(7, id.find('/') - 7);
    auto active = plugin::query_active_plugin_version(data / L"plugins", owner);
    if (!active.ok || active.manifest.runtime != "process") return {};
    const auto grant = plugin::load_plugin_authorization(data / L"plugins", owner, active.manifest.version);
    if (!grant.ok || !plugin::is_plugin_permission_granted(grant.value, active.manifest,
        active.inventory_sha256, active.publisher_certificate_sha256, "input.scheme")) return {};
    return active;
}

std::wstring_view builtin_scheme_glyph(std::string_view id) {
    if (id == "full_pinyin") return L"中";
    if (id == "english") return L"键";
    if (id == "exact_code") return L"码";
    return L"◇";
}

std::wstring compact_feedback_input(const std::wstring_view input) {
    std::wstring result;
    result.reserve(input.size());
    std::copy_if(input.begin(), input.end(), std::back_inserter(result),
                 [](const wchar_t value) { return value != L'\''; });
    return result;
}

std::string new_agent_session_id() {
    GUID value{};
    if (FAILED(CoCreateGuid(&value))) return {};
    constexpr char digits[] = "0123456789abcdef";
    const auto* bytes = reinterpret_cast<const unsigned char*>(&value);
    std::string result;
    result.reserve(sizeof(value) * 2);
    for (std::size_t index = 0; index < sizeof(value); ++index) {
        result.push_back(digits[bytes[index] >> 4]);
        result.push_back(digits[bytes[index] & 15]);
    }
    return result;
}

std::wstring agent_status_label(const agent::Status status) {
    switch (status) {
    case agent::Status::connecting: return L"连接中";
    case agent::Status::agent_mode: return L"Agent 模式";
    case agent::Status::submitting: return L"发送中";
    case agent::Status::thinking: return L"思考中";
    case agent::Status::waiting_for_user: return L"等待输入";
    case agent::Status::executing: return L"执行中";
    case agent::Status::waiting_for_confirmation: return L"等待确认";
    case agent::Status::cancelling: return L"取消中";
    case agent::Status::cancelled: return L"已取消";
    case agent::Status::completed: return L"已完成";
    case agent::Status::disconnected: return L"未连接";
    case agent::Status::timeout: return L"超时";
    case agent::Status::error: return L"错误";
    }
    return L"错误";
}

agent::ApplicationContext current_agent_application(const std::string_view context_id) {
    agent::ApplicationContext result;
    result.context_id.assign(context_id);
    HWND window = GetForegroundWindow();
    if (window == nullptr) return result;
    DWORD process_id = 0;
    const DWORD thread_id = GetWindowThreadProcessId(window, &process_id);
    result.process_id = process_id;
    result.thread_id = thread_id;
    wchar_t class_name[129]{};
    const int class_length = GetClassNameW(window, class_name,
                                           static_cast<int>(std::size(class_name)));
    if (class_length > 0)
        result.window_class = utf8_from_wide(
            std::wstring_view(class_name, static_cast<std::size_t>(class_length)));
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (process != nullptr) {
        wchar_t path[32768]{};
        DWORD size = static_cast<DWORD>(std::size(path));
        if (QueryFullProcessImageNameW(process, 0, path, &size) && size != 0)
            result.executable = utf8_from_wide(
                std::filesystem::path(std::wstring_view(path, size)).filename().wstring());
        CloseHandle(process);
    }
    GUITHREADINFO gui{sizeof(gui)};
    if (thread_id != 0 && GetGUIThreadInfo(thread_id, &gui) && gui.hwndFocus != nullptr) {
        wchar_t focus_class[129]{};
        const int focus_length = GetClassNameW(
            gui.hwndFocus, focus_class, static_cast<int>(std::size(focus_class)));
        if (focus_length > 0)
            result.focus_window_class = utf8_from_wide(
                std::wstring_view(focus_class, static_cast<std::size_t>(focus_length)));
        const auto style = static_cast<DWORD>(GetWindowLongPtrW(gui.hwndFocus, GWL_STYLE));
        result.sensitive_input = (_wcsicmp(focus_class, L"Edit") == 0 &&
                                  (style & ES_PASSWORD) != 0);
    }
    if (result.sensitive_input) {
        result.executable.clear();
        result.window_class.clear();
        result.focus_window_class.clear();
    }
    return result;
}

std::optional<std::wstring> alt_code_symbol(const std::wstring_view digits) {
    if (digits.empty()) return std::nullopt;
    std::uint64_t value = 0;
    for (const wchar_t digit : digits) {
        if (digit < L'0' || digit > L'9' ||
            value > (std::numeric_limits<std::uint64_t>::max)() / 10)
            return std::nullopt;
        value = value * 10 + static_cast<unsigned>(digit - L'0');
    }
    if (value <= 255) {
        if (value < 32 || value == 127) return std::nullopt;
        const char byte = static_cast<char>(static_cast<unsigned char>(value));
        const UINT code_page = digits.size() > 1 && digits.front() == L'0'
                                   ? CP_ACP : CP_OEMCP;
        wchar_t output[2]{};
        const int length = MultiByteToWideChar(
            code_page, MB_ERR_INVALID_CHARS, &byte, 1, output,
            static_cast<int>(std::size(output)));
        if (length != 1 || output[0] < L' ') return std::nullopt;
        return std::wstring(1, output[0]);
    }
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff) ||
        (value >= 0xfdd0 && value <= 0xfdef) || (value & 0xffff) >= 0xfffe)
        return std::nullopt;
    if (value <= 0xffff) return std::wstring(1, static_cast<wchar_t>(value));
    value -= 0x10000;
    std::wstring result;
    result.push_back(static_cast<wchar_t>(0xd800 + (value >> 10)));
    result.push_back(static_cast<wchar_t>(0xdc00 + (value & 0x3ff)));
    return result;
}

bool personalization_uses_light_theme(const wchar_t* setting) noexcept {
    DWORD value = 1;
    DWORD bytes = sizeof(value);
    const LSTATUS status = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        setting, RRF_RT_REG_DWORD, nullptr, &value, &bytes);
    return status != ERROR_SUCCESS || value != 0;
}

bool system_uses_light_theme() noexcept {
    return personalization_uses_light_theme(L"SystemUsesLightTheme");
}

std::wstring_view candidate_status_text(const bool pending, const bool failed,
                                        const std::wstring_view failure_detail) noexcept {
    if (pending) return L"正在查找…";
    if (!failed) return L"无候选";
    return failure_detail.empty() ? L"候选服务暂不可用" : failure_detail;
}

template <typename Interface>
void release_interface(Interface*& value) noexcept {
    if (value == nullptr) return;
    value->Release();
    value = nullptr;
}

float measure_text_width(IDWriteFactory* factory,
                         IDWriteTextFormat* format,
                         const std::wstring_view text) {
    if (factory == nullptr || format == nullptr || text.empty()) return 0.0F;
    IDWriteTextLayout* layout = nullptr;
    const HRESULT result = factory->CreateTextLayout(
        text.data(), static_cast<UINT32>(text.size()), format, 4096.0F,
        4096.0F, &layout);
    if (FAILED(result)) return 0.0F;
    DWRITE_TEXT_METRICS metrics{};
    const HRESULT metrics_result = layout->GetMetrics(&metrics);
    layout->Release();
    return SUCCEEDED(metrics_result) ? metrics.widthIncludingTrailingWhitespace : 0.0F;
}

std::size_t wrapped_line_count(const std::wstring_view text,
                               const std::size_t wrap_length) noexcept {
    if (text.empty()) return 1;
    return (text.size() + wrap_length - 1) / wrap_length;
}

float wrapped_candidate_height(const std::wstring_view text,
                               const std::size_t wrap_length) noexcept {
    return kCandidateItemHeightDip +
           static_cast<float>(wrapped_line_count(text, wrap_length) - 1) *
               kCandidateTextLineHeightDip;
}

std::wstring wrapped_candidate_text(const std::wstring_view text,
                                    const std::size_t wrap_length) {
    if (text.size() <= wrap_length) return std::wstring(text);
    std::wstring wrapped;
    wrapped.reserve(text.size() + text.size() / wrap_length);
    for (std::size_t offset = 0; offset < text.size(); offset += wrap_length) {
        if (!wrapped.empty()) wrapped.push_back(L'\n');
        wrapped.append(text.substr(offset, std::min(wrap_length, text.size() - offset)));
    }
    return wrapped;
}

int dips_to_pixels(const float dips, const UINT dpi) noexcept {
    return static_cast<int>(std::ceil(dips * static_cast<float>(dpi) / 96.0F));
}

RECT dip_rect_to_pixels(const D2D1_RECT_F bounds, const UINT dpi) noexcept {
    const float scale = static_cast<float>(dpi) / 96.0F;
    return RECT{static_cast<LONG>(std::floor(bounds.left * scale)),
                static_cast<LONG>(std::floor(bounds.top * scale)),
                static_cast<LONG>(std::ceil(bounds.right * scale)),
                static_cast<LONG>(std::ceil(bounds.bottom * scale))};
}

float rounded_rect_coverage(const float x, const float y, const float left,
                            const float top, const float right, const float bottom,
                            const float radius) noexcept {
    const float center_x = (left + right) * 0.5F;
    const float center_y = (top + bottom) * 0.5F;
    const float half_width = std::max((right - left) * 0.5F - radius, 0.0F);
    const float half_height = std::max((bottom - top) * 0.5F - radius, 0.0F);
    const float qx = std::abs(x - center_x) - half_width;
    const float qy = std::abs(y - center_y) - half_height;
    const float distance = std::hypot(std::max(qx, 0.0F), std::max(qy, 0.0F)) +
                           std::min(std::max(qx, qy), 0.0F) - radius;
    return std::clamp(0.5F - distance, 0.0F, 1.0F);
}

std::string utf8_from_wide(const std::wstring_view input) {
    if (input.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input.data(),
                                         static_cast<int>(input.size()), nullptr, 0,
                                         nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input.data(),
                            static_cast<int>(input.size()), result.data(), size,
                            nullptr, nullptr) != size) {
        return {};
    }
    return result;
}

std::wstring wide_from_utf8(const std::string_view input) {
    if (input.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
                                         static_cast<int>(input.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
                            static_cast<int>(input.size()), result.data(), size) != size) {
        return {};
    }
    return result;
}

std::uint64_t current_unix_time_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

std::wstring unicode_scalar(const std::uint32_t codepoint) {
    if (codepoint <= 0xffff) return std::wstring(1, static_cast<wchar_t>(codepoint));
    const auto adjusted = codepoint - 0x10000;
    return {static_cast<wchar_t>(0xd800 + (adjusted >> 10)),
            static_cast<wchar_t>(0xdc00 + (adjusted & 0x3ff))};
}

std::wstring unicode_code_label(const std::uint32_t codepoint) {
    wchar_t buffer[12]{};
    swprintf_s(buffer, L"U+%04X", codepoint);
    return buffer;
}

bool key_down(const int key) noexcept {
    return (GetKeyState(key) & 0x8000) != 0;
}

bool asynchronous_key_down(const int key) noexcept {
    return (GetAsyncKeyState(key) & 0x8000) != 0;
}

bool was_key_down(const LPARAM flags) noexcept {
    return (static_cast<ULONG_PTR>(flags) & (1ULL << 30)) != 0;
}

bool is_control_key(const WPARAM key) noexcept {
    return key == VK_CONTROL || key == VK_LCONTROL || key == VK_RCONTROL;
}

bool is_alt_key(const WPARAM key) noexcept {
    return key == VK_MENU || key == VK_LMENU || key == VK_RMENU;
}

bool is_shift_key(const WPARAM key) noexcept {
    return key == VK_SHIFT || key == VK_LSHIFT || key == VK_RSHIFT;
}

std::optional<std::size_t> game_press_slot(WPARAM key, LPARAM flags) noexcept {
    if (!key || key > 0xff || is_control_key(key) || is_shift_key(key) || is_alt_key(key) ||
        key == VK_LWIN || key == VK_RWIN || key == VK_PROCESSKEY || key == VK_PACKET) return {};
    return static_cast<std::size_t>(key) + ((static_cast<ULONG_PTR>(flags) & (1UL << 24)) ? 256 : 0);
}

std::string primary_shortcut_name(const WPARAM key) {
    if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9'))
        return std::string(1, static_cast<char>(key));
    if (key >= VK_F1 && key <= VK_F24)
        return "F" + std::to_string(key - VK_F1 + 1);
    switch (key) {
        case VK_SPACE: return "Space";
        case VK_RETURN: return "Enter";
        case VK_TAB: return "Tab";
        case VK_ESCAPE: return "Escape";
        case VK_BACK: return "Backspace";
        case VK_DELETE: return "Delete";
        case VK_INSERT: return "Insert";
        case VK_HOME: return "Home";
        case VK_END: return "End";
        case VK_PRIOR: return "PageUp";
        case VK_NEXT: return "PageDown";
        case VK_LEFT: return "Left";
        case VK_RIGHT: return "Right";
        case VK_UP: return "Up";
        case VK_DOWN: return "Down";
        case VK_OEM_4: return "[";
        case VK_OEM_6: return "]";
        case VK_OEM_MINUS: return "Minus";
        case VK_OEM_PLUS: return "Plus";
        case VK_OEM_COMMA: return "Comma";
        case VK_OEM_PERIOD: return "Period";
        case VK_OEM_2: return "Slash";
        case VK_OEM_1: return "Semicolon";
        case VK_OEM_7: return "Quote";
        case VK_OEM_3: return "Backtick";
        case VK_OEM_5: return "Backslash";
        default: return {};
    }
}

std::string shortcut_for_key_event(const WPARAM key) {
    const bool control = is_control_key(key) || key_down(VK_CONTROL);
    const bool alt = is_alt_key(key) || key_down(VK_MENU);
    const bool shift = is_shift_key(key) || key_down(VK_SHIFT);
    std::string result;
    const auto append = [&result](const std::string_view token) {
        if (!result.empty()) result.push_back('+');
        result += token;
    };
    if (control) append("Ctrl");
    if (alt) append("Alt");
    if (shift) append("Shift");
    if (!is_control_key(key) && !is_alt_key(key) && !is_shift_key(key)) {
        const auto primary = primary_shortcut_name(key);
        if (primary.empty()) return {};
        append(primary);
    }
    return result;
}

UINT primary_shortcut_virtual_key(const std::string_view name) {
    if (name.size() == 1 && ((name.front() >= 'A' && name.front() <= 'Z') ||
                            (name.front() >= '0' && name.front() <= '9')))
        return static_cast<UINT>(name.front());
    if (name.size() >= 2 && name.front() == 'F') {
        unsigned number = 0;
        const auto parsed = std::from_chars(name.data() + 1, name.data() + name.size(), number);
        if (parsed.ec == std::errc{} && parsed.ptr == name.data() + name.size() &&
            number >= 1 && number <= 24)
            return VK_F1 + number - 1;
    }
    constexpr std::pair<std::string_view, UINT> named[]{
        {"Space", VK_SPACE}, {"Enter", VK_RETURN}, {"Tab", VK_TAB},
        {"Escape", VK_ESCAPE}, {"Backspace", VK_BACK}, {"Delete", VK_DELETE},
        {"Insert", VK_INSERT}, {"Home", VK_HOME}, {"End", VK_END},
        {"PageUp", VK_PRIOR}, {"PageDown", VK_NEXT}, {"Left", VK_LEFT},
        {"Right", VK_RIGHT}, {"Up", VK_UP}, {"Down", VK_DOWN},
        {"[", VK_OEM_4}, {"]", VK_OEM_6}, {"Minus", VK_OEM_MINUS},
        {"Plus", VK_OEM_PLUS}, {"Comma", VK_OEM_COMMA},
        {"Period", VK_OEM_PERIOD}, {"Slash", VK_OEM_2},
        {"Semicolon", VK_OEM_1}, {"Quote", VK_OEM_7},
        {"Backtick", VK_OEM_3}, {"Backslash", VK_OEM_5}};
    const auto found = std::find_if(std::begin(named), std::end(named),
                                    [name](const auto& value) { return value.first == name; });
    return found == std::end(named) ? 0U : found->second;
}

bool preserved_shortcut(const std::string_view shortcut, TF_PRESERVEDKEY& result) {
    result = {};
    std::size_t offset = 0;
    while (offset < shortcut.size()) {
        const auto separator = shortcut.find('+', offset);
        const auto token = shortcut.substr(offset, separator == std::string_view::npos
                                                       ? shortcut.size() - offset
                                                       : separator - offset);
        if (token == "Ctrl") result.uModifiers |= TF_MOD_CONTROL;
        else if (token == "Alt") result.uModifiers |= TF_MOD_ALT;
        else if (token == "Shift") result.uModifiers |= TF_MOD_SHIFT;
        else if (result.uVKey == 0) result.uVKey = primary_shortcut_virtual_key(token);
        else return false;
        if (separator == std::string_view::npos) break;
        offset = separator + 1;
    }
    return result.uVKey != 0;
}

bool command_modifier_down() noexcept {
    return key_down(VK_CONTROL) || key_down(VK_MENU) || key_down(VK_LWIN) ||
           key_down(VK_RWIN);
}

GUID game_binding_guid(UINT vk) noexcept {
    // TSF only supplies the GUID, not the triggering key. Multiple rebindings
    // therefore need to identify the primary key without sampling modifiers
    // which might already have been released by the time of the callback.
    auto guid = kGameScenePreservedKeyGuid;
    guid.Data2 ^= static_cast<unsigned short>(vk);
    return guid;
}

bool owns_foreground_keyboard_thread(HWND foreground) noexcept {
    if (!foreground || foreground != GetForegroundWindow()) return false;
    DWORD pid{};
    const auto thread = GetWindowThreadProcessId(foreground, &pid);
    if (pid != GetCurrentProcessId()) return false;
    if (thread == GetCurrentThreadId()) return true;
    GUITHREADINFO gui{sizeof gui};
    return GetGUIThreadInfo(thread, &gui) && gui.hwndFocus &&
        GetWindowThreadProcessId(gui.hwndFocus, nullptr) == GetCurrentThreadId();
}

std::chrono::milliseconds candidate_request_timeout(const std::size_t input_length) {
    const auto length_allowance = std::chrono::milliseconds(input_length * 5);
    return std::min(kCandidateRequestBaseTimeout + length_allowance,
                    kCandidateRequestMaximumTimeout);
}

class SchemeEditSession final : public ITfEditSession {
public:
    SchemeEditSession(ITfContext* context, std::function<HRESULT(TfEditCookie)> action,
                      IUnknown* owner = nullptr, std::function<void()> completion = {})
        : context_(context), action_(std::move(action)), owner_(owner), completion_(std::move(completion)) {
        context_->AddRef(); if (owner_) owner_->AddRef();
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid != IID_IUnknown && iid != IID_ITfEditSession) return E_NOINTERFACE;
        *object = static_cast<ITfEditSession*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto count = InterlockedDecrement(&refs_); if (!count) delete this;
        return static_cast<ULONG>(count);
    }
    HRESULT STDMETHODCALLTYPE DoEditSession(TfEditCookie cookie) override {
        try { return action_(cookie); } catch (...) { return E_FAIL; }
    }
private:
    ~SchemeEditSession() { if(completion_)completion_(); context_->Release(); if (owner_) owner_->Release(); }
    LONG refs_{1}; ITfContext* context_; std::function<HRESULT(TfEditCookie)> action_; IUnknown* owner_;
    std::function<void()> completion_;
};

class CommitEditSession final : public ITfEditSession {
public:
    CommitEditSession(ITfContext* context, std::wstring text,
                      ITfRange* expected_end = nullptr, std::wstring_view expected_prefix = {},
                      bool capture_end = false, ITfComposition* composition = nullptr,
                      bool capture_undo = false, std::function<HWND()> game_check = {})
        : context_(context), text_(std::move(text)), expected_end_(expected_end),
          expected_prefix_(expected_prefix), capture_end_(capture_end), capture_undo_(capture_undo),
          game_check_(std::move(game_check)) {
        context_->AddRef();
        composition_ = composition;
        if (composition_) composition_->AddRef();
        if (expected_end_) expected_end_->AddRef();
    }

    [[nodiscard]] bool learning_continues() const noexcept { return learning_continues_; }
    [[nodiscard]] ITfRange* take_end() noexcept { return std::exchange(committed_end_, nullptr); }
    [[nodiscard]] std::optional<CandidateUndoEvidence> take_undo() noexcept { return std::move(undo_); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (object == nullptr) return E_POINTER;
        *object = nullptr;
        if (iid == IID_IUnknown || iid == IID_ITfEditSession) {
            *object = static_cast<ITfEditSession*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&references_));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = InterlockedDecrement(&references_);
        if (remaining == 0) delete this;
        return static_cast<ULONG>(remaining);
    }
    HRESULT STDMETHODCALLTYPE DoEditSession(TfEditCookie cookie) override {
        const HWND surface = game_check_ ? game_check_() : nullptr;
        if (game_check_ && !surface) return E_ACCESSDENIED;
        const auto resolution = resolve_input_context(context_, cookie, surface);
        if(!resolution.ordinary_input)return E_ACCESSDENIED;
        if (game_check_ && (surface != resolution.view || surface != resolution.focus ||
            (!resolution.game_typing_only && resolution.safety != InputMethodContextSafety::allowed)))
            return E_ACCESSDENIED;
        TF_SELECTION selection{};
        ULONG fetched = 0;
        HRESULT result = context_->GetSelection(cookie, TF_DEFAULT_SELECTION, 1,
                                                &selection, &fetched);
        if (FAILED(result) || fetched != 1 || selection.range == nullptr) {
            release_interface(selection.range);
            return FAILED(result) ? result : E_FAIL;
        }
        if (game_check_) {
            BOOL empty = FALSE;
            if (selection.range->IsEmpty(cookie, &empty) != S_OK || !empty || game_check_() != surface) {
                selection.range->Release();
                return E_ACCESSDENIED;
            }
        }
        learning_continues_ = !game_check_ && learning_range_is_contiguous(
            selection.range, expected_end_, cookie, expected_prefix_);
        if (composition_) {
            selection.range->Release(); selection.range = nullptr;
            result = composition_->GetRange(&selection.range);
            if (FAILED(result) || !selection.range) return FAILED(result) ? result : E_FAIL;
        }
        if (capture_undo_ && !game_check_) undo_ = CandidateUndoEvidence::capture(
            context_, selection.range, cookie, text_, resolution, composition_ != nullptr);
        result = selection.range->SetText(cookie, 0, text_.data(),
                                          static_cast<LONG>(text_.size()));
        const bool written = SUCCEEDED(result);
        if (SUCCEEDED(result) && composition_) composition_->EndComposition(cookie);
        if (SUCCEEDED(result)) {
            selection.range->Collapse(cookie, TF_ANCHOR_END);
            const auto caret_result = context_->SetSelection(cookie, 1, &selection);
            // Some stores update selection after the write, even when our
            // explicit SetSelection is not accepted. A later keypress still
            // has to prove the exact committed span and live caret position.
            if (undo_) undo_->finish(context_, cookie);
            if (SUCCEEDED(caret_result) && capture_end_ && !game_check_) {
                BOOL empty = FALSE;
                if (FAILED(selection.range->Clone(&committed_end_)) || !committed_end_ ||
                    FAILED(committed_end_->IsEmpty(cookie, &empty)) || !empty ||
                    FAILED(committed_end_->SetGravity(cookie, TF_GRAVITY_BACKWARD,
                                                       TF_GRAVITY_BACKWARD)))
                    release_interface(committed_end_);
            }
        }
        selection.range->Release();
        // A failed caret move cannot undo SetText. Retrying the candidate
        // after that would duplicate already committed text.
        return written ? S_OK : result;
    }

private:
    ~CommitEditSession() {
        release_interface(composition_);
        release_interface(expected_end_);
        release_interface(committed_end_);
        context_->Release();
    }
    LONG references_{1};
    ITfContext* context_;
    std::wstring text_;
    ITfRange* expected_end_{};
    std::wstring expected_prefix_;
    ITfRange* committed_end_{};
    bool capture_end_{};
    bool capture_undo_{};
    std::function<HWND()> game_check_;
    bool learning_continues_{};
    ITfComposition* composition_{};
    std::optional<CandidateUndoEvidence> undo_;
};

std::optional<RECT> native_candidate_caret(HWND host) noexcept {
    GUITHREADINFO info{sizeof(info)};
    if (!host || !GetGUIThreadInfo(GetCurrentThreadId(), &info) || !info.hwndCaret ||
        !info.hwndFocus || (info.hwndFocus != info.hwndCaret && !IsChild(info.hwndFocus, info.hwndCaret)) ||
        GetAncestor(info.hwndFocus, GA_ROOT) != host || GetAncestor(info.hwndCaret, GA_ROOT) != host ||
        !valid_candidate_anchor(info.rcCaret)) return {};
    POINT top{info.rcCaret.left, info.rcCaret.top}, bottom{info.rcCaret.right, info.rcCaret.bottom};
    if (!ClientToScreen(info.hwndCaret, &top) || !ClientToScreen(info.hwndCaret, &bottom)) return {};
    return RECT{top.x, top.y, bottom.x, bottom.y};
}

RECT candidate_monitor_work_area(const MONITORINFO& info) noexcept {
    RECT work = info.rcWork;
    for (const auto* class_name : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"}) {
        HWND bar{};
        for (unsigned index = 0; index < 8; ++index) {
            bar = FindWindowExW(nullptr, bar, class_name, nullptr);
            if (!bar) break;
            RECT bounds{};
            if (IsWindowVisible(bar) && GetWindowRect(bar, &bounds))
                work = exclude_candidate_edge_bar(work, info.rcMonitor, bounds);
        }
    }
    return work;
}

std::optional<RECT> read_candidate_caret(ITfContext* context, TfEditCookie cookie, HWND host) {
    TF_SELECTION selection{};
    ULONG fetched{};
    const auto selected = context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &fetched);
    Microsoft::WRL::ComPtr<ITfRange> range;
    range.Attach(selection.range);
    Microsoft::WRL::ComPtr<ITfContextView> view;
    if (SUCCEEDED(selected) && fetched == 1 && range &&
        SUCCEEDED(context->GetActiveView(&view)) && view &&
        SUCCEEDED(range->Collapse(cookie, selection.style.ase == TF_AE_START ? TF_ANCHOR_START : TF_ANCHOR_END))) {
        RECT bounds{};
        BOOL clipped = FALSE;
        RECT host_bounds{};
        if (view->GetTextExt(cookie, range.Get(), &bounds, &clipped) == S_OK &&
            !clipped && GetWindowRect(host, &host_bounds) && candidate_anchor_in_host(bounds, host_bounds) &&
            static_cast<long long>(bounds.right) - bounds.left <=
                2 * (static_cast<long long>(bounds.bottom) - bounds.top) &&
            MonitorFromPoint({bounds.left, bounds.top}, MONITOR_DEFAULTTONULL)) return bounds;
    }
    return native_candidate_caret(host);
}

class DocumentCaretEditSession final : public ITfEditSession {
public:
    DocumentCaretEditSession(ITfContext* context, WPARAM key, bool select)
        : context_(context), key_(key), select_(select) { context_->AddRef(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER; *object = nullptr;
        if (iid != IID_IUnknown && iid != IID_ITfEditSession) return E_NOINTERFACE;
        *object = static_cast<ITfEditSession*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&references_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto left = InterlockedDecrement(&references_); if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE DoEditSession(TfEditCookie cookie) override {
        TF_SELECTION selection{}; ULONG fetched = 0;
        HRESULT result = context_->GetSelection(cookie, TF_DEFAULT_SELECTION, 1,
                                                &selection, &fetched);
        if (FAILED(result) || fetched != 1 || !selection.range) return result;
        ITfRange* target = nullptr;
        result = selection.range->Clone(&target);
        if (SUCCEEDED(result) && (key_ == VK_LEFT || key_ == VK_RIGHT)) {
            if (!select_) target->Collapse(cookie, key_ == VK_LEFT ? TF_ANCHOR_START
                                                                   : TF_ANCHOR_END);
            LONG moved = 0;
            result = key_ == VK_LEFT
                ? target->ShiftStart(cookie, -1, &moved, nullptr)
                : target->ShiftEnd(cookie, 1, &moved, nullptr);
            if (SUCCEEDED(result) && !select_)
                result = target->Collapse(cookie, key_ == VK_LEFT ? TF_ANCHOR_START
                                                                  : TF_ANCHOR_END);
        } else if (SUCCEEDED(result)) {
            ITfContextView* view = nullptr;
            result = context_->GetActiveView(&view);
            RECT bounds{}; BOOL clipped = FALSE;
            if (SUCCEEDED(result))
                result = view->GetTextExt(cookie, selection.range, &bounds, &clipped);
            if (SUCCEEDED(result)) {
                const LONG height = std::max<LONG>(16, bounds.bottom - bounds.top);
                POINT point{bounds.left, key_ == VK_UP ? bounds.top - height
                                                       : bounds.bottom + height};
                ITfRange* vertical = nullptr;
                result = view->GetRangeFromPoint(cookie, &point, GXFPF_NEAREST, &vertical);
                if (SUCCEEDED(result) && vertical) {
                    vertical->Collapse(cookie, TF_ANCHOR_START);
                    if (select_)
                        result = target->ShiftEndToRange(cookie, vertical, TF_ANCHOR_START);
                    else { target->Release(); target = vertical; vertical = nullptr; }
                    if (vertical) vertical->Release();
                }
            }
            if (view) view->Release();
        }
        if (SUCCEEDED(result) && target) {
            selection.range->Release(); selection.range = target; target = nullptr;
            selection.style.ase = TF_AE_NONE; selection.style.fInterimChar = FALSE;
            result = context_->SetSelection(cookie, 1, &selection);
        }
        if (target) target->Release();
        selection.range->Release();
        return result;
    }
private:
    ~DocumentCaretEditSession() { context_->Release(); }
    LONG references_{1}; ITfContext* context_; WPARAM key_; bool select_;
};
}  // namespace

class LanguageBarItem final : public ITfLangBarItemButton, public ITfSource {
public:
    explicit LanguageBarItem(TextService* owner) : owner_(owner) {
        info_.clsidService = kTextServiceClsid;
        // Windows 8 and later ignore input-mode items that use another GUID.
        info_.guidItem = GUID_LBI_INPUTMODE;
        info_.dwStyle = TF_LBI_STYLE_BTN_BUTTON | TF_LBI_STYLE_TEXTCOLORICON;
        info_.ulSort = 0;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (object == nullptr) return E_POINTER;
        *object = nullptr;
        if (iid == IID_IUnknown || iid == IID_ITfLangBarItem ||
            iid == IID_ITfLangBarItemButton) {
            *object = static_cast<ITfLangBarItemButton*>(this);
        } else if (iid == IID_ITfSource) {
            *object = static_cast<ITfSource*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&references_));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = InterlockedDecrement(&references_);
        if (remaining == 0) delete this;
        return static_cast<ULONG>(remaining);
    }

    HRESULT STDMETHODCALLTYPE GetInfo(TF_LANGBARITEMINFO* info) override {
        if (info == nullptr) return E_INVALIDARG;
        *info = info_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStatus(DWORD* status) override {
        if (status == nullptr) return E_INVALIDARG;
        *status = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Show(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTooltipString(BSTR* text) override {
        if (text == nullptr) return E_INVALIDARG;
        std::wstring name = L"OwO 纯净键盘";
        if (owner_ && !owner_->game_operation() && owner_->chinese_mode_) {
            const auto& id = owner_->shortcut_config_.input_scheme;
            name = id == "full_pinyin" ? L"OwO 全拼" : id == "exact_code" ? L"OwO 精确编码"
                : !owner_->scheme_plugin_label_.empty() ? wide_from_utf8(owner_->scheme_plugin_label_)
                : L"OwO 输入方案：" + wide_from_utf8(id.starts_with("plugin:") ? id.substr(7) : id);
        }
        *text = SysAllocString(name.c_str());
        return *text == nullptr ? E_OUTOFMEMORY : S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnClick(TfLBIClick, POINT, const RECT* area) override {
        if (!owner_) return E_UNEXPECTED;
        owner_->remember_scheme_indicator(area);
        return owner_->toggle_language_mode_from_window();
    }
    HRESULT STDMETHODCALLTYPE InitMenu(ITfMenu*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnMenuSelect(UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIcon(HICON* icon) override {
        if (icon == nullptr) return E_INVALIDARG;
        *icon = create_mode_icon(mode_glyph(), owner_ && !owner_->game_operation() ? owner_->scheme_plugin_icon_ : std::nullopt);
        return *icon == nullptr ? E_OUTOFMEMORY : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetText(BSTR* text) override {
        if (text == nullptr) return E_INVALIDARG;
        *text = SysAllocString(mode_glyph());
        return *text == nullptr ? E_OUTOFMEMORY : S_OK;
    }

    HRESULT STDMETHODCALLTYPE AdviseSink(REFIID iid, IUnknown* unknown,
                                         DWORD* cookie) override {
        if (cookie == nullptr || unknown == nullptr) return E_INVALIDARG;
        *cookie = TF_INVALID_COOKIE;
        if (iid != IID_ITfLangBarItemSink) return CONNECT_E_CANNOTCONNECT;
        if (sink_ != nullptr) return CONNECT_E_ADVISELIMIT;
        const HRESULT result = unknown->QueryInterface(IID_PPV_ARGS(&sink_));
        if (FAILED(result)) return result;
        *cookie = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UnadviseSink(DWORD cookie) override {
        if (cookie != 1 || sink_ == nullptr) return CONNECT_E_NOCONNECTION;
        sink_->Release();
        sink_ = nullptr;
        return S_OK;
    }

    void notify_mode_changed() noexcept {
        if (sink_ != nullptr) sink_->OnUpdate(TF_LBI_ICON | TF_LBI_TEXT | TF_LBI_TOOLTIP);
    }

    const wchar_t* mode_glyph() const noexcept {
        if (!owner_ || owner_->game_operation() || !owner_->chinese_mode_) return L"键";
        return owner_->scheme_word_typing_ ? L"A" : L"中";
    }

private:
    ~LanguageBarItem() {
        if (sink_ != nullptr) sink_->Release();
    }

    static HICON create_mode_icon(const wchar_t* label, const std::optional<plugin::InputSchemeIcon>& custom) {
        constexpr int size = 20;
        BITMAPV5HEADER header{};
        header.bV5Size = sizeof(header);
        header.bV5Width = size;
        header.bV5Height = -size;
        header.bV5Planes = 1;
        header.bV5BitCount = 32;
        header.bV5Compression = BI_BITFIELDS;
        header.bV5RedMask = 0x00ff0000;
        header.bV5GreenMask = 0x0000ff00;
        header.bV5BlueMask = 0x000000ff;
        header.bV5AlphaMask = 0xff000000;
        void* raw_pixels = nullptr;
        HDC screen = GetDC(nullptr);
        HBITMAP color = CreateDIBSection(screen, reinterpret_cast<BITMAPINFO*>(&header),
                                         DIB_RGB_COLORS, &raw_pixels, nullptr, 0);
        ReleaseDC(nullptr, screen);
        if (color == nullptr || raw_pixels == nullptr) return nullptr;
        auto* pixels = static_cast<std::uint32_t*>(raw_pixels);
        const COLORREF foreground = system_uses_light_theme()
                                        ? RGB(0, 0, 0)
                                        : RGB(255, 255, 255);
        if (custom) {
            std::fill_n(pixels, size * size, 0U);
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x)
                    if ((*custom)[y] & (0x8000U >> x)) pixels[(y + 2) * size + x + 2] = 0xff000000U | foreground;
        } else {
            std::fill_n(pixels, size * size, 0x00000001U);
            HDC memory = CreateCompatibleDC(nullptr);
            HGDIOBJ old_bitmap = SelectObject(memory, color);
            HFONT font = CreateFontW(-17, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
            HGDIOBJ old_font = SelectObject(memory, font);
            SetBkMode(memory, TRANSPARENT);
            SetTextColor(memory, foreground);
            RECT bounds{0, 0, size, size};
            DrawTextW(memory, label, 1, &bounds,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(memory, old_font);
            SelectObject(memory, old_bitmap);
            DeleteObject(font);
            DeleteDC(memory);
            for (int index = 0; index < size * size; ++index) {
                if (pixels[index] == 0x00000001U) pixels[index] = 0;
                else pixels[index] |= 0xff000000U;
            }
        }
        HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
        ICONINFO icon_info{};
        icon_info.fIcon = TRUE;
        icon_info.hbmColor = color;
        icon_info.hbmMask = mask;
        HICON icon = CreateIconIndirect(&icon_info);
        DeleteObject(mask);
        DeleteObject(color);
        return icon;
    }

    LONG references_{1};
    TextService* owner_{};
    TF_LANGBARITEMINFO info_{};
    ITfLangBarItemSink* sink_{};
};

TextService::TextService() noexcept { activation_trace("TextService.construct");
    next_request_id_ = (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32U) |
                       (GetTickCount64() & 0xffffffffULL);
    rotate_agent_context();
    InterlockedIncrement(&object_count);
}

TextService::~TextService() { activation_trace("TextService.destroy");
    Deactivate();
    InterlockedDecrement(&object_count);
}

HRESULT TextService::QueryInterface(REFIID iid, void** object) {
    if (object == nullptr) return E_POINTER;
    *object = nullptr;
    if (iid == IID_IUnknown || iid == IID_ITfTextInputProcessor ||
        iid == IID_ITfTextInputProcessorEx) {
        *object = static_cast<ITfTextInputProcessorEx*>(this);
    } else if (iid == IID_ITfKeyEventSink) {
        *object = static_cast<ITfKeyEventSink*>(this);
    } else if (iid == IID_ITfThreadMgrEventSink) {
        *object = static_cast<ITfThreadMgrEventSink*>(this);
    } else if (iid == IID_ITfThreadFocusSink) {
        *object = static_cast<ITfThreadFocusSink*>(this);
    } else if (iid == IID_ITfCompartmentEventSink) {
        *object = static_cast<ITfCompartmentEventSink*>(this);
    } else {
        return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
}

ULONG TextService::AddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&references_));
}

ULONG TextService::Release() {
    const auto remaining = InterlockedDecrement(&references_);
    if (remaining == 0) delete this;
    return static_cast<ULONG>(remaining);
}

HRESULT TextService::Activate(ITfThreadMgr* thread_manager, const TfClientId client_id) {
    return ActivateEx(thread_manager, client_id, 0);
}

HRESULT TextService::ActivateEx(ITfThreadMgr* thread_manager,
                                const TfClientId client_id,
                                DWORD) {
    activation_trace("ActivateEx", S_OK, thread_manager);
    if (thread_manager == nullptr) return E_INVALIDARG;
    if (thread_manager_ != nullptr) return E_UNEXPECTED;
    thread_manager_ = thread_manager;
    thread_manager_->AddRef();
    client_id_ = client_id;
    game_keyboard_focus_ = foreground_focus_ = true;

    ITfKeystrokeMgr* keystroke_manager = nullptr;
    HRESULT result = thread_manager_->QueryInterface(IID_PPV_ARGS(&keystroke_manager));
    if (SUCCEEDED(result)) {
        result = keystroke_manager->AdviseKeyEventSink(client_id_, this, TRUE); activation_trace("AdviseKeyEventSink", result);
        keystroke_manager->Release();
    }
    if (FAILED(result)) {
        Deactivate();
        return result;
    }
    ITfSource* source = nullptr;
    result = thread_manager_->QueryInterface(IID_PPV_ARGS(&source));
    if (SUCCEEDED(result)) {
        result = source->AdviseSink(IID_ITfThreadMgrEventSink,
                                    static_cast<ITfThreadMgrEventSink*>(this),
                                    &thread_manager_event_sink_cookie_);
        if (SUCCEEDED(result)) {
            result = source->AdviseSink(IID_ITfThreadFocusSink,
                                        static_cast<ITfThreadFocusSink*>(this),
                                        &thread_focus_sink_cookie_);
        }
        activation_trace("AdviseThreadSinks.result", result);
        source->Release();
    }
    if (FAILED(result)) {
        Deactivate();
        return result;
    }
    activation_trace("ThreadManagerSink.result", result);
    result = initialize_windows();
    activation_trace("InitializeWindows.result", result);
    if (FAILED(result)) {
        Deactivate();
        return result;
    }
    refresh_shortcut_config(true);
    initialize_language_compartment();
    initialize_language_bar();
    keyboard_hook_service = this;
    keyboard_hook_ = SetWindowsHookExW(WH_KEYBOARD, keyboard_hook_proc, nullptr,
                                       GetCurrentThreadId());
    activation_trace("SCHEME_KEYBOARD_HOOK", keyboard_hook_ ? S_OK : HRESULT_FROM_WIN32(GetLastError()));
    refresh_game_scene(true);
    sync_scheme_keyboard_hook();
    worker_ = std::jthread([this](const std::stop_token token) { worker_loop(token); });
    try {context_verifier_=std::make_unique<compatibility::UiaTextVerifier>();}
    catch(...){Deactivate();return E_OUTOFMEMORY;}
    compatibility::current_text_verifier=context_verifier_.get();
    queue_focused_edit_prefetch();
    return S_OK;
}

HRESULT TextService::Deactivate() { activation_trace("Deactivate");
    game_keyboard_focus_ = foreground_focus_ = false;
    set_game_foreground(nullptr);
    game_detector_.invalidate();
    game_probe_running_ = false; // destroying the message HWND retires its timer
    clear_candidate_undo();
    if(compatibility::current_text_verifier==context_verifier_.get())compatibility::current_text_verifier=nullptr;
    context_verifier_.reset();
    end_candidate_ui();
    if (inline_preedit_) { inline_preedit_->set_notification(nullptr, 0); inline_preedit_->cancel(); }
    if (worker_.joinable()) {
        worker_.request_stop();
        request_ready_.notify_all();
        worker_.join();
    }
    if (candidate_cancellation_event_ != nullptr) {
        SetEvent(candidate_cancellation_event_);
        CloseHandle(candidate_cancellation_event_);
        candidate_cancellation_event_ = nullptr;
    }
    for (const auto event : retired_cancellation_events_) CloseHandle(event);
    retired_cancellation_events_.clear();
    {
        std::lock_guard lock(request_mutex_);
        pending_request_.reset();
        feedback_requests_.clear();
    }
    clear_composition();
    stop_scheme_keyboard_hook();
    if (keyboard_hook_ != nullptr) {
        UnhookWindowsHookEx(keyboard_hook_);
        keyboard_hook_ = nullptr;
    }
    if (keyboard_hook_service == this) keyboard_hook_service = nullptr;
    language_space_key_suppressed_ = false;
    alt_code_numpad_down_mask_ = 0;
    destroy_windows();
    if (thread_manager_ != nullptr) {
        clear_preserved_language_key();
        uninitialize_language_bar();
        uninitialize_language_compartment();
        ITfSource* source = nullptr;
        if (SUCCEEDED(thread_manager_->QueryInterface(IID_PPV_ARGS(&source)))) {
            if (thread_focus_sink_cookie_ != TF_INVALID_COOKIE)
                source->UnadviseSink(thread_focus_sink_cookie_);
            if (thread_manager_event_sink_cookie_ != TF_INVALID_COOKIE)
                source->UnadviseSink(thread_manager_event_sink_cookie_);
            source->Release();
        }
        thread_focus_sink_cookie_ = TF_INVALID_COOKIE;
        thread_manager_event_sink_cookie_ = TF_INVALID_COOKIE;
        ITfKeystrokeMgr* keystroke_manager = nullptr;
        if (SUCCEEDED(thread_manager_->QueryInterface(IID_PPV_ARGS(&keystroke_manager)))) {
            activation_trace("UnadviseKeyEventSink", keystroke_manager->UnadviseKeyEventSink(client_id_));
            keystroke_manager->Release();
        }
        thread_manager_->Release();
        thread_manager_ = nullptr;
    }
    client_id_ = TF_CLIENTID_NULL;
    return S_OK;
}

HRESULT TextService::OnSetFocus(const BOOL foreground) {
    const bool had_focus = foreground_focus_;
    game_keyboard_focus_ = foreground_focus_ = foreground != FALSE;
    if(context_verifier_)context_verifier_->invalidate();
    if (!foreground_focus_) {
        set_game_foreground(nullptr);
        clear_candidate_undo();
        stop_scheme_keyboard_hook();
        language_space_key_suppressed_ = false;
        scheme_picker_escape_suppressed_ = false;
        scheme_picker_.reset();
        if (is_agent_mode()) cancel_agent_session();
        else commit_pending_on_focus_loss();
        clear_composition();
        recent_language_context_.clear();
        recent_language_input_.clear();
        recent_agent_context_.clear();
        agent_context_id_.clear();
    } else {
        refresh_game_scene(true);
        sync_scheme_keyboard_hook();
        if (!had_focus) rotate_agent_context();
        queue_focused_edit_prefetch();
        if (has_composition()) update_candidate_window();
    }
    return S_OK;
}

HRESULT TextService::OnInitDocumentMgr(ITfDocumentMgr*) {
    return S_OK;
}

HRESULT TextService::OnUninitDocumentMgr(ITfDocumentMgr*) {
    clear_candidate_undo();
    cancel_scheme_picker();
    reset_learning_chain();
    // Retire experimental results even if a host omits a separate focus-loss callback.
    clear_composition();
    return S_OK;
}

HRESULT TextService::OnSetFocus(ITfDocumentMgr* document_manager,
                                ITfDocumentMgr* previous_document_manager) {
    if (document_manager != previous_document_manager) {
        game_owned_keys_.reset();
        cancel_scheme_picker();
        const bool agent_mode = is_agent_mode();
        if (agent_mode) cancel_agent_session();
        refresh_shortcut_config();
        if (!plugin_scheme_selected() && !agent_mode && shortcut_config_.focus_loss_commit_enabled && has_composition() &&
            previous_document_manager != nullptr) {
            ITfContext* previous_context = nullptr;
            if (SUCCEEDED(previous_document_manager->GetTop(&previous_context)) &&
                previous_context != nullptr) {
                if (staged_candidates_.empty()) commit_raw_input(previous_context);
                else commit_pending_composition(previous_context);
                previous_context->Release();
            }
        }
        clear_composition();
        clear_candidate_undo();
    }
    if (document_manager != previous_document_manager) {
        recent_language_context_.clear();
        recent_language_input_.clear();
        rotate_agent_context();
    }
    foreground_focus_ = document_manager != nullptr;
    refresh_game_scene(true);
    sync_scheme_keyboard_hook();
    if(context_verifier_)context_verifier_->invalidate();
    queue_focused_edit_prefetch();
    return S_OK;
}

HRESULT TextService::OnPushContext(ITfContext*) {
    game_owned_keys_.reset();
    if (context_verifier_) context_verifier_->invalidate();
    clear_candidate_undo();
    cancel_scheme_picker();
    if (is_agent_mode()) cancel_agent_session();
    clear_composition();
    recent_language_context_.clear();
    recent_language_input_.clear();
    rotate_agent_context();
    queue_focused_edit_prefetch();
    return S_OK;
}

HRESULT TextService::OnPopContext(ITfContext* context) {
    game_owned_keys_.reset();
    if (context_verifier_) context_verifier_->invalidate();
    cancel_scheme_picker();
    const bool agent_mode = is_agent_mode();
    if (agent_mode) cancel_agent_session();
    refresh_shortcut_config();
    if (!plugin_scheme_selected() && !agent_mode && shortcut_config_.focus_loss_commit_enabled && has_composition() &&
        context != nullptr) {
        if (staged_candidates_.empty()) commit_raw_input(context);
        else commit_pending_composition(context);
    }
    clear_composition();
    clear_candidate_undo();
    recent_language_context_.clear();
    recent_language_input_.clear();
    rotate_agent_context();
    queue_focused_edit_prefetch();
    return S_OK;
}

HRESULT TextService::OnSetThreadFocus() {
    game_keyboard_focus_ = foreground_focus_ = true;
    refresh_game_scene(true);
    sync_scheme_keyboard_hook();
    if (agent_context_id_.empty()) rotate_agent_context();
    queue_focused_edit_prefetch();
    if (has_composition()) update_candidate_window();
    return S_OK;
}

HRESULT TextService::OnKillThreadFocus() {
    game_keyboard_focus_ = false;
    set_game_foreground(nullptr);
    stop_scheme_keyboard_hook();
    cancel_scheme_picker();
    if(context_verifier_)context_verifier_->invalidate();
    if (is_agent_mode()) cancel_agent_session();
    else commit_pending_on_focus_loss();
    foreground_focus_ = false;
    clear_composition();
    clear_candidate_undo();
    recent_language_context_.clear();
    recent_language_input_.clear();
    recent_agent_context_.clear();
    agent_context_id_.clear();
    return S_OK;
}

HRESULT TextService::OnChange(REFGUID guid) {
    if (!IsEqualGUID(guid, GUID_COMPARTMENT_KEYBOARD_OPENCLOSE)) return S_OK;
    const auto mode = system_language_mode();
    if (!mode.has_value()) return S_OK;
    // A legacy IME toggle may arrive while the keyboard gesture is already
    // owned by the picker. Do not run a second, out-of-order mode switch.
    if (game_operation() || game_gesture_key_ || scheme_picker_.showing() || scheme_physical_space_captured_) return S_OK;
    system_keyboard_closed_ = !*mode;
    if (*mode == chinese_mode_) return S_OK;

    ITfDocumentMgr* document_manager = nullptr;
    ITfContext* context = nullptr;
    if (thread_manager_ != nullptr &&
        SUCCEEDED(thread_manager_->GetFocus(&document_manager)) &&
        document_manager != nullptr) {
        document_manager->GetTop(&context);
        document_manager->Release();
    }
    const HRESULT result = apply_language_mode(*mode, context);
    if (context != nullptr) context->Release();
    return result;
}

bool TextService::should_eat_key(const WPARAM key) const noexcept {
    if (unicode_palette_visible_) {
        if (key == VK_ESCAPE || key == VK_PRIOR || key == VK_NEXT ||
            key == VK_OEM_4 || key == VK_OEM_6) return true;
        if (shortcut_config_.previous_page_shortcut_enabled &&
            shortcut_matches(shortcut_config_.previous_page_shortcuts, key)) return true;
        if (shortcut_config_.next_page_shortcut_enabled &&
            shortcut_matches(shortcut_config_.next_page_shortcuts, key)) return true;
        if (shortcut_config_.expanded_previous_page_shortcut_enabled &&
            shortcut_matches(shortcut_config_.expanded_previous_page_shortcuts, key)) return true;
        if (shortcut_config_.expanded_next_page_shortcut_enabled &&
            shortcut_matches(shortcut_config_.expanded_next_page_shortcuts, key)) return true;
    }
    if (shortcut_config_.input_scheme == "full_pinyin" &&
        shortcut_config_.correction_shortcut_enabled &&
        shortcut_matches(shortcut_config_.correction_shortcuts, key)) return true;
    if (shortcut_config_.language_shortcut_enabled &&
        shortcut_matches(shortcut_config_.language_shortcuts, key)) return true;
    if (shortcut_config_.punctuation_shortcut_enabled &&
        shortcut_matches(shortcut_config_.punctuation_shortcuts, key)) return true;
    if (has_composition() && shortcut_config_.raw_input_shortcut_enabled &&
        shortcut_matches(shortcut_config_.raw_input_shortcuts, key)) return true;
    if (chinese_mode_ && shortcut_config_.input_scheme == "full_pinyin" &&
        !input_buffer_.empty() && shortcut_config_.separator_shortcut_enabled &&
        shortcut_matches(shortcut_config_.separator_shortcuts, key)) return true;
    if (has_composition() && shortcut_config_.cursor_left_shortcut_enabled &&
        shortcut_matches(shortcut_config_.cursor_left_shortcuts, key)) return true;
    if (has_composition() && shortcut_config_.cursor_right_shortcut_enabled &&
        shortcut_matches(shortcut_config_.cursor_right_shortcuts, key)) return true;
    if (!input_buffer_.empty() && shortcut_config_.previous_page_shortcut_enabled &&
        shortcut_matches(shortcut_config_.previous_page_shortcuts, key)) return true;
    if (!input_buffer_.empty() && shortcut_config_.next_page_shortcut_enabled &&
        shortcut_matches(shortcut_config_.next_page_shortcuts, key)) return true;
    if (!input_buffer_.empty() && shortcut_config_.expanded_previous_page_shortcut_enabled &&
        shortcut_matches(shortcut_config_.expanded_previous_page_shortcuts, key)) return true;
    if (!input_buffer_.empty() && shortcut_config_.expanded_next_page_shortcut_enabled &&
        shortcut_matches(shortcut_config_.expanded_next_page_shortcuts, key)) return true;
    if (!chinese_mode_) return false;
    if (is_agent_mode() && (key == VK_RETURN || key == VK_SPACE)) return true;
    if (key >= 'A' && key <= 'Z') return !command_modifier_down();
    if (zero_candidate_.handles(key)) return true;
    if (symbol_composition_enabled() && has_composition() && !command_modifier_down() &&
        const_cast<TextService*>(this)->composition_symbol_for_key(key).has_value()) return true;
    if (chinese_punctuation_enabled_ && !command_modifier_down() &&
        const_cast<TextService*>(this)->chinese_punctuation_for_key(key).has_value())
        return true;
    if (!has_composition()) return false;
    if (key == VK_OEM_7) return apostrophe_is_separator() && GetKeyState(VK_SHIFT) >= 0 && !command_modifier_down();
    if (key == VK_BACK || key == VK_ESCAPE) return true;
    if (key == VK_NEXT || key == VK_OEM_6)
        return candidates_expanded_ ||
               candidate_page_navigation_pending() || has_more_candidates_;
    if (key == VK_PRIOR || key == VK_OEM_4)
        return candidates_expanded_ ||
               candidate_page_ > 0;
    if (key == VK_SPACE)
        return is_agent_mode() || candidate_request_pending_ || !candidates_.empty() ||
               (!staged_candidates_.empty() && input_buffer_.empty());
    const auto slot = candidate_number_slot(key);
    return slot && (candidate_request_pending_ || candidate_shortcut_index(*slot).has_value());
}

void TextService::refresh_game_scene(bool force) {
    if (!thread_manager_ || game_scene_transition_) return;
#ifdef OWO_TSF_TEST_ACCESS
    if (game_keyboard_focus_ && test_game_typing_surface_ && test_edit_foreground == test_game_typing_surface_ &&
        game_foreground_ == test_game_typing_surface_) return;
#endif
    // A borderless/windowed transition often keeps the exact same focused TSF
    // document. Poll only its foreground input thread; no system-wide watcher.
    const bool observe = game_keyboard_focus_ && shortcut_config_.game_mode_enabled &&
        owns_foreground_keyboard_thread(GetForegroundWindow());
    if (message_window_ && observe != game_probe_running_) {
        if (observe) game_probe_running_ = SetTimer(message_window_, kGameForegroundTimer, 500, nullptr) != 0;
        else { KillTimer(message_window_, kGameForegroundTimer); game_probe_running_ = false; }
    }
    const auto game = observe ? game_detector_.foreground_game(force) : nullptr;
    if (!observe) game_detector_.invalidate();
    const bool same = game && game == game_foreground_;
    set_game_foreground(game);
    if (game_typing_only_ && has_composition() && !game_typing_surface()) clear_composition();
    const bool blocked = game_overlays_blocked();
    if (same && blocked != game_overlay_was_blocked_) {
        if (blocked) { hide_game_scene_notice(); cancel_scheme_picker(); }
        if (has_composition()) update_candidate_window();
    }
    if (same && !blocked && !game_scene_notice_) show_game_scene_notice(game_input_scene_, game);
    game_overlay_was_blocked_ = blocked;
}

void TextService::set_game_foreground(HWND game) {
    if (game_scene_transition_ || game_foreground_ == game) return;
    game_scene_transition_ = true;
    struct EndTransition { bool& flag; ~EndTransition() { flag = false; } } transition{game_scene_transition_};
    const bool leaving = game_scene_active();
    ++game_session_epoch_;
    // Entering or returning to a fullscreen game is a silent focus change.
    // Only an explicit scene shortcut should request the scene list.
    game_notice_lifetime_.clear();
    game_config_check_after_ = 0;
    game_foreground_ = nullptr;
    game_input_scene_ = false;
    game_typing_only_ = false;
    game_chat_reported_ = 0;
    game_gesture_key_ = 0;
    game_owned_keys_.reset();
    language_space_key_suppressed_ = false;
    scheme_picker_escape_suppressed_ = false;
    alt_code_numpad_down_mask_ = 0;
    hide_game_scene_notice();
    if (is_agent_mode()) cancel_agent_session();
    clear_composition();
    clear_candidate_undo();
    recent_language_context_.clear();
    recent_language_input_.clear();
    if (leaving) {
        // Restore even if the user cycled schemes in game chat. Never write a
        // game preference to the on-disk configuration or the TSF compartment.
        const auto& order = shortcut_config_.input_scheme_order;
        if (shortcut_config_.input_scheme != before_game_scheme_ &&
            (before_game_scheme_ == "english" || order.empty() ||
             std::ranges::find(order, before_game_scheme_) != order.end()) &&
            (!config::is_plugin_input_scheme(before_game_scheme_) || usable_scheme_plugin(before_game_scheme_).ok))
            activate_input_scheme(before_game_scheme_);
        last_composing_scheme_ = std::move(before_game_last_composing_);
        system_keyboard_closed_ = before_game_keyboard_closed_;
        before_game_scheme_.clear();
    }
    if (game) {
        activation_trace("GAME_SCENE_ENTER_OPERATION");
        before_game_scheme_ = shortcut_config_.input_scheme;
        before_game_last_composing_ = last_composing_scheme_;
        before_game_keyboard_closed_ = system_keyboard_closed_;
        game_foreground_ = game;
    }
    // Gameplay is a transient, literal-keyboard override. The underlying input
    // scheme stays intact (including a plugin) until the user changes it in chat.
    sync_preserved_language_key();
    sync_scheme_keyboard_hook();
    update_language_bar();
}

void TextService::toggle_game_scene(HWND expected) {
    if (!expected || expected != game_foreground_) return;
    if (is_agent_mode()) cancel_agent_session();
    clear_composition(); // never type an unfinished chat message into gameplay
    clear_candidate_undo();
    language_space_key_suppressed_ = false;
    scheme_picker_escape_suppressed_ = false;
    alt_code_numpad_down_mask_ = 0;
    game_input_scene_ = !game_input_scene_;
    game_chat_reported_ = 0;
    if (std::exchange(game_typing_only_, false)) {
        recent_language_context_.clear();
        recent_language_input_.clear();
    }
    activation_trace(game_input_scene_ ? "GAME_SCENE_SWITCH_INPUT" : "GAME_SCENE_SWITCH_OPERATION");
    game_notice_lifetime_.request(GetTickCount64());
    sync_preserved_language_key();
    update_language_bar();
    if (game_input_scene_) queue_focused_edit_prefetch();
    show_game_scene_notice(game_input_scene_, expected);
}

std::optional<bool> TextService::route_game_key(WPARAM key, LPARAM flags, bool released, bool test_only) {
    if (!game_scene_active()) return {};
    const auto slot = game_press_slot(key, flags);
    if (!released && was_key_down(flags) && slot && game_owned_keys_.test(*slot) &&
        (game_operation() || game_gesture_key_)) return true;
    if (game_gesture_key_) {
        if (key != game_gesture_key_) return false; // held gesture never cascades to an ordinary shortcut
        if (released && !test_only) game_gesture_key_ = 0;
        return true; // including auto-repeat and key-up after either modifier is released
    }
    // The hot path for movement keys does not parse binding strings, allocate,
    // inspect edit metadata or invoke any plugin.
    const auto matches = [&] {
        for (const auto& chord : game_chords_) {
            if (chord.uVKey != key || key_down(VK_LWIN) || key_down(VK_RWIN)) continue;
            const UINT modifiers = (key_down(VK_CONTROL) ? TF_MOD_CONTROL : 0U) |
                (key_down(VK_SHIFT) ? TF_MOD_SHIFT : 0U) | (key_down(VK_MENU) ? TF_MOD_ALT : 0U);
            if (modifiers == chord.uModifiers) return true;
        }
        return false;
    };
    if (!released && matches()) {
        if (!test_only && !(static_cast<ULONG_PTR>(flags) & (1ULL << 30))) {
            game_gesture_key_ = key;
            toggle_game_scene(game_foreground_);
        }
        return true;
    }
    if (game_operation()) return false;
    // Do not turn a movement key held before entering chat into text mid-press.
    if (!released && was_key_down(flags) && slot && !game_owned_keys_.test(*slot)) return false;
    return {};
}

HRESULT TextService::OnTestKeyDown(ITfContext* context, WPARAM key, LPARAM flags, BOOL* eaten) { activation_trace("OnTestKeyDown", S_OK, context);
    if (eaten == nullptr) return E_POINTER;
    if (!game_operation()) refresh_shortcut_config();
    refresh_game_scene();
    if (auto claim = route_game_key(key, flags, false, true)) { *eaten = *claim; return S_OK; }
    observe_pinyin_cursor_hold_key(key, flags);
    if (observe_candidate_undo_key(context, key, flags)) { *eaten = FALSE; return S_OK; }
    if (!scheme_keyboard_hook_ && (is_control_key(key) || key == VK_SPACE)) sync_scheme_keyboard_hook();
    if (key == VK_SPACE) activation_trace("SCHEME_SPACE_TSF_TEST", scheme_picker_shortcut(key) ? S_OK : S_FALSE, context);
    if (key == VK_SPACE && (key_down(VK_LWIN) || key_down(VK_RWIN))) {
        cancel_scheme_picker(); *eaten = FALSE; return S_OK;
    }
    if (scheme_picker_shortcut(key) || (scheme_picker_.showing() && key == VK_ESCAPE)) { *eaten = TRUE; return S_OK; }
    if (scheme_picker_.showing() && !is_control_key(key)) cancel_scheme_picker();
    if (agent_trust_pending_ && !command_modifier_down() && !key_down(VK_SHIFT) &&
        (key == '1' || key == '2' || key == VK_ESCAPE ||
        key == VK_SPACE || key == VK_RETURN)) { *eaten = TRUE; return S_OK; }
    if (!game_typing_only_ && selection_assistant_.test(context, key, flags)) { *eaten = TRUE; return S_OK; }
    if (selection_assistant_.active() && !(is_control_key(key) && scheme_picker_binding_enabled())) clear_composition();
    *eaten = (plugin_scheme_selected() ? plugin_should_eat_key(context, key, flags)
                                     : should_eat_key(key)) ? TRUE : FALSE;
    if(*eaten && !plugin_scheme_selected() && context && !plugin_context_allowed(context,nullptr,true)) *eaten=FALSE;
    // A repeat after an owned Space/number committed the last candidate still
    // belongs to this press even though the preedit no longer claims new presses.
    if (!*eaten && game_input_scene_ && was_key_down(flags)) {
        const auto slot = game_press_slot(key, flags);
        if (slot && game_owned_keys_.test(*slot)) *eaten = TRUE;
    }
    return S_OK;
}

HRESULT TextService::OnKeyDown(ITfContext* context, WPARAM key, LPARAM flags, BOOL* eaten) {
    const auto slot = game_press_slot(key, flags);
    const auto game = game_foreground_;
    const auto epoch = game_session_epoch_;
    if (slot && game && !was_key_down(flags)) game_owned_keys_.reset(*slot);
    const auto hr = handle_key_down(context, key, flags, eaten);
    if (game && game == game_foreground_ && epoch == game_session_epoch_ && slot &&
        hr == S_OK && eaten && game_gesture_key_ != key) {
        if (*eaten && game_input_scene_ && !was_key_down(flags)) game_owned_keys_.set(*slot);
        if (was_key_down(flags) && game_owned_keys_.test(*slot)) *eaten = TRUE;
    }
    return hr;
}

HRESULT TextService::handle_key_down(ITfContext* context, WPARAM key, LPARAM flags, BOOL* eaten) { activation_trace("OnKeyDown", S_OK, context);
    if (eaten == nullptr) return E_POINTER;
    if (!game_operation()) refresh_shortcut_config();
    refresh_game_scene();
    if (auto claim = route_game_key(key, flags, false, false)) { *eaten = *claim; return S_OK; }
    observe_pinyin_cursor_hold_key(key, flags);
    struct InputTimingReset {
        std::uint64_t& value; std::uint64_t previous;
        ~InputTimingReset() { value = previous; }
    } timing_reset{diagnostic_input_started_us_, diagnostic_input_started_us_};
    diagnostic_input_started_us_ = diagnostics::CandidateTiming::instance().active()
        ? diagnostics::timing_now_us() : 0;
    if (observe_candidate_undo_key(context, key, flags)) { *eaten = FALSE; return S_OK; }
    if (!scheme_keyboard_hook_ && (is_control_key(key) || key == VK_SPACE)) sync_scheme_keyboard_hook();
    if (key == VK_SPACE && (key_down(VK_LWIN) || key_down(VK_RWIN))) {
        cancel_scheme_picker(); *eaten = FALSE; return S_OK;
    }
    if (scheme_picker_shortcut(key)) {
        *eaten = TRUE;
        return (static_cast<ULONG_PTR>(flags) & (1ULL << 30)) == 0 ? tap_scheme_picker(context) : S_OK;
    }
    if (scheme_picker_.showing() && !is_control_key(key)) {
        cancel_scheme_picker();
        if (key == VK_ESCAPE) { *eaten = TRUE; return S_OK; }
    }
    if (agent_trust_pending_ && !command_modifier_down() && !key_down(VK_SHIFT) &&
        (key == '1' || key == '2' || key == VK_ESCAPE ||
        key == VK_SPACE || key == VK_RETURN)) {
        *eaten = TRUE;
        if (key == '2' || key == VK_ESCAPE) choose_agent_window_trust(false);
        else if (key == '1' &&
                 (static_cast<ULONG_PTR>(flags) & (1ULL << 30)) == 0)
            choose_agent_window_trust(true);
        return S_OK;
    }
    if (!game_typing_only_ && !(is_control_key(key) && scheme_picker_binding_enabled()) &&
        selection_assistant_.key(context, key, flags)) { *eaten = TRUE; return S_OK; }
    if (plugin_scheme_selected()) return handle_plugin_key(context, key, flags, eaten);
    if (inline_preedit_ && inline_preedit_->take_termination()) clear_composition();
    if (context && inline_preedit_ && inline_preedit_->active()) {
        auto offset = (std::numeric_limits<std::size_t>::max)();
        if (!inline_preedit_->caret_offset(context, client_id_, offset)) clear_composition();
        else if (offset != (std::numeric_limits<std::size_t>::max)()) {
            const auto staged = staged_text();
            staged_cursor_ = staged_candidates_.size();
            if (offset < staged.size()) {
                std::size_t begin = 0;
                for (std::size_t i = 0; i < staged_candidates_.size(); ++i) {
                    const auto end = begin + staged_candidates_[i].text.size();
                    if (offset < end) { staged_cursor_ = offset - begin < (end - begin) / 2 ? i : i + 1; break; }
                    begin = end;
                }
            } else input_cursor_ = input_cursor_for_preview_index(input_buffer_,
                segmented_input_.empty() ? input_buffer_ : segmented_input_, offset - staged.size());
        }
    }
    *eaten = should_eat_key(key) ? TRUE : FALSE;
    std::optional<bool> previous_number;
    const bool starting_ranked_pinyin = !has_composition() && key >= 'A' && key <= 'Z' &&
        shortcut_config_.input_scheme == "full_pinyin" && shortcut_config_.model_ranking_enabled;
    if (*eaten && context && !plugin_context_allowed(context, nullptr, true,
            starting_ranked_pinyin ? &previous_number : nullptr)) {
        clear_composition(); *eaten=FALSE;
    }
    if (!*eaten) return S_OK;
    if (agent_trust_pending_) choose_agent_window_trust(false);
    if (context != nullptr) update_candidate_anchor(context);

    if (unicode_palette_visible_) {
        const bool previous = key == VK_PRIOR || key == VK_OEM_4 ||
            (shortcut_config_.previous_page_shortcut_enabled &&
             shortcut_matches(shortcut_config_.previous_page_shortcuts, key)) ||
            (shortcut_config_.expanded_previous_page_shortcut_enabled &&
             shortcut_matches(shortcut_config_.expanded_previous_page_shortcuts, key));
        const bool next = key == VK_NEXT || key == VK_OEM_6 ||
            (shortcut_config_.next_page_shortcut_enabled &&
             shortcut_matches(shortcut_config_.next_page_shortcuts, key)) ||
            (shortcut_config_.expanded_next_page_shortcut_enabled &&
             shortcut_matches(shortcut_config_.expanded_next_page_shortcuts, key));
        if (key == VK_ESCAPE) {
            toggle_unicode_palette();
            return S_OK;
        }
        if (previous || next) {
            change_unicode_palette_page(previous ? -1 : 1);
            return S_OK;
        }
    }

    if (shortcut_config_.input_scheme == "full_pinyin" &&
        shortcut_config_.correction_shortcut_enabled &&
        shortcut_matches(shortcut_config_.correction_shortcuts, key)) {
        correction_enabled_ = !correction_enabled_;
        if (!input_buffer_.empty()) {
            // A mode change is intentional, so immediately discard any
            // corrected preview from the previous mode. The response will
            // replace this raw snapshot with the strict source segmentation.
            segmented_input_ = input_buffer_;
            candidates_.clear();
            candidate_consumed_.clear();
            candidate_groups_.clear();
            candidate_failure_detail_.clear();
            candidate_page_ = 0;
            has_more_candidates_ = false;
            ++context_generation_;
            queue_candidate_request();
        }
    } else if (shortcut_config_.language_shortcut_enabled &&
               shortcut_matches(shortcut_config_.language_shortcuts, key)) {
        return toggle_language_mode(context);
    } else if (shortcut_config_.punctuation_shortcut_enabled &&
               shortcut_matches(shortcut_config_.punctuation_shortcuts, key)) {
        chinese_punctuation_enabled_ = !chinese_punctuation_enabled_;
        return S_OK;
    } else if (is_agent_mode() &&
               (key == VK_RETURN || key == VK_SPACE)) {
        if (input_buffer_ == L"v" && staged_candidates_.empty() &&
            !agent_response_visible_ && !agent_request_submitted_) {
            cancel_agent_session();
            if (context == nullptr) return E_UNEXPECTED;
            const HRESULT committed = commit_text(context, L"v");
            if (FAILED(committed)) return committed;
            clear_composition();
            return S_OK;
        }
        if (agent_response_visible_ && !agent_commands_.empty() && key == VK_SPACE) {
            const auto selected = candidate_shortcut_index(0);
            if (!selected || *selected >= agent_commands_.size()) return S_OK;
            if (agent_commands_[*selected].high_risk) {
                agent_status_ = agent::Status::error;
                agent_message_ = L"高风险指令必须在第三方 Agent 内单独确认";
                update_candidate_window();
                return S_OK;
            }
            select_agent_command(*selected);
        } else if (input_buffer_.size() > 1 || !staged_candidates_.empty()) {
            queue_agent_action(agent::Action::submit);
        }
        return S_OK;
    } else if (has_composition() && shortcut_config_.raw_input_shortcut_enabled &&
               shortcut_matches(shortcut_config_.raw_input_shortcuts, key)) {
        if (context != nullptr) return staged_candidates_.empty()
            ? commit_raw_input(context) : commit_pending_composition(context);
        clear_composition();
    } else if (has_composition() && shortcut_config_.cursor_left_shortcut_enabled &&
               shortcut_matches(shortcut_config_.cursor_left_shortcuts, key)) {
        move_pinyin_cursor_from_shortcut(-1, key, flags);
    } else if (has_composition() && shortcut_config_.cursor_right_shortcut_enabled &&
               shortcut_matches(shortcut_config_.cursor_right_shortcuts, key)) {
        move_pinyin_cursor_from_shortcut(1, key, flags);
    } else if (!input_buffer_.empty() && shortcut_config_.previous_page_shortcut_enabled &&
               shortcut_matches(shortcut_config_.previous_page_shortcuts, key)) {
        move_candidate_page_from_shortcut(-1);
    } else if (!input_buffer_.empty() && shortcut_config_.next_page_shortcut_enabled &&
               shortcut_matches(shortcut_config_.next_page_shortcuts, key)) {
        move_candidate_page_from_shortcut(1);
    } else if (!input_buffer_.empty() && shortcut_config_.expanded_previous_page_shortcut_enabled &&
               shortcut_matches(shortcut_config_.expanded_previous_page_shortcuts, key)) {
        move_expanded_page(-1);
    } else if (!input_buffer_.empty() && shortcut_config_.expanded_next_page_shortcut_enabled &&
               shortcut_matches(shortcut_config_.expanded_next_page_shortcuts, key)) {
        move_expanded_page(1);
    } else if (chinese_mode_ && shortcut_config_.input_scheme == "full_pinyin" &&
               !input_buffer_.empty() && shortcut_config_.separator_shortcut_enabled &&
               shortcut_matches(shortcut_config_.separator_shortcuts, key)) {
        if (input_buffer_.size() >= kMaximumPinyinInputLength) return S_OK;
        if (staged_cursor_ < staged_candidates_.size()) restore_staged_suffix(staged_cursor_);
        input_cursor_ = std::min(input_cursor_, input_buffer_.size());
        const auto syntax_at = [this](const std::size_t at) {
            return at < input_buffer_.size() && input_buffer_[at] == L'\'' &&
                (apostrophe_is_separator() || std::find(manual_breaks_.begin(), manual_breaks_.end(), at) != manual_breaks_.end());
        };
        if ((input_cursor_ > 0 && syntax_at(input_cursor_ - 1)) || syntax_at(input_cursor_)) return S_OK;
        insert_composition_character(L'\'', true);
        candidate_page_ = 0;
        has_more_candidates_ = false;
        ++context_generation_;
        queue_candidate_request();
    } else if (key >= 'A' && key <= 'Z') {
        if (input_buffer_.size() >= kMaximumPinyinInputLength) return S_OK;
        if (previous_number) {
            const auto last_was_number = engine::ranking_context_ends_in_number(std::wstring_view(recent_language_context_));
            if (*previous_number && !last_was_number) append_ranking_language_context(recent_language_context_, L"0");
            if (!*previous_number && last_was_number) recent_language_context_.clear();
            if (*previous_number || last_was_number) recent_language_input_.clear();
        }
        if (is_agent_mode() && agent_response_visible_) {
            if (!agent_message_.empty()) {
                input_buffer_ = L"v";
                input_cursor_ = 1;
            }
            segmented_input_.clear();
            candidates_.clear();
            candidate_consumed_.clear();
            candidate_groups_.clear();
            agent_commands_.clear();
            agent_message_.clear();
            agent_executing_command_.clear();
            agent_response_visible_ = false;
        }
        if (staged_cursor_ < staged_candidates_.size())
            restore_staged_suffix(staged_cursor_);
        const bool shift = key_down(VK_SHIFT);
        const bool caps_lock = (GetKeyState(VK_CAPITAL) & 1) != 0;
        const wchar_t base = shift != caps_lock ? L'A' : L'a';
        const wchar_t character = static_cast<wchar_t>(base + (key - 'A'));
        insert_composition_character(character);
        // Keep the last confirmed segmentation visible until the new parse and
        // candidates arrive together. Editing that snapshot in place prevents
        // the preview from briefly falling back to completely unsegmented input.
        // Expansion belongs to the composition, not to any one request.
        candidate_page_ = 0;
        has_more_candidates_ = false;
        ++context_generation_;
        queue_candidate_request();
    } else if (key == VK_OEM_7 && apostrophe_is_separator() && !key_down(VK_SHIFT) && !input_buffer_.empty() &&
               input_buffer_.size() < kMaximumPinyinInputLength) {
        if (staged_cursor_ < staged_candidates_.size())
            restore_staged_suffix(staged_cursor_);
        input_cursor_ = std::min(input_cursor_, input_buffer_.size());
        const bool left_separator = input_cursor_ > 0 &&
                                    input_buffer_[input_cursor_ - 1] == L'\'';
        const bool right_separator = input_cursor_ < input_buffer_.size() &&
                                     input_buffer_[input_cursor_] == L'\'';
        if (left_separator || right_separator) return S_OK;
        insert_composition_character(L'\'', true);
        candidate_page_ = 0;
        has_more_candidates_ = false;
        ++context_generation_;
        queue_candidate_request();
    } else if (zero_candidate_.handles(key)) {
        return zero_candidate_.choose(context);
    } else if (symbol_composition_enabled() && has_composition() && !command_modifier_down() &&
               composition_symbol_for_key(key).has_value()) {
        const auto symbol = composition_symbol_for_key(key, true);
        if (!symbol || input_buffer_.size() + symbol->size() > kMaximumPinyinInputLength) return S_OK;
        if (staged_cursor_ < staged_candidates_.size()) restore_staged_suffix(staged_cursor_);
        for (const auto c : *symbol) insert_composition_character(c);
        candidate_page_ = 0;
        has_more_candidates_ = false;
        ++context_generation_;
        queue_candidate_request();
    } else if (chinese_punctuation_enabled_ && !command_modifier_down() &&
               chinese_punctuation_for_key(key).has_value()) {
        const auto punctuation = chinese_punctuation_for_key(key, true);
        if (!punctuation.has_value()) return E_UNEXPECTED;
        if (context == nullptr) return E_UNEXPECTED;
        if (!input_buffer_.empty() && candidate_request_pending_) {
            defer_punctuation(*punctuation, context);
            return S_OK;
        }
        if (!input_buffer_.empty() && !candidate_request_pending_ && !candidates_.empty()) {
            const auto index = candidate_shortcut_index(0);
            if (index) return commit_candidate(context, *index, *punctuation);
            return S_OK;
        }
        if (!input_buffer_.empty()) {
            const std::wstring raw = input_buffer_ + *punctuation;
            clear_composition();
            return commit_text(context, raw);
        }
        return commit_text(context, *punctuation);
    } else if (key == VK_BACK) {
        const bool was_agent_mode = is_agent_mode();
        if (was_agent_mode && (agent_request_pending_ || agent_response_visible_) &&
            !agent_last_submitted_pinyin_.empty()) {
            const std::wstring restored_pinyin =
                std::exchange(agent_last_submitted_pinyin_, {});
            // This is a local edit rollback, not a session cancellation. Keep
            // the session id so the restored request can be edited and sent
            // again as the next turn. Queuing the candidate request below
            // interrupts local polling of the old response without emitting
            // cancel(session_id) to the third-party Agent.
            input_buffer_ = L"v" + restored_pinyin;
            input_cursor_ = input_buffer_.size();
            staged_candidates_.clear();
            staged_cursor_ = 0;
            segmented_input_.clear();
            candidates_.clear();
            candidate_consumed_.clear();
            candidate_groups_.clear();
            candidate_failure_detail_.clear();
            candidate_page_ = 0;
            has_more_candidates_ = false;
            candidate_request_pending_ = false;
            candidates_expanded_ = false;
            hovered_target_.reset();
            pressed_target_.reset();
            agent_status_ = agent::Status::agent_mode;
            agent_message_.clear();
            agent_executing_command_.clear();
            agent_response_visible_ = false;
            ++context_generation_;
            queue_candidate_request();
            return S_OK;
        }
        std::optional<std::size_t> restored_staged_cursor;
        if (was_agent_mode && !staged_candidates_.empty() &&
            staged_cursor_ == staged_candidates_.size() && input_cursor_ == 1) {
            // In Agent mode input cursor 1 is the boundary immediately after
            // the reserved `v` and all staged candidates. Backspace at that
            // visual boundary targets the last staged candidate, not `v`.
            restored_staged_cursor = staged_candidates_.size() - 1;
        } else if (input_cursor_ == 0 && staged_cursor_ > 0) {
            restored_staged_cursor = staged_cursor_ - 1;
        }
        if (restored_staged_cursor.has_value()) {
            const auto restored_cursor = *restored_staged_cursor;
            const auto restored_length = staged_candidates_[restored_cursor].source_input.size();
            const bool agent_prefix = !input_buffer_.empty() &&
                                      input_buffer_.front() == L'v';
            restore_staged_suffix(restored_cursor);
            input_cursor_ = std::min(
                restored_length + static_cast<std::size_t>(agent_prefix),
                input_buffer_.size());
            candidate_page_ = 0;
            has_more_candidates_ = false;
            ++context_generation_;
            queue_candidate_request();
            return S_OK;
        }
        const auto erased = input_cursor_ == 0 ? 0 : std::min(input_cursor_, input_buffer_.size()) - 1;
        if (!erase_before_pinyin_cursor(
                input_buffer_, segmented_input_, input_cursor_)) return S_OK;
        std::erase(manual_breaks_, erased);
        for (auto& offset : manual_breaks_) if (offset > erased) --offset;
        candidate_page_ = 0;
        has_more_candidates_ = false;
        ++context_generation_;
        if (was_agent_mode && (input_buffer_.empty() || input_buffer_.front() != L'v'))
            cancel_agent_session();
        if (input_buffer_.empty()) clear_composition();
        else queue_candidate_request();
    } else if (key == VK_ESCAPE) {
        cancel_agent_session();
        clear_composition();
    } else if (candidates_expanded_ && (key == VK_NEXT || key == VK_OEM_6)) {
        move_expanded_page(1);
    } else if (candidates_expanded_ && (key == VK_PRIOR || key == VK_OEM_4)) {
        move_expanded_page(-1);
    } else if (!candidates_expanded_ &&
               (key == VK_NEXT || key == VK_OEM_6) &&
               (candidate_page_navigation_pending() || has_more_candidates_)) {
        change_candidate_page(1);
    } else if (!candidates_expanded_ &&
               (key == VK_PRIOR || key == VK_OEM_4) && candidate_page_ > 0) {
        change_candidate_page(-1);
    } else if (key == VK_SPACE && input_buffer_.empty() &&
               !staged_candidates_.empty()) {
        if (context != nullptr) return commit_pending_composition(context);
        clear_composition();
    } else if (const auto slot = key == VK_SPACE ? std::optional<std::size_t>{0} : candidate_number_slot(key); slot) {
        if (candidate_request_pending_) defer_candidate_selection(*slot, context, true);
        else if (const auto selected = candidate_shortcut_index(*slot); context && selected) {
            const auto index = *selected;
            if (is_agent_mode() && index < agent_commands_.size()) {
                if (agent_commands_[index].high_risk) {
                    agent_status_ = agent::Status::error;
                    agent_message_ = L"高风险指令必须在第三方 Agent 内单独确认";
                    agent_response_visible_ = true;
                    update_candidate_window();
                    return S_OK;
                }
                select_agent_command(index);
                return S_OK;
            }
            if (is_agent_mode()) return stage_agent_candidate(context, index);
            return commit_candidate(context, index);
        }
    }
    return S_OK;
}

HRESULT TextService::OnTestKeyUp(ITfContext*, const WPARAM key, LPARAM flags, BOOL* eaten) {
    if (eaten == nullptr) return E_POINTER;
    const auto slot = game_press_slot(key, flags);
    if (game_scene_active() && slot && game_owned_keys_.test(*slot)) { *eaten = TRUE; return S_OK; }
    if (auto claim = route_game_key(key, flags, true, true)) { *eaten = *claim; return S_OK; }
    if (key == pinyin_cursor_hold_key()) cancel_pinyin_cursor_hold();
    *eaten = ((is_alt_key(key) && alt_code_preview_active_) ||
              (key == VK_SPACE && scheme_picker_.space_latched())) ? TRUE : FALSE;
    return S_OK;
}

HRESULT TextService::OnKeyUp(ITfContext* context, const WPARAM key, LPARAM flags, BOOL* eaten) { activation_trace("OnKeyUp", S_OK, context);
    if (eaten == nullptr) return E_POINTER;
    const auto slot = game_press_slot(key, flags);
    const bool owned = game_scene_active() && slot && game_owned_keys_.test(*slot);
    if (owned) game_owned_keys_.reset(*slot);
    if (auto claim = route_game_key(key, flags, true, false); claim && !owned) { *eaten = *claim; return S_OK; }
    if (key == pinyin_cursor_hold_key()) cancel_pinyin_cursor_hold();
    if (key == VK_SPACE) {
        *eaten = (owned || scheme_picker_.space_latched()) ? TRUE : FALSE;
        scheme_picker_.release_space();
        return S_OK;
    }
    if (is_control_key(key) && scheme_picker_.showing()) {
        poll_scheme_picker();
        *eaten = FALSE; // modifier release still belongs to the application
        return S_OK;
    }
    if (!is_alt_key(key) || !alt_code_preview_active_) {
        *eaten = owned ? TRUE : FALSE;
        return S_OK;
    }
    *eaten = TRUE;
    const auto symbol = alt_code_symbol(alt_code_digits_);
    finish_alt_code_preview();
    if (!symbol.has_value() || context == nullptr) return S_OK;
    return commit_text(context, *symbol);
}

HRESULT TextService::OnPreservedKey(ITfContext* context, REFGUID guid, BOOL* eaten) {
    if (eaten == nullptr) return E_POINTER;
    refresh_shortcut_config();
    refresh_game_scene();
    if (game_scene_active()) for (const auto& chord : game_chords_) {
        if (IsEqualGUID(guid, game_binding_guid(chord.uVKey))) {
            if (key_down(VK_LWIN) || key_down(VK_RWIN)) { *eaten = FALSE; return S_OK; }
            *eaten = TRUE;
            if (!game_gesture_key_) {
                game_gesture_key_ = chord.uVKey;
                toggle_game_scene(game_foreground_);
            }
            return S_OK;
        }
    }
    if (game_operation() || game_gesture_key_) { *eaten = FALSE; return S_OK; }
    if (IsEqualGUID(guid, kSchemePickerPreservedKeyGuid)) {
        activation_trace("SCHEME_PICKER_PRESERVED_KEY", S_OK, context);
        *eaten = scheme_picker_binding_enabled() && !key_down(VK_LWIN) && !key_down(VK_RWIN) ? TRUE : FALSE;
        return *eaten ? tap_scheme_picker(context) : S_OK;
    }
    if (!IsEqualGUID(guid, kLanguageModePreservedKeyGuid) ||
        !shortcut_config_.language_shortcut_enabled) {
        *eaten = FALSE;
        return S_OK;
    }
    *eaten = TRUE;
    return toggle_language_mode(context);
}

HRESULT TextService::initialize_windows() {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&TextService::window_proc), &module)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    WNDCLASSW message_class{};
    message_class.lpfnWndProc = window_proc;
    message_class.hInstance = module;
    message_class.lpszClassName = kMessageClass;
    if (RegisterClassW(&message_class) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    WNDCLASSW candidate_class = message_class;
    candidate_class.style = 0;
    candidate_class.hbrBackground = nullptr;
    candidate_class.lpszClassName = kCandidateClass;
    if (RegisterClassW(&candidate_class) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    WNDCLASSW shadow_class = candidate_class;
    shadow_class.lpszClassName = kCandidateShadowClass;
    if (RegisterClassW(&shadow_class) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    WNDCLASSW picker_class = candidate_class;
    picker_class.lpszClassName = kSchemePickerClass;
    picker_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    (void)RegisterClassW(&picker_class); // optional UI; on failure the key still switches directly
    message_window_ = CreateWindowExW(0, kMessageClass, L"", 0, 0, 0, 0, 0,
                                      HWND_MESSAGE, nullptr, message_class.hInstance, this);
    if (message_window_ == nullptr) return HRESULT_FROM_WIN32(GetLastError());
    candidate_shadow_window_ = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_LAYERED |
            WS_EX_TRANSPARENT,
        kCandidateShadowClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
        message_class.hInstance, this);
    if (candidate_shadow_window_ == nullptr) return HRESULT_FROM_WIN32(GetLastError());
    candidate_window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                                            WS_EX_TOPMOST | WS_EX_LAYERED,
                                        kCandidateClass, L"", WS_POPUP,
                                        0, 0, 780, 88, nullptr, nullptr,
                                        message_class.hInstance, this);
    if (candidate_window_ == nullptr) return HRESULT_FROM_WIN32(GetLastError());
    const HRESULT result = initialize_rendering();
    if (FAILED(result)) return result;
    apply_candidate_window_effects();
    return S_OK;
}

void TextService::destroy_windows() noexcept {
    focused_edit_prefetch_queued_ = false;
    cancel_pinyin_cursor_hold();
    cancel_scheme_picker();
    game_notice_lifetime_.clear();
    hide_game_scene_notice();
    if (scheme_picker_window_) DestroyWindow(std::exchange(scheme_picker_window_, nullptr));
    discard_rendering();
    if (candidate_window_ != nullptr) DestroyWindow(candidate_window_);
    if (candidate_shadow_window_ != nullptr) DestroyWindow(candidate_shadow_window_);
    if (message_window_ != nullptr) DestroyWindow(message_window_);
    candidate_window_ = nullptr;
    candidate_shadow_window_ = nullptr;
    message_window_ = nullptr;
}

HRESULT TextService::initialize_rendering() {
    HRESULT result = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_factory_);
    if (FAILED(result)) return result;
    result = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                 reinterpret_cast<IUnknown**>(&dwrite_factory_));
    if (FAILED(result)) {
        discard_rendering();
        return result;
    }

    result = dwrite_factory_->CreateTextFormat(
        L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0F, L"zh-CN",
        &input_text_format_);
    if (SUCCEEDED(result)) {
        result = dwrite_factory_->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.0F, L"zh-CN",
            &candidate_text_format_);
    }
    if (SUCCEEDED(result)) {
        result = dwrite_factory_->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.0F, L"zh-CN",
            &label_text_format_);
    }
    if (FAILED(result)) {
        discard_rendering();
        return result;
    }

    input_text_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    input_text_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    candidate_text_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    candidate_text_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    label_text_format_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    label_text_format_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    label_text_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    return S_OK;
}

HRESULT TextService::ensure_device_resources(SIZE surface_size) {
    surface_size.cx = std::max<LONG>(surface_size.cx, 1);
    surface_size.cy = std::max<LONG>(surface_size.cy, 1);
    if (candidate_window_ == nullptr || d2d_factory_ == nullptr) return E_UNEXPECTED;
    const auto dpi = static_cast<float>(std::max(GetDpiForWindow(candidate_window_), 96U));
    if (render_target_ != nullptr &&
        layered_surface_size_.cx == surface_size.cx &&
        layered_surface_size_.cy == surface_size.cy) {
        render_target_->SetDpi(dpi, dpi);
        return S_OK;
    }
    if (render_target_ != nullptr) discard_device_resources();

    const D2D1_SIZE_U pixel_size = D2D1::SizeU(
        static_cast<UINT32>(surface_size.cx),
        static_cast<UINT32>(surface_size.cy));
    BITMAPINFO bitmap_info{};
    bitmap_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmap_info.bmiHeader.biWidth = static_cast<LONG>(pixel_size.width);
    bitmap_info.bmiHeader.biHeight = -static_cast<LONG>(pixel_size.height);
    bitmap_info.bmiHeader.biPlanes = 1;
    bitmap_info.bmiHeader.biBitCount = 32;
    bitmap_info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    layered_surface_dc_ = CreateCompatibleDC(nullptr);
    if (layered_surface_dc_ == nullptr) return HRESULT_FROM_WIN32(GetLastError());
    layered_surface_bitmap_ = CreateDIBSection(
        layered_surface_dc_, &bitmap_info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (layered_surface_bitmap_ == nullptr || pixels == nullptr) {
        const auto error = GetLastError();
        discard_device_resources();
        return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_NOT_ENOUGH_MEMORY : error);
    }
    layered_surface_pixels_ = pixels;
    layered_surface_previous_bitmap_ =
        SelectObject(layered_surface_dc_, layered_surface_bitmap_);
    if (layered_surface_previous_bitmap_ == nullptr ||
        layered_surface_previous_bitmap_ == HGDI_ERROR) {
        const auto error = GetLastError();
        layered_surface_previous_bitmap_ = nullptr;
        discard_device_resources();
        return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_INVALID_HANDLE : error);
    }
    layered_surface_size_ = {static_cast<LONG>(pixel_size.width),
                             static_cast<LONG>(pixel_size.height)};
    const auto properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    HRESULT result = d2d_factory_->CreateDCRenderTarget(&properties, &render_target_);
    if (FAILED(result)) {
        discard_device_resources();
        return result;
    }
    const RECT surface_bounds{0, 0, layered_surface_size_.cx, layered_surface_size_.cy};
    result = render_target_->BindDC(layered_surface_dc_, &surface_bounds);
    if (FAILED(result)) {
        discard_device_resources();
        return result;
    }

    const auto create_brush = [this](const D2D1_COLOR_F color,
                                     ID2D1SolidColorBrush** brush) {
        return render_target_->CreateSolidColorBrush(color, brush);
    };
    const auto theme_color = [](const plugin::CandidateThemeColor color) {
        return D2D1::ColorF(color.rgb, color.opacity);
    };
    result = create_brush(theme_color(candidate_theme_.background), &background_brush_);
    if (SUCCEEDED(result))
        result = create_brush(theme_color(candidate_theme_.border), &border_brush_);
    if (SUCCEEDED(result))
        result = create_brush(theme_color(candidate_theme_.divider), &divider_brush_);
    if (SUCCEEDED(result))
        result = create_brush(theme_color(candidate_theme_.candidate_text), &text_brush_);
    if (SUCCEEDED(result))
        result = create_brush(theme_color(candidate_theme_.secondary_text.value_or(plugin::CandidateThemeColor{
            candidate_theme_.candidate_text.rgb, candidate_theme_.candidate_text.opacity * 0.64F})), &secondary_text_brush_);
    if (SUCCEEDED(result))
        result = create_brush(D2D1::ColorF(candidate_light_palette_ ? 0x707070 : 0xa6a6a6,
            candidate_theme_.candidate_text.opacity), &preview_text_brush_);
    if (SUCCEEDED(result))
        result = create_brush(theme_color(candidate_theme_.pinyin_text), &accent_brush_);
    if (SUCCEEDED(result))
        result = create_brush(theme_color(candidate_theme_.candidate_block), &highlight_brush_);
    if (SUCCEEDED(result))
        result = create_brush(theme_color(candidate_theme_.candidate_number),
                              &strict_accent_brush_);
    const auto extension_brush = [&](const auto& color, const plugin::CandidateThemeColor fallback,
                                      ID2D1SolidColorBrush** brush) {
        if (SUCCEEDED(result)) result = create_brush(theme_color(color.value_or(fallback)), brush);
    };
    extension_brush(candidate_theme_.candidate_badge, candidate_theme_.border, &candidate_badge_brush_);
    extension_brush(candidate_theme_.selected_page,
        {candidate_theme_.candidate_block.rgb, candidate_theme_.candidate_block.opacity * 0.70F}, &selected_page_brush_);
    extension_brush(candidate_theme_.hover_block, candidate_theme_.candidate_block, &hover_brush_);
    extension_brush(candidate_theme_.pressed_block, candidate_theme_.candidate_block, &pressed_brush_);
    extension_brush(candidate_theme_.button_background, {candidate_theme_.candidate_block.rgb, 0}, &button_background_brush_);
    extension_brush(candidate_theme_.button_border, candidate_theme_.border, &button_border_brush_);
    extension_brush(candidate_theme_.button_text, candidate_theme_.candidate_text, &button_text_brush_);
    extension_brush(candidate_theme_.caret, candidate_theme_.pinyin_text, &caret_brush_);
    if (FAILED(result)) discard_device_resources();
    return result;
}

void TextService::discard_device_resources() noexcept {
    release_interface(candidate_badge_brush_);
    release_interface(selected_page_brush_);
    release_interface(hover_brush_);
    release_interface(pressed_brush_);
    release_interface(button_background_brush_);
    release_interface(button_border_brush_);
    release_interface(button_text_brush_);
    release_interface(caret_brush_);
    release_interface(strict_accent_brush_);
    release_interface(highlight_brush_);
    release_interface(accent_brush_);
    release_interface(secondary_text_brush_);
    release_interface(preview_text_brush_);
    release_interface(text_brush_);
    release_interface(divider_brush_);
    release_interface(border_brush_);
    release_interface(background_brush_);
    release_interface(render_target_);
    if (layered_surface_dc_ != nullptr && layered_surface_previous_bitmap_ != nullptr)
        SelectObject(layered_surface_dc_, layered_surface_previous_bitmap_);
    layered_surface_previous_bitmap_ = nullptr;
    if (layered_surface_bitmap_ != nullptr) DeleteObject(layered_surface_bitmap_);
    layered_surface_bitmap_ = nullptr;
    layered_surface_pixels_ = nullptr;
    if (layered_surface_dc_ != nullptr) DeleteDC(layered_surface_dc_);
    layered_surface_dc_ = nullptr;
    layered_surface_size_ = {};
}

void TextService::discard_rendering() noexcept {
    discard_device_resources();
    release_interface(label_text_format_);
    release_interface(candidate_text_format_);
    release_interface(input_text_format_);
    release_interface(dwrite_factory_);
    release_interface(d2d_factory_);
}

void TextService::apply_candidate_window_effects() noexcept {
    if (candidate_window_ == nullptr) return;
    // The bitmap owns the rounded, per-pixel alpha surface. Asking DWM for a
    // client backdrop behind a layered HWND introduces an opaque black plate.
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(candidate_window_, DWMWA_WINDOW_CORNER_PREFERENCE,
                          &corners, sizeof(corners));
    const COLORREF border_color = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(candidate_window_, DWMWA_BORDER_COLOR,
                          &border_color, sizeof(border_color));
}

std::wstring_view TextService::candidate_display_text(std::wstring_view text, const std::size_t row_index) const {
    // Projection retains the complete commit text. Only presentation omits
    // repeated segment delimiters after the first candidate in each page/row.
    if (!candidate_symbol_preview_ || row_index == 0 || is_agent_mode() || plugin_scheme_selected()) return text;
    constexpr std::wstring_view strong = L",.;:!?，。；：！？、\n\r";
    const auto last = text.find_last_not_of(strong);
    return last == std::wstring_view::npos ? text : text.substr(0, last + 1);
}

std::optional<TextService::PreviewContainerLayout> TextService::layout_following_previews(const float width) const {
    if (candidates_expanded_ || following_previews_.empty() || alt_code_preview_active_ || unicode_palette_visible_)
        return std::nullopt;
    const auto wrap = std::max<std::size_t>(1, shortcut_config_.candidate_wrap_length);
    float first_height = kCandidateItemHeightDip;
    for (std::size_t i = 0; i < std::min(candidates_.size(), candidate_page_width()); ++i)
        first_height = std::max(first_height, wrapped_candidate_height(candidate_display_text(candidates_[i], i), wrap));
    PreviewContainerLayout layout;
    layout.left = kPreviewContainerInsetDip;
    layout.right = std::max(layout.left, width - kPreviewContainerInsetDip);
    layout.top = (candidate_preview_visible() ? kHeaderHeightDip : 0.0F) + 8.0F + first_height + kPreviewContainerGapDip;
    layout.bottom = layout.top + 2.0F * kPreviewContainerVerticalPaddingDip;
    for (const auto& row : following_previews_) {
        float height = kCandidateItemHeightDip;
        for (std::size_t i = 0; i < row.candidates.size(); ++i)
            height = std::max(height, wrapped_candidate_height(candidate_display_text(row.candidates[i], i), wrap));
        if (!layout.row_heights.empty()) layout.bottom += kCandidateRowGapDip;
        layout.row_heights.push_back(height);
        layout.bottom += height;
    }
    return layout;
}

SIZE TextService::desired_candidate_window_size() const {
    const UINT dpi = candidate_window_ == nullptr
                         ? 96U
                         : std::max(GetDpiForWindow(candidate_window_), 96U);
    const auto page_size = candidate_page_width();
    const auto wrap_length = std::max<std::size_t>(
        1, static_cast<std::size_t>(shortcut_config_.candidate_wrap_length));
    if (alt_code_preview_active_) {
        const auto preview_page_size = std::max<std::size_t>(
            2, static_cast<std::size_t>(shortcut_config_.alt_code_preview_page_size));
        const bool has_strict = !alt_code_preview_items_.empty() &&
                                alt_code_preview_items_.front().strict;
        const auto tail_capacity = has_strict ? preview_page_size - 1
                                              : preview_page_size;
        const auto tail_begin = (has_strict ? std::size_t{1} : std::size_t{0}) +
                                alt_code_preview_page_ * tail_capacity;
        std::vector<std::size_t> visible;
        if (has_strict) visible.push_back(0);
        for (std::size_t index = tail_begin;
             index < alt_code_preview_items_.size() &&
             visible.size() < preview_page_size; ++index)
            visible.push_back(index);
        float items_width = 0.0F;
        for (std::size_t shown = 0; shown < visible.size(); ++shown) {
            if (shown != 0) items_width += kCandidateGapDip;
            const auto index = visible[shown];
            const auto& item = alt_code_preview_items_[index];
            const float badge_width = std::max(
                26.0F, measure_text_width(dwrite_factory_, label_text_format_, item.code) +
                           12.0F);
            items_width += badge_width + 19.0F +
                           measure_text_width(dwrite_factory_,
                                              candidate_text_format_, item.result);
        }
        const auto header = std::wstring(L"Alt ＋ ") + alt_code_digits_;
        const float width = std::clamp(
            std::max(kHorizontalPaddingDip * 2.0F +
                         measure_text_width(dwrite_factory_, input_text_format_, header),
                     kHorizontalPaddingDip * 2.0F + items_width),
            kCandidateWindowMinWidthDip, kCandidateWindowMaxWidthDip);
        return SIZE{dips_to_pixels(width, dpi),
                    dips_to_pixels(kHeaderHeightDip + 16.0F +
                                       kCandidateItemHeightDip, dpi)};
    }
    if (unicode_palette_visible_ && !unicode_palette_.categories.empty()) {
        const float width = kHorizontalPaddingDip * 2.0F +
                            kUnicodeCellSizeDip * kUnicodeItemsPerRow;
        const float height = kHeaderHeightDip + 8.0F + kUnicodeCategoryHeightDip +
                             9.0F + kUnicodeVisibleRows * kUnicodeCellSizeDip + 8.0F;
        return SIZE{dips_to_pixels(width, dpi), dips_to_pixels(height, dpi)};
    }
    const auto row_height = [this, wrap_length](const std::size_t begin,
                                                const std::size_t end) {
        float height = kCandidateItemHeightDip;
        for (std::size_t index = begin; index < end; ++index)
            height = std::max(height,
                              wrapped_candidate_height(candidate_display_text(candidates_[index], index - begin), wrap_length));
        return height;
    };
    float content_height = kCandidateItemHeightDip;
    if (!candidates_.empty() && candidates_expanded_) {
        const auto visible_end = std::min(expanded_pages_.count_pages(candidates_.size(), page_size),
            expanded_pages_.first_visible + kExpandedVisibleRows);
        content_height = 0.0F;
        std::size_t rows = 0;
        for (std::size_t row = expanded_pages_.first_visible; row < visible_end; ++row) {
            if (rows++ != 0) content_height += kCandidateRowGapDip;
            content_height += row_height(expanded_pages_.begin(row, candidates_.size(), page_size),
                expanded_pages_.end(row, candidates_.size(), page_size));
        }
    } else if (!candidates_.empty()) {
        content_height = row_height(0, std::min(candidates_.size(), page_size));
    }
    const auto preview_container = layout_following_previews(kCandidateWindowMinWidthDip);
    const float height = preview_container ? preview_container->bottom + 8.0F
                                          : (candidate_preview_visible() ? kHeaderHeightDip : 0.0F) + 16.0F + content_height;
    const float inline_unicode_width = !candidate_preview_visible() && !unicode_palette_.categories.empty()
        ? kUnicodeEntryWidthDip + kControlGapDip : 0.0F;
    const float controls_width = inline_unicode_width + (candidates_expanded_ && !plugin_scheme_selected()
                                     ? kExpandButtonWidthDip
                                     : kButtonWidthDip * 2.0F + kExpandButtonWidthDip +
                                           kControlGapDip * 2.0F);
    const bool partitioned = !plugin_scheme_selected() && page_size >= 4 &&
        candidate_groups_.size() == candidates_.size();
    const auto item_width = [this, wrap_length](const std::size_t index) {
        const auto width = candidate_page_width();
        const auto row = expanded_pages_.page_for(index, candidates_.size(), width);
        const auto slot = index - expanded_pages_.begin(row, candidates_.size(), width);
        const auto display = wrapped_candidate_text(candidate_display_text(candidates_[index], slot), wrap_length);
        return kCandidatePillBaseWidthDip +
               measure_text_width(dwrite_factory_, candidate_text_format_, display);
    };
    const auto row_width = [this, partitioned, &item_width](const std::size_t begin,
                                                            const std::size_t end) {
        float width = 0.0F;
        for (std::size_t index = begin; index < end; ++index) {
            if (index != begin) {
                const bool group_boundary = partitioned &&
                    candidate_groups_[index] != candidate_groups_[index - 1];
                width += group_boundary ? kCandidateGroupGapDip : kCandidateGapDip;
            }
            width += item_width(index);
        }
        return width;
    };
    float candidates_width = 0.0F;
    if (candidates_.empty()) {
        const auto status = is_agent_mode() && !agent_response_visible_ && input_buffer_.size() <= 1
            ? (staged_candidates_.empty()
                ? std::wstring_view(L"v 模式：继续输入agent请求")
                : std::wstring_view(L"完整选词后自动发送；Enter/空格直接发送"))
            : is_agent_mode() && agent_response_visible_
            ? (!agent_executing_command_.empty()
                ? std::wstring_view(agent_executing_command_)
                : agent_request_pending_ ? std::wstring_view(L"正在等待 Agent…")
                                         : std::wstring_view(L"暂无候选指令"))
            : input_buffer_.empty() && !staged_candidates_.empty()
            ? std::wstring_view(L"按 Enter 或空格上屏")
            : candidate_status_text(candidate_request_pending_,
                                    candidate_request_failed_,
                                    candidate_failure_detail_);
        candidates_width = kCandidatePillBaseWidthDip +
                           measure_text_width(dwrite_factory_, candidate_text_format_, status);
    } else if (candidates_expanded_) {
        for (std::size_t row = 0; row < expanded_pages_.count_pages(candidates_.size(), page_size); ++row) {
            const auto begin = expanded_pages_.begin(row, candidates_.size(), page_size);
            const auto end = expanded_pages_.end(row, candidates_.size(), page_size);
            candidates_width = std::max(candidates_width, row_width(begin, end));
        }
    } else {
        candidates_width = row_width(0, std::min(candidates_.size(), page_size));
    }
    float following_width = 0.0F;
    if (preview_container)
        for (const auto& row : following_previews_) {
            float width = 0.0F;
            for (std::size_t i = 0; i < row.candidates.size(); ++i) {
                if (i != 0) width += row.groups.size() == row.candidates.size() &&
                    row.groups[i] != row.groups[i - 1] ? kCandidateGroupGapDip : kCandidateGapDip;
                width += kCandidatePillBaseWidthDip + measure_text_width(dwrite_factory_, candidate_text_format_,
                    wrapped_candidate_text(candidate_display_text(row.candidates[i], i), wrap_length));
            }
            following_width = std::max(following_width, width);
        }
    const std::wstring agent_preview = agent_preview_text();
    const std::wstring reading = agent_preview.empty()
        ? composition_preview() : agent_preview;
    const auto zero = zero_candidate_.text();
    const float preview_width = candidate_preview_visible() ? kHorizontalPaddingDip * 2.0F +
        (zero.empty() || !inline_preedit_ || !inline_preedit_->active() ? measure_text_width(dwrite_factory_, input_text_format_, reading) : 0.0F) +
        (zero.empty() ? 0.0F : zero_candidate_width(zero) + kCandidateGapDip) +
        (unicode_palette_.categories.empty()
             ? 0.0F : kUnicodeEntryWidthDip + kCandidateGapDip) : 0.0F;
    const float candidate_row_width = kHorizontalPaddingDip * 2.0F + candidates_width +
                                      kCandidateControlGapDip + controls_width;
    const float following_container_width = preview_container
        ? following_width + 2.0F * (kPreviewContainerInsetDip + kHorizontalPaddingDip) : 0.0F;
    const float width = std::clamp(std::max({preview_width, candidate_row_width, following_container_width}),
                                   kCandidateWindowMinWidthDip,
                                   kCandidateWindowMaxWidthDip);
    return SIZE{dips_to_pixels(width, dpi),
                dips_to_pixels(height, dpi)};
}

bool TextService::prepare_blurred_candidate_background() noexcept {
    // Don't read back a full-screen game's framebuffer to produce a decorative blur.
    if (game_scene_active() || !candidate_theme_.background_blur_enabled || layered_surface_pixels_ == nullptr ||
        layered_surface_dc_ == nullptr || layered_surface_size_.cx <= 0 ||
        layered_surface_size_.cy <= 0 || candidate_window_ == nullptr)
        return false;

    struct Pixel { std::uint8_t blue, green, red, alpha; };
    const int surface_width = layered_surface_size_.cx;
    const int surface_height = layered_surface_size_.cy;
    const int width = std::clamp<int>(candidate_content_size_.cx, 1, surface_width);
    const int height = std::clamp<int>(candidate_content_size_.cy, 1, surface_height);
    const auto count = static_cast<std::size_t>(surface_width) *
                       static_cast<std::size_t>(surface_height);
    auto* destination = static_cast<Pixel*>(layered_surface_pixels_);

    const UINT dpi = std::max(GetDpiForWindow(candidate_window_), 96U);
    const int radius = std::clamp(
        dips_to_pixels(candidate_theme_.background_blur_radius, dpi), 0, 48);
    if (blurred_candidate_background_.size() != count) {
        // Capture and blur the stable backing canvas, not just the current card.
        // Candidate text and card width can then change without another screen
        // capture, Gaussian pass, or compositor synchronization.
        const float scale = static_cast<float>(dpi) / 96.0F;
        const int shadow_margin = candidate_theme_.shadow_enabled
            ? static_cast<int>(std::ceil(std::max(candidate_theme_.shadow_blur_radius * scale * 0.5F, 0.5F) * 3.0F)) +
                static_cast<int>(std::ceil(std::max(std::abs(candidate_theme_.shadow_offset_x),
                                                  std::abs(candidate_theme_.shadow_offset_y)) * scale)) + 2 : 0;
        const int padding = std::max(radius, shadow_margin);
        const int capture_width = surface_width + padding * 2;
        const int capture_height = surface_height + padding * 2;
        const auto capture_count = static_cast<std::size_t>(capture_width) *
                                   static_cast<std::size_t>(capture_height);

        BITMAPINFO capture_info{};
        capture_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        capture_info.bmiHeader.biWidth = capture_width;
        capture_info.bmiHeader.biHeight = -capture_height;
        capture_info.bmiHeader.biPlanes = 1;
        capture_info.bmiHeader.biBitCount = 32;
        capture_info.bmiHeader.biCompression = BI_RGB;
        HDC capture_dc = CreateCompatibleDC(nullptr);
        if (capture_dc == nullptr) return false;
        void* capture_pixels = nullptr;
        HBITMAP capture_bitmap = CreateDIBSection(
            capture_dc, &capture_info, DIB_RGB_COLORS, &capture_pixels, nullptr, 0);
        if (capture_bitmap == nullptr || capture_pixels == nullptr) {
            if (capture_bitmap != nullptr) DeleteObject(capture_bitmap);
            DeleteDC(capture_dc);
            return false;
        }
        HGDIOBJ capture_previous = SelectObject(capture_dc, capture_bitmap);
        if (capture_previous == nullptr || capture_previous == HGDI_ERROR) {
            DeleteObject(capture_bitmap);
            DeleteDC(capture_dc);
            return false;
        }

        POINT capture_origin = candidate_present_position_;
        if (!candidate_present_geometry_valid_) {
            RECT window_bounds{};
            if (!GetWindowRect(candidate_window_, &window_bounds)) {
                SelectObject(capture_dc, capture_previous);
                DeleteObject(capture_bitmap);
                DeleteDC(capture_dc);
                return false;
            }
            capture_origin = {window_bounds.left, window_bounds.top};
        }
        // Wait for preceding layered presents/hides to reach the compositor.
        // No hide/show or display-affinity toggling is needed for this capture.
        if (FAILED(DwmFlush())) {
            SelectObject(capture_dc, capture_previous);
            DeleteObject(capture_bitmap);
            DeleteDC(capture_dc);
            return false;
        }
        std::vector<BackdropRect> occluders;
        for (const HWND own_window : {candidate_window_, candidate_shadow_window_}) {
            if (own_window == nullptr || !IsWindowVisible(own_window)) continue;
            RECT bounds{};
            if (!GetWindowRect(own_window, &bounds)) {
                SelectObject(capture_dc, capture_previous);
                DeleteObject(capture_bitmap);
                DeleteDC(capture_dc);
                return false;
            }
            occluders.push_back({bounds.left, bounds.top, bounds.right, bounds.bottom});
        }
        HDC screen = GetDC(nullptr);
        if (screen == nullptr) {
            SelectObject(capture_dc, capture_previous);
            DeleteObject(capture_bitmap);
            DeleteDC(capture_dc);
            return false;
        }
        // Do not rely on SRCCOPY excluding layered windows on every compositor.
        // Repair self-occluded pixels from the previous clean capture below.
        const BOOL copied = BitBlt(
            capture_dc, 0, 0, capture_width, capture_height, screen,
            capture_origin.x - padding, capture_origin.y - padding, SRCCOPY);
        ReleaseDC(nullptr, screen);
        if (!copied) {
            SelectObject(capture_dc, capture_previous);
            DeleteObject(capture_bitmap);
            DeleteDC(capture_dc);
            return false;
        }

        const auto* captured = static_cast<const std::uint32_t*>(capture_pixels);
        std::vector<std::uint32_t> clean(captured, captured + capture_count);
        SelectObject(capture_dc, capture_previous);
        DeleteObject(capture_bitmap);
        DeleteDC(capture_dc);
        const BackdropRect capture_bounds{
            static_cast<std::int64_t>(capture_origin.x) - padding,
            static_cast<std::int64_t>(capture_origin.y) - padding,
            static_cast<std::int64_t>(capture_origin.x) - padding + capture_width,
            static_cast<std::int64_t>(capture_origin.y) - padding + capture_height};
        if (!clean_candidate_background_.accept(capture_bounds, clean, occluders)) return false;
        std::vector<Pixel> source(capture_count);
        std::memcpy(source.data(), clean.data(), capture_count * sizeof(Pixel));

        std::vector<Pixel> blurred;
        if (radius > 0) {
            std::vector<Pixel> horizontal(capture_count);
            blurred.resize(capture_count);
            const float sigma = std::max(static_cast<float>(radius) * 0.5F, 0.5F);
            std::vector<float> kernel(static_cast<std::size_t>(radius * 2 + 1));
            float kernel_sum = 0.0F;
            for (int offset = -radius; offset <= radius; ++offset) {
                const float value = std::exp(
                    -0.5F * static_cast<float>(offset * offset) / (sigma * sigma));
                kernel[static_cast<std::size_t>(offset + radius)] = value;
                kernel_sum += value;
            }
            for (auto& value : kernel) value /= kernel_sum;
            for (int y = 0; y < capture_height; ++y) {
                for (int x = 0; x < capture_width; ++x) {
                    float blue = 0.0F, green = 0.0F, red = 0.0F;
                    for (int offset = -radius; offset <= radius; ++offset) {
                        const int sample_x = std::clamp(x + offset, 0, capture_width - 1);
                        const auto& pixel = source[
                            static_cast<std::size_t>(y) * capture_width + sample_x];
                        const float weight =
                            kernel[static_cast<std::size_t>(offset + radius)];
                        blue += pixel.blue * weight;
                        green += pixel.green * weight;
                        red += pixel.red * weight;
                    }
                    auto& pixel = horizontal[
                        static_cast<std::size_t>(y) * capture_width + x];
                    pixel = {
                        static_cast<std::uint8_t>(std::clamp(std::lround(blue), 0L, 255L)),
                        static_cast<std::uint8_t>(std::clamp(std::lround(green), 0L, 255L)),
                        static_cast<std::uint8_t>(std::clamp(std::lround(red), 0L, 255L)),
                        255};
                }
            }
            for (int y = 0; y < capture_height; ++y) {
                for (int x = 0; x < capture_width; ++x) {
                    float blue = 0.0F, green = 0.0F, red = 0.0F;
                    for (int offset = -radius; offset <= radius; ++offset) {
                        const int sample_y = std::clamp(y + offset, 0, capture_height - 1);
                        const auto& pixel = horizontal[
                            static_cast<std::size_t>(sample_y) * capture_width + x];
                        const float weight =
                            kernel[static_cast<std::size_t>(offset + radius)];
                        blue += pixel.blue * weight;
                        green += pixel.green * weight;
                        red += pixel.red * weight;
                    }
                    auto& pixel = blurred[
                        static_cast<std::size_t>(y) * capture_width + x];
                    pixel = {
                        static_cast<std::uint8_t>(std::clamp(std::lround(blue), 0L, 255L)),
                        static_cast<std::uint8_t>(std::clamp(std::lround(green), 0L, 255L)),
                        static_cast<std::uint8_t>(std::clamp(std::lround(red), 0L, 255L)),
                        255};
                }
            }
        } else {
            blurred = std::move(source);
        }

        blurred_candidate_background_.resize(count);
        auto* cached = reinterpret_cast<Pixel*>(blurred_candidate_background_.data());
        for (int y = 0; y < surface_height; ++y) {
            for (int x = 0; x < surface_width; ++x) {
                cached[static_cast<std::size_t>(y) * surface_width + x] =
                    blurred[static_cast<std::size_t>(y + padding) * capture_width +
                            x + padding];
            }
        }
    }

    const auto* backdrop_pixels =
        reinterpret_cast<const Pixel*>(blurred_candidate_background_.data());
    const float scale = static_cast<float>(dpi) / 96.0F;
    const float inset = 0.5F * scale;
    const float corner = 10.0F * scale;
    const float tint_strength = std::clamp(
        candidate_theme_.background.opacity, 0.0F, 1.0F);
    const float tint_red = static_cast<float>((candidate_theme_.background.rgb >> 16) & 0xff);
    const float tint_green = static_cast<float>((candidate_theme_.background.rgb >> 8) & 0xff);
    const float tint_blue = static_cast<float>(candidate_theme_.background.rgb & 0xff);
    std::fill_n(static_cast<std::uint32_t*>(layered_surface_pixels_), count, 0U);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            auto& pixel = destination[
                static_cast<std::size_t>(y) * surface_width + x];
            const auto& backdrop = backdrop_pixels[
                static_cast<std::size_t>(y) * surface_width + x];
            const float coverage = rounded_rect_coverage(
                x + 0.5F, y + 0.5F, inset, inset,
                static_cast<float>(width) - inset,
                static_cast<float>(height) - inset, corner);
            const float red = backdrop.red * (1.0F - tint_strength) +
                              tint_red * tint_strength;
            const float green = backdrop.green * (1.0F - tint_strength) +
                                tint_green * tint_strength;
            const float blue = backdrop.blue * (1.0F - tint_strength) +
                               tint_blue * tint_strength;
            pixel.red = static_cast<std::uint8_t>(std::clamp(
                std::lround(red * coverage), 0L, 255L));
            pixel.green = static_cast<std::uint8_t>(std::clamp(
                std::lround(green * coverage), 0L, 255L));
            pixel.blue = static_cast<std::uint8_t>(std::clamp(
                std::lround(blue * coverage), 0L, 255L));
            pixel.alpha = static_cast<std::uint8_t>(std::clamp(
                std::lround(coverage * 255.0F), 0L, 255L));
        }
    }
    const RECT surface_bounds{0, 0, surface_width, surface_height};
    return SUCCEEDED(render_target_->BindDC(layered_surface_dc_, &surface_bounds));
}

bool TextService::present_candidate_surface() noexcept {
    if (candidate_window_ == nullptr || layered_surface_dc_ == nullptr) return false;
    if (game_scene_active() && (game_operation() || game_overlays_blocked() ||
            GetForegroundWindow() != game_foreground_)) return false;
    POINT destination = candidate_present_position_;
    if (!candidate_present_geometry_valid_) {
        RECT window_bounds{};
        if (!GetWindowRect(candidate_window_, &window_bounds)) return false;
        destination = {window_bounds.left, window_bounds.top};
    }
    POINT source{};
    // Keep the larger DIB as an allocation cache, not as an oversized HWND.
    SIZE layered_size = candidate_content_size_;
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    HDC screen = GetDC(nullptr);
    if (screen == nullptr) return false;
    // UpdateLayeredWindow copies the completed off-screen bitmap and changes
    // the HWND geometry as one compositor operation. The visible window never
    // observes an empty intermediate size.
    candidate_resize_in_progress_ = true;
    const BOOL updated = UpdateLayeredWindow(
        candidate_window_, screen, &destination, &layered_size,
        layered_surface_dc_, &source, 0, &blend, ULW_ALPHA);
    candidate_resize_in_progress_ = false;
    ReleaseDC(nullptr, screen);
    if (!updated) return false;
    // WS_EX_TOPMOST places the window in the topmost band at creation, but
    // another topmost foreground window can subsequently cover it. Publishing
    // a layered bitmap does not restore Z order. In a composited game, present
    // above the host once per show without reordering it on every painted frame.
    const HWND host = GetForegroundWindow();
    if (foreground_focus_) bind_candidate_owner(candidate_window_, candidate_shadow_window_, host);
    const bool shown = SetWindowPos(candidate_window_, HWND_TOPMOST, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | candidate_show_flags(game_scene_active(),
                            IsWindowVisible(candidate_window_) != FALSE)) != FALSE;
    if (shown && message_window_ && !candidate_order_timer_)
        candidate_order_timer_ = SetTimer(message_window_, kCandidateWindowOrderTimer, 100, nullptr) != 0;
    return shown;
}

void TextService::maintain_candidate_window_order() {
    if (!candidate_window_ || !IsWindowVisible(candidate_window_)) {
        if (message_window_) KillTimer(message_window_, kCandidateWindowOrderTimer);
        candidate_order_timer_ = false;
        return;
    }
    const HWND host = GetForegroundWindow();
    DWORD process = 0;
    if (host) GetWindowThreadProcessId(host, &process);
    // Never raise an old composition over another application's input window.
    // A null foreground HWND is transient during activation; wait for TSF focus.
    if (!foreground_focus_ || (host && process != GetCurrentProcessId())) {
        hide_candidate_windows();
        return;
    }
    if (game_overlays_blocked() || game_operation()) {
        hide_candidate_windows(false); // retain the host's UILess presentation, if any
        return;
    }
    bind_candidate_owner(candidate_window_, candidate_shadow_window_, host);
    if (!game_scene_active() && candidate_needs_raise(candidate_window_, host)) {
        raise_candidate_windows(candidate_window_, candidate_shadow_window_);
    }
    MONITORINFO info{sizeof(info)};
    bool work_changed = false;
    if (GetMonitorInfoW(candidate_placement_monitor_, &info)) {
        const auto work = candidate_monitor_work_area(info);
        work_changed = !EqualRect(&candidate_work_area_, &work);
    }
    if (work_changed || (!candidate_anchor_ && host &&
          MonitorFromWindow(host, MONITOR_DEFAULTTONEAREST) != candidate_placement_monitor_))
        update_candidate_placement(false);
    poll_candidate_anchor();
}

void TextService::update_candidate_shadow() noexcept {
    if (game_scene_active() || candidate_shadow_window_ == nullptr || candidate_window_ == nullptr ||
        !candidate_theme_.shadow_enabled || candidate_theme_.shadow.opacity <= 0.0F ||
        !IsWindowVisible(candidate_window_)) {
        if (candidate_shadow_window_ != nullptr) ShowWindow(candidate_shadow_window_, SW_HIDE);
        return;
    }
    RECT candidate{};
    if (candidate_present_geometry_valid_) {
        candidate = {
            candidate_present_position_.x,
            candidate_present_position_.y,
            candidate_present_position_.x + candidate_content_size_.cx,
            candidate_present_position_.y + candidate_content_size_.cy};
    } else if (!GetWindowRect(candidate_window_, &candidate)) {
        return;
    }
    const UINT dpi = std::max(GetDpiForWindow(candidate_window_), 96U);
    const float scale = static_cast<float>(dpi) / 96.0F;
    const float blur = std::max(candidate_theme_.shadow_blur_radius * scale, 1.0F);
    const float offset_x = candidate_theme_.shadow_offset_x * scale;
    const float offset_y = candidate_theme_.shadow_offset_y * scale;
    const float sigma = std::max(blur * 0.5F, 0.5F);
    const int kernel_radius = std::max(1, static_cast<int>(std::ceil(sigma * 3.0F)));
    const int margin = kernel_radius + static_cast<int>(std::ceil(
        std::max(std::abs(offset_x), std::abs(offset_y)))) + 2;
    const int candidate_width = candidate.right - candidate.left;
    const int candidate_height = candidate.bottom - candidate.top;
    const int width = candidate_width + margin * 2;
    const int height = candidate_height + margin * 2;
    if (width <= 0 || height <= 0) return;
    POINT destination{candidate.left - margin, candidate.top - margin};
    if (!IsRectEmpty(&candidate_work_area_)) {
        const RECT bounds{destination.x, destination.y, destination.x + width, destination.y + height};
        RECT visible{};
        if (!IntersectRect(&visible, &bounds, &candidate_work_area_)) {
            ShowWindow(candidate_shadow_window_, SW_HIDE); return;
        }
        const bool clipped = !EqualRect(&visible, &bounds);
        OffsetRect(&visible, -destination.x, -destination.y);
        if (clipped && (!candidate_shadow_clip_ || !EqualRect(&*candidate_shadow_clip_, &visible))) {
            const auto region = CreateRectRgn(visible.left, visible.top, visible.right, visible.bottom);
            if (!region || !SetWindowRgn(candidate_shadow_window_, region, FALSE)) {
                if (region) DeleteObject(region);
                ShowWindow(candidate_shadow_window_, SW_HIDE); return;
            }
            candidate_shadow_clip_ = visible;
        } else if (!clipped && candidate_shadow_clip_) {
            if (SetWindowRgn(candidate_shadow_window_, nullptr, FALSE)) candidate_shadow_clip_.reset();
        }
    }
    if (candidate_shadow_surface_valid_ &&
        candidate_shadow_surface_size_.cx == width &&
        candidate_shadow_surface_size_.cy == height &&
        candidate_shadow_theme_ == candidate_theme_) {
        SetWindowPos(candidate_shadow_window_, candidate_window_, destination.x,
                     destination.y, width, height,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    HDC memory = CreateCompatibleDC(nullptr);
    if (memory == nullptr) return;
    void* raw_pixels = nullptr;
    HBITMAP bitmap = CreateDIBSection(memory, &info, DIB_RGB_COLORS, &raw_pixels, nullptr, 0);
    if (bitmap == nullptr || raw_pixels == nullptr) {
        if (bitmap != nullptr) DeleteObject(bitmap);
        DeleteDC(memory);
        return;
    }
    HGDIOBJ previous = SelectObject(memory, bitmap);
    auto* pixels = static_cast<std::uint32_t*>(raw_pixels);
    const float corner = 10.0F * scale;
    const float inset = 0.5F * scale;
    const float actual_left = margin + inset;
    const float actual_top = margin + inset;
    const float actual_right = margin + candidate_width - inset;
    const float actual_bottom = margin + candidate_height - inset;
    const auto count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    std::vector<float> source_mask(count);
    std::vector<float> horizontal_mask(count);
    std::vector<float> blurred_mask(count);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            source_mask[static_cast<std::size_t>(y) * width + x] =
                rounded_rect_coverage(
                    x + 0.5F, y + 0.5F,
                    actual_left + offset_x, actual_top + offset_y,
                    actual_right + offset_x, actual_bottom + offset_y, corner);
        }
    }
    std::vector<float> kernel(static_cast<std::size_t>(kernel_radius * 2 + 1));
    float kernel_sum = 0.0F;
    for (int offset = -kernel_radius; offset <= kernel_radius; ++offset) {
        const float value = std::exp(-0.5F * static_cast<float>(offset * offset) /
                                     (sigma * sigma));
        kernel[static_cast<std::size_t>(offset + kernel_radius)] = value;
        kernel_sum += value;
    }
    for (auto& value : kernel) value /= kernel_sum;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float alpha = 0.0F;
            for (int offset = -kernel_radius; offset <= kernel_radius; ++offset) {
                const int sample_x = x + offset;
                if (sample_x < 0 || sample_x >= width) continue;
                alpha += source_mask[static_cast<std::size_t>(y) * width + sample_x] *
                         kernel[static_cast<std::size_t>(offset + kernel_radius)];
            }
            horizontal_mask[static_cast<std::size_t>(y) * width + x] = alpha;
        }
    }
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float alpha = 0.0F;
            for (int offset = -kernel_radius; offset <= kernel_radius; ++offset) {
                const int sample_y = y + offset;
                if (sample_y < 0 || sample_y >= height) continue;
                alpha += horizontal_mask[static_cast<std::size_t>(sample_y) * width + x] *
                         kernel[static_cast<std::size_t>(offset + kernel_radius)];
            }
            blurred_mask[static_cast<std::size_t>(y) * width + x] = alpha;
        }
    }
    const unsigned red = (candidate_theme_.shadow.rgb >> 16) & 0xff;
    const unsigned green = (candidate_theme_.shadow.rgb >> 8) & 0xff;
    const unsigned blue = candidate_theme_.shadow.rgb & 0xff;
    const float maximum_alpha = std::clamp(candidate_theme_.shadow.opacity, 0.0F, 1.0F);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const auto index = static_cast<std::size_t>(y) * width + x;
            const float card_coverage = rounded_rect_coverage(
                x + 0.5F, y + 0.5F, actual_left, actual_top,
                actual_right, actual_bottom, corner);
            const float falloff = blurred_mask[index] * (1.0F - card_coverage);
            const unsigned alpha = static_cast<unsigned>(std::clamp(
                std::lround(maximum_alpha * falloff * 255.0F), 0L, 255L));
            const unsigned premultiplied_red = red * alpha / 255;
            const unsigned premultiplied_green = green * alpha / 255;
            const unsigned premultiplied_blue = blue * alpha / 255;
            pixels[index] =
                (alpha << 24) | (premultiplied_red << 16) |
                (premultiplied_green << 8) | premultiplied_blue;
        }
    }
    POINT source{};
    SIZE size{width, height};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    HDC screen = GetDC(nullptr);
    if (screen != nullptr) {
        const BOOL updated = UpdateLayeredWindow(
            candidate_shadow_window_, screen, &destination, &size,
            memory, &source, 0, &blend, ULW_ALPHA);
        ReleaseDC(nullptr, screen);
        if (updated) {
            candidate_shadow_surface_size_ = size;
            candidate_shadow_theme_ = candidate_theme_;
            candidate_shadow_surface_valid_ = true;
            SetWindowPos(candidate_shadow_window_, candidate_window_, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
    }
    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
}

void TextService::hide_candidate_windows(bool retire_ui) noexcept {
    cancel_pinyin_cursor_hold();
    if (retire_ui) end_candidate_ui();
    if (message_window_) {
        KillTimer(message_window_, kCandidateWindowOrderTimer);
        KillTimer(message_window_, kCandidatePositionTimer);
    }
    candidate_motion_timer_ = false;
    candidate_order_timer_ = false;
    candidate_position_motion_.reset();
    ++candidate_anchor_ticket_;
    candidate_anchor_probe_pending_ = false;
    if (candidate_window_ != nullptr) ShowWindow(candidate_window_, SW_HIDE);
    if (candidate_shadow_window_ != nullptr) ShowWindow(candidate_shadow_window_, SW_HIDE);
    blurred_candidate_background_.clear();
    clean_candidate_background_.clear();
}

bool TextService::render_candidate_window() {
    hit_regions_.clear();
    if (game_operation() || game_overlays_blocked()) return false;
    SIZE surface_size = candidate_present_size_;
    if (!candidate_present_geometry_valid_) {
        RECT bounds{};
        if (!GetClientRect(candidate_window_, &bounds)) return false;
        surface_size = {bounds.right - bounds.left, bounds.bottom - bounds.top};
        candidate_content_size_ = surface_size;
    }
    if (FAILED(ensure_device_resources(surface_size))) return false;
    const bool blurred_background = prepare_blurred_candidate_background();
    render_target_->BeginDraw();
    render_target_->SetTransform(D2D1::Matrix3x2F::Identity());
    render_target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    auto* mode_background_brush = background_brush_;
    auto* mode_accent_brush = accent_brush_;
    auto* mode_highlight_brush = highlight_brush_;
    auto* mode_border_brush = border_brush_;
    auto* candidate_number_brush = strict_accent_brush_;
    if (!blurred_background) render_target_->Clear(D2D1::ColorF(0x000000, 0.0F));

    const UINT dpi = std::max(GetDpiForWindow(candidate_window_), 96U);
    const float pixel_to_dip = 96.0F / static_cast<float>(dpi);
    const D2D1_SIZE_F size = D2D1::SizeF(
        static_cast<float>(candidate_content_size_.cx) * pixel_to_dip,
        static_cast<float>(candidate_content_size_.cy) * pixel_to_dip);
    // The backing canvas is wider than the visible card. Never publish badges,
    // highlights or stale transition rows into its transparent reserve.
    render_target_->PushAxisAlignedClip(D2D1::RectF(0, 0, size.width, size.height),
                                       D2D1_ANTIALIAS_MODE_ALIASED);
    const D2D1_ROUNDED_RECT card{
        D2D1::RectF(0.5F, 0.5F, size.width - 0.5F, size.height - 0.5F),
        kCandidateCornerRadiusDip, kCandidateCornerRadiusDip};
    if (!blurred_background)
        render_target_->FillRoundedRectangle(card, mode_background_brush);
    render_target_->DrawRoundedRectangle(card, mode_border_brush, 1.0F);

    if (alt_code_preview_active_) {
        const auto header = std::wstring(L"Alt ＋ ") + alt_code_digits_;
        render_target_->DrawTextW(
            header.data(), static_cast<UINT32>(header.size()), input_text_format_,
            D2D1::RectF(kHorizontalPaddingDip, 0.0F,
                        size.width - kHorizontalPaddingDip, kHeaderHeightDip),
            mode_accent_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        render_target_->DrawLine(
            D2D1::Point2F(10.0F, kHeaderHeightDip),
            D2D1::Point2F(size.width - 10.0F, kHeaderHeightDip),
            divider_brush_, 1.0F);

        const auto page_size = std::max<std::size_t>(
            2, static_cast<std::size_t>(shortcut_config_.alt_code_preview_page_size));
        const bool has_strict = !alt_code_preview_items_.empty() &&
                                alt_code_preview_items_.front().strict;
        const auto tail_capacity = has_strict ? page_size - 1 : page_size;
        const auto tail_begin = (has_strict ? std::size_t{1} : std::size_t{0}) +
                                alt_code_preview_page_ * tail_capacity;
        std::vector<std::size_t> visible;
        if (has_strict) visible.push_back(0);
        for (std::size_t index = tail_begin;
             index < alt_code_preview_items_.size() && visible.size() < page_size;
             ++index)
            visible.push_back(index);
        float x = kHorizontalPaddingDip;
        constexpr float top = kHeaderHeightDip + 8.0F;
        for (const auto index : visible) {
            const auto& item = alt_code_preview_items_[index];
            const float badge_width = std::max(
                26.0F, measure_text_width(dwrite_factory_, label_text_format_, item.code) +
                           12.0F);
            const float requested = badge_width + 19.0F +
                measure_text_width(dwrite_factory_, candidate_text_format_,
                                   item.result);
            const float right = std::min(size.width - kHorizontalPaddingDip,
                                         x + requested);
            const D2D1_ROUNDED_RECT pill{
                D2D1::RectF(x, top, right, top + kCandidateItemHeightDip), 7.0F, 7.0F};
            if (item.strict)
                render_target_->FillRoundedRectangle(pill, mode_highlight_brush);

            const float badge_center = (pill.rect.top + pill.rect.bottom) * 0.5F;
            const D2D1_ROUNDED_RECT badge{
                D2D1::RectF(pill.rect.left + 6.0F, badge_center - 11.0F,
                            pill.rect.left + 6.0F + badge_width,
                            badge_center + 11.0F),
                5.0F, 5.0F};
            render_target_->FillRoundedRectangle(badge, candidate_badge_brush_);
            render_target_->DrawTextW(
                item.code.data(), static_cast<UINT32>(item.code.size()),
                label_text_format_, badge.rect, mode_accent_brush,
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            render_target_->DrawTextW(
                item.result.data(), static_cast<UINT32>(item.result.size()),
                candidate_text_format_,
                D2D1::RectF(badge.rect.right + 7.0F, top, right - 6.0F,
                            top + kCandidateItemHeightDip), text_brush_,
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            x = right + kCandidateGapDip;
        }
        if (visible.empty()) {
            constexpr std::wstring_view status = L"当前代码暂无可显示符号";
            render_target_->DrawTextW(
                status.data(), static_cast<UINT32>(status.size()), candidate_text_format_,
                D2D1::RectF(kHorizontalPaddingDip, top,
                            size.width - kHorizontalPaddingDip,
                            top + kCandidateItemHeightDip),
                secondary_text_brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        render_target_->PopAxisAlignedClip();
        const HRESULT result = render_target_->EndDraw();
        if (FAILED(result)) {
            discard_device_resources();
            return false;
        }
        return present_candidate_surface();
    }

    if (unicode_palette_visible_ && !unicode_palette_.categories.empty()) {
        const auto target_matches = [](const std::optional<HitTarget>& value,
                                       const HitTarget target) {
            return value.has_value() && *value == target;
        };
        const auto add_hit = [this, dpi](const D2D1_RECT_F bounds,
                                         const HitTarget target) {
            hit_regions_.push_back({dip_rect_to_pixels(bounds, dpi), target});
        };
        const auto draw_pill = [this, &target_matches, &add_hit, mode_accent_brush,
                                mode_border_brush, mode_highlight_brush](
                                   const D2D1_RECT_F bounds, const HitTarget target,
                                   const std::wstring_view label, const bool selected,
                                   const bool enabled = true) {
            const bool hovered = enabled && target_matches(hovered_target_, target);
            const bool pressed = enabled && target_matches(pressed_target_, target);
            const D2D1_ROUNDED_RECT pill{bounds, 7.0F, 7.0F};
            render_target_->FillRoundedRectangle(pill, pressed ? pressed_brush_ : hovered ? hover_brush_ :
                selected ? mode_highlight_brush : button_background_brush_);
            render_target_->DrawRoundedRectangle(pill, button_border_brush_, 1.0F);
            render_target_->DrawTextW(
                label.data(), static_cast<UINT32>(label.size()), label_text_format_,
                bounds, enabled ? (candidate_theme_.button_text ? button_text_brush_ : hovered || pressed ? mode_accent_brush : text_brush_)
                                : secondary_text_brush_,
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (enabled) add_hit(bounds, target);
        };

        const std::wstring header = agent_preview_text().empty()
            ? composition_preview() : agent_preview_text();
        const D2D1_RECT_F entry_bounds = D2D1::RectF(
            size.width - kHorizontalPaddingDip - kUnicodeEntryWidthDip, 5.0F,
            size.width - kHorizontalPaddingDip, kHeaderHeightDip - 5.0F);
        render_target_->DrawTextW(
            header.data(), static_cast<UINT32>(header.size()), input_text_format_,
            D2D1::RectF(kHorizontalPaddingDip, 0.0F,
                        entry_bounds.left - kCandidateGapDip, kHeaderHeightDip),
            mode_accent_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        draw_pill(entry_bounds, {HitKind::unicode_toggle, 0}, L"Ω", true);
        render_target_->DrawLine(
            D2D1::Point2F(10.0F, kHeaderHeightDip),
            D2D1::Point2F(size.width - 10.0F, kHeaderHeightDip), divider_brush_, 1.0F);

        unicode_category_index_ = std::min(
            unicode_category_index_, unicode_palette_.categories.size() - 1);
        const float usable_width = size.width - kHorizontalPaddingDip * 2.0F;
        const auto category_count = unicode_palette_.categories.size();
        float total_category_width = 0.0F;
        for (const auto& category : unicode_palette_.categories) {
            if (total_category_width != 0.0F)
                total_category_width += kCandidateGapDip;
            total_category_width += std::max(
                56.0F, measure_text_width(dwrite_factory_, label_text_format_,
                                           wide_from_utf8(category.label)) + 18.0F);
        }
        unicode_category_scroll_offset_dip_ = unicode_category_scroll_offset(
            unicode_category_scroll_offset_dip_, 0.0F, total_category_width,
            size.width, kHorizontalPaddingDip);
        float x = kHorizontalPaddingDip - unicode_category_scroll_offset_dip_;
        const float category_top = kHeaderHeightDip + 8.0F;
        const D2D1_RECT_F category_clip = D2D1::RectF(
            kHorizontalPaddingDip, category_top,
            size.width - kHorizontalPaddingDip,
            category_top + kUnicodeCategoryHeightDip);
        render_target_->PushAxisAlignedClip(
            category_clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        for (std::size_t index = 0; index < category_count; ++index) {
            const auto label = wide_from_utf8(unicode_palette_.categories[index].label);
            const float category_width = std::max(
                56.0F, measure_text_width(dwrite_factory_, label_text_format_, label) +
                           18.0F);
            const auto bounds = D2D1::RectF(
                x, category_top, x + category_width,
                category_top + kUnicodeCategoryHeightDip);
            if (bounds.right > category_clip.left &&
                bounds.left < category_clip.right) {
                draw_pill(bounds, {HitKind::unicode_category, index}, label,
                          index == unicode_category_index_);
                if (!hit_regions_.empty()) {
                    auto& hit = hit_regions_.back().bounds;
                    hit.left = std::max(hit.left,
                        static_cast<LONG>(dips_to_pixels(category_clip.left, dpi)));
                    hit.right = std::min(hit.right,
                        static_cast<LONG>(dips_to_pixels(category_clip.right, dpi)));
                }
            }
            x += category_width + kCandidateGapDip;
        }
        render_target_->PopAxisAlignedClip();

        const auto& category = unicode_palette_.categories[unicode_category_index_];
        const auto total_rows = (category.items.size() + kUnicodeItemsPerRow - 1) /
                                kUnicodeItemsPerRow;
        const auto maximum_scroll = total_rows > kUnicodeVisibleRows
                                        ? total_rows - kUnicodeVisibleRows : 0;
        unicode_scroll_row_ = std::min(unicode_scroll_row_, maximum_scroll);
        const auto begin = std::min(category.items.size(),
                                    unicode_scroll_row_ * kUnicodeItemsPerRow);
        const auto end = std::min(
            category.items.size(),
            begin + kUnicodeItemsPerRow * kUnicodeVisibleRows);
        const float divider_top = category_top + kUnicodeCategoryHeightDip + 4.0F;
        render_target_->DrawLine(
            D2D1::Point2F(kHorizontalPaddingDip, divider_top),
            D2D1::Point2F(size.width - kHorizontalPaddingDip, divider_top),
            divider_brush_, 1.0F);
        const float item_top = divider_top + 5.0F;
        const float item_width = usable_width /
                                 static_cast<float>(kUnicodeItemsPerRow);
        candidate_text_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        for (std::size_t index = begin; index < end; ++index) {
            const auto shown = index - begin;
            const auto row = shown / kUnicodeItemsPerRow;
            const auto column = shown % kUnicodeItemsPerRow;
            const float left = kHorizontalPaddingDip + column * item_width;
            const float top = item_top + row * item_width;
            const D2D1_RECT_F bounds = D2D1::RectF(
                left, top, left + item_width, top + item_width);
            const HitTarget target{HitKind::unicode_item, index};
            const bool hovered = target_matches(hovered_target_, target);
            const bool pressed = target_matches(pressed_target_, target);
            if (hovered || pressed)
                render_target_->FillRectangle(bounds, pressed ? pressed_brush_ : hover_brush_);
            const auto glyph = unicode_scalar(category.items[index].codepoint);
            render_target_->DrawTextW(
                glyph.data(), static_cast<UINT32>(glyph.size()),
                candidate_text_format_, bounds,
                hovered || pressed ? mode_accent_brush : text_brush_,
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            add_hit(bounds, target);
        }
        candidate_text_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

        if (hovered_target_ && hovered_target_->kind == HitKind::unicode_item &&
            hovered_target_->candidate_index < category.items.size()) {
            const auto& item = category.items[hovered_target_->candidate_index];
            std::wstring info = unicode_scalar(item.codepoint);
            info.append(L"  ");
            info.append(unicode_code_label(item.codepoint));
            if (!item.name.empty()) {
                info.append(L"  ");
                info.append(wide_from_utf8(item.name));
            }
            const float info_width = std::min(
                usable_width,
                std::max(120.0F, measure_text_width(
                    dwrite_factory_, label_text_format_, info) + 24.0F));
            constexpr float info_height = 30.0F;
            const float pointer_x = static_cast<float>(unicode_hover_point_.x) *
                                    96.0F / static_cast<float>(dpi);
            const float pointer_y = static_cast<float>(unicode_hover_point_.y) *
                                    96.0F / static_cast<float>(dpi);
            const float info_left = std::clamp(
                pointer_x + 14.0F, kHorizontalPaddingDip,
                size.width - kHorizontalPaddingDip - info_width);
            const float info_top = std::clamp(
                pointer_y + 18.0F, kHeaderHeightDip,
                size.height - kHorizontalPaddingDip - info_height);
            const D2D1_ROUNDED_RECT info_bounds{
                D2D1::RectF(info_left, info_top, info_left + info_width,
                            info_top + info_height), 6.0F, 6.0F};
            render_target_->FillRoundedRectangle(info_bounds, background_brush_);
            render_target_->DrawRoundedRectangle(info_bounds, mode_border_brush, 1.0F);
            render_target_->DrawTextW(
                info.data(), static_cast<UINT32>(info.size()), label_text_format_,
                info_bounds.rect, text_brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        render_target_->PopAxisAlignedClip();
        const HRESULT result = render_target_->EndDraw();
        if (FAILED(result)) {
            discard_device_resources();
            return false;
        }
        return present_candidate_surface();
    }

    const bool unicode_entry_visible = !unicode_palette_.categories.empty();
    if (candidate_preview_visible()) {
    const auto zero = zero_candidate_.text();
    std::wstring reading = segmented_input_.empty() ? input_buffer_ : segmented_input_;
    const std::wstring staged = staged_text();
    const std::wstring agent_preview = agent_preview_text();
    const bool editable_agent_preview = agent_preview.empty() && is_agent_mode() &&
        !input_buffer_.empty() && input_buffer_.front() == L'v';
    std::wstring logical_input = input_buffer_;
    std::size_t agent_prefix_length = 0;
    if (editable_agent_preview) {
        agent_prefix_length = input_buffer_.size() > 1 || !staged.empty() ? 4 : 1;
        if (!reading.empty() && reading.front() == L'v') reading.erase(reading.begin());
        if (!logical_input.empty() && logical_input.front() == L'v')
            logical_input.erase(logical_input.begin());
    }
    const std::wstring preview = agent_preview.empty()
        ? composition_preview() : agent_preview;
    const float header_right = unicode_entry_visible
        ? size.width - kHorizontalPaddingDip - kUnicodeEntryWidthDip - kCandidateGapDip
        : size.width - kHorizontalPaddingDip;
    const float zero_width = zero.empty() ? 0.0F : std::min(zero_candidate_width(zero), header_right - kHorizontalPaddingDip);
    const float preview_right = zero.empty() ? header_right : header_right - zero_width - kCandidateGapDip;
    if (zero.empty() || !inline_preedit_ || !inline_preedit_->active()) {
    IDWriteTextLayout* preview_layout = nullptr;
    const HRESULT preview_layout_result = dwrite_factory_->CreateTextLayout(
        preview.data(), static_cast<UINT32>(preview.size()), input_text_format_,
        std::max(1.0F, preview_right - kHorizontalPaddingDip),
        kHeaderHeightDip, &preview_layout);
    if (SUCCEEDED(preview_layout_result) && preview_layout != nullptr) {
        render_target_->DrawTextLayout(
            D2D1::Point2F(kHorizontalPaddingDip, 0.0F), preview_layout,
            mode_accent_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);

        std::vector<float> caret_positions(preview.size() + 1, 0.0F);
        if (agent_preview.empty()) for (std::size_t shown = 0; shown <= preview.size(); ++shown) {
            FLOAT x = 0.0F;
            FLOAT y = 0.0F;
            DWRITE_HIT_TEST_METRICS metrics{};
            if (SUCCEEDED(preview_layout->HitTestTextPosition(
                    static_cast<UINT32>(shown), FALSE, &x, &y, &metrics)))
                caret_positions[shown] = x;
            else if (shown != 0)
                caret_positions[shown] = caret_positions[shown - 1];
        }
        if (agent_preview.empty()) for (std::size_t shown = 0; shown <= preview.size(); ++shown) {
            const float left = shown == 0
                                   ? kHorizontalPaddingDip
                                   : kHorizontalPaddingDip +
                                         (caret_positions[shown - 1] +
                                          caret_positions[shown]) * 0.5F;
            const float right = shown == preview.size()
                                    ? preview_right
                                    : kHorizontalPaddingDip +
                                          (caret_positions[shown] +
                                           caret_positions[shown + 1]) * 0.5F;
            if (left >= preview_right) continue;
            hit_regions_.push_back({
                dip_rect_to_pixels(
                    D2D1::RectF(left, 0.0F, std::min(preview_right, std::max(left + 1.0F, right)),
                                kHeaderHeightDip), dpi),
                {HitKind::pinyin_cursor,
                 [this, &staged, &reading, &logical_input, editable_agent_preview,
                  agent_prefix_length, shown] {
                    if (plugin_scheme_selected()) return shown;
                    if (editable_agent_preview && shown <= agent_prefix_length)
                        return std::size_t{1};
                    const auto relative = shown -
                        std::min(shown, agent_prefix_length);
                    if (relative <= staged.size()) {
                        std::size_t offset = 0;
                        for (std::size_t index = 0;
                             index < staged_candidates_.size(); ++index) {
                            const auto next = offset + staged_candidates_[index].text.size();
                            if (relative <= next) {
                                if (editable_agent_preview)
                                    return index + 2;
                                return relative * 2 < offset + next ? index : index + 1;
                            }
                            offset = next;
                        }
                        return staged_candidates_.size() +
                               static_cast<std::size_t>(editable_agent_preview);
                    }
                    return staged_candidates_.size() + input_cursor_for_preview_index(
                        logical_input, reading, relative - staged.size()) +
                        (editable_agent_preview ? 1 : 0);
                }()}});
        }
        if (agent_preview.empty()) {
            std::size_t shown_cursor = 0;
            if (staged_cursor_ < staged_candidates_.size()) {
                for (std::size_t index = 0; index < staged_cursor_; ++index)
                    shown_cursor += staged_candidates_[index].text.size();
            } else {
                shown_cursor = plugin_scheme_selected() ? input_cursor_ : staged.size() + preview_index_for_input_cursor(
                    logical_input, reading, editable_agent_preview && input_cursor_ > 0
                        ? input_cursor_ - 1 : input_cursor_);
            }
            shown_cursor += agent_prefix_length;
            const float caret_x = std::min(preview_right, kHorizontalPaddingDip +
                                  caret_positions[std::min(shown_cursor, preview.size())]);
            render_target_->DrawLine(
                D2D1::Point2F(caret_x, 7.0F),
                D2D1::Point2F(caret_x, kHeaderHeightDip - 7.0F),
                caret_brush_, 1.5F);
        }
        preview_layout->Release();
    } else {
        render_target_->DrawTextW(
            preview.data(), static_cast<UINT32>(preview.size()), input_text_format_,
            D2D1::RectF(kHorizontalPaddingDip, 0.0F,
                        preview_right, kHeaderHeightDip),
            mode_accent_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    }
    if (!zero.empty()) {
        const HitTarget target{HitKind::zero_candidate, 0};
        const auto bounds = D2D1::RectF(header_right - zero_width, 5.0F, header_right, kHeaderHeightDip - 5.0F);
        const D2D1_ROUNDED_RECT pill{bounds, 7.0F, 7.0F};
        render_target_->FillRoundedRectangle(pill, pressed_target_ == target ? pressed_brush_ :
            hovered_target_ == target ? hover_brush_ : mode_highlight_brush);
        render_target_->DrawRoundedRectangle(pill, button_border_brush_, 1.0F);
        render_target_->DrawTextW(L"0", 1, label_text_format_,
            D2D1::RectF(bounds.left + 2, bounds.top, bounds.left + 25, bounds.bottom), mode_accent_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        IDWriteTextLayout* layout = nullptr;
        const float available = std::max(1.0F, zero_width - 34.0F);
        if (SUCCEEDED(dwrite_factory_->CreateTextLayout(zero.data(), static_cast<UINT32>(zero.size()), candidate_text_format_,
                available, bounds.bottom - bounds.top, &layout)) && layout) {
            IDWriteInlineObject* ellipsis = nullptr;
            const DWRITE_TRIMMING clipping{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(candidate_text_format_, &ellipsis)) && ellipsis) {
                (void)layout->SetTrimming(&clipping, ellipsis);
                ellipsis->Release();
            }
            render_target_->DrawTextLayout(D2D1::Point2F(bounds.left + 27, bounds.top), layout, text_brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            layout->Release();
        }
        hit_regions_.push_back({dip_rect_to_pixels(bounds, dpi), target});
    }
    if (unicode_entry_visible) {
        const HitTarget target{HitKind::unicode_toggle, 0};
        const D2D1_RECT_F bounds = D2D1::RectF(
            size.width - kHorizontalPaddingDip - kUnicodeEntryWidthDip, 5.0F,
            size.width - kHorizontalPaddingDip, kHeaderHeightDip - 5.0F);
        const bool hovered = hovered_target_.has_value() && *hovered_target_ == target;
        const bool pressed = pressed_target_.has_value() && *pressed_target_ == target;
        const D2D1_ROUNDED_RECT button{bounds, 7.0F, 7.0F};
        render_target_->FillRoundedRectangle(button, pressed ? pressed_brush_ : hovered ? hover_brush_ : button_background_brush_);
        render_target_->DrawRoundedRectangle(button, button_border_brush_, 1.0F);
        constexpr std::wstring_view label = L"Ω";
        render_target_->DrawTextW(
            label.data(), static_cast<UINT32>(label.size()), label_text_format_,
            bounds, candidate_theme_.button_text ? button_text_brush_ : hovered || pressed ? mode_accent_brush : text_brush_,
            D2D1_DRAW_TEXT_OPTIONS_CLIP);
        hit_regions_.push_back({dip_rect_to_pixels(bounds, dpi), target});
    }
    render_target_->DrawLine(
        D2D1::Point2F(10.0F, kHeaderHeightDip),
        D2D1::Point2F(size.width - 10.0F, kHeaderHeightDip), divider_brush_, 1.0F);
    }

    const auto target_matches = [](const std::optional<HitTarget>& value,
                                   const HitTarget target) {
        return value.has_value() && *value == target;
    };
    const auto add_hit_region = [this, dpi](const D2D1_RECT_F bounds,
                                            const HitTarget target) {
        hit_regions_.push_back({dip_rect_to_pixels(bounds, dpi), target});
    };
    const auto wrap_length = std::max<std::size_t>(
        1, static_cast<std::size_t>(shortcut_config_.candidate_wrap_length));
    const auto draw_candidate = [this, &target_matches, &add_hit_region, wrap_length,
                                 mode_accent_brush, mode_border_brush,
                                 mode_highlight_brush, candidate_number_brush](
                                    const D2D1_RECT_F bounds, const std::size_t index,
                                    const std::wstring_view text, const bool interactive) {
        const HitTarget target{HitKind::candidate, index};
        const D2D1_ROUNDED_RECT pill{bounds, 7.0F, 7.0F};
        const bool hovered = interactive && target_matches(hovered_target_, target);
        const bool pressed = interactive && target_matches(pressed_target_, target);
        const auto page_size = std::max<std::size_t>(1, candidate_page_width());
        const auto row = expanded_pages_.page_for(index, candidates_.size(), page_size);
        const auto slot = index - expanded_pages_.begin(row, candidates_.size(), page_size);
        const bool active_page = !interactive || !candidates_expanded_ || row == expanded_pages_.selected;
        if ((interactive && active_page && slot == 0) || hovered || pressed) {
            auto* brush = pressed ? pressed_brush_ : hovered ? hover_brush_ : mode_highlight_brush;
            const auto opacity = brush->GetOpacity();
            brush->SetOpacity(opacity * candidate_highlight_scale(hovered, pressed));
            render_target_->FillRoundedRectangle(pill, brush);
            brush->SetOpacity(opacity);
        }
        if (hovered || pressed)
            render_target_->DrawRoundedRectangle(pill, mode_accent_brush, 1.0F);

        const float badge_center = (bounds.top + bounds.bottom) * 0.5F;
        const D2D1_ROUNDED_RECT badge{
            D2D1::RectF(bounds.left + 6.0F, badge_center - 11.0F,
                        bounds.left + 26.0F, badge_center + 11.0F),
            5.0F, 5.0F};
        render_target_->FillRoundedRectangle(badge, candidate_badge_brush_);
        const std::wstring label = std::to_wstring(interactive && candidates_expanded_ ? slot + 1 : index + 1);
        render_target_->DrawTextW(label.data(), static_cast<UINT32>(label.size()),
                                  label_text_format_, badge.rect, !interactive ? preview_text_brush_ :
                                      active_page ? candidate_number_brush : secondary_text_brush_,
                                  D2D1_DRAW_TEXT_OPTIONS_CLIP);
        const auto display = wrapped_candidate_text(text, wrap_length);
        render_target_->DrawTextW(
            display.data(), static_cast<UINT32>(display.size()),
            candidate_text_format_,
            D2D1::RectF(bounds.left + 33.0F, bounds.top, bounds.right - 6.0F,
                        bounds.bottom),
            interactive ? text_brush_ : preview_text_brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        if (interactive) add_hit_region(bounds, target);
    };

    const float content_top = (candidate_preview_visible() ? kHeaderHeightDip : 0.0F) + 8.0F;
    const float inline_unicode_width = !candidate_preview_visible() && unicode_entry_visible
        ? kUnicodeEntryWidthDip + kControlGapDip : 0.0F;
    const float controls_width = inline_unicode_width + (candidates_expanded_ && !plugin_scheme_selected()
                                     ? kExpandButtonWidthDip
                                     : kButtonWidthDip * 2.0F + kExpandButtonWidthDip +
                                           kControlGapDip * 2.0F);
    const float controls_left = size.width - kHorizontalPaddingDip - controls_width;
    const float candidate_right = controls_left - kCandidateControlGapDip;
    const auto draw_candidate_row = [this,
                                     &draw_candidate, wrap_length](const std::span<const std::wstring> items,
                                                        const std::span<const std::uint64_t> groups,
                                                        const bool interactive,
                                                        const std::size_t begin,
                                                        const std::size_t end,
                                                        const float top,
                                                        const float row_height,
                                                        const float left,
                                                        const float right) {
        if (begin >= end) return;
        const bool partitioned = !plugin_scheme_selected() && candidate_page_size_ >= 4 && groups.size() == items.size();
        float gaps_width = 0.0F;
        for (std::size_t index = begin + 1; index < end; ++index) {
            const bool boundary = partitioned &&
                groups[index] != groups[index - 1];
            gaps_width += boundary ? kCandidateGroupGapDip : kCandidateGapDip;
        }
        float requested_total = 0.0F;
        for (std::size_t index = begin; index < end; ++index) {
            const auto display = wrapped_candidate_text(candidate_display_text(items[index], index - begin), wrap_length);
            requested_total += kCandidatePillBaseWidthDip +
                               measure_text_width(dwrite_factory_, candidate_text_format_,
                                                  display);
        }
        const float usable_width = std::max(
            1.0F, right - left - gaps_width);
        const float width_scale = requested_total > usable_width
                                      ? usable_width / requested_total
                                      : 1.0F;
        float x = left;
        for (std::size_t index = begin; index < end; ++index) {
            if (index != begin) {
                const bool boundary = partitioned &&
                    groups[index] != groups[index - 1];
                if (boundary) {
                    x += kCandidateGroupGapDip * 0.5F;
                    render_target_->DrawLine(
                        D2D1::Point2F(x, top + 3.0F),
                        D2D1::Point2F(x, top + row_height - 3.0F),
                        divider_brush_, 1.0F);
                    x += kCandidateGroupGapDip * 0.5F;
                } else {
                    x += kCandidateGapDip;
                }
            }
            const auto text = candidate_display_text(items[index], index - begin);
            const auto display = wrapped_candidate_text(text, wrap_length);
            const float requested_width =
                kCandidatePillBaseWidthDip +
                measure_text_width(dwrite_factory_, candidate_text_format_, display);
            const float width = requested_width * width_scale;
            draw_candidate(D2D1::RectF(x, top, x + width, top + row_height), index, text, interactive);
            x += width;
        }
    };

    if (candidates_.empty()) {
        const auto status = is_agent_mode() && !agent_response_visible_ && input_buffer_.size() <= 1
            ? (staged_candidates_.empty()
                ? std::wstring_view(L"v 模式：继续输入agent请求")
                : std::wstring_view(L"完整选词后自动发送；Enter/空格直接发送"))
            : is_agent_mode() && agent_response_visible_
            ? (!agent_executing_command_.empty()
                ? std::wstring_view(agent_executing_command_)
                : agent_request_pending_ ? std::wstring_view(L"正在等待 Agent…")
                                         : std::wstring_view(L"暂无候选指令"))
            : input_buffer_.empty() && !staged_candidates_.empty()
            ? std::wstring_view(L"按 Enter 或空格上屏")
            : candidate_status_text(candidate_request_pending_,
                                    candidate_request_failed_,
                                    candidate_failure_detail_);
        render_target_->DrawTextW(
            status.data(), static_cast<UINT32>(status.size()), candidate_text_format_,
            D2D1::RectF(kHorizontalPaddingDip, content_top, candidate_right,
                        content_top + kCandidateItemHeightDip),
            secondary_text_brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    } else if (candidates_expanded_) {
        const auto page_size = std::max<std::size_t>(
            1, static_cast<std::size_t>(candidate_page_size_));
        const auto visible_end = std::min(expanded_pages_.count_pages(candidates_.size(), page_size),
            expanded_pages_.first_visible + kExpandedVisibleRows);
        float top = content_top;
        for (std::size_t row = expanded_pages_.first_visible; row < visible_end; ++row) {
            const auto begin = expanded_pages_.begin(row, candidates_.size(), page_size);
            const auto end = expanded_pages_.end(row, candidates_.size(), page_size);
            float row_height = kCandidateItemHeightDip;
            for (std::size_t index = begin; index < end; ++index) {
                row_height = std::max(
                    row_height, wrapped_candidate_height(candidate_display_text(candidates_[index], index - begin), wrap_length));
            }
            const auto bounds = D2D1::RectF(kHorizontalPaddingDip - 3.0F, top - 2.0F,
                                           candidate_right + 3.0F, top + row_height + 2.0F);
            if (row == expanded_pages_.selected || row == 0) {
                // Keep page one identifiable even when another page owns the
                // numeric shortcuts. Use neutral gray at 60% strength;
                // leave the selected page's theme color unchanged.
                const auto opacity = selected_page_brush_->GetOpacity();
                const auto color = selected_page_brush_->GetColor();
                if (row != expanded_pages_.selected) {
                    selected_page_brush_->SetColor(D2D1::ColorF(0x808080, color.a));
                    selected_page_brush_->SetOpacity(opacity * 0.6F);
                }
                render_target_->FillRoundedRectangle(D2D1::RoundedRect(bounds, 7.0F, 7.0F), selected_page_brush_);
                selected_page_brush_->SetOpacity(opacity);
                selected_page_brush_->SetColor(color);
            }
            add_hit_region(bounds, {HitKind::candidate_page, row});
            draw_candidate_row(candidates_, candidate_groups_, true, begin, end, top, row_height,
                kHorizontalPaddingDip, candidate_right);
            top += row_height + kCandidateRowGapDip;
        }
    } else {
        float row_height = kCandidateItemHeightDip;
        const auto end = std::min(candidates_.size(), candidate_page_width());
        for (std::size_t index = 0; index < end; ++index)
            row_height = std::max(row_height,
                                  wrapped_candidate_height(candidate_display_text(candidates_[index], index), wrap_length));
        draw_candidate_row(candidates_, candidate_groups_, true, 0, end, content_top, row_height,
            kHorizontalPaddingDip, candidate_right);
    }

    if (const auto container = layout_following_previews(size.width)) {
        const auto bounds = D2D1::RectF(container->left + 0.5F, container->top + 0.5F,
            container->right - 0.5F, container->bottom - 0.5F);
        // Match the original card's 10-DIP corners and theme/plugin border.
        // Inherit the existing backdrop rather than alpha-blending it twice.
        render_target_->DrawRoundedRectangle(D2D1::RoundedRect(bounds,
            kCandidateCornerRadiusDip, kCandidateCornerRadiusDip), mode_border_brush, 1.0F);
        float top = container->top + kPreviewContainerVerticalPaddingDip;
        for (std::size_t i = 0; i < following_previews_.size(); ++i) {
            const auto& row = following_previews_[i];
            const auto height = container->row_heights[i];
            draw_candidate_row(row.candidates, row.groups, false, 0, row.candidates.size(), top, height,
                container->left + kHorizontalPaddingDip, container->right - kHorizontalPaddingDip);
            top += height + kCandidateRowGapDip;
        }
    }

    const auto draw_button = [this, &target_matches, &add_hit_region,
                              mode_accent_brush, mode_border_brush,
                              mode_highlight_brush](
                                 const D2D1_RECT_F bounds, const HitTarget target,
                                 const std::wstring_view label, const bool enabled) {
        const D2D1_ROUNDED_RECT button{bounds, 7.0F, 7.0F};
        const bool hovered = enabled && target_matches(hovered_target_, target);
        const bool pressed = enabled && target_matches(pressed_target_, target);
        render_target_->FillRoundedRectangle(button, pressed ? pressed_brush_ : hovered ? hover_brush_ : button_background_brush_);
        render_target_->DrawRoundedRectangle(button, button_border_brush_, 1.0F);
        render_target_->DrawTextW(
            label.data(), static_cast<UINT32>(label.size()), label_text_format_, bounds,
            enabled ? (candidate_theme_.button_text ? button_text_brush_ : hovered || pressed ? mode_accent_brush : text_brush_)
                    : secondary_text_brush_,
            D2D1_DRAW_TEXT_OPTIONS_CLIP);
        if (enabled) add_hit_region(bounds, target);
    };

    float control_x = controls_left;
    if (inline_unicode_width > 0) {
        draw_button(D2D1::RectF(control_x, content_top, control_x + kUnicodeEntryWidthDip,
            content_top + kCandidateItemHeightDip), {HitKind::unicode_toggle, 0}, L"Ω", true);
        control_x += inline_unicode_width;
    }
    if (!candidates_expanded_ || plugin_scheme_selected()) {
        const D2D1_RECT_F previous_bounds =
            D2D1::RectF(control_x, content_top, control_x + kButtonWidthDip,
                        content_top + kCandidateItemHeightDip);
        draw_button(previous_bounds, {HitKind::previous_page, 0}, L"◀",
                    candidate_page_ > 0);
        control_x += kButtonWidthDip + kControlGapDip;
        const D2D1_RECT_F next_bounds =
            D2D1::RectF(control_x, content_top, control_x + kButtonWidthDip,
                        content_top + kCandidateItemHeightDip);
        draw_button(next_bounds, {HitKind::next_page, 0}, L"▶",
                    candidate_page_navigation_pending() || has_more_candidates_);
        control_x += kButtonWidthDip + kControlGapDip;
    }
    const D2D1_RECT_F expand_bounds =
        D2D1::RectF(control_x, content_top, control_x + kExpandButtonWidthDip,
                    content_top + kCandidateItemHeightDip);
    draw_button(expand_bounds, {HitKind::toggle_expanded, 0},
                candidates_expanded_ ? L"收起" : L"展开",
                !candidate_request_pending_ &&
                    (!candidates_.empty() || candidates_expanded_));

    render_target_->PopAxisAlignedClip();
    const HRESULT result = render_target_->EndDraw();
    if (FAILED(result)) {
        discard_device_resources();
        if (candidate_window_ != nullptr) InvalidateRect(candidate_window_, nullptr, FALSE);
        return false;
    }
    return present_candidate_surface();
}

LRESULT CALLBACK TextService::window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* service = reinterpret_cast<TextService*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* creation = reinterpret_cast<CREATESTRUCTW*>(lparam);
        service = static_cast<TextService*>(creation->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(service));
    }
    if (message == kInlinePreeditChanged && service != nullptr) {
        if (wparam) service->scheme_inline_sync_queued_ = false;
        if (wparam && service->plugin_input_committing_) return 0;
        if (service->inline_preedit_ && service->inline_preedit_->take_termination()) service->clear_composition();
        else service->update_candidate_window();
        return 0;
    }
    static const UINT candidate_theme_changed =
        RegisterWindowMessageW(kCandidateThemeChangedMessageName);
    if (message == candidate_theme_changed && service != nullptr) {
        service->next_candidate_theme_refresh_ = 0;
        service->refresh_candidate_theme(true);
        return 0;
    }
    if (message == kCandidateReady && service != nullptr) {
        service->handle_candidate_result(reinterpret_cast<CandidateResult*>(lparam));
        return 0;
    }
    if (message == WM_TIMER && wparam == kPluginInputTimer && service != nullptr) {
        service->poll_plugin_input(); return 0;
    }
    if (message == WM_TIMER && wparam == kSelectionAssistantTimer && service != nullptr) {
        service->selection_assistant_.poll(); return 0;
    }
    if (message == WM_TIMER && wparam == kZeroCandidateTimer && service != nullptr) {
        service->zero_candidate_.poll(); return 0;
    }
    if (message == WM_TIMER && wparam == kCandidateWindowOrderTimer && service != nullptr) {
        service->maintain_candidate_window_order(); return 0;
    }
    if (message == WM_TIMER && wparam == kCandidatePositionTimer && service != nullptr) {
        service->advance_candidate_position(); return 0;
    }
    if (message == WM_TIMER && wparam == kPinyinCursorHoldTimer && service != nullptr &&
        window == service->message_window_) {
        service->poll_pinyin_cursor_hold(); return 0;
    }
    if ((message == kCandidatePlacementChanged || message == kCandidatePlacementReflow) &&
        service != nullptr && window == service->message_window_) {
        if (service->candidate_window_ && IsWindowVisible(service->candidate_window_))
            service->update_candidate_placement(message == kCandidatePlacementReflow);
        return 0;
    }
    if (message == kFocusedEditPrefetch && service != nullptr && window == service->message_window_) {
        service->focused_edit_prefetch_queued_ = false;
        service->prefetch_focused_edit_metadata();
        return 0;
    }
    if (message == WM_TIMER && wparam == kCandidateUndoTimer && service != nullptr) {
        service->poll_candidate_undo(); return 0;
    }
    if (message == WM_TIMER && wparam == kSchemePickerTimer && service != nullptr) {
        service->poll_scheme_picker(); return 0;
    }
    if (message == kPluginCommitReady && service != nullptr) {
        service->finish_plugin_input_on_ui(); return 0;
    }
    if (message == kAgentReady && service != nullptr) {
        service->handle_agent_result(reinterpret_cast<AgentResult*>(lparam));
        return 0;
    }
    if (message == WM_TIMER && wparam == kGameForegroundTimer && service && window == service->message_window_) {
        // Some hosts deliver only a preserved key, not the TSF key-up.
        if (service->game_gesture_key_ && !(GetAsyncKeyState(static_cast<int>(service->game_gesture_key_)) & 0x8000))
            service->game_gesture_key_ = 0;
        service->poll_game_config_change();
        service->refresh_game_scene();
        return 0;
    }
    if (message == kGameSceneGesture && service && window == service->message_window_) {
        service->refresh_game_scene();
        const auto game = reinterpret_cast<HWND>(lparam);
        if (service->game_session_epoch_ == wparam && GetForegroundWindow() == game)
            service->toggle_game_scene(game);
        return 0;
    }
    if (message == kLanguageShortcutPressed && service != nullptr) {
        const auto foreground = reinterpret_cast<HWND>(lparam);
        if (!service->has_scheme_keyboard_focus(foreground) || service->game_operation() || service->game_gesture_key_) return 0;
        if (wparam & kSchemeEarlyGesture) {
            activation_trace("SCHEME_EARLY_SPACE");
            service->refresh_shortcut_config();
            if (!service->ctrl_space_switch_enabled()) return 0;
            wparam = service->scheme_picker_binding_enabled() ? kSchemePickerGesture : 0;
        }
        if (wparam & kSchemePickerGesture) (void)service->tap_scheme_picker(nullptr, foreground);
        else (void)service->toggle_language_mode_from_window();
        return 0;
    }
    if (message == kSchemePickerRelease && service != nullptr) {
        if (wparam == VK_SPACE) service->scheme_picker_.release_space();
        else if (service->scheme_picker_.showing()) (void)service->finish_scheme_picker();
        return 0;
    }
    if (message == kSchemePickerCancel && service != nullptr) {
        service->cancel_scheme_picker();
        return 0;
    }
    if (message == kAltCodeDigitPressed && service != nullptr) {
        if (!service->game_operation() && !service->game_gesture_key_) service->append_alt_code_digit(static_cast<unsigned>(wparam));
        return 0;
    }
    if (message == kAltCodeFinished && service != nullptr) {
        if (!service->game_operation() && !service->game_gesture_key_) service->commit_alt_code_preview_from_window();
        return 0;
    }
    if (service && service->game_scene_active() &&
        (window == service->candidate_window_ || window == service->scheme_picker_window_) &&
        (message == WM_NCHITTEST || message == WM_MOUSEACTIVATE ||
         (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST)) &&
        (service->game_operation() || service->game_overlays_blocked() ||
         GetForegroundWindow() != service->game_foreground_)) {
        // A queued click must not select into a different editor after Alt+Tab.
        if (message == WM_NCHITTEST) return HTTRANSPARENT;
        if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATEANDEAT;
        return 0;
    }
    if (service && window == service->scheme_picker_window_) {
        if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_PAINT) {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(window, &paint);
            service->draw_scheme_picker(dc);
            EndPaint(window, &paint);
            return 0;
        }
        if (message == WM_LBUTTONUP && service->scheme_picker_.showing()) {
            const auto y = GET_Y_LPARAM(lparam) - service->scheme_picker_header_;
            if (y >= 0 && service->scheme_picker_row_ > 0) {
                const auto row = y / service->scheme_picker_row_;
                if (row < service->scheme_picker_visible_)
                    (void)service->finish_scheme_picker(service->scheme_picker_first_ + row);
            }
            return 0;
        }
        if (message == WM_DPICHANGED || message == WM_DISPLAYCHANGE || message == WM_SETTINGCHANGE) {
            if (message == WM_DISPLAYCHANGE) service->scheme_indicator_updated_ = 0;
            if (service->scheme_picker_.showing()) (void)service->position_scheme_picker();
            return 0;
        }
        if (message == WM_CANCELMODE) { service->cancel_scheme_picker(); return 0; }
    }
    if (service && window == service->game_scene_notice_) {
        if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (message == WM_NCHITTEST) return HTTRANSPARENT;
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_PAINT) {
            PAINTSTRUCT paint{};
            auto dc = BeginPaint(window, &paint);
            service->draw_scheme_picker(dc, true);
            EndPaint(window, &paint);
            return 0;
        }
        if (message == WM_TIMER && wparam == kGameSceneNoticeTimer) {
            if (service->game_notice_lifetime_.expired(GetTickCount64())) {
                service->game_notice_lifetime_.clear();
                service->hide_game_scene_notice();
            }
            return 0;
        }
        if (message == WM_DISPLAYCHANGE) {
            service->hide_game_scene_notice();
            return 0;
        }
        if (message == WM_NCDESTROY) {
            service->game_scene_notice_ = nullptr;
            service->game_scene_notice_host_ = nullptr;
        }
    }
    if (message == WM_NCHITTEST && service != nullptr &&
        window == service->candidate_shadow_window_) return HTTRANSPARENT;
    if (message == WM_NCHITTEST && service != nullptr &&
        window == service->candidate_window_ &&
        service->candidate_present_geometry_valid_) {
        const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const int local_x = point.x - service->candidate_present_position_.x;
        const int local_y = point.y - service->candidate_present_position_.y;
        if (local_x < 0 || local_y < 0 ||
            local_x >= service->candidate_content_size_.cx ||
            local_y >= service->candidate_content_size_.cy)
            return HTTRANSPARENT;
    }
    if (message == WM_PAINT && service != nullptr) {
        PAINTSTRUCT paint{};
        BeginPaint(window, &paint);
        if (window == service->candidate_window_ && IsWindowVisible(window))
            static_cast<void>(service->render_candidate_window());
        EndPaint(window, &paint);
        return 0;
    }
    if (message == WM_ERASEBKGND && service != nullptr &&
        window == service->candidate_window_) {
        return 1;
    }
    if (message == WM_MOUSEACTIVATE && service != nullptr &&
        window == service->candidate_window_) {
        return MA_NOACTIVATE;
    }
    if (message == WM_MOUSEWHEEL && service != nullptr &&
        window == service->candidate_window_) {
        const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
        if (delta == 0) return 0;
        const int notches = std::max(1, (delta < 0 ? -delta : delta) / WHEEL_DELTA);
        if (service->alt_code_preview_active_) {
            if (service->shortcut_config_.alt_code_preview_wheel_enabled)
                service->change_alt_code_preview_page(
                    delta > 0 ? -notches : notches);
            return 0;
        }
        if (service->unicode_palette_visible_) {
            POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ScreenToClient(window, &point);
            const UINT dpi = GetDpiForWindow(window);
            const int category_top = dips_to_pixels(kHeaderHeightDip + 8.0F, dpi);
            const int category_bottom = dips_to_pixels(
                kHeaderHeightDip + 8.0F + kUnicodeCategoryHeightDip, dpi);
            if (point.y >= category_top && point.y <= category_bottom)
                service->scroll_unicode_categories(
                    -static_cast<float>(delta) * 48.0F /
                    static_cast<float>(WHEEL_DELTA));
            else
                service->scroll_unicode_palette_rows(
                    delta > 0 ? -notches : notches);
            return 0;
        }
        service->scroll_expanded_candidates(delta > 0 ? -notches : notches);
        return 0;
    }
    if (message == WM_MOUSEMOVE && service != nullptr &&
        window == service->candidate_window_) {
        const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        service->unicode_hover_point_ = point;
        const auto target = service->hit_test(point);
        if (target != service->hovered_target_) {
            const bool old_cursor = service->hovered_target_.has_value() &&
                                    service->hovered_target_->kind ==
                                        HitKind::pinyin_cursor;
            const bool new_cursor = target.has_value() &&
                                    target->kind == HitKind::pinyin_cursor;
            service->hovered_target_ = target;
            if (!(old_cursor && new_cursor))
                InvalidateRect(window, nullptr, FALSE);
        } else if (service->unicode_palette_visible_ && target.has_value() &&
                   target->kind == HitKind::unicode_item) {
            InvalidateRect(window, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, window, 0};
        TrackMouseEvent(&tracking);
        return 0;
    }
    if (message == WM_MOUSELEAVE && service != nullptr &&
        window == service->candidate_window_) {
        service->hovered_target_.reset();
        if (service->game_scene_active()) service->pressed_target_.reset();
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }
    if (message == WM_LBUTTONDOWN && service != nullptr &&
        window == service->candidate_window_) {
        const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        service->pressed_target_ = service->hit_test(point);
        // A game may own the mouse for camera/control input. A click which
        // ends outside the candidate is not a selection and needs no capture.
        if (service->pressed_target_ && !service->game_scene_active()) SetCapture(window);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }
    if (message == WM_LBUTTONUP && service != nullptr &&
        window == service->candidate_window_) {
        const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const auto released_target = service->hit_test(point);
        const auto pressed_target = service->pressed_target_;
        service->pressed_target_.reset();
        if (GetCapture() == window) ReleaseCapture();
        InvalidateRect(window, nullptr, FALSE);
        if (pressed_target && released_target && *pressed_target == *released_target)
            service->invoke_hit_target(*released_target);
        return 0;
    }
    if (message == WM_CAPTURECHANGED && service != nullptr &&
        window == service->candidate_window_) {
        service->pressed_target_.reset();
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    }
    if (message == WM_SETCURSOR && service != nullptr &&
        window == service->candidate_window_ && LOWORD(lparam) == HTCLIENT) {
        POINT point{};
        GetCursorPos(&point);
        ScreenToClient(window, &point);
        const auto target = service->hit_test(point);
        if (target) {
            SetCursor(LoadCursorW(
                nullptr, target->kind == HitKind::pinyin_cursor ? IDC_IBEAM : IDC_HAND));
            return TRUE;
        }
    }
    if (message == WM_SIZE && service != nullptr &&
        window == service->candidate_window_ && service->render_target_ != nullptr) {
        if (service->candidate_resize_in_progress_) return 0;
        PostMessageW(service->message_window_, kCandidatePlacementReflow, 0, 0);
        return 0;
    }
    if (message == WM_DPICHANGED && service != nullptr &&
        window == service->candidate_window_) {
        // The layered update can deliver this synchronously. Reflow once the
        // frame returns; the OS's suggested bounds need not fit the work area.
        service->blurred_candidate_background_.clear();
        PostMessageW(service->message_window_, kCandidatePlacementReflow, 0, 0);
        return 0;
    }
    if ((message == WM_THEMECHANGED || message == WM_SETTINGCHANGE ||
         message == WM_DWMCOLORIZATIONCOLORCHANGED) && service != nullptr) {
        service->update_language_bar();
        if (window == service->candidate_window_) {
            service->refresh_candidate_theme(true);
            service->apply_candidate_window_effects();
            if (message == WM_SETTINGCHANGE)
                PostMessageW(service->message_window_, kCandidatePlacementReflow, 0, 0);
            else InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    }
    if (message == WM_DISPLAYCHANGE && service != nullptr &&
        window == service->candidate_window_) {
        service->blurred_candidate_background_.clear();
        service->discard_device_resources();
        PostMessageW(service->message_window_, kCandidatePlacementReflow, 0, 0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

HWND TextService::game_typing_surface() const noexcept {
    if (!game_input_scene_ || !game_keyboard_focus_ || !foreground_focus_ ||
        (shortcut_config_.input_scheme != "full_pinyin" && shortcut_config_.input_scheme != "exact_code")) return nullptr;
#ifdef OWO_TSF_TEST_ACCESS
    if (test_game_typing_surface_ && test_edit_foreground == test_game_typing_surface_ &&
        game_foreground_ == test_game_typing_surface_) return test_game_typing_surface_;
#endif
    return active_sdl3_text_surface(game_foreground_) ? game_foreground_ : nullptr;
}

std::function<HWND()> TextService::game_write_check(ITfContext* context) {
    if (!game_typing_only_) return {};
    return [owner = Microsoft::WRL::ComPtr<TextService>(this), context,
            game = game_foreground_, epoch = game_session_epoch_]() -> HWND {
        return owner->game_typing_only_ && owner->game_session_epoch_ == epoch &&
            game && owner->game_typing_surface() == game && owner->plugin_context_is_current(context) ? game : nullptr;
    };
}

bool TextService::dispatch_game_queue_key(WPARAM key, LPARAM flags) {
    // SDL-style loops can handle a WM_KEYDOWN as a gameplay event before
    // forwarding it for text translation. Offer it to the foreground TIP at
    // removal time, on this thread only. Never synthesize or replay input.
    const auto game = game_foreground_;
    if (!game || !game_input_scene_ || game_dispatch_in_progress_ || !thread_manager_ ||
        !has_scheme_keyboard_focus(game) || GetForegroundWindow() != game ||
        key_down(VK_LWIN) || key_down(VK_RWIN) || !game_press_slot(key, flags) ||
        (!plugin_scheme_selected() && !should_eat_key(key))) return false;
    auto focused = GetFocus();
    if (!focused || GetAncestor(focused, GA_ROOT) != game) return false;
    const auto epoch = game_session_epoch_;
    game_dispatch_in_progress_ = true;
    struct Restore { bool& busy; ~Restore() { busy = false; } } restore{game_dispatch_in_progress_};
    Microsoft::WRL::ComPtr<ITfKeystrokeMgr> keys;
    Microsoft::WRL::ComPtr<ITfDocumentMgr> doc;
    Microsoft::WRL::ComPtr<ITfContext> context;
    CLSID tip{};
    if (FAILED(thread_manager_->QueryInterface(IID_PPV_ARGS(&keys))) ||
        keys->GetForeground(&tip) != S_OK || !IsEqualCLSID(tip, kTextServiceClsid) ||
        !thread_manager_ || FAILED(thread_manager_->GetFocus(&doc)) || !doc ||
        FAILED(doc->GetTop(&context)) || !context) return false;
    BOOL eaten = FALSE;
    if (keys->TestKeyDown(key, flags, &eaten) != S_OK || !eaten ||
        game_session_epoch_ != epoch || !game_input_scene_ || GetForegroundWindow() != game ||
        GetFocus() != focused || !plugin_context_is_current(context.Get())) return false;
    return keys->KeyDown(key, flags, &eaten) == S_OK && eaten;
}

LRESULT CALLBACK TextService::keyboard_hook_proc(const int code, const WPARAM key,
                                                  const LPARAM flags) {
    auto* service = keyboard_hook_service;
    if (code >= 0 && service && service->game_scene_active()) {
        if (GetForegroundWindow() != service->game_foreground_) return CallNextHookEx(nullptr, code, key, flags);
        const bool released = (static_cast<ULONG_PTR>(flags) & (1ULL << 31)) != 0;
        const auto slot = game_press_slot(key, flags);
        const bool owned = slot && service->game_owned_keys_.test(*slot);
        // Some loops have already delivered the initial down through TSF but
        // still fetch the original message. Do not type it a second time.
        if (owned && !released && !was_key_down(flags)) return 1;
        if (owned && released) {
            if (code == HC_ACTION) {
                BOOL eaten{};
                service->OnKeyUp(nullptr, key, flags, &eaten); // includes cursor/picker release cleanup
            }
            return 1;
        }
        if (owned && was_key_down(flags) && (service->game_operation() || service->game_gesture_key_))
            return 1; // a held text key is not another scene gesture
        // This is the host's existing thread hook, not a global game hook.
        // A PeekMessage(PM_NOREMOVE) is not a second physical press.
        if (const auto claim = service->route_game_key(key, flags, released, true)) {
            if (!*claim) return CallNextHookEx(nullptr, code, key, flags);
            if (code == HC_ACTION) {
                if (released) service->game_gesture_key_ = 0;
                else if (!service->game_gesture_key_ && !(static_cast<ULONG_PTR>(flags) & (1ULL << 30))) {
                    if (!PostMessageW(service->message_window_, kGameSceneGesture, service->game_session_epoch_,
                                      reinterpret_cast<LPARAM>(service->game_foreground_)))
                        return CallNextHookEx(nullptr, code, key, flags);
                    service->game_gesture_key_ = key;
                }
            }
            return 1;
        }
        if (code != HC_ACTION) return CallNextHookEx(nullptr, code, key, flags);
    }
    if (code >= 0 && service != nullptr) {
        const auto bits = static_cast<ULONG_PTR>(flags);
        const bool released = (bits & (1ULL << 31)) != 0;
        const bool repeated = (bits & (1ULL << 30)) != 0;
        const bool alt_context = (bits & (1ULL << 29)) != 0 || key_down(VK_MENU);
        if (key >= VK_NUMPAD0 && key <= VK_NUMPAD9) {
            const auto digit = static_cast<unsigned>(key - VK_NUMPAD0);
            const auto digit_mask = static_cast<std::uint16_t>(1U << digit);
            if (released) {
                service->alt_code_numpad_down_mask_ &=
                    static_cast<std::uint16_t>(~digit_mask);
            } else if (!repeated && alt_context && !key_down(VK_CONTROL) &&
                       (service->alt_code_numpad_down_mask_ & digit_mask) == 0) {
                service->alt_code_numpad_down_mask_ |= digit_mask;
                service->refresh_shortcut_config();
                if (service->shortcut_config_.alt_code_preview_enabled &&
                    service->message_window_ != nullptr)
                    PostMessageW(service->message_window_, kAltCodeDigitPressed,
                                 digit, 0);
            }
        } else if (is_alt_key(key) && released && service->message_window_ != nullptr) {
            service->alt_code_numpad_down_mask_ = 0;
            PostMessageW(service->message_window_, kAltCodeFinished, 0, 0);
        }
    }
    if (code >= 0 && service != nullptr && key == VK_SPACE) {
        const auto bits = static_cast<ULONG_PTR>(flags);
        const bool released = (bits & (1ULL << 31)) != 0;
        const bool repeated = (bits & (1ULL << 30)) != 0;
        if (!released) {
            // Some hosts inspect keyboard messages with PM_NOREMOVE before TSF
            // can report a preserved key. Suppress the same press only once.
            if (service->language_space_key_suppressed_) return 1;
            service->refresh_shortcut_config();
            const bool picker = service->scheme_picker_shortcut(VK_SPACE);
            if (!key_down(VK_LWIN) && !key_down(VK_RWIN) &&
                service->shortcut_config_.language_shortcut_enabled &&
                (picker || service->shortcut_matches(service->shortcut_config_.language_shortcuts, VK_SPACE))) {
                service->language_space_key_suppressed_ = true;
                if (!repeated && service->message_window_ != nullptr) {
                    activation_trace(picker ? "SCHEME_PICKER_SPACE_HOOK" : "SCHEME_DIRECT_SPACE_HOOK");
                    PostMessageW(service->message_window_, kLanguageShortcutPressed, picker,
                                 reinterpret_cast<LPARAM>(GetForegroundWindow()));
                }
                return 1;
            }
        } else if (service->language_space_key_suppressed_) {
            service->language_space_key_suppressed_ = false;
            if (service->message_window_)
                PostMessageW(service->message_window_, kSchemePickerRelease, VK_SPACE, 0);
            return 1;
        }
    }
    if (code == HC_ACTION && service && service->message_window_) {
        const auto bits = static_cast<ULONG_PTR>(flags);
        const bool released = (bits & (1ULL << 31)) != 0;
        const int other_ctrl = (bits & (1ULL << 24)) != 0 ? VK_LCONTROL : VK_RCONTROL;
        if (released && is_control_key(key) && !key_down(other_ctrl) && service->scheme_picker_binding_enabled())
            PostMessageW(service->message_window_, kSchemePickerRelease, VK_CONTROL, 0);
        if (!released && key != VK_SPACE && key != VK_ESCAPE && !is_control_key(key) && service->scheme_picker_.showing())
            PostMessageW(service->message_window_, kSchemePickerCancel, 0, 0);
    }
    if (code >= 0 && service && key == VK_ESCAPE && service->message_window_) {
        const bool released = (static_cast<ULONG_PTR>(flags) & (1ULL << 31)) != 0;
        if (released) {
            if (std::exchange(service->scheme_picker_escape_suppressed_, false)) return 1;
        } else if (service->scheme_picker_.showing() || service->scheme_picker_escape_suppressed_) {
            if (!std::exchange(service->scheme_picker_escape_suppressed_, true)) {
                activation_trace("SCHEME_PICKER_ESCAPE_HOOK");
                PostMessageW(service->message_window_, kSchemePickerCancel, 0, 0);
            }
            return 1; // cancel the picker, not the underlying composition
        }
    }
    if (code == HC_ACTION && service && service->game_input_scene_ &&
        !(static_cast<ULONG_PTR>(flags) & (1ULL << 31))) {
        Microsoft::WRL::ComPtr<ITfKeyEventSink> lifetime(service);
        if (service->dispatch_game_queue_key(key, flags)) return 1;
        const auto slot = game_press_slot(key, flags);
        if (was_key_down(flags) && slot && service->game_owned_keys_.test(*slot) &&
            service->game_foreground_ == GetForegroundWindow()) return 1;
    }
    return CallNextHookEx(nullptr, code, key, flags);
}

bool TextService::has_scheme_keyboard_focus(HWND foreground) const noexcept {
    return foreground_focus_ && owns_foreground_keyboard_thread(foreground);
}

void TextService::sync_scheme_keyboard_hook() noexcept {
    if (!message_window_ || !game_keyboard_focus_ || game_scene_active() || !ctrl_space_switch_enabled() || !has_scheme_keyboard_focus(GetForegroundWindow())) {
        stop_scheme_keyboard_hook();
        return;
    }
    if (scheme_keyboard_hook_ || keyboard_hook_service != this) return;
    const auto module = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(message_window_, GWLP_HINSTANCE));
    scheme_keyboard_hook_ = SetWindowsHookExW(WH_KEYBOARD_LL, scheme_keyboard_proc, module, 0);
    activation_trace("SCHEME_EARLY_HOOK", scheme_keyboard_hook_ ? S_OK : HRESULT_FROM_WIN32(GetLastError()));
}

void TextService::stop_scheme_keyboard_hook() noexcept {
    if (auto hook = std::exchange(scheme_keyboard_hook_, nullptr)) UnhookWindowsHookEx(hook);
    scheme_physical_space_captured_ = false;
}

LRESULT CALLBACK TextService::scheme_keyboard_proc(int code, WPARAM message, LPARAM data) {
    auto* service = keyboard_hook_service;
    if (code == HC_ACTION && service && !service->game_scene_active() && service->scheme_keyboard_hook_ && service->message_window_) {
        const auto& key = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(data);
        const bool released = message == WM_KEYUP || message == WM_SYSKEYUP;
        const auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
        const auto foreground = GetForegroundWindow();
        // Keep the early path limited to the shortcut in the foreground OwO
        // input thread. No text, logging, I/O or plugin handling in this hook.
        if (key.vkCode == VK_SPACE && released && std::exchange(service->scheme_physical_space_captured_, false)) {
            PostMessageW(service->message_window_, kSchemePickerRelease, VK_SPACE, 0);
            return 1;
        }
        if (service->has_scheme_keyboard_focus(foreground)) {
            if (key.vkCode == VK_SPACE && !released && service->scheme_physical_space_captured_) return 1;
            if (key.vkCode == VK_SPACE && !released && service->ctrl_space_switch_enabled() &&
                down(VK_CONTROL) && !down(VK_SHIFT) && !down(VK_MENU) && !down(VK_LWIN) && !down(VK_RWIN)) {
                if (PostMessageW(service->message_window_, kLanguageShortcutPressed, kSchemeEarlyGesture,
                    reinterpret_cast<LPARAM>(foreground))) {
                    service->scheme_physical_space_captured_ = true;
                    return 1;
                }
            } else if (released && is_control_key(key.vkCode) && service->scheme_picker_binding_enabled()) {
                const int other = key.vkCode == VK_RCONTROL || (key.flags & LLKHF_EXTENDED) ? VK_LCONTROL : VK_RCONTROL;
                if (!down(other)) PostMessageW(service->message_window_, kSchemePickerRelease, VK_CONTROL, 0);
            } else if (key.vkCode == VK_ESCAPE && (service->scheme_picker_.showing() || service->scheme_picker_escape_suppressed_)) {
                const bool captured = std::exchange(service->scheme_picker_escape_suppressed_, !released);
                if (!released && !captured) PostMessageW(service->message_window_, kSchemePickerCancel, 0, 0);
                if (!released || captured) return 1;
            } else if (!released && key.vkCode != VK_SPACE && !is_control_key(key.vkCode) && service->scheme_picker_.showing()) {
                PostMessageW(service->message_window_, kSchemePickerCancel, 0, 0);
            }
        }
    }
    return CallNextHookEx(nullptr, code, message, data);
}

void TextService::queue_candidate_request(const CandidateRequestReason reason) {
    if (plugin_scheme_selected()) { queue_plugin_compose(); return; }
    schedule_candidate_request(reason);
    if constexpr (!ZeroCandidate::kAutomaticGenerationPaused) { if (!game_typing_only_) zero_candidate_.observe(); }
}

bool TextService::symbol_composition_enabled() const noexcept {
    return chinese_mode_ && shortcut_config_.input_scheme == "full_pinyin" &&
        shortcut_config_.pinyin_symbol_compatibility_enabled && !is_agent_mode();
}

bool TextService::apostrophe_is_separator() const noexcept {
    return shortcut_config_.input_scheme == "exact_code" ||
        (shortcut_config_.separator_shortcut_enabled &&
         std::find(shortcut_config_.separator_shortcuts.begin(), shortcut_config_.separator_shortcuts.end(),
            "Quote") != shortcut_config_.separator_shortcuts.end());
}

void TextService::insert_composition_character(const wchar_t character, const bool manual_break) {
    input_cursor_ = std::min(input_cursor_, input_buffer_.size());
    const auto at = input_cursor_;
    for (auto& offset : manual_breaks_) if (offset >= at) ++offset;
    insert_at_pinyin_cursor(input_buffer_, segmented_input_, input_cursor_, character);
    if (manual_break) {
        manual_breaks_.push_back(at);
        std::sort(manual_breaks_.begin(), manual_breaks_.end());
    }
}

void TextService::consume_manual_breaks(const std::size_t count) {
    std::erase_if(manual_breaks_, [count](const auto offset) { return offset < count; });
    for (auto& offset : manual_breaks_) offset -= count;
}

std::optional<std::size_t> TextService::candidate_number_slot(const WPARAM key) const noexcept {
    if (command_modifier_down() || key_down(VK_SHIFT)) return std::nullopt;
    const WPARAM first = shortcut_config_.candidate_selection_numpad ? VK_NUMPAD1 : '1';
    if (key >= first && key <= first + 8) return static_cast<std::size_t>(key - first);
    return std::nullopt;
}

std::optional<std::wstring> TextService::composition_symbol_for_key(const WPARAM key, const bool advance) {
    // Plain 1–9 in the configured area select; digits from the other area
    // (and 0, which has no candidate slot) enter the composition as literals.
    // NumLock-off navigation and Alt-code input remain on their native paths.
    if (!command_modifier_down() && !key_down(VK_SHIFT)) {
        const bool numpad = key >= VK_NUMPAD0 && key <= VK_NUMPAD9;
        if (numpad || (key >= '0' && key <= '9')) {
            if (candidate_number_slot(key)) return std::nullopt;
            const auto zero = numpad ? WPARAM{VK_NUMPAD0} : WPARAM{'0'};
            return std::wstring(1, static_cast<wchar_t>(L'0' + key - zero));
        }
    }
    if (key == VK_OEM_7 && !key_down(VK_SHIFT) && apostrophe_is_separator()) return std::nullopt;
    if (chinese_punctuation_enabled_) {
        if (auto value = chinese_punctuation_for_key(key, advance)) return value;
    }
    BYTE keys[256]{};
    if (!GetKeyboardState(keys)) return std::nullopt;
    wchar_t characters[8]{};
    const auto layout = GetKeyboardLayout(0);
    // Windows 11 supports bit 2: querying must not mutate dead-key state.
    const auto count = ToUnicodeEx(static_cast<UINT>(key),
        MapVirtualKeyExW(static_cast<UINT>(key), MAPVK_VK_TO_VSC, layout), keys,
        characters, 8, 4, layout);
    if (count <= 0 || count > 8) return std::nullopt;
    const auto c = characters[0];
    if (!((c >= L'!' && c <= L'/') || (c >= L':' && c <= L'@') ||
          (c >= L'[' && c <= L'`') || (c >= L'{' && c <= L'~') || c >= 0x80)) return std::nullopt;
    return std::wstring(characters, static_cast<std::size_t>(count));
}

bool TextService::is_agent_mode() const noexcept {
    return !game_typing_only_ && !plugin_scheme_selected() && ((!input_buffer_.empty() && input_buffer_.front() == L'v') ||
           !agent_session_id_.empty());
}

std::wstring TextService::agent_preview_text() const {
    if (!is_agent_mode() || !agent_response_visible_) return {};
    if (agent_trust_pending_) return L"v：无法验证当前窗口。信任后允许向第三方 Agent 发送请求和上下文？";
    std::wstring preview = L"v";
    if (!agent_message_.empty()) {
        preview.push_back(L' ');
        preview.append(agent_message_);
    }
    preview.append(L"    [");
    preview.append(agent_status_label(agent_status_));
    preview.push_back(L']');
    return preview;
}

bool TextService::check_agent_window(const agent::Action action) {
    Microsoft::WRL::ComPtr<ITfDocumentMgr> document;
    Microsoft::WRL::ComPtr<ITfContext> context;
    InputContextResolution resolution;
    if (thread_manager_ && SUCCEEDED(thread_manager_->GetFocus(&document)) && document &&
        SUCCEEDED(document->GetTop(&context)) && plugin_context_is_current(context.Get())) {
        auto* edit = new (std::nothrow) SchemeEditSession(context.Get(), [&](TfEditCookie cookie) {
            resolution = resolve_input_context(context.Get(), cookie);
            return S_OK;
        });
        if (edit) {
            HRESULT result = E_FAIL;
            const auto request = context->RequestEditSession(client_id_, edit, TF_ES_SYNC | TF_ES_READ, &result);
            edit->Release();
            if (FAILED(request) || FAILED(result)) resolution = {};
        }
    }
    if (resolution.safety == InputMethodContextSafety::allowed &&
        (!agent_trust_context_ || (same_context(context.Get(), agent_trust_context_.Get()) &&
                                  edit_window_identity(resolution) == agent_trust_window_))) return true;
    if (agent_trust_context_ && same_context(context.Get(), agent_trust_context_.Get()) &&
        edit_window_identity(resolution) == agent_trust_window_ && !agent_trust_pending_ &&
        advanced_edit_allowed(resolution, agent_trust_window_)) return true;

    // Only a new submit can ask for consent. A page or command must never
    // inherit approval from another window or open a new session on its own.
    if (resolution.ordinary_input && action == agent::Action::submit && agent_session_id_.empty() &&
        !agent_trust_context_) {
        agent_trust_context_ = context;
        agent_trust_window_ = edit_window_identity(resolution);
        agent_trust_pending_ = true;
        candidates_ = {L"仅本次信任", L"取消"};
        candidate_consumed_.assign(candidates_.size(), 0);
    } else {
        candidate_consumed_.clear();
        candidates_.clear();
        agent_message_ = L"无法在当前输入位置安全调用 Agent";
        agent_status_ = agent::Status::error;
    }
    clear_deferred_candidate_selection();
    clear_deferred_punctuation();
    candidate_request_pending_ = false;
    candidate_refinement_pending_ = false;
    deferred_page_direction_ = 0;
    candidate_groups_.clear();
    candidate_page_ = 0;
    has_more_candidates_ = false;
    candidates_expanded_ = false;
    agent_response_visible_ = true;
    agent_commands_.clear();
    agent_executing_command_.clear();
    hovered_target_.reset();
    pressed_target_.reset();
    update_candidate_window();
    return false;
}

void TextService::choose_agent_window_trust(const bool accept) {
    if (!agent_trust_pending_) return;
    agent_trust_pending_ = false;
    agent_response_visible_ = false;
    candidates_.clear();
    candidate_consumed_.clear();
    if (accept) {
        queue_agent_action(agent::Action::submit);
    } else {
        agent_trust_context_.Reset();
        agent_trust_window_ = {};
        if (input_buffer_.size() > 1) queue_candidate_request();
        else update_candidate_window();
    }
}

void TextService::queue_agent_action(const agent::Action action,
                                     std::string command_id,
                                     const std::uint32_t page,
                                     const std::uint64_t task_revision,
                                     std::vector<agent::SlotUpdate> slot_updates) {
    if (game_typing_only_ || !check_agent_window(action)) return;
    if (agent_session_id_.empty()) {
        agent_session_id_ = new_agent_session_id();
        agent_last_request_id_.clear();
        agent_state_revision_ = 0;
    }
    if (agent_session_id_.empty()) {
        agent_status_ = agent::Status::error;
        agent_message_ = L"无法创建 Agent 会话";
        agent_response_visible_ = true;
        update_candidate_window();
        return;
    }
    agent::Request request;
    request.action = action;
    request.session_id = agent_session_id_;
    const auto request_id = next_request_id_++;
    request.request_id = "req-" + std::to_string(request_id);
    request.parent_request_id = agent_last_request_id_;
    request.idempotency_key = request.request_id;
    request.capabilities = {"protocol.negotiation", "input.structured",
                            "context.entries", "context.privacy",
                            "commands.risk", "errors.structured", "state.progress",
                            "tasks.slots", "tasks.incremental"};
    request.required_features = {"protocol.negotiation", "input.structured",
                                 "commands.risk", "errors.structured", "tasks.slots"};
    if (action == agent::Action::submit) {
        std::wstring input = staged_text();
        if (input_buffer_.size() > 1)
            input.append(std::wstring_view(input_buffer_).substr(1));
        request.user_input = utf8_from_wide(input);
        agent_last_submitted_pinyin_.clear();
        for (const auto& fragment : staged_candidates_)
            agent_last_submitted_pinyin_.append(fragment.source_input);
        if (input_buffer_.size() > 1)
            agent_last_submitted_pinyin_.append(
                std::wstring_view(input_buffer_).substr(1));
        std::wstring segmented = segmented_input_;
        if (!segmented.empty() && segmented.front() == L'v') segmented.erase(0, 1);
        std::wstring pending = input_buffer_.size() > 1
            ? std::wstring(std::wstring_view(input_buffer_).substr(1)) : std::wstring{};
        request.input_details.raw_pinyin = utf8_from_wide(agent_last_submitted_pinyin_);
        request.input_details.segmented_pinyin = utf8_from_wide(segmented);
        request.input_details.selected_text = utf8_from_wide(staged_text());
        request.input_details.pending_pinyin = utf8_from_wide(pending);
        request.input_details.natural_language = request.user_input;
        request.input_details.input_mode = "agent";
        request.input_details.correction_enabled = correction_enabled_;
    }
    if (action == agent::Action::submit) {
        request.application = current_agent_application(agent_context_id_);
        if (!request.application.sensitive_input) {
            request.session_context = utf8_from_wide(recent_agent_context_);
            if (!request.session_context.empty()) {
                request.context_entries.push_back({
                    agent_context_id_, request.application, request.session_context,
                    GetTickCount64(), "current_input", "owo_commit",
                    current_unix_time_ms(), 1000, true});
            }
        }
    }
    request.command_id = std::move(command_id);
    request.page = page;
    request.task_revision = task_revision != 0 ? task_revision : agent_task_.revision;
    request.slot_updates = std::move(slot_updates);
    const auto encoded = agent::encode_request(request);
    if (encoded.empty()) {
        agent_status_ = agent::Status::error;
        agent_message_ = L"Agent 请求为空或格式无效";
        agent_response_visible_ = true;
        update_candidate_window();
        return;
    }
    ++context_generation_;
    candidate_refinement_pending_ = false;
    deferred_page_direction_ = 0;
    {
        std::lock_guard lock(request_mutex_);
        pending_request_ = PendingRequest{
            static_cast<std::uint8_t>(protocol::MessageType::agent_request),
            request_id, context_generation_, 0, wide_from_utf8(encoded), false, true,
            {}, {}};
    }
    active_candidate_request_id_ = request_id;
    latest_candidate_request_id_.store(request_id, std::memory_order_release);
    agent_last_request_id_ = request.request_id;
    if (action == agent::Action::submit) agent_request_submitted_ = true;
    agent_request_pending_ = action != agent::Action::cancel;
    agent_status_ = action == agent::Action::cancel
        ? agent::Status::completed : agent::Status::thinking;
    if (action != agent::Action::poll) {
        agent_message_.clear();
        agent_executing_command_.clear();
        agent_commands_.clear();
        candidates_.clear();
        candidate_consumed_.clear();
        candidate_groups_.clear();
        agent_response_visible_ = true;
    }
    request_ready_.notify_one();
    update_candidate_window();
}

void TextService::apply_agent_task(const agent::TaskDraft& task) {
    agent_task_ = task;
    if (task.intent.empty() || agent_last_submitted_pinyin_.empty()) return;
    std::wstring remaining;
    for (const auto& range : task.unconsumed_ranges) {
        if (range.start >= range.end || range.end > agent_last_submitted_pinyin_.size()) continue;
        remaining.append(std::wstring_view(agent_last_submitted_pinyin_).substr(
            range.start, range.end - range.start));
    }
    input_buffer_ = L"v" + remaining;
    input_cursor_ = input_buffer_.size();
    segmented_input_ = remaining;
    staged_candidates_.clear();
    staged_cursor_ = 0;
    reset_learning_chain();
}

bool TextService::select_agent_command(const std::size_t index) {
    if (index >= agent_commands_.size()) return false;
    const auto command = agent_commands_[index];
    if (command.high_risk) return false;
    if ((command.commit_task || !command.slot_updates.empty()) &&
        (agent_task_.intent.empty() || command.task_revision != agent_task_.revision)) {
        agent_status_ = agent::Status::error;
        agent_message_ = L"任务状态已更新，请重新选择";
        agent_response_visible_ = true;
        update_candidate_window();
        return false;
    }
    if (!command.slot_updates.empty()) {
        auto updated = agent_task_;
        for (const auto& patch : command.slot_updates) {
            auto slot = std::find_if(updated.slots.begin(), updated.slots.end(),
                [&](const auto& item) { return item.id == patch.slot_id; });
            if (slot != updated.slots.end() && slot->locked && slot->value != patch.value) {
                agent_status_ = agent::Status::error;
                agent_message_ = L"该任务槽位已经锁定";
                agent_response_visible_ = true;
                update_candidate_window();
                return false;
            }
            if (slot == updated.slots.end()) {
                updated.slots.push_back({patch.slot_id, patch.slot_id, patch.value,
                                         patch.consumed_ranges, patch.lock, 1000});
            } else {
                slot->value = patch.value;
                slot->source_ranges = patch.consumed_ranges;
                slot->locked = patch.lock;
                slot->confidence_milli = 1000;
            }
            for (const auto& consumed : patch.consumed_ranges) {
                std::vector<agent::PinyinRange> remainder;
                for (const auto& range : updated.unconsumed_ranges) {
                    if (consumed.end <= range.start || consumed.start >= range.end) {
                        remainder.push_back(range);
                        continue;
                    }
                    if (range.start < consumed.start)
                        remainder.push_back({range.start, consumed.start});
                    if (consumed.end < range.end)
                        remainder.push_back({consumed.end, range.end});
                }
                updated.unconsumed_ranges = std::move(remainder);
            }
        }
        updated.revision = command.task_revision + 1;
        apply_agent_task(updated);
    }
    queue_agent_action(agent::Action::select, command.id, 0,
                       command.task_revision, command.slot_updates);
    return true;
}

void TextService::cancel_agent_session() {
    agent_trust_pending_ = false;
    agent_trust_context_.Reset();
    agent_trust_window_ = {};
    if (agent_session_id_.empty()) return;
    agent::Request cancel;
    cancel.action = agent::Action::cancel;
    cancel.session_id = agent_session_id_;
    const auto request_id = next_request_id_++;
    cancel.request_id = "req-" + std::to_string(request_id);
    cancel.parent_request_id = agent_last_request_id_;
    cancel.idempotency_key = cancel.request_id;
    cancel.capabilities = {"protocol.negotiation", "input.structured",
                           "context.entries", "context.privacy", "commands.risk",
                           "errors.structured", "state.progress", "tasks.slots",
                           "tasks.incremental"};
    cancel.required_features = {"protocol.negotiation", "errors.structured"};
    const auto encoded = agent::encode_request(cancel);
    if (!encoded.empty()) {
        std::lock_guard lock(request_mutex_);
        feedback_requests_.push_back(PendingRequest{
            static_cast<std::uint8_t>(protocol::MessageType::agent_request),
            request_id, context_generation_, 0, wide_from_utf8(encoded),
            false, true, {}, {}});
        request_ready_.notify_one();
    }
    agent_session_id_.clear();
    agent_last_request_id_.clear();
    agent_state_revision_ = 0;
    agent_task_ = {};
    agent_request_pending_ = false;
    agent_response_visible_ = false;
    agent_message_.clear();
    agent_executing_command_.clear();
    agent_commands_.clear();
}

void TextService::poll_game_config_change() {
    // Don't make WASD/frame-sensitive hotkeys reload the plugin store and config.
    // The foreground game timer only reads file metadata until a save occurs.
    if (!game_operation() || game_config_file_.empty()) return;
    const auto now = GetTickCount64();
    if (now < game_config_check_after_) return;
    game_config_check_after_ = now + 2000;
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (GetFileAttributesExW(game_config_file_.c_str(), GetFileExInfoStandard, &info) &&
        CompareFileTime(&info.ftLastWriteTime, &game_config_write_time_) != 0) {
        game_config_write_time_ = info.ftLastWriteTime;
        refresh_shortcut_config(true);
    }
}

void TextService::refresh_shortcut_config(const bool force) {
    const auto now = GetTickCount64();
    if (!force && shortcut_config_initialized_ && now < next_shortcut_config_refresh_) return;
    next_shortcut_config_refresh_ = now + kShortcutConfigRefreshIntervalMs;
    refresh_candidate_theme(force);
    if (!shortcut_config_initialized_) {
        const auto path = config::default_config_path();
        if (path.empty()) return;
        const auto loaded = shortcut_config_store_.load(path);
        if (!loaded.success) return;
        game_config_file_ = path;
        shortcut_config_initialized_ = true;
        shortcut_config_ = shortcut_config_store_.snapshot();
        saved_input_scheme_ = shortcut_config_.input_scheme;
        if (shortcut_config_.input_scheme_order.empty())
            shortcut_config_.input_scheme_order = config::legacy_input_scheme_order(shortcut_config_.input_scheme);
        shortcut_config_.input_scheme = next_input_scheme({});
        if (shortcut_config_.input_scheme != "english") last_composing_scheme_ = shortcut_config_.input_scheme;
        chinese_mode_ = shortcut_config_.input_scheme != "english";
        apply_plugin_scheme_shortcuts(true);
        chinese_punctuation_enabled_ = shortcut_config_.chinese_punctuation_enabled;
        sync_preserved_language_key();
        return;
    }
    const auto reloaded = shortcut_config_store_.reload();
    if (reloaded.success) {
        const bool configured_punctuation = shortcut_config_.chinese_punctuation_enabled;
        const auto configured_scheme = shortcut_config_.input_scheme;
        shortcut_config_ = shortcut_config_store_.snapshot();
        if (!shortcut_config_.candidate_undo_enabled) {
            if (candidate_undo_) clear_candidate_undo();
            if (undo_preview_in_window_) clear_composition();
        }
        const bool legacy = shortcut_config_.input_scheme_order.empty();
        if (legacy) shortcut_config_.input_scheme_order = config::legacy_input_scheme_order(shortcut_config_.input_scheme);
        const auto& order = shortcut_config_.input_scheme_order;
        const bool keep = (system_keyboard_closed_ && configured_scheme == "english") ||
            (std::ranges::find(order, configured_scheme) != order.end() &&
             !(legacy && saved_input_scheme_ != shortcut_config_.input_scheme));
        saved_input_scheme_ = shortcut_config_.input_scheme;
        shortcut_config_.input_scheme = configured_scheme;
        if (!keep) {
            const auto next = next_input_scheme({});
            if (next != configured_scheme) activate_input_scheme(next);
        }
        apply_plugin_scheme_shortcuts(false);
        if (configured_punctuation != shortcut_config_.chinese_punctuation_enabled)
            chinese_punctuation_enabled_ = shortcut_config_.chinese_punctuation_enabled;
        if (!shortcut_config_.alt_code_preview_enabled)
            finish_alt_code_preview();
        sync_preserved_language_key();
        sync_scheme_keyboard_hook();
    }
}

void TextService::refresh_candidate_theme(const bool force) {
    const auto now = GetTickCount64();
    if (!force && now < next_candidate_theme_refresh_) return;
    next_candidate_theme_refresh_ = now + 1000;
    const auto data_root = config::local_data_root();
    const bool light = personalization_uses_light_theme(L"AppsUseLightTheme");
    const auto loaded = plugin::load_active_candidate_theme(
        data_root.empty() ? std::filesystem::path{} : data_root / L"plugins", light);
    const auto unicode_loaded = plugin::load_active_unicode_palette(
        data_root.empty() ? std::filesystem::path{} : data_root / L"plugins");
    const plugin::CandidateTheme next = loaded.active ? loaded.theme
                                                       : plugin::default_candidate_theme(light);
    const bool next_light_palette = loaded.active ? loaded.light_palette : light;
    const auto source = loaded.active ? loaded.plugin_id + "@" + loaded.version
                                      : std::string{};
    const auto unicode_source = unicode_loaded.active
        ? unicode_loaded.plugin_id + "@" + unicode_loaded.version : std::string{};
    const bool unicode_changed = unicode_loaded.palette != unicode_palette_ ||
                                 unicode_source != unicode_palette_source_;
    if (unicode_changed) {
        unicode_palette_ = unicode_loaded.active
            ? unicode_loaded.palette : plugin::UnicodePalette{};
        unicode_palette_source_ = unicode_source;
        unicode_category_index_ = 0;
        unicode_scroll_row_ = 0;
        unicode_category_scroll_offset_dip_ = 0.0F;
        if (unicode_palette_.categories.empty()) unicode_palette_visible_ = false;
    }
    if (next == candidate_theme_ && source == candidate_theme_source_ &&
        next_light_palette == candidate_light_palette_) {
        if (unicode_changed) update_candidate_window();
        return;
    }
    candidate_theme_ = next;
    candidate_light_palette_ = next_light_palette;
    candidate_theme_source_ = source;
    blurred_candidate_background_.clear();
    discard_device_resources();
    if (candidate_window_ != nullptr) {
        // Capture against the old shadow geometry before publishing the new one.
        update_candidate_window();
    }
}

void TextService::sync_preserved_language_key() {
    const std::vector<std::string> desired = !game_operation() && shortcut_config_.language_shortcut_enabled
                                    ? shortcut_config_.language_shortcuts
                                    : std::vector<std::string>{};
    const std::vector<std::string> game = game_scene_active() && shortcut_config_.game_mode_enabled
        ? shortcut_config_.game_mode_shortcuts : std::vector<std::string>{};
    const bool use_picker = !game_operation() && scheme_picker_binding_enabled();
    if (desired == preserved_language_shortcuts_ && game == preserved_game_shortcuts_ && use_picker == preserved_scheme_picker_enabled_) return;
    clear_preserved_language_key();
    cancel_scheme_picker();
    scheme_picker_.reset();
    preserved_scheme_picker_enabled_ = use_picker;
    preserved_language_shortcuts_ = desired; // a conflicting registration still has the existing thread-hook fallback
    preserved_game_shortcuts_ = game;
    for (const auto& binding : game) {
        TF_PRESERVEDKEY key{};
        if (preserved_shortcut(binding, key)) game_chords_.push_back(key);
    }
    if ((desired.empty() && game.empty()) || !thread_manager_ || client_id_ == TF_CLIENTID_NULL) return;
    ITfKeystrokeMgr* manager = nullptr;
    if (FAILED(thread_manager_->QueryInterface(IID_PPV_ARGS(&manager)))) return;
    constexpr wchar_t description[] = L"OwO 切换输入方案";
    constexpr wchar_t game_description[] = L"OwO 切换游戏操作 / 输入";
    for (auto& key : game_chords_) {
        const auto guid = game_binding_guid(key.uVKey);
        if (SUCCEEDED(manager->PreserveKey(client_id_, guid,
                &key, game_description, static_cast<ULONG>(std::size(game_description) - 1))))
            preserved_language_keys_.push_back({key, guid});
    }
    for (const auto& shortcut : desired) {
        if (std::ranges::find(game, shortcut) != game.end()) continue;
        TF_PRESERVEDKEY key{};
        if (!preserved_shortcut(shortcut, key)) continue;
        const auto& guid = use_picker && shortcut == "Ctrl+Space" ? kSchemePickerPreservedKeyGuid : kLanguageModePreservedKeyGuid;
        if (SUCCEEDED(manager->PreserveKey(
                client_id_, guid, &key, description,
                static_cast<ULONG>(std::size(description) - 1)))) {
            preserved_language_keys_.push_back({key, guid});
        }
    }
    manager->Release();
}

void TextService::clear_preserved_language_key() noexcept {
    preserved_language_shortcuts_.clear();
    preserved_game_shortcuts_.clear();
    game_chords_.clear();
    preserved_scheme_picker_enabled_ = false;
    if (preserved_language_keys_.empty() || thread_manager_ == nullptr) return;
    ITfKeystrokeMgr* manager = nullptr;
    if (SUCCEEDED(thread_manager_->QueryInterface(IID_PPV_ARGS(&manager)))) {
        for (auto& binding : preserved_language_keys_)
            manager->UnpreserveKey(binding.guid, &binding.key);
        manager->Release();
    }
    preserved_language_keys_.clear();
}

void TextService::initialize_language_compartment() {
    if (thread_manager_ == nullptr ||
        language_compartment_sink_cookie_ != TF_INVALID_COOKIE) return;
    ITfCompartmentMgr* compartments = nullptr;
    if (FAILED(thread_manager_->QueryInterface(IID_PPV_ARGS(&compartments)))) return;
    ITfCompartment* compartment = nullptr;
    const HRESULT found = compartments->GetCompartment(
        GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, &compartment);
    compartments->Release();
    if (FAILED(found) || compartment == nullptr) return;
    system_keyboard_closed_ = false;

    // Keep the TSF profile open to receive the scheme shortcut in English.
    // Pass-through itself follows the selected OwO provider, not a stale host value.
    VARIANT initial_mode{};
    initial_mode.vt = VT_I4;
    initial_mode.lVal = 1;
    compartment->SetValue(client_id_, &initial_mode);

    ITfSource* source = nullptr;
    if (SUCCEEDED(compartment->QueryInterface(IID_PPV_ARGS(&source)))) {
        source->AdviseSink(IID_ITfCompartmentEventSink,
                           static_cast<ITfCompartmentEventSink*>(this),
                           &language_compartment_sink_cookie_);
        source->Release();
    }
    compartment->Release();
}

void TextService::uninitialize_language_compartment() noexcept {
    if (thread_manager_ == nullptr ||
        language_compartment_sink_cookie_ == TF_INVALID_COOKIE) return;
    ITfCompartmentMgr* compartments = nullptr;
    if (SUCCEEDED(thread_manager_->QueryInterface(IID_PPV_ARGS(&compartments)))) {
        ITfCompartment* compartment = nullptr;
        if (SUCCEEDED(compartments->GetCompartment(
                GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, &compartment)) &&
            compartment != nullptr) {
            ITfSource* source = nullptr;
            if (SUCCEEDED(compartment->QueryInterface(IID_PPV_ARGS(&source)))) {
                source->UnadviseSink(language_compartment_sink_cookie_);
                source->Release();
            }
            compartment->Release();
        }
        compartments->Release();
    }
    language_compartment_sink_cookie_ = TF_INVALID_COOKIE;
}

std::optional<bool> TextService::system_language_mode() const {
    if (thread_manager_ == nullptr) return std::nullopt;
    ITfCompartmentMgr* compartments = nullptr;
    if (FAILED(thread_manager_->QueryInterface(IID_PPV_ARGS(&compartments))))
        return std::nullopt;
    ITfCompartment* compartment = nullptr;
    const HRESULT found = compartments->GetCompartment(
        GUID_COMPARTMENT_KEYBOARD_OPENCLOSE, &compartment);
    compartments->Release();
    if (FAILED(found) || compartment == nullptr) return std::nullopt;
    VARIANT value{};
    const HRESULT read = compartment->GetValue(&value);
    compartment->Release();
    if (FAILED(read) || value.vt != VT_I4) return std::nullopt;
    return value.lVal != 0;
}

void TextService::initialize_language_bar() {
    if (thread_manager_ == nullptr || language_bar_item_ != nullptr) return;
    ITfLangBarItemMgr* manager = nullptr;
    if (FAILED(thread_manager_->QueryInterface(IID_PPV_ARGS(&manager)))) return;
    auto* item = new (std::nothrow) LanguageBarItem(this);
    if (item != nullptr) {
        if (SUCCEEDED(manager->AddItem(item))) language_bar_item_ = item;
        else item->Release();
    }
    manager->Release();
}

void TextService::uninitialize_language_bar() noexcept {
    if (language_bar_item_ == nullptr) return;
    if (thread_manager_ != nullptr) {
        ITfLangBarItemMgr* manager = nullptr;
        if (SUCCEEDED(thread_manager_->QueryInterface(IID_PPV_ARGS(&manager)))) {
            manager->RemoveItem(language_bar_item_);
            manager->Release();
        }
    }
    language_bar_item_->Release();
    language_bar_item_ = nullptr;
}

void TextService::update_language_bar() noexcept {
    if (language_bar_item_ != nullptr) language_bar_item_->notify_mode_changed();
}

bool TextService::shortcut_matches(const std::vector<std::string>& shortcuts,
                                   const WPARAM key) const {
    const auto event = shortcut_for_key_event(key);
    return std::find(shortcuts.begin(), shortcuts.end(), event) != shortcuts.end();
}

void TextService::schedule_candidate_request(const CandidateRequestReason reason) {
    candidate_refinement_pending_ = false;
    const bool reset_retry = reason != CandidateRequestReason::retry;
    if (reason == CandidateRequestReason::composition_edit) deferred_page_direction_ = 0;
    const bool agent_mode = is_agent_mode();
    const std::wstring request_input = agent_mode && !input_buffer_.empty()
        ? input_buffer_.substr(1) : input_buffer_;
    if (request_input.empty()) {
        candidate_request_pending_ = false;
        update_candidate_window();
        return;
    }
    candidate_request_pending_ = true;
    candidate_request_failed_ = false;
    candidate_failure_detail_.clear();
    if (reset_retry) candidate_retry_count_ = 0;
    clear_deferred_candidate_selection();
    if (reset_retry) clear_deferred_punctuation();
    hovered_target_.reset();
    pressed_target_.reset();
    hit_regions_.clear();
    if (!candidates_expanded_) expanded_pages_.reset();
    {
        std::lock_guard lock(request_mutex_);
        if (candidate_cancellation_event_ != nullptr) {
            SetEvent(candidate_cancellation_event_);
            retired_cancellation_events_.push_back(candidate_cancellation_event_);
            candidate_cancellation_event_ = nullptr;
            // The Core opens the event as soon as it receives the request. Keep
            // a generous tail to cover startup/connection races without leaking
            // one kernel handle per keystroke for the lifetime of the host app.
            if (retired_cancellation_events_.size() > 32) {
                CloseHandle(retired_cancellation_events_.front());
                retired_cancellation_events_.erase(retired_cancellation_events_.begin());
            }
        }
        active_candidate_request_id_ = next_request_id_++;
        latest_candidate_request_id_.store(active_candidate_request_id_,
                                           std::memory_order_release);
        const auto event_name = ipc::candidate_cancellation_event_name(
            active_candidate_request_id_, context_generation_);
        candidate_cancellation_event_ = CreateEventW(
            nullptr, TRUE, FALSE, event_name.c_str());
        std::wstring request_context = recent_language_context_;
        append_ranking_language_context(request_context, staged_text());
        std::wstring previous_input = staged_candidates_.empty()
            ? recent_language_input_ : staged_candidates_.back().source_input;
        while (!previous_input.empty() && previous_input.back() == L'\'')
            previous_input.pop_back();
        if (std::any_of(previous_input.begin(), previous_input.end(), [](const wchar_t c) {
                return !((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'\'');
            }) || (!apostrophe_is_separator() && previous_input.find(L'\'') != std::wstring::npos))
            previous_input.clear();
        auto pending = PendingRequest{
            static_cast<std::uint8_t>(protocol::MessageType::candidate_request),
            active_candidate_request_id_, context_generation_, candidate_page_, request_input,
            candidates_expanded_, correction_enabled_, previous_input,
            std::move(request_context)};
        if (game_typing_only_) {
            pending.feedback_input.clear();
            pending.language_context.clear();
        }
        // Navigation is a view of the current composition, not a new
        // keystroke. Going back to page zero must not request a cold preview.
        pending.defer_expensive_candidates = reason == CandidateRequestReason::composition_edit &&
                                              candidate_page_ == 0 && !candidates_expanded_;
        pending.symbol_composition = symbol_composition_enabled();
        pending.input_scheme = shortcut_config_.input_scheme;
        if (pending.symbol_composition) {
            for (const auto offset : manual_breaks_)
                if (offset < input_buffer_.size() && input_buffer_[offset] == L'\'')
                    pending.manual_breaks.push_back(utf8_from_wide(
                        std::wstring_view(input_buffer_).substr(0, offset)).size());
        }
        pending_request_ = std::move(pending);
        diagnostics::candidate_timing(active_candidate_request_id_, "tsf", "queued", {
            {"generation", static_cast<std::int64_t>(context_generation_)},
            {"page", static_cast<std::int64_t>(candidate_page_)},
            {"expanded", candidates_expanded_},
            {"input_started_us", static_cast<std::int64_t>(diagnostic_input_started_us_)},
            {"input_units", static_cast<std::int64_t>(request_input.size())},
            {"correction", correction_enabled_}});
    }
    request_ready_.notify_one();
    // Draw the edited pinyin immediately but retain the current geometry until
    // Core returns its matching candidate snapshot. Recomputing the layered
    // window size with stale candidates and then again with the response caused
    // two visible resizes for every key press.
    const auto preview_request = active_candidate_request_id_;
    const auto preview_started = std::chrono::steady_clock::now();
    sync_inline_preedit();
    if (candidate_window_ != nullptr && IsWindowVisible(candidate_window_) &&
        candidate_present_expanded_ == candidates_expanded_) {
        RedrawWindow(candidate_window_, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE |
                         RDW_NOCHILDREN);
    } else {
        update_candidate_window();
    }
    diagnostics::candidate_timing(preview_request, "tsf", "preedit_update", {
        {"duration_us", std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - preview_started).count()}});
}

void TextService::append_language_context(const std::wstring_view text) {
    if (game_typing_only_) return;
    append_ranking_language_context(recent_language_context_, text);
    append_bounded_language_context(recent_agent_context_, text, 4096);
    queue_agent_context(std::wstring(text));
}

void TextService::rotate_agent_context() {
    recent_agent_context_.clear();
    const auto id = new_agent_session_id();
    agent_context_id_ = id.empty()
        ? "ctx-" + std::to_string(GetCurrentProcessId()) + "-" +
              std::to_string(GetTickCount64()) + "-" + std::to_string(next_request_id_)
        : "ctx-" + id;
}

void TextService::queue_agent_context(std::wstring text) {
    if (text.empty()) return;
    if (agent_context_id_.empty()) rotate_agent_context();
    const auto application = current_agent_application(agent_context_id_);
    if (application.sensitive_input) return;
    std::lock_guard lock(request_mutex_);
    PendingRequest request;
    request.type = static_cast<std::uint8_t>(
        protocol::MessageType::agent_context_recorded);
    request.request_id = next_request_id_++;
    request.generation = context_generation_;
    request.input = std::move(text);
    request.application_context = application;
    feedback_requests_.push_back(std::move(request));
    request_ready_.notify_one();
}

void TextService::queue_commit_feedback(std::wstring candidate, std::wstring input,
                                        std::wstring context) {
    if (game_typing_only_) return;
    if (shortcut_config_.input_scheme != "full_pinyin" && shortcut_config_.input_scheme != "exact_code") return;
    // Symbol-decorated commits are not new phonetic dictionary entries. Keep
    // their document/context effect, but do not teach punctuation as syllables
    // or concatenate it into a later learned phrase.
    if (shortcut_config_.input_scheme == "full_pinyin" &&
        (std::any_of(input.begin(), input.end(), [](const wchar_t c) {
            return !((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'\'');
        }) || candidate.find(L'\'') != std::wstring::npos)) return;
    std::lock_guard lock(request_mutex_);
    feedback_requests_.push_back(PendingRequest{
        static_cast<std::uint8_t>(protocol::MessageType::candidate_committed),
        next_request_id_++, context_generation_, 0, std::move(candidate), false, true,
        std::move(input), std::move(context)});
    feedback_requests_.back().input_scheme = shortcut_config_.input_scheme;
    feedback_requests_.back().composition_complete = false;
    request_ready_.notify_one();
}

void TextService::queue_input_completed() {
    if (game_typing_only_ ||
        (shortcut_config_.input_scheme != "full_pinyin" && shortcut_config_.input_scheme != "exact_code")) return;
    std::lock_guard lock(request_mutex_);
    PendingRequest request;
    request.type = static_cast<std::uint8_t>(protocol::MessageType::candidate_committed);
    request.request_id = next_request_id_++;
    request.generation = context_generation_;
    request.input_scheme = shortcut_config_.input_scheme;
    // No text, context or private metadata is carried by the activity tick.
    feedback_requests_.push_back(std::move(request));
    request_ready_.notify_one();
}

void TextService::worker_loop(const std::stop_token stop_token) {
    ipc::PersistentPipeClient core_client(ipc::kCorePipeName);
    while (!stop_token.stop_requested()) {
        diagnostics::CandidateTiming::instance().refresh();
        diagnostics::CandidateTiming::instance().flush();
        PendingRequest request{};
        {
            std::unique_lock lock(request_mutex_);
            const bool ready = request_ready_.wait_for(
                lock, stop_token, std::chrono::milliseconds(50), [this] {
                    return pending_request_.has_value() || !feedback_requests_.empty();
                });
            if (stop_token.stop_requested()) break;
            if (!ready) {
                lock.unlock();
                // Reuse the pipe across rapid input and page requests, then
                // release it after a short idle period so another TSF host is
                // never starved by Core's serialized connection loop.
                core_client.reset();
                continue;
            }
            if (pending_request_.has_value()) {
                request = std::move(*pending_request_);
                pending_request_.reset();
            } else {
                request = std::move(feedback_requests_.front());
                feedback_requests_.pop_front();
            }
        }
        const auto request_type = static_cast<protocol::MessageType>(request.type);
        const protocol::Message message{request_type,
                                        request.request_id, request.generation,
                                        utf8_from_wide(request.input)};
        auto paged_message = message;
        paged_message.input = utf8_from_wide(request.feedback_input);
        paged_message.context = utf8_from_wide(request.language_context);
        paged_message.page = request.page;
        paged_message.expanded = request.expanded;
        paged_message.correction_enabled = request.correction_enabled;
        paged_message.defer_expensive_candidates =
            request.defer_expensive_candidates;
        paged_message.symbol_composition = request.symbol_composition;
        paged_message.manual_breaks = request.manual_breaks;
        paged_message.input_scheme = request.input_scheme;
        paged_message.composition_complete = request.composition_complete;
        paged_message.application_context_id = request.application_context.context_id;
        paged_message.application_process_id = request.application_context.process_id;
        paged_message.application_thread_id = request.application_context.thread_id;
        paged_message.application_executable = request.application_context.executable;
        paged_message.application_window_class = request.application_context.window_class;
        paged_message.application_focus_window_class =
            request.application_context.focus_window_class;
        paged_message.application_sensitive_input =
            request.application_context.sensitive_input;
        const auto post_candidate_failure = [this, &request, request_type](
                                                std::wstring detail) {
            if (request_type != protocol::MessageType::candidate_request) return;
            auto result = std::make_unique<CandidateResult>();
            result->request_id = request.request_id;
            result->generation = request.generation;
            result->page = request.page;
            result->expanded = request.expanded;
            result->request_failed = true;
            result->failure_detail = std::move(detail);
            if (PostMessageW(message_window_, kCandidateReady, 0,
                             reinterpret_cast<LPARAM>(result.get())))
                result.release();
        };
        const auto post_agent_failure = [this, &request, request_type](
                                             std::wstring detail,
                                             const agent::Status status = agent::Status::error) {
            if (request_type != protocol::MessageType::agent_request) return;
            const auto original = agent::decode_request(utf8_from_wide(request.input));
            if (!original.ok) return;
            auto result = std::make_unique<AgentResult>();
            result->request_id = request.request_id;
            result->generation = request.generation;
            result->response = {original.value.session_id, utf8_from_wide(detail), {}, {},
                                status, 0, false, "ipc_error"};
            if (PostMessageW(message_window_, kAgentReady, 0,
                             reinterpret_cast<LPARAM>(result.get()))) result.release();
        };
        const auto timeout = request_type == protocol::MessageType::candidate_request
            ? candidate_request_timeout(request.input.size())
            : request_type == protocol::MessageType::agent_request
                ? std::chrono::milliseconds(2500) : kFeedbackRequestTimeout;
        const auto exchange_started = std::chrono::steady_clock::now();
        if (request_type == protocol::MessageType::candidate_request)
            diagnostics::candidate_timing(request.request_id, "tsf", "exchange_begin", {
                {"queue_us", std::chrono::duration_cast<std::chrono::microseconds>(
                    exchange_started - request.queued_at).count()},
                {"defer_expensive", request.defer_expensive_candidates},
                {"generation", static_cast<std::int64_t>(request.generation)}});
        const auto exchanged = core_client.exchange(
            protocol::encode_message(paged_message), timeout);
        const auto exchange_finished = std::chrono::steady_clock::now();
        if (request_type == protocol::MessageType::candidate_request)
            diagnostics::candidate_timing(request.request_id, "tsf", "exchange_end", {
                {"duration_us", std::chrono::duration_cast<std::chrono::microseconds>(
                    exchange_finished - exchange_started).count()},
                {"ok", static_cast<bool>(exchanged.status)},
                {"error", static_cast<std::int64_t>(exchanged.status.error)}});
        if (request_type == protocol::MessageType::candidate_request &&
            latest_candidate_request_id_.load(std::memory_order_acquire) !=
                request.request_id) {
            diagnostics::candidate_timing(request.request_id, "tsf", "superseded");
            std::clog
                << R"({"process":"tsf","module":"candidate","level":"info","event_id":"candidate_request_superseded","request_id":)"
                << request.request_id
                << R"(,"generation":)" << request.generation
                << R"(,"ipc_us":)"
                << std::chrono::duration_cast<std::chrono::microseconds>(
                       exchange_finished - exchange_started).count()
                << "}\n";
            continue;
        }
        if (!exchanged.status || stop_token.stop_requested()) {
            if (!stop_token.stop_requested()) {
                auto detail = exchanged.status.error == protocol::ErrorCode::timeout
                                  ? std::wstring(L"候选生成稍慢，请继续输入或重试")
                                  : std::wstring(L"候选服务暂不可用");
                post_candidate_failure(std::move(detail));
                if (request_type == protocol::MessageType::agent_request)
                    post_agent_failure(L"Agent IPC 服务不可用", agent::Status::disconnected);
            }
            continue;
        }
        const auto decoded = protocol::decode_message(exchanged.response);
        if (!decoded.validation) {
            if (decoded.validation.error == protocol::ErrorCode::unsupported_protocol)
                core_client.reset();
            auto detail = decoded.validation.error == protocol::ErrorCode::unsupported_protocol
                              ? std::wstring(L"输入法组件版本不一致，请重启 OwO 或重新安装当前版本")
                              : wide_from_utf8(decoded.validation.message);
            if (detail.empty()) detail = L"候选响应协议无效";
            post_candidate_failure(std::move(detail));
            if (request_type == protocol::MessageType::agent_request)
                post_agent_failure(L"Agent 响应格式错误");
            continue;
        }
        if (decoded.message.request_id != request.request_id) {
            core_client.reset();
            post_candidate_failure(L"候选服务响应错位，正在重试");
            if (request_type == protocol::MessageType::agent_request)
                post_agent_failure(L"Agent 会话响应错位");
            continue;
        }
        if (decoded.message.type == protocol::MessageType::error_response) {
            auto detail = wide_from_utf8(decoded.message.text);
            if (detail.empty()) detail = L"候选服务返回错误";
            post_candidate_failure(std::move(detail));
            if (request_type == protocol::MessageType::agent_request)
                post_agent_failure(L"Agent 插件调用失败");
            continue;
        }
        if (request_type == protocol::MessageType::agent_request) {
            const auto original = agent::decode_request(utf8_from_wide(request.input));
            if (!original.ok || decoded.message.type != protocol::MessageType::agent_response) {
                post_agent_failure(L"Agent 响应类型错误");
                continue;
            }
            auto current = agent::decode_response(decoded.message.text);
            if (!current.ok || current.value.session_id != original.value.session_id) {
                post_agent_failure(L"Agent 会话 ID 不匹配");
                continue;
            }
            std::uint64_t poll_revision = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while ((current.value.status == agent::Status::connecting ||
                    current.value.status == agent::Status::submitting ||
                    current.value.status == agent::Status::thinking ||
                    current.value.status == agent::Status::executing) &&
                   std::chrono::steady_clock::now() < deadline &&
                   !stop_token.stop_requested()) {
                if (current.value.status == agent::Status::executing ||
                    !current.value.message.empty() ||
                    !current.value.executing_command.empty()) {
                    auto interim = std::make_unique<AgentResult>();
                    interim->request_id = request.request_id;
                    interim->generation = request.generation;
                    interim->response = current.value;
                    if (PostMessageW(message_window_, kAgentReady, 0,
                                     reinterpret_cast<LPARAM>(interim.get()))) interim.release();
                }
                {
                    std::unique_lock lock(request_mutex_);
                    if (request_ready_.wait_for(lock, stop_token,
                            std::chrono::milliseconds(150), [this] {
                                return pending_request_.has_value();
                            })) break;
                }
                agent::Request poll;
                poll.action = agent::Action::poll;
                poll.session_id = original.value.session_id;
                poll.request_id = original.value.request_id + ".ui-poll." +
                    std::to_string(++poll_revision);
                poll.parent_request_id = original.value.request_id;
                poll.idempotency_key = poll.request_id;
                poll.capabilities = original.value.capabilities;
                const protocol::Message poll_message{
                    protocol::MessageType::agent_request, request.request_id,
                    request.generation, agent::encode_request(poll)};
                const auto polled = core_client.exchange(
                    protocol::encode_message(poll_message), std::chrono::milliseconds(2500));
                if (!polled.status) {
                    post_agent_failure(L"Agent IPC 轮询超时");
                    current.ok = false;
                    break;
                }
                const auto poll_envelope = protocol::decode_message(polled.response);
                if (!poll_envelope.validation ||
                    poll_envelope.message.type != protocol::MessageType::agent_response ||
                    poll_envelope.message.request_id != request.request_id) {
                    post_agent_failure(L"Agent 轮询响应无效");
                    current.ok = false;
                    break;
                }
                current = agent::decode_response(poll_envelope.message.text);
                if (!current.ok || current.value.session_id != original.value.session_id) {
                    post_agent_failure(L"Agent 轮询会话不匹配");
                    current.ok = false;
                    break;
                }
            }
            if (current.ok && !stop_token.stop_requested()) {
                auto result = std::make_unique<AgentResult>();
                result->request_id = request.request_id;
                result->generation = request.generation;
                result->response = std::move(current.value);
                if (PostMessageW(message_window_, kAgentReady, 0,
                                 reinterpret_cast<LPARAM>(result.get()))) result.release();
            }
            continue;
        }
        if (request_type == protocol::MessageType::candidate_committed) {
            if (decoded.message.type != protocol::MessageType::acknowledgement) continue;
            continue;
        }
        if (decoded.message.type != protocol::MessageType::candidate_response) {
            post_candidate_failure(L"候选响应类型错误");
            continue;
        }
        if (decoded.message.correction_enabled != request.correction_enabled) {
            post_candidate_failure(L"候选响应纠错模式不匹配");
            continue;
        }
        auto result = std::make_unique<CandidateResult>();
        result->request_id = decoded.message.request_id;
        result->generation = decoded.message.context_generation;
        result->page = decoded.message.page;
        result->has_more = decoded.message.has_more;
        result->expanded = decoded.message.expanded;
        result->page_size = decoded.message.page_size;
        result->refinement_pending =
            decoded.message.candidate_refinement_pending;
        for (const auto& syllable : decoded.message.syllables) {
            auto converted = wide_from_utf8(syllable);
            if (converted.empty()) continue;
            if (!result->segmented_input.empty()) result->segmented_input.push_back(L'\'');
            result->segmented_input += converted;
        }
        result->symbol_preview = !decoded.message.symbol_preview.empty();
        if (result->symbol_preview)
            result->segmented_input = wide_from_utf8(decoded.message.symbol_preview);
        for (std::size_t i = 0; i < decoded.message.following_previews.size(); ++i) {
            CandidatePreviewRow row;
            for (const auto& item : decoded.message.following_previews[i]) row.candidates.push_back(wide_from_utf8(item));
            row.groups = decoded.message.following_groups[i];
            result->following_previews.push_back(std::move(row));
        }
        const auto consumed_units = [&request](const std::uint64_t bytes) -> std::uint64_t {
            if (!request.symbol_composition) return bytes;
            const auto raw = utf8_from_wide(request.input);
            if (bytes > raw.size()) return 0;
            return wide_from_utf8(std::string_view(raw).substr(0, static_cast<std::size_t>(bytes))).size();
        };
        result->candidates.reserve(decoded.message.candidates.size());
        result->candidate_consumed.reserve(decoded.message.candidate_consumed.size());
        result->candidate_groups.reserve(decoded.message.candidate_groups.size());
        for (std::size_t index = 0; index < decoded.message.candidates.size(); ++index) {
            auto converted = wide_from_utf8(decoded.message.candidates[index]);
            if (converted.empty()) continue;
            result->candidates.push_back(std::move(converted));
            result->candidate_consumed.push_back(
                consumed_units(decoded.message.candidate_consumed[index]));
            if (!decoded.message.candidate_groups.empty())
                result->candidate_groups.push_back(
                    decoded.message.candidate_groups[index]);
        }
        const auto converted_at = std::chrono::steady_clock::now();
        diagnostics::candidate_timing(request.request_id, "tsf", "response_posted", {
            {"conversion_us", std::chrono::duration_cast<std::chrono::microseconds>(
                converted_at - exchange_finished).count()},
            {"candidate_count", static_cast<std::int64_t>(result->candidates.size())},
            {"refinement_pending", decoded.message.candidate_refinement_pending},
            {"model_pending", decoded.message.model_pending}});
        std::clog
            << R"({"process":"tsf","module":"candidate","level":"info","event_id":"candidate_response_received","request_id":)"
            << request.request_id
            << R"(,"generation":)" << request.generation
            << R"(,"queue_us":)"
            << std::chrono::duration_cast<std::chrono::microseconds>(
                   exchange_started - request.queued_at).count()
            << R"(,"ipc_us":)"
            << std::chrono::duration_cast<std::chrono::microseconds>(
                   exchange_finished - exchange_started).count()
            << R"(,"conversion_us":)"
            << std::chrono::duration_cast<std::chrono::microseconds>(
                   converted_at - exchange_finished).count()
            << R"(,"candidate_count":)" << result->candidates.size()
            << R"(,"refinement_pending":)"
            << (decoded.message.candidate_refinement_pending ? "true" : "false")
            << "}\n";
        if (decoded.message.candidate_refinement_pending) {
            if (PostMessageW(message_window_, kCandidateReady, 0,
                             reinterpret_cast<LPARAM>(result.get())))
                result.release();
            bool queued_refinement = false;
            {
                std::unique_lock lock(request_mutex_);
                request_ready_.wait_for(
                    lock, stop_token, kCandidateRefinementDebounce,
                    [this, &request] {
                        return pending_request_.has_value() ||
                               latest_candidate_request_id_.load(
                                   std::memory_order_acquire) != request.request_id;
                    });
                if (!stop_token.stop_requested() &&
                    latest_candidate_request_id_.load(std::memory_order_acquire) ==
                        request.request_id && !pending_request_.has_value()) {
                    request.defer_expensive_candidates = false;
                    request.queued_at = std::chrono::steady_clock::now();
                    pending_request_ = std::move(request);
                    queued_refinement = true;
                }
            }
            if (queued_refinement) {
                request_ready_.notify_one();
            } else {
                std::clog
                    << R"({"process":"tsf","module":"candidate","level":"info","event_id":"candidate_refinement_superseded","request_id":)"
                    << request.request_id
                    << R"(,"generation":)" << request.generation << "}\n";
            }
            continue;
        }
        if (!decoded.message.model_pending) {
            if (PostMessageW(message_window_, kCandidateReady, 0,
                             reinterpret_cast<LPARAM>(result.get())))
                result.release();
            continue;
        }

        // Show deterministic base candidates immediately. A later model result
        // is posted as a preserve-paging update. A verified cross-reading
        // winner may also supply its exact preview in that same frame.
        // This removes the model timeout from first-candidate latency.
        if (!PostMessageW(message_window_, kCandidateReady, 0,
                          reinterpret_cast<LPARAM>(result.get())))
            continue;
        result.release();

        // Core may return pending after its short wait, even though the
        // backend is still within budget. Never delay the first page or
        // keep polling after newer keystrokes.
        for (int attempt = 0; attempt < 4 && !stop_token.stop_requested(); ++attempt) {
            {
                std::unique_lock lock(request_mutex_);
                const bool interrupted = request_ready_.wait_for(
                    lock, stop_token, std::chrono::milliseconds(attempt == 0 ? 2 : 16), [this] {
                        return pending_request_.has_value() || !feedback_requests_.empty();
                    });
                if (interrupted || stop_token.stop_requested()) break;
            }
            const protocol::Message update_request{
                protocol::MessageType::candidate_update_request,
                request.request_id, request.generation, {}};
            const auto update_started = diagnostics::timing_now_us();
            diagnostics::candidate_timing(request.request_id, "tsf", "model_poll_begin");
            const auto update_exchange = core_client.exchange(
                protocol::encode_message(update_request), std::chrono::milliseconds(90));
            diagnostics::candidate_timing(request.request_id, "tsf", "model_poll_end", {
                {"duration_us", static_cast<std::int64_t>(diagnostics::timing_now_us() - update_started)},
                {"ok", static_cast<bool>(update_exchange.status)}});
            if (!update_exchange.status) break;
            const auto update = protocol::decode_message(update_exchange.response);
            if (!update.validation ||
                update.message.type != protocol::MessageType::candidate_update_response ||
                update.message.request_id != request.request_id ||
                update.message.context_generation != request.generation) break;
            if (update.message.model_pending) continue;
            if (update.message.candidates.empty()) break;
            std::vector<std::wstring> intelligent_candidates;
            std::vector<std::uint64_t> intelligent_consumed;
            std::vector<std::uint64_t> intelligent_groups;
            for (std::size_t index = 0; index < update.message.candidates.size(); ++index) {
                auto converted = wide_from_utf8(update.message.candidates[index]);
                if (converted.empty()) continue;
                intelligent_candidates.push_back(std::move(converted));
                intelligent_consumed.push_back(
                    consumed_units(update.message.candidate_consumed[index]));
                if (!update.message.candidate_groups.empty())
                    intelligent_groups.push_back(
                        update.message.candidate_groups[index]);
            }
            if (!intelligent_candidates.empty() &&
                intelligent_candidates.size() == intelligent_consumed.size()) {
                auto ranked = std::make_unique<CandidateResult>();
                ranked->request_id = request.request_id;
                ranked->generation = request.generation;
                ranked->page = request.page;
                ranked->expanded = request.expanded;
                ranked->preserve_paging = true;
                ranked->candidates = std::move(intelligent_candidates);
                ranked->candidate_consumed = std::move(intelligent_consumed);
                ranked->candidate_groups = std::move(intelligent_groups);
                for (const auto& syllable : update.message.syllables) {
                    if (!ranked->segmented_input.empty()) ranked->segmented_input.push_back(L'\'');
                    ranked->segmented_input += wide_from_utf8(syllable);
                }
                if (PostMessageW(message_window_, kCandidateReady, 0,
                                 reinterpret_cast<LPARAM>(ranked.get())))
                    ranked.release();
            }
            break;
        }
    }
    diagnostics::CandidateTiming::instance().flush();
}

void TextService::handle_candidate_result(CandidateResult* raw_result) {
    std::unique_ptr<CandidateResult> result(raw_result);
    if (result) diagnostics::candidate_timing(result->request_id, "tsf", "ui_received", {
        {"model_update", result->preserve_paging}, {"failed", result->request_failed}});
    if (result == nullptr || result->generation != context_generation_ ||
        result->request_id != active_candidate_request_id_ ||
        result->page != candidate_page_ || result->expanded != candidates_expanded_ ||
        input_buffer_.empty()) {
        if (result) diagnostics::candidate_timing(result->request_id, "tsf", "stale_discarded");
        return;
    }
    if (result->request_failed && candidate_retry_count_ == 0) {
        ++candidate_retry_count_;
        schedule_candidate_request(CandidateRequestReason::retry);
        return;
    }
    if (result->preserve_paging && !result->segmented_input.empty() && pressed_target_)
        return; // Keep the exact row the pointer is already pressing.
    if (result->preserve_paging && result->segmented_input.empty() && result->candidates == candidates_ &&
        result->candidate_consumed == candidate_consumed_ && result->candidate_groups == candidate_groups_)
        return; // A no-op model result should not repaint the first frame.
    if (!result->preserve_paging) candidate_refinement_pending_ = result->refinement_pending;
    // A deferred cold query is not a final empty result. Keep the previous
    // complete frame (and its geometry/backdrop) until this request has a
    // usable snapshot. Clearing it here produces a status-only frame between
    // every edited pinyin and its refinement. Pending input still gates all
    // selection/commit paths, so retained pixels cannot commit stale entries.
    if (!result->request_failed && result->refinement_pending &&
        result->candidates.empty() && !candidates_.empty()) {
        candidate_request_pending_ = true;
        return;
    }
    candidate_request_pending_ = result->refinement_pending &&
                                 result->candidates.empty();
    candidate_request_failed_ = result->request_failed;
    candidate_failure_detail_ = std::move(result->failure_detail);
    if (!result->request_failed) candidate_retry_count_ = 0;
    candidates_ = std::move(result->candidates);
    candidate_consumed_ = std::move(result->candidate_consumed);
    candidate_groups_ = std::move(result->candidate_groups);
    if (!result->preserve_paging) {
        following_previews_ = std::move(result->following_previews);
        candidate_symbol_preview_ = result->symbol_preview;
    }
    if (candidate_consumed_.size() != candidates_.size()) {
        candidates_.clear();
        candidate_consumed_.clear();
        candidate_groups_.clear();
    }
    if (!candidate_groups_.empty() && candidate_groups_.size() != candidates_.size())
        candidate_groups_.clear();
    if (!result->preserve_paging && result->page_size >= 1 && result->page_size <= 9)
        candidate_page_size_ = result->page_size;
    expanded_pages_.set_layout(candidates_.size(), candidate_page_width(),
        plugin_scheme_selected() || (is_agent_mode() && agent_response_visible_)
            ? std::span<const std::uint64_t>{} : std::span<const std::uint64_t>(candidate_groups_));
    if (candidates_expanded_)
        expanded_pages_.ensure_visible(candidates_.size(), candidate_page_width(), kExpandedVisibleRows);
    if (!result->preserve_paging)
        has_more_candidates_ = result->has_more;
    if (!result->segmented_input.empty()) {
        if (is_agent_mode() && !input_buffer_.empty() && input_buffer_.front() == L'v')
            segmented_input_ = L"v" + case_preserving_segmented_input(
                std::wstring_view(input_buffer_).substr(1), result->segmented_input);
        else if (result->symbol_preview)
            segmented_input_ = std::move(result->segmented_input);
        else
            segmented_input_ = case_preserving_segmented_input(
                input_buffer_, result->segmented_input);
    }
    if (!result->preserve_paging && !candidate_refinement_pending_ && deferred_page_direction_ != 0) {
        const int movement = std::exchange(deferred_page_direction_, 0);
        if ((movement > 0 && has_more_candidates_) ||
            (movement < 0 && candidate_page_ > 0)) {
            const auto target = std::clamp<std::int64_t>(
                static_cast<std::int64_t>(candidate_page_) + movement,
                0, 100);
            candidate_page_ = static_cast<std::uint64_t>(target);
            has_more_candidates_ = false;
            queue_candidate_request(CandidateRequestReason::page_navigation);
            return;
        }
    }
    if (deferred_punctuation_) {
        std::wstring punctuation = std::move(*deferred_punctuation_);
        deferred_punctuation_.reset();
        ITfContext* selected_context =
            std::exchange(deferred_punctuation_context_, nullptr);
        if (selected_context != nullptr) {
            HRESULT committed = E_FAIL;
            if (!candidates_.empty()) {
                const auto index = candidate_shortcut_index(0);
                if (index) committed = commit_candidate(selected_context, *index, punctuation);
            } else {
                std::wstring raw = input_buffer_ + punctuation;
                clear_composition();
                committed = commit_text(selected_context, std::move(raw));
            }
            selected_context->Release();
            if (SUCCEEDED(committed)) return;
        }
    }
    if (deferred_expanded_choice_) {
        const auto choice = std::exchange(deferred_expanded_choice_, {});
        ITfContext* selected_context = std::exchange(deferred_candidate_context_, nullptr);
        const auto index = expanded_pages_.index(choice->second, candidates_.size(), candidate_page_width());
        if (selected_context != nullptr) {
            const HRESULT committed = candidates_expanded_ && choice->first == expanded_pages_.selected && index
                ? (is_agent_mode() ? stage_agent_candidate(selected_context, *index)
                                   : commit_candidate(selected_context, *index)) : E_FAIL;
            selected_context->Release();
            if (SUCCEEDED(committed)) return;
        }
    }
    if (deferred_candidate_text_) {
        const auto selected = std::find(candidates_.begin(), candidates_.end(),
                                        *deferred_candidate_text_);
        ITfContext* selected_context =
            std::exchange(deferred_candidate_context_, nullptr);
        deferred_candidate_text_.reset();
        if (selected != candidates_.end() && selected_context != nullptr) {
            const auto index = static_cast<std::size_t>(selected - candidates_.begin());
            const HRESULT committed = is_agent_mode()
                ? stage_agent_candidate(selected_context, index)
                : commit_candidate(selected_context, index);
            selected_context->Release();
            if (SUCCEEDED(committed)) return;
        } else if (selected_context != nullptr) {
            selected_context->Release();
        }
    }
    const auto render_started = std::chrono::steady_clock::now();
    update_candidate_window();
    const auto render_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - render_started).count();
    diagnostics::candidate_timing(result->request_id, "tsf", "ui_applied", {
        {"render_us", render_us}, {"candidate_count", static_cast<std::int64_t>(candidates_.size())},
        {"refinement_pending", result->refinement_pending}, {"model_update", result->preserve_paging},
        {"failed", result->request_failed},
        {"visible", candidate_window_ && IsWindowVisible(candidate_window_)}});
    std::clog
        << R"({"process":"tsf","module":"candidate","level":"info","event_id":"candidate_rendered","request_id":)"
        << result->request_id
        << R"(,"generation":)" << result->generation
        << R"(,"render_us":)" << render_us
        << R"(,"candidate_count":)" << candidates_.size()
        << R"(,"model_update":)" << (result->preserve_paging ? "true" : "false")
        << "}\n";
}

void TextService::handle_agent_result(AgentResult* raw_result) {
    std::unique_ptr<AgentResult> result(raw_result);
    if (result == nullptr || result->generation != context_generation_ ||
        result->request_id != active_candidate_request_id_ ||
        agent_session_id_.empty() ||
        result->response.session_id != agent_session_id_) return;
    if (result->response.schema_version >= 3 &&
        result->response.state_revision < agent_state_revision_) return;
    agent_state_revision_ = std::max(
        agent_state_revision_, result->response.state_revision);
    agent_request_pending_ = result->response.status == agent::Status::thinking ||
                             result->response.status == agent::Status::executing ||
                             result->response.status == agent::Status::connecting ||
                             result->response.status == agent::Status::submitting ||
                             result->response.status == agent::Status::cancelling;
    agent_status_ = result->response.status;
    agent_message_ = wide_from_utf8(result->response.message);
    agent_executing_command_ = wide_from_utf8(result->response.executing_command);
    if (!result->response.task.intent.empty()) apply_agent_task(result->response.task);
    candidates_.clear();
    candidate_consumed_.clear();
    candidate_groups_.clear();
    agent_commands_.clear();
    const bool terminal = agent_status_ == agent::Status::completed ||
                          agent_status_ == agent::Status::cancelled ||
                          agent_status_ == agent::Status::disconnected ||
                          agent_status_ == agent::Status::timeout ||
                          agent_status_ == agent::Status::error;
    if (!terminal) {
        for (const auto& command : result->response.commands) {
            if (!command.enabled) continue;
            auto label = wide_from_utf8(command.label);
            if (label.empty()) continue;
            candidates_.push_back(std::move(label));
            candidate_consumed_.push_back(1);
            candidate_groups_.push_back(0);
            agent_commands_.push_back(command);
        }
    }
    candidate_page_ = terminal ? 0 : result->response.page;
    expanded_pages_.reset();
    has_more_candidates_ = !terminal && result->response.has_more;
    agent_response_visible_ = true;
    if (result->response.task.intent.empty() && !agent_message_.empty() &&
        agent_status_ != agent::Status::error &&
        agent_status_ != agent::Status::disconnected) {
        input_buffer_ = L"v";
        input_cursor_ = 1;
        staged_candidates_.clear();
        staged_cursor_ = 0;
        segmented_input_.clear();
    }
    if (terminal) {
        agent_request_pending_ = false;
        agent_session_id_.clear();
        agent_trust_pending_ = false;
        agent_trust_context_.Reset();
        agent_trust_window_ = {};
        agent_last_request_id_.clear();
        agent_state_revision_ = 0;
        agent_task_ = {};
    }
    hovered_target_.reset();
    pressed_target_.reset();
    update_candidate_window();
}

void TextService::end_candidate_ui() noexcept {
    auto* ui=std::exchange(candidate_ui_,nullptr);
    auto* manager=std::exchange(candidate_ui_manager_,nullptr);
    const auto registered=std::exchange(candidate_ui_registered_,false);
    const auto id=std::exchange(candidate_ui_id_,0);
    if(ui)ui->detach();
    if(manager){if(registered)(void)manager->EndUIElement(id);manager->Release();}
    if(ui)ui->Release();
}

bool TextService::publish_candidate_ui() {
    if(candidates_.empty() || !thread_manager_){end_candidate_ui();return true;}
    if(!candidate_ui_){
        if(FAILED(thread_manager_->QueryInterface(IID_PPV_ARGS(&candidate_ui_manager_))))return true;
        candidate_ui_=new(std::nothrow) CandidateUiElement([]{InterlockedDecrement(&object_count);});
        if(!candidate_ui_){release_interface(candidate_ui_manager_);return true;}
        InterlockedIncrement(&object_count);
    }
    ITfDocumentMgr* document{}; (void)thread_manager_->GetFocus(&document);
    const auto generation=context_generation_, plugin_request=plugin_input_request_id_, native_request=active_candidate_request_id_;
    candidate_ui_->publish(candidates_,document,
        [this,generation,plugin_request,native_request](UINT index)->HRESULT {
            if(context_generation_!=generation || candidate_request_pending_ || plugin_request!=plugin_input_request_id_ ||
               native_request!=active_candidate_request_id_ || index>=candidates_.size())return E_ABORT;
            if(selection_assistant_.active()) return commit_candidate_from_window(index);
            if(plugin_scheme_selected()){
                if(!plugin_context_allowed(plugin_input_context_))return E_ABORT;
                select_plugin_candidate(index);return S_OK;
            }
            return commit_candidate_from_window(index);
        },[this,generation]()->HRESULT {
            if(context_generation_!=generation)return E_ABORT;
            clear_composition();return S_OK;
        });
    if(document)document->Release();
    auto* ui=candidate_ui_; auto* manager=candidate_ui_manager_;
    ui->AddRef();manager->AddRef();
    if(!candidate_ui_registered_){
        BOOL show=TRUE;DWORD id{};
        const auto hr=manager->BeginUIElement(ui,&show,&id);
        if(candidate_ui_!=ui){if(SUCCEEDED(hr))(void)manager->EndUIElement(id);ui->Release();manager->Release();return false;}
        if(FAILED(hr)){ui->Release();manager->Release();end_candidate_ui();return true;}
        candidate_ui_id_=id;candidate_ui_registered_=true;
        (void)ui->Show(show);
    }else (void)manager->UpdateUIElement(candidate_ui_id_);
    BOOL show=TRUE;(void)ui->IsShown(&show);
    const bool current=candidate_ui_==ui && foreground_focus_ && has_composition();
    ui->Release();manager->Release();return current && show!=FALSE;
}

void TextService::update_candidate_window() {
    expanded_pages_.set_layout(candidates_.size(), candidate_page_width(),
        plugin_scheme_selected() || (is_agent_mode() && agent_response_visible_)
            ? std::span<const std::uint64_t>{} : std::span<const std::uint64_t>(candidate_groups_));
    sync_inline_preedit();
    if (candidate_window_ == nullptr) return;
    if (game_operation() || (!alt_code_preview_active_ &&
         ((!chinese_mode_ && !selection_assistant_.active()) || !has_composition())) || !foreground_focus_) {
        hide_candidate_windows();
        return;
    }
    if (!publish_candidate_ui() || game_overlays_blocked()) {
        // A UILess host presents its own candidates; never force a desktop
        // window over an exclusive or indeterminate fullscreen surface.
        hide_candidate_windows(false);
        return;
    }
    update_candidate_placement(true);
}

void TextService::update_candidate_placement(bool redraw) {
    if (!candidate_window_ || (!redraw && !IsWindowVisible(candidate_window_))) return;
    const HWND host = GetForegroundWindow();
    const auto anchor = host == candidate_anchor_host_ ? candidate_anchor_ : std::nullopt;
    const auto monitor = anchor
        ? MonitorFromPoint({anchor->left, anchor->top}, MONITOR_DEFAULTTONEAREST)
        : MonitorFromWindow(host, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{sizeof(info)};
    RECT work{};
    if (GetMonitorInfoW(monitor, &info)) work = candidate_monitor_work_area(info);
    else if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) return;
    if (IsRectEmpty(&work)) return;
    const UINT dpi = std::max(GetDpiForWindow(candidate_window_), 96U);
    const auto placement = candidate_placement(work, desired_candidate_window_size(), anchor,
        shortcut_config_.candidate_fallback_position, dips_to_pixels(8.0F, dpi), dips_to_pixels(6.0F, dpi));
    const bool same_work = monitor == candidate_placement_monitor_ && EqualRect(&candidate_work_area_, &work);
    BOOL motion_enabled = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &motion_enabled, 0);
    const bool animate = same_work && motion_enabled && message_window_ &&
        candidate_present_geometry_valid_ && IsWindowVisible(candidate_window_) && !pressed_target_;
    const auto window_size = placement.size;
    const SIZE surface_size{
        std::max(window_size.cx, std::min(static_cast<LONG>(dips_to_pixels(kCandidateWindowMaxWidthDip, dpi)),
            placement.area.right - placement.area.left)), window_size.cy};
    const auto current = constrain_candidate(candidate_present_position_, window_size, placement.area);
    auto position = candidate_position_motion_.retarget(current, placement.position, GetTickCount64(), animate);
    if (candidate_position_motion_.active() && !candidate_motion_timer_) {
        candidate_motion_timer_ = SetTimer(message_window_, kCandidatePositionTimer, 15, nullptr) != 0;
        if (!candidate_motion_timer_) {
            candidate_position_motion_.reset(placement.position);
            position = placement.position;
        }
    }
    if (!candidate_position_motion_.active() && candidate_motion_timer_) {
        KillTimer(message_window_, kCandidatePositionTimer);
        candidate_motion_timer_ = false;
    }
    const bool content_changed = !candidate_present_geometry_valid_ ||
        candidate_content_size_.cx != window_size.cx ||
        candidate_content_size_.cy != window_size.cy;
    const bool surface_changed = !candidate_present_geometry_valid_ ||
        candidate_present_size_.cx != surface_size.cx || candidate_present_size_.cy != surface_size.cy;
    const bool moved = !same_candidate_position(candidate_present_position_, position);
    if (surface_changed || !same_work || (moved && !candidate_position_motion_.active()))
        blurred_candidate_background_.clear();
    candidate_placement_monitor_ = monitor;
    candidate_work_area_ = work;
    candidate_motion_area_ = placement.area;
    const auto previous_position = candidate_present_position_;
    candidate_present_position_ = position;
    candidate_present_size_ = surface_size;
    candidate_content_size_ = window_size;
    candidate_present_geometry_valid_ = true;
    candidate_present_expanded_ = candidates_expanded_;
    if (redraw || content_changed || surface_changed || !same_work ||
        (moved && candidate_theme_.background_blur_enabled && !candidate_position_motion_.active())) {
        if (!render_candidate_window()) return;
        ValidateRect(candidate_window_, nullptr);
    } else if (moved && !SetWindowPos(candidate_window_, nullptr, position.x, position.y, 0, 0,
                  SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE)) {
        candidate_present_position_ = previous_position;
        return;
    }
    update_candidate_shadow();
}

void TextService::advance_candidate_position() {
    if (!candidate_motion_timer_) return;
    const bool visible = candidate_window_ && IsWindowVisible(candidate_window_) && foreground_focus_;
    auto position = constrain_candidate(candidate_position_motion_.advance(GetTickCount64()),
                                        candidate_content_size_, candidate_motion_area_);
    if (!visible || !candidate_position_motion_.active()) {
        KillTimer(message_window_, kCandidatePositionTimer);
        candidate_motion_timer_ = false;
    }
    if (!visible) { candidate_position_motion_.reset(); return; }
    if (!same_candidate_position(candidate_present_position_, position) &&
        SetWindowPos(candidate_window_, nullptr, position.x, position.y, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE)) {
        candidate_present_position_ = position;
        update_candidate_shadow();
    }
    if (!candidate_motion_timer_ && candidate_theme_.background_blur_enabled) {
        blurred_candidate_background_.clear();
        InvalidateRect(candidate_window_, nullptr, FALSE);
    }
}

void TextService::append_alt_code_digit(const unsigned digit) {
    if (digit > 9 || !foreground_focus_ || has_composition() ||
        !shortcut_config_.alt_code_preview_enabled) return;
    if (!alt_code_preview_active_) {
        ITfDocumentMgr* document_manager = nullptr;
        ITfContext* context = nullptr;
        if (thread_manager_ != nullptr &&
            SUCCEEDED(thread_manager_->GetFocus(&document_manager)) &&
            document_manager != nullptr) {
            document_manager->GetTop(&context);
            document_manager->Release();
        }
        if (context != nullptr) {
            update_candidate_anchor(context);
            context->Release();
        }
        alt_code_preview_active_ = true;
        alt_code_digits_.clear();
    }
    if (alt_code_digits_.size() >= 10) return;
    alt_code_digits_.push_back(static_cast<wchar_t>(L'0' + digit));
    alt_code_preview_page_ = 0;
    alt_code_preview_items_.clear();
    const auto append = [this](std::wstring code, const bool strict) {
        const auto symbol = alt_code_symbol(code);
        if (!symbol.has_value()) return;
        alt_code_preview_items_.push_back({std::move(code), *symbol, strict});
    };
    append(alt_code_digits_, true);
    for (wchar_t tail = L'0'; tail <= L'9'; ++tail) {
        auto code = alt_code_digits_;
        code.push_back(tail);
        append(std::move(code), false);
    }
    hovered_target_.reset();
    pressed_target_.reset();
    update_candidate_window();
}

void TextService::finish_alt_code_preview() noexcept {
    if (!alt_code_preview_active_) return;
    alt_code_preview_active_ = false;
    alt_code_digits_.clear();
    alt_code_preview_items_.clear();
    alt_code_preview_page_ = 0;
    hovered_target_.reset();
    pressed_target_.reset();
    hide_candidate_windows();
}

HRESULT TextService::commit_alt_code_preview_from_window() {
    if (!alt_code_preview_active_) return S_FALSE;
    const auto symbol = alt_code_symbol(alt_code_digits_);
    finish_alt_code_preview();
    if (!symbol.has_value() || thread_manager_ == nullptr) return S_FALSE;

    ITfDocumentMgr* document_manager = nullptr;
    HRESULT result = thread_manager_->GetFocus(&document_manager);
    if (FAILED(result) || document_manager == nullptr)
        return FAILED(result) ? result : E_FAIL;
    ITfContext* context = nullptr;
    result = document_manager->GetTop(&context);
    document_manager->Release();
    if (FAILED(result) || context == nullptr) return FAILED(result) ? result : E_FAIL;
    result = commit_text(context, *symbol);
    context->Release();
    return result;
}

void TextService::change_alt_code_preview_page(const int direction) {
    if (!alt_code_preview_active_ || direction == 0) return;
    const auto page_size = std::max<std::size_t>(
        2, static_cast<std::size_t>(shortcut_config_.alt_code_preview_page_size));
    const bool has_strict = !alt_code_preview_items_.empty() &&
                            alt_code_preview_items_.front().strict;
    const auto tail_count = alt_code_preview_items_.size() -
                            (has_strict ? std::size_t{1} : std::size_t{0});
    const auto tail_capacity = has_strict ? page_size - 1 : page_size;
    const auto page_count = std::max<std::size_t>(
        1, (tail_count + tail_capacity - 1) / tail_capacity);
    const auto requested = static_cast<std::int64_t>(alt_code_preview_page_) +
                           static_cast<std::int64_t>(direction);
    const auto clamped = std::clamp<std::int64_t>(
        requested, 0, static_cast<std::int64_t>(page_count - 1));
    if (clamped == static_cast<std::int64_t>(alt_code_preview_page_)) return;
    alt_code_preview_page_ = static_cast<std::size_t>(clamped);
    update_candidate_window();
}

void TextService::change_candidate_page(const int direction) {
    if (agent_trust_pending_) return;
    if (plugin_scheme_selected()) { change_plugin_page(direction); return; }
    if (candidates_expanded_ || direction == 0) return;
    if (is_agent_mode() && !agent_session_id_.empty()) {
        if (agent_request_pending_) return;
        if (direction > 0 && !has_more_candidates_) return;
        if (direction < 0 && candidate_page_ == 0) return;
        const auto next = static_cast<std::uint32_t>(direction > 0
            ? candidate_page_ + 1 : candidate_page_ - 1);
        queue_agent_action(agent::Action::page, {}, next);
        return;
    }
    // A usable fast first page may still have a full refinement in flight.
    // Let users select it, but do not cancel that work merely to browse its tail.
    if (candidate_page_navigation_pending()) {
        const auto minimum = -static_cast<int>(std::min<std::uint64_t>(candidate_page_, 100));
        deferred_page_direction_ = std::clamp(
            deferred_page_direction_ + (direction > 0 ? 1 : -1), minimum, 100);
        return;
    }
    if (direction > 0) {
        if (!has_more_candidates_) return;
        ++candidate_page_;
    } else if (direction < 0) {
        if (candidate_page_ == 0) return;
        --candidate_page_;
    } else return;
    has_more_candidates_ = false;
    candidates_expanded_ = false;
    hovered_target_.reset();
    pressed_target_.reset();
    queue_candidate_request(CandidateRequestReason::page_navigation);
}

bool TextService::has_composition() const noexcept {
    return selection_assistant_.active() || !input_buffer_.empty() || !staged_candidates_.empty();
}

bool TextService::candidate_preview_visible() const noexcept {
    return !inline_preedit_ || !inline_preedit_->active() || is_agent_mode() ||
        unicode_palette_visible_ || alt_code_preview_active_ || !zero_candidate_.text().empty();
}

float TextService::zero_candidate_width(std::wstring_view text) const {
    return std::clamp(36.0F + measure_text_width(dwrite_factory_, candidate_text_format_, text), 72.0F, 264.0F);
}

void TextService::sync_inline_preedit() {
    if (selection_assistant_.active()) { if (inline_preedit_) inline_preedit_->cancel(); return; }
    const bool plugin = plugin_scheme_selected();
    const bool use_inline = !game_typing_only_ && (plugin ? (scheme_presentation_ && scheme_presentation_->inline_preview)
        : !undo_preview_in_window_ && shortcut_config_.input_scheme == "full_pinyin" &&
            shortcut_config_.pinyin_preview_location == "input");
    // Do not reenter a TSF write while applying a plugin result under a read
    // lock or while the commit edit is replacing the composition.
    if (plugin_input_committing_ && plugin) return;
    if (plugin && plugin_read_context_) {
        if (message_window_ && !scheme_inline_sync_queued_)
            scheme_inline_sync_queued_ = PostMessageW(message_window_, kInlinePreeditChanged, 1, 0) != FALSE;
        return;
    }
    if (!use_inline || !chinese_mode_ || (plugin && !plugin_input_context_) ||
        is_agent_mode() || !has_composition() || !foreground_focus_) {
        if (inline_preedit_) inline_preedit_->cancel();
        return;
    }
    if (!thread_manager_) return;
    ITfDocumentMgr* document = nullptr; ITfContext* context = nullptr;
    if (SUCCEEDED(thread_manager_->GetFocus(&document)) && document) {
        document->GetTop(&context); document->Release();
    }
    if (!context) return;
    if (plugin && !same_context(context, plugin_input_context_)) {
        context->Release();
        return;
    }
    if (!inline_preedit_) inline_preedit_.Attach(new (std::nothrow) InlinePreedit());
    if (inline_preedit_) {
        inline_preedit_->set_notification(message_window_, kInlinePreeditChanged);
        inline_preedit_->set_termination_commit(!plugin && shortcut_config_.focus_loss_commit_enabled
            ? std::optional<std::wstring>(staged_text() + input_buffer_) : std::nullopt);
        std::size_t cursor = 0;
        if (plugin) cursor = input_cursor_;
        else if (staged_cursor_ < staged_candidates_.size()) {
            for (std::size_t i = 0; i < staged_cursor_; ++i) cursor += staged_candidates_[i].text.size();
        } else cursor = staged_text().size() + preview_index_for_input_cursor(
            input_buffer_, segmented_input_.empty() ? input_buffer_ : segmented_input_, input_cursor_);
        inline_preedit_->update(context, client_id_, composition_preview(), cursor);
    }
    context->Release();
}

std::wstring TextService::staged_text() const {
    std::wstring result;
    for (const auto& fragment : staged_candidates_) result.append(fragment.text);
    return result;
}

std::wstring TextService::composition_preview() const {
    if (selection_assistant_.active()) return selection_assistant_.header();
    if (is_agent_mode() && !input_buffer_.empty() && input_buffer_.front() == L'v') {
        std::wstring result = L"v";
        const auto staged = staged_text();
        std::wstring_view remaining = segmented_input_.empty()
            ? std::wstring_view(input_buffer_).substr(1)
            : std::wstring_view(segmented_input_);
        if (!remaining.empty() && remaining.front() == L'v') remaining.remove_prefix(1);
        if (!staged.empty() || input_buffer_.size() > 1) result.append(L" + ");
        result.append(staged);
        if (input_buffer_.size() > 1) result.append(remaining);
        return result;
    }
    std::wstring result = staged_text();
    result.append(segmented_input_.empty() ? input_buffer_ : segmented_input_);
    return result;
}

std::size_t TextService::composition_cursor() const noexcept {
    if (is_agent_mode() && !input_buffer_.empty() && input_buffer_.front() == L'v') {
        if (staged_cursor_ < staged_candidates_.size()) return staged_cursor_ + 1;
        if (input_cursor_ == 0) return 0;
        return staged_candidates_.size() +
               std::min(input_cursor_, input_buffer_.size());
    }
    if (staged_cursor_ < staged_candidates_.size()) return staged_cursor_;
    return staged_candidates_.size() + std::min(input_cursor_, input_buffer_.size());
}

void TextService::toggle_unicode_palette() {
    if (unicode_palette_.categories.empty()) return;
    unicode_palette_visible_ = !unicode_palette_visible_;
    unicode_category_index_ = std::min(
        unicode_category_index_, unicode_palette_.categories.size() - 1);
    unicode_scroll_row_ = 0;
    candidates_expanded_ = false;
    hovered_target_.reset();
    pressed_target_.reset();
    update_candidate_window();
}

void TextService::change_unicode_palette_page(const int direction) {
    scroll_unicode_palette_rows(direction *
                                static_cast<int>(kUnicodeVisibleRows));
}

void TextService::scroll_unicode_palette_rows(const int rows) {
    if (!unicode_palette_visible_ || unicode_palette_.categories.empty() ||
        rows == 0) return;
    const auto& category = unicode_palette_.categories[
        std::min(unicode_category_index_, unicode_palette_.categories.size() - 1)];
    const auto total_rows = (category.items.size() + kUnicodeItemsPerRow - 1) /
                            kUnicodeItemsPerRow;
    const auto maximum_scroll = total_rows > kUnicodeVisibleRows
                                    ? total_rows - kUnicodeVisibleRows : 0;
    const auto requested = static_cast<std::int64_t>(unicode_scroll_row_) + rows;
    const auto clamped = std::clamp<std::int64_t>(
        requested, 0, static_cast<std::int64_t>(maximum_scroll));
    if (clamped == static_cast<std::int64_t>(unicode_scroll_row_)) return;
    unicode_scroll_row_ = static_cast<std::size_t>(clamped);
    hovered_target_.reset();
    pressed_target_.reset();
    update_candidate_window();
}

void TextService::scroll_unicode_categories(const float dip_delta) {
    if (!unicode_palette_visible_ || unicode_palette_.categories.empty() ||
        dip_delta == 0.0F) return;
    float total_width = 0.0F;
    for (const auto& category : unicode_palette_.categories) {
        if (total_width != 0.0F) total_width += kCandidateGapDip;
        total_width += std::max(
            56.0F, measure_text_width(dwrite_factory_, label_text_format_,
                                      wide_from_utf8(category.label)) + 18.0F);
    }
    const UINT dpi = candidate_window_ == nullptr ? 96 : GetDpiForWindow(candidate_window_);
    // The reusable drawing bitmap may be wider than the window. Only the
    // visible content is the categories' viewport.
    const float content_width = !candidate_present_geometry_valid_
        ? kHorizontalPaddingDip * 2.0F +
              kUnicodeCellSizeDip * kUnicodeItemsPerRow
        : static_cast<float>(candidate_content_size_.cx) * 96.0F /
              static_cast<float>(dpi);
    const float clamped = unicode_category_scroll_offset(
        unicode_category_scroll_offset_dip_, dip_delta, total_width,
        content_width, kHorizontalPaddingDip);
    if (std::abs(clamped - unicode_category_scroll_offset_dip_) < 0.01F) return;
    unicode_category_scroll_offset_dip_ = clamped;
    hovered_target_.reset();
    pressed_target_.reset();
    update_candidate_window();
}

HRESULT TextService::commit_unicode_item_from_window(const std::size_t item_index) {
    if (!unicode_palette_visible_ || unicode_palette_.categories.empty() ||
        thread_manager_ == nullptr) return E_UNEXPECTED;
    const auto& category = unicode_palette_.categories[
        std::min(unicode_category_index_, unicode_palette_.categories.size() - 1)];
    if (item_index >= category.items.size()) return E_INVALIDARG;
    ITfDocumentMgr* document_manager = nullptr;
    HRESULT result = thread_manager_->GetFocus(&document_manager);
    if (FAILED(result) || document_manager == nullptr)
        return FAILED(result) ? result : E_FAIL;
    ITfContext* context = nullptr;
    result = document_manager->GetTop(&context);
    document_manager->Release();
    if (FAILED(result) || context == nullptr) return FAILED(result) ? result : E_FAIL;
    result = commit_text(context, unicode_scalar(category.items[item_index].codepoint));
    context->Release();
    if (SUCCEEDED(result)) update_candidate_window();
    return result;
}

void TextService::set_composition_cursor(const std::size_t cursor) {
    const auto staged_count = staged_candidates_.size();
    if (is_agent_mode() && !input_buffer_.empty() && input_buffer_.front() == L'v') {
        if (cursor == 0) {
            staged_cursor_ = staged_count;
            input_cursor_ = 0;
        } else if (cursor <= staged_count) {
            staged_cursor_ = cursor - 1;
            input_cursor_ = 0;
        } else {
            staged_cursor_ = staged_count;
            input_cursor_ = std::min(cursor - staged_count, input_buffer_.size());
        }
        return;
    }
    if (cursor <= staged_count) {
        staged_cursor_ = cursor;
        input_cursor_ = 0;
    } else {
        staged_cursor_ = staged_count;
        input_cursor_ = std::min(cursor - staged_count, input_buffer_.size());
    }
}

void TextService::restore_staged_suffix(const std::size_t first) {
    if (first >= staged_candidates_.size()) {
        staged_cursor_ = staged_candidates_.size();
        return;
    }
    std::wstring restored;
    std::vector<std::size_t> restored_breaks;
    for (std::size_t index = first; index < staged_candidates_.size(); ++index) {
        for (const auto offset : staged_candidates_[index].manual_breaks)
            restored_breaks.push_back(restored.size() + offset);
        restored.append(staged_candidates_[index].source_input);
    }
    const bool agent_prefix = !input_buffer_.empty() &&
                              input_buffer_.front() == L'v';
    input_buffer_.insert(agent_prefix ? 1 : 0, restored);
    const auto insertion = agent_prefix ? std::size_t{1} : std::size_t{0};
    for (auto& offset : manual_breaks_) if (offset >= insertion) offset += restored.size();
    for (const auto offset : restored_breaks) manual_breaks_.push_back(insertion + offset);
    std::sort(manual_breaks_.begin(), manual_breaks_.end());
    if (agent_prefix && input_cursor_ == 0) input_cursor_ = 1;
    staged_candidates_.erase(staged_candidates_.begin() +
                                 static_cast<std::ptrdiff_t>(first),
                             staged_candidates_.end());
    staged_cursor_ = staged_candidates_.size();
    segmented_input_.clear();
}

void TextService::move_pinyin_cursor(const int direction) {
    const auto current = static_cast<std::int64_t>(composition_cursor());
    const auto requested = current + static_cast<std::int64_t>(direction);
    const auto clamped = std::clamp<std::int64_t>(
        requested, 0, static_cast<std::int64_t>(
            staged_candidates_.size() + input_buffer_.size()));
    if (clamped == current) return;
    set_composition_cursor(static_cast<std::size_t>(clamped));
    hovered_target_.reset();
    pressed_target_.reset();
    if (candidate_window_ != nullptr)
        InvalidateRect(candidate_window_, nullptr, FALSE);
}

WPARAM TextService::pinyin_cursor_hold_key() const noexcept {
    const auto direction = pinyin_cursor_hold_.direction();
    return direction < 0 ? VK_LEFT : direction > 0 ? VK_RIGHT : 0;
}

bool TextService::pinyin_cursor_hold_available() const noexcept {
    return message_window_ && candidate_window_ && IsWindowVisible(candidate_window_) &&
        foreground_focus_ && chinese_mode_ && shortcut_config_.input_scheme == "full_pinyin" &&
        (!input_buffer_.empty() || !staged_candidates_.empty()) && candidate_preview_visible() &&
        !unicode_palette_visible_ && !alt_code_preview_active_ && !selection_assistant_.active() &&
        !agent_trust_pending_ && !agent_response_visible_;
}

void TextService::cancel_pinyin_cursor_hold() noexcept {
    if (pinyin_cursor_hold_.direction() && message_window_)
        KillTimer(message_window_, kPinyinCursorHoldTimer);
    pinyin_cursor_hold_.stop();
    pinyin_cursor_hold_focus_ = pinyin_cursor_hold_foreground_ = nullptr;
}

void TextService::observe_pinyin_cursor_hold_key(const WPARAM key, const LPARAM flags) noexcept {
    if (pinyin_cursor_hold_.direction() && (key != pinyin_cursor_hold_key() || !was_key_down(flags)))
        cancel_pinyin_cursor_hold();
}

void TextService::move_pinyin_cursor_from_shortcut(const int direction, const WPARAM key, const LPARAM flags) {
    const auto now = GetTickCount64();
    const bool repeated = was_key_down(flags);
    if (repeated && key == pinyin_cursor_hold_key()) {
        const bool step = pinyin_cursor_hold_.native_step_due(now);
        cancel_pinyin_cursor_hold();
        if (!step) return;
    }
    move_pinyin_cursor(direction); // short tap still moves exactly one position
    const auto arrow_key = static_cast<WPARAM>(direction < 0 ? VK_LEFT : VK_RIGHT);
    if (repeated || key != arrow_key || command_modifier_down() || key_down(VK_SHIFT) ||
        !pinyin_cursor_hold_available()) return;
    const auto cursor = composition_cursor();
    if (direction < 0 ? cursor == 0 : cursor >= staged_candidates_.size() + input_buffer_.size()) return;
    const auto focus = GetFocus();
    const auto foreground = GetForegroundWindow();
    if (!focus || !has_scheme_keyboard_focus(foreground)) return;
    // Do not shorten the accessibility hold or re-enable repeats for users
    // who have explicitly enabled Windows Filter Keys.
    FILTERKEYS filter_keys{sizeof(FILTERKEYS)};
    if (!SystemParametersInfoW(SPI_GETFILTERKEYS, sizeof(filter_keys), &filter_keys, 0) ||
        (filter_keys.dwFlags & FKF_FILTERKEYSON)) return;
    if (!SetTimer(message_window_, kPinyinCursorHoldTimer, kPinyinCursorHoldPollMs, nullptr)) return;
    pinyin_cursor_hold_focus_ = focus;
    pinyin_cursor_hold_foreground_ = foreground;
    pinyin_cursor_hold_.start(direction, now);
}

void TextService::poll_pinyin_cursor_hold() {
    const auto key = pinyin_cursor_hold_key();
    if (!key) return; // already killed; a retired WM_TIMER may still be queued
    const auto direction = pinyin_cursor_hold_.direction();
    const auto& shortcuts = direction < 0 ? shortcut_config_.cursor_left_shortcuts : shortcut_config_.cursor_right_shortcuts;
    const auto enabled = direction < 0 ? shortcut_config_.cursor_left_shortcut_enabled : shortcut_config_.cursor_right_shortcut_enabled;
    const auto plain_binding = direction < 0 ? "Left" : "Right";
    if (!pinyin_cursor_hold_available() || GetFocus() != pinyin_cursor_hold_focus_ ||
        GetForegroundWindow() != pinyin_cursor_hold_foreground_ || !enabled ||
        std::ranges::find(shortcuts, plain_binding) == shortcuts.end() ||
        !asynchronous_key_down(static_cast<int>(key)) || asynchronous_key_down(VK_SHIFT) ||
        asynchronous_key_down(VK_CONTROL) || asynchronous_key_down(VK_MENU) ||
        asynchronous_key_down(VK_LWIN) || asynchronous_key_down(VK_RWIN)) {
        cancel_pinyin_cursor_hold();
        return;
    }
    if (!pinyin_cursor_hold_.take_step(GetTickCount64())) return;
    move_pinyin_cursor(direction);
    const auto cursor = composition_cursor();
    if (direction < 0 ? cursor == 0 : cursor >= staged_candidates_.size() + input_buffer_.size()) cancel_pinyin_cursor_hold();
}

void TextService::move_candidate_page_from_shortcut(const int direction) {
    if (candidates_expanded_)
        move_expanded_page(direction);
    else
        change_candidate_page(direction);
}

void TextService::scroll_expanded_candidates(const int rows) {
    if (!candidates_expanded_ || rows == 0 || candidate_request_pending_) return;
    expanded_pages_.scroll(rows, candidates_.size(), candidate_page_width(), kExpandedVisibleRows);
    clear_deferred_candidate_selection();
    plugin_pending_selection_.reset();
    hovered_target_.reset();
    pressed_target_.reset();
    update_candidate_window();
}

std::size_t TextService::candidate_page_width() const noexcept {
    if (selection_assistant_.active()) return 4; // Fixed action menu, independent of normal page preferences.
    if (agent_trust_pending_) return 2;
    return static_cast<std::size_t>(std::clamp<std::uint64_t>(candidate_page_size_, 1, 9));
}

float TextService::candidate_highlight_scale(const bool hovered, const bool pressed) const noexcept {
    // The selected row already has a fill. Keep its first candidate subtle in
    // light mode without weakening explicit hover/press feedback or dark mode.
    // Reference 8e9851a: 5% * 0.75 = 3.75%, rounded to 4% (0.8 of the base fill).
    return candidates_expanded_ && candidate_light_palette_ && !hovered && !pressed ? 0.8F : 1.0F;
}

std::optional<std::size_t> TextService::candidate_shortcut_index(const std::size_t slot) const {
    if (candidates_expanded_) return expanded_pages_.index(slot, candidates_.size(), candidate_page_width());
    return slot < candidates_.size() ? std::optional{slot} : std::nullopt;
}

void TextService::set_candidates_expanded(const bool expanded) {
    if (expanded == candidates_expanded_) return;
    clear_deferred_candidate_selection();
    plugin_pending_selection_.reset();
    const bool agent_commands = is_agent_mode() && agent_response_visible_;
    if (expanded) {
        const auto rows = plugin_scheme_selected() ? plugin_expanded_block_rows() : std::numeric_limits<std::size_t>::max();
        expanded_pages_.reset(agent_commands ? 0 : static_cast<std::size_t>(candidate_page_) % rows);
        if (!agent_commands) candidate_page_ = plugin_scheme_selected() ? candidate_page_ / rows : 0;
    } else {
        if (!agent_commands && !plugin_scheme_selected()) {
            // Keep the selected page as the interim snapshot, not every row of
            // the expanded response. Text, consumption and partition metadata
            // must move together so pending numeric/mouse choices stay aligned.
            const auto begin = expanded_pages_.index(0, candidates_.size(), candidate_page_width())
                                   .value_or(candidates_.size());
            const auto end = expanded_pages_.end(expanded_pages_.selected, candidates_.size(), candidate_page_width());
            const auto keep_page = [begin, end](auto& values) {
                if (values.size() < end) { values.clear(); return; }
                values.erase(values.begin() + end, values.end());
                values.erase(values.begin(), values.begin() + begin);
            };
            keep_page(candidates_);
            keep_page(candidate_consumed_);
            keep_page(candidate_groups_);
        }
        if (!agent_commands) candidate_page_ = (plugin_scheme_selected()
            ? candidate_page_ * plugin_expanded_block_rows() : 0) + expanded_pages_.selected;
        expanded_pages_.reset();
    }
    candidates_expanded_ = expanded;
    hovered_target_.reset();
    pressed_target_.reset();
    if (agent_commands) {
        expanded_pages_.ensure_visible(candidates_.size(), candidate_page_width(), kExpandedVisibleRows);
        update_candidate_window();
    } else if (plugin_scheme_selected()) {
        if (plugin_input_descriptor_ && !plugin_input_committing_) queue_plugin_compose();
    } else {
        has_more_candidates_ = false;
        deferred_page_direction_ = 0;
        queue_candidate_request(CandidateRequestReason::page_navigation);
    }
}

void TextService::move_expanded_page(const int direction) {
    if (input_buffer_.empty() || direction == 0 || plugin_input_committing_) return;
    if (is_agent_mode() && agent_response_visible_ && agent_request_pending_) return;
    // There is no previous page to reveal at the collapsed absolute start.
    // Keep both the visual snapshot and any in-flight request untouched.
    if (direction < 0 && !candidates_expanded_ && candidate_page_ == 0) return;
    // Only a repeated previous-page action at the absolute first page folds
    // the list; opening it or crossing a plugin's batch boundary must not.
    if (direction < 0 && candidates_expanded_ && expanded_pages_.selected == 0 &&
        (!plugin_scheme_selected() || candidate_page_ == 0 ||
         (is_agent_mode() && agent_response_visible_))) {
        set_candidates_expanded(false);
        return;
    }
    if (!candidates_expanded_) set_candidates_expanded(true);
    clear_deferred_candidate_selection();
    plugin_pending_selection_.reset();
    if (candidate_request_pending_) {
        expanded_pages_.move_requested(direction);
        return;
    }
    if (plugin_scheme_selected() && plugin_input_descriptor_) {
        const auto pages = ExpandedCandidatePages::page_count(candidates_.size(), candidate_page_width());
        if (direction < 0 && expanded_pages_.selected == 0 && candidate_page_ > 0) {
            --candidate_page_;
            expanded_pages_.reset(plugin_expanded_block_rows() - 1);
            queue_plugin_compose(); return;
        }
        if (direction > 0 && expanded_pages_.selected + 1 >= pages && has_more_candidates_) {
            ++candidate_page_;
            expanded_pages_.reset();
            queue_plugin_compose(); return;
        }
    }
    const auto first_visible = expanded_pages_.first_visible;
    expanded_pages_.move(direction, candidates_.size(), candidate_page_width(), kExpandedVisibleRows);
    hovered_target_.reset();
    pressed_target_.reset();
    if (first_visible == expanded_pages_.first_visible && candidate_window_ != nullptr)
        InvalidateRect(candidate_window_, nullptr, FALSE);
    else update_candidate_window();
}

std::optional<TextService::HitTarget> TextService::hit_test(const POINT point) const {
    for (auto region = hit_regions_.rbegin(); region != hit_regions_.rend(); ++region) {
        if (PtInRect(&region->bounds, point)) return region->target;
    }
    return std::nullopt;
}

void TextService::invoke_hit_target(const HitTarget& target) {
    cancel_pinyin_cursor_hold();
    if (agent_trust_pending_) {
        if (target.kind == HitKind::candidate && target.candidate_index < 2)
            choose_agent_window_trust(target.candidate_index == 0);
        return;
    }
    if (selection_assistant_.active()) {
        if (target.kind == HitKind::candidate) selection_assistant_.choose(target.candidate_index);
        return;
    }
    if (plugin_scheme_selected()) {
        if (target.kind == HitKind::candidate) select_plugin_candidate(target.candidate_index);
        else if (target.kind == HitKind::candidate_page && candidates_expanded_ && !candidate_request_pending_) {
            plugin_pending_selection_.reset();
            expanded_pages_.selected = target.candidate_index;
            expanded_pages_.ensure_visible(candidates_.size(), candidate_page_width(), kExpandedVisibleRows);
            update_candidate_window();
        }
        else if (target.kind == HitKind::previous_page) change_plugin_page(-1);
        else if (target.kind == HitKind::next_page) change_plugin_page(1);
        else if (target.kind == HitKind::toggle_expanded && plugin_input_descriptor_ && !plugin_input_committing_) {
            set_candidates_expanded(!candidates_expanded_);
        }
        else if (target.kind == HitKind::pinyin_cursor && !plugin_input_opening_ && !plugin_input_committing_) {
            if (plugin_input_document_.composition().set_caret_utf16(target.candidate_index)) {
                plugin_pending_selection_.reset();
                sync_plugin_display(); queue_plugin_compose();
            }
        }
        return;
    }
    if (target.kind == HitKind::unicode_toggle) {
        toggle_unicode_palette();
        return;
    }
    if (target.kind == HitKind::zero_candidate) { (void)zero_candidate_.choose(); return; }
    if (target.kind == HitKind::unicode_category) {
        if (target.candidate_index < unicode_palette_.categories.size()) {
            unicode_category_index_ = target.candidate_index;
            unicode_scroll_row_ = 0;
            hovered_target_.reset();
            pressed_target_.reset();
            update_candidate_window();
        }
        return;
    }
    if (target.kind == HitKind::unicode_item) {
        commit_unicode_item_from_window(target.candidate_index);
        return;
    }
    if (target.kind == HitKind::pinyin_cursor) {
        set_composition_cursor(target.candidate_index);
        hovered_target_.reset();
        pressed_target_.reset();
        if (candidate_window_ != nullptr)
            InvalidateRect(candidate_window_, nullptr, FALSE);
        return;
    }
    if (candidate_request_pending_) {
        if (target.kind == HitKind::candidate)
            defer_candidate_selection(target.candidate_index, nullptr);
        else if (target.kind == HitKind::previous_page)
            change_candidate_page(-1);
        else if (target.kind == HitKind::next_page)
            change_candidate_page(1);
        return;
    }
    switch (target.kind) {
        case HitKind::pinyin_cursor:
            break;
        case HitKind::candidate:
            if (is_agent_mode() && target.candidate_index < agent_commands_.size()) {
                if (agent_commands_[target.candidate_index].high_risk) {
                    agent_status_ = agent::Status::error;
                    agent_message_ = L"高风险指令必须在第三方 Agent 内单独确认";
                    agent_response_visible_ = true;
                    update_candidate_window();
                } else {
                    select_agent_command(target.candidate_index);
                }
            } else if (is_agent_mode()) {
                stage_agent_candidate(nullptr, target.candidate_index);
            } else {
                commit_candidate_from_window(target.candidate_index);
            }
            break;
        case HitKind::previous_page:
            change_candidate_page(-1);
            break;
        case HitKind::next_page:
            change_candidate_page(1);
            break;
        case HitKind::toggle_expanded:
            if (!candidates_.empty() || candidates_expanded_) set_candidates_expanded(!candidates_expanded_);
            break;
        case HitKind::candidate_page:
            if (candidates_expanded_) {
                clear_deferred_candidate_selection();
                expanded_pages_.selected = target.candidate_index;
                expanded_pages_.ensure_visible(candidates_.size(), candidate_page_width(), kExpandedVisibleRows);
                update_candidate_window();
            }
            break;
        case HitKind::unicode_toggle:
        case HitKind::unicode_category:
        case HitKind::unicode_item:
            break;
    }
}

HRESULT TextService::move_document_caret(ITfContext* context, const WPARAM key,
                                         const bool select) {
    if (context == nullptr || (key != VK_LEFT && key != VK_RIGHT &&
                               key != VK_UP && key != VK_DOWN)) return E_INVALIDARG;
    auto* session = new (std::nothrow) DocumentCaretEditSession(context, key, select);
    if (session == nullptr) return E_OUTOFMEMORY;
    HRESULT session_result = E_FAIL;
    const HRESULT request = context->RequestEditSession(
        client_id_, session, TF_ES_SYNC | TF_ES_READWRITE, &session_result);
    session->Release();
    if (SUCCEEDED(request) && SUCCEEDED(session_result)) {
        reset_learning_chain();
        recent_language_context_.clear();
        recent_language_input_.clear();
        update_candidate_anchor(context);
    }
    return FAILED(request) ? request : session_result;
}

void TextService::defer_candidate_selection(const std::size_t index,
                                            ITfContext* context, const bool shortcut) {
    const bool expanded_shortcut = shortcut && candidates_expanded_;
    if (expanded_shortcut ? index >= candidate_page_size_ : index >= candidates_.size()) return;
    ITfContext* selected_context = context;
    if (selected_context != nullptr) {
        selected_context->AddRef();
    } else if (thread_manager_ != nullptr) {
        ITfDocumentMgr* document_manager = nullptr;
        if (SUCCEEDED(thread_manager_->GetFocus(&document_manager)) &&
            document_manager != nullptr) {
            document_manager->GetTop(&selected_context);
            document_manager->Release();
        }
    }
    if (selected_context == nullptr) return;
    clear_deferred_candidate_selection();
    if (expanded_shortcut) deferred_expanded_choice_ = std::pair{expanded_pages_.selected, index};
    else deferred_candidate_text_ = candidates_[index];
    deferred_candidate_context_ = selected_context;
}

void TextService::clear_deferred_candidate_selection() noexcept {
    deferred_candidate_text_.reset();
    deferred_expanded_choice_.reset();
    release_interface(deferred_candidate_context_);
}

void TextService::defer_punctuation(std::wstring punctuation, ITfContext* context) {
    if (context == nullptr || punctuation.empty()) return;
    clear_deferred_punctuation();
    context->AddRef();
    deferred_punctuation_ = std::move(punctuation);
    deferred_punctuation_context_ = context;
}

void TextService::clear_deferred_punctuation() noexcept {
    deferred_punctuation_.reset();
    release_interface(deferred_punctuation_context_);
}

std::optional<RECT> TextService::read_uia_candidate_anchor(HWND host) {
    // This only schedules (or consumes the result of) a bounded worker query.
    // Never call an accessibility provider synchronously from a TSF edit lock.
    GUITHREADINFO info{sizeof(info)};
    const auto thread = GetCurrentThreadId();
    DWORD pid{};
    if (!context_verifier_ || !host || !foreground_focus_ || !GetGUIThreadInfo(thread, &info) ||
        !info.hwndFocus || GetWindowThreadProcessId(info.hwndFocus, &pid) != thread ||
        pid != GetCurrentProcessId() || GetAncestor(info.hwndFocus, GA_ROOT) != host ||
        !IsWindowEnabled(host) || !IsWindowEnabled(info.hwndFocus)) return {};
    const auto result = context_verifier_->snapshot(info.hwndFocus, pid, thread, true);
    RECT host_bounds{};
    if (!result.ready || !result.anchor || !GetWindowRect(host, &host_bounds) ||
        !candidate_anchor_in_host(*result.anchor, host_bounds)) return {};
    return result.anchor;
}

void TextService::update_candidate_anchor(ITfContext* context) {
    if (!context) return;
    const auto host = GetForegroundWindow();
    auto bounds = native_candidate_caret(host);
    auto* session = new (std::nothrow) SchemeEditSession(context, [&](TfEditCookie cookie) {
        bounds = read_candidate_caret(context, cookie, host);
        return S_OK;
    });
    HRESULT session_result = E_FAIL;
    if (session) {
        context->RequestEditSession(client_id_, session, TF_ES_SYNC | TF_ES_READ, &session_result);
        session->Release();
    }
    if (GetForegroundWindow() == host) {
        if (!bounds) bounds = read_uia_candidate_anchor(host);
        (void)apply_candidate_anchor(bounds, host);
    }
}

bool TextService::apply_candidate_anchor(std::optional<RECT> bounds, HWND host) noexcept {
    const auto now = GetTickCount64();
    if (bounds && (!valid_candidate_anchor(*bounds) ||
        !MonitorFromPoint({bounds->left, bounds->top}, MONITOR_DEFAULTTONULL))) bounds.reset();
    if (bounds) {
        candidate_anchor_stamp_ = now;
        const bool changed = !candidate_anchor_ || !EqualRect(&*candidate_anchor_, &*bounds) ||
            candidate_anchor_host_ != host;
        candidate_anchor_ = *bounds;
        candidate_anchor_host_ = host;
        return changed;
    }
    if (candidate_anchor_ && (candidate_anchor_host_ != host ||
        now - candidate_anchor_stamp_ >= kCandidateAnchorGraceMs)) {
        candidate_anchor_.reset();
        candidate_anchor_host_ = nullptr;
        return true;
    }
    return false;
}

void TextService::poll_candidate_anchor() {
    if (!foreground_focus_ || !thread_manager_ || !message_window_) return;
    const auto host = GetForegroundWindow();
    const auto use_fallback_if_stale = [this, host] {
        if (candidate_anchor_ && candidate_anchor_host_ == host &&
            GetTickCount64() - candidate_anchor_stamp_ < kCandidateAnchorGraceMs) return;
        auto bounds = native_candidate_caret(host);
        if (!bounds) bounds = read_uia_candidate_anchor(host);
        if (apply_candidate_anchor(bounds, host)) update_candidate_placement(false);
    };
    if (candidate_anchor_probe_pending_) {
        use_fallback_if_stale();
        return;
    }
    Microsoft::WRL::ComPtr<ITfDocumentMgr> document;
    Microsoft::WRL::ComPtr<ITfContext> context;
    if (FAILED(thread_manager_->GetFocus(&document)) || !document ||
        FAILED(document->GetTop(&context)) || !context) {
        use_fallback_if_stale();
        return;
    }
    const auto ticket = candidate_anchor_ticket_;
    const auto generation = context_generation_;
    candidate_anchor_probe_pending_ = true;
    auto* edit = new (std::nothrow) SchemeEditSession(context.Get(), [this, context, ticket, generation, host](TfEditCookie cookie) {
        if (ticket != candidate_anchor_ticket_ || generation != context_generation_ || !foreground_focus_ ||
            GetForegroundWindow() != host || !plugin_context_is_current(context.Get())) return S_FALSE;
        auto bounds = read_candidate_caret(context.Get(), cookie, host);
        if (!bounds) bounds = read_uia_candidate_anchor(host);
        if (ticket == candidate_anchor_ticket_ && generation == context_generation_ && GetForegroundWindow() == host &&
            apply_candidate_anchor(bounds, host)) PostMessageW(message_window_, kCandidatePlacementChanged, 0, 0);
        return S_OK;
    }, static_cast<ITfTextInputProcessorEx*>(this), [this, ticket] {
        if (ticket == candidate_anchor_ticket_) candidate_anchor_probe_pending_ = false;
    });
    HRESULT result = E_FAIL;
    const auto status = edit ? context->RequestEditSession(client_id_, edit, TF_ES_ASYNCDONTCARE | TF_ES_READ, &result) : E_OUTOFMEMORY;
    if (edit) edit->Release();
    else candidate_anchor_probe_pending_ = false;
    if (FAILED(status) || result != S_OK) use_fallback_if_stale();
}

void TextService::reset_learning_chain() {
    learning_chain_.clear();
    release_interface(learning_insertion_end_);
    release_interface(learning_document_);
}

std::optional<TextService::PinyinUndoInput> TextService::collect_candidate_undo_input() const {
    if (!shortcut_config_.candidate_undo_enabled ||
        shortcut_config_.input_scheme != "full_pinyin" || is_agent_mode()) return {};
    PinyinUndoInput result;
    for (const auto& fragment : staged_candidates_) {
        for (const auto offset : fragment.manual_breaks)
            result.manual_breaks.push_back(result.input.size() + offset);
        result.input.append(fragment.source_input);
    }
    for (const auto offset : manual_breaks_) result.manual_breaks.push_back(result.input.size() + offset);
    result.input.append(input_buffer_);
    if (result.input.empty() || result.input.size() > kMaximumPinyinInputLength) return {};
    return result;
}

void TextService::clear_candidate_undo() noexcept {
    if (candidate_undo_ && message_window_) KillTimer(message_window_, kCandidateUndoTimer);
    candidate_undo_probe_until_ = 0;
    ++candidate_undo_ticket_;
    candidate_undo_read_pending_ = false;
    candidate_undo_.reset();
}

void TextService::remember_candidate_undo(ITfContext* context, std::optional<PinyinUndoInput> pinyin,
                                          std::optional<CandidateUndoEvidence> evidence) {
    clear_candidate_undo();
    if (!shortcut_config_.candidate_undo_enabled || !pinyin || !evidence ||
        !message_window_ || !plugin_context_is_current(context)) return;
    candidate_undo_ = CandidateUndoRecord{
        Microsoft::WRL::ComPtr<ITfContext>(context), std::move(*pinyin), std::move(*evidence),
        GetTickCount64() + kCandidateUndoLifetimeMs, context_generation_};
    if (!SetTimer(message_window_, kCandidateUndoTimer, kCandidateUndoLifetimeMs, nullptr))
        clear_candidate_undo();
}

bool TextService::candidate_undo_matches_committed() {
    if (!candidate_undo_ || candidate_undo_->generation != context_generation_) return false;
    const auto context = candidate_undo_->context;
    if (!plugin_context_is_current(context.Get())) return false;
    const auto evidence = candidate_undo_->evidence;
    const auto expires = candidate_undo_->expires;
    const auto generation = candidate_undo_->generation;
    auto* edit = new (std::nothrow) SchemeEditSession(context.Get(), [&](TfEditCookie cookie) {
        return evidence.matches_document(context.Get(), cookie, false) ? S_OK : S_FALSE;
    });
    if (!edit) return false;
    HRESULT result = E_FAIL;
    const auto status = context->RequestEditSession(client_id_, edit, TF_ES_SYNC | TF_ES_READ, &result);
    edit->Release();
    return SUCCEEDED(status) && result == S_OK && candidate_undo_ && candidate_undo_->expires == expires &&
        candidate_undo_->generation == generation && context_generation_ == generation &&
        GetTickCount64() < expires;
}

bool TextService::observe_candidate_undo_key(ITfContext* context, WPARAM key, LPARAM flags) {
    const bool control = key_down(VK_CONTROL) && !key_down(VK_MENU) && !key_down(VK_LWIN) && !key_down(VK_RWIN);
    const bool shift = key_down(VK_SHIFT);
    const bool undo = control && !shift && key == 'Z';
    if (!shortcut_config_.candidate_undo_enabled) return undo;
    if (undo_preview_in_window_ && control && ((shift && key == 'Z') || (!shift && key == 'Y'))) {
        clear_composition(); // Native Redo must not leave the old candidate UI active.
        return true;
    }
    if (!undo) {
        if (candidate_undo_probe_until_ && !is_control_key(key) && !is_shift_key(key) && !is_alt_key(key))
            clear_candidate_undo();
        return false;
    }
    if (!candidate_undo_) {
        if (undo_preview_in_window_) clear_composition();
        return true;
    }
    const auto now = GetTickCount64();
    if (now >= candidate_undo_->expires || (static_cast<ULONG_PTR>(flags) & (1ULL << 30)) != 0 ||
        !same_context(context, candidate_undo_->context.Get()) ||
        shortcut_config_.input_scheme != "full_pinyin" || !chinese_mode_ ||
        candidate_undo_->generation != context_generation_ || (inline_preedit_ && inline_preedit_->active()) ||
        selection_assistant_.active() || is_agent_mode() || unicode_palette_visible_) {
        clear_candidate_undo();
        return true;
    }
    if (!candidate_undo_probe_until_ && candidate_undo_matches_committed()) {
        candidate_undo_probe_until_ = std::min<std::uint64_t>(candidate_undo_->expires, now + kCandidateUndoWaitMs);
        if (!SetTimer(message_window_, kCandidateUndoTimer, kCandidateUndoProbeMs, nullptr))
            clear_candidate_undo();
    }
    // TSF calls OnTestKeyDown before the host's Undo. Never consume, replay,
    // or synthesize the keystroke, including on failed proof or expired data.
    return true;
}

void TextService::poll_candidate_undo() {
    if (!candidate_undo_) return;
    refresh_shortcut_config();
    if (!candidate_undo_) return;
    const auto now = GetTickCount64();
    if (now >= candidate_undo_->expires ||
        (candidate_undo_probe_until_ && (now >= candidate_undo_probe_until_ ||
           candidate_undo_->generation != context_generation_ ||
           !plugin_context_is_current(candidate_undo_->context.Get())))) {
        clear_candidate_undo();
        return;
    }
    if (!candidate_undo_probe_until_ || candidate_undo_read_pending_) return;
    const auto context = candidate_undo_->context;
    const auto ticket = candidate_undo_ticket_;
    candidate_undo_read_pending_ = true;
    auto* edit = new (std::nothrow) SchemeEditSession(context.Get(), [this, context, ticket](TfEditCookie cookie) {
        if (ticket != candidate_undo_ticket_ || !candidate_undo_ ||
            !shortcut_config_.candidate_undo_enabled || GetTickCount64() >= candidate_undo_probe_until_ ||
            (inline_preedit_ && inline_preedit_->active()) ||
            candidate_undo_->generation != context_generation_ || !plugin_context_is_current(context.Get()))
            return E_ABORT;
        // Some renderer-backed editors grant their text-store read lock
        // asynchronously. Revalidate against that lock, not a cached read.
        const auto evidence = candidate_undo_->evidence;
        if (!evidence.matches_document(context.Get(), cookie, true) ||
            ticket != candidate_undo_ticket_ || !candidate_undo_ ||
            candidate_undo_->generation != context_generation_ ||
            GetTickCount64() >= candidate_undo_probe_until_) return S_FALSE;
        restore_candidate_undo();
        return S_OK;
    }, static_cast<ITfTextInputProcessorEx*>(this), [this, ticket] {
        if (ticket == candidate_undo_ticket_) candidate_undo_read_pending_ = false;
    });
    if (!edit) { candidate_undo_read_pending_ = false; return; }
    HRESULT result = E_FAIL;
    context->RequestEditSession(client_id_, edit, TF_ES_ASYNCDONTCARE | TF_ES_READ, &result);
    edit->Release();
}

void TextService::restore_candidate_undo() {
    auto restored = std::move(*candidate_undo_);
    clear_candidate_undo();
    clear_composition();
    recent_language_context_.clear();
    recent_language_input_.clear();
    input_buffer_ = std::move(restored.pinyin.input);
    manual_breaks_ = std::move(restored.pinyin.manual_breaks);
    input_cursor_ = input_buffer_.size();
    // Do not write a new inline composition into the editor immediately
    // after native Undo (which could modify that editor's redo history).
    undo_preview_in_window_ = true;
    update_candidate_anchor(restored.context.Get());
    queue_candidate_request();
}

void TextService::clear_composition(bool keep_plugin_session) {
    undo_preview_in_window_ = false;
    cancel_scheme_picker();
    selection_assistant_.cancel();
    zero_candidate_.cancel();
    agent_trust_pending_ = false;
    agent_trust_context_.Reset();
    agent_trust_window_ = {};
    if (inline_preedit_) inline_preedit_->cancel();
    if (keep_plugin_session) {
        plugin_input_document_.composition().discard_input();
        plugin_pending_selection_.reset();
        plugin_input_needs_compose_ = false;
        scheme_word_idle_deadline_ = GetTickCount64() + 3500;
        if (message_window_) SetTimer(message_window_, kPluginInputTimer, 250, nullptr);
    } else {
        reset_plugin_input();
        ++context_generation_;
    }
    reset_learning_chain();
    latest_candidate_request_id_.store(0, std::memory_order_release);
    if (candidate_cancellation_event_ != nullptr) SetEvent(candidate_cancellation_event_);
    input_buffer_.clear();
    manual_breaks_.clear();
    following_previews_.clear();
    candidate_symbol_preview_ = false;
    input_cursor_ = 0;
    staged_candidates_.clear();
    staged_cursor_ = 0;
    agent_last_submitted_pinyin_.clear();
    agent_task_ = {};
    agent_commands_.clear();
    agent_request_submitted_ = false;
    segmented_input_.clear();
    candidates_.clear();
    candidate_consumed_.clear();
    candidate_groups_.clear();
    candidate_failure_detail_.clear();
    hit_regions_.clear();
    hovered_target_.reset();
    pressed_target_.reset();
    clear_deferred_candidate_selection();
    clear_deferred_punctuation();
    candidate_page_ = 0;
    has_more_candidates_ = false;
    candidate_request_pending_ = false;
    candidate_refinement_pending_ = false;
    deferred_page_direction_ = 0;
    candidate_request_failed_ = false;
    candidate_retry_count_ = 0;
    candidates_expanded_ = false;
    expanded_pages_.reset();
    unicode_palette_visible_ = false;
    unicode_scroll_row_ = 0;
    unicode_category_scroll_offset_dip_ = 0.0F;
    candidate_anchor_.reset();
    candidate_anchor_host_ = nullptr;
    if (context_verifier_) context_verifier_->invalidate_candidate_geometry();
    alt_code_preview_active_ = false;
    alt_code_digits_.clear();
    alt_code_preview_items_.clear();
    alt_code_preview_page_ = 0;
    hide_candidate_windows();
}

std::optional<std::wstring> TextService::chinese_punctuation_for_key(
    const WPARAM key, const bool advance_quote_state) {
    const bool shift = key_down(VK_SHIFT);
    char source = 0;
    switch (key) {
        case VK_OEM_COMMA: source = shift ? '<' : ','; break;
        case VK_OEM_PERIOD: source = shift ? '>' : '.'; break;
        case VK_OEM_2: source = shift ? '?' : '/'; break;
        case VK_OEM_1: source = shift ? ':' : ';'; break;
        case VK_OEM_4: source = shift ? '{' : '['; break;
        case VK_OEM_6: source = shift ? '}' : ']'; break;
        case VK_OEM_5: source = shift ? '|' : '\\'; break;
        case VK_OEM_MINUS: source = shift ? '_' : '-'; break;
        case VK_OEM_PLUS: source = shift ? '+' : '='; break;
        case VK_OEM_3: source = shift ? '~' : '`'; break;
        case VK_OEM_7: source = shift ? '"' : '\''; break;
        case '9': if (shift) source = '('; break;
        case '0': if (shift) source = ')'; break;
        case '1': if (shift) source = '!'; break;
        case '4': if (shift) source = '$'; break;
        case '6': if (shift) source = '^'; break;
        default: break;
    }
    if (!config::punctuation_selected(shortcut_config_.chinese_punctuation_mask, source))
        return std::nullopt;
    switch (key) {
        case VK_OEM_COMMA: return shift ? L"《" : L"，";
        case VK_OEM_PERIOD: return shift ? L"》" : L"。";
        case VK_OEM_2: if (shift) return L"？"; break;
        case VK_OEM_1: return shift ? L"：" : L"；";
        case VK_OEM_4: return shift ? L"【" : L"【";
        case VK_OEM_6: return shift ? L"】" : L"】";
        case VK_OEM_5: return shift ? L"｜" : L"、";
        case VK_OEM_MINUS: return shift ? L"——" : L"－";
        case VK_OEM_PLUS: return shift ? L"＋" : L"＝";
        case VK_OEM_3: return shift ? L"～" : L"·";
        case VK_OEM_7: {
            bool& open = shift ? double_quote_open_ : single_quote_open_;
            const std::wstring result = shift
                ? (open ? L"“" : L"”")
                : (open ? L"‘" : L"’");
            if (advance_quote_state) open = !open;
            return result;
        }
        case '9': if (shift) return L"（"; break;
        case '0': if (shift) return L"）"; break;
        case '1': if (shift) return L"！"; break;
        case '4': if (shift) return L"￥"; break;
        case '6': if (shift) return L"……"; break;
        default: break;
    }
    return std::nullopt;
}

HRESULT TextService::commit_candidate(ITfContext* context, const std::size_t index,
                                      const std::wstring_view suffix) {
    if (selection_assistant_.active()) { selection_assistant_.choose(index); return S_OK; }
    if (candidate_request_pending_) return E_PENDING;
    if (index >= candidates_.size() || index >= candidate_consumed_.size())
        return E_INVALIDARG;
    const auto consumed = candidate_consumed_[index];
    if (consumed == 0 || consumed > input_buffer_.size()) return E_INVALIDARG;
    const std::wstring committed = candidates_[index];
    std::wstring inserted = committed;
    inserted.append(suffix);
    const std::wstring previous_context = recent_language_context_;
    std::wstring learned_input = input_buffer_.substr(0, static_cast<std::size_t>(consumed));
    while (apostrophe_is_separator() && !learned_input.empty() && learned_input.back() == L'\'') learned_input.pop_back();
    if (!shortcut_config_.candidate_immediate_commit_enabled && suffix.empty()) {
        auto source_end = static_cast<std::size_t>(consumed);
        while (source_end < input_buffer_.size() && input_buffer_[source_end] == L'\'' &&
               (apostrophe_is_separator() || std::find(manual_breaks_.begin(), manual_breaks_.end(), source_end) != manual_breaks_.end()))
            ++source_end;
        StagedCandidate staged{committed, input_buffer_.substr(0, source_end)};
        for (const auto offset : manual_breaks_) if (offset < source_end) staged.manual_breaks.push_back(offset);
        staged_candidates_.push_back(std::move(staged));
        staged_cursor_ = staged_candidates_.size();
        if (!game_typing_only_) recent_language_input_ = learned_input;
        input_buffer_.erase(0, source_end);
        consume_manual_breaks(source_end);
        input_cursor_ = input_buffer_.size();
        ++context_generation_;
        segmented_input_.clear();
        candidates_.clear();
        candidate_consumed_.clear();
        candidate_groups_.clear();
        candidate_failure_detail_.clear();
        candidate_page_ = 0;
        has_more_candidates_ = false;
        candidate_request_pending_ = false;
        candidate_refinement_pending_ = false;
        deferred_page_direction_ = 0;
        if (input_buffer_.empty()) candidates_expanded_ = false;
        hovered_target_.reset();
        pressed_target_.reset();
        update_candidate_anchor(context);
        if (input_buffer_.empty()) update_candidate_window();
        else queue_candidate_request();
        return S_OK;
    }
    const bool local_chat = game_typing_only_;
    const auto prior_staged = staged_candidates_;
    auto learning_chain = learning_chain_;
    const auto learning_generation = context_generation_;
    std::wstring remaining_input = input_buffer_.substr(static_cast<std::size_t>(consumed));
    std::size_t removed = static_cast<std::size_t>(consumed);
    while (!remaining_input.empty() && remaining_input.front() == L'\'' &&
           (apostrophe_is_separator() || std::find(manual_breaks_.begin(), manual_breaks_.end(), removed) != manual_breaks_.end())) {
        remaining_input.erase(remaining_input.begin());
        ++removed;
    }
    const bool finishes_composition = remaining_input.empty();
    if (!staged_candidates_.empty()) inserted.insert(0, staged_text());
    auto undo_input = collect_candidate_undo_input();
    auto* session = new (std::nothrow) CommitEditSession(context, std::move(inserted),
        same_context(context, learning_document_) ? learning_insertion_end_ : nullptr,
        learning_chain.text(), !finishes_composition && suffix.empty(),
        inline_preedit_ ? inline_preedit_->prepare_commit(context) : nullptr, undo_input.has_value(), game_write_check(context));
    if (session == nullptr) return E_OUTOFMEMORY;
    HRESULT session_result = E_FAIL;
    const HRESULT request_result = context->RequestEditSession(
        client_id_, session, TF_ES_SYNC | TF_ES_READWRITE, &session_result);
    if (inline_preedit_) inline_preedit_->finish_commit(SUCCEEDED(request_result) && SUCCEEDED(session_result));
    const bool learning_continues = session->learning_continues() &&
        learning_generation == context_generation_;
    ITfRange* committed_end = session->take_end();
    auto undo = session->take_undo();
    session->Release();
    if (SUCCEEDED(request_result) && SUCCEEDED(session_result)) {
        if (!learning_continues) learning_chain.clear();
        if (!local_chat) {
            if (!staged_candidates_.empty()) append_language_context(staged_text());
            append_language_context(committed);
            append_language_context(suffix);
            recent_language_input_ = learned_input;
        }
        staged_candidates_.clear();
        staged_cursor_ = 0;
        if (finishes_composition) {
            clear_composition();
        } else {
            input_buffer_ = std::move(remaining_input);
            consume_manual_breaks(removed);
            input_cursor_ = input_buffer_.size();
            ++context_generation_;
            segmented_input_.clear();
            candidate_page_ = 0;
            has_more_candidates_ = false;
            candidate_request_pending_ = false;
            hovered_target_.reset();
            pressed_target_.reset();
            update_candidate_anchor(context);
            queue_candidate_request();
        }

        if (local_chat) {
            recent_language_input_.clear();
            release_interface(committed_end);
            return S_OK;
        }
        std::wstring feedback_context = previous_context;
        std::wstring composite_text;
        std::wstring composite_input;
        for (const auto& fragment : prior_staged) {
            std::wstring fragment_input = fragment.source_input;
            while (!fragment_input.empty() && fragment_input.back() == L'\'')
                fragment_input.pop_back();
            queue_commit_feedback(fragment.text, fragment_input, feedback_context);
            append_ranking_language_context(feedback_context, fragment.text);
            composite_text += fragment.text;
            composite_input += compact_feedback_input(fragment_input);
        }
        queue_commit_feedback(committed, learned_input, feedback_context);

        composite_text += committed;
        composite_input += compact_feedback_input(learned_input);
        const bool combined = !learning_chain.empty() || !prior_staged.empty();
        auto completed = learning_chain.append(composite_text, composite_input, previous_context,
                                               finishes_composition || !suffix.empty());
        if (combined && completed)
            queue_commit_feedback(std::move(completed->text), std::move(completed->input),
                                  std::move(completed->context));
        if (finishes_composition) queue_input_completed();
        reset_learning_chain();
        learning_chain_ = std::move(learning_chain);
        if (!learning_chain_.empty() && committed_end) {
            learning_document_ = context;
            learning_document_->AddRef();
            learning_insertion_end_ = std::exchange(committed_end, nullptr);
        } else if (!learning_chain_.empty()) {
            // A host unable to provide a reliable end anchor still gets normal
            // input and fragment learning, but not speculative phrase joining.
            reset_learning_chain();
        }
    }
    if (SUCCEEDED(request_result) && SUCCEEDED(session_result))
        remember_candidate_undo(context, std::move(undo_input), std::move(undo));
    release_interface(committed_end);
    return FAILED(request_result) ? request_result : session_result;
}

HRESULT TextService::stage_agent_candidate(ITfContext* context,
                                           const std::size_t index) {
    if (!is_agent_mode() || agent_response_visible_ || candidate_request_pending_)
        return E_PENDING;
    if (input_buffer_.empty() || input_buffer_.front() != L'v' ||
        index >= candidates_.size() || index >= candidate_consumed_.size())
        return E_INVALIDARG;
    const auto consumed = static_cast<std::size_t>(candidate_consumed_[index]);
    if (consumed == 0 || consumed > input_buffer_.size() - 1) return E_INVALIDARG;
    auto source_end = 1 + consumed;
    while (source_end < input_buffer_.size() && input_buffer_[source_end] == L'\'')
        ++source_end;
    staged_candidates_.push_back({candidates_[index],
                                  input_buffer_.substr(1, source_end - 1)});
    staged_cursor_ = staged_candidates_.size();
    input_buffer_.erase(1, source_end - 1);
    input_cursor_ = input_buffer_.size();
    ++context_generation_;
    segmented_input_.clear();
    candidates_.clear();
    candidate_consumed_.clear();
    candidate_groups_.clear();
    candidate_failure_detail_.clear();
    candidate_page_ = 0;
    has_more_candidates_ = false;
    candidate_request_pending_ = false;
    candidate_refinement_pending_ = false;
    deferred_page_direction_ = 0;
    if (input_buffer_.size() == 1) candidates_expanded_ = false;
    hovered_target_.reset();
    pressed_target_.reset();
    if (context != nullptr) update_candidate_anchor(context);
    if (input_buffer_.size() > 1) {
        queue_candidate_request();
    } else {
        // The mode marker is the only remaining input, so the selected
        // candidate has consumed the complete request. Submit immediately;
        // Enter and Space remain available for sending a partially converted
        // request early.
        queue_agent_action(agent::Action::submit);
    }
    return S_OK;
}

HRESULT TextService::commit_text(ITfContext* context, std::wstring text, bool* learning_continues,
                                 std::optional<CandidateUndoEvidence>* undo) {
    if (learning_continues) *learning_continues = false;
    if (context == nullptr || text.empty()) return E_INVALIDARG;
    const bool local_chat = game_typing_only_;
    const std::wstring committed = text;
    const auto generation = context_generation_;
    auto* session = new (std::nothrow) CommitEditSession(context, std::move(text),
        learning_continues && same_context(context, learning_document_) ? learning_insertion_end_ : nullptr,
        learning_continues ? learning_chain_.text() : std::wstring_view{}, false,
        inline_preedit_ ? inline_preedit_->prepare_commit(context) : nullptr, undo != nullptr, game_write_check(context));
    if (session == nullptr) return E_OUTOFMEMORY;
    HRESULT session_result = E_FAIL;
    const HRESULT request_result = context->RequestEditSession(
        client_id_, session, TF_ES_SYNC | TF_ES_READWRITE, &session_result);
    if (inline_preedit_) inline_preedit_->finish_commit(SUCCEEDED(request_result) && SUCCEEDED(session_result));
    if (learning_continues)
        *learning_continues = session->learning_continues() && generation == context_generation_;
    if (undo) *undo = session->take_undo();
    session->Release();
    if (SUCCEEDED(request_result) && SUCCEEDED(session_result)) {
        clear_candidate_undo();
        if (!learning_continues) reset_learning_chain();
        if (!local_chat) append_language_context(committed);
    }
    return FAILED(request_result) ? request_result : session_result;
}

HRESULT TextService::commit_raw_input(ITfContext* context) {
    if (context == nullptr || input_buffer_.empty()) return E_INVALIDARG;
    const bool local_chat = game_typing_only_;
    const bool had_chosen_fragment = !learning_chain_.empty();
    const std::wstring committed = input_buffer_;
    auto* session = new (std::nothrow) CommitEditSession(context, committed, nullptr, {}, false,
        inline_preedit_ ? inline_preedit_->prepare_commit(context) : nullptr, false, game_write_check(context));
    if (session == nullptr) return E_OUTOFMEMORY;
    HRESULT session_result = E_FAIL;
    const HRESULT request_result = context->RequestEditSession(
        client_id_, session, TF_ES_SYNC | TF_ES_READWRITE, &session_result);
    if (inline_preedit_) inline_preedit_->finish_commit(SUCCEEDED(request_result) && SUCCEEDED(session_result));
    session->Release();
    if (SUCCEEDED(request_result) && SUCCEEDED(session_result)) {
        clear_candidate_undo();
        if (!local_chat) append_language_context(committed);
        clear_composition();
        if (!local_chat && had_chosen_fragment) queue_input_completed();
        // Raw spellings are not linguistic context, but a trailing number is
        // useful for the next word, including hosts without readable context.
        recent_language_context_ = !local_chat && engine::ranking_context_ends_in_number(std::wstring_view(committed)) ? L"0" : L"";
        recent_language_input_.clear();
    }
    return FAILED(request_result) ? request_result : session_result;
}

HRESULT TextService::commit_pending_composition(ITfContext* context) {
    if (context == nullptr || !has_composition()) return E_INVALIDARG;
    const bool local_chat = game_typing_only_;
    const std::wstring previous_context = recent_language_context_;
    const auto staged = staged_candidates_;
    auto learning_chain = learning_chain_;
    std::wstring text = staged_text();
    text.append(input_buffer_);
    bool learning_continues = false;
    auto undo_input = staged.empty() ? std::optional<PinyinUndoInput>{} : collect_candidate_undo_input();
    std::optional<CandidateUndoEvidence> undo;
    const HRESULT result = commit_text(context, std::move(text), &learning_continues, undo_input ? &undo : nullptr);
    if (SUCCEEDED(result)) {
        if (local_chat) { clear_composition(); return result; }
        if (!learning_continues) learning_chain.clear();
        std::wstring feedback_context = previous_context;
        std::wstring composite_text;
        std::wstring composite_input;
        for (const auto& fragment : staged) {
            std::wstring feedback_input = fragment.source_input;
            while (!feedback_input.empty() && feedback_input.back() == L'\'')
                feedback_input.pop_back();
            queue_commit_feedback(fragment.text, feedback_input, feedback_context);
            append_ranking_language_context(feedback_context, fragment.text);
            composite_text += fragment.text;
            composite_input += compact_feedback_input(feedback_input);
            recent_language_input_ = std::move(feedback_input);
        }
        const bool combined = !learning_chain.empty() || staged.size() > 1;
        auto completed = learning_chain.append(composite_text, composite_input, previous_context, true);
        // If only raw letters remain, the previously selected fragment was
        // already learned. Do not count that same selection a second time.
        if (combined && completed && !composite_text.empty())
            queue_commit_feedback(std::move(completed->text), std::move(completed->input),
                                  std::move(completed->context));
        if (!staged.empty() || !learning_chain.empty()) queue_input_completed();
        clear_composition();
        remember_candidate_undo(context, std::move(undo_input), std::move(undo));
    }
    return result;
}

void TextService::commit_pending_on_focus_loss() {
    if (selection_assistant_.active()) return;
    refresh_shortcut_config();
    if (plugin_scheme_selected()) return; // no blind writes to a retired document
    if (!shortcut_config_.focus_loss_commit_enabled || !has_composition() ||
        thread_manager_ == nullptr) return;
    ITfDocumentMgr* document_manager = nullptr;
    if (FAILED(thread_manager_->GetFocus(&document_manager)) ||
        document_manager == nullptr) return;
    ITfContext* context = nullptr;
    const HRESULT top = document_manager->GetTop(&context);
    document_manager->Release();
    if (FAILED(top) || context == nullptr) return;
    if (staged_candidates_.empty()) commit_raw_input(context);
    else commit_pending_composition(context);
    context->Release();
}

HRESULT TextService::toggle_language_mode(ITfContext* context) {
    cancel_scheme_picker();
    system_keyboard_closed_ = false;
    return switch_input_scheme(next_input_scheme(shortcut_config_.input_scheme), context);
}

std::string TextService::next_input_scheme(std::string_view current, bool composition_only) const {
    const auto order = shortcut_config_.input_scheme_order.empty()
        ? config::legacy_input_scheme_order(shortcut_config_.input_scheme) : shortcut_config_.input_scheme_order;
    return config::next_enabled_input_scheme(order, current, [composition_only](const std::string& id) {
        if (composition_only && id == "english") return false;
        return !config::is_plugin_input_scheme(id) || usable_scheme_plugin(id).ok;
    });
}

bool TextService::ctrl_space_switch_enabled() const {
    return shortcut_config_.language_shortcut_enabled &&
        std::ranges::find(shortcut_config_.language_shortcuts, "Ctrl+Space") != shortcut_config_.language_shortcuts.end();
}

bool TextService::scheme_picker_binding_enabled() const {
    return shortcut_config_.input_scheme_picker_enabled && ctrl_space_switch_enabled();
}

bool TextService::scheme_picker_shortcut(WPARAM key) const {
    return key == VK_SPACE && scheme_picker_binding_enabled() &&
        (key_down(VK_CONTROL) || (GetAsyncKeyState(VK_CONTROL) & 0x8000)) &&
        !key_down(VK_SHIFT) && !key_down(VK_MENU) && !key_down(VK_LWIN) && !key_down(VK_RWIN);
}

void TextService::remember_scheme_indicator(const RECT* area) {
    if (!area || IsRectEmpty(area) || area->right - area->left > 240 || area->bottom - area->top > 240) return;
    scheme_indicator_rect_ = *area;
    scheme_indicator_updated_ = GetTickCount64();
}

HRESULT TextService::tap_scheme_picker(ITfContext* context, HWND observed_foreground) {
    if (!scheme_picker_binding_enabled() || !message_window_ || !foreground_focus_) {
        activation_trace("SCHEME_PICKER_NOT_AVAILABLE", S_FALSE); return S_OK;
    }
    const HWND foreground = GetForegroundWindow();
    if (!foreground || (observed_foreground && observed_foreground != foreground)) {
        activation_trace("SCHEME_PICKER_FOREGROUND_CHANGED", S_FALSE); return S_OK;
    }
    game_notice_lifetime_.clear(); // A later HUD retry must not dismiss an intentional scheme picker.
    hide_game_scene_notice();
    if (scheme_picker_.showing()) {
        if (foreground != scheme_picker_foreground_ ||
            (context && !same_context(context, scheme_picker_context_))) cancel_scheme_picker();
        else {
            if (scheme_picker_.tap(scheme_picker_choices_.size(), {})) (void)position_scheme_picker();
            return S_OK;
        }
    }
    ITfDocumentMgr* document{};
    ITfContext* focused{};
    if (thread_manager_ && SUCCEEDED(thread_manager_->GetFocus(&document)) && document) {
        (void)document->GetTop(&focused);
        document->Release();
    }
    if (!focused || (context && !same_context(context, focused))) {
        activation_trace("SCHEME_PICKER_NO_DOCUMENT", S_FALSE);
        release_interface(focused);
        return S_OK;
    }
    std::optional<std::size_t> selected;
    const auto add = [&](std::string id) {
        SchemeChoice choice;
        choice.id = std::move(id);
        if (choice.id == "full_pinyin") choice.label = L"全拼";
        else if (choice.id == "english") choice.label = L"纯净键盘";
        else if (choice.id == "exact_code") choice.label = L"精确编码";
        else {
            const auto active = usable_scheme_plugin(choice.id);
            if (!active.ok) return;
            const auto local = std::string_view(choice.id).substr(choice.id.find('/') + 1);
            choice.label = wide_from_utf8(active.manifest.name);
            choice.icon = plugin::read_input_scheme_icon(active.installed_path, local);
            if (plugin_input_descriptor_ && choice.id == "plugin:" + plugin_input_descriptor_->id)
                choice.label = wide_from_utf8(plugin_input_descriptor_->name);
            else if (std::ranges::count_if(shortcut_config_.input_scheme_order, [&](const std::string& entry) {
                return entry.starts_with("plugin:" + active.manifest.id + "/");
            }) > 1) choice.label += L" · " + wide_from_utf8(local);
        }
        if (choice.id == shortcut_config_.input_scheme) selected = scheme_picker_choices_.size();
        scheme_picker_choices_.push_back(std::move(choice));
    };
    scheme_picker_choices_.clear();
    const auto order = shortcut_config_.input_scheme_order.empty()
        ? config::legacy_input_scheme_order(shortcut_config_.input_scheme) : shortcut_config_.input_scheme_order;
    for (const auto& id : config::enabled_input_schemes(order, [](const auto&) { return true; })) add(id);
    if (scheme_picker_choices_.empty()) add("english"); // same emergency passthrough as direct rotation
    if (!scheme_picker_.tap(scheme_picker_choices_.size(), selected)) {
        focused->Release();
        return S_OK;
    }
    if (!scheme_picker_window_ && !game_overlays_blocked()) {
        const auto module = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(message_window_, GWLP_HINSTANCE));
        scheme_picker_window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            kSchemePickerClass, L"OwO 输入方案", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, module, this);
        if (scheme_picker_window_) {
            const DWORD rounded = 2; // DWMWCP_ROUND, ignored by older Windows
            (void)DwmSetWindowAttribute(scheme_picker_window_, 33, &rounded, sizeof rounded);
        }
    }
    scheme_picker_context_ = focused; // own GetTop reference, never moves across TSF threads
    scheme_picker_foreground_ = foreground;
    scheme_picker_first_ = 0;
    if ((!scheme_picker_window_ && !game_overlays_blocked()) || !SetTimer(message_window_, kSchemePickerTimer, 20, nullptr)) {
        activation_trace("SCHEME_PICKER_WINDOW_FAILED", HRESULT_FROM_WIN32(GetLastError()));
        return finish_scheme_picker();
    }
    // Posted taps and releases are processed in order. The timer also observes
    // modifier release on hosts which only deliver the preserved key.
    if (!position_scheme_picker()) {
        activation_trace("SCHEME_PICKER_POSITION_FAILED", E_FAIL);
        return finish_scheme_picker();
    }
    activation_trace("SCHEME_PICKER_SHOWN");
    return S_OK;
}

HRESULT TextService::finish_scheme_picker(std::optional<std::size_t> clicked) {
    refresh_shortcut_config();
    const auto selection = clicked ? clicked : scheme_picker_.selection();
    auto* context = std::exchange(scheme_picker_context_, nullptr);
    const bool valid = selection && *selection < scheme_picker_choices_.size() && context &&
        GetForegroundWindow() == scheme_picker_foreground_ && plugin_context_is_current(context) &&
        scheme_picker_binding_enabled();
    const auto target = valid ? scheme_picker_choices_[*selection].id : std::string{};
    cancel_scheme_picker();
    HRESULT result = S_OK;
    if (!target.empty() && (shortcut_config_.input_scheme_order.empty() ||
        std::ranges::find(shortcut_config_.input_scheme_order, target) != shortcut_config_.input_scheme_order.end() ||
        (target == "english" && config::enabled_input_schemes(shortcut_config_.input_scheme_order, [](const std::string& id) {
            return !config::is_plugin_input_scheme(id) || usable_scheme_plugin(id).ok;
        }).empty())) &&
        (!config::is_plugin_input_scheme(target) || usable_scheme_plugin(target).ok)) {
        // Recheck the original focus and composition safety immediately before writing.
        if (plugin_context_is_current(context) && (!has_composition() || plugin_context_allowed(context,nullptr,true))) {
            system_keyboard_closed_ = false;
            result = switch_input_scheme(target, context);
            activation_trace("SCHEME_PICKER_CONFIRMED", result);
        }
    }
    if (context) context->Release();
    return result;
}

void TextService::cancel_scheme_picker() noexcept {
    const bool shown = scheme_picker_.showing() || scheme_picker_context_;
    scheme_picker_.close();
    scheme_picker_choices_.clear();
    if (!shown) return;
    if (!scheme_physical_space_captured_ && !language_space_key_suppressed_ &&
        !(GetAsyncKeyState(VK_SPACE) & 0x8000)) scheme_picker_.release_space();
    scheme_picker_foreground_ = nullptr;
    release_interface(scheme_picker_context_);
    if (message_window_) KillTimer(message_window_, kSchemePickerTimer);
    if (scheme_picker_window_) ShowWindow(scheme_picker_window_, SW_HIDE);
}

void TextService::poll_scheme_picker() {
    if (!scheme_picker_.showing()) return;
    if (GetForegroundWindow() != scheme_picker_foreground_ || !plugin_context_is_current(scheme_picker_context_)) {
        cancel_scheme_picker(); return;
    }
    if (game_overlays_blocked() && scheme_picker_window_ && IsWindowVisible(scheme_picker_window_))
        ShowWindow(scheme_picker_window_, SW_HIDE);
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) {
        POINT cursor{};
        RECT bounds{};
        if (GetCursorPos(&cursor) && GetWindowRect(scheme_picker_window_, &bounds) && !PtInRect(&bounds, cursor)) {
            cancel_scheme_picker(); return;
        }
    }
    if (!scheme_physical_space_captured_ && !language_space_key_suppressed_ &&
        !(GetAsyncKeyState(VK_SPACE) & 0x8000)) scheme_picker_.release_space();
    if (!(GetAsyncKeyState(VK_CONTROL) & 0x8000) && !key_down(VK_CONTROL)) (void)finish_scheme_picker();
}

void TextService::show_game_scene_notice(bool input, HWND game) {
    if (!message_window_ || !game || !game_notice_lifetime_.try_show(GetTickCount64(),
        !game_overlays_blocked() && GetForegroundWindow() == game)) return;
    if (game_scene_notice_host_ != game) hide_game_scene_notice();
    game_scene_notice_input_ = input;
    if (!game_scene_notice_) {
        cancel_scheme_picker();
        game_scene_notice_host_ = game;
        const auto module = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(message_window_, GWLP_HINSTANCE));
        // A separate click-through HWND never takes foreground, focus or capture.
        game_scene_notice_ = CreateWindowExW(game_notice_style, kSchemePickerClass, L"OwO 游戏场景",
            WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, module, this);
        if (!game_scene_notice_) return;
        const DWORD rounded = 2;
        (void)DwmSetWindowAttribute(game_scene_notice_, 33, &rounded, sizeof rounded);
        if (!SetLayeredWindowAttributes(game_scene_notice_, 0, 255, LWA_ALPHA)) {
            hide_game_scene_notice();
            return;
        }
    }
    if (!position_scheme_picker(true)) { hide_game_scene_notice(); return; }
    const auto remaining = game_notice_lifetime_.displayed(GetTickCount64());
    if (!remaining || !SetTimer(game_scene_notice_, kGameSceneNoticeTimer, remaining, nullptr)) hide_game_scene_notice();
}

void TextService::hide_game_scene_notice() noexcept {
    game_scene_notice_host_ = nullptr;
    if (const auto window = std::exchange(game_scene_notice_, nullptr)) DestroyWindow(window);
}

bool TextService::position_scheme_picker(bool scene_notice) {
    const auto window = scene_notice ? game_scene_notice_ : scheme_picker_window_;
    const auto foreground = scene_notice ? game_scene_notice_host_ : scheme_picker_foreground_;
    if (game_overlays_blocked()) {
        if (window && IsWindowVisible(window)) ShowWindow(window, SW_HIDE);
        return !scene_notice; // keep normal Ctrl+Space cycling/release logic without a popup
    }
    if (!window || !foreground || (!scene_notice && !scheme_picker_.selection())) return false;
    const auto monitor = MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST);
    MONITORINFO screen{sizeof(screen)};
    if (!GetMonitorInfoW(monitor, &screen)) return false;
    scheme_picker_dpi_ = GetDpiForWindow(foreground);
    if (!scheme_picker_dpi_) scheme_picker_dpi_ = 96;
    const auto dip = [&](int px) { return MulDiv(px, static_cast<int>(scheme_picker_dpi_), 96); };
    const auto& work = screen.rcWork;
    APPBARDATA bar{sizeof(bar)};
    const bool taskbar_here = SHAppBarMessage(ABM_GETTASKBARPOS, &bar) &&
        MonitorFromRect(&bar.rc, MONITOR_DEFAULTTONULL) == monitor;
    const bool use_indicator = scheme_indicator_updated_ && GetTickCount64() - scheme_indicator_updated_ < 30000 &&
        MonitorFromRect(&scheme_indicator_rect_, MONITOR_DEFAULTTONULL) == monitor &&
        (taskbar_here ? scheme_indicator_rect_.bottom >= bar.rc.top && scheme_indicator_rect_.top <= bar.rc.bottom &&
            scheme_indicator_rect_.left <= bar.rc.right && scheme_indicator_rect_.right >= bar.rc.left
            : scheme_indicator_rect_.bottom >= work.bottom - dip(8));
    const int gap = dip(8), width = std::max(1, std::min(dip(272), static_cast<int>(work.right - work.left) - 2 * gap));
    scheme_picker_header_ = dip(38);
    scheme_picker_row_ = dip(38);
    scheme_picker_padding_ = dip(8);
    scheme_picker_visible_ = scene_notice ? static_cast<int>(game_scene_rows.size()) : std::min(static_cast<int>(scheme_picker_choices_.size()),
        std::clamp((static_cast<int>(work.bottom - work.top) - scheme_picker_header_ - 3 * gap) / scheme_picker_row_, 1, 9));
    const auto selected = scene_notice ? 0 : *scheme_picker_.selection();
    if (selected < scheme_picker_first_) scheme_picker_first_ = selected;
    else if (selected >= scheme_picker_first_ + scheme_picker_visible_) scheme_picker_first_ = selected + 1 - scheme_picker_visible_;
    const auto height = scheme_picker_header_ + scheme_picker_row_ * scheme_picker_visible_ + gap;
    int x = (use_indicator ? scheme_indicator_rect_.right : work.right - gap) - width;
    int y = (use_indicator ? scheme_indicator_rect_.top : work.bottom) - height - gap;
    if (taskbar_here) {
        const auto& edge = bar.rc;
        const bool horizontal = edge.right - edge.left >= edge.bottom - edge.top;
        if (horizontal) {
            if (edge.top < screen.rcMonitor.top + (screen.rcMonitor.bottom - screen.rcMonitor.top) / 2)
                y = std::max(work.top, edge.bottom) + gap;
            else y = std::min(work.bottom, edge.top) - height - gap;
        } else {
            if (edge.left < screen.rcMonitor.left + (screen.rcMonitor.right - screen.rcMonitor.left) / 2)
                x = std::max(work.left, edge.right) + gap;
            else x = std::min(work.right, edge.left) - width - gap;
        }
    }
    x = std::clamp(x, static_cast<int>(work.left), std::max(static_cast<int>(work.left), static_cast<int>(work.right) - width));
    y = std::clamp(y, static_cast<int>(work.top), std::max(static_cast<int>(work.top), static_cast<int>(work.bottom) - height));
    const auto flags = scene_notice ? scene_notice_show_flags(IsWindowVisible(window) != FALSE)
                                    : overlay_show_flags(game_scene_active());
    if (GetForegroundWindow() != foreground ||
        !SetWindowPos(window, HWND_TOPMOST, x, y, width, height, flags))
        return false;
    InvalidateRect(window, nullptr, FALSE);
    // Paint before queued modifier release can close a quick tap's popup.
    UpdateWindow(window);
    return IsWindowVisible(window) != FALSE;
}

void TextService::draw_scheme_picker(HDC target, bool scene_notice) const {
    if (!target) return;
    RECT bounds{};
    GetClientRect(scene_notice ? game_scene_notice_ : scheme_picker_window_, &bounds);
    const HDC memory = CreateCompatibleDC(target);
    const HBITMAP bitmap = memory ? CreateCompatibleBitmap(target, bounds.right, bounds.bottom) : nullptr;
    const auto previous = bitmap ? SelectObject(memory, bitmap) : nullptr;
    HDC dc = bitmap ? memory : target;
    const bool light = personalization_uses_light_theme(L"AppsUseLightTheme");
    HIGHCONTRASTW contrast{sizeof(contrast)};
    const bool high = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        (contrast.dwFlags & HCF_HIGHCONTRASTON);
    const auto background = high ? GetSysColor(COLOR_WINDOW) : light ? RGB(249, 249, 249) : RGB(32, 33, 36);
    const auto foreground = high ? GetSysColor(COLOR_WINDOWTEXT) : light ? RGB(20, 22, 26) : RGB(240, 242, 245);
    const auto highlight = high ? GetSysColor(COLOR_HIGHLIGHT) : light ? RGB(218, 232, 248) : RGB(53, 75, 103);
    const auto fill = [&](const RECT& rect, COLORREF color) {
        if (const auto brush = CreateSolidBrush(color)) { FillRect(dc, &rect, brush); DeleteObject(brush); }
    };
    const auto draw = [&](std::wstring_view text, RECT rect, UINT flags) {
        DrawTextW(dc, text.data(), static_cast<int>(text.size()), &rect,
            DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | flags);
    };
    fill(bounds, background);
    auto font = CreateFontW(-MulDiv(14, static_cast<int>(scheme_picker_dpi_), 96), 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    const auto old_font = font ? SelectObject(dc, font) : nullptr;
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, foreground);
    const int pad = scheme_picker_padding_;
    draw(scene_notice ? L"游戏场景" : L"切换输入方案",
         {2 * pad, 0, bounds.right - pad, scheme_picker_header_}, DT_END_ELLIPSIS);
    if (scene_notice) {
        auto y = scheme_picker_header_;
        for (const auto& row : game_scene_rows) {
            const bool active = row.input == game_scene_notice_input_;
            if (active) fill({pad, y, bounds.right - pad, y + scheme_picker_row_ - 1}, highlight);
            SetTextColor(dc, high && active ? GetSysColor(COLOR_HIGHLIGHTTEXT) : foreground);
            draw(row.label, {2 * pad, y, bounds.right - 5 * pad, y + scheme_picker_row_}, DT_END_ELLIPSIS);
            if (active) draw(L"✓", {bounds.right - 5 * pad, y, bounds.right - 2 * pad, y + scheme_picker_row_}, DT_RIGHT);
            y += scheme_picker_row_;
        }
    }
    for (int row = 0; !scene_notice && row < scheme_picker_visible_; ++row) {
        const auto index = scheme_picker_first_ + row;
        if (index >= scheme_picker_choices_.size()) break;
        const auto& item = scheme_picker_choices_[index];
        const auto y = scheme_picker_header_ + row * scheme_picker_row_;
        const bool selected = scheme_picker_.selection() == index;
        if (selected) fill({pad, y, bounds.right - pad, y + scheme_picker_row_ - 1}, highlight);
        const auto ink = high && selected ? GetSysColor(COLOR_HIGHLIGHTTEXT) : foreground;
        SetTextColor(dc, ink);
        const int side = MulDiv(16, static_cast<int>(scheme_picker_dpi_), 96), left = pad * 2;
        const int top = y + (scheme_picker_row_ - side) / 2;
        if (item.icon) {
            for (int yy = 0; yy < 16; ++yy)
                for (int xx = 0; xx < 16; ++xx)
                    if ((*item.icon)[yy] & (0x8000U >> xx)) {
                        SetDCBrushColor(dc, ink);
                        RECT pixel{left + xx * side / 16, top + yy * side / 16,
                            left + (xx + 1) * side / 16, top + (yy + 1) * side / 16};
                        FillRect(dc, &pixel, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
                    }
        } else draw(builtin_scheme_glyph(item.id), {left, y, left + side, y + scheme_picker_row_}, DT_CENTER);
        const auto right = bounds.right - 3 * pad - side;
        draw(item.label, {left + side + pad, y, right, y + scheme_picker_row_}, DT_END_ELLIPSIS);
        if (item.id == shortcut_config_.input_scheme) draw(L"✓", {right, y, bounds.right - 2 * pad, y + scheme_picker_row_}, DT_RIGHT);
    }
    if (old_font) SelectObject(dc, old_font);
    if (font) DeleteObject(font);
    if (bitmap) {
        BitBlt(target, 0, 0, bounds.right, bounds.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(memory, previous); DeleteObject(bitmap);
    }
    if (memory) DeleteDC(memory);
}

void TextService::activate_input_scheme(std::string target) {
    clear_candidate_undo();
    if (is_agent_mode()) cancel_agent_session();
    clear_composition();
    recent_language_context_.clear();
    recent_language_input_.clear();
    if (shortcut_config_initialized_) {
        auto order = std::move(shortcut_config_.input_scheme_order);
        shortcut_config_ = shortcut_config_store_.snapshot();
        shortcut_config_.input_scheme_order = std::move(order);
    }
    shortcut_config_.input_scheme = std::move(target);
    if (shortcut_config_.input_scheme != "english") last_composing_scheme_ = shortcut_config_.input_scheme;
    chinese_mode_ = shortcut_config_.input_scheme != "english";
    apply_plugin_scheme_shortcuts(true);
    if (shortcut_config_.input_scheme != "full_pinyin") correction_enabled_ = true;
    update_language_bar();
}

void TextService::apply_plugin_scheme_shortcuts(bool force) {
    scheme_shortcuts_scoped_ = false;
    if (!plugin_scheme_selected()) {
        scheme_word_typing_ = false;
        scheme_presentation_.reset();
        scheme_plugin_label_.clear();
        scheme_plugin_icon_.reset();
        return;
    }
    const auto now = GetTickCount64();
    const auto& id = shortcut_config_.input_scheme;
    if (force || id != scheme_shortcut_identity_ || now >= next_scheme_shortcut_read_) {
        scheme_shortcut_identity_ = id;
        next_scheme_shortcut_read_ = now + 1000;
        scheme_word_typing_ = false;
        const auto previous_presentation = scheme_presentation_;
        scheme_presentation_.reset();
        scheme_plugin_label_.clear();
        const auto old_icon = std::exchange(scheme_plugin_icon_, {});
        scheme_shortcut_defaults_.clear(); scheme_shortcut_overrides_.clear();
        const auto read = [](const std::filesystem::path& path) {
            for (auto cursor = path; !cursor.empty(); cursor = cursor.parent_path()) {
                const auto attributes = GetFileAttributesW(cursor.c_str());
                if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return std::string{};
                if (cursor == cursor.parent_path()) break;
            }
            std::ifstream file(path, std::ios::binary);
            char bytes[4097]{}; file.read(bytes, sizeof(bytes));
            if (file.gcount() > 4096 || file.bad()) return std::string{};
            return std::string(bytes, static_cast<std::size_t>(file.gcount()));
        };
        const auto data = config::local_data_root();
        if (!data.empty()) {
            const auto root = data / L"plugins";
            const auto slash = id.find('/');
            const auto owner = id.substr(7, slash - 7), local = id.substr(slash + 1);
            const auto active = usable_scheme_plugin(id);
            if (active.ok) {
                    scheme_plugin_label_ = active.manifest.name;
                    const auto scheme_assets = active.installed_path / L"input-schemes" / local;
                    scheme_presentation_ = config::parse_scheme_presentation(read(scheme_assets / L"presentation.conf"));
                    if (scheme_presentation_) {
                        const auto custom = config::parse_scheme_presentation(
                            read(root / L"data" / owner / L"input-schemes" / local / L"presentation.conf"));
                        if (custom) scheme_presentation_ = custom;
                    }
                    scheme_shortcut_defaults_ = read(scheme_assets / L"shortcuts.conf");
                    scheme_plugin_icon_ = plugin::read_input_scheme_icon(active.installed_path, local);
                    const auto typing = read(scheme_assets / L"typing.conf");
                    scheme_word_typing_ = typing == "OWO_SCHEME_WORD_TYPING_V1\n" ||
                        typing == "OWO_SCHEME_WORD_TYPING_V1\r\n";
                    if (!scheme_shortcut_defaults_.empty()) scheme_shortcut_overrides_ = read(root / L"data" / owner / L"input-schemes" / local / L"shortcuts.conf");
            }
        }
        if (old_icon != scheme_plugin_icon_) update_language_bar();
        if (!force && has_composition() && previous_presentation != scheme_presentation_) {
            scheme_presentation_ = previous_presentation; // apply settings at the next token boundary
            next_scheme_shortcut_read_ = 0;
        }
    }
    if (scheme_presentation_) {
        shortcut_config_.candidate_page_size = scheme_presentation_->page_size;
        shortcut_config_.candidate_wrap_length = scheme_presentation_->wrap_length;
    }
    if (const auto defaults = config::parse_scheme_shortcuts(scheme_shortcut_defaults_)) {
        const auto overrides = config::parse_scheme_shortcuts(scheme_shortcut_overrides_);
        scheme_shortcuts_scoped_ = (overrides && config::apply_scheme_shortcuts(shortcut_config_, *defaults, *overrides)) ||
            config::apply_scheme_shortcuts(shortcut_config_, *defaults, {});
    }
    if (!scheme_shortcuts_scoped_ && !scheme_shortcut_defaults_.empty())
        scheme_shortcuts_scoped_ = config::apply_scheme_shortcuts(shortcut_config_, {}, {});
}

HRESULT TextService::toggle_language_mode_from_window() {
    if (game_operation() || game_gesture_key_) return S_OK;
    if (thread_manager_ == nullptr) return E_UNEXPECTED;
    ITfDocumentMgr* document_manager = nullptr;
    HRESULT result = thread_manager_->GetFocus(&document_manager);
    if (FAILED(result) || document_manager == nullptr)
        return FAILED(result) ? result : E_FAIL;
    ITfContext* context = nullptr;
    result = document_manager->GetTop(&context);
    document_manager->Release();
    if (FAILED(result) || context == nullptr) return FAILED(result) ? result : E_FAIL;
    result = toggle_language_mode(context);
    context->Release();
    return result;
}

HRESULT TextService::apply_language_mode(const bool chinese, ITfContext* context) {
    if (chinese) {
        // Windows' open/close compatibility compartment is not the scheme
        // selector. Reopening restores the last still-enabled composing scheme.
        const auto& order = shortcut_config_.input_scheme_order;
        if (!last_composing_scheme_.empty() && std::ranges::find(order, last_composing_scheme_) != order.end() &&
            (!config::is_plugin_input_scheme(last_composing_scheme_) || usable_scheme_plugin(last_composing_scheme_).ok))
            return switch_input_scheme(last_composing_scheme_, context);
    }
    return switch_input_scheme(chinese ? next_input_scheme({}, true) : "english", context);
}

HRESULT TextService::switch_input_scheme(std::string target, ITfContext* context) {
    if (target == shortcut_config_.input_scheme || plugin_input_committing_ || plugin_replay_context_) return S_OK;
    if (selection_assistant_.active()) clear_composition();
    if (plugin_scheme_selected() && has_composition()) {
        commit_plugin_text(input_buffer_, false, std::move(target)); return S_OK;
    }
    if (is_agent_mode()) {
        const bool commit_marker = input_buffer_ == L"v" &&
                                   staged_candidates_.empty() &&
                                   !agent_request_submitted_;
        cancel_agent_session();
        if (commit_marker) {
            if (context == nullptr) return E_UNEXPECTED;
            const HRESULT committed = commit_text(context, L"v");
            if (FAILED(committed)) return committed;
        }
        clear_composition();
        rotate_agent_context();
    }
    if (has_composition()) {
        if (context == nullptr) return E_UNEXPECTED;
        const HRESULT committed = staged_candidates_.empty()
            ? commit_raw_input(context) : commit_pending_composition(context);
        if (FAILED(committed)) return committed;
    }
    activate_input_scheme(std::move(target));
    return S_OK;
}

HRESULT TextService::commit_candidate_from_window(const std::size_t index) {
    if (thread_manager_ == nullptr || index >= candidates_.size()) return E_INVALIDARG;
    ITfDocumentMgr* document_manager = nullptr;
    HRESULT result = thread_manager_->GetFocus(&document_manager);
    if (FAILED(result) || document_manager == nullptr)
        return FAILED(result) ? result : E_FAIL;
    ITfContext* context = nullptr;
    result = document_manager->GetTop(&context);
    document_manager->Release();
    if (FAILED(result) || context == nullptr) return FAILED(result) ? result : E_FAIL;
    result = commit_candidate(context, index);
    context->Release();
    return result;
}

namespace {
std::wstring scheme_key_text(WPARAM key, LPARAM flags) {
    if (command_modifier_down()) return {};
    BYTE state[256]{};
    if (!GetKeyboardState(state)) return {};
    wchar_t text[8]{};
    // Flag 4 avoids modifying the keyboard dead-key state while probing keys.
    const auto count = ToUnicodeEx(static_cast<UINT>(key),
        static_cast<UINT>((flags >> 16) & 0xff), state, text, 8, 4, GetKeyboardLayout(0));
    if (count <= 0 || count > 8 || text[0] < L' ') return {};
    return std::wstring(text, static_cast<std::size_t>(count));
}
bool word_typing_letter(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}
bool word_typing_token_key(std::wstring_view text) {
    return text.size() == 1 && (word_typing_letter(text.front()) || text.front() == L'\'' || text.front() == L'-');
}
bool same_context(ITfContext* a, ITfContext* b) {
    if (!a || !b) return false;
    IUnknown *left = nullptr, *right = nullptr;
    (void)a->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&left));
    (void)b->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&right));
    const bool same = left && right && left == right;
    if (left) left->Release(); if (right) right->Release();
    return same;
}
bool scheme_selection_matches(ITfContext* context, TfEditCookie cookie, ITfRange* expected) {
    if (!expected) return true;
    TF_SELECTION selection{}; ULONG count{}; LONG start{}, end{};
    const auto read = context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &count);
    const bool same = SUCCEEDED(read) && count == 1 && selection.range &&
        SUCCEEDED(selection.range->CompareStart(cookie, expected, TF_ANCHOR_START, &start)) &&
        SUCCEEDED(selection.range->CompareEnd(cookie, expected, TF_ANCHOR_END, &end)) && !start && !end;
    if (selection.range) selection.range->Release();
    return same;
}
}

bool TextService::plugin_scheme_selected() const noexcept {
    return config::is_plugin_input_scheme(shortcut_config_.input_scheme);
}

void TextService::prefetch_focused_edit_metadata() {
    if (!context_verifier_ || !foreground_focus_ || !thread_manager_ || game_operation()) return;
    // Do not ask a text store for a lock or call its accessibility provider
    // from a focus callback. Verify native focus and let the bounded worker
    // fetch metadata as soon as this thread returns to the host.
    GUITHREADINFO info{sizeof(info)};
    const auto thread = GetCurrentThreadId();
    const auto foreground = edit_foreground_window();
    DWORD pid{};
    if (!foreground || !GetGUIThreadInfo(thread, &info) || !info.hwndFocus ||
        GetWindowThreadProcessId(info.hwndFocus, &pid) != thread || pid != GetCurrentProcessId() ||
        GetAncestor(info.hwndFocus, GA_ROOT) != foreground ||
        !IsWindowEnabled(info.hwndFocus) || !IsWindowEnabled(foreground)) return;
    if (compatibility::inspect_native_edit(info.hwndFocus, info.hwndFocus, pid, thread).decision !=
        compatibility::Decision::unknown) return;
    Microsoft::WRL::ComPtr<ITfDocumentMgr> document;
    Microsoft::WRL::ComPtr<ITfContext> context;
    if (FAILED(thread_manager_->GetFocus(&document)) || !document ||
        FAILED(document->GetTop(&context)) || !context) return;
    context_verifier_->prefetch(info.hwndFocus, pid, thread);
}

void TextService::queue_focused_edit_prefetch() {
    if (!context_verifier_ || !foreground_focus_) return;
    prefetch_focused_edit_metadata();
    // A framework can report its TSF focus before the native child HWND
    // switches. Recheck on the next message turn, coalescing focus callbacks.
    if (message_window_ && !focused_edit_prefetch_queued_)
        focused_edit_prefetch_queued_ = PostMessageW(message_window_, kFocusedEditPrefetch, 0, 0) != FALSE;
}

bool TextService::plugin_context_is_current(ITfContext* context) const {
    if (!foreground_focus_ || !thread_manager_ || !context) return false;
    ITfDocumentMgr* document = nullptr; ITfContext* top = nullptr;
    if (SUCCEEDED(thread_manager_->GetFocus(&document)) && document) {
        (void)document->GetTop(&top); document->Release();
    }
    const bool same = same_context(context, top);
    if (top) top->Release();
    return same;
}

bool TextService::scheme_selection_allowed(ITfContext* context, TfEditCookie cookie) const {
    if (plugin_scheme_selected() && inline_preedit_ && inline_preedit_->owns_range(context))
        return inline_preedit_->allows_selection(context, cookie);
    return scheme_selection_matches(context, cookie, plugin_input_selection_);
}

bool TextService::plugin_context_allowed(ITfContext* context, bool* pending, bool ordinary,
                                         std::optional<bool>* previous_number) {
    if(pending)*pending=false;
    if (!plugin_context_is_current(context)) { activation_trace("CONTEXT_NOT_CURRENT", E_ACCESSDENIED, context); return false; }
    const auto allowed = [&](const InputContextResolution& resolution) {
        if (pending) *pending = resolution.pending_verification;
        return ordinary ? resolution.ordinary_input : resolution.safety == InputMethodContextSafety::allowed;
    };
    const auto check = [&](TfEditCookie cookie) {
        const HWND surface = ordinary ? game_typing_surface() : nullptr;
        if (game_typing_only_ && (!ordinary || !surface)) return false;
        const auto resolution = resolve_input_context(context, cookie, surface);
        const bool safe = allowed(resolution) && scheme_selection_allowed(context, cookie);
        if (!safe && ordinary && game_input_scene_ && resolution.safety == InputMethodContextSafety::unknown) {
            const unsigned reason = surface ? 2U : 1U;
            if (!(game_chat_reported_ & reason)) {
                game_chat_reported_ |= reason;
                activation_trace(surface ? "GAME_CHAT_CARET_UNVERIFIED" : "GAME_CHAT_NO_ACTIVE_TEXT_SURFACE");
            }
        }
        if (safe && resolution.game_typing_only && !game_typing_only_) {
            game_typing_only_ = true;
            recent_language_context_.clear();
            recent_language_input_.clear();
            recent_agent_context_.clear();
            clear_candidate_undo();
            reset_learning_chain();
            activation_trace("GAME_CHAT_LOCAL_TYPING");
        }
        if (safe && previous_number && !game_typing_only_) *previous_number = preceding_numeric_symbol(context, cookie, resolution.safety);
        return safe;
    };
    if (plugin_read_context_ == context) return check(plugin_read_cookie_);
    bool safe = false;
    auto* edit = new (std::nothrow) SchemeEditSession(context, [&](TfEditCookie cookie) {
        safe = check(cookie);
        return S_OK;
    });
    if (!edit) return false;
    HRESULT result = E_FAIL;
    const auto request = context->RequestEditSession(client_id_, edit, TF_ES_SYNC | TF_ES_READ, &result);
    edit->Release();
    activation_trace("CONTEXT_EDIT_REQUEST", request, context);
    activation_trace("CONTEXT_EDIT_RESULT", result, context);
    activation_trace(safe ? "CONTEXT_ALLOWED" : "CONTEXT_DENIED", S_OK, context);
    return SUCCEEDED(request) && SUCCEEDED(result) && safe;
}

bool TextService::plugin_should_eat_key(ITfContext* context, WPARAM key, LPARAM flags) {
    if (plugin_input_context_ && !same_context(context, plugin_input_context_)) clear_composition();
    if (shortcut_config_.language_shortcut_enabled &&
        shortcut_matches(shortcut_config_.language_shortcuts, key)) return true;
    if (!chinese_mode_) { activation_trace("ENGLISH_MODE", S_OK, context); return false; }
    if (scheme_word_idle_deadline_ && GetTickCount64() >= scheme_word_idle_deadline_) clear_composition();
    bool context_allowed = plugin_context_allowed(context);
    if (!context_allowed && scheme_word_idle_deadline_) {
        // A caret move retires the idle session. Recheck from scratch before sending new input.
        clear_composition();
        context_allowed = plugin_context_allowed(context);
    }
    if (!context_allowed) return false;
    if (has_composition()) {
        if (!scheme_shortcuts_scoped_ && (key == VK_PRIOR || key == VK_NEXT || key == VK_RETURN)) return !command_modifier_down();
        if (key == VK_ESCAPE || key == VK_BACK || key == VK_DELETE || key == VK_SPACE)
            return !command_modifier_down();
        if (shortcut_config_.raw_input_shortcut_enabled && shortcut_matches(shortcut_config_.raw_input_shortcuts, key)) return true;
        if (shortcut_config_.cursor_left_shortcut_enabled && shortcut_matches(shortcut_config_.cursor_left_shortcuts, key)) return true;
        if (shortcut_config_.cursor_right_shortcut_enabled && shortcut_matches(shortcut_config_.cursor_right_shortcuts, key)) return true;
        if (shortcut_config_.previous_page_shortcut_enabled && shortcut_matches(shortcut_config_.previous_page_shortcuts, key)) return true;
        if (shortcut_config_.next_page_shortcut_enabled && shortcut_matches(shortcut_config_.next_page_shortcuts, key)) return true;
        if (shortcut_config_.expanded_previous_page_shortcut_enabled && shortcut_matches(shortcut_config_.expanded_previous_page_shortcuts, key)) return true;
        if (shortcut_config_.expanded_next_page_shortcut_enabled && shortcut_matches(shortcut_config_.expanded_next_page_shortcuts, key)) return true;
        if (candidate_number_slot(key)) return true;
    }
    const auto text = scheme_key_text(key, flags);
    if (text.empty()) return false;
    if (plugin_input_committing_ || (scheme_word_typing_ && plugin_commit_future_.valid())) return true;
    if (scheme_word_typing_) {
        if (!has_composition()) return text.size() == 1 && word_typing_letter(text.front());
        // Printable delimiters and a key beyond the word limit must follow the buffered text.
        return true;
    }
    if (!plugin_input_descriptor_) return key != VK_SPACE; // open asynchronously; preserve raw text if rejected
    auto probe = plugin_input_document_.composition();
    return probe.insert(utf8_from_wide(text));
}

void TextService::reset_plugin_input() {
    scheme_word_idle_deadline_ = 0;
    plugin_input_document_.invalidate();
    if(plugin_commit_future_.valid() && plugin_input_client_)
        retire_commit_feedback(std::move(plugin_input_client_),std::move(plugin_commit_future_));
    if (plugin_input_client_) (void)plugin_input_client_->close();
    plugin_input_future_ = {};
    plugin_commit_future_ = {};plugin_commit_request_.reset();
    plugin_pending_selection_.reset();
    plugin_input_descriptor_.reset(); plugin_input_session_.clear();
    plugin_input_opening_ = plugin_input_committing_ = false;
    plugin_deferred_keys_.clear();
    release_interface(plugin_input_context_);
    release_interface(plugin_input_selection_);
    release_interface(plugin_replay_context_);
    release_interface(plugin_replay_selection_);
    plugin_input_needs_compose_ = false;
    plugin_switch_after_commit_.clear();
    if (message_window_) KillTimer(message_window_, kPluginInputTimer);
}

HRESULT TextService::handle_plugin_key(ITfContext* context, WPARAM key, LPARAM flags, BOOL* eaten) {
    if (plugin_replay_context_) finish_plugin_input_on_ui();
    *eaten = plugin_should_eat_key(context, key, flags) ? TRUE : FALSE;
    if (!*eaten) return S_OK;
    if(plugin_commit_future_.valid() && plugin_context_allowed(context)) {
        PluginDeferredKey deferred{key,flags,{}};
        if(GetKeyboardState(deferred.state))plugin_deferred_keys_.push_back(deferred);else *eaten=FALSE;
        return S_OK;
    }
    if (shortcut_config_.language_shortcut_enabled && shortcut_matches(shortcut_config_.language_shortcuts, key))
        return toggle_language_mode(context);
    if (!plugin_context_allowed(context)) { *eaten = FALSE; return S_OK; }
    scheme_word_idle_deadline_ = 0;
    if (plugin_input_context_ && !same_context(context, plugin_input_context_)) clear_composition();
    if (!plugin_input_context_) {
        plugin_input_context_ = context; context->AddRef();
        auto* capture = new (std::nothrow) SchemeEditSession(context, [&](TfEditCookie cookie) {
            TF_SELECTION selection{}; ULONG count{};
            if (SUCCEEDED(context->GetSelection(cookie, TF_DEFAULT_SELECTION, 1, &selection, &count)) && count == 1)
                plugin_input_selection_ = selection.range;
            else if (selection.range) selection.range->Release();
            return plugin_input_selection_ ? S_OK : E_FAIL;
        });
        HRESULT captured = E_FAIL;
        const auto request = capture ? context->RequestEditSession(client_id_, capture, TF_ES_SYNC | TF_ES_READ, &captured) : E_FAIL;
        if (capture) capture->Release();
        if (FAILED(request) || FAILED(captured)) { reset_plugin_input(); *eaten = FALSE; return S_OK; }
    }
    update_candidate_anchor(context);
    if (key == VK_ESCAPE) { clear_composition(); return S_OK; }
    if (plugin_input_committing_) {
        PluginDeferredKey deferred{key, flags, {}};
        if (GetKeyboardState(deferred.state)) plugin_deferred_keys_.push_back(deferred);
        else *eaten = FALSE;
        return S_OK;
    }
    if (has_composition() && shortcut_config_.expanded_previous_page_shortcut_enabled &&
        shortcut_matches(shortcut_config_.expanded_previous_page_shortcuts, key)) {
        move_expanded_page(-1); return S_OK;
    }
    if (has_composition() && shortcut_config_.expanded_next_page_shortcut_enabled &&
        shortcut_matches(shortcut_config_.expanded_next_page_shortcuts, key)) {
        move_expanded_page(1); return S_OK;
    }
    if ((!scheme_shortcuts_scoped_ && key == VK_RETURN) || (shortcut_config_.raw_input_shortcut_enabled &&
        shortcut_matches(shortcut_config_.raw_input_shortcuts, key))) {
        commit_plugin_text(input_buffer_, false); return S_OK;
    }
    if (key == VK_SPACE) {
        if (scheme_word_typing_) { commit_plugin_text(input_buffer_ + L' ', false); return S_OK; }
        const auto index = candidate_shortcut_index(0);
        if (index || candidate_request_pending_) select_plugin_candidate(index.value_or(
            expanded_pages_.selected * candidate_page_width()), true, 0);
        return S_OK;
    }
    if (const auto slot = candidate_number_slot(key); has_composition() && slot) {
        const auto index = candidate_shortcut_index(*slot);
        if (index || (candidate_request_pending_ && *slot < candidate_page_size_))
            select_plugin_candidate(index.value_or(candidates_expanded_
                ? expanded_pages_.selected * candidate_page_width() + *slot : *slot), true, *slot);
        return S_OK;
    }
    if (has_composition() && shortcut_config_.previous_page_shortcut_enabled && shortcut_matches(shortcut_config_.previous_page_shortcuts, key)) {
        if (candidates_expanded_) move_expanded_page(-1); else change_plugin_page(-1);
        return S_OK;
    }
    if (has_composition() && shortcut_config_.next_page_shortcut_enabled && shortcut_matches(shortcut_config_.next_page_shortcuts, key)) {
        if (candidates_expanded_) move_expanded_page(1); else change_plugin_page(1);
        return S_OK;
    }
    if (!scheme_shortcuts_scoped_ && (key == VK_PRIOR || key == VK_NEXT)) { change_plugin_page(key == VK_PRIOR ? -1 : 1); return S_OK; }
    if (scheme_word_typing_ && has_composition()) {
        const auto text = scheme_key_text(key, flags);
        if (!text.empty() && (!word_typing_token_key(text) ||
            input_buffer_.size() >= (plugin_input_descriptor_ ? plugin_input_descriptor_->max_input_bytes : 64) ||
            (plugin_input_descriptor_ && plugin_input_descriptor_->alphabet.find(text.front()) == std::u32string::npos))) {
            commit_plugin_text(input_buffer_ + text, false); return S_OK;
        }
    }
    if (!plugin_input_descriptor_) {
        // The descriptor is not known until open completes. Raw encoding never disappears on open failure.
        plugin_pending_selection_.reset();
        input_cursor_ = std::min(input_cursor_, input_buffer_.size());
        if (key == VK_BACK) {
            if (input_cursor_) {
                auto begin = input_cursor_ - 1;
                if (begin && input_buffer_[begin] >= 0xdc00 && input_buffer_[begin] <= 0xdfff &&
                    input_buffer_[begin - 1] >= 0xd800 && input_buffer_[begin - 1] <= 0xdbff) --begin;
                input_buffer_.erase(begin, input_cursor_ - begin); input_cursor_ = begin;
            }
        } else if (key == VK_DELETE) {
            if (input_cursor_ < input_buffer_.size()) {
                auto size = std::size_t{1};
                if (input_buffer_[input_cursor_] >= 0xd800 && input_buffer_[input_cursor_] <= 0xdbff &&
                    input_cursor_ + 1 < input_buffer_.size()) size = 2;
                input_buffer_.erase(input_cursor_, size);
            }
        } else {
            const auto text = scheme_key_text(key, flags);
            if (utf8_from_wide(input_buffer_).size() + utf8_from_wide(text).size() <= 16384) {
                input_buffer_.insert(input_cursor_, text); input_cursor_ += text.size();
            }
        }
        if (input_buffer_.empty()) { clear_composition(); return S_OK; }
        if (!plugin_input_opening_) {
            if (!plugin_input_client_) plugin_input_client_ = std::make_unique<ipc::InputMethodAsyncClient>();
            (void)plugin_input_document_.enter(++context_generation_);
            const auto id = shortcut_config_.input_scheme.substr(7);
            plugin_input_session_ = new_agent_session_id();
            plugin_input_future_ = plugin_input_client_->open(context_generation_,
                id.substr(0, id.find('/')), id, plugin_input_session_, false);
            plugin_input_opening_ = candidate_request_pending_ = true;
            candidate_request_failed_ = false; candidate_failure_detail_.clear();
            SetTimer(message_window_, kPluginInputTimer, 16, nullptr);
        }
        segmented_input_.clear(); update_candidate_window(); return S_OK;
    }
    auto& composition = plugin_input_document_.composition();
    bool changed = false;
    if (key == VK_BACK) changed = composition.backspace();
    else if (key == VK_DELETE) changed = composition.erase_forward();
    else if (shortcut_config_.cursor_left_shortcut_enabled && shortcut_matches(shortcut_config_.cursor_left_shortcuts, key))
        changed = composition.move_caret(-1);
    else if (shortcut_config_.cursor_right_shortcut_enabled && shortcut_matches(shortcut_config_.cursor_right_shortcuts, key))
        changed = composition.move_caret(1);
    else changed = composition.insert(utf8_from_wide(scheme_key_text(key, flags)));
    if (changed) {
        plugin_pending_selection_.reset();
        if (composition.input().empty()) { clear_composition(); return S_OK; }
        candidate_page_ = 0; queue_plugin_compose();
    }
    return S_OK;
}

void TextService::sync_plugin_display() {
    const auto& composition = plugin_input_document_.composition();
    if (plugin_input_descriptor_) {
        input_buffer_ = wide_from_utf8(composition.input()); input_cursor_ = composition.caret_utf16();
    }
    // Display raw source for caret fidelity until the provider supports an explicit preview mapping.
    segmented_input_.clear(); candidate_groups_.clear(); candidate_consumed_.clear();
    candidate_page_size_ = plugin_input_descriptor_ ? std::min<std::size_t>(
        shortcut_config_.candidate_page_size, plugin_input_descriptor_->max_candidates)
        : shortcut_config_.candidate_page_size;
    const auto& display = composition.display();
    if (display) {
        candidates_.clear();
        for (const auto& candidate : display->candidates) candidates_.push_back(wide_from_utf8(candidate.text));
        has_more_candidates_ = display->has_more;
    }
    if (candidates_expanded_ && !candidate_request_pending_)
        expanded_pages_.ensure_visible(candidates_.size(), candidate_page_width(), kExpandedVisibleRows);
    update_candidate_window();
}

std::size_t TextService::plugin_expanded_block_rows() const noexcept {
    const auto maximum = plugin_input_descriptor_ ? plugin_input_descriptor_->max_candidates : 256;
    const auto size = std::min<std::size_t>(maximum, std::max<std::size_t>(1, shortcut_config_.candidate_page_size));
    return ExpandedCandidatePages::block_size(maximum, size) / size;
}

void TextService::queue_plugin_compose() {
    if(plugin_commit_future_.valid()){plugin_input_needs_compose_=true;return;}
    if (!plugin_input_descriptor_ || plugin_input_committing_ || !plugin_input_client_)return;
    if(plugin_read_context_!=plugin_input_context_){
        plugin_input_needs_compose_=true;
        input_buffer_=wide_from_utf8(plugin_input_document_.composition().input());
        input_cursor_=plugin_input_document_.composition().caret_utf16();
        candidate_request_pending_=true;
        SetTimer(message_window_,kPluginInputTimer,16,nullptr);poll_plugin_input();return;
    }
    if(!plugin_context_allowed(plugin_input_context_))return;
    auto request = plugin_input_document_.composition().compose_request(++plugin_input_request_id_,
        static_cast<std::size_t>(candidate_page_), candidates_expanded_
            ? ExpandedCandidatePages::block_size(plugin_input_descriptor_->max_candidates,
                                                  shortcut_config_.candidate_page_size) : std::min<std::size_t>(
                plugin_input_descriptor_->max_candidates, shortcut_config_.candidate_page_size));
    if (!request) return;
    plugin_input_future_ = plugin_input_client_->submit(plugin_input_document_.generation(), std::move(*request), false);
    candidate_request_pending_ = true; candidate_request_failed_ = false; candidate_failure_detail_.clear();
    SetTimer(message_window_, kPluginInputTimer, 16, nullptr);
    sync_plugin_display();
}

void TextService::select_plugin_candidate(std::size_t index, bool defer,
                                        std::optional<std::size_t> shortcut_slot) {
    auto& composition = plugin_input_document_.composition();
    if(!plugin_input_committing_ && !candidate_request_pending_ && composition.selectable() &&
       plugin_read_context_!=plugin_input_context_){
        plugin_pending_selection_=PluginPendingSelection{index,input_buffer_,plugin_input_document_.generation(),candidate_page_,
            candidates_expanded_,expanded_pages_.selected,shortcut_slot};
        SetTimer(message_window_,kPluginInputTimer,16,nullptr);poll_plugin_input();return;
    }
    if (defer && candidate_request_pending_ && !plugin_input_committing_) {
        plugin_pending_selection_ = PluginPendingSelection{index, input_buffer_, plugin_input_document_.generation(), candidate_page_,
            candidates_expanded_, expanded_pages_.selected, shortcut_slot};
        return;
    }
    if (plugin_input_committing_ || !composition.selectable() || !composition.display() ||
        index >= composition.display()->candidates.size() || !plugin_context_allowed(plugin_input_context_)) return;
    auto request = composition.select_request(++plugin_input_request_id_, composition.display()->candidates[index].id);
    if (!request) return;
    plugin_commit_request_=*request;
    plugin_input_future_ = plugin_input_client_->submit(plugin_input_document_.generation(), std::move(*request), false);
    candidate_request_pending_ = true;
    SetTimer(message_window_, kPluginInputTimer, 16, nullptr);
    update_candidate_window();
}

void TextService::change_plugin_page(int direction) {
    if (plugin_input_committing_ || candidate_request_pending_ || !plugin_input_descriptor_) return;
    if (direction > 0 && has_more_candidates_) ++candidate_page_;
    else if (direction < 0 && candidate_page_) --candidate_page_;
    else return;
    expanded_pages_.reset();
    queue_plugin_compose();
}

void TextService::poll_plugin_input() {
    if(plugin_input_committing_ && GetTickCount64()>=plugin_commit_deadline_){poll_plugin_input_locked();return;}
    if(plugin_read_pending_)return;
    auto* context=plugin_input_context_;
    if(!context || !plugin_scheme_selected() || !plugin_context_is_current(context)){clear_composition();return;}
    if (scheme_word_idle_deadline_) {
        if (GetTickCount64() >= scheme_word_idle_deadline_) clear_composition();
        return;
    }
    const auto generation=context_generation_;
    plugin_read_pending_=true;
    auto* edit=new(std::nothrow) SchemeEditSession(context,[this,context,generation](TfEditCookie cookie){
        if(context_generation_!=generation || !plugin_context_is_current(context))return E_ABORT;
        struct LockScope {TextService* service;~LockScope(){service->plugin_read_context_=nullptr;}} scope{this};
        plugin_read_context_=context;plugin_read_cookie_=cookie;
        poll_plugin_input_locked();return S_OK;
    },static_cast<ITfTextInputProcessorEx*>(this),[this]{plugin_read_pending_=false;});
    if(!edit){plugin_read_pending_=false;return;}
    HRESULT result=E_FAIL;
    const auto request=context->RequestEditSession(client_id_,edit,TF_ES_ASYNC|TF_ES_READ,&result);
    activation_trace("CONTEXT_ASYNC_READ_REQUEST",request,context);
    activation_trace("CONTEXT_ASYNC_READ_RESULT",result,context);
    edit->Release();
}

void TextService::poll_plugin_input_locked() {
    if (!plugin_input_context_) return; // ignore a retired WM_TIMER after the final commit
    if (!plugin_scheme_selected() || !plugin_context_is_current(plugin_input_context_)) { clear_composition(); return; }
    if (plugin_input_committing_) {
        if (GetTickCount64() >= plugin_commit_deadline_) {
            // Invalidate the queued edit before allowing another one; late callbacks cannot write.
            plugin_input_document_.invalidate(); plugin_input_descriptor_.reset();
            plugin_input_committing_ = false; plugin_input_opening_ = false;
            if (plugin_input_client_) (void)plugin_input_client_->close();
            candidate_request_pending_ = false; candidate_request_failed_ = true;
            candidate_failure_detail_ = L"上屏请求超时；原编码已保留";
            release_interface(plugin_replay_context_);
            plugin_replay_context_ = plugin_input_context_; plugin_replay_context_->AddRef();
            release_interface(plugin_replay_selection_);
            plugin_replay_selection_ = plugin_input_selection_;
            if (plugin_replay_selection_) plugin_replay_selection_->AddRef();
            plugin_replay_generation_ = context_generation_;
            PostMessageW(message_window_, kPluginCommitReady, 0, 0);
            update_candidate_window();
        }
        return;
    }
    bool verification_pending{};
    if (!plugin_context_allowed(plugin_input_context_,&verification_pending)) {
        if(!verification_pending)clear_composition();
        return;
    }
    if(plugin_input_needs_compose_ && !plugin_commit_future_.valid()){
        plugin_input_needs_compose_=false;queue_plugin_compose();return;
    }
    if(!plugin_input_future_.valid() && plugin_pending_selection_ && !candidate_request_pending_){
        apply_pending_plugin_selection();return;
    }
    if(plugin_commit_future_.valid()) {
        if(plugin_commit_future_.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        bool confirmed=false;
        try {auto result=plugin_commit_future_.get();confirmed=result.status && result.response && result.response->status==engine::InputMethodStatus::success;}catch(...){}
        if(!confirmed && plugin_commit_request_ && plugin_commit_retries_++<1 && plugin_input_client_) {
            auto retry=*plugin_commit_request_;retry.request_id=++plugin_input_request_id_;
            plugin_commit_future_=plugin_input_client_->submit(plugin_input_document_.generation(),std::move(retry),false);return;
        }
        if(!confirmed)OutputDebugStringW(L"OwO: input scheme commit acknowledgement failed; application text will not be replayed.\n");
        plugin_commit_request_.reset();plugin_commit_retries_=0;
        if(plugin_replay_context_)finish_plugin_input_on_ui();
        if (plugin_input_committing_) return;
        if(plugin_input_document_.composition().input().empty()&&!candidate_request_pending_){
            clear_composition((scheme_word_typing_ || scheme_presentation_) && plugin_input_descriptor_.has_value() && plugin_input_selection_);return;
        }
        if(!candidate_request_pending_)queue_plugin_compose();return;
    }
    if (!plugin_input_future_.valid() || plugin_input_future_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    ipc::InputMethodClientResult result;
    try { result = plugin_input_future_.get(); }
    catch (...) {
        plugin_input_opening_ = candidate_request_pending_ = false; candidate_request_failed_ = true;
        candidate_failure_detail_ = L"方案服务异常；编码已保留"; update_candidate_window(); return;
    }
    SetTimer(message_window_, kPluginInputTimer, 100, nullptr); // monitor focus/selection while the list is idle
    if (result.document_generation != plugin_input_document_.generation()) return;
    candidate_request_pending_ = false;
    if (!plugin_context_allowed(plugin_input_context_)) { clear_composition(); return; }
    if (!result.status) {
        plugin_input_opening_ = false; candidate_request_failed_ = true;
        candidate_failure_detail_ = L"输入方案请求失败：" + wide_from_utf8(result.status.message) +
            L"；编码已保留，可按 Enter 原样上屏";
        update_candidate_window(); return;
    }
    if (plugin_input_opening_) {
        plugin_input_opening_ = false;
        if (!plugin_input_document_.bind(result, plugin_input_session_)) return;
        plugin_input_descriptor_ = result.descriptors.front();
        auto& composition = plugin_input_document_.composition();
        if (!composition.insert(utf8_from_wide(input_buffer_))) {
            plugin_input_descriptor_.reset(); candidate_request_failed_ = true;
            candidate_failure_detail_ = L"方案不接受当前编码；可删除修改或按 Enter 原样上屏";
            update_candidate_window(); return;
        }
        (void)composition.set_caret_utf16(input_cursor_);
        queue_plugin_compose(); return;
    }
    const auto applied = plugin_input_document_.apply(result);
    if (!applied.accepted) {
        candidate_request_failed_ = true; candidate_failure_detail_ = L"方案返回无效候选；编码已保留";
        update_candidate_window(); return;
    }
    if (applied.commit) {
        if(plugin_commit_request_ && result.response && !result.response->commit_id.empty() &&
           plugin_commit_request_->request_id==result.response->request_id) {
            plugin_commit_request_->action=engine::InputMethodAction::committed;
            plugin_commit_request_->selected_candidate_id=result.response->commit_id;
        } else plugin_commit_request_.reset();
        commit_plugin_text(wide_from_utf8(applied.commit->text), true); return;
    }
    if (result.response && result.response->status != engine::InputMethodStatus::success) {
        candidate_request_failed_ = true;
        candidate_failure_detail_ = result.response->diagnostic.empty()
            ? L"输入方案暂不可用；编码已保留"
            : wide_from_utf8(result.response->diagnostic) + L"；编码已保留";
    }
    const auto requested_row = expanded_pages_.selected;
    sync_plugin_display();
    if (candidates_expanded_ && requested_row >= plugin_expanded_block_rows() && has_more_candidates_) {
        candidate_page_ += requested_row / plugin_expanded_block_rows();
        expanded_pages_.reset(requested_row % plugin_expanded_block_rows());
        if (plugin_pending_selection_) {
            auto& pending = *plugin_pending_selection_;
            pending.page = candidate_page_;
            pending.selected_page = expanded_pages_.selected;
            pending.index = expanded_pages_.selected * candidate_page_width() +
                pending.shortcut_slot.value_or(pending.index % candidate_page_width());
        }
        queue_plugin_compose(); return;
    }
    apply_pending_plugin_selection();
}

void TextService::apply_pending_plugin_selection(){
    if (auto selected = std::exchange(plugin_pending_selection_, {}); selected &&
        selected->input == input_buffer_ && selected->generation == plugin_input_document_.generation() &&
        selected->page == candidate_page_ && selected->expanded == candidates_expanded_ &&
        (!candidates_expanded_ || selected->selected_page == expanded_pages_.selected)) {
        if (selected->shortcut_slot) {
            if (const auto index = candidate_shortcut_index(*selected->shortcut_slot))
                select_plugin_candidate(*index);
        } else select_plugin_candidate(selected->index);
    }
}

void TextService::commit_plugin_text(std::wstring text, bool selected, std::string next_scheme) {
    // The asynchronous read/write callback performs the authoritative safety and
    // selection checks with its granted cookie. A second synchronous read here
    // is not supported by all TextStores (including Word).
    if (text.empty() || plugin_input_committing_ || !plugin_context_is_current(plugin_input_context_)) return;
    if (!plugin_input_document_.generation()) (void)plugin_input_document_.enter(++context_generation_);
    const auto generation = plugin_input_document_.generation();
    auto* context = plugin_input_context_;
    const bool keep_word_session = (scheme_word_typing_ || scheme_presentation_) &&
        plugin_input_descriptor_ && plugin_input_client_ && next_scheme.empty();
    if (!selected) {
        plugin_input_future_ = {};
        plugin_pending_selection_.reset();
        plugin_commit_request_.reset();
        if (plugin_input_client_ && !keep_word_session) (void)plugin_input_client_->close();
        plugin_input_opening_ = false; candidate_request_pending_ = false;
    }
    plugin_input_committing_ = true;
    plugin_commit_deadline_ = GetTickCount64() + 2000;
    const auto deadline = plugin_commit_deadline_;
    SetTimer(message_window_, kPluginInputTimer, 16, nullptr);
    auto* edit = new (std::nothrow) SchemeEditSession(context,
        [this, context, generation, deadline, selected, keep_word_session,
            next_scheme = std::move(next_scheme), text = std::move(text)](TfEditCookie cookie) {
            const bool current = plugin_context_is_current(context);
            const bool valid = input_method_write_allowed({generation, plugin_input_document_.generation(),
                deadline, plugin_commit_deadline_, GetTickCount64(), plugin_scheme_selected(),
                plugin_input_committing_, current, current && scheme_selection_allowed(context, cookie),
                current ? inspect_input_method_context(context, cookie) : InputMethodContextSafety::unknown});
            HRESULT written = E_ABORT;
            if (valid) {
                const bool inline_commit = inline_preedit_ && inline_preedit_->owns_range(context);
                auto* preview = inline_commit ? inline_preedit_->prepare_commit(context) : nullptr;
                written=commit_scheme_selection(context,cookie,text,&plugin_input_selection_,preview);
                if (inline_commit) inline_preedit_->finish_commit(SUCCEEDED(written));
            }
            if (plugin_input_document_.generation() != generation || plugin_commit_deadline_ != deadline) return written;
            auto* replay_selection = plugin_input_selection_;
            if (replay_selection) replay_selection->AddRef();
            plugin_input_committing_ = false;
            // Only the real application SetText success above may issue this acknowledgement.
            if(selected && SUCCEEDED(written) && plugin_commit_request_ && plugin_input_client_ &&
               plugin_commit_request_->action==engine::InputMethodAction::committed) {
                plugin_commit_retries_=0;auto confirmation=*plugin_commit_request_;confirmation.request_id=++plugin_input_request_id_;
                plugin_commit_future_=plugin_input_client_->submit(generation,std::move(confirmation),false);
            } else if(selected)plugin_commit_request_.reset();
            if (selected) (void)plugin_input_document_.finish_commit(generation, SUCCEEDED(written));
            auto deferred = std::move(plugin_deferred_keys_);
            if (SUCCEEDED(written)) {
                if ((!selected || plugin_input_document_.composition().input().empty()) && !plugin_commit_future_.valid())
                    clear_composition(keep_word_session && plugin_input_selection_);
                else {
                    candidate_page_ = 0; sync_plugin_display();
                    plugin_input_needs_compose_ = !keep_word_session || !plugin_input_document_.composition().input().empty();
                }
            } else {
                candidate_request_failed_ = true; candidate_failure_detail_ = L"上屏失败；编码已保留";
                update_candidate_window();
            }
            // Re-enter outside the TSF write lock; nested read sessions would otherwise drop queued keys.
            if (valid) {
                plugin_switch_after_commit_ = SUCCEEDED(written) ? next_scheme : std::string{};
                plugin_deferred_keys_ = std::move(deferred);
                release_interface(plugin_replay_context_);
                plugin_replay_context_ = context; context->AddRef();
                release_interface(plugin_replay_selection_);
                plugin_replay_selection_ = replay_selection;
                plugin_replay_generation_ = context_generation_;
                PostMessageW(message_window_, kPluginCommitReady, 0, 0);
            } else if (replay_selection) replay_selection->Release();
            return written;
        }, static_cast<ITfTextInputProcessorEx*>(this));
    HRESULT result = E_OUTOFMEMORY, request = E_OUTOFMEMORY;
    if (edit) {
        request = context->RequestEditSession(client_id_, edit, TF_ES_ASYNC | TF_ES_READWRITE, &result);
        edit->Release();
    }
    if (FAILED(request) || FAILED(result)) {
        plugin_input_committing_ = false;
        if (selected) (void)plugin_input_document_.finish_commit(generation, false);
        candidate_request_failed_ = true; candidate_failure_detail_ = L"无法申请上屏会话；编码已保留";
        update_candidate_window();
    }
}

void TextService::finish_plugin_input_on_ui() {
    if(plugin_commit_future_.valid())return;
    auto* context = std::exchange(plugin_replay_context_, nullptr);
    auto* selection = std::exchange(plugin_replay_selection_, nullptr);
    if (!context) { if (selection) selection->Release(); return; }
    bool same_selection = false;
    auto* check = new (std::nothrow) SchemeEditSession(context, [&](TfEditCookie cookie) {
        same_selection = selection && scheme_selection_matches(context, cookie, selection); return S_OK;
    });
    HRESULT checked = E_FAIL;
    const auto request = check ? context->RequestEditSession(client_id_, check, TF_ES_SYNC | TF_ES_READ, &checked) : E_FAIL;
    if (check) check->Release();
    const bool valid = plugin_replay_generation_ == context_generation_ && plugin_scheme_selected() &&
        plugin_context_is_current(context) && SUCCEEDED(request) && SUCCEEDED(checked) && same_selection;
    if (valid) {
        if (auto target = std::exchange(plugin_switch_after_commit_, {}); !target.empty()) {
            // Keys already accepted by the retiring provider are raw output,
            // never candidate selections in a different provider.
            std::wstring tail;
            BYTE current[256]{}; GetKeyboardState(current);
            for (auto& key : plugin_deferred_keys_) {
                SetKeyboardState(key.state);
                if (key.key == VK_BACK) {
                    if (!tail.empty()) {
                        const auto last = tail.back(); tail.pop_back();
                        if (last >= 0xdc00 && last <= 0xdfff && !tail.empty() &&
                            tail.back() >= 0xd800 && tail.back() <= 0xdbff) tail.pop_back();
                    }
                }
                else if (key.key == VK_RETURN) tail += L"\r\n";
                else if (key.key == VK_SPACE) tail += L' ';
                else tail += scheme_key_text(key.key, key.flags);
            }
            SetKeyboardState(current); plugin_deferred_keys_.clear();
            if (tail.empty()) {
                if (!(target == "english" && system_keyboard_closed_) &&
                    (std::ranges::find(shortcut_config_.input_scheme_order, target) == shortcut_config_.input_scheme_order.end() ||
                     (config::is_plugin_input_scheme(target) && !usable_scheme_plugin(target).ok)))
                    target = next_input_scheme(shortcut_config_.input_scheme);
                activate_input_scheme(std::move(target));
            }
            else {
                if (!plugin_input_context_) { plugin_input_context_ = context; context->AddRef(); }
                if (!plugin_input_selection_) { plugin_input_selection_ = selection; selection->AddRef(); }
                input_buffer_ = std::move(tail); input_cursor_ = input_buffer_.size();
                (void)plugin_input_document_.enter(++context_generation_);
                commit_plugin_text(input_buffer_, false, std::move(target));
            }
            if (selection) selection->Release();
            context->Release(); return;
        }
        if (std::exchange(plugin_input_needs_compose_, false)) queue_plugin_compose();
        auto deferred = std::move(plugin_deferred_keys_);
        BYTE current[256]{}; GetKeyboardState(current);
        for (auto& key : deferred) {
            if (!plugin_context_is_current(context)) break;
            SetKeyboardState(key.state); BOOL eaten{};
            (void)handle_plugin_key(context, key.key, key.flags, &eaten);
            if (!eaten) {
                const auto text = scheme_key_text(key.key, key.flags);
                if (!text.empty()) {
                    if (scheme_word_typing_ && !has_composition() &&
                        (text.size() != 1 || !word_typing_letter(text.front()))) {
                        // The physical key was already swallowed while a write was pending.
                        if (!plugin_input_context_) { plugin_input_context_ = context; context->AddRef(); }
                        if (!plugin_input_selection_ && selection) { plugin_input_selection_ = selection; selection->AddRef(); }
                        commit_plugin_text(text, false);
                        continue;
                    }
                    // A key accepted before the write may now exceed the descriptor limit. Preserve it locally.
                    input_buffer_ += text; input_cursor_ = input_buffer_.size();
                    plugin_input_document_.invalidate(); plugin_input_descriptor_.reset();
                    candidate_request_failed_ = true;
                    candidate_failure_detail_ = L"编码暂不可解析；内容已保留，可按 Enter 原样上屏";
                    update_candidate_window();
                }
            }
        }
        SetKeyboardState(current);
    } else {
        plugin_deferred_keys_.clear(); plugin_input_needs_compose_ = false;
        plugin_switch_after_commit_.clear();
    }
    if (selection) selection->Release();
    context->Release();
}

HRESULT create_text_service(REFIID iid, void** object) {
    if (object == nullptr) return E_POINTER;
    *object = nullptr;
    auto* service = new (std::nothrow) TextService();
    if (service == nullptr) return E_OUTOFMEMORY;
    const HRESULT result = service->QueryInterface(iid, object);
    service->Release();
    return result;
}

void increment_server_lock() noexcept { InterlockedIncrement(&lock_count); }
void decrement_server_lock() noexcept { InterlockedDecrement(&lock_count); }
long server_lock_count() noexcept { return object_count + lock_count + InlinePreedit::live_objects(); }

}  // namespace owo::tsf
