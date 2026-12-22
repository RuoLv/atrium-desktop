// Shell item and executable icon loading: shortcuts, versioned app/ launchers,
// Atrium's own executables and HICON-to-Image conversion.
#pragma once

#include "icon_image.h"

#include <windows.h>

#include <string>
#include <vector>

struct IWICImagingFactory;

namespace atrium {

struct ShellLinkInfo {
    std::wstring targetPath;
    std::wstring iconLocation;
    int iconIndex = 0;
    bool loaded = false;
};

// Expands %VAR% environment placeholders dynamically without fixed-buffer truncation.
std::wstring ExpandEnvPath(const std::wstring& path);
// True when `parsingName` is a virtual shell target ("shell:..." or "::{...}").
bool IsVirtualShellTarget(const std::wstring& parsingName);
// Inspects a .lnk shortcut once to extract its expanded target (with app/ launcher check) and icon location.
ShellLinkInfo ReadShellLinkInfo(const std::wstring& linkPath);
// Loads an icon for a pre-inspected .lnk shortcut without reopening CLSID_ShellLink.
bool LoadShellLinkImage(const std::wstring& parsingName, const ShellLinkInfo& linkInfo, int sizePx, IconImage& out);
// True when a pre-inspected .lnk carries a usable custom icon or resolves to an icon-bearing target.
bool HasUsablePinLinkIcon(const ShellLinkInfo& linkInfo);
// Rejects an .exe (or a .lnk to an iconless .exe without a custom icon location) before shell fallback.
bool PinPathHasUsableIcon(const std::wstring& pinPath);

// Icon of a shell item (a path or "shell:AppsFolder\\<id>") through
// IShellItemImageFactory, square, premultiplied. Blocking; call it off the UI
// thread. COM must be initialised on the calling thread.
// thumbnail: the picture itself (an image file) rather than its icon.
bool LoadShellImage(const std::wstring& parsingName, int sizePx, IconImage& out, bool thumbnail = false);
// Loads an icon from a path and resource index (e.g. from PKEY_AppUserModel_RelaunchIconResource).
bool LoadIconResourceImage(const std::wstring& path, int index, int sizePx, IconImage& out);
// Atrium's own programs (Atrium.exe, Atrium.Settings.exe): their icon read from the file
// itself, not from the shell's icon cache or Explorer's tray snapshot, which keep the icon an
// earlier build had at the same path. False for any other program.
bool LoadAtriumIcon(const std::wstring& exePath, int sizePx, IconImage& out);
// Resolves a shortcut and a versioned client's app/ launcher without starting it.
std::wstring AppExecutable(const std::wstring& path);
// An icon's picture, premultiplied BGRA.
bool HIconToImage(HICON icon, IconImage& out);
// Scales a premultiplied image into a size x size square (aspect kept, centred).
IconImage FitToSquare(const IconImage& src, int size);
// Crops a premultiplied image to a centred square and scales it to size x size (cover).
IconImage CropToSquare(const IconImage& src, int size);
// Pull-decodes encoded image bytes into a centred square targetSize x targetSize premultiplied BGRA IconImage via WIC.
bool DecodeWicSquareImage(IWICImagingFactory* wic, std::vector<uint8_t>& bytes, int targetSize, IconImage& out);
// A picture file (PNG, ICO, JPEG, ...) as a square premultiplied icon: the picture as a whole, turned
// upright (EXIF), scaled to fit and centred (never cropped), its corners rounded when it is a full-bleed
// square. "%VAR%" parts of `path` are expanded. False when the file is missing or no decoder reads it.
bool LoadPictureIcon(const std::wstring& path, int sizePx, IconImage& out);
// True when `path` is a PE/icon file with at least one embedded icon resource.
bool HasEmbeddedExeIcon(const std::wstring& path);
// Extracts the first RT_GROUP_ICON from a verified local .exe purely as read-only PE resource data
// (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE), with zero code execution, COM shell
// handlers, or network/UNC access.
bool LoadEmbeddedExeIconSafe(const std::wstring& exePath, int sizePx, IconImage& out);
// True when `img` is a square icon whose 4 corners and outer perimeter are opaque (alpha >= 240).
bool IsFullBleedSquareIcon(const IconImage& img);
// Applies a G3 continuous-corner alpha mask when `img` is a full-bleed square icon; leaves other icons untouched.
IconImage ApplySquircleMaskIfFullBleed(const IconImage& img);
// The package asset to use for a packaged app's icon (#245). `base` is the manifest's logo file
// name without extension ("Square44x44Logo"); `names` are the files next to it. Only
// altform-unplated assets (then altform-lightunplated) qualify, never contrast-* ones: the
// plated logo is drawn on the tile colour, which Windows' own taskbar does not use. Of the
// targetsize-N assets, the smallest with N >= sizePx (else the largest); -1 when none qualifies.
int PickUnplatedAsset(const std::vector<std::wstring>& names, const std::wstring& base, int sizePx);
// A packaged app's transparent (unplated) icon read from its package, the one Windows' taskbar
// shows, instead of the shell's tile-plated one. `aumid` is "<family>!<app id>".
bool LoadUnplatedPackageIcon(const std::wstring& aumid, int sizePx, IconImage& out);
inline bool IsLink(const std::wstring& path) { return path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".lnk") == 0; }

} // namespace atrium
