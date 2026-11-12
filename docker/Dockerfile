# One build environment for the whole N72 port, native on the Mac (aarch64
# Alpine): kernel and U-Boot with arm-none-eabi-gcc, userland cross-built
# with clang/lld against an Alpine armhf (ARMv6, VFP, musl) sysroot, and
# Alpine armhf root file systems assembled with apk (package scripts run
# under qemu-arm, see n72-binfmt).
#   docker build -t n72-alpine n72-alpine/docker
#   docker run --rm -v ~/n72-linux:/work n72-alpine ...
FROM alpine:3.24
RUN apk add --no-cache \
	bash coreutils findutils diffutils grep sed gawk file patch git \
	make bc bison flex perl python3 openssl-dev elfutils-dev linux-headers \
	gcc musl-dev \
	gcc-arm-none-eabi binutils-arm-none-eabi \
	clang lld llvm \
	dtc u-boot-tools kmod cpio gzip xz bzip2 zstd wget ca-certificates \
	e2fsprogs e2fsprogs-extra \
	qemu-arm pkgconf openssl
# armhf sysroot for cross builds: musl, gcc's crt files and libgcc, kernel
# headers, and the -dev packages our programs link against.
ARG SYSROOT_PKGS="musl-dev gcc linux-headers libdrm-dev alsa-lib-dev zlib-dev"
RUN mkdir -p /sysroot/etc/apk && cp /etc/apk/repositories /sysroot/etc/apk/ \
	&& apk add --root /sysroot --arch armhf --initdb --no-scripts --no-cache \
		--keys-dir /usr/share/apk/keys/armhf $SYSROOT_PKGS
COPY armhf-cc /usr/local/bin/armv6-alpine-linux-musleabihf-gcc
COPY armhf-cc /usr/local/bin/armv6-alpine-linux-musleabihf-cc
COPY n72-binfmt /usr/local/bin/n72-binfmt
RUN cd /usr/local/bin && for t in ar nm objcopy objdump ranlib readelf strip strings size addr2line; do \
		ln -s /usr/bin/llvm-$t armv6-alpine-linux-musleabihf-$t; done \
	&& chmod 0755 armv6-alpine-linux-musleabihf-gcc armv6-alpine-linux-musleabihf-cc n72-binfmt
ENV N72_SYSROOT=/sysroot
WORKDIR /work
