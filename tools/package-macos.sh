#!/usr/bin/env bash
# Builds a release of the app as "Bloody Teams.app" in dist/macos and starts it once with --demo. It needs Xcode and Blood. It downloads
# nothing, and the app is only signed for this computer ("ad hoc"): on another Mac, open it with a right click the first time.
#
#   tools/package-macos.sh [--out folder] [--program file] [--without-calls] [--onnxruntime libonnxruntime.dylib] [--skip-check]
set -euo pipefail
. "$(dirname "$0")/package-common.sh"
[ "$(uname)" = Darwin ] || die "this script runs on macOS"
out="$repo/dist/macos"; program=""; calls=1; check=1; onnx=""
while [ $# -gt 0 ]; do
  case "$1" in
    --out) out="$2"; shift ;; --program) program="$2"; shift ;; --onnxruntime) onnx="$2"; shift ;;
    --without-calls) calls=0 ;; --skip-check) check=0 ;; *) die "unknown argument $1" ;;
  esac; shift
done
check_out "$out"
work="$out.new"; rm -rf "$work"
app="$work/$title.app/Contents"; mkdir -p "$app/MacOS" "$app/Frameworks" "$app/Resources"
echo "   $version"

step "program"
if [ -n "$program" ]; then cp "$program" "$app/MacOS/$name"; else ( cd "$repo" && tools/blood-slot.sh build teams.app.main --release -o "$app/MacOS/$name" ); fi

if [ $calls = 1 ]; then
  step "the library for calls"
  built="$repo/teams/media/native/out/librt_media_webrtc.dylib"
  [ -f "$built" ] || die "librt_media_webrtc.dylib is missing: run teams/media/native/webrtc/build.sh, which downloads libwebrtc, or pass --without-calls"
  cp "$built" "$app/Frameworks/"
fi
[ -z "$onnx" ] || cp "$onnx" "$app/Frameworks/libonnxruntime.dylib"

step "icon"
icons="$work/icon.iconset"; mkdir "$icons"
for size in 16 32 128 256; do
  sips -z $size $size "$repo/teams/ui_kit/native/icon/bloody-teams-256.png" --out "$icons/icon_${size}x${size}.png" > /dev/null
  half=$((size / 2)); case $half in 16|128) cp "$icons/icon_${size}x${size}.png" "$icons/icon_${half}x${half}@2x.png" ;; esac
done
iconutil -c icns "$icons" -o "$app/Resources/$name.icns"; rm -r "$icons"

step "Info.plist"
least="$(vtool -show-build "$app/MacOS/$name" | awk '/minos/ { print $2; exit }')"
cat > "$app/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>$title</string>
  <key>CFBundleDisplayName</key><string>$title</string>
  <key>CFBundleIdentifier</key><string>io.github.4dwaffle.bloody-teams</string>
  <key>CFBundleExecutable</key><string>$name</string>
  <key>CFBundleIconFile</key><string>$name</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>$number</string>
  <key>CFBundleVersion</key><string>$number</string>
  <key>LSMinimumSystemVersion</key><string>${least:-14.0}</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.business</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSSupportsAutomaticGraphicsSwitching</key><true/>
  <key>NSCameraUsageDescription</key><string>For your video in calls and meetings.</string>
  <key>NSMicrophoneUsageDescription</key><string>For your voice in calls and meetings.</string>
  <key>NSAudioCaptureUsageDescription</key><string>To share the sound of this computer in a meeting.</string>
</dict>
</plist>
PLIST
plutil -lint "$app/Info.plist" > /dev/null

step "licences"
licences "$app/Resources/licences" $calls

step "signature"
# From the inside out: the signature of the app covers those of its libraries.
find "$app/Frameworks" -type f -exec codesign --force --sign - {} +
codesign --force --sign - "$work/$title.app"
codesign --verify --strict "$work/$title.app"
{ echo "$title $version"; echo "Signed for this computer only."; echo; ( cd "$app" && find MacOS Frameworks -type f | sort | while read -r f; do echo "$(sha256 "$f")  $f"; done ); } > "$work/$marker"

if [ $check = 1 ]; then step "start with --demo"; check_demo "$app/MacOS/$name" "$out.png"; fi
rm -rf "$out"; mv "$work" "$out"
step "ready: $out/$title.app"; cat "$out/$marker"
