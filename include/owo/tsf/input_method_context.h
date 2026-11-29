#pragma once
#include <Windows.h>
#include <msctf.h>
#include <cstdint>
#include "owo/compatibility/input_context.h"

namespace owo::tsf {
#ifdef OWO_TSF_TEST_ACCESS
// In-process TSF fixtures must not steal the user's desktop foreground.
inline thread_local HWND test_edit_foreground{};
inline thread_local HWND test_edit_focus{};
#endif
[[nodiscard]] inline HWND edit_foreground_window() noexcept {
#ifdef OWO_TSF_TEST_ACCESS
    if (test_edit_foreground) return test_edit_foreground;
#endif
    return GetForegroundWindow();
}
[[nodiscard]] inline HWND edit_thread_focus_window() noexcept {
#ifdef OWO_TSF_TEST_ACCESS
    if (test_edit_focus) return test_edit_focus;
#endif
    GUITHREADINFO info{sizeof(info)};
    return GetGUIThreadInfo(GetCurrentThreadId(), &info) ? info.hwndFocus : nullptr;
}
[[nodiscard]] inline bool native_scope_fallback_allowed(HRESULT result, VARTYPE type) noexcept {
    return type==VT_EMPTY && (result==S_OK || result==E_FAIL || result==E_NOTIMPL);
}
enum class InputMethodContextSafety { unknown, disabled, read_only, sensitive, allowed };
struct InputMethodContextFacts {
    bool status_known{};
    bool read_only{};
    bool loading{};
    bool compartments_known{};
    bool disabled{};
    bool empty_context{};
    bool scope_known{};
    bool sensitive_scope{};
};
[[nodiscard]] InputMethodContextSafety evaluate_input_method_context(const InputMethodContextFacts&) noexcept;
// Call only from a trusted TSF read/edit session with its own cookie. Reads metadata,
// never text, phrases, selection contents, clipboard or surrounding context.
[[nodiscard]] InputMethodContextSafety inspect_input_method_context(ITfContext*, TfEditCookie);
struct InputContextResolution {
    compatibility::Resolution access;
    InputMethodContextSafety safety{InputMethodContextSafety::unknown};
    HWND view{}, focus{};
    DWORD process{}, thread{};
    bool range_known{}, native_scope{};
    bool ordinary_input{};
    // User-selected game chat with a proven insertable caret, not permission
    // to read surrounding text, run external providers or perform advanced edits.
    bool game_typing_only{};
    bool pending_verification{};
    HRESULT scope_result{E_PENDING};
};
struct EditWindowIdentity {
    HWND view{}, focus{};
    DWORD process{}, thread{};
    bool operator==(const EditWindowIdentity&) const = default;
};
[[nodiscard]] inline EditWindowIdentity edit_window_identity(const InputContextResolution& r) noexcept {
    return {r.view, r.focus, r.process, r.thread};
}
// User trust is not evidence of writability and cannot override an explicit restriction.
[[nodiscard]] inline bool advanced_edit_allowed(const InputContextResolution& r,
                                                 const EditWindowIdentity& trusted = {}) noexcept {
    if (r.game_typing_only) return false;
    return r.safety == InputMethodContextSafety::allowed ||
        (r.safety == InputMethodContextSafety::unknown && r.ordinary_input && trusted.focus &&
         trusted == edit_window_identity(r));
}
// Returned handles/identity describe this edit session only; re-resolve before
// writing. No range COM pointer or application text escapes the read lock.
[[nodiscard]] InputContextResolution resolve_input_context(ITfContext*, TfEditCookie,
                                                           HWND game_typing_surface = nullptr);
// Gate for the non-mutating insert query, not permission by itself. The
// caller must still verify current native focus/ownership and the actual TSF caret.
[[nodiscard]] inline bool may_probe_game_caret(const InputMethodContextFacts& f, HWND surface,
                                               HWND foreground, const InputContextResolution& r,
                                               bool explicitly_empty_scope, bool restricted) noexcept {
    return surface && surface == foreground && surface == r.focus && surface == r.view &&
        r.range_known && explicitly_empty_scope && !restricted && !f.scope_known &&
        f.status_known && f.compartments_known && !f.sensitive_scope && !f.read_only &&
        !f.disabled && !f.empty_context && !f.loading;
}
// Independent OS evidence for native Edit/RichEdit hosts that do not expose InputScope.
[[nodiscard]] InputMethodContextSafety inspect_native_edit_scope(HWND context_view, HWND focused_window);

struct InputMethodWriteFacts {
    std::uint64_t expected_generation{}, current_generation{};
    std::uint64_t expected_deadline{}, current_deadline{}, now{};
    bool scheme_selected{}, write_pending{}, same_context{}, same_selection{};
    InputMethodContextSafety safety{InputMethodContextSafety::unknown};
};
[[nodiscard]] inline bool input_method_write_allowed(const InputMethodWriteFacts& f) noexcept {
    return f.expected_generation && f.expected_generation == f.current_generation &&
        f.expected_deadline && f.expected_deadline == f.current_deadline && f.now < f.expected_deadline &&
        f.scheme_selected && f.write_pending && f.same_context && f.same_selection &&
        f.safety == InputMethodContextSafety::allowed;
}
} // namespace owo::tsf
