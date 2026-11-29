namespace OwO_Settings;

internal static class ShortcutSettingsValidation
{
    internal static List<string> ActiveInputShortcuts(SettingsSnapshot snapshot)
    {
        var shortcuts = new List<string>();
        if (snapshot.CorrectionShortcutEnabled) shortcuts.AddRange(snapshot.CorrectionShortcuts);
        if (snapshot.LanguageShortcutEnabled) shortcuts.AddRange(snapshot.LanguageShortcuts);
        if (snapshot.RawInputShortcutEnabled) shortcuts.AddRange(snapshot.RawInputShortcuts);
        if (snapshot.SeparatorShortcutEnabled) {
            shortcuts.AddRange(snapshot.SeparatorShortcuts);
        }
        if (snapshot.CursorLeftShortcutEnabled) shortcuts.AddRange(snapshot.CursorLeftShortcuts);
        if (snapshot.CursorRightShortcutEnabled) shortcuts.AddRange(snapshot.CursorRightShortcuts);
        if (snapshot.PreviousPageShortcutEnabled) shortcuts.AddRange(snapshot.PreviousPageShortcuts);
        if (snapshot.NextPageShortcutEnabled) shortcuts.AddRange(snapshot.NextPageShortcuts);
        if (snapshot.ExpandedPreviousPageShortcutEnabled) shortcuts.AddRange(snapshot.ExpandedPreviousPageShortcuts);
        if (snapshot.ExpandedNextPageShortcutEnabled) shortcuts.AddRange(snapshot.ExpandedNextPageShortcuts);
        if (snapshot.PunctuationShortcutEnabled) {
            var punctuation = snapshot.PunctuationShortcuts;
            shortcuts.AddRange(punctuation);
        }
        return shortcuts;
    }

    internal static bool GameShortcutOccupied(SettingsSnapshot snapshot, string key) =>
        ActiveInputShortcuts(snapshot).Contains(key) || snapshot.SelectionAssistantShortcuts.Contains(key) ||
        snapshot.TextNavigationShortcutEnabled && snapshot.TextNavigationShortcuts.Contains(key);

    internal static void Validate(SettingsSnapshot snapshot)
    {
        if (snapshot.SeparatorShortcutEnabled && snapshot.SeparatorShortcuts.Count == 0)
            throw new InvalidOperationException("启用拼音分割快捷键前，请添加至少一种绑定方案。");
        if (snapshot.PunctuationShortcutEnabled && snapshot.PunctuationShortcuts.Count == 0)
            throw new InvalidOperationException("启用中文标点快捷键前，请先添加至少一种绑定方案。");
        var shortcuts = ActiveInputShortcuts(snapshot);
        if (snapshot.GameModeEnabled) {
            if (snapshot.GameModeShortcuts.Count == 0)
                throw new InvalidOperationException("启用全屏游戏模式前，请添加切换场景的快捷键。");
            if (snapshot.GameModeShortcuts.Any(key => key == "Ctrl+Z" || GameShortcutOccupied(snapshot, key)))
                throw new InvalidOperationException("游戏场景快捷键与其他已启用的快捷键冲突。");
            shortcuts.AddRange(snapshot.GameModeShortcuts);
        }
        if (shortcuts.Count != shortcuts.Distinct(StringComparer.Ordinal).Count())
            throw new InvalidOperationException("启用的快捷键不能重复。");
    }
}
