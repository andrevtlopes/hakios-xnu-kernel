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
 * One request at a time, under the driver's lock; a caller waits for its answer (1 ms polls, up to
 * hostgpu_patience= seconds, 10 by default) and gets ETIMEDOUT when no host answered.
 *
 * Requests (sys/board/hostgpu.h):
 *   HAKIOS_HOSTGPU_CLEAR: a 4-byte-a-pixel image in the caller's memory (an IOSurface it has mapped, say) filled with
 *   a colour by a render pass's clear -- the first thing the Mac's GPU draws for a guest.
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
#include <sys/proc.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include <sys/board/hostgpu.h>

#include "kernel.h"                     /* kvtophys */

extern void *hakios_virtgpu_wire_user(uint64_t address, uint64_t size);
extern uint64_t hakios_virtgpu_wired_run(void *wired, uint64_t offset, uint64_t *length);
extern void hakios_virtgpu_unwire_user(void *wired);

#define MAILBOX_SIZE    0x10000u
#define MAILBOX_RUNS    ((MAILBOX_SIZE - sizeof(struct hostgpu_mailbox)) / sizeof(struct hostgpu_run))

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
	uint64_t offset;                /* where the image starts in the runs' first page */
	uint32_t runs, pad;
	uint64_t gpu_ns;                /* the host's: the GPU's time for it */
	uint8_t reserved[64];
	/* struct hostgpu_run run[runs] follows */
};

static struct hostgpu_mailbox *mailbox;
static lck_grp_t *hostgpu_group;
static lck_mtx_t *hostgpu_lock;
static uint32_t hostgpu_patience_s = 10;

static int
hostgpu_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return mailbox != NULL ? 0 : ENXIO;
}

static int
hostgpu_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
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
		if (now >= deadline) {
			/* withdrawn: a host that comes later must not do it under a caller that has gone */
			mailbox->op = HAKIOS_HOSTGPU_OP_NONE;
			return ETIMEDOUT;
		}
		struct timespec ts = { 0, 1000 * 1000 };
		(void)msleep(&mailbox->done, hostgpu_lock, PZERO, "hostgpu", &ts);
	}
}

static int
hostgpu_clear(struct hakios_hostgpu_clear *c)
{
	struct hostgpu_run *run = (struct hostgpu_run *)(mailbox + 1);
	const uint64_t start = trunc_page(c->address), end = round_page(c->address + c->length);
	uint64_t offset = 0, length;
	uint32_t runs = 0;
	void *wired;
	int error;

	if (c->width == 0 || c->height == 0 || c->row_bytes < c->width * 4 || c->length < (uint64_t)c->row_bytes * c->height ||
	    c->length > (256ull << 20)) {
		return EINVAL;
	}
	wired = hakios_virtgpu_wire_user(start, end - start);
	if (wired == NULL) {
		return EFAULT;
	}
	while (offset < end - start) {
		const uint64_t phys = hakios_virtgpu_wired_run(wired, offset, &length);

		if (phys == 0 || length == 0) {
			break;
		}
		if (runs > 0 && run[runs - 1].phys + run[runs - 1].length == phys) {
			run[runs - 1].length += length;
		} else if (runs == MAILBOX_RUNS) {
			hakios_virtgpu_unwire_user(wired);
			return E2BIG;
		} else {
			run[runs].phys = phys;
			run[runs].length = length;
			runs++;
		}
		offset += length;
	}
	if (offset < end - start) {
		hakios_virtgpu_unwire_user(wired);
		return EFAULT;
	}
	mailbox->op = HAKIOS_HOSTGPU_OP_CLEAR;
	mailbox->width = c->width;
	mailbox->height = c->height;
	mailbox->row_bytes = c->row_bytes;
	mailbox->format = c->format;
	memcpy(mailbox->color, c->color, sizeof(mailbox->color));
	mailbox->offset = c->address - start;
	mailbox->runs = runs;
	error = hostgpu_call();
	c->gpu_ns = mailbox->gpu_ns;
	hakios_virtgpu_unwire_user(wired);
	return error;
}

static int
hostgpu_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flags, __unused struct proc *p)
{
	int error;

	if (mailbox == NULL) {
		return ENXIO;
	}
	switch (cmd) {
	case HAKIOS_HOSTGPU_CLEAR:
		lck_mtx_lock(hostgpu_lock);
		error = hostgpu_clear((struct hakios_hostgpu_clear *)data);
		lck_mtx_unlock(hostgpu_lock);
		return error;
	default:
		return ENOTTY;
	}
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
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-hostgpu") == NULL) {
		printf("hostgpu: no /dev/hakios-hostgpu\n");
		return;
	}
	printf("hostgpu: the mailbox at physical %#llx (%u runs of room); a host process answers it from the shared RAM\n",
	    (unsigned long long)mailbox->self, (unsigned)MAILBOX_RUNS);
}
