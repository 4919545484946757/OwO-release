using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;

namespace OwO_Settings;

internal sealed partial class ModelManagerPage {
    private const string StanzaModelName = "Stanza 简体中文句法模型";
    private StanzaModelStore _stanza = null!;
    private readonly TextBlock _stanzaStatus = Note("正在检查本地权重……");
    private readonly Button _stanzaDownload = new() { Content = "下载并安装", IsEnabled = false };
    private readonly Button _stanzaRemove = new() { Content = "移除模型", Visibility = Visibility.Collapsed, IsEnabled = false };
    private readonly Button _stanzaFolder = new() { Content = "打开所在文件夹", Visibility = Visibility.Collapsed, IsEnabled = false };
    private readonly DownloadProgressView _stanzaProgress = new("StanzaSyntaxModelProgress");
    private bool _stanzaBusy;

    private FrameworkElement CreateStanzaModelSection() {
        _stanza = new StanzaModelStore(_store.Root);
        var actions = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
        foreach (var button in new[] { _stanzaDownload, _stanzaRemove, _stanzaFolder }) actions.Children.Add(button);
        AutomationProperties.SetAutomationId(_stanzaStatus, "StanzaSyntaxModelStatus");
        AutomationProperties.SetAutomationId(_stanzaDownload, "StanzaSyntaxModelDownload");
        AutomationProperties.SetAutomationId(_stanzaRemove, "StanzaSyntaxModelRemove");
        AutomationProperties.SetAutomationId(_stanzaFolder, "StanzaSyntaxModelFolder");
        _stanzaDownload.Click += async (_, _) => await InstallStanzaModelAsync();
        _stanzaRemove.Click += async (_, _) => await RemoveStanzaModelAsync();
        _stanzaFolder.Click += async (_, _) => await OpenStanzaModelFolderAsync();
        var section = Section("中文句法模型（实验 · 可选）",
            "用于全拼整句的本地句法分析，不是选区大模型、0 号候选或对话模型。仅安装权重和模型描述；不安装 Python/PyTorch，不启动或启用 Stanza。",
            Heading(StanzaModelName, 16), _stanzaStatus, actions, _stanzaProgress);
        AutomationProperties.SetAutomationId(section, "StanzaSyntaxModelSection");
        section.Loaded += async (_, _) => await RefreshStanzaModelAsync();
        return section;
    }

    private static string StanzaSize(long bytes) => $"{bytes / 1048576.0:F1} MiB";

    private async Task RefreshStanzaModelAsync() {
        if (_stanzaBusy) return;
        SetStanzaActionsEnabled(false);
        try {
            // The store may validate several large files; avoid doing this
            // from the WinUI layout/loaded notification or button handler.
            var (size, present) = await Task.Run(() => (_stanza.InstalledBytes(), Directory.Exists(_stanza.Root)));
            if (_stanzaBusy) return;
            var installed = size is not null;
            _stanzaStatus.Text = installed
                ? $"{StanzaModelStore.Version} · 权重已安装 · {StanzaSize(size!.Value)}\n{_stanza.Root}"
                : $"{StanzaModelStore.Version} · {(present ? "文件不完整或未通过校验" : "未安装")} · 下载大小约 {StanzaSize(StanzaModelStore.DownloadBytes)}";
            _stanzaDownload.Visibility = installed ? Visibility.Collapsed : Visibility.Visible;
            _stanzaRemove.Visibility = installed || present ? Visibility.Visible : Visibility.Collapsed;
            _stanzaFolder.Visibility = installed ? Visibility.Visible : Visibility.Collapsed;
            SetStanzaActionsEnabled(true);
        } catch (Exception error) when (error is IOException or UnauthorizedAccessException or InvalidOperationException or InvalidDataException) {
            _stanzaStatus.Text = "无法读取 Stanza 权重状态。请检查模型目录的访问权限后重新打开设置中心。";
            SetStanzaActionsEnabled(false);
        }
    }

