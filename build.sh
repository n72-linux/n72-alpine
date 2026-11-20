#!/bin/bash
# Alpine Linux for the iPod touch 2G (N72): our programs as apk packages and
# the root file system for linux.img, built in the n72-alpine container
# (n72-alpine/docker). Everything happens inside one container run,
# so ownership, device nodes and setuid bits never pass through the Mac's
# file system; only the packages and the image stream are written back.
#
#   docker run --rm --privileged n72-alpine n72-binfmt      # once per Docker VM boot
#   docker run --rm -v ~/n72-linux:/work n72-alpine bash n72-alpine/build.sh [STEPS]
#
# STEPS (default: all): programs packages root image initramfs itb
#   programs  n72-gles, n72-ui and the device tools for armhf (musl, hard float)
#   packages  n72-base n72-gles n72-ui n72-tools n72-firmware n72-browser -> alpine-work/repo/armhf
#   root      Alpine + our packages + this iPod's settings (in the container)
#   image     ext4 of IMG_MIB (the size of linux.img on iOS), its install stream
#             -> alpine-work/linux-root-alpine.strm.gz, and the tree as
#             alpine-work/rootfs-alpine.tar.gz
#   initramfs the RAM root: finds linux.img and switch_roots to it, or stays
#             as a rescue system (USB telnet + SSH) -> alpine-work/initramfs-alpine.cpio.gz
#   itb       U-Boot FIT image: the Alpine-built kernel (linux-build-alpine),
#             the N72 device tree and the initramfs -> alpine-work/n72-alpine.itb
#
# Private inputs, beside the source trees and never in git: n72-apk-key.rsa
# (made on first use), n72-dropbear-host-key, n72-authorized_keys,
# n72-wpa_supplicant.conf, n72-firmware/, n72-ramboot/ios-dump/ (Apple's
# blobs: the n72-firmware package is for this iPod only, never published).
set -eo pipefail

W=/work
A="$W/n72-alpine"
OUT="$W/alpine-work"
REPO="$OUT/repo"
ARCH=armhf
ALPINE_VER=3.24
CROSS=armv6-alpine-linux-musleabihf-
CC=${CROSS}gcc
KHDR="$W/linux-build-alpine/usr/include"
IMG_MIB=${IMG_MIB:-2048}
N72_TZ=${N72_TZ:-UTC0}
T=/tmp/n72		# in the container, not on the Mac
STAGE="$T/stage"
ROOT="$T/root"
KEY="$W/n72-apk-key.rsa"
KEYNAME=n72-local.rsa.pub
STEPS="${*:-programs packages root image initramfs itb}"
VERSION="0.$(date -u +%Y%m%d).$((10#$(date -u +%H%M)))"

say() { printf '\n== %s\n' "$*"; }
has_step() { case " $STEPS " in *" $1 "*) return 0;; esac; return 1; }
mkdir -p "$OUT" "$T"

