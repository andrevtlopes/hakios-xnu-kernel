/*
 * IOSurfaces in the VM, the two designs measured on the Quest's kgsl (8 MiB = one 1920x1080 frame):
 *   A  option 2: ordinary process memory (QEMU's guest RAM is this) imported by address, per surface
 *   B  option 1: a dma-heap buffer allocated, mapped and imported (what the host does for every guest BO today)
 * For each: the cost of making and freeing it, the flags kgsl kept, the CPU's bandwidth over it, and whether the
 * GPU sees the CPU's writes and the CPU the GPU's with no cache maintenance (I/O coherence).
 * Build (static, arm64 Linux; msm_kgsl.h from the Quest's kernel sources, as for the Phase 0 kgsl probes):
 *   gcc -O2 -static -D__user= -o kgsl-import-bench kgsl-import-bench.c
 * Run it on the Quest as the shell user, with no QEMU running. Results: Documentation/roadmap.md, "IOSurfaces in the VM".
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/dma-heap.h>
#include "msm_kgsl.h"

#define SZ (8u << 20)
#define ROUNDS 20
#define COHERENT (KGSL_MEMFLAGS_IOCOHERENT | ((uint64_t)KGSL_CACHEMODE_WRITEBACK << KGSL_CACHEMODE_SHIFT))

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static unsigned parity(uint32_t v) { return (0x9669 >> (0xf & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^ (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1; }
static uint32_t pkt7(unsigned op, unsigned cnt) { return 0x70000000u | cnt | (parity(cnt) << 15) | ((op & 0x7f) << 16) | (parity(op) << 23); }
#define CP_MEM_WRITE 0x3d
#define CP_MEM_TO_MEM 0x73

static int kfd;

static int import(unsigned type, void *priv, size_t len, uint64_t flags, unsigned *id, uint64_t *gpu, uint64_t *kept)
{
	struct kgsl_gpuobj_import imp = { .priv = (uint64_t)(uintptr_t)priv, .priv_len = len, .type = type, .flags = flags };
	if (ioctl(kfd, IOCTL_KGSL_GPUOBJ_IMPORT, &imp)) return -errno;
	struct kgsl_gpuobj_info info = { .id = imp.id };
	if (ioctl(kfd, IOCTL_KGSL_GPUOBJ_INFO, &info)) return -errno;
	*id = imp.id; *gpu = info.gpuaddr; if (kept) *kept = info.flags;
	return 0;
}
static void release(unsigned id) { struct kgsl_gpuobj_free f = { .id = id }; ioctl(kfd, IOCTL_KGSL_GPUOBJ_FREE, &f); }

static int heap_buffer(int *dmafd, void **cpu)
{
	int h = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
	if (h < 0) return -errno;
	struct dma_heap_allocation_data ad = { .len = SZ, .fd_flags = O_RDWR | O_CLOEXEC };
	int r = ioctl(h, DMA_HEAP_IOCTL_ALLOC, &ad) ? -errno : 0;
	close(h);
	if (r) return r;
	*cpu = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, ad.fd, 0);
	if (*cpu == MAP_FAILED) { close(ad.fd); return -errno; }
	*dmafd = ad.fd;
	return 0;
}

static void bandwidth(const char *what, void *p)
{
	double t0 = now_ms();
	for (int i = 0; i < 10; i++) memset(p, i, SZ);
	double t1 = now_ms();
	volatile uint64_t sum = 0;
	for (int i = 0; i < 10; i++) for (size_t j = 0; j < SZ / 8; j += 1) sum += ((uint64_t *)p)[j];
	double t2 = now_ms();
	printf("  %-34s write %6.0f MB/s, read %6.0f MB/s\n", what, 10 * SZ / 1e3 / (t1 - t0), 10 * SZ / 1e3 / (t2 - t1));
}

/* the GPU copies a word the CPU wrote (does it see the CPU's cache?) and writes one of its own (does the CPU see it?) */
static void coherence(const char *what, volatile uint32_t *cpu, uint64_t gpu, unsigned ctx, volatile uint32_t *cmd, uint64_t cmdgpu, unsigned cmdid)
{
	cpu[0] = 0x5eed0000u ^ (uint32_t)gpu; cpu[1] = 0; cpu[2] = 0;
	unsigned n = 0;
	cmd[n++] = pkt7(CP_MEM_TO_MEM, 5); cmd[n++] = 0;
	cmd[n++] = (uint32_t)(gpu + 4); cmd[n++] = (uint32_t)((gpu + 4) >> 32);
	cmd[n++] = (uint32_t)gpu; cmd[n++] = (uint32_t)(gpu >> 32);
	cmd[n++] = pkt7(CP_MEM_WRITE, 3); cmd[n++] = (uint32_t)(gpu + 8); cmd[n++] = (uint32_t)((gpu + 8) >> 32); cmd[n++] = 0xC0FFEE42;
	struct kgsl_command_object co = { .gpuaddr = cmdgpu, .size = n * 4, .flags = KGSL_CMDLIST_IB, .id = cmdid };
	struct kgsl_gpu_command gc = { .cmdlist = (uint64_t)(uintptr_t)&co, .cmdsize = sizeof co, .numcmds = 1, .context_id = ctx };
	if (ioctl(kfd, IOCTL_KGSL_GPU_COMMAND, &gc)) { printf("  %-34s submit: %s\n", what, strerror(errno)); return; }
	struct kgsl_device_waittimestamp_ctxtid wt = { .context_id = ctx, .timestamp = gc.timestamp, .timeout = 2000 };
	if (ioctl(kfd, IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &wt)) { printf("  %-34s wait: %s\n", what, strerror(errno)); return; }
	printf("  %-34s GPU read the CPU's word: %s; CPU read the GPU's: %s\n", what,
	       cpu[1] == cpu[0] ? "yes" : "NO", cpu[2] == 0xC0FFEE42 ? "yes" : "NO");
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	kfd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
	if (kfd < 0) { printf("kgsl: %s\n", strerror(errno)); return 1; }
	printf("== kgsl_import_bench, %u MiB buffers, %d rounds each\n", SZ >> 20, ROUNDS);

	/* A: anonymous memory, touched, as QEMU's guest RAM is */
	void *anon = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	memset(anon, 1, SZ);
	uint64_t flagsets[2] = { 0, COHERENT };
	const char *names[2] = { "default", "IOCOHERENT+WRITEBACK" };
	unsigned keep_id = 0; uint64_t keep_gpu = 0;
	for (int f = 0; f < 2; f++) {
		struct kgsl_gpuobj_import_useraddr ua = { .virtaddr = (uint64_t)(uintptr_t)anon };
		double total = 0; int r = 0; uint64_t kept = 0; unsigned id = 0; uint64_t gpu = 0;
		for (int i = 0; i < ROUNDS && !r; i++) {
			double t0 = now_ms();
			r = import(KGSL_USER_MEM_TYPE_ADDR, &ua, SZ, flagsets[f], &id, &gpu, &kept);
			if (!r && !(f == 1 && i == ROUNDS - 1)) release(id);
			total += now_ms() - t0;
		}
		if (r) printf("A user memory import, %-20s refused: %s\n", names[f], strerror(-r));
		else printf("A user memory import, %-20s %.3f ms per import+free; kgsl kept flags %#llx (iocoherent %s, cachemode %llu)\n",
		            names[f], total / ROUNDS, (unsigned long long)kept, kept & KGSL_MEMFLAGS_IOCOHERENT ? "yes" : "no",
		            (unsigned long long)((kept & KGSL_CACHEMODE_MASK) >> KGSL_CACHEMODE_SHIFT));
		if (!r && f == 1) { keep_id = id; keep_gpu = gpu; }
	}

	/* B: what the host does for each guest BO today */
	double total = 0; int r = 0; uint64_t kept = 0;
	int dmafd = -1; void *dcpu = NULL; unsigned did = 0; uint64_t dgpu = 0;
	for (int i = 0; i < ROUNDS && !r; i++) {
		double t0 = now_ms();
		r = heap_buffer(&dmafd, &dcpu);
		struct kgsl_gpuobj_import_dma_buf db = { .fd = dmafd };
		if (!r) r = import(KGSL_USER_MEM_TYPE_DMABUF, &db, sizeof db, COHERENT, &did, &dgpu, &kept);
		if (!r) memset(dcpu, 0, SZ);   /* (the guest's first touch: the kernel zeroes it) */
		total += now_ms() - t0;
		if (!r && i < ROUNDS - 1) { release(did); munmap(dcpu, SZ); close(dmafd); }
	}
	if (r) printf("B dma-heap buffer: %s\n", strerror(-r));
	else printf("B dma-heap alloc+map+import+clear   %.3f ms per buffer; kgsl kept flags %#llx (iocoherent %s, cachemode %llu)\n",
	            total / ROUNDS, (unsigned long long)kept, kept & KGSL_MEMFLAGS_IOCOHERENT ? "yes" : "no",
	            (unsigned long long)((kept & KGSL_CACHEMODE_MASK) >> KGSL_CACHEMODE_SHIFT));

	printf("CPU bandwidth (the host side of the guest's CPU access):\n");
	bandwidth("A anonymous memory", anon);
	if (!r) bandwidth("B dma-heap buffer (mmap)", dcpu);

	printf("I/O coherence (no cache maintenance anywhere):\n");
	struct kgsl_drawctxt_create dc = { .flags = KGSL_CONTEXT_NO_GMEM_ALLOC | KGSL_CONTEXT_PREAMBLE | KGSL_CONTEXT_PER_CONTEXT_TS |
		(KGSL_CONTEXT_TYPE_GL << KGSL_CONTEXT_TYPE_SHIFT) };
	if (ioctl(kfd, IOCTL_KGSL_DRAWCTXT_CREATE, &dc)) { printf("  context: %s\n", strerror(errno)); return 1; }
	int cfd; void *ccpu; unsigned cid; uint64_t cgpu;
	if (heap_buffer(&cfd, &ccpu)) return 1;
	struct kgsl_gpuobj_import_dma_buf cdb = { .fd = cfd };
	if (import(KGSL_USER_MEM_TYPE_DMABUF, &cdb, sizeof cdb, COHERENT, &cid, &cgpu, NULL)) return 1;
	if (keep_id) coherence("A user memory, IOCOHERENT", anon, keep_gpu, dc.drawctxt_id, ccpu, cgpu, cid);
	if (!r) coherence("B dma-heap buffer, IOCOHERENT", dcpu, dgpu, dc.drawctxt_id, ccpu, cgpu, cid);
	printf("== done\n");
	return 0;
}
