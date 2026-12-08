/* Part of the loader (included by loader.c, not compiled alone): the loader started without a UEFI, by a handoff. */
/* ------------------------------------------------------------------------ */
/*
 * A phone whose bootloader is locked starts its own kernel and nothing else. When that kernel takes modules, one of
 * them can give the machine up to this loader (conventions.h says how): it enters handoff_entry at EL1, with the MMU
 * off and no firmware of the kind the loader was written for. What the loader asks of a UEFI on its way to the kernel
 * is little -- a console, pages of RAM and the map of them, the framebuffer, a pause, a reset -- and it is all given
 * here, from what the handoff says, behind the same tables (ST, BS), so that the rest of the loader does not know the
 * difference. What a phone's UEFI has beyond that (its storage, USB, charger protocols) is not there: those parts
 * find no protocol, and say so, as they do on QEMU. Nor is there a framebuffer of a firmware's to tell the board by:
 * the handoff names it (handoff_named_platform()).
 *
 * The MMU is the loader's own: a map of the handoff's RAM as ordinary memory (in blocks of 2 MB, nothing of a block
 * that is not all RAM), the first 4 GB that are not RAM as Device memory, the framebuffer and the log kept across a
 * reset (handoff_keep_log()) as uncached memory. The kernel's return to the loader (return.c) comes back to it like to
 * a UEFI's.
 */
efi_status EFIAPI efi_main(efi_handle image, efi_system_table *st);

#define EFI_UNSUPPORTED     (EFI_ERROR_BIT | 3)
#define EFI_INVALID_PARAM   (EFI_ERROR_BIT | 2)
#define EFI_OUT_OF_RESOURCES (EFI_ERROR_BIT | 9)
#define EFI_NOT_FOUND       (EFI_ERROR_BIT | 14)

static struct handoff HO;           /* the handoff, copied in at once: where it was is RAM like any other */

/* --- the MMU: 4 KB pages, 39 bits of address, the table walk from level 1 ---------------------------------------- */

#define HO_GB               (1ULL << 30)
#define HO_2MB              (1ULL << 21)
#define HO_L2_TABLES        32                  /* gigabytes of the address space that hold RAM */
#define HO_ATTR_NORMAL      0                   /* MAIR indexes */
#define HO_ATTR_DEVICE      1
#define HO_ATTR_UNCACHED    2
#define HO_MAIR             0x4404ffULL         /* 0: write-back, 1: Device-nGnRE, 2: normal uncached */
#define HO_BLOCK            1ULL                /* a block descriptor (levels 1 and 2) */
#define HO_TABLE            3ULL
#define HO_AF               (1ULL << 10)
#define HO_INNER_SHARE      (3ULL << 8)
#define HO_XN               (3ULL << 53)        /* PXN and UXN */
#define HO_SCTLR            (0x30d00800ULL | 1 | 4 | 8 | 0x1000) /* (its fixed bits) M, C, SA, I */

static uint64_t ho_l1[512] __attribute__((aligned(4096)));
static uint64_t ho_l2[HO_L2_TABLES][512] __attribute__((aligned(4096)));
/* what handoff_entry gives the MMU: MAIR, TCR, TTBR0, SCTLR (read by the assembly below, in this order) */
uint64_t ho_regs[4];
/* the stacks: the loader's own, and one for a fault, so that a fault of the stack can still be told */
uint8_t ho_stack[0x10000] __attribute__((aligned(16)));
uint8_t ho_fault_stack[0x2000] __attribute__((aligned(16)));
/* the RAM as mapped: the handoff's, each range cut to whole blocks of 2 MB; what the memory map below is made of */
static struct handoff_range ho_mapped[HANDOFF_MAX_RAM];
static uint32_t ho_nmapped;

/*
 * Run with the MMU off, so every access is to Device memory: nothing unaligned, which the compiler is told; and nothing
 * here calls what is not. The handoff, its copy and the tables are words.
 */
#define HO_MMU_OFF __attribute__((target("strict-align"), noinline))

static HO_MMU_OFF int
ho_is_ram(uint64_t lo, uint64_t hi)
{
	for (uint32_t i = 0; i < ho_nmapped; i++) {
		if (lo >= ho_mapped[i].base && hi <= ho_mapped[i].base + ho_mapped[i].size) {
			return 1;
		}
	}
	return 0;
}

