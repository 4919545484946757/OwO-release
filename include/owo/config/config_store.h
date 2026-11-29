#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace owo::config {

inline constexpr std::uint32_t kConfigSchemaVersion = 29;
inline constexpr char kDefaultGameModeShortcut[] = "Ctrl+Shift+Space";

// Append-only bit order: each physical ASCII punctuation has its own preference.
inline constexpr std::string_view kChinesePunctuationSources = ",.<>?;:[]{}\\|-_+=`~'\"()!$^";
inline constexpr std::uint32_t kChinesePunctuationAll =
    (std::uint32_t{1} << kChinesePunctuationSources.size()) - 1;
[[nodiscard]] inline bool punctuation_selected(std::uint32_t mask, char source) noexcept {
    const auto index = kChinesePunctuationSources.find(source);
    return index != std::string_view::npos && (mask & (std::uint32_t{1} << index)) != 0;
}

// Persisted reference only, never a grant or filesystem path.
[[nodiscard]] bool is_plugin_input_scheme(std::string_view) noexcept;

struct AppConfig {
    std::string input_scheme{"full_pinyin"};
    // Ordered provider IDs. A leading '!' records a disabled provider; empty
    // retains the legacy selected provider plus the English pass-through.
    std::vector<std::string> input_scheme_order;
    std::uint32_t candidate_page_size{7};
    bool candidate_selection_numpad{false};
    bool syntax_collocation_enabled{false};
    // Stanza is opt-in even if the backend is already running. Neither
    // setting starts, installs, or downloads the backend.
    bool stanza_enabled{false};
    bool stanza_boundary_comparison_enabled{true};
    std::uint32_t candidate_wrap_length{12};
    std::string pinyin_preview_location{"candidate"};
    bool candidate_partition_enabled{true};
    bool candidate_single_character_first_enabled{true};
    bool candidate_immediate_commit_enabled{true};
    bool focus_loss_commit_enabled{false};
    bool candidate_undo_enabled{true};
    std::string candidate_fallback_position{"bottom-right"};
    bool user_learning_enabled{true};
    std::uint32_t user_learning_sensitivity{10};
    bool user_lexicon_completion_enabled{true};
    std::uint32_t user_lexicon_completion_max_syllables{0};
    bool chinese_punctuation_enabled{true};
    bool pinyin_symbol_compatibility_enabled{true};
    bool separator_shortcut_enabled{true};
    std::vector<std::string> separator_shortcuts{"Quote"};
    std::uint32_t chinese_punctuation_mask{kChinesePunctuationAll};
    bool alt_code_preview_enabled{true};
    std::uint32_t alt_code_preview_page_size{4};
    bool alt_code_preview_wheel_enabled{true};
    bool punctuation_shortcut_enabled{false};
    std::vector<std::string> punctuation_shortcuts{};
    bool model_ranking_enabled{false};
    std::uint32_t model_timeout_ms{50};
    // Host-wide selection assistant only, not the leading v of Agent IPC.
    std::vector<std::string> selection_assistant_shortcuts{"V"};
    bool correction_shortcut_enabled{true};
    std::vector<std::string> correction_shortcuts{"Ctrl+Q"};
    bool language_shortcut_enabled{true};
    std::vector<std::string> language_shortcuts{"Ctrl+Space"};
    bool input_scheme_picker_enabled{true};
    // A global preference. The current game scene is ephemeral, not persisted.
    bool game_mode_enabled{true};
    std::vector<std::string> game_mode_shortcuts{kDefaultGameModeShortcut};
    bool raw_input_shortcut_enabled{true};
    std::vector<std::string> raw_input_shortcuts{"Enter"};
    bool cursor_left_shortcut_enabled{true};
    std::vector<std::string> cursor_left_shortcuts{"Left"};
    bool cursor_right_shortcut_enabled{true};
    std::vector<std::string> cursor_right_shortcuts{"Right"};
    bool previous_page_shortcut_enabled{true};
    std::vector<std::string> previous_page_shortcuts{"[", "Minus"};
    bool next_page_shortcut_enabled{true};
    std::vector<std::string> next_page_shortcuts{"]", "Plus"};
    bool expanded_previous_page_shortcut_enabled{true};
    std::vector<std::string> expanded_previous_page_shortcuts{"Up"};
    bool expanded_next_page_shortcut_enabled{true};
    std::vector<std::string> expanded_next_page_shortcuts{"Down"};
    bool text_navigation_shortcut_enabled{false};
    std::vector<std::string> text_navigation_shortcuts{
        "Shift+Left", "Shift+Right", "Shift+Up", "Shift+Down"};
    bool text_navigation_select_enabled{false};
    bool operator==(const AppConfig&) const = default;
};

struct ConfigValidationResult {
    bool ok{};
    std::string diagnostic;
};

struct ConfigParseResult {
    bool ok{};
    AppConfig value;
    std::string diagnostic;
};

struct ConfigIoResult {
    bool success{};
    bool recovered_from_backup{};
    bool used_defaults{};
    bool changed{};
    std::uint64_t generation{};
    std::string diagnostic;
};

[[nodiscard]] ConfigValidationResult validate_config(const AppConfig&);
// 仅用于旧配置迁移：移动原翻页组里的 Up/Down，遇到用户自定义冲突时禁用新动作。
void migrate_expanded_page_shortcuts(AppConfig&);
[[nodiscard]] ConfigParseResult parse_config(std::string_view utf8);
[[nodiscard]] std::string serialize_config(const AppConfig&);

class ConfigStore final {
public:
    /// 首次加载允许从备份恢复；主文件和备份都不可用时返回默认配置及诊断。
    [[nodiscard]] ConfigIoResult load(const std::filesystem::path& path);
    /// 热加载只接受有效主文件；失败时保留当前不可变快照和 generation。
    [[nodiscard]] ConfigIoResult reload();
    /// 严格校验后原子保存；只用有效旧主文件更新备份。
    [[nodiscard]] ConfigIoResult save(const AppConfig& value);
    [[nodiscard]] const AppConfig& snapshot() const noexcept { return current_; }
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

private:
    std::filesystem::path path_;
    AppConfig current_;
    std::uint64_t generation_{};
};

}  // namespace owo::config
