/*
 * hm-guest-clear: the guest's half of the host GPU's first test (boot-arg hostgpu=1, /dev/hakios-hostgpu).
 *
 * Waits for IOSurfaces (by default 1 and 2: the two display surfaces wakeboardd swaps in turn, which the kernel's
 * framebuffer copies to the panel), maps them, and asks the Mac's GPU to clear them -- every 2 s a colour of its own,
 * for RUN seconds -- so that what is on the screen comes from the host. Each answer is said on the console:
 * "hm-guest-clear: ...".
 *
 * Carried into a boot by build-var.py --hakios-file and run in a job's place with exec_swap=NAME:/private/var/hakios/
 * hm-guest-clear (makod's, on the Mac). Built by build.sh beside it.
 *
 * usage: hm-guest-clear [SURFACE[,SURFACE...] [RUN]]
 */
#include <IOSurface/IOSurfaceRef.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "../../../../include/board/hostgpu.h"

static void
say(const char *fmt, ...)
{
	static int fd = -2;
	char line[512];
	va_list ap;
	int n;

	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	n = snprintf(line, sizeof(line), "hm-guest-clear: ");
	va_start(ap, fmt);
	vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	(void)!write(fd >= 0 ? fd : 2, line, strlen(line));
}

int
main(int argc, char **argv)
{
	uint32_t ids[8] = { 1, 2 }, count = 2;
	if (argc > 1) {
		count = 0;
		for (char *at = argv[1]; *at && count < 8; at++) {
			ids[count++] = (uint32_t)strtoul(at, &at, 0);
			if (*at != ',') break;
		}
	}
	const int run = argc > 2 ? atoi(argv[2]) : 900;
	static const float colors[][4] = {
		{ 0.10f, 0.60f, 0.30f, 1 }, { 0.15f, 0.35f, 0.85f, 1 }, { 0.90f, 0.45f, 0.10f, 1 }, { 0.70f, 0.20f, 0.60f, 1 },
	};
	IOSurfaceRef surfaces[8] = { NULL };
	int fd;

	fd = open(HAKIOS_HOSTGPU_DEVICE, O_RDWR);
	if (fd < 0) {
		say("no %s (%s): boot-arg hostgpu=1?\n", HAKIOS_HOSTGPU_DEVICE, strerror(errno));
		return 1;
	}
	for (uint32_t k = 0; k < count; k++) {
		for (int waited = 0; surfaces[k] == NULL; waited++) {
			surfaces[k] = IOSurfaceLookup(ids[k]);
			if (surfaces[k] == NULL) {
				if (waited % 30 == 0) {
					say("waiting for surface %u (%d s)\n", ids[k], waited);
				}
				sleep(1);
			}
		}
		say("surface %u: %zux%zu, %zu bytes a row, format %#x, %zu bytes\n", ids[k], IOSurfaceGetWidth(surfaces[k]),
		    IOSurfaceGetHeight(surfaces[k]), IOSurfaceGetBytesPerRow(surfaces[k]), IOSurfaceGetPixelFormat(surfaces[k]),
		    IOSurfaceGetAllocSize(surfaces[k]));
	}
	for (int i = 0; i * 2 < run; i++) {
		for (uint32_t k = 0; k < count; k++) {
			IOSurfaceRef surface = surfaces[k];
			struct hakios_hostgpu_clear c;
			struct timespec t0, t1;

			memset(&c, 0, sizeof(c));
			IOSurfaceLock(surface, 0, NULL);
			c.address = (uint64_t)(uintptr_t)IOSurfaceGetBaseAddress(surface);
			c.length = IOSurfaceGetAllocSize(surface);
			c.width = (uint32_t)IOSurfaceGetWidth(surface);
			c.height = (uint32_t)IOSurfaceGetHeight(surface);
			c.row_bytes = (uint32_t)IOSurfaceGetBytesPerRow(surface);
			c.format = IOSurfaceGetPixelFormat(surface);
			memcpy(c.color, colors[i % 4], sizeof(c.color));
			clock_gettime(CLOCK_MONOTONIC, &t0);
			const int e = ioctl(fd, HAKIOS_HOSTGPU_CLEAR, &c) == 0 ? 0 : errno;
			clock_gettime(CLOCK_MONOTONIC, &t1);
			const uint32_t first = *(volatile uint32_t *)IOSurfaceGetBaseAddress(surface);
			IOSurfaceUnlock(surface, 0, NULL);
			if (i < 4 || e != 0 || i % 30 == 0) {
				say("clear %d of surface %u to (%.2f %.2f %.2f): %s, %.2f ms here, %.3f ms of the GPU's; the first pixel now "
				    "%#010x\n", i, ids[k], c.color[0], c.color[1], c.color[2], e ? strerror(e) : "done",
				    (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6, c.gpu_ns / 1e6, first);
			}
		}
		sleep(2);
	}
	return 0;
}
