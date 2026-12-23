using System.Text.Json.Nodes;

namespace Atrium.Settings;

// A widget ID fits in 32 bits. The signed message parameter (x64) carries both menu actions:
// edit this widget, or open the gallery on its display without changing the selected category.
internal static class WidgetTarget
{
    public static nint FromArgs(string[] args)
    {
        int i = Array.IndexOf(args, "--add-from");
        bool add = i >= 0;
        if (!add) i = Array.IndexOf(args, "--widget");
        if (i < 0 || i + 1 >= args.Length || !uint.TryParse(args[i + 1], System.Globalization.NumberStyles.HexNumber, null, out uint id)) return 0;
        return add ? -(nint)id : (nint)id;
    }

    public static string Id(nint target) => ((uint)Math.Abs((long)target)).ToString("x8");
}

// A widget on a desktop, as the core keeps it (widgets.json).
internal sealed record DesktopWidget(string Id, string Kind, string Size, int Col, int Row, string Display, WidgetOptions Options)
{
    // Whose forecast file it reads (weather-<id>.json): its own when it has a place of its own.
    public string WeatherOf => Options.Place != null ? Id : "";
}

internal sealed record WidgetPlace(string Mode, string Country, string Region, string City, string Coords, string Timezone)
{
    public static WidgetPlace Of(BarSettings s) => new(s.WidgetLocationMode, s.WidgetLocationCountry, s.WidgetLocationRegion,
                                                       s.WidgetLocationCity, s.WidgetLocationCoords, s.WidgetLocationTimezone);

    // The settings with this as their place, for what reads a location from them.
    public BarSettings In(BarSettings settings)
    {
        var s = settings.Clone();
        (s.WidgetLocationMode, s.WidgetLocationCountry, s.WidgetLocationRegion) = (Mode, Country, Region);
        (s.WidgetLocationCity, s.WidgetLocationCoords, s.WidgetLocationTimezone) = (City, Coords, Timezone);
        return s;
    }
}

// What one widget is set to (docs/SETTINGS-PROTOCOL.md, "Widget options"); a default is left out of its JSON.
internal sealed record WidgetOptions
{
    public string[] Cities { get; init; } = [];   // world clocks; none: the defaults
    public string[] Metrics { get; init; } = [];  // system: cpu | gpu | memory | disk, at most three; none: the defaults
    public string Drive { get; init; } = "";      // system: "D:"; empty: the system's
    public string Folder { get; init; } = "";     // photos; empty: Pictures
    public int PhotoMinutes { get; init; } = 10;  // 0: it stays
    public bool Lunar { get; init; } = true;
    public bool HideNames { get; init; }
    public WidgetPlace? Place { get; init; }      // null: the one all clocks and weather share

    public static WidgetOptions Read(JsonObject o)
    {
        static string Text(JsonNode? node) => node is JsonValue v && v.TryGetValue(out string? s) ? s ?? "" : "";
        string[] List(string key) => o[key] is JsonArray a ? [.. a.Select(Text)] : [];
        bool Flag(string key, bool fallback) => o[key] is JsonValue v && v.TryGetValue(out bool on) ? on : fallback;
        return new()
        {
            Cities = List("cities"),
            Metrics = List("metrics"),
            Drive = Text(o["drive"]),
            Folder = Text(o["folder"]),
            PhotoMinutes = o["photoMinutes"] is JsonValue m && m.TryGetValue(out double minutes) ? (int)minutes : 10,
            Lunar = Flag("lunar", true),
            HideNames = Flag("hideNames", false),
            Place = o["place"] is JsonObject p
                ? new(Text(p["mode"]) == "manual" ? "manual" : "auto", Text(p["country"]), Text(p["region"]),
                    Text(p["city"]), Text(p["coords"]), Text(p["timezone"]))
                : null,
        };
    }

    public JsonObject ToJson()
    {
        static JsonArray List(string[] items) => [.. items.Select(i => (JsonNode)i)];
        var o = new JsonObject();
        if (Cities.Length > 0) o["cities"] = List(Cities);
        if (Metrics.Length > 0) o["metrics"] = List(Metrics);
        if (Drive.Length > 0) o["drive"] = Drive;
        if (Folder.Length > 0) o["folder"] = Folder;
        if (PhotoMinutes != 10) o["photoMinutes"] = PhotoMinutes;
        if (!Lunar) o["lunar"] = false;
        if (HideNames) o["hideNames"] = true;
        if (Place is { } p)
        {
            o["place"] = new JsonObject
            {
                ["mode"] = p.Mode,
                ["country"] = p.Country,
                ["region"] = p.Region,
                ["city"] = p.City,
                ["coords"] = p.Coords,
                ["timezone"] = p.Timezone,
            };
        }
        return o;
    }
}
