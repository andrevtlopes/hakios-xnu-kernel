/* XNU user space interface for the QEMU msm native context. */
#ifndef _SYS_HAKIOS_VIRTIO_GPU_USER_H_
#define _SYS_HAKIOS_VIRTIO_GPU_USER_H_

#include <stdint.h>

#define HAKIOS_VGPU_PATH "/dev/hakios-virtgpu"
#define HAKIOS_VGPU_WORDS 256
#define HAKIOS_VGPU_RSP_WORDS 32

struct hakios_vgpu_caps {
	uint32_t size;
	uint32_t reserved;
	uint32_t data[32];
};

struct hakios_vgpu_create {
	uint64_t iova;
	uint32_t size;
	uint32_t flags;
	uint32_t handle;
	uint32_t resource;
};

struct hakios_vgpu_map {
	uint32_t handle;
	uint32_t reserved;
	uint64_t address;
};

/* One MSM native command. The kernel supplies the wire header and sequence.
 * On return async_error is the host's cumulative asynchronous error count. */
struct hakios_vgpu_command {
	uint32_t command;
	uint32_t words;
	uint32_t response_words;
	uint32_t async_error;
	uint32_t data[HAKIOS_VGPU_WORDS];
	uint32_t response[HAKIOS_VGPU_RSP_WORDS];
};

/* Version shipped by the user-space fill and replay probes. */
#define HAKIOS_VGPU_COMMAND_V1_WORDS 80
struct hakios_vgpu_command_v1 {
	uint32_t command;
	uint32_t words;
	uint32_t response_words;
	uint32_t async_error;
	uint32_t data[HAKIOS_VGPU_COMMAND_V1_WORDS];
	uint32_t response[HAKIOS_VGPU_RSP_WORDS];
};

struct hakios_vgpu_present {
	uint32_t handle;
	uint32_t width;
	uint32_t height;
	uint32_t format;
};

struct hakios_vgpu_display {
	uint32_t width;
	uint32_t height;
	uint32_t refresh_millihz;
};

/* A buffer over this process's own memory (an IOSurface's pages, say): ADDRESS and SIZE whole pages, wired for as
 * long as the buffer lives; the GPU reads and writes them in place at IOVA. HAKIOS_VGPU_MAP answers ADDRESS. */
struct hakios_vgpu_import {
	uint64_t address;
	uint64_t iova;
	uint32_t size;
	uint32_t flags;
	uint32_t handle;
	uint32_t resource;
};

#define HAKIOS_VGPU_BGRX 2u
#define HAKIOS_VGPU_RGBX 134u

/* Darwin _IOWR, also usable by the freestanding QEMU root. */
#define HAKIOS_VGPU_IOCTL(number, type) \
	(0xc0000000UL | ((unsigned long)sizeof(type) << 16) | ('V' << 8) | (number))
#define HAKIOS_VGPU_CAPS    HAKIOS_VGPU_IOCTL(0, struct hakios_vgpu_caps)
#define HAKIOS_VGPU_CREATE  HAKIOS_VGPU_IOCTL(1, struct hakios_vgpu_create)
#define HAKIOS_VGPU_MAP     HAKIOS_VGPU_IOCTL(2, struct hakios_vgpu_map)
#define HAKIOS_VGPU_COMMAND_V1 HAKIOS_VGPU_IOCTL(3, struct hakios_vgpu_command_v1)
#define HAKIOS_VGPU_COMMAND HAKIOS_VGPU_IOCTL(3, struct hakios_vgpu_command)
#define HAKIOS_VGPU_CLOSE   HAKIOS_VGPU_IOCTL(4, uint32_t)
#define HAKIOS_VGPU_PRESENT HAKIOS_VGPU_IOCTL(5, struct hakios_vgpu_present)
/* Release scanout if this handle is still on display. */
#define HAKIOS_VGPU_UNPRESENT HAKIOS_VGPU_IOCTL(6, uint32_t)
#define HAKIOS_VGPU_DISPLAY HAKIOS_VGPU_IOCTL(7, struct hakios_vgpu_display)
#define HAKIOS_VGPU_IMPORT  HAKIOS_VGPU_IOCTL(8, struct hakios_vgpu_import)

#endif