static HO_MMU_OFF void
ho_invalidate(uint64_t lo, uint64_t hi)
{
	uint64_t line = 4ULL << ((READ_SYSREG(CTR_EL0) >> 16) & 0xF);

	/* (written with the MMU off, so in RAM: what a cache may still hold of these lines from before is stale) */
	for (uint64_t p = lo & ~(line - 1); p < hi; p += line) {
		__asm__ volatile ("dc ivac, %0" : : "r" (p) : "memory");
	}
}

/* The size of the image as its PE header has it (SizeOfImage), from __ImageBase: the copy includes the headers. */
static HO_MMU_OFF uint64_t
ho_image_size(void)
{
	const uint8_t *dos = (const uint8_t *)&__ImageBase;
	uint32_t pe = *(const uint32_t *)(dos + 0x3c);

	return *(const uint32_t *)(dos + pe + 24 + 56);
}

/* Called by handoff_entry, the MMU off: the handoff taken in, the tables made, the registers for them in ho_regs[]. */
HO_MMU_OFF void
handoff_tables(const struct handoff *h)
{
	const uint64_t *from = (const uint64_t *)h;
	uint64_t *to = (uint64_t *)&HO;

	if (h->magic != HANDOFF_MAGIC || h->version != HANDOFF_VERSION || h->size != sizeof(struct handoff)) {
		for (;;) {
			__asm__ volatile ("wfe");       /* (not a handoff of this loader: nothing can be said, nor done) */
		}
	}
	for (uint64_t i = 0; i < sizeof(HO) / 8; i++) {
		to[i] = from[i];
	}
	if (HO.nram > HANDOFF_MAX_RAM) {
		HO.nram = HANDOFF_MAX_RAM;
	}
	ho_nmapped = 0;
	for (uint32_t i = 0; i < HO.nram; i++) {
		uint64_t lo = (HO.ram[i].base + HO_2MB - 1) & ~(HO_2MB - 1);
		uint64_t hi = (HO.ram[i].base + HO.ram[i].size) & ~(HO_2MB - 1);

		if (hi > lo && hi <= 512 * HO_GB) {
			ho_mapped[ho_nmapped].base = lo;
			ho_mapped[ho_nmapped].size = hi - lo;
			ho_nmapped++;
		}
	}
	for (int i = 0; i < 512; i++) {
		ho_l1[i] = 0;
	}
	uint32_t tables = 0;
	uint64_t fb_lo = HO.fb_base & ~(HO_2MB - 1);
	uint64_t fb_hi = HO.fb_base + (uint64_t)HO.fb_stride * HO.fb_height;
	uint64_t log_lo = HO.log_zone & ~(HO_2MB - 1);
	uint64_t log_hi = HO.log_zone + HO.log_zone_size;

	for (uint64_t g = 0; g < 512; g++) {
		uint64_t glo = g * HO_GB, ghi = glo + HO_GB;
		int has_ram = 0;

		for (uint32_t i = 0; i < ho_nmapped; i++) {
			if (ho_mapped[i].base < ghi && ho_mapped[i].base + ho_mapped[i].size > glo) {
				has_ram = 1;
			}
		}
		if ((HO.fb_base != 0 && fb_lo < ghi && fb_hi > glo) || (HO.log_zone != 0 && log_lo < ghi && log_hi > glo)) {
			has_ram = 1;            /* (a table of its own, for the framebuffer's blocks and the log's) */
		}
		if (!has_ram) {
			if (g < 4) {
				ho_l1[g] = glo | HO_BLOCK | HO_AF | (HO_ATTR_DEVICE << 2) | HO_XN;
			}
			continue;
		}
		if (tables == HO_L2_TABLES) {
			continue;               /* (RAM in more gigabytes than there are tables: the rest unmapped) */
		}
		uint64_t *l2 = ho_l2[tables++];

		for (uint64_t b = 0; b < 512; b++) {
			uint64_t blo = glo + b * HO_2MB, bhi = blo + HO_2MB;

			if (ho_is_ram(blo, bhi)) {
				l2[b] = blo | HO_BLOCK | HO_AF | HO_INNER_SHARE | (HO_ATTR_NORMAL << 2);
			} else if ((HO.fb_base != 0 && blo < fb_hi && bhi > fb_lo) ||
			    (HO.log_zone != 0 && blo < log_hi && bhi > log_lo)) {
				l2[b] = blo | HO_BLOCK | HO_AF | (HO_ATTR_UNCACHED << 2) | HO_XN;
			} else {
				l2[b] = 0;
			}
		}
		ho_l1[g] = (uint64_t)(uintptr_t)l2 | HO_TABLE;
	}
	uint64_t pa_range = READ_SYSREG(ID_AA64MMFR0_EL1) & 0xF;

	ho_regs[0] = HO_MAIR;
	/* T0SZ 25 (39 bits), walks write-back and inner shareable, 4 KB; no walks through TTBR1 (EPD1, TG1 4 KB) */
	ho_regs[1] = 25 | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (1ULL << 23) | (2ULL << 30) |
	    ((pa_range > 5 ? 5 : pa_range) << 32);
	ho_regs[2] = (uint64_t)(uintptr_t)ho_l1;
	ho_regs[3] = HO_SCTLR;
	uint64_t image = (uint64_t)(uintptr_t)&__ImageBase;
	ho_invalidate(image, image + ho_image_size());
	__asm__ volatile ("dsb sy" ::: "memory");
}

