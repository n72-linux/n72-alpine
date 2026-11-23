# n72-alpine

Alpine Linux (armhf: ARMv6, VFP, hard float, musl) for the iPod touch 2G's
Linux root on the NAND (`linux.img` on iOS's data volume). Our programs are
apk packages in a local repository, signed with a key that stays on the Mac.

Build environment: everything is compiled on the Mac (`toolchain/README.md`:
the cross GCC for userland, `toolchain/kernel.sh` and `toolchain/uboot.sh`
for the kernel and U-Boot). Only the packing steps (`build.sh packages root
image initramfs`, `aports/build-aport.sh`) still need Linux, for apk and
abuild: the `n72-alpine/docker` image, which holds no compiler any more.

    sh n72-alpine/build.sh                                  # compile, on the Mac
    docker build -t n72-alpine n72-alpine/docker
    docker run --rm --privileged n72-alpine n72-binfmt     # once per Docker VM boot
    docker run --rm -v ~/n72-linux:/work n72-alpine bash n72-alpine/build.sh packages root image initramfs

Output in `alpine-work/`: `repo/armhf/` (packages + APKINDEX),
`linux-root-alpine.strm.gz` (for `n72-img install`), `rootfs-alpine.tar.gz`.

## Packages

| Package | Contents |
| --- | --- |
| n72-base | OpenRC services: n72-usbnet (usb0; the rescue telnet when n72-debug switches it on), n72-wifi (power sequence around wpa_supplicant/udhcpc), n72-zram, n72-clock (USB host's HTTP Date as NTP fallback) |
| n72-gles | libn72gles as libEGL/libGLESv1_CM/libgbm (provides the so: names), headers |
| n72-ui | the launcher and its OpenRC service |
| n72-tools | n72-player and n72-video, n72tone (n72-ui's sound test), n72-img, n72-kexec; `amcdec`, the GStreamer decoder on the AMC audio coprocessor (/usr/lib/gstreamer-1.0/libgstamc.so) |
| n72-debug | bring-up: n72h264, n72mpvd, n72scale, n72shell, n72touch, n72vlayer, n72-vplane, n72amc, n72amcdec/enc/mix, the es1 GL demos; the passwordless root telnet on usb0 (its /etc/conf.d/n72-usbnet) and, while it is in build.sh's WORLD, the root shells on tty1 and ttySAC0 (/etc/inittab). In the image by default: a base image without it drops the name from WORLD |
| n72-firmware | touch, Wi-Fi, MBX, NAND sequencer and AMC codec firmware (apple/amc-*.bin, `tools/amc-fw-from-kext.py` from iOS's AppleAMC_r2) from this iPod's iOS. Local only, never published |

## Boot

`n72-alpine.itb` (Alpine-built kernel + N72 device tree + initramfs, 6.5 MB)
is what U-Boot takes over DFU. The initramfs (`initramfs/`, Alpine's
busybox, dropbear, kexec-tools, n72-img and the firmware) attaches linux.img
and `switch_root`s to its `/sbin/init` (busybox init -> OpenRC). `ramroot` on
the kernel command line, no image, or a failure keeps the RAM root: a rescue
system with telnet and SSH on usb0 (192.168.7.2) and nothing else, from
which `n72-img install` can rewrite linux.img.

## Device-tested (2026-11-12)

Installed from the rescue system (`n72-img install -f`, 66 MiB in 26 s) and
booted with `n72-alpine.itb` (the Alpine-built kernel). Works on Alpine:
OpenRC boot to the launcher, usb0 + SSH, Wi-Fi join/DHCP and `n72-wifi
off/on`, ALSA (CS42L58 card and mixer), BlueZ, DRM/V4L2 nodes, H.264 hardware
decoding (`n72h264 v4l2`, 150 pictures, 0 errors), zram, `apk add` over
Wi-Fi.

Open: n72-ui died once at the first boot inside musl's free()
(`lv_label_set_text` from `home_update`; mallocng traps on a corrupt chunk
header, glibc did not). Not reproduced since: manual runs, OpenRC starts,
clock jumps, a kexec reboot. It now runs under supervise-daemon (restarted
if it dies). Kernel has no SysV IPC, so syslog writes /tmp/messages instead
of a logread ring.
