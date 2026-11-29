#!/bin/sh
# SPDX-License-Identifier: MIT
# Fetch the prebuilt GCC 16.2.0 + GNU binutils 2.47 Alpine x86_64 cross
# toolchain for CI builds and point its sysroot symlink at $N72_SYSROOT.
set -eu
W=$(cd "$(dirname "$0")/../.." && pwd)
GCC_VER=${N72_GCC_VER:-16.2.0}
TAG=${N72_TOOLCHAIN_TAG:-toolchain-gcc-$GCC_VER}
ASSET=${N72_TOOLCHAIN_ASSET:-n72-gcc-$GCC_VER-binutils-2.47-alpine-x86_64.tar.zst}
BASE_URL=${N72_TOOLCHAIN_URL:-https://github.com/n72-linux/n72-alpine/releases/download/$TAG}
TC=${N72_TC:-$W/toolchain/gcc-$GCC_VER}
SYSROOT=${N72_SYSROOT:-$W/build/alpine/sysroot-armhf}

[ -d "$SYSROOT/usr/include" ] || { echo "ci-fetch-gcc: sysroot not populated at $SYSROOT" >&2; exit 1; }

if command -v apk >/dev/null 2>&1; then
	apk add -q --no-cache gmp-dev mpfr-dev mpc1-dev isl-dev zstd-libs zlib
fi

mkdir -p "$(dirname "$TC")" /tmp/n72-tc-dl
curl -fL --retry 3 -o "/tmp/n72-tc-dl/$ASSET" "$BASE_URL/$ASSET"
curl -fL --retry 3 -o "/tmp/n72-tc-dl/$ASSET.sha256" "$BASE_URL/$ASSET.sha256"
(cd /tmp/n72-tc-dl && sha256sum -c "$ASSET.sha256")

rm -rf "$TC"
tar --zstd -xf "/tmp/n72-tc-dl/$ASSET" -C "$(dirname "$TC")"
rm -rf /tmp/n72-tc-dl

mkdir -p "$TC/armv6-alpine-linux-musleabihf"
ln -sfn "$SYSROOT" "$TC/armv6-alpine-linux-musleabihf/sysroot"
"$TC/bin/armv6-alpine-linux-musleabihf-gcc" --version | head -1
