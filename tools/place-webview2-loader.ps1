<#
.SYNOPSIS
Puts the x64 WebView2Loader.dll beside a built program.

.DESCRIPTION
`teams.webview` loads this file from the folder of the program. It is the file that WEBVIEW2_LOADER
names, or the one in the NuGet cache (package Microsoft.Web.WebView2). This script never downloads: without a
cached copy it fails and says where it looked. Only the file with the pinned SHA-256 is placed.

.EXAMPLE
powershell -NoProfile -ExecutionPolicy Bypass -File tools\place-webview2-loader.ps1 -Program build\teams.exe
#>
param(
    # The program, or the folder it is in.
    [Parameter(Mandatory = $true)] [string] $Program
)

$ErrorActionPreference = 'Stop'

# The file has version 1.0.3800.47. A new version needs the hash of its new file.
$package = 'microsoft.web.webview2\1.0.3800.47'
$sha256 = '86545B66CDB0603BC26B626FB9AD610CB6E71F28D468F5EA66DF23B03DDA96D5'
$name = 'WebView2Loader.dll'

function Stop-WithError([string] $Message) {
    [Console]::Error.WriteLine("place-webview2-loader: $Message")
    exit 1
}

function Get-Sha256([string] $Path) { (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash }

if (Test-Path -LiteralPath $Program -PathType Container) {
    $folder = (Get-Item -LiteralPath $Program).FullName
} elseif (Test-Path -LiteralPath $Program -PathType Leaf) {
    $folder = (Get-Item -LiteralPath $Program).DirectoryName
} else {
    Stop-WithError "no program or folder at $Program"
}

$target = Join-Path $folder $name
if ((Test-Path -LiteralPath $target -PathType Leaf) -and (Get-Sha256 $target) -eq $sha256) {
    Write-Output "already there: $target"
    exit 0
}

$nuget = if ($env:NUGET_PACKAGES) { $env:NUGET_PACKAGES } else { Join-Path $env:USERPROFILE '.nuget\packages' }

$candidates = @()
if ($env:WEBVIEW2_LOADER) { $candidates += $env:WEBVIEW2_LOADER }
$candidates += Join-Path $nuget "$package\runtimes\win-x64\native\$name"
$candidates += Join-Path $nuget "$package\build\native\x64\$name"

$refused = @()
foreach ($candidate in $candidates) {
    if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) { continue }
    # The copy is checked, not the source, so what was checked is what gets its name.
    $copy = Join-Path $folder "$name.$PID.tmp"
    try {
        Copy-Item -LiteralPath $candidate -Destination $copy -Force
        if ((Get-Sha256 $copy) -eq $sha256) {
            Move-Item -LiteralPath $copy -Destination $target -Force
            Write-Output "placed: $target (from $candidate)"
            exit 0
        }
        $refused += $candidate
    } finally {
        if (Test-Path -LiteralPath $copy) { Remove-Item -LiteralPath $copy -Force }
    }
}

if ($refused) { Stop-WithError "wrong SHA-256, not placed: $($refused -join ', ')" }
Stop-WithError ("no copy. Looked for $package under $nuget. " +
    'Unpack the NuGet package Microsoft.Web.WebView2 1.0.3800.47 and name its runtimes/win-x64/native/WebView2Loader.dll in WEBVIEW2_LOADER.')
