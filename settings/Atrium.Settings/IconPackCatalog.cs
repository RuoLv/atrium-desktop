using System.Text.Json.Nodes;

namespace Atrium.Settings;

// One icon pack installed under <data>/Icons: what the settings page lists, with a few pictures to
// show. Reading never throws: a pack with a broken manifest still lists with its folder name.
internal sealed record IconPackInfo(string Id, string Name, string Version, string Author, int IconCount, int SlotCount, IReadOnlyList<string> PreviewFiles);

// The icon packs on disk (docs/ICON-PACKS.md). Pure file work: no UI namespaces, so SettingsChecks
// can exercise it.
internal static class IconPackCatalog
{
    // The taskbar's own entries a pack may draw, in the bar's order (docs/ICON-PACKS.md): the start menu
    // logo, Launchpad, Spotlight, the tray, notifications and file stacks.
    internal static readonly string[] DockSlots = ["start", "launchpad", "spotlight", "tray", "notifications", "stacks"];
    private static readonly string[] ImageExtensions = [".png", ".ico", ".jpg", ".jpeg", ".webp", ".bmp", ".gif", ".tif", ".tiff"];
    private const int PreviewCount = 4;

    internal static string DefaultRoot => Path.Combine(CoreClient.DataDirectory, "Icons");

    internal static bool IsImagePath(string path)
    {
        string extension = Path.GetExtension(path);
        return ImageExtensions.Contains(extension, StringComparer.OrdinalIgnoreCase);
    }

    internal static bool IsSafeRelativePath(string path)
    {
        if (string.IsNullOrEmpty(path) || path.Length > 260) return false;
        if (path[0] is '/' or '\\' || path.Contains(':')) return false;
        foreach (char ch in path)
            if (ch < ' ') return false;
        foreach (string part in path.Split('/', '\\'))
            if (part.Length == 0 || part is "." or "..") return false;
        return true;
    }

    internal static IReadOnlyList<IconPackInfo> List(string? root = null)
    {
        string directory = root ?? DefaultRoot;
        var packs = new List<IconPackInfo>();
        try
        {
            if (!Directory.Exists(directory)) return packs;
            foreach (string path in Directory.EnumerateDirectories(directory))
            {
                string name = Path.GetFileName(path);
                if (name.StartsWith('.')) continue; // imports in progress
                if (Read(path) is { } pack) packs.Add(pack);
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return packs;
        }
        return [.. packs.OrderBy(p => p.Name, StringComparer.CurrentCultureIgnoreCase)];
    }

    internal static IconPackInfo? Read(string directory)
    {
        try
        {
            if (!Directory.Exists(directory)) return null;
            string id = Path.GetFileName(directory);
            string name = id, version = "", author = "";
            var manifest = ReadManifest(Path.Combine(directory, "pack.json"));
            if (manifest is JsonObject o)
            {
                if (o["name"] is JsonValue n && n.TryGetValue(out string? manifestName) && !string.IsNullOrWhiteSpace(manifestName)) name = manifestName.Trim();
                if (o["version"] is JsonValue v && v.TryGetValue(out string? manifestVersion)) version = manifestVersion.Trim();
                if (o["author"] is JsonValue a && a.TryGetValue(out string? manifestAuthor)) author = manifestAuthor.Trim();
            }
            var appFiles = new List<string>();
            var slotFiles = new List<string>();
            foreach (string file in Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories))
            {
                if (!IsImagePath(file)) continue;
                string relative = Path.GetRelativePath(directory, file);
                if (IsDockSlot(relative))
                {
                    slotFiles.Add(file);
                }
                else
                {
                    appFiles.Add(file);
                }
            }
            if (appFiles.Count == 0 && slotFiles.Count == 0 && manifest is null) return null;
            appFiles.Sort(StringComparer.CurrentCultureIgnoreCase);
            slotFiles.Sort(StringComparer.CurrentCultureIgnoreCase);
            // App pictures first; a taskbar entry takes the card's last slot when it is full, else the entries fill it.
            var preview = appFiles.Take(PreviewCount).ToList();
            if (slotFiles.Count > 0 && preview.Count == PreviewCount)
                preview[^1] = slotFiles[0];
            else
                preview.AddRange(slotFiles.Take(PreviewCount - preview.Count));
            return new IconPackInfo(id, name, version, author, appFiles.Count, slotFiles.Count, preview);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return null;
        }
    }

    private static JsonNode? ReadManifest(string path)
    {
        try
        {
            if (!File.Exists(path)) return null;
            return JsonNode.Parse(File.ReadAllText(path));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or System.Text.Json.JsonException)
        {
            return null;
        }
    }

    // dock/<slot>.png: a picture for one of the taskbar's own entries.
    internal static bool IsDockSlot(string relative)
    {
        string[] parts = relative.Split('/', '\\');
        if (parts.Length != 2 || !parts[0].Equals("dock", StringComparison.OrdinalIgnoreCase)) return false;
        return DockSlots.Contains(Path.GetFileNameWithoutExtension(parts[1]), StringComparer.OrdinalIgnoreCase);
    }
}
