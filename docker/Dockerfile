# The packing environment for the N72 port: Linux with apk-tools, for the
# steps of build.sh the Mac cannot do (apk mkpkg/mkndx, a root assembled by
# apk with the packages' armhf scripts run under qemu-arm, the ext4 image,
# the initramfs with its root-owned files) and for abuild in an armhf root
# (aports/build-aport.sh). No compilers: everything is compiled on the Mac
# (toolchain/README.md) and this container only packs what alpine-work/
# already holds.
#   docker build -t n72-alpine n72-alpine/docker
#   docker run --rm --privileged n72-alpine n72-binfmt      # once per Docker VM boot
#   docker run --rm -v ~/n72-linux:/work n72-alpine bash n72-alpine/build.sh packages root image initramfs
# (Building this image downloads Alpine packages.)
FROM alpine:3.24
RUN apk add --no-cache \
	bash coreutils findutils grep sed gawk file patch \
	python3 openssl cpio gzip xz zstd ca-certificates \
	e2fsprogs e2fsprogs-extra kmod \
	qemu-arm
COPY n72-binfmt /usr/local/bin/n72-binfmt
RUN chmod 0755 /usr/local/bin/n72-binfmt
WORKDIR /work
