# Union executable lines by source path and number. Header instantiations, native test programs
# and the two C# checks can all report the same line more than once.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$Base,
    [string]$HistoryDirectory
)
$ErrorActionPreference = 'Stop'
$files = @{}
$unit = @{}
$repo = (Resolve-Path "$PSScriptRoot/../..").Path.Replace('\', '/') + '/'
$paths = git -c core.quotepath=false ls-files -- native/core native/indexer settings/Atrium.Settings
if ($LASTEXITCODE) { throw 'Cannot list product files.' }
foreach ($path in $paths) {
    if ($path -match '\.(cpp|h|cs)$') { $files[$path] = @{} }
}

foreach ($report in 'native', 'SettingsChecks', 'LocalizationChecks') {
    [xml]$xml = Get-Content -LiteralPath (Join-Path $OutputDirectory "$report-coverage.xml") -Raw
    $modules = @($xml.SelectNodes('//package') | ForEach-Object { $_.GetAttribute('name') })
    $expected = if ($report -eq 'native') {
        'atrium_unit_tests', 'atrium_render_tests', 'desktop_agent_e2e_tests', 'sidebar_interaction_tests', 'atrium_index_tests'
    } else { $report }
    foreach ($name in $expected) {
        if ($name -notin $modules) { throw "Missing coverage for $name." }
    }
    $hasProductHits = $false
    foreach ($class in $xml.SelectNodes('//class')) {
        $path = $class.GetAttribute('filename').Replace('\', '/')
        if ($path.StartsWith($repo, [StringComparison]::OrdinalIgnoreCase)) { $path = $path.Substring($repo.Length) }
        if (!$files.ContainsKey($path)) { continue }
        $isUnit = $class.ParentNode.ParentNode.GetAttribute('name') -eq 'atrium_unit_tests'
        $lines = $files[$path]
        foreach ($line in $class.SelectNodes('lines/line')) {
            $n = [int]$line.number
            $hit = [int]$line.hits -gt 0
            $lines[$n] = $hit -or $lines[$n]
            if ($hit) { $hasProductHits = $true }
            if ($isUnit) { $unit["$path#$n"] = $hit -or $unit["$path#$n"] }
        }
    }
    if (!$hasProductHits) { throw "No tracked product lines hit in $report." }
}

# Only new executable lines belong in the denominator. Separately list changed sources with no data.
$changed = @{}
if ($Base -and $Base -notmatch '^0+$') {
    $ancestor = git merge-base $Base HEAD
    if ($LASTEXITCODE) { throw "No common base for $Base." }
    $diff = git -c core.quotepath=false diff -U0 --no-color --no-ext-diff $ancestor -- native/core native/indexer settings/Atrium.Settings
    if ($LASTEXITCODE) { throw "Cannot compare with $Base." }
    foreach ($line in $diff) {
        if ($line -match '^\+\+\+ b/(.+)$') { $path = $Matches[1] }
        elseif ($line -match '^@@ .* \+(\d+)(?:,(\d+))? @@' -and $files.ContainsKey($path)) {
            $start = [int]$Matches[1]
            $count = if ($Matches[2]) { [int]$Matches[2] } else { 1 }
            if (!$changed.ContainsKey($path)) { $changed[$path] = @{} }
            for ($i = $start; $i -lt $start + $count; $i++) { $changed[$path][$i] = $true }
        }
    }
}

function Format-Rate([int]$Hits, [int]$Total) {
    if (!$Total) { return 'n/a' }
    '{0:N2}% ({1}/{2})' -f (100.0 * $Hits / $Total), $Hits, $Total
}

$rows = foreach ($path in $files.Keys | Sort-Object) {
    $lines = $files[$path]
    $hits = @($lines.Values | Where-Object { $_ }).Count
    $delta = if ($changed.ContainsKey($path)) { $changed[$path] } else { @{} }
    $measured = @($delta.Keys | Where-Object { $lines.ContainsKey($_) })
    $missed = @($measured | Where-Object { !$lines[$_] } | Sort-Object)
    $module = if ($path -match '^(native/core/[^/]+|native/indexer|settings/Atrium.Settings)/') { $Matches[1] } else { 'native/core' }
    [pscustomobject]@{
        Path = $path; Module = $module; Hits = $hits; Lines = $lines.Count
        Coverage = Format-Rate $hits $lines.Count
        Changed = $measured.Count; ChangedHits = $measured.Count - $missed.Count
        MissedChanges = $missed -join ' '
        State = if (!$lines.Count) { 'unmeasured' } elseif (!$hits) { 'uncovered' } else { 'measured' }
    }
}
$rows | Export-Csv (Join-Path $OutputDirectory 'coverage-files.csv') -NoTypeInformation
$unitHits = @($unit.Values | Where-Object { $_ }).Count
$previous = $null
if ($HistoryDirectory -and (Test-Path $HistoryDirectory)) {
    $last = Get-ChildItem $HistoryDirectory -Recurse -Filter coverage.json |
        Sort-Object { $_.Directory.Name } -Descending | Select-Object -First 1
    if ($last) { $previous = Get-Content $last.FullName -Raw | ConvertFrom-Json }
}
function Get-Trend([string]$Name, [int]$Hits, [int]$Lines) {
    $old = $previous.$Name
    if (!$old.lines -or !$Lines) { return '-' }
    '{0:+0.00;-0.00;0.00} pp' -f (100 * ($Hits / $Lines - $old.hits / $old.lines))
}
$summary = @(
    "Native unit coverage (linked product lines): $(Format-Rate $unitHits $unit.Count)."
    ''
    '### Product coverage by module'
    'Only instrumented executable lines are counted. The CSV lists every tracked source, including those absent from coverage.'
    ''
    '| Module | Lines hit | vs main | Changed lines hit | Files without data |'
    '| --- | --- | --- | --- | --- |'
)
$totals = [ordered]@{}
foreach ($group in $rows | Group-Object Module | Sort-Object Name) {
    $sum = $group.Group | Measure-Object Hits, Lines, ChangedHits, Changed -Sum
    $missing = @($group.Group | Where-Object State -eq 'unmeasured').Count
    $trend = Get-Trend $group.Name $sum[0].Sum $sum[1].Sum
    $summary += "| $($group.Name) | $(Format-Rate $sum[0].Sum $sum[1].Sum) | $trend | $(Format-Rate $sum[2].Sum $sum[3].Sum) | $missing |"
    $totals[$group.Name] = @{ hits = $sum[0].Sum; lines = $sum[1].Sum; unmeasured = $missing }
}
foreach ($prefix in 'native/', 'settings/') {
    $sum = $rows | Where-Object { $_.Path.StartsWith($prefix) } | Measure-Object Hits, Lines, ChangedHits, Changed -Sum
    $totals[$prefix] = @{ hits = $sum[0].Sum; lines = $sum[1].Sum; changedHits = $sum[2].Sum; changed = $sum[3].Sum }
    $trend = Get-Trend $prefix $sum[0].Sum $sum[1].Sum
    $summary += "| **$prefix** | $(Format-Rate $sum[0].Sum $sum[1].Sum) | $trend | $(Format-Rate $sum[2].Sum $sum[3].Sum) | |"
}
$unknown = @($rows | Where-Object { $_.State -eq 'unmeasured' -and $changed.ContainsKey($_.Path) -and $changed[$_.Path].Count })
if ($unknown) { $summary += @('', "Changed sources without coverage data: $($unknown.Path -join ', ').") }
$summary | Tee-Object -FilePath (Join-Path $OutputDirectory 'coverage.md')
$totals | ConvertTo-Json -Depth 3 | Set-Content (Join-Path $OutputDirectory 'coverage.json')
# Preserve the original, like-for-like floor as the wider sample grows.
if ($unitHits -lt 10500 -or $unitHits -lt 0.58 * $unit.Count) {
    throw 'Native unit coverage fell below 58% or 10,500 covered lines.'
}
if ($totals['native/'].hits -lt 20000 -or $totals['settings/'].hits -lt 1400) {
    throw 'Combined coverage lost a substantial part of the native or managed checks.'
}
