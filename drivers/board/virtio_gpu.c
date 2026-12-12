/*
 * A virtio GPU (QEMU's virtio-gpu-device): the display, through the device rather than through memory the host
 * happens to scan. Only with boot-arg virtio_gpu=1: the bus address is QEMU's and means nothing on the phone.
 *
 * What it is for. On a Quest 3 the guest runs in QEMU and the headset's Adreno draws for it: the guest's Turnip
 * builds the GPU's own commands and hands them over through this device's 3D contexts ("native context"), and a
 * frame comes back to the headset as one of its resources set as a scanout. This file is the first step of that:
 * the device found and set going, its control queue, and 2D scanout.
 *
 * 2D scanout, as it is now. The loader's framebuffer (UEFI's, on QEMU ramfb's) stays what the text console and
 * MiniIOMobileFramebuffer draw into. Its memory becomes the backing of a 2D resource of the same size, set as
 * scanout 0; a thread hands what is drawn to the host -- a transfer and a flush -- virtio_gpu_hz times a second
 * (default 30: each tick copies the whole framebuffer, host work where QEMU runs on a headset).
 * Nothing that draws knows the GPU is there. (QEMU's own window then shows the virtio GPU's output;
 * until a scanout is set it says "Display output is not active".)
 *
 * The protocol is the virtio specification's (version 1.2, "GPU Device"): requests on the control queue, each a
 * header and its fields, each answered by a header with a response type. One request at a time, the used ring
 * watched until it comes back, as virtio_blk.c does: QEMU answers a 2D request at once.
 *
 * Under QEMU's "virt" machine the transport is virtio-mmio and must be the current one, not "legacy"
 * (-global virtio-mmio.force-legacy=false):
 *
 *   -device virtio-gpu-device        (and -device ramfb still, for UEFI's screen and the console until then)
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/board/virtio_gpu.h>
#include <sys/board/virtio_gpu_user.h>
#include <console/video_console.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "virtio.h"
#include "kernel.h"

extern struct vc_info vinfo;            /* the loader's framebuffer, as the text console knows it */

#define QUEUE_SIZE              64

/* features (the device's and ours): bit numbers */
#define VIRTIO_GPU_F_VIRGL              0       /* 3D (VIRGL) commands */
#define VIRTIO_GPU_F_EDID               1
#define VIRTIO_GPU_F_RESOURCE_UUID      2
#define VIRTIO_GPU_F_RESOURCE_BLOB      3
#define VIRTIO_GPU_F_CONTEXT_INIT       4       /* contexts of a given kind: what native contexts are */
#define VIRTIO_F_VERSION_1              32

/* requests */
#define CMD_GET_DISPLAY_INFO            0x0100
#define CMD_RESOURCE_CREATE_2D          0x0101
#define CMD_RESOURCE_UNREF              0x0102
#define CMD_SET_SCANOUT                 0x0103
#define CMD_RESOURCE_FLUSH              0x0104
#define CMD_TRANSFER_TO_HOST_2D         0x0105
#define CMD_RESOURCE_ATTACH_BACKING     0x0106
#define CMD_GET_CAPSET_INFO             0x0108
#define CMD_GET_CAPSET                  0x0109
#define CMD_RESOURCE_CREATE_BLOB        0x010c
#define CMD_SET_SCANOUT_BLOB            0x010d

/* answers */
#define RESP_OK_NODATA                  0x1100
#define RESP_OK_DISPLAY_INFO            0x1101
#define RESP_OK_CAPSET_INFO             0x1102
#define RESP_OK_CAPSET                  0x1103
#define RESP_OK_MAP_INFO                0x1106
#define RESP_ERR_FIRST                  0x1200

/* capability set ids (the device's config lists them by index) */
#define CAPSET_DRM                      6       /* a DRM native context */
#define CONTEXT_TYPE_MSM                1       /* virgl_renderer_capset_drm.context_type */

/* RESOURCE_CREATE_BLOB */
#define BLOB_MEM_GUEST                  1       /* the guest's own pages, nothing on the host's side */
#define BLOB_MEM_HOST3D                 2       /* the host allocates the backing store */
#define BLOB_MEM_HOST3D_GUEST           3       /* the guest supplies the backing pages */
#define BLOB_FLAG_USE_MAPPABLE          0x0001

/* Guest physical base of the device's hostmem window, where RESOURCE_MAP_BLOB
 * mappings appear. Upstream QEMU maps hostmem only for the PCI device (a BAR);
 * our patched mmio module maps it at this fixed address instead (see
 * hw/display/virtio-gpu-gl.c in the QEMU tree). Above the virt machine's RAM. */
#define HOSTMEM_BASE                    0x200000000ULL

#define FORMAT_B8G8R8X8_UNORM           2       /* the framebuffer's 32-bit pixels: bytes blue, green, red, unused */
#define FORMAT_R8G8B8X8_UNORM           134     /* linear Vulkan RGBA readback bytes */

#define MAX_SCANOUTS                    16
#define FB_RESOURCE                     1       /* the resource over the loader's framebuffer */

/* the device's configuration (VIRTIO_CONFIG) */
#define CONFIG_EVENTS_READ              0x00
#define CONFIG_EVENTS_CLEAR             0x04
#define CONFIG_NUM_SCANOUTS             0x08
#define CONFIG_NUM_CAPSETS              0x0c

struct vq_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};
struct vq_avail {
	uint16_t flags;
	uint16_t idx;
	uint16_t ring[QUEUE_SIZE];
};
struct vq_used {
	uint16_t flags;
	uint16_t idx;
	struct {
		uint32_t id;
		uint32_t len;
	} ring[QUEUE_SIZE];
};

struct gpu_hdr {
	uint32_t type;
	uint32_t flags;
	uint64_t fence_id;
	uint32_t ctx_id;
	uint8_t  ring_idx;
	uint8_t  padding[3];
};
struct gpu_rect {
	uint32_t x, y, width, height;
};
struct gpu_display_info {
	struct gpu_hdr hdr;
	struct {
		struct gpu_rect r;
		uint32_t enabled;
		uint32_t flags;
	} pmodes[MAX_SCANOUTS];
};
struct gpu_resource_create_2d {
	struct gpu_hdr hdr;
	uint32_t resource_id, format, width, height;
};
struct gpu_attach_backing {
	struct gpu_hdr hdr;
	uint32_t resource_id, nr_entries;
	struct {
		uint64_t addr;
		uint32_t length;
		uint32_t padding;
	} entries[1];                   /* (the framebuffer is one run of physical memory) */
};
struct gpu_set_scanout {
	struct gpu_hdr hdr;
	struct gpu_rect r;
	uint32_t scanout_id, resource_id;
};
struct gpu_transfer_to_host_2d {
	struct gpu_hdr hdr;
	struct gpu_rect r;
	uint64_t offset;
	uint32_t resource_id, padding;
};
struct gpu_resource_flush {
	struct gpu_hdr hdr;
	struct gpu_rect r;
	uint32_t resource_id, padding;
};
struct gpu_get_capset_info {
	struct gpu_hdr hdr;
	uint32_t capset_index, padding;
};
struct gpu_capset_info {
	struct gpu_hdr hdr;
	uint32_t capset_id, capset_max_version, capset_max_size, padding;
};
struct gpu_get_capset {
	struct gpu_hdr hdr;
	uint32_t capset_id, capset_version;
};
/* virgl_renderer_capset_drm, the DRM capset's payload (drm_hw.h) */
struct gpu_capset_drm {
	uint32_t wire_format_version, version_major, version_minor, version_patchlevel;
	uint32_t context_type, pad;
	uint32_t has_cached_coherent, priorities;
	uint64_t va_start, va_size;
	uint32_t gpu_id, gmem_size;
	uint64_t gmem_base, chip_id;
	uint32_t max_freq, highest_bank_bit;
	uint64_t ubwc_swizzle, macrotile_mode;
	uint32_t has_raytracing, has_preemption;
	uint64_t uche_trap_base;
};
struct gpu_create_blob {
	struct gpu_hdr hdr;
	uint32_t resource_id, blob_mem, blob_flags, nr_entries;
	uint64_t blob_id, size;
	struct {
		uint64_t addr;
		uint32_t length, padding;
	} entries[1];
};
struct gpu_map_blob {
	struct gpu_hdr hdr;
	uint32_t resource_id, padding;
	uint64_t offset;
};
struct gpu_unmap_blob {
	struct gpu_hdr hdr;
	uint32_t resource_id, padding;
};
struct gpu_set_scanout_blob {
	struct gpu_hdr hdr;
	struct gpu_rect r;
	uint32_t scanout_id, resource_id, width, height, format, padding;
	uint32_t strides[4], offsets[4];
};

