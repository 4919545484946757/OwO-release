#pragma once

#include "owo/config/config_store.h"
#include "owo/config/scheme_presentation.h"
#include "owo/agent/agent_protocol.h"
#include "owo/plugin/candidate_theme.h"
#include "owo/plugin/unicode_palette.h"
#include "owo/plugin/input_scheme_icon.h"
#include "owo/tsf/input_scheme_picker.h"
#include "owo/tsf/game_scene_notice.h"
#include "owo/tsf/input_method_session.h"
#include "owo/tsf/composition_learning.h"
#include "owo/tsf/expanded_candidate_pages.h"
#include "owo/tsf/pinyin_cursor.h"
#include "owo/tsf/backdrop_snapshot.h"
#include "owo/compatibility/uia_text_verifier.h"
#include "inline_preedit.h"
#include "candidate_undo.h"
#include "owo/tsf/candidate_placement.h"
#include "selection_assistant.h"
#include "zero_candidate.h"
#include "game_window.h"

#include <Windows.h>
#include <msctf.h>

#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

struct ID2D1Factory;
struct ID2D1DCRenderTarget;
struct ID2D1SolidColorBrush;
struct IDWriteFactory;
struct IDWriteTextFormat;

namespace owo::tsf {

class LanguageBarItem;
class CandidateUiElement;

inline constexpr CLSID kTextServiceClsid{
    0x6d31c9b1, 0x8978, 0x4f49, {0x89, 0xb4, 0x66, 0xeb, 0x1e, 0x74, 0x15, 0x91}};
inline constexpr GUID kLanguageProfileGuid{
    0x5d9f39c3, 0xbdb4, 0x453c, {0xa7, 0xba, 0xb9, 0xef, 0x82, 0x48, 0x76, 0x29}};
inline constexpr GUID kLanguageModePreservedKeyGuid{
    0x409a6b54, 0xd599, 0x4d7d, {0xa4, 0x36, 0xa1, 0x80, 0x60, 0xf5, 0xe1, 0x81}};
inline constexpr GUID kSchemePickerPreservedKeyGuid{
    0x1d0ad9c1, 0x4306, 0x4d90, {0x98, 0x24, 0x0e, 0xef, 0x22, 0x46, 0xb9, 0x06}};
inline constexpr GUID kGameScenePreservedKeyGuid{
    0xe022b88c, 0x04d1, 0x4e1e, {0xb1, 0xfc, 0x93, 0x90, 0x37, 0xd3, 0x66, 0xbe}};
inline constexpr LANGID kSimplifiedChinese = 0x0804;

class TextService final : public ITfTextInputProcessorEx,
                          public ITfKeyEventSink,
                          public ITfThreadMgrEventSink,
                          public ITfThreadFocusSink,
                          public ITfCompartmentEventSink {
public:
    TextService() noexcept;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    HRESULT STDMETHODCALLTYPE Activate(ITfThreadMgr* thread_manager, TfClientId client_id) override;
    HRESULT STDMETHODCALLTYPE ActivateEx(ITfThreadMgr* thread_manager,
                                         TfClientId client_id,
                                         DWORD flags) override;
    HRESULT STDMETHODCALLTYPE Deactivate() override;

    HRESULT STDMETHODCALLTYPE OnSetFocus(BOOL foreground) override;
    HRESULT STDMETHODCALLTYPE OnTestKeyDown(ITfContext* context,
                                            WPARAM key,
                                            LPARAM flags,
                                            BOOL* eaten) override;
    HRESULT STDMETHODCALLTYPE OnKeyDown(ITfContext* context,
                                        WPARAM key,
                                        LPARAM flags,
                                        BOOL* eaten) override;
    HRESULT STDMETHODCALLTYPE OnTestKeyUp(ITfContext* context,
                                          WPARAM key,
                                          LPARAM flags,
                                          BOOL* eaten) override;
    HRESULT STDMETHODCALLTYPE OnKeyUp(ITfContext* context,
                                      WPARAM key,
                                      LPARAM flags,
                                      BOOL* eaten) override;
    HRESULT STDMETHODCALLTYPE OnPreservedKey(ITfContext* context,
                                             REFGUID guid,
                                             BOOL* eaten) override;

    HRESULT STDMETHODCALLTYPE OnInitDocumentMgr(ITfDocumentMgr* document_manager) override;
    HRESULT STDMETHODCALLTYPE OnUninitDocumentMgr(ITfDocumentMgr* document_manager) override;
    HRESULT STDMETHODCALLTYPE OnSetFocus(ITfDocumentMgr* document_manager,
                                         ITfDocumentMgr* previous_document_manager) override;
    HRESULT STDMETHODCALLTYPE OnPushContext(ITfContext* context) override;
    HRESULT STDMETHODCALLTYPE OnPopContext(ITfContext* context) override;

    HRESULT STDMETHODCALLTYPE OnSetThreadFocus() override;
    HRESULT STDMETHODCALLTYPE OnKillThreadFocus() override;

    HRESULT STDMETHODCALLTYPE OnChange(REFGUID guid) override;

private:
    friend class LanguageBarItem;
    friend class SelectionAssistant;
    friend class ZeroCandidate;
#ifdef OWO_TSF_TEST_ACCESS
    friend struct ExpandedCandidateTestAccess;
    friend struct WubiCommitTestAccess;
    friend struct SelectionAssistantTestAccess;
#endif
    struct CandidatePreviewRow {
        std::vector<std::wstring> candidates;
        std::vector<std::uint64_t> groups;
    };
    struct CandidateResult {
        std::uint64_t request_id{};
        std::uint64_t generation{};
        std::uint64_t page{};
        bool has_more{};
        bool expanded{};
        std::uint64_t page_size{7};
        bool preserve_paging{};
        bool request_failed{};
        bool refinement_pending{};
        bool symbol_preview{};
        std::wstring failure_detail;
        std::wstring segmented_input;
        std::vector<std::wstring> candidates;
        std::vector<std::uint64_t> candidate_consumed;
        std::vector<std::uint64_t> candidate_groups;
        std::vector<CandidatePreviewRow> following_previews;
    };
    struct AgentResult {
        std::uint64_t request_id{};
        std::uint64_t generation{};
        agent::Response response;
    };
    struct PendingRequest {
        std::uint8_t type{};
        std::uint64_t request_id{};
        std::uint64_t generation{};
        std::uint64_t page{};
        std::wstring input;
        bool expanded{};
        bool correction_enabled{true};
        std::wstring feedback_input;
        std::wstring language_context;
        agent::ApplicationContext application_context;
        std::chrono::steady_clock::time_point queued_at{std::chrono::steady_clock::now()};
        bool defer_expensive_candidates{};
        bool symbol_composition{};
        std::vector<std::uint64_t> manual_breaks;
        std::string input_scheme;
        bool composition_complete{true};
    };
    enum class HitKind : std::uint8_t {
        pinyin_cursor,
        candidate,
        zero_candidate,
        candidate_page,
        previous_page,
        next_page,
        toggle_expanded,
        unicode_toggle,
        unicode_category,
        unicode_item,
    };
    struct HitTarget {
        HitKind kind{HitKind::candidate};
        std::size_t candidate_index{};

        bool operator==(const HitTarget&) const = default;
    };
    struct HitRegion {
        RECT bounds{};
        HitTarget target;
    };

    virtual ~TextService();
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    static LRESULT CALLBACK keyboard_hook_proc(int code, WPARAM key, LPARAM flags);
    static LRESULT CALLBACK scheme_keyboard_proc(int code, WPARAM message, LPARAM data);
    void sync_scheme_keyboard_hook() noexcept;
    void stop_scheme_keyboard_hook() noexcept;
    [[nodiscard]] bool has_scheme_keyboard_focus(HWND foreground) const noexcept;
    GameWindowDetector game_detector_;
    HWND game_foreground_{};
    bool game_input_scene_{};
    bool game_typing_only_{}; // sticky privacy boundary for this chat scene
    unsigned game_chat_reported_{}; // one metadata-only marker per missing prerequisite/scene
#ifdef OWO_TSF_TEST_ACCESS
    HWND test_game_typing_surface_{};
#endif
    [[nodiscard]] HWND game_typing_surface() const noexcept;
    std::function<HWND()> game_write_check(ITfContext* context);
    bool game_keyboard_focus_{true};
    WPARAM game_gesture_key_{};
    // Paired queue events for keys actually consumed here, never a key history.
    // The extended flag distinguishes e.g. keypad Enter from main Enter.
    std::bitset<512> game_owned_keys_;
    bool game_dispatch_in_progress_{};
    bool dispatch_game_queue_key(WPARAM key, LPARAM flags);
    HRESULT handle_key_down(ITfContext* context, WPARAM key, LPARAM flags, BOOL* eaten);
    bool game_scene_transition_{};
    UINT_PTR game_session_epoch_{};
    bool game_probe_running_{}, game_overlay_was_blocked_{};
    GameSceneNoticeLifetime game_notice_lifetime_;
    std::filesystem::path game_config_file_;
    ULONGLONG game_config_check_after_{};
    FILETIME game_config_write_time_{};
    void poll_game_config_change();
    std::string before_game_scheme_, before_game_last_composing_;
    bool before_game_keyboard_closed_{};
    [[nodiscard]] bool game_scene_active() const noexcept { return game_foreground_ != nullptr; }
    [[nodiscard]] bool game_operation() const noexcept { return game_scene_active() && !game_input_scene_; }
    [[nodiscard]] bool game_overlays_blocked() const noexcept { return game_scene_active() && game_detector_.system_exclusive(); }
    void refresh_game_scene(bool force = false);
    void set_game_foreground(HWND game);
    void toggle_game_scene(HWND expected);
    // nullopt: dispatch normally; false: pass straight to host; true: owned by game gesture.
    std::optional<bool> route_game_key(WPARAM key, LPARAM flags, bool released, bool test_only);
    HRESULT initialize_windows();
    void destroy_windows() noexcept;
    HRESULT initialize_rendering();
    HRESULT ensure_device_resources(SIZE surface_size);
    void discard_device_resources() noexcept;
    void discard_rendering() noexcept;
    void apply_candidate_window_effects() noexcept;
    bool prepare_blurred_candidate_background() noexcept;
    [[nodiscard]] bool present_candidate_surface() noexcept;
    void maintain_candidate_window_order();
    void update_candidate_shadow() noexcept;
    void hide_candidate_windows(bool retire_ui = true) noexcept;
    void update_candidate_placement(bool redraw);
    void advance_candidate_position();
    void poll_candidate_anchor();
    [[nodiscard]] std::optional<RECT> read_uia_candidate_anchor(HWND host);
    bool apply_candidate_anchor(std::optional<RECT>, HWND host) noexcept;
    bool publish_candidate_ui();
    void end_candidate_ui() noexcept;
    CandidateUiElement* candidate_ui_{};
    DWORD candidate_ui_id_{};
    ITfUIElementMgr* candidate_ui_manager_{};
    bool candidate_ui_registered_{};
    [[nodiscard]] bool render_candidate_window();
    [[nodiscard]] SIZE desired_candidate_window_size() const;
    [[nodiscard]] std::wstring_view candidate_display_text(std::wstring_view text, std::size_t row_index) const;
    struct PreviewContainerLayout {
        float left{}, top{}, right{}, bottom{};
        std::vector<float> row_heights;
    };
    [[nodiscard]] std::optional<PreviewContainerLayout> layout_following_previews(float width) const;
    void worker_loop(std::stop_token stop_token);
    enum class CandidateRequestReason { composition_edit, page_navigation, retry };
    void queue_candidate_request(CandidateRequestReason reason = CandidateRequestReason::composition_edit);
    void schedule_candidate_request(CandidateRequestReason reason);
    [[nodiscard]] bool candidate_page_navigation_pending() const noexcept {
        return candidate_request_pending_ || candidate_refinement_pending_;
    }
    [[nodiscard]] bool is_agent_mode() const noexcept;
    bool check_agent_window(agent::Action action);
    void choose_agent_window_trust(bool accept);
    void queue_agent_action(agent::Action action, std::string command_id = {},
                            std::uint32_t page = 0,
                            std::uint64_t task_revision = 0,
                            std::vector<agent::SlotUpdate> slot_updates = {});
    bool select_agent_command(std::size_t index);
    void apply_agent_task(const agent::TaskDraft& task);
    void cancel_agent_session();
    void handle_agent_result(AgentResult* result);
    [[nodiscard]] std::wstring agent_preview_text() const;
    void queue_commit_feedback(std::wstring candidate, std::wstring input,
                               std::wstring context);
    void queue_input_completed();
    void queue_agent_context(std::wstring text);
    void rotate_agent_context();
    void append_language_context(std::wstring_view text);
    void refresh_shortcut_config(bool force = false);
    void refresh_candidate_theme(bool force = false);
    void toggle_unicode_palette();
    void change_unicode_palette_page(int direction);
    void scroll_unicode_palette_rows(int rows);
    void scroll_unicode_categories(float dip_delta);
    HRESULT commit_unicode_item_from_window(std::size_t item_index);
    void sync_preserved_language_key();
    void clear_preserved_language_key() noexcept;
    void initialize_language_compartment();
    void uninitialize_language_compartment() noexcept;
    [[nodiscard]] std::optional<bool> system_language_mode() const;
    HRESULT apply_language_mode(bool chinese, ITfContext* context);
    HRESULT switch_input_scheme(std::string target, ITfContext* context);
    [[nodiscard]] std::string next_input_scheme(std::string_view current, bool composition_only = false) const;
    void activate_input_scheme(std::string target);
    void apply_plugin_scheme_shortcuts(bool force);
    bool scheme_selection_allowed(ITfContext*, TfEditCookie) const;
    void initialize_language_bar();
    void uninitialize_language_bar() noexcept;
    void update_language_bar() noexcept;
    [[nodiscard]] bool shortcut_matches(const std::vector<std::string>& shortcuts,
                                        WPARAM key) const;
    void handle_candidate_result(CandidateResult* result);
    void update_candidate_window();
    void move_pinyin_cursor(int direction);
    void move_pinyin_cursor_from_shortcut(int direction, WPARAM key, LPARAM flags);
    [[nodiscard]] WPARAM pinyin_cursor_hold_key() const noexcept;
    [[nodiscard]] bool pinyin_cursor_hold_available() const noexcept;
    void cancel_pinyin_cursor_hold() noexcept;
    void observe_pinyin_cursor_hold_key(WPARAM key, LPARAM flags) noexcept;
    void poll_pinyin_cursor_hold();
    HRESULT move_document_caret(ITfContext* context, WPARAM key, bool select);
    [[nodiscard]] bool has_composition() const noexcept;
    [[nodiscard]] std::wstring staged_text() const;
    [[nodiscard]] std::wstring composition_preview() const;
    void sync_inline_preedit();
    [[nodiscard]] bool candidate_preview_visible() const noexcept;
    [[nodiscard]] float zero_candidate_width(std::wstring_view text) const;
    Microsoft::WRL::ComPtr<InlinePreedit> inline_preedit_;
    [[nodiscard]] std::size_t composition_cursor() const noexcept;
    void set_composition_cursor(std::size_t cursor);
    void restore_staged_suffix(std::size_t first);
    void insert_composition_character(wchar_t character, bool manual_break = false);
    void consume_manual_breaks(std::size_t count);
    [[nodiscard]] bool symbol_composition_enabled() const noexcept;
    [[nodiscard]] bool apostrophe_is_separator() const noexcept;
    [[nodiscard]] std::optional<std::wstring> composition_symbol_for_key(WPARAM key, bool advance = false);
    [[nodiscard]] std::optional<std::size_t> candidate_number_slot(WPARAM key) const noexcept;
    HRESULT commit_pending_composition(ITfContext* context);
    void commit_pending_on_focus_loss();
    void move_candidate_page_from_shortcut(int direction);
    void change_candidate_page(int direction);
    void scroll_expanded_candidates(int rows);
    void set_candidates_expanded(bool expanded);
    void move_expanded_page(int direction);
    [[nodiscard]] std::optional<std::size_t> candidate_shortcut_index(std::size_t slot) const;
    [[nodiscard]] std::size_t candidate_page_width() const noexcept;
    [[nodiscard]] float candidate_highlight_scale(bool hovered, bool pressed) const noexcept;
    [[nodiscard]] std::size_t plugin_expanded_block_rows() const noexcept;
    void append_alt_code_digit(unsigned digit);
    void finish_alt_code_preview() noexcept;
    HRESULT commit_alt_code_preview_from_window();
    void change_alt_code_preview_page(int direction);
    void invoke_hit_target(const HitTarget& target);
    void defer_candidate_selection(std::size_t index, ITfContext* context, bool shortcut = false);
    void clear_deferred_candidate_selection() noexcept;
    void defer_punctuation(std::wstring punctuation, ITfContext* context);
    void clear_deferred_punctuation() noexcept;
    [[nodiscard]] std::optional<HitTarget> hit_test(POINT point) const;
    void update_candidate_anchor(ITfContext* context);
    void clear_composition(bool keep_plugin_session = false);
    void reset_learning_chain();
    struct PinyinUndoInput {
        std::wstring input;
        std::vector<std::size_t> manual_breaks;
    };
    [[nodiscard]] std::optional<PinyinUndoInput> collect_candidate_undo_input() const;
    void remember_candidate_undo(ITfContext*, std::optional<PinyinUndoInput>,
                                 std::optional<CandidateUndoEvidence>);
    void clear_candidate_undo() noexcept;
    bool observe_candidate_undo_key(ITfContext*, WPARAM, LPARAM);
    bool candidate_undo_matches_committed();
    void poll_candidate_undo();
    void restore_candidate_undo();
    [[nodiscard]] bool should_eat_key(WPARAM key) const noexcept;
    [[nodiscard]] std::optional<std::wstring> chinese_punctuation_for_key(
        WPARAM key, bool advance_quote_state = false);
    HRESULT commit_candidate(ITfContext* context, std::size_t index,
                             std::wstring_view suffix = {});
    HRESULT stage_agent_candidate(ITfContext* context, std::size_t index);
    HRESULT commit_text(ITfContext* context, std::wstring text, bool* learning_continues = nullptr,
                        std::optional<CandidateUndoEvidence>* undo = nullptr);
    HRESULT commit_raw_input(ITfContext* context);
    HRESULT commit_candidate_from_window(std::size_t index);
    HRESULT toggle_language_mode(ITfContext* context);
    HRESULT toggle_language_mode_from_window();
    bool scheme_picker_binding_enabled() const;
    bool scheme_picker_shortcut(WPARAM key) const;
    [[nodiscard]] bool ctrl_space_switch_enabled() const;
    HRESULT tap_scheme_picker(ITfContext*, HWND foreground = nullptr);
    HRESULT finish_scheme_picker(std::optional<std::size_t> clicked = {});
    void cancel_scheme_picker() noexcept;
    void poll_scheme_picker();
    bool position_scheme_picker(bool scene_notice = false);
    void draw_scheme_picker(HDC, bool scene_notice = false) const;
    void show_game_scene_notice(bool input, HWND game);
    void hide_game_scene_notice() noexcept;
    HWND game_scene_notice_{}, game_scene_notice_host_{};
    bool game_scene_notice_input_{};
    void remember_scheme_indicator(const RECT*);
    HWND scheme_picker_window_{}, scheme_picker_foreground_{};
    ITfContext* scheme_picker_context_{};
    RECT scheme_indicator_rect_{};
    ULONGLONG scheme_indicator_updated_{};
    struct SchemeChoice {
        std::string id;
        std::wstring label;
        std::optional<plugin::InputSchemeIcon> icon;
    };
    InputSchemePicker scheme_picker_;
    bool scheme_picker_escape_suppressed_{};
    std::vector<SchemeChoice> scheme_picker_choices_;
    int scheme_picker_header_{}, scheme_picker_row_{}, scheme_picker_padding_{}, scheme_picker_visible_{};
    std::size_t scheme_picker_first_{};
    UINT scheme_picker_dpi_{96};

    LONG references_{1};
    bool plugin_scheme_selected() const noexcept;
    bool plugin_context_allowed(ITfContext*, bool* pending = nullptr, bool ordinary = false,
                                std::optional<bool>* previous_number = nullptr);
    void prefetch_focused_edit_metadata();
    void queue_focused_edit_prefetch();
    std::unique_ptr<compatibility::UiaTextVerifier> context_verifier_;
    bool focused_edit_prefetch_queued_{};
    bool plugin_context_is_current(ITfContext*) const;
    bool plugin_should_eat_key(ITfContext*, WPARAM, LPARAM);
    HRESULT handle_plugin_key(ITfContext*, WPARAM, LPARAM, BOOL*);
    void poll_plugin_input();
    void poll_plugin_input_locked();
    void apply_pending_plugin_selection();
    bool plugin_read_pending_{};
    ITfContext* plugin_read_context_{}; // borrowed only during DoEditSession
    TfEditCookie plugin_read_cookie_{};
    void finish_plugin_input_on_ui();
    void queue_plugin_compose();
    void select_plugin_candidate(std::size_t, bool defer = false,
                                 std::optional<std::size_t> shortcut_slot = {});
    void change_plugin_page(int);
    void sync_plugin_display();
    void reset_plugin_input();
    void commit_plugin_text(std::wstring, bool selected, std::string next_scheme = {});
    // Explicitly selected, independently authorized plugin scheme path.
    InputMethodDocumentSession plugin_input_document_;
    std::unique_ptr<ipc::InputMethodAsyncClient> plugin_input_client_;
    ITfContext* plugin_input_context_{nullptr};
    ITfRange* plugin_input_selection_{nullptr};
    ITfContext* plugin_replay_context_{nullptr};
    ITfRange* plugin_replay_selection_{nullptr};
    std::uint64_t plugin_replay_generation_{};
    bool plugin_input_needs_compose_{};
    std::string plugin_switch_after_commit_;
    ULONGLONG plugin_commit_deadline_{};
    std::optional<engine::InputMethodDescriptor> plugin_input_descriptor_;
    std::future<ipc::InputMethodClientResult> plugin_input_future_;
    std::future<ipc::InputMethodClientResult> plugin_commit_future_;
    std::optional<engine::InputMethodRequest> plugin_commit_request_;
    unsigned plugin_commit_retries_{};
    std::string plugin_input_session_;
    std::uint64_t plugin_input_request_id_{};
    struct PluginPendingSelection { std::size_t index; std::wstring input; std::uint64_t generation, page;
        bool expanded; std::size_t selected_page; std::optional<std::size_t> shortcut_slot; };
    std::optional<PluginPendingSelection> plugin_pending_selection_;
    bool plugin_input_opening_{}, plugin_input_committing_{};
    struct PluginDeferredKey { WPARAM key; LPARAM flags; BYTE state[256]; };
    std::deque<PluginDeferredKey> plugin_deferred_keys_;
    ITfThreadMgr* thread_manager_{nullptr};
    TfClientId client_id_{TF_CLIENTID_NULL};
    DWORD thread_manager_event_sink_cookie_{TF_INVALID_COOKIE};
    DWORD thread_focus_sink_cookie_{TF_INVALID_COOKIE};
    DWORD language_compartment_sink_cookie_{TF_INVALID_COOKIE};
    HWND message_window_{nullptr};
    HWND candidate_shadow_window_{nullptr};
    HWND candidate_window_{nullptr};
    PinyinCursorHold pinyin_cursor_hold_;
    HWND pinyin_cursor_hold_focus_{};
    HWND pinyin_cursor_hold_foreground_{};
    bool candidate_resize_in_progress_{};
    POINT candidate_present_position_{};
    SIZE candidate_present_size_{};
    SIZE candidate_content_size_{};
    HMONITOR candidate_placement_monitor_{};
    RECT candidate_work_area_{}, candidate_motion_area_{};
    CandidatePositionMotion candidate_position_motion_;
    bool candidate_motion_timer_{};
    bool candidate_order_timer_{};
    bool candidate_present_geometry_valid_{};
    bool candidate_present_expanded_{};
    HHOOK keyboard_hook_{nullptr};
    HHOOK scheme_keyboard_hook_{};
    bool scheme_physical_space_captured_{};
    bool language_space_key_suppressed_{false};
    std::uint16_t alt_code_numpad_down_mask_{0};
    LanguageBarItem* language_bar_item_{nullptr};
    ID2D1Factory* d2d_factory_{nullptr};
    IDWriteFactory* dwrite_factory_{nullptr};
    IDWriteTextFormat* input_text_format_{nullptr};
    IDWriteTextFormat* candidate_text_format_{nullptr};
    IDWriteTextFormat* label_text_format_{nullptr};
    ID2D1DCRenderTarget* render_target_{nullptr};
    HDC layered_surface_dc_{nullptr};
    HBITMAP layered_surface_bitmap_{nullptr};
    HGDIOBJ layered_surface_previous_bitmap_{nullptr};
    void* layered_surface_pixels_{nullptr};
    SIZE layered_surface_size_{};
    std::vector<std::uint32_t> blurred_candidate_background_;
    BackdropSnapshot clean_candidate_background_;
    SIZE candidate_shadow_surface_size_{};
    owo::plugin::CandidateTheme candidate_shadow_theme_{};
    bool candidate_shadow_surface_valid_{false};
    std::optional<RECT> candidate_shadow_clip_;
    ID2D1SolidColorBrush* background_brush_{nullptr};
    ID2D1SolidColorBrush* border_brush_{nullptr};
    ID2D1SolidColorBrush* divider_brush_{nullptr};
    ID2D1SolidColorBrush* text_brush_{nullptr};
    ID2D1SolidColorBrush* secondary_text_brush_{nullptr};
    ID2D1SolidColorBrush* preview_text_brush_{nullptr};
    ID2D1SolidColorBrush* accent_brush_{nullptr};
    ID2D1SolidColorBrush* highlight_brush_{nullptr};
    ID2D1SolidColorBrush* strict_accent_brush_{nullptr};
    ID2D1SolidColorBrush* candidate_badge_brush_{nullptr};
    ID2D1SolidColorBrush* selected_page_brush_{nullptr};
    ID2D1SolidColorBrush* hover_brush_{nullptr};
    ID2D1SolidColorBrush* pressed_brush_{nullptr};
    ID2D1SolidColorBrush* button_background_brush_{nullptr};
    ID2D1SolidColorBrush* button_border_brush_{nullptr};
    ID2D1SolidColorBrush* button_text_brush_{nullptr};
    ID2D1SolidColorBrush* caret_brush_{nullptr};
    struct StagedCandidate {
        std::wstring text;
        std::wstring source_input;
        std::vector<std::size_t> manual_breaks;
    };
    std::wstring input_buffer_;
    struct CandidateUndoRecord {
        Microsoft::WRL::ComPtr<ITfContext> context;
        PinyinUndoInput pinyin;
        CandidateUndoEvidence evidence;
        std::uint64_t expires{};
        std::uint64_t generation{};
    };
    std::optional<CandidateUndoRecord> candidate_undo_;
    std::uint64_t candidate_undo_probe_until_{};
    std::uint64_t candidate_undo_ticket_{};
    bool candidate_undo_read_pending_{};
    bool undo_preview_in_window_{};
    std::vector<std::size_t> manual_breaks_;
    std::size_t input_cursor_{0};
    std::vector<StagedCandidate> staged_candidates_;
    std::size_t staged_cursor_{0};
    CompositionLearningChain learning_chain_;
    ITfContext* learning_document_{nullptr};
    ITfRange* learning_insertion_end_{nullptr};
    std::wstring recent_language_context_;
    std::wstring recent_agent_context_;
    std::wstring recent_language_input_;
    std::wstring segmented_input_;
    std::vector<std::wstring> candidates_;
    std::vector<std::uint64_t> candidate_consumed_;
    std::vector<std::uint64_t> candidate_groups_;
    std::vector<CandidatePreviewRow> following_previews_;
    bool candidate_symbol_preview_{};
    std::string agent_session_id_;
    Microsoft::WRL::ComPtr<ITfContext> agent_trust_context_;
    EditWindowIdentity agent_trust_window_{};
    bool agent_trust_pending_{};
    std::string agent_context_id_;
    agent::Status agent_status_{agent::Status::agent_mode};
    std::wstring agent_message_;
    std::wstring agent_executing_command_;
    std::wstring agent_last_submitted_pinyin_;
    std::string agent_last_request_id_;
    std::uint64_t agent_state_revision_{};
    agent::TaskDraft agent_task_;
    std::vector<agent::Command> agent_commands_;
    bool agent_request_submitted_{false};
    bool agent_request_pending_{false};
    bool agent_response_visible_{false};
    std::wstring candidate_failure_detail_;
    std::vector<HitRegion> hit_regions_;
    std::optional<HitTarget> hovered_target_;
    std::optional<HitTarget> pressed_target_;
    std::optional<std::wstring> deferred_candidate_text_;
    std::optional<std::pair<std::size_t, std::size_t>> deferred_expanded_choice_;
    ITfContext* deferred_candidate_context_{nullptr};
    std::optional<std::wstring> deferred_punctuation_;
    ITfContext* deferred_punctuation_context_{nullptr};
    std::uint64_t context_generation_{0};
    std::uint64_t next_request_id_{1};
    std::uint64_t active_candidate_request_id_{0};
    std::uint64_t diagnostic_input_started_us_{};
    std::atomic<std::uint64_t> latest_candidate_request_id_{0};
    HANDLE candidate_cancellation_event_{nullptr};
    std::vector<HANDLE> retired_cancellation_events_;
    std::uint64_t candidate_page_{0};
    std::uint64_t candidate_page_size_{7};
    bool has_more_candidates_{false};
    bool candidate_request_pending_{false};
    bool candidate_refinement_pending_{false};
    int deferred_page_direction_{0};
    bool candidate_request_failed_{false};
    std::uint8_t candidate_retry_count_{0};
    bool candidates_expanded_{false};
    ExpandedCandidatePages expanded_pages_;
    config::ConfigStore shortcut_config_store_;
    std::string scheme_shortcut_identity_, scheme_shortcut_defaults_, scheme_shortcut_overrides_;
    ULONGLONG next_scheme_shortcut_read_{};
    bool scheme_shortcuts_scoped_{};
    bool scheme_word_typing_{};
    std::optional<config::SchemePresentation> scheme_presentation_;
    bool scheme_inline_sync_queued_{};
    std::string scheme_plugin_label_;
    std::optional<plugin::InputSchemeIcon> scheme_plugin_icon_;
    ULONGLONG scheme_word_idle_deadline_{};
    std::string saved_input_scheme_;
    std::string last_composing_scheme_;
    config::AppConfig shortcut_config_;
    ULONGLONG next_shortcut_config_refresh_{0};
    bool shortcut_config_initialized_{false};
    plugin::CandidateTheme candidate_theme_{};
    bool candidate_light_palette_{};
    std::string candidate_theme_source_;
    plugin::UnicodePalette unicode_palette_{};
    std::string unicode_palette_source_;
    bool unicode_palette_visible_{false};
    std::size_t unicode_category_index_{0};
    std::size_t unicode_scroll_row_{0};
    float unicode_category_scroll_offset_dip_{0.0F};
    POINT unicode_hover_point_{};
    ULONGLONG next_candidate_theme_refresh_{0};
    std::vector<std::string> preserved_language_shortcuts_;
    std::vector<std::string> preserved_game_shortcuts_;
    std::vector<TF_PRESERVEDKEY> game_chords_;
    struct PreservedSchemeKey { TF_PRESERVEDKEY key; GUID guid; };
    std::vector<PreservedSchemeKey> preserved_language_keys_;
    bool preserved_scheme_picker_enabled_{};
    bool correction_enabled_{true};
    bool chinese_mode_{true};
    bool system_keyboard_closed_{};
    bool chinese_punctuation_enabled_{true};
    bool single_quote_open_{true};
    bool double_quote_open_{true};
    bool foreground_focus_{true};
    struct AltCodePreviewItem {
        std::wstring code;
        std::wstring result;
        bool strict{};
    };
    bool alt_code_preview_active_{false};
    std::wstring alt_code_digits_;
    std::vector<AltCodePreviewItem> alt_code_preview_items_;
    std::size_t alt_code_preview_page_{0};
    std::optional<RECT> candidate_anchor_;
    HWND candidate_anchor_host_{};
    ULONGLONG candidate_anchor_stamp_{};
    bool candidate_anchor_probe_pending_{};
    std::uint64_t candidate_anchor_ticket_{};
    std::mutex request_mutex_;
    std::condition_variable_any request_ready_;
    std::optional<PendingRequest> pending_request_;
    std::deque<PendingRequest> feedback_requests_;
    std::jthread worker_;
    SelectionAssistant selection_assistant_{*this};
    ZeroCandidate zero_candidate_{*this};
};

HRESULT create_text_service(REFIID iid, void** object);
void increment_server_lock() noexcept;
void decrement_server_lock() noexcept;
[[nodiscard]] long server_lock_count() noexcept;

}  // namespace owo::tsf
