// What the A7xx generation (the Quest 3's Adreno 740, chip id 0x43050b00, Mesa's "FD740v3") takes differently from the
// A6xx registers and packets of a6xx.hpp, for the paths ported so far (the compute dispatch and the sysmem render
// pass: batch start, clear fill, one draw, tail).
//
// Every number is Mesa 26.2.8's (MIT): src/freedreno/registers/adreno/a6xx.xml and adreno_pm4.xml, where each register,
// field and value is marked with the generations it applies to (`variants="A7XX-"`), and the order of writes is
// computerator's A7XX path (src/freedreno/computerator/a6xx.cc, cs_program_emit_regs and a6xx_emit_grid with
// CHIP == A7XX). The names are Mesa 26's: Mesa renamed most of these after 25.0.7, the version a6xx.hpp's names come
// from, which is why they are not in a6xx.hpp (tools/check-a6xx.py checks that file against 25.0.7's headers).
// tools/diff-a7xx.py lists everything else the driver writes that A7xx takes differently (Documentation/metal-a7xx.md).
#pragma once

#include <cstdint>

#include "hakios-metal/a6xx.hpp"

namespace hakios::metal::a7xx {

inline constexpr uint32_t kQuest3ChipId = 0x43050b00;

// The generation of a chip id: A7xx ids start with 0x43 (0x43050a01 the A740, 0x43050b00 the Quest 3's, 0x43051401 the
// A750); the A6xx ones with their major number (0x06030500 the phone's A635)
constexpr uint32_t generationOf(uint32_t chipId) { return (chipId >> 24) == 0x43 ? 7 : 6; }

// --- registers (a6xx.xml line in Mesa 26.2.8) ----------------------------------------------------------------------

inline constexpr uint32_t REG_SP_UPDATE_CNTL = 0xab1f;        // a6xx.xml:4909, was HLSQ_INVALIDATE_CMD 0xbb08 (same bits 0-7)
inline constexpr uint32_t REG_SP_CS_CONST_CONFIG = 0xa9cd;    // a6xx.xml:4717, was HLSQ_CS_CNTL 0xb987 (same layout)
inline constexpr uint32_t REG_SP_PS_WAVE_CNTL = 0xa9c6;       // a6xx.xml:4700, was HLSQ_FS_CNTL_0 0xb980
inline constexpr uint32_t REG_SP_REG_PROG_ID_0 = 0xa9c8;      // a6xx.xml:4707, _0.._3, was HLSQ_CONTROL_2..5_REG 0xb983
inline constexpr uint32_t REG_SP_CS_WIE_CNTL_0 = 0xa9c2;      // a6xx.xml:4159, a6xx.hpp's SP_CS_CNTL_0 (same layout)
inline constexpr uint32_t REG_SP_CS_WIE_CNTL_1 = 0xa9c3;      // a6xx.xml:4189, a6xx.hpp's SP_CS_CNTL_1, other fields
inline constexpr uint32_t REG_SP_CS_NDRANGE_0 = 0xa9d4;       // a6xx.xml:4772, _0.._6, was HLSQ_CS_NDRANGE_0 0xb990
inline constexpr uint32_t REG_SP_CS_WGE_CNTL = 0xa9db;        // a6xx.xml:4809, was HLSQ_CS_CNTL_1 0xb998, other fields
inline constexpr uint32_t REG_SP_CS_KERNEL_GROUP_X = 0xa9dc;  // a6xx.xml:4798, _X.._Z, was HLSQ_CS_KERNEL_GROUP_X 0xb999
inline constexpr uint32_t REG_SP_CS_NDRANGE_7 = 0xa9df;       // a6xx.xml:4830, new: the local size once more
inline constexpr uint32_t REG_SP_CS_UAV_BASE = 0xa9f8;        // a6xx.xml:4234, was SP_CS_IBO 0xa9f2

// SP_CS_WIE_CNTL_1 (a6xx.xml:4189-4195): the thread size moved down a bit, and the work item order is new
inline constexpr uint32_t SP_CS_WIE_CNTL_1_THREADSIZE_SHIFT = 8;
inline constexpr uint32_t SP_CS_WIE_CNTL_1_WORKITEMRASTORDER_SHIFT = 15;   // 0 LINEAR, as computerator writes
constexpr uint32_t csWieCntl1(a6xx::a6xx_threadsize threadsize) {
    return a6xx::kRegidNone | uint32_t(threadsize) << SP_CS_WIE_CNTL_1_THREADSIZE_SHIFT;
}

// SP_CS_WGE_CNTL (a6xx.xml:4809-4828): no linear local id, the thread size, z-first work group order, and the 4 x H
// work group tiles computerator asks for (H from the local size's height: 3, 5, 9 or 17)
inline constexpr uint32_t SP_CS_WGE_CNTL_THREADSIZE_SHIFT = 9;
inline constexpr uint32_t SP_CS_WGE_CNTL_WORKGROUPRASTORDERZFIRSTEN = 1u << 11;
inline constexpr uint32_t SP_CS_WGE_CNTL_WGTILEWIDTH_SHIFT = 20;    // 6 bits
inline constexpr uint32_t SP_CS_WGE_CNTL_WGTILEHEIGHT_SHIFT = 26;   // 6 bits
constexpr uint32_t csWgeCntl(a6xx::a6xx_threadsize threadsize, uint32_t localY) {
    const uint32_t tileHeight = localY % 8 == 0 ? 3 : localY % 4 == 0 ? 5 : localY % 2 == 0 ? 9 : 17;
    return a6xx::kRegidNone | uint32_t(threadsize) << SP_CS_WGE_CNTL_THREADSIZE_SHIFT | SP_CS_WGE_CNTL_WORKGROUPRASTORDERZFIRSTEN |
           4u << SP_CS_WGE_CNTL_WGTILEWIDTH_SHIFT | tileHeight << SP_CS_WGE_CNTL_WGTILEHEIGHT_SHIFT;
}

// SP_CS_NDRANGE_7 (a6xx.xml:4830-4834): NDRANGE_0's local size fields without the dimension count
constexpr uint32_t ndrange7(uint32_t localX, uint32_t localY, uint32_t localZ) {
    return (localX - 1) << 2 | (localY - 1) << 12 | (localZ - 1) << 22;
}

// --- events (adreno_pm4.xml, vgt_event_type; Mesa's freedreno_gpu_event.h maps each to its A7XX event) ----------------

inline constexpr uint32_t CACHE_CLEAN = 0x31;        // what A6XX's 0x31, CACHE_INVALIDATE, has become
inline constexpr uint32_t CACHE_FLUSH7 = 0x32;       // computerator's end of a dispatch on A7XX
inline constexpr uint32_t CACHE_INVALIDATE7 = 0x33;  // FD_CACHE_INVALIDATE on A7XX
inline constexpr uint32_t RB_DONE_TS = 0x16;         // the same number on both

// --- CP_EVENT_WRITE7 (adreno_pm4.xml, the A7XX form of opcode 0x46) ----------------------------------------------------
// Word 0: EVENT [0:7], WRITE_SRC [20:22] (0 the packet's 32-bit value), WRITE_DST bit 24 (0 memory), WRITE_ENABLED bit 27.
// With a write: words 1-2 the address, word 3 the value. There is no TIMESTAMP bit (A6XX's bit 30).
inline constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_ENABLED = 1u << 27;
constexpr uint32_t eventWrite7_0(uint32_t event, bool write) {
    return (event & 0xff) | (write ? CP_EVENT_WRITE7_0_WRITE_ENABLED : 0u);
}

// --- the chip's magic registers --------------------------------------------------------------------------------------
// freedreno_devices.py: the FD740v3 entry (chip id 0x43050b00, the Quest 3) has raw_magic_regs = a740_raw_magic_regs,
// which turnip writes at every command buffer's start (tu6_init_static_regs) and computerator before every dispatch
// (cs_restore_emit). Offsets from Mesa 26.2.8's generated a6xx.xml.h. TPL1_DBG_ECO_CNTL is written as the list has it
// (turnip may clear LINEAR_MIPMAP_FALLBACK_IN_BLOCKS in it for chips without that property).
struct MagicReg { uint32_t reg, value; };
inline constexpr MagicReg kA740MagicRegs[] = {
    {0x0e17, 0x00040004},  // UCHE_CACHE_WAYS
    {0xb600, 0x11100000},  // TPL1_DBG_ECO_CNTL
    {0xb602, 0x00040724},  // TPL1_DBG_ECO_CNTL1
    {0xae03, 0x10001400},  // SP_CHICKEN_BITS
    {0xae08, 0x00400400},  // SP_CHICKEN_BITS_1
    {0xae09, 0x00430800},  // SP_CHICKEN_BITS_2
    {0xae0a, 0x00000000},  // SP_CHICKEN_BITS_3
    {0x0e10, 0x00000000},  // UCHE_UNKNOWN_0E10
    {0x0e11, 0x00000000},  // UCHE_UNKNOWN_0E11
    {0xae6c, 0x00000000},  // SP_HLSQ_DBG_ECO_CNTL
    {0xae00, 0x10000000},  // SP_DBG_ECO_CNTL
    {0x9804, 0x00001f1f},  // PC_MODE_CNTL
    {0x9e00, 0x00100000},  // PC_DBG_ECO_CNTL
    {0x9e24, 0x21585600},  // PC_UNKNOWN_9E24
    {0xa600, 0x00008000},  // VFD_DBG_ECO_CNTL
    {0xae06, 0x00000000},  // SP_ISDB_CNTL
    {0xae6a, 0x00000000},  // SP_UNKNOWN_AE6A
    {0xae6b, 0x00000080},  // SP_HLSQ_TIMEOUT_THRESHOLD_DP
    {0xae73, 0x00000000},  // SP_HLSQ_DBG_ECO_CNTL_1
    {0xab02, 0x00000000},  // SP_HLSQ_MODE_CNTL
    {0xab01, 0x00000000},  // SP_UNKNOWN_AB01
    {0xab22, 0x00000000},  // SP_UNKNOWN_AB22
    {0xb310, 0x00000000},  // SP_UNKNOWN_B310
    {0x0ce2, 0x00000000},  // SP_UNKNOWN_0CE2
    {0x0ce3, 0x00000000},  // SP_UNKNOWN_0CE2 + 1
    {0x0ce4, 0x00000000},  // SP_UNKNOWN_0CE4
    {0x0ce5, 0x00000000},  // SP_UNKNOWN_0CE4 + 1
    {0x0ce6, 0x00000000},  // SP_UNKNOWN_0CE6
    {0x0ce7, 0x00000000},  // SP_UNKNOWN_0CE6 + 1
    {0x80a7, 0x00000000},  // GRAS_ROTATION_CNTL
    {0x8600, 0x00004800},  // GRAS_DBG_ECO_CNTL
    {0x8e79, 0x00000000},  // RB_UNKNOWN_8E79
    {0x8899, 0x00000000},  // RB_LRZ_CNTL2
    {0x8e06, 0x02080000},  // RB_CCU_DBG_ECO_CNTL
    {0x9600, 0x02000000},  // VPC_DBG_ECO_CNTL
    {0x0e12, 0x00000000},  // UCHE_UNKNOWN_0E12
};

// --- the render path (turnip's tu_init_hw<A7XX>, tu6_init_static_regs<A7XX>, emit_rb_ccu_cntl<A7XX>,
// tu6_sysmem_render_begin<A7XX> and r2d_setup_common/r2d_dst/r2d_run in tu_clear_blit.cc) ---------------------------

inline constexpr uint32_t REG_RB_CCU_CACHE_CNTL = 0x88e5;             // a6xx.xml:2660, the cache half of RB_CCU_CNTL
inline constexpr uint32_t REG_RB_BUFFER_CNTL = 0x8812;                // a6xx.xml, Z/S/RTn_SYSMEM bits 0..9
inline constexpr uint32_t REG_RB_CLEAR_TARGET = 0x88e4;               // a6xx.xml:2649, CLEAR_MODE (0 SYSMEM, 1 GMEM)
inline constexpr uint32_t REG_RB_A2D_DEST_BUFFER_ARRAY_PITCH = 0x8c34;  // a6xx.xml:2830, written 0 by tu_init_hw_rp
inline constexpr uint32_t REG_VPC_UNKNOWN_CNTL = 0x930a;              // a6xx.xml:3243, written 0 by tu_init_hw_rp
inline constexpr uint32_t REG_SP_A2D_OUTPUT_INFO = 0xa9bf;            // a6xx.xml:4359, was SP_2D_DST_FORMAT 0xacc0 (same layout)
inline constexpr uint32_t REG_TPL1_A2D_WINDOW_OFFSET = 0xb2d1;        // a6xx.xml, tu6_emit_window_offset's A7XX fifth
inline constexpr uint32_t REG_TPL1_A2D_BLT_CNTL = 0xb2d2;             // a6xx.xml, RAW_COPY bit 0, TYPE bits 29..31 (TEX_2D = 1)
inline constexpr uint32_t REG_VPC_STEREO_RENDERING_VIEWMASK = 0x910b;  // a6xx.xml, A7XX only
inline constexpr uint32_t REG_VPC_STEREO_RENDERING_CNTL = 0x910c;      // a6xx.xml, A7XX only (a6xx_stereo_rendering_cntl, as PC's)
// A7XX's RB_DEPTH_BUFFER_INFO and RB_STENCIL_INFO carry the buffer's tile mode (a6xx.xml's A7XX- variants: TILEMODE at
// bits 5-6 and 2-3); A6XX's have none and the RB reads TILE6_3 alone. turnip writes TILE6_3 (tu6_emit_zs): left 0 the 740
// tests and writes depth as linear over the tiled plane the 2D engine clears (kgsl-probe's zviews saw it)
inline constexpr uint32_t kTile6_3 = 3;
inline constexpr uint32_t RB_DEPTH_BUFFER_INFO_TILEMODE_SHIFT = 5;
inline constexpr uint32_t RB_STENCIL_INFO_TILEMODE_SHIFT = 2;
constexpr uint32_t depthTileMode(uint32_t gen) { return gen >= 7 ? kTile6_3 << RB_DEPTH_BUFFER_INFO_TILEMODE_SHIFT : 0u; }
constexpr uint32_t stencilTileMode(uint32_t gen) { return gen >= 7 ? kTile6_3 << RB_STENCIL_INFO_TILEMODE_SHIFT : 0u; }
inline constexpr uint32_t REG_PC_STEREO_RENDERING_VIEWMASK = 0x9b08;   // a6xx.xml, A6XX-A7XX (supports_multiview_mask parts)
inline constexpr uint32_t REG_TPL1_A2D_SRC_TEXTURE_INFO = 0xb2c0;     // a6xx.xml, was SP_PS_2D_SRC_INFO 0xb4c0: the whole
                                                                       // source block (INFO, SIZE, BASE, PITCH, FLAG_BASE at
                                                                       // +0xa, FLAG_PITCH +0xc) moved 0x200 down, same layout
// REG, one of the A6XX SP_PS_2D_SRC_* registers (0xb4c0..0xb4cc), at its home on generation GEN
constexpr uint32_t a2dSrcReg(uint32_t gen, uint32_t reg) { return gen >= 7 ? reg - 0xb4c0u + REG_TPL1_A2D_SRC_TEXTURE_INFO : reg; }
inline constexpr uint32_t REG_SP_WINDOW_OFFSET = 0xab21;              // a6xx.xml, was 0xb4d1
inline constexpr uint32_t REG_SP_VS_CONST_CONFIG = 0xa827;            // a6xx.xml, was HLSQ_VS_CNTL 0xb800 (same layout)
inline constexpr uint32_t REG_SP_HS_CONST_CONFIG = 0xa83f;            // a6xx.xml, was HLSQ_HS_CNTL 0xb801
inline constexpr uint32_t REG_SP_DS_CONST_CONFIG = 0xa867;            // a6xx.xml, was HLSQ_DS_CNTL 0xb802
inline constexpr uint32_t REG_SP_GS_CONST_CONFIG = 0xa898;            // a6xx.xml, was HLSQ_GS_CNTL 0xb803
inline constexpr uint32_t REG_SP_PS_CONST_CONFIG = 0xab03;            // a6xx.xml, was HLSQ_FS_CNTL 0xbb10
inline constexpr uint32_t REG_SP_LB_PARAM_LIMIT = 0xa9c7;             // a6xx.xml, was HLSQ_CONTROL_1_REG 0xb982 (PRIMALLOCTHRESHOLD bits 0..2)
inline constexpr uint32_t REG_SP_REG_PROG_ID_1 = 0xa9c9;              // a6xx.xml, was HLSQ_CONTROL_3_REG 0xb984 (same layout)
inline constexpr uint32_t REG_SP_REG_PROG_ID_2 = 0xa9ca;              // a6xx.xml, was HLSQ_CONTROL_4_REG 0xb985 (same layout)
inline constexpr uint32_t REG_SP_REG_PROG_ID_3 = 0xa9cb;              // a6xx.xml, was HLSQ_CONTROL_5_REG 0xb986 (same layout)
inline constexpr uint32_t REG_SP_PS_CNTL_1 = 0xa9ae;                  // a6xx.xml, A7XX only (tu6_emit_fs_inputs)
inline constexpr uint32_t REG_PC_DGEN_RAST_CNTL = 0x9809;             // a6xx.xml:3381, was PC_POLYGON_MODE 0x9981 (same layout)

// RB_CCU_CNTL's static half on A7XX (tu6_init_static_regs): GMEM_FAST_CLEAR_DISABLE clear (the 740 has gmem fast
// clear), CONCURRENT_RESOLVE_MODE_2 at bits 2..3, CONCURRENT_UNRESOLVE_MODE_FULL (3) at bits 5..6
constexpr uint32_t rbCcuCntlStatic() { return (2u << 2) | (3u << 5); }

// RB_CCU_CACHE_CNTL for sysmem on the FD740v3 (emit_rb_ccu_cntl<A7XX> with fd6_calc_gmem_cache_offsets: 6 CCUs,
// depth cache 6 * 256 KiB at GMEM 0, colour cache 6 * 64 KiB after it, both CCU_CACHE_SIZE_FULL = 0)
inline constexpr uint32_t k740NumCcu = 6;
inline constexpr uint32_t k740SysmemPerCcuDepthBytes = 256 * 1024;
inline constexpr uint32_t k740SysmemPerCcuColorBytes = 64 * 1024;
constexpr uint32_t rbCcuCacheCntlSysmem() {
    const uint32_t colorOffset = k740NumCcu * k740SysmemPerCcuDepthBytes;   // depth_offset_hi / color_offset_hi are 0 here
    return ((colorOffset >> 12) & 0x1ffu) << 23;   // COLOR_OFFSET bits 23..31 (shr 12); depth offset 0, sizes FULL
}

// GMEM on the FD740v3: 3 MiB (kgsl's GMEM size), the colour cache in GMEM mode cut to an eighth (a7xx_base's
// gmem_ccu_color_cache_fraction EIGHTH) at GMEM's end -- turnip's ccu_offset_gmem, no VPC attribute buffer on a7xx_gen2 --
// and the bins below it; RB_CCU_CACHE_CNTL (RB_CCU_CNTL2) then: COLOR_OFFSET_HI bit 2, COLOR_CACHE_SIZE EIGHTH (3)
// at 21..22, COLOR_OFFSET's low 21 bits at 23..31 (shr 12), the depth cache FULL at 0 (emit_rb_ccu_cntl<A7XX>, gmem)
inline constexpr uint32_t kGmemBytes = 3u * 1024 * 1024;
inline constexpr uint32_t kGmemCcuColorOffset = kGmemBytes - k740NumCcu * k740SysmemPerCcuColorBytes / 8;
static_assert(kGmemCcuColorOffset == 0x2f4000, "turnip's ccu_offset_gmem for the FD740v3");
constexpr uint32_t rbCcuCacheCntlGmem() {
    return ((kGmemCcuColorOffset >> 21) << 2) | (3u << 21) | (((kGmemCcuColorOffset & 0x1fffffu) >> 12) << 23);
}
// the bins (freedreno_devices.py FD740v3: tile_align_w 96, tile_align_h 32; A7XX tile_max_w/h 1728)
inline constexpr uint32_t kTileAlignW = 96, kTileAlignH = 32;
inline constexpr uint32_t kTileMaxW = 1728, kTileMaxH = 1728;

// SP_UPDATE_CNTL as tu_init_hw writes it on A7XX: every stage state and both UAV kinds, eight bindless bases each
// (CS_BINDLESS bits 9..16, GFX_BINDLESS bits 17..24; A6XX's shared-const bits do not exist here)
constexpr uint32_t spUpdateCntlAll() { return 0xffu | (0xffu << 9) | (0xffu << 17); }
// ...and as tu6_emit_program_config writes it per draw: the five graphics stages and GFX_UAV
constexpr uint32_t spUpdateCntlProgram() { return 0x1fu | (1u << 7); }

// SP_PS_CNTL_1 (tu6_emit_fs_inputs, A7XX): the count of valid sysval registers, DEFER_WAVE_ALLOC_DIS, EVICT_BUF_MODE 1
constexpr uint32_t spPsCntl1(uint32_t sysvalRegs) { return (sysvalRegs & 0xffu) | (1u << 8) | (1u << 9); }

// TPL1_A2D_BLT_CNTL for a 2D blit (r2d_setup_common): RAW_COPY clear, TYPE = TEX_2D (1) at bits 29..31
constexpr uint32_t tpl1A2dBltCntl() { return 1u << 29; }

// RB_BUFFER_CNTL for a sysmem pass (tu7_emit_sysmem_render_begin_regs): Z, S and RT0..RT7 in sysmem
constexpr uint32_t rbBufferCntlSysmem() { return 0x3ffu; }

// SP_PS_INITIAL_TEX_LOAD_CNTL's A7XX additions (tu6_emit_fs_inputs): CONSTSLOTID and CONSTSLOTID4COORD both 0x1ff
inline constexpr uint32_t SP_PS_INITIAL_TEX_LOAD_CNTL_A7XX = (0x1ffu << 6) | (0x1ffu << 16);
// SP_PS_INITIAL_TEX_LOAD's CMD word on A7XX (a6xx.xml:4080-4092): SRC 0..6, SAMP_ID 7..9, TEX_ID 10..12, DST 13..18,
// WRMASK 19..22, HALF 23, BINDLESS 25, CMD 26..29 (the A6XX word packs them wider)
constexpr uint32_t psInitialTexLoadCmd(uint32_t src, uint32_t sampId, uint32_t texId, uint32_t dst, uint32_t wrmask, bool half, uint32_t cmd) {
    return (src & 0x7fu) | ((sampId & 0x7u) << 7) | ((texId & 0x7u) << 10) | ((dst & 0x3fu) << 13) | ((wrmask & 0xfu) << 19) |
           (half ? (1u << 23) : 0u) | ((cmd & 0xfu) << 26);
}

// --- render events (adreno_pm4.xml vgt_event_type, A7XX names; freedreno_gpu_event.h's A7XX map) ---------------------
// The CCU cleans carry no seqno on A7XX (needs_seqno false): a 1-word CP_EVENT_WRITE7, waited for by nothing -- the
// submission fence is what orders the CPU's reads after them, as turnip relies on. RB_DONE_TS keeps its seqno write.
inline constexpr uint32_t CCU_INVALIDATE_DEPTH = 0x18;
inline constexpr uint32_t CCU_INVALIDATE_COLOR = 0x19;
inline constexpr uint32_t CCU_RESOLVE_CLEAN = 0x1a;
inline constexpr uint32_t CCU_END_RESOLVE_GROUP = 31;   // adreno_pm4.xml, A7XX: a resolve group's end (tu_emit_resolve_group)
inline constexpr uint32_t kRbCcuDbgEcoCntl = 0x02080000;   // RB_UNKNOWN_8E06 / RB_CCU_DBG_ECO_CNTL, the FD740v3's static value
inline constexpr uint32_t CCU_CLEAN_DEPTH = 0x20;
inline constexpr uint32_t CCU_CLEAN_COLOR = 0x21;
inline constexpr uint32_t LRZ_CACHE_FLUSH = 0x26;
inline constexpr uint32_t LRZ_CACHE_INVALIDATE = 0x28;

// CP_THREAD_CONTROL (adreno_pm4.xml:639, opcode 0x17): word 0's THREAD field picks the CP thread the following
// packets run on (1 BR render, 2 BV visibility, 3 both); tu_init_hw opens with BOTH so the static writes land on both
inline constexpr uint32_t CP_THREAD_CONTROL = 0x17;
inline constexpr uint32_t CP_CONCURRENT_BIN_DISABLE = 1u << 27;
inline constexpr uint32_t CP_SET_PSEUDO_REG = 0x56;
inline constexpr uint32_t DRAW_STRM_ADDRESS = 8;
inline constexpr uint32_t DRAW_STRM_SIZE_ADDRESS = 9;
inline constexpr uint32_t PRIM_STRM_ADDRESS = 10;
inline constexpr uint32_t REG_VSC_UNKNOWN_0D08 = 0x0d08;
inline constexpr uint32_t CP_SET_THREAD_BR = 1;
inline constexpr uint32_t CP_SET_THREAD_BV = 2;
inline constexpr uint32_t CP_SET_THREAD_BOTH = 3;

}  // namespace hakios::metal::a7xx