/* the ring and one request with its answer share a page */
#define OFFSET_DESC             0x0000
#define OFFSET_AVAIL            0x0400
#define OFFSET_USED             0x0800
#define OFFSET_REQUEST          0x1000
#define OFFSET_RESPONSE         0x2000
#define REQUEST_MAX             (OFFSET_RESPONSE - OFFSET_REQUEST)
#define RESPONSE_MAX            0x1000

struct gpu_device {
	vm_offset_t          regs;
	vm_offset_t          page;
	uint64_t             page_phys;
	struct vq_desc      *desc;
	struct vq_avail     *avail;
	struct vq_used      *used;
	uint8_t             *request;
	uint8_t             *response;
	uint16_t             seen;
	uint64_t             features;          /* what the device offered */
	uint32_t             scanouts, capsets;
	uint32_t             drm_capset_id;     /* CAPSET_DRM's id, 0 if none offered */
	uint32_t             width, height;     /* of the resource over the framebuffer */
	lck_mtx_t            lock;
};

static LCK_GRP_DECLARE(gpu_lck_grp, "hakios-virtio-gpu");
static struct gpu_device gpu_dev;
static bool gpu_ready;
static struct gpu_device *gpu_driven;   /* the device set going: reset on the way back to the loader */
static uint32_t gpu_hz = 30;
static uint32_t gpu_test_3d;  /* virtio_gpu_test=1 runs one VirGL clear and readback at boot */
static uint32_t gpu_native_test;  /* 1 through 3: copy tests, 4: Turnip draw replay */
static uint32_t gpu_user_enabled;
static bool gpu_native_scanout;   /* the native test put its own frame on scanout 0 */

static inline uint32_t
reg_read(struct gpu_device *d, uint32_t reg)
{
	return *(volatile uint32_t *)(d->regs + reg);
}

static inline void
reg_write(struct gpu_device *d, uint32_t reg, uint32_t value)
{
	*(volatile uint32_t *)(d->regs + reg) = value;
}

static inline void
reg_write64(struct gpu_device *d, uint32_t reg, uint64_t value)
{
	reg_write(d, reg, (uint32_t)value);
	reg_write(d, reg + 4, (uint32_t)(value >> 32));
}

static const char *
cmd_name(uint32_t type)
{
	switch (type) {
	case CMD_GET_DISPLAY_INFO:        return "GET_DISPLAY_INFO";
	case CMD_RESOURCE_CREATE_2D:      return "RESOURCE_CREATE_2D";
	case CMD_SET_SCANOUT:             return "SET_SCANOUT";
	case CMD_RESOURCE_FLUSH:          return "RESOURCE_FLUSH";
	case CMD_TRANSFER_TO_HOST_2D:     return "TRANSFER_TO_HOST_2D";
	case CMD_RESOURCE_ATTACH_BACKING: return "RESOURCE_ATTACH_BACKING";
	case CMD_GET_CAPSET_INFO:         return "GET_CAPSET_INFO";
	case CMD_GET_CAPSET:              return "GET_CAPSET";
	case CMD_RESOURCE_CREATE_BLOB:    return "RESOURCE_CREATE_BLOB";
	case CMD_SET_SCANOUT_BLOB:        return "SET_SCANOUT_BLOB";
	default:                          return "a request";
	}
}

/* where a request goes on past d->request: physical runs the device reads after it, in order */
struct gpu_tail {
	uint64_t phys;
	uint32_t length;
};
#define GPU_TAIL_MAX            (QUEUE_SIZE - 2)

/*
 * One request: `len` bytes already in d->request, then the `tails` runs of TAIL, answered into d->response (`answer`
 * bytes at most). Returns the answer's type, 0 if none came. The device lock held.
 */
static uint32_t
gpu_command_tail(struct gpu_device *d, size_t len, const struct gpu_tail *tail, unsigned tails, size_t answer)
{
	struct gpu_hdr *hdr = (struct gpu_hdr *)d->request;
	struct gpu_hdr *resp = (struct gpu_hdr *)d->response;
	uint64_t deadline;

	if (tails > GPU_TAIL_MAX)
		return 0;
	bzero(d->response, answer);
	d->desc[0].addr = d->page_phys + OFFSET_REQUEST;
	d->desc[0].len = (uint32_t)len;
	d->desc[0].flags = DESC_F_NEXT;
	d->desc[0].next = 1;
	for (unsigned i = 0; i < tails; i++) {
		d->desc[1 + i].addr = tail[i].phys;
		d->desc[1 + i].len = tail[i].length;
		d->desc[1 + i].flags = DESC_F_NEXT;
		d->desc[1 + i].next = (uint16_t)(2 + i);
	}
	d->desc[1 + tails].addr = d->page_phys + OFFSET_RESPONSE;
	d->desc[1 + tails].len = (uint32_t)answer;
	d->desc[1 + tails].flags = DESC_F_WRITE;
	d->desc[1 + tails].next = 0;

	d->avail->flags = AVAIL_F_NO_INTERRUPT;
	d->avail->ring[d->avail->idx % QUEUE_SIZE] = 0;
	__builtin_arm_dmb(0xb);
	d->avail->idx++;
	__builtin_arm_dmb(0xb);
	reg_write(d, VIRTIO_QUEUE_NOTIFY, 0);

	clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
	for (;;) {
		__builtin_arm_dmb(0xb);
		if (d->used->idx != d->seen) {
			d->seen = d->used->idx;
			VIRTIO_USED_READ_BARRIER();
			break;
		}
		if (mach_absolute_time() > deadline) {
			/* (the request stays the device's: nothing more is asked of it, as in virtio_blk.c) */
			printf("virtio-gpu: %s went unanswered: the GPU is given up on\n", cmd_name(hdr->type));
			gpu_ready = false;
			return 0;
		}
		delay(10);
	}
	reg_write(d, VIRTIO_INTERRUPT_ACK, reg_read(d, 0x060));
	if (resp->type >= RESP_ERR_FIRST) {
		printf("virtio-gpu: %s refused: 0x%x\n", cmd_name(hdr->type), resp->type);
	}
	return resp->type;
}

/* One request: `len` bytes already in d->request (gpu_command_tail with no tail). */
static uint32_t
gpu_command(struct gpu_device *d, size_t len, size_t answer)
{
	return gpu_command_tail(d, len, NULL, 0, answer);
}

static void *
request(struct gpu_device *d, uint32_t type, size_t len)
{
	struct gpu_hdr *hdr = (struct gpu_hdr *)d->request;

	bzero(d->request, len);
	hdr->type = type;
	return d->request;
}

