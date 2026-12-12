/* The character device shares the control queue and lock with the console.
 * Its context and hostmem slots are separate from the boot diagnostics.
 *
 * Several processes may use it at once (USER_CLIENTS): visionOS's window server and its compositor (wakeboardd) both
 * draw. /dev/hakios-virtgpu is a clone node, so each open is a minor of its own, the client's slot: its own context
 * (USER_CTX + slot), shared page, buffers and queues, and its own part of the GPU's address range (the capset's
 * va_start..va_size cut in USER_CLIENTS: the host binds every context's buffers into one window, virgl-kgsl.patch). */
#define USER_CLIENTS          4u
#define USER_CTX              3u              /* the first client's; the others' follow */
#define USER_SHMEM_RESOURCE   32u
#define USER_BO_BASE          33u
#define USER_BO_COUNT         2048u           /* buffers a client may have: RealityKit's window server passes 128 */
/* the shared page of client C other than the first: past every client's buffers */
#define USER_SHMEM_RESOURCE_OF(c) ((c) ? USER_BO_BASE + USER_CLIENTS * USER_BO_COUNT + (c) : USER_SHMEM_RESOURCE)
#define USER_GPU_PAGE         4096u
#define USER_SHMEM_SLOT       0x400000ULL     /* the shared page's room at the start of the user window */
#define USER_HOSTMEM_BASE     0x4000000ULL
/* The end of the user window: QEMU's hostmem, as boot-arg virtio_gpu_hostmem=MB says it (default 512, as
 * tools/qemu/quest/run-shot.sh gives it; run-full.sh gives 2048). Every buffer takes 64 KB of it at least. */
#define USER_HOSTMEM_END      gpu_user_hostmem_end
static uint64_t gpu_user_hostmem_end = 0x20000000ULL;
#define USER_HOSTMEM_ALIGN    0x10000ULL      /* where a buffer may start in it: a 64 KB host page at most */
#define USER_QUEUES           16u             /* submission queues a client may have (Metal makes one per command queue) */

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

struct gpu_user_client {
	uint32_t slot;                     /* its index, the minor of its open device */
	pid_t owner;                       /* the process that opened it (0: free) */
	bool started;                      /* its context and shared page are there (kept across opens) */
	struct native_blob shared;
	vm_offset_t shmem;
	uint32_t seq;
	uint32_t queues[USER_QUEUES];      /* the client's submission queues (0: a free slot) */
	uint32_t pending_queue, pending_fence;   /* the one submission in flight, on that queue */
	bool failed;
	struct gpu_user_bo bos[USER_BO_COUNT];
};

static struct {
	uint32_t scanout, scanout_width, scanout_height, scanout_format;
	struct gpu_user_client *scanout_client;   /* whose buffer is on the display */
	bool fallback;
	struct gpu_capset_drm caps;
	struct gpu_user_client clients[USER_CLIENTS];
} gpu_user;
/* gpu_user_ioctl's turns, under the device lock: the next ticket handed out, and the one being served */
static uint32_t gpu_user_ticket_next, gpu_user_ticket_serving;

#define USER_CTX_OF(c)        (USER_CTX + (c)->slot)

/* the part of the GPU's address range a client's buffers go to */
static void
gpu_user_va(const struct gpu_user_client *c, uint64_t *start, uint64_t *size)
{
	*size = (gpu_user.caps.va_size / USER_CLIENTS) & ~(uint64_t)(USER_HOSTMEM_ALIGN - 1);
	*start = gpu_user.caps.va_start + *size * c->slot;
}

/* whether [IOVA, IOVA + SIZE) is page-aligned and inside the client's part of the address range */
static bool
gpu_user_va_ok(const struct gpu_user_client *c, uint64_t iova, uint64_t size)
{
	uint64_t start, length;

	gpu_user_va(c, &start, &length);
	return !(iova & (USER_GPU_PAGE - 1)) && iova >= start && iova - start <= length && size <= length - (iova - start);
}

/* The first gap in the host window, past the shared page, that holds SIZE bytes; 0 if none does. The
 * window is the BOs' alone, each at the offset it was given, so a buffer may be of any size it fits. */