# ---------------------------------------------------------------- programs
TOOLS_OUT="$OUT/tools"
build_programs() {
	[ -f "$KHDR/linux/types.h" ] || { echo "no kernel headers in $KHDR (make O=../linux-build-alpine ARCH=arm headers)"; exit 1; }
	say "n72-gles"
	make -C "$W/n72-gles" clean >/dev/null
	make -C "$W/n72-gles" -j"$(nproc)" >/dev/null
	say "n72-ui"
	sh "$W/n72-ui/build.sh" | tail -1
	say "device tools"
	mkdir -p "$TOOLS_OUT"
	local f
	for f in video/n72h264 video/n72mpvd video/n72scale video/n72shell video/n72touch video/n72vlayer \
		 audio/n72tone audio/n72amc nand/n72-img; do
		$CC -O2 -static -Wall -idirafter "$KHDR" -o "$TOOLS_OUT/${f#*/}" \
			"$W/n72-ramboot/tools/$f.c" -lm 2>&1 | grep -E 'error' || true
		[ -x "$TOOLS_OUT/${f#*/}" ] || { echo "failed: $f"; exit 1; }
		${CROSS}strip "$TOOLS_OUT/${f#*/}"
	done
	# our own small tools (pkg/n72-tools/src)
	for f in "$A"/pkg/n72-tools/src/*.c; do
		$CC -O2 -static -Wall -idirafter "$KHDR" -o "$TOOLS_OUT/$(basename "$f" .c)" "$f"
		${CROSS}strip "$TOOLS_OUT/$(basename "$f" .c)"
	done
	# n72-player: GStreamer (linked against the system's, not static)
	say "n72-player"
	sysroot_gst
	$CC -O2 -Wall -idirafter "$KHDR" -o "$TOOLS_OUT/n72-player" "$A/pkg/n72-tools/player/n72-player.c" \
		$(PKG_CONFIG_SYSROOT_DIR=/sysroot PKG_CONFIG_LIBDIR=/sysroot/usr/lib/pkgconfig:/sysroot/usr/share/pkgconfig \
		  pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-allocators-1.0 libdrm)
	${CROSS}strip "$TOOLS_OUT/n72-player"
	# amcdec: GStreamer decoder on the AMC audio coprocessor (/dev/amc)
	say "gst-amc"
	mkdir -p "$OUT/gst-amc"
	$CC -O2 -Wall -fPIC -shared -idirafter "$KHDR" -o "$OUT/gst-amc/libgstamc.so" "$A/pkg/n72-tools/gst/gstamcdec.c" \
		$(PKG_CONFIG_SYSROOT_DIR=/sysroot PKG_CONFIG_LIBDIR=/sysroot/usr/lib/pkgconfig:/sysroot/usr/share/pkgconfig \
		  pkg-config --cflags --libs gstreamer-1.0 gstreamer-base-1.0 gstreamer-audio-1.0 fdk-aac libmpg123)
	${CROSS}strip "$OUT/gst-amc/libgstamc.so"
	ls "$TOOLS_OUT"
}

# GStreamer's headers in the cross sysroot: Alpine's gstreamer-dev and our
# lean gst-plugins-base-dev (Alpine's pulls in Mesa); packages cached in
# alpine-work/apk-cache, so later builds need no network.
sysroot_gst() {
	[ -f /sysroot/usr/lib/pkgconfig/gstreamer-video-1.0.pc ] && [ -f /sysroot/usr/lib/pkgconfig/fdk-aac.pc ] && return 0
	mkdir -p "$OUT/apk-cache"
	# Offline first: the cached packages unpacked as they are. (apk's
	# --no-network solve fails once the cached index has moved past the
	# cached packages, and a download needs the user's OK.)
	mkdir -p /sysroot
	for f in "$OUT"/apk-cache/*.apk; do tar -xzf "$f" -C /sysroot 2>/dev/null || true; done
	[ -f /sysroot/usr/lib/pkgconfig/gstreamer-video-1.0.pc ] && [ -f /sysroot/usr/lib/pkgconfig/fdk-aac.pc ] && return 0
	[ "$N72_ALLOW_DOWNLOAD" = 1 ] ||
		{ echo "sysroot_gst: the cached packages are not enough; N72_ALLOW_DOWNLOAD=1 fetches from the Alpine mirror"; exit 1; }
	apk add --root /sysroot --arch armhf --no-scripts --cache-dir "$OUT/apk-cache" \
		--keys-dir /usr/share/apk/keys/armhf --allow-untrusted \
		--repository "$REPO" -X https://dl-cdn.alpinelinux.org/alpine/v3.24/main \
		-X https://dl-cdn.alpinelinux.org/alpine/v3.24/community \
		gstreamer-dev gst-plugins-base-dev fdk-aac-dev mpg123-dev >/dev/null
}

# ---------------------------------------------------------------- packages
stage_pkg() {	# stage_pkg NAME: fill $STAGE/NAME with the package's files
	local n="$1" d="$STAGE/$1"
	rm -rf "$d"; mkdir -p "$d"
	[ -d "$A/pkg/$n/files" ] && cp -a "$A/pkg/$n/files/." "$d/"
	case "$n" in
	n72-gles)
		make -C "$W/n72-gles" install DESTDIR="$d" PREFIX=/usr >/dev/null
		mkdir -p "$d/usr/bin"
		local x
		for x in es1tri es1cube es1gears es1pixmap es1blendz es1gbm es1gbm.so; do
			[ -x "$W/n72-gles/bin/$x" ] && install -m 0755 "$W/n72-gles/bin/$x" "$d/usr/bin/"
		done ;;
	n72-ui)
		install -Dm 0755 "$W/n72-ui-build/n72-ui" "$d/usr/bin/n72-ui"
		mkdir -p "$d/usr/share/n72-ui/apps"
		for f in "$W"/n72-ui/apps/*.app; do	# (built-in manifests, if any)
			[ -f "$f" ] && install -m 0644 "$f" "$d/usr/share/n72-ui/apps/"
		done
		# a demo clip for Files (root/Videos/Demo.mp4), if there is one (not in git): MP4, for
		# n72-video (a raw .h264 stream has no timing)
		[ -f "$W/n72-ramboot/tools/video/demo.mp4" ] &&
			install -m 0644 "$W/n72-ramboot/tools/video/demo.mp4" "$d/usr/share/n72-ui/demo.mp4"
		;;
	n72-browser)
		# n72-browser/build.sh (run first) cross-builds it: NetSurf + our front end
		[ -x "$W/n72-browser-build/out/n72/usr/bin/netsurf-n72" ] ||
			{ echo "no browser build: sh n72-browser/build.sh"; exit 1; }
		cp -a "$W/n72-browser-build/out/n72/." "$d/" ;;
	n72-tools)
		mkdir -p "$d/usr/bin"
		install -m 0755 "$TOOLS_OUT"/* "$d/usr/bin/"
		mkdir -p "$d/usr/lib/gstreamer-1.0"
		install -m 0755 "$OUT/gst-amc/libgstamc.so" "$d/usr/lib/gstreamer-1.0/" ;;
	n72-firmware)
		local dump="$W/n72-ramboot/ios-dump" fw="$d/lib/firmware"
		mkdir -p "$fw/apple" "$fw/brcm"
		install -m 0644 "$dump/firmware/multitouch/Z2F53-0x0051.bin" "$fw/apple/z2-n72.bin"
		install -m 0644 "$dump/multi-touch-calibration.bin" "$fw/apple/z2-n72-cal.bin"
		install -m 0644 "$dump/firmware/wifi/4325b0/default.bin" "$fw/brcm/brcmfmac4325-sdio.bin"
		install -m 0644 "$dump/firmware/wifi/4325b0/bcm94325sdgmdl2.txt" "$fw/brcm/brcmfmac4325-sdio.txt"
		cp -R "$W/n72-firmware/apple-mbx" "$W/n72-firmware/s5l8720-fmss" "$fw/"
		# AMC audio coprocessor codecs, placed for the SRAM (s5l8720-amc)
		python3 -I "$A/tools/amc-fw-from-kext.py" \
			"$dump/AppleAMC_r2/kext.bin" "$fw/apple" >/dev/null
		# Bluetooth: Apple's patch for the BCM4325D0 (without it A2DP stalls)
		python3 -I "$A/tools/bt-patch-from-bluetool.py" \
			"$dump/system/usr-sbin/BlueTool" "$fw/brcm/BCM.apple,n72.hcd" >/dev/null ;;
	esac
	chown -R 0:0 "$d"
}

mkpkg() {	# mkpkg NAME DESCRIPTION [extra -I fields...]
	local n="$1" desc="$2"; shift 2
	stage_pkg "$n"
	apk mkpkg --sign-key "$KEY" -F "$STAGE/$n" -o "$REPO/$ARCH/$n-$VERSION-r0.apk" \
		-I "name:$n" -I "version:$VERSION-r0" -I "arch:$ARCH" -I "description:$desc" \
		-I "license:custom" -I "origin:$n" -I "url:local" "$@"
	echo "$n-$VERSION-r0"
}

build_packages() {
	if [ ! -f "$KEY" ]; then
		say "new signing key $KEY"
		openssl genrsa -out "$KEY" 2048 2>/dev/null
		chmod 0600 "$KEY"
	fi
	openssl rsa -in "$KEY" -pubout -out "$OUT/$KEYNAME" 2>/dev/null
	mkdir -p "$REPO/$ARCH"
	rm -f "$REPO/$ARCH"/n72-*.apk	# (aports/ builds stay: build-aport.sh)
	say "packages $VERSION"
	mkpkg n72-gles "OpenGL ES 1.1, EGL and GBM on the N72's PowerVR MBX Lite" \
		-I "provides:so:libEGL.so.1=1 so:libGLESv1_CM.so.1=1 so:libgbm.so.1=1 so:libn72gles.so.1=1" \
		-I "provider-priority:100" \
		-I "depends:so:libc.musl-armhf.so.1"
	mkpkg n72-ui "Touch launcher for the iPod touch 2G" \
		-I "depends:openrc n72-tools n72-yt gst-plugins-bad>=1.28.3-r51"
	mkpkg n72-tools "iPod touch 2G tools: video player, decoder and display tests, audio, NAND image" \
		-I "depends:kexec-tools gstreamer libdrm gst-plugins-base gst-plugins-good gst-plugins-bad fdk-aac mpg123-libs"
	mkpkg n72-browser "Web browser for the iPod touch 2G (NetSurf with a touch front end)" \
		-I "depends:libcurl libpng libjpeg-turbo libwebp expat freetype font-dejavu ca-certificates-bundle curl"
	mkpkg n72-firmware "Firmware for the iPod touch 2G (from this device's iOS; local only)"
	mkpkg n72-base "iPod touch 2G: services (USB networking, Wi-Fi, zram, clock)" \
		-I "depends:openrc busybox-extras iproute2-minimal wpa_supplicant wpa_supplicant-openrc iw alsa-utils n72-firmware"
	# apk v3 index (signed), under the name apk looks for in a repository
	mkdir -p "$T/keys" && cp "$OUT/$KEYNAME" "$T/keys/"
	(cd "$REPO/$ARCH" && apk mkndx --keys-dir "$T/keys" --sign-key "$KEY" -d "n72 local" \
		-o APKINDEX.tar.gz *.apk)
	# apk fetches a package from <repo>/<its arch>/: noarch subpackages
	# (*-openrc, *-doc of aports/ builds) sit in armhf/ as well
	ln -sfn "$ARCH" "$REPO/noarch"
	ls -l "$REPO/$ARCH"
}

# -------------------------------------------------------------------- root
WORLD="alpine-base busybox-mdev-openrc busybox-extras iproute2-minimal
	dropbear dropbear-openrc wpa_supplicant wpa_supplicant-openrc iw
	chrony chrony-openrc alsa-utils alsa-lib kexec-tools e2fsprogs
	bluez bluez-openrc dbus dbus-openrc bluez-alsa bluez-alsa-openrc bluez-alsa-utils
	n72-base n72-gles n72-ui n72-tools n72-firmware n72-browser"

build_root() {
	say "root: Alpine $ALPINE_VER $ARCH"
	# apk runs the packages' scripts in the root: armhf programs need qemu-arm
	"$TOOLS_OUT/n72-img" --help >/dev/null 2>&1; [ $? -ne 126 ] ||
		{ echo "armhf programs do not run: docker run --rm --privileged n72-alpine n72-binfmt"; exit 1; }
	rm -rf "$ROOT"; mkdir -p "$ROOT/etc/apk/keys"
	cp /usr/share/apk/keys/$ARCH/*.pub "$ROOT/etc/apk/keys/"
	cp "$OUT/$KEYNAME" "$ROOT/etc/apk/keys/"
	printf '%s\n' "https://dl-cdn.alpinelinux.org/alpine/v$ALPINE_VER/main" \
		"https://dl-cdn.alpinelinux.org/alpine/v$ALPINE_VER/community" > "$ROOT/etc/apk/repositories"
	echo "$ARCH" > "$ROOT/etc/apk/arch"
	# shellcheck disable=SC2086
	apk add -q -U --root "$ROOT" --arch "$ARCH" --initdb --keys-dir "$ROOT/etc/apk/keys" \
		--repository "$REPO" $WORLD
	configure_root
	echo "$(du -sh "$ROOT" | cut -f1) in $(find "$ROOT" | wc -l) files"
}

rc_add() {	# rc_add RUNLEVEL SERVICE...
	local l="$1" s; shift
	for s in "$@"; do
		[ -e "$ROOT/etc/init.d/$s" ] || { echo "no service $s"; exit 1; }
		ln -sf "/etc/init.d/$s" "$ROOT/etc/runlevels/$l/$s"
	done
}

configure_root() {
	say "root: settings"
	local R="$ROOT"
	echo ipod-n72 > "$R/etc/hostname"
	printf '127.0.0.1\tlocalhost ipod-n72\n::1\t\tlocalhost\n' > "$R/etc/hosts"
	echo "$N72_TZ" > "$R/etc/TZ"
	cat > "$R/etc/fstab" <<-'EOF'
	# The root is linux.img on iOS's data volume, attached and mounted by the
	# initramfs (/dev/nandlinux); no fsck while it is mounted.
	# /tmp is capped at 16 MiB: the tmpfs default is half of the 113 MiB of
	# RAM, and filling it starved the device into a hang.
	/dev/nandlinux	/	ext4	noatime,commit=15,errors=remount-ro	0 0
	tmpfs		/tmp	tmpfs	mode=1777,nosuid,nodev,size=16m		0 0
	EOF
	# root shells on the screen's console and the dock UART, as before
	cat > "$R/etc/inittab" <<-'EOF'
	::sysinit:/sbin/openrc sysinit
	::sysinit:/sbin/openrc boot
	::wait:/sbin/openrc default
	tty1::respawn:/bin/sh
	ttySAC0::respawn:/bin/sh
	::ctrlaltdel:/sbin/reboot
	::shutdown:/sbin/openrc shutdown
	EOF
	cat > "$R/etc/motd" <<-'EOF'
	iPod touch (2nd generation), Alpine Linux. apk add to install software.
	EOF
	date -u +"n72 Alpine root image, built %Y-%m-%d %H:%M UTC" > "$R/etc/n72-rootimg"

	# services
	rc_add sysinit devfs dmesg mdev
	rc_add boot bootmisc hostname hwclock sysctl syslog seedrng localmount loopback n72-zram
	rc_add default n72-usbnet dropbear n72-wifi n72-clock chronyd dbus bluetooth bluealsa n72-audio-route n72-ui local
	rc_add shutdown killprocs savecache mount-ro
	sed -i 's/^#\?clock=.*/clock="UTC"/' "$R/etc/conf.d/hwclock"
	# the system log in RAM (/tmp), not on the flash; a logread ring (-C)
	# would need SysV IPC, which the kernel does not have
	echo 'SYSLOGD_OPTS="-t -O /tmp/messages -s 256 -b 1"' > "$R/etc/conf.d/syslog"
	# no NTP wait at boot; chrony steps the clock once a server answers
	sed -i 's/^rtcsync/#rtcsync/' "$R/etc/chrony/chrony.conf"
	# OpenRC: no parallel start (one core), no cgroups (kernel has none)
	sed -i 's/^#\?rc_cgroup_mode=.*/rc_cgroup_mode="none"/; s/^#\?rc_controller_cgroups=.*/rc_controller_cgroups="NO"/' "$R/etc/rc.conf"

	# Bluetooth: pairable whenever on (n72-ui pairs with bluetoothctl's
	# no-input agent); A2DP through bluez-alsa (our build, aports/bluez-alsa:
	# Alpine's crashes at start-up under OpenRC)
	sed -i 's/^#AlwaysPairable = false/AlwaysPairable = true/' "$R/etc/bluetooth/main.conf"

	# Files (n72-ui) starts in root's home: the usual folders, the demo clip
	mkdir -p "$R/root/Videos" "$R/root/Music" "$R/root/Pictures"
	[ -f "$R/usr/share/n72-ui/demo.mp4" ] && ln -sf /usr/share/n72-ui/demo.mp4 "$R/root/Videos/Demo.mp4"

	# SSH: keys only
	echo 'DROPBEAR_OPTS="-s"' > "$R/etc/conf.d/dropbear"
	mkdir -p "$R/etc/dropbear"
	[ -f "$W/n72-dropbear-host-key" ] &&
		install -m 0600 "$W/n72-dropbear-host-key" "$R/etc/dropbear/dropbear_ed25519_host_key"
	if [ -f "$W/n72-authorized_keys" ]; then
		install -d -m 0700 "$R/root/.ssh"
		install -m 0600 "$W/n72-authorized_keys" "$R/root/.ssh/authorized_keys"
	fi

	# Wi-Fi: this iPod's networks; networks added in Settings are saved
	echo 'wpa_supplicant_args="-i wlan0 -D nl80211,wext"' > "$R/etc/conf.d/wpa_supplicant"
	if [ -f "$W/n72-wpa_supplicant.conf" ]; then
		install -Dm 0600 "$W/n72-wpa_supplicant.conf" "$R/etc/wpa_supplicant/wpa_supplicant.conf"
		sed -i 's/^update_config=.*/update_config=1/' "$R/etc/wpa_supplicant/wpa_supplicant.conf"
		grep -q '^update_config=' "$R/etc/wpa_supplicant/wpa_supplicant.conf" ||
			sed -i '1a update_config=1' "$R/etc/wpa_supplicant/wpa_supplicant.conf"
	fi
}

