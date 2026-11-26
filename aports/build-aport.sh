#!/bin/sh
# SPDX-License-Identifier: MIT
# build-aport.sh NAME: build n72-alpine/aports/NAME for armhf in an Alpine
# armhf root (natively, under qemu-arm; run n72-binfmt first), signed with
# our key, into build/alpine/repo/armhf. Run in the n72-alpine container:
#   docker run --rm --privileged -v "$PWD":/work n72-alpine sh n72-alpine/aports/build-aport.sh bluez-alsa
set -e
NAME=${1:?usage: build-aport.sh NAME}
# (the aports beside this script; N72_OUT as in build.sh, for a trial build)
A=$(cd "$(dirname "$0")/.." && pwd)
W=/work; OUT=${N72_OUT:-$W/build/alpine}; V=3.24; R=/tmp/r
KEY=${N72_APK_KEY:-$W/local/n72-apk-key.rsa}; KEYNAME=n72-linux.rsa
mkdir -p $R/etc/apk/keys
cp /usr/share/apk/keys/armhf/*.pub $R/etc/apk/keys/
printf '%s\n' https://dl-cdn.alpinelinux.org/alpine/v$V/main https://dl-cdn.alpinelinux.org/alpine/v$V/community > $R/etc/apk/repositories
apk add -q -U --root $R --arch armhf --initdb --keys-dir $R/etc/apk/keys alpine-base alpine-sdk
cp /etc/resolv.conf $R/etc/
# abuild-apk wants its group (and root in it)
chroot $R sh -c 'getent group abuild >/dev/null || addgroup -S abuild; addgroup root abuild 2>/dev/null || true'

mount -t proc proc $R/proc; mount --rbind /dev $R/dev
trap 'umount -l $R/dev $R/proc 2>/dev/null' EXIT
# signing: our key, trusted in the root too
mkdir -p $R/root/.abuild
cp $KEY $R/root/.abuild/$KEYNAME
openssl rsa -in $KEY -pubout -out $R/root/.abuild/$KEYNAME.pub 2>/dev/null
cp $R/root/.abuild/$KEYNAME.pub $R/etc/apk/keys/
printf 'PACKAGER_PRIVKEY=/root/.abuild/%s\nPACKAGER="n72-alpine"\n' $KEYNAME > $R/root/.abuild/abuild.conf
rm -rf $R/build; mkdir -p $R/build/$NAME $R/out
cp -R $A/aports/$NAME/. $R/build/$NAME/
[ -d $OUT/src ] && mkdir -p $R/var/cache/distfiles && cp $OUT/src/*.tar.gz $R/var/cache/distfiles/ 2>/dev/null || true
chroot $R sh -c "cd /build/$NAME && abuild -F checksum && abuild -F -r -P /out"
mkdir -p $OUT/repo/armhf
cp $R/out/build/armhf/*.apk $OUT/repo/armhf/
cp $R/build/$NAME/APKBUILD $A/aports/$NAME/APKBUILD	# (with the checksums)
ls -l $R/out/build/armhf/
