# FAQ & Self-Check Guide

[简体中文](FAQ.md)

Please review this page before opening an issue. Most questions about auto-hide modes, system tray behavior, adaptive ink colors, remote access, and third-party shell tools are answered here.

## Contents

- [1. Why does the taskbar or menu bar auto-hide? (Visibility modes)](#1-why-does-the-taskbar-or-menu-bar-auto-hide-visibility-modes)
- [2. Tray shows "Windows notification area is unavailable" or clicks do not respond](#2-tray-shows-windows-notification-area-is-unavailable-or-clicks-do-not-respond)
- [3. Why do icon and text colors keep switching between dark and light?](#3-why-do-icon-and-text-colors-keep-switching-between-dark-and-light)
- [4. Why are global window open/close animations not supported? (Architecture)](#4-why-are-global-window-openclose-animations-not-supported-architecture)
- [5. Atrium is invisible in remote desktop/recording, or glass only shows static wallpaper](#5-atrium-is-invisible-in-remote-desktoprecording-or-glass-only-shows-static-wallpaper)
- [6. Privileges, optional services, and clean uninstall](#6-privileges-optional-services-and-clean-uninstall)
- [7. Still need to report a bug? What to include](#7-still-need-to-report-a-bug-what-to-include)

---

## 1. Why does the taskbar or menu bar auto-hide? (Visibility modes)

In **Settings › Taskbar › Visibility** and **Settings › Menu bar › Visibility**, the three modes work as follows:

| Visibility mode | Actual behavior | Available sub-options |
| :--- | :--- | :--- |
| **Visible** | Stays visible; **normal maximized windows do not hide it** | **Dodge windows**, **Keep room for windows**, **Hide for full-screen apps** |
| **Full screen** | Hides for **maximized, tiled/snapped full-screen, and true full-screen** windows | **Dodge windows** |
| **Always hidden** | Stays tucked away; moves into view when the pointer hits the screen edge | None |

### Common setups

- **Keep visible for maximized windows, hide only for games / full-screen videos / F11**:
  1. Set Visibility to **Visible** (sub-options only expand under **Visible**);
  2. Keep **Hide for full-screen apps** enabled (on by default);
  3. Turn **Dodge windows** off (whenever **Dodge windows** is enabled, any window touching the bar area triggers auto-hide);
  4. Enable **Keep room for windows** if you want maximized windows to stop above the taskbar instead of sitting behind it.
- **Why do a few custom-chrome apps (such as Adobe Photoshop) still cover the taskbar when maximized?**
  - Some apps using custom `WS_POPUP` frames ignore the system work area when maximized (especially on Windows 10) and cover the full screen. If **Dodge windows** is on, the taskbar steps aside as designed; turn **Dodge windows** off if you want Atrium to stay on top.

---

## 2. Tray shows "Windows notification area is unavailable" or clicks do not respond

### Conflict with StartAllBack / ExplorerPatcher

- Tools such as **StartAllBack** and **ExplorerPatcher** inject DLLs into `explorer.exe` and replace Windows' taskbar and tray host.
- When Atrium detects an active StartAllBack module, it **intentionally yields tray hosting** to avoid fighting over `Shell_TrayWnd` and crashing Explorer, falling back to Explorer UIA forwarding. Because StartAllBack alters the tray window structure, fallback clicks often fail while the Windows taskbar is hidden, triggering the *"Windows notification area is unavailable"* notice.
- **Workaround**: Two taskbar replacement tools conflict at the shell level and cannot reliably coexist. When using Atrium, **uninstall StartAllBack / ExplorerPatcher** or disable StartAllBack for the current user (Atrium automatically detects this and resumes full tray hosting). If you only want classic right-click menus or File Explorer tweaks, use lightweight tools that do not modify the taskbar.

### Other tray checks

- **Full native tray interaction is supported**: Atrium supports **left-click, double-click, middle-click, and right-click context menus**, matching Windows' native tray behavior. The tray panel width also adapts automatically between **4 and 6 columns** based on icon count (for example, 5–6 icons form a single 5–6 column row, 7–8 icons split evenly into 2×4).
- **Check "Host tray icons"**: Ensure **Host tray icons** is enabled in Settings. If an app was launched before Atrium started, restart Atrium or reopen that app so it registers with Atrium's tray host.
- **Elevated apps (UIPI)**: If a tray app runs as Administrator while Atrium runs unelevated, Windows UIPI blocks standard-privilege messages to it. Run both at the same privilege level (or enable Atrium's administrator mode).

---

## 3. Why do icon and text colors keep switching between dark and light?

This is Atrium's **automatic adaptive ink (contrast protection)**, not a rendering bug:

- Liquid/frosted glass surfaces (taskbar, popups, widgets) and the **Transparent** menu bar continuously sample the luminance of the wallpaper or windows behind them, smoothly switching between **dark ink** (over light backdrops) and **light ink** (over dark backdrops) so text, status glyphs, and monochrome icons remain legible.
- **To lock colors or keep colorful icons**:
  - **Taskbar**: Under **Settings › Taskbar › Text color**, switch from **Auto** to fixed **Light** or **Dark**.
  - **Menu bar**: Under **Settings › Menu bar › Menu bar style**, choose **Light**, **Dark**, **System** (fixed acrylic tint), or **Transparent** (adaptive ink per region); turn off **Monochrome icons** to keep original app and tray icon colors.

---

## 4. Why are global window open/close animations not supported? (Architecture)

Atrium follows a fundamentally different technical approach from tools like **MyDockFinder**, **Seelen UI**, **YASB**, and **Wacos**:

- **Atrium never injects DLLs into Windows (`explorer.exe`, DWM, or any third-party process)** and never patches system files.
- This prioritizes **system stability, Windows update resilience, and safety** (avoiding third-party crashes and false positives from antivirus or game anti-cheat software).
- Because of this non-invasive design, global open/close animations for arbitrary Windows applications are **out of scope**: without process/DWM injection, intercepting window creation and destruction out-of-process requires constant full-window background snapshotting and races against unrendered first frames or already-destroyed windows, causing white/stale flashes, double animations, and high memory/CPU usage.

---

## 5. Atrium is invisible in remote desktop/recording, or glass only shows static wallpaper

These two frequently reported behaviors are **two sides of the same mechanism** under **Settings › System › Remote control compatibility** (**Disabled / Auto / Always enabled**):

### Case A: Atrium does not appear in remote desktop, screen sharing, or recordings

- Normally, Atrium's liquid glass captures the live desktop behind it for real-time refraction. To prevent the glass from capturing itself recursively, Atrium excludes its own windows from screen capture (`WDA_EXCLUDEFROMCAPTURE`) by default, so some capture/remote apps cannot see Atrium.
- **Fix**:
  - For **RustDesk** or **UU Remote**: keep **Remote control compatibility** on **Auto** (detecting RustDesk also requires **Host tray icons** enabled and the RustDesk tray icon visible).
  - For **ToDesk, Parsec, OBS, screen sharing**, or other remote tools: set **Remote control compatibility** to **Always enabled**.

### Case B: Taskbar/panel glass shows only static wallpaper instead of live windows behind it

- **Most common cause (Remote control compatibility is active)**: Whenever remote control compatibility is active, Atrium stops live desktop capture so remote tools can see Atrium without recursive glass artifacts, and **switches the glass backdrop to static wallpaper**.
  - Even if you did not select **Always enabled**, keeping the default **Auto** mode while **RustDesk** or **UU Remote** is running in the background automatically triggers this mode.
  - **To restore live refraction**: exit RustDesk / UU Remote when not in use, or set **Settings › System › Remote control compatibility** to **Disabled**.
- **Hybrid GPU laptop / capture fallback**: On some iGPU + dGPU laptops, if desktop capture fails or returns black frames due to GPU adapter mismatch, Atrium falls back to wallpaper so the glass does not turn black. In Windows **Settings › System › Display › Graphics**, set `Atrium.exe` to **Power saving** (matching the display-driving GPU) and restart Atrium; if it persists, attach `core.log`.

---

## 6. Privileges, optional services, and clean uninstall

- **No administrator rights or background services by default**: Atrium runs normally as a standard user with no background Windows services.
- **Optional Enhanced Search service**: Only when you explicitly enable **Enhanced search** (NTFS index) in Spotlight does Atrium request a one-time UAC prompt to install the optional `AtriumIndexer` service. It can be removed anytime from Settings or the uninstall script.
- **Clean restoration**: Exiting or uninstalling Atrium restores the native Windows taskbar automatically.

---

## 7. Still need to report a bug? What to include

If your issue is not covered above, please use the Bug Report template and include:

1. **`core.log` (required)**: Press `Win + R`, enter `%LOCALAPPDATA%\Atrium\logs`, reproduce the issue, attach `core.log` (rename to `.txt` if upload is rejected), and note roughly when it happened. Add `settings.log` for Settings UI issues.
2. **Crash dump (only on crash)**: Zip the matching `crash-*.dmp` from the same folder and attach it (review for sensitive memory content before posting publicly).
3. **Screenshot or short video**: Essential for layout, color, glass, flicker, or animation issues.
4. **System details**: Atrium version (Settings › About), Windows version (`Win + R` › `winver` second line), plus monitor resolution, scale, HDR state, and GPU model.
