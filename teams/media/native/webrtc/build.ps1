#requires -Version 7
<#
Builds rt_media_webrtc.dll: libwebrtc behind the plain C functions of ..\rt_media_api.h.

It is a DLL because the prebuilt webrtc.lib uses the static C runtime (/MT) and Blood links every
program with the dynamic one (-fms-runtime-lib=dll): lld-link refuses to mix the two in one image.

The libwebrtc archive is a pinned release of LiveKit. It is hashed before it is unpacked and
an unpacked copy is only reused when its stamp has the same hash. Archive and DLL stay out of git.

The cache is not in `bloody-teams`, the data folder of the app: removing one must not touch the other.
#>
param(
    [string]$Cache = $(if ($env:RT_MEDIA_CACHE) { $env:RT_MEDIA_CACHE } else { Join-Path $env:LOCALAPPDATA 'bloody-teams-build' }),
    [string]$Llvm = $(if ($env:LLVM_BIN) { $env:LLVM_BIN } else { 'C:\Program Files\LLVM\bin' }),
    [switch]$Clean
)
$ErrorActionPreference = 'Stop'
$vendor = Join-Path $PSScriptRoot 'webrtc-sys'
$triple = 'win-x64-release'
# A new tag needs the hash of its archive, https://github.com/livekit/rust-sdks/releases.
$tag = 'webrtc-89d790b'
$expected = '5c2349c960bae4f06f71c102f58552d0d09c912a142811acfcadfb7c883cbf58'

$webrtc = Join-Path $Cache "$tag\$triple"
$stamp = Join-Path $webrtc '.livekit-webrtc-sha256'
if (-not ((Test-Path $stamp) -and (Get-Content -Raw $stamp).Trim() -eq $expected)) {
    if (Test-Path $webrtc) { Remove-Item -Recurse -Force -Confirm:$false $webrtc }
    $work = Join-Path $Cache "$tag\.unpack-$PID"
    New-Item -ItemType Directory -Force $work | Out-Null
    try {
        $zip = Join-Path $work 'webrtc.zip'
        $url = "https://github.com/livekit/rust-sdks/releases/download/$tag/webrtc-$triple.zip"
        Write-Host "Downloading $url"
        & "$env:SystemRoot/System32/curl.exe" --fail --location --silent --show-error --retry 3 --output $zip $url
        if ($LASTEXITCODE) { throw "download failed ($LASTEXITCODE)" }
        $actual = (Get-FileHash -Algorithm SHA256 $zip).Hash.ToLowerInvariant()
        if ($actual -ne $expected) { throw "SHA-256 mismatch for ${url}: expected $expected, got $actual" }
        Write-Host "SHA-256 verified: $actual"
        & "$env:SystemRoot/System32/tar.exe" -xf $zip -C $work
        if ($LASTEXITCODE) { throw "unpacking failed ($LASTEXITCODE)" }
        Move-Item (Join-Path $work $triple) $webrtc
        # Last: an interrupted run leaves no stamp and unpacks again.
        Set-Content -NoNewline -Path $stamp -Value $expected
    } finally {
        Remove-Item -Recurse -Force -Confirm:$false $work
    }
}

$out = Join-Path $PSScriptRoot '..\out'
$obj = Join-Path $out 'obj'
if ($Clean -and (Test-Path $out)) { Remove-Item -Recurse -Force -Confirm:$false $out }
New-Item -ItemType Directory -Force $obj | Out-Null
$out = (Resolve-Path $out).Path; $obj = (Resolve-Path $obj).Path