/*
 * The entry: a stack, the tables, the MMU and the caches on, the loader's own vectors, then handoff_main(). The
 * handoff's address waits in x19 meanwhile (handoff_tables() keeps it, as a callee-saved register).
 */
void handoff_entry(uint64_t handoff_pa);
void handoff_main(void);

__asm__ (
        ".text\n"
        ".balign 64\n"
        ".globl handoff_entry\n"
        "handoff_entry:\n"
        "  msr daifset, #0xf\n"
        /* FP and SIMD not trapped, as a UEFI leaves them: the loader itself saves FPCR and FPSR (return.c) */
        "  mov x1, #(3 << 20)\n"
        "  msr cpacr_el1, x1\n"
        "  isb\n"
        "  mov x19, x0\n"
        "  adrp x1, ho_stack\n"
        "  add x1, x1, :lo12:ho_stack\n"
        "  add x1, x1, #0x10, lsl #12\n"
        "  mov sp, x1\n"
        "  mov x0, x19\n"
        "  bl handoff_tables\n"
        "  adrp x1, ho_regs\n"
        "  add x1, x1, :lo12:ho_regs\n"
        "  ldr x2, [x1, #0]\n  msr mair_el1, x2\n"
        "  ldr x2, [x1, #8]\n  msr tcr_el1, x2\n"
        "  ldr x2, [x1, #16]\n msr ttbr0_el1, x2\n"
        "  isb\n"
        "  tlbi vmalle1\n"
        "  dsb sy\n"
        "  ic iallu\n"
        "  dsb sy\n"
        "  isb\n"
        "  ldr x2, [x1, #24]\n msr sctlr_el1, x2\n"
        "  isb\n"
        "  adrp x1, ho_vectors\n"
        "  add x1, x1, :lo12:ho_vectors\n"
        "  msr vbar_el1, x1\n"
        "  isb\n"
        "  bl handoff_main\n"
        "1: wfe\n"
        "  b 1b\n"
        /* the vectors: each of the sixteen says which it is, and goes to handoff_fault() on a stack of its own */
        ".balign 2048\n"
        "ho_vectors:\n"
        "  .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
        "  .balign 128\n"
        "  mov x0, #\\n\n"
        "  b ho_vector_common\n"
        "  .endr\n"
        "ho_vector_common:\n"
        "  mov x6, sp\n"
        "  adrp x9, ho_fault_stack\n"
        "  add x9, x9, :lo12:ho_fault_stack\n"
        "  add x9, x9, #0x2000\n"
        "  mov sp, x9\n"
        "  mrs x1, esr_el1\n"
        "  mrs x2, elr_el1\n"
        "  mrs x3, far_el1\n"
        "  mrs x4, spsr_el1\n"
        "  mov x5, x30\n"
        "  bl handoff_fault\n"
        "2: wfe\n"
        "  b 2b\n"
        );

/* --- what the firmware would do --------------------------------------------------------------------------------- */

static int64_t
ho_psci(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;

	if (HO.psci_hvc) {
		__asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
		    : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	} else {
		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3)
		    : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	}
	return (int64_t)x0;
}

static void EFIAPI
ho_reset_system(int type, efi_status status, uint64_t size, void *data)
{
	ho_psci(type == 2 ? 0x84000008 /* SYSTEM_OFF */ : 0x84000009 /* SYSTEM_RESET */, 0, 0, 0);
	for (;;) {
		__asm__ volatile ("wfe");
	}
}