static uint64_t
gpu_user_place(uint64_t size)
{
	uint64_t at = USER_HOSTMEM_BASE + USER_SHMEM_SLOT;

	size = (size + USER_HOSTMEM_ALIGN - 1) & ~(USER_HOSTMEM_ALIGN - 1);
	for (;;) {
		uint64_t next = at;

		for (uint32_t c = 0; c < USER_CLIENTS; c++) {
			for (uint32_t i = 0; i < USER_BO_COUNT; i++) {
				const struct gpu_user_bo *bo = &gpu_user.clients[c].bos[i];
				uint64_t end = bo->hostmem + ((bo->size + USER_HOSTMEM_ALIGN - 1) & ~(USER_HOSTMEM_ALIGN - 1));

				if (bo->blob.created && !bo->wired && bo->hostmem < at + size && end > at && end > next)
					next = end;
			}
		}
		if (next == at)
			return at + size <= USER_HOSTMEM_END ? at : 0;
		at = next;
	}
}

static struct gpu_user_bo *
gpu_user_lookup(struct gpu_user_client *c, uint32_t handle)
{
	if (handle == 0 || handle > USER_BO_COUNT || !c->bos[handle - 1].blob.created)
		return NULL;
	return &c->bos[handle - 1];
}

/* Reserve the native address window before the console starts GL work. The
 * KGSL backend can reject a context whose actual VA base moved after probe. */
/* (the first client's is made at boot, the others' when first opened: each client's shared page is the next
 * NATIVE_SHMEM_SIZE of the room at the start of the window) */
static bool
gpu_user_start_context(struct gpu_device *d, struct gpu_user_client *c)
{
	struct { uint32_t name_len, context_init; char name[64]; } ctx = { 11, CAPSET_DRM, "hakios-user" };
	const uint64_t at = USER_HOSTMEM_BASE + (uint64_t)c->slot * NATIVE_SHMEM_SIZE;

	if (c->started)
		return true;
	if (!gpu_test_command(d, CMD_CTX_CREATE, USER_CTX_OF(c), &ctx, sizeof(ctx)))
		return false;
	c->shared = (struct native_blob){ .resource = USER_SHMEM_RESOURCE_OF(c->slot) };
	if (native_blob_map_ctx(d, USER_CTX_OF(c), &c->shared, 0, NATIVE_SHMEM_SIZE, at))
		c->shmem = ml_io_map_unmappable(HOSTMEM_BASE + at, NATIVE_SHMEM_SIZE, VM_WIMG_IO);
	if (c->shmem) {
		c->started = true;
		return true;
	}
	native_release_blob_ctx(d, USER_CTX_OF(c), &c->shared, false);
	if (gpu_ready)
		(void)gpu_test_command(d, CMD_CTX_DESTROY, USER_CTX_OF(c), NULL, 0);
	return false;
}

/* Who may use the device: root, and group mobile (501), as the window server is (backboardd runs as mobile). Each
 * client's requests are its opener's alone (owner). */
#define USER_GROUP            501

/* the slot of the client's queue ID, or of a free slot for ID 0; -1 if none */
static int
gpu_user_queue_slot(const struct gpu_user_client *c, uint32_t id)
{
	for (uint32_t i = 0; i < USER_QUEUES; i++)
		if (c->queues[i] == id)
			return (int)i;
	return -1;
}

/* the client of an open device (its minor), NULL past the last */
static struct gpu_user_client *
gpu_user_client(dev_t dev)
{
	return (uint32_t)minor(dev) < USER_CLIENTS ? &gpu_user.clients[minor(dev)] : NULL;
}

/* devfs: the minor an open of /dev/hakios-virtgpu is given, a free client's; -1 when all are taken (the open then
 * fails). Two opens at once may be given the same one: open refuses the second (EBUSY), as ptmx's does. */
static int
gpu_user_clone(__unused dev_t dev, int action)
{
	if (action != DEVFS_CLONE_ALLOC)
		return -1;
	for (uint32_t i = 0; i < USER_CLIENTS; i++)
		if (!gpu_user.clients[i].owner && !gpu_user.clients[i].failed)
			return (int)i;
	return -1;
}

