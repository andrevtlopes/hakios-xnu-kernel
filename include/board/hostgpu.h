/*
 * /dev/hakios-hostgpu: the Mac's GPU for a guest under QEMU with hvf (boot-arg hostgpu=1; dev/board/hostgpu.c, the
 * host side in components/metal/host). Each open is a client of its own; its handles and objects are its own.
 *
 *   HAKIOS_HOSTGPU_CLEAR: fills a 4-byte-a-pixel image in the caller's memory (ADDRESS, LENGTH bytes; WIDTH x HEIGHT,
 *   ROW_BYTES a row, FORMAT its FourCC, 'BGRA') with COLOR (red, green, blue, alpha, 0..1) on the Mac's GPU. Waits for
 *   it; ETIMEDOUT when no host process answers. GPU_NS comes back as the GPU's time for it.
 *
 *   HAKIOS_HOSTGPU_REGISTER: the caller's memory [ADDRESS, ADDRESS + LENGTH) under HANDLE (1 .. HANDLES - 1, the
 *   caller's choice): wired until UNREGISTER or the close, and the host's to use as it is (a buffer's or a surface's
 *   pages). EEXIST: the handle is taken.
 *
 *   HAKIOS_HOSTGPU_UNREGISTER: HANDLE let go (the host first, then the pages).
 *
 *   HAKIOS_HOSTGPU_SUBMIT: the command stream at [ADDRESS, ADDRESS + LENGTH) done by the host before the answer
 *   (components/metal/host/hostgpu_protocol.h); its status, GPU_NS the GPU's time and ANSWER what it gives back.
 */
#ifndef _SYS_HAKIOS_HOSTGPU_H_
#define _SYS_HAKIOS_HOSTGPU_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define HAKIOS_HOSTGPU_DEVICE   "/dev/hakios-hostgpu"
#define HAKIOS_HOSTGPU_MAGIC    "HAKIOS-HOSTGPU1"       /* 15 characters and the NUL: the mailbox's first 16 bytes */
#define HAKIOS_HOSTGPU_VERSION  2u
#define HAKIOS_HOSTGPU_HANDLES  8192u

#define HAKIOS_HOSTGPU_OP_NONE         0u
#define HAKIOS_HOSTGPU_OP_CLEAR        1u
#define HAKIOS_HOSTGPU_OP_REGISTER     2u
#define HAKIOS_HOSTGPU_OP_UNREGISTER   3u
#define HAKIOS_HOSTGPU_OP_SUBMIT       4u
#define HAKIOS_HOSTGPU_OP_CLIENT_GONE  5u

struct hakios_hostgpu_clear {
	uint64_t address, length;
	uint32_t width, height, row_bytes, format;
	float color[4];
	uint64_t gpu_ns;
};

struct hakios_hostgpu_register {
	uint64_t address, length;
	uint32_t handle, pad;
};

struct hakios_hostgpu_submit {
	uint64_t address, length;
	uint64_t gpu_ns;
	uint64_t answer[4];
};

#define HAKIOS_HOSTGPU_CLEAR      _IOWR('H', 1, struct hakios_hostgpu_clear)
#define HAKIOS_HOSTGPU_REGISTER   _IOW('H', 2, struct hakios_hostgpu_register)
#define HAKIOS_HOSTGPU_UNREGISTER _IOW('H', 3, uint32_t)
#define HAKIOS_HOSTGPU_SUBMIT     _IOWR('H', 4, struct hakios_hostgpu_submit)

#endif /* _SYS_HAKIOS_HOSTGPU_H_ */