    private void SetStanzaActionsEnabled(bool enabled) {
        _stanzaDownload.IsEnabled = enabled;
        _stanzaRemove.IsEnabled = enabled;
        _stanzaFolder.IsEnabled = enabled;
    }

    private async Task InstallStanzaModelAsync() {
        if (_stanzaBusy) return;
        _stanzaBusy = true;
        SetStanzaActionsEnabled(false);
        try {
            var dialog = new ContentDialog {
                XamlRoot = XamlRoot, Title = "下载安装 Stanza 句法权重？",
                PrimaryButtonText = "下载并安装", CloseButtonText = "取消", DefaultButton = ContentDialogButton.Close,
                Content = Note($"Stanza 官方版本 {StanzaModelStore.Version}，约 {StanzaSize(StanzaModelStore.DownloadBytes)}。安装前会校验下载文件。\n\n仅安装权重及模型描述，不安装 Python/PyTorch，不启动或启用 Stanza。下载和安装均不发送输入内容。")
            };
            AutomationProperties.SetAutomationId(dialog, "InstallStanzaSyntaxModelDialog");
            if (await ShowDialogAsync(dialog) != ContentDialogResult.Primary) return;
            using var operation = _startDownload(StanzaModelName, CancellationToken.None);
            _stanzaProgress.Bind(operation);
            await operation.RunAsync(async token => {
                if (!await _stanza.InstallAsync(operation, token))
                    throw new InvalidOperationException("Stanza 权重未安装，请重试。");
                return true;
            });
        } catch (OperationCanceledException) { }
        catch (Exception error) {
            _notify(error is InvalidOperationException or InvalidDataException ? error.Message :
                "Stanza 权重安装失败，请检查网络、磁盘空间或访问权限。", InfoBarSeverity.Error);
        } finally {
            _stanzaProgress.Bind(null);
            _stanzaBusy = false;
            await RefreshStanzaModelAsync();
        }
    }

    private async Task RemoveStanzaModelAsync() {
        if (_stanzaBusy) return;
        _stanzaBusy = true;
        SetStanzaActionsEnabled(false);
        try {
            var dialog = new ContentDialog {
                XamlRoot = XamlRoot, Title = "移除 Stanza 句法权重？",
                PrimaryButtonText = "移除", CloseButtonText = "取消", DefaultButton = ContentDialogButton.Close,
                Content = Note("仅移除模型管理器安装的 Stanza 文件。句法分析的配置、其他模型和 API 连接均保留。")
            };
            AutomationProperties.SetAutomationId(dialog, "RemoveStanzaSyntaxModelDialog");
            if (await ShowDialogAsync(dialog) != ContentDialogResult.Primary) return;
            var removed = await Task.Run(_stanza.Remove);
            _notify(removed ? "已移除 Stanza 句法权重。" : "未找到可移除的 Stanza 句法权重。",
                removed ? InfoBarSeverity.Success : InfoBarSeverity.Informational);
        } catch (Exception error) when (error is IOException or UnauthorizedAccessException or InvalidOperationException or InvalidDataException) {
            _notify(error is InvalidDataException ? error.Message :
                "无法移除 Stanza 权重。请检查文件是否在用，或模型目录是否可写。", InfoBarSeverity.Warning);
        } finally {
            _stanzaBusy = false;
            await RefreshStanzaModelAsync();
        }
    }

    private async Task OpenStanzaModelFolderAsync() {
        try {
            var folder = await Windows.Storage.StorageFolder.GetFolderFromPathAsync(_stanza.Root);
            if (!await Windows.System.Launcher.LaunchFolderAsync(folder))
                _notify("无法打开 Stanza 权重目录。", InfoBarSeverity.Warning);
        } catch {
            _notify("Stanza 权重目录不可访问。", InfoBarSeverity.Warning);
        }
    }
}