static bool
gpu_user_allowed(void)
{
	kauth_cred_t cred = kauth_cred_get();
	int member = 0;

	return suser(cred, NULL) == 0 ||
	    (kauth_cred_ismember_gid(cred, USER_GROUP, &member) == 0 && member);
}

static int
gpu_user_open(dev_t dev, __unused int flags, __unused int kind, struct proc *p)
{
	struct gpu_device *d = &gpu_dev;
	struct gpu_user_client *c = gpu_user_client(dev);
	int error = 0;

	if (!gpu_user_allowed())
		return EPERM;
	if (!c)
		return EBUSY;
	lck_mtx_lock(&d->lock);
	if (!gpu_ready || c->failed)
		error = EIO;
	else if (c->owner)
		error = EBUSY;
	else if (!gpu_user_start_context(d, c))
		error = EIO;
	else
		c->owner = proc_pid(p);
	lck_mtx_unlock(&d->lock);
	return error;
}

static bool
gpu_user_command_locked(struct gpu_device *d, struct gpu_user_client *c, uint32_t command, const uint32_t *words,
    uint32_t count, uint32_t *response, uint32_t response_words)
{
	return native_ccmd_ctx(d, USER_CTX_OF(c), c->shmem, command, ++c->seq, words,
	    count, response_words * sizeof(uint32_t), response, response_words);
}