# The defines of the libwebrtc build itself, written down in its ninja files:
# another set would change class layouts.
$defines = foreach ($ninja in 'webrtc.ninja', 'desktop_capture.ninja') {
    $line = Get-Content (Join-Path $webrtc $ninja) -TotalCount 1
    foreach ($m in [regex]::Matches($line, '-D(\w+)(?:=([^\s]+))?')) {
        if ($m.Groups[1].Value -in 'CR_CLANG_REVISION', 'CR_XCODE_VERSION') { continue }
        if ($m.Groups[2].Success) { "/D$($m.Groups[1].Value)=$($m.Groups[2].Value)" } else { "/D$($m.Groups[1].Value)" }
    }
}
$inc = Join-Path $webrtc 'include'
$flags = @('/nologo', '/c', '/std:c++20', '/EHsc', '/Os', '/MT', '/Gy', '/Gw', '/w', '/clang:-fno-delayed-template-parsing') +
    ($defines | Select-Object -Unique) +
    # The MSVC 14.52 headers ask for Clang 22, LLVM 21 is the one Blood supports; this is their switch
    # for it. What it risks is a compile error, not a wrong build.
    @('/D_ALLOW_COMPILER_AND_STL_VERSION_MISMATCH=1', '/DWEBRTC_APM_DEBUG_DUMP=0', '/DUSE_MF_VIDEO_CODEC=1', '/DRT_MEDIA_WEBRTC_DLL=1',
      "/I$PSScriptRoot\compat", "/I$PSScriptRoot\..", "/I$vendor\include", "/I$vendor\src", "/I$inc",
      "/I$inc\third_party\abseil-cpp", "/I$inc\third_party\libyuv\include", "/I$inc\third_party\libc++")
$sources = @(
    Get-ChildItem $PSScriptRoot -Filter *.cpp | ForEach-Object FullName
    'adm_proxy', 'synthetic_audio_device', 'video_encoder_factory', 'passthrough_video_encoder',
    'encoded_video_frame_buffer', 'av1_bitstream', 'video_decoder_factory', 'global_task_queue',
    'mf\mf_encoder_factory', 'mf\mf_h264_encoder_impl' | ForEach-Object { "$vendor\src\$_.cpp" }
)
$clang = Join-Path $Llvm 'clang-cl.exe'
$headers = @(Get-ChildItem $PSScriptRoot, (Join-Path $PSScriptRoot '..') -Recurse -Include *.h) + (Get-Item $PSCommandPath)
$newest = ($headers | Measure-Object LastWriteTimeUtc -Maximum).Maximum
$jobs = $sources | ForEach-Object {
    $o = Join-Path $obj ((Split-Path -LeafBase $_) + '.obj')
    [pscustomobject]@{ Source = $_; Object = $o
        Stale = -not (Test-Path $o) -or (Get-Item $o).LastWriteTimeUtc -lt $newest -or (Get-Item $o).LastWriteTimeUtc -lt (Get-Item $_).LastWriteTimeUtc }
}
$failed = $jobs | Where-Object Stale | ForEach-Object -Parallel {
    $text = & $using:clang @using:flags "/Fo$($_.Object)" $_.Source 2>&1 | Out-String
    if ($LASTEXITCODE) { Remove-Item -ErrorAction Ignore $_.Object; "$($_.Source)`n$text" }
} -ThrottleLimit ([Environment]::ProcessorCount)
if ($failed) { $failed | Write-Host; throw 'compiling the libwebrtc shim failed' }

$libs = 'msdmo', 'wmcodecdspuuid', 'dmoguids', 'crypt32', 'iphlpapi', 'ole32', 'oleaut32', 'secur32', 'winmm',
    'ws2_32', 'strmiids', 'd3d11', 'gdi32', 'dxgi', 'dwmapi', 'shcore', 'mfplat', 'mfuuid', 'mf', 'user32', 'advapi32'
$dll = Join-Path $out 'rt_media_webrtc.dll'
$objects = $jobs.Object
if (@($jobs | Where-Object Stale).Count -or -not (Test-Path $dll)) {
    & $clang /nologo /LD /MT "-fuse-ld=lld" "/Fe$dll" @objects (Join-Path $webrtc 'lib\webrtc.lib') `
        ($libs | ForEach-Object { "$_.lib" }) /link /OPT:REF /OPT:ICF /DEBUG:NONE /ignore:4099
    if ($LASTEXITCODE) { throw 'linking rt_media_webrtc.dll failed' }
}
Copy-Item -Force (Join-Path $webrtc 'LICENSE.md') (Join-Path $out 'rt_media_webrtc.LICENSE.md')
Write-Host "$dll ($([math]::Round((Get-Item $dll).Length / 1MB, 1)) MB)"
