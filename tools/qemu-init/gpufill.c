/* A user-space test of the native MSM transport, using GPU fill and copy. */
#include "init.h"
#include "../../include/board/virtio_gpu_user.h"
#include <stdbool.h>

#define SYS_ioctl 54
#define GPU_WIDTH 128
#define GPU_HEIGHT 128
#define GPU_WORDS (GPU_WIDTH * GPU_HEIGHT)
#define GPU_BYTES (GPU_WORDS * sizeof(uint32_t))

enum {
	CCMD_IOCTL_SIMPLE = 2, CCMD_GEM_SUBMIT = 7, CCMD_WAIT_FENCE = 10,
	CP_MEM_WRITE = 0x3d, CP_MEMCPY = 0x75, CP_WAIT_MEM_WRITES = 0x12, CP_WAIT_FOR_IDLE = 0x26
};

static long
gpu_ioctl(long fd, unsigned long request, void *args)
{
	return syscall6(SYS_ioctl, fd, (long)request, (long)args, 0, 0, 0);
}

static uint32_t
parity(uint32_t value)
{
	value ^= value >> 16;
	value ^= value >> 8;
	value ^= value >> 4;
	return (~0x6996u >> (value & 15)) & 1;
}

static uint32_t
pkt7(uint32_t opcode, uint32_t count)
{
	return 0x70000000u | count | (parity(count) << 15) |
	    (opcode << 16) | (parity(opcode) << 23);
}

static uint32_t
fill_commands(volatile uint32_t *ib, uint64_t src, uint64_t dst, uint32_t pattern)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < GPU_WORDS; i += 256) {
		uint64_t address = src + i * sizeof(uint32_t);

		ib[n++] = pkt7(CP_MEM_WRITE, 258);
		ib[n++] = (uint32_t)address;
		ib[n++] = (uint32_t)(address >> 32);
		for (uint32_t j = 0; j < 256; j++)
			ib[n++] = pattern;
	}
	ib[n++] = pkt7(CP_WAIT_MEM_WRITES, 0);
	ib[n++] = pkt7(CP_MEMCPY, 5);
	ib[n++] = GPU_WORDS;
	ib[n++] = (uint32_t)src;
	ib[n++] = (uint32_t)(src >> 32);
	ib[n++] = (uint32_t)dst;
	ib[n++] = (uint32_t)(dst >> 32);
	ib[n++] = pkt7(CP_WAIT_MEM_WRITES, 0);
	ib[n++] = pkt7(CP_WAIT_FOR_IDLE, 0);
	return n * sizeof(uint32_t);
}

static long
wait_gpu(long fd, uint32_t queue, uint32_t fence)
{
	for (unsigned retry = 0; retry < 100; retry++) {
		struct hakios_vgpu_command wait = {
			.command = CCMD_WAIT_FENCE, .words = 2, .response_words = 2,
			.data = { queue, fence }
		};
		long error = gpu_ioctl(fd, HAKIOS_VGPU_COMMAND, &wait);
		int32_t result = (int32_t)wait.response[1];

		if (error)
			return error;
		if (result != -110) /* Linux ETIMEDOUT */
			return result == 0 ? 0 : -5;
		sleep_us(1000);
	}
	return -60; /* XNU ETIMEDOUT */
}

