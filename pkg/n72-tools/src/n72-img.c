/* SPDX-License-Identifier: MIT */
/*
 * n72-img - Linux's disk image on the iPod touch 2G's iOS data volume.
 *
 * The image is an ordinary file that iOS created (n72-mkimg). Linux reads
 * the file's extents from the HFS+ volume mounted read-only and hands them
 * to the kernel, which shows them as the disk /dev/nandlinux:
 *
 *   n72-img attach [-w] FILE     map FILE; -w: make the disk writable when
 *                                the image carries this map's stamp
 *   n72-img install [-f] FILE    map FILE, check that it is the untouched
 *                                file n72-mkimg wrote (every block names
 *                                itself), then write the stream on stdin
 *                                to it and stamp it. -f: over a stamped one
 *   n72-img info FILE            print the extents, change nothing
 *
 * The stamp sits in the first 512 bytes of the image (ext4 leaves its first
 * 1024 bytes alone): magic, size and a CRC of the extent list. A file that
 * iOS moved or changed no longer matches, and is not written to.
 *
 * arm-linux-gnueabi-gcc -O2 -static -o n72-img n72-img.c
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/fs.h>

#define BLK		4096
#define DISK		"/dev/nandlinux"
#define FTL_WRITE	"/sys/module/s5l8720_nand/parameters/ftl_write"
#define DRIVER_DIR	"/sys/bus/platform/drivers/s5l8720-fmss"

struct ext {
	uint64_t start, count;		/* 512-byte sectors in the partition */
};

struct stamp {				/* little endian, at image offset 0 */
	char magic[16];			/* "N72LINUXIMG1" */
	uint64_t bytes;
	uint32_t n_ext;
	uint32_t crc;			/* of the extent list */
	uint64_t nonce;			/* n72-mkimg's */
};

struct fresh {				/* at the start of every block n72-mkimg wrote */
	char magic[8];			/* "N72IMGBK" */
	uint32_t index, total;
	uint64_t nonce;
};

static struct ext *ext;
static uint32_t n_ext;
static uint64_t img_bytes;
static char image_attr[400];

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "n72-img: ");
	vfprintf(stderr, fmt, ap);
	fprintf(stderr, "\n");
	va_end(ap);
	exit(1);
}

static uint32_t crc32(const void *data, size_t n)
{
	const uint8_t *p = data;
	uint32_t c = 0xffffffff;
	int k;

	while (n--) {
		c ^= *p++;
		for (k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320 & -(c & 1));
	}
	return ~c;
}

/* The file's extents, from the file system it is on. */
static void read_extents(const char *path)
{
	struct stat st;
	uint32_t i, nblk, cap = 0;
	int fd, bsz;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		die("%s: %s", path, strerror(errno));
	if (fstat(fd, &st) || ioctl(fd, FIGETBSZ, &bsz))
		die("%s: stat: %s", path, strerror(errno));
	if (bsz % BLK || st.st_size % BLK || st.st_size < (1 << 20))
		die("%s: %lld bytes in %d-byte blocks: not an image", path,
		    (long long)st.st_size, bsz);
	img_bytes = st.st_size;
	nblk = st.st_size / bsz;
	for (i = 0; i < nblk; i++) {
		int b = i;
		uint64_t s;

		if (ioctl(fd, FIBMAP, &b))
			die("%s: FIBMAP: %s", path, strerror(errno));
		if (b <= 0)
			die("%s: block %u is not allocated", path, i);
		s = (uint64_t)b * (bsz / 512);
		if (n_ext && ext[n_ext - 1].start + ext[n_ext - 1].count == s) {
			ext[n_ext - 1].count += bsz / 512;
			continue;
		}
		if (n_ext == cap) {
			cap = cap ? cap * 2 : 64;
			ext = realloc(ext, cap * sizeof(*ext));
			if (!ext)
				die("out of memory");
		}
		ext[n_ext].start = s;
		ext[n_ext++].count = bsz / 512;
	}
	close(fd);
}

static void find_attr(void)
{
	DIR *d = opendir(DRIVER_DIR);
	struct dirent *e;

	if (!d)
		die("%s: %s", DRIVER_DIR, strerror(errno));
	while ((e = readdir(d))) {
		snprintf(image_attr, sizeof(image_attr), "%s/%s/image", DRIVER_DIR, e->d_name);
		if (e->d_name[0] != '.' && !access(image_attr, W_OK)) {
			closedir(d);
			return;
		}
	}
	die("no image file under %s (FTL not up?)", DRIVER_DIR);
}

static int put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY), ret = 0;

	if (fd < 0)
		return -errno;
	if (write(fd, text, strlen(text)) < 0)
		ret = -errno;
	close(fd);
	return ret;
}

