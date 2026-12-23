# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

Atrium Desktop: a Windows 10/11 shell replacement written as a resident native process plus a WinUI 3
settings app. It draws its own liquid-glass taskbar (Dock), top menu bar, Start menu, Launchpad,
Spotlight, desktop widgets, Stage Manager, notification cards, control centre and tray panel, while
leaving Explorer's taskbar in charge unless the user hides it. MIT licensed, currently v3.3.0.

Language conventions: code, comments and XAML are English; user-visible strings are English source keys
translated through `locales/`; the design docs and most documents under `docs/` are Chinese with English
twins only for `DESIGN`/`CONTROLS`.

## Build

Requires .NET 10 SDK, Visual Studio (or Build Tools) with the C++ workload and Windows SDK, CMake 3.25+.
All commands run from the repository root in PowerShell.

```powershell
./tools/build.ps1                 # native core + Settings publish -> dist/Atrium
./tools/build.ps1 -Zip -Tests     # also ctest targets and dist/Atrium-<ver>-win-x64.zip (what CI builds)
./tools/build.ps1 -NoPackage      # native targets only (fast edit/build loop)
./tools/build.ps1 -Ninja          # Ninja generator, exports compile_commands.json (needed by -Tidy)
./tools/build.ps1 -Development    # development identity, output in dist/Development/Atrium
```

Build directory: `native/build/win-x64` (or `native/build/development` for `-Development`). Raw CMake:

```powershell
cmake --preset win-x64 -S native -B native/build/win-x64 -DATRIUM_DEVELOPMENT=ON -DATRIUM_BUILD_TESTS=ON
cmake --build native/build/win-x64 --config Release
dotnet build settings/Atrium.Settings/Atrium.Settings.csproj -c Release [-p:AtriumDevelopment=true]
```

The core is C++20 (Win32, Direct3D 11, DirectComposition, static CRT); `x86`/32-bit is not supported.
`native/CMakeLists.txt` holds the single version number that must stay in sync everywhere (see below).

## Tests and checks

```powershell
ctest --test-dir native/build/win-x64 --output-on-failure --timeout 60     # all native tests (needs -Tests build)
ctest --test-dir native/build/win-x64 -R taskbar_audio --output-on-failure # one suite / one gtest case
dotnet run --project tests/SettingsChecks/SettingsChecks.csproj -c Release -- --core-normalizer native/build/win-x64/tests/display_settings_tests.exe
dotnet run --project tests/LocalizationChecks -c Release
pwsh ./tools/check-localization.ps1                                        # locale tables vs. code/XAML keys
pwsh ./tools/tests/check-localization.tests.ps1                            # tests for the checker itself
pwsh ./tools/tests/lint.tests.ps1
pwsh ./tools/tests/classify-changes.tests.ps1
pwsh ./tools/tests/update.tests.ps1 -CandidateZipPath <zip>   # packaging/updater scripts, needs a built zip
pwsh ./tools/tests/uninstall.tests.ps1
pwsh ./tools/verify-package.ps1 -ZipPath <zip> [-SmokeStart]
```

Native test executables are gtest binaries under `native/build/win-x64/tests/`; a few probes
(`taskbar_audio_probe`, `system_search_probe`, `tray_*_probe`, `atrium_index_bench`) are built but
deliberately not run by ctest — they touch real devices or the live desktop. CI also runs the whole
native suite under ASan (`-DATRIUM_ASAN=ON`, `native/build/asan`) and a Debug build.

## Lint

`tools/lint.ps1` is the gate; a single finding fails. `./tools/lint.ps1 -Tidy -DotNet` is the full run.

```powershell
./tools/lint.ps1 -Tidy -DotNet -BuildDir native/build/win-x64   # full: text rules, native rules, clang-format, clang-tidy, C#
./tools/lint.ps1 -Fix                                           # clang-format -i and dotnet format first
./tools/lint.ps1 -Tidy -DotNet -Base origin/main                # only changed files (what CI does for PRs)
./tools/lint.ps1 -Tidy -UpdateBaseline                          # re-record ratchet counts (only lowers them)
```

