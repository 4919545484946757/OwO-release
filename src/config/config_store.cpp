#include "owo/config/config_store.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

#include <charconv>
#include <algorithm>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <system_error>

namespace owo::config {
namespace {

constexpr std::uintmax_t kMaximumConfigBytes = 16U * 1024U;

bool parse_u32(const std::string_view text, std::uint32_t& output) {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), output);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

bool parse_bool(const std::string_view text, bool& output) {
    if (text == "true") {
        output = true;
        return true;
    }
    if (text == "false") {
        output = false;
        return true;
    }
    return false;
}

bool valid_primary_shortcut_key(const std::string_view key) {
    if (key.size() == 1 && ((key.front() >= 'A' && key.front() <= 'Z') ||
                            (key.front() >= '0' && key.front() <= '9'))) return true;
    constexpr std::string_view named[]{
        "Space", "Enter", "Tab", "Escape", "Backspace", "Delete", "Insert",
        "Home", "End", "PageUp", "PageDown", "Left", "Right", "Up", "Down",
        "[", "]", "Minus", "Plus", "Comma", "Period", "Slash", "Semicolon",
        "Quote", "Backtick", "Backslash"};
    if (std::find(std::begin(named), std::end(named), key) != std::end(named)) return true;
    if (key.size() >= 2 && key.front() == 'F') {
        std::uint32_t number{};
        return parse_u32(key.substr(1), number) && number >= 1 && number <= 24;
    }
    return false;
}

bool valid_shortcut(const std::string_view shortcut) {
    if (shortcut.empty() || shortcut.size() > 64) return false;
    bool control = false;
    bool alt = false;
    bool shift = false;
    std::string_view primary;
    std::size_t offset = 0;
    while (offset < shortcut.size()) {
        const auto separator = shortcut.find('+', offset);
        const auto token = shortcut.substr(
            offset, separator == std::string_view::npos ? shortcut.size() - offset
                                                        : separator - offset);
        if (token.empty()) return false;
        if (token == "Ctrl") {
            if (control) return false;
            control = true;
        } else if (token == "Alt") {
            if (alt) return false;
            alt = true;
        } else if (token == "Shift") {
            if (shift) return false;
            shift = true;
        } else {
            if (!primary.empty() || !valid_primary_shortcut_key(token)) return false;
            primary = token;
        }
        if (separator == std::string_view::npos) break;
        offset = separator + 1;
    }
    const auto modifier_count = static_cast<unsigned>(control) +
                                static_cast<unsigned>(alt) +
                                static_cast<unsigned>(shift);
    if (primary.empty() && shortcut != "Alt" && modifier_count < 2) return false;
    std::string canonical;
    const auto append = [&canonical](const std::string_view token) {
        if (!canonical.empty()) canonical.push_back('+');
        canonical += token;
    };
    if (control) append("Ctrl");
    if (alt) append("Alt");
    if (shift) append("Shift");
    if (!primary.empty()) append(primary);
    return canonical == shortcut;
}

bool parse_shortcut_list(const std::string_view text, std::vector<std::string>& output) {
    output.clear();
    if (text.empty()) return true;
    std::size_t offset = 0;
    while (offset < text.size()) {
        const auto separator = text.find(';', offset);
        const auto item = text.substr(offset, separator == std::string_view::npos
            ? text.size() - offset : separator - offset);
        if (item.empty()) return false;
        output.emplace_back(item);
        if (separator == std::string_view::npos) break;
        offset = separator + 1;
    }
    return true;
}

std::string serialize_shortcut_list(const std::vector<std::string>& shortcuts) {
    std::string result;
    for (const auto& shortcut : shortcuts) {
        if (!result.empty()) result.push_back(';');
        result += shortcut;
    }
    return result;
}

ConfigParseResult read_config(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) return {false, {}, "configuration file is missing"};
    if (size == 0 || size > kMaximumConfigBytes)
        return {false, {}, "configuration file is empty or too large"};
    std::ifstream input(path, std::ios::binary);
    if (!input) return {false, {}, "cannot open configuration file"};
    std::string bytes(static_cast<std::size_t>(size), '\0');
    if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
        return {false, {}, "cannot read configuration file"};
    return parse_config(bytes);
}

bool write_durable(const std::filesystem::path& path, const std::string_view bytes) {
#ifdef _WIN32
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    std::size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
        const auto remaining = bytes.size() - offset;
        const auto chunk = static_cast<DWORD>((std::min)(remaining,
            static_cast<std::size_t>((std::numeric_limits<DWORD>::max)())));
        DWORD written{};
        if (!WriteFile(file, bytes.data() + offset, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok && !FlushFileBuffers(file)) ok = false;
    CloseHandle(file);
    return ok;
#else
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    output.flush();
    return static_cast<bool>(output);
#endif
}

bool replace_file(const std::filesystem::path& temporary, const std::filesystem::path& target) {
#ifdef _WIN32
    return MoveFileExW(temporary.c_str(), target.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
#else
    std::error_code error;
    std::filesystem::rename(temporary, target, error);
    return !error;
#endif
}

bool game_shortcut_occupied(const AppConfig& value, std::string_view key) {
    const auto has = [key](bool enabled, const auto& keys) {
        return enabled && std::ranges::find(keys, key) != keys.end();
    };
    return has(value.language_shortcut_enabled, value.language_shortcuts) ||
        has(value.correction_shortcut_enabled, value.correction_shortcuts) ||
        has(value.raw_input_shortcut_enabled, value.raw_input_shortcuts) ||
        has(value.previous_page_shortcut_enabled, value.previous_page_shortcuts) ||
        has(value.next_page_shortcut_enabled, value.next_page_shortcuts) ||
        has(value.expanded_previous_page_shortcut_enabled, value.expanded_previous_page_shortcuts) ||
        has(value.expanded_next_page_shortcut_enabled, value.expanded_next_page_shortcuts) ||
        has(value.cursor_left_shortcut_enabled, value.cursor_left_shortcuts) ||
        has(value.cursor_right_shortcut_enabled, value.cursor_right_shortcuts) ||
        has(value.separator_shortcut_enabled, value.separator_shortcuts) ||
        has(value.punctuation_shortcut_enabled, value.punctuation_shortcuts) ||
        has(value.text_navigation_shortcut_enabled, value.text_navigation_shortcuts) ||
        has(true, value.selection_assistant_shortcuts);
}

}  // namespace

bool is_plugin_input_scheme(std::string_view value) noexcept {
    if (!value.starts_with("plugin:")) return false;
    value.remove_prefix(7);
    const auto slash = value.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 == value.size() ||
        value.size() > 193 || value.find('/', slash + 1) != std::string_view::npos) return false;
    const auto valid = [](std::string_view id) {
        return id.size() <= 96 && id.front() != '.' && id.back() != '.' &&
            id.find("..") == std::string_view::npos && std::all_of(id.begin(), id.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
            });
    };
    return valid(value.substr(0, slash)) && valid(value.substr(slash + 1));
}

