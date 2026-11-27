#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
version=${1:?Usage: bash scripts/image-context.sh VERSION RELEASE_DIR CONTEXT_DIR}
release=${2:?missing release directory}
context=${3:?missing build context directory}

mkdir -p -- "$context"
install -m 0644 "$root/Dockerfile" "$root/LICENSE" "$context/"
install -m 0644 "$release/uvc-mjpeg-$version-source.tar.gz" "$context/source.tar.gz"
while read -r target _ platform; do
    arch=${platform#linux/}
    arch=${arch%%/*}
    install -D -m 0755 "$release/uvc-mjpeg-openwrt-$target" "$context/bin/$arch/uvc-mjpeg"
done < "$root/scripts/targets.txt"
