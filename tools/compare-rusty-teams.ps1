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

Add-Type -AssemblyName System.Drawing.Common
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class Watched {
    delegate bool EachWindow(IntPtr window, IntPtr parameter);
    [StructLayout(LayoutKind.Sequential)] public struct Rect { public int Left, Top, Right, Bottom; }
    [DllImport("user32")] static extern bool EnumWindows(EachWindow each, IntPtr parameter);
    [DllImport("user32")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint process);
    [DllImport("user32")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32")] static extern bool GetWindowRect(IntPtr window, out Rect rect);
    [DllImport("user32")] static extern bool PrintWindow(IntPtr window, IntPtr target, uint flags);
    [DllImport("user32")] static extern bool SetProcessDpiAwarenessContext(IntPtr value);

    public static void SeePixels() { SetProcessDpiAwarenessContext((IntPtr)(-4)); }

    // The window of the program, or zero.
    public static IntPtr Window(int process) {
        IntPtr found = IntPtr.Zero;
        EnumWindows((window, _) => {
            GetWindowThreadProcessId(window, out uint owner);
            if (owner == process && IsWindowVisible(window) && GetWindowRect(window, out Rect r) && r.Right - r.Left > 300) found = window;
            return found == IntPtr.Zero;
        }, IntPtr.Zero);
        return found;
    }

    [StructLayout(LayoutKind.Sequential)] struct Header { public int Size, Width, Height; public short Planes, Bits; public int Compression, Bytes, X, Y, Used, Important; }
    [DllImport("gdi32")] static extern IntPtr CreateCompatibleDC(IntPtr like);
    [DllImport("gdi32")] static extern IntPtr CreateDIBSection(IntPtr like, ref Header header, uint usage, out IntPtr pixels, IntPtr section, uint offset);
    [DllImport("gdi32")] static extern IntPtr SelectObject(IntPtr target, IntPtr what);
    [DllImport("gdi32")] static extern bool DeleteObject(IntPtr what);
    [DllImport("gdi32")] static extern bool DeleteDC(IntPtr target);

    // What the window shows, one number for a pixel.
    public sealed class Picture {
        public int Width, Height;
        public int[] Pixels;
        public Picture(IntPtr window) {
            GetWindowRect(window, out Rect r);
            Width = Math.Max(1, r.Right - r.Left); Height = Math.Max(1, r.Bottom - r.Top);
            Pixels = new int[Width * Height];
            var header = new Header { Size = 40, Width = Width, Height = -Height, Planes = 1, Bits = 32 };
            var target = CreateCompatibleDC(IntPtr.Zero);
            var bitmap = CreateDIBSection(target, ref header, 0, out IntPtr pixels, IntPtr.Zero, 0);
            var before = SelectObject(target, bitmap);
            PrintWindow(window, target, 2);
            Marshal.Copy(pixels, Pixels, 0, Pixels.Length);
            SelectObject(target, before); DeleteObject(bitmap); DeleteDC(target);
        }
        // Every eighth pixel in both directions.
        public int[] Points() {
            int wide = Width / 8, high = Height / 8;
            var points = new int[wide * high];
            for (int y = 0; y < high; y++) for (int x = 0; x < wide; x++) points[y * wide + x] = Pixels[y * 8 * Width + x * 8] & 0xffffff;
            return points;
        }
    }

    // Which part of what is not background in the finished picture is there already, 0 to 1.
    public static double Done(int[] now, int[] finished) {
        if (now.Length != finished.Length) return 0;
        var count = new Dictionary<int, int>();
        foreach (var point in finished) { count.TryGetValue(point, out int n); count[point] = n + 1; }
        int all = 0, same = 0;
        for (int i = 0; i < finished.Length; i++) {
            if (count[finished[i]] > finished.Length / 50) continue;
            all++;
            if (Near(now[i], finished[i])) same++;
        }
        return all == 0 ? 0 : (double)same / all;
    }
    static bool Near(int a, int b) {
        return Math.Abs((a & 255) - (b & 255)) < 16 && Math.Abs((a >> 8 & 255) - (b >> 8 & 255)) < 16 && Math.Abs((a >> 16 & 255) - (b >> 16 & 255)) < 16;
    }
}
'@
[Watched]::SeePixels()

# The program and everything it started.
function Get-Tree([int] $Root) {
    $all = Get-CimInstance Win32_Process -Property ProcessId, ParentProcessId
    $found = [Collections.Generic.List[int]]::new(); $found.Add($Root)
    for ($i = 0; $i -lt $found.Count; $i++) { foreach ($p in $all) { if ($p.ParentProcessId -eq $found[$i] -and -not $found.Contains([int]$p.ProcessId)) { $found.Add([int]$p.ProcessId) } } }
    Get-Process -Id $found -ErrorAction Ignore
}
function Save-Picture($Picture, [string] $Path) {
    $bitmap = [Drawing.Bitmap]::new($Picture.Width, $Picture.Height, [Drawing.Imaging.PixelFormat]::Format32bppRgb)
    $data = $bitmap.LockBits([Drawing.Rectangle]::new(0, 0, $bitmap.Width, $bitmap.Height), 'WriteOnly', $bitmap.PixelFormat)
    [Runtime.InteropServices.Marshal]::Copy($Picture.Pixels, 0, $data.Scan0, $Picture.Pixels.Length)
    $bitmap.UnlockBits($data)
    $bitmap.Save($Path)
    $bitmap.Dispose()
}
function Get-Sum($Processes, [scriptblock] $Of) { ($Processes | ForEach-Object $Of | Measure-Object -Sum).Sum }

function Measure-Start($App, [string] $Folder, [bool] $Last) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $process = Start-Process -FilePath $App.Path -ArgumentList $App.Arguments -WorkingDirectory $Folder -PassThru
    try {
        while (($window = [Watched]::Window($process.Id)) -eq [IntPtr]::Zero) {
            if ($process.HasExited -or $watch.ElapsedMilliseconds -gt 60000) { throw "$($App.Name) showed no window" }
            [Threading.Thread]::Sleep(1)
        }
        $shown = $watch.ElapsedMilliseconds
        $seen = [Collections.Generic.List[object]]::new()
        while ($watch.ElapsedMilliseconds -lt $shown + 3000) {
            # Its time counts when the picture is taken, not when it is asked for.
            $picture = [Watched+Picture]::new($window)
            $at = $watch.ElapsedMilliseconds
            $process.Refresh()
            $seen.Add([pscustomobject]@{ At = $at; Processor = $process.TotalProcessorTime.TotalMilliseconds; Points = $picture.Points() })
            [Threading.Thread]::Sleep(5)
        }
        $picture = [Watched+Picture]::new($window)
        $finished = $picture.Points()
        $size = "$($picture.Width)x$($picture.Height)"
        if ($Last -and $Out) { Save-Picture $picture (Join-Path $Out "$($App.Name).png") }
        $first = $seen | Where-Object { [Watched]::Done($_.Points, $finished) -ge 0.9 } | Select-Object -First 1
        if (-not $first) { throw "$($App.Name) never came to rest" }

        Start-Sleep -Seconds 7
        $tree = @(Get-Tree $process.Id)
        $before = Get-Sum $tree { $_.TotalProcessorTime.TotalMilliseconds }
        $clock = [Diagnostics.Stopwatch]::StartNew()
        Start-Sleep -Seconds $Idle
        $tree | ForEach-Object Refresh
        [pscustomobject]@{
            App = $App.Name
            Window = $shown
            Content = $first.At
            Processor = $first.Processor
            Private = (Get-Sum $tree { $_.PrivateMemorySize64 }) / 1MB
            Working = (Get-Sum $tree { $_.WorkingSet64 }) / 1MB
            Idle = ((Get-Sum $tree { $_.TotalProcessorTime.TotalMilliseconds }) - $before) / $clock.Elapsed.TotalSeconds
            Threads = Get-Sum $tree { $_.Threads.Count }
            Processes = $tree.Count
            Size = $size
        }
    } finally { if (-not $process.HasExited) { $process.Kill($true); $process.WaitForExit() } }
}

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