void migrate_expanded_page_shortcuts(AppConfig& value) {
    const auto move_key = [](bool& enabled, std::vector<std::string>& keys,
                              bool& expanded_enabled, const std::string& key) {
        if (std::find(keys.begin(), keys.end(), key) != keys.end()) {
            expanded_enabled = enabled;
            std::erase(keys, key);
            if (keys.empty()) enabled = false;
        }
    };
    move_key(value.previous_page_shortcut_enabled, value.previous_page_shortcuts,
             value.expanded_previous_page_shortcut_enabled, "Up");
    move_key(value.next_page_shortcut_enabled, value.next_page_shortcuts,
             value.expanded_next_page_shortcut_enabled, "Down");
    const auto used = [&value](const std::string& key) {
        const auto contains = [&key](bool enabled, const auto& keys) {
            return enabled && std::find(keys.begin(), keys.end(), key) != keys.end();
        };
        return contains(value.correction_shortcut_enabled, value.correction_shortcuts) ||
            contains(value.language_shortcut_enabled, value.language_shortcuts) ||
            contains(value.raw_input_shortcut_enabled, value.raw_input_shortcuts) ||
            contains(value.cursor_left_shortcut_enabled, value.cursor_left_shortcuts) ||
            contains(value.cursor_right_shortcut_enabled, value.cursor_right_shortcuts) ||
            contains(value.previous_page_shortcut_enabled, value.previous_page_shortcuts) ||
            contains(value.next_page_shortcut_enabled, value.next_page_shortcuts) ||
            contains(value.punctuation_shortcut_enabled, value.punctuation_shortcuts);
    };
    if (used("Up")) value.expanded_previous_page_shortcut_enabled = false;
    if (used("Down")) value.expanded_next_page_shortcut_enabled = false;
}

