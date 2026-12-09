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
 * (default 30). Nothing that draws knows the GPU is there. (QEMU's own window then shows the virtio GPU's output;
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
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/board/virtio_gpu.h>
#include <console/video_console.h>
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

/* answers */
#define RESP_OK_NODATA                  0x1100
#define RESP_OK_DISPLAY_INFO            0x1101
#define RESP_OK_CAPSET_INFO             0x1102
#define RESP_ERR_FIRST                  0x1200

#define FORMAT_B8G8R8X8_UNORM           2       /* the framebuffer's 32-bit pixels: bytes blue, green, red, unused */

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
	uint32_t             width, height;     /* of the resource over the framebuffer */
	lck_mtx_t            lock;
};

static LCK_GRP_DECLARE(gpu_lck_grp, "hakios-virtio-gpu");
static struct gpu_device gpu_dev;
static bool gpu_ready;
static struct gpu_device *gpu_driven;   /* the device set going: reset on the way back to the loader */
static uint32_t gpu_hz = 30;
static uint32_t gpu_test_3d;  /* virtio_gpu_test=1 runs one VirGL clear and readback at boot */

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
	default:                          return "a request";
	}
}

/*
 * One request: `len` bytes already in d->request, answered into d->response (`answer` bytes at most). Returns the
 * answer's type, 0 if none came. The device lock held.
 */
static uint32_t
gpu_command(struct gpu_device *d, size_t len, size_t answer)
{
	struct gpu_hdr *hdr = (struct gpu_hdr *)d->request;
	struct gpu_hdr *resp = (struct gpu_hdr *)d->response;
	uint64_t deadline;

	bzero(d->response, answer);
	d->desc[0].addr = d->page_phys + OFFSET_REQUEST;
	d->desc[0].len = (uint32_t)len;
	d->desc[0].flags = DESC_F_NEXT;
	d->desc[0].next = 1;
	d->desc[1].addr = d->page_phys + OFFSET_RESPONSE;
	d->desc[1].len = (uint32_t)answer;
	d->desc[1].flags = DESC_F_WRITE;
	d->desc[1].next = 0;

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
	reg_write(d, VIRTIO_DRIVER_FEATURES_SEL, 0);
	reg_write(d, VIRTIO_DRIVER_FEATURES, gpu_test_3d ? lo & (1u << VIRTIO_GPU_F_VIRGL) : 0);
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
	printf("virtio-gpu: scanout 0 refresh worker started, %ux%u at %u Hz\n",
	    gpu_dev.width, gpu_dev.height, gpu_hz);
	while (gpu_ready) {
		gpu_flush(&gpu_dev);
		delay(1000000 / gpu_hz);
	}
}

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
	(void)PE_parse_boot_argn("virtio_gpu_hz", &gpu_hz, sizeof(gpu_hz));
	if (gpu_hz == 0 || gpu_hz > 120) {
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
		bool shown = gpu_ready && gpu_scanout_framebuffer(d);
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
