using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Automation.Peers;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;

namespace OwO_Settings;

internal sealed partial class ModelManagerPage {
    // The selector only stores public display information, never profiles
    // containing encrypted keys or endpoint configuration.
    private sealed record AssistantModelChoice(string Id, string Name);
    private AssistantModelChoice[] _assistantChoices = [];
    private readonly ScrollNeutralComboBox _assistantModel = new() {
        PlaceholderText = "请选择已启用的 API 模型",
        HorizontalAlignment = HorizontalAlignment.Stretch, MaxWidth = 440
    };
    private readonly ScrollNeutralComboBox _zeroModel = new() {
        HorizontalAlignment = HorizontalAlignment.Stretch, MaxWidth = 440,
        ItemsSource = new[] { "Core 本地候选排序（暂停）" }, SelectedIndex = 0, IsEnabled = false
    };
    private readonly ScrollViewer _modelScroll = new() {
        HorizontalScrollMode = ScrollMode.Disabled, HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
        HorizontalContentAlignment = HorizontalAlignment.Stretch
    };
    private readonly StackPanel _managerOverview = new() { Spacing = 16 };
    private readonly StackPanel _assistantDetails = new() { Spacing = 12, Visibility = Visibility.Collapsed };
    private readonly StackPanel _zeroDetails = new() { Spacing = 12, Visibility = Visibility.Collapsed };

    private void BuildManagerViews(FrameworkElement? vShortcutEditor) {
        AutomationProperties.SetAutomationId(_assistantModel, "TextAssistantModelPicker");
        AutomationProperties.SetName(_assistantModel, "V 模式使用的 API 模型");
        AutomationProperties.SetAutomationId(_zeroModel, "ZeroCandidateModelPicker");
        AutomationProperties.SetName(_zeroModel, "0 号候选模型来源（暂停）");
        AutomationProperties.SetName(_enabled, "V 模式总开关");
        AutomationProperties.SetName(_zero, "0 号候选总开关（暂停）");
        _managerOverview.Children.Add(SectionHeading("模型功能", "ModelManagerFeatures"));
        _managerOverview.Children.Add(ModelFeatureEntry(
            "在输入位置调用模型", "V 模式：用模型翻译、润色、检查代码或生成内容。点击打开功能设置。",
            "VModeSettingsButton", _enabled, "使用模型", _assistantModel, OpenSelectionAssistantSettings));
        _managerOverview.Children.Add(ModelFeatureEntry(
            "0 号候选（暂停）", "暂停自动生成，保留配置。点击查看生成方式。",
            "ZeroCandidateSettingsButton", _zero, "模型来源", _zeroModel, OpenZeroCandidateSettings));
        _managerOverview.Children.Add(SectionHeading("模型列表", "ModelManagerLibrary"));

        var add = new Button { Content = "添加模型 API", Style = (Style)Application.Current.Resources["AccentButtonStyle"] };
        AutomationProperties.SetAutomationId(add, "AddModelApi");
        add.Click += async (_, _) => await EditAsync(null);
        _managerOverview.Children.Add(Card(Stack(12,
            ResponsivePair(Stack(4, SectionHeading("在线 API 模型", "OnlineModelCategory"), _profileCount),
                add, 380, fitTrailing: true), _profiles)));
        _managerOverview.Children.Add(Card(Stack(12,
            SectionHeading("本地模型", "LocalModelCategory"),
            Note("下载安装后在本机使用；生成模型可打开调试对话，句法模型仅用于全拼分析。"),
            _localRows, CreateStanzaModelSection())));

        _assistantDetails.Children.Add(BackButton("VModeBackButton"));
        _assistantDetails.Children.Add(SectionHeading("V 模式设置", "VModeSettingsHeading"));
        if (vShortcutEditor is not null)
            _assistantDetails.Children.Add(Section("触发快捷键", "选中文字后用此快捷键打开 V 模式，按 1–4 选择功能，Esc 取消。",
                vShortcutEditor));
        _assistantDetails.Children.Add(ResponsivePair(
            Section("翻译", "选区语言和首选语言不同时翻译为首选；相同时翻译为次选。",
                _preferred, _secondary),
            Section("语言润色", "前两档保留原意；最高档允许优化语义并扩写。", _polish), 640));
        _assistantDetails.Children.Add(ResponsivePair(
            Section("代码纠错", "只生成文本和注释，不会编译或执行代码。", _code),
            Section("内容生成", "将选中文字作为指令；生成结果直接替换选区，共用下方的请求预算。"), 640));
        _assistantDetails.Children.Add(ResponsivePair(
            Section("隐私与传输", "最多发送 8192 字符的选区；可另带同一输入位置附近最多 2048 字符的上下文。密码等安全输入不采集。",
                _context),
            Section("请求预算", "请求独立于本地排序。API 密钥按当前 Windows 账户加密，不随配置导出。", _timeout, _tokens), 640));

        _zeroDetails.Children.Add(BackButton("ZeroCandidateBackButton"));
        _zeroDetails.Children.Add(SectionHeading("0 号候选设置", "ZeroCandidateSettingsHeading"));
        _zeroDetails.Children.Add(Section("生成方式",
            "自动生成已暂停，等待本地句法搭配的耗时与质量评估。原有配置已保留，本地调试和 V 模式可继续使用。",
            _zeroSource, _zeroMode, _zeroHint));

        var views = Stack(0, _managerOverview, _assistantDetails, _zeroDetails);
        views.Margin = new Thickness(16, 4, 16, 24);
        views.MaxWidth = 1040;
        _modelScroll.Content = views;
        Content = _modelScroll;
    }

