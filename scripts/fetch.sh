#!/usr/bin/env bash
set -euo pipefail

script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
mkdir -p -- "${1:?Usage: bash scripts/fetch.sh CACHE_DIR}"
cache=$(cd -- "$1" && pwd)
temporary=$(mktemp -d "$cache/.download.XXXXXX")
trap 'rm -rf -- "$temporary"' EXIT

while read -r digest filename url; do
    if [[ ${PACK_WITH_UPX:-1} == 0 && $filename == upx-* ]]; then
        continue
    fi
    if (cd "$cache" && printf '%s  %s\n' "$digest" "$filename" | sha256sum --check --status); then
        continue
    fi
    curl --fail --location --silent --show-error --retry 3 --output "$temporary/$filename" "$url"
    (cd "$temporary" && printf '%s  %s\n' "$digest" "$filename" | sha256sum --check)
    mv -f -- "$temporary/$filename" "$cache/$filename"
done < "$script_dir/sources.txt"
