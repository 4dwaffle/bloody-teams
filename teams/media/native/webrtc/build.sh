#!/bin/sh
# Builds the libwebrtc library for macOS arm64 or Linux x86-64: libwebrtc behind the plain C functions of
# ../rt_media_api.h, as build.ps1 does for Windows. ONNX Runtime, which Windows brings along and these systems do not, is
# put beside it.
#
# It is a library of its own on Linux because the prebuilt libwebrtc brings Chromium's libc++, which must not meet
# another C++ library in one image, and because its own BoringSSL must not answer for the OpenSSL of the system. On macOS
# it is one so that the app starts without it, as on Windows. It exports one function.
#
# The archives are pinned releases. They are hashed before they are unpacked, and an unpacked copy is only reused when
# its stamp has the same hash. Archives and libraries stay out of git.
#
# Needs a clang from version 21 on (macOS: Xcode's). RT_MEDIA_CACHE names another folder for the archives.
# On Linux nothing has to be installed for developers: the headers are in the archive.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
vendor=$here/webrtc-sys
out=$here/../out
[ "${1:-}" != --clean ] || rm -rf "$out"
mkdir -p "$out/obj"
out=$(cd "$out" && pwd)

# A new tag needs the hashes of its archives, https://github.com/livekit/rust-sdks/releases.
tag=webrtc-89d790b
onnx=1.24.3
case "$(uname -s)-$(uname -m)" in
Darwin-arm64)
    triple=mac-arm64-release
    webrtc_hash=9f25fea48588deac18d68e120d18b33af7ef10f921f74b7c57f66b642262c348
    onnx_name=onnxruntime-osx-arm64-$onnx
    onnx_hash=c255663d40755f84b1b86373bdb9870bb65f3a2c3d779b3d7ae31aaa00cebb4f
    cache=${RT_MEDIA_CACHE:-$HOME/Library/Caches/bloody-teams-build}
    ;;
Linux-x86_64)
    triple=linux-x64-release
    webrtc_hash=b167adad5291cea0e4d66a0454d9d52d2ad714e6b0ed70f4410317d3ebde70c5
    onnx_name=onnxruntime-linux-x64-$onnx
    onnx_hash=4c436a280d650f8bf32c921a2bf4de7c42cc32884c51c90e47de991708bbb5a4
    cache=${RT_MEDIA_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/bloody-teams-build}
    ;;
*)
    echo "there is no prebuilt libwebrtc for $(uname -s) $(uname -m) here" >&2
    exit 1
    ;;
esac

hash_of() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }

# fetch <url> <hash> <folder in the archive> <where it goes>
fetch() {
    stamp=$4/.archive-sha256
    if [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$2" ]; then return; fi
    work=$cache/.unpack-$$
    rm -rf "$4" "$work"
    mkdir -p "$work" "$(dirname "$4")"
    trap 'rm -rf "$work"' EXIT
    echo "Downloading $1"
    curl --fail --location --silent --show-error --retry 3 --output "$work/archive" "$1"
    actual=$(hash_of "$work/archive")
    if [ "$actual" != "$2" ]; then
        echo "SHA-256 mismatch for $1: expected $2, got $actual" >&2
        exit 1
    fi
    echo "SHA-256 verified: $actual"
    case "$1" in
    *.zip) unzip -q "$work/archive" -d "$work" ;;
    *) tar -xzf "$work/archive" -C "$work" ;;
    esac
    mv "$work/$3" "$4"
    # Last: an interrupted run leaves no stamp and unpacks again.
    printf %s "$2" >"$stamp"
    rm -rf "$work"
    trap - EXIT
}

webrtc=$cache/$tag/$triple
fetch "https://github.com/livekit/rust-sdks/releases/download/$tag/webrtc-$triple.zip" $webrtc_hash $triple "$webrtc"
fetch "https://github.com/microsoft/onnxruntime/releases/download/v$onnx/$onnx_name.tgz" $onnx_hash "$onnx_name" "$cache/$onnx_name"

inc=$webrtc/include
cxx=${CXX:-clang++}
# The defines of the libwebrtc build itself, written down in its ninja files: another set would change class layouts.
defines=$(for ninja in webrtc.ninja desktop_capture.ninja; do head -1 "$webrtc/$ninja"; done | tr ' ' '\n' | grep '^-D' | grep -v '^-DCR_' | sort -u)
flags="-c -std=c++20 -Os -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections -w -Wno-builtin-macro-redefined -U_FORTIFY_SOURCE
$defines -DWEBRTC_APM_DEBUG_DUMP=0 -DRT_MEDIA_WEBRTC_DLL=1"
includes="compat .. webrtc-sys/include webrtc-sys/src"
cd "$here"
sources=$(echo *.cpp)
for name in adm_proxy synthetic_audio_device video_encoder_factory passthrough_video_encoder encoded_video_frame_buffer av1_bitstream video_decoder_factory global_task_queue; do
    sources="$sources webrtc-sys/src/$name.cpp"
done

if [ "$(uname -s)" = Darwin ]; then
    library=$out/librt_media_webrtc.dylib
    flags="$flags -arch arm64 -mmacosx-version-min=14.0 -Wno-nullability-completeness"
    for name in objc_video_factory mac_output_format_watcher sck_window_capturer; do sources="$sources webrtc-sys/src/$name.mm"; done