static void
ho_uart_put(char c)
{
	volatile uint32_t *uart = (volatile uint32_t *)(uintptr_t)HO.uart;

	if (uart == NULL) {
		return;
	}
	while (uart[0x18 / 4] & (1u << 5)) {
		;                               /* (TXFF: the transmit FIFO is full) */
	}
	uart[0] = (uint8_t)c;
}

static efi_status EFIAPI
ho_output_string(efi_text_output *self, const char16 *s)
{
	for (; *s; s++) {
		ho_uart_put(*s < 0x80 ? (char)*s : '?');
	}
	return 0;
}

static efi_status EFIAPI
ho_text_nothing(efi_text_output *self, uint64_t attribute)
{
	return 0;
}

static efi_status EFIAPI
ho_clear_screen(efi_text_output *self)
{
	return 0;
}

/* the memory map: ranges of RAM in order of address, each free (7), the loader's (1, 2), never two alike side by side */
#define HO_MAP_MAX 256
static efi_memory_descriptor ho_map[HO_MAP_MAX];
static uint32_t ho_map_count;
static uint64_t ho_map_key = 1;

/* [LO, HI) made TYPE, wherever it is in the map; 0 if the map has no room for the pieces */
static int
ho_map_set(uint64_t lo, uint64_t hi, uint32_t type)
{
	static efi_memory_descriptor next[HO_MAP_MAX];
	uint32_t n = 0;

	for (uint32_t i = 0; i < ho_map_count; i++) {
		efi_memory_descriptor d = ho_map[i];
		uint64_t dlo = d.phys_start, dhi = dlo + (d.pages << 12);
		uint64_t cut[4] = { dlo, lo > dlo ? (lo < dhi ? lo : dhi) : dlo, hi < dhi ? (hi > dlo ? hi : dlo) : dhi, dhi };

		for (int k = 0; k < 3; k++) {
			if (cut[k + 1] <= cut[k]) {
				continue;
			}
			if (n == HO_MAP_MAX) {
				return 0;
			}
			next[n] = d;
			next[n].phys_start = cut[k];
			next[n].pages = (cut[k + 1] - cut[k]) >> 12;
			next[n].type = k == 1 ? type : d.type;
			n++;
		}
	}
	ho_map_count = 0;
	for (uint32_t i = 0; i < n; i++) {
		efi_memory_descriptor *last = ho_map_count ? &ho_map[ho_map_count - 1] : NULL;

		if (last != NULL && last->type == next[i].type && last->phys_start + (last->pages << 12) == next[i].phys_start) {
			last->pages += next[i].pages;
		} else {
			ho_map[ho_map_count++] = next[i];
		}
	}
	ho_map_key++;
	return 1;
}

static efi_status EFIAPI
ho_allocate_pages(int how, int mem_type, uint64_t pages, uint64_t *addr)
{
	uint64_t len = pages << 12, max = how == AllocateMaxAddress ? *addr : ~0ULL;

	if (pages == 0 || addr == NULL) {
		return EFI_INVALID_PARAM;
	}
	if (how == AllocateAddress) {
		for (uint32_t i = 0; i < ho_map_count; i++) {
			uint64_t lo = ho_map[i].phys_start, hi = lo + (ho_map[i].pages << 12);

			if (ho_map[i].type == EfiConventionalMemory && *addr >= lo && *addr + len <= hi && *addr + len > *addr) {
				return ho_map_set(*addr, *addr + len, mem_type) ? 0 : EFI_OUT_OF_RESOURCES;
			}
		}
		return EFI_NOT_FOUND;
	}
	/* from the top down, as a UEFI does: what the kernel's window is chosen from stays in one piece the longest */
	for (uint32_t i = ho_map_count; i-- > 0;) {
		uint64_t lo = ho_map[i].phys_start, hi = lo + (ho_map[i].pages << 12);

		if (ho_map[i].type != EfiConventionalMemory || lo > max) {
			continue;
		}
		if (hi - 1 > max) {
			hi = (max + 1) & ~0xFFFULL;
		}
		if (hi >= lo + len) {
			*addr = hi - len;
			return ho_map_set(hi - len, hi, mem_type) ? 0 : EFI_OUT_OF_RESOURCES;
		}
	}
	return EFI_OUT_OF_RESOURCES;
}

