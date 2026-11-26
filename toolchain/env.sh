# SPDX-License-Identifier: MIT
# Source this to build for the iPod touch 2G on the Mac (sh, bash or zsh):
#   . n72-alpine/toolchain/env.sh
#
# Puts on PATH:
#   armv6-alpine-linux-musleabihf-gcc, -g++, -ar, -ld, ...   GNU gcc + binutils
#       (toolchain/gcc-*: built by build-toolchain.sh) -- the default compiler
#   armv6-alpine-linux-musleabihf-clang, -clang++             Homebrew clang + lld,
#       for what gcc cannot build and for the clang-profiled builds (bin/)
#   arm-none-eabi-gcc                                         Homebrew's, kernel and U-Boot
# and sets CROSS, N72_SYSROOT and pkg-config's view of the sysroot.
# N72_CC=clang selects clang in our build scripts and Makefiles.
if [ -n "$BASH_SOURCE" ]; then _n72_self=$BASH_SOURCE
elif [ -n "$ZSH_VERSION" ]; then _n72_self=${(%):-%x}
else _n72_self=${N72_ENV:-n72-alpine/toolchain/env.sh}; fi
N72_TCDIR=$(cd "$(dirname "$_n72_self")" && pwd)
N72_W=$(cd "$N72_TCDIR/../.." && pwd)
unset _n72_self
N72_GCC_VER=${N72_GCC_VER:-16.2.0}
N72_TC=${N72_TC:-$N72_W/toolchain/gcc-$N72_GCC_VER}
N72_SYSROOT=${N72_SYSROOT:-$N72_W/build/alpine/sysroot-armhf}
N72_BREW=${HOMEBREW_PREFIX:-/opt/homebrew}
CROSS=armv6-alpine-linux-musleabihf-
case ":$PATH:" in
*":$N72_TC/bin:"*) ;;
*) PATH="$N72_TC/bin:$N72_TCDIR/bin:$PATH" ;;
esac
# Homebrew (gmake, gsed, pkg-config, arm-none-eabi-gcc) after what is there
# already, not ahead of it: it has a rustc of its own, without our target
case ":$PATH:" in
*":$N72_BREW/bin:"*) ;;
*) PATH="$PATH:$N72_BREW/bin" ;;
esac
PKG_CONFIG_SYSROOT_DIR=$N72_SYSROOT
PKG_CONFIG_LIBDIR=$N72_SYSROOT/usr/lib/pkgconfig:$N72_SYSROOT/usr/share/pkgconfig
export N72_W N72_TC N72_TCDIR N72_SYSROOT CROSS PATH PKG_CONFIG_SYSROOT_DIR PKG_CONFIG_LIBDIR
[ -x "$N72_TC/bin/${CROSS}gcc" ] || echo "n72 env: no gcc in $N72_TC (sh n72-alpine/toolchain/build-toolchain.sh)" >&2
