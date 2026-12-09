// What the A7xx generation (the Quest 3's Adreno 740, chip id 0x43050b00, Mesa's "FD740v3") takes differently from the
// A6xx registers and packets of a6xx.hpp, for the paths ported so far (the compute dispatch).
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

}  // namespace hakios::metal::a7xx
