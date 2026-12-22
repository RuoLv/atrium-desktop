using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace Atrium.Settings;

// What came of creating a template: its folder, or a message (a localization key where possible).
internal sealed record IconPackTemplateResult(bool Ok, string? Directory, string? Error)
{
    internal static IconPackTemplateResult Created(string directory) => new(true, directory, null);
    internal static IconPackTemplateResult Failed(string error) => new(false, null, error);
}

// A starter folder for a pack the user is going to build: a minimal pack.json with the name, an empty
// dock folder and a README with the naming rules. It is created under Documents, not under
// <data>/Icons, so it is not an installed pack until the user imports it. Pure file work: no UI namespaces.
internal static class IconPackTemplate
{
    internal const int MaxNameLength = 64;
    internal const string FolderName = "Atrium Icon Packs";

    internal static string DefaultRoot
    {
        get
        {
            string documents = Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments);
            if (documents.Length == 0) documents = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
            return Path.Combine(documents, FolderName);
        }
    }

    internal static IconPackTemplateResult Create(string name, string readme, string? root = null)
    {
        name = name.Trim();
        if (name.Length == 0) return IconPackTemplateResult.Failed("Enter a name for the icon pack.");
        if (name.Length > MaxNameLength) return IconPackTemplateResult.Failed("The name is too long.");
        string rootDirectory = root ?? DefaultRoot;
        string directory = Path.Combine(rootDirectory, IconPackInstaller.UniqueId(rootDirectory, IconPackInstaller.SanitizeId(name)));
        bool created = false;
        try
        {
            Directory.CreateDirectory(directory);
            created = true;
            var manifest = new JsonObject
            {
                ["schema"] = 1,
                ["name"] = name,
                ["version"] = "1.0.0",
                ["icons"] = new JsonArray(),
            };
            string json = manifest.ToJsonString(new JsonSerializerOptions { WriteIndented = true });
            File.WriteAllText(Path.Combine(directory, "pack.json"), json + Environment.NewLine, new UTF8Encoding(false));
            Directory.CreateDirectory(Path.Combine(directory, "dock"));
            File.WriteAllText(Path.Combine(directory, "README.txt"), readme, new UTF8Encoding(false));
            return IconPackTemplateResult.Created(directory);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            if (created)
            {
                try
                {
                    Directory.Delete(directory, true);
                }
                catch (Exception cleanup) when (cleanup is IOException or UnauthorizedAccessException)
                {
                    // a leftover starter folder is harmless; the user can remove it by hand
                }
            }
            return IconPackTemplateResult.Failed(ex.Message);
        }
    }
}
