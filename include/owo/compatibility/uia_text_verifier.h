#pragma once
#include "owo/compatibility/input_context.h"
#include "owo/compatibility/accessible_edit.h"
#include <ole2.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>

namespace owo::compatibility {
struct UiaCaretProof {
    Resolution access{};
    HRESULT result{E_ACCESSDENIED};
    std::optional<RECT> anchor;
};

// UIA uses physical screen coordinates. Only trust a caret contained by the
// proven editor; a provider may instead return an empty or whole-window range.
[[nodiscard]] inline std::optional<RECT> candidate_edit_geometry(RECT editor,
    const std::optional<RECT>& caret = {}) noexcept {
    if (IsRectEmpty(&editor)) return {};
    if (caret && caret->left >= editor.left && caret->right <= editor.right &&
        caret->top >= editor.top && caret->bottom <= editor.bottom &&
        caret->left <= caret->right && caret->top < caret->bottom &&
        static_cast<long long>(caret->right) - caret->left <=
            2 * (static_cast<long long>(caret->bottom) - caret->top)) return caret;
    // A WinUI editor can expose its box but no empty-caret rectangle. Align
    // below that box rather than covering it or snapping to a screen corner.
    editor.right = editor.left;
    return editor;
}

[[nodiscard]] inline std::optional<RECT> inspect_uia_candidate_geometry(
    IUIAutomationElement* element, DWORD expected_pid, IUIAutomationTextRange* caret = nullptr) {
    int pid{};
    CONTROLTYPEID type{};
    BOOL focused=FALSE, password=TRUE, enabled=FALSE, offscreen=TRUE;
    RECT editor{};
    if (!element || element->get_CachedProcessId(&pid) != S_OK || pid != static_cast<int>(expected_pid) ||
        element->get_CachedIsPassword(&password) != S_OK || password ||
        element->get_CachedIsEnabled(&enabled) != S_OK || !enabled ||
        element->get_CurrentControlType(&type) != S_OK || type != UIA_EditControlTypeId ||
        element->get_CurrentHasKeyboardFocus(&focused) != S_OK || !focused ||
        element->get_CurrentIsOffscreen(&offscreen) != S_OK || offscreen ||
        element->get_CurrentBoundingRectangle(&editor) != S_OK || IsRectEmpty(&editor)) return {};
    std::optional<RECT> position;
    if (caret) {
        SAFEARRAY* array{};
        const auto status = caret->GetBoundingRectangles(&array);
        VARTYPE element_type{};
        if (status == S_OK && array && SafeArrayGetDim(array) == 1 &&
            SafeArrayGetVartype(array, &element_type) == S_OK && element_type == VT_R8 &&
            SafeArrayGetElemsize(array) == sizeof(double)) {
            LONG lower{}, upper{};
            if (SafeArrayGetLBound(array, 1, &lower) == S_OK &&
                SafeArrayGetUBound(array, 1, &upper) == S_OK &&
                static_cast<long long>(upper) - lower == 3) {
                double values[4]{};
                bool valid = true;
                for (LONG i = 0; i < 4; ++i) {
                    LONG index = lower + i;
                    if (SafeArrayGetElement(array, &index, &values[i]) != S_OK || !std::isfinite(values[i])) {
                        valid = false;
                        break;
                    }
                }
                const auto left = std::floor(values[0]), top = std::floor(values[1]);
                const auto right = std::ceil(values[0] + values[2]), bottom = std::ceil(values[1] + values[3]);
                if (valid && left >= (std::numeric_limits<LONG>::min)() &&
                    top >= (std::numeric_limits<LONG>::min)() && right <= (std::numeric_limits<LONG>::max)() &&
                    bottom <= (std::numeric_limits<LONG>::max)() && left <= right && top < bottom) {
                    position = RECT{static_cast<LONG>(left), static_cast<LONG>(top),
                        static_cast<LONG>(right), static_cast<LONG>(bottom)};
                }
            }
        }
        if (array) SafeArrayDestroy(array);
    }
    if (element->get_CurrentHasKeyboardFocus(&focused) != S_OK || !focused) return {};
    return candidate_edit_geometry(editor, position);
}

[[nodiscard]] inline Resolution evaluate_uia_focused_edit(bool same_process, bool focused,
    CONTROLTYPEID type, const VARIANT& password, const VARIANT& enabled, const VARIANT& read_only) noexcept {
    if (!same_process || !focused || type != UIA_EditControlTypeId ||
        password.vt != VT_BOOL || enabled.vt != VT_BOOL) return {};
    if (password.boolVal != VARIANT_FALSE) return {Decision::denied, Reason::password};
    if (enabled.boolVal == VARIANT_FALSE) return {Decision::denied, Reason::disabled};
    return evaluate_edit({true, true, true, read_only.vt == VT_BOOL, true, false,
        read_only.vt == VT_BOOL && read_only.boolVal != VARIANT_FALSE});
}

// For a freshly fetched focused element only, not an arbitrary HWND wrapper.
// Legacy providers can expose Value or TextPattern v1 without TextPattern2.
// Ask only for Boolean metadata; do not get Value, GetText, or SetValue.
[[nodiscard]] inline UiaCaretProof inspect_uia_focused_edit(IUIAutomationElement* element, DWORD expected_pid) {
    UiaCaretProof proof;
    int pid{}; CONTROLTYPEID type{}; BOOL focused=FALSE;
    if (!element || !expected_pid || element->get_CurrentProcessId(&pid) != S_OK ||
        pid != static_cast<int>(expected_pid) || element->get_CurrentControlType(&type) != S_OK ||
        type != UIA_EditControlTypeId || element->get_CurrentHasKeyboardFocus(&focused) != S_OK ||
        !focused) return proof;
    struct Property { VARIANT value{}; ~Property(){VariantClear(&value);} } password, enabled, read_only;
    if (element->GetCurrentPropertyValueEx(UIA_IsPasswordPropertyId, TRUE, &password.value) != S_OK ||
        element->GetCurrentPropertyValueEx(UIA_IsEnabledPropertyId, TRUE, &enabled.value) != S_OK) return proof;
    proof.access = evaluate_uia_focused_edit(true, true, type, password.value, enabled.value, read_only.value);
    if (proof.access.decision == Decision::denied || password.value.vt != VT_BOOL || enabled.value.vt != VT_BOOL) return proof;
    proof.result = element->GetCurrentPropertyValueEx(UIA_ValueIsReadOnlyPropertyId, TRUE, &read_only.value);
    if (proof.result == S_OK && read_only.value.vt != VT_BOOL) {
        VariantClear(&read_only.value);
        Microsoft::WRL::ComPtr<IUIAutomationTextPattern> pattern;
        Microsoft::WRL::ComPtr<IUIAutomationTextRange> range;
        proof.result = element->GetCurrentPatternAs(UIA_TextPatternId,IID_PPV_ARGS(&pattern));
        if (proof.result == S_OK && pattern) proof.result = pattern->get_DocumentRange(&range);
        if (proof.result == S_OK && range) proof.result = range->GetAttributeValue(UIA_IsReadOnlyAttributeId,&read_only.value);
    }
    if (proof.result == S_OK && element->get_CurrentHasKeyboardFocus(&focused) == S_OK && focused)
        proof.access = evaluate_uia_focused_edit(true, true, type, password.value, enabled.value, read_only.value);
    return proof;
}

[[nodiscard]] inline UiaCaretProof inspect_uia_text_caret(IUIAutomationElement* element,DWORD expected_pid,
    bool cached=false,bool candidate_geometry=false){
    UiaCaretProof proof;
    if(!element)return proof;
    int pid{};BOOL password=TRUE,enabled=FALSE;
    if(FAILED(cached?element->get_CachedProcessId(&pid):element->get_CurrentProcessId(&pid))||pid!=static_cast<int>(expected_pid)||
       FAILED(cached?element->get_CachedIsPassword(&password):element->get_CurrentIsPassword(&password))||
       FAILED(cached?element->get_CachedIsEnabled(&enabled):element->get_CurrentIsEnabled(&enabled)))return proof;
    if(password){proof.access={Decision::denied,Reason::password};return proof;}
    if(!enabled){proof.access={Decision::denied,Reason::disabled};return proof;}
    Microsoft::WRL::ComPtr<IUIAutomationTextPattern2> pattern;
    Microsoft::WRL::ComPtr<IUIAutomationTextRange> caret;
    proof.result=element->GetCurrentPatternAs(UIA_TextPattern2Id,IID_PPV_ARGS(&pattern));
    if(FAILED(proof.result)||!pattern){if(SUCCEEDED(proof.result))proof.result=E_NOINTERFACE;return proof;}
    BOOL active=FALSE;
    proof.result=pattern->GetCaretRange(&active,&caret);
    if(FAILED(proof.result)||!caret||!active){if(SUCCEEDED(proof.result))proof.result=E_ACCESSDENIED;return proof;}
    VARIANT value{};
    proof.result=caret->GetAttributeValue(UIA_IsReadOnlyAttributeId,&value);
    // GetCaretRange::isActive explicitly denotes keyboard focus of the text
    // control. A host's focused automation wrapper can be a surrounding Pane.
    proof.access=evaluate_edit({true,active!=FALSE,true,proof.result==S_OK&&value.vt==VT_BOOL,
        enabled!=FALSE,password!=FALSE,value.vt==VT_BOOL&&value.boolVal!=VARIANT_FALSE});
    VariantClear(&value);
    if(candidate_geometry && proof.access.decision==Decision::allowed)
        proof.anchor=inspect_uia_candidate_geometry(element,expected_pid,caret.Get());
    return proof;
}
// Demand-driven, bounded metadata verification. No editor COM interfaces or
// text cross apartments. Provider calls never hold the state mutex or run on
// the application thread; a retired worker owns its state and the DLL.
class UiaTextVerifier final {
public:
    struct Proof {
        HWND focus{}; DWORD pid{}, thread{};
        ULONGLONG captured{}, revision{};
        Resolution access{}; HRESULT result{E_PENDING};
        bool ready{}, typing_only{}, allow_scope_fallback{};
        bool geometry_requested{};
        ULONGLONG geometry_revision{};
        std::optional<RECT> anchor;
        // Only a veto for explicit game typing, never positive access evidence.
        bool game_restricted{};
    };
    using Probe = Proof (*)(Proof);
    explicit UiaTextVerifier(Probe probe = nullptr) : state_(std::make_shared<State>()) {
        state_->test_probe = probe;
    }
    ~UiaTextVerifier() {
        std::lock_guard lock(state_->mutex);
        state_->stopping = true;
        state_->ready.notify_one();
    }
    UiaTextVerifier(const UiaTextVerifier&)=delete;
    UiaTextVerifier& operator=(const UiaTextVerifier&)=delete;
    [[nodiscard]] static bool current(const Proof& proof,HWND focus,DWORD pid,DWORD thread,ULONGLONG revision,ULONGLONG now){
        return proof.focus==focus&&proof.pid==pid&&proof.thread==thread&&revision&&proof.revision==revision&&
            proof.captured&&now>=proof.captured&&now-proof.captured<=150;
    }
    void invalidate() {
        std::lock_guard lock(state_->mutex);
        state_->wanted = {};
        state_->proof = {};
        state_->game_restricted = false;
        state_->retry_after = 0;
        state_->geometry_until = 0;
        state_->input_requested = false;
        ++state_->revision;
        state_->ready.notify_one();
    }
    void invalidate_candidate_geometry() {
        std::lock_guard lock(state_->mutex);
        state_->geometry_until = 0;
        ++state_->geometry_revision;
        state_->proof.anchor.reset();
        state_->proof.geometry_requested = false;
    }
    [[nodiscard]] Proof snapshot(HWND focus,DWORD pid,DWORD thread,bool candidate_geometry=false){
        return update(focus,pid,thread,candidate_geometry,true);
    }
    // Focus prefetch does not treat unproven focus targets as active editors.
    // Only a proven writable editor stays warm before an actual key request.
    void prefetch(HWND focus,DWORD pid,DWORD thread){
        (void)update(focus,pid,thread,false,false);
    }

