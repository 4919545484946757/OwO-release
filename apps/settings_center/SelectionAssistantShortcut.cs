using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;

namespace OwO_Settings;

public sealed partial class MainPage
{
    private IReadOnlyList<string> _selectionAssistantShortcuts = ["V"];
    private Button? _selectionAssistantShortcutButton;
    private bool IsCapturingSelectionAssistantShortcut => _shortcutCaptureTarget is not null &&
        ReferenceEquals(_shortcutCaptureTarget, _selectionAssistantShortcutButton);

    private FrameworkElement CreateSelectionAssistantShortcutEditor()
    {
        var panel = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
        var binding = _selectionAssistantShortcutButton = new Button { MinWidth = 76 };
        AutomationProperties.SetAutomationId(binding, "SelectionAssistantShortcutBinding");
        binding.Click += ShortcutButton_Click;
        binding.LostFocus += (_, _) => {
            if (IsCapturingSelectionAssistantShortcut) CancelShortcutCapture();
        };
        var reset = new Button { Content = "恢复默认" };
        AutomationProperties.SetAutomationId(reset, "SelectionAssistantShortcutReset");
        reset.Click += (_, _) => {
            CancelShortcutCapture();
            ApplySelectionAssistantShortcut("V");
        };
        panel.Children.Add(binding);
        panel.Children.Add(reset);
        UpdateSelectionAssistantShortcutButton();
        return panel;
    }

    private void SetSelectionAssistantShortcuts(IReadOnlyList<string> shortcuts)
    {
        _selectionAssistantShortcuts = shortcuts;
        UpdateSelectionAssistantShortcutButton();
    }

    private void UpdateSelectionAssistantShortcutButton()
    {
        if (_selectionAssistantShortcutButton is not { } button) return;
        var display = string.Join(" / ", _selectionAssistantShortcuts);
        button.Content = display;
        AutomationProperties.SetName(button, $"更改 V 模式快捷键：{display}");
    }

    private void ApplySelectionAssistantShortcut(string shortcut)
    {
        if (!_settingsLoaded) {
            ShowStatus("请先加载配置，再修改 V 模式快捷键。", InfoBarSeverity.Warning);
            return;
        }
        // 系统撤销以及长按触发的输入方案切换都必须继续透传给原动作。
        if (shortcut == "Ctrl+Z" || shortcut == "Ctrl+Space" && LanguageShortcutEnabled.IsOn &&
            ShortcutValues("language").Contains("Ctrl+Space", StringComparer.Ordinal)) {
            ShowStatus("该组合键已用于文本撤销或切换输入方案，请选择其他快捷键。", InfoBarSeverity.Warning);
            return;
        }
        if (_selectionAssistantShortcuts.Count == 1 && _selectionAssistantShortcuts[0] == shortcut) return;
        SetSelectionAssistantShortcuts([shortcut]);
        QueueSettingsAutoSave();
        ShowStatus(AutoSaveSettings.IsOn ? $"V 模式快捷键已改为 {shortcut}。" :
            $"V 模式快捷键已改为 {shortcut}，请点击“保存”。", InfoBarSeverity.Informational);
    }
}
