// hm-hostgpu: the Mac's GPU for a HakiOS guest under QEMU with hvf -- the host side of /dev/hakios-hostgpu
// (drivers/board/hostgpu.c, boot-arg hostgpu=1).
//
// The guest's RAM is a file this process shares with QEMU (build/mac/run-mac.sh HOSTRAM=FILE; guest physical P at
// file offset P - 0x40000000). The kernel's mailbox is found in it by its signature and its own address; then each
// request is done with Metal and answered. A request names guest memory by its physical runs: they are mapped from
// the file side by side into one range of this process (MAP_FIXED over a reservation), and that range is given to
// the GPU whole (newBufferWithBytesNoCopy) -- so the GPU reads and writes the guest's own pages, no copy either way.
//
// Requests: CLEAR (the first test); REGISTER / UNREGISTER (a client's memory, mapped for good: its Metal buffers' and
// IOSurfaces' pages); SUBMIT (a command stream, hostgpu_protocol.h: textures, programs from the guest's own AIR,
// clears and draws, done in one command buffer before the answer); CLIENT_GONE.
//
// usage: hm-hostgpu RAMFILE      (runs until stopped; says what it does on stdout)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "../../../include/board/hostgpu.h"
#include "hostgpu_protocol.h"

static const uint64_t kRamBase = 0x40000000ull;   // QEMU virt: where the guest's RAM starts

// drivers/board/hostgpu.c's, field for field
struct hostgpu_run {
	uint64_t phys, length;
};
struct hostgpu_mailbox {
	char magic[16];
	uint64_t self;
	uint32_t version, size;
	volatile uint32_t request;
	volatile uint32_t done;
	volatile int32_t status;
	uint32_t host_seen;
	uint32_t op;
	uint32_t width, height, row_bytes, format;
	float color[4];
	uint64_t offset;
	uint32_t runs, pad;
	uint64_t gpu_ns;
	uint32_t client, handle;
	uint64_t length;
	int32_t pid;
	uint32_t pad2;
	uint64_t answer[4];
	volatile uint32_t taken;   /* the request the host has begun: the guest waits 12 times hostgpu_patience for its end */
	uint8_t reserved[12];
};

static uint8_t *ram;
static uint64_t ramSize;
static int ramFd;
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static NSString *cacheDir;

static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// --- what refuses, counted: said the first 3 times each, then at powers of two -----------------------------------
static NSMutableDictionary<NSString *, NSNumber *> *refusals;
static void refuse(NSString *why)
{
	const unsigned n = [refusals[why] unsignedIntValue] + 1;
	refusals[why] = @(n);
	if (n <= 3 || (n & (n - 1)) == 0) printf("hm-hostgpu: refused (%u so): %s\n", n, [why UTF8String]);
}

// --- guest memory --------------------------------------------------------------------------------------------------