    [[nodiscard]] static Proof policy(Proof target, const AccessibleEditEvidence& msaa,
                                      const UiaCaretProof& uia) noexcept {
        const bool wrapper = can_verify_wrapper(msaa);
        target.ready = true;
        target.access = wrapper || msaa.resolution.decision == Decision::unknown ? uia.access : msaa.resolution;
        target.result = wrapper || msaa.resolution.decision == Decision::unknown ? uia.result : msaa.result;
        target.typing_only = wrapper && target.access.decision == Decision::allowed;
        target.allow_scope_fallback = !wrapper && target.access.decision == Decision::unknown;
        if (target.access.decision == Decision::allowed) target.anchor = uia.anchor;
        return target;
    }
private:
    [[nodiscard]] Proof update(HWND focus,DWORD pid,DWORD thread,bool candidate_geometry,bool input_requested){
        if (!focus || !pid || !thread) return {};
        auto& state = *state_;
        std::lock_guard lock(state.mutex);
        const auto now=GetTickCount64();
        if (state.wanted.focus != focus || state.wanted.pid != pid || state.wanted.thread != thread) {
            state.wanted = {focus,pid,thread,0,++state.revision};
            state.proof = {};
            state.game_restricted = false;
            state.retry_after = 0;
            state.geometry_until = 0;
            state.input_requested = false;
        }
        state.input_requested |= input_requested;
        if (candidate_geometry) state.geometry_until = now + 230;
        auto result = current(state.proof, focus, pid, thread, state.revision, now)
            ? state.proof : Proof{};
        result.game_restricted = state.game_restricted;
        // At most one pending refresh. A slow verifier must not be retried on
        // every key: throttle from completion, including timeouts.
        if ((!result.ready || (candidate_geometry && !result.geometry_requested) ||
                now - result.captured >= 100) && !state.wanted.captured &&
            now >= state.retry_after) {
            state.wanted.captured = now;
            if (!state.running && !start_worker()) state.wanted.captured = 0;
            else state.ready.notify_one();
        }
        return result;
    }
    struct State {
        std::mutex mutex;
        std::condition_variable ready;
        bool stopping{}, running{}, input_requested{}, game_restricted{};
        Proof wanted{}, proof{};
        ULONGLONG revision{}, retry_after{}, geometry_until{}, geometry_revision{};
        Probe test_probe{};
    };
    struct Run { std::shared_ptr<State> state; HMODULE module{}; };
    static inline std::atomic_uint active_workers_{};
    static constexpr unsigned kHostWorkerLimit = 2;

