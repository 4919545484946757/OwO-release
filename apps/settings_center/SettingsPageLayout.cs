using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;

namespace OwO_Settings;

public sealed partial class MainPage
{
    private FrameworkElement _candidateSettingsLayout = null!;
    private FrameworkElement _learningSettingsLayout = null!;
    private FrameworkElement _syntaxSettingsLayout = null!;
    private FrameworkElement _nativeShortcutLayout = null!;

    private void InitializePageLayouts()
    {
        // Rearrange the existing fields once. Names, search targets, focus,
        // persisted values and event subscriptions stay attached to the same controls.
        NativeSettingsContent.Children.Clear();
        InputSchemeCard.Children.Remove(InputSchemeActions);
        InputSchemeCard.Children.Remove(InputSchemeRows);
        InputSchemeCard.Children.Add(SettingsSection("方案顺序",
            "切换快捷键按此顺序轮换已启用方案；第一个已启用方案用于新窗口。", [InputSchemeActions, InputSchemeRows]));
        InputSchemeActions.SizeChanged += (_, e) => {
            var orientation = e.NewSize.Width >= 280 ? Orientation.Horizontal : Orientation.Vertical;
            if (InputSchemeActions.Orientation != orientation) InputSchemeActions.Orientation = orientation;
        };

        _candidateSettingsLayout = SettingsStack(12,
            SettingsSection("候选栏", "先设置拼音显示位置，再调整候选数量与长词换行。",
                [PinyinPreviewLocationCard, CandidatePageSizeCard, CandidateWrapLengthCard], "CandidateDisplayLayout"),
            SettingsColumns(
                CandidateSettingsColumn(
                    SettingsSection("列表顺序", "控制词语与单字在一页中的位置。", [CandidatePartitionCard, CandidateSingleCharacterFirstCard], "CandidateOrderLayout"),
                    SettingsSection("拼音与标点", "选择如何将符号带入当前输入。", [PinyinSymbolCompatibilityCard, ChinesePunctuationCard], "CandidatePunctuationLayout")),
                CandidateSettingsColumn(
                    SettingsSection("确认与上屏", "控制上屏、撤销和离开输入位置时的处理。", [CandidateImmediateCommitCard, CandidateUndoCard, FocusLossCommitCard], "CandidateCommitLayout"),
                    SettingsSection("Alt 数字符号", "调整代码结果预览和浏览行为。", [AltCodePreviewCard, AltCodePreviewPageSizeCard, AltCodePreviewWheelCard], "CandidateAltCodeLayout"))));
        _learningSettingsLayout = SettingsStack(12,
            SettingsColumns(
                SettingsSection("词频学习", "调整已上屏词语对后续候选的影响。", [UserLearningCard, LearningSensitivityCard], "LearningFrequencyLayout"),
                SettingsSection("用户词补全", "控制只输入词语的一部分时，是否以及何时出现已学词语。", [UserCompletionCard, UserCompletionRangeCard], "LearningCompletionLayout")),
            SettingsSection("候选辅助排序", "本地排序与选区大模型功能独立。", [ModelRankingCard, ModelTimeoutCard, SyntaxAnalysisEntryCard], "LearningRankingLayout"));
        var syntaxBack = new Button { Content = "返回学习与排序" };
        AutomationProperties.SetAutomationId(syntaxBack, "SyntaxAnalysisBackButton");
        syntaxBack.Click += (_, _) => ShowPage("intelligence");
        _syntaxSettingsLayout = SettingsStack(12, syntaxBack,
            SettingsSection("本地词语搭配", null, [SyntaxCollocationCard], "SyntaxCollocationLayout"),
            SettingsSection("Stanza 整句比较", "总开关在学习与排序页，不影响本地词语搭配或其他排序后端。",
                [StanzaBoundaryComparisonCard], "StanzaBoundaryLayout"));
        NativeSettingsContent.Children.Add(InputSchemeCard);
        NativeSettingsContent.Children.Add(_candidateSettingsLayout);
        NativeSettingsContent.Children.Add(_learningSettingsLayout);
        NativeSettingsContent.Children.Add(_syntaxSettingsLayout);

        // The global binding remains visible for plugin and pure keyboard
        // scopes. Everything else in the host groups is scoped by the scheme.
        foreach (var element in new UIElement[] { NativeShortcutHint, LanguageShortcutCard, GameModeCard, CandidateNumberKeysCard, SchemeShortcutHost,
            CorrectionShortcutCard, PunctuationShortcutCard, RawInputShortcutCard, SeparatorShortcutCard,
            CursorLeftShortcutCard, CursorRightShortcutCard, PreviousPageShortcutCard, NextPageShortcutCard,
            ExpandedPreviousPageShortcutCard, ExpandedNextPageShortcutCard }) ShortcutContent.Children.Remove(element);
        ShortcutContent.Children.Insert(0, SettingsSection("全局快捷键", "对所有输入方案生效；纯净键盘不接管数字键。", [LanguageShortcutCard, GameModeCard, CandidateNumberKeysCard], "GlobalShortcutLayout"));
        ShortcutContent.Children.Insert(1, SchemeShortcutHost);
        _nativeShortcutLayout = SettingsStack(8, NativeShortcutHint, SettingsColumns(
            SettingsStack(8,
                SettingsSection("输入与模式", null, [CorrectionShortcutCard, PunctuationShortcutCard, RawInputShortcutCard, SeparatorShortcutCard], "CompositionShortcutLayout", compact: true),
                SettingsSection("预编辑光标", null, [CursorLeftShortcutCard, CursorRightShortcutCard], "CursorShortcutLayout", compact: true)),
            SettingsStack(8,
                SettingsSection("候选翻页", null, [PreviousPageShortcutCard, NextPageShortcutCard], "PagingShortcutLayout", compact: true),
                SettingsSection("展开并选择候选页", null, [ExpandedPreviousPageShortcutCard, ExpandedNextPageShortcutCard], "ExpandedPagingShortcutLayout", compact: true)),
            minimumWidth: 620, gap: 8));
        ShortcutContent.Children.Insert(2, _nativeShortcutLayout);

        GeneralPreferencesContent.Children.Clear();
        GeneralPreferencesContent.Children.Add(SettingsColumns(
            SettingsSection("使用偏好", null, [AutoSaveCard, _settingsThemeCard!, _logoThemeCard!, CandidateFallbackPositionCard], "GeneralPreferenceLayout"),
            SettingsSection("备份与诊断", null, [ConfigurationTransferCard, DiagnosticsEntryCard], "GeneralMaintenanceLayout")));
        GeneralPreferencesContent.Children.Add(OnlineDistributionHost);
    }