ConfigValidationResult validate_config(const AppConfig& value) {
    if (value.pinyin_preview_location != "candidate" && value.pinyin_preview_location != "input")
        return {false, "pinyin_preview_location must be candidate or input"};
    if (value.chinese_punctuation_mask & ~kChinesePunctuationAll)
        return {false, "chinese_punctuation_mask contains unknown punctuation bits"};
    const auto valid_scheme = [](std::string_view id) {
        return id == "full_pinyin" || id == "exact_code" || id == "english" || is_plugin_input_scheme(id);
    };
    if (!valid_scheme(value.input_scheme)) return {false, "invalid input_scheme"};
    if (value.input_scheme_order.size() > 32) return {false, "too many input schemes"};
    std::vector<std::string_view> scheme_ids;
    std::string_view first_enabled;
    for (std::string_view entry : value.input_scheme_order) {
        const bool disabled = entry.starts_with('!');
        if (disabled) entry.remove_prefix(1);
        if (!valid_scheme(entry) || std::ranges::find(scheme_ids, entry) != scheme_ids.end())
            return {false, "invalid or duplicate input scheme in order"};
        scheme_ids.push_back(entry);
        if (!disabled && first_enabled.empty()) first_enabled = entry;
    }
    if (!value.input_scheme_order.empty() && first_enabled != value.input_scheme)
        return {false, "input_scheme must be the first enabled scheme"};
    if (value.candidate_page_size < 1 || value.candidate_page_size > 9)
        return {false, "candidate_page_size must be between 1 and 9"};
    if (value.candidate_wrap_length < 4 || value.candidate_wrap_length > 64)
        return {false, "candidate_wrap_length must be between 4 and 64"};
    if (value.candidate_fallback_position != "bottom-right" && value.candidate_fallback_position != "bottom-left" &&
        value.candidate_fallback_position != "top-right" && value.candidate_fallback_position != "top-left")
        return {false, "candidate_fallback_position must be a screen corner"};
    if (value.alt_code_preview_page_size < 2 ||
        value.alt_code_preview_page_size > 10)
        return {false, "alt_code_preview_page_size must be between 2 and 10"};
    if (value.user_learning_sensitivity < 1 || value.user_learning_sensitivity > 10)
        return {false, "user_learning_sensitivity must be between 1 and 10"};
    if (value.user_lexicon_completion_max_syllables > 8)
        return {false, "user_lexicon_completion_max_syllables must be between 0 and 8"};
    if (value.model_timeout_ms < 5 || value.model_timeout_ms > 500)
        return {false, "model_timeout_ms must be between 5 and 500"};
    const auto valid_list = [](const bool enabled,
                               const std::vector<std::string>& shortcuts) {
        return (!enabled || !shortcuts.empty()) && shortcuts.size() <= 16 &&
            std::all_of(shortcuts.begin(), shortcuts.end(), valid_shortcut);
    };
    if (!valid_list(value.correction_shortcut_enabled, value.correction_shortcuts) ||
        !valid_list(value.language_shortcut_enabled, value.language_shortcuts) ||
        !valid_list(value.raw_input_shortcut_enabled, value.raw_input_shortcuts) ||
        !valid_list(value.cursor_left_shortcut_enabled, value.cursor_left_shortcuts) ||
        !valid_list(value.cursor_right_shortcut_enabled, value.cursor_right_shortcuts) ||
        !valid_list(value.previous_page_shortcut_enabled, value.previous_page_shortcuts) ||
        !valid_list(value.next_page_shortcut_enabled, value.next_page_shortcuts) ||
        !valid_list(value.expanded_previous_page_shortcut_enabled, value.expanded_previous_page_shortcuts) ||
        !valid_list(value.expanded_next_page_shortcut_enabled, value.expanded_next_page_shortcuts) ||
        !valid_list(false, value.text_navigation_shortcuts) ||
        !valid_list(value.punctuation_shortcut_enabled, value.punctuation_shortcuts) ||
        !valid_list(value.separator_shortcut_enabled, value.separator_shortcuts))
        return {false, "shortcut list must contain canonical key or modifier combinations"};
    if (!valid_list(true, value.selection_assistant_shortcuts))
        return {false, "selection assistant shortcut requires a canonical primary key"};
    if (!valid_list(value.game_mode_enabled, value.game_mode_shortcuts))
        return {false, "game mode shortcut requires a canonical key combination"};
    std::set<std::string_view> game_shortcuts;
    for (std::string_view key : value.game_mode_shortcuts) {
        const auto primary = key.substr(key.rfind('+') + 1);
        if (!valid_primary_shortcut_key(primary) || primary.starts_with("F0") ||
            key == "Ctrl+Z" || !game_shortcuts.insert(key).second)
            return {false, "game mode shortcuts must be unique and contain a non-modifier primary key other than Undo"};
        if (value.game_mode_enabled && game_shortcut_occupied(value, key))
            return {false, "game mode shortcut conflicts with an enabled input shortcut"};
    }
    std::set<std::string_view> selection_shortcuts;
    for (const std::string_view shortcut : value.selection_assistant_shortcuts) {
        const auto separator = shortcut.rfind('+');
        const auto primary = separator == shortcut.npos ? shortcut : shortcut.substr(separator + 1);
        if (!valid_primary_shortcut_key(primary) || (primary.size() > 1 && primary.starts_with("F0")))
            return {false, "selection assistant shortcut requires a non-modifier key"};
        if (!selection_shortcuts.insert(shortcut).second)
            return {false, "selection assistant shortcuts must be unique"};
        // Undo must always reach the host editor. Configured Ctrl+Space is
        // intercepted by the global input-scheme gesture before this action.
        if (shortcut == "Ctrl+Z" || (shortcut == "Ctrl+Space" && value.language_shortcut_enabled &&
            std::ranges::find(value.language_shortcuts, shortcut) != value.language_shortcuts.end()))
            return {false, "selection assistant shortcut is reserved for Undo or input-scheme switching"};
    }
    if (value.separator_shortcut_enabled && value.punctuation_shortcut_enabled)
        for (const auto& key : value.separator_shortcuts)
            if (std::find(value.punctuation_shortcuts.begin(), value.punctuation_shortcuts.end(), key) != value.punctuation_shortcuts.end())
                return {false, "enabled shortcuts must be unique"};
    std::set<std::string_view> enabled_shortcuts;
    const auto unique_if_enabled = [&enabled_shortcuts](const bool enabled,
                                                         const std::vector<std::string>& shortcuts) {
        if (!enabled) return true;
        return std::all_of(shortcuts.begin(), shortcuts.end(), [&](const auto& shortcut) {
            return enabled_shortcuts.insert(shortcut).second;
        });
    };
    if (!unique_if_enabled(value.correction_shortcut_enabled, value.correction_shortcuts) ||
        !unique_if_enabled(value.language_shortcut_enabled, value.language_shortcuts) ||
        !unique_if_enabled(value.raw_input_shortcut_enabled, value.raw_input_shortcuts) ||
        !unique_if_enabled(value.cursor_left_shortcut_enabled, value.cursor_left_shortcuts) ||
        !unique_if_enabled(value.cursor_right_shortcut_enabled, value.cursor_right_shortcuts) ||
        !unique_if_enabled(value.previous_page_shortcut_enabled,
                           value.previous_page_shortcuts) ||
        !unique_if_enabled(value.next_page_shortcut_enabled,
                           value.next_page_shortcuts) ||
        !unique_if_enabled(value.expanded_previous_page_shortcut_enabled,
                           value.expanded_previous_page_shortcuts) ||
        !unique_if_enabled(value.expanded_next_page_shortcut_enabled,
                           value.expanded_next_page_shortcuts) ||
        !unique_if_enabled(value.separator_shortcut_enabled, value.separator_shortcuts))
        return {false, "enabled shortcuts must be unique"};
    return {true, {}};
}

