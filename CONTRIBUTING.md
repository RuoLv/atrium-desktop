# Contributing to Atrium Desktop

Thanks for your interest. The most valuable contributions to Atrium right now are:

- **Reports from other machines**: stable Windows 11 builds, multiple monitors, HDR, high refresh rates, desktop icons enabled, AMD/NVIDIA-only systems. Describe what you saw and attach `%LOCALAPPDATA%\Atrium\logs\core.log` to an issue.
- **Design review**: the design guidelines are in [docs/DESIGN_EN.md](docs/DESIGN_EN.md) ([简体中文](docs/DESIGN.md)), the control library in [docs/CONTROLS_EN.md](docs/CONTROLS_EN.md) ([简体中文](docs/CONTROLS.md)), and the icon masters in [assets/icons](assets/icons).
- **Compatibility reports** for tray icons, task grouping and Show Desktop behaviour with specific applications.

## Ground rules

- Atrium must never require disabling security features, replacing system files, injecting into Explorer or DWM, or killing Explorer. Proposals that depend on these will not be merged into the core.
- Prefer public, documented Windows APIs. If an undocumented behaviour is unavoidable, isolate it behind a compatibility module and explain it in the pull request.
- Report results honestly: a test is `PASS`, `FAIL` or `SKIP`. Missing hardware is a skip, not "should work".
- Do not commit screenshots or data that show other people's windows, notifications or personal content. Use `ATRIUM_PRIVACY=1` and a synthetic backdrop for images.

## Architecture at a glance

- **Native core (`native/core/`)**: strictly one-way layers enforced by `tools/lint.ps1` (no include cycles):
  - **Foundation headers** (`settings.h`, `bar_edge.h`, `clock.h`, `log.h`, `localization.h`, `win32_path.h`, etc.) — pure helpers and data contracts, free of WinRT/DirectX headers.
  - **`render/`** (DirectX/D2D glass, backdrop capture, `CapturePolicy`) and **`shell/`** (task model, tray, displays, system status) — independent siblings; neither includes the other.
  - **`ui/`** (popups, control center, stage manager) — builds on foundation, `render/`, and `shell/`.
  - **Composition root** (`bar.cpp`, `main.cpp`, `settings_server.cpp`) — wires the bar window, render thread, and UI together.
- **Settings app (`settings/Atrium.Settings/`)**: pure C# model/logic files (`BarSettings.cs`, `SettingsSession.cs`, `CoreClient.cs`, `CornerProfile.cs`, `LocalizationValidation.cs`, etc.) stay free of WinUI/UI namespaces (`lint.ps1` enforces this too).
- **Adding or changing a setting**: update all four places together — `native/core/settings.{h,cpp}`, `settings/Atrium.Settings/BarSettings.cs`, `docs/SETTINGS-PROTOCOL.md`, and `tests/fixtures/settings-schema.json` (`SettingsChecks` cross-checks them automatically).
- **Adding UI strings**: update every locale file in `locales/*.json` (`LocalizationChecks` and `tools/check-localization.ps1` verify completeness and format specifiers).

## Local checks

Run these from the repository root before opening a pull request:

```powershell
# Build core, Settings, tests, and portable zip
./tools/build.ps1 -Zip -Tests -Ninja

# Native unit tests & settings / localization checks
ctest --test-dir native/build/win-x64 --output-on-failure --timeout 60
./tools/ci/native-quality.ps1 -Base origin/main
dotnet run --project tests/SettingsChecks/SettingsChecks.csproj -c Release -- --core-normalizer native/build/win-x64/tests/display_settings_tests.exe
dotnet run --project tests/LocalizationChecks -c Release
./tools/check-localization.ps1
./tools/tests/check-localization.tests.ps1

# Lint & script checks (add -Base origin/main for PR diffs)
./tools/lint.ps1 -Tidy -DotNet -BuildDir native/build/win-x64
./tools/tests/lint.tests.ps1
```

The Release quality check uses Visual Studio's Microsoft.CodeCoverage.Console. It runs CTest, SettingsChecks and LocalizationChecks under instrumentation. The report counts each executable product line once across programs. It covers linked sources in `native/core`, `native/indexer` and `settings/Atrium.Settings`. The C# checks exercise only the Settings sources linked into them. Files without data appear separately in `test-results/coverage-files.csv`, alongside missed line numbers for the diff from the merge base. Omit `-Base` to skip the diff.

