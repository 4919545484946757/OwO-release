#include "text_service.h"
#include <d2d1.h>
#include <cmath>
#include <iostream>
#include <limits>
#include "inline_preedit_fixture.h"
#include "numeric_caret_context.h"
#include "test_text_store.h"

namespace owo::tsf {
// 不激活 TSF/工作线程：验证真实按键、异步响应及离屏窗口的像素边界。
struct ExpandedCandidateTestAccess {
    // Exercise a real Windows TSF context/range and read/write edit cookies.
    // No game, other TIP, worker, foreground change, or application text needed.
    static int game_chat_store() {
        using Microsoft::WRL::ComPtr;
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
        struct ComScope { ~ComScope() { CoUninitialize(); } } apartment;
        WNDCLASSW cls{};
        cls.hInstance = GetModuleHandleW(nullptr); cls.lpfnWndProc = DefWindowProcW;
        cls.lpszClassName = L"OwO.Test.GameSurface";
        if (!RegisterClassW(&cls)) return 2;
        const auto window = CreateWindowExW(WS_EX_NOACTIVATE, cls.lpszClassName, L"", WS_POPUP,
            0, 0, 10, 10, nullptr, nullptr, cls.hInstance, nullptr);
        struct Host { HWND window; WNDCLASSW& cls; ~Host() {
            test_edit_focus = test_edit_foreground = nullptr;
            if (window) DestroyWindow(window);
            UnregisterClassW(cls.lpszClassName, cls.hInstance);
        } } host{window, cls};
        if (!window) return 3;
        test_edit_focus = test_edit_foreground = window;
        ComPtr<TestTextStore> store; store.Attach(new TestTextStore);
        store->empty_input_scope = true; store->window = window;
        ComPtr<ITfThreadMgrEx> mgr; TfClientId client{}; TfEditCookie cookie{};
        ComPtr<ITfDocumentMgr> doc; ComPtr<ITfContext> context;
        if (FAILED(CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mgr))) ||
            FAILED(mgr->ActivateEx(&client, TF_TMAE_NOACTIVATETIP | TF_TMAE_NOACTIVATEKEYBOARDLAYOUT))) return 4;
        struct Activated { ITfThreadMgrEx* mgr; ~Activated() { mgr->SetFocus(nullptr); mgr->Deactivate(); } } active{mgr.Get()};
        if (FAILED(mgr->CreateDocumentMgr(&doc)) ||
            FAILED(doc->CreateContext(client, 0, static_cast<ITextStoreACP*>(store.Get()), &context, &cookie)) ||
            FAILED(doc->Push(context.Get())) || FAILED(mgr->SetFocus(doc.Get()))) return 5;
        struct Pushed { ITfDocumentMgr* doc; ~Pushed() { doc->Pop(TF_POPF_ALL); } } pushed{doc.Get()};
        auto* s = new TextService();
        struct Release { TextService* s; ~Release() { s->Release(); } } service{s};
        s->thread_manager_ = mgr.Get(); mgr->AddRef(); s->client_id_ = client;
        s->shortcut_config_initialized_ = true;
        s->next_shortcut_config_refresh_ = (std::numeric_limits<ULONGLONG>::max)();
        s->shortcut_config_.input_scheme = "full_pinyin";
        s->shortcut_config_.candidate_immediate_commit_enabled = true;
        s->game_foreground_ = s->test_game_typing_surface_ = window;
        s->game_input_scene_ = true;
        const auto press = [&](WPARAM key) {
            BOOL eaten{};
            return s->OnTestKeyDown(context.Get(), key, 0, &eaten) == S_OK && eaten &&
                s->OnKeyDown(context.Get(), key, 0, &eaten) == S_OK && eaten &&
                s->OnTestKeyUp(context.Get(), key, 0, &eaten) == S_OK && eaten &&
                s->OnKeyUp(context.Get(), key, 0, &eaten) == S_OK && eaten;
        };
        if (!press('N') || !press('I') || s->input_buffer_ != L"ni" ||
            !s->game_typing_only_ || store->writes || !s->candidate_request_pending_) return 6;
        // Finish the local backend's candidate page without requiring a real Core process.
        s->candidates_ = {L"你"}; s->candidate_consumed_ = {2}; s->candidate_request_pending_ = false;
        if (!press(VK_SPACE) || store->text != L"你" || store->writes != 1 || s->has_composition() ||
            !s->feedback_requests_.empty() || !s->recent_language_context_.empty()) return 7;
        // Writability is rechecked for the next press, even in the same scene.
        store->read_only = true;
        BOOL eaten = TRUE;
        if (s->OnTestKeyDown(context.Get(), 'N', 0, &eaten) != S_OK || eaten || store->writes != 1) return 8;
        return 0;
    }
    static int game_scene_routing() {
        auto* s = new TextService();
        struct Release { TextService* s; ~Release() { s->Release(); } } lifetime{s};
        s->shortcut_config_initialized_ = true;
        s->next_shortcut_config_refresh_ = (std::numeric_limits<ULONGLONG>::max)();
        BYTE original[256]{}, keys[256]{};
        if (!GetKeyboardState(original)) return 1;
        struct Restore { BYTE* state; ~Restore() { SetKeyboardState(state); } } restore{original};
        if (!SetKeyboardState(keys)) return 2;
        const auto game = reinterpret_cast<HWND>(static_cast<UINT_PTR>(1));
        const auto key = [&](WPARAM vk, bool test = false, LPARAM flags = 0) {
            BOOL eaten = false;
            return SUCCEEDED(test ? s->OnTestKeyDown(nullptr, vk, flags, &eaten)
                                  : s->OnKeyDown(nullptr, vk, flags, &eaten)) && eaten;
        };
        s->shortcut_config_.input_scheme = "exact_code";
        s->shortcut_config_.input_scheme_order = {"exact_code", "full_pinyin", "english"};
        s->last_composing_scheme_ = "exact_code";
        s->input_buffer_ = L"stale";
        s->set_game_foreground(game);
        if (!s->game_operation() || s->has_composition()) return 3;
        if (s->game_notice_lifetime_.try_show(GetTickCount64(), true)) return 16;
        for (WPARAM vk : {UINT('W'), UINT('V'), UINT('1'), UINT(VK_SPACE), UINT(VK_UP), UINT(VK_OEM_COMMA)})
            if (key(vk, true) || key(vk)) return 4;
        keys[VK_CONTROL] = 0x80;
        if (!SetKeyboardState(keys) || key(VK_SPACE) || key('Q') || key('Z')) return 5;
        BOOL owned = TRUE;
        if (FAILED(s->OnPreservedKey(nullptr, kSchemePickerPreservedKeyGuid, &owned)) || owned) return 6;
        keys[VK_SHIFT] = 0x80;
        if (!SetKeyboardState(keys) || !key(VK_SPACE, true) || !s->game_operation() ||
            !key(VK_SPACE) || s->game_operation()) return 7;
        if (!s->game_notice_lifetime_.try_show(GetTickCount64(), true)) return 17;
        // The last modifier may be released before Space. No scheme picker
        // or repeat may consume that intermediate Ctrl+Space as another action.
        keys[VK_SHIFT] = 0;
        if (!SetKeyboardState(keys) || !key(VK_SPACE, false, 1L << 30) ||
            s->game_operation() || key('Q') || s->scheme_picker_.showing()) return 8;
        if (FAILED(s->OnTestKeyUp(nullptr, VK_SPACE, 0, &owned)) || !owned ||
            FAILED(s->OnKeyUp(nullptr, VK_SPACE, 0, &owned)) || !owned || s->game_gesture_key_) return 9;
        keys[VK_CONTROL] = 0;
        if (!SetKeyboardState(keys) || !key('A') || s->input_buffer_.empty()) return 10;
        s->activate_input_scheme("full_pinyin"); // user changed scheme while chatting
        s->shortcut_config_.game_mode_shortcuts = {"F8"};
        s->sync_preserved_language_key();
        if (!key(VK_F8) || !s->game_operation() || s->has_composition()) return 11;
        s->set_game_foreground(nullptr);
        if (s->game_scene_active() || s->game_gesture_key_ || key(VK_F8) ||
            s->shortcut_config_.input_scheme != "exact_code" || s->last_composing_scheme_ != "exact_code") return 12;
        if (s->game_notice_lifetime_.try_show(GetTickCount64(), true)) return 18;
        // This fixture has no persisted store; restoring a scheme reloads the
        // defaults. Seed the multi-binding configuration for the next session.
        s->shortcut_config_.game_mode_shortcuts = {"F9", "F8"};
        s->set_game_foreground(game);
        s->toggle_game_scene(nullptr); // stale/lost focus messages cannot revive chat
        if (!s->game_operation()) return 13;
        if (s->game_notice_lifetime_.try_show(GetTickCount64() + 1000, true)) return 19;
        auto preserved = kGameScenePreservedKeyGuid;
        preserved.Data2 ^= VK_F8;
        if (FAILED(s->OnPreservedKey(nullptr, preserved, &owned)) || !owned || s->game_operation() ||
            FAILED(s->OnPreservedKey(nullptr, preserved, &owned)) || !owned || s->game_operation()) return 14;
        s->OnKillThreadFocus();
        if (s->game_scene_active() || s->game_gesture_key_) return 15;
        return 0;
    }
    static int game_key_pairing() {
        auto* s = new TextService();
        struct Release { TextService* s; ~Release() { s->Release(); } } lifetime{s};
        s->shortcut_config_initialized_ = true;
        s->next_shortcut_config_refresh_ = (std::numeric_limits<ULONGLONG>::max)();
        s->shortcut_config_.input_scheme = "full_pinyin";
        BYTE original[256]{}, keys[256]{};
        if (!GetKeyboardState(original)) return 1;
        struct Restore { BYTE* state; ~Restore() { SetKeyboardState(state); } } restore{original};
        if (!SetKeyboardState(keys)) return 2;
        const auto game = reinterpret_cast<HWND>(static_cast<UINT_PTR>(1));
        s->set_game_foreground(game);
        s->toggle_game_scene(game);
        const auto event = [&](WPARAM vk, bool up, bool probe, bool expected, LPARAM flags = 0) {
            BOOL eaten = !expected;
            if (up) flags |= static_cast<LPARAM>(0xc0000000u);
            const HRESULT hr = up
                ? (probe ? s->OnTestKeyUp(nullptr, vk, flags, &eaten) : s->OnKeyUp(nullptr, vk, flags, &eaten))
                : (probe ? s->OnTestKeyDown(nullptr, vk, flags, &eaten) : s->OnKeyDown(nullptr, vk, flags, &eaten));
            return SUCCEEDED(hr) && (eaten != FALSE) == expected;
        };
        const auto release = [&](WPARAM vk, bool expected) {
            return event(vk, true, true, expected) && event(vk, true, false, expected);
        };
        // TestKeyDown is just a probe; some applications choose not to call KeyDown.
        if (!event('A', false, true, true) || !release('A', false) || !s->input_buffer_.empty()) return 3;
        if (!event('A', false, false, true) || s->input_buffer_ != L"a" ||
            !event('A', false, true, true, 1L << 30) ||
            !event('A', false, false, true, 1L << 30) || s->input_buffer_ != L"aa") return 4;
        // The up belongs to this press, not to the lifetime of the preedit.
        s->clear_composition();
        if (!event('A', true, true, true) || !release('A', true) || !release('A', false)) return 5;
        if (!release('B', false) || !release(VK_CONTROL, false)) return 6;
        keys[VK_CONTROL] = 0x80;
        if (!SetKeyboardState(keys) || !event('C', false, true, false) ||
            !event('C', false, false, false) || !release('C', false)) return 7;
        keys[VK_CONTROL] = 0;
        if (!SetKeyboardState(keys) || !release(VK_CONTROL, false)) return 8;
        if (!event('W', false, true, false, 1L << 30) ||
            !event('W', false, false, false, 1L << 30) || !release('W', false)) return 14;
        for (const WPARAM key : {UINT(VK_SPACE), UINT('1')}) {
            s->input_buffer_ = L"a";
            s->candidate_request_pending_ = true;
            if (!event(key, false, true, true) || !event(key, false, false, true)) return 15;
            s->clear_composition();
            if (!event(key, false, true, true, 1L << 30) ||
                !event(key, false, false, true, 1L << 30) || !release(key, true) ||
                !release(key, false) || s->has_composition()) return 16;
        }
        // Same foreground: finish an owned press across a scene switch. Never claim
        // a fresh gameplay press just because this key was previously used to type.
        if (!event('A', false, false, true)) return 9;
        s->toggle_game_scene(game);
        if (!s->game_operation() || !event('A', false, false, true, 1L << 30) ||
            s->has_composition() || !release('A', true) ||
            !event('A', false, false, false) || !release('A', false)) return 10;
        s->toggle_game_scene(game);
        if (!event('A', false, false, true)) return 11;
        const auto next_game = reinterpret_cast<HWND>(static_cast<UINT_PTR>(2));
        s->set_game_foreground(next_game);
        s->toggle_game_scene(next_game);
        if (!release('A', false) || !event('A', false, false, true)) return 12;
        s->OnKillThreadFocus();
        if (!release('A', false)) return 13;
        return 0;
    }
    static int run() {
        if (const auto failure = game_chat_store()) {
            std::cerr << "scope-less game text store case " << failure << '\n';
            return 218;
        }
        if (const auto failure = game_key_pairing()) {
            std::cerr << "game input key ownership case " << failure << '\n';
            return 217;
        }
        if (const auto failure = game_scene_routing()) {
            std::cerr << "game scene routing case " << failure << '\n';
            return 216;
        }
        auto* service = new TextService();
        struct Release { TextService* value; ~Release() { value->Release(); } } release{service};
        service->shortcut_config_initialized_ = true;
        service->next_shortcut_config_refresh_ = std::numeric_limits<ULONGLONG>::max();
        service->input_buffer_ = L"v";
        service->input_cursor_ = 1;
        if (service->composition_preview() != L"v") return 160;
        service->input_buffer_ = L"vnihao";
        service->segmented_input_ = L"ni'hao";
        if (service->composition_preview() != L"v + ni'hao") return 161;
        service->input_buffer_ = L"v";
        service->segmented_input_.clear();
        service->staged_candidates_.push_back({L"你好", L"nihao"});
        if (service->composition_preview() != L"v + 你好") return 162;
        service->agent_response_visible_ = true;
        service->agent_message_ = L"收到";
        if (service->agent_preview_text().find(L"v 收到") != 0 ||
            service->agent_preview_text().find(L'+') != std::wstring::npos) return 163;
        service->clear_composition();
        service->agent_response_visible_ = false;
        if (!service->shortcut_matches(service->shortcut_config_.previous_page_shortcuts, VK_OEM_MINUS) ||
            !service->shortcut_matches(service->shortcut_config_.next_page_shortcuts, VK_OEM_PLUS)) return 164;
        service->input_buffer_ = L"nihao";
        service->input_cursor_ = 5;
        for (const bool light : {false, true}) for (const bool expanded : {false, true})
            for (const bool hovered : {false, true}) for (const bool pressed : {false, true}) {
                service->candidate_light_palette_ = light;
                service->candidates_expanded_ = expanded;
                const auto expected = light && expanded && !hovered && !pressed ? 0.8F : 1.0F;
                if (service->candidate_highlight_scale(hovered, pressed) != expected) return 14;
                if (light && expanded && !hovered && !pressed) {
                    const auto reference_fill = 0.05F * service->candidate_highlight_scale(hovered, pressed);
                    if (reference_fill < 0.0399F || reference_fill > 0.0401F) return 15;
                }
            }
        service->candidate_light_palette_ = false;
        service->candidates_expanded_ = false;
        auto respond = [&](std::size_t count, std::size_t size = 7, bool refinement_pending = false) {
            auto* result = new TextService::CandidateResult();
            result->request_id = service->active_candidate_request_id_;
            result->generation = service->context_generation_;
            result->page = service->candidate_page_;
            result->expanded = service->candidates_expanded_;
            result->page_size = size;
            result->has_more = true;
            result->refinement_pending = refinement_pending;
            for (std::size_t i = 0; i < count; ++i) {
                result->candidates.push_back(L"fixture-" + std::to_wstring(i));
                result->candidate_consumed.push_back(i % 5 + 1);
                // Real regular pages: sentence, dictionary, single-character
                // areas. Repeating 0/1/2 globally starts extra sentence pages
                // under the current variable-page protocol.
                result->candidate_groups.push_back(i % size < 2 ? 0 : i % size < 4 ? 1 : 2);
            }
            service->handle_candidate_result(result);
        };
        auto press = [&](WPARAM key) {
            BOOL eaten = FALSE;
            return SUCCEEDED(service->OnKeyDown(nullptr, key, 0, &eaten)) && eaten;
        };
        if (!press(VK_LEFT) || service->input_cursor_ != 4 || service->pinyin_cursor_hold_key() ||
            !press(VK_RIGHT) || service->input_cursor_ != 5 || service->pinyin_cursor_hold_key()) return 201;
        BOOL arrow_up_eaten = TRUE;
        service->pinyin_cursor_hold_.start(-1, GetTickCount64());
        if (FAILED(service->OnTestKeyUp(nullptr, VK_LEFT, 0, &arrow_up_eaten)) || arrow_up_eaten ||
            service->pinyin_cursor_hold_key()) return 202;
        service->pinyin_cursor_hold_.start(1, GetTickCount64());
        service->observe_pinyin_cursor_hold_key(VK_SHIFT, 0);
        if (service->pinyin_cursor_hold_key()) return 203;
        service->pinyin_cursor_hold_.start(-1, GetTickCount64());
        service->poll_pinyin_cursor_hold(); // an absent preview/focus must retire a pending hold
        if (service->pinyin_cursor_hold_key() || service->input_cursor_ != 5) return 204;
        service->pinyin_cursor_hold_.start(-1, GetTickCount64());
        service->hide_candidate_windows();
        if (service->pinyin_cursor_hold_key()) return 205;
        // Exercise actual dispatch with modifier state, not just stored strings.
        service->shortcut_config_.separator_shortcuts = {"Shift+Backslash"};
        BYTE modifiers[256]{};
        if (service->shortcut_matches({"Shift+Backslash"}, VK_OEM_5) ||
            !service->shortcut_matches({"Backslash"}, VK_OEM_5)) return 48;
        modifiers[VK_SHIFT] = 0x80;
        if (!SetKeyboardState(modifiers) ||
            !service->shortcut_matches({"Shift+Backslash"}, VK_OEM_5) ||
            service->shortcut_matches({"Backslash"}, VK_OEM_5) ||
            !press(VK_OEM_5) || service->input_buffer_ != L"nihao'" ||
            service->manual_breaks_ != std::vector<std::size_t>{5}) return 49;
        modifiers[VK_CONTROL] = 0x80;
        if (!SetKeyboardState(modifiers) ||
            !service->shortcut_matches({"Ctrl+Shift+Backslash"}, VK_OEM_5) ||
            service->shortcut_matches({"Shift+Backslash"}, VK_OEM_5)) return 50;
        modifiers[VK_SHIFT] = modifiers[VK_CONTROL] = 0;
        if (!SetKeyboardState(modifiers)) return 51;
        service->clear_composition();
        service->input_buffer_ = L"nihao";
        service->input_cursor_ = 5;
        service->shortcut_config_.separator_shortcuts = {"F7"};
        service->shortcut_config_.pinyin_symbol_compatibility_enabled = true;
        service->shortcut_config_.input_scheme = "exact_code";
        if (service->should_eat_key(VK_F7) || service->symbol_composition_enabled()) return 34;
        service->shortcut_config_.input_scheme = "full_pinyin";
        for (WPARAM key = VK_NUMPAD0; key <= VK_NUMPAD9; ++key) {
            service->input_buffer_ = L"nihao";
            service->input_cursor_ = 2;
            const auto digit = static_cast<wchar_t>(L'0' + key - VK_NUMPAD0);
            if (!service->should_eat_key(key) || !press(key) ||
                service->input_buffer_ != std::wstring(L"ni") + digit + L"hao" ||
                !service->pending_request_ || !service->pending_request_->symbol_composition) return 73;
        }
        service->shortcut_config_.candidate_selection_numpad = true;
        for (WPARAM key = '0'; key <= '9'; ++key) {
            service->input_buffer_ = L"nihao";
            service->input_cursor_ = 2;
            if (!press(key) || service->input_buffer_ != std::wstring(L"ni") + static_cast<wchar_t>(key) + L"hao" ||
                !service->pending_request_ || !service->pending_request_->symbol_composition) return 165;
        }
        service->clear_composition();
        service->input_buffer_ = L"nihao";
        respond(7);
        if (!press(VK_NUMPAD2) || service->input_buffer_ != L"nihao" ||
            service->candidate_number_slot(VK_NUMPAD2) != 1 || service->candidate_number_slot('2') ||
            service->composition_symbol_for_key(VK_NUMPAD2) || service->candidate_number_slot(VK_NUMPAD0) ||
            service->candidate_number_slot(VK_END)) return 166;
        modifiers[VK_CONTROL] = 0x80;
        if (!SetKeyboardState(modifiers) || service->should_eat_key(VK_NUMPAD2)) return 167;
        modifiers[VK_CONTROL] = 0; modifiers[VK_MENU] = 0x80;
        if (!SetKeyboardState(modifiers) || service->candidate_number_slot(VK_NUMPAD2)) return 168;
        modifiers[VK_MENU] = 0;
        if (!SetKeyboardState(modifiers)) return 169;
        service->shortcut_config_.pinyin_symbol_compatibility_enabled = false;
        if (service->should_eat_key('2') || !service->should_eat_key(VK_NUMPAD2)) return 170;
        service->shortcut_config_.candidate_selection_numpad = false;
        service->clear_composition();
        service->input_buffer_ = L"nihao";
        service->shortcut_config_.pinyin_symbol_compatibility_enabled = false;
        if (service->should_eat_key(VK_NUMPAD1)) return 74;
        service->shortcut_config_.pinyin_symbol_compatibility_enabled = true;
        service->chinese_mode_ = false;
        if (service->should_eat_key(VK_NUMPAD1)) return 75;
        service->chinese_mode_ = true;
        service->input_buffer_.clear();
        if (service->should_eat_key(VK_NUMPAD1)) return 76;
        service->input_buffer_ = L"nihao";
        modifiers[VK_CONTROL] = 0x80;
        if (!SetKeyboardState(modifiers) || service->should_eat_key(VK_NUMPAD1)) return 77;
        modifiers[VK_CONTROL] = 0;
        if (!SetKeyboardState(modifiers)) return 78;
        service->input_cursor_ = 2;
        if (!press(VK_F7) || service->input_buffer_ != L"ni'hao" ||
            service->manual_breaks_ != std::vector<std::size_t>{2} ||
            !service->pending_request_->symbol_composition ||
            service->pending_request_->manual_breaks != std::vector<std::uint64_t>{2}) return 30;
        if (!press(VK_BACK) || service->input_buffer_ != L"nihao" || !service->manual_breaks_.empty()) return 31;
        service->staged_candidates_.push_back({L"你好", L"ni'hao", {2}});
        service->input_buffer_ = L"shijie";
        service->restore_staged_suffix(0);
        if (service->input_buffer_ != L"ni'haoshijie" || service->manual_breaks_ != std::vector<std::size_t>{2}) return 32;
        service->consume_manual_breaks(6);
        if (!service->manual_breaks_.empty()) return 33;
        service->clear_composition();
        service->shortcut_config_.separator_shortcuts = {"Quote"};
        service->shortcut_config_.pinyin_symbol_compatibility_enabled = false;
        service->input_buffer_ = L"nihao";
        service->input_cursor_ = 5;
        respond(7);
        const auto collapsed_first_request = service->active_candidate_request_id_;
        const auto collapsed_first_candidates = service->candidates_;
        for (int repeat = 0; repeat < 3; ++repeat)
            if (!press(VK_UP) || service->candidates_expanded_ || service->candidate_request_pending_ ||
                service->active_candidate_request_id_ != collapsed_first_request ||
                service->candidate_page_ != 0 || service->candidates_ != collapsed_first_candidates) return 59;
        service->candidate_request_pending_ = true;
        if (!press(VK_UP) || service->candidates_expanded_ || !service->candidate_request_pending_ ||
            service->active_candidate_request_id_ != collapsed_first_request) return 60;
        respond(7);
        if (!press(VK_DOWN) || !service->candidates_expanded_ || !service->candidate_request_pending_ ||
            service->expanded_pages_.selected != 1) return 1;
        const auto request = service->active_candidate_request_id_;
        if (!press(VK_DOWN) || service->active_candidate_request_id_ != request ||
            service->expanded_pages_.selected != 2) return 2;
        respond(49);
        if (service->candidate_request_pending_ || service->candidate_shortcut_index(1) != 15) {
            std::cerr << "expanded response: selected=" << service->expanded_pages_.selected
                      << " width=" << service->candidate_page_width() << " count=" << service->candidates_.size()
                      << " pending=" << service->candidate_request_pending_ << '\n'; return 3;
        }
        service->shortcut_config_.candidate_selection_numpad = true;
        if (service->should_eat_key('2') || !press(VK_NUMPAD2) ||
            service->candidate_shortcut_index(service->candidate_number_slot(VK_NUMPAD2).value_or(99)) != 15) return 171;
        service->shortcut_config_.candidate_selection_numpad = false;
        if (!press(VK_DOWN) || service->active_candidate_request_id_ != request ||
            service->candidate_shortcut_index(1) != 22) return 4;
        service->invoke_hit_target({TextService::HitKind::candidate_page, 5});
        if (service->expanded_pages_.selected != 5 || service->candidate_shortcut_index(0) != 35) return 5;
        service->invoke_hit_target({TextService::HitKind::toggle_expanded, 0});
        if (service->candidates_expanded_ || service->candidate_page_ != 5) return 6;
        if (service->candidates_.size() != 7 || service->candidates_.front() != L"fixture-35" ||
            service->candidate_consumed_.size() != 7 || service->candidate_consumed_.front() != 1 ||
            service->candidate_groups_.size() != 7 || service->candidate_groups_.front() != 0) return 23;
        respond(7);
        service->invoke_hit_target({TextService::HitKind::toggle_expanded, 0});
        respond(49);
        if (!service->candidates_expanded_ || service->expanded_pages_.selected != 5) return 7;
        service->scroll_expanded_candidates(-20);
        if (service->expanded_pages_.first_visible != 0 || service->expanded_pages_.selected >= 5) return 8;
        service->shortcut_config_.expanded_previous_page_shortcut_enabled = false;
        service->shortcut_config_.expanded_next_page_shortcut_enabled = false;
        if (service->should_eat_key(VK_UP) || service->should_eat_key(VK_DOWN)) return 9;
        service->shortcut_config_.expanded_next_page_shortcut_enabled = true;
        service->shortcut_config_.expanded_next_page_shortcuts = {"F7"};
        if (service->should_eat_key(VK_DOWN) || !press(VK_F7)) return 10;
        respond(15, 7);
        service->expanded_pages_.selected = 2;
        service->expanded_pages_.ensure_visible(15, 7, 5);
        if (service->candidate_shortcut_index(0) != 14 || service->candidate_shortcut_index(1)) return 11;
        const auto selected = service->expanded_pages_.selected;
        auto* stale = new TextService::CandidateResult();
        stale->request_id = service->active_candidate_request_id_ + 1;
        stale->generation = service->context_generation_;
        stale->expanded = true;
        service->handle_candidate_result(stale);
        if (service->expanded_pages_.selected != selected || service->candidates_.size() != 15) return 12;
        service->shortcut_config_.expanded_previous_page_shortcut_enabled = true;
        service->shortcut_config_.expanded_previous_page_shortcuts = {"F8"};
        if (service->should_eat_key(VK_UP) || !press(VK_F8) ||
            !service->candidates_expanded_ || service->expanded_pages_.selected != 1) return 16;
        if (!press(VK_F8) || !service->candidates_expanded_ ||
            service->expanded_pages_.selected != 0) return 17;
        if (!press(VK_F8) || service->candidates_expanded_ ||
            service->candidate_page_ != 0 || service->candidate_shortcut_index(0) != 0 ||
            service->input_buffer_ != L"nihao") return 18;
        respond(7);
        // The same first-page guard applies to remapped previous-page keys.
        const auto collapsed_again_request = service->active_candidate_request_id_;
        if (!press(VK_F8) || service->candidates_expanded_ || service->candidate_request_pending_ ||
            service->active_candidate_request_id_ != collapsed_again_request) return 61;
        // Explicit expansion at page one remains supported while loading.
        service->invoke_hit_target({TextService::HitKind::toggle_expanded, 0});
        if (!service->candidates_expanded_ ||
            !service->candidate_request_pending_ || service->expanded_pages_.selected != 0) return 19;
        const auto expanded_request = service->active_candidate_request_id_;
        if (!press(VK_F8) || service->candidates_expanded_ || service->candidate_page_ != 0) return 20;
        auto* late_expanded = new TextService::CandidateResult();
        late_expanded->request_id = expanded_request;
        late_expanded->generation = service->context_generation_;
        late_expanded->expanded = true;
        service->handle_candidate_result(late_expanded);
        if (service->candidates_expanded_ || !service->candidate_request_pending_) return 21;
        respond(7);
        if (service->candidate_request_pending_ || service->candidates_.size() != 7 ||
            service->candidate_shortcut_index(1) != 1) return 22;
        service->candidate_page_ = 1;
        if (!press(VK_F8) || !service->candidates_expanded_ || !service->candidate_request_pending_ ||
            service->expanded_pages_.selected != 0) return 62;
        service->clear_composition();
        if (service->candidates_expanded_ || service->expanded_pages_.selected || service->expanded_pages_.first_visible) return 13;
        // A normal cold edit can preview early, but flipping the same
        // composition must retain both ranking inputs and use a complete pool.
        service->input_buffer_ = L"jieguo";
        service->input_cursor_ = 6;
        service->recent_language_context_ = L"他";
        service->staged_candidates_.push_back({L"伸手", L"shenshou'"});
        const auto request_matches = [&](std::uint64_t page, bool expanded, bool cold) {
            const auto& request = service->pending_request_;
            return request && request->input == L"jieguo" && request->page == page &&
                request->expanded == expanded && request->defer_expensive_candidates == cold &&
                request->feedback_input == L"shenshou" && request->language_context == L"他伸手";
        };
        service->queue_candidate_request();
        if (!request_matches(0, false, true)) return 206;
        const auto first_id = service->active_candidate_request_id_;
        respond(7, 7, true);
        if (service->candidate_request_pending_ || !service->candidate_refinement_pending_ ||
            service->candidate_shortcut_index(1) != 1) return 207;
        if (!press(VK_OEM_MINUS) || service->deferred_page_direction_ != 0) return 216;
        if (!press(VK_OEM_PLUS) || service->candidate_page_ != 0 ||
            service->active_candidate_request_id_ != first_id || service->deferred_page_direction_ != 1) return 208;
        respond(7, 7, true);
        if (service->active_candidate_request_id_ != first_id || service->deferred_page_direction_ != 1) return 209;
        respond(7);
        if (!request_matches(1, false, false) || !service->candidate_request_pending_ ||
            service->candidate_refinement_pending_ || service->deferred_page_direction_ != 0) return 210;
        respond(7);
        if (!press(VK_OEM_MINUS) || !request_matches(0, false, false)) return 211;
        respond(7);
        service->invoke_hit_target({TextService::HitKind::toggle_expanded, 0});
        if (!request_matches(0, true, false)) return 212;
        respond(21);
        service->invoke_hit_target({TextService::HitKind::toggle_expanded, 0});
        if (!request_matches(0, false, false)) return 213;
        respond(7);
        service->queue_candidate_request();
        respond(7, 7, true);
        if (!press(VK_OEM_PLUS) || service->deferred_page_direction_ != 1) return 214;
        service->invoke_hit_target({TextService::HitKind::toggle_expanded, 0});
        if (!request_matches(0, true, false) || service->deferred_page_direction_ != 0) return 215;
        respond(21);
        service->clear_composition();
        service->recent_language_context_.clear();
        service->shortcut_config_.text_navigation_shortcut_enabled = true; // old on-disk config
        service->shortcut_config_.text_navigation_shortcuts = {"Shift+Left"};
        service->shortcut_config_.pinyin_symbol_compatibility_enabled = true;
        service->input_buffer_ = L"nihao";
        service->input_cursor_ = 5;
        modifiers[VK_SHIFT] = 0x80;
        if (!SetKeyboardState(modifiers) || service->should_eat_key(VK_LEFT)) return 81;
        modifiers[VK_SHIFT] = 0;
        if (!SetKeyboardState(modifiers)) return 82;
        respond(7);
        service->invoke_hit_target({TextService::HitKind::toggle_expanded, 0});
        respond(21);
        service->invoke_hit_target({TextService::HitKind::candidate_page, 1});
        for (const auto key : {WPARAM('M'), WPARAM(VK_OEM_7), WPARAM(VK_BACK), WPARAM(VK_NUMPAD1)}) {
            if (!press(key) || !service->candidates_expanded_ || !service->candidate_request_pending_ ||
                !service->pending_request_ || !service->pending_request_->expanded) return 83;
            respond(21);
            if (!service->candidates_expanded_ || service->expanded_pages_.selected != 1 ||
                service->candidate_shortcut_index(0) != 7) return 84;
        }
        if (service->input_buffer_ != L"nihaom1" || !press(VK_ESCAPE) || service->candidates_expanded_) return 85;
        service->shortcut_config_.pinyin_symbol_compatibility_enabled = false;
        service->input_buffer_=L"retired-document";
        const auto prior_generation=service->context_generation_;
        service->OnUninitDocumentMgr(nullptr);
        if(!service->input_buffer_.empty() || service->context_generation_<=prior_generation)return 14;
        // Exercise actual D2D output off-screen, without activating TSF, reading
        // desktop pixels or contacting Core. The reserved canvas must stay clear
        // on both axes, including when stale expanded data exceeds one page.
        if (FAILED(service->initialize_windows())) return 24;
        service->candidate_theme_.candidate_badge = {0x123456, 0.21F};
        service->candidate_theme_.selected_page = {0x234567, 0.22F};
        service->candidate_theme_.hover_block = {0x345678, 0.23F};
        service->candidate_theme_.pressed_block = {0x456789, 0.24F};
        service->candidate_theme_.button_background = {0x56789a, 0.25F};
        service->candidate_theme_.button_border = {0x6789ab, 0.26F};
        service->candidate_theme_.button_text = {0x789abc, 0.27F};
        service->candidate_theme_.secondary_text = {0x89abcd, 0.28F};
        service->candidate_theme_.caret = {0x9abcde, 0.29F};
        service->input_buffer_ = L"nihao";
        service->candidate_present_geometry_valid_ = true;
        service->candidate_present_position_ = {-32000, -32000};
        service->candidate_page_size_ = 7;
        service->candidates_.assign(49, L"fixture");
        service->candidate_groups_.clear();
        for (std::size_t i = 0; i < 49; ++i) service->candidate_groups_.push_back(i % 3);
        for (const bool blur : {false, true}) for (int transition = 0; transition < 6; ++transition) {
            service->candidates_expanded_ = transition % 2 == 0;
            service->candidate_present_size_ = {1100, service->candidates_expanded_ ? 264L : 88L};
            // Intentionally constrained card: expose unbounded badges/rows.
            service->candidate_content_size_ = {160, 88};
            service->candidate_theme_.background_blur_enabled = blur;
            const auto count = static_cast<std::size_t>(service->candidate_present_size_.cx) *
                               service->candidate_present_size_.cy;
            if (blur) service->blurred_candidate_background_.assign(count, 0xff204060U);
            if (!service->render_candidate_window()) return 25;
            for (const auto& [brush, expected] : {
                std::pair{service->candidate_badge_brush_, *service->candidate_theme_.candidate_badge},
                std::pair{service->selected_page_brush_, *service->candidate_theme_.selected_page},
                std::pair{service->hover_brush_, *service->candidate_theme_.hover_block},
                std::pair{service->pressed_brush_, *service->candidate_theme_.pressed_block},
                std::pair{service->button_background_brush_, *service->candidate_theme_.button_background},
                std::pair{service->button_border_brush_, *service->candidate_theme_.button_border},
                std::pair{service->button_text_brush_, *service->candidate_theme_.button_text},
                std::pair{service->secondary_text_brush_, *service->candidate_theme_.secondary_text},
                std::pair{service->caret_brush_, *service->candidate_theme_.caret}}) {
                const auto color = brush->GetColor();
                if (std::abs(color.r * 255 - ((expected.rgb >> 16) & 255)) > 0.01F ||
                    std::abs(color.g * 255 - ((expected.rgb >> 8) & 255)) > 0.01F ||
                    std::abs(color.b * 255 - (expected.rgb & 255)) > 0.01F ||
                    std::abs(color.a - expected.opacity) > 0.001F) return 28;
            }
            const auto* pixels = static_cast<const std::uint32_t*>(service->layered_surface_pixels_);
            bool content = false;
            for (LONG y = 0; y < service->layered_surface_size_.cy; ++y)
                for (LONG x = 0; x < service->layered_surface_size_.cx; ++x) {
                    const auto pixel = pixels[static_cast<std::size_t>(y) * service->layered_surface_size_.cx + x];
                    if (x >= 160 || y >= 88) { if (pixel != 0) return 26; }
                    else content |= (pixel >> 24) != 0;
                }
            if (!content) return 27;
            service->hide_candidate_windows();
        }
        // Page one retains a weaker rounded fill when unselected. Inspect the
        // empty top padding so candidate text/badges cannot affect the sample.
        {
            const auto saved_background = service->candidate_theme_.background;
            const auto saved_selected = service->candidate_theme_.selected_page;
            service->candidate_theme_.background = {0x000000, 0.2F};
            service->candidate_theme_.selected_page = {0x4080ff, 0.4F};
            service->candidate_theme_.background_blur_enabled = false;
            service->discard_device_resources();
            service->candidates_expanded_ = true;
            service->expanded_pages_.reset();
            service->expanded_pages_.selected = 2;
            service->candidate_present_size_ = {1100, 300};
            service->candidate_content_size_ = {1100, 300};
            const auto page_pixel = [&](std::size_t page) -> std::uint32_t {
                for (const auto& region : service->hit_regions_) {
                    if (region.target.kind != TextService::HitKind::candidate_page ||
                        region.target.candidate_index != page) continue;
                    const auto dpi_scale = static_cast<float>(std::max(
                        GetDpiForWindow(service->candidate_window_), 96U)) / 96.0F;
                    const auto x = region.bounds.left + static_cast<LONG>(12 * dpi_scale);
                    const auto y = region.bounds.top + static_cast<LONG>(dpi_scale);
                    const auto* pixels = static_cast<const std::uint32_t*>(service->layered_surface_pixels_);
                    return pixels[static_cast<std::size_t>(y) *
                        service->layered_surface_size_.cx + x];
                }
                return 0;
            };
            const auto page_alpha = [&](std::size_t page) {
                return static_cast<int>(page_pixel(page) >> 24);
            };
            for (const bool light : {false, true}) {
                service->candidate_light_palette_ = light;
                service->expanded_pages_.selected = 2;
                if (!service->render_candidate_window()) return 63;
                const auto first = page_alpha(0), neutral = page_alpha(1), selected_alpha = page_alpha(2);
                if (neutral < 0 || first <= neutral || selected_alpha <= first || selected_alpha >= 255 ||
                    service->candidate_shortcut_index(0) != 14 ||
                    service->selected_page_brush_->GetOpacity() != 1.0F) return 64;
                const auto first_rgb = page_pixel(0);
                const auto selected_rgb = page_pixel(2);
                const auto restored_color = service->selected_page_brush_->GetColor();
                if ((first_rgb & 255) != ((first_rgb >> 8) & 255) ||
                    (first_rgb & 255) != ((first_rgb >> 16) & 255) ||
                    (selected_rgb & 255) <= ((selected_rgb >> 16) & 255) ||
                    std::abs(restored_color.r - 64.0F / 255.0F) > 0.001F ||
                    std::abs(restored_color.b - 1.0F) > 0.001F) return 66;
                service->expanded_pages_.selected = 0;
                if (!service->render_candidate_window() || page_alpha(0) != selected_alpha ||
                    page_alpha(2) != neutral || service->candidate_shortcut_index(0) != 0) return 65;
            }
            service->hide_candidate_windows();
            service->candidate_theme_.background = saved_background;
            service->candidate_theme_.selected_page = saved_selected;
            service->expanded_pages_.reset();
            service->discard_device_resources();
        }
        // Auxiliary first pages share the numbered-pill renderer and sizing,
        // but never add clickable/numeric targets belonging to the active row.
        service->candidates_expanded_ = false;
        service->candidates_.resize(7);
        service->candidate_groups_.resize(7);
        service->shortcut_config_.candidate_wrap_length = 4;
        const auto single = service->desired_candidate_window_size();
        service->following_previews_ = {
            {{L"世界", L"视界", L"时节", L"使节", L"是", L"时", L"事"}, {1, 1, 1, 1, 2, 2, 2}},
            {{L"后续长候选词换行仍保留数字序号与独立行高"}, {1}}};
        const auto multi = service->desired_candidate_window_size();
        if (multi.cy <= single.cy + 64 || multi.cx < single.cx) return 35;
        const auto scale = static_cast<float>(std::max(GetDpiForWindow(service->candidate_window_), 96U)) / 96.0F;
        const auto panel = service->layout_following_previews(static_cast<float>(multi.cx) / scale);
        if (!panel || panel->left != 8.0F || panel->top <= 80.0F ||
            panel->right >= static_cast<float>(multi.cx) / scale ||
            panel->bottom + 7.0F > static_cast<float>(multi.cy) / scale ||
            panel->row_heights.size() != 2 || panel->row_heights[1] <= panel->row_heights[0]) return 43;
        service->candidate_theme_.background_blur_enabled = false;
        service->candidate_present_size_ = multi;
        service->candidate_content_size_ = multi;
        if (!service->render_candidate_window()) return 36;
        std::size_t active_targets = 0;
        for (const auto& region : service->hit_regions_) {
            if (region.target.kind != TextService::HitKind::candidate) continue;
            ++active_targets;
            if (region.target.candidate_index >= 7 || region.bounds.top >= single.cy) return 37;
        }
        if (active_targets != 7 || service->candidate_shortcut_index(6) != 6) return 38;
        service->candidate_theme_.candidate_text.rgb = 0x12c47b;
        for (const bool light : {false, true}) {
            service->candidate_light_palette_ = light;
            service->discard_device_resources();
            if (!service->render_candidate_window()) return 40;
            const auto gray = service->preview_text_brush_->GetColor();
            const auto expected = static_cast<float>(light ? 0x70 : 0xa6) / 255.0F;
            if (std::abs(gray.r - expected) > 0.001F || std::abs(gray.g - expected) > 0.001F ||
                std::abs(gray.b - expected) > 0.001F ||
                std::abs(gray.a - service->candidate_theme_.candidate_text.opacity) > 0.001F) return 41;
            const auto main = service->text_brush_->GetColor();
            if (std::abs(main.g - 196.0F / 255.0F) > 0.001F) return 42;
        }
        // The dropdown adds its old-style outline, not another translucent
        // background layer. Compare its empty padding with the same canvas
        // without the dropdown so acrylic opacity cannot accidentally double.
        service->candidate_theme_.background = {0x202030, 0.35F};
        service->candidate_theme_.border = {0xd0d0d0, 1.0F};
        service->discard_device_resources();
        if (!service->render_candidate_window()) return 44;
        const auto pixel_at = [&](float x, float y) {
            const auto px = static_cast<std::size_t>(x * scale);
            const auto py = static_cast<std::size_t>(y * scale);
            const auto* pixels = static_cast<const std::uint32_t*>(service->layered_surface_pixels_);
            return pixels[py * service->layered_surface_size_.cx + px];
        };
        const auto inside = pixel_at(panel->left + 6, panel->top + 24);
        const auto outline = pixel_at(panel->left, panel->top + 24);
        auto saved_rows = std::move(service->following_previews_);
        service->following_previews_.clear();
        if (!service->render_candidate_window()) return 45;
        if (inside != pixel_at(panel->left + 6, panel->top + 24) ||
            outline == pixel_at(panel->left, panel->top + 24)) return 46;
        service->following_previews_ = std::move(saved_rows);
        service->candidates_expanded_ = true;
        if (service->layout_following_previews(static_cast<float>(multi.cx) / scale)) return 47;
        const auto expanded_with_aux = service->desired_candidate_window_size();
        service->following_previews_.clear();
        const auto expanded_without_aux = service->desired_candidate_window_size();
        if (expanded_with_aux.cy != expanded_without_aux.cy || expanded_with_aux.cx != expanded_without_aux.cx) return 39;
        service->hide_candidate_windows();

        // Hide only repeated strong delimiters in the presentation. The raw
        // candidates/consumption data remain suitable for committing any item.
        service->clear_composition();
        service->input_buffer_ = L"nihao，shijie；";
        service->input_cursor_ = service->input_buffer_.size();
        auto* symbols = new TextService::CandidateResult();
        symbols->request_id = service->active_candidate_request_id_;
        symbols->generation = service->context_generation_;
        symbols->page_size = 7;
        symbols->symbol_preview = true;
        symbols->segmented_input = L"ni'hao，shi'jie；";
        symbols->candidates = {L"你好，", L"第二候选字符内容，"};
        symbols->candidate_consumed = {6, 6};
        symbols->following_previews = {{{L"世界；", L"后续候选字符内容；"}, {1, 1}}};
        service->handle_candidate_result(symbols);
        for (const auto suffix : {L",", L"。", L"；", L"：", L"!", L"？", L"、", L"，；!?\n\r"}) {
            const auto text = std::wstring(L"候选") + suffix;
            if (service->candidate_display_text(text, 0) != text ||
                service->candidate_display_text(text, 1) != L"候选") return 52;
        }
        for (const auto text : {L"“你好”", L"你+好", L"你，好", L"你好🙂"})
            if (service->candidate_display_text(text, 1) != text) return 53;
        if (service->candidates_[1] != L"第二候选字符内容，" ||
            service->candidate_consumed_[1] != 6 ||
            service->candidate_display_text(service->following_previews_[0].candidates[1], 1) != L"后续候选字符内容") return 54;
        const auto symbol_size = service->desired_candidate_window_size();
        service->candidate_present_size_ = symbol_size;
        service->candidate_content_size_ = symbol_size;
        if (!service->render_candidate_window()) return 55;
        const auto* symbol_pixels = static_cast<const std::uint32_t*>(service->layered_surface_pixels_);
        const std::vector<std::uint32_t> visible_symbols(symbol_pixels, symbol_pixels +
            service->layered_surface_size_.cx * service->layered_surface_size_.cy);
        service->candidate_symbol_preview_ = false;
        service->candidates_[1].pop_back();
        service->following_previews_[0].candidates[1].pop_back();
        const auto plain_size = service->desired_candidate_window_size();
        if (symbol_size.cx != plain_size.cx || symbol_size.cy != plain_size.cy ||
            !service->render_candidate_window() ||
            !std::equal(visible_symbols.begin(), visible_symbols.end(),
                static_cast<const std::uint32_t*>(service->layered_surface_pixels_))) return 56;
        // Non-symbol responses and clear must not retain display suppression.
        if (service->candidate_display_text(L"候选，", 1) != L"候选，") return 57;
        service->candidate_symbol_preview_ = true;
        service->clear_composition();
        if (service->candidate_symbol_preview_) return 58;
        // Cold refinements must not clear an existing frame to a status-only
        // row on each keystroke. The stale snapshot remains non-committable;
        // the final response, including a genuine empty result, replaces it.
        service->input_buffer_ = L"nipingchang";
        service->input_cursor_ = service->input_buffer_.size();
        service->segmented_input_ = L"ni'ping'chang";
        respond(7);
        for (const wchar_t letter : std::wstring_view(L"yong")) {
            service->insert_composition_character(letter);
            ++service->context_generation_;
            ++service->active_candidate_request_id_;
            service->candidate_request_pending_ = true;
            const auto previous = service->candidates_;
            const auto consumed = service->candidate_consumed_;
            const auto groups = service->candidate_groups_;
            const auto preview = service->segmented_input_;
            const auto before = service->desired_candidate_window_size();
            auto* waiting = new TextService::CandidateResult();
            waiting->request_id = service->active_candidate_request_id_;
            waiting->generation = service->context_generation_;
            waiting->refinement_pending = true;
            service->handle_candidate_result(waiting);
            const auto after = service->desired_candidate_window_size();
            if (!service->candidate_request_pending_ || service->candidates_ != previous ||
                service->candidate_consumed_ != consumed || service->candidate_groups_ != groups ||
                service->segmented_input_ != preview || before.cx != after.cx || before.cy != after.cy ||
                service->commit_candidate(nullptr, 0) != E_PENDING) return 61;
            respond(7);
            if (service->candidate_request_pending_) return 62;
        }
        // Do not preserve a stale frame indefinitely on a completed no-match.
        respond(0);
        if (!service->candidates_.empty() || service->candidate_request_pending_) return 63;
        service->clear_composition();
        using Microsoft::WRL::ComPtr;
        ComPtr<preedit_fixture::Context> editor;
        editor.Attach(new preedit_fixture::Context());
        {
            ComPtr<preedit_fixture::Context> number;
            number.Attach(new preedit_fixture::Context());
            number->doc.text = L"前文12\U0001d7db后文";
            number->doc.caret = number->doc.end = 6;
            if (preceding_numeric_symbol(number.Get(), 1, InputMethodContextSafety::allowed) != true ||
                preceding_numeric_symbol(number.Get(), 1, InputMethodContextSafety::sensitive).has_value() ||
                preceding_numeric_symbol(number.Get(), 1, InputMethodContextSafety::unknown).has_value()) return 172;
            number->doc.end = 7;
            if (preceding_numeric_symbol(number.Get(), 1, InputMethodContextSafety::allowed) != false) return 173;
            number->doc.caret = number->doc.end = 8;
            if (preceding_numeric_symbol(number.Get(), 1, InputMethodContextSafety::allowed) != false) return 174;
        }
        service->inline_preedit_.Attach(new InlinePreedit());
        auto* preedit = service->inline_preedit_.Get();
        service->shortcut_config_.pinyin_preview_location = "input";
        service->input_buffer_ = L"nihao"; service->input_cursor_ = 5;
        service->segmented_input_ = L"ni'hao";
        service->candidates_ = {L"你好"}; service->candidate_consumed_ = {5};
        const auto with_header = service->desired_candidate_window_size();
        preedit->update(editor.Get(), 1, L"ni'hao", 6);
        if (!preedit->active() || editor->doc.text != L"前文ni'hao" ||
            service->candidate_preview_visible()) return 64;
        std::size_t native_cursor = 0;
        if (!preedit->caret_offset(editor.Get(), 1, native_cursor) || native_cursor != 6 ||
            editor->doc.text != L"前文ni'hao") return 74;
        const auto without_header = service->desired_candidate_window_size();
        if (with_header.cy - without_header.cy != static_cast<LONG>(std::lround(40.0F * scale))) return 65;
        if (FAILED(service->commit_candidate(editor.Get(), 0)) || editor->doc.text != L"前文你好" ||
            service->has_composition() || preedit->active()) return 66;
        // Cancel only our preedit; unrelated application text survives.
        preedit->update(editor.Get(), 1, L"ce'shi", 3);
        if (editor->doc.caret != 7) return 67;
        preedit->cancel();
        if (editor->doc.text != L"前文你好") return 68;
        editor->asynchronous = true;
        preedit->update(editor.Get(), 1, L"n", 1);
        preedit->update(editor.Get(), 1, L"ni", 2);
        preedit->update(editor.Get(), 1, L"ni'hao", 6);
        editor->drain();
        if (editor->doc.text != L"前文你好ni'hao") return 69;
        preedit->cancel(); editor->drain();
        preedit->update(editor.Get(), 1, L"stale", 5);
        preedit->cancel(); editor->drain();
        if (editor->doc.text != L"前文你好" || preedit->active()) return 70;
        editor->asynchronous = false;
        preedit->update(editor.Get(), 1, L"ce'shi", 6);
        editor->composition->EndComposition(1);
        if (!preedit->take_termination() || preedit->active() || editor->doc.text != L"前文你好") return 71;
        editor->reject = true;
        preedit->update(editor.Get(), 1, L"fallback", 8);
        if (preedit->active() || !service->candidate_preview_visible() || editor->doc.text != L"前文你好") return 72;
        editor->reject = false; preedit->cancel();
        editor->doc.caret = 0; editor->doc.end = 2;
        preedit->update(editor.Get(), 1, L"do not replace selection", 0);
        if (preedit->active() || editor->doc.text != L"前文你好") return 73;
        service->clear_composition();
        // Clear old feedback from earlier fixture cases; count text-free markers
        // by their empty input and completion flag, not by fragment count.
        service->feedback_requests_.clear();
        const auto completion_markers = [&] {
            return std::count_if(service->feedback_requests_.begin(), service->feedback_requests_.end(),
                [](const auto& request) { return request.composition_complete && request.input.empty(); });
        };
        editor.Attach(new preedit_fixture::Context());
        service->input_buffer_ = L"nihaoshijie"; service->input_cursor_ = 11;
        service->candidates_ = {L"你好"}; service->candidate_consumed_ = {5};
        preedit->update(editor.Get(), 1, L"ni'hao'shi'jie", 13);
        editor->composition->notify_end = false;
        if (FAILED(service->commit_candidate(editor.Get(), 0)) || editor->doc.text != L"前文你好" ||
            service->input_buffer_ != L"shijie" || preedit->active() || completion_markers() != 0) return 75;
        preedit->update(editor.Get(), 1, L"shi'jie", 7);
        editor->composition->notify_end = false;
        service->candidates_ = {L"世界"}; service->candidate_consumed_ = {6};
        service->candidate_request_pending_ = false;
        if (FAILED(service->commit_candidate(editor.Get(), 0)) || editor->doc.text != L"前文你好世界" ||
            service->has_composition() || preedit->active() || completion_markers() != 1) return 76;
        service->input_buffer_ = L"ceshi"; service->input_cursor_ = 5;
        preedit->update(editor.Get(), 1, L"ce'shi", 6);
        if (FAILED(service->commit_raw_input(editor.Get())) || editor->doc.text != L"前文你好世界ceshi") return 77;
        if (completion_markers() != 1) return 218;
        preedit->set_termination_commit(L"ceshi");
        preedit->update(editor.Get(), 1, L"ce'shi", 6);
        editor->composition->EndComposition(1);
        if (!preedit->take_termination() || editor->doc.text != L"前文你好世界ceshiceshi") return 78;
        preedit->set_termination_commit(std::nullopt);
        service->input_buffer_ = L"ceshi"; service->input_cursor_ = 5;
        preedit->update(editor.Get(), 1, L"ce'shi", 6);
        editor->reject_selection = true;
        if (FAILED(service->commit_raw_input(editor.Get())) || editor->doc.text != L"前文你好世界ceshiceshiceshi" ||
            service->has_composition()) return 79;
        service->clear_composition();
        // Combined symbol candidates commit as one item; UTF-16 consumption
        // includes the delimiter, rather than selecting from an appended row.
        ComPtr<preedit_fixture::Context> combined_editor;
        combined_editor.Attach(new preedit_fixture::Context());
        service->input_buffer_ = L"yi、er";
        service->input_cursor_ = 5;
        service->segmented_input_ = L"yi、er";
        service->candidates_ = {L"一、二"};
        service->candidate_consumed_ = {5};
        service->candidate_request_pending_ = false;
        service->candidate_symbol_preview_ = true;
        if (FAILED(service->commit_candidate(combined_editor.Get(), 0)) ||
            combined_editor->doc.text != L"前文一、二" || service->has_composition() ||
            completion_markers() != 2) return 101;
        // Deferred candidate mode selects two fragments without writing;
        // only confirmation of the staged composition adds an activity tick.
        service->shortcut_config_.candidate_immediate_commit_enabled = false;
        service->input_buffer_ = L"nihaoshijie";
        service->input_cursor_ = service->input_buffer_.size();
        service->candidates_ = {L"你好"}; service->candidate_consumed_ = {5};
        service->candidate_request_pending_ = false;
        if (FAILED(service->commit_candidate(combined_editor.Get(), 0)) || completion_markers() != 2 ||
            service->input_buffer_ != L"shijie") return 219;
        service->candidates_ = {L"世界"}; service->candidate_consumed_ = {6};
        service->candidate_request_pending_ = false;
        if (FAILED(service->commit_candidate(combined_editor.Get(), 0)) || completion_markers() != 2 ||
            !service->input_buffer_.empty()) return 220;
        if (FAILED(service->commit_pending_composition(combined_editor.Get())) || completion_markers() != 3 ||
            service->has_composition() || combined_editor->doc.text != L"前文一、二你好世界") return 221;
        service->shortcut_config_.candidate_immediate_commit_enabled = true;
        // A published zero candidate is independent from normal numbered rows.
        service->foreground_focus_ = true;
        service->chinese_mode_ = true;
        service->shortcut_config_.input_scheme = "full_pinyin";
        service->shortcut_config_.pinyin_preview_location = "candidate";
        service->input_buffer_ = L"nihao";
        service->input_cursor_ = 5;
        service->segmented_input_ = L"ni'hao";
        service->candidates_ = {L"你好"};
        service->candidate_consumed_ = {5};
        service->zero_candidate_.input_ = service->input_buffer_;
        service->zero_candidate_.composition_generation_ = service->context_generation_;
        service->zero_candidate_.hide_at_ = GetTickCount64() + 5000;
        service->zero_candidate_.text_ = L"拟好";
        const auto size = service->desired_candidate_window_size();
        service->candidate_present_size_ = size;
        service->candidate_content_size_ = size;
        if (!service->render_candidate_window()) return 180;
        const auto zero_hit = std::find_if(service->hit_regions_.begin(), service->hit_regions_.end(),
            [](const auto& region) { return region.target.kind == TextService::HitKind::zero_candidate; });
        const auto ordinary_hit = std::find_if(service->hit_regions_.begin(), service->hit_regions_.end(),
            [](const auto& region) { return region.target.kind == TextService::HitKind::candidate; });
        if (zero_hit == service->hit_regions_.end() || ordinary_hit == service->hit_regions_.end() ||
            zero_hit->bounds.top >= ordinary_hit->bounds.top || service->candidates_.front() != L"你好") return 181;
        const auto hit = service->hit_test({zero_hit->bounds.left + 2, zero_hit->bounds.top + 2});
        if (!hit || hit->kind != TextService::HitKind::zero_candidate) return 185;
        ++service->context_generation_;
        if (!service->zero_candidate_.text().empty()) return 182;
        service->zero_candidate_.composition_generation_ = service->context_generation_;
        service->input_buffer_ += L"m";
        if (!service->zero_candidate_.text().empty()) return 183;
        service->input_buffer_ = L"nihao";
        service->zero_candidate_.hide_at_ = GetTickCount64();
        if (!service->zero_candidate_.text().empty()) return 184;
        service->shortcut_config_.separator_shortcut_enabled = false;
        service->input_buffer_ = L"ni'hao";
        if (service->zero_candidate_.eligible()) return 186; // Literal quote belongs to symbol composition.
        service->manual_breaks_ = {2};
        if (!service->zero_candidate_.eligible()) return 187; // The same character is valid as a manual separator.
        service->clear_composition();
        return 0;
    }
};
}
int main() {
    BYTE previous[256]{}, cleared[256]{};
    if (!GetKeyboardState(previous) || !SetKeyboardState(cleared)) return 99;
    const int result = owo::tsf::ExpandedCandidateTestAccess::run();
    SetKeyboardState(previous);
    if (!result) std::cout << "Real TSF dispatch, asynchronous expansion, numeric mapping, collapse snapshot and D2D pixel boundary checks passed.\n";
    return result;
}
