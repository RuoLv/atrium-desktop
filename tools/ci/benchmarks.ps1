# Only the established absolute time budgets can fail a build. Recheck slow samples in new
# processes and use the median per workload. Hardware-matched main history is advisory.
[CmdletBinding()]
param(
    [string]$Tests = 'native/build/win-x64/tests',
    [string]$OutputDirectory = 'test-results',
    [string]$HistoryDirectory
)
$ErrorActionPreference = 'Stop'
$null = New-Item -ItemType Directory -Force -Path $OutputDirectory
$cpu = (Get-ItemPropertyValue 'HKLM:\HARDWARE\DESCRIPTION\System\CentralProcessor\0' -Name ProcessorNameString).Trim()
$arch = [Runtime.InteropServices.RuntimeInformation]::ProcessArchitecture
$machine = "$cpu / $([Environment]::ProcessorCount) CPUs / $([Environment]::OSVersion.Version.Build) / $arch"
$previous = @()
if ($HistoryDirectory -and (Test-Path $HistoryDirectory)) {
    foreach ($file in Get-ChildItem $HistoryDirectory -Recurse -Filter benchmarks.json) {
        $record = Get-Content $file.FullName -Raw | ConvertFrom-Json
        if ($record.machine -eq $machine -and $record.version -eq 1) { $previous += $record.metrics }
    }
}

function Get-Median([double[]]$Values) {
    $sorted = @($Values | Sort-Object)
    $i = $sorted.Count -shr 1
    if ($sorted.Count % 2) { return $sorted[$i] }
    ($sorted[$i - 1] + $sorted[$i]) / 2
}

$baseline = @{}
if ($previous.Count -ge 3) {
    # Older runs may predate a workload. Use every metric with three matching samples.
    $names = $previous | ForEach-Object { $_.PSObject.Properties.Name } | Sort-Object -Unique
    foreach ($name in $names) {
        $values = @($previous | ForEach-Object { $_.$name } | Where-Object { $_ -gt 0 })
        if ($values.Count -ge 3) { $baseline[$name] = Get-Median $values }
    }
}

function Test-Slower([string]$Name, [double]$Current) {
    $before = $baseline[$Name]
    $Name.EndsWith('_ms') -and $before -and $Current -gt (1.35 * $before) -and $Current -gt ($before + 0.2)
}

function Invoke-Workload([string]$File, [string[]]$Options, [string[]]$Required) {
    $samples = @()
    for ($pass = 1; $pass -le 3; $pass++) {
        $lines = & (Join-Path $Tests "$File.exe") @Options
        $code = $LASTEXITCODE
        $lines | Set-Content (Join-Path $OutputDirectory "$File-$pass.log")
        if ($code -notin 0, 2) {
            $lines | Write-Host
            throw "$File failed validation (exit $code)."
        }
        $sample = @{}
        foreach ($line in $lines) {
            if ($line -match '^Metric (\w+)=([0-9.]+)$') { $sample[$Matches[1]] = [double]$Matches[2] }
        }
        foreach ($name in $Required) {
            if (!$sample.ContainsKey($name)) { throw "Missing benchmark result $name." }
        }
        $samples += $sample
        if ($pass -eq 1 -and !$code -and !($Required | Where-Object { Test-Slower $_ $sample[$_] })) { break }
    }
    foreach ($name in $Required) {
        $metrics[$name] = Get-Median @($samples | ForEach-Object { $_[$name] })
    }
    Write-Host "$File completed in $($samples.Count) pass(es)."
}

$metrics = [ordered]@{}
Invoke-Workload atrium_search_benchmark @() @(
    'catalog_1000_ms', 'spotlight_results_layout_ms', 'clipboard_load_1000_ms', 'clipboard_filter_1000_ms',
    'clipboard_thumbnail_1080p_ms', 'icon_cache_600_ms', 'stage_occlusion_40_ms', 'stage_large_4k_ms', 'stage_card_4k_ms'
)
Invoke-Workload atrium_index_bench @('--check-synthetic') @(
    'index_build_ms', 'index_bytes_per_file', 'index_private_mib', 'index_kernel32_ms',
    'index_dll_ms', 'index_unicode_ms', 'index_path_ms', 'index_png_ms'
)
@{ version = 1; machine = $machine; metrics = $metrics; commit = $env:GITHUB_SHA } |
    ConvertTo-Json -Depth 3 | Set-Content (Join-Path $OutputDirectory 'benchmarks.json')
$failed = @()
$summary = @(
    '### Release benchmarks'
    "$machine. Matching main runs: $($previous.Count). Trends require three samples and are advisory."
    ''
    '| Workload | Current | Main median | Budget |'
    '| --- | ---: | ---: | ---: |'
    foreach ($name in $metrics.Keys) {
        $value = $metrics[$name]
        $limit = switch -Regex ($name) {
            '^catalog_1000_ms$' { 2 }
            '^index_(kernel32|dll|unicode|path|png)_ms$' { 75 }
            '^index_bytes_per_file$' { 56 }
        }
        $reference = if ($baseline[$name]) { [math]::Round($baseline[$name], 5) } else { '-' }
        if (Test-Slower $name $value) { $reference = "$reference (review slowdown)" }
        if ($limit -and $value -gt $limit) { $failed += $name }
        "| $name | $value | $reference | $limit |"
    }
    ''
)
$summary | Tee-Object -FilePath (Join-Path $OutputDirectory 'benchmarks.md')
if ($failed) { throw "Benchmark budgets exceeded: $($failed -join ', ')." }
