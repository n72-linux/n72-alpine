#!/bin/sh
# SPDX-License-Identifier: MIT
# The N72 cross toolchain on the Mac, without a container: GNU binutils and
# GCC (C, C++, LTO) for armv6-alpine-linux-musleabihf, built from the GNU
# release tarballs against the exported Alpine armhf sysroot
# (build/alpine/sysroot-armhf: musl, kernel headers, the -dev packages).
#
#   sh n72-alpine/toolchain/build-toolchain.sh        # ~25 min, ~5 GB while building
#
# Configured as Alpine configures its own armhf gcc (the arguments are in
# the sysroot: usr/lib/gcc/*/15.2.0/plugin/include/configargs.h): ARMv6KZ,
# tuned for the ARM1176JZF-S, VFPv2, hard float, PIE and stack protector by
# default, libstdc++ without symbol versions. So
# armv6-alpine-linux-musleabihf-gcc needs no -mcpu/-mfpu/-mfloat-abi.
#
# Runtime libraries: the iPod has Alpine's libstdc++.so.6 and libgcc_s.so.1
# from gcc 15.2. This gcc's own shared libstdc++, libgcc_s and libatomic are
# moved out of the link path (lib/shared-$GCC_VER, kept for a device package
# one day), so:
#   -lstdc++  links this gcc's libstdc++.a (PIC, so it goes into .so files too)
#   -lgcc_s   resolves to the sysroot's, the one on the device
# and a program built here runs on the device as it is.
#
# Needs Homebrew: gmp mpfr libmpc isl zstd make (gmake). Versions and
# checksums below are Homebrew's for gcc and arm-none-eabi-binutils.
set -e

