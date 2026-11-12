# n72-alpine

Alpine Linux (armhf: ARMv6, VFP, hard float, musl) for the iPod touch 2G's
Linux root on the NAND (`linux.img` on iOS's data volume). Our programs are
apk packages in a local repository, signed with a key that stays on the Mac.

Build environment: `n72-alpine/docker` (image `n72-alpine`), native
aarch64 Alpine on the Mac. The kernel and U-Boot build there too, with
`arm-none-eabi-gcc`; userland is cross-built with clang/lld against an armhf
sysroot (`armv6-alpine-linux-musleabihf-gcc`).

    docker build -t n72-alpine n72-alpine/docker
    docker run --rm --privileged n72-alpine n72-binfmt     # once per Docker VM boot
    docker run --rm -v ~/n72-linux:/work n72-alpine bash n72-alpine/build.sh

Output in `alpine-work/`: `repo/armhf/` (packages + APKINDEX),
`linux-root-alpine.strm.gz` (for `n72-img install`), `rootfs-alpine.tar.gz`.

## Packages

| Package | Contents |
| --- | --- |
| n72-base | OpenRC services: n72-usbnet (usb0 + rescue telnet), n72-wifi (power sequence around wpa_supplicant/udhcpc), n72-zram, n72-clock (USB host's HTTP Date as NTP fallback) |
| n72-gles | libn72gles as libEGL/libGLESv1_CM/libgbm (provides the so: names), headers, demos |
| n72-ui | the launcher and its OpenRC service |
| n72-tools | n72h264, n72mpvd, n72scale, n72shell, n72touch, n72vlayer, n72tone, n72-img, n72-kexec |
| n72-firmware | touch, Wi-Fi, MBX and NAND sequencer firmware from this iPod's iOS. Local only, never published |

## Boot

`n72-alpine.itb` (Alpine-built kernel + N72 device tree + initramfs, 6.5 MB)
is what U-Boot takes over DFU. The initramfs (`initramfs/`, Alpine's
busybox, dropbear, kexec-tools, n72-img and the firmware) attaches linux.img
and `switch_root`s to its `/sbin/init` (busybox init -> OpenRC). `ramroot` on
the kernel command line, no image, or a failure keeps the RAM root: a rescue
system with telnet and SSH on usb0 (192.168.7.2) and nothing else, from
which `n72-img install` can rewrite linux.img.
