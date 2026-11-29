using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;

namespace OwO_Settings;

public sealed partial class MainPage
{
    private readonly SettingsModules _settingsModules = new();
    private readonly SettingsUiEditors _settingsEditors = new();
    private readonly List<SettingsCardBinding> _settingsCards = [];
    private SettingsSnapshot? _settingsBaseline;
    private sealed record SettingsCardBinding(string Key, FrameworkElement Card,
        string Title, string Keywords, string? SearchPage, Func<bool>? Dependency, string? DependencyHint,
        FrameworkElement? SearchTarget);

    private void InitializeSettingsModules()
    {
        void Toggle(string key, ToggleSwitch control) =>
            _settingsEditors.Bind(key, () => control.IsOn, value => control.IsOn = value, control);
        void Number(string key, NumberBox control, uint min, uint max, string title) =>
            _settingsEditors.Bind(key, () => SettingsModules.UnsignedNumber(control.Value, min, max, title),
                value => control.Value = value, control);
        void Card(string key, FrameworkElement card, string title, string keywords,
                  Func<bool>? dependency = null, string? hint = null, string? page = null, FrameworkElement? searchTarget = null) =>
            _settingsCards.Add(new(key, card, title, keywords, page, dependency, hint, searchTarget));

        _settingsEditors.Bind(nameof(SettingsSnapshot.InputScheme),
            () => PreferredInputScheme, SelectInputScheme);
        _settingsEditors.Bind(nameof(SettingsSnapshot.InputSchemeOrder), CaptureInputSchemeOrder, LoadInputSchemeOrder);
        Card(nameof(SettingsSnapshot.InputScheme), InputSchemeCard, "输入方案", "全拼 拼音 英文 精确编码 表码 插件 启用 排序");
        string[] fallbackPositions = ["bottom-right", "bottom-left", "top-right", "top-left"];
        _settingsEditors.Bind(nameof(SettingsSnapshot.CandidateFallbackPosition),
            () => fallbackPositions[Math.Max(0, CandidateFallbackPosition.SelectedIndex)],
            value => CandidateFallbackPosition.SelectedIndex = Math.Max(0, Array.IndexOf(fallbackPositions, value)),
            CandidateFallbackPosition);
        Card(nameof(SettingsSnapshot.CandidateFallbackPosition), CandidateFallbackPositionCard,
            "候选栏备用位置", "候选框 光标 跟随 定位 屏幕 四角 任务栏");

        Number(nameof(SettingsSnapshot.CandidatePageSize), CandidatePageSize, 1, 9, "每页候选数");
        _settingsEditors.Bind(nameof(SettingsSnapshot.PinyinPreviewLocation),
            () => PinyinPreviewLocation.SelectedIndex == 1 ? "input" : "candidate",
            value => PinyinPreviewLocation.SelectedIndex = value == "input" ? 1 : 0, PinyinPreviewLocation);
        Card(nameof(SettingsSnapshot.PinyinPreviewLocation), PinyinPreviewLocationCard, "拼音预览显示位置", "候选栏 输入位置 组合文本 光标");
        Number(nameof(SettingsSnapshot.CandidateWrapLength), CandidateWrapLength, 4, 64, "候选词换行长度");
        Toggle(nameof(SettingsSnapshot.CandidatePartitionEnabled), CandidatePartition);
        Toggle(nameof(SettingsSnapshot.CandidateSingleCharacterFirstEnabled), CandidateSingleCharacterFirst);
        Toggle(nameof(SettingsSnapshot.CandidateImmediateCommitEnabled), CandidateImmediateCommit);
        Toggle(nameof(SettingsSnapshot.FocusLossCommitEnabled), FocusLossCommit);
        Toggle(nameof(SettingsSnapshot.CandidateUndoEnabled), CandidateUndo);
        Card(nameof(SettingsSnapshot.CandidatePageSize), CandidatePageSizeCard, "每页候选数", "候选 显示 数量");
        Card(nameof(SettingsSnapshot.CandidateWrapLength), CandidateWrapLengthCard, "候选词换行长度", "长词 换行");
        Card(nameof(SettingsSnapshot.CandidatePartitionEnabled), CandidatePartitionCard, "候选分区", "字典区 单字区");
        Card(nameof(SettingsSnapshot.CandidateSingleCharacterFirstEnabled), CandidateSingleCharacterFirstCard,
            "完整单字拼音时单字区优先", "候选 分区 单字 多字 顺序 每页", () => CandidatePartition.IsOn, "请先开启候选分区。");
        Card(nameof(SettingsSnapshot.CandidateImmediateCommitEnabled), CandidateImmediateCommitCard, "候选词即时上屏", "暂存 组合 上屏");
        Card(nameof(SettingsSnapshot.FocusLossCommitEnabled), FocusLossCommitCard, "失焦保护", "候选框 关闭 上屏");
        Card(nameof(SettingsSnapshot.CandidateUndoEnabled), CandidateUndoCard, "Ctrl+Z 撤销后重新选词", "撤销兼容 回撤 恢复拼音 候选栏 重新选词");

        Toggle(nameof(SettingsSnapshot.ChinesePunctuationEnabled), ChinesePunctuation);
        Toggle(nameof(SettingsSnapshot.PinyinSymbolCompatibilityEnabled), PinyinSymbolCompatibility);
        Card(nameof(SettingsSnapshot.PinyinSymbolCompatibilityEnabled), PinyinSymbolCompatibilityCard,
            "拼音符号兼容", "标点 符号 强分隔 弱引号 预编辑", page: "candidates");
        _settingsEditors.Bind(nameof(SettingsSnapshot.ChinesePunctuationMask), PunctuationMask,
            ApplyPunctuationMask, _punctuationSwitches.Values.Cast<Control>().ToArray());
        Card(nameof(SettingsSnapshot.ChinesePunctuationEnabled), ChinesePunctuationCard, "中文标点", "全角 标点", page: "candidates");
        Card(nameof(SettingsSnapshot.ChinesePunctuationMask), ChinesePunctuationFields, "中文标点逐项设置", "标点 格式 开关");

        Toggle(nameof(SettingsSnapshot.AltCodePreviewEnabled), AltCodePreview);
        Number(nameof(SettingsSnapshot.AltCodePreviewPageSize), AltCodePreviewPageSize, 2, 10, "符号预览每页项数");
        Toggle(nameof(SettingsSnapshot.AltCodePreviewWheelEnabled), AltCodePreviewWheel);
        Card(nameof(SettingsSnapshot.AltCodePreviewEnabled), AltCodePreviewCard, "Alt 数字符号预览", "小键盘 符号");
        Card(nameof(SettingsSnapshot.AltCodePreviewPageSize), AltCodePreviewPageSizeCard, "符号预览每页项数", "Alt 数量", () => AltCodePreview.IsOn, "请先开启 Alt 数字符号预览。");
        Card(nameof(SettingsSnapshot.AltCodePreviewWheelEnabled), AltCodePreviewWheelCard, "符号预览鼠标滚轮翻页", "Alt 滚轮", () => AltCodePreview.IsOn, "请先开启 Alt 数字符号预览。");

        Toggle(nameof(SettingsSnapshot.UserLearningEnabled), UserLearning);
        _settingsEditors.Bind(nameof(SettingsSnapshot.UserLearningSensitivity),
            () => SettingsModules.UnsignedNumber(UserLearningSensitivity.Value, 1, 10, "词频学习灵敏度"),
            value => UserLearningSensitivity.Value = value, UserLearningSensitivity);
        Toggle(nameof(SettingsSnapshot.UserCompletionEnabled), UserCompletion);
        Number(nameof(SettingsSnapshot.UserCompletionMaxSyllables), UserCompletionRange, 0, 8, "最多补全后续音节");
        Toggle(nameof(SettingsSnapshot.ModelRankingEnabled), ModelRanking);
        Toggle(nameof(SettingsSnapshot.SyntaxCollocationEnabled), SyntaxCollocation);
        Toggle(nameof(SettingsSnapshot.StanzaEnabled), StanzaEnabled);
        Toggle(nameof(SettingsSnapshot.StanzaBoundaryComparisonEnabled), StanzaBoundaryComparison);
        Number(nameof(SettingsSnapshot.ModelTimeoutMs), ModelTimeout, 5, 500, "外部模型预算");
        Card(nameof(SettingsSnapshot.UserLearningEnabled), UserLearningCard, "用户词频学习", "学习 词频");
        Card(nameof(SettingsSnapshot.UserLearningSensitivity), LearningSensitivityCard, "词频学习灵敏度", "灵敏度 1 10", () => UserLearning.IsOn, "请先开启用户词频学习。");
        Card(nameof(SettingsSnapshot.UserCompletionEnabled), UserCompletionCard, "用户词拼音补全", "学习 词库 前缀 补全");
        Card(nameof(SettingsSnapshot.UserCompletionMaxSyllables), UserCompletionRangeCard, "最多补全后续音节", "用户词 补全 范围 长短", () => UserCompletion.IsOn, "请先开启用户词拼音补全。");
        Card(nameof(SettingsSnapshot.ModelRankingEnabled), ModelRankingCard, "智能排序", "模型 上下文 本地");
        Card(nameof(SettingsSnapshot.SyntaxCollocationEnabled), SyntaxCollocationCard, "句法搭配（实验）", "句法分析 依存 词语搭配 候选 本地");
        Card(nameof(SettingsSnapshot.StanzaEnabled), SyntaxAnalysisEntryCard, "启用 Stanza（测试）",
            "Stanza 句法分析 整句 实验 本地 总开关", page: "intelligence", searchTarget: StanzaEnabled);
        Card(nameof(SettingsSnapshot.StanzaBoundaryComparisonEnabled), StanzaBoundaryComparisonCard,
            "比较不同拼音分割生成的整句", "Stanza 分词 分割 句法分析 整句 跨分词",
            () => StanzaEnabled.IsOn, "请先启用 Stanza（测试）；原设置已保留。");
        Card(nameof(SettingsSnapshot.ModelTimeoutMs), ModelTimeoutCard, "外部模型预算", "模型 超时 毫秒", () => ModelRanking.IsOn, "请先开启智能排序。");

        void Shortcut(string enabledKey, string bindingsKey, ToggleSwitch enabled, string group,
                      FrameworkElement card, string title, string keywords) {
            Toggle(enabledKey, enabled);
            _settingsEditors.Bind<IReadOnlyList<string>>(bindingsKey, () => ShortcutValues(group),
                values => SetShortcutBindings(group, values));
            Card(enabledKey, card, title, keywords);
        }
        Shortcut(nameof(SettingsSnapshot.CorrectionShortcutEnabled), nameof(SettingsSnapshot.CorrectionShortcuts), CorrectionShortcutEnabled, "correction", CorrectionShortcutCard, "切换输入纠错", "快捷键 全拼 严格输入");
        Shortcut(nameof(SettingsSnapshot.LanguageShortcutEnabled), nameof(SettingsSnapshot.LanguageShortcuts), LanguageShortcutEnabled, "language", LanguageShortcutCard, "切换输入方案", "快捷键 语言 中英文 全拼 英文");
        Toggle(nameof(SettingsSnapshot.InputSchemePickerEnabled), InputSchemePickerEnabled);
        Shortcut(nameof(SettingsSnapshot.GameModeEnabled), nameof(SettingsSnapshot.GameModeShortcuts), GameModeEnabled, "game", GameModeCard, "全屏游戏模式", "游戏操作 游戏输入 调用输入法 纯净键盘 快捷键");
        _settingsEditors.Bind(nameof(SettingsSnapshot.CandidateSelectionNumpad), () => CandidateNumberKeys.SelectedIndex == 1,
            enabled => CandidateNumberKeys.SelectedIndex = enabled ? 1 : 0, CandidateNumberKeys);
        Card(nameof(SettingsSnapshot.CandidateSelectionNumpad), CandidateNumberKeysCard, "数字键选词", "快捷键 候选项 主键盘 小键盘 数字区 NumLock");
        Shortcut(nameof(SettingsSnapshot.RawInputShortcutEnabled), nameof(SettingsSnapshot.RawInputShortcuts), RawInputShortcutEnabled, "raw", RawInputShortcutCard, "输入编码原样上屏", "快捷键 Enter");
        Shortcut(nameof(SettingsSnapshot.SeparatorShortcutEnabled), nameof(SettingsSnapshot.SeparatorShortcuts), SeparatorShortcutEnabled, "separator", SeparatorShortcutCard, "拼音分割", "快捷键 撇号 单引号 分隔 拼音边界");
        Shortcut(nameof(SettingsSnapshot.CursorLeftShortcutEnabled), nameof(SettingsSnapshot.CursorLeftShortcuts), CursorLeftShortcutEnabled, "cursor-left", CursorLeftShortcutCard, "预编辑光标左移", "快捷键 编码 光标");
        Shortcut(nameof(SettingsSnapshot.CursorRightShortcutEnabled), nameof(SettingsSnapshot.CursorRightShortcuts), CursorRightShortcutEnabled, "cursor-right", CursorRightShortcutCard, "预编辑光标右移", "快捷键 编码 光标");
        Shortcut(nameof(SettingsSnapshot.PreviousPageShortcutEnabled), nameof(SettingsSnapshot.PreviousPageShortcuts), PreviousPageShortcutEnabled, "previous-page", PreviousPageShortcutCard, "候选词上一页", "快捷键 翻页");
        Shortcut(nameof(SettingsSnapshot.NextPageShortcutEnabled), nameof(SettingsSnapshot.NextPageShortcuts), NextPageShortcutEnabled, "next-page", NextPageShortcutCard, "候选词下一页", "快捷键 翻页");
        Shortcut(nameof(SettingsSnapshot.ExpandedPreviousPageShortcutEnabled), nameof(SettingsSnapshot.ExpandedPreviousPageShortcuts), ExpandedPreviousPageShortcutEnabled, "expanded-previous-page", ExpandedPreviousPageShortcutCard, "展开并选中上一候选页", "快捷键 上方向键 展开 高亮 选中 页");
        Shortcut(nameof(SettingsSnapshot.ExpandedNextPageShortcutEnabled), nameof(SettingsSnapshot.ExpandedNextPageShortcuts), ExpandedNextPageShortcutEnabled, "expanded-next-page", ExpandedNextPageShortcutCard, "展开并选中下一候选页", "快捷键 下方向键 展开 高亮 选中 页");
        Shortcut(nameof(SettingsSnapshot.PunctuationShortcutEnabled), nameof(SettingsSnapshot.PunctuationShortcuts), PunctuationShortcutEnabled, "punctuation", PunctuationShortcutCard, "切换中文标点", "快捷键");
        // Keep the old config fields round-trippable without exposing an inactive shortcut in search or navigation.
        Toggle(nameof(SettingsSnapshot.TextNavigationShortcutEnabled), TextNavigationShortcutEnabled);
        _settingsEditors.Bind<IReadOnlyList<string>>(nameof(SettingsSnapshot.TextNavigationShortcuts),
            () => ShortcutValues("text-navigation"), values => SetShortcutBindings("text-navigation", values));
        Toggle(nameof(SettingsSnapshot.TextNavigationSelectEnabled), TextNavigationSelectEnabled);
        _settingsEditors.Bind<IReadOnlyList<string>>(nameof(SettingsSnapshot.SelectionAssistantShortcuts),
            () => _selectionAssistantShortcuts, SetSelectionAssistantShortcuts);
        _settingsModules.ValidateEditors(_settingsEditors);
    }