static bool
gpu_user_restore_scanout(struct gpu_device *d)
{
	gpu_user.scanout_client = NULL;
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
gpu_user_drop_bo(struct gpu_device *d, struct gpu_user_client *c, struct gpu_user_bo *bo)
{
	if (bo->mapping)
		hakios_virtgpu_unmap_user(bo->mapping);
	/* (an import's resource goes first: the host lets go of the pages before they are unwired) */
	native_release_blob_ctx(d, USER_CTX_OF(c), &bo->blob, false);
	if (bo->wired) {
		if (gpu_ready)
			hakios_virtgpu_unwire_user(bo->wired);
		/* else the host may still hold the pages: they stay wired, the descriptor leaked */
	}
	*bo = (struct gpu_user_bo){ 0 };
}

static int
gpu_user_close(dev_t dev, __unused int flags, __unused int kind, __unused struct proc *p)
{
	struct gpu_device *d = &gpu_dev;
	struct gpu_user_client *c = gpu_user_client(dev);

	if (!c)
		return 0;
	lck_mtx_lock(&d->lock);
	if (!c->owner)
		goto out;
	if (gpu_user.scanout_client == c && !gpu_user_restore_scanout(d))
		c->failed = true;
	if (gpu_ready && c->pending_fence) {
		const uint32_t wait[] = { c->pending_queue, c->pending_fence };
		uint32_t response[2];
		uint64_t deadline;

		clock_interval_to_deadline(5, NSEC_PER_SEC, &deadline);
		do {
			if (!gpu_user_command_locked(d, c, MSM_CCMD_WAIT_FENCE, wait, 2, response, 2))
				break;
			if (response[1] == 0) {
				c->pending_fence = 0;
				break;
			}
			if ((int32_t)response[1] != -110)
				break;
			delay(1000);
		} while (mach_absolute_time() < deadline);
	}
	for (uint32_t i = 0; i < USER_QUEUES && gpu_ready && !c->pending_fence; i++) {
		const uint32_t close_queue[] = { DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE, c->queues[i] };
		uint32_t response[2];

		if (c->queues[i] &&
		    (!gpu_user_command_locked(d, c, MSM_CCMD_IOCTL_SIMPLE, close_queue, 2, response, 2) ||
		    response[1] != 0))
			c->failed = true;
	}
	if (!gpu_ready || c->pending_fence)
		c->failed = true;
	if (c->failed && gpu_ready)
		(void)gpu_test_command(d, CMD_CTX_DESTROY, USER_CTX_OF(c), NULL, 0);
	for (uint32_t i = 0; i < USER_BO_COUNT; i++)
		gpu_user_drop_bo(d, c, &c->bos[i]);
	if (c->failed) {
		ml_io_unmap(c->shmem, NATIVE_SHMEM_SIZE);
		native_release_blob_ctx(d, USER_CTX_OF(c), &c->shared, false);
		c->shmem = 0;
		c->started = false;
	}
	c->owner = 0;
	bzero(c->queues, sizeof(c->queues));
	c->pending_queue = 0;
	c->pending_fence = 0;
out:
	lck_mtx_unlock(&d->lock);
	return 0;
}

static int
gpu_user_create(struct gpu_device *d, struct gpu_user_client *c, struct hakios_vgpu_create *args)
{
	struct gpu_user_bo *bo;
	uint32_t i;

	if (!args->size || args->size > USER_HOSTMEM_END - USER_HOSTMEM_BASE - USER_SHMEM_SLOT ||
	    (args->size & (USER_GPU_PAGE - 1)) || (args->iova && !gpu_user_va_ok(c, args->iova, args->size)))
		return EINVAL;
	for (i = 0; i < USER_BO_COUNT; i++)
		if (!c->bos[i].blob.created)
			break;
	if (i == USER_BO_COUNT)
		return ENOSPC;
	uint64_t hostmem = gpu_user_place(args->size);

	if (!hostmem)
		return ENOSPC;
	bo = &c->bos[i];
	bo->blob.resource = USER_BO_BASE + c->slot * USER_BO_COUNT + i;
	const uint32_t words[] = { (uint32_t)args->iova, (uint32_t)(args->iova >> 32),
	    args->size, 0, args->flags, i + 1 };

	if (!gpu_user_command_locked(d, c, MSM_CCMD_GEM_NEW, words, 6, NULL, 0) ||
	    !native_blob_map_ctx(d, USER_CTX_OF(c), &bo->blob, i + 1, args->size, hostmem)) {
		gpu_user_drop_bo(d, c, bo);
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
gpu_user_import(struct gpu_device *d, struct gpu_user_client *c, struct hakios_vgpu_import *args)
{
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
	    args->flags || !args->iova || !gpu_user_va_ok(c, args->iova, args->size))
		return EINVAL;
	if (c->pending_fence)
		return EBUSY;
	for (i = 0; i < USER_BO_COUNT; i++)
		if (!c->bos[i].blob.created)
			break;
	if (i == USER_BO_COUNT)
		return ENOSPC;
	bo = &c->bos[i];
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
	blob->hdr.ctx_id = USER_CTX_OF(c);
	blob->resource_id = USER_BO_BASE + c->slot * USER_BO_COUNT + i;
	blob->blob_mem = BLOB_MEM_GUEST;
	blob->nr_entries = count;
	blob->size = args->size;
	if (gpu_command_tail(d, head, tail, tails, sizeof(struct gpu_hdr)) != RESP_OK_NODATA)
		goto fail;
	bo->blob.resource = USER_BO_BASE + c->slot * USER_BO_COUNT + i;
	bo->blob.created = true;

	/* (the host answers SET_IOVA with nothing: a refusal shows only as its asynchronous error count rising) */
	const uint32_t attach[] = { bo->blob.resource, 0 };
	const uint32_t set_iova[] = { (uint32_t)args->iova, (uint32_t)(args->iova >> 32), bo->blob.resource, 0 };
	volatile uint32_t *shared = (volatile uint32_t *)c->shmem;
	uint32_t async_before = shared[2];
	if (!gpu_test_command(d, CMD_CTX_ATTACH_RESOURCE, USER_CTX_OF(c), attach, sizeof(attach)) ||
	    !gpu_user_command_locked(d, c, 4 /* MSM_CCMD_GEM_SET_IOVA */, set_iova, 4, NULL, 0))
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
	gpu_user_drop_bo(d, c, bo);
	return error;
}

static int
gpu_user_execute(struct gpu_device *d, struct gpu_user_client *c, struct hakios_vgpu_command *args)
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
			if (args->words != 4 || args->response_words < 5 || gpu_user_queue_slot(c, 0) < 0)
				return EINVAL;
			break;
		case DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE:
			if (args->words != 2 || !args->data[1] || gpu_user_queue_slot(c, args->data[1]) < 0)
				return EINVAL;
			if (c->pending_fence)
				return EBUSY;
			break;
		default:
			return ENOTSUP;
		}
	} else if (args->command == MSM_CCMD_GEM_SUBMIT) {
		if (c->pending_fence)
			return EBUSY;
		if (args->words < 5 || !(args->data[0] & 0x02000000u) ||
		    !args->data[1] || gpu_user_queue_slot(c, args->data[1]) < 0 || !args->data[4])
			return EINVAL;
	} else if (args->command == MSM_CCMD_WAIT_FENCE &&
	    (args->words != 2 || args->response_words < 2)) {
		return EINVAL;
	} else if (args->command == MSM_CCMD_GEM_SET_IOVA) {
		/* (an address in the client's own part of the range, or 0: the buffer taken out of it) */
		const uint64_t iova = args->words < 2 ? 0 : args->data[0] | (uint64_t)args->data[1] << 32;

		if (c->pending_fence)
			return EBUSY;
		if (args->words < 4 || (iova && !gpu_user_va_ok(c, iova, 0)))
			return EINVAL;
	}
	bzero(args->response, sizeof(args->response));
	volatile uint32_t *shared = (volatile uint32_t *)c->shmem;
	uint32_t async_before = shared[2];
	__builtin_arm_dmb(0xb);
	if (!gpu_user_command_locked(d, c, args->command, args->data, args->words,
	    args->response, args->response_words))
		return EIO;
	args->async_error = shared[2];
	if (args->async_error != async_before)
		return EIO;
	if (args->command == MSM_CCMD_GEM_SUBMIT) {
		c->pending_queue = args->data[1];
		c->pending_fence = args->data[4];
	} else if (args->command == MSM_CCMD_WAIT_FENCE && args->response[1] == 0 &&
	    args->data[0] == c->pending_queue && args->data[1] == c->pending_fence) {
		c->pending_fence = 0;
	} else if (args->command == MSM_CCMD_IOCTL_SIMPLE && args->response[1] == 0) {
		if (args->data[0] == DRM_IOCTL_MSM_SUBMITQUEUE_NEW)
			c->queues[gpu_user_queue_slot(c, 0)] = args->response[4];
		else if (args->data[0] == DRM_IOCTL_MSM_SUBMITQUEUE_CLOSE)
			c->queues[gpu_user_queue_slot(c, args->data[1])] = 0;
	}
	return 0;
}