ConfigParseResult parse_config(const std::string_view utf8) {
    if (utf8.empty() || utf8.size() > kMaximumConfigBytes)
        return {false, {}, "configuration is empty or too large"};
    if (utf8.size() >= 3 && static_cast<unsigned char>(utf8[0]) == 0xef &&
        static_cast<unsigned char>(utf8[1]) == 0xbb &&
        static_cast<unsigned char>(utf8[2]) == 0xbf)
        return {false, {}, "UTF-8 BOM is forbidden"};
    std::map<std::string, std::string> fields;
    std::size_t offset = 0;
    while (offset < utf8.size()) {
        const auto end = utf8.find('\n', offset);
        auto line = utf8.substr(offset, end == std::string_view::npos ? utf8.size() - offset
                                                                      : end - offset);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) return {false, {}, "blank configuration lines are forbidden"};
        const auto separator = line.find('=');
        if (separator == std::string_view::npos || separator == 0)
            return {false, {}, "invalid configuration field"};
        if (!fields.emplace(std::string(line.substr(0, separator)),
                            std::string(line.substr(separator + 1))).second)
            return {false, {}, "duplicate configuration field"};
        if (end == std::string_view::npos) break;
        offset = end + 1;
        if (offset == utf8.size()) break;
    }
    std::uint32_t version{};
    if (!fields.contains("schema_version") ||
        !parse_u32(fields["schema_version"], version) ||
        (version < 1 || version > kConfigSchemaVersion))
        return {false, {}, "unsupported configuration schema_version"};
    constexpr std::string_view base_required[]{"schema_version", "candidate_page_size",
        "user_learning_enabled", "model_ranking_enabled", "model_timeout_ms"};
    constexpr std::string_view shortcut_required[]{"correction_shortcut_enabled",
        "correction_shortcut", "language_shortcut_enabled", "language_shortcut",
        "raw_input_shortcut_enabled", "raw_input_shortcut"};
    constexpr std::string_view wrap_required[]{"candidate_wrap_length"};
    constexpr std::string_view learning_required[]{"user_learning_sensitivity"};
    constexpr std::string_view partition_required[]{"candidate_partition_enabled"};
    constexpr std::string_view punctuation_required[]{
        "chinese_punctuation_enabled", "punctuation_shortcut_enabled",
        "punctuation_shortcut"};
    constexpr std::string_view alt_code_preview_required[]{
        "alt_code_preview_enabled", "alt_code_preview_page_size",
        "alt_code_preview_wheel_enabled"};
    constexpr std::string_view composition_required[]{
        "candidate_immediate_commit_enabled", "focus_loss_commit_enabled"};
    constexpr std::string_view navigation_required[]{
        "cursor_left_shortcut_enabled", "cursor_left_shortcut",
        "cursor_right_shortcut_enabled", "cursor_right_shortcut",
        "previous_page_shortcut_enabled", "previous_page_shortcut",
        "next_page_shortcut_enabled", "next_page_shortcut"};
    constexpr std::string_view text_navigation_required[]{
        "text_navigation_shortcut_enabled", "text_navigation_shortcut",
        "text_navigation_select_enabled"};
    constexpr std::string_view input_scheme_required[]{"input_scheme"};
    constexpr std::string_view user_completion_required[]{
        "user_lexicon_completion_enabled", "user_lexicon_completion_max_syllables"};
    constexpr std::string_view expanded_navigation_required[]{
        "expanded_previous_page_shortcut_enabled", "expanded_previous_page_shortcut",
        "expanded_next_page_shortcut_enabled", "expanded_next_page_shortcut"};
    constexpr std::string_view symbol_required[]{"pinyin_symbol_compatibility_enabled",
        "separator_shortcut_enabled", "separator_shortcut"};
    const auto expected_size = std::size(base_required) +
                               (version >= 2 ? std::size(shortcut_required) : 0) +
                               (version >= 3 ? std::size(wrap_required) : 0) +
                               (version >= 4 ? std::size(learning_required) : 0) +
                               (version >= 5 ? std::size(navigation_required) : 0) +
                               (version >= 7 ? std::size(partition_required) : 0) +
                               (version >= 8 ? std::size(punctuation_required) : 0) +
                               (version >= 9 ? std::size(alt_code_preview_required) : 0) +
                               (version >= 10 ? std::size(composition_required) : 0) +
                               (version >= 12 ? std::size(text_navigation_required) : 0) +
                               (version >= 13 ? std::size(input_scheme_required) : 0) +
                               (version >= 14 ? std::size(user_completion_required) : 0) +
                               (version >= 15 ? 1 : 0) +
                               (version >= 16 ? 1 : 0) +
                               (version >= 17 ? std::size(expanded_navigation_required) : 0) +
                               (version >= 18 ? std::size(symbol_required) : 0) +
                               (version >= 19 ? 1 : 0) + (version >= 20 ? 1 : 0) +
                               (version >= 21 ? 1 : 0) + (version >= 22 ? 1 : 0) +
                               (version >= 23 ? 1 : 0) + (version >= 24 ? 1 : 0) + (version >= 25 ? 1 : 0) +
                               (version >= 26 ? 1 : 0) + (version >= 27 ? 1 : 0) + (version >= 28 ? 1 : 0) +
                               (version >= 29 ? 2 : 0);
    if (fields.size() != expected_size)
        return {false, {}, "configuration fields are missing or unknown"};
    for (const auto key : base_required)
        if (!fields.contains(std::string(key)))
            return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 2) {
        for (const auto key : shortcut_required)
            if (!fields.contains(std::string(key)))
                return {false, {}, "configuration fields are missing or unknown"};
    }
    if (version >= 3 && !fields.contains("candidate_wrap_length"))
        return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 4 && !fields.contains("user_learning_sensitivity"))
        return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 5) {
        for (const auto key : navigation_required)
            if (!fields.contains(std::string(key)))
                return {false, {}, "configuration fields are missing or unknown"};
    }
    if (version >= 7 && !fields.contains("candidate_partition_enabled"))
        return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 8) for (const auto key : punctuation_required)
        if (!fields.contains(std::string(key)))
            return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 9) for (const auto key : alt_code_preview_required)
        if (!fields.contains(std::string(key)))
            return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 10) for (const auto key : composition_required)
        if (!fields.contains(std::string(key)))
            return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 12) for (const auto key : text_navigation_required)
        if (!fields.contains(std::string(key)))
            return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 13 && !fields.contains("input_scheme"))
        return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 14) for (const auto key : user_completion_required)
        if (!fields.contains(std::string(key)))
            return {false, {}, "configuration fields are missing or unknown"};
    if (version >= 17) for (const auto key : expanded_navigation_required)
        if (!fields.contains(std::string(key)))
            return {false, {}, "configuration fields are missing or unknown"};
    AppConfig value;
    if (version >= 20 && (!fields.contains("input_scheme_order") ||
        (!fields["input_scheme_order"].empty() && !parse_shortcut_list(fields["input_scheme_order"], value.input_scheme_order)) ||
        (version == 20 && value.input_scheme_order.empty())))
        return {false, {}, "input_scheme_order is missing or invalid"};
    if (version >= 21 && (!fields.contains("input_scheme_picker_enabled") ||
        !parse_bool(fields["input_scheme_picker_enabled"], value.input_scheme_picker_enabled)))
        return {false, {}, "input_scheme_picker_enabled is missing or invalid"};
    if (version >= 22 && (!fields.contains("candidate_selection_numpad") ||
        !parse_bool(fields["candidate_selection_numpad"], value.candidate_selection_numpad)))
        return {false, {}, "candidate_selection_numpad is missing or invalid"};
    if (version >= 23 && (!fields.contains("syntax_collocation_enabled") ||
        !parse_bool(fields["syntax_collocation_enabled"], value.syntax_collocation_enabled)))
        return {false, {}, "syntax_collocation_enabled is missing or invalid"};
    if (version >= 24 && (!fields.contains("candidate_undo_enabled") ||
        !parse_bool(fields["candidate_undo_enabled"], value.candidate_undo_enabled)))
        return {false, {}, "candidate_undo_enabled is missing or invalid"};
    if (version >= 25) {
        if (!fields.contains("candidate_fallback_position"))
            return {false, {}, "candidate_fallback_position is missing"};
        value.candidate_fallback_position = fields["candidate_fallback_position"];
    }
    if (version >= 26 && (!fields.contains("stanza_boundary_comparison_enabled") ||
        !parse_bool(fields["stanza_boundary_comparison_enabled"], value.stanza_boundary_comparison_enabled)))
        return {false, {}, "stanza_boundary_comparison_enabled is missing or invalid"};
    if (version >= 27 && (!fields.contains("stanza_enabled") ||
        !parse_bool(fields["stanza_enabled"], value.stanza_enabled)))
        return {false, {}, "stanza_enabled is missing or invalid"};
    if (version >= 28 && (!fields.contains("selection_assistant_shortcut") ||
        !parse_shortcut_list(fields["selection_assistant_shortcut"], value.selection_assistant_shortcuts)))
        return {false, {}, "selection_assistant_shortcut is missing or invalid"};
    if (version >= 29 && (!fields.contains("game_mode_enabled") || !fields.contains("game_mode_shortcut") ||
        !parse_bool(fields["game_mode_enabled"], value.game_mode_enabled) ||
        !parse_shortcut_list(fields["game_mode_shortcut"], value.game_mode_shortcuts)))
        return {false, {}, "game mode settings are missing or invalid"};
    if (version >= 19) {
        if (!fields.contains("pinyin_preview_location"))
            return {false, {}, "pinyin_preview_location is missing"};
        value.pinyin_preview_location = fields["pinyin_preview_location"];
    }
    if (version >= 18) {
        for (const auto key : symbol_required)
            if (!fields.contains(std::string(key))) return {false, {}, "symbol configuration fields are missing"};
        if (!parse_bool(fields["pinyin_symbol_compatibility_enabled"], value.pinyin_symbol_compatibility_enabled) ||
            !parse_bool(fields["separator_shortcut_enabled"], value.separator_shortcut_enabled) ||
            !parse_shortcut_list(fields["separator_shortcut"], value.separator_shortcuts))
            return {false, {}, "symbol configuration fields are invalid"};
    }
    if (version >= 17 &&
        (!parse_bool(fields["expanded_previous_page_shortcut_enabled"], value.expanded_previous_page_shortcut_enabled) ||
         !parse_shortcut_list(fields["expanded_previous_page_shortcut"], value.expanded_previous_page_shortcuts) ||
         !parse_bool(fields["expanded_next_page_shortcut_enabled"], value.expanded_next_page_shortcut_enabled) ||
         !parse_shortcut_list(fields["expanded_next_page_shortcut"], value.expanded_next_page_shortcuts)))
        return {false, {}, "expanded page shortcut fields are invalid"};
    if (version >= 16 &&
        (!fields.contains("candidate_single_character_first_enabled") ||
         !parse_bool(fields["candidate_single_character_first_enabled"],
                     value.candidate_single_character_first_enabled)))
        return {false, {}, "candidate_single_character_first_enabled is missing or invalid"};
    if (version >= 15 &&
        (!fields.contains("chinese_punctuation_mask") ||
         !parse_u32(fields["chinese_punctuation_mask"], value.chinese_punctuation_mask)))
        return {false, {}, "chinese_punctuation_mask is missing or invalid"};
    if (version >= 13) value.input_scheme = fields["input_scheme"];
    if (version >= 14 &&
        (!parse_bool(fields["user_lexicon_completion_enabled"],
                     value.user_lexicon_completion_enabled) ||
         !parse_u32(fields["user_lexicon_completion_max_syllables"],
                    value.user_lexicon_completion_max_syllables)))
        return {false, {}, "configuration field type is invalid"};
    if (!parse_u32(fields["candidate_page_size"], value.candidate_page_size) ||
        !parse_bool(fields["user_learning_enabled"], value.user_learning_enabled) ||
        !parse_bool(fields["model_ranking_enabled"], value.model_ranking_enabled) ||
        !parse_u32(fields["model_timeout_ms"], value.model_timeout_ms))
        return {false, {}, "configuration field type is invalid"};
    if (version >= 2) {
        if (!parse_bool(fields["correction_shortcut_enabled"],
                        value.correction_shortcut_enabled) ||
            !parse_bool(fields["language_shortcut_enabled"],
                        value.language_shortcut_enabled) ||
            !parse_bool(fields["raw_input_shortcut_enabled"],
                        value.raw_input_shortcut_enabled))
            return {false, {}, "configuration field type is invalid"};
        const auto load_shortcuts = [version](const std::string& text,
                                              std::vector<std::string>& output) {
            if (version < 6) {
                output = {text};
                return true;
            }
            return parse_shortcut_list(text, output);
        };
        if (!load_shortcuts(fields["correction_shortcut"], value.correction_shortcuts) ||
            !load_shortcuts(fields["language_shortcut"], value.language_shortcuts) ||
            !load_shortcuts(fields["raw_input_shortcut"], value.raw_input_shortcuts))
            return {false, {}, "configuration shortcut list is invalid"};
    }
    if (version >= 3 &&
        !parse_u32(fields["candidate_wrap_length"], value.candidate_wrap_length))
        return {false, {}, "configuration field type is invalid"};
    if (version >= 4 &&
        !parse_u32(fields["user_learning_sensitivity"], value.user_learning_sensitivity))
        return {false, {}, "configuration field type is invalid"};
    if (version >= 7 &&
        !parse_bool(fields["candidate_partition_enabled"],
                    value.candidate_partition_enabled))
        return {false, {}, "configuration field type is invalid"};
    if (version >= 8) {
        if (!parse_bool(fields["chinese_punctuation_enabled"],
                        value.chinese_punctuation_enabled) ||
            !parse_bool(fields["punctuation_shortcut_enabled"],
                        value.punctuation_shortcut_enabled) ||
            !parse_shortcut_list(fields["punctuation_shortcut"],
                                 value.punctuation_shortcuts))
            return {false, {}, "configuration field type is invalid"};
    }
    if (version >= 9) {
        if (!parse_bool(fields["alt_code_preview_enabled"],
                        value.alt_code_preview_enabled) ||
            !parse_u32(fields["alt_code_preview_page_size"],
                       value.alt_code_preview_page_size) ||
            !parse_bool(fields["alt_code_preview_wheel_enabled"],
                        value.alt_code_preview_wheel_enabled))
            return {false, {}, "configuration field type is invalid"};
    }
    if (version >= 10) {
        if (!parse_bool(fields["candidate_immediate_commit_enabled"],
                        value.candidate_immediate_commit_enabled) ||
            !parse_bool(fields["focus_loss_commit_enabled"],
                        value.focus_loss_commit_enabled))
            return {false, {}, "configuration field type is invalid"};
    }
    if (version >= 12) {
        if (!parse_bool(fields["text_navigation_shortcut_enabled"],
                        value.text_navigation_shortcut_enabled) ||
            !parse_shortcut_list(fields["text_navigation_shortcut"],
                                 value.text_navigation_shortcuts) ||
            !parse_bool(fields["text_navigation_select_enabled"],
                        value.text_navigation_select_enabled))
            return {false, {}, "configuration field type is invalid"};
    }
    if (version >= 5) {
        if (!parse_bool(fields["cursor_left_shortcut_enabled"],
                        value.cursor_left_shortcut_enabled) ||
            !parse_bool(fields["cursor_right_shortcut_enabled"],
                        value.cursor_right_shortcut_enabled) ||
            !parse_bool(fields["previous_page_shortcut_enabled"],
                        value.previous_page_shortcut_enabled) ||
            !parse_bool(fields["next_page_shortcut_enabled"],
                        value.next_page_shortcut_enabled))
            return {false, {}, "configuration field type is invalid"};
        const auto load_shortcuts = [version](const std::string& text,
                                              std::vector<std::string>& output) {
            if (version < 6) {
                output = {text};
                return true;
            }
            return parse_shortcut_list(text, output);
        };
        if (!load_shortcuts(fields["cursor_left_shortcut"], value.cursor_left_shortcuts) ||
            !load_shortcuts(fields["cursor_right_shortcut"], value.cursor_right_shortcuts) ||
            !load_shortcuts(fields["previous_page_shortcut"], value.previous_page_shortcuts) ||
            !load_shortcuts(fields["next_page_shortcut"], value.next_page_shortcuts))
            return {false, {}, "configuration shortcut list is invalid"};
        if (version < 6) {
            if (value.previous_page_shortcuts.front() != "[")
                value.previous_page_shortcuts.insert(value.previous_page_shortcuts.begin(), "[");
            if (value.next_page_shortcuts.front() != "]")
                value.next_page_shortcuts.insert(value.next_page_shortcuts.begin(), "]");
        }
        if (version <= 10) {
            if (value.cursor_left_shortcuts ==
                std::vector<std::string>{"Shift+Left"})
                value.cursor_left_shortcuts = {"Left"};
            if (value.cursor_right_shortcuts ==
                std::vector<std::string>{"Shift+Right"})
                value.cursor_right_shortcuts = {"Right"};
            if (value.previous_page_shortcuts ==
                std::vector<std::string>{"[", "Shift+Up"})
                value.previous_page_shortcuts = {"[", "Up"};
            if (value.next_page_shortcuts ==
                std::vector<std::string>{"]", "Shift+Down"})
                value.next_page_shortcuts = {"]", "Down"};
        }
    }
    if (version < 5) {
        // These versions had no persisted paging bindings. Do not let a
        // newly introduced default conflict with an older explicitly saved key.
        const auto occupied = [&value](std::string_view key) {
            const auto has_key = [key](bool enabled, const auto& keys) {
                return enabled && std::find(keys.begin(), keys.end(), key) != keys.end();
            };
            return has_key(value.correction_shortcut_enabled, value.correction_shortcuts) ||
                has_key(value.language_shortcut_enabled, value.language_shortcuts) ||
                has_key(value.raw_input_shortcut_enabled, value.raw_input_shortcuts);
        };
        if (occupied("Minus")) std::erase(value.previous_page_shortcuts, "Minus");
        if (occupied("Plus")) std::erase(value.next_page_shortcuts, "Plus");
    }
    if (version < 18) {
        for (const auto& [key, text] : fields) {
            if (!key.ends_with("_shortcut")) continue;
            const auto enabled = fields.find(key + "_enabled");
            if (enabled == fields.end() || enabled->second != "true") continue;
            std::vector<std::string> keys;
            if (parse_shortcut_list(text, keys) && std::find(keys.begin(), keys.end(), "Quote") != keys.end())
                value.separator_shortcut_enabled = false;
        }
    }
    if (version < 29 && game_shortcut_occupied(value, kDefaultGameModeShortcut))
        value.game_mode_enabled = false;  // An existing binding takes priority on upgrade.
    if (version < 17) {
        auto legacy = value;
        legacy.expanded_previous_page_shortcut_enabled = false;
        legacy.expanded_next_page_shortcut_enabled = false;
        const auto valid_legacy = validate_config(legacy);
        if (!valid_legacy.ok) return {false, {}, valid_legacy.diagnostic};
        migrate_expanded_page_shortcuts(value);
    }
    const auto validation = validate_config(value);
    if (!validation.ok) return {false, {}, validation.diagnostic};
    return {true, value, {}};
}