# ------------------------------------------------------------------- image
build_image() {
	say "image: ext4, $IMG_MIB MiB"
	[ -x "$ROOT/sbin/init" ] || { echo "no root in $ROOT (step root first, same run)"; exit 1; }
	(cd "$ROOT" && tar -czf "$OUT/rootfs-alpine.tar.gz" --numeric-owner .)
	rm -f "$T/img"; truncate -s "${IMG_MIB}M" "$T/img"
	# as build-rootimg-n72.sh: the journal is not zeroed (nothing reads a block
	# of it before writing it), the inode tables are
	mke2fs -q -t ext4 -L n72root -m 1 -N 65536 -J size=16 \
		-E lazy_itable_init=0,lazy_journal_init=1,nodiscard,root_owner=0:0 \
		-d "$ROOT" "$T/img"
	e2fsck -fn "$T/img" > "$T/fsck" 2>&1 || { cat "$T/fsck"; exit 1; }
	dumpe2fs "$T/img" > "$T/dump" 2>/dev/null
	debugfs -R "stat <8>" "$T/img" > "$T/journal" 2>/dev/null || true
	python3 "$W/linux-s5l87xx/freemyipod/mkstream-n72.py" "$T/img" "$T/dump" "$T/journal" | gzip -6 \
		> "$OUT/linux-root-alpine.strm.gz"
	ls -l "$OUT/linux-root-alpine.strm.gz" "$OUT/rootfs-alpine.tar.gz"
}

