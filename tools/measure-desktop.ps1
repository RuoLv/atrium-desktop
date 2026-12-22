# Observe an existing Atrium process without starting, stopping or reconfiguring it.
# Run once at idle and again during the same interaction on a fixed display/GPU.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][int]$ProcessId,
    [ValidateRange(3, 86400)][int]$Samples = 30,
    [ValidateRange(1, 300)][int]$IntervalSeconds = 1,
    [string]$Scenario = 'idle',
    [string]$OutputPath = 'test-results/desktop.json'
)
$ErrorActionPreference = 'Stop'
$process = Get-Process -Id $ProcessId
if ($process.ProcessName -notin 'Atrium', 'Atrium.Settings', 'AtriumIndexer') { throw 'Choose an Atrium, Atrium.Settings or AtriumIndexer process.' }
$service = $process.ProcessName -eq 'AtriumIndexer'
if (!('AtriumMeasure.Gui' -as [type])) {
    Add-Type -Namespace AtriumMeasure -Name Gui -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("user32.dll")]
public static extern uint GetGuiResources(System.IntPtr process, uint flags);
'@
}
$filter = "Name LIKE 'pid[_]$ProcessId[_]%'"
function Get-ThreadCounters {
    # Raw counters use cumulative switches. Reading every thread each second
    # would disturb the idle workload and can take several seconds on a busy PC.
    $byId = @{}
    foreach ($thread in Get-CimInstance Win32_PerfRawData_PerfProc_Thread -Filter "IDProcess=$ProcessId" -ErrorAction SilentlyContinue) {
        $byId[$thread.IDThread] = $thread
    }
    $byId
}
function Get-ProcessSample {
    # Raw PerfProc counters also work for the SYSTEM service without elevation.
    $row = Get-CimInstance Win32_PerfRawData_PerfProc_Process -Filter "IDProcess=$ProcessId"
    if (!$row) { throw "Process $ProcessId exited during measurement." }
    $row
}
function Get-DisplayConfiguration {
    Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue |
        Select-Object Name, DriverVersion, CurrentHorizontalResolution, CurrentVerticalResolution, CurrentRefreshRate
}
function Get-ResourceMedians($Rows) {
    $values = [ordered]@{}
    foreach ($field in 'elapsedMs','privateBytes','workingSet','handles','threads','gdi','user','gpuDedicatedBytes','gpuSharedBytes','cpuMsPerSecond') {
        $sorted = @($Rows | ForEach-Object { if (![string]::IsNullOrEmpty($_.$field)) { [double]$_.$field } } | Sort-Object)
        $n = $sorted.Count
        $values[$field] = if ($n) { ($sorted[($n - 1) -shr 1] + $sorted[$n -shr 1]) / 2 }
    }
    [pscustomobject]$values
}
$before = Get-ThreadCounters
$display = @(Get-DisplayConfiguration)
$first = Get-ProcessSample
$previous = $first
$parent = Split-Path $OutputPath
if ($parent) { $null = New-Item -ItemType Directory -Force -Path $parent }
$started = Get-Date
$watch = [Diagnostics.Stopwatch]::StartNew()
$longRun = $Samples -gt 600
$csv = "$OutputPath.csv"
function Read-DesktopSamples {
    for ($i = 0; $i -lt $Samples; $i++) {
        $delay = ($i + 1) * $IntervalSeconds * 1000L - $watch.ElapsedMilliseconds
        if ($delay -gt 0) { Start-Sleep -Milliseconds $delay }
        $row = Get-ProcessSample
        if ($row.ElapsedTime -ne $first.ElapsedTime) { throw "Process $ProcessId restarted during measurement." }
        if ($watch.ElapsedMilliseconds -gt ($i + 1) * $IntervalSeconds * 1000L + 60000) {
            throw 'Sampling interrupted for over a minute. Start a new run after resuming the test desktop.'
        }
        $elapsed = $row.Timestamp_Sys100NS - $previous.Timestamp_Sys100NS
        if (!$service) {
            $engines = Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUEngine -Filter $filter -ErrorAction SilentlyContinue
            $memory = Get-CimInstance Win32_PerfFormattedData_GPUPerformanceCounters_GPUProcessMemory -Filter $filter -ErrorAction SilentlyContinue
        }
        [pscustomobject]@{
            elapsedMs = $watch.ElapsedMilliseconds
            cpuMsPerSecond = if ($elapsed -gt 0) { [math]::Round(1000.0 * ($row.PercentProcessorTime - $previous.PercentProcessorTime) / $elapsed, 2) }
            writeBytes = $row.IOWriteBytesPersec - $first.IOWriteBytesPersec
            threads = $row.ThreadCount
            privateBytes = $row.PrivateBytes
            workingSet = $row.WorkingSet
            handles = $row.HandleCount
            gdi = if (!$service) { [AtriumMeasure.Gui]::GetGuiResources($process.Handle, 0) }
            user = if (!$service) { [AtriumMeasure.Gui]::GetGuiResources($process.Handle, 1) }
            busiestGpuEnginePercent = if ($engines) { ($engines | Measure-Object UtilizationPercentage -Maximum).Maximum }
            gpuDedicatedBytes = if ($memory) { ($memory | Measure-Object DedicatedUsage -Sum).Sum }
            gpuSharedBytes = if ($memory) { ($memory | Measure-Object SharedUsage -Sum).Sum }
        }
        $previous = $row
    }
}
$data = if ($longRun) { Read-DesktopSamples | Export-Csv -LiteralPath $csv -NoTypeInformation } else { Read-DesktopSamples }
$watch.Stop()
$last = Get-ProcessSample
if ($last.ElapsedTime -ne $first.ElapsedTime) { throw "Process $ProcessId restarted during measurement." }
$cpu = ($last.PercentProcessorTime - $first.PercentProcessorTime) / 10000.0
# Keep only the two endpoint windows in memory for an overnight recording.
$window = [int][math]::Min([math]::Floor($Samples / 2), [math]::Ceiling(30 / $IntervalSeconds))
$ends = if ($longRun) { Import-Csv -LiteralPath $csv | Select-Object -First $window -Last $window } else { $data }
$startMedian = Get-ResourceMedians ($ends | Select-Object -First $window)
$endMedian = Get-ResourceMedians ($ends | Select-Object -Last $window)
$sameDisplay = ($display | ConvertTo-Json -Compress) -eq (Get-DisplayConfiguration | ConvertTo-Json -Compress)
$span = $endMedian.elapsedMs - $startMedian.elapsedMs
$perHour = [ordered]@{}
if ($sameDisplay -and $span -ge 600000) {
    foreach ($field in 'privateBytes','workingSet','handles','threads','gdi','user','gpuDedicatedBytes','gpuSharedBytes') {
        if ($null -ne $startMedian.$field -and $null -ne $endMedian.$field) {
            $perHour[$field] = [math]::Round(($endMedian.$field - $startMedian.$field) * 3600000 / $span, 2)
        }
    }
}
$rates = foreach ($thread in (Get-ThreadCounters).Values) {
    $start = $before[$thread.IDThread]
    if ($start -and $thread.Timestamp_Sys100NS -gt $start.Timestamp_Sys100NS -and $thread.ContextSwitchesPersec -ge $start.ContextSwitchesPersec) {
        1e7 * ($thread.ContextSwitchesPersec - $start.ContextSwitchesPersec) / ($thread.Timestamp_Sys100NS - $start.Timestamp_Sys100NS)
    }
}
$result = [ordered]@{
    process = $process.ProcessName
    processId = $ProcessId
    processStartTicks = $first.ElapsedTime
    started = $started.ToString('o')
    scenario = $Scenario
    sampleCount = $Samples
    intervalSeconds = $IntervalSeconds
    median = if (!$longRun) { Get-ResourceMedians $data }
    firstMedian = $startMedian
    lastMedian = $endMedian
    changePerHour = $perHour
    writeBytes = $last.IOWriteBytesPersec - $first.IOWriteBytesPersec
    os = [Environment]::OSVersion.Version.ToString()
    gpu = $display
    sameDisplayAtEnd = $sameDisplay
    cpuMsPerSecond = [math]::Round($cpu / $watch.Elapsed.TotalSeconds, 2)
    persistentThreadSwitchesPerSecond = if ($null -ne $rates) { [math]::Round(($rates | Measure-Object -Sum).Sum, 2) }
    samples = $data
    sampleFile = if ($longRun) { Split-Path $csv -Leaf }
}
$result | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $OutputPath
Write-Host "$Samples samples, $($result.cpuMsPerSecond) CPU ms/s. Saved $OutputPath."
