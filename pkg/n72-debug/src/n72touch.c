/* SPDX-License-Identifier: MIT */
/*
 * n72touch: test the launcher's touch router without a finger.
 *
 *   n72touch fake SRC        a uinput copy of touch screen SRC ("n72touch fake");
 *                            prints its node, then plays stdin:
 *                              d X Y   finger down at screen pixel X,Y
 *                              m X Y   move
 *                              u       lift
 *                              s MS    wait
 *                            in Zephyr2's way (protocol A, ABS_X/Y, BTN_TOUCH)
 *   n72touch read DEV MS     print the touches DEV delivers for MS ms
 *
 * Screen 320x480; the axes are taken from the device (no swap).
 */
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SW 320
#define SH 480

static struct input_absinfo ax, ay;

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void emit(int u, int type, int code, int value)
{
	struct input_event e;

	memset(&e, 0, sizeof(e));
	e.type = type;
	e.code = code;
	e.value = value;
	if (write(u, &e, sizeof(e)) < 0)
		perror("write");
}

static void frame(int u, int down, int x, int y)
{
	int rx = ax.minimum + x * (ax.maximum - ax.minimum) / (SW - 1);
	int ry = ay.minimum + y * (ay.maximum - ay.minimum) / (SH - 1);

	if (down) {
		emit(u, EV_ABS, ABS_MT_POSITION_X, rx);
		emit(u, EV_ABS, ABS_MT_POSITION_Y, ry);
		emit(u, EV_SYN, SYN_MT_REPORT, 0);
		emit(u, EV_ABS, ABS_X, rx);
		emit(u, EV_ABS, ABS_Y, ry);
	} else {
		emit(u, EV_SYN, SYN_MT_REPORT, 0);
	}
	emit(u, EV_KEY, BTN_TOUCH, down);
	emit(u, EV_SYN, SYN_REPORT, 0);
}

static int fake(const char *src)
{
	unsigned long bits[ABS_CNT / (8 * sizeof(long)) + 1] = { 0 };
	struct uinput_setup us;
	char sys[32], path[96], line[64];
	struct dirent *de;
	DIR *d;
	int s, u, c, x = 0, y = 0, down = 0;

	s = open(src, O_RDONLY);
	u = open("/dev/uinput", O_WRONLY);
	if (s < 0 || u < 0) {
		perror("open");
		return 1;
	}
	ioctl(s, EVIOCGBIT(EV_ABS, sizeof(bits)), bits);
	ioctl(u, UI_SET_EVBIT, EV_SYN);
	ioctl(u, UI_SET_EVBIT, EV_KEY);
	ioctl(u, UI_SET_EVBIT, EV_ABS);
	ioctl(u, UI_SET_KEYBIT, BTN_TOUCH);
	ioctl(u, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
	for (c = 0; c < ABS_CNT; c++) {
		struct uinput_abs_setup as;

		if (!(bits[c / (8 * sizeof(long))] & (1UL << (c % (8 * sizeof(long))))))
			continue;
		memset(&as, 0, sizeof(as));
		as.code = c;
		ioctl(s, EVIOCGABS(c), &as.absinfo);
		ioctl(u, UI_SET_ABSBIT, c);
		ioctl(u, UI_ABS_SETUP, &as);
	}
	ioctl(s, EVIOCGABS(ABS_X), &ax);
	ioctl(s, EVIOCGABS(ABS_Y), &ay);
	close(s);
	memset(&us, 0, sizeof(us));
	snprintf(us.name, sizeof(us.name), "n72touch fake");
	if (ioctl(u, UI_DEV_SETUP, &us) < 0 || ioctl(u, UI_DEV_CREATE) < 0) {
		perror("uinput");
		return 1;
	}
	if (ioctl(u, UI_GET_SYSNAME(sizeof(sys)), sys) >= 0) {
		snprintf(path, sizeof(path), "/sys/devices/virtual/input/%s", sys);
		d = opendir(path);
		while (d && (de = readdir(d)))
			if (!strncmp(de->d_name, "event", 5))
				printf("/dev/input/%s\n", de->d_name);
		if (d)
			closedir(d);
	}
	fflush(stdout);
	while (fgets(line, sizeof(line), stdin)) {
		int ms;

		if (sscanf(line, "d %d %d", &x, &y) == 2) {
			down = 1;
			frame(u, 1, x, y);
		} else if (sscanf(line, "m %d %d", &x, &y) == 2) {
			frame(u, down, x, y);
		} else if (line[0] == 'u') {
			down = 0;
			frame(u, 0, x, y);
		} else if (sscanf(line, "s %d", &ms) == 1) {
			usleep(ms * 1000);
		}
	}
	sleep(1);
	ioctl(u, UI_DEV_DESTROY);
	return 0;
}

static int rd(const char *dev, int ms)
{
	struct input_event e[64];
	long end = now_ms() + ms;
	int fd = open(dev, O_RDONLY | O_NONBLOCK), x = 0, y = 0, down = 0, was = 0, frames = 0;

	if (fd < 0) {
		perror(dev);
		return 1;
	}
	ioctl(fd, EVIOCGABS(ABS_X), &ax);
	ioctl(fd, EVIOCGABS(ABS_Y), &ay);
	while (now_ms() < end) {
		struct pollfd pf = { .fd = fd, .events = POLLIN };
		ssize_t r;
		int i;

		if (poll(&pf, 1, end - now_ms()) <= 0)
			continue;
		while ((r = read(fd, e, sizeof(e))) > 0)
			for (i = 0; i < (int)(r / sizeof(e[0])); i++) {
				if (e[i].type == EV_ABS && e[i].code == ABS_X)
					x = e[i].value;
				else if (e[i].type == EV_ABS && e[i].code == ABS_Y)
					y = e[i].value;
				else if (e[i].type == EV_KEY && e[i].code == BTN_TOUCH)
					down = e[i].value;
				else if (e[i].type == EV_SYN && e[i].code == SYN_REPORT) {
					frames++;
					if (down != was || down)
						printf("%s %d %d\n", down ? (was ? "move" : "down") : "up",
						       (x - ax.minimum) * (SW - 1) / (ax.maximum - ax.minimum),
						       (y - ay.minimum) * (SH - 1) / (ay.maximum - ay.minimum));
					was = down;
				}
			}
	}
	printf("frames %d\n", frames);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "fake"))
		return fake(argv[2]);
	if (argc == 4 && !strcmp(argv[1], "read"))
		return rd(argv[2], atoi(argv[3]));
	fprintf(stderr, "usage: n72touch fake SRC | read DEV MS\n");
	return 1;
}