static long long attr_value(const char *key, char *word, size_t wlen)
{
	char buf[2048], *p;
	int fd = open(image_attr, O_RDONLY), n;
	long long v = -1;

	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	p = strstr(buf, key);
	if (!p)
		return -1;
	p += strlen(key);
	if (word)
		sscanf(p, " %31s", word), (void)wlen;
	sscanf(p, " %lld", &v);
	return v;
}

/* Give the kernel the extents; fine if it already has these very ones. */
static void attach(void)
{
	char buf[3000], state[32] = "";
	uint32_t i;
	int n = 0, ret;

	find_attr();
	attr_value("state", state, sizeof(state));
	if (strcmp(state, "none")) {
		if (attr_value("extents", NULL, 0) != n_ext ||
		    attr_value("sectors", NULL, 0) != (long long)(img_bytes / 512))
			die("another image is attached already");
		return;
	}
	ret = put(image_attr, "new data\n");
	if (ret)
		die("new: %s", strerror(-ret));
	for (i = 0; i < n_ext; i++) {
		n += snprintf(buf + n, sizeof(buf) - n, "ext %llu %llu\n",
			      (unsigned long long)ext[i].start, (unsigned long long)ext[i].count);
		if (n > (int)sizeof(buf) - 64 || i == n_ext - 1) {
			ret = put(image_attr, buf);
			if (ret)
				die("extent %u: %s", i, strerror(-ret));
			n = 0;
		}
	}
	ret = put(image_attr, "commit\n");
	if (ret)
		die("commit: %s", strerror(-ret));
	for (i = 0; i < 50 && access(DISK, F_OK); i++)
		usleep(100000);
	if (access(DISK, F_OK))
		die("%s did not appear", DISK);
}

static void make_stamp(struct stamp *s, uint64_t nonce)
{
	memset(s, 0, sizeof(*s));
	memcpy(s->magic, "N72LINUXIMG1", 12);
	s->bytes = img_bytes;
	s->n_ext = n_ext;
	s->crc = crc32(ext, n_ext * sizeof(*ext));
	s->nonce = nonce;
}

/* 1: the image carries the stamp of exactly this map. */
static int stamped(int fd, uint64_t *nonce)
{
	uint8_t blk[BLK];
	struct stamp have, want;

	if (pread(fd, blk, BLK, 0) != BLK)
		die("%s: read: %s", DISK, strerror(errno));
	memcpy(&have, blk, sizeof(have));
	make_stamp(&want, have.nonce);
	if (nonce)
		*nonce = have.nonce;
	if (memcmp(have.magic, want.magic, sizeof(have.magic)))
		return 0;
	if (memcmp(&have, &want, sizeof(have)))
		die("the image's stamp is for another layout (%u extents, %llu bytes; now %u, %llu): iOS moved the file?",
		    have.n_ext, (unsigned long long)have.bytes, n_ext,
		    (unsigned long long)img_bytes);
	return 1;
}

static int fresh_block(int fd, uint32_t k, uint32_t total, uint64_t *nonce)
{
	uint8_t blk[BLK];
	struct fresh f;

	if (pread(fd, blk, BLK, (off_t)k * BLK) != BLK)
		die("%s: read of block %u: %s", DISK, k, strerror(errno));
	memcpy(&f, blk, sizeof(f));
	if (memcmp(f.magic, "N72IMGBK", 8) || f.index != k || f.total != total)
		return 0;
	if (*nonce && f.nonce != *nonce)
		return 0;
	*nonce = f.nonce;
	return 1;
}

/*
 * Is this the file as n72-mkimg wrote it, and does the disk show its
 * blocks in the file's order? The first and last block of every extent
 * and every 16th block between must name themselves.
 */
static uint64_t check_fresh(int fd)
{
	uint32_t total = img_bytes / BLK, i, k, checked = 0;
	uint64_t nonce = 0, at = 0;

	for (i = 0; i < n_ext; i++) {
		uint32_t first = at / BLK, n = ext[i].count * 512 / BLK;

		for (k = 0; k < n; k += 16, checked++)
			if (!fresh_block(fd, first + k, total, &nonce))
				die("block %u is not n72-mkimg's: wrong map, or not a new image", first + k);
		if (!fresh_block(fd, first + n - 1, total, &nonce))
			die("block %u is not n72-mkimg's: wrong map, or not a new image", first + n - 1);
		at += ext[i].count * 512;
	}
	fprintf(stderr, "n72-img: new image, %u of %u blocks checked\n", checked + n_ext, total);
	return nonce;
}

