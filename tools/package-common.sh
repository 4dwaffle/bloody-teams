# What tools/package-macos.sh and tools/package-linux.sh share. Source it; it sets `repo`, `number`, `version` and `epoch`.
repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
title="Bloody Teams"
name="bloody-teams"
marker="package-info.txt"
step() { echo "== $*"; }
die() { echo "error: $*" >&2; exit 1; }
sha256() { if command -v sha256sum > /dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d ' ' -f 1; }

number="$(sed -nE 's/.*PACKAGE_VERSION: str = "([0-9]+\.[0-9]+\.[0-9]+)".*/\1/p' "$repo/teams/base/version.blood")"
[ -n "$number" ] || die "no version in teams/base/version.blood"
version="$number+$(git -C "$repo" rev-parse --short HEAD)"
[ -z "$(git -C "$repo" status --porcelain -- teams vendor)" ] || version="$version.changed"

# The folder to make: one that this script made before is replaced, any other must be empty.
check_out() { [ ! -e "$1" ] || [ -f "$1/$marker" ] || [ -z "$(ls -A "$1")" ] || die "$1 is not empty and was not made by this script"; }

# licences <folder> <with calls: 1 or 0>: what is in the package, its licence, and the files with the notices. A script
# adds what only its system has with `part <what> <licence> <files>`.
licences() {
  to="$1"; mkdir -p "$to"; table="$to/README.txt"
  printf 'What is in this folder and its licences.\n\n' > "$table"
  part() {
    local what="$1" licence="$2"; shift 2
    printf '%s\n    %s\n' "$what" "$licence" >> "$table"
    for file in "$@"; do
      [ -f "$repo/$file" ] || die "the licence $file is missing"
      cp "$repo/$file" "$to/${file//\//_}"; printf '    %s\n' "${file//\//_}" >> "$table"
    done
    echo >> "$table"
  }
  part "Bloody Teams" "see the file" LICENSE
  part "Blood: its standard library, its runtime and the changed copy of its toolkit" "see the files" vendor/LICENSE vendor/THIRD-PARTY-NOTICES.md vendor/UNICODE-LICENSE.txt
  part "spellbook, ported to Blood in teams.spellcheck (source: teams/spellcheck of this repository)" "MPL-2.0" teams/spellcheck/LICENSE
  part "curve25519 of ring and BoringSSL" "Apache-2.0, ISC and others" teams/base/native/ring/LICENSE teams/base/native/ring/LICENSE-BoringSSL teams/base/native/ring/LICENSE-other-bits teams/base/native/ring/third_party/fiat/LICENSE
  part "Google Sans Flex (font)" "OFL-1.1" teams/ui_kit/assets/fonts/OFL.txt
  part "Noto Color Emoji (font)" "OFL-1.1" teams/ui_kit/assets/fonts/NotoColorEmoji.txt teams/ui_kit/assets/fonts/NotoColorEmoji-OFL.txt
  part "Material Symbols (icons)" "Apache-2.0" teams/ui_kit/assets/symbols/LICENSE-MATERIAL-SYMBOLS
  part "Emojibase (emoji data)" "MIT" teams/ui_kit/assets/emoji/LICENSE-emojibase
  part "Fluent Emoji (emoji pictures)" "MIT" teams/ui_kit/assets/fluent-emoji/LICENSE
  part "PP-HumanSeg (model)" "Apache-2.0" teams/media/native/models/PP_HUMANSEG_LICENSE.md licenses/Apache-2.0.txt
  part "MediaPipe Selfie Segmentation (model)" "Apache-2.0" teams/media/native/models/SELFIE_SEGMENTATION_LICENSE.md licenses/Apache-2.0.txt
  part "DeepFilterNet (model and code)" "MIT or Apache-2.0" teams/media/native/models/deep_filter/LICENSE-MIT teams/media/native/models/deep_filter/LICENSE-APACHE
  part "SQLite" "public domain"
  part "stb_image" "public domain or MIT, see teams/media/native/third_party/stb_image.h of this repository"
  if [ "$2" = 1 ]; then
    part "The library for calls: libwebrtc and the libraries in it" "BSD-3-Clause and others" teams/media/native/out/rt_media_webrtc.LICENSE.md licenses/libwebrtc.md
    part "The library for calls: webrtc-sys" "Apache-2.0" teams/media/native/webrtc/webrtc-sys/NOTICE.md licenses/Apache-2.0.txt
    part "ONNX Runtime and the libraries in it" "MIT and others" teams/media/native/out/onnxruntime_LICENSE.txt teams/media/native/out/onnxruntime_ThirdPartyNotices.txt
  fi
}

# check_demo <program> <picture>: starts it once with --demo from an empty folder and fails when no picture of its window comes.
check_demo() {
  local program="$1" picture="$2" empty; empty="$(mktemp -d)"
  ( cd "$empty" && BLOODY_TEAMS_HOME="$empty/home" "$program" --demo --shot "$empty/demo.png" ) & local id=$! waited=0
  while kill -0 $id 2> /dev/null; do
    [ $waited -lt 120 ] || { kill -9 $id; rm -rf "$empty"; die "the program did not end within a minute"; }
    sleep 0.5; waited=$((waited + 1))
  done
  wait $id || { rm -rf "$empty"; die "the program ended with an error"; }
  [ -f "$empty/demo.png" ] && [ "$(wc -c < "$empty/demo.png")" -gt 20000 ] || { rm -rf "$empty"; die "the program showed no window"; }
  mv "$empty/demo.png" "$picture"; rm -rf "$empty"
  echo "   $picture"
}
