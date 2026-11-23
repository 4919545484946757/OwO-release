using System.Globalization;

namespace OwO_Settings;

// A resource-only catalog. Neither discovery nor installation starts Python,
// activates a ranking backend, or changes input-method configuration.
internal sealed class StanzaModelStore {
    internal const string Version = "1.10.0";
    private const string InstallId = "zh-hans-gsdsimp-v" + Version;
    private const string ReceiptName = "owo-verified.txt";
    private const string RegistryUrl = "https://raw.githubusercontent.com/stanfordnlp/stanza-resources/6c91e03e9281e297a6d7a7d0649a6c7b642058da/resources_1.10.0.json";
    private const string WeightsUrl = "https://huggingface.co/stanfordnlp/stanza-zh-hans/resolve/82f2856d1cf4f933738a8a84b5ad959d156040a0/models/";

    internal sealed record Resource(string Path, ModelAsset Asset);
    internal static IReadOnlyList<Resource> Catalog { get; } = Array.AsReadOnly<Resource>([
        new("resources.json", new(RegistryUrl, 434061, "3efb2833a67c0184fac2ea9986c04f9585bfb89fb943a4ab1a6bcbed641d6be0")),
        Weight("tokenize/gsdsimp.pt", 1383326, "962f2578e2a3dabeb4671053372eb1bd092357921904233556c8d77a46440882"),
        Weight("pos/gsdsimp_nocharlm.pt", 21285503, "0dea6b43c267b408fc7c353e41b449a06bff309a93ba75fa63db32bf9f388cb7"),
        Weight("lemma/gsdsimp_nocharlm.pt", 6592066, "8fe38f6b081d939662a4e78a4350a2253f879c41004327ac6fb78d7078bdeea2"),
        Weight("depparse/gsdsimp_nocharlm.pt", 103928202, "7a3f038233a772c50372a58b58a05ca0c3b0be9c88d6ed7b2664373c0ef741f6"),
        Weight("pretrain/fasttext157.pt", 306614467, "630daf461d1dc6f49642ee534102bf08783866949f7f046cf2df3667dcc5e112"),
    ]);
    internal static long DownloadBytes { get; } = Catalog.Sum(resource => resource.Asset.Bytes);

    private readonly string _parent;
    private readonly IReadOnlyList<Resource> _resources;
    internal string Root { get; }

    internal StanzaModelStore(string modelRoot, IReadOnlyList<Resource>? testResources = null) {
        _parent = Path.Combine(Path.GetFullPath(modelRoot), "stanza");
        Root = Path.Combine(_parent, InstallId);
        // The test seam can substitute bytes/hashes, not destination paths or remote endpoints.
        if (testResources is not null && (testResources.Count != Catalog.Count ||
            !testResources.Zip(Catalog).All(pair => pair.First.Path == pair.Second.Path && pair.First.Asset.Url == pair.Second.Asset.Url)))
            throw new ArgumentException("Unexpected Stanza resource layout.", nameof(testResources));
        _resources = testResources is null ? Catalog : testResources.ToArray();
    }

    private static Resource Weight(string name, long bytes, string sha256) => new("zh-hans/" + name, new(WeightsUrl + name, bytes, sha256));
    private static string In(string root, string relative) => Path.Combine(root, relative.Replace('/', Path.DirectorySeparatorChar));

    private static FileAttributes? Attributes(string path) {
        try { return File.GetAttributes(path); }
        catch (FileNotFoundException) { return null; }
        catch (DirectoryNotFoundException) { return null; }
    }

    private static void CheckDirectories(string path) {
        for (DirectoryInfo? item = new(path); item is not null; item = item.Parent)
            if (Attributes(item.FullName) is FileAttributes attrs &&
                (attrs & (FileAttributes.Directory | FileAttributes.ReparsePoint)) != FileAttributes.Directory)
                throw new InvalidDataException("Stanza 模型目录中存在链接或非目录路径。");
    }

    private static bool IsRegular(string path) => Attributes(path) is FileAttributes attrs &&
        (attrs & (FileAttributes.Directory | FileAttributes.ReparsePoint)) == 0;

