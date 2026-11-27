/* SPDX-License-Identifier: MIT */
/*
 * n72-vplane: print the id of the display's video plane, the KMS overlay
 * plane of device n72-clcd that takes NV12 (the CLCD's video layer), for
 * kmssink's plane-id. Exit 1 if there is none.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

int main(void)
{
	char path[32], name[32];
	int i, fd;

	for (i = 0; i < 8; i++) {
		struct drm_version v = { .name = name, .name_len = sizeof(name) - 1 };
		struct drm_set_client_cap cap = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
		struct drm_mode_get_plane_res res = { 0 };
		uint32_t ids[16];
		unsigned int k;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(name, 0, sizeof(name));
		if (ioctl(fd, DRM_IOCTL_VERSION, &v) || strcmp(name, "n72-clcd")) {
			close(fd);
			continue;
		}
		ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
		res.plane_id_ptr = (uintptr_t)ids;
		res.count_planes = 16;
		if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &res))
			break;
		for (k = 0; k < res.count_planes && k < 16; k++) {
			uint32_t fmts[8];
			struct drm_mode_get_plane p = { .plane_id = ids[k],
				.format_type_ptr = (uintptr_t)fmts, .count_format_types = 8 };
			unsigned int f;

			if (ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &p))
				continue;
			for (f = 0; f < p.count_format_types && f < 8; f++)
				if (fmts[f] == DRM_FORMAT_NV12) {
					printf("%u\n", ids[k]);
					return 0;
				}
		}
		break;
	}
	fprintf(stderr, "n72-vplane: no NV12 plane on n72-clcd\n");
	return 1;
}
