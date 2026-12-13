/*
 * /dev/hakios-hostgpu: the Mac's GPU, for a guest that runs on it (QEMU with hvf, boot-arg hostgpu=1).
 *
 * The guest's RAM is a file the Mac shares with a process of its own (build/mac/run-mac.sh HOSTRAM=FILE; the host
 * side is components/metal/host). There is no device between the two: the host finds this driver's mailbox in that
 * memory by its signature and its own physical address in it, and both sides take turns on it -- the guest writes a
 * request and raises REQUEST, the host does it with Metal and sets DONE to the same number. A request names guest
 * memory by its physical runs, so the host can lay those pages side by side in its own address space and hand them to
 * the GPU as they are: what the GPU writes, the guest sees, with no copy.
 *
 * Each open is a client of its own (a clone node: the minor is the client's slot), and the host keeps each client's
 * objects apart. One request at a time, under the driver's lock; a caller waits for its answer (1 ms polls, up to
 * hostgpu_patience= seconds, 10 by default) and gets ETIMEDOUT when no host answered.
 *
 * Requests (sys/board/hostgpu.h):
 *   CLEAR       a 4-byte-a-pixel image in the caller's memory filled with a colour (the first test)
 *   REGISTER    the caller's memory under a HANDLE of its own: kept wired here and mapped there until UNREGISTER (or
 *               the client's close) -- a Metal buffer's or an IOSurface's pages, shared for good
 *   UNREGISTER  the handle let go
 *   SUBMIT      a command stream in the caller's memory, done by the host before the answer (components/metal/host/
 *               hostgpu_protocol.h says what is in it)
 * and, by the driver itself, CLIENT_GONE when a client closes: the host lets go of everything it had.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include <sys/board/hostgpu.h>

#include "kernel.h"                     /* kvtophys */

extern void *hakios_virtgpu_wire_user(uint64_t address, uint64_t size);
extern uint64_t hakios_virtgpu_wired_run(void *wired, uint64_t offset, uint64_t *length);
extern void hakios_virtgpu_unwire_user(void *wired);

#define MAILBOX_SIZE    0x40000u
#define MAILBOX_RUNS    ((MAILBOX_SIZE - sizeof(struct hostgpu_mailbox)) / sizeof(struct hostgpu_run))
#define CLIENTS         16u
#define HANDLES         HAKIOS_HOSTGPU_HANDLES

/* The mailbox as both sides see it (components/metal/host/hm-hostgpu.m has the same). */
struct hostgpu_run {
	uint64_t phys, length;
};
struct hostgpu_mailbox {
	char magic[16];                 /* HAKIOS_HOSTGPU_MAGIC */
	uint64_t self;                  /* this mailbox's own physical address: the host's check that it found the live one */
	uint32_t version, size;         /* HAKIOS_HOSTGPU_VERSION; MAILBOX_SIZE */
	volatile uint32_t request;      /* the guest's: raised once a request is written */
	volatile uint32_t done;         /* the host's: set to REQUEST once it is done */
	volatile int32_t status;        /* the host's: 0, or an errno */
	uint32_t host_seen;             /* the host's: raised at each of its polls that found nothing (that it is there) */
	uint32_t op;                    /* HAKIOS_HOSTGPU_OP_* */
	uint32_t width, height, row_bytes, format;
	float color[4];
	uint64_t offset;                /* where the memory starts in the runs' first page */
	uint32_t runs, pad;
	uint64_t gpu_ns;                /* the host's: the GPU's time for it */
	uint32_t client, handle;        /* whose request, and (REGISTER, UNREGISTER) which of its handles */
	uint64_t length;                /* the memory's bytes from OFFSET */
	int32_t pid;                    /* the client's process (for the host's lines) */
	uint32_t pad2;
	uint64_t answer[4];             /* the host's: what a request gives back (SUBMIT: its own words) */
	volatile uint32_t taken;   /* the request the host has begun: the guest waits 12 times hostgpu_patience for its end */
	uint8_t reserved[12];
	/* struct hostgpu_run run[runs] follows */
};

struct hostgpu_client {
	pid_t owner;                    /* 0: a free slot */
	void **wired;                   /* [HANDLES]: each registered handle's wired pages */
	uint32_t registered;
};

