/* The character device shares the control queue and lock with the console.
 * Its context and hostmem slots are separate from the boot diagnostics. */
#define USER_CTX              3u
#define USER_SHMEM_RESOURCE   32u
#define USER_BO_BASE          33u
#define USER_BO_COUNT         128u
#define USER_GPU_PAGE         4096u
#define USER_SHMEM_SLOT       0x400000ULL     /* the shared page's room at the start of the user window */
#define USER_HOSTMEM_BASE     0x4000000ULL
#define USER_HOSTMEM_END      0x20000000ULL   /* QEMU's hostmem=512M (tools/qemu/quest/run-shot.sh) */
#define USER_HOSTMEM_ALIGN    0x10000ULL      /* where a buffer may start in it: a 64 KB host page at most */

extern void *hakios_virtgpu_map_user(uint64_t phys, uint32_t size, uint64_t *address);
extern void hakios_virtgpu_unmap_user(void *mapping);
extern void *hakios_virtgpu_wire_user(uint64_t address, uint64_t size);
extern uint64_t hakios_virtgpu_wired_run(void *wired, uint64_t offset, uint64_t *length);
extern void hakios_virtgpu_unwire_user(void *wired);
extern uint64_t hakios_virtgpu_nc_lo, hakios_virtgpu_nc_hi;

struct gpu_user_bo {
	struct native_blob blob;
	uint32_t size;
	uint64_t hostmem;     /* its offset in the host window (none for an import) */
	void *mapping;
	uint64_t address;
	void *wired;          /* an import (HAKIOS_VGPU_IMPORT): the process's pages, held for the GPU */
};

static struct {
	pid_t owner;
	struct native_blob shared;
	vm_offset_t shmem;
	uint32_t seq;
	uint32_t queue, pending_fence;
	bool failed;
	uint32_t scanout, scanout_width, scanout_height, scanout_format;
	bool fallback;
	struct gpu_capset_drm caps;
	struct gpu_user_bo bos[USER_BO_COUNT];
} gpu_user;

/* The first gap in the host window, past the shared page, that holds SIZE bytes; 0 if none does. The
 * window is the BOs' alone, each at the offset it was given, so a buffer may be of any size it fits. */
static uint64_t
gpu_user_place(uint64_t size)
{
	uint64_t at = USER_HOSTMEM_BASE + USER_SHMEM_SLOT;

	size = (size + USER_HOSTMEM_ALIGN - 1) & ~(USER_HOSTMEM_ALIGN - 1);
	for (;;) {
		uint64_t next = at;

		for (uint32_t i = 0; i < USER_BO_COUNT; i++) {
			const struct gpu_user_bo *bo = &gpu_user.bos[i];
			uint64_t end = bo->hostmem + ((bo->size + USER_HOSTMEM_ALIGN - 1) & ~(USER_HOSTMEM_ALIGN - 1));

			if (bo->blob.created && !bo->wired && bo->hostmem < at + size && end > at && end > next)
				next = end;
		}
		if (next == at)
			return at + size <= USER_HOSTMEM_END ? at : 0;
		at = next;
	}
}

static struct gpu_user_bo *
gpu_user_lookup(uint32_t handle)
{
	if (handle == 0 || handle > USER_BO_COUNT || !gpu_user.bos[handle - 1].blob.created)
		return NULL;
	return &gpu_user.bos[handle - 1];
}

/* Reserve the native address window before the console starts GL work. The
 * KGSL backend can reject a context whose actual VA base moved after probe. */
static bool
gpu_user_start_context(struct gpu_device *d)
{
	struct { uint32_t name_len, context_init; char name[64]; } ctx = { 11, CAPSET_DRM, "hakios-user" };

	if (!gpu_test_command(d, CMD_CTX_CREATE, USER_CTX, &ctx, sizeof(ctx)))
		return false;
	gpu_user.shared = (struct native_blob){ .resource = USER_SHMEM_RESOURCE };
	if (native_blob_map_ctx(d, USER_CTX, &gpu_user.shared, 0, NATIVE_SHMEM_SIZE,
	    USER_HOSTMEM_BASE)) {
		gpu_user.shmem = ml_io_map_unmappable(HOSTMEM_BASE + USER_HOSTMEM_BASE,
		    NATIVE_SHMEM_SIZE, VM_WIMG_IO);
	}
	if (gpu_user.shmem)
		return true;
	native_release_blob_ctx(d, USER_CTX, &gpu_user.shared, false);
	if (gpu_ready)
		(void)gpu_test_command(d, CMD_CTX_DESTROY, USER_CTX, NULL, 0);
	return false;
}