static int
gpu_user_ioctl(dev_t dev, u_long request_code, caddr_t data, __unused int flags, struct proc *p)
{
	struct gpu_device *d = &gpu_dev;
	struct gpu_user_client *c = gpu_user_client(dev);
	struct gpu_user_bo *bo;
	int error = 0;

	if (!gpu_user_allowed())
		return EPERM;
	if (!c)
		return ENXIO;
	lck_mtx_lock(&d->lock);
	/* Served in the order asked: a ticket, waited for on the device lock. The lock alone is not fair -- a process
	 * that asks again as soon as it is answered takes it again before a sleeping waiter wakes -- and on the Quest
	 * under TCG wakeboardd's composites (a few hundred commands each 10 s, 35-45% of the time in them) kept
	 * backboardd out for 1-17 s a command, so fences the GPU had passed reached it that late and its frames failed.
	 * (msleep's timeout only guards a lost wakeup; each ioctl's end wakes the next ticket.) */
	{
		const uint32_t ticket = gpu_user_ticket_next++;
		while (gpu_user_ticket_serving != ticket) {
			struct timespec ts = { 0, 2 * 1000 * 1000 };
			(void)msleep(&gpu_user_ticket_serving, &d->lock, PZERO, "virtio-gpu-turn", &ts);
		}
	}
	if (!gpu_ready || c->failed || c->owner != proc_pid(p)) {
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

		struct gpu_capset_drm mine = gpu_user.caps;

		/* (its own part of the address range: where its buffers go, and the host takes them) */
		gpu_user_va(c, &mine.va_start, &mine.va_size);
		*caps = (struct hakios_vgpu_caps){ .size = sizeof(mine) };
		memcpy(caps->data, &mine, caps->size);
		break;
	}
	case HAKIOS_VGPU_CREATE:
		error = gpu_user_create(d, c, (void *)data);
		break;
	case HAKIOS_VGPU_MAP: {
		struct hakios_vgpu_map *args = (void *)data;

		bo = gpu_user_lookup(c, args->handle);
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
		error = gpu_user_import(d, c, (void *)data);
		break;
	case HAKIOS_VGPU_COMMAND:
		error = gpu_user_execute(d, c, (void *)data);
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
		error = gpu_user_execute(d, c, &command);
		if (!error) {
			old->async_error = command.async_error;
			memcpy(old->response, command.response, sizeof(old->response));
		}
		break;
	}
	case HAKIOS_VGPU_CLOSE:
		bo = gpu_user_lookup(c, *(const uint32_t *)data);
		if (!bo)
			error = ENOENT;
		else if (c->pending_fence || gpu_user.scanout == bo->blob.resource)
			error = EBUSY;
		else
			gpu_user_drop_bo(d, c, bo);
		break;
	case HAKIOS_VGPU_PRESENT: {
		const struct hakios_vgpu_present *args = (const void *)data;

		bo = gpu_user_lookup(c, args->handle);
		if (!bo || !args->width || !args->height || args->width > 4096 ||
		    args->height > 4096 || (uint64_t)args->width * args->height * 4 > bo->size ||
		    (args->format != HAKIOS_VGPU_BGRX && args->format != HAKIOS_VGPU_RGBX)) {
			error = EINVAL;
		} else if (c->pending_fence) {
			error = EBUSY;
		} else if ((gpu_user.scanout != bo->blob.resource || gpu_user.scanout_width != args->width ||
		    gpu_user.scanout_height != args->height || gpu_user.scanout_format != args->format) &&
		    !native_set_scanout(d, bo->blob.resource, args->width, args->height, args->format)) {
			error = EIO;
		} else {
			gpu_user.scanout = bo->blob.resource;
			gpu_user.scanout_client = c;
			gpu_user.scanout_width = args->width;
			gpu_user.scanout_height = args->height;
			gpu_user.scanout_format = args->format;
			if (!native_flush_scanout(d, bo->blob.resource, args->width, args->height))
				error = EIO;
		}
		break;
	}
	case HAKIOS_VGPU_UNPRESENT:
		bo = gpu_user_lookup(c, *(const uint32_t *)data);
		if (!bo)
			error = ENOENT;
		else if (c->pending_fence ||
		    (gpu_user.scanout && gpu_user.scanout != bo->blob.resource))
			error = EBUSY;
		else if (!gpu_user_restore_scanout(d))
			error = EIO;
		break;
	default:
		error = ENOTTY;
	}
