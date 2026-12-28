<#
.SYNOPSIS
Measures the packaged Bloody Teams beside a release of Rusty Teams, both with --demo, and prints a Markdown table (docs/performance.md).

.DESCRIPTION
Both programs are only watched from outside, in the same way: how soon the window is there, how soon it shows its content, and what the
program and its child processes take of processor and memory. The programs start in turns, so other load on the computer hits both.
The windows open on the screen: leave the computer alone until the table is there.

No account and no data folder of the user is touched. Rusty Teams runs with an account name of its own, and its folder is deleted afterwards.

.EXAMPLE
gh release download v0.12.0 -R danieldaeschle/rusty-teams -p rusty-teams-0.12.0-windows-amd64.exe -D A:\somewhere
pwsh -File tools\compare-rusty-teams.ps1 -Rusty A:\somewhere\rusty-teams-0.12.0-windows-amd64.exe
#>
param(
    [Parameter(Mandatory)] [string] $Rusty,
    # The program in the folder that tools\package-windows.ps1 made.
    [string] $Bloody,
    # Starts of each program that count. One more before them reads the files from the disk.
    [int] $Starts = 10,
    # How long an open window is left alone to measure what it takes then.
    [int] $Idle = 30,
    # Where to put a picture of each program and the numbers of every start.
    [string] $Out
)

$ErrorActionPreference = 'Stop'
if (-not $Bloody) { $Bloody = Join-Path (Split-Path -Parent $PSScriptRoot) 'dist\windows\bloody-teams.exe' }
$Bloody = (Resolve-Path -LiteralPath $Bloody).Path
$Rusty = (Resolve-Path -LiteralPath $Rusty).Path
if ($Out) { New-Item -ItemType Directory -Force $Out | Out-Null; $Out = (Resolve-Path -LiteralPath $Out).Path }

. (Join-Path $PSScriptRoot 'watched.ps1')

# An account name of its own keeps its logs out of the folder of the user.
$account = "compare-$PID"
$apps = @(
    @{ Name = 'bloody-teams'; Path = $Bloody; Arguments = @('--demo') }
    @{ Name = 'rusty-teams'; Path = $Rusty; Arguments = @('--demo', '--account', $account) }
)
$folder = Join-Path ([IO.Path]::GetTempPath()) "compare-teams-$PID"
New-Item -ItemType Directory -Force $folder | Out-Null
$had = $env:BLOODY_TEAMS_HOME
$env:BLOODY_TEAMS_HOME = $folder
$runs = [Collections.Generic.List[object]]::new()
try {
    foreach ($run in 0..$Starts) {
        # The one that starts first changes each time.
        foreach ($app in $(if ($run % 2) { $apps[1], $apps[0] } else { $apps })) {
            $one = Measure-Start $app $folder ($run -eq $Starts)
            Write-Host ("{0,2} {1,-13} window {2} ms, content {3} ms, processor {4:F0} ms, private {5:F0} MB, working set {6:F0} MB, idle {7:F1} ms/s, {8} threads, {9} processes, {10}" -f $run, $one.App, $one.Window, $one.Content, $one.Processor, $one.Private, $one.Working, $one.Idle, $one.Threads, $one.Processes, $one.Size)
            if ($run) { $runs.Add($one) }
        }
    }
} finally {
    $env:BLOODY_TEAMS_HOME = $had
    Remove-Item -LiteralPath $folder -Recurse -Force -ErrorAction Ignore
    # Only folders with the name this script made up.
    Get-ChildItem -LiteralPath $env:LOCALAPPDATA, $env:APPDATA, ([IO.Path]::GetTempPath()) -Directory -Filter "*$account*" -ErrorAction Ignore | Remove-Item -Recurse -Force -ErrorAction Ignore
}
if ($Out) { $runs | Export-Csv (Join-Path $Out 'runs.csv') }

function Get-Cell([string] $App, [string] $What, [string] $Unit, [string] $Format = 'F0') {
    $values = @($runs | Where-Object App -EQ $App | ForEach-Object $What | Sort-Object)
    $middle = ($values[[Math]::Floor(($values.Count - 1) / 2)] + $values[[Math]::Floor($values.Count / 2)]) / 2
    $text = { param($n) $n.ToString($Format, [cultureinfo]::InvariantCulture) }
    "$(& $text $middle) $Unit ($(& $text $values[0]) to $(& $text $values[-1]))"
}
function Get-Size([string] $Path) { '{0} MB' -f [Math]::Round((Get-Item -LiteralPath $Path).Length / 1MB) }
$beside = '{0} MB' -f [Math]::Round((Get-ChildItem -LiteralPath (Split-Path -Parent $Bloody) -File | Where-Object Extension -In '.exe', '.dll' | Measure-Object Length -Sum).Sum / 1MB)

"| Middle of $Starts starts (lowest to highest) | Bloody Teams | Rusty Teams |"
'|---|---|---|'
"| Program with its libraries | $beside | $(Get-Size $Rusty) |"
foreach ($row in @(
        @('Start until the window is there', 'Window', 'ms'), @('Start until its content is there', 'Content', 'ms'), @('Processor time until then', 'Processor', 'ms'),
        @('Private memory, window open', 'Private', 'MB'), @('Working set, window open', 'Working', 'MB'), @('Processor time in a second, window open and untouched', 'Idle', 'ms', 'F1'),
        @('Threads', 'Threads', ''))) {
    $format = if ($row.Count -gt 3) { $row[3] } else { 'F0' }
    "| $($row[0]) | $((Get-Cell 'bloody-teams' $row[1] $row[2] $format) -replace '  ', ' ') | $((Get-Cell 'rusty-teams' $row[1] $row[2] $format) -replace '  ', ' ') |"
}
