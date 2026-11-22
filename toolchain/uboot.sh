#!/bin/sh
# SPDX-License-Identifier: MIT
# U-Boot for the N72 on the Mac: Homebrew's arm-none-eabi-gcc, host tools
# (mkimage, ...) with Homebrew's gcc when it is installed (else the system
# cc), OpenSSL from Homebrew.
#
#   sh n72-alpine/toolchain/uboot.sh [O=build-n72] [make arguments...]
#   sh n72-alpine/toolchain/uboot.sh O=build-n72 apple_n72_defconfig
#
# USRC: the source tree (default u-boot-n72). O= is relative to it.
set -e
W=$(cd "$(dirname "$0")/../.." && pwd)
USRC=${USRC:-$W/u-boot-n72}
BREW=${HOMEBREW_PREFIX:-/opt/homebrew}
J=${J:-$(sysctl -n hw.ncpu)}
export PATH="$BREW/opt/bison/bin:$BREW/opt/flex/bin:$BREW/bin:$PATH"
if [ -z "$HOSTCC" ]; then
	HOSTCC=cc
	for v in 16 15; do
		[ -x "$BREW/bin/gcc-$v" ] && { HOSTCC=$BREW/bin/gcc-$v; break; }
	done
fi
# gcc as the host compiler: tools/imagetool.h defines __start_image_type and
# __stop_image_type in every file on macOS (tentative definitions), which
# only link as common symbols
HOSTX=
case "$("$HOSTCC" --version 2>/dev/null)" in *clang*) ;; *) HOSTX=-fcommon ;; esac
O=O=build-n72
case "$1" in O=*) O=$1; shift ;; esac
cd "$USRC"
gmake "$O" CROSS_COMPILE=arm-none-eabi- HOSTCC="$HOSTCC" \
	HOSTCFLAGS="-I$BREW/opt/openssl@3/include $HOSTX" \
	HOSTLDFLAGS="-L$BREW/opt/openssl@3/lib" -j"$J" "$@"
