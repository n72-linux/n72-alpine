# n72-alpine

Alpine Linux (armhf: ARMv6, VFP, hard float, musl) for the iPod touch 2G's
Linux root on the NAND (`linux.img` on iOS's data volume). Our programs are
apk packages in a local repository, signed with a key that stays on the Mac.

Build environment: everything is compiled on the Mac (`toolchain/README.md`:
the cross GCC for userland, `toolchain/kernel.sh` and `toolchain/uboot.sh`
for the kernel and U-Boot). Only the packing steps (`build.sh packages root
image initramfs`, `aports/build-aport.sh`) still need Linux, for apk and
abuild: the `n72-alpine/docker` image, which holds no compiler any more.

    bash n72-alpine/build.sh                                # compile, on the Mac
    docker build -t n72-alpine n72-alpine/docker
    docker run --rm --privileged n72-alpine n72-binfmt     # once per Docker VM boot
    docker run --rm -v "$PWD":/work -e N72_FIRMWARE_MODE=none \
        n72-alpine bash n72-alpine/build.sh packages root image initramfs

`N72_FIRMWARE_MODE=none` (default) builds firmware-free `-base` images under
`build/alpine/`: `repo/armhf/` (packages + `APKINDEX`),
`linux-root-alpine-base.strm.gz` (for `n72-img install`),
`rootfs-alpine-base.tar.gz`, and `initramfs-base.cpio.gz`. Set
`N72_FIRMWARE_MODE=local` to include `local/firmware/` (`n72-firmware`) and
`local/n72-authorized_keys` (`linux-root-alpine.strm.gz`,
`rootfs-alpine.tar.gz`, `initramfs-alpine.cpio.gz`). For full stack
installation and documentation, see [n72-linux](https://github.com/n72-linux/n72-linux).

## Packages

| Package | Contents |
| --- | --- |
| n72-base | OpenRC services: n72-usbnet / n72-usb (`usb0` networking or MTP via `umtprd`), n72-wifi (power sequence around wpa_supplicant/udhcpc), n72-zram, n72-audio-route (Bluetooth A2DP vs local ALSA switching), and BusyBox `watchdog` (`boot` runlevel, 10 s ping / 30 s timeout on `/dev/watchdog`; stopped automatically by `n72-kexec`) |
| n72-gles | libn72gles as libEGL/libGLESv1_CM/libgbm (provides the so: names), headers |
| n72-ui | the launcher and its OpenRC service |
| n72-browser | NetSurf 3.11 touch browser (`netsurf-n72`) |
| n72-tools | n72-player and n72-video, n72tone (n72-ui's sound test), n72-img; `amcdec`, the GStreamer decoder on the AMC audio coprocessor (/usr/lib/gstreamer-1.0/libgstamc.so) |
| n72-retro | *(optional single-package target)* RetroArch + GPL-compatible cores (`apk-gpl` / `kit-gpl`) |
| n72-touchhle | *(optional single-package target)* Native ARMv6 `touchHLE` runtime |
| n72-debug | opt-in (`N72_DEBUG=1`): n72h264, n72mpvd, n72scale, n72shell, n72touch, n72vlayer, n72-vplane, n72amc, n72amcdec/enc/mix, the es1 GL demos, n72-kexec, n72-clock, n72-telnet (passwordless root telnet on usb0), and root shells on tty1 and ttySAC0 (/etc/inittab). Omitted from default WORLD (set `N72_DEBUG=1` or add `n72-debug` manually; `N72_FIRMWARE_MODE=local` requires `local/n72-authorized_keys` for SSH login unless `n72-debug` is added) |
| n72-firmware | *(local only, never published, requires `N72_FIRMWARE_MODE=local`)* touch, Wi-Fi, MBX, NAND sequencer, AMC codec firmware (`apple/amc-*.bin` via `tools/amc-fw-from-kext.py`), and Bluetooth HCD patch (`brcm/BCM.apple,n72.hcd` via `tools/bt-patch-from-bluetool.py`) or extracted via `n72-install extract` |

## USB modes

The `n72-usbnet` OpenRC service delegates to `/usr/sbin/n72-usb`, which manages a switchable ConfigFS USB gadget (`net` or `mtp`, default `net`):

- **`net` (USB networking):** CDC ECM (`usb0` at `192.168.7.2`, host `192.168.7.1`, `0x0525:0xa4a1`, fixed MACs `02:72:00:00:00:01` / `02:72:00:00:00:02`).
- **`mtp` (file transfer):** FunctionFS (`/dev/ffs-mtp`) + `umtprd` configured via `/etc/umtprd/umtprd.conf` (`0x1d6b:0x0100`, exposing `/` read-write). Failures during MTP bring-up fall back to `net`.

Switch from the device UI (**Settings > USB**) or CLI (`n72-usb set net|mtp`, `n72-usb status`). The selected mode persists in `/var/lib/n72/usb-mode` and the active state is published in `/run/n72-usb`. Requires `CONFIG_USB_CONFIGFS`, `CONFIG_USB_CONFIGFS_ECM`, `CONFIG_USB_CONFIGFS_F_FS`, and `CONFIG_POSIX_MQUEUE` in the kernel (replacing legacy `CONFIG_USB_ETH`). Linux and Windows mount MTP natively; macOS requires an MTP client (e.g. OpenMTP, MacDroid, or `libmtp`).

## Boot

`n72-alpine.itb` (Mac-built kernel via `toolchain/kernel.sh` + N72 device tree +
initramfs, ~6.7 MB for `initramfs-base.cpio.gz` or ~7.0 MB with local firmware)
is what U-Boot takes over DFU. The initramfs (`initramfs/`, Alpine's
busybox, busybox-extras, dropbear, kexec-tools, n72-kexec, n72-img, plus
`/lib/firmware` when `N72_FIRMWARE_MODE=local`) attaches `linux.img`
and `switch_root`s to its `/sbin/init` (busybox init -> OpenRC). `ramroot` on
the kernel command line, no image, or a failure keeps the RAM root: a rescue
system that always binds CDC ECM `usb0` (`192.168.7.2`) via ConfigFS with
telnet and SSH (regardless of the persisted USB mode) and nothing else, from
which `n72-img install` can rewrite linux.img.

## Device verification

Installed from the rescue system (`n72-img install -f`, 66 MiB in 26 s) and
booted with `n72-alpine.itb`. Works on Alpine:
OpenRC boot to the launcher, usb0 + SSH, Wi-Fi join/DHCP and `n72-wifi
off/on`, ALSA (CS42L58 card and mixer), BlueZ, DRM/V4L2 nodes, H.264 hardware
decoding (`n72h264 v4l2`, 150 pictures, 0 errors), zram, `apk add` over
Wi-Fi.

Open: n72-ui died once at the first boot inside musl's free()
(`lv_label_set_text` from `home_update`; mallocng traps on a corrupt chunk
header, glibc did not). Not reproduced since: manual runs, OpenRC starts,
clock jumps, a kexec reboot. It now runs under supervise-daemon (restarted
if it dies). Syslog is configured to write `/tmp/messages` instead of a
`logread` IPC ring (inherited from early bring-up before `CONFIG_SYSVIPC=y`).
