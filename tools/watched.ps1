# How the scripts that measure the open app watch a program from outside. For compare-rusty-teams.ps1 and compare-builds.ps1, which load it with a dot.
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

    [StructLayout(LayoutKind.Sequential)] struct Region { public IntPtr Base, Allocation; public uint AllocationProtect; public ushort Partition; public IntPtr Size; public uint State, Protect, Type; }
    [DllImport("kernel32")] static extern IntPtr VirtualQueryEx(IntPtr process, IntPtr address, out Region region, IntPtr length);

    // Committed bytes of a process: private, mapped, images, and the private ones that lie in allocations of 1 MB and more.
    public static long[] Committed(IntPtr process) {
        var sum = new long[4];
        var allocations = new Dictionary<IntPtr, long>();
        long at = 0;
        while (VirtualQueryEx(process, (IntPtr)at, out Region r, (IntPtr)Marshal.SizeOf<Region>()) != IntPtr.Zero) {
            long size = (long)r.Size;
            if (r.State == 0x1000) {
                if (r.Type == 0x20000) { sum[0] += size; allocations.TryGetValue(r.Allocation, out long n); allocations[r.Allocation] = n + size; }
                else if (r.Type == 0x40000) sum[1] += size;
                else if (r.Type == 0x1000000) sum[2] += size;
            }
            long next = (long)r.Base + size;
            if (next <= at) break;
            at = next;
        }
        foreach (var size in allocations.Values) if (size >= 1 << 20) sum[3] += size;
        return sum;
    }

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
    # Not through the shell: that opens a console window for a plain build, which takes 75 ms that the package, a program with windows, never needs.
    $how = [Diagnostics.ProcessStartInfo]::new($App.Path)
    $how.UseShellExecute = $false
    $how.WorkingDirectory = $Folder
    foreach ($argument in $App.Arguments) { $how.ArgumentList.Add($argument) }
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $process = [Diagnostics.Process]::Start($how)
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
        $committed = [Watched]::Committed($process.Handle)
        [pscustomobject]@{
            App = $App.Name
            Window = $shown
            Content = $first.At
            Processor = $first.Processor
            Private = (Get-Sum $tree { $_.PrivateMemorySize64 }) / 1MB
            Working = (Get-Sum $tree { $_.WorkingSet64 }) / 1MB
            Idle = ((Get-Sum $tree { $_.TotalProcessorTime.TotalMilliseconds }) - $before) / $clock.Elapsed.TotalSeconds
            Mapped = $committed[1] / 1MB
            Images = $committed[2] / 1MB
            Large = $committed[3] / 1MB
            Threads = Get-Sum $tree { $_.Threads.Count }
            Processes = $tree.Count
            Size = $size
        }
    } finally { if (-not $process.HasExited) { $process.Kill($true); $process.WaitForExit() } }
}
