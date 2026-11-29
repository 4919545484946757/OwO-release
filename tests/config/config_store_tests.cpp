#include "owo/config/config_store.h"
#include "owo/config/input_scheme_order.h"
#include "owo/config/scheme_shortcuts.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace {

void write(const std::filesystem::path& path, const std::string_view text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
}

}  // namespace

int main(const int argc, char** argv) {
    if (argc != 2) return 1;
    const std::filesystem::path root(argv[1]);
    auto preview = owo::config::AppConfig{};
    if (preview.pinyin_preview_location != "candidate") return 70;
    preview.pinyin_preview_location = "input";
    const auto preview_roundtrip = owo::config::parse_config(owo::config::serialize_config(preview));
    if (!preview_roundtrip.ok || preview_roundtrip.value != preview) return 71;
    auto legacy_preview = owo::config::serialize_config(preview);
    legacy_preview.replace(0, std::string("schema_version=19").size(), "schema_version=18");
    const auto preview_begin = legacy_preview.find("pinyin_preview_location=");
    legacy_preview.erase(preview_begin, legacy_preview.find('\n', preview_begin) - preview_begin + 1);
    const auto migrated_preview = owo::config::parse_config(legacy_preview);
    if (!migrated_preview.ok || migrated_preview.value.pinyin_preview_location != "candidate") return 72;
    if (migrated_preview.value.candidate_selection_numpad) return 101;
    auto keypad = preview;
    keypad.candidate_selection_numpad = true;
    const auto keypad_text = owo::config::serialize_config(keypad);
    const auto keypad_roundtrip = owo::config::parse_config(keypad_text);
    if (!keypad_text.starts_with("schema_version=22\n") || !keypad_roundtrip.ok || keypad_roundtrip.value != keypad) return 102;
    auto invalid_keypad = keypad_text;
    invalid_keypad.replace(invalid_keypad.find("candidate_selection_numpad=true"),
        std::string_view("candidate_selection_numpad=true").size(), "candidate_selection_numpad=invalid");
    if (owo::config::parse_config(invalid_keypad).ok) return 103;
    if (keypad_roundtrip.value.syntax_collocation_enabled || migrated_preview.value.syntax_collocation_enabled) return 104;
    for (const bool use_keypad : {false, true}) {
        auto syntax = preview;
        syntax.candidate_selection_numpad = use_keypad;
        syntax.syntax_collocation_enabled = true;
        auto encoded = owo::config::serialize_config(syntax);
        const auto roundtrip = owo::config::parse_config(encoded);
        if (!encoded.starts_with("schema_version=23\n") || !roundtrip.ok || roundtrip.value != syntax) return 105;
        const auto pos = encoded.find("syntax_collocation_enabled=true");
        if (pos == std::string::npos) return 106;
        encoded.replace(pos, std::string_view("syntax_collocation_enabled=true").size(), "syntax_collocation_enabled=invalid");
        if (owo::config::parse_config(encoded).ok) return 107;
    }
    if (!migrated_preview.value.candidate_undo_enabled || !keypad_roundtrip.value.candidate_undo_enabled) return 108;
    if (migrated_preview.value.candidate_fallback_position != "bottom-right") return 113;
    for (const std::string_view corner : {"bottom-left", "top-right", "top-left"}) {
        auto value = keypad;
        value.candidate_fallback_position = corner;
        const auto encoded = owo::config::serialize_config(value);
        const auto decoded = owo::config::parse_config(encoded);
        if (!encoded.starts_with("schema_version=25\n") || !decoded.ok || decoded.value != value) return 114;
    }
    auto invalid_corner = keypad;
    invalid_corner.candidate_fallback_position = "center";
    if (owo::config::validate_config(invalid_corner).ok) return 115;
    if (migrated_preview.value.stanza_enabled || keypad_roundtrip.value.stanza_enabled ||
        !migrated_preview.value.stanza_boundary_comparison_enabled ||
        !keypad_roundtrip.value.stanza_boundary_comparison_enabled) return 116;
    for (const bool use_collocations : {false, true}) {
        auto value = keypad;
        value.syntax_collocation_enabled = use_collocations;
        value.stanza_boundary_comparison_enabled = false;
        auto encoded = owo::config::serialize_config(value);
        const auto decoded = owo::config::parse_config(encoded);
        if (!encoded.starts_with("schema_version=26\n") || !decoded.ok || decoded.value != value) return 117;
        constexpr std::string_view flag = "stanza_boundary_comparison_enabled=false\n";
        const auto pos = encoded.find(flag);
        if (pos == std::string::npos) return 118;
        auto missing = encoded;
        missing.erase(pos, flag.size());
        if (owo::config::parse_config(missing).ok) return 119;
        encoded.replace(pos, flag.size(), "stanza_boundary_comparison_enabled=invalid\n");
        if (owo::config::parse_config(encoded).ok) return 120;
    }
    for (const bool compare_boundaries : {false, true}) {
        auto value = keypad;
        value.syntax_collocation_enabled = true;
        value.stanza_enabled = true;
        value.stanza_boundary_comparison_enabled = compare_boundaries;
        auto encoded = owo::config::serialize_config(value);
        const auto decoded = owo::config::parse_config(encoded);
        if (!encoded.starts_with("schema_version=27\n") || !decoded.ok || decoded.value != value) return 121;
        constexpr std::string_view flag = "stanza_enabled=true\n";
        const auto pos = encoded.find(flag);
        if (pos == std::string::npos) return 122;
        auto invalid = encoded;
        invalid.erase(pos, flag.size());
        if (owo::config::parse_config(invalid).ok) return 123;
        auto old_off = encoded;
        old_off.replace(pos, flag.size(), "stanza_enabled=false\n");
        value.stanza_enabled = false;
        const auto migrated_off = owo::config::parse_config(old_off);
        if (!migrated_off.ok || migrated_off.value != value) return 124;
        const auto compact_off = owo::config::serialize_config(value);
        const auto normalized_off = owo::config::parse_config(compact_off);
        if (compact_off.starts_with("schema_version=27\n") || !normalized_off.ok || normalized_off.value != value) return 125;
        encoded.replace(pos, flag.size(), "stanza_enabled=invalid\n");
        if (owo::config::parse_config(encoded).ok) return 126;
    }
    if (migrated_preview.value.selection_assistant_shortcuts != std::vector<std::string>{"V"} ||
        keypad_roundtrip.value.selection_assistant_shortcuts != std::vector<std::string>{"V"}) return 134;
    {
        auto selection = preview;
        selection.stanza_enabled = true;
        selection.selection_assistant_shortcuts = {"Ctrl+Shift+V", "F8"};
        auto encoded = owo::config::serialize_config(selection);
        const auto roundtrip = owo::config::parse_config(encoded);
        constexpr std::string_view field = "selection_assistant_shortcut=Ctrl+Shift+V;F8\n";
        if (!encoded.starts_with("schema_version=28\n") || !roundtrip.ok || roundtrip.value != selection ||
            encoded.find(field) == std::string::npos) return 135;
        encoded.erase(encoded.find(field), field.size());
        if (owo::config::parse_config(encoded).ok) return 136;
        for (const auto& binding : {std::vector<std::string>{}, std::vector<std::string>{"Alt"},
                std::vector<std::string>{"Ctrl+Shift"}, std::vector<std::string>{"Shift+Ctrl+V"},
                std::vector<std::string>{"V", "V"}, std::vector<std::string>{"Win+V"},
                std::vector<std::string>{"Ctrl+Z"}, std::vector<std::string>{"Ctrl+Space"},
                std::vector<std::string>{"F01"}}) {
            selection.selection_assistant_shortcuts = binding;
            if (owo::config::validate_config(selection).ok) return 137;
        }
        selection.selection_assistant_shortcuts = {"Ctrl+Space"};
        selection.language_shortcut_enabled = false;
        if (!owo::config::validate_config(selection).ok) return 138;
    }
    {
        owo::config::AppConfig game;
        if (!game.game_mode_enabled || game.game_mode_shortcuts != std::vector<std::string>{"Ctrl+Shift+Space"}) return 139;
        const auto compact = owo::config::serialize_config(game);
        // Moving the old language-switch binding onto the new chord must not
        // silently unbind the user's key or invalidate the whole legacy file.
        auto old = compact;
        const std::string old_key = "language_shortcut=Ctrl+Space\n";
        old.replace(old.find(old_key), old_key.size(), "language_shortcut=Ctrl+Shift+Space\n");
        const auto migrated = owo::config::parse_config(old);
        if (!migrated.ok || migrated.value.game_mode_enabled ||
            migrated.value.language_shortcuts != game.game_mode_shortcuts) return 140;
        game.game_mode_shortcuts = {"Ctrl+Shift+J", "F9"};
        const auto custom = owo::config::serialize_config(game);
        const auto roundtrip = owo::config::parse_config(custom);
        if (!custom.starts_with("schema_version=29\n") || !roundtrip.ok || roundtrip.value != game) return 141;
        for (const char* key : {"Ctrl+Space", "V", "Ctrl+Z", "Ctrl+Shift"}) {
            game.game_mode_shortcuts = {key};
            if (owo::config::validate_config(game).ok) return 142;
        }
        game.game_mode_shortcuts = {"Ctrl+Q"};
        game.game_mode_enabled = false;
        if (!owo::config::validate_config(game).ok) return 143;
    }
    for (const bool use_syntax : {false, true}) {
        auto disabled = keypad;
        disabled.syntax_collocation_enabled = use_syntax;
        disabled.candidate_undo_enabled = false;
        auto encoded = owo::config::serialize_config(disabled);
        const auto roundtrip = owo::config::parse_config(encoded);
        if (!encoded.starts_with("schema_version=24\n") || !roundtrip.ok || roundtrip.value != disabled) return 109;
        const auto pos = encoded.find("candidate_undo_enabled=false\n");
        if (pos == std::string::npos) return 110;
        auto missing = encoded;
        missing.erase(pos, std::string_view("candidate_undo_enabled=false\n").size());
        if (owo::config::parse_config(missing).ok) return 111;
        encoded.replace(pos, std::string_view("candidate_undo_enabled=false").size(), "candidate_undo_enabled=invalid");
        if (owo::config::parse_config(encoded).ok) return 112;
    }
    preview.pinyin_preview_location = "unknown";
    if (owo::config::validate_config(preview).ok) return 73;
    auto single_first = owo::config::AppConfig{};
    if (!single_first.candidate_single_character_first_enabled) return 56;
    single_first.candidate_single_character_first_enabled = false;
    const auto single_first_roundtrip = owo::config::parse_config(
        owo::config::serialize_config(single_first));
    if (!single_first_roundtrip.ok || single_first_roundtrip.value != single_first) return 57;
    auto version_fifteen = owo::config::serialize_config(single_first);
    version_fifteen.replace(0, std::string("schema_version=17").size(), "schema_version=15");
    for (const auto key : {"pinyin_preview_location=", "expanded_previous_page_shortcut_enabled=", "expanded_previous_page_shortcut=",
                            "expanded_next_page_shortcut_enabled=", "expanded_next_page_shortcut=",
                            "pinyin_symbol_compatibility_enabled=", "separator_shortcut_enabled=", "separator_shortcut="}) {
        const auto begin = version_fifteen.find(key);
        version_fifteen.erase(begin, version_fifteen.find('\n', begin) - begin + 1);
    }
    const auto single_first_begin = version_fifteen.find("candidate_single_character_first_enabled=");
    version_fifteen.erase(single_first_begin,
        version_fifteen.find('\n', single_first_begin) - single_first_begin + 1);
    const auto migrated_single_first = owo::config::parse_config(version_fifteen);
    if (!migrated_single_first.ok ||
        !migrated_single_first.value.candidate_single_character_first_enabled) return 58;
    auto invalid_single_first = owo::config::serialize_config(single_first);
    const auto flag_begin = invalid_single_first.find("candidate_single_character_first_enabled=");
    invalid_single_first.replace(flag_begin,
        invalid_single_first.find('\n', flag_begin) - flag_begin,
        "candidate_single_character_first_enabled=invalid");
    if (owo::config::parse_config(invalid_single_first).ok) return 59;
    invalid_single_first.erase(flag_begin,
        invalid_single_first.find('\n', flag_begin) - flag_begin + 1);
    if (owo::config::parse_config(invalid_single_first).ok) return 60;
    // Per-key preferences survive persistence, while older schemas preserve all conversions.
    auto punctuation = owo::config::AppConfig{};
    for (const char source : owo::config::kChinesePunctuationSources)
        if (!owo::config::punctuation_selected(punctuation.chinese_punctuation_mask, source)) return 50;
    if (owo::config::punctuation_selected(punctuation.chinese_punctuation_mask, '/')) return 51;
    punctuation.chinese_punctuation_mask = 1;
    const auto punctuation_roundtrip = owo::config::parse_config(owo::config::serialize_config(punctuation));
    if (!punctuation_roundtrip.ok || punctuation_roundtrip.value != punctuation ||
        !owo::config::punctuation_selected(1, ',') || owo::config::punctuation_selected(1, '.')) return 52;
    punctuation.chinese_punctuation_mask = 0;
    if (!owo::config::parse_config(owo::config::serialize_config(punctuation)).ok) return 53;
    punctuation.chinese_punctuation_mask = 0x80000000;
    if (owo::config::validate_config(punctuation).ok) return 54;
    auto version_fourteen = version_fifteen;
    version_fourteen.replace(0, std::string("schema_version=15").size(), "schema_version=14");
    const auto mask_begin = version_fourteen.find("chinese_punctuation_mask=");
    version_fourteen.erase(mask_begin, version_fourteen.find('\n', mask_begin) - mask_begin + 1);
    const auto migrated = owo::config::parse_config(version_fourteen);
    if (!migrated.ok || migrated.value.chinese_punctuation_mask != owo::config::kChinesePunctuationAll) return 55;
    std::error_code error;
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root, error);
    if (error) return 2;
    const auto path = root / "owo.conf";

    owo::config::ConfigStore store;
    const auto defaults = store.load(path);
    if (!defaults.success || !defaults.used_defaults || defaults.generation != 1 ||
        store.snapshot() != owo::config::AppConfig{}) return 3;

    auto changed = store.snapshot();
    changed.input_scheme = "exact_code";
    changed.candidate_page_size = 7;
    changed.candidate_wrap_length = 18;
    changed.candidate_partition_enabled = false;
    changed.candidate_single_character_first_enabled = false;
    changed.candidate_immediate_commit_enabled = false;
    changed.focus_loss_commit_enabled = true;
    changed.user_learning_enabled = false;
    changed.user_learning_sensitivity = 9;
    changed.user_lexicon_completion_enabled = false;
    changed.user_lexicon_completion_max_syllables = 4;
    changed.model_ranking_enabled = true;
    changed.model_timeout_ms = 80;
    changed.correction_shortcuts = {"Ctrl+Alt+C", "F8"};
    changed.language_shortcuts = {"Ctrl+Alt+Space"};
    changed.raw_input_shortcut_enabled = false;
    changed.cursor_left_shortcuts = {"Ctrl+Shift+Left"};
    changed.cursor_right_shortcuts = {"Ctrl+Shift+Right"};
    changed.previous_page_shortcuts = {"[", "Ctrl+Shift+Up"};
    changed.next_page_shortcuts = {"]", "Ctrl+Shift+Down"};
    changed.chinese_punctuation_enabled = false;
    changed.chinese_punctuation_mask = 7;
    changed.alt_code_preview_enabled = false;
    changed.alt_code_preview_page_size = 6;
    changed.alt_code_preview_wheel_enabled = false;
    changed.punctuation_shortcut_enabled = true;
    changed.punctuation_shortcuts = {"Ctrl+Period"};
    const auto first_save = store.save(changed);
    if (!first_save.success || !first_save.changed || first_save.generation != 2) return 4;
    changed.candidate_page_size = 8;
    if (!store.save(changed).success) return 5;
    if (std::filesystem::exists(path.wstring() + L".tmp") ||
        std::filesystem::exists(path.wstring() + L".bak.tmp")) return 6;

    owo::config::ConfigStore loaded;
    if (!loaded.load(path).success || loaded.snapshot() != changed) return 7;
    auto hot = changed;
    hot.model_timeout_ms = 90;
    write(path, owo::config::serialize_config(hot));
    const auto hot_reload = loaded.reload();
    if (!hot_reload.success || !hot_reload.changed || hot_reload.generation != 2 ||
        loaded.snapshot() != hot) return 8;
    const auto unchanged_reload = loaded.reload();
    if (!unchanged_reload.success || unchanged_reload.changed || unchanged_reload.generation != 2)
        return 9;
    write(path, "broken");
    const auto invalid_reload = loaded.reload();
    if (invalid_reload.success || invalid_reload.changed || loaded.snapshot() != hot ||
        loaded.generation() != 2) return 10;

    owo::config::ConfigStore recovered;
    const auto recovery = recovered.load(path);
    auto backup_value = changed;
    backup_value.candidate_page_size = 7;
    if (!recovery.success || !recovery.recovered_from_backup ||
        recovered.snapshot() != backup_value) return 11;

    write(path.wstring() + L".bak", "also broken");
    owo::config::ConfigStore fallback;
    const auto fallback_result = fallback.load(path);
    if (!fallback_result.success || !fallback_result.used_defaults ||
        fallback.snapshot() != owo::config::AppConfig{}) return 12;

    auto invalid_value = fallback.snapshot();
    invalid_value.candidate_page_size = 0;
    if (fallback.save(invalid_value).success || fallback.snapshot() != owo::config::AppConfig{} ||
        fallback.generation() != 1) return 13;
    invalid_value = fallback.snapshot();
    invalid_value.candidate_wrap_length = 3;
    if (fallback.save(invalid_value).success) return 23;
    invalid_value = fallback.snapshot();
    invalid_value.user_learning_sensitivity = 11;
    if (fallback.save(invalid_value).success) return 29;
    invalid_value = fallback.snapshot();
    invalid_value.user_lexicon_completion_max_syllables = 9;
    if (fallback.save(invalid_value).success) return 37;
    invalid_value = fallback.snapshot();
    invalid_value.alt_code_preview_page_size = 1;
    if (fallback.save(invalid_value).success) return 33;
    invalid_value = fallback.snapshot();
    invalid_value.input_scheme = "unknown";
    if (fallback.save(invalid_value).success) return 36;

    if (owo::config::parse_config("schema_version=2\ncandidate_page_size=5\n"
            "user_learning_enabled=true\nmodel_ranking_enabled=false\nmodel_timeout_ms=50\n").ok) return 14;
    if (owo::config::parse_config("schema_version=1\ncandidate_page_size=10\n"
            "user_learning_enabled=true\nmodel_ranking_enabled=false\nmodel_timeout_ms=50\n").ok) return 15;
    if (owo::config::parse_config("schema_version=1\ncandidate_page_size=5\n"
            "user_learning_enabled=yes\nmodel_ranking_enabled=false\nmodel_timeout_ms=50\n").ok) return 16;
    if (owo::config::parse_config("schema_version=1\ncandidate_page_size=5\n"
            "user_learning_enabled=true\nmodel_ranking_enabled=false\nmodel_timeout_ms=50\nunknown=x\n").ok) return 17;
    if (owo::config::parse_config("\xef\xbb\xbfschema_version=1\n").ok) return 18;

    const auto legacy = owo::config::parse_config(
        "schema_version=1\ncandidate_page_size=6\nuser_learning_enabled=false\n"
        "model_ranking_enabled=true\nmodel_timeout_ms=75\n");
    if (!legacy.ok || legacy.value.candidate_page_size != 6 ||
        legacy.value.correction_shortcuts != std::vector<std::string>{"Ctrl+Q"} ||
        legacy.value.language_shortcuts != std::vector<std::string>{"Ctrl+Space"} ||
        legacy.value.raw_input_shortcuts != std::vector<std::string>{"Enter"} ||
        legacy.value.cursor_left_shortcuts != std::vector<std::string>{"Left"} ||
        legacy.value.next_page_shortcuts != std::vector<std::string>{"]", "Plus"} ||
        legacy.value.expanded_next_page_shortcuts != std::vector<std::string>{"Down"} ||
        legacy.value.candidate_wrap_length != 12 ||
        !legacy.value.candidate_partition_enabled ||
        !legacy.value.candidate_immediate_commit_enabled ||
        legacy.value.focus_loss_commit_enabled ||
        legacy.value.user_learning_sensitivity != 10 ||
        !legacy.value.chinese_punctuation_enabled ||
        !legacy.value.alt_code_preview_enabled ||
        legacy.value.alt_code_preview_page_size != 4 ||
        !legacy.value.alt_code_preview_wheel_enabled ||
        legacy.value.punctuation_shortcut_enabled ||
        !legacy.value.punctuation_shortcuts.empty()) return 20;

    auto version_thirteen_text = version_fourteen;
    version_thirteen_text.replace(version_thirteen_text.find("schema_version=14"),
                                  std::string("schema_version=14").size(),
                                  "schema_version=13");
    for (const auto key : {"user_lexicon_completion_enabled=",
                           "user_lexicon_completion_max_syllables="}) {
        const auto begin = version_thirteen_text.find(key);
        if (begin == std::string::npos) return 38;
        version_thirteen_text.erase(begin,
            version_thirteen_text.find('\n', begin) - begin + 1);
    }
    const auto version_thirteen = owo::config::parse_config(version_thirteen_text);
    if (!version_thirteen.ok ||
        !version_thirteen.value.user_lexicon_completion_enabled ||
        version_thirteen.value.user_lexicon_completion_max_syllables != 0)
        return 39;
    auto version_ten_text = version_thirteen_text;
    version_ten_text.replace(version_ten_text.find("schema_version=13"),
                             std::string("schema_version=13").size(),
                             "schema_version=10");
    const auto input_scheme_begin = version_ten_text.find("input_scheme=");
    if (input_scheme_begin == std::string::npos) return 36;
    version_ten_text.erase(input_scheme_begin,
        version_ten_text.find('\n', input_scheme_begin) - input_scheme_begin + 1);
    const auto text_navigation_begin = version_ten_text.find(
        "text_navigation_shortcut_enabled=");
    if (text_navigation_begin == std::string::npos) return 35;
    version_ten_text.erase(text_navigation_begin);
    version_ten_text.replace(version_ten_text.find("cursor_left_shortcut=Left"),
                             std::string("cursor_left_shortcut=Left").size(),
                             "cursor_left_shortcut=Shift+Left");
    version_ten_text.replace(version_ten_text.find("cursor_right_shortcut=Right"),
                             std::string("cursor_right_shortcut=Right").size(),
                             "cursor_right_shortcut=Shift+Right");
    version_ten_text.replace(version_ten_text.find("previous_page_shortcut=[;Minus\n"),
                             std::string("previous_page_shortcut=[;Minus\n").size(),
                             "previous_page_shortcut=[;Shift+Up\n");
    version_ten_text.replace(version_ten_text.find("next_page_shortcut=];Plus\n"),
                             std::string("next_page_shortcut=];Plus\n").size(),
                             "next_page_shortcut=];Shift+Down\n");
    const auto version_ten = owo::config::parse_config(version_ten_text);
    if (!version_ten.ok ||
        version_ten.value.cursor_left_shortcuts != std::vector<std::string>{"Left"} ||
        version_ten.value.cursor_right_shortcuts != std::vector<std::string>{"Right"} ||
        version_ten.value.previous_page_shortcuts !=
            std::vector<std::string>{"["} ||
        version_ten.value.next_page_shortcuts !=
            std::vector<std::string>{"]"} ||
        version_ten.value.expanded_previous_page_shortcuts != std::vector<std::string>{"Up"}) return 34;

    const auto version_two = owo::config::parse_config(
        "schema_version=2\ncandidate_page_size=5\nuser_learning_enabled=true\n"
        "model_ranking_enabled=false\nmodel_timeout_ms=50\n"
        "correction_shortcut_enabled=true\ncorrection_shortcut=Alt\n"
        "language_shortcut_enabled=true\nlanguage_shortcut=Ctrl+Space\n"
        "raw_input_shortcut_enabled=true\nraw_input_shortcut=Enter\n");
    if (!version_two.ok || version_two.value.candidate_wrap_length != 12 ||
        !version_two.value.candidate_partition_enabled ||
        !version_two.value.candidate_immediate_commit_enabled ||
        version_two.value.focus_loss_commit_enabled ||
        version_two.value.user_learning_sensitivity != 10 ||
        !version_two.value.user_lexicon_completion_enabled ||
        version_two.value.user_lexicon_completion_max_syllables != 0) return 24;
    const auto legacy_minus = owo::config::parse_config(
        "schema_version=2\ncandidate_page_size=5\nuser_learning_enabled=true\n"
        "model_ranking_enabled=false\nmodel_timeout_ms=50\n"
        "correction_shortcut_enabled=true\ncorrection_shortcut=Minus\n"
        "language_shortcut_enabled=true\nlanguage_shortcut=Ctrl+Space\n"
        "raw_input_shortcut_enabled=true\nraw_input_shortcut=Enter\n");
    if (!legacy_minus.ok || legacy_minus.value.correction_shortcuts != std::vector<std::string>{"Minus"} ||
        legacy_minus.value.previous_page_shortcuts != std::vector<std::string>{"["}) return 97;

    auto duplicate_shortcuts = changed;
    duplicate_shortcuts.raw_input_shortcut_enabled = true;
    duplicate_shortcuts.raw_input_shortcuts = duplicate_shortcuts.language_shortcuts;
    if (owo::config::validate_config(duplicate_shortcuts).ok) return 21;
    auto noncanonical_shortcut = changed;
    noncanonical_shortcut.correction_shortcuts = {"Alt+Ctrl+C"};
    if (owo::config::validate_config(noncanonical_shortcut).ok) return 22;
    noncanonical_shortcut = changed;
    noncanonical_shortcut.correction_shortcuts = {"Ctrl"};
    if (owo::config::validate_config(noncanonical_shortcut).ok) return 25;
    noncanonical_shortcut.correction_shortcuts = {"Shift"};
    if (owo::config::validate_config(noncanonical_shortcut).ok) return 26;
    noncanonical_shortcut.correction_shortcuts = {"Ctrl+Alt"};
    if (!owo::config::validate_config(noncanonical_shortcut).ok) return 27;
    noncanonical_shortcut.correction_shortcuts = {"Alt"};
    if (!owo::config::validate_config(noncanonical_shortcut).ok) return 28;

    // Pipe is Shift+Backslash on a standard keyboard. Preserve the physical
    // key/modifiers so backslash and pipe bindings do not shadow each other.
    for (const auto key : {"Backslash", "Shift+Backslash", "Ctrl+Shift+Backslash"}) {
        auto backslash = changed;
        backslash.separator_shortcuts = {key};
        if (!owo::config::validate_config(backslash).ok) return 73;
        const auto parsed = owo::config::parse_config(owo::config::serialize_config(backslash));
        if (!parsed.ok || parsed.value != backslash) return 74;
    }

    auto duplicate_navigation = changed;
    duplicate_navigation.cursor_right_shortcuts =
        duplicate_navigation.cursor_left_shortcuts;
    if (owo::config::validate_config(duplicate_navigation).ok) return 30;

    auto missing_punctuation_binding = changed;
    missing_punctuation_binding.punctuation_shortcuts.clear();
    if (owo::config::validate_config(missing_punctuation_binding).ok) return 31;
    missing_punctuation_binding.punctuation_shortcut_enabled = false;
    if (!owo::config::validate_config(missing_punctuation_binding).ok) return 32;

    const auto stable = owo::config::serialize_config(changed);
    const auto round_trip = owo::config::parse_config(stable);
    if (!round_trip.ok || round_trip.value != changed ||
        stable != owo::config::serialize_config(round_trip.value)) return 19;

    std::filesystem::remove_all(root, error);
    auto plugin_scheme = changed;
    plugin_scheme.input_scheme = "plugin:owo.input-method-example/table";
    if (!owo::config::validate_config(plugin_scheme).ok) return 70;
    const auto scheme_roundtrip = owo::config::parse_config(owo::config::serialize_config(plugin_scheme));
    if (!scheme_roundtrip.ok || scheme_roundtrip.value != plugin_scheme) return 71;
    auto rotation = changed;
    rotation.input_scheme = "english";
    rotation.input_scheme_order = {"!exact_code", "english", plugin_scheme.input_scheme, "full_pinyin"};
    const auto ordered_roundtrip = owo::config::parse_config(owo::config::serialize_config(rotation));
    if (!ordered_roundtrip.ok || ordered_roundtrip.value != rotation || !scheme_roundtrip.value.input_scheme_order.empty()) return 90;
    auto without_picker = rotation;
    without_picker.input_scheme_picker_enabled = false;
    const auto picker_roundtrip = owo::config::parse_config(owo::config::serialize_config(without_picker));
    if (!picker_roundtrip.ok || picker_roundtrip.value != without_picker) return 97;
    without_picker.input_scheme_order.clear();
    const auto old_order_disabled_picker = owo::config::parse_config(owo::config::serialize_config(without_picker));
    if (!old_order_disabled_picker.ok || old_order_disabled_picker.value != without_picker) return 98;
    auto v20 = owo::config::serialize_config(rotation);
    v20.replace(0, std::string("schema_version=21").size(), "schema_version=20");
    const std::string picker_field = "\ninput_scheme_picker_enabled=true";
    v20.erase(v20.find(picker_field), picker_field.size());
    const auto restored_v20 = owo::config::parse_config(v20);
    if (!restored_v20.ok || restored_v20.value != rotation) return 99;
    const auto no_plugins = [](const std::string& id) { return !owo::config::is_plugin_input_scheme(id); };
    const std::vector<std::string> with_gaps{"!english", "exact_code", plugin_scheme.input_scheme, "full_pinyin"};
    if (owo::config::enabled_input_schemes(with_gaps, no_plugins) != std::vector<std::string>{"exact_code", "full_pinyin"} ||
        owo::config::next_enabled_input_scheme(with_gaps, "exact_code", no_plugins) != "full_pinyin" ||
        owo::config::next_enabled_input_scheme(with_gaps, "full_pinyin", no_plugins) != "exact_code" ||
        owo::config::next_enabled_input_scheme(with_gaps, plugin_scheme.input_scheme, no_plugins) != "exact_code" ||
        owo::config::legacy_input_scheme_order("english") != std::vector<std::string>{"english"}) return 100;
    const auto scheme_defaults = owo::config::parse_scheme_shortcuts("OWO_SCHEME_SHORTCUTS_V1\nraw=Enter\nnext_page=];PageDown\n");
    const auto scheme_override = owo::config::parse_scheme_shortcuts("OWO_SCHEME_SHORTCUTS_V1\nraw=Ctrl+R\n");
    auto live = rotation; live.input_scheme = plugin_scheme.input_scheme;
    auto plugin_game_overlap = live;
    if (!scheme_defaults || !owo::config::apply_scheme_shortcuts(plugin_game_overlap, *scheme_defaults,
        {{"raw", {"Ctrl+Shift+Space"}}}) || !plugin_game_overlap.game_mode_enabled ||
        plugin_game_overlap.raw_input_shortcuts != plugin_game_overlap.game_mode_shortcuts ||
        plugin_game_overlap.next_page_shortcuts != std::vector<std::string>{"]", "PageDown"}) return 144;
    if (!scheme_defaults || !scheme_override || !owo::config::apply_scheme_shortcuts(live, *scheme_defaults, *scheme_override) ||
        live.raw_input_shortcuts != std::vector<std::string>{"Ctrl+R"} || live.cursor_left_shortcut_enabled ||
        live.language_shortcuts != rotation.language_shortcuts || live.input_scheme_order != rotation.input_scheme_order) return 95;
    const auto same_as_switch = owo::config::parse_scheme_shortcuts("OWO_SCHEME_SHORTCUTS_V1\nraw=Ctrl+Space\n");
    live.language_shortcut_enabled = true; live.language_shortcuts = {"Ctrl+Space"};
    if (!same_as_switch || owo::config::apply_scheme_shortcuts(live, *scheme_defaults, *same_as_switch) ||
        owo::config::apply_scheme_shortcuts(live, *scheme_defaults, {{"raw", {"Ctrl+C"}}}) ||
        owo::config::apply_scheme_shortcuts(live, *scheme_defaults, {{"cursor_left", {"Left"}}}) ||
        owo::config::parse_scheme_shortcuts("OWO_SCHEME_SHORTCUTS_V1\nlanguage=Ctrl+X\n")) return 96;
    const auto available = [](const auto&) { return true; };
    const auto builtins_only = [](std::string_view id) { return !id.starts_with("plugin:"); };
    if (owo::config::next_enabled_input_scheme(rotation.input_scheme_order, "", available) != "english" ||
        owo::config::next_enabled_input_scheme(rotation.input_scheme_order, "english", available) != plugin_scheme.input_scheme ||
        owo::config::next_enabled_input_scheme(rotation.input_scheme_order, "english", builtins_only) != "full_pinyin" ||
        owo::config::next_enabled_input_scheme(rotation.input_scheme_order, "full_pinyin", available) != "english" ||
        owo::config::next_enabled_input_scheme(rotation.input_scheme_order, "", [](const auto&) { return false; }) != "english") return 94;
    rotation.input_scheme_order.push_back("!full_pinyin");
    if (owo::config::validate_config(rotation).ok) return 91;
    rotation.input_scheme_order = {"!english", "!full_pinyin"};
    if (owo::config::validate_config(rotation).ok) return 92;
    rotation.input_scheme_order = {"full_pinyin", "english"};
    if (owo::config::validate_config(rotation).ok) return 93;
    for (const auto bad : {"plugin:", "plugin:../table", "plugin:owo.test/../table", "plugin:owo.test/", "plugin:owo.test/a/b"}) {
        plugin_scheme.input_scheme = bad;
        if (owo::config::validate_config(plugin_scheme).ok) return 72;
    }
    return 0;
}