    private Border ModelFeatureEntry(string title, string summary, string automationId, ToggleSwitch toggle,
        string pickerLabel, FrameworkElement modelPicker, Action openDetails) {
        var buttonContent = new Grid();
        var transparent = new SolidColorBrush(Microsoft.UI.Colors.Transparent);
        var labels = Stack(3, Heading(title), Note(summary));
        labels.Margin = new Thickness(0, 0, 104, 0);
        buttonContent.Children.Add(labels);
        buttonContent.Children.Add(new FontIcon { Glyph = "\uE76C", FontSize = 12,
            HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Center });
        var navigation = new Button {
            Content = buttonContent, Background = transparent,
            BorderThickness = new Thickness(0), Padding = new Thickness(16, 12, 16, 10),
            HorizontalAlignment = HorizontalAlignment.Stretch, HorizontalContentAlignment = HorizontalAlignment.Stretch
        };
        AutomationProperties.SetAutomationId(navigation, automationId);
        AutomationProperties.SetName(navigation, "打开" + title + "设置");
        navigation.Click += (_, _) => openDetails();
        toggle.HorizontalAlignment = HorizontalAlignment.Right;
        toggle.VerticalAlignment = VerticalAlignment.Center;
        toggle.Margin = new Thickness(0, 0, 40, 0);
        toggle.OnContent = "开";
        toggle.OffContent = "关";
        var entry = new Grid();
        entry.Children.Add(navigation);
        entry.Children.Add(toggle);
        var modelRow = new Grid {
            Background = transparent, ColumnSpacing = 12, Padding = new Thickness(16, 0, 16, 13)
        };
        modelRow.ColumnDefinitions.Add(new() { Width = GridLength.Auto });
        modelRow.ColumnDefinitions.Add(new() { Width = new GridLength(1, GridUnitType.Star) });
        var label = Note(pickerLabel);
        label.VerticalAlignment = VerticalAlignment.Center;
        AutomationProperties.SetAutomationId(label, automationId + "-ModelLabel");
        label.IsHitTestVisible = false;
        modelPicker.HorizontalAlignment = HorizontalAlignment.Left;
        modelRow.Children.Add(label);
        modelRow.Children.Add(modelPicker);
        Grid.SetColumn(modelPicker, 1);
        modelRow.Tapped += (_, args) => {
            // The label and whitespace are part of the entry. Tapping the
            // picker or its template must stay a normal model-selection action.
            var position = args.GetPosition(modelPicker);
            if (position.X >= 0 && position.Y >= 0 && position.X < modelPicker.ActualWidth &&
                position.Y < modelPicker.ActualHeight) return;
            openDetails();
            args.Handled = true;
        };
        return Card(Stack(0, entry, modelRow), padding: 0);
    }

    private static TextBlock SectionHeading(string title, string id) {
        var heading = Heading(title, 20);
        AutomationProperties.SetAutomationId(heading, id);
        AutomationProperties.SetHeadingLevel(heading, AutomationHeadingLevel.Level2);
        return heading;
    }

    private Button BackButton(string id) {
        var button = new Button { Content = "返回模型管理器" };
        AutomationProperties.SetAutomationId(button, id);
        button.Click += (_, _) => OpenOverview();
        return button;
    }
    internal void OpenOverview() => ShowManagerView(_managerOverview);

    private void ShowManagerView(StackPanel active) {
        foreach (var page in new[] { _managerOverview, _assistantDetails, _zeroDetails })
            page.Visibility = ReferenceEquals(page, active) ? Visibility.Visible : Visibility.Collapsed;
        _modelScroll.ChangeView(null, 0, null, true);
    }
    internal void OpenSelectionAssistantSettings() => ShowManagerView(_assistantDetails);
    internal void OpenZeroCandidateSettings() => ShowManagerView(_zeroDetails);

    private static bool CanAssignAssistantProfile(UserModelProfile profile) =>
        profile.Enabled && profile.ProtectedKey.Length != 0;

    private UserModelProfile? ActiveAssistantProfile() => _value.Profiles.FirstOrDefault(profile =>
        profile.Id == _value.ActiveProfile && CanAssignAssistantProfile(profile));

    private void ApplyModelChoices() {
        var choices = _value.Profiles.Where(CanAssignAssistantProfile)
            .Select(profile => new AssistantModelChoice(profile.Id, profile.Name)).ToArray();
        if (!_assistantChoices.SequenceEqual(choices)) {
            _assistantChoices = choices;
            _assistantModel.Items.Clear();
            foreach (var choice in _assistantChoices)
                _assistantModel.Items.Add(new ComboBoxItem { Content = choice.Name, Tag = choice.Id });
        }
        _assistantModel.IsEnabled = _assistantChoices.Length != 0;
        _assistantModel.SelectedIndex = Array.FindIndex(_assistantChoices, choice => choice.Id == _value.ActiveProfile);
    }

    private void ChooseAssistantProfile(string id) {
        if (_value.ActiveProfile == id || !_value.Profiles.Any(p => p.Id == id && CanAssignAssistantProfile(p))) return;
        var wasEnabled = _value.Enabled;
        if (!Save(_value with { ActiveProfile = id, Enabled = false, PrivacyConsent = false })) return;
        Apply();
        RenderProfiles();
        if (wasEnabled) _notify("V 模式模型已切换。请重新开启并确认隐私提示。", InfoBarSeverity.Informational);
    }
}