CI retains the unit-only floor of 58% and 10,500 covered lines. The combined report checks for missing suites and at least 20,000 covered native lines and 1,400 covered C# lines. Module trends and changed-line coverage guide review. Prefer tests that reproduce a user-visible failure.

### Performance checks

Run `./tools/ci/benchmarks.ps1` after a Release build to measure the CPU workloads without instrumentation. Catalog matching has a 2 ms budget for 1,000 apps. Five queries against a synthetic million-file index each have a 75 ms budget. An overrun triggers two more runs and CI checks each workload's median. Incorrect results and index storage over 56 bytes per file fail immediately.

For Spotlight assembly and layout, clipboard loading, filtering and thumbnails, icon eviction and Stage Manager occlusion, CI reports timings for review. It uses the last five successful main pushes and requires three matching CPU models, logical processor counts, OS builds and architectures. Slowdowns exceeding both 35% and 0.2 ms trigger repeat measurements. An empty history is valid. CI publishes the JSON, raw coverage reports and logs in the `native-quality` artifact.

Use a fixed machine and display setup for desktop comparisons. Run the same workload at idle and during an interaction.

```powershell
ctest --test-dir native/build/win-x64 -V -R SidebarInteraction
./tools/measure-desktop.ps1 -ProcessId <core-pid> -Samples 30 -OutputPath test-results/idle.json
```

The isolated sidebar test reports WARP paint times and frame intervals, plus handle and memory counts after warmup and five open/close cycles. Package smoke checks report time to the core and Settings ready events. The desktop sampler attaches to the selected process and records CPU time, memory, handles, GPU counters when available and context switches for threads present at both endpoints. Frame intervals measure the paint callback cadence. Context switches are a proxy for scheduling activity. These desktop measurements are advisory.

### Interactive desktop and resource recovery

Use an unlocked, dedicated Windows desktop with no running Atrium or Settings. The opt-in test sends real keyboard and mouse input. Leave the desktop alone until it finishes. The default package check still uses UI Automation and runs on hosted CI.

```powershell
./tools/verify-package.ps1 -ZipPath <zip> -SmokeStart -DesktopCycles 2
./tools/verify-package.ps1 -ZipPath <zip> -SmokeStart -DesktopCycles 120 -RecoveryDirectory test-results/recovery
./tools/measure-desktop.ps1 -ProcessId <indexer-pid> -Scenario idle -IntervalSeconds 5 -Samples 5760 -OutputPath test-results/overnight.json
```

Each cycle opens Spotlight and the sidebar, types a query, uses Escape to clear and close, then clicks the margin of the full-screen Launchpad. The test checks the receiving process, focus and hit region. It clicks the clock switch in Settings through Windows hit testing, then verifies the saved value after reopening Settings.

Recovery mode warms up for five extra cycles. With the same Core process and all panels closed, it records six samples at five-second intervals after warm-up, every 20 cycles and at the end. Each checkpoint has a JSON file. Compare the medians in `recovery.csv` across repeated runs on the same build, displays and GPU driver. Check whether growth continues in the second half. A warm-up spike alone is inconclusive.

The standalone sampler accepts Core, Settings or Indexer. Runs over 600 samples stream to an adjacent CSV. The JSON includes endpoint medians and, for windows at least ten minutes apart, hourly change when the display configuration matches. Missing counters stay blank. Process write bytes include all files. Inspect the actual cache separately when diagnosing index saves. Keep desktop metrics advisory until a regression repeats on the same hardware.

Production threads and queued jobs must capture inputs explicitly. Keep UI state on the window thread, pass worker inputs by value, and join workers before destroying objects they borrow.

If your change touches `Update.ps1`, `Uninstall.ps1`, or packaging scripts, also run:

```powershell
./tools/tests/update.tests.ps1            # optional: -CandidateZipPath <zip>
./tools/tests/uninstall.tests.ps1
./tools/verify-package.ps1 -ZipPath <zip> # exit any running Atrium instance first or omit -SmokeStart
```

## Pull requests

1. Open an issue first for anything larger than a typo, so the approach can be agreed on.
2. Keep a pull request to one topic; match the style of the surrounding code and documents.
3. Make sure `./tools/build.ps1` (native core, settings app, portable package) passes, and try the change on the running desktop.
4. Describe how you verified the change and on which Windows build.

The design guidelines and the control library have English versions; the other documents under `docs/` are currently written in Chinese, and English contributions and translations are welcome.

By contributing you agree that your contributions are licensed under the [MIT License](LICENSE).
