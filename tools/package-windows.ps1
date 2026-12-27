#requires -Version 7
<#
.SYNOPSIS
Builds a release of the app and lays it out as a folder that can be copied to another computer.

.DESCRIPTION
The folder holds the program with icon and version, the libraries it loads from beside itself, and the licences of
everything in it. Then the script starts the program once with --demo from an empty folder, waits for a picture of its window, and fails
when none comes. It starts it a few times more and writes into package-info.txt how large the program is, how soon its window is there
and how much memory it takes. When that is clearly more than in the folder it replaces, it says so.

It makes no installer, signs nothing and uploads nothing. It never downloads: what is missing on this computer is named, with the
way to get it.

.EXAMPLE
pwsh -NoProfile -ExecutionPolicy Bypass -File tools\package-windows.ps1
#>
param(
    # The folder to make. One that this script made before is replaced; any other must be empty.
    [string] $Out,
    # onnxruntime.dll in version 1.24.3 for x64. Without it the one of the NuGet cache is taken, and without that none: Windows' own then serves.
    [string] $OnnxRuntime,
    # Take this program instead of building one.
    [string] $Program,
    # Leave the libwebrtc library out: the app starts, and calls say that it is missing.
    [switch] $WithoutCalls,
    # Build once and without a profile: minutes faster, but the program is 5 MB larger.
    [switch] $WithoutProfile,
    [switch] $SkipCheck,
    # How often the program is started to measure it.
    [int] $Starts = 5
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$name = 'bloody-teams'
$title = 'Bloody Teams'
$marker = 'package-info.txt'
$onnxPackage = 'microsoft.ml.onnxruntime\1.24.3'
$onnxSha256 = '6CD66092DBC72D681ED2C240C08AC6ADC9A5DC86D6FE96FD46C47D1F8ED57C70'

function Step([string] $Text) { Write-Host "== $Text" }
function Get-Sha256([string] $Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash }

# Builds the app and the scripted Teams with counters, uses both, and gives the file that says what runs often. With it the compiler makes that code
# fast and all other code small. Nothing leaves this computer, and the demo opens its windows for a minute.
function New-Profile([string] $Folder) {
    $merge = @((Join-Path $env:ProgramFiles 'LLVM\bin\llvm-profdata.exe')) + @(Get-Command llvm-profdata -ErrorAction Ignore | ForEach-Object Source) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
    if (-not $merge) { throw 'llvm-profdata.exe is missing: install LLVM, or pass -WithoutProfile' }
    $counts = Join-Path $Folder 'counts'
    $trialHome = Join-Path $Folder 'home'
    New-Item -ItemType Directory -Force $counts, $trialHome | Out-Null
    foreach ($entry in 'app', 'bench') {
        & blood build "teams.$entry.main" --opt s --pgo "generate=$counts" -o (Join-Path $Folder "$entry.exe") | Out-Host
        if ($LASTEXITCODE) { throw 'the build for the profile failed' }
    }
    $before = @{}
    foreach ($name in 'BLOODY_TEAMS_HOME', 'BLOOD_UI_NO_VSYNC', 'TEAMS_DEMO_MEASURE') { $before[$name] = [Environment]::GetEnvironmentVariable($name) }
    function Invoke-Training([string] $Entry, [string[]] $Arguments) {
        $process = Start-Process -FilePath (Join-Path $Folder "$Entry.exe") -ArgumentList $Arguments -WorkingDirectory $Folder -PassThru -RedirectStandardOutput (Join-Path $Folder 'out.txt') -RedirectStandardError (Join-Path $Folder 'err.txt')
        if (-not $process.WaitForExit(600000)) { $process.Kill($true); throw 'the training did not end within ten minutes' }
        if ($process.ExitCode -ne 0) { throw "the training ended with $($process.ExitCode)" }
    }
    try {
        $env:BLOODY_TEAMS_HOME = $trialHome
        Invoke-Training 'app' @('--demo', '--shot', "`"$(Join-Path $Folder 'demo.png')`"")
        Invoke-Training 'bench' @('--pace', '0', '--runs', '1')
        $env:BLOOD_UI_NO_VSYNC = '1'
        $env:TEAMS_DEMO_MEASURE = Join-Path $Folder 'turns.txt'
        Invoke-Training 'app' @('--demo')
    } finally { foreach ($name in $before.Keys) { [Environment]::SetEnvironmentVariable($name, $before[$name]) } }
    $file = Join-Path $Folder 'app.profdata'
    & $merge merge -o $file (Get-ChildItem -LiteralPath $counts -Filter '*.profraw').FullName | Out-Host
    if ($LASTEXITCODE) { throw 'the profile could not be put together' }
    $file
}

if (-not $Out) { $Out = Join-Path $repo 'dist\windows' }
$Out = [IO.Path]::GetFullPath($Out, (Get-Location).Path)
if (Test-Path -LiteralPath $Out) {
    $inside = @(Get-ChildItem -LiteralPath $Out -Force)
    if ($inside.Count -and -not (Test-Path -LiteralPath (Join-Path $Out $marker))) { throw "$Out is not empty and was not made by this script" }
}

# Built beside the old folder, which stays until the new one works.
$work = "$Out.new"
if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
New-Item -ItemType Directory -Force $work | Out-Null

Step 'version'
$versions = Get-Content -Raw (Join-Path $repo 'teams\base\version.blood')
if ($versions -notmatch 'PACKAGE_VERSION: str = "(\d+\.\d+\.\d+)"') { throw 'no version in teams\base\version.blood' }
$number = $Matches[1]
$commit = (& git -C $repo rev-parse --short HEAD).Trim()
$changed = @(& git -C $repo status --porcelain -- teams vendor).Count
$version = "$number+$commit" + $(if ($changed) { '.changed' })
Write-Host "   $version"

Step 'program'
$exe = Join-Path $work "$name.exe"
if ($Program) { Copy-Item -LiteralPath $Program $exe } else {
    # The same limit as in toolslood-slot.sh.
    if (-not $env:BLOOD_CACHE_MAX_GB) { $env:BLOOD_CACHE_MAX_GB = '20' }
    $how = @('--release')
    $training = $null
    Push-Location $repo
    try {
        if (-not $WithoutProfile) {
            $training = Join-Path ([IO.Path]::GetTempPath()) "bloody-teams-training-$([guid]::NewGuid().ToString('N'))"
            $how = @('--opt', 's', '--pgo', "use=$(New-Profile $training)")
        }
        & blood build teams.app.main @how -o $exe
        if ($LASTEXITCODE) { throw 'the build failed' }
    } finally {
        Pop-Location
        if ($training) { Remove-Item -LiteralPath $training -Recurse -Force -ErrorAction Ignore }
    }
}

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;

public static class PackageResources {
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr BeginUpdateResourceW(string file, bool delete);
    [DllImport("kernel32", SetLastError = true)] static extern bool UpdateResourceW(IntPtr update, IntPtr type, IntPtr name, ushort language, byte[] data, uint size);
    [DllImport("kernel32", SetLastError = true)] static extern bool EndUpdateResourceW(IntPtr update, bool discard);

    // Copies the entries of a compiled .res file into a program. Every type and name in it is a number.
    public static int Add(string program, string compiled) {
        var bytes = File.ReadAllBytes(compiled);
        var update = BeginUpdateResourceW(program, false);
        if (update == IntPtr.Zero) throw new System.ComponentModel.Win32Exception();
        int at = 0, count = 0;
        while (at + 32 <= bytes.Length) {
            int size = BitConverter.ToInt32(bytes, at), head = BitConverter.ToInt32(bytes, at + 4);
            if (size > 0) {
                if (BitConverter.ToUInt16(bytes, at + 8) != 0xffff || BitConverter.ToUInt16(bytes, at + 12) != 0xffff) throw new InvalidDataException("a resource with a text as its name");
                var data = new byte[size];
                Array.Copy(bytes, at + head, data, 0, size);
                if (!UpdateResourceW(update, (IntPtr)BitConverter.ToUInt16(bytes, at + 10), (IntPtr)BitConverter.ToUInt16(bytes, at + 14), BitConverter.ToUInt16(bytes, at + head - 10), data, (uint)size)) throw new System.ComponentModel.Win32Exception();
                count++;
            }
            at = (at + head + size + 3) & ~3;
        }
        if (!EndUpdateResourceW(update, false)) throw new System.ComponentModel.Win32Exception();
        return count;
    }

    delegate bool EachWindow(IntPtr window, IntPtr parameter);
    [StructLayout(LayoutKind.Sequential)] struct Rect { public int Left, Top, Right, Bottom; }
    [DllImport("user32")] static extern bool EnumWindows(EachWindow each, IntPtr parameter);
    [DllImport("user32")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint process);
    [DllImport("user32")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32")] static extern bool GetWindowRect(IntPtr window, out Rect rect);

    // Whether the process shows a window that is no tip and no icon.
    public static bool ShowsWindow(int process) {
        bool found = false;
        EnumWindows((window, _) => {
            GetWindowThreadProcessId(window, out uint owner);
            if (owner == process && IsWindowVisible(window) && GetWindowRect(window, out Rect r) && r.Right - r.Left > 300) found = true;
            return !found;
        }, IntPtr.Zero);
        return found;
    }

    // Blood links every program for the console, so a console window would open beside the app. 2 is a program with windows.
    public static void UseWindows(string program) {
        using var file = new FileStream(program, FileMode.Open, FileAccess.ReadWrite);
        var reader = new BinaryReader(file);
        file.Position = 0x3c;
        int header = reader.ReadInt32();
        file.Position = header;
        if (reader.ReadUInt32() != 0x4550) throw new InvalidDataException("no PE program");
        file.Position = header + 24 + 68;
        ushort now = reader.ReadUInt16();
        if (now != 2 && now != 3) throw new InvalidDataException("unknown subsystem " + now);
        file.Position = header + 24 + 68;
        file.WriteByte(2);
        file.WriteByte(0);
    }
}
'@

Step 'icon and version'
$rc = @((Join-Path $env:ProgramFiles 'LLVM\bin\llvm-rc.exe')) + @(Get-Command llvm-rc, rc -ErrorAction Ignore | ForEach-Object Source) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (-not $rc) { throw 'llvm-rc.exe is missing: install LLVM, or put rc.exe of the Windows SDK on PATH' }
$icon = (Join-Path $repo 'teams\ui_kit\native\icon\bloody-teams.ico').Replace('\', '\\')
$numbers = $number.Replace('.', ',') + ',0'
$source = Join-Path $work 'app.rc'
Set-Content -LiteralPath $source -Encoding ascii -Value @"
1 ICON "$icon"
1 VERSIONINFO
FILEVERSION $numbers
PRODUCTVERSION $numbers
{
  BLOCK "StringFileInfo"
  {
    BLOCK "040904B0"
    {
      VALUE "ProductName", "$title"
      VALUE "FileDescription", "$title"
      VALUE "InternalName", "$name"
      VALUE "OriginalFilename", "$name.exe"
      VALUE "FileVersion", "$version"
      VALUE "ProductVersion", "$version"
    }
  }
  BLOCK "VarFileInfo"
  {
    VALUE "Translation", 0x0409, 0x04B0
  }
}
"@
$compiled = Join-Path $work 'app.res'
& $rc /FO $compiled $source
if ($LASTEXITCODE) { throw 'the icon and the version did not compile' }
[PackageResources]::UseWindows($exe)
$added = [PackageResources]::Add($exe, $compiled)
Remove-Item -LiteralPath $source, $compiled
$shown = (Get-Item -LiteralPath $exe).VersionInfo
if ($shown.ProductName -ne $title -or $shown.ProductVersion -ne $version) { throw "the program says $($shown.ProductName) $($shown.ProductVersion)" }
Write-Host "   $added resources"

Step 'WebView2Loader.dll'
& (Join-Path $PSScriptRoot 'place-webview2-loader.ps1') -Program $work
if ($LASTEXITCODE) { throw 'WebView2Loader.dll is missing' }

if (-not $WithoutCalls) {
    Step 'rt_media_webrtc.dll'
    $built = Join-Path $repo 'teams\media\native\out'
    $webrtc = Join-Path $built 'rt_media_webrtc.dll'
    if (-not (Test-Path -LiteralPath $webrtc)) {
        # Only from an archive that is here already: the build script would download it.
        $cache = if ($env:RT_MEDIA_CACHE) { $env:RT_MEDIA_CACHE } else { Join-Path $env:LOCALAPPDATA 'bloody-teams-build' }
        if (-not (Get-ChildItem -Path (Join-Path $cache '*\win-x64-release\.livekit-webrtc-sha256') -Force -ErrorAction Ignore)) {
            throw 'rt_media_webrtc.dll is missing: run teams\media\native\webrtc\build.ps1, which downloads libwebrtc, or pass -WithoutCalls'
        }
        & (Join-Path $repo 'teams\media\native\webrtc\build.ps1')
    }
    Copy-Item -LiteralPath $webrtc $work
}

Step 'onnxruntime.dll'
$onnxNotices = $null
if (-not $OnnxRuntime) {
    $nuget = if ($env:NUGET_PACKAGES) { $env:NUGET_PACKAGES } else { Join-Path $env:USERPROFILE '.nuget\packages' }
    $found = Join-Path $nuget "$onnxPackage\runtimes\win-x64\native\onnxruntime.dll"
    if (Test-Path -LiteralPath $found) { $OnnxRuntime = $found }
}
if ($OnnxRuntime) {
    $target = Join-Path $work 'onnxruntime.dll'
    Copy-Item -LiteralPath $OnnxRuntime $target
    if ((Get-Sha256 $target) -ne $onnxSha256) { throw "$OnnxRuntime is not version 1.24.3 of Microsoft for x64" }
} else { Write-Host '   not on this computer (NuGet package Microsoft.ML.OnnxRuntime 1.24.3): the app uses the one of Windows' }

Step 'Visual C++ runtime'
# Blood links the runtime of Visual C++ as DLLs, which a fresh Windows does not have. Microsoft allows to ship these files beside a program.
$needed = @('vcruntime140.dll') + $(if ($OnnxRuntime) { 'vcruntime140_1.dll', 'msvcp140.dll', 'msvcp140_1.dll' })
$redist = Get-ChildItem -Path "$env:ProgramFiles\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT", "${env:ProgramFiles(x86)}\Microsoft Visual Studio\*\*\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -Directory -ErrorAction Ignore |
    Sort-Object { [version](Get-Item -LiteralPath (Join-Path $_.FullName 'vcruntime140.dll')).VersionInfo.FileVersionRaw } | Select-Object -Last 1
if (-not $redist) { throw 'the redistributable files of Visual C++ are missing: they come with the MSVC build tools of Visual Studio' }
foreach ($file in $needed) {
    $target = Join-Path $work $file
    Copy-Item -LiteralPath (Join-Path $redist.FullName $file) $target
    $signed = Get-AuthenticodeSignature -LiteralPath $target
    if ($signed.Status -ne 'Valid' -or $signed.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') { throw "$file is not signed by Microsoft" }
}
Write-Host "   $($redist.FullName)"

Step 'licences'
$licences = Join-Path $work 'licences'
New-Item -ItemType Directory $licences | Out-Null
$texts = 'licenses'
# What is in the folder, its licence, and the files with the notices.
$parts = [Collections.Generic.List[object]]::new()
function Add-Part([string] $What, [string] $Licence, [string[]] $Files) { $parts.Add([pscustomobject]@{ What = $What; Licence = $Licence; Files = $Files }) }
Add-Part 'Bloody Teams' 'see the file' @('LICENSE')
Add-Part 'Blood: its standard library, its runtime and the changed copy of its toolkit' 'see the files' @('vendor\LICENSE', 'vendor\THIRD-PARTY-NOTICES.md', 'vendor\UNICODE-LICENSE.txt')
Add-Part 'spellbook, ported to Blood in teams.spellcheck (source: teams/spellcheck of this repository)' 'MPL-2.0' @('teams\spellcheck\LICENSE')
Add-Part 'curve25519 of ring and BoringSSL' 'Apache-2.0, ISC and others' @('teams\base\native\ring\LICENSE', 'teams\base\native\ring\LICENSE-BoringSSL', 'teams\base\native\ring\LICENSE-other-bits', 'teams\base\native\ring\third_party\fiat\LICENSE')
Add-Part 'Google Sans Flex (font)' 'OFL-1.1' @('teams\ui_kit\assets\fonts\OFL.txt')
Add-Part 'Noto Color Emoji (font)' 'OFL-1.1' @('teams\ui_kit\assets\fonts\NotoColorEmoji.txt', 'teams\ui_kit\assets\fonts\NotoColorEmoji-OFL.txt')
Add-Part 'Material Symbols (icons)' 'Apache-2.0' @('teams\ui_kit\assets\symbols\LICENSE-MATERIAL-SYMBOLS')
Add-Part 'Emojibase (emoji data)' 'MIT' @('teams\ui_kit\assets\emoji\LICENSE-emojibase')
Add-Part 'Fluent Emoji (emoji pictures)' 'MIT' @('teams\ui_kit\assets\fluent-emoji\LICENSE')
Add-Part 'PP-HumanSeg (model)' 'Apache-2.0' @('teams\media\native\models\PP_HUMANSEG_LICENSE.md', "$texts\Apache-2.0.txt")
Add-Part 'MediaPipe Selfie Segmentation (model)' 'Apache-2.0' @('teams\media\native\models\SELFIE_SEGMENTATION_LICENSE.md', "$texts\Apache-2.0.txt")
Add-Part 'DeepFilterNet (model and code)' 'MIT or Apache-2.0' @('teams\media\native\models\deep_filter\LICENSE-MIT', 'teams\media\native\models\deep_filter\LICENSE-APACHE')
Add-Part 'SQLite' 'public domain' @()
if (-not $WithoutCalls) {
    Add-Part 'rt_media_webrtc.dll: libwebrtc and the libraries in it' 'BSD-3-Clause and others' @('teams\media\native\out\rt_media_webrtc.LICENSE.md', "$texts\libwebrtc.md")
    Add-Part 'rt_media_webrtc.dll: webrtc-sys' 'Apache-2.0' @('teams\media\native\webrtc\webrtc-sys\NOTICE.md', "$texts\Apache-2.0.txt")
}
$table = [Collections.Generic.List[string]]::new()
foreach ($part in $parts) {
    $given = foreach ($file in $part.Files) {
        $from = Join-Path $repo $file
        if (-not (Test-Path -LiteralPath $from -PathType Leaf)) { throw "the licence $file is missing" }
        $as = $file.Replace('\', '_')
        Copy-Item -LiteralPath $from (Join-Path $licences $as) -Force
        $as
    }
    $table.Add("$($part.What)`n    $($part.Licence)`n" + (@($given) | ForEach-Object { "    $_`n" }))
}
if ($OnnxRuntime) {
    $folder = Split-Path -Parent $OnnxRuntime
    $notices = Join-Path $folder '..\..\..\ThirdPartyNotices.txt'
    $licence = Join-Path $folder '..\..\..\LICENSE'
    if ((Test-Path -LiteralPath $licence) -and (Test-Path -LiteralPath $notices)) {
        Copy-Item -LiteralPath $licence (Join-Path $licences 'onnxruntime_LICENSE.txt')
        Copy-Item -LiteralPath $notices (Join-Path $licences 'onnxruntime_ThirdPartyNotices.txt')
        $table.Add("onnxruntime.dll: ONNX Runtime and the libraries in it`n    MIT and others`n    onnxruntime_LICENSE.txt`n    onnxruntime_ThirdPartyNotices.txt`n")
    } else {
        Copy-Item -LiteralPath (Join-Path $repo "$texts\onnxruntime.txt") $licences
        $table.Add("onnxruntime.dll: ONNX Runtime and the libraries in it`n    MIT and others`n    onnxruntime.txt`n")
    }
}
# Its licence text does not lie beside the file, so its place is named.
$table.Add("WebView2Loader.dll: Microsoft Edge WebView2 SDK 1.0.3800.47, copyright Microsoft Corporation`n    LICENSE.txt of the NuGet package Microsoft.Web.WebView2, https://www.nuget.org/packages/Microsoft.Web.WebView2/1.0.3800.47/License`n")
$table.Add("$($needed -join ', '): runtime of Visual C++, copyright Microsoft Corporation`n    distributable code of Visual Studio, https://visualstudio.microsoft.com/license-terms/`n")
Set-Content -LiteralPath (Join-Path $licences 'README.txt') -Encoding utf8 -Value ("What is in this folder and its licences.`n`n" + ($table -join "`n"))

$files = Get-ChildItem -LiteralPath $work -File | Sort-Object Name | ForEach-Object { '{0}  {1}  {2:N1} MB' -f (Get-Sha256 $_.FullName), $_.Name, ($_.Length / 1MB) }
Set-Content -LiteralPath (Join-Path $work $marker) -Encoding utf8 -Value (@("$title $version", 'Not signed.', '') + $files)

if (-not $SkipCheck) {
    Step 'start with --demo'
    $empty = Join-Path ([IO.Path]::GetTempPath()) "bloody-teams-check-$PID"
    New-Item -ItemType Directory -Force $empty | Out-Null
    try {
        $picture = Join-Path $empty 'demo.png'
        $process = Start-Process -FilePath $exe -ArgumentList '--demo', '--shot', "`"$picture`"" -WorkingDirectory $empty -PassThru
        if (-not $process.WaitForExit(60000)) { $process.Kill($true); throw 'the program did not end within a minute' }
        if ($process.ExitCode -ne 0) { throw "the program ended with $($process.ExitCode)" }
        if (-not (Test-Path -LiteralPath $picture) -or (Get-Item -LiteralPath $picture).Length -lt 20KB) { throw 'the program showed no window' }
        $left = @(Get-ChildItem -LiteralPath $empty -Force | Where-Object Name -NE 'demo.png')
        if ($left) { throw "the demo left $($left.Name -join ', ') behind" }
        Copy-Item -LiteralPath $picture "$Out.png" -Force
        Write-Host "   $Out.png"
    } finally { Remove-Item -LiteralPath $empty -Recurse -Force -ErrorAction Ignore }
}

# How the program of $Folder measured, from its package-info.txt. Nothing for a folder without the numbers.
function Get-Measured([string] $Folder) {
    $file = Join-Path $Folder $marker
    if (-not (Test-Path -LiteralPath $file)) { return @{} }
    $found = @{}
    foreach ($line in Get-Content -LiteralPath $file) { if ($line -match '^(program size|window after|processor time|private memory|libraries loaded): (\d+(?:\.\d+)?)') { $found[$Matches[1]] = [double]::Parse($Matches[2], [cultureinfo]::InvariantCulture) } }
    $found
}

if (-not $SkipCheck -and $Starts -gt 0) {
    Step 'start time and memory'
    $empty = Join-Path ([IO.Path]::GetTempPath()) "bloody-teams-times-$PID"
    New-Item -ItemType Directory -Force $empty | Out-Null
    $runs = [Collections.Generic.List[object]]::new()
    try {
        # The first start reads the files from the disk and is not counted.
        foreach ($run in 0..$Starts) {
            $watch = [Diagnostics.Stopwatch]::StartNew()
            $process = Start-Process -FilePath $exe -ArgumentList '--demo' -WorkingDirectory $empty -PassThru
            try {
                while (-not [PackageResources]::ShowsWindow($process.Id)) {
                    if ($process.HasExited -or $watch.ElapsedMilliseconds -gt 60000) { throw 'the program showed no window' }
                    [Threading.Thread]::Sleep(2)
                }
                $window = $watch.ElapsedMilliseconds
                $process.Refresh()
                $processor = $process.TotalProcessorTime.TotalMilliseconds
                Start-Sleep -Seconds 5
                $process.Refresh()
                if ($run) { $runs.Add([pscustomobject]@{ Window = $window; Processor = $processor; Memory = $process.PrivateMemorySize64 / 1MB; Libraries = $process.Modules.Count }) }
            } finally { if (-not $process.HasExited) { $process.Kill($true); $process.WaitForExit() } }
        }
    } finally { Remove-Item -LiteralPath $empty -Recurse -Force -ErrorAction Ignore }
    function Get-Middle([string] $Name) { @($runs.$Name | Sort-Object)[[int][Math]::Floor(($runs.Count - 1) / 2)] }
    $numbers = @(
        'program size: {0:F1} MB' -f ((Get-Item -LiteralPath $exe).Length / 1MB)
        'window after: {0:F0} ms' -f (Get-Middle Window)
        'processor time: {0:F0} ms until then' -f (Get-Middle Processor)
        'private memory: {0:F0} MB after 5 s' -f (Get-Middle Memory)
        'libraries loaded: {0}' -f (Get-Middle Libraries)
    ) | ForEach-Object { $_.Replace(',', '.') }
    $numbers | ForEach-Object { Write-Host "   $_" }
    Add-Content -LiteralPath (Join-Path $work $marker) -Encoding utf8 -Value (@('', "Measured with --demo, the middle of $Starts starts:") + $numbers)
    $before = Get-Measured $Out
    $after = Get-Measured $work
    foreach ($what in $before.Keys) {
        # Times differ from start to start, the others do not.
        $much = if ($what -in 'window after', 'processor time') { 1.3 } else { 1.1 }
        if ($after[$what] -gt $before[$what] * $much) { Write-Warning "$what was $($before[$what]) in the folder this one replaces and is $($after[$what]) now" }
    }
}

if (Test-Path -LiteralPath $Out) { Remove-Item -LiteralPath $Out -Recurse -Force }
Move-Item -LiteralPath $work $Out
Step "ready: $Out"
Get-Content -LiteralPath (Join-Path $Out $marker) | Write-Host