int
gpufill_run(int argc, char **argv)
{
	struct hakios_vgpu_caps caps;
	struct hakios_vgpu_create buffers[3] = { { 0 } };
	volatile uint32_t *maps[3];
	struct hakios_vgpu_command command = {
		.command = CCMD_IOCTL_SIMPLE, .words = 4, .response_words = 5,
		.data = { 0xc00c644au /* MSM_SUBMITQUEUE_NEW */, 0, 0, 0 }
	};
	const char *step = "open";
	bool present = argc > 1 && same(argv[1], "present");
	long fd = syscall6(SYS_open, (long)HAKIOS_VGPU_PATH, 2, 0, 0, 0, 0);
	long error = fd;

	if (fd < 0)
		goto failed;
	step = "capset";
	error = gpu_ioctl(fd, HAKIOS_VGPU_CAPS, &caps);
	if (error)
		goto failed;
	if (caps.size < 48 || caps.data[4] != 1) {
		error = -5;
		goto failed;
	}
	uint64_t base = caps.data[8] | ((uint64_t)caps.data[9] << 32);
	base = (base + 0x1fffff) & ~0xfffffULL;
	for (uint32_t i = 0; i < 3; i++) {
		struct hakios_vgpu_map map = { 0 };

		buffers[i].iova = base + i * 0x20000;
		buffers[i].size = i == 0 ? 0x20000 : GPU_BYTES;
		step = "allocate";
		error = gpu_ioctl(fd, HAKIOS_VGPU_CREATE, &buffers[i]);
		if (error)
			goto failed;
		map.handle = buffers[i].handle;
		step = "map";
		error = gpu_ioctl(fd, HAKIOS_VGPU_MAP, &map);
		if (error)
			goto failed;
		maps[i] = (volatile uint32_t *)(uintptr_t)map.address;
	}
	step = "queue";
	error = gpu_ioctl(fd, HAKIOS_VGPU_COMMAND, &command);
	uint32_t queue = command.response[4];
	if (error || (int32_t)command.response[1] || !queue) {
		error = error ? error : -5;
		goto failed;
	}
	for (uint32_t fence = 1; fence <= 4; fence++) {
		uint32_t pattern = 0xff000000u | (fence * 0x00300027u);
		uint32_t bytes = fill_commands(maps[0], buffers[1].iova, buffers[2].iova, pattern);
		struct hakios_vgpu_command submit = {
			.command = CCMD_GEM_SUBMIT, .words = 25,
			.data = { 0x02000000, queue, 3, 1, fence,
			    1, buffers[0].resource, (uint32_t)buffers[0].iova, (uint32_t)(buffers[0].iova >> 32),
			    3, buffers[1].resource, (uint32_t)buffers[1].iova, (uint32_t)(buffers[1].iova >> 32),
			    2, buffers[2].resource, (uint32_t)buffers[2].iova, (uint32_t)(buffers[2].iova >> 32),
			    1, 0, 0, bytes, 0, 0, 0, 0 }
		};

		__asm__ volatile ("dmb ish" ::: "memory");
		step = "submit";
		error = gpu_ioctl(fd, HAKIOS_VGPU_COMMAND, &submit);
		if (error)
			goto failed;
		step = "fence";
		error = wait_gpu(fd, queue, fence);
		if (error)
			goto failed;
		__asm__ volatile ("dmb ish" ::: "memory");
		step = "readback";
		for (uint32_t i = 0; i < GPU_WORDS; i++) {
			if (maps[1][i] != pattern || maps[2][i] != pattern) {
				say("gpufill: mismatched word ");
				say_number(i);
				say("\n");
				error = -5;
				goto failed;
			}
		}
	}
	if (present) {
		struct hakios_vgpu_present presentation = {
			.handle = buffers[2].handle, .width = GPU_WIDTH, .height = GPU_HEIGHT,
			.format = HAKIOS_VGPU_BGRX
		};

		step = "present";
		error = gpu_ioctl(fd, HAKIOS_VGPU_PRESENT, &presentation);
		if (error)
			goto failed;
	}
	say("gpufill: passed (4 rounds, 16384 words per buffer)\n");
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	return 0;
failed:
	say("gpufill: ");
	say(step);
	say(" failed: ");
	say_error(error);
	say("\n");
	if (fd >= 0)
		syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	return 1;
}

void
command_gpufill(int argc, char **argv)
{
	(void)gpufill_run(argc, argv);
}

/* The saved program is shared with the kernel's replay test. Here the BOs,
 * mappings, submission, wait and framebuffer handoff belong to a process. */
struct triangle_word {
	uint32_t index, value;
};
struct triangle_buffer {
	uint64_t iova;
	uint32_t size;
	const struct triangle_word *words;
	uint32_t word_count;
};
#include "../../drivers/board/virtio_gpu_triangle.h"

