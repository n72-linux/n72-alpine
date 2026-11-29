#!/bin/sh
# SPDX-License-Identifier: MIT
# Populate build/alpine/sysroot-armhf (or N72_SYSROOT) inside an Alpine 3.24
# container for Linux CI cross-builds. Usage:
#   sh n72-alpine/toolchain/ci-sysroot.sh [EXTRA_APK_PKG...]
set -eu
W=$(cd "$(dirname "$0")/../.." && pwd)
A=$W/n72-alpine
SYSROOT=${N72_SYSROOT:-$W/build/alpine/sysroot-armhf}
ALPINE_VER=${ALPINE_VER:-3.24}

mkdir -p "$SYSROOT/etc/apk/keys"
cp /usr/share/apk/keys/armhf/*.pub "$SYSROOT/etc/apk/keys/" 2>/dev/null || true
PUB="$A/pkg/n72-base/files/etc/apk/keys/n72-linux.rsa.pub"
[ -f "$PUB" ] && cp "$PUB" "$SYSROOT/etc/apk/keys/"

{
	printf '%s\n' "https://dl-cdn.alpinelinux.org/alpine/v$ALPINE_VER/main"
	printf '%s\n' "https://dl-cdn.alpinelinux.org/alpine/v$ALPINE_VER/community"
	[ "${N72_SYSROOT_WITH_N72_REPO:-0}" = 1 ] && printf '%s\n' "${N72_PKG_REPO:-https://n72-linux.github.io/packages/v$ALPINE_VER}"
} > "$SYSROOT/etc/apk/repositories"
echo armhf > "$SYSROOT/etc/apk/arch"

apk add -q -U --root "$SYSROOT" --arch armhf --initdb --no-scripts \
	--keys-dir "$SYSROOT/etc/apk/keys" \
	musl-dev gcc libgcc libstdc++ libstdc++-dev linux-headers "$@"
