using System.Text.Json;
using OwO_Settings;

if (args.Length != 1 || !File.Exists(args[0])) throw new ArgumentException("Pass owo_config_shell.exe.");
var root = Path.Combine(Path.GetTempPath(), "OwO-settings-modules-" + Guid.NewGuid().ToString("N"));
var checks = 0;
void Check(bool value, string message) {
    if (!value) throw new Exception(message);
    ++checks;
}
void Reject(Action action, string message) {
    try { action(); } catch (InvalidOperationException) { ++checks; return; }
    throw new Exception("Expected rejection: " + message);
}
string Json(object? value) => JsonSerializer.Serialize(value);
try {
    var client = new ConfigShellClient(Path.Combine(root, "owo.conf"), Path.GetFullPath(args[0]));
    var defaults = await client.LoadDefaultsAsync();
    Check(defaults.PinyinSymbolCompatibilityEnabled, "Symbol compatibility defaults to enabled");
    Check(defaults.PinyinPreviewLocation == "candidate", "Preview defaults to candidate bar");
    Check(!defaults.StanzaEnabled && defaults.StanzaBoundaryComparisonEnabled && !defaults.SyntaxCollocationEnabled,
        "Stanza is opt-in; retain the independent defaults for boundary comparison and collocations");
    await client.SaveAsync(defaults with { StanzaEnabled = true, StanzaBoundaryComparisonEnabled = false, SyntaxCollocationEnabled = true });
    var syntax = await client.LoadAsync();
    Check(syntax.StanzaEnabled && !syntax.StanzaBoundaryComparisonEnabled && syntax.SyntaxCollocationEnabled,
        "All three syntax switches round trip independently");
    await client.SaveAsync(syntax with { StanzaEnabled = false });
    Check(Json(await client.LoadAsync()) == Json(syntax with { StanzaEnabled = false }),
        "Disabling Stanza preserves the cross-boundary and local-collocation preferences");
    await client.SaveAsync(defaults with { PinyinPreviewLocation = "input" });
    Check((await client.LoadAsync()).PinyinPreviewLocation == "input", "Input-position setting round trips");
    Check(defaults.SelectionAssistantShortcuts.SequenceEqual(new[] { "V" }), "V mode defaults to V");
    Check(defaults.GameModeEnabled && defaults.GameModeShortcuts.SequenceEqual(new[] { "Ctrl+Shift+Space" }),
        "Automatic game mode and the scene-switch chord are enabled by default");
    await client.SaveAsync(defaults with { GameModeEnabled = false, GameModeShortcuts = ["Ctrl+Shift+G"] });
    var game = await client.LoadAsync();
    Check(!game.GameModeEnabled && game.GameModeShortcuts.SequenceEqual(new[] { "Ctrl+Shift+G" }),
        "Game mode and its binding round trip through the native configuration backend");
    Reject(() => ShortcutSettingsValidation.Validate(defaults with { GameModeShortcuts = ["Ctrl+Space"] }),
        "Game shortcut must not shadow scheme switching");
    await client.SaveAsync(defaults with { SelectionAssistantShortcuts = ["Ctrl+Shift+J"] });
    Check((await client.LoadAsync()).SelectionAssistantShortcuts.SequenceEqual(new[] { "Ctrl+Shift+J" }),
        "V mode shortcut round trips through the native configuration backend");
    await client.SaveAsync(defaults);
    var before = File.ReadAllBytes(client.ConfigPath);
    var modules = new SettingsModules();
    var fields = modules.Modules.SelectMany(m => m.Fields).ToArray();
    var properties = typeof(SettingsSnapshot).GetProperties();
    Check(modules.Modules.Select(m => m.Id).Distinct().Count() == modules.Modules.Count, "Unique module identity");
    Check(fields.Select(f => f.Key).Distinct().Count() == properties.Length, "Every field has exactly one owner");
    Check(modules.PageFor(nameof(SettingsSnapshot.StanzaEnabled)) == "syntax" &&
        modules.PageFor(nameof(SettingsSnapshot.StanzaBoundaryComparisonEnabled)) == "syntax" &&
        modules.PageFor(nameof(SettingsSnapshot.SyntaxCollocationEnabled)) == "syntax",
        "All syntax settings belong to the standalone syntax page");
    Check(modules.PageFor(nameof(SettingsSnapshot.SelectionAssistantShortcuts)) == "models",
        "V mode shortcut belongs to model settings, not the input scheme shortcuts page");
    var editors = new MemoryEditors();
    modules.Load(defaults, editors);
    Check(Json(modules.Capture(defaults, editors)) == Json(defaults), "All fields load/capture without loss");
    foreach (var property in properties) {
        var previous = property.GetValue(defaults)!;
        object changed = previous switch {
            bool boolean => !boolean,
            uint number => number + 1,
            string => "plugin:test.input/table",
            IReadOnlyList<string> => new[] { "Ctrl+F12" },
            _ => throw new Exception("Uncovered field type")
        };
        editors.Set(property.Name, changed);
        var captured = modules.Capture(defaults, editors);
        foreach (var other in properties)
            Check(Json(other.GetValue(captured)) == Json(other.Name == property.Name ? changed : other.GetValue(defaults)),
                "Field isolation: " + property.Name + " must not change " + other.Name);
        modules.Load(defaults, editors);
    }
    var full = InputSchemeSettingsPolicy.Resolve("full_pinyin");
    var exact = InputSchemeSettingsPolicy.Resolve("exact_code");
    var plugin = InputSchemeSettingsPolicy.Resolve("plugin:example.input/cangjie");
    var unknown = InputSchemeSettingsPolicy.Resolve("future-scheme");
    var future = new InputSchemeOption("future.phonetic", "未来音码", "", "",
        SettingsCapability.CandidateDisplay | SettingsCapability.Correction);
    var allCapabilities = Enum.GetValues<SettingsCapability>().Aggregate(SettingsCapability.None, (a, b) => a | b);
    Check(full.Supports(allCapabilities), "Full pinyin supports all currently connected settings");
    Check(string.IsNullOrEmpty(full.Capabilities), "Full pinyin does not show the passive capability banner");
    Check(!string.IsNullOrEmpty(exact.Capabilities) && !string.IsNullOrEmpty(plugin.Capabilities),
        "Other scheme explanations are not removed by the full pinyin UI change");
    Check(exact.Supports(SettingsCapability.UserLearning | SettingsCapability.ModelRanking | SettingsCapability.CandidatePartition), "Exact code keeps scheme-independent core features");
    Check(!exact.Supports(SettingsCapability.Correction) && !exact.Supports(SettingsCapability.UserCompletion) &&
        !exact.Supports(SettingsCapability.SingleCharacterFirst), "Exact code excludes pinyin assistance");
    Check(plugin.Supports(SettingsCapability.CandidateDisplay | SettingsCapability.EncodingCursor |
        SettingsCapability.CandidatePaging | SettingsCapability.LanguageSwitch | SettingsCapability.RawCommit), "Plugin host controls remain configurable");
    Check(!plugin.Supports(SettingsCapability.UserLearning) && !plugin.Supports(SettingsCapability.ChinesePunctuation), "Plugin must not inherit unconnected core features");
    Check(plugin.OwnerPluginId == "example.input" && plugin.Id == "plugin:example.input/cangjie", "Plugin settings identity is retained");
    Check(unknown.SettingsCapabilities == SettingsCapability.None, "Unknown schemes fail closed");
    Check(future.Supports(SettingsCapability.Correction) && !future.Supports(SettingsCapability.UserCompletion), "Feature gating does not require a full_pinyin ID");

    var wubi = InputSchemeSettingsPolicy.Plugin("plugin:owo.plugin.wubi86/wubi86", "五笔86", "zh-Hans");
    var discovered = InputSchemeSettingsPolicy.Refresh([wubi, wubi], full);
    Check(discovered.Count(s => s.Id == wubi.Id) == 1, "Discovery deduplicates canonical Wubi identity");
    Check(wubi.OwnerPluginId == "owo.plugin.wubi86" && !wubi.Supports(SettingsCapability.Correction),
        "Wubi keeps isolated ownership and no pinyin assistance");
    var missing = InputSchemeSettingsPolicy.Refresh([], wubi);
    Check(missing.Single(s => s.Id == wubi.Id).Description.Contains("不可用"),
        "Missing runtime remains visible with explicit unavailable status");
    Check(InputSchemeSettingsPolicy.Refresh([wubi], missing.Last()).Single(s => s.Id == wubi.Id).Description == "zh-Hans",
        "Rediscovery clears unavailable status");
    Check(InputSchemeSettingsPolicy.NeedsFallback(wubi.Id, "owo.plugin.wubi86") &&
        !InputSchemeSettingsPolicy.NeedsFallback(full.Id, "owo.plugin.wubi86") &&
        !InputSchemeSettingsPolicy.NeedsFallback(plugin.Id, "owo.plugin.wubi86"),
        "Disable fallback affects only the owning plugin");
    await client.SaveAsync(defaults with { InputScheme = wubi.Id });
    Check((await client.LoadAsync()).InputScheme == wubi.Id, "Real config backend persists Wubi selection");
    await client.SaveAsync(defaults with { InputScheme = "full_pinyin" });
    Check((await client.LoadAsync()).InputScheme == "full_pinyin", "Real config backend persists pinyin fallback");
    var english = InputSchemeSettingsPolicy.Resolve("english");
    Check(english.Supports(SettingsCapability.LanguageSwitch) && !english.Supports(SettingsCapability.CandidateDisplay), "English is pass-through with scheme switching");
    var legacy = InputSchemeSettingsPolicy.BuildOrder("", wubi.Id, ["full_pinyin", "english", "exact_code", wubi.Id]);
    Check(legacy.SequenceEqual(new[] { wubi.Id, "english", "!full_pinyin", "!exact_code" }), "Legacy scheme remains first; English remains enabled");
    var order = $"!full_pinyin;english;{wubi.Id};!exact_code";
    await client.SaveAsync(defaults with { InputScheme = "english", InputSchemeOrder = order });
    var savedOrder = await client.LoadAsync();
    Check(savedOrder.InputScheme == "english" && savedOrder.InputSchemeOrder == order, "Native config persists ordered switches");
    Check(InputSchemeSettingsPolicy.DisablePlugin(["!english", wubi.Id, "!full_pinyin"], wubi.OwnerPluginId!)
        .SequenceEqual(new[] { "english", "!" + wubi.Id, "!full_pinyin" }), "Disabling last plugin leaves safe keyboard fallback");
    // Return the isolated file to the baseline expected by the remaining module checks.
    File.WriteAllBytes(client.ConfigPath, before);

    var changedAll = defaults with { CandidatePageSize = 9, CandidateWrapLength = 40,
        PinyinPreviewLocation = "input",
        CandidatePartitionEnabled = !defaults.CandidatePartitionEnabled,
        CandidateSingleCharacterFirstEnabled = !defaults.CandidateSingleCharacterFirstEnabled,
        ChinesePunctuationEnabled = !defaults.ChinesePunctuationEnabled, ChinesePunctuationMask = 3,
        UserLearningEnabled = !defaults.UserLearningEnabled, UserLearningSensitivity = 2,
        ModelRankingEnabled = !defaults.ModelRankingEnabled, ModelTimeoutMs = 19,
        SyntaxCollocationEnabled = true, StanzaEnabled = true, StanzaBoundaryComparisonEnabled = false,
        UserCompletionEnabled = !defaults.UserCompletionEnabled, UserCompletionMaxSyllables = 7,
        CorrectionShortcuts = new[] { "Ctrl+F12" } };
    foreach (var scheme in new[] { full, exact, plugin, unknown, future }) {
        foreach (var page in modules.Modules.Select(m => m.Page).Distinct().Append("unrelated-page")) {
            modules.Load(changedAll, editors);
            modules.ResetPage(page, defaults, editors, scheme);
            var result = modules.Capture(changedAll, editors);
            foreach (var property in properties) {
                var reset = modules.PageFor(property.Name) == page && scheme.Supports(modules.Field(property.Name).Capability);
                Check(Json(property.GetValue(result)) == Json(property.GetValue(reset ? defaults : changedAll)),
                    "Scoped reset: " + scheme.Id + "/" + page + "/" + property.Name);
            }
        }
    }
    modules.Load(changedAll, editors);
    foreach (var scheme in new[] { exact, plugin, full }) {
        foreach (var field in fields) _ = scheme.Supports(field.Capability);
        Check(Json(modules.Capture(changedAll, editors)) == Json(changedAll), "Switching capability policy retains dormant configuration");
    }
    editors.Remove(nameof(SettingsSnapshot.InputScheme));
    Reject(() => modules.ValidateEditors(editors), "Missing editor");
    editors.Set(nameof(SettingsSnapshot.InputScheme), "full_pinyin");
    editors.Set("unknown", true);
    Reject(() => modules.ValidateEditors(editors), "Unknown editor");
    editors.Remove("unknown");
    foreach (var invalid in new[] { double.NaN, double.PositiveInfinity, -1.0, 1.5, 10.0, (double)uint.MaxValue })
        Reject(() => SettingsModules.UnsignedNumber(invalid, 1, 9, "页数"), "Invalid numeric editor value");
    Check(SettingsModules.UnsignedNumber(1, 1, 9, "页数") == 1 &&
        SettingsModules.UnsignedNumber(9, 1, 9, "页数") == 9 &&
        SettingsModules.UnsignedNumber(0, 0, 8, "补全") == 0, "Numeric boundaries");
    ShortcutSettingsValidation.Validate(defaults);
    Reject(() => ShortcutSettingsValidation.Validate(defaults with { LanguageShortcuts = defaults.RawInputShortcuts,
        LanguageShortcutEnabled = true, RawInputShortcutEnabled = true }), "Shared shortcut conflict validation");
    Reject(() => ShortcutSettingsValidation.Validate(defaults with { PunctuationShortcutEnabled = true,
        PunctuationShortcuts = Array.Empty<string>() }), "Empty enabled punctuation shortcut");
    Check(before.SequenceEqual(File.ReadAllBytes(client.ConfigPath)), "Module edits/tests do not write runtime settings");
    Console.WriteLine($"PASS: {checks} settings module/policy checks, {modules.Modules.Count} modules, {fields.Length} fields.");
} finally { if (Directory.Exists(root)) Directory.Delete(root, recursive: true); }

internal sealed class MemoryEditors : ISettingsEditors
{
    private readonly Dictionary<string, object?> _values = typeof(SettingsSnapshot).GetProperties()
        .ToDictionary(p => p.Name, _ => (object?)null);
    public IReadOnlyCollection<string> Keys => _values.Keys;
    public T Read<T>(string key) => (T)_values[key]!;
    public void Write<T>(string key, T value) => _values[key] = value;
    internal void Set(string key, object value) => _values[key] = value;
    internal void Remove(string key) => _values.Remove(key);
}