static struct hostgpu_mailbox *mailbox;
static lck_grp_t *hostgpu_group;
static lck_mtx_t *hostgpu_lock;
static uint32_t hostgpu_patience_s = 10;
static uint32_t slow_said;
static struct hostgpu_client clients[CLIENTS];
static int mailbox_busy;   /* a client between hostgpu_enter and hostgpu_leave: the one mailbox is its own */

/* the lock taken and the mailbox with it: one client at a time fills it and waits for its answer, asleep with the lock
 * let go (a busy wait spun a processor per waiting client, and RealityLauncher's scene-create watchdog killed it with
 * 30 of its 33 s in the kernel), others asleep here meanwhile */
static void
hostgpu_enter(void)
{
	lck_mtx_lock(hostgpu_lock);
	while (mailbox_busy) {
		(void)msleep(&mailbox_busy, hostgpu_lock, PZERO, "hostgpu", NULL);
	}
	mailbox_busy = 1;
}

static void
hostgpu_leave(void)
{
	mailbox_busy = 0;
	wakeup(&mailbox_busy);
	lck_mtx_unlock(hostgpu_lock);
}

/* the request in the mailbox handed over and its answer waited for (the lock held) */
static int
hostgpu_call(void)
{
	const uint32_t n = mailbox->request + 1;
	uint64_t now, deadline;

	__atomic_store_n(&mailbox->request, n, __ATOMIC_RELEASE);
	clock_interval_to_deadline(hostgpu_patience_s, NSEC_PER_SEC, &deadline);
	for (;;) {
		if (__atomic_load_n(&mailbox->done, __ATOMIC_ACQUIRE) == n) {
			return mailbox->status;
		}
		now = mach_absolute_time();
		if (now >= deadline && __atomic_load_n(&mailbox->taken, __ATOMIC_ACQUIRE) == n) {
			/* taken by a host still at it (a pipeline compiled, say): its answer waited for longer -- withdrawn now, the
			 * host would go on reading pages this caller lets go of, and the next request would land under it */
			clock_interval_to_deadline(hostgpu_patience_s * 12, NSEC_PER_SEC, &deadline);
			if (!slow_said++) {
				printf("hostgpu: request %u taken by the host but not done in %u s: waited for longer\n", n, hostgpu_patience_s);
			}
			mailbox->taken = 0;   /* (once: past the longer wait it is withdrawn as below) */
			continue;
		}
		if (now >= deadline) {
			/* withdrawn: a host that comes later must not do it under a caller that has gone */
			mailbox->op = HAKIOS_HOSTGPU_OP_NONE;
			return ETIMEDOUT;
		}
		/* asleep a millisecond, the lock let go: the mailbox stays this client's (hostgpu_enter), so another client's
		 * request waits for it rather than taking it from under this one */
		{
			struct timespec ts = { 0, 1000 * 1000 };

			(void)msleep(&mailbox->done, hostgpu_lock, PZERO, "hostgpu", &ts);
		}
	}
}

/* the wired pages from START as runs into the mailbox; their count, or 0 with *ERROR */
static uint32_t
hostgpu_runs(void *wired, uint64_t bytes, int *error)
{
	struct hostgpu_run *run = (struct hostgpu_run *)(mailbox + 1);
	uint64_t offset = 0, length;
	uint32_t runs = 0;

	while (offset < bytes) {
		const uint64_t phys = hakios_virtgpu_wired_run(wired, offset, &length);

		if (phys == 0 || length == 0) {
			*error = EFAULT;
			return 0;
		}
		if (length > bytes - offset) {
			length = bytes - offset;
		}
		if (runs > 0 && run[runs - 1].phys + run[runs - 1].length == phys) {
			run[runs - 1].length += length;
		} else if (runs == MAILBOX_RUNS) {
			*error = E2BIG;
			return 0;
		} else {
			run[runs].phys = phys;
			run[runs].length = length;
			runs++;
		}
		offset += length;
	}
	return runs;
}

/* the caller's [ADDRESS, ADDRESS + LENGTH) wired and its runs in the mailbox (OFFSET, LENGTH, RUNS set); the wiring,
 * or NULL with *ERROR */
static void *
hostgpu_wire(uint64_t address, uint64_t length, int *error)
{
	const uint64_t start = trunc_page(address), end = round_page(address + length);
	void *wired;

	if (length == 0 || length > (1ull << 30) || address + length < address) {
		*error = EINVAL;
		return NULL;
	}
	wired = hakios_virtgpu_wire_user(start, end - start);
	if (wired == NULL) {
		*error = EFAULT;
		return NULL;
	}
	mailbox->runs = hostgpu_runs(wired, end - start, error);
	if (mailbox->runs == 0) {
		hakios_virtgpu_unwire_user(wired);
		return NULL;
	}
	mailbox->offset = address - start;
	mailbox->length = length;
	return wired;
}

