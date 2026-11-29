using System.Diagnostics;

namespace OwO_Settings;

internal sealed record SettingsSnapshot(string InputScheme,
                                        uint CandidatePageSize, uint CandidateWrapLength,
                                        bool CandidatePartitionEnabled,
                                        bool CandidateSingleCharacterFirstEnabled,
                                        bool CandidateImmediateCommitEnabled,
                                        bool FocusLossCommitEnabled,
                                        bool ChinesePunctuationEnabled,
                                        bool AltCodePreviewEnabled,
                                        uint AltCodePreviewPageSize,
                                        bool AltCodePreviewWheelEnabled,
                                        uint UserLearningSensitivity,
                                        bool UserLearningEnabled,
                                        bool UserCompletionEnabled,
                                        uint UserCompletionMaxSyllables,
                                        bool ModelRankingEnabled, uint ModelTimeoutMs,
                                        bool CorrectionShortcutEnabled, IReadOnlyList<string> CorrectionShortcuts,
                                        bool LanguageShortcutEnabled, IReadOnlyList<string> LanguageShortcuts,
                                        bool RawInputShortcutEnabled, IReadOnlyList<string> RawInputShortcuts,
                                        bool CursorLeftShortcutEnabled, IReadOnlyList<string> CursorLeftShortcuts,
                                        bool CursorRightShortcutEnabled, IReadOnlyList<string> CursorRightShortcuts,
                                        bool PreviousPageShortcutEnabled, IReadOnlyList<string> PreviousPageShortcuts,
                                        bool NextPageShortcutEnabled, IReadOnlyList<string> NextPageShortcuts,
                                        bool PunctuationShortcutEnabled, IReadOnlyList<string> PunctuationShortcuts,
                                        bool TextNavigationShortcutEnabled, IReadOnlyList<string> TextNavigationShortcuts,
                                        bool TextNavigationSelectEnabled,
                                        uint ChinesePunctuationMask,
                                        bool ExpandedPreviousPageShortcutEnabled, IReadOnlyList<string> ExpandedPreviousPageShortcuts,
                                        bool ExpandedNextPageShortcutEnabled, IReadOnlyList<string> ExpandedNextPageShortcuts)
{
    public bool PinyinSymbolCompatibilityEnabled { get; init; } = true;
    public bool CandidateSelectionNumpad { get; init; }
    public bool SyntaxCollocationEnabled { get; init; }
    public bool StanzaEnabled { get; init; }
    public bool StanzaBoundaryComparisonEnabled { get; init; } = true;
    public bool CandidateUndoEnabled { get; init; } = true;
    public string CandidateFallbackPosition { get; init; } = "bottom-right";
    public string InputSchemeOrder { get; init; } = "";
    public bool InputSchemePickerEnabled { get; init; } = true;
    internal const string DefaultGameModeShortcut = "Ctrl+Shift+Space";
    public bool GameModeEnabled { get; init; } = true;
    public IReadOnlyList<string> GameModeShortcuts { get; init; } = [DefaultGameModeShortcut];
    public string PinyinPreviewLocation { get; init; } = "candidate";
    public bool SeparatorShortcutEnabled { get; init; } = true;
    public IReadOnlyList<string> SeparatorShortcuts { get; init; } = new[] { "Quote" };
    public IReadOnlyList<string> SelectionAssistantShortcuts { get; init; } = new[] { "V" };
}

internal sealed class ConfigShellClient
{
    private readonly string _shellPath;
    private readonly string _configPath;

