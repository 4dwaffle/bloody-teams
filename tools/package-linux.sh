#!/usr/bin/env bash
# Builds a release of the app as a folder in dist/linux, with a script that installs it for one user, and starts it once with --demo when
# there is a desktop. It downloads nothing. The program uses the libraries of the distribution it was built on; README.md lists them.
#
#   tools/package-linux.sh [--out folder] [--program file] [--without-calls] [--onnxruntime libonnxruntime.so] [--skip-check]
set -euo pipefail
. "$(dirname "$0")/package-common.sh"
[ "$(uname)" = Linux ] || die "this script runs on Linux"
out="$repo/dist/linux"; program=""; calls=1; check=1; onnx=""
while [ $# -gt 0 ]; do
  case "$1" in
    --out) out="$2"; shift ;; --program) program="$2"; shift ;; --onnxruntime) onnx="$2"; shift ;;
    --without-calls) calls=0 ;; --skip-check) check=0 ;; *) die "unknown argument $1" ;;
  esac; shift
done
check_out "$out"
work="$out.new"; rm -rf "$work"; mkdir -p "$work"
echo "   $version"

step "program"
if [ -n "$program" ]; then cp "$program" "$work/$name"; else ( cd "$repo" && tools/blood-slot.sh build teams.app.main --release -o "$work/$name" ); fi
missing="$(ldd "$work/$name" | awk '/not found/ { print $1 }')"
[ -z "$missing" ] || die "the program does not find $missing"

if [ $calls = 1 ]; then
  step "the library for calls"
  built="$repo/teams/media/native/out/librt_media_webrtc.so"
  [ -f "$built" ] || die "librt_media_webrtc.so is missing: run teams/media/native/webrtc/build.sh, which downloads libwebrtc, or pass --without-calls"
  cp "$built" "$work/"
fi
[ -z "$onnx" ] || cp "$onnx" "$work/libonnxruntime.so"
cp "$repo/teams/ui_kit/native/icon/bloody-teams-256.png" "$work/$name.png"

step "licences"
licences "$work/licences" $calls
part "wgpu-native, and the Rust libraries in it (https://github.com/gfx-rs/wgpu-native)" "MIT or Apache-2.0, and others" licenses/Apache-2.0.txt
part "minimp3 (teams/desktop/native/linux/minimp3.h of this repository)" "CC0-1.0"

cat > "$work/install.sh" <<'INSTALL'
#!/bin/sh
# Installs the app for this user: the files into ~/.local/lib, an entry into the menu. `./install.sh --remove` takes them away again; what the
# app saved in ~/.local/share/bloody-teams stays.
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
data="${XDG_DATA_HOME:-$HOME/.local/share}"; lib="$HOME/.local/lib/bloody-teams"; bin="$HOME/.local/bin"
entry="$data/applications/bloody-teams.desktop"; icon="$data/icons/hicolor/256x256/apps/bloody-teams.png"
if [ "${1:-}" = --remove ]; then rm -rf "$lib"; rm -f "$bin/bloody-teams" "$entry" "$icon"; echo "removed"; exit 0; fi
mkdir -p "$lib.new" "$bin" "$(dirname "$entry")" "$(dirname "$icon")"
cp -R "$here/." "$lib.new/"
rm -rf "$lib"; mv "$lib.new" "$lib"
ln -sf "$lib/bloody-teams" "$bin/bloody-teams"
cp "$lib/bloody-teams.png" "$icon"
cat > "$entry" <<ENTRY
[Desktop Entry]
Type=Application
Name=Bloody Teams
Comment=Chats, meetings and calls of Microsoft Teams
Exec="$lib/bloody-teams"
Icon=bloody-teams
Terminal=false
Categories=Network;Chat;InstantMessaging;
StartupWMClass=bloody-teams
ENTRY
command -v update-desktop-database > /dev/null && update-desktop-database "$data/applications" || true
echo "installed in $lib"
INSTALL
chmod +x "$work/install.sh"
{ echo "$title $version"; echo; ( cd "$work" && find . -maxdepth 1 -type f ! -name "$marker" | sort | while read -r f; do echo "$(sha256 "$f")  ${f#./}"; done ); } > "$work/$marker"

if [ $check = 1 ]; then
  if [ -n "${WAYLAND_DISPLAY:-}${DISPLAY:-}" ]; then step "start with --demo"; check_demo "$work/$name" "$out.png"; else echo "   no desktop here: not started"; fi
fi
rm -rf "$out"; mv "$work" "$out"
tar -C "$out/.." --transform "s,^$(basename "$out"),$name," -czf "$out.tar.gz" "$(basename "$out")"
step "ready: $out and $out.tar.gz"; cat "$out/$marker"
