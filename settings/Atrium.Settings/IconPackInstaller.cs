using System.IO.Compression;
using System.Text;
using System.Text.Json.Nodes;

namespace Atrium.Settings;

// What came of importing one pack: its new id, or a message (a localization key where possible).
internal sealed record IconPackImport(bool Ok, string? PackId, string? Error)
{
    internal static IconPackImport Imported(string packId) => new(true, packId, null);
    internal static IconPackImport Failed(string error) => new(false, null, error);
}

// Installs a pack under <data>/Icons: a .zip/.atriumicon archive or a folder of pictures. Everything
// is unpacked into a hidden temporary folder, checked, then moved into place under a unique id, so a
// failed import never leaves half a pack behind. Pure file work: no UI namespaces.
internal static class IconPackInstaller
{
    internal const int MaxAppIcons = 400;
    internal const int MaxEntries = 2000;
    internal const long MaxImageBytes = 8L * 1024 * 1024;
    internal const long MaxManifestBytes = 1024 * 1024;
    internal const long MaxTotalBytes = 64L * 1024 * 1024;
    internal const int MaxIdLength = 48;

    internal static string DefaultRoot => IconPackCatalog.DefaultRoot;

    internal static IconPackImport ImportZip(string zipPath, string? root = null)
    {
        if (!File.Exists(zipPath)) return IconPackImport.Failed("The icon pack file was not found.");
        string extension = Path.GetExtension(zipPath);
        if (!extension.Equals(".zip", StringComparison.OrdinalIgnoreCase) && !extension.Equals(".atriumicon", StringComparison.OrdinalIgnoreCase))
            return IconPackImport.Failed("Choose a .zip or .atriumicon file.");
        string rootDirectory = root ?? DefaultRoot;
        string temporary = NewTemporary(rootDirectory);
        try
        {
            Directory.CreateDirectory(temporary);
            int entries = 0;
            long total = 0;
            using (var archive = ZipFile.OpenRead(zipPath))
            {
                foreach (var entry in archive.Entries)
                {
                    if (++entries > MaxEntries) return IconPackImport.Failed("The icon pack has too many files.");
                    string name = entry.FullName.Replace('\\', '/');
                    if (name.Length == 0 || name.EndsWith('/')) continue; // a folder
                    if (!IconPackCatalog.IsSafeRelativePath(name)) return IconPackImport.Failed("The icon pack contains an unsafe path.");
                    bool manifest = Path.GetFileName(name).Equals("pack.json", StringComparison.OrdinalIgnoreCase);
                    if (!manifest && !IconPackCatalog.IsImagePath(name)) continue; // README, .DS_Store, ...
                    if (entry.Length > (manifest ? MaxManifestBytes : MaxImageBytes))
                        return IconPackImport.Failed(manifest ? "pack.json is not valid." : "A picture is larger than 8 MiB.");
                    total += entry.Length;
                    if (total > MaxTotalBytes) return IconPackImport.Failed("The icon pack is larger than 64 MiB.");
                    string target = Path.Combine(temporary, name.Replace('/', '\\'));
                    if (!IsWithin(target, temporary)) return IconPackImport.Failed("The icon pack contains an unsafe path.");
                    Directory.CreateDirectory(Path.GetDirectoryName(target)!);
                    entry.ExtractToFile(target, overwrite: true);
                }
            }
            string packRoot = FindPackRoot(temporary);
            if (Validate(packRoot) is { } error) return IconPackImport.Failed(error);
            string id = UniqueId(rootDirectory, SanitizeId(Path.GetFileNameWithoutExtension(zipPath)));
            Directory.Move(packRoot, Path.Combine(rootDirectory, id));
            return IconPackImport.Imported(id);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or InvalidDataException or System.Text.Json.JsonException)
        {
            return IconPackImport.Failed(ex.Message);
        }
        finally
        {
            TryDelete(temporary);
        }
    }

    internal static IconPackImport ImportFolder(string folderPath, string? root = null)
    {
        if (!Directory.Exists(folderPath)) return IconPackImport.Failed("That folder is not an icon pack.");
        string rootDirectory = root ?? DefaultRoot;
        string temporary = NewTemporary(rootDirectory);
        try
        {
            Directory.CreateDirectory(temporary);
            int entries = 0;
            long total = 0;
            foreach (string file in Directory.EnumerateFiles(folderPath, "*", SearchOption.AllDirectories))
            {
                if (++entries > MaxEntries) return IconPackImport.Failed("The icon pack has too many files.");
                string relative = Path.GetRelativePath(folderPath, file);
                if (!IconPackCatalog.IsSafeRelativePath(relative)) return IconPackImport.Failed("The icon pack contains an unsafe path.");
                bool manifest = Path.GetFileName(relative).Equals("pack.json", StringComparison.OrdinalIgnoreCase);
                if (!manifest && !IconPackCatalog.IsImagePath(relative)) continue;
                var info = new FileInfo(file);
                if (info.Length > (manifest ? MaxManifestBytes : MaxImageBytes))
                    return IconPackImport.Failed(manifest ? "pack.json is not valid." : "A picture is larger than 8 MiB.");
                total += info.Length;
                if (total > MaxTotalBytes) return IconPackImport.Failed("The icon pack is larger than 64 MiB.");
                string target = Path.Combine(temporary, relative);
                if (!IsWithin(target, temporary)) return IconPackImport.Failed("The icon pack contains an unsafe path.");
                Directory.CreateDirectory(Path.GetDirectoryName(target)!);
                File.Copy(file, target, overwrite: true);
            }
            if (Validate(temporary) is { } error) return IconPackImport.Failed(error);
            string id = UniqueId(rootDirectory, SanitizeId(Path.GetFileName(folderPath.TrimEnd('\\', '/'))));
            Directory.Move(temporary, Path.Combine(rootDirectory, id));
            return IconPackImport.Imported(id);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or System.Text.Json.JsonException)
        {
            return IconPackImport.Failed(ex.Message);
        }
        finally
        {
            TryDelete(temporary);
        }
    }

