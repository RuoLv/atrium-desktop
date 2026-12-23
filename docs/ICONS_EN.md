# Atrium Icons

[中文](ICONS.md)　·　[Design Guidelines](DESIGN_EN.md)　·　[Control Library](CONTROLS_EN.md)

Every icon in Atrium comes from one set of masters, is drawn by one set of rules, and each meaning has exactly one icon. This document defines how icons are drawn, sized, coloured, named and what they mean. The system rules for icon boxes and sizes are in [the guidelines, §7](DESIGN_EN.md#7-icons); the controls that use icons are in [the control library](CONTROLS_EN.md).

![Atrium's icons](images/icons.svg)

## Source

The masters are the SVGs in `assets/icons/`, maintained by Atrium. They start from [Tabler Icons](https://tabler.io/icons) (MIT, see `assets/icons/LICENSE`) and are adjusted to the rules below before they are added. There are no icon fonts and no paths written by hand in code: `tools/generate-icons.py` turns the masters into the path data shared by the native interface (`native/core/render/icon_data.h`) and the settings app (`settings/Atrium.Settings/IconData.cs`), and redraws the overview at the top of this page.

## Style

- **Outline.** Icons are lines of even weight, unfilled. Solid shapes only show a state such as “saved”, named with `-filled` beside their outline counterpart (`heart-filled`); a symbol lines cannot draw (`record`) says why in its master.
- **Geometric.** Built from straight lines, circles and rounded rectangles, with rounded corners and round line ends. No perspective, shadows, gradients or decorative detail.
- **One metaphor.** Each icon draws one thing. A modifier (off, forbidden, error) is a small mark at the lower right, never a second subject.
- **Equal weight.** Icons of different shapes look the same size in the same box, because they are fitted to keylines (next section) rather than to the box.

## Grid and keylines

Masters are drawn on a 24 × 24 grid with paths inside 2–22, leaving a safe area of 2 on every side. The main shape takes one of these keylines:

| Keyline | Size on the 24 grid | For |
| --- | --- | --- |
| Square | 18 × 18 | Windows, device faces, calendars |
| Circle | 20 diameter | Clocks, globes, info |
| Portrait | 16 × 20 | Files, phones, clipboards |
| Landscape | 20 × 16 | Keyboards, cameras, mail |

Gaps between details are at least 2 and corners are rounded with a radius of 2; modifiers (the cross or slash at the lower right) use the same stroke.

## Stroke and size

Masters use a stroke of 2 on the 24 grid. Icons are drawn scaled to their box: the live area is the icon's largest ink, and the stroke matches text of the same size.

| Box | Live area | Stroke | For |
| --- | --- | --- | --- |
| 12 | 10 | 1.25 | Round badges no larger than 16 |
| 16 | 14 | 1.5 | The menu bar, menus, buttons and fields |
| 20 | 16 | 1.75 | Panel rows, the tray, the settings sidebar |
| 24 | 20 | 2 | Control Center modules, Spotlight, large controls |
| 32 | 28 | 2.5 | Widgets and Control Center's large icons |

No sizes between the steps; icons are never stretched or rotated (except a disclosure arrow turning).

## Colour and state

- Monochrome icons take the ink of where they sit: Text for primary icons, Subtext for secondary ones, Faint when disabled.
- Icons on a selected row or an accent button are white (OnAccent).
- Colour is only for functional meaning: Indigo for Do Not Disturb, Red for errors, Green for charging; never for decoration.
- App icons, file thumbnails and photos are not part of this set and keep their own colours.
- On glass, icons switch between light and dark ink with the text, by the brightness behind them (guidelines §4).

## Names

- Lowercase English words joined by hyphens, keeping Tabler's names: `folder-open`, `device-desktop`.
- Variants take a suffix: `-off` (off, forbidden or missing, e.g. `bell-off`, `world-off`), `-filled` (a solid state, e.g. `heart-filled`); a number marks levels of the same thing (`volume-1`, `volume-2`).
- Code uses the generated names: `Icon::FolderOpen` natively, `Icon.FolderOpen` or `Icon="FolderOpen"` in the settings app.

## Meanings

This table is the one mapping between icons and meanings. New interfaces look here first; when a meaning already has an icon it must be used, no second icon is chosen for the same meaning, and an existing icon is never borrowed for another one.

### Actions

| Icon | Meaning |
| --- | --- |
| `x` | Close, clear, remove |
| `check` | Confirm, selected |
| `plus` | Add |
| `minus` | Minimize (Stage Manager illustrations) |
| `square` | Maximize (Stage Manager illustrations) |
| `pencil` | Edit, rename |
| `trash` | Delete |
| `pin` | Pin |
| `search` | Search |
| `refresh` | Sync, read again, rescan |
| `rotate-clockwise` | Restart |
| `zzz` | Sleep |
| `power` | Power |
| `lock` | Lock, needs a credential (a secured Wi‑Fi network) |
| `eye` / `eye-off` | Show / hide content (passwords, desktop icons); `eye` also eye contact |
| `settings` | Settings |
| `dots` | More |
| `grip-vertical` | Drag handle for reordering |
| `scissors` | Screenshot |
| `record` | Screen recording |
| `badge-cc` | Live captions |
| `camera-spark` | Studio effects (the camera's picture enhanced) |
| `user-scan` | Automatic framing |
| `background` | Background effects |
| `sparkles` | Enhancement that has to be turned on, e.g. enhanced search |
| `info-circle` | Explanation, hint |

### Direction

| Icon | Meaning |
| --- | --- |
| `arrow-left` | Back up a level |
| `chevron-left` / `chevron-right` | Previous / next page, into a subpage |
| `chevron-down` | Expand, drop down, move down |
| `chevron-up` | Collapse, move up, the tray's hidden icons |

### Content

| Icon | Meaning |
| --- | --- |
| `file` | File, document |
| `folder` | Folder, the Files scope |
| `folder-open` | Reveal |
| `photo` | Image |
| `note` | Text, note |
| `music` | Music, Now Playing |
| `video` | Video |
| `clipboard` | Clipboard |
| `history` | Recent files |
| `inbox` | Shelf |
| `calendar` | Calendar, date |
| `clock` | Time |
| `calculator` | Calculator, a calculated answer |
| `message` | Message, notification source |
| `mail` | Mail |
| `list-details` | All apps |
| `heart` / `heart-filled` | Favourite / favourited |

### Devices and connections

| Icon | Meaning |
| --- | --- |
| `device-desktop` | Display, computer |
| `device-laptop` | Laptop |
| `device-mobile` | Phone |
| `device-speaker` | Speaker |
| `device-gamepad-2` | Gamepad |
| `headphones` | Headphones |
| `keyboard` | Keyboard, input method |
| `mouse` | Mouse |
| `ballpen` | Pen |
| `usb` | USB drive, removable device |
| `bluetooth` | Bluetooth |
| `ethernet` | Wired network |
| `access-point` | Mobile hotspot |
| `world` | Network, internet, a browser (sample app) |
| `world-off` | No network |
| `vpn` | VPN, virtual private network (remote access) |
| `plane` | Airplane mode |
| `bolt` | Charging |
| `volume` / `volume-2` / `volume-1` / `volume-3` | Volume high / medium / low / muted |
| `sun` | Brightness |

### System and modules

| Icon | Meaning |
| --- | --- |
| `bell` / `bell-off` | Notifications / Do Not Disturb |
| `moon` | Dark mode |
| `leaf` | Energy saver |
| `gauge` | Status bar (system usage) |
| `cloud` | Cloud, a sync source |
| `shield` | Security, permissions |
| `layout-bottombar` | Taskbar |
| `layout-navbar` | Menu bar |
| `layout-sidebar-right` | Sidebar |
| `layout-dashboard` | Widgets |
| `layout-grid` | Launchpad, Start menu, the Apps scope |
| `window-stack` | Stage Manager |
| `app-window` | Window, app |
| `palette` | Material |
| `border-radius` | Shape |
| `typography` | Design language |
| `user` | Account |

### Illustrations

Only used as sample apps in the settings app's scene previews, never for a feature:

| Icon | Sample |
| --- | --- |
| `camera` | Camera |
| `map-pin` | Maps |
| `shopping-bag` | Store |
| `terminal-2` | Terminal |

## Adding an icon

1. Look the meaning up in the table above; if an icon already has it, use that icon.
2. Otherwise take the closest outline icon from Tabler Icons and check it against the grid, keylines and stroke here; edit the SVG where it needs adjusting and say what changed in an `<!-- Atrium: … -->` comment at its top.
3. Put the SVG in `assets/icons/`, named by the rules above.
4. Run `python3 tools/generate-icons.py`; it updates the path data for both code bases and the overview on this page.
5. Add the meaning to both tables (Chinese and English) and commit it with the icon.

`tools/lint.ps1` checks that every master is in both tables and every table entry has a master; that masters are on the 24 grid, outline icons stroked 2 with round caps and joins, and solid ones named `-filled` or explained in an `Atrium:` comment; that the generated code matches the masters; and that every icon named in code exists.