static struct hostgpu_client *
hostgpu_client_of(dev_t dev)
{
	const uint32_t slot = (uint32_t)minor(dev);

	return slot < CLIENTS ? &clients[slot] : NULL;
}

static void
hostgpu_request(struct hostgpu_client *c, uint32_t op)
{
	mailbox->op = op;
	mailbox->client = (uint32_t)(c - clients);
	mailbox->pid = c->owner;
	mailbox->runs = 0;
	mailbox->offset = mailbox->length = 0;
}

static int
hostgpu_clone(__unused dev_t dev, int action)
{
	if (action != DEVFS_CLONE_ALLOC) {
		return -1;
	}
	for (uint32_t i = 0; i < CLIENTS; i++) {
		if (clients[i].owner == 0) {
			return (int)i;
		}
	}
	return -1;
}

static int
hostgpu_open(dev_t dev, __unused int flags, __unused int devtype, struct proc *p)
{
	struct hostgpu_client *c = hostgpu_client_of(dev);
	int error = 0;

	if (mailbox == NULL) {
		return ENXIO;
	}
	if (c == NULL) {
		return EBUSY;
	}
	hostgpu_enter();
	if (c->owner != 0) {
		error = EBUSY;
	} else {
		if (c->wired == NULL) {
			c->wired = kalloc_data(HANDLES * sizeof(void *), Z_WAITOK | Z_ZERO);
		}
		if (c->wired == NULL) {
			error = ENOMEM;
		} else {
			c->owner = proc_pid(p);
			/* a slot taken again: whatever the host still holds of the last owner goes */
			hostgpu_request(c, HAKIOS_HOSTGPU_OP_CLIENT_GONE);
			(void)hostgpu_call();
		}
	}
	hostgpu_leave();
	return error;
}

static int
hostgpu_close(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	struct hostgpu_client *c = hostgpu_client_of(dev);

	if (c == NULL) {
		return 0;
	}
	hostgpu_enter();
	if (c->owner != 0) {
		/* the host first, then the pages: it must not be using them when they are let go */
		hostgpu_request(c, HAKIOS_HOSTGPU_OP_CLIENT_GONE);
		(void)hostgpu_call();
		for (uint32_t h = 0; h < HANDLES && c->registered != 0; h++) {
			if (c->wired[h] != NULL) {
				hakios_virtgpu_unwire_user(c->wired[h]);
				c->wired[h] = NULL;
				c->registered--;
			}
		}
		c->registered = 0;
		c->owner = 0;
	}
	hostgpu_leave();
	return 0;
}

static int
hostgpu_clear(struct hostgpu_client *c, struct hakios_hostgpu_clear *r)
{
	void *wired;
	int error = 0;

	if (r->width == 0 || r->height == 0 || r->row_bytes < r->width * 4 || r->length < (uint64_t)r->row_bytes * r->height) {
		return EINVAL;
	}
	hostgpu_request(c, HAKIOS_HOSTGPU_OP_CLEAR);
	wired = hostgpu_wire(r->address, r->length, &error);
	if (wired == NULL) {
		return error;
	}
	mailbox->width = r->width;
	mailbox->height = r->height;
	mailbox->row_bytes = r->row_bytes;
	mailbox->format = r->format;
	memcpy(mailbox->color, r->color, sizeof(mailbox->color));
	error = hostgpu_call();
	r->gpu_ns = mailbox->gpu_ns;
	hakios_virtgpu_unwire_user(wired);
	return error;
}

static int
hostgpu_register(struct hostgpu_client *c, const struct hakios_hostgpu_register *r)
{
	void *wired;
	int error = 0;

	if (r->handle == 0 || r->handle >= HANDLES) {
		return EINVAL;
	}
	if (c->wired[r->handle] != NULL) {
		return EEXIST;
	}
	hostgpu_request(c, HAKIOS_HOSTGPU_OP_REGISTER);
	mailbox->handle = r->handle;
	wired = hostgpu_wire(r->address, r->length, &error);
	if (wired == NULL) {
		return error;
	}
	error = hostgpu_call();
	if (error != 0) {
		hakios_virtgpu_unwire_user(wired);
		return error;
	}
	c->wired[r->handle] = wired;
	c->registered++;
	return 0;
}