static efi_status EFIAPI
ho_free_pages(uint64_t addr, uint64_t pages)
{
	return ho_map_set(addr, addr + (pages << 12), EfiConventionalMemory) ? 0 : EFI_OUT_OF_RESOURCES;
}

static efi_status EFIAPI
ho_get_memory_map(uint64_t *size, void *map, uint64_t *key, uint64_t *desc_size, uint32_t *desc_ver)
{
	uint64_t need = ho_map_count * sizeof(efi_memory_descriptor);

	*desc_size = sizeof(efi_memory_descriptor);
	*desc_ver = 1;
	if (*size < need) {
		*size = need;
		return EFI_BUFFER_TOO_SMALL;
	}
	memcpy(map, ho_map, need);
	*size = need;
	*key = ho_map_key;
	return 0;
}

/* pool memory: a heap that is never given back, which is what the loader's few small asks need */
static uint8_t ho_pool[0x40000] __attribute__((aligned(16)));
static uint64_t ho_pool_used;

static efi_status EFIAPI
ho_allocate_pool(int type, uint64_t size, void **buf)
{
	size = (size + 15) & ~15ULL;
	if (size > sizeof(ho_pool) - ho_pool_used) {
		return EFI_OUT_OF_RESOURCES;
	}
	*buf = ho_pool + ho_pool_used;
	ho_pool_used += size;
	return 0;
}

static efi_status EFIAPI
ho_free_pool(void *buf)
{
	return 0;
}

static efi_status EFIAPI
ho_stall(uint64_t us)
{
	uint64_t freq = READ_SYSREG(CNTFRQ_EL0), t0 = READ_SYSREG(CNTVCT_EL0);

	while (READ_SYSREG(CNTVCT_EL0) - t0 < us * freq / 1000000) {
		;
	}
	return 0;
}

static efi_status EFIAPI
ho_set_watchdog_timer(uint64_t timeout, uint64_t code, uint64_t size, char16 *data)
{
	return 0;
}

static efi_gop_mode_info ho_gop_info;
static efi_gop_mode ho_gop_mode;
static efi_gop ho_gop;

static efi_status EFIAPI
ho_locate_protocol(const efi_guid *guid, void *registration, void **iface)
{
	static const efi_guid gop_guid = EFI_GOP_GUID;

	if (HO.fb_base != 0 && memcmp(guid, &gop_guid, sizeof(*guid)) == 0) {
		*iface = &ho_gop;
		return 0;
	}
	return EFI_NOT_FOUND;
}

static efi_status EFIAPI
ho_handle_protocol(efi_handle h, const efi_guid *guid, void **iface)
{
	return EFI_UNSUPPORTED;
}

static efi_status EFIAPI
ho_locate_handle_buffer(int type, const efi_guid *guid, void *key, uint64_t *count, efi_handle **buf)
{
	return EFI_NOT_FOUND;
}

static efi_status EFIAPI
ho_exit_boot_services(efi_handle image, uint64_t map_key)
{
	return 0;
}

/* every service not given above: no such service (the same function for all: the caller's arguments are ignored) */
static efi_status EFIAPI
ho_unsupported(void)
{
	return EFI_UNSUPPORTED;
}

static efi_text_output ho_con_out;
static efi_boot_services ho_bs;
static efi_runtime_services ho_rt;
static efi_system_table ho_st;