    private void ApplySettings(SettingsSnapshot value)
    {
        var loaded = _settingsLoaded;
        _settingsLoaded = false;
        try {
            CancelShortcutCapture();
            _settingsModules.Load(value, _settingsEditors);
            _settingsBaseline = value;
            UpdateShortcutButtons();
            UpdateInputSchemePresentation();
        } finally { _settingsLoaded = loaded; }
    }

    private SettingsSnapshot CaptureSettings()
    {
        var snapshot = _settingsModules.Capture(_settingsBaseline ??
            throw new InvalidOperationException("配置尚未加载完成，请重新加载后再保存。"), _settingsEditors);
        ShortcutSettingsValidation.Validate(snapshot);
        return snapshot;
    }

    private void ApplyPageDefaults(SettingsSnapshot defaults)
    {
        var loaded = _settingsLoaded;
        _settingsLoaded = false;
        try {
            CancelShortcutCapture();
            _settingsModules.ResetPage(_currentPage, defaults, _settingsEditors, ConfigurationScheme);
            UpdateShortcutButtons();
            UpdateInputSchemePresentation();
        } finally { _settingsLoaded = loaded; }
    }

    private void UpdateDependentSettings()
    {
        if (_settingsCards.Count == 0) return;
        foreach (var binding in _settingsCards) {
            if (ReferenceEquals(binding.Card, InputSchemeCard)) continue; // per-row availability and move boundaries
            var supported = ConfigurationScheme.Supports(_settingsModules.Field(binding.Key).Capability);
            var dependencyMet = binding.Dependency?.Invoke() ?? true;
            var enabled = supported && dependencyMet;
            SetDescendantControlsEnabled(binding.Card, enabled);
            binding.Card.Opacity = enabled ? 1 : 0.55;
            ToolTipService.SetToolTip(binding.Card, !supported
                ? "配置目标不支持此宿主功能；原配置已保留。"
                : !dependencyMet ? binding.DependencyHint : null);
        }
        UpdatePunctuationNotice();
    }

    private static void SetDescendantControlsEnabled(DependencyObject node, bool enabled)
    {
        if (node is Control control) { control.IsEnabled = enabled; return; }
        for (var index = 0; index < VisualTreeHelper.GetChildrenCount(node); ++index)
            SetDescendantControlsEnabled(VisualTreeHelper.GetChild(node, index), enabled);
    }

    private IEnumerable<SearchItem> SettingsSearchItems() => _baseSearchItems.Concat(_pluginSearchItems)
        .Where(item => item.Page != "syntax" || ConfigurationScheme.Supports(SettingsCapability.SyntaxCollocation))
        .Where(item => IsHostConfigurationScope || item.Page is not ("candidates" or "intelligence" or "punctuation" or "shortcuts") ||
            ReferenceEquals(item.Target, LanguageShortcutCard) || ReferenceEquals(item.Target, CandidateNumberKeysCard) || ReferenceEquals(item.Target, GameModeCard))
        .Select(item => ConfigurationScheme.Supports(item.Capability) ? item
            : item with { Detail = item.Detail + " · 当前方案不支持，原配置保留" });
}
