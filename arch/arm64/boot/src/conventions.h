/* Part of the loader (included by loader.c, not compiled alone): what the boot shim, the packer and the kernel agree on with the loader. */
/* ------------------------------------------------------------------------ */
/* Fixed conventions shared with the boot shim, the packer and the kernel   */

/* The device's reserved payload RAM (UEFI memory map). Overridable at build time with
 * -DPAYLOAD_BASE=... for a device whose reservation is elsewhere. */
#ifndef PAYLOAD_BASE
#define PAYLOAD_BASE        0xF0000000ULL
#endif
#define PAYLOAD_MAGIC       0x50554E58u /* "XNUP" */

struct payload_header { uint32_t magic; uint32_t size; };
struct payload_entry { char name[16]; uint32_t size; uint32_t reserved; };

#define KERNEL_VIRT_BASE    0xFFFFFFF004000000ULL /* boot_args.virtBase */
#define KERNEL_LINK_OFFSET  0x03000000ULL         /* kernel text sits 48 MB above the base */
#define BASE_ALIGN          0x02000000ULL         /* 32 MB: L2 block size with 16K pages */
#define MAX_MEM_SIZE        0x1F0000000ULL        /* 7.75 GB; the kernel's bootstrap page tables cover 8 */
/*
 * A root image too big for the payload area is placed here, at a fixed
 * offset inside the kernel's memory window, once; it then survives any
 * number of kernel runs (nothing writes to it: the root is read-only).
 */
#define RESIDENT_RD_OFFSET  0x08000000ULL
#define RESIDENT_RD_RESERVE 0x30000000ULL         /* RAM that must remain for the kernel itself */
#define PAGE_SIZE_MAX       0x4000ULL

#define LOG_PARTITION       u"logdump"
#define CHECKPOINT_SELFTEST 999
#define PANIC_LOG_SIZE      0x80000u
#define NVRAM_BANK_SIZE     0x2000u
/*
 * The panic log: the last MB of XNU's window, which the kernel is told is not its memory. (It used
 * to be the tail of the payload reservation, but under the Qualcomm hypervisor that RAM behaves as
 * Device memory -- DC ZVA and unaligned loads fault there -- while the window is ordinary DRAM.)
 */
#define PANIC_LOG_RESERVE   0x100000ULL
#define PANIC_LOG_BASE      (win_base + win_size - PANIC_LOG_RESERVE)
/* RAM reserved for the payload in the UEFI memory map. -DPAYLOAD_MAX_SIZE=... where the reservation is
 * bigger. */
#ifndef PAYLOAD_MAX_SIZE
#define PAYLOAD_MAX_SIZE    0x04000000ULL
#endif

/*
 * The loader started without a UEFI (src/handoff.c): by another kernel that gives up the machine, such as a module of
 * the Linux a phone runs when its bootloader is locked. Whoever does so finds the marker in the image, copies the image
 * to marker.image_base (the headers and each section at its RVA, the rest of each section zero), puts a struct handoff
 * anywhere in RAM, and calls marker.entry at EL1 with the MMU off, interrupts masked and x0 = the handoff's address. The
 * payload need not be in one piece: the loader gathers its pieces to marker.payload_base itself, with the caches on.
 * No piece, nor the handoff, may lie in the loader's image or in [payload_base, payload_base + payload_size), and
 * whoever writes them with caches on cleans them to RAM first.
 */
#define HANDOFF_MARKER_MAGIC 0x314e49414843484bULL  /* "KHCHAIN1" */
#define HANDOFF_MAGIC        0x31464f484b414848ULL  /* "HHAKHOF1" */
#define HANDOFF_VERSION      1
#define HANDOFF_MAX_RAM      64

struct handoff_marker {
	uint64_t magic;                 /* HANDOFF_MARKER_MAGIC */
	uint32_t version, size;         /* HANDOFF_VERSION, sizeof(struct handoff_marker) */
	uint64_t image_base;            /* where the image is linked to run: it is copied there */
	uint64_t entry;                 /* handoff_entry */
	uint64_t payload_base, payload_max; /* where the payload is gathered to, and the most it may be */
};

struct handoff_range {
	uint64_t base, size;
};

struct handoff {
	uint64_t magic;                 /* HANDOFF_MAGIC */
	uint32_t version, size;         /* HANDOFF_VERSION, sizeof(struct handoff) */
	uint32_t psci_hvc;              /* the firmware's power interface is called with HVC (1) or SMC (0) */
	uint32_t nram;                  /* the entries of ram[] */
	struct handoff_range ram[HANDOFF_MAX_RAM]; /* the RAM the loader and the kernel may have: ordinary DRAM, nothing reserved */
	uint64_t uart;                  /* a PL011 for the console, 0 if none */
	uint64_t fb_base;               /* a framebuffer of 32 bits a pixel, 0 if none */
	uint32_t fb_width, fb_height, fb_stride, fb_pad; /* (the stride in bytes) */
	uint64_t payload_size;          /* the XNUP payload's bytes, in the pieces below, in order */
	uint64_t pieces;                /* the address of struct handoff_range[npieces] */
	uint64_t npieces;
	char board[32];                 /* the board, by the name in its board.dts; "": told by the framebuffer, as under a UEFI */
	/*
	 * Where the log is kept across a reset, 0 if nowhere: the console zone of the ramoops region Linux has in its device
	 * tree, as Linux's pstore lays one out (a persistent_ram_buffer, without ECC). Linux shows what the loader leaves
	 * there as /sys/fs/pstore/console-ramoops-0 once it is back. Not RAM of ram[]: the loader maps it uncached.
	 */
	uint64_t log_zone, log_zone_size;
};