static void
ho_tables(void)
{
	void **slot = (void **)&ho_bs.raise_tpl;

	/* (every slot after the header is a pointer: all of them made "unsupported" first, then the real ones) */
	for (uint64_t i = 0; i < (sizeof(ho_bs) - sizeof(ho_bs.hdr)) / sizeof(void *); i++) {
		slot[i] = (void *)ho_unsupported;
	}
	ho_bs.allocate_pages = ho_allocate_pages;
	ho_bs.free_pages = ho_free_pages;
	ho_bs.get_memory_map = ho_get_memory_map;
	ho_bs.allocate_pool = ho_allocate_pool;
	ho_bs.free_pool = ho_free_pool;
	ho_bs.handle_protocol = ho_handle_protocol;
	ho_bs.exit_boot_services = ho_exit_boot_services;
	ho_bs.stall = ho_stall;
	ho_bs.set_watchdog_timer = ho_set_watchdog_timer;
	ho_bs.locate_handle_buffer = ho_locate_handle_buffer;
	ho_bs.locate_protocol = ho_locate_protocol;
	ho_bs.create_event_ex = (void *)ho_unsupported;
	ho_bs.signal_event = (void *)ho_unsupported;
	ho_bs.close_event = (void *)ho_unsupported;
	ho_rt.reset_system = ho_reset_system;                   /* (get_time: none, which devicetree.c allows) */
	ho_con_out.output_string = ho_output_string;
	ho_con_out.set_attribute = ho_text_nothing;
	ho_con_out.clear_screen = ho_clear_screen;
	ho_st.con_out = &ho_con_out;
	ho_st.std_err = &ho_con_out;
	ho_st.bs = &ho_bs;
	ho_st.rt = &ho_rt;
	if (HO.fb_base != 0) {
		ho_gop_info.width = HO.fb_width;
		ho_gop_info.height = HO.fb_height;
		ho_gop_info.pixel_format = 1;   /* (blue, green, red, reserved: 32 bits) */
		ho_gop_info.pixels_per_scanline = HO.fb_stride / 4;
		ho_gop_mode.max_mode = 1;
		ho_gop_mode.info = &ho_gop_info;
		ho_gop_mode.info_size = sizeof(ho_gop_info);
		ho_gop_mode.fb_base = HO.fb_base;
		ho_gop_mode.fb_size = (uint64_t)HO.fb_stride * HO.fb_height;
		ho_gop.mode = &ho_gop_mode;
	}
}

/* A fault of the loader itself, on its own vectors (handoff_entry): said, and the machine reset. */
void
handoff_fault(uint64_t vector, uint64_t esr, uint64_t elr, uint64_t far, uint64_t spsr, uint64_t lr, uint64_t sp)
{
	print("\nLOADER EXCEPTION vector=%d esr=%x elr=%x far=%x lr=%x sp=%x spsr=%x\n", vector, esr, elr, far, lr, sp, spsr);
	print("loader image base %x (elr offset %x)\n", (uint64_t)(uintptr_t)&__ImageBase,
	    elr - (uint64_t)(uintptr_t)&__ImageBase);
	flush_log();
	ho_reset_system(0, 0, 0, NULL);
}

/*
 * The log as logstore.c composes it, kept where it survives a reset (struct handoff, log_zone): a console zone of Linux's
 * pstore, which Linux reads back once it is started again. As much of the end of it as the zone holds; written whole
 * each time (the zone is uncached: nothing to write back before a reset).
 */
#define HO_PSTORE_SIG 0x43474244u       /* "DBGC": Linux's PERSISTENT_RAM_SIG, of a console zone (fs/pstore/ram_core.c) */