out:
	gpu_user_ticket_serving++;
	wakeup(&gpu_user_ticket_serving);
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
	{
		uint32_t mb = 0;

		if (PE_parse_boot_argn("virtio_gpu_hostmem", &mb, sizeof(mb)) && mb >= 128 && mb <= 4096)
			gpu_user_hostmem_end = (uint64_t)mb << 20;
	}
	major = cdevsw_add(-1, &gpu_user_cdevsw);
	if (major < 0)
		return;
	for (uint32_t i = 0; i < USER_CLIENTS; i++)
		gpu_user.clients[i].slot = i;
	/* (the first client's context at boot, before the console's GL work: the host's window is reserved by it) */
	if (!gpu_user_start_context(d, &gpu_user.clients[0])) {
		(void)cdevsw_remove(major, &gpu_user_cdevsw);
		return;
	}
	hakios_virtgpu_nc_lo = HOSTMEM_BASE + USER_HOSTMEM_BASE + USER_SHMEM_SLOT;
	hakios_virtgpu_nc_hi = HOSTMEM_BASE + USER_HOSTMEM_END;
	if (!devfs_make_node_clone(makedev(major, 0), DEVFS_CHAR, UID_ROOT, USER_GROUP, 0660, gpu_user_clone,
	    "hakios-virtgpu")) {
		struct gpu_user_client *c = &gpu_user.clients[0];

		hakios_virtgpu_nc_hi = 0;
		ml_io_unmap(c->shmem, NATIVE_SHMEM_SIZE);
		native_release_blob_ctx(d, USER_CTX_OF(c), &c->shared, false);
		c->started = false;
		if (gpu_ready)
			(void)gpu_test_command(d, CMD_CTX_DESTROY, USER_CTX_OF(c), NULL, 0);
		(void)cdevsw_remove(major, &gpu_user_cdevsw);
	}
}
