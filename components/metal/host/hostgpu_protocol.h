/*
 * The command stream a guest's Metal plug-in sends the Mac's GPU (HAKIOS_HOSTGPU_SUBMIT): records one after another,
 * each a struct hg_cmd and its payload, BYTES long in all (a multiple of 8). Shared by the plug-in
 * (components/metal/plugin/src/host_bridge.cpp) and the host (components/metal/host/hm-hostgpu.m).
 *
 * Objects are named by numbers of the client's own:
 *   memory    a HANDLE given to HAKIOS_HOSTGPU_REGISTER: the pages of a Metal buffer or an IOSurface, shared as they are
 *   texture   HG_TEXTURE's ID: a view of registered memory (its rows where the guest has them), or the host's own when
 *             the memory handle is 0 (depth, stencil, mipmapped: what Metal keeps in no rows)
 *   program   HG_PROGRAM's ID: two functions' AIR bitcode (-[_MTLFunction bitcodeData]) with their constants and the
 *             pipeline state the plug-in was given; the host makes a pipeline of it for each set of attachments drawn into
 *   sampler   HG_SAMPLER's ID
 * Metal's own numbers throughout (MTLPixelFormat, MTLLoadAction, MTLBlendFactor, ...), so the host passes them on.
 */
#ifndef HAKIOS_HOSTGPU_PROTOCOL_H
#define HAKIOS_HOSTGPU_PROTOCOL_H

#include <stdint.h>

#define HG_VERSION 1u

enum hg_op {
	HG_TEXTURE = 1,
	HG_TEXTURE_FREE = 2,
	HG_PROGRAM = 3,
	HG_PROGRAM_FREE = 4,
	HG_SAMPLER = 5,
	HG_CLEAR = 6,          /* a pass that only loads, clears and stores */
	HG_DRAW = 7,
	HG_COPY = 8,           /* buffer to buffer */
	HG_BLIT = 9,           /* texture to texture, a region */
	HG_UPLOAD = 10,        /* bytes the guest's processor wrote into a texture of the host's own (hg_upload) */
	HG_FILL = 11,          /* a buffer's bytes set to one value (hg_fill) */
	HG_MIPMAPS = 12,       /* a texture's levels past the first made from it (hg_free's layout: ID the texture) */
	HG_KERNEL = 13,        /* a compute function: hg_program's layout, VS its bitcode and constants, no fragment function */
	HG_KERNEL_FREE = 14,   /* hg_free */
	HG_DISPATCH = 15,      /* hg_dispatch */
	HG_TEXTURE_VIEW = 16,  /* hg_texture_view: a view of a texture of the host's own (a level of a mipmapped one, ...) */
};

struct hg_cmd {
	uint32_t op, bytes;    /* BYTES: this record's, header included, a multiple of 8 */
};

struct hg_texture {
	struct hg_cmd h;
	uint32_t id, handle;   /* HANDLE 0: the host's own memory */
	uint64_t offset;       /* where its rows start in the memory */
	uint32_t type, pixel_format, width, height, depth, array_length, levels, samples, usage, row_bytes;
};

struct hg_texture_view {
	struct hg_cmd h;
	uint32_t id, parent;   /* PARENT: a texture the host has */
	uint32_t pixel_format, type, base_level, levels, base_slice, slices;
	uint8_t swizzle[4];    /* MTLTextureSwizzle, red to alpha */
	uint32_t pad;
};

struct hg_free {
	struct hg_cmd h;
	uint32_t id, pad;
};

struct hg_constant {
	uint32_t index, pad;
	uint64_t bits[4];      /* hakios_metal_constant's bits and more[3] */
};

struct hg_blend {
	uint32_t enabled, rgb_op, alpha_op, src_rgb, dst_rgb, src_alpha, dst_alpha, write_mask;
};

struct hg_vertex_attribute {
	uint32_t set, format, offset, buffer_index;
};

struct hg_vertex_layout {
	uint32_t set, stride, step_function, step_rate;
};

#define HG_ATTRIBUTES 31u
#define HG_LAYOUTS    31u

/* followed by VS_CONSTANTS and FS_CONSTANTS hg_constants, then VS_BYTES and FS_BYTES of bitcode (FS_BYTES 0: no
 * fragment function), the record padded to 8 */
struct hg_program {
	struct hg_cmd h;
	uint32_t id, samples;
	uint32_t vs_bytes, fs_bytes, vs_constants, fs_constants;
	struct hg_blend blend[8];
	struct hg_vertex_attribute attribute[HG_ATTRIBUTES];
	struct hg_vertex_layout layout[HG_LAYOUTS];
	char name[64];         /* the vertex and fragment functions' names, for the host's lines */
};