static void
handoff_keep_log(const char *text, uint64_t len)
{
	volatile uint32_t *zone = (volatile uint32_t *)(uintptr_t)HO.log_zone;
	uint64_t room;

	if (HO.magic != HANDOFF_MAGIC || HO.log_zone == 0 || HO.log_zone_size <= 12 + 64) {
		return;
	}
	room = HO.log_zone_size - 12;   /* (the zone's header: signature, start, size, each 32 bits) */
	if (len > room) {
		text += len - room;
		len = room;
	}
	volatile uint8_t *data = (volatile uint8_t *)(zone + 3);
	for (uint64_t i = 0; i < len; i++) {
		data[i] = (uint8_t)text[i];
	}
	/* (start: where the next byte would go, size: what is there; a zone not gone round yet has the two the same) */
	zone[1] = (uint32_t)len;
	zone[2] = (uint32_t)len;
	zone[0] = HO_PSTORE_SIG;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* The payload's pieces put together at PAYLOAD_BASE. 0 if they cannot be: then there is no payload. */
static int
ho_gather(void)
{
	const struct handoff_range *piece = (const struct handoff_range *)(uintptr_t)HO.pieces;
	uint64_t at = PAYLOAD_BASE, end = PAYLOAD_BASE + HO.payload_size, total = 0;

	if (HO.payload_size == 0 || HO.npieces == 0) {
		print("handoff: no payload given\n");
		return 0;
	}
	if (HO.payload_size > PAYLOAD_MAX_SIZE || !ho_is_ram(PAYLOAD_BASE & ~(HO_2MB - 1), (end + HO_2MB - 1) & ~(HO_2MB - 1))) {
		print("handoff: a payload of %x bytes does not fit at %x (%x reserved for one, in the RAM given)\n",
		    HO.payload_size, (uint64_t)PAYLOAD_BASE, (uint64_t)PAYLOAD_MAX_SIZE);
		return 0;
	}
	for (uint64_t i = 0; i < HO.npieces; i++) {
		total += piece[i].size;
		/* (a piece where an earlier one has been put would be read overwritten: whoever gave them was told not to) */
		if (piece[i].base < end && piece[i].base + piece[i].size > PAYLOAD_BASE && piece[i].base != at) {
			print("handoff: piece %d (%x, %x bytes) lies where the payload goes: not taken\n", i, piece[i].base,
			    piece[i].size);
			return 0;
		}
	}
	if (total != HO.payload_size) {
		print("handoff: the pieces have %x bytes, the payload %x\n", total, HO.payload_size);
		return 0;
	}
	for (uint64_t i = 0; i < HO.npieces; i++) {
		memmove((void *)(uintptr_t)at, (const void *)(uintptr_t)piece[i].base, piece[i].size);
		at += piece[i].size;
	}
	print("handoff: payload of %x bytes in %d pieces put together at %x\n", HO.payload_size, HO.npieces,
	    (uint64_t)PAYLOAD_BASE);
	return 1;
}

/*
 * The board the handoff names, for efi_main(): there is no framebuffer of a firmware's to tell it by. NULL under a UEFI,
 * and for a name this loader was not built with (said: the machine is then taken for the emulator, as under a UEFI).
 */
static const struct platform *
handoff_named_platform(void)
{
	char name[sizeof(HO.board) + 1];

	if (HO.magic != HANDOFF_MAGIC || HO.board[0] == 0) {
		return NULL;
	}
	memcpy(name, HO.board, sizeof(HO.board));
	name[sizeof(HO.board)] = 0;     /* (a name of all 32 letters has no end of its own) */
	for (unsigned i = 0; i < sizeof(platforms_named) / sizeof(platforms_named[0]); i++) {
		if (str_eq(platforms_named[i]->name, name)) {
			return platforms_named[i];
		}
	}
	print("handoff: the board \"%s\" is not one this loader was built with: taken for the emulator\n", name);
	return NULL;
}

/* After handoff_entry, the MMU on: the firmware's tables made, the payload put together, then the loader as ever. */
void
handoff_main(void)
{
	uint64_t image = (uint64_t)(uintptr_t)&__ImageBase;

	ho_tables();
	for (uint32_t i = 0; i < ho_nmapped; i++) {
		ho_map[i].type = EfiConventionalMemory;
		ho_map[i].phys_start = ho_mapped[i].base;
		ho_map[i].pages = ho_mapped[i].size >> 12;
	}
	ho_map_count = ho_nmapped;
	/* (sorted, as ho_map_set() keeps it: the handoff's ranges may come in any order) */
	for (uint32_t i = 1; i < ho_map_count; i++) {
		for (uint32_t j = i; j > 0 && ho_map[j].phys_start < ho_map[j - 1].phys_start; j--) {
			efi_memory_descriptor t = ho_map[j];
			ho_map[j] = ho_map[j - 1];
			ho_map[j - 1] = t;
		}
	}
	ho_map_set(image & ~0xFFFULL, (image + ho_image_size() + 0xFFF) & ~0xFFFULL, 1 /* EfiLoaderCode */);
	ST = &ho_st;                    /* (print() writes through it) */
	print("handoff: RAM in %d ranges, %d of them mapped; console %x, framebuffer %x (%d x %d), log kept at %x\n",
	    (uint64_t)HO.nram, (uint64_t)ho_nmapped, HO.uart, HO.fb_base, (uint64_t)HO.fb_width, (uint64_t)HO.fb_height,
	    HO.log_zone);
	if (!ho_gather()) {
		((struct payload_header *)PAYLOAD_BASE)->magic = 0;     /* (whatever was there is no payload of this run's) */
	}
	efi_main(NULL, &ho_st);
	ho_reset_system(0, 0, 0, NULL);
}

/* What finds this loader in its image: conventions.h */
__attribute__((used)) static const struct handoff_marker handoff_marker = {
	.magic = HANDOFF_MARKER_MAGIC,
	.version = HANDOFF_VERSION,
	.size = sizeof(struct handoff_marker),
	.image_base = (uint64_t)(uintptr_t)&__ImageBase,
	.entry = (uint64_t)(uintptr_t)&handoff_entry,
	.payload_base = PAYLOAD_BASE,
	.payload_max = PAYLOAD_MAX_SIZE,
};
