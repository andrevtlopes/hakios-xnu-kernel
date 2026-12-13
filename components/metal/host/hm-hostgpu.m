// hm-hostgpu: the Mac's GPU for a HakiOS guest under QEMU with hvf -- the host side of /dev/hakios-hostgpu
// (drivers/board/hostgpu.c, boot-arg hostgpu=1).
//
// The guest's RAM is a file this process shares with QEMU (build/mac/run-mac.sh HOSTRAM=FILE; guest physical P at
// file offset P - 0x40000000). The kernel's mailbox is found in it by its signature and its own address; then each
// request is done with Metal and answered. A request names guest memory by its physical runs: they are mapped from
// the file side by side into one range of this process (MAP_FIXED over a reservation), and that range is given to
// the GPU whole (newBufferWithBytesNoCopy) -- so the GPU reads and writes the guest's own pages, no copy either way.
//
// Requests: CLEAR, a 4-byte-a-pixel image filled with a colour by a render pass's clear.
//
// usage: hm-hostgpu RAMFILE      (runs until the file goes away or it is stopped; says each request on stdout)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../../../include/board/hostgpu.h"

static const uint64_t kRamBase = 0x40000000ull;   // QEMU virt: where the guest's RAM starts

// drivers/board/hostgpu.c's, field for field
struct hostgpu_run {
	uint64_t phys, length;
};
struct hostgpu_mailbox {
	char magic[16];
	uint64_t self;
	uint32_t version, size;
	volatile uint32_t request;
	volatile uint32_t done;
	volatile int32_t status;
	uint32_t host_seen;
	uint32_t op;
	uint32_t width, height, row_bytes, format;
	float color[4];
	uint64_t offset;
	uint32_t runs, pad;
	uint64_t gpu_ns;
	uint8_t reserved[64];
};

static uint8_t *ram;
static uint64_t ramSize;
static int ramFd;

static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// the live mailbox: its signature at a page's start and its own address there (an old one, of a boot before, would
// say another)
static struct hostgpu_mailbox *find_mailbox(void)
{
	for (uint64_t off = 0; off + sizeof(struct hostgpu_mailbox) <= ramSize; off += 0x4000) {
		struct hostgpu_mailbox *m = (struct hostgpu_mailbox *)(ram + off);
		if (memcmp(m->magic, HAKIOS_HOSTGPU_MAGIC, 16) == 0 && m->self == off + kRamBase &&
		    m->version == HAKIOS_HOSTGPU_VERSION) {
			return m;
		}
	}
	return NULL;
}

