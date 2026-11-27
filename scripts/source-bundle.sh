#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
version=${1:?Usage: bash scripts/source-bundle.sh VERSION OUTPUT_DIR}
[[ $version =~ ^v[0-9]+\.[0-9]+\.[0-9]+([.-][a-zA-Z0-9.-]+)?$ ]]
mkdir -p -- "${2:?missing output directory}"
output=$(cd -- "$2" && pwd)
cache=${SOURCE_CACHE:-"$root/.cache/sources"}
PACK_WITH_UPX=0 bash "$root/scripts/fetch.sh" "$cache"

bundle=uvc-mjpeg-$version-source
temporary=$(mktemp -d)
trap 'rm -rf -- "$temporary"' EXIT
git -C "$root" archive --prefix="$bundle/" "refs/tags/$version" | tar -xf - -C "$temporary"
vendor="$temporary/$bundle/vendor"
mkdir -p "$vendor"
for archive in libusb-1.0.29.tar.bz2 libuvc-0.0.9.tar.gz; do
    cp "$cache/$archive" "$vendor/"
done
tar -xOf "$vendor/libusb-1.0.29.tar.bz2" libusb-1.0.29/COPYING > "$vendor/libusb-COPYING"
tar -xOf "$vendor/libuvc-0.0.9.tar.gz" libuvc-0.0.9/LICENSE.txt > "$vendor/libuvc-LICENSE"
tar -czf "$output/$bundle.tar.gz" -C "$temporary" "$bundle"
