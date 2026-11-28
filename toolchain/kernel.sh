#!/bin/sh
# SPDX-License-Identifier: MIT
# The N72 kernel on the Mac, without a container: Homebrew's
# arm-none-eabi-gcc (the kernel needs no libc), host programs with
# Homebrew's gcc when it is installed (else the system cc).
#
#   sh n72-alpine/toolchain/kernel.sh                 # zImage + dtbs
#   sh n72-alpine/toolchain/kernel.sh headers         # uapi headers into $KOUT/usr/include
#   sh n72-alpine/toolchain/kernel.sh olddefconfig | menuconfig | <any make target>
#
#   KSRC  the source tree            (default linux)
#   KOUT  the output tree            (default build/linux)
#
# macOS has no <elf.h>, <byteswap.h> or <endian.h> for the kernel's host
# programs (modpost, sorttable, ...): $KOUT/host-include gets musl's elf.h
# from the sysroot and two small shims. Needs Homebrew: make, bison, flex,
# openssl@3, gnu-sed (for `headers`), arm-none-eabi-gcc, arm-none-eabi-binutils.
set -e
W=$(cd "$(dirname "$0")/../.." && pwd)
KSRC=${KSRC:-$W/linux}
KOUT=${KOUT:-$W/build/linux}
SYSROOT=${N72_SYSROOT:-$W/build/alpine/sysroot-armhf}
BREW=${HOMEBREW_PREFIX:-/opt/homebrew}
J=${J:-$(sysctl -n hw.ncpu)}
export PATH="$BREW/opt/bison/bin:$BREW/opt/flex/bin:$BREW/bin:$PATH"
# GNU sed (headers_install.sh) and GNU find (gen_initramfs.sh), as sed and find
for g in gnu-sed findutils; do
	[ -d "$BREW/opt/$g/libexec/gnubin" ] && PATH="$BREW/opt/$g/libexec/gnubin:$PATH"
done

if [ -z "$HOSTCC" ]; then
	HOSTCC=cc HOSTCXX=c++
	for v in 16 15; do
		[ -x "$BREW/bin/gcc-$v" ] && { HOSTCC=$BREW/bin/gcc-$v HOSTCXX=$BREW/bin/g++-$v; break; }
	done
fi

mkdir -p "$KOUT/host-include"
H="$KOUT/host-include"
[ -e "$H/elf.h" ] || cp "$SYSROOT/usr/include/elf.h" "$H/elf.h"
[ -e "$H/byteswap.h" ] || cat > "$H/byteswap.h" <<'EOF'
/* macOS: glibc's <byteswap.h> for the kernel's host programs */
#ifndef N72_BYTESWAP_H
#define N72_BYTESWAP_H
#define bswap_16(x) __builtin_bswap16(x)
#define bswap_32(x) __builtin_bswap32(x)
#define bswap_64(x) __builtin_bswap64(x)
#endif
EOF
[ -e "$H/endian.h" ] || cat > "$H/endian.h" <<'EOF'
/* macOS: glibc's <endian.h> for the kernel's host programs */
#ifndef N72_ENDIAN_H
#define N72_ENDIAN_H
#include <machine/endian.h>
#include <libkern/OSByteOrder.h>
#define __BYTE_ORDER BYTE_ORDER
#define __LITTLE_ENDIAN LITTLE_ENDIAN
#define __BIG_ENDIAN BIG_ENDIAN
#define htole16(x) OSSwapHostToLittleInt16(x)
#define htole32(x) OSSwapHostToLittleInt32(x)
#define htole64(x) OSSwapHostToLittleInt64(x)
#define le16toh(x) OSSwapLittleToHostInt16(x)
#define le32toh(x) OSSwapLittleToHostInt32(x)
#define le64toh(x) OSSwapLittleToHostInt64(x)
#define htobe16(x) OSSwapHostToBigInt16(x)
#define htobe32(x) OSSwapHostToBigInt32(x)
#define htobe64(x) OSSwapHostToBigInt64(x)
#define be16toh(x) OSSwapBigToHostInt16(x)
#define be32toh(x) OSSwapBigToHostInt32(x)
#define be64toh(x) OSSwapBigToHostInt64(x)
#endif
EOF

if [ ! -f "$KOUT/.config" ]; then
	if [ -f "$W/build/linux-alpine/.config" ]; then
		cp "$W/build/linux-alpine/.config" "$KOUT/.config"
		cp "$W/build/linux-alpine/.version" "$KOUT/.version" 2>/dev/null || true
	else
		gmake -C "$KSRC" O="$KOUT" ARCH=arm CROSS_COMPILE=arm-none-eabi- \
			HOSTCC="$HOSTCC" HOSTCXX="$HOSTCXX" \
			HOSTCFLAGS="-I$H -I$BREW/opt/openssl@3/include" \
			HOSTLDFLAGS="-L$BREW/opt/openssl@3/lib" \
			apple_n72_defconfig >/dev/null
	fi
fi

# file2alias.c has its own uuid_t and macOS's <unistd.h> brings another:
# for that file alone the system's goes by another name (uuid-shim.h; the
# usual -D_UUID_T for everything only works with clang, which lets the
# broken prototypes in a system header pass).
cat > "$H/uuid-shim.h" <<'EOF'
#define _UUID_T
#define __GETHOSTUUID_H
typedef unsigned char n72_sys_uuid_t[16];
#define uuid_t n72_sys_uuid_t
#include <unistd.h>
#undef uuid_t
EOF
# macOS has no O_LARGEFILE or copy_file_range() (used by 7.x gen_init_cpio.c,
# which already falls back to read/write when copy_file_range returns -1).
cat > "$H/gen_init_cpio-shim.h" <<'EOF'
#ifndef N72_GEN_INIT_CPIO_SHIM_H
#define N72_GEN_INIT_CPIO_SHIM_H
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#ifndef O_LARGEFILE
#define O_LARGEFILE 0
#endif
static inline ssize_t n72_copy_file_range(int fd_in, off_t *off_in,
					  int fd_out, off_t *off_out,
					  size_t len, unsigned int flags)
{
	(void)fd_in; (void)off_in; (void)fd_out; (void)off_out;
	(void)len; (void)flags;
	errno = ENOSYS;
	return -1;
}
#define copy_file_range n72_copy_file_range
#endif
EOF
kmake() {
	gmake -C "$KSRC" O="$KOUT" ARCH=arm CROSS_COMPILE=arm-none-eabi- \
		HOSTCC="$HOSTCC" HOSTCXX="$HOSTCXX" \
		HOSTCFLAGS="-I$H -I$BREW/opt/openssl@3/include" \
		HOSTCFLAGS_file2alias.o="-include $H/uuid-shim.h" \
		HOSTCFLAGS_gen_init_cpio.o="-include $H/gen_init_cpio-shim.h" \
		HOSTLDFLAGS="-L$BREW/opt/openssl@3/lib" \
		-j"$J" "$@"
}

case "${1:-build}" in
build)
	kmake olddefconfig >/dev/null
	kmake -s zImage dtbs
	echo "built #$(cat "$KOUT/.version" 2>/dev/null || echo 1) with $(arm-none-eabi-gcc --version | head -1)"
	ls -l "$KOUT/arch/arm/boot/zImage" "$KOUT/arch/arm/boot/dts/samsung/s5l8720-n72.dtb"
	;;
headers)
	kmake -s INSTALL_HDR_PATH="$KOUT/usr" headers_install
	echo "headers installed in $KOUT/usr/include"
	;;
*)
	kmake "$@"
	;;
esac