else
    library=$out/librt_media_webrtc.so
    libcxx=$inc/third_party/libc++/src/include
    floor=$(sed -n 's/.*_LIBCPP_CLANG_VER < \([0-9]*\).*/\1/p' "$libcxx/__configuration/compiler.h" | head -1)
    major=$("$cxx" -dM -E -x c++ /dev/null | sed -n 's/^#define __clang_major__ //p')
    # An older clang fails deep inside the headers of libc++, and gcc builds something that crashes: it does not pass
    # smart pointers as these headers ask.
    if [ -z "$major" ] || [ $((major * 100)) -lt $((${floor:-2101} / 100 * 100)) ]; then
        echo "$cxx is no clang from version $((${floor:-2101} / 100)) on: set CXX to one" >&2
        exit 1
    fi
fi

# Paths can hold spaces, so everything that has one goes into a response file.
quoted() { for word in "$@"; do printf '"%s"\n' "$word"; done; }
{
    printf '%s\n' $flags
    for folder in $includes; do quoted "-I$here/$folder"; done
    if [ "$(uname -s)" = Linux ]; then
        echo -nostdinc++
        quoted "-isystem$libcxx" "-isystem$inc/third_party/libc++abi/src/include"
        # Holds the settings of that libc++, such as its namespace.
        quoted "-I$inc/buildtools/third_party/libc++"
        sysroot=$inc/build/linux/debian_bullseye_amd64-sysroot/usr
        quoted "-I$sysroot/include/glib-2.0" "-I$sysroot/lib/x86_64-linux-gnu/glib-2.0/include"
    else
        quoted "-I$inc/sdk/objc" "-I$inc/sdk/objc/base"
    fi
    quoted "-I$inc" "-I$inc/third_party/abseil-cpp" "-I$inc/third_party/libyuv/include"
} >"$out/obj/flags.new"
cmp -s "$out/obj/flags.new" "$out/obj/flags" && rm "$out/obj/flags.new" || mv "$out/obj/flags.new" "$out/obj/flags"

newest=$(ls -t "$out/obj/flags" "$here"/*.h "$here"/compat/*/*.h "$here"/../*.h "$vendor"/include/livekit/*.h "$vendor"/src/*.h | head -1)
jobs=$(getconf _NPROCESSORS_ONLN)
running=0
failed=0
objects=
fresh=1
for source in $sources; do
    name=$(basename "$source")
    object=$out/obj/${name%.*}.o
    objects="$objects ${name%.*}.o"
    if [ -f "$object" ] && [ "$object" -nt "$source" ] && [ "$object" -nt "$newest" ]; then continue; fi
    fresh=0
    rm -f "$object"
    # Only this file of webrtc-sys counts its references by itself.
    arc=
    if [ "${source##*/}" = sck_window_capturer.mm ]; then arc=-fobjc-arc; fi
    "$cxx" @"$out/obj/flags" $arc "$source" -o "$object" &
    running=$((running + 1))
    if [ $running -ge "$jobs" ]; then wait; running=0; fi
done
wait
for object in $objects; do [ -f "$out/obj/$object" ] || failed=1; done
if [ $failed = 1 ]; then
    echo 'compiling the libwebrtc shim failed' >&2
    exit 1
fi

if [ $fresh = 0 ] || [ ! -f "$library" ]; then
    cd "$out/obj"
    if [ "$(uname -s)" = Darwin ]; then
        frameworks=
        for name in Foundation AVFoundation Security CoreAudio AudioToolbox AppKit CoreMedia CoreGraphics VideoToolbox CoreVideo OpenGL Metal MetalKit QuartzCore IOKit IOSurface ScreenCaptureKit; do
            frameworks="$frameworks -framework $name"
        done
        # -ObjC keeps the categories of the Objective-C classes in the archive.
        "$cxx" -arch arm64 -mmacosx-version-min=14.0 -dynamiclib -install_name @rpath/librt_media_webrtc.dylib -o "$library" $objects \
            -ObjC "$webrtc/lib/libwebrtc.a" $frameworks -Wl,-exported_symbol,_rt_media_webrtc_table -Wl,-dead_strip -Wl,-x
    else
        printf '{ global: rt_media_webrtc_table; local: *; };\n' >exports
        linker=
        if command -v ld.lld >/dev/null; then linker=-fuse-ld=lld; fi
        # The libraries by their names at run time, which are there without the packages for developers.
        system=
        for name in X11.so.6 Xfixes.so.3 Xdamage.so.1 Xrandr.so.2 Xcomposite.so.1 Xext.so.6 drm.so.2 gbm.so.1 gio-2.0.so.0 gobject-2.0.so.0 glib-2.0.so.0; do system="$system -l:lib$name"; done
        # The C++ library is in the archive.
        "$cxx" -shared $linker -nostdlib++ -o "$library" $objects "$webrtc/lib/libwebrtc.a" $system -ldl -lpthread -lrt -lm \
            -Wl,-soname,librt_media_webrtc.so -Wl,--version-script=exports -Wl,--gc-sections -Wl,-Bsymbolic -Wl,-z,defs -Wl,-z,relro -Wl,-z,now -s
    fi
fi

cp "$webrtc/LICENSE.md" "$out/rt_media_webrtc.LICENSE.md"
suffix=${library##*.}
rm -f "$out/libonnxruntime.$suffix"
cp -L "$cache/$onnx_name/lib/libonnxruntime.$suffix" "$out/libonnxruntime.$suffix"
cp "$cache/$onnx_name/LICENSE" "$out/onnxruntime_LICENSE.txt"
cp "$cache/$onnx_name/ThirdPartyNotices.txt" "$out/onnxruntime_ThirdPartyNotices.txt"
echo "$library ($(($(wc -c <"$library") / 1048576)) MB)"