# --------------------------------------------------------------- initramfs
build_initramfs() {
	say "initramfs (rescue system)"
	local I="$T/initramfs"
	rm -rf "$I"; mkdir -p "$I/etc/apk/keys"
	cp /usr/share/apk/keys/$ARCH/*.pub "$I/etc/apk/keys/"
	echo "$ARCH" > "$I/etc/apk/arch"
	apk add -q -U --root "$I" --arch "$ARCH" --initdb --keys-dir "$I/etc/apk/keys" \
		--repository "https://dl-cdn.alpinelinux.org/alpine/v$ALPINE_VER/main" \
		--repository "https://dl-cdn.alpinelinux.org/alpine/v$ALPINE_VER/community" \
		busybox busybox-extras dropbear kexec-tools
	# no package database in RAM: this is not a system to apk add to
	rm -rf "$I/etc/apk" "$I/lib/apk" "$I/var/cache" "$I/usr/share/apk" "$I/usr/share/man"
	cp -a "$A/initramfs/." "$I/"
	mkdir -p "$I/proc" "$I/sys" "$I/dev" "$I/tmp" "$I/run" "$I/root" "$I/mnt" "$I/newroot"
	install -m 0755 "$TOOLS_OUT/n72-img" "$I/usr/bin/n72-img"
	install -m 0755 "$A/pkg/n72-tools/files/usr/sbin/n72-kexec" "$I/usr/sbin/n72-kexec"
	# firmware the kernel loads before the switch (touch, NAND sequencer, MBX, Wi-Fi)
	stage_pkg n72-firmware
	cp -a "$STAGE/n72-firmware/lib/firmware" "$I/lib/"
	echo "root:x:0:0:root:/root:/bin/sh" > "$I/etc/passwd"
	echo "root:x:0:" > "$I/etc/group"
	echo "/bin/sh" > "$I/etc/shells"
	mkdir -p "$I/etc/dropbear"
	[ -f "$W/n72-dropbear-host-key" ] &&
		install -m 0600 "$W/n72-dropbear-host-key" "$I/etc/dropbear/dropbear_ed25519_host_key"
	if [ -f "$W/n72-authorized_keys" ]; then
		install -d -m 0700 "$I/root/.ssh"
		install -m 0600 "$W/n72-authorized_keys" "$I/root/.ssh/authorized_keys"
	fi
	chown -R 0:0 "$I"
	(cd "$I" && find . | cpio -o -H newc --quiet | gzip -9) > "$OUT/initramfs-alpine.cpio.gz"
	echo "$(du -sh "$I" | cut -f1) -> $(stat -c %s "$OUT/initramfs-alpine.cpio.gz") bytes"
}

# --------------------------------------------------------------------- itb
build_itb() {
	say "itb"
	local K="$W/linux-build-alpine/arch/arm/boot" D="$T/itb"
	[ -f "$K/zImage" ] || { echo "no $K/zImage: build the kernel first"; exit 1; }
	rm -rf "$D"; mkdir -p "$D"
	cp "$K/zImage" "$D/zImage-n72"
	cp "$K/dts/samsung/s5l8720-n72.dtb" "$D/s5l8720-n72.dtb"
	cp "$OUT/initramfs-alpine.cpio.gz" "$D/initramfs-n72.cpio.gz"
	cp "$W/linux-s5l87xx/freemyipod/kernel_fdt_n72.its" "$D/"
	(cd "$D" && mkimage -f kernel_fdt_n72.its "$OUT/n72-alpine.itb" >/dev/null)
	local n; n=$(stat -c %s "$OUT/n72-alpine.itb")
	echo "n72-alpine.itb: $n bytes (U-Boot's DFU limit: 16777216)"
	[ "$n" -lt 16777216 ] || { echo "too big for DFU"; exit 1; }
	# what n72-kexec fetches, beside the itb
	cp "$D/zImage-n72" "$D/s5l8720-n72.dtb" "$OUT/"
}

has_step programs && build_programs
has_step packages && build_packages
has_step root && build_root
has_step image && build_image
has_step initramfs && build_initramfs
has_step itb && build_itb
true
