# SPDX-License-Identifier: MIT
set -e
OUT=/work/alpine-work
apk add --root /sysroot --arch armhf --no-scripts --no-network --cache-dir "$OUT/apk-cache" \
	--keys-dir /usr/share/apk/keys/armhf --allow-untrusted --repository "$OUT/repo" \
	-X https://dl-cdn.alpinelinux.org/alpine/v3.24/main -X https://dl-cdn.alpinelinux.org/alpine/v3.24/community \
	alsa-lib-dev >/dev/null
armv6-alpine-linux-musleabihf-gcc -O2 -Wall -idirafter /work/linux-build-alpine/usr/include -o $OUT/synctime/synctime $OUT/synctime/synctime.c $OUT/synctime/card.c \
	$(PKG_CONFIG_SYSROOT_DIR=/sysroot PKG_CONFIG_LIBDIR=/sysroot/usr/lib/pkgconfig:/sysroot/usr/share/pkgconfig pkg-config --cflags --libs alsa)
ls -la $OUT/synctime/synctime
