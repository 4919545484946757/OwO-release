namespace OwO_Settings;

internal readonly record struct SettingsManualActions(bool SaveReload, bool ResetPage, bool PluginSettings)
{
    internal static SettingsManualActions ForPage(string page, bool autoSaveEnabled) {
        if (autoSaveEnabled) return default;
        var configuration = page is "schemes" or "candidates" or "intelligence" or "syntax" or "shortcuts" or "punctuation" or "general";
        return new(configuration || page == "models", configuration || page is "plugins" or "general",
            page.StartsWith("plugin:", StringComparison.Ordinal));
    }
}
