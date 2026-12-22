# Run after the ordinary Release tests. Instrumentation must not affect timings or shipped binaries.
[CmdletBinding()]
param(
    [string]$BuildDirectory = 'native/build/win-x64',
    [string]$OutputDirectory = 'test-results',
    [string]$Base,
    [string]$HistoryDirectory
)
$ErrorActionPreference = 'Stop'
$tests = (Resolve-Path (Join-Path $BuildDirectory 'tests')).Path
$null = New-Item -ItemType Directory -Force -Path $OutputDirectory
$out = (Resolve-Path $OutputDirectory).Path
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$collector = & $vswhere -latest -products '*' -find 'Common7\IDE\Extensions\Microsoft\CodeCoverage.Console\Microsoft.CodeCoverage.Console.exe' |
    Select-Object -First 1
if (!$collector) { throw 'Visual Studio native code coverage tools are required.' }

& "$PSScriptRoot/benchmarks.ps1" -Tests $tests -OutputDirectory $out -HistoryDirectory $HistoryDirectory
if (Test-Path "$out/release-ctest.xml") {
    $frames = Get-Content "$out/release-ctest.xml" | Where-Object { $_ -match '^Sidebar (cycle|frames)=' }
    if ($frames) {
        @('### Sidebar animation (WARP, advisory)', '') + @($frames | ForEach-Object { "    $_" }) + @('') |
            Add-Content "$out/benchmarks.md"
    }
}

# Let CTest preserve per-case process isolation, locks, working directories and --data-dir options.
& $collector collect -f cobertura -o "$out/native-coverage.xml" --include-files "$tests\*_tests.exe" (Get-Command ctest).Source `
    --test-dir $BuildDirectory -j 4 --output-on-failure --timeout 90 --output-junit "$out/coverage-ctest.xml"
if ($LASTEXITCODE) { throw "Instrumented CTest failed (exit $LASTEXITCODE)." }
$suiteResult = ([xml](Get-Content "$out/coverage-ctest.xml" -Raw)).testsuite
if (!$suiteResult.tests -or [int]$suiteResult.failures) { throw 'Incomplete or failing instrumented CTest run.' }
foreach ($suite in 'SettingsChecks', 'LocalizationChecks') {
    dotnet build "tests/$suite/$suite.csproj" -c Release --nologo
    if ($LASTEXITCODE) { throw "Cannot build $suite." }
    $exe = (Resolve-Path "tests/$suite/bin/Release/net10.0/$suite.exe").Path
    $options = @()
    if ($suite -eq 'SettingsChecks') { $options = '--core-normalizer', (Join-Path $tests 'display_settings_tests.exe') }
    & $collector collect -s "$PSScriptRoot/managed.config" -f cobertura -o "$out/$suite-coverage.xml" $exe @options
    if ($LASTEXITCODE) { throw "$suite coverage failed (exit $LASTEXITCODE)." }
}
& "$PSScriptRoot/coverage-report.ps1" -OutputDirectory $out -Base $Base -HistoryDirectory $HistoryDirectory
Get-Content "$out/benchmarks.md", "$out/coverage.md" | Set-Content "$out/native-quality.md"
if ($env:GITHUB_STEP_SUMMARY) { Get-Content "$out/native-quality.md" | Add-Content $env:GITHUB_STEP_SUMMARY }
