using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml;

namespace OwO_Settings;

internal static class PluginCardSurface
{
    private const double CatalogHeight = 168;
    private static readonly Windows.UI.ViewManagement.UISettings CaptionSettings = new();

    // Installed and online rows share the same footprint. DIPs follow
    // display scale, and extra height preserves users' Windows text scaling.
    internal static void SizeCatalogFrame(FrameworkElement frame)
    {
        var height = Math.Ceiling(CatalogHeight * Math.Max(1, CaptionSettings.TextScaleFactor));
        if (frame.HorizontalAlignment != HorizontalAlignment.Stretch)
            frame.HorizontalAlignment = HorizontalAlignment.Stretch;
        if (frame.Height != height) frame.Height = height;
    }

    internal static void TrimWithTooltip(TextBlock text, string content)
    {
        text.Text = content;
        ToolTipService.SetToolTip(text, string.IsNullOrWhiteSpace(content) ? null : content);
    }

    // The normal card fill is translucent. An opaque, theme-aware backing keeps
    // page decoration outside the options without changing the card's own fill.
    internal static Border Wrap(FrameworkElement content, Style backingStyle)
    {
        return new Border { Style = backingStyle, Child = content };
    }
}
