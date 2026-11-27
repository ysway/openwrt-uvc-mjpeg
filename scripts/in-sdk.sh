#!/usr/bin/env bash
set -euo pipefail

target=${1:?missing build target}
build=$(mktemp -d)
trap 'rm -rf -- "$build"' EXIT
export STAGING_DIR=/builder/staging_dir
compilers=("$STAGING_DIR"/toolchain-*/bin/*-linux-musl*-gcc)
if [[ ${#compilers[@]} != 1 || ! -x ${compilers[0]} ]]; then
    printf 'Expected one OpenWrt musl toolchain\n' >&2
    exit 1
fi
cc=${compilers[0]}
triplet=$("$cc" -dumpmachine)
strip=${cc%-gcc}-strip
toolchain_bin=$(dirname "$cc")
export PATH="$toolchain_bin:$PATH"
prefix=$build/prefix
flags=(-Os -ffunction-sections -fdata-sections)
cd "$build"

mkdir usb
if [[ -d /libusb-source ]]; then
    cp -R --preserve=timestamps /libusb-source/. usb/
else
    tar -xf /sources/libusb-1.0.29.tar.bz2 -C usb --strip-components=1
fi
(
    cd usb
    CC="$cc" CFLAGS="${flags[*]}" ./configure --build="$(./config.guess)" --host="$triplet" \
        --prefix="$prefix" --disable-udev --enable-static --disable-shared > "$build/usb-config.log" ||
        { cat "$build/usb-config.log"; exit 1; }
    make -j "$(nproc)" > "$build/usb-make.log" || { cat "$build/usb-make.log"; exit 1; }
    make install > "$build/usb-install.log" || { cat "$build/usb-install.log"; exit 1; }
)

tar -xf /sources/libuvc-0.0.9.tar.gz
uvc=$build/libuvc-0.0.9
sed -e 's/@libuvc_VERSION_MAJOR@/0/g' -e 's/@libuvc_VERSION_MINOR@/0/g' \
    -e 's/@libuvc_VERSION_PATCH@/9/g' -e 's/@libuvc_VERSION@/0.0.9/g' -e '/^#cmakedefine /d' \
    "$uvc/include/libuvc/libuvc_config.h.in" > "$uvc/include/libuvc/libuvc_config.h"
uvc_sources=(ctrl ctrl-gen device diag frame init stream misc)
for i in "${!uvc_sources[@]}"; do
    uvc_sources[i]="$uvc/src/${uvc_sources[i]}.c"
done

raw=$build/uvc-mjpeg
"$cc" "${flags[@]}" -D_DEFAULT_SOURCE -DLIBUVC_NUM_TRANSFER_BUFS=16 \
    -I"$uvc/include" -I"$prefix/include/libusb-1.0" -pthread \
    /project/src/*.c "${uvc_sources[@]}" "$prefix/lib/libusb-1.0.a" \
    -static -no-pie -Wl,--gc-sections -o "$raw"
"$strip" "$raw"
readelf -lW "$raw" > "$build/program-headers"
readelf -dW "$raw" > "$build/dynamic"
if grep -q 'INTERP' "$build/program-headers" || grep -q '(NEEDED)' "$build/dynamic"; then
    printf 'Expected a fully static ELF\n' >&2
    exit 1
fi
file "$raw"

artifact="uvc-mjpeg-openwrt-$target"
if [[ $target == x86_64 ]]; then
    "$raw" --help >/dev/null
fi
if [[ $PACK_WITH_UPX == 1 ]]; then
    tar -xf /sources/upx-5.3.1-amd64_linux.tar.xz
    upx=$build/upx-5.3.1-amd64_linux/upx
    "$upx" --best --lzma -o "$build/$artifact" "$raw"
    "$upx" -t "$build/$artifact"
    if [[ $target == x86_64 ]]; then
        "$build/$artifact" --help >/dev/null
    fi
else
    cp "$raw" "$build/$artifact"
fi
install -m 0755 "$build/$artifact" "/output/$artifact"
