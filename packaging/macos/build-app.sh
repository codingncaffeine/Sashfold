#!/usr/bin/env bash
# The macOS download: Sashfold.app around a built binary, and the zip a
# release ships. The bundle holds the program in Contents/MacOS and what
# ships beside it elsewhere — themes, dictionaries, the icon — in
# Contents/Resources, where the program looks (shipped_file_path, main.cpp).
#
# The bundle is signed ad hoc: Apple silicon runs nothing unsigned, and the
# signature seals the resources. It is not notarized, so a downloaded copy
# is opened the first time from Finder's menu (Open), or after
#   xattr -dr com.apple.quarantine Sashfold.app
# Set SASHFOLD_SIGN_IDENTITY to sign with a certificate instead.
#
# usage: packaging/macos/build-app.sh <binary> <out-dir>
set -euo pipefail
export LC_ALL=C
here="$(cd "$(dirname "$0")/../.." && pwd)"
binary="${1:?usage: build-app.sh <binary> <out-dir>}"
out="${2:?usage: build-app.sh <binary> <out-dir>}"
[ -f "$binary" ] || { echo "build-app: no binary at $binary" >&2; exit 2; }

version="$(sed -n 's/^project(sashfold LANGUAGES CXX VERSION \([0-9.]*\))/\1/p' "$here/CMakeLists.txt")"
# The oldest system the binary starts on, as its own load command says.
minimum="$(vtool -show-build "$binary" | awk '$1 == "minos" { print $2; exit }')"
archs="$(lipo -archs "$binary")"
case "$archs" in
    *x86_64*arm64* | *arm64*x86_64*) flavour=universal ;;
    *) flavour="$(echo "$archs" | tr -d ' ')" ;;
esac

app="$out/Sashfold.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources/themes" "$app/Contents/Resources/blocklists" \
    "$app/Contents/Resources/dictionaries" "$app/Contents/Resources/assets"
cp "$binary" "$app/Contents/MacOS/sashfold"
sed -e "s/@VERSION@/$version/g" -e "s/@MINIMUM@/${minimum:-13.3}/g" "$here/packaging/macos/Info.plist.in" > "$app/Contents/Info.plist"
cp "$here"/themes/*.json "$app/Contents/Resources/themes/"
cp "$here/blocklists/README.md" "$app/Contents/Resources/blocklists/"
cp "$here"/dictionaries/* "$app/Contents/Resources/dictionaries/"
cp "$here/assets/icon.png" "$app/Contents/Resources/assets/"
cp "$here/LICENSE" "$app/Contents/Resources/"

# The icon at every size the system names, squared on a clear ground.
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
side="$(sips -g pixelWidth -g pixelHeight "$here/assets/icon.png" | awk '/pixel/ { if ($2 > m) m = $2 } END { print m }')"
sips -s format png -p "$side" "$side" "$here/assets/icon.png" --out "$work/square.png" > /dev/null
mkdir "$work/Sashfold.iconset"
for size in 16 32 128 256 512; do
    sips -z "$size" "$size" "$work/square.png" --out "$work/Sashfold.iconset/icon_${size}x${size}.png" > /dev/null
    sips -z "$((size * 2))" "$((size * 2))" "$work/square.png" --out "$work/Sashfold.iconset/icon_${size}x${size}@2x.png" > /dev/null
done
iconutil -c icns "$work/Sashfold.iconset" -o "$app/Contents/Resources/Sashfold.icns"

codesign --force --sign "${SASHFOLD_SIGN_IDENTITY:--}" "$app"
codesign --verify --strict "$app"

zip="sashfold-$version-macos-$flavour.zip"
rm -f "$out/$zip"
(cd "$out" && ditto -c -k --keepParent Sashfold.app "$zip")
echo "build-app: $app ($archs, macOS $minimum and later) and $out/$zip"