    private FileStream OpenMutationLock() {
        CheckDirectories(_parent);
        Directory.CreateDirectory(_parent);
        CheckDirectories(_parent);
        var path = In(_parent, ".weights.lock");
        if (Attributes(path) is not null && !IsRegular(path)) throw new InvalidDataException("Stanza 下载目录中的锁文件不安全。");
        return new FileStream(path, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
    }

    private string? ReceiptValue(string root) {
        var receipt = new List<string>(_resources.Count + 1) { InstallId };
        foreach (var resource in _resources) {
            var path = In(root, resource.Path);
            CheckDirectories(Path.GetDirectoryName(path)!);
            if (!IsRegular(path)) return null;
            var file = new FileInfo(path);
            if (file.Length != resource.Asset.Bytes) return null;
            receipt.Add(resource.Asset.Sha256 + ":" + file.LastWriteTimeUtc.Ticks.ToString(CultureInfo.InvariantCulture));
        }
        return string.Join('\n', receipt);
    }

    internal long? InstalledBytes() {
        try {
            CheckDirectories(Root);
            var receiptFile = In(Root, ReceiptName);
            if (!IsRegular(receiptFile) || new FileInfo(receiptFile).Length > 4096) return null;
            var expected = ReceiptValue(Root);
            return expected is not null && File.ReadAllText(receiptFile) == expected ? _resources.Sum(x => x.Asset.Bytes) : null;
        } catch (IOException) { return null; }
        catch (InvalidDataException) { return null; }
        catch (UnauthorizedAccessException) { return null; }
    }

    private static bool OfficialEndpoint(Uri uri, bool registry) {
        if (registry) return uri.AbsoluteUri == RegistryUrl;
        return LocalModelStore.AllowedDownload(uri) &&
            (uri.IdnHost == "huggingface.co" || uri.IdnHost.EndsWith(".huggingface.co", StringComparison.Ordinal) ||
             uri.IdnHost.EndsWith(".hf.co", StringComparison.Ordinal));
    }

    internal async Task<bool> InstallAsync(DownloadOperation operation, CancellationToken token, HttpMessageHandler? testHandler = null) {
        token.ThrowIfCancellationRequested();
        using var gate = OpenMutationLock();
        if (InstalledBytes() is not null) return true;
        ValidateManagedLayout(Root);
        var bytes = _resources.Sum(x => x.Asset.Bytes);
        if (new DriveInfo(Path.GetPathRoot(Root)!).AvailableFreeSpace < bytes + 8L * 1024 * 1024)
            throw new InvalidOperationException("Stanza 模型所在磁盘空间不足。");

        using var client = new HttpClient(testHandler ?? new HttpClientHandler { AllowAutoRedirect = false, UseCookies = false }) {
            Timeout = Timeout.InfiniteTimeSpan
        };
        var stage = In(_parent, ".download-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(stage);
        long downloaded = 0;
        try {
            foreach (var resource in _resources) {
                token.ThrowIfCancellationRequested();
                var dest = In(stage, resource.Path);
                var directory = Path.GetDirectoryName(dest)!;
                CheckDirectories(directory);
                Directory.CreateDirectory(directory);
                CheckDirectories(directory);
                await LocalModelStore.FetchAsync(client, resource.Asset, dest, operation, downloaded, bytes, token,
                    endpoint => OfficialEndpoint(endpoint, resource.Path == "resources.json")).ConfigureAwait(false);
                downloaded += resource.Asset.Bytes;
            }
            operation.Processing("正在确认模型文件");
            var receipt = ReceiptValue(stage) ?? throw new InvalidDataException("Stanza 临时文件不完整。");
            using (var receiptFile = new FileStream(In(stage, ReceiptName), FileMode.CreateNew, FileAccess.Write, FileShare.None))
            using (var writer = new StreamWriter(receiptFile)) writer.Write(receipt);
            token.ThrowIfCancellationRequested();
            ValidateManagedLayout(Root);
            string? old = null;
            if (Directory.Exists(Root)) {
                old = In(_parent, ".replace-" + Guid.NewGuid().ToString("N"));
                Directory.Move(Root, old);
            }
            try { Directory.Move(stage, Root); }
            catch {
                if (old is not null && Attributes(Root) is null) Directory.Move(old, Root);
                throw;
            }
            if (old is not null) DeleteManagedTree(old);
            return true;
        } finally { DeleteManagedTree(stage); }
    }

    internal bool Remove() {
        if (Attributes(Root) is null) return false;
        using var gate = OpenMutationLock();
        return DeleteManagedTree(Root);
    }

    private bool ValidateManagedLayout(string root) {
        CheckDirectories(root);
        if (Attributes(root) is null) return false;
        var files = _resources.Select(x => In(root, x.Path)).Append(In(root, ReceiptName)).ToHashSet(StringComparer.OrdinalIgnoreCase);
        var folders = ManagedDirectories(root).ToHashSet(StringComparer.OrdinalIgnoreCase);
        foreach (var dir in folders) {
            CheckDirectories(dir);
            if (!Directory.Exists(dir)) continue;
            foreach (var child in Directory.EnumerateFileSystemEntries(dir)) {
                if (folders.Contains(child)) CheckDirectories(child);
                else if (!files.Contains(child) || !IsRegular(child))
                    throw new InvalidDataException("Stanza 管理目录包含非下载文件或链接，未删除任何文件。");
            }
        }
        return true;
    }

    private IEnumerable<string> ManagedDirectories(string root) {
        yield return root;
        foreach (var resource in _resources) {
            var dir = Path.GetDirectoryName(In(root, resource.Path));
            while (dir is not null && !string.Equals(dir, root, StringComparison.OrdinalIgnoreCase)) {
                yield return dir;
                dir = Path.GetDirectoryName(dir);
            }
        }
    }

    private bool DeleteManagedTree(string root) {
        if (!ValidateManagedLayout(root)) return false;
        foreach (var path in _resources.Select(x => In(root, x.Path)).Append(In(root, ReceiptName)))
            if (IsRegular(path)) File.Delete(path);
        foreach (var dir in ManagedDirectories(root).Distinct(StringComparer.OrdinalIgnoreCase).OrderByDescending(x => x.Length))
            if (Directory.Exists(dir)) Directory.Delete(dir); // Never recursively delete a user directory.
        return true;
    }
}