std::string serialize_config(const AppConfig& value) {
    if (!validate_config(value).ok) return {};
    const bool custom_selection_shortcut = value.selection_assistant_shortcuts.size() != 1 ||
        value.selection_assistant_shortcuts.front() != "V";
    const bool custom_game_mode = !value.game_mode_enabled || value.game_mode_shortcuts.size() != 1 ||
        value.game_mode_shortcuts.front() != kDefaultGameModeShortcut;
    const auto version = custom_game_mode ? 29U : custom_selection_shortcut ? 28U : value.stanza_enabled ? 27U :
        !value.stanza_boundary_comparison_enabled ? 26U :
        value.candidate_fallback_position != "bottom-right" ? 25U :
        !value.candidate_undo_enabled ? 24U : value.syntax_collocation_enabled ? 23U : value.candidate_selection_numpad ? 22U :
        value.input_scheme_order.empty() && value.input_scheme_picker_enabled ? 19U : 21U;
    return "schema_version=" + std::to_string(version) +
           "\ninput_scheme=" + value.input_scheme +
           (version < 21 ? std::string{} : "\ninput_scheme_order=" + serialize_shortcut_list(value.input_scheme_order) +
               "\ninput_scheme_picker_enabled=" + (value.input_scheme_picker_enabled ? "true" : "false")) +
           (version >= 22 ? std::string("\ncandidate_selection_numpad=") +
               (value.candidate_selection_numpad ? "true" : "false") : "") +
           (version >= 23 ? std::string("\nsyntax_collocation_enabled=") +
               (value.syntax_collocation_enabled ? "true" : "false") : "") +
           (version >= 24 ? std::string("\ncandidate_undo_enabled=") +
               (value.candidate_undo_enabled ? "true" : "false") : "") +
           (version >= 25 ? "\ncandidate_fallback_position=" + value.candidate_fallback_position : "") +
           (version >= 26 ? std::string("\nstanza_boundary_comparison_enabled=") +
               (value.stanza_boundary_comparison_enabled ? "true" : "false") : "") +
           (version >= 27 ? std::string("\nstanza_enabled=") + (value.stanza_enabled ? "true" : "false") : "") +
           (version >= 28 ? "\nselection_assistant_shortcut=" + serialize_shortcut_list(value.selection_assistant_shortcuts) : "") +
           (version >= 29 ? std::string("\ngame_mode_enabled=") + (value.game_mode_enabled ? "true" : "false") +
               "\ngame_mode_shortcut=" + serialize_shortcut_list(value.game_mode_shortcuts) : "") +
           "\ncandidate_page_size=" + std::to_string(value.candidate_page_size) +
           "\ncandidate_wrap_length=" + std::to_string(value.candidate_wrap_length) +
           "\npinyin_preview_location=" + value.pinyin_preview_location +
           "\ncandidate_partition_enabled=" +
               (value.candidate_partition_enabled ? std::string("true") : "false") +
           "\ncandidate_single_character_first_enabled=" +
               (value.candidate_single_character_first_enabled ? std::string("true") : "false") +
           "\ncandidate_immediate_commit_enabled=" +
               (value.candidate_immediate_commit_enabled ? std::string("true") : "false") +
           "\nfocus_loss_commit_enabled=" +
               (value.focus_loss_commit_enabled ? std::string("true") : "false") +
           "\nchinese_punctuation_enabled=" +
               (value.chinese_punctuation_enabled ? std::string("true") : "false") +
           "\nchinese_punctuation_mask=" + std::to_string(value.chinese_punctuation_mask) +
           "\nalt_code_preview_enabled=" +
               (value.alt_code_preview_enabled ? std::string("true") : "false") +
           "\nalt_code_preview_page_size=" +
               std::to_string(value.alt_code_preview_page_size) +
           "\nalt_code_preview_wheel_enabled=" +
               (value.alt_code_preview_wheel_enabled ? std::string("true") : "false") +
           "\npunctuation_shortcut_enabled=" +
               (value.punctuation_shortcut_enabled ? std::string("true") : "false") +
           "\npunctuation_shortcut=" +
               serialize_shortcut_list(value.punctuation_shortcuts) +
           "\nuser_learning_enabled=" + (value.user_learning_enabled ? std::string("true") : "false") +
           "\nuser_learning_sensitivity=" +
               std::to_string(value.user_learning_sensitivity) +
           "\nuser_lexicon_completion_enabled=" +
               (value.user_lexicon_completion_enabled ? std::string("true") : "false") +
           "\nuser_lexicon_completion_max_syllables=" +
               std::to_string(value.user_lexicon_completion_max_syllables) +
           "\nmodel_ranking_enabled=" + (value.model_ranking_enabled ? std::string("true") : "false") +
           "\nmodel_timeout_ms=" + std::to_string(value.model_timeout_ms) +
           "\ncorrection_shortcut_enabled=" +
               (value.correction_shortcut_enabled ? std::string("true") : "false") +
           "\ncorrection_shortcut=" + serialize_shortcut_list(value.correction_shortcuts) +
           "\nlanguage_shortcut_enabled=" +
               (value.language_shortcut_enabled ? std::string("true") : "false") +
           "\nlanguage_shortcut=" + serialize_shortcut_list(value.language_shortcuts) +
           "\nraw_input_shortcut_enabled=" +
               (value.raw_input_shortcut_enabled ? std::string("true") : "false") +
           "\nraw_input_shortcut=" + serialize_shortcut_list(value.raw_input_shortcuts) +
           "\ncursor_left_shortcut_enabled=" +
               (value.cursor_left_shortcut_enabled ? std::string("true") : "false") +
           "\ncursor_left_shortcut=" + serialize_shortcut_list(value.cursor_left_shortcuts) +
           "\ncursor_right_shortcut_enabled=" +
               (value.cursor_right_shortcut_enabled ? std::string("true") : "false") +
           "\ncursor_right_shortcut=" + serialize_shortcut_list(value.cursor_right_shortcuts) +
           "\nprevious_page_shortcut_enabled=" +
               (value.previous_page_shortcut_enabled ? std::string("true") : "false") +
           "\nprevious_page_shortcut=" + serialize_shortcut_list(value.previous_page_shortcuts) +
           "\nnext_page_shortcut_enabled=" +
               (value.next_page_shortcut_enabled ? std::string("true") : "false") +
           "\nnext_page_shortcut=" + serialize_shortcut_list(value.next_page_shortcuts) +
           "\nexpanded_previous_page_shortcut_enabled=" +
               (value.expanded_previous_page_shortcut_enabled ? std::string("true") : "false") +
           "\nexpanded_previous_page_shortcut=" + serialize_shortcut_list(value.expanded_previous_page_shortcuts) +
           "\nexpanded_next_page_shortcut_enabled=" +
               (value.expanded_next_page_shortcut_enabled ? std::string("true") : "false") +
           "\nexpanded_next_page_shortcut=" + serialize_shortcut_list(value.expanded_next_page_shortcuts) +
           "\ntext_navigation_shortcut_enabled=" +
               (value.text_navigation_shortcut_enabled ? std::string("true") : "false") +
           "\ntext_navigation_shortcut=" +
               serialize_shortcut_list(value.text_navigation_shortcuts) +
           "\npinyin_symbol_compatibility_enabled=" +
               (value.pinyin_symbol_compatibility_enabled ? std::string("true") : "false") +
           "\nseparator_shortcut_enabled=" +
               (value.separator_shortcut_enabled ? std::string("true") : "false") +
           "\nseparator_shortcut=" + serialize_shortcut_list(value.separator_shortcuts) +
           "\ntext_navigation_select_enabled=" +
               (value.text_navigation_select_enabled ? std::string("true") : "false") + "\n";
}