    internal static bool Remove(string packId, string? root = null)
    {
        if (!IsSafePackId(packId)) return false;
        string rootDirectory = root ?? DefaultRoot;
        string path = Path.Combine(rootDirectory, packId);
        if (!Directory.Exists(path) || !IsWithin(path, rootDirectory)) return false;
        try
        {
            Directory.Delete(path, true);
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return false;
        }
    }

    internal static bool IsSafePackId(string id)
    {
        if (string.IsNullOrEmpty(id) || id.Length > 64 || id[0] == '.') return false;
        foreach (char ch in id)
        {
            if (ch is < ' ' or '\\' or '/' or ':')
                return false;
        }
        return true;
    }

    internal static string SanitizeId(string name)
    {
        var builder = new StringBuilder();
        foreach (char ch in name)
        {
            if (builder.Length >= MaxIdLength) break;
            builder.Append(char.IsLetterOrDigit(ch) || ch is ' ' or '-' or '_' ? ch : '-');
        }
        string id = builder.ToString().Trim(' ', '-', '.');
        return id.Length == 0 ? "pack" : id;
    }

    // A pack inside one top-level folder of the archive is taken from that folder.
    private static string FindPackRoot(string directory)
    {
        string[] files = Directory.GetFiles(directory);
        string[] folders = Directory.GetDirectories(directory);
        return files.Length == 0 && folders.Length == 1 ? folders[0] : directory;
    }

    // null when the folder is a usable pack, else a message (a localization key where possible).
    private static string? Validate(string directory)
    {
        if (!Directory.Exists(directory)) return "That folder is not an icon pack.";
        string manifestPath = Path.Combine(directory, "pack.json");
        if (File.Exists(manifestPath))
        {
            JsonNode? node;
            try
            {
                node = JsonNode.Parse(File.ReadAllText(manifestPath));
            }
            catch (System.Text.Json.JsonException)
            {
                return "pack.json is not valid.";
            }
            if (node is not JsonObject manifest) return "pack.json is not valid.";
            if (manifest["schema"] is JsonValue schema && schema.TryGetValue(out double schemaVersion) && schemaVersion > 1)
                return "The icon pack needs a newer Atrium.";
            if (manifest["icons"] is JsonArray icons)
            {
                if (icons.Count > MaxAppIcons) return "The icon pack holds more than 400 app icons.";
                foreach (var item in icons)
                {
                    if (item is JsonObject icon && icon["file"] is JsonValue fileValue && fileValue.TryGetValue(out string? file) &&
                        !IconPackCatalog.IsSafeRelativePath(file))
                    {
                        return "The icon pack contains an unsafe path.";
                    }
                }
            }
            if (manifest["dock"] is JsonObject dock)
            {
                foreach (var pair in dock)
                {
                    if (IconPackCatalog.DockSlots.Contains(pair.Key, StringComparer.OrdinalIgnoreCase) && pair.Value is JsonValue value &&
                        value.TryGetValue(out string? file) && !IconPackCatalog.IsSafeRelativePath(file))
                    {
                        return "The icon pack contains an unsafe path.";
                    }
                }
            }
        }
        int apps = 0, slots = 0;
        long total = 0;
        foreach (string file in Directory.EnumerateFiles(directory, "*", SearchOption.AllDirectories))
        {
            if (!IconPackCatalog.IsImagePath(file)) continue;
            long size = new FileInfo(file).Length;
            if (size > MaxImageBytes) return "A picture is larger than 8 MiB.";
            total += size;
            if (total > MaxTotalBytes) return "The icon pack is larger than 64 MiB.";
            if (IconPackCatalog.IsDockSlot(Path.GetRelativePath(directory, file))) slots++;
            else if (++apps > MaxAppIcons) return "The icon pack holds more than 400 app icons.";
        }
        return apps == 0 && slots == 0 ? "The icon pack has no pictures." : null;
    }

    private static string NewTemporary(string rootDirectory)
    {
        Directory.CreateDirectory(rootDirectory);
        return Path.Combine(rootDirectory, ".import-" + Guid.NewGuid().ToString("N"));
    }

    internal static string UniqueId(string rootDirectory, string desired)
    {
        if (!Directory.Exists(Path.Combine(rootDirectory, desired))) return desired;
        for (int i = 2; i < 100; ++i)
        {
            string candidate = desired + "-" + i.ToString(System.Globalization.CultureInfo.InvariantCulture);
            if (!Directory.Exists(Path.Combine(rootDirectory, candidate))) return candidate;
        }
        return desired + "-" + Guid.NewGuid().ToString("N")[..6];
    }

    private static bool IsWithin(string path, string directory)
    {
        string fullPath = Path.GetFullPath(path);
        string fullDirectory = Path.GetFullPath(directory).TrimEnd('\\') + '\\';
        return fullPath.StartsWith(fullDirectory, StringComparison.OrdinalIgnoreCase);
    }

    private static void TryDelete(string directory)
    {
        try
        {
            if (Directory.Exists(directory)) Directory.Delete(directory, true);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            // a leftover temporary folder is harmless: the next import makes a new one
        }
    }
}