/* Who may use the device: root, and group mobile (501), as the window server is (backboardd runs as mobile). One
 * process at a time has it: the requests are the opener's alone (gpu_user.owner). */
#define USER_GROUP            501

static bool
gpu_user_allowed(void)
{
	kauth_cred_t cred = kauth_cred_get();
	int member = 0;

	return suser(cred, NULL) == 0 ||
	    (kauth_cred_ismember_gid(cred, USER_GROUP, &member) == 0 && member);
}

static int
gpu_user_open(__unused dev_t dev, __unused int flags, __unused int kind, struct proc *p)
{
	struct gpu_device *d = &gpu_dev;
	int error = 0;

	if (!gpu_user_allowed())
		return EPERM;
	lck_mtx_lock(&d->lock);
	if (!gpu_ready || gpu_user.failed)
		error = EIO;
	else if (gpu_user.owner)
		error = EBUSY;
	else
		gpu_user.owner = proc_pid(p);
	lck_mtx_unlock(&d->lock);
	return error;
}

static bool
gpu_user_command_locked(struct gpu_device *d, uint32_t command, const uint32_t *words,
    uint32_t count, uint32_t *response, uint32_t response_words)
{
	return native_ccmd_ctx(d, USER_CTX, gpu_user.shmem, command, ++gpu_user.seq, words,
	    count, response_words * sizeof(uint32_t), response, response_words);
}

static bool
gpu_user_restore_scanout(struct gpu_device *d)
{
	if (gpu_user.scanout) {
		if (!gpu_ready)
			return false;
		struct gpu_set_scanout *set = request(d, CMD_SET_SCANOUT, sizeof(*set));

		if (gpu_user.fallback) {
			set->resource_id = FB_RESOURCE;
			set->r.width = d->width;
			set->r.height = d->height;
		}
		if (gpu_command(d, sizeof(*set), sizeof(struct gpu_hdr)) != RESP_OK_NODATA)
			return false;
	}
	gpu_user.scanout = 0;
	return true;
}

static void
gpu_user_drop_bo(struct gpu_device *d, struct gpu_user_bo *bo)
{
	if (bo->mapping)
		hakios_virtgpu_unmap_user(bo->mapping);
	/* (an import's resource goes first: the host lets go of the pages before they are unwired) */
	native_release_blob_ctx(d, USER_CTX, &bo->blob, false);
	if (bo->wired) {
		if (gpu_ready)
			hakios_virtgpu_unwire_user(bo->wired);
		/* else the host may still hold the pages: they stay wired, the descriptor leaked */
	}
	*bo = (struct gpu_user_bo){ 0 };
}

static int
gpu_user_close(__unused dev_t dev, __unused int flags, __unused int kind, __unused struct proc *p)
{
	struct gpu_device *d = &gpu_dev;

	lck_mtx_lock(&d->lock);
	if (!gpu_user.owner)
		goto out;
	if (!gpu_user_restore_scanout(d))
		gpu_user.failed = true;
	if (gpu_ready && gpu_user.pending_fence) {
		const uint32_t wait[] = { gpu_user.queue, gpu_user.pending_fence };
		uint32_t response[2];
		uint64_t deadline;

		clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
		do {
			if (!gpu_user_command_locked(d, MSM_CCMD_WAIT_FENCE, wait, 2, response, 2))
				break;
			if (response[1] == 0) {
				gpu_user.pending_fence = 0;
				break;
			}
			if ((int32_t)response[1] != -110)
				break;
			delay(1000);
		} while (mach_absolute_time() < deadline);
	}
	if (gpu_ready && gpu_user.queue && !gpu_user.pending_fence) {
		const uint32_t close_queue[] = { DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE, gpu_user.queue };
		uint32_t response[2];

		if (!gpu_user_command_locked(d, MSM_CCMD_IOCTL_SIMPLE, close_queue, 2, response, 2) ||
		    response[1] != 0)
			gpu_user.failed = true;
	}
	if (!gpu_ready || gpu_user.pending_fence)
		gpu_user.failed = true;
	if (gpu_user.failed && gpu_ready)
		(void)gpu_test_command(d, CMD_CTX_DESTROY, USER_CTX, NULL, 0);
	for (uint32_t i = 0; i < USER_BO_COUNT; i++)
		gpu_user_drop_bo(d, &gpu_user.bos[i]);
	if (gpu_user.failed) {
		ml_io_unmap(gpu_user.shmem, NATIVE_SHMEM_SIZE);
		native_release_blob_ctx(d, USER_CTX, &gpu_user.shared, false);
		gpu_user.shmem = 0;
	}
	gpu_user.owner = 0;
	gpu_user.queue = 0;
	gpu_user.pending_fence = 0;
out:
	lck_mtx_unlock(&d->lock);
	return 0;
}