static bool
gpu_attach(struct gpu_device *d, int slot)
{
	uint32_t lo, hi;

	if (kmem_alloc(kernel_map, &d->page, OFFSET_RESPONSE + RESPONSE_MAX + (gpu_test_3d ? sizeof(uint32_t) : 0),
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	/* (one allocation, but its pages need not be next to each other: each part is inside one 4 KB run) */
	d->page_phys = kvtophys(d->page);
	if (kvtophys(d->page + OFFSET_REQUEST) != d->page_phys + OFFSET_REQUEST ||
	    kvtophys(d->page + OFFSET_RESPONSE) != d->page_phys + OFFSET_RESPONSE) {
		printf("virtio-gpu: its ring's memory is not contiguous\n");
		return false;
	}
	d->desc = (struct vq_desc *)(d->page + OFFSET_DESC);
	d->avail = (struct vq_avail *)(d->page + OFFSET_AVAIL);
	d->used = (struct vq_used *)(d->page + OFFSET_USED);
	d->request = (uint8_t *)(d->page + OFFSET_REQUEST);
	d->response = (uint8_t *)(d->page + OFFSET_RESPONSE);

	reg_write(d, VIRTIO_STATUS, 0);
	reg_write(d, VIRTIO_STATUS, STATUS_ACKNOWLEDGE);
	reg_write(d, VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER);
	reg_write(d, VIRTIO_DEVICE_FEATURES_SEL, 0);
	lo = reg_read(d, VIRTIO_DEVICE_FEATURES);
	reg_write(d, VIRTIO_DEVICE_FEATURES_SEL, 1);
	hi = reg_read(d, VIRTIO_DEVICE_FEATURES);
	d->features = ((uint64_t)hi << 32) | lo;
	/* 2D needs none of the low features; bit 32 is VIRTIO_F_VERSION_1 */
	uint32_t want = 0;

	if (gpu_test_3d || gpu_native_test || gpu_user_enabled) {
		want |= (1u << VIRTIO_GPU_F_VIRGL);
	}
	if (gpu_native_test || gpu_user_enabled) {
		want |= (1u << VIRTIO_GPU_F_CONTEXT_INIT) | (1u << VIRTIO_GPU_F_RESOURCE_BLOB);
	}
	reg_write(d, VIRTIO_DRIVER_FEATURES_SEL, 0);
	reg_write(d, VIRTIO_DRIVER_FEATURES, lo & want);
	reg_write(d, VIRTIO_DRIVER_FEATURES_SEL, 1);
	reg_write(d, VIRTIO_DRIVER_FEATURES, 1);
	reg_write(d, VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK);
	if (!(reg_read(d, VIRTIO_STATUS) & STATUS_FEATURES_OK)) {
		printf("virtio-gpu: slot %d: features refused\n", slot);
		return false;
	}
	d->scanouts = reg_read(d, VIRTIO_CONFIG + CONFIG_NUM_SCANOUTS);
	d->capsets = reg_read(d, VIRTIO_CONFIG + CONFIG_NUM_CAPSETS);

	reg_write(d, VIRTIO_QUEUE_SEL, 0);      /* the control queue (1, the cursor's, is left alone) */
	if (reg_read(d, VIRTIO_QUEUE_NUM_MAX) < QUEUE_SIZE) {
		printf("virtio-gpu: slot %d: control queue of %u\n", slot, reg_read(d, VIRTIO_QUEUE_NUM_MAX));
		return false;
	}
	reg_write(d, VIRTIO_QUEUE_NUM, QUEUE_SIZE);
	reg_write64(d, VIRTIO_QUEUE_DESC, d->page_phys + OFFSET_DESC);
	reg_write64(d, VIRTIO_QUEUE_DRIVER, d->page_phys + OFFSET_AVAIL);
	reg_write64(d, VIRTIO_QUEUE_DEVICE, d->page_phys + OFFSET_USED);
	__builtin_arm_dmb(0xb);
	reg_write(d, VIRTIO_QUEUE_READY, 1);
	reg_write(d, VIRTIO_STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK);
	gpu_driven = d;
	return true;
}

/* What the device can do and shows: its features, its scanouts' sizes, the kinds of 3D context it offers */
static void
gpu_describe(struct gpu_device *d)
{
	struct gpu_display_info *info;

	printf("virtio-gpu: features 0x%llx:%s%s%s%s%s; %u scanouts, %u capability sets\n", d->features,
	    (d->features & (1ULL << VIRTIO_GPU_F_VIRGL)) ? " virgl" : "",
	    (d->features & (1ULL << VIRTIO_GPU_F_EDID)) ? " edid" : "",
	    (d->features & (1ULL << VIRTIO_GPU_F_RESOURCE_UUID)) ? " resource-uuid" : "",
	    (d->features & (1ULL << VIRTIO_GPU_F_RESOURCE_BLOB)) ? " resource-blob" : "",
	    (d->features & (1ULL << VIRTIO_GPU_F_CONTEXT_INIT)) ? " context-init" : "",
	    d->scanouts, d->capsets);
	(void)request(d, CMD_GET_DISPLAY_INFO, sizeof(struct gpu_hdr));
	if (gpu_command(d, sizeof(struct gpu_hdr), sizeof(*info)) == RESP_OK_DISPLAY_INFO) {
		info = (struct gpu_display_info *)d->response;
		for (uint32_t i = 0; i < d->scanouts && i < MAX_SCANOUTS; i++) {
			printf("virtio-gpu: scanout %u: %ux%u%s\n", i, info->pmodes[i].r.width, info->pmodes[i].r.height,
			    info->pmodes[i].enabled ? " (enabled)" : "");
		}
	}
	for (uint32_t i = 0; gpu_ready && i < d->capsets; i++) {
		struct gpu_get_capset_info *q = request(d, CMD_GET_CAPSET_INFO, sizeof(*q));

		q->capset_index = i;
		if (gpu_command(d, sizeof(*q), sizeof(struct gpu_capset_info)) == RESP_OK_CAPSET_INFO) {
			struct gpu_capset_info *c = (struct gpu_capset_info *)d->response;
			printf("virtio-gpu: capability set %u: id %u, version %u, %u bytes\n", i, c->capset_id,
			    c->capset_max_version, c->capset_max_size);
			if (c->capset_id == CAPSET_DRM) {
				d->drm_capset_id = c->capset_id;
			}
		}
	}
}

/* The VirGL v1 context (the default context type when CONTEXT_INIT is not negotiated).
 * IDs belong to this driver. The framebuffer has resource 1; the test uses resource 2.
 * All payload words are little-endian, like the virtio-mmio transport on arm64. */
#define TEST_CTX                        1
#define TEST_RESOURCE                   2
#define TEST_SURFACE                    1
#define VIRGL_RGBA8_UNORM               67
#define CMD_CTX_CREATE                  0x0200
#define CMD_CTX_DESTROY                 0x0201
#define CMD_CTX_ATTACH_RESOURCE         0x0202
#define CMD_RESOURCE_CREATE_3D          0x0204
#define CMD_TRANSFER_FROM_HOST_3D       0x0206
#define CMD_SUBMIT_3D                   0x0207
#define CMD_RESOURCE_MAP_BLOB           0x0208
#define CMD_RESOURCE_UNMAP_BLOB         0x0209
#define VIRGL_COMMAND(cmd, obj, words)  ((cmd) | ((obj) << 8) | ((words) << 16))

static bool
gpu_test_command(struct gpu_device *d, uint32_t type, uint32_t ctx, const void *body, size_t size)
{
	struct gpu_hdr *hdr = request(d, type, sizeof(*hdr) + size);
	hdr->ctx_id = ctx;
	if (size != 0) {
		memcpy(hdr + 1, body, size);
	}
	if (type == CMD_TRANSFER_FROM_HOST_3D) {
		hdr->flags = 1;  /* VIRTIO_GPU_FLAG_FENCE: wait for the host before reading the pixel */
		hdr->fence_id = 1;
	}
	return gpu_command(d, sizeof(*hdr) + size, sizeof(*hdr)) == RESP_OK_NODATA;
}

static void
gpu_test_readback(struct gpu_device *d)
{
	/* Reserve a separate word of guest memory for DMA, outside the queue and both command buffers. */
	vm_offset_t backing = d->page + OFFSET_RESPONSE + RESPONSE_MAX;
	volatile uint32_t *pixel = (volatile uint32_t *)backing;
	uint64_t pa = kvtophys(backing);
	struct { uint32_t name_len, context_init; char name[64]; } ctx = { 7, 0, "readback" };
	/* resource, PIPE_TEXTURE_2D, format, PIPE_BIND_RENDER_TARGET, w/h/d, array size, mip/samples/flags/pad */
	const uint32_t texture[] = { TEST_RESOURCE, 2, VIRGL_RGBA8_UNORM, 2, 1, 1, 1, 1, 0, 0, 0, 0 };
	const uint32_t ref[] = { TEST_RESOURCE, 0 };
	const uint32_t attach[] = { TEST_RESOURCE, 1, (uint32_t)pa, (uint32_t)(pa >> 32), 4, 0 };
	/* box x/y/z/w/h/d, 64-bit backing offset, resource, level, stride and layer stride */
	const uint32_t transfer[] = { 0, 0, 0, 1, 1, 1, 0, 0, TEST_RESOURCE, 0, 0, 0 };
	const struct {
		uint32_t size, padding;
		uint32_t words[19];
	} submit = { sizeof(submit.words), 0, {
		VIRGL_COMMAND(1, 8, 5), TEST_SURFACE, TEST_RESOURCE, VIRGL_RGBA8_UNORM, 0, 0, /* CREATE_OBJECT SURFACE */
		VIRGL_COMMAND(5, 0, 3), 1, 0, TEST_SURFACE, /* SET_FRAMEBUFFER_STATE */
		VIRGL_COMMAND(7, 0, 8), 4, 0x3f800000, 0, 0x3f800000, 0x3f800000, 0, 0, 0 /* CLEAR color0 magenta */
	} };
	bool resource = false;
	bool passed = false;

	if (!(d->features & (1u << VIRTIO_GPU_F_VIRGL))) {
		printf("virtio-gpu: readback skipped (device lacks VirGL)\n");
		return;
	}
	*pixel = 0;
	if (!gpu_test_command(d, CMD_CTX_CREATE, TEST_CTX, &ctx, sizeof(ctx))) {
		goto done;
	}
	resource = gpu_test_command(d, CMD_RESOURCE_CREATE_3D, 0, texture, sizeof(texture));
	if (resource &&
	    gpu_test_command(d, CMD_RESOURCE_ATTACH_BACKING, 0, attach, sizeof(attach)) &&
	    gpu_test_command(d, CMD_CTX_ATTACH_RESOURCE, TEST_CTX, ref, sizeof(ref)) &&
	    gpu_test_command(d, CMD_SUBMIT_3D, TEST_CTX, &submit, sizeof(submit)) &&
	    gpu_test_command(d, CMD_TRANSFER_FROM_HOST_3D, TEST_CTX, transfer, sizeof(transfer))) {
		passed = *pixel == 0xffff00ff;
	}
	if (gpu_ready) {
		(void)gpu_test_command(d, CMD_CTX_DESTROY, TEST_CTX, NULL, 0);
	}
	if (gpu_ready && resource) {
		(void)gpu_test_command(d, CMD_RESOURCE_UNREF, 0, ref, sizeof(ref));
	}
done:
	printf("virtio-gpu: VirGL readback %s (RGBA8 0x%08x, expected 0xffff00ff)\n",
	    passed ? "passed" : "failed", *pixel);
}

/*
 * Native-context round trips (virtio_gpu_native_test=1): fetch the DRM
 * capset, create a context of that kind, create a HOST3D blob for the
 * protocol's shared memory (blob 0) and map it into the hostmem window,
 * then ask the host one msm GET_PARAM over SUBMIT_3D. The answer comes
 * back in the shared memory, at the offset the host wrote there. If that
 * passes, go one step further: a submitqueue, one GEM buffer object, and
 * a CP command buffer (scratch register to memory) submitted to the GPU
 * itself, waited on, and read back. This is the guest half of the path
 * Turnip's virtio backend speaks; the host half is virglrenderer's DRM
 * context (on a Quest 3, its kgsl backend).
 */
#define NATIVE_CTX                      2
#define NATIVE_SHMEM_RESOURCE           3
#define NATIVE_SHMEM_SIZE               (64 * 1024)
#define MSM_CCMD_IOCTL_SIMPLE           2
#define MSM_CCMD_GEM_NEW                3
#define MSM_CCMD_GEM_SUBMIT             7
#define MSM_CCMD_WAIT_FENCE             10
#define MSM_PARAM_CHIP_ID               0x03
#define MSM_PIPE_3D0                    0x10
#define DRM_IOCTL_MSM_GET_PARAM         0xc0186440u   /* _IOC_READ|_IOC_WRITE, 24, 'd', 0x40 */
#define DRM_IOCTL_MSM_SUBMITQUEUE_NEW   0xc00c644au   /* _IOC_READ|_IOC_WRITE, 12, 'd', 0x4a */
#define DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE 0x4004644bu   /* _IOC_WRITE, 4, 'd', 0x4b */
#define NATIVE_BO_RESOURCE              4
#define NATIVE_BO_BLOB_ID               1
#define NATIVE_BO_SIZE                  (64 * 1024)
#define NATIVE_BO_HOSTMEM_OFF           0x10000
#define NATIVE_BO_IOVA_OFF              0x100000
#define NATIVE_MAGIC                    0x48414b49u   /* "HAKI" */
#define CP_REG_WRITE_OP                 0x6d
#define CP_REG_TO_MEM_OP                0x3e
#define CP_MEMCPY_OP                    0x75
#define CP_WAIT_MEM_WRITES_OP           0x12
#define CP_WAIT_FOR_IDLE_OP             0x26
#define REG_CP_SCRATCH0                 0x883         /* REG_A6XX_CP_SCRATCH(0) */
#define NATIVE_SRC_RESOURCE             5
#define NATIVE_SRC_BLOB_ID              2
#define NATIVE_FRAME_RESOURCE           6
#define NATIVE_FRAME_BLOB_ID            3
/* Leave room for the entire 640x480 buffer in each hostmem slot. */
#define NATIVE_SRC_HOSTMEM_OFF          0x200000
#define NATIVE_FRAME_HOSTMEM_OFF        0x400000
#define NATIVE_SRC_IOVA_OFF             0x200000
#define NATIVE_FRAME_IOVA_OFF           0x400000

static uint32_t
pm4_parity(uint32_t val)
{
	val ^= val >> 16;
	val ^= val >> 8;
	val ^= val >> 4;
	val &= 0xf;
	return (~0x6996u >> val) & 1;
}

static uint32_t
pkt7_hdr(uint32_t opcode, uint32_t cnt)
{
	return 0x70000000u | cnt | (pm4_parity(cnt) << 15) |
	    ((opcode & 0x7f) << 16) | (pm4_parity(opcode) << 23);
}

/*
 * One ccmd over SUBMIT_3D on the native context, waited to its seqno.
 * The header (cmd, len, seqno, rsp_off 0) is filled in here; payload
 * follows it. If rsp_seed is nonzero it is written as the response
 * length at rsp_mem_offset first (the host copies back at most that
 * many bytes), and rsp_out receives the response words (rsp[0] is the
 * length, rsp[1] the return value).
 */
static bool
native_ccmd_ctx(struct gpu_device *d, uint32_t ctx, vm_offset_t shmem, uint32_t cmd, uint32_t seq,
    const uint32_t *payload, unsigned npayload, uint32_t rsp_seed,
    uint32_t *rsp_out, unsigned rsp_words)
{
	struct {
		uint32_t size, padding;
		uint32_t words[HAKIOS_VGPU_WORDS + 4];
	} body;
	volatile uint32_t *seqno = (volatile uint32_t *)shmem;
	uint32_t offset = seqno[1];
	volatile uint32_t *rsp;
	uint64_t deadline;
	unsigned i;

	if (npayload > sizeof(body.words) / sizeof(body.words[0]) - 4 ||
	    offset < 2 * sizeof(uint32_t) || (offset & 3) || offset >= NATIVE_SHMEM_SIZE ||
	    rsp_seed > NATIVE_SHMEM_SIZE - offset || rsp_words > rsp_seed / sizeof(uint32_t))
		return false;
	rsp = (volatile uint32_t *)(shmem + offset);
	body.size = (npayload + 4) * sizeof(uint32_t);
	body.padding = 0;
	body.words[0] = cmd;
	body.words[1] = body.size;
	body.words[2] = seq;
	body.words[3] = 0;	/* rsp_off */
	for (i = 0; i < npayload; i++)
		body.words[4 + i] = payload[i];
	if (rsp_seed) {
		rsp[0] = rsp_seed;
		__builtin_arm_dmb(0xb);
	}
	if (!gpu_test_command(d, CMD_SUBMIT_3D, ctx, &body,
	    sizeof(body.size) + sizeof(body.padding) + body.size))
		return false;
	clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
	while (*seqno != seq) {
		__builtin_arm_dmb(0xb);
		if (mach_absolute_time() > deadline)
			return false;
		delay(1000);
	}
	__builtin_arm_dmb(0xb);
	if (rsp_out) {
		for (i = 0; i < rsp_words; i++)
			rsp_out[i] = rsp[i];
	}
	return true;
}

static bool
native_ccmd(struct gpu_device *d, vm_offset_t shmem, uint32_t cmd, uint32_t seq,
    const uint32_t *payload, unsigned npayload, uint32_t rsp_seed,
    uint32_t *rsp_out, unsigned rsp_words)
{
	return native_ccmd_ctx(d, NATIVE_CTX, shmem, cmd, seq, payload, npayload,
	    rsp_seed, rsp_out, rsp_words);
}

struct native_blob {
	uint32_t resource;
	bool created;
	bool mapped;
};

/* Create one HOST3D blob for a GEM object and map it into the hostmem window. */
static bool
native_blob_map_ctx(struct gpu_device *d, uint32_t ctx, struct native_blob *state, uint32_t blob_id,
    uint32_t size, uint64_t hostmem_off)
{
	struct gpu_create_blob *blob = request(d, CMD_RESOURCE_CREATE_BLOB,
	    (size_t)offsetof(struct gpu_create_blob, entries[0]));
	struct gpu_map_blob *map;

	blob->hdr.ctx_id = ctx;
	blob->resource_id = state->resource;
	blob->blob_mem = BLOB_MEM_HOST3D;
	blob->blob_flags = BLOB_FLAG_USE_MAPPABLE;
	blob->blob_id = blob_id;
	blob->size = size;
	if (gpu_command(d, (size_t)offsetof(struct gpu_create_blob, entries[0]),
	    sizeof(struct gpu_hdr)) != RESP_OK_NODATA)
		return false;
	state->created = true;
	map = request(d, CMD_RESOURCE_MAP_BLOB, sizeof(*map));
	map->hdr.ctx_id = ctx;
	map->resource_id = state->resource;
	map->offset = hostmem_off;
	if (gpu_command(d, sizeof(*map),
	    sizeof(struct gpu_hdr) + 2 * sizeof(uint32_t)) != RESP_OK_MAP_INFO)
		return false;
	state->mapped = true;
	return true;
}

static void
native_release_blob_ctx(struct gpu_device *d, uint32_t ctx, const struct native_blob *state, bool keep_resource)
{
	if (gpu_ready && state->mapped) {
		struct gpu_unmap_blob *unmap = request(d, CMD_RESOURCE_UNMAP_BLOB, sizeof(*unmap));

		unmap->hdr.ctx_id = ctx;
		unmap->resource_id = state->resource;
		(void)gpu_command(d, sizeof(*unmap), sizeof(struct gpu_hdr));
	}
	if (gpu_ready && state->created && !keep_resource) {
		const uint32_t unref[] = { state->resource, 0 };

		(void)gpu_test_command(d, CMD_RESOURCE_UNREF, 0, unref, sizeof(unref));
	}
}

static void
native_release_blob(struct gpu_device *d, const struct native_blob *state, bool keep_resource)
{
	/* The boot probe uses permanent ml_io_map mappings. */
	native_release_blob_ctx(d, NATIVE_CTX, state, keep_resource);
}

static volatile uint32_t *
native_alloc_bo(struct gpu_device *d, vm_offset_t shmem, uint32_t *seq,
    struct native_blob *state, uint32_t blob_id, uint32_t size, uint64_t iova,
    uint64_t hostmem_off)
{
	const uint32_t pl[] = { (uint32_t)iova, (uint32_t)(iova >> 32), size, 0, 0, blob_id };

	if (!native_ccmd(d, shmem, MSM_CCMD_GEM_NEW, ++*seq, pl, 6, 0, NULL, 0))
		return NULL;
	if (!native_blob_map_ctx(d, NATIVE_CTX, state, blob_id, size, hostmem_off))
		return NULL;
	return (volatile uint32_t *)ml_io_map(HOSTMEM_BASE + hostmem_off, size);
}

static bool
native_wait_fence(struct gpu_device *d, vm_offset_t shmem, uint32_t *seq,
    uint32_t queue_id, uint32_t fence)
{
	const uint32_t pl[] = { queue_id, fence };
	uint32_t rsp[2];
	uint64_t deadline;

	clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
	do {
		if (!native_ccmd(d, shmem, MSM_CCMD_WAIT_FENCE, ++*seq, pl, 2, 8, rsp, 2))
			return false;
		if ((int32_t)rsp[1] == 0)
			return true;
		if ((int32_t)rsp[1] != -110 /* Linux ETIMEDOUT */)
			return false;
	} while (mach_absolute_time() < deadline);
	return false;
}

static uint32_t
native_gradient_pixel(uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint32_t index)
{
	uint32_t pixel = 0xff000080u | ((x * 255 / (width - 1)) << 16) |
	    ((y * 255 / (height - 1)) << 8);

	return index == 0 ? pixel : pixel ^ 0x00ffffffu;
}

static void
native_dump_frame(volatile const uint32_t *frame, uint32_t pixels)
{
	static const char hex[] = "0123456789abcdef";

	/* Sixteen pixels per line fit the kernel printf buffer. */
	for (uint32_t i = 0; i < pixels;) {
		char line[sizeof("FRAMEPIX") + 16 * 8];
		char *p = line + sizeof("FRAMEPIX") - 1;

		memcpy(line, "FRAMEPIX", sizeof("FRAMEPIX") - 1);
		for (uint32_t n = 0; n < 16 && i < pixels; n++, i++) {
			uint32_t word = frame[i];

			for (int shift = 28; shift >= 0; shift -= 4)
				*p++ = hex[(word >> shift) & 0xf];
		}
		*p = '\0';
		printf("%s\n", line);
	}
}

static bool
native_set_scanout(struct gpu_device *d, uint32_t resource, uint32_t width, uint32_t height, uint32_t format)
{
	struct gpu_set_scanout_blob *scanout = request(d, CMD_SET_SCANOUT_BLOB, sizeof(*scanout));

	scanout->r.width = width;
	scanout->r.height = height;
	scanout->resource_id = resource;
	scanout->width = width;
	scanout->height = height;
	scanout->format = format;
	scanout->strides[0] = width * sizeof(uint32_t);
	return gpu_command(d, sizeof(*scanout), sizeof(struct gpu_hdr)) == RESP_OK_NODATA;
}

static bool
native_flush_scanout(struct gpu_device *d, uint32_t resource, uint32_t width, uint32_t height)
{
	struct gpu_resource_flush *flush = request(d, CMD_RESOURCE_FLUSH, sizeof(*flush));

	flush->r.width = width;
	flush->r.height = height;
	flush->resource_id = resource;
	return gpu_command(d, sizeof(*flush), sizeof(struct gpu_hdr)) == RESP_OK_NODATA;
}

static bool
native_frame_test(struct gpu_device *d, vm_offset_t shmem, uint32_t *seq,
    uint32_t queue_id, uint64_t va_start, volatile uint32_t *bo,
    uint32_t width, uint32_t height, uint32_t frames)
{
	struct native_blob src_blob = { .resource = NATIVE_SRC_RESOURCE };
	struct native_blob frame_blob = { .resource = NATIVE_FRAME_RESOURCE };
	uint64_t src_iova = va_start + NATIVE_SRC_IOVA_OFF;
	uint64_t frame_iova = va_start + NATIVE_FRAME_IOVA_OFF;
	uint64_t bo_iova = va_start + NATIVE_BO_IOVA_OFF;
	uint32_t pixels = width * height;
	uint32_t size = pixels * sizeof(uint32_t);
	volatile uint32_t *src, *frame;
	volatile uint32_t *async_error = (volatile uint32_t *)shmem + 2;
	uint32_t async_before = *async_error;
	uint32_t pl[] = { 0x02000000 /* MSM_SUBMIT_FENCE_SN_IN */, queue_id, 3, 1, 2,
	    1 /* READ */, NATIVE_SRC_RESOURCE, (uint32_t)src_iova, (uint32_t)(src_iova >> 32),
	    2 /* WRITE */, NATIVE_FRAME_RESOURCE, (uint32_t)frame_iova, (uint32_t)(frame_iova >> 32),
	    1 /* READ */, NATIVE_BO_RESOURCE, (uint32_t)bo_iova, (uint32_t)(bo_iova >> 32),
	    1 /* MSM_SUBMIT_CMD_BUF */, 2, 0, 0, 0, 0, 0, 0 };
	uint32_t words = 0;
	bool passed = false;

	src = native_alloc_bo(d, shmem, seq, &src_blob, NATIVE_SRC_BLOB_ID,
	    size, src_iova, NATIVE_SRC_HOSTMEM_OFF);
	if (!src)
		goto done;
	frame = native_alloc_bo(d, shmem, seq, &frame_blob, NATIVE_FRAME_BLOB_ID,
	    size, frame_iova, NATIVE_FRAME_HOSTMEM_OFF);
	if (!frame)
		goto done;

	for (uint32_t i = 0; i < pixels; i++)
		frame[i] = 0;
	for (uint32_t i = 0; i < pixels;) {
		uint32_t chunk = pixels - i;
		uint64_t src_addr = src_iova + (uint64_t)i * sizeof(uint32_t);
		uint64_t dst_addr = frame_iova + (uint64_t)i * sizeof(uint32_t);

		if (chunk > 65536)
			chunk = 65536;
		bo[words++] = pkt7_hdr(CP_MEMCPY_OP, 5);
		bo[words++] = chunk;
		bo[words++] = (uint32_t)src_addr;
		bo[words++] = (uint32_t)(src_addr >> 32);
		bo[words++] = (uint32_t)dst_addr;
		bo[words++] = (uint32_t)(dst_addr >> 32);
		i += chunk;
	}
	bo[words++] = pkt7_hdr(CP_WAIT_MEM_WRITES_OP, 0);
	bo[words++] = pkt7_hdr(CP_WAIT_FOR_IDLE_OP, 0);
	pl[20] = words * sizeof(uint32_t); /* submit command size */
	for (uint32_t index = 0; index < frames; index++) {
		uint32_t fence = index + 2;

		for (uint32_t i = 0; i < pixels; i++)
			src[i] = native_gradient_pixel(i % width, i / width, width, height, index);
		pl[4] = fence;
		__builtin_arm_dmb(0xb);
		if (!native_ccmd(d, shmem, MSM_CCMD_GEM_SUBMIT, ++*seq, pl, 25, 0, NULL, 0) ||
		    !native_wait_fence(d, shmem, seq, queue_id, fence) ||
		    *async_error != async_before) {
			printf("virtio-gpu: native frame %u submit or fence failed (async_error %u)\n",
			    index + 1, *async_error);
			goto done;
		}
		for (uint32_t i = 0; i < pixels; i++) {
			uint32_t expected = native_gradient_pixel(i % width, i / width, width, height, index);
			uint32_t source = src[i];
			uint32_t actual = frame[i];

			if (source != expected || actual != expected) {
				printf("virtio-gpu: native frame %u word %u: src %08x, dst %08x, expected %08x\n",
				    index + 1, i, source, actual, expected);
				goto done;
			}
		}
		if ((index == 0 && !native_set_scanout(d, NATIVE_FRAME_RESOURCE, width, height, FORMAT_B8G8R8X8_UNORM)) ||
		    !native_flush_scanout(d, NATIVE_FRAME_RESOURCE, width, height))
			goto done;
		if (frames > 1)
			printf("FRAMEBEGIN %u\n", index + 1);
		native_dump_frame(frame, pixels);
	}
	passed = true;
done:
	native_release_blob(d, &src_blob, false);
	native_release_blob(d, &frame_blob, passed);
	return passed;
}

/* Exact GPU VAs and sparse BO contents from one full Turnip RD capture. */
struct triangle_word {
	uint32_t index, value;
};
struct triangle_buffer {
	uint64_t iova;
	uint32_t size;
	const struct triangle_word *words;
	uint32_t word_count;
};
#include "virtio_gpu_triangle.h"

#define TRIANGLE_WIDTH     320
#define TRIANGLE_HEIGHT    240
#define TRIANGLE_BUFFERS   (sizeof(triangle_buffers) / sizeof(triangle_buffers[0]))

static bool
native_triangle_test(struct gpu_device *d, vm_offset_t shmem, uint32_t *seq,
    uint32_t queue_id, uint64_t chip_id, uint64_t va_start, uint64_t va_size)
{
	struct native_blob blobs[TRIANGLE_BUFFERS] = { 0 };
	volatile uint32_t *frame = NULL;
	volatile uint32_t *async_error = (volatile uint32_t *)shmem + 2;
	uint32_t async_before = *async_error;
	const uint32_t pixels = TRIANGLE_WIDTH * TRIANGLE_HEIGHT;
	uint32_t submit[5 + TRIANGLE_BUFFERS * 4 + 8] = {
		0x02000000 /* MSM_SUBMIT_FENCE_SN_IN */, queue_id, TRIANGLE_BUFFERS, 1, 2
	};
	const uint32_t cmd[] = { 1 /* MSM_SUBMIT_CMD_BUF */, TRIANGLE_CMD_BO,
	    TRIANGLE_CMD_OFFSET, TRIANGLE_CMD_SIZE, 0, 0, 0, 0 };
	uint32_t colored = 0;
	bool passed = false;

	if (chip_id != TRIANGLE_CHIP_ID) {
		printf("virtio-gpu: Turnip replay requires Adreno 740v3\n");
		return false;
	}
	for (uint32_t i = 0; i < TRIANGLE_BUFFERS; i++) {
		const struct triangle_buffer *buf = &triangle_buffers[i];

		if (buf->iova < va_start || buf->iova - va_start > va_size ||
		    buf->size > va_size - (buf->iova - va_start)) {
			printf("virtio-gpu: Turnip replay address 0x%llx outside capset window\n", buf->iova);
			return false;
		}
	}
	for (uint32_t i = 0; i < TRIANGLE_BUFFERS; i++) {
		const struct triangle_buffer *buf = &triangle_buffers[i];
		uint32_t *entry = &submit[5 + 4 * i];
		volatile uint32_t *map;

		blobs[i].resource = i == TRIANGLE_OUTPUT ? NATIVE_FRAME_RESOURCE : 7 + i;
		map = native_alloc_bo(d, shmem, seq, &blobs[i], 4 + i, buf->size, buf->iova,
		    0x200000ULL * (i + 1));
		if (!map)
			goto done;
		for (uint32_t j = 0; j < buf->size / sizeof(uint32_t); j++)
			map[j] = 0;
		for (uint32_t j = 0; j < buf->word_count; j++)
			map[buf->words[j].index] = buf->words[j].value;
		if (i == TRIANGLE_OUTPUT)
			frame = map;
		entry[0] = 3; /* READ|WRITE */
		entry[1] = blobs[i].resource;
		entry[2] = (uint32_t)buf->iova;
		entry[3] = (uint32_t)(buf->iova >> 32);
	}
	memcpy(&submit[5 + 4 * TRIANGLE_BUFFERS], cmd, sizeof(cmd));
	__builtin_arm_dmb(0xb);
	if (!native_ccmd(d, shmem, MSM_CCMD_GEM_SUBMIT, ++*seq,
	    submit, sizeof(submit) / sizeof(submit[0]), 0, NULL, 0) ||
	    !native_wait_fence(d, shmem, seq, queue_id, 2) ||
	    *async_error != async_before) {
		printf("virtio-gpu: Turnip replay submit or fence failed (async_error %u)\n", *async_error);
		goto done;
	}
	for (uint32_t i = 0; i < pixels; i++) {
		uint32_t pixel = frame[i];

		if (pixel == 0xffff00ffu)
			colored++;
		else if (pixel != 0xff000000u) {
			printf("virtio-gpu: Turnip replay unexpected pixel %u: %08x\n", i, pixel);
			goto done;
		}
	}
	if (colored != 21600 || frame[0] != 0xff000000u ||
	    frame[pixels / 2 + TRIANGLE_WIDTH / 2] != 0xffff00ffu) {
		printf("virtio-gpu: Turnip replay unexpected triangle area (%u pixels)\n", colored);
		goto done;
	}
	passed = native_set_scanout(d, NATIVE_FRAME_RESOURCE, TRIANGLE_WIDTH, TRIANGLE_HEIGHT, FORMAT_R8G8B8X8_UNORM) &&
	    native_flush_scanout(d, NATIVE_FRAME_RESOURCE, TRIANGLE_WIDTH, TRIANGLE_HEIGHT);
	if (passed)
		native_dump_frame(frame, pixels);
done:
	for (uint32_t i = 0; i < TRIANGLE_BUFFERS; i++)
		native_release_blob(d, &blobs[i], i == TRIANGLE_OUTPUT && passed);
	return passed;
}

static void
gpu_native_context_test(struct gpu_device *d)
{
	struct gpu_get_capset *q;
	struct gpu_capset_drm *caps;
	struct gpu_create_blob *blob;
	struct { uint32_t name_len, context_init; char name[64]; } ctx = { 13, 0, "hakios-native" };
	const uint32_t unref[] = { NATIVE_SHMEM_RESOURCE, 0 };
	/* SUBMIT_3D body: size, padding, then the ccmd (hdr, ioctl, 24-byte param) */
	struct {
		uint32_t size, padding;
		uint32_t words[11];
	} submit = { 44, 0, { MSM_CCMD_IOCTL_SIMPLE, 44, 1, 0,
	    DRM_IOCTL_MSM_GET_PARAM, MSM_PIPE_3D0, MSM_PARAM_CHIP_ID, 0, 0, 0, 0 } };
	vm_offset_t shmem = 0;
	volatile uint32_t *seqno;
	volatile uint32_t *rsp;
	uint64_t chip_id = 0, value = 0, va_start = 0, va_size = 0, deadline;
	int32_t ret = -1;
	bool passed = false;

	if (!(d->features & (1ULL << VIRTIO_GPU_F_CONTEXT_INIT)) ||
	    !(d->features & (1ULL << VIRTIO_GPU_F_RESOURCE_BLOB)) || d->drm_capset_id == 0) {
		printf("virtio-gpu: native context skipped (no DRM capset or context-init)\n");
		return;
	}

	q = request(d, CMD_GET_CAPSET, sizeof(*q));
	q->capset_id = d->drm_capset_id;
	q->capset_version = 0;
	if (gpu_command(d, sizeof(*q), sizeof(struct gpu_hdr) + sizeof(struct gpu_capset_drm)) != RESP_OK_CAPSET) {
		printf("virtio-gpu: native context: GET_CAPSET refused\n");
		return;
	}
	caps = (struct gpu_capset_drm *)(d->response + sizeof(struct gpu_hdr));
	if (caps->context_type != CONTEXT_TYPE_MSM) {
		printf("virtio-gpu: native context: capset is not msm (type %u)\n", caps->context_type);
		return;
	}
	chip_id = caps->chip_id;
	va_start = caps->va_start;
	va_size = caps->va_size;
	printf("virtio-gpu: native context: DRM capset %u, chip_id 0x%llx, va 0x%llx+0x%llx\n",
	    d->drm_capset_id, chip_id, caps->va_start, caps->va_size);

	ctx.context_init = d->drm_capset_id;
	if (!gpu_test_command(d, CMD_CTX_CREATE, NATIVE_CTX, &ctx, sizeof(ctx))) {
		goto done;
	}
	/* The host allocates the shared memory (blob 0 of the native context);
	 * the request must carry the context id, or the host cannot find the
	 * context to create the blob in. */
	blob = request(d, CMD_RESOURCE_CREATE_BLOB,
	    (size_t)offsetof(struct gpu_create_blob, entries[0]));
	blob->hdr.ctx_id = NATIVE_CTX;
	blob->resource_id = NATIVE_SHMEM_RESOURCE;
	blob->blob_mem = BLOB_MEM_HOST3D;
	blob->blob_flags = BLOB_FLAG_USE_MAPPABLE;
	blob->nr_entries = 0;
	blob->blob_id = 0;
	blob->size = NATIVE_SHMEM_SIZE;
	if (gpu_command(d, (size_t)offsetof(struct gpu_create_blob, entries[0]),
	    sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
		goto done;
	}
	{
		struct gpu_map_blob *map = request(d, CMD_RESOURCE_MAP_BLOB, sizeof(*map));

		map->hdr.ctx_id = NATIVE_CTX;
		map->resource_id = NATIVE_SHMEM_RESOURCE;
		map->offset = 0;
		if (gpu_command(d, sizeof(*map),
		    sizeof(struct gpu_hdr) + 2 * sizeof(uint32_t)) != RESP_OK_MAP_INFO) {
			goto done;
		}
	}
	shmem = ml_io_map(HOSTMEM_BASE, NATIVE_SHMEM_SIZE);
	seqno = (volatile uint32_t *)shmem;   /* vdrm_shmem: seqno, then rsp_mem_offset */
	/* The host copies back at most the response length seeded here
	 * (vdrm_alloc_rsp in Mesa's vdrm does the same): hdr + ret + the
	 * 24-byte drm_msm_param payload. */
	((volatile uint32_t *)(shmem + seqno[1]))[0] = 32;
	__builtin_arm_dmb(0xb);
	if (!gpu_test_command(d, CMD_SUBMIT_3D, NATIVE_CTX, &submit, sizeof(submit))) {
		goto done;
	}
	clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
	while (*seqno != 1) {
		__builtin_arm_dmb(0xb);
		if (mach_absolute_time() > deadline) {
			break;
		}
		delay(1000);
	}
	__builtin_arm_dmb(0xb);
	if (*seqno == 1) {
		rsp = (volatile uint32_t *)(shmem + seqno[1]);   /* rsp_mem_offset */
		ret = (int32_t)rsp[1];
		value = (uint64_t)rsp[4] | ((uint64_t)rsp[5] << 32);
		passed = ret == 0 && value == chip_id;
	}
	if (passed) {
		/* One step further: real GPU work. A submitqueue, one GEM
		 * buffer bound in the capset's window, a CP command buffer
		 * that stores a magic word from a scratch register into
		 * the buffer, submitted and waited on; then read back. */
		uint32_t rspw[6];
		uint32_t queue_id = 0, seq = 1;
		uint32_t async0 = seqno[2];   /* msm_shmem.async_error */
		uint64_t bo_iova = va_start + NATIVE_BO_IOVA_OFF;
		struct native_blob cmd_blob = { .resource = NATIVE_BO_RESOURCE };
		volatile uint32_t *bo = NULL;
		uint32_t magic = 0;
		bool gem_ok = false;
		bool large = gpu_native_test == 2 || gpu_native_test == 3;
		uint32_t width = large ? 640 : 320;
		uint32_t height = large ? 480 : 240;
		uint32_t frames = gpu_native_test == 3 ? 2 : 1;
		const uint32_t qpl[] = { DRM_IOCTL_MSM_SUBMITQUEUE_NEW, 0, 0, 0 };

		if (native_ccmd(d, shmem, MSM_CCMD_IOCTL_SIMPLE, ++seq, qpl, 4, 20, rspw, 5) &&
		    (int32_t)rspw[1] == 0)
			queue_id = rspw[4];
		if (queue_id)
			bo = native_alloc_bo(d, shmem, &seq, &cmd_blob, NATIVE_BO_BLOB_ID,
			    NATIVE_BO_SIZE, bo_iova, NATIVE_BO_HOSTMEM_OFF);
		if (bo) {
			const uint32_t pl[] = { 0x02000000 /* MSM_SUBMIT_FENCE_SN_IN */, queue_id, 1, 1, 1,
			    3 /* READ|WRITE */, NATIVE_BO_RESOURCE,
			    (uint32_t)bo_iova, (uint32_t)(bo_iova >> 32),
			    1 /* MSM_SUBMIT_CMD_BUF */, 0, 0, 40, 0, 0, 0, 0 };

			bo[0] = pkt7_hdr(CP_REG_WRITE_OP, 3);
			bo[1] = 0;	/* tracker */
			bo[2] = REG_CP_SCRATCH0;
			bo[3] = NATIVE_MAGIC;
			bo[4] = pkt7_hdr(CP_REG_TO_MEM_OP, 3);
			bo[5] = REG_CP_SCRATCH0 | (1 << 18);	/* cnt 1 */
			bo[6] = (uint32_t)bo_iova;
			bo[7] = (uint32_t)(bo_iova >> 32);
			bo[8] = pkt7_hdr(CP_WAIT_MEM_WRITES_OP, 0);
			bo[9] = pkt7_hdr(CP_WAIT_FOR_IDLE_OP, 0);
			__builtin_arm_dmb(0xb);
			if (native_ccmd(d, shmem, MSM_CCMD_GEM_SUBMIT, ++seq, pl, 17, 0, NULL, 0) &&
			    native_wait_fence(d, shmem, &seq, queue_id, 1)) {
				magic = bo[0];
				gem_ok = magic == NATIVE_MAGIC && seqno[2] == async0;
			}
		}
		printf("virtio-gpu: native context GEM submit %s (magic 0x%08x, expected 0x%08x, async_error %u)\n",
		    gem_ok ? "passed" : "failed", magic, NATIVE_MAGIC, seqno[2]);
		if (gem_ok && gpu_native_test == 4)
			gpu_native_scanout = native_triangle_test(d, shmem, &seq, queue_id, chip_id, va_start, va_size);
		else if (gem_ok)
			gpu_native_scanout = native_frame_test(d, shmem, &seq, queue_id, va_start, bo,
			    width, height, frames);
		native_release_blob(d, &cmd_blob, false);
		if (gpu_ready && queue_id) {
			const uint32_t cpl[] = { DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE, queue_id };

			(void)native_ccmd(d, shmem, MSM_CCMD_IOCTL_SIMPLE, ++seq, cpl, 2, 8, rspw, 2);
		}
		printf("virtio-gpu: native context scanout %s (%ux%u %s)\n",
		    gpu_native_scanout ? "passed" : "failed", width, height,
		    gpu_native_test == 4 ? "Turnip triangle via native replay" : "gradient via CP_MEMCPY");
	}
	if (gpu_ready) {
		if (shmem) {
			struct gpu_unmap_blob *unmap = request(d, CMD_RESOURCE_UNMAP_BLOB, sizeof(*unmap));

			unmap->hdr.ctx_id = NATIVE_CTX;
			unmap->resource_id = NATIVE_SHMEM_RESOURCE;
			(void)gpu_command(d, sizeof(*unmap), sizeof(struct gpu_hdr));
			/* ml_io_map entries are permanent (vm_map_delete panics on
			 * them): this one-time boot mapping is simply leaked. */
			shmem = 0;
		}
		(void)gpu_test_command(d, CMD_CTX_DESTROY, NATIVE_CTX, NULL, 0);
		(void)gpu_test_command(d, CMD_RESOURCE_UNREF, 0, unref, sizeof(unref));
	}
done:
	printf("virtio-gpu: native context GET_PARAM %s (chip_id 0x%llx, expected 0x%llx, ret %d)\n",
	    passed ? "passed" : "failed", value, chip_id, ret);
}

/* The loader's framebuffer as resource FB_RESOURCE, shown on scanout 0 */
static bool
gpu_scanout_framebuffer(struct gpu_device *d)
{
	struct gpu_resource_create_2d *create;
	struct gpu_attach_backing *attach;
	struct gpu_set_scanout *scanout;
	uint64_t length;

	if (vinfo.v_physaddr == 0 || vinfo.v_depth != 32 || vinfo.v_width == 0 || vinfo.v_height == 0 ||
	    vinfo.v_rowbytes != vinfo.v_width * 4) {
		printf("virtio-gpu: no 32-bit framebuffer to show (%u x %u, depth %u, %u bytes a row, at 0x%llx)\n",
		    vinfo.v_width, vinfo.v_height, vinfo.v_depth, vinfo.v_rowbytes, (unsigned long long)vinfo.v_physaddr);
		return false;
	}
	d->width = vinfo.v_width;
	d->height = vinfo.v_height;
	length = (uint64_t)vinfo.v_rowbytes * vinfo.v_height;

	create = request(d, CMD_RESOURCE_CREATE_2D, sizeof(*create));
	create->resource_id = FB_RESOURCE;
	create->format = FORMAT_B8G8R8X8_UNORM;
	create->width = d->width;
	create->height = d->height;
	if (gpu_command(d, sizeof(*create), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
		return false;
	}
	/* the framebuffer the loader was given is one run of physical memory */
	attach = request(d, CMD_RESOURCE_ATTACH_BACKING, sizeof(*attach));
	attach->resource_id = FB_RESOURCE;
	attach->nr_entries = 1;
	attach->entries[0].addr = vinfo.v_physaddr;
	attach->entries[0].length = (uint32_t)length;
	if (gpu_command(d, sizeof(*attach), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
		return false;
	}
	scanout = request(d, CMD_SET_SCANOUT, sizeof(*scanout));
	scanout->r.width = d->width;
	scanout->r.height = d->height;
	scanout->scanout_id = 0;
	scanout->resource_id = FB_RESOURCE;
	if (gpu_command(d, sizeof(*scanout), sizeof(struct gpu_hdr)) != RESP_OK_NODATA) {
		return false;
	}
	return true;
}

/* What is drawn in the framebuffer, handed to the host: its pixels copied into the resource, then shown */
static void
gpu_flush(struct gpu_device *d)
{
	struct gpu_transfer_to_host_2d *transfer;
	struct gpu_resource_flush *flush;

	lck_mtx_lock(&d->lock);
	if (gpu_ready) {
		transfer = request(d, CMD_TRANSFER_TO_HOST_2D, sizeof(*transfer));
		transfer->r.width = d->width;
		transfer->r.height = d->height;
		transfer->resource_id = FB_RESOURCE;
		if (gpu_command(d, sizeof(*transfer), sizeof(struct gpu_hdr)) == RESP_OK_NODATA) {
			flush = request(d, CMD_RESOURCE_FLUSH, sizeof(*flush));
			flush->r.width = d->width;
			flush->r.height = d->height;
			flush->resource_id = FB_RESOURCE;
			(void)gpu_command(d, sizeof(*flush), sizeof(struct gpu_hdr));
		}
	}
	lck_mtx_unlock(&d->lock);
}

static void
gpu_flusher(void *param __unused, wait_result_t wr __unused)
{
	/* The period, less what the flush itself took, slept away, so the rate is the period and not
	 * period-plus-flush. (delay() after the flush would sleep too -- it blocks the thread for waits
	 * this long, spinning only for very short ones -- but it cannot count the flush's own time;
	 * msleep() with the remainder can. Nobody wakes this channel, the timeout is the wake.) */
	const uint64_t period_ns = 1000000000ull / gpu_hz;
	printf("virtio-gpu: scanout 0 refresh worker started, %ux%u at %u Hz\n",
	    gpu_dev.width, gpu_dev.height, gpu_hz);
	while (gpu_ready) {
		uint64_t began = mach_absolute_time(), took_ns = 0, left_ns;
		struct timespec ts;
		gpu_flush(&gpu_dev);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &took_ns);
		left_ns = took_ns < period_ns ? period_ns - took_ns : 0;
		ts.tv_sec = (time_t)(left_ns / 1000000000ull);
		ts.tv_nsec = (long)(left_ns % 1000000000ull);
		lck_mtx_lock(&gpu_dev.lock);
		(void)msleep(&gpu_ready, &gpu_dev.lock, PZERO, "virtio-gpu-flush", &ts);
		lck_mtx_unlock(&gpu_dev.lock);
	}
}

#include "virtio_gpu_user.inc"

void
hakios_virtio_gpu_init(void)
{
	uint32_t enabled = 0;
	vm_offset_t bus;
	struct gpu_device *d = &gpu_dev;
	thread_t thread;
	int slot;

	if (!PE_parse_boot_argn("virtio_gpu", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_VIRTIO)) {
		printf("virtio-gpu: disabled: this board's board.dts lists no \"virtio\"\n");
		return;
	}
	(void)PE_parse_boot_argn("virtio_gpu_test", &gpu_test_3d, sizeof(gpu_test_3d));
	(void)PE_parse_boot_argn("virtio_gpu_native_test", &gpu_native_test, sizeof(gpu_native_test));
	(void)PE_parse_boot_argn("virtio_gpu_user", &gpu_user_enabled, sizeof(gpu_user_enabled));
	(void)PE_parse_boot_argn("virtio_gpu_hz", &gpu_hz, sizeof(gpu_hz));
	if (gpu_hz == 0 || gpu_hz > 240) {
		gpu_hz = 30;
	}
	bus = ml_io_map(VIRTIO_BUS, VIRTIO_SLOTS * VIRTIO_SLOT_SIZE);
	for (slot = 0; slot < VIRTIO_SLOTS; slot++) {
		d->regs = bus + (vm_offset_t)slot * VIRTIO_SLOT_SIZE;
		if (reg_read(d, VIRTIO_MAGIC) != 0x74726976 || reg_read(d, VIRTIO_DEVICE_ID) != VIRTIO_ID_GPU) {
			continue;
		}
		if (reg_read(d, VIRTIO_VERSION) != 2) {
			printf("virtio-gpu: slot %d is a legacy transport; start QEMU with "
			    "-global virtio-mmio.force-legacy=false\n", slot);
			continue;
		}
		lck_mtx_init(&d->lock, &gpu_lck_grp, LCK_ATTR_NULL);
		if (!gpu_attach(d, slot)) {
			lck_mtx_destroy(&d->lock, &gpu_lck_grp);
			continue;
		}
		gpu_ready = true;
		printf("virtio-gpu: in slot %d\n", slot);
		lck_mtx_lock(&d->lock);
		gpu_describe(d);
		if (gpu_ready && gpu_test_3d) {
			gpu_test_readback(d);
		}
		if (gpu_ready && gpu_user_enabled)
			gpu_user_register(d);
		else if (gpu_ready && gpu_native_test)
			gpu_native_context_test(d);
		bool shown = gpu_ready && !gpu_native_scanout && gpu_scanout_framebuffer(d);
		gpu_user.fallback = shown;
		lck_mtx_unlock(&d->lock);
		if (shown) {
			kern_return_t kr = kernel_thread_start(gpu_flusher, NULL, &thread);
			if (kr != KERN_SUCCESS) {
				gpu_ready = false;
				printf("virtio-gpu: could not start the framebuffer refresh worker (%d)\n", kr);
				return;
			}
			thread_deallocate(thread);
		}
		return;
	}
	printf("virtio-gpu: no GPU on the bus\n");
}

void
hakios_virtio_gpu_quiesce(void)
{
	gpu_ready = false;
	if (gpu_driven != NULL) {
		reg_write(gpu_driven, VIRTIO_STATUS, 0);        /* reset: no more reads of the framebuffer's memory */
		gpu_driven = NULL;
	}
}