ConfigIoResult ConfigStore::load(const std::filesystem::path& path) {
    path_ = path;
    const auto main = read_config(path_);
    if (main.ok) {
        const bool changed = generation_ == 0 || current_ != main.value;
        current_ = main.value;
        if (changed) ++generation_;
        return {true, false, false, changed, generation_, {}};
    }
    auto backup_path = path_;
    backup_path += L".bak";
    const auto backup = read_config(backup_path);
    if (backup.ok) {
        const bool changed = generation_ == 0 || current_ != backup.value;
        current_ = backup.value;
        if (changed) ++generation_;
        return {true, true, false, changed, generation_, "recovered configuration backup"};
    }
    const AppConfig defaults;
    const bool changed = generation_ == 0 || current_ != defaults;
    current_ = defaults;
    if (changed) ++generation_;
    const bool missing = !std::filesystem::exists(path_) && !std::filesystem::exists(backup_path);
    return {true, false, true, changed, generation_,
            missing ? "configuration missing; using defaults"
                    : "configuration and backup invalid; using defaults"};
}

ConfigIoResult ConfigStore::reload() {
    if (path_.empty()) return {false, false, false, false, generation_, "configuration path is not set"};
    const auto parsed = read_config(path_);
    if (!parsed.ok) return {false, false, false, false, generation_, parsed.diagnostic};
    const bool changed = current_ != parsed.value;
    if (changed) {
        current_ = parsed.value;
        ++generation_;
    }
    return {true, false, false, changed, generation_, {}};
}