    internal ConfigShellClient(string? configPath = null, string? shellPath = null)
    {
        _shellPath = shellPath ?? Environment.GetEnvironmentVariable("OWO_CONFIG_SHELL_PATH")
            ?? Path.Combine(AppContext.BaseDirectory, "owo_config_shell.exe");
        _configPath = configPath ?? Environment.GetEnvironmentVariable("OWO_CONFIG_PATH")
            ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
                            "OwO", "InputMethod", "config", "owo.conf");
    }

    internal string ConfigPath => _configPath;
    internal Task ValidateSchemeShortcutsAsync(string defaults, string overrides) =>
        RunAsync([_configPath, "validate-scheme-shortcuts", defaults, overrides], CancellationToken.None);

    internal async Task<SettingsSnapshot> ValidateAsync(SettingsSnapshot value,
                                                       CancellationToken cancellationToken = default)
    {
        // 复用原生配置校验，但绝不将待确认的配置写入正在使用的路径。
        var directory = Path.Combine(Path.GetTempPath(), "OwO-settings-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(directory);
        try {
            var isolated = new ConfigShellClient(Path.Combine(directory, "owo.conf"), _shellPath);
            await isolated.SaveAsync(value, cancellationToken);
            return await isolated.LoadAsync(cancellationToken);
        } finally { Directory.Delete(directory, recursive: true); }
    }

    internal async Task<SettingsSnapshot> LoadAsync(CancellationToken cancellationToken = default)
    {
        var result = await RunAsync([_configPath, "show"], cancellationToken);
        return Parse(result);
    }

    internal async Task<SettingsSnapshot> LoadDefaultsAsync(
        CancellationToken cancellationToken = default)
    {
        var result = await RunAsync([_configPath, "defaults"], cancellationToken);
        return Parse(result);
    }

    private static SettingsSnapshot Parse(string result)
    {
        var values = result.Split('\n', StringSplitOptions.RemoveEmptyEntries)
            .Select(line => line.TrimEnd('\r').Split('=', 2)).Where(parts => parts.Length == 2)
            .ToDictionary(parts => parts[0], parts => parts[1], StringComparer.Ordinal);
        return new(values["input_scheme"],
                   uint.Parse(values["candidate_page_size"]),
                   uint.Parse(values["candidate_wrap_length"]),
                   bool.Parse(values["candidate_partition_enabled"]),
                   bool.Parse(values["candidate_single_character_first_enabled"]),
                   bool.Parse(values["candidate_immediate_commit_enabled"]),
                   bool.Parse(values["focus_loss_commit_enabled"]),
                   bool.Parse(values["chinese_punctuation_enabled"]),
                   bool.Parse(values["alt_code_preview_enabled"]),
                   uint.Parse(values["alt_code_preview_page_size"]),
                   bool.Parse(values["alt_code_preview_wheel_enabled"]),
                   uint.Parse(values["user_learning_sensitivity"]),
                   bool.Parse(values["user_learning_enabled"]),
                   bool.Parse(values["user_lexicon_completion_enabled"]),
                   uint.Parse(values["user_lexicon_completion_max_syllables"]),
                   bool.Parse(values["model_ranking_enabled"]),
                   uint.Parse(values["model_timeout_ms"]),
                   bool.Parse(values["correction_shortcut_enabled"]),
                   SplitShortcuts(values["correction_shortcut"]),
                   bool.Parse(values["language_shortcut_enabled"]),
                   SplitShortcuts(values["language_shortcut"]),
                   bool.Parse(values["raw_input_shortcut_enabled"]),
                   SplitShortcuts(values["raw_input_shortcut"]),
                   bool.Parse(values["cursor_left_shortcut_enabled"]),
                   SplitShortcuts(values["cursor_left_shortcut"]),
                   bool.Parse(values["cursor_right_shortcut_enabled"]),
                   SplitShortcuts(values["cursor_right_shortcut"]),
                   bool.Parse(values["previous_page_shortcut_enabled"]),
                   SplitShortcuts(values["previous_page_shortcut"]),
                   bool.Parse(values["next_page_shortcut_enabled"]),
                   SplitShortcuts(values["next_page_shortcut"]),
                   bool.Parse(values["punctuation_shortcut_enabled"]),
                   SplitShortcuts(values["punctuation_shortcut"]),
                   bool.Parse(values["text_navigation_shortcut_enabled"]),
                   SplitShortcuts(values["text_navigation_shortcut"]),
                   bool.Parse(values["text_navigation_select_enabled"]),
                   uint.Parse(values["chinese_punctuation_mask"]),
                   bool.Parse(values["expanded_previous_page_shortcut_enabled"]),
                   SplitShortcuts(values["expanded_previous_page_shortcut"]),
                   bool.Parse(values["expanded_next_page_shortcut_enabled"]),
                   SplitShortcuts(values["expanded_next_page_shortcut"])) {
            PinyinSymbolCompatibilityEnabled = bool.Parse(values["pinyin_symbol_compatibility_enabled"]),
            CandidateSelectionNumpad = values.TryGetValue("candidate_selection_numpad", out var keypad) && bool.Parse(keypad),
            SyntaxCollocationEnabled = values.TryGetValue("syntax_collocation_enabled", out var syntax) && bool.Parse(syntax),
            StanzaEnabled = values.TryGetValue("stanza_enabled", out var stanza) && bool.Parse(stanza),
            StanzaBoundaryComparisonEnabled = !values.TryGetValue("stanza_boundary_comparison_enabled", out var comparison) || bool.Parse(comparison),
            CandidateUndoEnabled = !values.TryGetValue("candidate_undo_enabled", out var undo) || bool.Parse(undo),
            CandidateFallbackPosition = values.GetValueOrDefault("candidate_fallback_position", "bottom-right"),
            PinyinPreviewLocation = values.GetValueOrDefault("pinyin_preview_location", "candidate"),
            InputSchemeOrder = values.GetValueOrDefault("input_scheme_order", ""),
            InputSchemePickerEnabled = !values.TryGetValue("input_scheme_picker_enabled", out var picker) || bool.Parse(picker),
            GameModeEnabled = !values.TryGetValue("game_mode_enabled", out var game) || bool.Parse(game),
            GameModeShortcuts = SplitShortcuts(values.GetValueOrDefault("game_mode_shortcut", SettingsSnapshot.DefaultGameModeShortcut)),
            SeparatorShortcutEnabled = bool.Parse(values["separator_shortcut_enabled"]),
            SeparatorShortcuts = SplitShortcuts(values["separator_shortcut"]),
            SelectionAssistantShortcuts = SplitShortcuts(values.GetValueOrDefault("selection_assistant_shortcut", "V"))
        };
    }

    internal Task SaveAsync(SettingsSnapshot value, CancellationToken cancellationToken = default) =>
        RunAsync([_configPath, "set-all", value.CandidatePageSize.ToString(),
                  value.UserLearningEnabled.ToString().ToLowerInvariant(),
                  value.ModelRankingEnabled.ToString().ToLowerInvariant(),
                  value.ModelTimeoutMs.ToString(),
                  value.CorrectionShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.CorrectionShortcuts),
                  value.LanguageShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.LanguageShortcuts),
                  value.RawInputShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.RawInputShortcuts),
                  value.CandidateWrapLength.ToString(),
                  value.UserLearningSensitivity.ToString(),
                  value.CursorLeftShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.CursorLeftShortcuts),
                  value.CursorRightShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.CursorRightShortcuts),
                  value.PreviousPageShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.PreviousPageShortcuts),
                  value.NextPageShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.NextPageShortcuts),
                  value.CandidatePartitionEnabled.ToString().ToLowerInvariant(),
                  value.ChinesePunctuationEnabled.ToString().ToLowerInvariant(),
                  value.PunctuationShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.PunctuationShortcuts),
                  value.AltCodePreviewEnabled.ToString().ToLowerInvariant(),
                  value.AltCodePreviewPageSize.ToString(),
                  value.AltCodePreviewWheelEnabled.ToString().ToLowerInvariant(),
                  value.CandidateImmediateCommitEnabled.ToString().ToLowerInvariant(),
                  value.FocusLossCommitEnabled.ToString().ToLowerInvariant(),
                  value.TextNavigationShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.TextNavigationShortcuts),
                  value.TextNavigationSelectEnabled.ToString().ToLowerInvariant(),
                  value.InputScheme,
                  value.UserCompletionEnabled.ToString().ToLowerInvariant(),
                  value.UserCompletionMaxSyllables.ToString(),
                  value.ChinesePunctuationMask.ToString(),
                  value.CandidateSingleCharacterFirstEnabled.ToString().ToLowerInvariant(),
                  value.ExpandedPreviousPageShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.ExpandedPreviousPageShortcuts),
                  value.ExpandedNextPageShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.ExpandedNextPageShortcuts),
                  value.PinyinSymbolCompatibilityEnabled.ToString().ToLowerInvariant(),
                  value.SeparatorShortcutEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.SeparatorShortcuts), value.PinyinPreviewLocation, value.InputSchemeOrder,
                  value.InputSchemePickerEnabled.ToString().ToLowerInvariant(),
                  value.CandidateSelectionNumpad.ToString().ToLowerInvariant(),
                  value.SyntaxCollocationEnabled.ToString().ToLowerInvariant(),
                  value.CandidateUndoEnabled.ToString().ToLowerInvariant(),
                  value.CandidateFallbackPosition,
                  value.StanzaBoundaryComparisonEnabled.ToString().ToLowerInvariant(),
                  value.StanzaEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.SelectionAssistantShortcuts),
                  value.GameModeEnabled.ToString().ToLowerInvariant(),
                  JoinShortcuts(value.GameModeShortcuts)], cancellationToken);

    private static string[] SplitShortcuts(string value) =>
        value.Split(';', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);

    private static string JoinShortcuts(IReadOnlyList<string> value) => string.Join(';', value);

    private async Task<string> RunAsync(IEnumerable<string> arguments,
                                        CancellationToken cancellationToken)
    {
        if (!File.Exists(_shellPath))
            throw new FileNotFoundException("找不到 OwO 配置后端。", _shellPath);
        Directory.CreateDirectory(Path.GetDirectoryName(_configPath)!);
        var start = new ProcessStartInfo(_shellPath) {
            UseShellExecute = false, CreateNoWindow = true,
            RedirectStandardOutput = true, RedirectStandardError = true,
        };
        foreach (var argument in arguments) start.ArgumentList.Add(argument);
        using var process = Process.Start(start) ?? throw new InvalidOperationException("无法启动配置后端。");
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeout.CancelAfter(TimeSpan.FromSeconds(20));
        // 先持续读取两条输出流，超时后结束自己启动的后端，避免校验暂存文件被占用。
        var output = process.StandardOutput.ReadToEndAsync();
        var error = process.StandardError.ReadToEndAsync();
        try { await process.WaitForExitAsync(timeout.Token); }
        catch (OperationCanceledException) {
            if (!process.HasExited) process.Kill(entireProcessTree: true);
            await process.WaitForExitAsync();
            await Task.WhenAll(output, error);
            if (cancellationToken.IsCancellationRequested) throw;
            throw new TimeoutException("OwO 配置后端响应超时，请稍后重试。");
        }
        if (process.ExitCode != 0) {
            var message = (await error).Trim();
            throw new InvalidOperationException(message.Length > 0 ? message :
                $"配置后端退出码：{process.ExitCode}");
        }
        return await output;
    }
}