struct hg_sampler {
	struct hg_cmd h;
	uint32_t id;
	uint32_t min_filter, mag_filter, mip_filter, s, t, r, compare, max_anisotropy, normalized, border;
	float lod_min, lod_max;
};

struct hg_attachment {
	uint32_t texture;      /* 0: none */
	uint32_t load, store, level, slice, resolve, resolve_level, pad;
	double clear[4];       /* colour; depth in [0]; stencil in [0] */
};

struct hg_stencil_face {
	uint32_t compare, stencil_fail, depth_fail, pass, read_mask, write_mask;
};

struct hg_pass {
	struct hg_attachment color[8], depth, stencil;
	uint32_t depth_state_set, depth_compare, depth_write, stencil_state_set;
	struct hg_stencil_face front, back;
	uint32_t front_reference, back_reference, cull_mode, winding;
	float blend_color[4];
	uint32_t depth_hidden, pad;
};

struct hg_clear {
	struct hg_cmd h;
	struct hg_pass pass;
};

struct hg_binding {
	uint32_t handle;       /* a buffer: its memory; a texture or sampler: its id (0: nothing there) */
	uint32_t pad;
	uint64_t offset;
};

/* followed by VS_BUFFERS, FS_BUFFERS, VS_TEXTURES, FS_TEXTURES, VS_SAMPLERS and FS_SAMPLERS hg_bindings, in that order */
/* A word of an argument buffer, as the host must have it: the buffer bound at [[buffer(SET)]] of STAGE (0 vertex,
 * 1 fragment) holds at byte AT a guest's GPU address or resource id; the host draws from a copy of that buffer with
 * its own there -- a buffer's GPU address (memory HANDLE, OFFSET into it), a texture's or a sampler's resource id (id
 * HANDLE). KIND 0: a word the guest could not name, 0 on the host. */
enum { HG_PATCH_NONE = 0, HG_PATCH_BUFFER = 1, HG_PATCH_TEXTURE = 2, HG_PATCH_SAMPLER = 3 };
struct hg_patch {
	uint32_t stage, set, at, kind;
	uint32_t handle, pad;
	uint64_t offset;
};
/* -replaceRegion: into texture ID: W x H x D texels of LEVEL at (X, Y, Z) -- Z a 3D texture's slice or an array's
 * layer -- from the LENGTH bytes that follow, rows BYTES_PER_ROW apart, images BYTES_PER_IMAGE */
/* KERNEL over GROUPS threadgroups of THREADS threads (INDIRECT_HANDLE not 0: the group counts three words of that
 * memory at INDIRECT_OFFSET, read as the dispatch runs); THREADGROUP the lengths of its [[threadgroup(n)]] memory.
 * Followed by BUFFERS + TEXTURES + SAMPLERS hg_binding (buffers by memory handle and offset, the others by id) and
 * PATCHES hg_patch (STAGE 2). */
struct hg_dispatch {
	struct hg_cmd h;
	uint32_t kernel, indirect_handle;
	uint64_t indirect_offset;
	uint32_t groups[3], threads[3];
	uint32_t threadgroup[8];
	uint32_t buffers, textures, samplers, patches;
};
struct hg_fill {
	struct hg_cmd h;
	uint32_t handle, value;                /* memory handle; the byte value */
	uint64_t offset, length;
};
struct hg_upload {
	struct hg_cmd h;
	uint32_t id, level, x, y, z, w, height, d;
	uint64_t bytes_per_row, bytes_per_image, length;
};
struct hg_draw {
	struct hg_cmd h;
	struct hg_pass pass;
	uint32_t program, primitive;
	uint32_t vertex_start, vertex_count, instance_count, base_instance;
	uint32_t index_handle, index_type;     /* INDEX_HANDLE 0: not indexed (VERTEX_COUNT is then the index count) */
	uint64_t index_offset;
	int32_t base_vertex;
	uint32_t has_viewport, has_scissor, patches;   /* PATCHES: the hg_patch entries past the bindings */
	double viewport[6];                    /* x, y, width, height, znear, zfar */
	uint32_t scissor[4];
	uint32_t vs_buffers, fs_buffers, vs_textures, fs_textures, vs_samplers, fs_samplers;
};

struct hg_copy {
	struct hg_cmd h;
	uint32_t from, to;                     /* memory handles */
	uint64_t from_offset, to_offset, length;
};

struct hg_blit {
	struct hg_cmd h;
	uint32_t from, to;                     /* texture ids */
	uint32_t from_level, from_slice, sx, sy, width, height, to_level, to_slice, dx, dy;
};

#endif