ConfigIoResult ConfigStore::save(const AppConfig& value) {
    if (path_.empty()) return {false, false, false, false, generation_, "configuration path is not set"};
    const auto validation = validate_config(value);
    if (!validation.ok) return {false, false, false, false, generation_, validation.diagnostic};
    auto temporary = path_;
    temporary += L".tmp";
    auto backup = path_;
    backup += L".bak";
    const auto bytes = serialize_config(value);
    if (!write_durable(temporary, bytes)) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return {false, false, false, false, generation_, "cannot durably write temporary configuration"};
    }
    const auto existing = read_config(path_);
    if (existing.ok) {
        auto backup_temporary = backup;
        backup_temporary += L".tmp";
        if (!write_durable(backup_temporary, serialize_config(existing.value)) ||
            !replace_file(backup_temporary, backup)) {
            std::error_code ignored;
            std::filesystem::remove(backup_temporary, ignored);
            std::filesystem::remove(temporary, ignored);
            return {false, false, false, false, generation_, "cannot update configuration backup"};
        }
    }
    if (!replace_file(temporary, path_)) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return {false, false, false, false, generation_, "cannot atomically replace configuration"};
    }
    const bool changed = generation_ == 0 || current_ != value;
    current_ = value;
    if (changed) ++generation_;
    return {true, false, false, changed, generation_, {}};
}

}  // namespace owo::config
