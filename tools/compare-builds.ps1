#requires -Version 7
<#
.SYNOPSIS
Measures builds of Bloody Teams beside each other with --demo and prints a Markdown table: size, start, memory, threads.

.DESCRIPTION
The programs start in turns, so other load hits all of them, and the first start of each does not count. Only one of these scripts measures at a
time on this computer: a second one waits. The windows open on the screen. No account and no data folder of the user is touched.

.EXAMPLE
pwsh -File tools\compare-builds.ps1 -Programs A:\base\app.exe,A:\new\app.exe -Starts 10
#>
param(
    [Parameter(Mandatory)] [string[]] $Programs,
    [int] $Starts = 10,
    # Seconds the open window is left alone.
    [int] $Idle = 5,
    # Where to put a picture of each program and the numbers of every start.
    [string] $Out
)

$ErrorActionPreference = 'Stop'
# "pwsh -File" hands over a list as one text.
$Programs = @($Programs | ForEach-Object { $_ -split ',' } | ForEach-Object { (Resolve-Path -LiteralPath $_).Path })
if ($Out) { New-Item -ItemType Directory -Force $Out | Out-Null; $Out = (Resolve-Path -LiteralPath $Out).Path }
. (Join-Path $PSScriptRoot 'watched.ps1')

$apps = @(foreach ($program in $Programs) { @{ Name = Split-Path -Leaf (Split-Path -Parent $program); Path = $program; Arguments = @('--demo') } })
if (@($apps.Name | Sort-Object -Unique).Count -ne $apps.Count) { throw 'the folders of the programs need different names: they are the names in the table' }
$folder = Join-Path ([IO.Path]::GetTempPath()) "compare-builds-$PID"
New-Item -ItemType Directory -Force $folder | Out-Null
$had = $env:BLOODY_TEAMS_HOME
$env:BLOODY_TEAMS_HOME = $folder
$runs = [Collections.Generic.List[object]]::new()
$alone = [Threading.Mutex]::new($false, 'bloody-teams-measures')
$mine = $false
try {
    try { $mine = $alone.WaitOne() } catch [Threading.AbandonedMutexException] { $mine = $true }
    foreach ($run in 0..$Starts) {
        # Another one starts first each time.
        foreach ($i in 0..($apps.Count - 1)) {
            $app = $apps[($i + $run) % $apps.Count]
            # A window that something covers or moves gives no result: that start is made again, and said so.
            for ($try = 1; ; $try++) {
                try { $one = Measure-Start $app $folder ($run -eq $Starts); break } catch { if ($try -ge 3) { throw }; Write-Host "   again: $_" }
            }
            Write-Host ("{0,2} {1,-16} window {2} ms, content {3} ms, processor {4:F0} ms, private {5:F0} MB, working set {6:F0} MB, {7} threads" -f $run, $one.App, $one.Window, $one.Content, $one.Processor, $one.Private, $one.Working, $one.Threads)
            if ($run) { $runs.Add($one) }
        }
    }
} finally {
    if ($mine) { $alone.ReleaseMutex() }
    $env:BLOODY_TEAMS_HOME = $had
    Remove-Item -LiteralPath $folder -Recurse -Force -ErrorAction Ignore
}
if ($Out) { $runs | Export-Csv (Join-Path $Out 'runs.csv') }

function Get-Cell([string] $App, [string] $What) {
    $values = @($runs | Where-Object App -EQ $App | ForEach-Object $What | Sort-Object)
    $middle = ($values[[Math]::Floor(($values.Count - 1) / 2)] + $values[[Math]::Floor($values.Count / 2)]) / 2
    '{0:F0} ({1:F0} to {2:F0})' -f $middle, $values[0], $values[-1]
}
"| Middle of $Starts starts (lowest to highest) | $($apps.Name -join ' | ') |"
"|---|$('---|' * $apps.Count)"
"| Program, MB | $(@($apps | ForEach-Object { ((Get-Item -LiteralPath $_.Path).Length / 1MB).ToString('F1', [cultureinfo]::InvariantCulture) }) -join ' | ') |"
foreach ($row in @(
        @('Window, ms', 'Window'), @('Content, ms', 'Content'), @('Processor time until then, ms', 'Processor'), @('Private memory, MB', 'Private'),
        @('of it in allocations of 1 MB and more, MB', 'Large'), @('Working set, MB', 'Working'), @('Mapped, MB', 'Mapped'), @('Images, MB', 'Images'),
        @('Processor time in a second, untouched, ms', 'Idle'), @('Threads', 'Threads'))) {
    "| $($row[0]) | $(@($apps | ForEach-Object { Get-Cell $_.Name $row[1] }) -join ' | ') |"
}