static int
hostgpu_unregister(struct hostgpu_client *c, uint32_t handle)
{
	if (handle == 0 || handle >= HANDLES || c->wired[handle] == NULL) {
		return EINVAL;
	}
	hostgpu_request(c, HAKIOS_HOSTGPU_OP_UNREGISTER);
	mailbox->handle = handle;
	(void)hostgpu_call();
	hakios_virtgpu_unwire_user(c->wired[handle]);
	c->wired[handle] = NULL;
	c->registered--;
	return 0;
}

static int
hostgpu_submit(struct hostgpu_client *c, struct hakios_hostgpu_submit *r)
{
	void *wired;
	int error = 0;

	hostgpu_request(c, HAKIOS_HOSTGPU_OP_SUBMIT);
	wired = hostgpu_wire(r->address, r->length, &error);
	if (wired == NULL) {
		return error;
	}
	error = hostgpu_call();
	r->gpu_ns = mailbox->gpu_ns;
	memcpy(r->answer, mailbox->answer, sizeof(r->answer));
	hakios_virtgpu_unwire_user(wired);
	return error;
}

static int
hostgpu_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flags, struct proc *p)
{
	struct hostgpu_client *c = hostgpu_client_of(dev);
	int error;

	if (mailbox == NULL || c == NULL) {
		return ENXIO;
	}
	hostgpu_enter();
	if (c->owner != proc_pid(p)) {
		error = EPERM;   /* (a descriptor handed to another process: its memory is not the owner's) */
	} else {
		switch (cmd) {
		case HAKIOS_HOSTGPU_CLEAR: error = hostgpu_clear(c, (struct hakios_hostgpu_clear *)data); break;
		case HAKIOS_HOSTGPU_REGISTER: error = hostgpu_register(c, (const struct hakios_hostgpu_register *)data); break;
		case HAKIOS_HOSTGPU_UNREGISTER: error = hostgpu_unregister(c, *(const uint32_t *)data); break;
		case HAKIOS_HOSTGPU_SUBMIT: error = hostgpu_submit(c, (struct hakios_hostgpu_submit *)data); break;
		default: error = ENOTTY; break;
		}
	}
	hostgpu_leave();
	return error;
}

static const struct cdevsw hostgpu_cdevsw = {
	.d_open = hostgpu_open, .d_close = hostgpu_close, .d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = hostgpu_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_reserved_1 = eno_getc, .d_reserved_2 = eno_putc, .d_type = D_TTY,
};

void
hakios_hostgpu_init(void)
{
	vm_offset_t memory = 0;
	uint32_t on = 0;
	int major;

	if (!PE_parse_boot_argn("hostgpu", &on, sizeof(on)) || on == 0) {
		return;
	}
	(void)PE_parse_boot_argn("hostgpu_patience", &hostgpu_patience_s, sizeof(hostgpu_patience_s));
	if (kmem_alloc_contig(kernel_map, &memory, MAILBOX_SIZE, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("hostgpu: no memory for the mailbox\n");
		return;
	}
	hostgpu_group = lck_grp_alloc_init("hostgpu", LCK_GRP_ATTR_NULL);
	hostgpu_lock = lck_mtx_alloc_init(hostgpu_group, LCK_ATTR_NULL);
	mailbox = (struct hostgpu_mailbox *)memory;
	mailbox->self = kvtophys(memory);
	mailbox->version = HAKIOS_HOSTGPU_VERSION;
	mailbox->size = MAILBOX_SIZE;
	/* the signature last: a host that finds it finds the rest written */
	__atomic_thread_fence(__ATOMIC_RELEASE);
	memcpy(mailbox->magic, HAKIOS_HOSTGPU_MAGIC, sizeof(mailbox->magic));

	major = cdevsw_add(-1, &hostgpu_cdevsw);
	if (major < 0 || devfs_make_node_clone(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, hostgpu_clone,
	    "hakios-hostgpu") == NULL) {
		printf("hostgpu: no /dev/hakios-hostgpu\n");
		return;
	}
	printf("hostgpu: the mailbox at physical %#llx (%u runs of room, %u clients); a host process answers it from the "
	    "shared RAM\n", (unsigned long long)mailbox->self, (unsigned)MAILBOX_RUNS, CLIENTS);
}