Uses clang-format/clang-tidy **19** specifically (Visual Studio's LLVM). `.clang-format`/`.clang-tidy`
are the source of formatting truth; `tools/lint-baseline.json` holds per-file ratchet counts and is
currently empty, so any new occurrence of a ratcheted construct fails.

Rules worth knowing before writing code (all enforced):

- No `TODO`/`FIXME`/`XXX`/`HACK` in source (open an issue); no `NOLINT`, except `NOLINT(check): reason`.
- No `NULL`, `std::endl`, `assert(`, `using namespace std` in headers, `printf`/`OutputDebugString`
  (use `Log`), raw `new`/`delete` (own with `std::unique_ptr`/`winrt::com_ptr`), `#pragma comment(lib`.
- No `#define` constants — use `constexpr` (uppercase macros only under a non-`ATRIUM_DEVELOPMENT`
  `#ifndef` guard, plus a small allow-list in `tools/lint.ps1`).
- Ratcheted to zero: `catch (...)`, non-WinRT `try`/`catch` (exceptions only at API boundaries such as
  `winrt::hresult_error`), `Sleep(`, `goto`, `.detach(`, commented-out code.
- No `SendMessage` (`SendMessageTimeoutW(..., SMTO_ABORTIFHUNG, ...)` or `PostMessageW`; `TTM_*` exempt),
  no `SHAppBarMessage`/`Shell_NotifyIconGetRect` outside `shell/shell_taskbar.h`, `ShowWindowAsync` for
  windows owned by other processes, no `INFINITE` waits or WinRT `.get()` on the UI thread,
  `IsHungAppWindow` check before `AttachThreadInput(..., TRUE)`, no `[=]`/`[&]` captures in `std::thread`.
- Style: `#pragma once`, every header starts with a `// ` comment saying what it is for (headers never
  `using namespace`), ≤160 columns, 4 spaces, no tabs, no trailing whitespace, at most one blank line,
  LF except CRLF for `*.ps1`/`*.sln`, no BOM (BOM required only in `tools/Uninstall.ps1`/`tools/Update.ps1`).
- File size by SLOC: production C++/HLSL/C#/PS warns at 1000, fails at 1500 (XAML 1200/1800, tests warn only).
- Layering and include cycles are checked (see Architecture); the XAML indenter checks 4-space element depth.

## Architecture

### Processes

| Process | Role |
| --- | --- |
| `Atrium.exe` | The resident core. Owns the bar, its popups, widgets, tray, Stage Manager, settings pipe. |
| `Atrium.exe --guard <pid>` | Watchdog that restores the system taskbar, auto-hide and Do-Not-Disturb however the core dies. |
| `Atrium.exe --desktop-agent <corePid>` | Medium-integrity out-of-process worker: receives apps' tray icons and answers file drag-over/drop on the bar, over `\\.\pipe\Atrium.DesktopAgent.{Cmd,Evt}.<session>.<corePid>.<generation>`. |
| `Atrium.Settings.exe` | WinUI 3 settings app, started on demand; talks to the core over `\\.\pipe\Atrium.Core.<session>`. |
| `AtriumIndexer.exe` | Optional `LocalSystem` service for Spotlight's full-disk search (`--install/--uninstall/--service/--console`), pipe `\\.\pipe\AtriumIndexer`. |

CLI flags live in `native/core/launch_args.h`; `--development` and `--data-dir` give a build its own
identity and data directory (tests pass both) instead of `%LOCALAPPDATA%\Atrium`.

### Native core layers (`native/core/`, enforced by lint)

- **Foundation headers** (`settings.h`, `bar_edge.h`, `clock.h`, `log.h`, `localization.h`, `win32_path.h`,
  `design_tokens.h`, …): data contracts and pure helpers, forbidden from including `<winrt/…>`, d3d/dcomp/uiautomation.
- **`render/`**: D3D11/D2D/DirectComposition glass, backdrop capture, capture policy, painters.
- **`shell/`**: Windows integration — task model, tray, displays, audio, media, notifications, search, icons.
- **`ui/`**: bar popups, Start, Launchpad, Spotlight, control centre, Stage Manager, widgets (may use foundation,
  `render/` and `shell/`).
- `render/` and `shell/` are siblings and may not include each other; root-level files (`main.cpp`,
  `bar.cpp`, `app_*.cpp`, `settings_server.cpp`, `extras_host.cpp`) are the composition layer and may
  include everything; headers may form no include cycles.

### Threading and state

`AppState g_app` (`app_runtime.h`) is the core's UI-thread state: one host window, the `Bar` per display,
each subsystem, and the settings server. The UI thread owns windows and `Settings`; workers (media watcher,
tray model, notification listener, USB, catalog) post `WM_ATRIUM_*` messages (`host_messages.h`) and never
touch UI state directly. Each `Bar` runs its own render thread: the UI thread publishes an immutable
`Snapshot` (settings + scene + window rects) under a mutex and wakes the thread with `Publish()`; the render
thread never calls back into the UI thread except through the documented request/ack paths.

### Glass rendering

`Bar` owns two top-level windows: a click-through layered window rendered by DirectComposition and an
invisible input window with a rounded region; both are excluded from screen capture so the glass can sample
what is underneath, and the bar re-raises itself over other windows. `render/glass_renderer.h` copies a padded
backdrop ROI from DXGI desktop duplication, builds mips for blur, runs `glass.hlsl` (compiled at build time by
`fxc` into headers — no runtime shader compiler) and draws the D2D text/icon overlay. Metrics, colors and type come from `design_tokens.h` (generated) rather than literals.

### Settings model and the pipe protocol

One flat JSON object in `%LOCALAPPDATA%\Atrium\settings.json`, defined in four places that must change together:

1. `native/core/settings.h` / `settings.cpp` (model, clamping, JSON),
2. `settings/Atrium.Settings/BarSettings.cs` (C# mirror),
3. `docs/SETTINGS-PROTOCOL.md` (key table),
4. `tests/fixtures/settings-schema.json` (defaults/ranges the `SettingsChecks` harness cross-checks).

The pipe speaks one UTF-8 JSON request → one reply, with `get` / `preview` / `commit` / `cancel` /
`add-widget` / `pick-apps`. `commit` is guarded by `instanceId` + `expectedRevision` and returns `conflict`
with a fresh snapshot; a client that disconnects with an uncommitted preview has it reverted. The core also
writes settings itself (bar menus, control centre toggles) and the settings app re-reads them.

### Other cross-cutting contracts

- **Localization**: English is the source language. C++ uses `Tr`/`TrFormat`/`TrPlural`, C# uses `Loc.T`/`Loc.F`/
  `Loc.Plural`, XAML uses English literals at runtime. Every new key needs an entry in each `locales/<tag>.json`
  (`zh-Hans`, `ru`, `tr`; `locales/legacy.json` maps legacy Chinese OS/data names and is not a UI table).
  `tools/check-localization.ps1` and `LocalizationChecks` fail on missing keys, duplicate keys or mismatched
  printf/`{0}` placeholders.
- **Design tokens**: `docs/design-tokens.json` is the only source; run `python tools/generate-design-tokens.py`
  to regenerate `native/core/design_tokens.h` and `settings/Atrium.Settings/DesignTokens.cs` (do not hand-edit
  either generated file). `docs/DESIGN.md` (`DESIGN_EN.md`) and `docs/CONTROLS.md` (`CONTROLS_EN.md`) define
  every metric, color, material and control state both code bases implement.
- **Version**: one number in `native/CMakeLists.txt`, `Atrium.Settings.csproj`, `core.manifest`,
  `app.manifest` and `core.rc` (four fields); `lint.ps1` fails if they disagree.
- **C# layering**: pure model/logic files listed in `tools/lint.ps1` (`BarSettings.cs`, `CoreClient.cs`,
  `SettingsSession.cs`, `LocalizationValidation.cs`, …) may not reference `Microsoft.UI`/`Microsoft.Graphics`/
  `Windows.UI`, and `LocalizationValidation.cs` must compile standalone with only `System` namespaces.
- **Packaging**: `tools/build.ps1` writes `package-manifest.json` (SHA-256 per file) into `dist/Atrium`;
  `tools/Update.ps1` (run outside the install folder after a restart) and `tools/Uninstall.ps1` are shipped in
  the package and their tests are part of CI.

## Ground rules from CONTRIBUTING.md

- Never require disabling security features, replacing system files, injecting into Explorer/DWM, or killing
  Explorer. Prefer public, documented APIs; isolate unavoidable undocumented behaviour in a compatibility module.
- Report test results as `PASS`/`FAIL`/`SKIP`; missing hardware is a skip.
- Never commit screenshots or data showing other people's windows or personal content (`ATRIUM_PRIVACY=1`,
  synthetic backdrops); `assets/specimen/` and `devshots/` stay local.
- One topic per pull request; describe how the change was verified and on which Windows build.