    static bool can_verify_wrapper(const AccessibleEditEvidence& msaa) noexcept {
        return msaa.result == S_OK && msaa.resolution.reason == Reason::disabled &&
            is_unresolved_client_wrapper(msaa.role,static_cast<DWORD>(msaa.state));
    }
    bool start_worker() {
        if (active_workers_.fetch_add(1) >= kHostWorkerLimit) {
            active_workers_.fetch_sub(1);
            return false;
        }
        HMODULE module{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(&thread_entry), &module)) {
            active_workers_.fetch_sub(1);
            return false;
        }
        auto* run = new (std::nothrow) Run{state_,module};
        HANDLE thread = run ? CreateThread(nullptr,0,thread_entry,run,0,nullptr) : nullptr;
        if (!thread) {
            delete run;
            active_workers_.fetch_sub(1);
            FreeLibrary(module);
            return false;
        }
        state_->running = true; // worker cannot enter the state until the caller releases the mutex
        CloseHandle(thread);
        return true;
    }
    static DWORD WINAPI thread_entry(void* raw) noexcept {
        HMODULE module{};
        {
            std::unique_ptr<Run> run(static_cast<Run*>(raw));
            module = run->module;
            try { work(*run->state); }
            catch (...) {
                std::lock_guard lock(run->state->mutex);
                run->state->running = false;
                run->state->wanted.captured = 0;
            }
            active_workers_.fetch_sub(1);
        } // release COM objects and all C++ captures before releasing the DLL
        FreeLibraryAndExitThread(module,0);
    }
    static bool focus_matches(const Proof& target) noexcept {
        DWORD owner{};
        GUITHREADINFO info{sizeof(info)};
        const auto foreground=GetForegroundWindow();
        return target.focus && GetWindowThreadProcessId(target.focus,&owner)==target.thread && owner==target.pid &&
            GetGUIThreadInfo(target.thread,&info) && info.hwndFocus==target.focus &&
            foreground && GetAncestor(target.focus,GA_ROOT)==foreground;
    }
    static UiaCaretProof query_uia(IUIAutomation2* automation,IUIAutomationCacheRequest* cache,const Proof& target){
        if (!automation || !cache) return {};
        Microsoft::WRL::ComPtr<IUIAutomationElement> element;
        const auto result=automation->GetFocusedElementBuildCache(cache,&element);
        if(FAILED(result)||!element)return {{},result};
        auto verified=inspect_uia_text_caret(element.Get(),target.pid,true,target.geometry_requested);
        if(verified.access.decision==Decision::unknown){
            const auto focused_edit=inspect_uia_focused_edit(element.Get(),target.pid);
            if(focused_edit.access.decision!=Decision::unknown)verified=focused_edit;
        }
        if(verified.access.decision==Decision::unknown){
            Microsoft::WRL::ComPtr<IUIAutomationElement> native;
            if(SUCCEEDED(automation->ElementFromHandleBuildCache(target.focus,cache,&native))&&native){
                const auto alternative=inspect_uia_text_caret(native.Get(),target.pid,true);
                if(alternative.access.decision!=Decision::unknown)verified=alternative;
            }
        }
        if(target.geometry_requested && !verified.anchor && verified.access.decision==Decision::allowed)
            verified.anchor=inspect_uia_candidate_geometry(element.Get(),target.pid);
        return verified;
    }
    static void work(State& state) {
        struct Apartment {
            HRESULT status{CoInitializeEx(nullptr,COINIT_MULTITHREADED)};
            ~Apartment() { if (SUCCEEDED(status)) CoUninitialize(); }
        } apartment;
        Microsoft::WRL::ComPtr<IUIAutomation2> automation;
        Microsoft::WRL::ComPtr<IUIAutomationCacheRequest> cache;
        bool uia_attempted = false;
        std::unique_lock lock(state.mutex);
        while (!state.stopping) {
            if (!state.wanted.captured) {
                const auto revision = state.revision;
                const auto now = GetTickCount64();
                // Keep a proven, fast custom editor usable across pauses in
                // typing. Never keep polling an unproven or protected one.
                const bool warm = current(state.proof,state.wanted.focus,state.wanted.pid,
                    state.wanted.thread,revision,now) && state.proof.ready &&
                    (state.proof.access.decision==Decision::allowed ||
                     (state.input_requested && state.proof.allow_scope_fallback));
                const auto delay = warm ? 100 - (std::min)(now - state.proof.captured, 80ULL) : 300;
                const bool changed = state.ready.wait_for(lock,std::chrono::milliseconds(delay),
                    [&]{return state.stopping || state.revision!=revision || state.wanted.captured;});
                if (state.stopping) break;
                if (changed && !state.wanted.captured) continue;
                if (!changed) {
                    if (!warm) break;
                    state.wanted.captured=GetTickCount64();
                }
            }
            auto target=state.wanted;
            target.captured=GetTickCount64();
            target.geometry_requested=state.geometry_until >= target.captured;
            target.geometry_revision=state.geometry_revision;
            lock.unlock();
            Proof value;
            if (state.test_probe) value = state.test_probe(target);
            else if (SUCCEEDED(apartment.status) && focus_matches(target)) {
                const auto msaa=inspect_accessible_edit(target.focus,target.pid,target.thread);
                const bool wrapper=can_verify_wrapper(msaa);
                UiaCaretProof uia;
                if ((wrapper || msaa.resolution.decision==Decision::unknown ||
                    (target.geometry_requested && msaa.resolution.decision==Decision::allowed)) && focus_matches(target)) {
                    if (!uia_attempted) {
                        uia_attempted = true;
                        const auto created=CoCreateInstance(__uuidof(CUIAutomation8),nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&automation));
                        if (SUCCEEDED(created) && SUCCEEDED(automation->put_ConnectionTimeout(100)) &&
                            SUCCEEDED(automation->put_TransactionTimeout(100))) {
                            auto status=automation->CreateCacheRequest(&cache);
                            for (auto property:{UIA_ProcessIdPropertyId,UIA_IsPasswordPropertyId,UIA_IsEnabledPropertyId})
                                if (SUCCEEDED(status)) status=cache->AddProperty(property);
                            if (FAILED(status)) cache.Reset();
                        }
                    }
                    uia=query_uia(automation.Get(),cache.Get(),target);
                }
                if (focus_matches(target)) value=policy(target,msaa,uia);
            }
            lock.lock();
            if (state.revision==target.revision && !state.stopping) {
                state.wanted.captured=0;
                if (target.geometry_revision != state.geometry_revision) {
                    value.anchor.reset();
                    value.geometry_requested=false;
                }
                const auto now=GetTickCount64();
                const bool fresh = value.ready && current(value,target.focus,target.pid,target.thread,target.revision,now);
                // An expired positive proof never grants access. Conversely,
                // provider timeout or a later inconclusive result must not
                // undo a known password/disabled/readonly denial on this focus.
                if (value.ready && value.access.decision == Decision::denied) state.game_restricted = true;
                else if (fresh && value.access.decision == Decision::allowed) state.game_restricted = false;
                if (fresh)
                    state.proof=value;
                else {
                    state.proof={};
                    state.retry_after=now+250;
                }
            }
        }
        state.running=false;
    }
    std::shared_ptr<State> state_;
};
// Trivial TLS pointer: ownership belongs to TextService and is cleared before
// worker shutdown / COM server release. No DLL-unload thread-local destructor.
inline thread_local UiaTextVerifier* current_text_verifier{};
}
