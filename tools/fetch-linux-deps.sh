#!/usr/bin/env bash
# Puts wgpu-native, the only library Linux distributions do not carry, into vendor/ui/linux/deps (not in Git). `ui` links it statically, so a
# finished program needs no file of it. Run it once in each checkout. WGPU_NATIVE_ZIP names an archive that is already here.
set -euo pipefail
version=v29.0.1.1
case "$(uname -m)" in
  x86_64)  name=wgpu-linux-x86_64-release.zip;  sha256=95a4d90c071005a98d03eab348beaa6b07e16eb00d1dcdb9f8348f75eb97ec5a ;;
  aarch64) name=wgpu-linux-aarch64-release.zip; sha256=015fcdf1dbae82e614a783cc38017e5399ae0927a889fe9b69c9b664bc61b47a ;;
  *) echo "fetch-linux-deps: no wgpu-native for $(uname -m)" >&2; exit 1 ;;
esac
deps="$(cd "$(dirname "$0")/.." && pwd)/vendor/ui/linux/deps"
if [ "$(cat "$deps/.sha256" 2>/dev/null)" = "$sha256" ]; then echo "already there: $deps"; exit 0; fi

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
zip="${WGPU_NATIVE_ZIP:-}"
if [ -z "$zip" ]; then
  zip="$work/$name"
  curl -fL --retry 3 -o "$zip" "https://github.com/gfx-rs/wgpu-native/releases/download/$version/$name"
fi
echo "$sha256  $zip" | sha256sum -c --quiet - || { echo "fetch-linux-deps: $zip is not $version" >&2; exit 1; }

mkdir "$work/out"
if command -v unzip >/dev/null; then unzip -q "$zip" -d "$work/out"
elif command -v bsdtar >/dev/null; then bsdtar -xf "$zip" -C "$work/out"
else python3 -I -m zipfile -e "$zip" "$work/out"; fi

# Without the shared library beside it, the linker takes the static one.
rm -rf "$deps"
mkdir -p "$deps/include/webgpu" "$deps/lib"
cp "$work/out/lib/libwgpu_native.a" "$deps/lib/"
cp "$work/out/include/webgpu/webgpu.h" "$work/out/include/webgpu/wgpu.h" "$deps/include/webgpu/"
echo "$sha256" > "$deps/.sha256"
echo "wgpu-native $version is in $deps"