    private static StackPanel SettingsStack(double spacing, params UIElement[] children)
    {
        var stack = new StackPanel { Spacing = spacing };
        foreach (var child in children) stack.Children.Add(child);
        return stack;
    }

    private static StackPanel CandidateSettingsColumn(params UIElement[] children)
    {
        // Let each list follow its own card heights instead of reserving a
        // shared row for the taller card in the other column.
        var column = SettingsStack(12, children);
        column.VerticalAlignment = VerticalAlignment.Top;
        return column;
    }

    private Border SettingsSection(string title, string? description, IReadOnlyList<FrameworkElement> rows, string? id = null, bool compact = false)
    {
        var heading = new TextBlock { Text = title, FontSize = 18, TextWrapping = TextWrapping.Wrap };
        AutomationProperties.SetHeadingLevel(heading, AutomationHeadingLevel.Level2);
        var header = SettingsStack(4, heading);
        header.Padding = compact ? new Thickness(16, 9, 16, 8) : new Thickness(16, 14, 16, 13);
        if (description is not null) header.Children.Add(new TextBlock {
            Text = description, Style = (Style)Resources["SettingDescriptionStyle"]
        });
        var body = SettingsStack(0, header);
        foreach (var row in rows) {
            if (row is Border border) {
                border.Style = (Style)Resources["SettingsGroupedRowStyle"];
                if (compact) border.Padding = new Thickness(16, 8, 16, 8);
                if (compact && border.Child is StackPanel stack) stack.Spacing = 6;
                body.Children.Add(border);
            } else {
                var wrapper = new Border { Child = row, Style = (Style)Resources["SettingsGroupedRowStyle"] };
                if (ReferenceEquals(row, InputSchemeRows)) wrapper.Padding = wrapper.BorderThickness = new Thickness(0);
                body.Children.Add(wrapper);
            }
        }
        var section = new Border { Child = body, Style = (Style)Resources["SettingsCardStyle"], Padding = new Thickness(0), VerticalAlignment = VerticalAlignment.Top };
        if (id is not null) AutomationProperties.SetAutomationId(heading, id);
        return section;
    }

    // CSS-grid-like breakpoints depend on the actual content width, not the
    // outer window: navigation width and display scaling are already accounted for.
    private static Grid SettingsColumns(FrameworkElement left, FrameworkElement right, double minimumWidth = 690, double gap = 12)
    {
        var grid = new Grid { RowSpacing = gap };
        grid.ColumnDefinitions.Add(new() { Width = new GridLength(1, GridUnitType.Star) });
        grid.ColumnDefinitions.Add(new() { Width = new GridLength(0) });
        grid.RowDefinitions.Add(new() { Height = GridLength.Auto });
        grid.RowDefinitions.Add(new() { Height = GridLength.Auto });
        grid.Children.Add(left);
        grid.Children.Add(right);
        Grid.SetRow(right, 1);
        var wide = false;
        grid.SizeChanged += (_, e) => {
            var next = e.NewSize.Width >= minimumWidth;
            if (next == wide) return;
            wide = next;
            grid.ColumnDefinitions[1].Width = wide ? new GridLength(1, GridUnitType.Star) : new GridLength(0);
            grid.ColumnSpacing = wide ? gap : 0;
            grid.RowSpacing = wide ? 0 : gap;
            Grid.SetColumn(right, wide ? 1 : 0);
            Grid.SetRow(right, wide ? 0 : 1);
        };
        return grid;
    }
}