int
gputriangle_run(void)
{
	enum { width = 320, height = 240, count = sizeof(triangle_buffers) / sizeof(triangle_buffers[0]) };
	struct hakios_vgpu_caps caps;
	struct hakios_vgpu_command queue_request = {
		.command = CCMD_IOCTL_SIMPLE, .words = 4, .response_words = 5,
		.data = { 0xc00c644au /* MSM_SUBMITQUEUE_NEW */, 0, 0, 0 }
	};
	struct hakios_vgpu_command submit = {
		.command = CCMD_GEM_SUBMIT, .words = 5 + 4 * count + 8,
		.data = { 0x02000000, 0, count, 1, 1 }
	};
	struct hakios_vgpu_present present = { .width = width, .height = height, .format = HAKIOS_VGPU_RGBX };
	volatile const uint32_t *frame = NULL;
	const char *step = "open";
	long fd = syscall6(SYS_open, (long)HAKIOS_VGPU_PATH, 2, 0, 0, 0, 0);
	long error = fd;

	if (fd < 0)
		goto failed;
	step = "capset";
	error = gpu_ioctl(fd, HAKIOS_VGPU_CAPS, &caps);
	if (error)
		goto failed;
	/* chip_id is the 64-bit field at byte 64 of the msm DRM capset. */
	if (caps.size < 72 || (caps.data[16] | ((uint64_t)caps.data[17] << 32)) != TRIANGLE_CHIP_ID) {
		error = -19;
		goto failed;
	}
	for (uint32_t i = 0; i < count; i++) {
		const struct triangle_buffer *buf = &triangle_buffers[i];
		struct hakios_vgpu_create create = { .size = buf->size, .iova = buf->iova };
		struct hakios_vgpu_map map = { 0 };
		uint32_t *entry = &submit.data[5 + 4 * i];

		step = "allocate";
		error = gpu_ioctl(fd, HAKIOS_VGPU_CREATE, &create);
		if (error)
			goto failed;
		step = "map";
		map.handle = create.handle;
		error = gpu_ioctl(fd, HAKIOS_VGPU_MAP, &map);
		if (error)
			goto failed;
		volatile uint32_t *words = (volatile uint32_t *)(uintptr_t)map.address;
		for (uint32_t j = 0; j < create.size / sizeof(uint32_t); j++)
			words[j] = 0;
		for (uint32_t j = 0; j < buf->word_count; j++)
			words[buf->words[j].index] = buf->words[j].value;
		entry[0] = 3; /* READ|WRITE */
		entry[1] = create.resource;
		entry[2] = (uint32_t)create.iova;
		entry[3] = (uint32_t)(create.iova >> 32);
		if (i == TRIANGLE_OUTPUT) {
			frame = words;
			present.handle = create.handle;
		}
	}
	step = "queue";
	error = gpu_ioctl(fd, HAKIOS_VGPU_COMMAND, &queue_request);
	uint32_t queue = queue_request.response[4];
	if (error || queue_request.response[1] || !queue) {
		error = error ? error : -5;
		goto failed;
	}
	submit.data[1] = queue;
	uint32_t *command = &submit.data[5 + 4 * count];
	command[0] = 1; /* MSM_SUBMIT_CMD_BUF */
	command[1] = TRIANGLE_CMD_BO;
	command[2] = TRIANGLE_CMD_OFFSET;
	command[3] = TRIANGLE_CMD_SIZE;
	__asm__ volatile ("dmb ish" ::: "memory");
	step = "submit";
	error = gpu_ioctl(fd, HAKIOS_VGPU_COMMAND, &submit);
	if (error)
		goto failed;
	step = "fence";
	error = wait_gpu(fd, queue, 1);
	if (error)
		goto failed;
	__asm__ volatile ("dmb ish" ::: "memory");
	step = "pixel check";
	uint32_t magenta = 0;
	for (uint32_t i = 0; i < width * height; i++) {
		uint32_t pixel = frame[i];
		if (pixel == 0xffff00ffu)
			magenta++;
		else if (pixel != 0xff000000u) {
			error = -5;
			goto failed;
		}
	}
	if (magenta != 21600 || frame[0] != 0xff000000u ||
	    frame[width * (height / 2) + width / 2] != 0xffff00ffu) {
		error = -5;
		goto failed;
	}
	step = "present";
	error = gpu_ioctl(fd, HAKIOS_VGPU_PRESENT, &present);
	if (error)
		goto failed;
	say("gputriangle: passed (21600 magenta pixels)\n");
	syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	return 0;
failed:
	say("gputriangle: ");
	say(step);
	say(" failed: ");
	say_error(error);
	say("\n");
	if (fd >= 0)
		syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
	return 1;
}

void
command_gputriangle(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	(void)gputriangle_run();
}