static int
gpu_user_create(struct gpu_device *d, struct hakios_vgpu_create *args)
{
	const struct gpu_capset_drm *caps = &gpu_user.caps;
	struct gpu_user_bo *bo;
	uint32_t i;

	if (!args->size || args->size > USER_HOSTMEM_END - USER_HOSTMEM_BASE - USER_SHMEM_SLOT ||
	    (args->size & (USER_GPU_PAGE - 1)) ||
	    (args->iova && ((args->iova & (USER_GPU_PAGE - 1)) || args->iova < caps->va_start ||
	    args->iova - caps->va_start > caps->va_size ||
	    args->size > caps->va_size - (args->iova - caps->va_start))))
		return EINVAL;
	for (i = 0; i < USER_BO_COUNT; i++)
		if (!gpu_user.bos[i].blob.created)
			break;
	if (i == USER_BO_COUNT)
		return ENOSPC;
	uint64_t hostmem = gpu_user_place(args->size);

	if (!hostmem)
		return ENOSPC;
	bo = &gpu_user.bos[i];
	bo->blob.resource = USER_BO_BASE + i;
	const uint32_t words[] = { (uint32_t)args->iova, (uint32_t)(args->iova >> 32),
	    args->size, 0, args->flags, i + 1 };

	if (!gpu_user_command_locked(d, MSM_CCMD_GEM_NEW, words, 6, NULL, 0) ||
	    !native_blob_map_ctx(d, USER_CTX, &bo->blob, i + 1, args->size, hostmem)) {
		gpu_user_drop_bo(d, bo);
		return EIO;
	}
	bo->size = args->size;
	bo->hostmem = hostmem;
	args->handle = i + 1;
	args->resource = bo->blob.resource;
	return 0;
}

/*
 * A buffer over the caller's own pages (an IOSurface's, in the process that has it mapped): wired, given to the host
 * as a blob of guest memory (a run per physically contiguous stretch), attached to the context and put at the GPU
 * address asked for. The host imports the pages in place (virgl-kgsl.patch: object_import_guest): what the GPU
 * writes is in this memory, with nothing copied either way.
 */