// the guest memory a request names, side by side in this process: its address, or NULL (*ERROR why)
static uint8_t *map_runs(const struct hostgpu_mailbox *m, uint64_t *length, int *error)
{
	const struct hostgpu_run *run = (const struct hostgpu_run *)(m + 1);
	const uint64_t page = (uint64_t)getpagesize();
	uint64_t total = 0;

	for (uint32_t i = 0; i < m->runs; i++) {
		if (run[i].phys < kRamBase || run[i].phys - kRamBase + run[i].length > ramSize || run[i].phys % page ||
		    run[i].length % page) {
			fprintf(stderr, "run %u: %#llx, %llu bytes: outside the RAM or not in whole %llu-byte pages\n", i,
				(unsigned long long)run[i].phys, (unsigned long long)run[i].length, (unsigned long long)page);
			*error = EINVAL;
			return NULL;
		}
		total += run[i].length;
	}
	uint8_t *va = mmap(NULL, total, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (va == MAP_FAILED) {
		*error = ENOMEM;
		return NULL;
	}
	uint64_t at = 0;
	for (uint32_t i = 0; i < m->runs; i++) {
		if (mmap(va + at, run[i].length, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ramFd,
			 (off_t)(run[i].phys - kRamBase)) == MAP_FAILED) {
			munmap(va, total);
			*error = errno;
			return NULL;
		}
		at += run[i].length;
	}
	*length = total;
	return va;
}

static int do_clear(id<MTLDevice> dev, id<MTLCommandQueue> queue, struct hostgpu_mailbox *m)
{
	if (m->format != 'BGRA') {
		return ENOTSUP;
	}
	uint64_t length = 0;
	int error = 0;
	uint8_t *va = map_runs(m, &length, &error);
	if (va == NULL) {
		return error;
	}
	if (m->offset + (uint64_t)m->row_bytes * m->height > length) {
		munmap(va, length);
		return EINVAL;
	}
	@autoreleasepool {
		id<MTLBuffer> buffer = [dev newBufferWithBytesNoCopy:va length:length options:MTLResourceStorageModeShared
							   deallocator:nil];
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
											     width:m->width height:m->height mipmapped:NO];
		td.storageMode = MTLStorageModeShared;
		td.usage = MTLTextureUsageRenderTarget;
		id<MTLTexture> image = buffer != nil ? [buffer newTextureWithDescriptor:td offset:m->offset bytesPerRow:m->row_bytes] : nil;
		if (image == nil) {
			munmap(va, length);
			return EINVAL;
		}
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = image;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		pass.colorAttachments[0].clearColor = MTLClearColorMake(m->color[0], m->color[1], m->color[2], m->color[3]);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		[[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		m->gpu_ns = (uint64_t)(([cb GPUEndTime] - [cb GPUStartTime]) * 1e9);
		error = [cb error] != nil ? EIO : 0;
	}
	munmap(va, length);
	return error;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 2) {
		fprintf(stderr, "usage: %s RAMFILE\n", argv[0]);
		return 2;
	}
	struct stat st;
	ramFd = open(argv[1], O_RDWR);
	if (ramFd < 0 || fstat(ramFd, &st) != 0) {
		perror(argv[1]);
		return 1;
	}
	ramSize = (uint64_t)st.st_size;
	ram = mmap(NULL, ramSize, PROT_READ | PROT_WRITE, MAP_SHARED, ramFd, 0);
	if (ram == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	id<MTLCommandQueue> queue = [dev newCommandQueue];
	printf("hm-hostgpu: %s, the guest's RAM %llu MB; looking for the mailbox\n", [[dev name] UTF8String],
	       (unsigned long long)(ramSize >> 20));

	struct hostgpu_mailbox *m = NULL;
	double lastLook = 0;
	uint32_t served = 0;
	for (;;) {
		if (m == NULL || memcmp(m->magic, HAKIOS_HOSTGPU_MAGIC, 16) != 0) {
			if (now_ms() - lastLook < 1000) {
				usleep(100000);
				continue;
			}
			lastLook = now_ms();
			struct hostgpu_mailbox *found = find_mailbox();
			if (found != m && found != NULL) {
				printf("hm-hostgpu: the mailbox at guest %#llx (request %u, done %u)\n", (unsigned long long)found->self,
				       found->request, found->done);
				// whatever was asked before this process came is answered as not done
				found->done = found->request;
			}
			m = found;
			continue;
		}
		const uint32_t request = __atomic_load_n(&m->request, __ATOMIC_ACQUIRE);
		if (request == m->done) {
			m->host_seen++;
			usleep(500);
			continue;
		}
		const double t0 = now_ms();
		int status;
		switch (m->op) {
		case HAKIOS_HOSTGPU_OP_CLEAR: status = do_clear(dev, queue, m); break;
		case HAKIOS_HOSTGPU_OP_NONE: status = ECANCELED; break;
		default: status = ENOTSUP; break;
		}
		m->status = status;
		served++;
		if (served <= 10 || status != 0 || served % 50 == 0) {
			printf("hm-hostgpu: request %u (op %u, %ux%u, %u runs): %s in %.2f ms, %.3f ms of the GPU's\n", request, m->op,
			       m->width, m->height, m->runs, status ? strerror(status) : "done", now_ms() - t0, m->gpu_ns / 1e6);
		}
		__atomic_store_n(&m->done, request, __ATOMIC_RELEASE);
	}
}
