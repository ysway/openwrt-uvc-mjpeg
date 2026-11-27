#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
target=${1:?Usage: bash scripts/build.sh TARGET [OUTPUT_DIR]}
version=$(awk -v target="$target" '$1 == target {print $2}' "$root/scripts/targets.txt")
if [[ -z $version ]]; then
    printf 'Unknown target %s. Available targets:\n' "$target" >&2
    cut -d ' ' -f 1 "$root/scripts/targets.txt" >&2
    exit 2
fi

output=${2:-"$root/dist"}
cache=${SOURCE_CACHE:-"$root/.cache/sources"}
mkdir -p -- "$output" "$cache"
output=$(cd -- "$output" && pwd)
cache=$(cd -- "$cache" && pwd)
bash "$root/scripts/fetch.sh" "$cache"

mounts=()
if [[ -n ${LIBUSB_SOURCE_DIR:-} ]]; then
    libusb_source=$(cd -- "$LIBUSB_SOURCE_DIR" && pwd)
    mounts+=(--mount "type=bind,source=$libusb_source,target=/libusb-source,readonly")
fi

docker run --rm --platform linux/amd64 --network none --user "$(id -u):$(id -g)" \
    --mount "type=bind,source=$root,target=/project,readonly" \
    --mount "type=bind,source=$cache,target=/sources,readonly" \
    --mount "type=bind,source=$output,target=/output" \
    "${mounts[@]}" --env "PACK_WITH_UPX=${PACK_WITH_UPX:-1}" \
    "ghcr.io/openwrt/sdk:$target-V$version" bash /project/scripts/in-sdk.sh "$target"