// the runs in the mailbox, side by side in this process: the mapping (whole pages), or NULL with *ERROR
static uint8_t *map_runs(const struct hostgpu_mailbox *m, uint64_t *length, int *error)
{
	const struct hostgpu_run *run = (const struct hostgpu_run *)(m + 1);
	const uint64_t page = (uint64_t)getpagesize();
	uint64_t total = 0;

	for (uint32_t i = 0; i < m->runs; i++) {
		if (run[i].phys < kRamBase || run[i].phys - kRamBase + run[i].length > ramSize || run[i].phys % page ||
		    run[i].length % page) {
			printf("hm-hostgpu: run %u: %#llx, %llu bytes: outside the RAM or not in whole %llu-byte pages\n", i,
			       (unsigned long long)run[i].phys, (unsigned long long)run[i].length, (unsigned long long)page);
			*error = EINVAL;
			return NULL;
		}
		total += run[i].length;
	}
	if (total == 0) {
		*error = EINVAL;
		return NULL;
	}
	uint8_t *va = mmap(NULL, total, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (va == MAP_FAILED) {
		*error = ENOMEM;
		return NULL;
	}
	uint64_t at = 0;
	for (uint32_t i = 0; i < m->runs; i++) {
		if (mmap(va + at, run[i].length, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ramFd,
			 (off_t)(run[i].phys - kRamBase)) == MAP_FAILED) {
			munmap(va, total);
			*error = errno;
			return NULL;
		}
		at += run[i].length;
	}
	*length = total;
	return va;
}

static FILE *runsFile;
static int outliving;   // mappings the guest has given back whose buffer some object still holds
static void runs_log(const char *fmt, int pid, uint32_t client, uint32_t handle, const struct hostgpu_run *run, uint32_t runs)
{
	static int opened;
	if (!opened) {
		opened = 1;
		const char *path = getenv("HG_RUNS");
		if (path != NULL) runsFile = fopen(path, "w");
	}
	if (runsFile == NULL) return;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	fprintf(runsFile, "%ld.%03ld ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
	fprintf(runsFile, fmt, pid, client, handle);
	for (uint32_t i = 0; i < runs; i++) fprintf(runsFile, " %llx+%llx", (unsigned long long)run[i].phys, (unsigned long long)run[i].length);
	fprintf(runsFile, "\n");
	fflush(runsFile);
}

@interface HGMemory : NSObject {
@public
	uint8_t *va;
	uint64_t mapped, offset, length;   // the mapping (whole pages); where the client's memory starts in it, its bytes
	id<MTLBuffer> buffer;               // the whole mapping
	BOOL bufferUnmaps;                  // the buffer's deallocator unmaps it (else dealloc does)
	int *given;                         // set when the guest has given the memory back (the deallocator's to free)
	NSData *runs;                       // the guest's physical runs behind the mapping, in order (struct hostgpu_run)
}
@end
@implementation HGMemory
- (void)dealloc
{
	buffer = nil;
	if (va != NULL && !bufferUnmaps) munmap(va, mapped);
}
@end

@interface HGProgram : NSObject {
@public
	NSData *record;                    // the hg_program as sent
	id<MTLFunction> vs, fs;
	NSMutableDictionary<NSString *, id<MTLRenderPipelineState>> *pipelines;   // by the attachments drawn into
	NSString *name;
	BOOL failed;
	BOOL reflected;                    // types[] filled, from the first pipeline's reflection
	uint8_t types[2][128];             // the texture type each texture argument wants (0: no texture there), vertex and fragment
}
@end
@implementation HGProgram
@end

@interface HGClient : NSObject {
@public
	int pid;
	NSMutableDictionary<NSNumber *, HGMemory *> *memory;
	NSMutableDictionary<NSNumber *, id<MTLTexture>> *textures;
	NSMutableDictionary<NSNumber *, HGProgram *> *programs;
	NSMutableDictionary<NSNumber *, id> *kernels;   // compute pipeline states (NSNull: one that could not be made)
	NSMutableDictionary<NSNumber *, id<MTLSamplerState>> *samplers;
	NSMutableDictionary<NSNumber *, NSNumber *> *parentOf;   // a view's texture (HG_TEXTURE_VIEW), for HG_PEEK
	NSMutableSet<NSNumber *> *written;   // textures of the host's own something has drawn or copied into (HG_PEEK)
	unsigned submits, draws, clears, patched, uploads, dispatches;   // PATCHED: argument buffers the host copied with its own words
}
@end
@implementation HGClient
- (instancetype)init
{
	if ((self = [super init])) {
		memory = [NSMutableDictionary dictionary];
		textures = [NSMutableDictionary dictionary];
		programs = [NSMutableDictionary dictionary];
		samplers = [NSMutableDictionary dictionary];
		written = [NSMutableSet set];
		parentOf = [NSMutableDictionary dictionary];
		kernels = [NSMutableDictionary dictionary];
	}
	return self;
}
@end

static NSMutableDictionary<NSNumber *, HGClient *> *clients;
static NSMutableDictionary<NSString *, id<MTLDepthStencilState>> *depthStates;

static HGClient *client_of(const struct hostgpu_mailbox *m)
{
	HGClient *c = clients[@(m->client)];
	if (c == nil) {
		c = [[HGClient alloc] init];
		clients[@(m->client)] = c;
	}
	c->pid = m->pid;
	return c;
}

// --- programs: the guest's AIR, packaged by the Metal toolchain as a library -----------------------------------------

static NSString *hex(const void *bytes, size_t n)
{
	unsigned char d[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(bytes, (CC_LONG)n, d);
	NSMutableString *s = [NSMutableString string];
	for (int i = 0; i < 12; i++) [s appendFormat:@"%02x", d[i]];
	return s;
}

// a library of the one module BITCODE (cached on disk by its hash); nil with the reason said
static id<MTLLibrary> library_of(const void *bitcode, size_t size)
{
	static NSMutableDictionary<NSString *, id<MTLLibrary>> *made;
	if (made == nil) made = [NSMutableDictionary dictionary];
	NSString *key = hex(bitcode, size);
	if (made[key] != nil) return made[key];
	NSString *bc = [cacheDir stringByAppendingPathComponent:[key stringByAppendingString:@".bc"]];
	NSString *lib = [cacheDir stringByAppendingPathComponent:[key stringByAppendingString:@".metallib"]];
	if (![[NSFileManager defaultManager] fileExistsAtPath:lib]) {
		[[NSData dataWithBytes:bitcode length:size] writeToFile:bc atomically:YES];
		NSTask *t = [[NSTask alloc] init];
		t.launchPath = @"/usr/bin/xcrun";
		t.arguments = @[ @"-sdk", @"macosx", @"metallib", bc, @"-o", lib ];
		t.standardError = [NSFileHandle fileHandleWithNullDevice];
		[t launch];
		[t waitUntilExit];
		if (t.terminationStatus != 0) {
			refuse(@"a module the Metal toolchain would not make a library of");
			return nil;
		}
	}
	NSError *e = nil;
	id<MTLLibrary> l = [dev newLibraryWithURL:[NSURL fileURLWithPath:lib] error:&e];
	if (l == nil) {
		refuse([NSString stringWithFormat:@"a library Metal would not load: %@", e.localizedDescription]);
		return nil;
	}
	made[key] = l;
	return l;
}

// the one function of LIBRARY of KIND, specialised by CONSTANTS (their types from the function's own declaration)
static id<MTLFunction> function_of(id<MTLLibrary> library, MTLFunctionType kind, const struct hg_constant *constants, uint32_t count)
{
	NSString *name = nil;
	for (NSString *n in library.functionNames) {
		id<MTLFunction> f = [library newFunctionWithName:n];
		if (f.functionType == kind) {
			name = n;
			break;
		}
	}
	if (name == nil) return nil;
	id<MTLFunction> plain = [library newFunctionWithName:name];
	if (plain.functionConstantsDictionary.count == 0) return plain;
	MTLFunctionConstantValues *values = [[MTLFunctionConstantValues alloc] init];
	for (uint32_t i = 0; i < count; i++) {
		for (MTLFunctionConstant *c in plain.functionConstantsDictionary.allValues) {
			if (c.index == constants[i].index) {
				[values setConstantValue:constants[i].bits type:c.type atIndex:c.index];
				break;
			}
		}
	}
	NSError *e = nil;
	id<MTLFunction> f = [library newFunctionWithName:name constantValues:values error:&e];
	if (f == nil) refuse([NSString stringWithFormat:@"%@ not specialised: %@", name, e.localizedDescription]);
	return f;
}

static void make_program(HGClient *c, const struct hg_program *p)
{
	HGProgram *prog = [[HGProgram alloc] init];
	prog->record = [NSData dataWithBytes:p length:p->h.bytes];
	prog->pipelines = [NSMutableDictionary dictionary];
	prog->name = [NSString stringWithUTF8String:p->name];
	c->programs[@(p->id)] = prog;
	const struct hg_constant *k = (const struct hg_constant *)(p + 1);
	const uint8_t *code = (const uint8_t *)(k + p->vs_constants + p->fs_constants);
	id<MTLLibrary> vl = library_of(code, p->vs_bytes);
	id<MTLLibrary> fl = p->fs_bytes ? library_of(code + p->vs_bytes, p->fs_bytes) : nil;
	prog->vs = vl ? function_of(vl, MTLFunctionTypeVertex, k, p->vs_constants) : nil;
	prog->fs = fl ? function_of(fl, MTLFunctionTypeFragment, k + p->vs_constants, p->fs_constants) : nil;
	prog->failed = prog->vs == nil || (p->fs_bytes && prog->fs == nil);
	if (prog->failed) refuse([NSString stringWithFormat:@"program %@: no functions", prog->name]);
}

static MTLPrimitiveTopologyClass topology_of(uint32_t primitive)
{
	return primitive == 0 ? MTLPrimitiveTopologyClassPoint : primitive <= 2 ? MTLPrimitiveTopologyClassLine
										 : MTLPrimitiveTopologyClassTriangle;
}

static id<MTLRenderPipelineState> pipeline_of(HGProgram *prog, MTLRenderPassDescriptor *rp, uint32_t primitive)
{
	if (prog->failed) return nil;
	const struct hg_program *p = prog->record.bytes;
	NSMutableString *key = [NSMutableString stringWithFormat:@"%u", (unsigned)topology_of(primitive)];
	for (int i = 0; i < 8; i++) [key appendFormat:@",%lu", (unsigned long)rp.colorAttachments[i].texture.pixelFormat];
	[key appendFormat:@",%lu,%lu", (unsigned long)rp.depthAttachment.texture.pixelFormat, (unsigned long)rp.stencilAttachment.texture.pixelFormat];
	id<MTLRenderPipelineState> made = prog->pipelines[key];
	if (made != nil) return made;

	MTLRenderPipelineDescriptor *d = [[MTLRenderPipelineDescriptor alloc] init];
	d.vertexFunction = prog->vs;
	d.fragmentFunction = prog->fs;
	d.inputPrimitiveTopology = topology_of(primitive);
	d.rasterSampleCount = p->samples ? p->samples : 1;
	for (int i = 0; i < 8; i++) {
		id<MTLTexture> t = rp.colorAttachments[i].texture;
		if (t == nil) continue;
		MTLRenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[i];
		a.pixelFormat = t.pixelFormat;
		const struct hg_blend *b = &p->blend[i];
		a.blendingEnabled = b->enabled != 0;
		a.rgbBlendOperation = b->rgb_op;
		a.alphaBlendOperation = b->alpha_op;
		a.sourceRGBBlendFactor = b->src_rgb;
		a.destinationRGBBlendFactor = b->dst_rgb;
		a.sourceAlphaBlendFactor = b->src_alpha;
		a.destinationAlphaBlendFactor = b->dst_alpha;
		a.writeMask = b->write_mask;
	}
	d.depthAttachmentPixelFormat = rp.depthAttachment.texture.pixelFormat;
	d.stencilAttachmentPixelFormat = rp.stencilAttachment.texture.pixelFormat;
	BOOL any = NO;
	MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
	for (uint32_t i = 0; i < HG_ATTRIBUTES; i++) {
		if (!p->attribute[i].set) continue;
		any = YES;
		vd.attributes[i].format = p->attribute[i].format;
		vd.attributes[i].offset = p->attribute[i].offset;
		vd.attributes[i].bufferIndex = p->attribute[i].buffer_index;
	}
	for (uint32_t i = 0; i < HG_LAYOUTS; i++) {
		if (!p->layout[i].set) continue;
		vd.layouts[i].stride = p->layout[i].stride;
		vd.layouts[i].stepFunction = p->layout[i].step_function;
		vd.layouts[i].stepRate = p->layout[i].step_rate;
	}
	if (any) d.vertexDescriptor = vd;
	NSError *e = nil;
	MTLRenderPipelineReflection *refl = nil;
	made = [dev newRenderPipelineStateWithDescriptor:d options:prog->reflected ? MTLPipelineOptionNone : MTLPipelineOptionBindingInfo
						reflection:prog->reflected ? NULL : &refl error:&e];
	if (made != nil && !prog->reflected) {
		// what each texture argument is: a 2D texture bound where the function wants a 2D array (wakeboardd's
		// composite samples texture2d_array slice 0 of the IOSurface textures) reads as zero, so bind_textures makes a view
		prog->reflected = YES;
		NSArray<id<MTLBinding>> *sides[2] = { refl.vertexBindings, refl.fragmentBindings };
		for (int s = 0; s < 2; s++) {
			for (id<MTLBinding> bd in sides[s]) {
				if (bd.type != MTLBindingTypeTexture) continue;
				id<MTLTextureBinding> tb = (id<MTLTextureBinding>)bd;
				const NSUInteger n = tb.arrayLength ? tb.arrayLength : 1;
				for (NSUInteger k = 0; k < n && tb.index + k < 128; k++) prog->types[s][tb.index + k] = (uint8_t)tb.textureType;
			}
		}
	}
	if (made == nil) {
		refuse([NSString stringWithFormat:@"program %@: no pipeline: %@", prog->name, e.localizedDescription]);
		prog->pipelines[key] = (id<MTLRenderPipelineState>)[NSNull null];
		return nil;
	}
	printf("hm-hostgpu: pipeline %s made (%s)\n", [prog->name UTF8String], [key UTF8String]);
	prog->pipelines[key] = made;
	return made;
}

// --- textures -------------------------------------------------------------------------------------------------------

// a view of a texture the host has: what the guest draws into through a one-level view of a mipmapped texture of the
// host's own reaches the texture it samples (backboardd's glass material: level 0 drawn, the levels made, all sampled)
static void make_texture_view(HGClient *c, const struct hg_texture_view *v)
{
	id<MTLTexture> p = c->textures[@(v->parent)];
	if (p == nil) {
		refuse(@"a view of a texture the host does not have");
		return;
	}
	if (v->levels == 0 || v->slices == 0 || v->base_level + v->levels > p.mipmapLevelCount ||
	    v->base_slice + v->slices > (p.textureType == MTLTextureType3D ? 1 : p.arrayLength * (p.textureType == MTLTextureTypeCube ||
				p.textureType == MTLTextureTypeCubeArray ? 6 : 1))) {
		refuse(@"a view outside its texture");
		return;
	}
	const MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(v->swizzle[0], v->swizzle[1], v->swizzle[2], v->swizzle[3]);
	id<MTLTexture> t = [p newTextureViewWithPixelFormat:v->pixel_format textureType:v->type levels:NSMakeRange(v->base_level, v->levels)
						     slices:NSMakeRange(v->base_slice, v->slices) swizzle:sw];
	if (t == nil) {
		refuse([NSString stringWithFormat:@"no view in format %u type %u of texture %u", v->pixel_format, v->type, v->parent]);
		return;
	}
	c->textures[@(v->id)] = t;
	c->parentOf[@(v->id)] = @(v->parent);
}

static void make_texture(HGClient *c, const struct hg_texture *t)
{
	MTLTextureDescriptor *d = [[MTLTextureDescriptor alloc] init];
	d.textureType = t->type;
	d.pixelFormat = t->pixel_format;
	d.width = t->width;
	d.height = t->height;
	// (DEPTH a 3D texture's alone; ARRAY_LENGTH an array's layers -- checked here: Metal asserts on a wrong descriptor and
	// takes this process with it)
	const BOOL array = t->type == MTLTextureType2DArray || t->type == MTLTextureType1DArray || t->type == MTLTextureTypeCubeArray;
	d.depth = t->type == MTLTextureType3D && t->depth ? t->depth : 1;
	d.arrayLength = array && t->array_length ? t->array_length : 1;
	if (t->width == 0 || t->height == 0 || t->width > 16384 || t->height > 16384 || (t->type == MTLTextureType1D && t->height != 1) ||
	    (t->type == MTLTextureTypeCube && t->width != t->height) || (t->samples > 1 && t->type != MTLTextureType2DMultisample)) {
		refuse([NSString stringWithFormat:@"a texture of type %u %ux%u, %u samples: not a descriptor Metal takes", t->type, t->width,
						  t->height, t->samples]);
		return;
	}
	d.mipmapLevelCount = t->levels ? t->levels : 1;
	d.sampleCount = t->samples ? t->samples : 1;
	d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
	id<MTLTexture> made = nil;
	HGMemory *mem = t->handle ? c->memory[@(t->handle)] : nil;
	if (t->handle != 0 && mem == nil) {
		refuse(@"a texture over memory that is not registered");
		return;
	}
	if (mem != nil) {
		// rows where the guest has them: a 2D view of the buffer, then the type asked for as a view of it
		MTLTextureDescriptor *flat = [d copy];
		flat.textureType = MTLTextureType2D;
		flat.arrayLength = 1;
		flat.storageMode = MTLStorageModeShared;
		flat.usage = d.usage;
		made = [mem->buffer newTextureWithDescriptor:flat offset:mem->offset + t->offset bytesPerRow:t->row_bytes];
		if (made != nil && t->type != MTLTextureType2D) {
			made = [made newTextureViewWithPixelFormat:d.pixelFormat textureType:t->type levels:NSMakeRange(0, 1)
							   slices:NSMakeRange(0, 1)];
		}
		if (made == nil) {
			// (said with what Metal checks: the offset's and the rows' alignment, and the rows within the buffer); the
			// host's own texture then, so what is drawn into it is still drawn (the guest's processor does not see it)
			const NSUInteger align = [dev minimumLinearTextureAlignmentForPixelFormat:d.pixelFormat];
			refuse([NSString stringWithFormat:@"no texture of type %u format %u %ux%u over memory (%u bytes a row, offset %llu, "
							  @"buffer %lu bytes, %u levels, alignment %lu): the host's own instead", t->type,
							  t->pixel_format, t->width, t->height, t->row_bytes,
							  (unsigned long long)(mem->offset + t->offset), (unsigned long)mem->buffer.length,
							  t->levels, (unsigned long)align]);
			d.storageMode = MTLStorageModePrivate;
			made = [dev newTextureWithDescriptor:d];
		}
	} else {
		d.storageMode = MTLStorageModePrivate;
		made = [dev newTextureWithDescriptor:d];
		if (made == nil) refuse([NSString stringWithFormat:@"no texture of type %u format %u", t->type, t->pixel_format]);
	}
	if (made != nil) c->textures[@(t->id)] = made;
}

static void make_sampler(HGClient *c, const struct hg_sampler *s)
{
	MTLSamplerDescriptor *d = [[MTLSamplerDescriptor alloc] init];
	d.minFilter = s->min_filter;
	d.magFilter = s->mag_filter;
	d.mipFilter = s->mip_filter;
	d.sAddressMode = s->s;
	d.tAddressMode = s->t;
	d.rAddressMode = s->r;
	d.compareFunction = s->compare;
	d.maxAnisotropy = s->max_anisotropy ? s->max_anisotropy : 1;
	d.normalizedCoordinates = s->normalized != 0;
	d.borderColor = s->border;
	d.lodMinClamp = s->lod_min;
	d.lodMaxClamp = s->lod_max;
	d.supportArgumentBuffers = YES;
	id<MTLSamplerState> made = [dev newSamplerStateWithDescriptor:d];
	if (made != nil) c->samplers[@(s->id)] = made;
}

// --- passes ----------------------------------------------------------------------------------------------------------

static MTLRenderPassDescriptor *pass_of(HGClient *c, const struct hg_pass *p)
{
	MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
	BOOL any = NO;
	for (int i = 0; i < 8; i++) {
		const struct hg_attachment *a = &p->color[i];
		if (a->texture == 0) continue;
		id<MTLTexture> t = c->textures[@(a->texture)];
		if (t == nil) {
			refuse(@"a pass into a texture the host does not have");
			return nil;
		}
		rp.colorAttachments[i].texture = t;
		[c->written addObject:@(a->texture)];
		if (c->parentOf[@(a->texture)] != nil) [c->written addObject:c->parentOf[@(a->texture)]];
		rp.colorAttachments[i].level = a->level;
		rp.colorAttachments[i].slice = a->slice;
		rp.colorAttachments[i].loadAction = a->load;
		rp.colorAttachments[i].storeAction = a->store;
		rp.colorAttachments[i].clearColor = MTLClearColorMake(a->clear[0], a->clear[1], a->clear[2], a->clear[3]);
		any = YES;
	}
	if (p->depth.texture != 0) {
		id<MTLTexture> t = c->textures[@(p->depth.texture)];
		if (t != nil) {
			rp.depthAttachment.texture = t;
			rp.depthAttachment.level = p->depth.level;
			rp.depthAttachment.slice = p->depth.slice;
			rp.depthAttachment.loadAction = p->depth.load;
			rp.depthAttachment.storeAction = p->depth.store;
			rp.depthAttachment.clearDepth = p->depth.clear[0];
			any = YES;
		}
	}
	if (p->stencil.texture != 0) {
		id<MTLTexture> t = c->textures[@(p->stencil.texture)];
		if (t != nil) {
			rp.stencilAttachment.texture = t;
			rp.stencilAttachment.loadAction = p->stencil.load;
			rp.stencilAttachment.storeAction = p->stencil.store;
			rp.stencilAttachment.clearStencil = (uint32_t)p->stencil.clear[0];
		}
	}
	if (!any) {
		refuse(@"a pass with no attachment");
		return nil;
	}
	if (rp.colorAttachments[0].texture != nil) {
		rp.renderTargetWidth = rp.colorAttachments[0].texture.width >> p->color[0].level;
		rp.renderTargetHeight = rp.colorAttachments[0].texture.height >> p->color[0].level;
	}
	return rp;
}

// whether a draw with pass P can go on in the encoder of pass KEY: the same attachments, nothing cleared again
static NSString *pass_key(const struct hg_pass *p)
{
	NSMutableString *k = [NSMutableString string];
	for (int i = 0; i < 8; i++) [k appendFormat:@"%u.%u.%u,", p->color[i].texture, p->color[i].level, p->color[i].slice];
	[k appendFormat:@"%u.%u", p->depth.texture, p->stencil.texture];
	return k;
}

static BOOL pass_loads(const struct hg_pass *p)
{
	for (int i = 0; i < 8; i++) {
		if (p->color[i].texture != 0 && p->color[i].load == MTLLoadActionClear) return NO;
	}
	return !(p->depth.texture != 0 && p->depth.load == MTLLoadActionClear);
}

static id<MTLDepthStencilState> depth_state_of(const struct hg_pass *p)
{
	NSString *key = [NSString stringWithFormat:@"%u.%u.%u.%u.%u.%u.%u.%u.%u.%u.%u.%u.%u.%u.%u.%u", p->depth_state_set, p->depth_compare,
				   p->depth_write, p->stencil_state_set, p->front.compare, p->front.stencil_fail, p->front.depth_fail,
				   p->front.pass, p->front.read_mask, p->front.write_mask, p->back.compare, p->back.stencil_fail,
				   p->back.depth_fail, p->back.pass, p->back.read_mask, p->back.write_mask];
	id<MTLDepthStencilState> s = depthStates[key];
	if (s != nil) return s;
	MTLDepthStencilDescriptor *d = [[MTLDepthStencilDescriptor alloc] init];
	if (p->depth_state_set && !p->depth_hidden) {
		d.depthCompareFunction = p->depth_compare;
		d.depthWriteEnabled = p->depth_write != 0;
	}
	if (p->stencil_state_set) {
		const struct hg_stencil_face *f[2] = { &p->front, &p->back };
		MTLStencilDescriptor *sd[2] = { [[MTLStencilDescriptor alloc] init], [[MTLStencilDescriptor alloc] init] };
		for (int i = 0; i < 2; i++) {
			sd[i].stencilCompareFunction = f[i]->compare;
			sd[i].stencilFailureOperation = f[i]->stencil_fail;
			sd[i].depthFailureOperation = f[i]->depth_fail;
			sd[i].depthStencilPassOperation = f[i]->pass;
			sd[i].readMask = f[i]->read_mask;
			sd[i].writeMask = f[i]->write_mask;
		}
		d.frontFaceStencil = sd[0];
		d.backFaceStencil = sd[1];
	}
	s = [dev newDepthStencilStateWithDescriptor:d];
	depthStates[key] = s;
	return s;
}

// --- a submission -----------------------------------------------------------------------------------------------------

@interface HGRun : NSObject {
@public
	HGClient *c;
	id<MTLCommandBuffer> cb;
	id<MTLRenderCommandEncoder> enc;
	NSString *encKey;
	id<MTLComputeCommandEncoder> cenc;   // the dispatches' encoder, open while dispatches follow one another
	NSMutableArray<id<MTLBuffer>> *scratch;   // the argument buffers' copies, as the host's words make them
	NSUInteger scratchUsed;
}
@end

// LENGTH bytes of the run's scratch memory (256-aligned, shared), *OFFSET into the buffer returned
static id<MTLBuffer> scratch_of(HGRun *r, NSUInteger length, NSUInteger *offset)
{
	const NSUInteger chunk = 4u << 20;
	id<MTLBuffer> last = r->scratch.lastObject;
	NSUInteger at = (r->scratchUsed + 255) & ~(NSUInteger)255;
	if (last == nil || at + length > last.length) {
		last = [dev newBufferWithLength:MAX(chunk, length) options:MTLResourceStorageModeShared];
		if (last == nil) return nil;
		if (r->scratch == nil) r->scratch = [NSMutableArray array];
		[r->scratch addObject:last];
		at = 0;
	}
	r->scratchUsed = at + length;
	*offset = at;
	return last;
}

// the argument buffers a function reads (hg_patch), copied with the host's addresses and ids where the guest had its own:
// BUFFERS[stage] the stage's buffer bindings, COUNTS[stage] how many; BIND binds a copy in place of the guest's, USE
// makes what the copy names resident
static void patch_sets(HGRun *r, const struct hg_patch *pt, uint32_t patches, const struct hg_binding *const buffers[3], const uint32_t counts[3],
		       void (^bind)(uint32_t stage, uint32_t set, id<MTLBuffer> copy, NSUInteger at),
		       void (^use)(uint32_t stage, id<MTLResource> resource))
{
	for (uint32_t i = 0; i < patches; i++) {
		// each (stage, set) once: its first patch copies it and applies every patch of it
		BOOL seen = NO;
		for (uint32_t j = 0; j < i && !seen; j++) seen = pt[j].stage == pt[i].stage && pt[j].set == pt[i].set;
		if (seen) continue;
		const uint32_t stage = pt[i].stage, set = pt[i].set;
		if (stage > 2 || set >= counts[stage] || buffers[stage][set].handle == 0) continue;
		const struct hg_binding *bound = &buffers[stage][set];
		HGMemory *m = r->c->memory[@(bound->handle)];
		if (m == nil || bound->offset > m->length) continue;
		uint64_t top = 0;
		for (uint32_t j = i; j < patches; j++)
			if (pt[j].stage == stage && pt[j].set == set && pt[j].at + 8 > top) top = pt[j].at + 8;
		// (the words past the last member too: plain data an argument buffer may carry after its resources)
		const uint64_t length = MIN(m->length - bound->offset, top + 4096);
		if (top > length) continue;
		NSUInteger at = 0;
		id<MTLBuffer> copy = scratch_of(r, (NSUInteger)length, &at);
		if (copy == nil) continue;
		uint8_t *to = (uint8_t *)copy.contents + at;
		memcpy(to, m->va + m->offset + bound->offset, length);
		for (uint32_t j = i; j < patches; j++) {
			if (pt[j].stage != stage || pt[j].set != set) continue;
			uint64_t word = 0;
			switch (pt[j].kind) {
			case HG_PATCH_BUFFER: {
				HGMemory *b = r->c->memory[@(pt[j].handle)];
				if (b == nil) break;
				word = b->buffer.gpuAddress + b->offset + pt[j].offset;
				use(stage, b->buffer);
				break;
			}
			case HG_PATCH_TEXTURE: {
				id<MTLTexture> t = r->c->textures[@(pt[j].handle)];
				if (t == nil) break;
				word = t.gpuResourceID._impl;
				use(stage, t);
				break;
			}
			case HG_PATCH_SAMPLER: {
				id<MTLSamplerState> s = r->c->samplers[@(pt[j].handle)];
				if (s != nil) word = s.gpuResourceID._impl;
				break;
			}
			default:
				break;
			}
			memcpy(to + pt[j].at, &word, 8);
		}
		bind(stage, set, copy, at);
		r->c->patched++;
	}
}

// a draw's: its vertex and fragment functions'
static void patch_argument_buffers(HGRun *r, id<MTLRenderCommandEncoder> e, const struct hg_draw *d, const struct hg_binding *all)
{
	const struct hg_patch *pt = (const struct hg_patch *)(all + d->vs_buffers + d->fs_buffers + d->vs_textures + d->fs_textures +
							     d->vs_samplers + d->fs_samplers);
	const struct hg_binding *const buffers[3] = {all, all + d->vs_buffers, NULL};
	const uint32_t counts[3] = {d->vs_buffers, d->fs_buffers, 0};
	patch_sets(r, pt, d->patches, buffers, counts,
		   ^(uint32_t stage, uint32_t set, id<MTLBuffer> copy, NSUInteger at) {
			   if (stage == 0) [e setVertexBuffer:copy offset:at atIndex:set];
			   else [e setFragmentBuffer:copy offset:at atIndex:set];
		   },
		   ^(uint32_t stage, id<MTLResource> resource) {
			   [e useResource:resource usage:MTLResourceUsageRead | MTLResourceUsageWrite
				   stages:stage == 0 ? MTLRenderStageVertex : MTLRenderStageFragment];
		   });
}
@implementation HGRun
- (void)endPass
{
	[enc endEncoding];
	enc = nil;
	encKey = nil;
	[cenc endEncoding];
	cenc = nil;
}
// the encoder a draw (or a clear, CLEAR_ONLY) of pass P goes into: the open one when it can go on there
- (id<MTLRenderCommandEncoder>)encoderFor:(const struct hg_pass *)p clearOnly:(BOOL)clearOnly
{
	NSString *key = pass_key(p);
	if (enc != nil && !clearOnly && pass_loads(p) && [key isEqualToString:encKey]) return enc;
	[self endPass];
	MTLRenderPassDescriptor *rp = pass_of(c, p);
	if (rp == nil) return nil;
	enc = [cb renderCommandEncoderWithDescriptor:rp];
	encKey = key;
	return enc;
}
@end

static void bind_buffers(HGRun *r, id<MTLRenderCommandEncoder> e, const struct hg_binding *b, uint32_t n, BOOL fragment)
{
	for (uint32_t i = 0; i < n; i++) {
		if (b[i].handle == 0) continue;
		HGMemory *m = r->c->memory[@(b[i].handle)];
		if (m == nil) {
			refuse(@"a buffer of memory that is not registered");
			continue;
		}
		if (fragment) [e setFragmentBuffer:m->buffer offset:m->offset + b[i].offset atIndex:i];
		else [e setVertexBuffer:m->buffer offset:m->offset + b[i].offset atIndex:i];
	}
}

// t as the type a function's argument wants, when that differs only between 2D and a 2D array (a view of slice 0, kept)
static id<MTLTexture> as_type(id<MTLTexture> t, MTLTextureType want)
{
	if (want == 0 || t.textureType == want) return t;
	const BOOL flat = t.textureType == MTLTextureType2D || t.textureType == MTLTextureType2DArray;
	if (!flat || (want != MTLTextureType2D && want != MTLTextureType2DArray)) return t;
	static char key2D, keyArray;
	void *key = want == MTLTextureType2D ? &key2D : &keyArray;
	id<MTLTexture> v = objc_getAssociatedObject(t, key);
	if (v == nil) {
		v = [t newTextureViewWithPixelFormat:t.pixelFormat textureType:want levels:NSMakeRange(0, t.mipmapLevelCount)
					      slices:NSMakeRange(0, 1)];
		if (v == nil) return t;
		objc_setAssociatedObject(t, key, v, OBJC_ASSOCIATION_RETAIN);
	}
	return v;
}

static void bind_textures(HGRun *r, id<MTLRenderCommandEncoder> e, const struct hg_binding *b, uint32_t n, BOOL fragment,
			  const uint8_t *types)
{
	for (uint32_t i = 0; i < n; i++) {
		if (b[i].handle == 0) continue;
		id<MTLTexture> t = r->c->textures[@(b[i].handle)];
		if (t == nil) {
			refuse(@"a texture binding the host does not have");
			continue;
		}
		if (i < 128) t = as_type(t, types[i]);
		if (fragment) [e setFragmentTexture:t atIndex:i];
		else [e setVertexTexture:t atIndex:i];
	}
}

static void bind_samplers(HGRun *r, id<MTLRenderCommandEncoder> e, const struct hg_binding *b, uint32_t n, BOOL fragment)
{
	for (uint32_t i = 0; i < n; i++) {
		if (b[i].handle == 0) continue;
		id<MTLSamplerState> s = r->c->samplers[@(b[i].handle)];
		if (s == nil) continue;
		if (fragment) [e setFragmentSamplerState:s atIndex:i];
		else [e setVertexSamplerState:s atIndex:i];
	}
}

// (HG_STATS: each 10 s, a count of what each process asked: draws by program and target, dispatches, blits)
static void stat_add(NSString *key, unsigned long long amount)
{
	static NSMutableDictionary<NSString *, NSMutableArray<NSNumber *> *> *stats;
	static CFAbsoluteTime since;
	if (stats == nil) {
		stats = [NSMutableDictionary dictionary];
		since = CFAbsoluteTimeGetCurrent();
	}
	NSMutableArray<NSNumber *> *s = stats[key];
	if (s == nil) stats[key] = s = [NSMutableArray arrayWithObjects:@0, @0, nil];
	s[0] = @(s[0].unsignedLongLongValue + 1);
	s[1] = @(s[1].unsignedLongLongValue + amount);
	if (CFAbsoluteTimeGetCurrent() - since >= 10) {
		for (NSString *k in [stats.allKeys sortedArrayUsingSelector:@selector(compare:)])
			printf("hm-hostgpu: stats %s: %llu times, %llu\n", k.UTF8String, stats[k][0].unsignedLongLongValue, stats[k][1].unsignedLongLongValue);
		fflush(stdout);
		[stats removeAllObjects];
		since = CFAbsoluteTimeGetCurrent();
	}
}

// HG_SKIP=draw,dispatch,fill,copy,blit,mipmaps: those records taken and not done (to find which of the host's work
// writes where it must not: a 2.6 GB guest's kernel structures were found overwritten only with this server running)
static BOOL skipping(const char *what)
{
	static const char *list;
	static BOOL read;
	if (!read) {
		read = YES;
		list = getenv("HG_SKIP");
		if (list != NULL) printf("hm-hostgpu: HG_SKIP=%s: those records are not done\n", list);
	}
	return list != NULL && strstr(list, what) != NULL;
}

static void do_draw(HGRun *r, const struct hg_draw *d)
{
	HGProgram *prog = r->c->programs[@(d->program)];
	if (prog == nil) {
		refuse(@"a draw of a program the host does not have");
		return;
	}
	id<MTLRenderCommandEncoder> e = [r encoderFor:&d->pass clearOnly:NO];
	if (e == nil) return;
	MTLRenderPassDescriptor *rp = pass_of(r->c, &d->pass);
	id<MTLRenderPipelineState> ps = pipeline_of(prog, rp, d->primitive);
	if (ps == nil || (id)ps == [NSNull null]) return;
	if (getenv("HG_STATS") != NULL) {
		NSMutableString *key = [NSMutableString stringWithFormat:@"%d %@ into", r->c->pid, prog->name];
		for (int i = 0; i < 8; i++) {
			const uint32_t tid = d->pass.color[i].texture;
			if (tid == 0) continue;
			id<MTLTexture> x = r->c->textures[@(tid)];
			NSNumber *parent = r->c->parentOf[@(tid)];
			[key appendFormat:@" c%d=%u(%lux%lu level %u%@)", i, tid, (unsigned long)x.width, (unsigned long)x.height, d->pass.color[i].level,
			                  parent ? [NSString stringWithFormat:@" of %@", parent] : @""];
		}
		if ([prog->name hasPrefix:@"vsCALayer"]) {
			// (and for a layer, what it samples: its contents -- g the guest's, w drawn by the host, EMPTY neither)
			const struct hg_binding *ft = (const struct hg_binding *)(d + 1) + d->vs_buffers + d->fs_buffers + d->vs_textures;
			for (uint32_t i = 0; i < d->fs_textures; i++) {
				if (ft[i].handle == 0) continue;
				id<MTLTexture> x = r->c->textures[@(ft[i].handle)];
				id<MTLTexture> b = x.parentTexture ? x.parentTexture : x;
				[key appendFormat:@" t%u=%u(%lux%lu %s)", i, ft[i].handle, (unsigned long)x.width, (unsigned long)x.height,
				                  x == nil ? "MISSING" : b.buffer ? "g" : [r->c->written containsObject:@(ft[i].handle)] ? "w" : "EMPTY"];
			}
		}
		stat_add(key, (unsigned long long)d->vertex_count * (d->instance_count ? d->instance_count : 1));
	}
	static unsigned traced, emptyTraced;
	BOOL samplesEmpty = NO;   // (HG_PEEK: a draw that samples a texture the host has neither from the guest nor drawn)
	if (getenv("HG_PEEK") != NULL && emptyTraced < 80) {
		const struct hg_binding *ft = (const struct hg_binding *)(d + 1) + d->vs_buffers + d->fs_buffers + d->vs_textures;
		for (uint32_t i = 0; i < d->fs_textures && !samplesEmpty; i++) {
			if (ft[i].handle == 0) continue;
			id<MTLTexture> x = r->c->textures[@(ft[i].handle)];
			samplesEmpty = x == nil || ((x.parentTexture ? x.parentTexture : x).buffer == nil && ![r->c->written containsObject:@(ft[i].handle)]);
		}
		if (samplesEmpty) emptyTraced++;
	}
	static unsigned pbrTraced;
	const BOOL pbr = [prog->name hasPrefix:@"vsRealityPbr"] && (++pbrTraced <= 6 || pbrTraced % 1000 == 0);
	static unsigned layerTraced;
	const BOOL layer = [prog->name hasPrefix:@"vsCALayer"] && (++layerTraced % 97) == 1;
	if (getenv("HG_PEEK") != NULL && (samplesEmpty || pbr || layer || ([prog->name hasPrefix:@"composite_"] && (++traced % 2000) == 1))) {
		// (HG_PEEK: the first draws, as the host takes them)
		const struct hg_attachment *a = &d->pass.color[0];
		id<MTLTexture> t = r->c->textures[@(a->texture)];
		printf("hm-hostgpu: draw %u pid %d %s: into %u (%lux%lu f%lu%s) load %u store %u clear %.2f,%.2f,%.2f,%.2f; prim %u, %u vertices"
		       " x%u, %u indexed; viewport %s %.0f,%.0f %.0fx%.0f\n",
		       traced, r->c->pid, prog->name.UTF8String, a->texture, (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.pixelFormat,
		       (t.parentTexture ? t.parentTexture : t).buffer ? " guest" : "", a->load, a->store, a->clear[0], a->clear[1], a->clear[2],
		       a->clear[3], d->primitive, d->vertex_count, d->instance_count, d->index_handle, d->has_viewport ? "set" : "none",
		       d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3]);
		// what its fragment function samples: g the guest's memory, w the host's own and drawn into, EMPTY neither
		const struct hg_binding *fb = (const struct hg_binding *)(d + 1) + d->vs_buffers + d->fs_buffers + d->vs_textures;
		NSMutableString *line = [NSMutableString string];
		for (uint32_t i = 0; i < d->fs_textures; i++) {
			if (fb[i].handle == 0) continue;
			id<MTLTexture> x = r->c->textures[@(fb[i].handle)];
			const BOOL g = x != nil && (x.parentTexture ? x.parentTexture : x).buffer != nil;
			[line appendFormat:@" t%u=%u(%lux%lu f%lu type %lu levels %lu usage %#lx %s)", i, fb[i].handle, (unsigned long)x.width, (unsigned long)x.height,
					   (unsigned long)x.pixelFormat, (unsigned long)x.textureType, (unsigned long)x.mipmapLevelCount, (unsigned long)x.usage,
					   x == nil ? "MISSING" : g ? "g" : [r->c->written containsObject:@(fb[i].handle)] ? "w" : "EMPTY"];
		}
		const struct hg_patch *pt = (const struct hg_patch *)(fb + d->fs_textures + d->vs_samplers + d->fs_samplers);
		for (uint32_t i = 0; i < d->patches; i++) {
			if (pt[i].kind != HG_PATCH_TEXTURE) continue;
			id<MTLTexture> x = r->c->textures[@(pt[i].handle)];
			const BOOL g = x != nil && (x.parentTexture ? x.parentTexture : x).buffer != nil;
			[line appendFormat:@" ab%u@%u=%u(%lux%lu f%lu %s)", pt[i].set, pt[i].at, pt[i].handle, (unsigned long)x.width,
					   (unsigned long)x.height, (unsigned long)x.pixelFormat,
					   x == nil ? "MISSING" : g ? "g" : [r->c->written containsObject:@(pt[i].handle)] ? "w" : "EMPTY"];
		}
		const struct hg_binding *vb = (const struct hg_binding *)(d + 1);
		for (uint32_t i = 0; i < d->vs_buffers + d->fs_buffers; i++) {
			if (vb[i].handle == 0) continue;
			HGMemory *mm = r->c->memory[@(vb[i].handle)];
			[line appendFormat:@" %s%u=mem%u+%llu(%s%llu)", i < d->vs_buffers ? "vb" : "fb", i < d->vs_buffers ? i : i - d->vs_buffers,
					   vb[i].handle, (unsigned long long)vb[i].offset, mm ? "" : "MISSING ", mm ? (unsigned long long)mm->length : 0ull];
			if (mm && pbr && i < d->vs_buffers && vb[i].offset + 64 <= mm->length) {
				const float *f = (const float *)(mm->va + mm->offset + vb[i].offset);
				[line appendString:@"["];
				for (int k = 0; k < 12; k++) [line appendFormat:@"%s%g", k ? " " : "", f[k]];
				[line appendString:@"]"];
			}
			if (mm && i >= d->vs_buffers && vb[i].offset + 64 <= mm->length) {
				const float *f = (const float *)(mm->va + mm->offset + vb[i].offset);
				[line appendString:@"["];
				for (int k = 0; k < 16; k++) [line appendFormat:@"%s%g", k ? " " : "", f[k]];
				[line appendString:@"]"];
			}
		}
		if (pbr && d->index_handle != 0) {
			HGMemory *im = r->c->memory[@(d->index_handle)];
			if (im && d->index_offset + 24 <= im->length) {
				[line appendFormat:@" idx(type %u off %llu)[", d->index_type, (unsigned long long)d->index_offset];
				const uint8_t *q = im->va + im->offset + d->index_offset;
				for (int k = 0; k < 12; k++)
					[line appendFormat:@"%s%u", k ? " " : "", d->index_type == 1 ? ((const uint32_t *)q)[k] : ((const uint16_t *)q)[k]];
				[line appendString:@"]"];
			}
		}
		[line appendFormat:@" | vs textures %u fs textures %u vs samplers %u fs samplers %u patches %u", d->vs_textures, d->fs_textures,
				   d->vs_samplers, d->fs_samplers, d->patches];
		printf("hm-hostgpu:   samples%s\n", line.UTF8String);
	}
	[e setRenderPipelineState:ps];
	// (HG_LOOSE=d,c,s: a test -- d no depth or stencil test, c no culling, s no scissor)
	static const char *loose;
	static BOOL looseRead;
	if (!looseRead) {
		loose = getenv("HG_LOOSE");
		looseRead = YES;
	}
	static id<MTLDepthStencilState> always;
	if (loose && strchr(loose, 'd')) {
		if (always == nil) always = [dev newDepthStencilStateWithDescriptor:[[MTLDepthStencilDescriptor alloc] init]];
		[e setDepthStencilState:always];
	} else {
		[e setDepthStencilState:depth_state_of(&d->pass)];
	}
	[e setStencilFrontReferenceValue:d->pass.front_reference backReferenceValue:d->pass.back_reference];
	[e setCullMode:loose && strchr(loose, 'c') ? MTLCullModeNone : d->pass.cull_mode];
	[e setFrontFacingWinding:d->pass.winding];
	[e setBlendColorRed:d->pass.blend_color[0] green:d->pass.blend_color[1] blue:d->pass.blend_color[2] alpha:d->pass.blend_color[3]];
	id<MTLTexture> t0 = rp.colorAttachments[0].texture ?: rp.depthAttachment.texture;
	const double w = (double)(t0.width >> d->pass.color[0].level), h = (double)(t0.height >> d->pass.color[0].level);
	MTLViewport vp = { 0, 0, w, h, 0, 1 };
	if (d->has_viewport) vp = (MTLViewport){ d->viewport[0], d->viewport[1], d->viewport[2], d->viewport[3], d->viewport[4], d->viewport[5] };
	[e setViewport:vp];
	MTLScissorRect sc = { 0, 0, (NSUInteger)w, (NSUInteger)h };
	if (d->has_scissor && !(loose && strchr(loose, 's'))) {
		sc = (MTLScissorRect){ d->scissor[0], d->scissor[1], d->scissor[2], d->scissor[3] };
		if (sc.x + sc.width > w) sc.width = sc.x < w ? (NSUInteger)w - sc.x : 0;
		if (sc.y + sc.height > h) sc.height = sc.y < h ? (NSUInteger)h - sc.y : 0;
	}
	if (sc.width == 0 || sc.height == 0) return;
	[e setScissorRect:sc];
	const struct hg_binding *b = (const struct hg_binding *)(d + 1);
	bind_buffers(r, e, b, d->vs_buffers, NO);
	b += d->vs_buffers;
	bind_buffers(r, e, b, d->fs_buffers, YES);
	b += d->fs_buffers;
	bind_textures(r, e, b, d->vs_textures, NO, prog->types[0]);
	b += d->vs_textures;
	bind_textures(r, e, b, d->fs_textures, YES, prog->types[1]);
	b += d->fs_textures;
	bind_samplers(r, e, b, d->vs_samplers, NO);
	b += d->vs_samplers;
	bind_samplers(r, e, b, d->fs_samplers, YES);
	if (d->patches != 0) patch_argument_buffers(r, e, d, (const struct hg_binding *)(d + 1));
	if (d->index_handle != 0) {
		HGMemory *m = r->c->memory[@(d->index_handle)];
		if (m == nil) {
			refuse(@"an index buffer of memory that is not registered");
			return;
		}
		[e drawIndexedPrimitives:d->primitive indexCount:d->vertex_count indexType:d->index_type indexBuffer:m->buffer
		       indexBufferOffset:m->offset + d->index_offset instanceCount:d->instance_count baseVertex:d->base_vertex
			    baseInstance:d->base_instance];
	} else {
		[e drawPrimitives:d->primitive vertexStart:d->vertex_start vertexCount:d->vertex_count
		    instanceCount:d->instance_count baseInstance:d->base_instance];
	}
	r->c->draws++;
}

static void make_kernel(HGClient *c, const struct hg_program *p)
{
	const struct hg_constant *k = (const struct hg_constant *)(p + 1);
	const uint8_t *code = (const uint8_t *)(k + p->vs_constants);
	id<MTLLibrary> l = library_of(code, p->vs_bytes);
	id<MTLFunction> f = l ? function_of(l, MTLFunctionTypeKernel, k, p->vs_constants) : nil;
	NSError *error = nil;
	id<MTLComputePipelineState> made = f ? [dev newComputePipelineStateWithFunction:f error:&error] : nil;
	if (made == nil) {
		refuse([NSString stringWithFormat:@"kernel %s: %@", p->name, error ? error.localizedDescription : @"no function"]);
		c->kernels[@(p->id)] = [NSNull null];
		return;
	}
	printf("hm-hostgpu: kernel %u %s made\n", p->id, p->name);
	c->kernels[@(p->id)] = made;
}

static void do_dispatch(HGRun *r, const struct hg_dispatch *d)
{
	id ps = r->c->kernels[@(d->kernel)];
	if (ps == nil || ps == [NSNull null]) {
		refuse(@"a dispatch of a kernel the host does not have");
		return;
	}
	id<MTLComputePipelineState> pipeline = ps;
	const NSUInteger threads = (NSUInteger)d->threads[0] * d->threads[1] * d->threads[2];
	if (threads == 0 || threads > pipeline.maxTotalThreadsPerThreadgroup) {
		refuse(@"a dispatch of more threads a group than the kernel takes");
		return;
	}
	if (r->enc != nil) [r endPass];
	if (r->cenc == nil) r->cenc = [r->cb computeCommandEncoder];
	id<MTLComputeCommandEncoder> e = r->cenc;
	[e setComputePipelineState:pipeline];
	const struct hg_binding *b = (const struct hg_binding *)(d + 1);
	for (uint32_t i = 0; i < d->buffers; i++) {
		if (b[i].handle == 0) continue;
		HGMemory *m = r->c->memory[@(b[i].handle)];
		if (m != nil) [e setBuffer:m->buffer offset:m->offset + b[i].offset atIndex:i];
	}
	b += d->buffers;
	for (uint32_t i = 0; i < d->textures; i++) {
		if (b[i].handle == 0) continue;
		id<MTLTexture> t = r->c->textures[@(b[i].handle)];
		if (t != nil) {
			[e setTexture:t atIndex:i];
			[r->c->written addObject:@(b[i].handle)];
			if (getenv("HG_STATS") != NULL)
				stat_add([NSString stringWithFormat:@"%d kernel %u texture %u %u(%lux%lu)", r->c->pid, d->kernel, i, b[i].handle,
				          (unsigned long)t.width, (unsigned long)t.height], 1);   // (a kernel may write it: as good as drawn into, for HG_PEEK)
		}
	}
	b += d->textures;
	for (uint32_t i = 0; i < d->samplers; i++) {
		if (b[i].handle == 0) continue;
		id<MTLSamplerState> s = r->c->samplers[@(b[i].handle)];
		if (s != nil) [e setSamplerState:s atIndex:i];
	}
	b += d->samplers;
	for (uint32_t i = 0; i < 8; i++)
		if (d->threadgroup[i] != 0) [e setThreadgroupMemoryLength:(d->threadgroup[i] + 15) & ~15u atIndex:i];
	if (d->patches != 0) {
		const struct hg_binding *const buffers[3] = {NULL, NULL, (const struct hg_binding *)(d + 1)};
		const uint32_t counts[3] = {0, 0, d->buffers};
		patch_sets(r, (const struct hg_patch *)b, d->patches, buffers, counts,
			   ^(uint32_t stage, uint32_t set, id<MTLBuffer> copy, NSUInteger at) {
				   (void)stage;
				   [e setBuffer:copy offset:at atIndex:set];
			   },
			   ^(uint32_t stage, id<MTLResource> resource) {
				   (void)stage;
				   [e useResource:resource usage:MTLResourceUsageRead | MTLResourceUsageWrite];
			   });
	}
	const MTLSize perGroup = MTLSizeMake(d->threads[0], d->threads[1], d->threads[2]);
	if (d->indirect_handle != 0) {
		HGMemory *m = r->c->memory[@(d->indirect_handle)];
		if (m == nil || d->indirect_offset + 12 > m->length) {
			refuse(@"an indirect dispatch's counts outside its memory");
			return;
		}
		[e dispatchThreadgroupsWithIndirectBuffer:m->buffer indirectBufferOffset:m->offset + d->indirect_offset threadsPerThreadgroup:perGroup];
	} else {
		if (d->groups[0] == 0 || d->groups[1] == 0 || d->groups[2] == 0) return;
		[e dispatchThreadgroups:MTLSizeMake(d->groups[0], d->groups[1], d->groups[2]) threadsPerThreadgroup:perGroup];
	}
	r->c->dispatches++;
}

static int do_submit(struct hostgpu_mailbox *m)
{
	HGClient *c = client_of(m);
	uint64_t length = 0;
	int error = 0;
	uint8_t *va = map_runs(m, &length, &error);
	if (va == NULL) return error;
	const uint8_t *at = va + m->offset, *end = at + m->length;
	HGRun *r = [[HGRun alloc] init];
	r->c = c;
	r->cb = [queue commandBuffer];
	unsigned records = 0;
	while (at + sizeof(struct hg_cmd) <= end) {
		const struct hg_cmd *h = (const struct hg_cmd *)at;
		if (h->bytes < sizeof(*h) || h->bytes % 8 || at + h->bytes > end) {
			refuse(@"a record of a wrong size: the rest of the stream left");
			error = EINVAL;
			break;
		}
		switch (h->op) {
		case HG_TEXTURE: make_texture(c, (const struct hg_texture *)h); break;
		case HG_TEXTURE_FREE:
			[c->textures removeObjectForKey:@(((const struct hg_free *)h)->id)];
			[c->parentOf removeObjectForKey:@(((const struct hg_free *)h)->id)];
			break;
		case HG_TEXTURE_VIEW: make_texture_view(c, (const struct hg_texture_view *)h); break;
		case HG_PROGRAM: make_program(c, (const struct hg_program *)h); break;
		case HG_PROGRAM_FREE: [c->programs removeObjectForKey:@(((const struct hg_free *)h)->id)]; break;
		case HG_SAMPLER: make_sampler(c, (const struct hg_sampler *)h); break;
		case HG_CLEAR:
			[r encoderFor:&((const struct hg_clear *)h)->pass clearOnly:YES];
			c->clears++;
			break;
		case HG_DRAW: if (!skipping("draw")) do_draw(r, (const struct hg_draw *)h); break;
		case HG_KERNEL: make_kernel(c, (const struct hg_program *)h); break;
		case HG_KERNEL_FREE: [c->kernels removeObjectForKey:@(((const struct hg_free *)h)->id)]; break;
		case HG_DISPATCH: if (!skipping("dispatch")) do_dispatch(r, (const struct hg_dispatch *)h); break;
		case HG_FILL: {
			if (skipping("fill")) break;
			const struct hg_fill *f = (const struct hg_fill *)h;
			HGMemory *m = c->memory[@(f->handle)];
			if (m == nil || f->offset > m->length || f->length > m->length - f->offset) {
				refuse(@"a fill of memory that is not registered or past its end");
				break;
			}
			[r endPass];
			id<MTLBlitCommandEncoder> b = [r->cb blitCommandEncoder];
			[b fillBuffer:m->buffer range:NSMakeRange(m->offset + f->offset, f->length) value:(uint8_t)f->value];
			[b endEncoding];
			break;
		}
		case HG_MIPMAPS: {
			if (skipping("mipmaps")) break;
			id<MTLTexture> t = c->textures[@(((const struct hg_free *)h)->id)];
			if (t == nil) {
				refuse(@"mipmaps of a texture the host does not have");
				break;
			}
			if (t.mipmapLevelCount < 2) break;
			[r endPass];
			id<MTLBlitCommandEncoder> b = [r->cb blitCommandEncoder];
			[b generateMipmapsForTexture:t];
			[b endEncoding];
			break;
		}
		case HG_UPLOAD: {
			// (staged in the run's scratch memory and copied in order with the rest: the texture is the GPU's own)
			const struct hg_upload *u = (const struct hg_upload *)h;
			id<MTLTexture> t = c->textures[@(u->id)];
			if (t == nil || u->length > h->bytes - sizeof(*u) || u->w == 0 || u->height == 0 || u->d == 0) {
				refuse(@"an upload into a texture the host does not have");
				break;
			}
			if (getenv("HG_PEEK") != NULL)
				printf("hm-hostgpu: upload pid %d texture %u (%lux%lu f%lu type %lu levels %lu) level %u at %u,%u,%u size %ux%ux%u, %llu bytes\n", c->pid, u->id,
				       (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.pixelFormat, (unsigned long)t.textureType,
				       (unsigned long)t.mipmapLevelCount, u->level, u->x, u->y, u->z, u->w, u->height, u->d, (unsigned long long)u->length);
			const BOOL threeD = t.textureType == MTLTextureType3D;
			if (u->level >= t.mipmapLevelCount || (!threeD && u->z + u->d > t.arrayLength * (t.textureType == MTLTextureTypeCube ||
			    t.textureType == MTLTextureTypeCubeArray ? 6 : 1))) {
				refuse(@"an upload past the texture's levels or layers");
				break;
			}
			NSUInteger at = 0;
			id<MTLBuffer> staged = scratch_of(r, (NSUInteger)u->length, &at);
			if (staged == nil) break;
			memcpy((uint8_t *)staged.contents + at, u + 1, u->length);
			[r endPass];
			id<MTLBlitCommandEncoder> b = [r->cb blitCommandEncoder];
			if (threeD) {
				[b copyFromBuffer:staged sourceOffset:at sourceBytesPerRow:u->bytes_per_row sourceBytesPerImage:u->bytes_per_image
				       sourceSize:MTLSizeMake(u->w, u->height, u->d) toTexture:t destinationSlice:0 destinationLevel:u->level
				destinationOrigin:MTLOriginMake(u->x, u->y, u->z)];
			} else {
				for (uint32_t i = 0; i < u->d; i++) {
					[b copyFromBuffer:staged sourceOffset:at + i * u->bytes_per_image sourceBytesPerRow:u->bytes_per_row
					sourceBytesPerImage:0 sourceSize:MTLSizeMake(u->w, u->height, 1) toTexture:t destinationSlice:u->z + i
					 destinationLevel:u->level destinationOrigin:MTLOriginMake(u->x, u->y, 0)];
				}
			}
			[b endEncoding];
			[c->written addObject:@(u->id)];
			c->uploads++;
			break;
		}
		case HG_COPY: {
			if (skipping("copy")) break;
			const struct hg_copy *cp = (const struct hg_copy *)h;
			HGMemory *from = c->memory[@(cp->from)], *to = c->memory[@(cp->to)];
			if (from == nil || to == nil) {
				refuse(@"a copy of memory that is not registered");
				break;
			}
			if (cp->from_offset > from->length || cp->length > from->length - cp->from_offset || cp->to_offset > to->length ||
			    cp->length > to->length - cp->to_offset || cp->length == 0) {
				refuse(@"a copy past a buffer's end");
				break;
			}
			[r endPass];
			id<MTLBlitCommandEncoder> b = [r->cb blitCommandEncoder];
			[b copyFromBuffer:from->buffer sourceOffset:from->offset + cp->from_offset toBuffer:to->buffer
			destinationOffset:to->offset + cp->to_offset size:cp->length];
			[b endEncoding];
			break;
		}
		case HG_BLIT: {
			if (skipping("blit")) break;
			const struct hg_blit *bl = (const struct hg_blit *)h;
			id<MTLTexture> from = c->textures[@(bl->from)], to = c->textures[@(bl->to)];
			if (from == nil || to == nil) {
				refuse(@"a blit of a texture the host does not have");
				break;
			}
			// (Metal asserts on a region outside either texture, or two formats: refused here, as the guest's core would)
			const NSUInteger fw = MAX(1ul, from.width >> bl->from_level), fh = MAX(1ul, from.height >> bl->from_level);
			const NSUInteger tw = MAX(1ul, to.width >> bl->to_level), th = MAX(1ul, to.height >> bl->to_level);
			if (bl->from_level >= from.mipmapLevelCount || bl->to_level >= to.mipmapLevelCount || bl->sx + bl->width > fw ||
			    bl->sy + bl->height > fh || bl->dx + bl->width > tw || bl->dy + bl->height > th || bl->width == 0 || bl->height == 0 ||
			    from.sampleCount != to.sampleCount || from.pixelFormat != to.pixelFormat) {
				refuse([NSString stringWithFormat:@"a blit Metal does not take (formats %lu to %lu)", (unsigned long)from.pixelFormat,
								  (unsigned long)to.pixelFormat]);
				break;
			}
			[c->written addObject:@(bl->to)];
			if (getenv("HG_STATS") != NULL)
				stat_add([NSString stringWithFormat:@"%d blit %u(%lux%lu) to %u(%lux%lu)", c->pid, bl->from, (unsigned long)from.width,
				          (unsigned long)from.height, bl->to, (unsigned long)to.width, (unsigned long)to.height], (unsigned long long)bl->width * bl->height);
			[r endPass];
			id<MTLBlitCommandEncoder> b = [r->cb blitCommandEncoder];
			[b copyFromTexture:from sourceSlice:bl->from_slice sourceLevel:bl->from_level sourceOrigin:MTLOriginMake(bl->sx, bl->sy, 0)
				sourceSize:MTLSizeMake(bl->width, bl->height, 1) toTexture:to destinationSlice:bl->to_slice
			  destinationLevel:bl->to_level destinationOrigin:MTLOriginMake(bl->dx, bl->dy, 0)];
			[b endEncoding];
			break;
		}
		default:
			refuse([NSString stringWithFormat:@"a record of op %u", h->op]);
			break;
		}
		records++;
		at += h->bytes;
	}
	[r endPass];
	[r->cb commit];
	[r->cb waitUntilCompleted];
	m->gpu_ns = (uint64_t)((r->cb.GPUEndTime - r->cb.GPUStartTime) * 1e9);
	if (r->cb.error != nil) {
		refuse([NSString stringWithFormat:@"a command buffer failed: %@", r->cb.error.localizedDescription]);
		error = EIO;
	}
	munmap(va, length);
	c->submits++;
	m->answer[0] = records;
	return error;
}

static int do_register(struct hostgpu_mailbox *m)
{
	HGClient *c = client_of(m);
	uint64_t mapped = 0;
	int error = 0;
	uint8_t *va = map_runs(m, &mapped, &error);
	if (va == NULL) return error;
	HGMemory *mem = [[HGMemory alloc] init];
	mem->va = va;
	mem->mapped = mapped;
	mem->offset = m->offset;
	mem->length = m->length;
	mem->runs = [NSData dataWithBytes:(const struct hostgpu_run *)(m + 1) length:m->runs * sizeof(struct hostgpu_run)];
	// (the mapping goes when the buffer does, not when the guest gives the memory back: a texture of it, or a command
	// buffer still on the GPU, can hold it longer, and pages unmapped under them crash the host or fault the GPU)
	// (HG_RUNS=FILE: every registration's runs, and every unregistration and client gone, to find whose pages a corrupted
	// guest address was; and how many mappings outlive their unregistration, the GPU still able to reach pages the guest reuses)
	int *given = calloc(1, sizeof(int));
	mem->given = given;
	runs_log("R pid %d client %u handle %u", c->pid, m->client, m->handle, (const struct hostgpu_run *)(m + 1), m->runs);
	mem->buffer = [dev newBufferWithBytesNoCopy:va length:mapped options:MTLResourceStorageModeShared
	                                deallocator:^(void *pointer, NSUInteger length) {
		if (*given) __atomic_fetch_sub(&outliving, 1, __ATOMIC_RELAXED);
		free(given);
		munmap(pointer, length);
	}];
	if (mem->buffer == nil) return ENOMEM;
	mem->bufferUnmaps = YES;
	c->memory[@(m->handle)] = mem;
	return 0;
}

// --- the clear of the first test ----------------------------------------------------------------------------------------

static int do_clear(struct hostgpu_mailbox *m)
{
	if (m->format != 'BGRA') return ENOTSUP;
	uint64_t length = 0;
	int error = 0;
	uint8_t *va = map_runs(m, &length, &error);
	if (va == NULL) return error;
	if (m->offset + (uint64_t)m->row_bytes * m->height > length) {
		munmap(va, length);
		return EINVAL;
	}
	@autoreleasepool {
		id<MTLBuffer> buffer = [dev newBufferWithBytesNoCopy:va length:length options:MTLResourceStorageModeShared deallocator:nil];
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
											     width:m->width height:m->height mipmapped:NO];
		td.storageMode = MTLStorageModeShared;
		td.usage = MTLTextureUsageRenderTarget;
		id<MTLTexture> image = [buffer newTextureWithDescriptor:td offset:m->offset bytesPerRow:m->row_bytes];
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = image;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		pass.colorAttachments[0].clearColor = MTLClearColorMake(m->color[0], m->color[1], m->color[2], m->color[3]);
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		[[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		m->gpu_ns = (uint64_t)(([cb GPUEndTime] - [cb GPUStartTime]) * 1e9);
		error = [cb error] != nil ? EIO : 0;
	}
	munmap(va, length);
	return error;
}

// --- the mailbox ---------------------------------------------------------------------------------------------------------

static struct hostgpu_mailbox *find_mailbox(void)
{
	for (uint64_t off = 0; off + sizeof(struct hostgpu_mailbox) <= ramSize; off += 0x4000) {
		struct hostgpu_mailbox *m = (struct hostgpu_mailbox *)(ram + off);
		if (memcmp(m->magic, HAKIOS_HOSTGPU_MAGIC, 16) == 0 && m->self == off + kRamBase &&
		    m->version == HAKIOS_HOSTGPU_VERSION) {
			return m;
		}
	}
	return NULL;
}

static volatile sig_atomic_t dumpNow;   // SIGUSR1: the next summary dumps the textures (HG_DUMP)
static void on_usr1(int sig) { (void)sig; dumpNow = 1; }

static float half_to_float(uint16_t h)
{
	__fp16 v;
	memcpy(&v, &h, 2);
	return (float)v;
}

// (HG_DUMP, SIGUSR1) a texture as DIR/PID-ID.ppm and its alpha as DIR/PID-ID-a.pgm: BGRA8 or RGBA16Float, level 0 slice 0,
// copied out through a shared buffer (the host's own are private)
static void dump_texture(HGClient *c, NSNumber *t, id<MTLTexture> x, const char *dir)
{
	const MTLPixelFormat f = x.pixelFormat;
	const BOOL half = f == MTLPixelFormatRGBA16Float, bgra = f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB;
	const BOOL rgba = f == MTLPixelFormatRGBA8Unorm || f == MTLPixelFormatRGBA8Unorm_sRGB;
	if ((!half && !bgra && !rgba) || x.sampleCount != 1 || (x.textureType != MTLTextureType2D && x.textureType != MTLTextureType2DArray)) return;
	const size_t w = x.width, h = x.height, bpp = half ? 8 : 4, row = w * bpp;
	id<MTLBuffer> out = [dev newBufferWithLength:row * h options:MTLResourceStorageModeShared];
	id<MTLCommandBuffer> cb = [queue commandBuffer];
	id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
	[b copyFromTexture:x sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
		  toBuffer:out destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * h];
	[b endEncoding];
	[cb commit];
	[cb waitUntilCompleted];
	char path[1024];
	snprintf(path, sizeof(path), "%s/%d-%u.ppm", dir, c->pid, t.unsignedIntValue);
	FILE *f3 = fopen(path, "wb");
	snprintf(path, sizeof(path), "%s/%d-%u-a.pgm", dir, c->pid, t.unsignedIntValue);
	FILE *f1 = fopen(path, "wb");
	if (f3 == NULL || f1 == NULL) {
		if (f3) fclose(f3);
		if (f1) fclose(f1);
		return;
	}
	fprintf(f3, "P6\n%zu %zu\n255\n", w, h);
	fprintf(f1, "P5\n%zu %zu\n255\n", w, h);
	const uint8_t *p = out.contents;
	uint8_t *rgb = malloc(w * 3), *a = malloc(w);
	for (size_t y = 0; y < h; y++) {
		for (size_t i = 0; i < w; i++) {
			if (half) {
				const uint16_t *q = (const uint16_t *)(p + y * row) + i * 4;
				for (int k = 0; k < 4; k++) {
					float v = half_to_float(q[k]);
					v = v < 0 ? 0 : v > 1 ? 1 : v;
					if (k < 3) rgb[i * 3 + k] = (uint8_t)(v * 255 + 0.5f);
					else a[i] = (uint8_t)(v * 255 + 0.5f);
				}
			} else {
				const uint8_t *q = p + y * row + i * 4;
				rgb[i * 3] = q[rgba ? 0 : 2];
				rgb[i * 3 + 1] = q[1];
				rgb[i * 3 + 2] = q[rgba ? 2 : 0];
				a[i] = q[3];
			}
		}
		fwrite(rgb, 1, w * 3, f3);
		fwrite(a, 1, w, f1);
	}
	free(rgb);
	free(a);
	fclose(f3);
	fclose(f1);
}

// UNREGISTER: the guest takes its memory back (its pages go to whatever the kernel gives them next), so nothing of the
// host's may write there after the answer: the textures made over it, and their views, go with it -- drawn into later,
// they would write into the kernel's pages (a 2.6 GB guest's scheduler lists, run mac124: a pset lock held 2.5 s)
static void do_unregister(const struct hostgpu_mailbox *m)
{
	HGClient *c = client_of(m);
	HGMemory *mem = c->memory[@(m->handle)];
	if (mem == nil) return;
	NSMutableArray<NSNumber *> *gone = [NSMutableArray array];
	for (NSNumber *t in c->textures) {
		id<MTLTexture> x = c->textures[t];
		id<MTLTexture> base = x;
		while (base.parentTexture != nil) base = base.parentTexture;
		if (base.buffer == mem->buffer) [gone addObject:t];
	}
	[c->textures removeObjectsForKeys:gone];
	*mem->given = 1;
	int now = __atomic_add_fetch(&outliving, 1, __ATOMIC_RELAXED);
	runs_log("U pid %d client %u handle %u", c->pid, m->client, m->handle, NULL, 0);
	[c->memory removeObjectForKey:@(m->handle)];
	mem = nil;
	static unsigned peak;
	if (now > 0 && (unsigned)now > peak + 9) {
		peak = (unsigned)now;
		printf("hm-hostgpu: %d mappings outlive the guest giving them back (something still holds their buffers)\n", now);
	}
	static unsigned said, dropped;
	dropped += (unsigned)gone.count;
	if (gone.count != 0 && said++ < 20)
		printf("hm-hostgpu: memory %u of pid %d given back with %lu textures over it, dropped (%u so)\n", m->handle, c->pid,
		       (unsigned long)gone.count, dropped);
}

static void say_clients(void)
{
	printf("hm-hostgpu: %d mappings outlive the guest giving them back\n", __atomic_load_n(&outliving, __ATOMIC_RELAXED));
	for (NSNumber *k in clients) {
		HGClient *c = clients[k];
		printf("hm-hostgpu: client %u (pid %d): %lu memory, %lu textures, %lu programs; %u submits, %u draws, %u clears, %u argument buffers, %u uploads, %u dispatches\n",
		       k.unsignedIntValue, c->pid, (unsigned long)c->memory.count, (unsigned long)c->textures.count,
		       (unsigned long)c->programs.count, c->submits, c->draws, c->clears, c->patched, c->uploads, c->dispatches);
		{
			// the host's own textures (no guest memory under them: Metal's memory, not the guest's), by size: what grows
			NSCountedSet *sizes = [NSCountedSet set];
			unsigned long long own = 0;
			for (NSNumber *t in c->textures) {
				id<MTLTexture> x = c->textures[t];
				if (x.parentTexture != nil || x.buffer != nil) continue;
				own += x.allocatedSize;
				if (x.allocatedSize >= (1u << 20))
					[sizes addObject:[NSString stringWithFormat:@"%lux%lu f%lu l%lu", (unsigned long)x.width,
						(unsigned long)x.height, (unsigned long)x.pixelFormat, (unsigned long)x.mipmapLevelCount]];
			}
			NSMutableString *line = [NSMutableString string];
			for (NSString *s in sizes) [line appendFormat:@" %@ x%lu;", s, (unsigned long)[sizes countForObject:s]];
			if (own >= (16u << 20)) printf("hm-hostgpu: client %u: %llu MB of the host's own textures:%s\n", k.unsignedIntValue, own >> 20, line.UTF8String);
		}
		if (getenv("HG_PEEK") == NULL && getenv("HG_DUMP") == NULL) continue;
		// (HG_PEEK: how much of each texture over the guest's memory is not zero, sampled -- whether drawing reaches it)
		for (NSNumber *t in c->textures) {
			id<MTLTexture> x = c->textures[t];
			id<MTLTexture> base = x.parentTexture ? x.parentTexture : x;
			if (base.buffer == nil && x.width >= 256 && getenv("HG_PEEK_ALL") != NULL)
				printf("hm-hostgpu:   texture %u %lux%lux%lu type %lu format %lu: the host's own\n", t.unsignedIntValue,
				       (unsigned long)x.width, (unsigned long)x.height, (unsigned long)x.arrayLength, (unsigned long)x.textureType,
				       (unsigned long)x.pixelFormat);
			if (getenv("HG_DUMP") != NULL && dumpNow && (base.buffer == nil || x.width >= 256)) dump_texture(c, t, x, getenv("HG_DUMP"));
			if (base.buffer == nil || x.width < 256 || x.height < 256) continue;
			const uint8_t *p = (const uint8_t *)base.buffer.contents + base.bufferOffset;
			size_t n = base.bufferBytesPerRow * x.height, lit = 0, seen = 0;
			if (base.bufferOffset >= base.buffer.length) continue;
			BOOL mapped = NO;   // (memory the guest gave back is unmapped, while a texture of it can live on)
			for (NSNumber *h in c->memory) mapped |= c->memory[h]->buffer == base.buffer;
			if (!mapped) continue;
			if (n > base.buffer.length - base.bufferOffset) n = base.buffer.length - base.bufferOffset;   // (a texture can say more rows than its memory has: a crash at the end of the mapping)
			for (size_t i = 0; i < n; i += 997, seen++) lit += p[i] != 0;
			// (where in the guest's RAM it starts: the memory whose mapping it is, its runs walked to its offset)
			uint64_t phys = 0;
			for (NSNumber *h in c->memory) {
				HGMemory *mm = c->memory[h];
				if (mm->buffer != base.buffer) continue;
				const struct hostgpu_run *run = mm->runs.bytes;
				uint64_t at = base.bufferOffset;
				for (NSUInteger i = 0; i < mm->runs.length / sizeof(*run); i++) {
					if (at < run[i].length) {
						phys = run[i].phys + at;
						break;
					}
					at -= run[i].length;
				}
			}
			printf("hm-hostgpu:   texture %u %lux%lu format %lu at guest %#llx: %zu of %zu samples not zero\n", t.unsignedIntValue,
			       (unsigned long)x.width, (unsigned long)x.height, (unsigned long)x.pixelFormat, (unsigned long long)phys, lit, seen);
			const char *dir = getenv("HG_DUMP");
			if (dir != NULL && dumpNow && NO) {
				// (HG_DUMP=DIR: on SIGUSR1, each such texture's pixels as DIR/PID-ID.ppm, alpha left out)
				char path[1024];
				snprintf(path, sizeof(path), "%s/%d-%u.ppm", dir, c->pid, t.unsignedIntValue);
				FILE *f = fopen(path, "wb");
				if (f != NULL) {
					const size_t w = x.width, h = x.height;
					fprintf(f, "P6\n%zu %zu\n255\n", w, h);
					uint8_t *row = malloc(w * 3);
					for (size_t yy = 0; yy < h; yy++) {
						const uint8_t *q = p + yy * base.bufferBytesPerRow;
						for (size_t xx = 0; xx < w; xx++) {
							row[xx * 3] = q[xx * 4 + 2];
							row[xx * 3 + 1] = q[xx * 4 + 1];
							row[xx * 3 + 2] = q[xx * 4];
						}
						fwrite(row, 1, w * 3, f);
					}
					free(row);
					fclose(f);
				}
			}
		}
	}
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc != 2) {
		fprintf(stderr, "usage: %s RAMFILE\n", argv[0]);
		return 2;
	}
	struct stat st;
	ramFd = open(argv[1], O_RDWR);
	if (ramFd < 0 || fstat(ramFd, &st) != 0) {
		perror(argv[1]);
		return 1;
	}
	ramSize = (uint64_t)st.st_size;
	ram = mmap(NULL, ramSize, PROT_READ | PROT_WRITE, MAP_SHARED, ramFd, 0);
	if (ram == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	// HG_MLOCK=1: the guest's RAM wired here, none of it paged out by the Mac. A guest processor that touches a page the
	// Mac has written out waits for the disk -- holding, perhaps, a spinlock the guest's other processors then spin on
	if (getenv("HG_MLOCK") != NULL) {
		struct timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		int r = mlock(ram, ramSize);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		printf("hm-hostgpu: the guest's %llu MB of RAM %s in %.1f s%s%s\n", (unsigned long long)(ramSize >> 20),
		       r == 0 ? "wired" : "NOT wired", (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9,
		       r == 0 ? "" : ": ", r == 0 ? "" : strerror(errno));
		fflush(stdout);
	}
	signal(SIGUSR1, on_usr1);
	dev = MTLCreateSystemDefaultDevice();
	queue = [dev newCommandQueue];
	refusals = [NSMutableDictionary dictionary];
	clients = [NSMutableDictionary dictionary];
	depthStates = [NSMutableDictionary dictionary];
	cacheDir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"hm-hostgpu-cache"];
	[[NSFileManager defaultManager] createDirectoryAtPath:cacheDir withIntermediateDirectories:YES attributes:nil error:nil];
	printf("hm-hostgpu: %s, the guest's RAM %llu MB; libraries cached in %s; looking for the mailbox\n", [[dev name] UTF8String],
	       (unsigned long long)(ramSize >> 20), [cacheDir UTF8String]);

	struct hostgpu_mailbox *m = NULL;
	double lastLook = 0, lastSaid = now_ms();
	uint32_t served = 0;
	for (;;) {
		@autoreleasepool {
			if (m == NULL || memcmp(m->magic, HAKIOS_HOSTGPU_MAGIC, 16) != 0) {
				if (now_ms() - lastLook < 1000) {
					usleep(100000);
					continue;
				}
				lastLook = now_ms();
				struct hostgpu_mailbox *found = find_mailbox();
				if (found != m && found != NULL) {
					printf("hm-hostgpu: the mailbox at guest %#llx (request %u, done %u)\n",
					       (unsigned long long)found->self, found->request, found->done);
					found->done = found->request;   // whatever was asked before this process came is not done
					[clients removeAllObjects];
				}
				m = found;
				continue;
			}
			if (now_ms() - lastSaid > 10000 || dumpNow) {
				lastSaid = now_ms();
				say_clients();
				dumpNow = 0;
			}
			const uint32_t request = __atomic_load_n(&m->request, __ATOMIC_ACQUIRE);
			if (request == m->done) {
				m->host_seen++;
				usleep(200);
				continue;
			}
			__atomic_store_n(&m->taken, request, __ATOMIC_RELEASE);   // (the guest's patience then covers our work)
			const double t0 = now_ms();
			int status = 0;
			switch (m->op) {
			case HAKIOS_HOSTGPU_OP_CLEAR: status = do_clear(m); break;
			case HAKIOS_HOSTGPU_OP_REGISTER: status = do_register(m); break;
			case HAKIOS_HOSTGPU_OP_UNREGISTER: do_unregister(m); break;
			case HAKIOS_HOSTGPU_OP_SUBMIT: status = do_submit(m); break;
			case HAKIOS_HOSTGPU_OP_CLIENT_GONE: {
				runs_log("G pid %d client %u handle %u", 0, m->client, 0, NULL, 0);
				HGClient *gone = clients[@(m->client)];
				for (HGMemory *x in gone != nil ? [gone->memory allValues] : @[]) {
					*x->given = 1;
					__atomic_add_fetch(&outliving, 1, __ATOMIC_RELAXED);
				}
				[clients removeObjectForKey:@(m->client)];
				break;
			}
			case HAKIOS_HOSTGPU_OP_NONE: status = ECANCELED; break;
			default: status = ENOTSUP; break;
			}
			m->status = status;
			served++;
			if (served <= 20 || status != 0 || served % 500 == 0) {
				printf("hm-hostgpu: request %u (op %u, client %u pid %d): %s in %.2f ms, %.3f ms of the GPU's\n", request,
				       m->op, m->client, m->pid, status ? strerror(status) : "done", now_ms() - t0, m->gpu_ns / 1e6);
			}
			__atomic_store_n(&m->done, request, __ATOMIC_RELEASE);
		}
	}
}
