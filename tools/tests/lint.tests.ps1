$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$linter = Join-Path $project 'tools/lint.ps1'
$pwsh = (Get-Process -Id $PID).Path
$temporary = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$fixtureRoot = Join-Path $temporary ('Atrium-lint-tests-' + [guid]::NewGuid().ToString('N'))
$expectedRoot = [IO.Path]::GetFullPath($fixtureRoot)
$null = New-Item -ItemType Directory -Path $fixtureRoot
$utf8NoBom = [Text.UTF8Encoding]::new($false)
$utf8Bom = [Text.UTF8Encoding]::new($true)
$script:caseCount = 0

function Write-RepoFile([string]$root, [string]$rel, [string]$text, [bool]$crlf = $false, [bool]$bom = $false) {
    $full = Join-Path $root $rel
    $parent = Split-Path -Parent $full
    if ($parent -and -not (Test-Path -LiteralPath $parent)) { $null = New-Item -ItemType Directory -Path $parent -Force }
    $norm = ($text -replace "`r`n", "`n").TrimEnd("`n") + "`n"
    if ($crlf) { $norm = $norm -replace "`n", "`r`n" }
    [IO.File]::WriteAllText($full, $norm, $(if ($bom) { $utf8Bom } else { $utf8NoBom }))
}

function Invoke-Git([string]$dir, [string[]]$gitArgs) {
    $out = & git -C $dir @gitArgs 2>&1
    if ($LASTEXITCODE -ne 0) { throw "git $($gitArgs -join ' ') failed in ${dir}:`n$($out -join "`n")" }
}

function New-TemplateRepo([string]$dir) {
    $null = New-Item -ItemType Directory -Path $dir
    Invoke-Git $dir @('init', '-q')
    Invoke-Git $dir @('config', 'user.name', 'LintTest')
    Invoke-Git $dir @('config', 'user.email', 'lint@test.local')
    Invoke-Git $dir @('config', 'core.autocrlf', 'false')
    Copy-Item -LiteralPath (Join-Path $project '.clang-format') -Destination (Join-Path $dir '.clang-format')
    Copy-Item -LiteralPath (Join-Path $project '.clang-tidy') -Destination (Join-Path $dir '.clang-tidy')
    Write-RepoFile $dir '.gitignore' '/native/build/'
    Write-RepoFile $dir 'native/CMakeLists.txt' "cmake_minimum_required(VERSION 3.20)`nproject(Atrium VERSION 2.7.0 LANGUAGES CXX)"
    Write-RepoFile $dir 'native/core/core.manifest' '<assemblyIdentity type="win32" name="Atrium" version="2.7.0.0" />'
    Write-RepoFile $dir 'native/core/core.rc' ("VS_VERSION_INFO VERSIONINFO`n FILEVERSION 2,7,0,0`n PRODUCTVERSION 2,7,0,0`n" +
        "BEGIN`n BLOCK `"StringFileInfo`"`n BEGIN`n  BLOCK `"080404b0`"`n  BEGIN`n" +
        "   VALUE `"FileVersion`", `"2.7.0`"`n   VALUE `"ProductVersion`", `"2.7.0`"`n  END`n END`nEND")
    Write-RepoFile $dir 'settings/Atrium.Settings/Atrium.Settings.csproj' '<Project><PropertyGroup><Version>2.7.0</Version></PropertyGroup></Project>'
    Write-RepoFile $dir 'settings/Atrium.Settings/app.manifest' '<assemblyIdentity version="2.7.0.0" />'
    # One icon and its matching documentation and generated enums.
    Write-RepoFile $dir 'assets/icons/dot-filled.svg' ('<svg width="24" height="24" viewBox="0 0 24 24" fill="currentColor">' +
        '<circle cx="12" cy="12" r="4"/></svg>')
    foreach ($doc in 'docs/ICONS.md', 'docs/ICONS_EN.md') {
        Write-RepoFile $dir $doc '| `dot-filled` | Dot |'
    }
    Write-RepoFile $dir 'native/core/render/icon_data.h' "// Test icons.`n#pragma once`n`nenum class Icon : uint8_t {`n    DotFilled,`n};"
    Write-RepoFile $dir 'settings/Atrium.Settings/IconData.cs' "public enum Icon`n{`n    DotFilled,`n}"
    Write-RepoFile $dir 'tools/Uninstall.ps1' '# ok' $true $true
    Write-RepoFile $dir 'tools/Update.ps1' '# ok' $true $true
    Write-RepoFile $dir 'tools/lint-baseline.json' '{}'
    Invoke-Git $dir @('add', '-A'); Invoke-Git $dir @('commit', '-q', '-m', 'init')
    $dir
}

$templateDir = New-TemplateRepo (Join-Path $fixtureRoot '_template')
function New-FixtureRepo([string]$name) {
    $dir = Join-Path $fixtureRoot $name
    Copy-Item -LiteralPath $templateDir -Destination $dir -Recurse
    $dir
}

function Invoke-LintCase([string]$dir, [string[]]$lintArgs, [int]$expectedExit, [string[]]$expectPatterns = @()) {
    $script:caseCount++
    $resolved = [IO.Path]::GetFullPath($dir)
    if (-not $resolved.StartsWith($expectedRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to run linter outside fixture root: $resolved"
    }
    $out = (& $pwsh -NoProfile -File $linter -Root $dir @lintArgs 2>&1 | ForEach-Object { "$_" }) -join "`n"
    if ($LASTEXITCODE -ne $expectedExit) {
        throw "Case #$($script:caseCount) ($dir) expected exit $expectedExit, got ${LASTEXITCODE}:`n$out"
    }
    foreach ($pat in $expectPatterns) {
        if ($pat -and $out -notmatch $pat) {
            throw "Case #$($script:caseCount) ($dir) missing pattern '$pat':`n$out"
        }
    }
}

function New-NestedBranchBody([string]$varName, [int]$depth, [int]$baseIndent) {
    $sb = [System.Text.StringBuilder]::new(); $b = ' ' * $baseIndent
    [void]$sb.AppendLine("${b}int acc = 0;")
    for ($d = 0; $d -lt $depth; $d++) { [void]$sb.AppendLine((' ' * ($baseIndent + 4 * $d)) + "if ($varName > $d) {") }
    [void]$sb.AppendLine((' ' * ($baseIndent + 4 * $depth)) + "acc += $varName;")
    for ($d = $depth - 1; $d -ge 0; $d--) { [void]$sb.AppendLine((' ' * ($baseIndent + 4 * $d)) + '}') }
    [void]$sb.Append("${b}return acc;")
    $sb.ToString()
}

try {
    # 1. Clean baseline
    Invoke-LintCase (New-FixtureRepo 'clean') @() 0 @('lint: clean')
    $r = New-FixtureRepo 'icons'
    Write-RepoFile $r 'docs/ICONS.md' '| `missing` | Missing |'
    Write-RepoFile $r 'settings/Atrium.Settings/IconData.cs' "public enum Icon`n{`n    Missing,`n}"
    Write-RepoFile $r 'native/core/icon.cpp' 'auto icon = Icon::Missing;'
    Invoke-LintCase $r @() 1 @(': icon-meaning:', ': icon-generated:', ': icon-name:')

    # 2. Text & BOM rules
    $r = New-FixtureRepo 'cpp-bom'; Write-RepoFile $r 'native/core/a.cpp' 'int kX = 1;' $false $true
    Invoke-LintCase $r @() 1 @(': bom:')
    $r = New-FixtureRepo 'uninstall-nobom'; Write-RepoFile $r 'tools/Uninstall.ps1' '# ok' $true $false
    Invoke-LintCase $r @() 1 @('Uninstall\.ps1: bom:')
    $r = New-FixtureRepo 'update-nobom'; Write-RepoFile $r 'tools/Update.ps1' '# ok' $true $false
    Invoke-LintCase $r @() 1 @('Update\.ps1: bom:')
    $r = New-FixtureRepo 'cpp-blank'; [IO.File]::WriteAllText((Join-Path $r 'native/core/a.cpp'), "int kX = 1;`n`n`n", $utf8NoBom)
    Invoke-LintCase $r @() 1 @(': blank-lines:')
    $r = New-FixtureRepo 'cpp-crlf'; Write-RepoFile $r 'native/core/a.cpp' 'int kX = 1;' $true $false
    Invoke-LintCase $r @() 1 @(': line-ending:')

    # 3. XAML rules
    $r = New-FixtureRepo 'xaml-ok'
    Write-RepoFile $r 'settings/Atrium.Settings/Main.xaml' "<Page>`n    <!--`n        <Grid>`n    -->`n    <Grid /> <!-- note -->`n</Page>"
    Invoke-LintCase $r @() 0 @('lint: clean')
    $r = New-FixtureRepo 'xaml-bad'; Write-RepoFile $r 'settings/Atrium.Settings/Main.xaml' "<Page>`n  <Grid />`n</Page>"
    Invoke-LintCase $r @() 1 @(': xaml-indent:')

    # 4. Comment/string stripping, banned rules & #define
    $r = New-FixtureRepo 'strip-pass'
    Write-RepoFile $r 'native/core/a.cpp' ("struct S {`n    S(const S&) = delete;`n};`n// delete ptr; new Foo;`n" +
        "// colour = newest), or nullopt.`n// NOLINTEND`nconst int kBig = 1'000'000;`n" +
        "const wchar_t* kWide = L`"delete item`";`nconst char* kRaw = R`"(new int(1);)`";")
    Invoke-LintCase $r @() 0 @('lint: clean')

    $nativeCases = @(
        @('native/core/a.cpp', 'void F() { auto* p = new int(1); }', ': raw-new:'),
        @('native/core/a.cpp', 'void F() { Foo(new int(1)); }', ': raw-new:'),
        @('native/core/a.cpp', 'void F(int* p) { delete(p); }', ': raw-delete:'),
        @('native/core/a.cpp', '#pragma comment(lib, "x.lib")', ': pragma-lib:'),
        @('native/core/a.cpp', '// return false;', ': commented-code:'),
        @('native/core/a.cpp', '// NOLINT', ': nolint:'),
        @('native/core/a.cpp', '// NOLINT(*): skip', ': nolint:'),
        @('native/core/a.cpp', '// NOLINT(readability-function-cognitive-complexity): too deep', ': nolint:'),
        @('native/core/a.cpp', '// NOLINTNEXTLINE(readability-function-size): too long', ': nolint:'),
        @('native/core/a.cpp', "#ifndef ATRIUM_DEVELOPMENT`n#define FOO 1`n#endif", ': define:'),
        @('native/core/a.cpp', "#ifndef ATRIUM_DEVELOPMENT`n#define BAD(x) (x)`n#endif", ': define:'),
        @('native/core/a.cpp', 'void F(HWND h) { SendMessageW(h, WM_USER, 0, 0); }', ': send-message:'),
        @('native/core/a.cpp', 'void F() { SHAppBarMessage(0, nullptr); }', ': appbar-message:'),
        @('native/core/a.cpp', 'void F() { Shell_NotifyIconGetRect(nullptr, nullptr); }', ': notify-icon-rect:'),
        @('native/core/shell/foo.cpp', 'void F(HWND w) { ShowWindow(w, 0); }', ': show-foreign-window:'),
        @('native/core/a.cpp', 'void F(DWORD a, DWORD b) { AttachThreadInput(a, b, TRUE); }', ': attach-thread-input:'),
        @('native/core/ui/foo.cpp', 'void F(HANDLE h) { WaitForSingleObject(h, INFINITE); }', ': ui-infinite-wait:'),
        @('native/core/ui/foo.cpp', 'void F() { FooAsync(1).get(); }', ': ui-winrt-blocking-get:'),
        @('native/core/ui/foo.cpp', 'void F() { std::thread([=] {}); }', ': thread-default-capture:'),
        @('native/core/a.cpp', 'void F(std::thread& t) { t.detach(); }', ': detach:'),
        @('native/core/a.cpp', 'void F() { worker = std::thread([&] { Run(); }); }', ': thread-capture:'),
        @('native/core/a.cpp', 'void F() { worker.Post({}, [&] { Run(); }); }', ': thread-capture:'),
        @('native/core/ui/a.cpp', 'void F() { QueueShellJob([&] { Run(); }); }', ': thread-capture:'),
        @('native/core/a.cpp', "void F() { std::jthread worker{`n[&, id] { Run(id); }}; }", ': thread-capture:'),
        @('native/core/a.cpp', "void F()`n{`n    try {`n        Foo();`n    } catch (const std::exception&) {`n    }`n}", ': try:'),
        @('native/core/a.cpp', "void F()`n{`n    try {`n        Foo();`n    } catch (...) {`n    }`n}", ': try:'),
        @('native/core/a.cpp', ("void F()`n{`n    try {`n        Foo();`n    } catch (const winrt::hresult_error&) {`n" +
            "    } catch (const std::exception&) {`n    }`n}"), ': try:'),
        @('native/core/a.cpp', ("void F()`n{`n    try {`n        Foo();`n    } catch (const std::exception&) {`n" +
            "    } catch (const winrt::hresult_error&) {`n    }`n}"), ': try:'),
        @('native/core/a.cpp', ("void F()`n{`n    try {`n        Foo();`n    } catch (const winrt::hresult_error&) {`n" +
            "    } catch (...) {`n    }`n}"), ': try:'),
        @('native/core/a.cpp', "void F()`n{`n    try {`n        Foo();`n    } catch (const winrt::hresult_error_code&) {`n    }`n}", ': try:'),
        @('native/core/a.cpp', "void F()`n{`n    try {`n        Foo();`n    }`n}", ': try:'),
        @('native/core/a.cpp', ("void F()`n{`n    try {`n        try {`n            Foo();`n        } catch (const std::exception&) {`n" +
            "        }`n    } catch (const winrt::hresult_error&) {`n    }`n}"), ': try:')
    )
    $r = New-FixtureRepo 'native-bans'
    foreach ($tc in $nativeCases) {
        Write-RepoFile $r $tc[0] $tc[1]
        Invoke-LintCase $r @() 1 @($tc[2])
        Remove-Item -LiteralPath (Join-Path $r $tc[0]) -Force
    }

    $r = New-FixtureRepo 'safety-pass'
    Write-RepoFile $r 'native/core/a.cpp' ("void F(HWND tip, HWND other, DWORD me, DWORD them)`n{`n" +
        "    SendMessageW(tip, TTM_GETDELAYTIME, 0, 0);`n    if (!IsHungAppWindow(other)) {`n" +
        "        AttachThreadInput(me, them, TRUE);`n    }`n}`n" +
        "void WinRtTries(bool flag)`n{`n" +
        "    try {`n        if (flag) {`n            Foo();`n        }`n" +
        "    } catch (const winrt::hresult_error& e) {`n        Log(e);`n    }`n" +
        "    try {`n        Foo();`n    } catch (winrt::hresult_error) {`n    }`n" +
        "    try {`n        Foo();`n    } catch (const hresult_error& e) {`n        Log(e);`n    }`n" +
        "    try {`n        Foo();`n    } catch (const winrt::hresult_error* p) {`n        Log(p);`n" +
        "    } catch (const winrt::hresult_error& e) {`n        Log(e);`n    }`n" +
        "    try {`n        try {`n            Foo();`n        } catch (const winrt::hresult_error&) {`n        }`n" +
        "    } catch (const winrt::hresult_error&) {`n    }`n}")
    Write-RepoFile $r 'native/core/shell/shell_taskbar.h' ("// Taskbar.`n#pragma once`ninline void Tb()`n{`n" +
        "    SHAppBarMessage(0, nullptr);`n    Shell_NotifyIconGetRect(nullptr, nullptr);`n}")
    Write-RepoFile $r 'native/core/settings.cpp' "#include <winrt/base.h>`nint kSettingsOk = 1;"
    Invoke-LintCase $r @() 0 @('lint: clean')

    $r = New-FixtureRepo 'try-mixed-count'
    Write-RepoFile $r 'native/core/a.cpp' ("void F()`n{`n" +
        "    try {`n        Foo();`n    } catch (const winrt::hresult_error&) {`n    }`n" +
        "    try {`n        Bar();`n    } catch (const std::exception&) {`n    }`n}")
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|try":1}'
    Invoke-LintCase $r @() 0 @('lint: clean')

    # 5. Layers, header-cycle, csharp-layer
    $hdr = "// H.`n#pragma once"
    $structCases = @(
        @('layer-render-ui', @{ 'native/core/ui/foo.h' = $hdr; 'native/core/render/bar.cpp' = '#include <ui/foo.h>' }, ': layer:'),
        @('layer-found-bar', @{ 'native/core/bar.h' = $hdr; 'native/core/settings.h' = "$hdr`n#include `"bar.h`"" }, ': layer:'),
        @('layer-found-cpp-shell', @{ 'native/core/shell/s.h' = $hdr; 'native/core/settings.cpp' = '#include "shell/s.h"' }, ': layer:'),
        @('layer-found-winrt', @{ 'native/core/settings.h' = "$hdr`n#include <winrt/base.h>" }, ': layer:'),
        @('header-cycle', @{ 'native/core/ui/a.h' = "$hdr`n#include `"b.h`""; 'native/core/ui/b.h' = "$hdr`n#include `"a.h`"" }, ': header-cycle:'),
        @('csharp-layer', @{ 'settings/Atrium.Settings/BarSettings.cs' = "using Microsoft.UI.Xaml;`npublic class BarSettings {}" }, ': csharp-layer:'),
        @('csharp-layer-gamefinder-parsers',
            @{ 'settings/Atrium.Settings/GameFinder.Parsers.cs' = "using Microsoft.UI.Xaml;`npublic static class GameFinderParsers {}" },
            ': csharp-layer:'),
        @('csharp-layer-release-validation',
            @{ 'settings/Atrium.Settings/ReleaseValidation.cs' = "using Microsoft.UI.Xaml;`npublic static class ReleaseValidation {}" },
            ': csharp-layer:')
    )
    foreach ($sc in $structCases) {
        $r = New-FixtureRepo $sc[0]
        foreach ($kv in $sc[1].GetEnumerator()) { Write-RepoFile $r $kv.Key $kv.Value }
        Invoke-LintCase $r @() 1 @($sc[2])
    }

    # 6. Baseline monotonicity & -UpdateBaseline / -SeedMetric guards
    $r = New-FixtureRepo 'base-rose'
    Write-RepoFile $r 'native/core/a.cpp' 'void F(std::thread& t) { t.detach(); }'
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|detach":1}'
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'base')
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|detach":2}'
    Invoke-LintCase $r @('-Base', 'HEAD') 1 @(': baseline:.*rose')

    $r = New-FixtureRepo 'base-added'
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|detach":1}'
    Invoke-LintCase $r @('-Base', 'HEAD') 1 @(': baseline:.*added without a matching')

    $r = New-FixtureRepo 'base-nonint'
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|detach":"10"}'
    Invoke-LintCase $r @() 1 @(': baseline:.*positive integer')

    $r = New-FixtureRepo 'base-rename'
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|complexity|OldFn()":45}'
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'base')
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|complexity|NewFn()":42}'
    Invoke-LintCase $r @('-Base', 'HEAD') 0 @('lint: clean')

    $r = New-FixtureRepo 'upd-guards'
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|detach":1}'
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'base')
    $blPath = Join-Path $r 'tools/lint-baseline.json'; $before = [IO.File]::ReadAllBytes($blPath)
    Invoke-LintCase $r @('-UpdateBaseline', '-Tidy', '-Base', 'HEAD') 1 @('-UpdateBaseline requires -Tidy and cannot be used with -Base')
    Invoke-LintCase $r @('-UpdateBaseline') 1 @('-UpdateBaseline requires -Tidy')
    Invoke-LintCase $r @('-UpdateBaseline', '-Tidy', '-SeedMetric', 'detach') 1 @('already has entries in tools/lint-baseline\.json')
    if ([Convert]::ToBase64String([IO.File]::ReadAllBytes($blPath)) -ne [Convert]::ToBase64String($before)) {
        throw 'Baseline file was modified by rejected -UpdateBaseline/-SeedMetric call'
    }

    # 7. -Base & -Paths integrity
    Invoke-LintCase (New-FixtureRepo 'bad-base') @('-Base', 'deadbeef') 1 @('deadbeef|failed|unknown')

    $r = New-FixtureRepo 'paths-glob'
    Write-RepoFile $r 'native/core/ui/sub.h' $hdr
    Invoke-LintCase $r @('-Base', 'HEAD', '-Paths', 'native/core/*.h') 1 @('native/core/ui/sub\.h: scope:')

    $r = New-FixtureRepo 'paths-del'
    Write-RepoFile $r 'native/core/tracked.cpp' 'int kT = 1;'
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'tracked')
    Remove-Item -LiteralPath (Join-Path $r 'native/core/tracked.cpp')
    Write-RepoFile $r 'native/core/a.h' $hdr
    Invoke-LintCase $r @('-Base', 'HEAD', '-Paths', 'native/core/*.h') 1 @('native/core/tracked\.cpp: scope:')

    $r = New-FixtureRepo 'ver-outside-paths'
    Write-RepoFile $r 'settings/Atrium.Settings/Atrium.Settings.csproj' '<Project><PropertyGroup><Version>2.8.0</Version></PropertyGroup></Project>'
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'ver')
    Write-RepoFile $r 'native/core/a.h' $hdr
    Invoke-LintCase $r @('-Base', 'HEAD', '-Paths', 'native/core/*.h') 1 @('Atrium\.Settings\.csproj: version:')

    $r = New-FixtureRepo 'ver-core-rc'
    $rcBase = [IO.File]::ReadAllText((Join-Path $r 'native/core/core.rc'))
    foreach ($pair in @(
        @('FILEVERSION 2,7,0,0', 'FILEVERSION 2,8,0,0', 'FILEVERSION 2\.8\.0'),
        @('PRODUCTVERSION 2,7,0,0', 'PRODUCTVERSION 2,8,0,0', 'PRODUCTVERSION 2\.8\.0'),
        @('"FileVersion", "2.7.0"', '"FileVersion", "2.8.0"', 'FileVersion 2\.8\.0'),
        @('"ProductVersion", "2.7.0"', '"ProductVersion", "2.8.0"', 'ProductVersion 2\.8\.0')
    )) {
        Write-RepoFile $r 'native/core/core.rc' ($rcBase.Replace($pair[0], $pair[1]))
        Invoke-LintCase $r @() 1 @("native/core/core\.rc: version: $($pair[2])")
    }

    # 8. End-to-end mini -Tidy (deps + overload + anonymous lambdas)
    $r = New-FixtureRepo 'mini-tidy'
    Write-RepoFile $r 'native/CMakeLists.txt' ("cmake_minimum_required(VERSION 3.20)`nproject(Atrium VERSION 2.7.0 LANGUAGES CXX)`n" +
        "set(CMAKE_CXX_STANDARD 20)`nadd_library(core STATIC core/unit.cpp)`ntarget_include_directories(core PRIVATE core)")
    Write-RepoFile $r 'native/core/leaf.h' "$hdr`ninline int LeafVal() { return 1; }"
    Write-RepoFile $r 'native/core/mid.h' "$hdr`n#include `"leaf.h`"`ninline int MidVal() { return LeafVal(); }"
    Write-RepoFile $r 'native/core/unit.cpp' ("#include `"mid.h`"`nnamespace {`nint Compute() { return MidVal(); }`n} // namespace`n" +
        "int wmain() { return Compute(); }")
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'tidy-base')
    Invoke-LintCase $r @('-Tidy') 0 @('lint: clean')
    Invoke-LintCase $r @('-Tidy', '-BuildDir', 'native/build/tidy') 0 @('lint: clean')
    Invoke-LintCase $r @('-Tidy', '-BuildDir', 'nonexistent') 1 @('no compile_commands\.json')

    Write-RepoFile $r 'native/core/unit.cpp' ("#include `"mid.h`"`nnamespace {`nint Compute()`n{`n" +
        "    int v = MidVal();`n    char* q = (char*)&v;`n    return q != nullptr ? v : 0;`n}`n} // namespace`n" +
        "int wmain() { return Compute(); }")
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'unit-warn')
    Write-RepoFile $r 'native/core/leaf.h' "$hdr`ninline int LeafVal() { return 2; }"
    Invoke-LintCase $r @('-Tidy', '-Base', 'HEAD') 1 @('unit\.cpp:\d+: cppcoreguidelines-pro-type-cstyle-cast:')

    $bA = New-NestedBranchBody 'val' 9 4; $bB = New-NestedBranchBody 'static_cast<int>(val)' 9 4; $bL = New-NestedBranchBody 'item' 9 12
    Write-RepoFile $r 'native/core/unit.cpp' ("#include `"mid.h`"`nnamespace {`nint Dup(int val)`n{`n$bA`n}`n" +
        "int Dup(double val)`n{`n$bB`n}`ntemplate<typename Fn> int Call(Fn fn) { return fn(1); }`n" +
        "int Host(int seed)`n{`n    int first = Call([](int item) {`n$bL`n    });`n    int second = Call([](int item) {`n$bL`n    });`n" +
        "    return first + second + seed;`n}`n} // namespace`nint wmain() { return MidVal() + Dup(1) + Dup(1.0) + Host(2); }")
    $tidyPats = @('complexity Dup\(int\)', 'complexity Dup\(double\)', 'complexity Host::\(lambda#1\)', 'complexity Host::\(lambda#2\)')
    Invoke-LintCase $r @('-Tidy') 1 $tidyPats

    # Heavy comments inside a function with few statements pass under StatementThreshold; >180 statements fail.
    $heavyComments = (@('    // leading explanation about edge behavior') * 150) -join "`n"
    Write-RepoFile $r 'native/core/unit.cpp' ("#include `"mid.h`"`nnamespace {`nint Commented()`n{`n" +
        "$heavyComments`n    int v = MidVal();`n    return v + 1;`n}`n} // namespace`nint wmain() { return Commented(); }")
    Invoke-LintCase $r @('-Tidy') 0 @('lint: clean')

    $manyStmts = (@('    v += 1;') * 185) -join "`n"
    Write-RepoFile $r 'native/core/unit.cpp' ("#include `"mid.h`"`nnamespace {`nint HugeStmts()`n{`n" +
        "    int v = MidVal();`n$manyStmts`n    return v;`n}`n} // namespace`nint wmain() { return HugeStmts(); }")
    Invoke-LintCase $r @('-Tidy') 1 @('function-statements HugeStmts\(\): 18\d > 180; split it')

    # 9. SLOC file-lines, multi-language comment/literal scanners, warning scoping & narration removal
    $r = New-FixtureRepo 'sloc-comments'
    $cppLines = [System.Collections.Generic.List[string]]::new()
    for ($k = 1; $k -le 200; $k++) {
        $cppLines.Add("// Check whether the monitor is active because focus shifts #$k")
        if ($k % 2 -eq 0) { $cppLines.Add('') }
    }
    $cppLines.Add("/* multi-line`n   block comment`n   ignored */")
    $cppLines.Add('/* a */ /* b */')
    $cppLines.Add("const int kDigitSep = 1'000'000;")
    $cppLines.Add("const char* kRaw = R`"(first raw line`n// not a comment`n)`";")
    for ($k = 1; $k -le 990; $k++) { $cppLines.Add("int kCpp$k = $k;") }
    Write-RepoFile $r 'native/core/sloc.cpp' ($cppLines -join "`n")

    $csLines = [System.Collections.Generic.List[string]]::new()
    for ($k = 1; $k -le 120; $k++) { $csLines.Add("/// <summary>Doc comment #$k</summary>"); if ($k % 3 -eq 0) { $csLines.Add('') } }
    $csLines.Add("namespace S;`ninternal static class SlocCs`n{`n    private const string Url = `"https://example.com/a//b`";")
    $csLines.Add("    private const string Verb = @`"v1`n/* not comment */`nv2`";")
    $csLines.Add("    private const string VerbQuotes = @`"`"`"`" + @`"`"`"foo`" + `"x`"; // normal comment")
    for ($k = 1; $k -le 15; $k++) { $csLines.Add("    // comment after verbatim quotes #$k") }
    $csLines.Add("    private const string Raw = `"`"`"`n// still code`n`"`"`";")
    for ($k = 1; $k -le 980; $k++) { $csLines.Add("    internal const int K$k = $k;") }
    $csLines.Add('}')
    Write-RepoFile $r 'settings/Atrium.Settings/SlocCs.cs' ($csLines -join "`n")

    $psLines = [System.Collections.Generic.List[string]]::new()
    $psLines.Add("<# block comment`n   # still comment`n#>")
    for ($k = 1; $k -le 120; $k++) { $psLines.Add("# Check whether the script should continue #$k"); if ($k % 3 -eq 0) { $psLines.Add('') } }
    $psLines.Add('$s1 = ''# don''''t open comment''')
    $psLines.Add('$s2 = @''')
    $psLines.Add('# here-string line')
    $psLines.Add('''@')
    for ($k = 1; $k -le 980; $k++) { $psLines.Add("`$v$k = $k # don't break on apostrophe") }
    Write-RepoFile $r 'tools/sloc.ps1' ($psLines -join "`n") $true

    $xamlLines = [System.Collections.Generic.List[string]]::new()
    $xamlLines.Add('<Page>')
    $xamlLines.Add('    <!-- a --> <!-- b -->')
    $xamlLines.Add("    <!--`n        block xaml`n    -->")
    for ($k = 1; $k -le 1180; $k++) { $xamlLines.Add("    <TextBlock Text=`"T$k`" />") }
    $xamlLines.Add('</Page>')
    Write-RepoFile $r 'settings/Atrium.Settings/Sloc.xaml' ($xamlLines -join "`n")
    Invoke-LintCase $r @() 0 @('^lint: clean$')

    # Tiered warn vs fail & test files warn-only
    $r = New-FixtureRepo 'sloc-tiers'
    $prodWarn = @(1..1005 | ForEach-Object { "int kW$_ = $_;" }) -join "`n"
    Write-RepoFile $r 'native/core/warn.cpp' $prodWarn
    Invoke-LintCase $r @() 0 @('native/core/warn\.cpp: warning: file-lines: 1005 code lines', 'lint: clean \(1 warning\(s\)\)')

    $xamlWarn = "<Page>`n" + (@(1..1205 | ForEach-Object { "    <TextBlock Text=`"W$_`" />" }) -join "`n") + "`n</Page>"
    Write-RepoFile $r 'settings/Atrium.Settings/Warn.xaml' $xamlWarn
    Invoke-LintCase $r @() 0 @('settings/Atrium\.Settings/Warn\.xaml: warning: file-lines: 1207 code lines', 'lint: clean \(2 warning\(s\)\)')

    $testCppWarn = @(1..2005 | ForEach-Object { "int kT$_ = $_;" }) -join "`n"
    $testCsWarn = "namespace T;`ninternal static class Tests`n{`n" + (@(1..2002 | ForEach-Object { "    internal const int K$_ = $_;" }) -join "`n") + "`n}"
    $testPsWarn = @(1..2005 | ForEach-Object { "`$t$_ = $_" }) -join "`n"
    Write-RepoFile $r 'native/tests/big_test.cpp' $testCppWarn
    Write-RepoFile $r 'tests/big_test.cs' $testCsWarn
    Write-RepoFile $r 'tools/tests/big.tests.ps1' $testPsWarn $true
    $warnPats = @('native/tests/big_test\.cpp: warning: file-lines:', 'tests/big_test\.cs: warning: file-lines:',
        'tools/tests/big\.tests\.ps1: warning: file-lines:', 'lint: clean \(5 warning\(s\)\)')
    Invoke-LintCase $r @() 0 $warnPats

    # -Base hides untouched warning behind summary note; -Paths filters warnings
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'warnings')
    Write-RepoFile $r 'native/core/small.cpp' 'int kSmall = 1;'
    Invoke-LintCase $r @('-Base', 'HEAD') 0 @('5 warning\(s\) in untouched files', '(?m)^lint: clean$')
    Invoke-LintCase $r @('-Paths', 'native/core/warn.cpp') 0 @('native/core/warn\.cpp: warning: file-lines:', 'lint: clean \(1 warning\(s\)\)')

    $prodFail = @(1..1505 | ForEach-Object { "int kF$_ = $_;" }) -join "`n"
    Write-RepoFile $r 'native/core/fail.cpp' $prodFail
    Invoke-LintCase $r @() 1 @('native/core/fail\.cpp: file-lines: 1505 > 1500; split it by responsibility')
    Remove-Item -LiteralPath (Join-Path $r 'native/core/fail.cpp') -Force

    $xamlFail = "<Page>`n" + (@(1..1805 | ForEach-Object { "    <TextBlock Text=`"F$_`" />" }) -join "`n") + "`n</Page>"
    Write-RepoFile $r 'settings/Atrium.Settings/Fail.xaml' $xamlFail
    Invoke-LintCase $r @() 1 @('settings/Atrium\.Settings/Fail\.xaml: file-lines: 1807 > 1800; split it by responsibility')

    # Match-BaselineMoves $isShrank uses SLOC: adding comments while removing code counts as shrank
    $r = New-FixtureRepo 'sloc-move-shrink'
    $oldCode = @(1..20 | ForEach-Object { "int kOld$_ = $_;" }) -join "`n"
    Write-RepoFile $r 'native/core/a.cpp' $oldCode
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/a.cpp|complexity|MovedFn()":45}'
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'base')
    $newCodeWithComments = ((@(1..30 | ForEach-Object { "// doc comment $_" })) + (@(1..10 | ForEach-Object { "int kNew$_ = $_;" }))) -join "`n"
    Write-RepoFile $r 'native/core/a.cpp' $newCodeWithComments
    Write-RepoFile $r 'tools/lint-baseline.json' '{"core/b.cpp|complexity|MovedFn()":42}'
    Invoke-LintCase $r @('-Base', 'HEAD') 0 @('^lint: clean$')

    # BaselineFile maps native/tests/ keys (`tests/...`) to `native/tests/...` for -Base, -Paths, and growth checks.
    $r = New-FixtureRepo 'native-tests-baseline'
    Write-RepoFile $r 'native/tests/t.cpp' 'void F() { Sleep(1); }'
    Write-RepoFile $r 'tools/lint-baseline.json' '{"tests/t.cpp|sleep":1}'
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'base')
    Write-RepoFile $r 'native/tests/other.cpp' 'int kOther = 1;'
    Invoke-LintCase $r @('-Base', 'HEAD') 0 @('^lint: clean$')
    Write-RepoFile $r 'native/tests/t.cpp' "void F()`n{`n    Sleep(1);`n    Sleep(1);`n}"
    Invoke-LintCase $r @('-Base', 'HEAD', '-Paths', 'native/tests/**') 1 @('native/tests/t\.cpp: sleep: 2 > 1;')

    # Codex-caught lexical traps: valid syntax must never put SLOC into multi-line comment state and hide >1500/>1800 files.
    $r = New-FixtureRepo 'sloc-lexer-traps'
    $cppCont = "const char* kCont = `"hello \`n/* not comment */`";`n" + (@(1..1502 | ForEach-Object { "int kC$_ = $_;" }) -join "`n")
    Write-RepoFile $r 'native/core/fail_cont.cpp' $cppCont
    Invoke-LintCase $r @() 1 @('native/core/fail_cont\.cpp: file-lines: 1504 > 1500')
    Remove-Item -LiteralPath (Join-Path $r 'native/core/fail_cont.cpp') -Force

    $csInterp = "namespace S;`ninternal static class FailInterp`n{`n" +
        "    private static string Id(string x) => x;`n" +
        "    private static string Run() => `$`"{Id(`"/*`")}`";`n" +
        (@(1..1500 | ForEach-Object { "    internal const int K$_ = $_;" }) -join "`n") + "`n}"
    Write-RepoFile $r 'settings/Atrium.Settings/FailInterp.cs' $csInterp
    Invoke-LintCase $r @() 1 @('settings/Atrium\.Settings/FailInterp\.cs: file-lines: 1506 > 1500')
    Remove-Item -LiteralPath (Join-Path $r 'settings/Atrium.Settings/FailInterp.cs') -Force

    $xamlCdata = "<Page>`n    <x:String x:Key=`"marker`"><![CDATA[<!--]]></x:String>`n" +
        (@(1..1803 | ForEach-Object { "    <TextBlock Text=`"C$_`" />" }) -join "`n") + "`n</Page>"
    Write-RepoFile $r 'settings/Atrium.Settings/FailCdata.xaml' $xamlCdata
    Invoke-LintCase $r @() 1 @('settings/Atrium\.Settings/FailCdata\.xaml: file-lines: 1806 > 1800')
    Remove-Item -LiteralPath (Join-Path $r 'settings/Atrium.Settings/FailCdata.xaml') -Force

    $psHash = "if (`$true) {}# <`#`n" + (@(1..1502 | ForEach-Object { "`$p$_ = $_" }) -join "`n")
    Write-RepoFile $r 'tools/fail_comment.ps1' $psHash $true
    Invoke-LintCase $r @() 1 @('tools/fail_comment\.ps1: file-lines: 1503 > 1500')
    Remove-Item -LiteralPath (Join-Path $r 'tools/fail_comment.ps1') -Force

    # Codex R2 lexical traps: even-backslash splice without closing */, C# interpolation format clause,
    # PowerShell comments inside $(...), and XAML processing instruction containing <!--.
    $cppEvenSplice = "const char* kEven = `"a\\`nn/*`";`n" + (@(1..1501 | ForEach-Object { "int kE$_ = $_;" }) -join "`n")
    Write-RepoFile $r 'native/core/fail_even.cpp' $cppEvenSplice
    Invoke-LintCase $r @() 1 @('native/core/fail_even\.cpp: file-lines: 1503 > 1500')
    Remove-Item -LiteralPath (Join-Path $r 'native/core/fail_even.cpp') -Force

    $cppLineCmtSplice = "// even trailing backslashes \\`n/*`n" + (@(1..1501 | ForEach-Object { "int kL$_ = $_;" }) -join "`n")
    Write-RepoFile $r 'native/core/fail_cmt_splice.cpp' $cppLineCmtSplice
    Invoke-LintCase $r @() 1 @('native/core/fail_cmt_splice\.cpp: file-lines: 1501 > 1500')
    Remove-Item -LiteralPath (Join-Path $r 'native/core/fail_cmt_splice.cpp') -Force

    $csFmt = "namespace S;`ninternal static class FailFmt`n{`n" +
        "    private static string Run(System.DateTime d) => `$`"{d:MM/*dd}`";`n" +
        (@(1..1500 | ForEach-Object { "    internal const int K$_ = $_;" }) -join "`n") + "`n}"
    Write-RepoFile $r 'settings/Atrium.Settings/FailFmt.cs' $csFmt
    Invoke-LintCase $r @() 1 @('settings/Atrium\.Settings/FailFmt\.cs: file-lines: 1505 > 1500')
    Remove-Item -LiteralPath (Join-Path $r 'settings/Atrium.Settings/FailFmt.cs') -Force

    $xamlPi = "<Page>`n    <?review marker=`"<!--`"?>`n" +
        (@(1..1801 | ForEach-Object { "    <TextBlock Text=`"P$_`" />" }) -join "`n") + "`n</Page>"
    Write-RepoFile $r 'settings/Atrium.Settings/FailPi.xaml' $xamlPi
    Invoke-LintCase $r @() 1 @('settings/Atrium\.Settings/FailPi\.xaml: file-lines: 1804 > 1800')
    Remove-Item -LiteralPath (Join-Path $r 'settings/Atrium.Settings/FailPi.xaml') -Force

    $psNestedComments = "`$s = `"head `$(`$x`n" + (@(1..1501 | ForEach-Object { "# nested comment $_" }) -join "`n") + "`n)`""
    Write-RepoFile $r 'tools/nested_comments.ps1' $psNestedComments $true
    Invoke-LintCase $r @() 0 @('^lint: clean$')

    # 10. sccache stripping preserves command flags (/D, /I) and clean-runner shader tidy selects genie_renderer.cpp
    $r = New-FixtureRepo 'sccache-tidy'
    $incDir = (Join-Path $r 'native/core/inc').Replace('\', '/')
    $unitAbs = (Join-Path $r 'native/core/unit.cpp').Replace('\', '/')
    $sccacheDir = Join-Path $r 'native/build/sccache'
    $null = New-Item -ItemType Directory -Path $sccacheDir -Force
    Write-RepoFile $r 'native/core/inc/extra_flag.h' "$hdr`ninline int ExtraFlag() { return REQUIRE_LAUNCHER_TAIL; }"
    Write-RepoFile $r 'native/core/unit.cpp' ("#include `"extra_flag.h`"`n#ifndef REQUIRE_LAUNCHER_TAIL`n#error missing /D`n#endif`n" +
        'int wmain() { return ExtraFlag(); }')
    $ccJson = ConvertTo-Json @(
        [ordered]@{
            directory = $sccacheDir.Replace('\', '/')
            command   = "sccache cl.exe /nologo /TP /std:c++20 /DREQUIRE_LAUNCHER_TAIL=1 `"/I$incDir`" /c `"$unitAbs`""
            file      = $unitAbs
            output    = 'unit.cpp.obj'
        }
    )
    Write-RepoFile $r 'native/build/sccache/compile_commands.json' $ccJson
    Invoke-LintCase $r @('-Tidy', '-BuildDir', 'native/build/sccache') 0 @('^lint: clean$')
    Write-RepoFile $r 'native/core/unit.cpp' ("#include `"extra_flag.h`"`nint wmain()`n{`n    int v = ExtraFlag();`n" +
        "    char* q = (char*)&v;`n    return q != nullptr ? v : 0;`n}")
    Invoke-LintCase $r @('-Tidy', '-BuildDir', 'native/build/sccache') 1 @('unit\.cpp:\d+: cppcoreguidelines-pro-type-cstyle-cast:')

    $r = New-FixtureRepo 'shader-tidy'
    $noDepsDir = Join-Path $r 'native/build/no-deps'
    $shaderOutDir = Join-Path $noDepsDir 'core/shaders'
    $glassAbs = (Join-Path $r 'native/core/render/glass_renderer.cpp').Replace('\', '/')
    $genieAbs = (Join-Path $r 'native/core/render/genie_renderer.cpp').Replace('\', '/')
    Write-RepoFile $r 'native/core/render/shaders/genie.hlsl' 'float4 PS() : SV_Target { return 0; }'
    Write-RepoFile $r 'native/core/render/glass_renderer.cpp' 'int GlassFn() { return 1; }'
    Write-RepoFile $r 'native/core/render/genie_renderer.cpp' ("#include `"genie_vs.h`"`nint GenieFn(int v)`n{`n" +
        "    char* q = (char*)&v;`n    return q != nullptr ? v : 0;`n}`nint wmain() { return GenieFn(1); }")
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'shader-base')
    Write-RepoFile $r 'native/core/render/shaders/genie.hlsl' 'float4 PS() : SV_Target { return 1; }'
    $null = New-Item -ItemType Directory -Path $shaderOutDir -Force
    Write-RepoFile $r 'native/build/no-deps/core/shaders/genie_vs.h' "$hdr`ninline int GenieShaderStub() { return 1; }"
    Write-RepoFile $r 'native/build/no-deps/build.ninja' "build core\shaders\genie_vs.h: CUSTOM_COMMAND ../../core/render/shaders/genie.hlsl"
    $shaderCc = ConvertTo-Json @(
        [ordered]@{
            directory = $noDepsDir.Replace('\', '/')
            command   = "cl.exe /nologo /TP /std:c++20 `"/I$($shaderOutDir.Replace('\', '/'))`" /c `"$glassAbs`""
            file      = $glassAbs
            output    = 'glass.cpp.obj'
        },
        [ordered]@{
            directory = $noDepsDir.Replace('\', '/')
            command   = "cl.exe /nologo /TP /std:c++20 `"/I$($shaderOutDir.Replace('\', '/'))`" /c `"$genieAbs`""
            file      = $genieAbs
            output    = 'genie.cpp.obj'
        }
    )
    Write-RepoFile $r 'native/build/no-deps/compile_commands.json' $shaderCc
    Invoke-LintCase $r @('-Tidy', '-Base', 'HEAD', '-BuildDir', 'native/build/no-deps') 1 @('genie_renderer\.cpp:\d+: cppcoreguidelines-pro-type-cstyle-cast:')

    # 11. Smart sub-CMakeLists.txt scoping (source additions stay incremental; option edits trigger full tidy)
    $r = New-FixtureRepo 'subcmake-scope'
    Write-RepoFile $r 'native/CMakeLists.txt' ("cmake_minimum_required(VERSION 3.20)`nproject(Atrium VERSION 2.7.0 LANGUAGES CXX)`n" +
        "set(CMAKE_CXX_STANDARD 20)`nadd_subdirectory(core)")
    Write-RepoFile $r 'native/core/CMakeLists.txt' "add_library(core STATIC`n    unit.cpp)"
    Write-RepoFile $r 'native/core/unit.cpp' ("int UnitFn(int v)`n{`n" +
        "    char* q = (char*)&v;`n    return q != nullptr ? v : 0;`n}")
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'subcmake-base')
    Write-RepoFile $r 'native/core/extra.cpp' 'int ExtraFn() { return 1; }'
    Write-RepoFile $r 'native/core/CMakeLists.txt' "add_library(core STATIC`n    unit.cpp`n    extra.cpp)"
    Invoke-LintCase $r @('-Tidy', '-Base', 'HEAD') 0 @('^lint: clean$')
    Write-RepoFile $r 'native/core/CMakeLists.txt' "add_compile_options(/W4)`nadd_library(core STATIC`n    unit.cpp`n    extra.cpp)"
    Invoke-LintCase $r @('-Tidy', '-Base', 'HEAD') 1 @('unit\.cpp:\d+: cppcoreguidelines-pro-type-cstyle-cast:')

    # 12. Per-TU clang-tidy cache hit and header invalidation
    $r = New-FixtureRepo 'tidy-cache'
    Write-RepoFile $r 'native/CMakeLists.txt' ("cmake_minimum_required(VERSION 3.20)`nproject(Atrium VERSION 2.7.0 LANGUAGES CXX)`n" +
        "set(CMAKE_CXX_STANDARD 20)`nadd_library(core STATIC core/unit.cpp)`ntarget_include_directories(core PRIVATE core)")
    Write-RepoFile $r 'native/core/leaf.h' "$hdr`ninline int LeafVal(int v) { return v; }"
    Write-RepoFile $r 'native/core/unit.cpp' "#include `"leaf.h`"`nint UnitRun(int v) { return LeafVal(v); }"
    Invoke-Git $r @('add', '-A'); Invoke-Git $r @('commit', '-q', '-m', 'cache-base')
    $prevCacheDir = $env:ATRIUM_TIDY_CACHE_DIR
    $testCacheDir = Join-Path $fixtureRoot 'tidy-cache-store'
    try {
        $env:ATRIUM_TIDY_CACHE_DIR = $testCacheDir
        Invoke-LintCase $r @('-Tidy') 0 @('^lint: clean$')
        $markers1 = @(Get-ChildItem -LiteralPath $testCacheDir -Filter '*.ok' -File)
        if ($markers1.Count -lt 1) { throw 'Expected at least 1 cached tidy marker after clean -Tidy run' }
        $ts1 = $markers1[0].LastWriteTimeUtc
        Start-Sleep -Milliseconds 50
        Invoke-LintCase $r @('-Tidy') 0 @('^lint: clean$')
        $markers2 = @(Get-ChildItem -LiteralPath $testCacheDir -Filter '*.ok' -File)
        if ($markers2.Count -ne $markers1.Count -or $markers2[0].LastWriteTimeUtc -ne $ts1) {
            throw 'Expected cached tidy marker to be reused without rewriting on unchanged second run'
        }
        Write-RepoFile $r 'native/core/leaf.h' ("$hdr`ninline int LeafVal(int v)`n{`n" +
            "    char* q = (char*)&v;`n    return q != nullptr ? v : 0;`n}")
        Invoke-LintCase $r @('-Tidy') 1 @('leaf\.h:\d+: cppcoreguidelines-pro-type-cstyle-cast:')
    } finally {
        $env:ATRIUM_TIDY_CACHE_DIR = $prevCacheDir
    }

    # 13. PowerShell syntax errors fail lint
    $r = New-FixtureRepo 'ps-syntax'
    Write-RepoFile $r 'tools/broken.ps1' 'function Broken {' $true
    Invoke-LintCase $r @() 1 @('tools/broken\.ps1:1: ps-syntax:')

    Write-Host "Lint regressions passed ($($script:caseCount) cases)."
} finally {
    $resolved = [IO.Path]::GetFullPath($fixtureRoot)
    if ($resolved -ne $expectedRoot -or -not $resolved.StartsWith($temporary, [StringComparison]::OrdinalIgnoreCase) -or
        -not [IO.Path]::GetFileName($resolved).StartsWith('Atrium-lint-tests-')) { throw 'Unexpected test cleanup path' }
    if (Test-Path -LiteralPath $resolved) {
        Get-ChildItem -LiteralPath $resolved -Recurse -Force -File |
            Where-Object { $_.Attributes -band [IO.FileAttributes]::ReadOnly } |
            ForEach-Object { $_.Attributes = [IO.FileAttributes]::Normal }
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
}
exit 0