static void make_rw(void)
{
	int ret;

	put(FTL_WRITE, "1");
	ret = put(image_attr, "rw\n");
	if (ret)
		die("making the disk writable: %s", strerror(-ret));
}

static void full_read(void *buf, size_t n)
{
	size_t got = 0;

	while (got < n) {
		ssize_t r = read(0, (char *)buf + got, n - got);

		if (r <= 0)
			die("the stream ended early");
		got += r;
	}
}

/* stdin: "N72STRM1", then {le64 offset, le32 bytes, data}, ended by bytes 0 */
static void write_stream(int fd)
{
	static uint8_t buf[1 << 20];
	uint64_t off, total = 0, next = 16 << 20;
	uint32_t len;
	char magic[8];

	full_read(magic, 8);
	if (memcmp(magic, "N72STRM1", 8))
		die("stdin is not an image stream");
	for (;;) {
		full_read(&off, 8);
		full_read(&len, 4);
		if (!len)
			break;
		if (len > sizeof(buf) || len % BLK || off % BLK || off + len > img_bytes)
			die("bad record: %u bytes at %llu", len, (unsigned long long)off);
		full_read(buf, len);
		if (pwrite(fd, buf, len, off) != (ssize_t)len)
			die("write at %llu: %s", (unsigned long long)off, strerror(errno));
		total += len;
		if (total >= next) {
			fprintf(stderr, "n72-img: %llu MiB written\n", (unsigned long long)(total >> 20));
			next += 16 << 20;
		}
	}
	if (fsync(fd))
		die("fsync: %s", strerror(errno));
	fprintf(stderr, "n72-img: %llu MiB written, synced\n", (unsigned long long)(total >> 20));
}

static void write_stamp(int fd, uint64_t nonce)
{
	uint8_t blk[BLK];
	struct stamp s;

	if (pread(fd, blk, BLK, 0) != BLK)
		die("read of block 0: %s", strerror(errno));
	make_stamp(&s, nonce);
	memset(blk, 0, 512);
	memcpy(blk, &s, sizeof(s));
	if (pwrite(fd, blk, BLK, 0) != BLK || fsync(fd))
		die("stamp: %s", strerror(errno));
}

int main(int argc, char **argv)
{
	int opt_w = 0, opt_f = 0, fd, i;
	const char *cmd = argv[1], *file = NULL;
	uint64_t nonce = 0;

	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "-w"))
			opt_w = 1;
		else if (!strcmp(argv[i], "-f"))
			opt_f = 1;
		else
			file = argv[i];
	}
	if (!cmd || !file) {
		fprintf(stderr, "usage: n72-img attach [-w] FILE | install [-f] FILE < stream | info FILE\n");
		return 2;
	}
	read_extents(file);
	if (!strcmp(cmd, "info")) {
		uint64_t at = 0;

		printf("%llu bytes, %u extents\n", (unsigned long long)img_bytes, n_ext);
		for (i = 0; i < (int)n_ext; i++) {
			printf("%10llu: sector %llu, %llu sectors%s\n", (unsigned long long)at,
			       (unsigned long long)ext[i].start, (unsigned long long)ext[i].count,
			       ext[i].start % 16 ? " (odd 4 KiB block)" : "");
			at += ext[i].count;
		}
		return 0;
	}
	attach();
	if (!strcmp(cmd, "attach")) {
		fd = open(DISK, O_RDONLY);
		if (fd < 0)
			die("%s: %s", DISK, strerror(errno));
		if (!stamped(fd, NULL)) {
			fprintf(stderr, "n72-img: %s attached read-only: no stamp (not installed)\n", DISK);
			return 3;
		}
		close(fd);
		if (opt_w)
			make_rw();
		fprintf(stderr, "n72-img: %s is %llu MiB in %u extents%s\n", DISK,
			(unsigned long long)(img_bytes >> 20), n_ext, opt_w ? ", writable" : "");
		return 0;
	}
	if (strcmp(cmd, "install"))
		die("unknown command %s", cmd);
	fd = open(DISK, O_RDONLY);
	if (fd < 0)
		die("%s: %s", DISK, strerror(errno));
	if (stamped(fd, &nonce)) {
		if (!opt_f)
			die("the image is installed already (-f writes over it)");
	} else {
		nonce = check_fresh(fd);
	}
	close(fd);
	make_rw();
	fd = open(DISK, O_RDWR);
	if (fd < 0)
		die("%s for writing: %s", DISK, strerror(errno));
	write_stream(fd);
	write_stamp(fd, nonce);
	close(fd);
	put(image_attr, "flush\n");
	fprintf(stderr, "n72-img: installed\n");
	return 0;
}