static int
gpu_user_import(struct gpu_device *d, struct hakios_vgpu_import *args)
{
	const struct gpu_capset_drm *caps = &gpu_user.caps;
	const size_t head = offsetof(struct gpu_create_blob, entries[0]);
	struct gpu_tail tail[GPU_TAIL_MAX];
	struct gpu_create_blob *blob;
	struct gpu_user_bo *bo;
	vm_offset_t runs = 0;
	vm_size_t runs_size = 0;
	uint32_t i, count = 0, tails = 0;
	uint64_t length;
	int error = EIO;

	if (!args->size || (args->size & (USER_GPU_PAGE - 1)) || (args->address & (USER_GPU_PAGE - 1)) ||
	    args->flags || !args->iova || (args->iova & (USER_GPU_PAGE - 1)) || args->iova < caps->va_start ||
	    args->iova - caps->va_start > caps->va_size || args->size > caps->va_size - (args->iova - caps->va_start))
		return EINVAL;
	if (gpu_user.pending_fence)
		return EBUSY;
	for (i = 0; i < USER_BO_COUNT; i++)
		if (!gpu_user.bos[i].blob.created)
			break;
	if (i == USER_BO_COUNT)
		return ENOSPC;
	bo = &gpu_user.bos[i];
	bo->wired = hakios_virtgpu_wire_user(args->address, args->size);
	if (!bo->wired)
		return EFAULT;

	/* the runs: counted, then written where the request's tail reads them from */
	for (uint64_t at = 0; at < args->size; at += length, count++)
		if (!hakios_virtgpu_wired_run(bo->wired, at, &length) || !length)
			goto fail;
	runs_size = round_page((vm_size_t)count * sizeof(blob->entries[0]));
	if (count > 16384 || kmem_alloc(kernel_map, &runs, runs_size, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		runs = 0;
		error = ENOMEM;
		goto fail;
	}
	typeof(&blob->entries[0]) entry = (void *)runs;
	for (uint64_t at = 0; at < args->size; at += length, entry++) {
		entry->addr = hakios_virtgpu_wired_run(bo->wired, at, &length);
		if (length > args->size - at)
			length = args->size - at;
		entry->length = (uint32_t)length;
	}
	for (vm_offset_t at = 0; at < count * sizeof(blob->entries[0]); at += PAGE_SIZE, tails++) {
		if (tails == GPU_TAIL_MAX) {
			error = E2BIG;
			goto fail;
		}
		tail[tails].phys = kvtophys(runs + at);
		tail[tails].length = (uint32_t)(count * sizeof(blob->entries[0]) - at < PAGE_SIZE ?
		    count * sizeof(blob->entries[0]) - at : PAGE_SIZE);
	}

	blob = request(d, CMD_RESOURCE_CREATE_BLOB, head);
	blob->hdr.ctx_id = USER_CTX;
	blob->resource_id = USER_BO_BASE + i;
	blob->blob_mem = BLOB_MEM_GUEST;
	blob->nr_entries = count;
	blob->size = args->size;
	if (gpu_command_tail(d, head, tail, tails, sizeof(struct gpu_hdr)) != RESP_OK_NODATA)
		goto fail;
	bo->blob.resource = USER_BO_BASE + i;
	bo->blob.created = true;

	/* (the host answers SET_IOVA with nothing: a refusal shows only as its asynchronous error count rising) */
	const uint32_t attach[] = { bo->blob.resource, 0 };
	const uint32_t set_iova[] = { (uint32_t)args->iova, (uint32_t)(args->iova >> 32), bo->blob.resource, 0 };
	volatile uint32_t *shared = (volatile uint32_t *)gpu_user.shmem;
	uint32_t async_before = shared[2];
	if (!gpu_test_command(d, CMD_CTX_ATTACH_RESOURCE, USER_CTX, attach, sizeof(attach)) ||
	    !gpu_user_command_locked(d, 4 /* MSM_CCMD_GEM_SET_IOVA */, set_iova, 4, NULL, 0))
		goto fail;
	__builtin_arm_dmb(0xb);
	if (shared[2] != async_before)
		goto fail;
	kmem_free(kernel_map, runs, runs_size);
	bo->size = args->size;
	bo->address = args->address;
	args->handle = i + 1;
	args->resource = bo->blob.resource;
	return 0;

fail:
	if (runs)
		kmem_free(kernel_map, runs, runs_size);
	gpu_user_drop_bo(d, bo);
	return error;
}

static int
gpu_user_execute(struct gpu_device *d, struct hakios_vgpu_command *args)
{
	enum { MSM_CCMD_NOP = 1, MSM_CCMD_GEM_SET_IOVA = 4, MSM_CCMD_GEM_CPU_PREP = 5,
		MSM_CCMD_SET_NAME = 6, MSM_CCMD_SUBMITQUEUE_QUERY = 9 };

	if (args->words > HAKIOS_VGPU_WORDS || args->response_words > HAKIOS_VGPU_RSP_WORDS)
		return EINVAL;
	if (args->command != MSM_CCMD_NOP && args->command != MSM_CCMD_IOCTL_SIMPLE &&
	    args->command != MSM_CCMD_GEM_SET_IOVA && args->command != MSM_CCMD_SET_NAME &&
	    args->command != MSM_CCMD_GEM_CPU_PREP && args->command != MSM_CCMD_SUBMITQUEUE_QUERY &&
	    args->command != MSM_CCMD_GEM_SUBMIT && args->command != MSM_CCMD_WAIT_FENCE)
		return ENOTSUP;
	if (args->command == MSM_CCMD_IOCTL_SIMPLE) {
		if (!args->words || args->response_words < 2)
			return EINVAL;
		switch (args->data[0]) {
		case DRM_IOCTL_MSM_GET_PARAM:
			if (args->words != 7 || args->response_words < 8)
				return EINVAL;
			break;
		case DRM_IOCTL_MSM_SUBMITQUEUE_NEW:
			if (args->words != 4 || args->response_words < 5 || gpu_user.queue)
				return EINVAL;
			break;
		case DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE:
			if (args->words != 2 || !gpu_user.queue || args->data[1] != gpu_user.queue)
				return EINVAL;
			if (gpu_user.pending_fence)
				return EBUSY;
			break;
		default:
			return ENOTSUP;
		}
	} else if (args->command == MSM_CCMD_GEM_SUBMIT) {
		if (gpu_user.pending_fence)
			return EBUSY;
		if (args->words < 5 || !(args->data[0] & 0x02000000u) ||
		    !gpu_user.queue || args->data[1] != gpu_user.queue || !args->data[4])
			return EINVAL;
	} else if (args->command == MSM_CCMD_WAIT_FENCE &&
	    (args->words != 2 || args->response_words < 2)) {
		return EINVAL;
	} else if (args->command == MSM_CCMD_GEM_SET_IOVA && gpu_user.pending_fence) {
		return EBUSY;
	}
	bzero(args->response, sizeof(args->response));
	volatile uint32_t *shared = (volatile uint32_t *)gpu_user.shmem;
	uint32_t async_before = shared[2];
	__builtin_arm_dmb(0xb);
	if (!gpu_user_command_locked(d, args->command, args->data, args->words,
	    args->response, args->response_words))
		return EIO;
	args->async_error = shared[2];
	if (args->async_error != async_before)
		return EIO;
	if (args->command == MSM_CCMD_GEM_SUBMIT) {
		gpu_user.pending_fence = args->data[4];
	} else if (args->command == MSM_CCMD_WAIT_FENCE && args->response[1] == 0 &&
	    args->data[0] == gpu_user.queue && args->data[1] == gpu_user.pending_fence) {
		gpu_user.pending_fence = 0;
	} else if (args->command == MSM_CCMD_IOCTL_SIMPLE && args->response[1] == 0) {
		if (args->data[0] == DRM_IOCTL_MSM_SUBMITQUEUE_NEW)
			gpu_user.queue = args->response[4];
		else if (args->data[0] == DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE)
			gpu_user.queue = 0;
	}
	return 0;
}

static int
gpu_user_ioctl(__unused dev_t dev, u_long request_code, caddr_t data, __unused int flags, struct proc *p)
{
	struct gpu_device *d = &gpu_dev;
	struct gpu_user_bo *bo;
	int error = 0;

	if (!gpu_user_allowed())
		return EPERM;
	lck_mtx_lock(&d->lock);
	if (!gpu_ready || gpu_user.failed || gpu_user.owner != proc_pid(p)) {
		error = ENXIO;
		goto out;
	}
	switch (request_code) {
	case HAKIOS_VGPU_DISPLAY: {
		struct hakios_vgpu_display *display = (void *)data;

		if (!gpu_user.fallback)
			error = ENXIO;
		else
			*display = (struct hakios_vgpu_display){ d->width, d->height, gpu_hz * 1000 };
		break;
	}
	case HAKIOS_VGPU_CAPS: {
		struct hakios_vgpu_caps *caps = (void *)data;

		*caps = (struct hakios_vgpu_caps){ .size = sizeof(gpu_user.caps) };
		memcpy(caps->data, &gpu_user.caps, caps->size);
		break;
	}
	case HAKIOS_VGPU_CREATE:
		error = gpu_user_create(d, (void *)data);
		break;
	case HAKIOS_VGPU_MAP: {
		struct hakios_vgpu_map *args = (void *)data;

		bo = gpu_user_lookup(args->handle);
		if (!bo) {
			error = ENOENT;
			break;
		}
		if (!bo->mapping && !bo->wired)
			bo->mapping = hakios_virtgpu_map_user(HOSTMEM_BASE + bo->hostmem,
			    bo->size, &bo->address);
		if (!bo->mapping && !bo->wired)
			error = ENOMEM;
		else
			args->address = bo->address;
		break;
	}
	case HAKIOS_VGPU_IMPORT:
		error = gpu_user_import(d, (void *)data);
		break;
	case HAKIOS_VGPU_COMMAND:
		error = gpu_user_execute(d, (void *)data);
		break;
	case HAKIOS_VGPU_COMMAND_V1: {
		struct hakios_vgpu_command_v1 *old = (void *)data;
		struct hakios_vgpu_command command = {
			.command = old->command, .words = old->words,
			.response_words = old->response_words, .async_error = old->async_error,
		};

		if (old->words > HAKIOS_VGPU_COMMAND_V1_WORDS) {
			error = EINVAL;
			break;
		}
		memcpy(command.data, old->data, old->words * sizeof(old->data[0]));
		error = gpu_user_execute(d, &command);
		if (!error) {
			old->async_error = command.async_error;
			memcpy(old->response, command.response, sizeof(old->response));
		}
		break;
	}
	case HAKIOS_VGPU_CLOSE:
		bo = gpu_user_lookup(*(const uint32_t *)data);
		if (!bo)
			error = ENOENT;
		else if (gpu_user.pending_fence || gpu_user.scanout == bo->blob.resource)
			error = EBUSY;
		else
			gpu_user_drop_bo(d, bo);
		break;
	case HAKIOS_VGPU_PRESENT: {
		const struct hakios_vgpu_present *args = (const void *)data;

		bo = gpu_user_lookup(args->handle);
		if (!bo || !args->width || !args->height || args->width > 4096 ||
		    args->height > 4096 || (uint64_t)args->width * args->height * 4 > bo->size ||
		    (args->format != HAKIOS_VGPU_BGRX && args->format != HAKIOS_VGPU_RGBX)) {
			error = EINVAL;
		} else if (gpu_user.pending_fence) {
			error = EBUSY;
		} else if ((gpu_user.scanout != bo->blob.resource || gpu_user.scanout_width != args->width ||
		    gpu_user.scanout_height != args->height || gpu_user.scanout_format != args->format) &&
		    !native_set_scanout(d, bo->blob.resource, args->width, args->height, args->format)) {
			error = EIO;
		} else {
			gpu_user.scanout = bo->blob.resource;
			gpu_user.scanout_width = args->width;
			gpu_user.scanout_height = args->height;
			gpu_user.scanout_format = args->format;
			if (!native_flush_scanout(d, bo->blob.resource, args->width, args->height))
				error = EIO;
		}
		break;
	}
	case HAKIOS_VGPU_UNPRESENT:
		bo = gpu_user_lookup(*(const uint32_t *)data);
		if (!bo)
			error = ENOENT;
		else if (gpu_user.pending_fence ||
		    (gpu_user.scanout && gpu_user.scanout != bo->blob.resource))
			error = EBUSY;
		else if (!gpu_user_restore_scanout(d))
			error = EIO;
		break;
	default:
		error = ENOTTY;
	}
out:
	lck_mtx_unlock(&d->lock);
	return error;
}

static const struct cdevsw gpu_user_cdevsw = {
	.d_open = gpu_user_open, .d_close = gpu_user_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = gpu_user_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
gpu_user_register(struct gpu_device *d)
{
	const uint64_t features = (1ULL << VIRTIO_GPU_F_CONTEXT_INIT) |
	    (1ULL << VIRTIO_GPU_F_RESOURCE_BLOB);
	struct gpu_get_capset *request_caps;
	int major;

	if ((d->features & features) != features || d->drm_capset_id != CAPSET_DRM)
		return;
	request_caps = request(d, CMD_GET_CAPSET, sizeof(*request_caps));
	request_caps->capset_id = CAPSET_DRM;
	if (gpu_command(d, sizeof(*request_caps), sizeof(struct gpu_hdr) + sizeof(gpu_user.caps)) != RESP_OK_CAPSET)
		return;
	memcpy(&gpu_user.caps, d->response + sizeof(struct gpu_hdr), sizeof(gpu_user.caps));
	if (gpu_user.caps.context_type != CONTEXT_TYPE_MSM)
		return;
	major = cdevsw_add(-1, &gpu_user_cdevsw);
	if (major < 0)
		return;
	if (!gpu_user_start_context(d)) {
		(void)cdevsw_remove(major, &gpu_user_cdevsw);
		return;
	}
	hakios_virtgpu_nc_lo = HOSTMEM_BASE + USER_HOSTMEM_BASE + USER_SHMEM_SLOT;
	hakios_virtgpu_nc_hi = HOSTMEM_BASE + USER_HOSTMEM_END;
	if (!devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, USER_GROUP, 0660, "hakios-virtgpu")) {
		hakios_virtgpu_nc_hi = 0;
		ml_io_unmap(gpu_user.shmem, NATIVE_SHMEM_SIZE);
		native_release_blob_ctx(d, USER_CTX, &gpu_user.shared, false);
		if (gpu_ready)
			(void)gpu_test_command(d, CMD_CTX_DESTROY, USER_CTX, NULL, 0);
		(void)cdevsw_remove(major, &gpu_user_cdevsw);
	}
}