GCC_VER=${GCC_VER:-16.2.0}
GCC_SHA=${GCC_SHA:-e6738e29597f733270731aa90600f37ffdc045079dfc27ec7e8192cc81085c3e}
BU_VER=${BU_VER:-2.47}
BU_SHA=${BU_SHA:-3068128c75cda9f898ccb4211d360246e8e195ffcc9dfb655b23ae23a54800e8}
GNU=${GNU:-https://ftpmirror.gnu.org/gnu}

W=$(cd "$(dirname "$0")/../.." && pwd)
TARGET=armv6-alpine-linux-musleabihf
SYSROOT_SRC=${N72_SYSROOT:-$W/build/alpine/sysroot-armhf}
PREFIX=${N72_TC:-$W/toolchain/gcc-$GCC_VER}
WORK=${N72_TC_WORK:-$W/toolchain/build}
BREW=${HOMEBREW_PREFIX:-/opt/homebrew}
UNAME_S=$(uname -s)
J=${J:-$(nproc 2>/dev/null || sysctl -n hw.ncpu)}
MAKE=${MAKE:-$(command -v gmake || echo make)}

[ -f "$SYSROOT_SRC/usr/include/stdio.h" ] || { echo "no sysroot at $SYSROOT_SRC"; exit 1; }
if [ "$UNAME_S" = Darwin ]; then
	for p in gmp mpfr libmpc isl zstd; do
		[ -d "$BREW/opt/$p" ] || { echo "brew install $p"; exit 1; }
	done
	command -v gmake >/dev/null || { echo "brew install make"; exit 1; }
fi

mkdir -p "$WORK" "$PREFIX/$TARGET"
# The sysroot is reached through the prefix, so gcc and ld find it relative
# to where they are installed and the tree can move.
ln -sfn "$SYSROOT_SRC" "$PREFIX/$TARGET/sysroot"
SYSROOT="$PREFIX/$TARGET/sysroot"

sha256_check() {
	if command -v sha256sum >/dev/null 2>&1; then
		sha256sum -c - >/dev/null
	else
		shasum -a 256 -c - >/dev/null
	fi
}

fetch() {	# url file sha256
	[ -f "$2" ] || curl -fL --retry 3 -o "$2.part" "$1" && { [ -f "$2" ] || mv "$2.part" "$2"; }
	echo "$3  $2" | sha256_check || { echo "checksum mismatch: $2"; exit 1; }
}
cd "$WORK"
fetch "$GNU/binutils/binutils-$BU_VER.tar.bz2" "binutils-$BU_VER.tar.bz2" "$BU_SHA"
fetch "$GNU/gcc/gcc-$GCC_VER/gcc-$GCC_VER.tar.xz" "gcc-$GCC_VER.tar.xz" "$GCC_SHA"
[ -d "binutils-$BU_VER" ] || tar xjf "binutils-$BU_VER.tar.bz2"
[ -d "gcc-$GCC_VER" ] || tar xJf "gcc-$GCC_VER.tar.xz"

export PATH="$PREFIX/bin:$PATH"
if [ "$UNAME_S" = Darwin ]; then
	export PKG_CONFIG_PATH="$BREW/opt/zstd/lib/pkgconfig"
	GCC_DEP_ARGS="--with-gmp=$BREW/opt/gmp --with-mpfr=$BREW/opt/mpfr --with-mpc=$BREW/opt/libmpc --with-isl=$BREW/opt/isl --with-zstd=$BREW/opt/zstd"
else
	GCC_DEP_ARGS=
fi

if [ ! -x "$PREFIX/bin/$TARGET-ld" ]; then
	echo "== binutils $BU_VER"
	rm -rf build-binutils && mkdir build-binutils && cd build-binutils
	"../binutils-$BU_VER/configure" --target=$TARGET --prefix="$PREFIX" \
		--with-sysroot="$SYSROOT" \
		--disable-nls --disable-multilib --disable-werror \
		--disable-gdb --disable-gdbserver --disable-sim --disable-gprofng --disable-gold \
		--enable-ld=default --enable-plugins --enable-threads \
		--enable-deterministic-archives --enable-default-hash-style=gnu \
		--enable-relro --enable-default-execstack=no \
		--with-system-zlib --with-zstd \
		MAKEINFO=true > configure.log 2>&1 || { cat configure.log; exit 1; }
	"$MAKE" -j"$J" MAKEINFO=true > make.log 2>&1 || { tail -n 80 make.log; exit 1; }
	"$MAKE" install MAKEINFO=true > install.log 2>&1 || { tail -n 80 install.log; exit 1; }
	cd ..
fi

if [ ! -x "$PREFIX/bin/$TARGET-gcc" ]; then
	echo "== gcc $GCC_VER"
	rm -rf build-gcc && mkdir build-gcc && cd build-gcc
	"../gcc-$GCC_VER/configure" --target=$TARGET --prefix="$PREFIX" \
		--with-sysroot="$SYSROOT" \
		--enable-languages=c,c++,lto --enable-lto \
		--enable-checking=release --disable-fixed-point --disable-libstdcxx-pch \
		--disable-multilib --disable-nls --disable-werror --disable-symvers \
		--enable-__cxa_atexit --enable-default-pie --enable-default-ssp \
		--enable-linker-build-id \
		--with-arch=armv6kz --with-tune=arm1176jzf-s --with-fpu=vfpv2 --with-float=hard \
		--with-abi=aapcs-linux \
		--disable-libquadmath --disable-libssp --disable-libsanitizer --disable-libitm \
		--disable-libgomp --disable-libcc1 \
		--enable-shared --enable-threads --enable-tls --with-pic \
		--with-linker-hash-style=gnu --with-system-zlib \
		$GCC_DEP_ARGS \
		--with-pkgversion="N72 $GCC_VER" \
		MAKEINFO=true > configure.log 2>&1 || { cat configure.log; exit 1; }
	"$MAKE" -j"$J" MAKEINFO=true > make.log 2>&1 || { tail -n 80 make.log; exit 1; }
	"$MAKE" install-strip MAKEINFO=true > install.log 2>&1 || { tail -n 80 install.log; exit 1; }
	cd ..
fi

# This gcc's shared runtime out of the link path (see the head of this file).
L="$PREFIX/$TARGET/lib"
mkdir -p "$L/shared-$GCC_VER"
for f in "$L"/libstdc++.so* "$L"/libgcc_s.so* "$L"/libatomic.so* "$L"/*.la; do
	[ -e "$f" ] || [ -L "$f" ] || continue
	mv "$f" "$L/shared-$GCC_VER/"
done

"$PREFIX/bin/$TARGET-gcc" --version | head -1
"$PREFIX/bin/$TARGET-ld" --version | head -1
echo "installed in $PREFIX (the build tree $WORK can be deleted)"
