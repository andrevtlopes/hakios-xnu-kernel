/*
 * /dev/hakios-hostgpu: the Mac's GPU for a guest under QEMU with hvf (boot-arg hostgpu=1; dev/board/hostgpu.c, the
 * host side in components/metal/host).
 *
 *   HAKIOS_HOSTGPU_CLEAR: fills a 4-byte-a-pixel image in the caller's memory (ADDRESS, LENGTH bytes; WIDTH x HEIGHT,
 *   ROW_BYTES a row, FORMAT its FourCC, 'BGRA') with COLOR (red, green, blue, alpha, 0..1) on the Mac's GPU. Waits for
 *   it; ETIMEDOUT when no host process answers. GPU_NS comes back as the GPU's time for it.
 */
#ifndef _SYS_HAKIOS_HOSTGPU_H_
#define _SYS_HAKIOS_HOSTGPU_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define HAKIOS_HOSTGPU_DEVICE   "/dev/hakios-hostgpu"
#define HAKIOS_HOSTGPU_MAGIC    "HAKIOS-HOSTGPU1"       /* 15 characters and the NUL: the mailbox's first 16 bytes */
#define HAKIOS_HOSTGPU_VERSION  1u

#define HAKIOS_HOSTGPU_OP_NONE  0u
#define HAKIOS_HOSTGPU_OP_CLEAR 1u

struct hakios_hostgpu_clear {
	uint64_t address, length;
	uint32_t width, height, row_bytes, format;
	float color[4];
	uint64_t gpu_ns;
};

#define HAKIOS_HOSTGPU_CLEAR    _IOWR('H', 1, struct hakios_hostgpu_clear)

#endif /* _SYS_HAKIOS_HOSTGPU_H_ */
