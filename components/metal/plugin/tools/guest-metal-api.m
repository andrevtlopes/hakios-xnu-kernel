// A visionOS program for the HakiOS guest that uses Metal only through its public API: the device comes from
// MTLCreateSystemDefaultDevice(), which loads /System/Library/Extensions/HakiosMetal.bundle because the kernel's
// accelerator service names it (boot-arg metal=1; metal_all=1 shows it to a process other than the window server).
// A blit copies and fills shared buffers on the GPU, and the CPU checks every byte. Then shaders, and a triangle drawn
// into an IOSurface: the surface's own pages, which the host's GPU reads and writes in place.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>

// What Metal's discovery depends on, said before asking it: the accelerator's two properties, and the bundle as NSBundle loads it
static void sayDiscovery(void) {
    const char* names[] = {"IOAcceleratorES", "IOAccelerator"};
    for (unsigned i = 0; i < 2; i++) {
        const char* name = names[i];
        io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
        CFTypeRef plugin = s ? IORegistryEntryCreateCFProperty(s, CFSTR("MetalPluginName"), kCFAllocatorDefault, 0) : NULL;
        CFTypeRef cls = s ? IORegistryEntryCreateCFProperty(s, CFSTR("MetalPluginClassName"), kCFAllocatorDefault, 0) : NULL;
        io_name_t entry = "";
        if (s) IORegistryEntryGetName(s, entry);
        printf("metal-api service %s: %s, name \"%s\", MetalPluginName %s, MetalPluginClassName %s\n", name, s ? "found" : "none",
               entry, plugin ? [[(__bridge id)plugin description] UTF8String] : "-", cls ? [[(__bridge id)cls description] UTF8String] : "-");
    }
    NSBundle* bundle = [NSBundle bundleWithPath:@"/System/Library/Extensions/HakiosMetal.bundle"];
    NSError* error = nil;
    BOOL loaded = [bundle loadAndReturnError:&error];
    printf("metal-api bundle %s, loaded %d, principal class %s, error %s\n", bundle ? "found" : "missing", loaded,
           bundle.principalClass ? class_getName(bundle.principalClass) : "-", error ? error.description.UTF8String : "-");
    NSArray* all = MTLCopyAllDevices();
    printf("metal-api MTLCopyAllDevices: %lu\n", (unsigned long)all.count);
}

static int failed(const char* what, NSError* error) {
    fprintf(stderr, "Metal guest: %s: %s\n", what, error ? error.description.UTF8String : "(no error)");
    return 1;
}

static int waited(id<MTLCommandBuffer> cb, const char* what) {
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status == MTLCommandBufferStatusCompleted ? 0 : failed(what, cb.error);
}

// The library LIBRARY (tools/guest-metal-api.metal, built by Xcode's Metal compiler) through the plug-in's compiler:
// a compute kernel, then a triangle with a colour at each corner into a 256 x 256 texture, which goes out on the
// console as hex rows ("metal-api image" lines) for a picture to be made of it
static int shaders(id<MTLDevice> device, id<MTLCommandQueue> queue, const char* path) {
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    if (library == nil) return failed("newLibraryWithURL", error);
    id<MTLComputePipelineState> fill = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fill"] error:&error];
    if (fill == nil) return failed("compute pipeline", error);
    const NSUInteger count = 4096;
    id<MTLBuffer> out = [device newBufferWithLength:count * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
    [compute setComputePipelineState:fill];
    [compute setBuffer:out offset:0 atIndex:0];
    [compute dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [compute endEncoding];
    if (waited(cb, "compute")) return 1;
    const uint32_t* words = out.contents;
    for (NSUInteger i = 0; i < count; i++) {
        if (words[i] != i * 3 + 1) {
            fprintf(stderr, "Metal guest: fill[%lu] = %u, expected %lu\n", (unsigned long)i, words[i], (unsigned long)(i * 3 + 1));
            return 1;
        }
    }
    printf("metal-api compute ok: %lu threads of kernel fill, every word checked\n", (unsigned long)count);

    MTLRenderPipelineDescriptor* rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [library newFunctionWithName:@"triangle_vs"];
    rd.fragmentFunction = [library newFunctionWithName:@"triangle_fs"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:rd error:&error];
    if (pipeline == nil) return failed("render pipeline", error);
    const NSUInteger side = 256;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:side height:side mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [device newTextureWithDescriptor:td];
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1);
    const float positions[] = {0, 0.8f, -0.8f, -0.8f, 0.8f, -0.8f};
    const float colours[] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};   // (float3: 16 bytes each in a constant buffer)
    cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
    [render setRenderPipelineState:pipeline];
    [render setVertexBytes:positions length:sizeof(positions) atIndex:0];
    [render setVertexBytes:colours length:sizeof(colours) atIndex:1];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render endEncoding];
    if (waited(cb, "render")) return 1;
    static uint8_t pixels[256 * 256 * 4];
    [target getBytes:pixels bytesPerRow:side * 4 fromRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0];
    // the clear outside, and each corner's colour strongest near it (NDC y up: the top vertex is row 25.6)
    struct { unsigned x, y, channel; const char* name; } at[] = {{128, 40, 0, "red, near the top"},
        {45, 220, 1, "green, near the bottom left"}, {211, 220, 2, "blue, near the bottom right"}};
    const uint8_t* corner = pixels + (2 * side + 2) * 4;
    if (corner[0] != 26 || corner[1] != 26 || corner[2] != 26 || corner[3] != 255) {
        fprintf(stderr, "Metal guest: clear pixel %u,%u,%u,%u\n", corner[0], corner[1], corner[2], corner[3]);
        return 1;
    }
    for (unsigned i = 0; i < 3; i++) {
        const uint8_t* p = pixels + (at[i].y * side + at[i].x) * 4;
        unsigned mine = p[at[i].channel], other = p[(at[i].channel + 1) % 3] + p[(at[i].channel + 2) % 3];
        if (mine < 160 || other > 120 || p[3] != 255) {
            fprintf(stderr, "Metal guest: pixel (%u,%u) %u,%u,%u,%u is not %s\n", at[i].x, at[i].y, p[0], p[1], p[2], p[3], at[i].name);
            return 1;
        }
    }
    printf("metal-api render ok: a triangle of three colours through MTLRenderCommandEncoder, clear and corners checked\n");
    printf("metal-api image %lu %lu\n", (unsigned long)side, (unsigned long)side);
    char line[256 * 6 + 1];
    for (NSUInteger y = 0; y < side; y++) {
        for (NSUInteger x = 0; x < side; x++) snprintf(line + 6 * x, 7, "%02x%02x%02x", pixels[(y * side + x) * 4],
                                                       pixels[(y * side + x) * 4 + 1], pixels[(y * side + x) * 4 + 2]);
        printf("metal-api row %03lu %s\n", (unsigned long)y, line);
    }
    fflush(stdout);
    return 0;
}

// RealityKit's occlusion query (vsOcclusionQuery + fsFragmentQuery): three instances of a box against a depth buffer
// cleared to 0.5, compare Less and no depth write. Instances 3 and 4 lie in front (depth 0.25), 5 behind (0.75), 7 off
// the target; a fragment that passes the early depth test stores byte 1 at its instance's index. Bytes 4 to 7 share a
// word, as RealityKit's neighbouring queries do, so a byte store that is not atomic on the word shows as a lost 1
static int queries(id<MTLDevice> device, id<MTLCommandQueue> queue, const char* path) {
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    if (library == nil) return failed("newLibraryWithURL", error);
    MTLRenderPipelineDescriptor* rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [library newFunctionWithName:@"query_vs"];
    rd.fragmentFunction = [library newFunctionWithName:@"query_fs"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    rd.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
    rd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:rd error:&error];
    if (pipeline == nil) return failed("query pipeline", error);
    MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = NO;
    id<MTLDepthStencilState> depth = [device newDepthStencilStateWithDescriptor:dd];
    const NSUInteger side = 64;
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:side height:side mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> colour = [device newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatDepth32Float;
    id<MTLTexture> zbuf = [device newTextureWithDescriptor:td];
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = colour;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    pass.depthAttachment.texture = zbuf;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    pass.depthAttachment.clearDepth = 0.5;
    id<MTLBuffer> result = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    memset(result.contents, 0, 16);
    const float corners[] = {-0.2f, -0.2f, 0.2f, -0.2f, -0.2f, 0.2f, 0.2f, -0.2f, 0.2f, 0.2f, -0.2f, 0.2f};
    struct { float x, y, depth; uint32_t index; } boxes[] = {{-0.5f, 0, 0.25f, 3}, {0.5f, 0, 0.25f, 4}, {0, 0.5f, 0.75f, 5},
                                                            {3, 3, 0.25f, 7}};
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
    [render setRenderPipelineState:pipeline];
    [render setDepthStencilState:depth];
    [render setVertexBytes:corners length:sizeof(corners) atIndex:0];
    [render setVertexBytes:boxes length:sizeof(boxes) atIndex:1];
    [render setFragmentBuffer:result offset:0 atIndex:0];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
    [render endEncoding];
    if (waited(cb, "query render")) return 1;
    const uint8_t* got = result.contents;
    static const uint8_t want[16] = {0, 0, 0, 1, 1, 0, 0, 0};
    char seen[16 * 3 + 1];
    for (int i = 0; i < 16; i++) snprintf(seen + 3 * i, 4, "%02x ", got[i]);
    if (memcmp(got, want, 16) != 0) {
        fprintf(stderr, "Metal guest: query bytes %s; expected 1 at 3 and 4 (in front) only\n", seen);
        return 1;
    }
    printf("metal-api queries ok: early-tested fragments stored 1 for the two boxes in front, none for the box behind or off the target\n");
    return 0;
}

// Texture buffers (MTLTextureTypeTextureBuffer): kernel texbuf reads one the device made and writes one over an
// MTLBuffer's bytes, element by element; the CPU checks every element through the buffer
static int textureBuffers(id<MTLDevice> device, id<MTLCommandQueue> queue, const char* path) {
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    if (library == nil) return failed("newLibraryWithURL", error);
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"texbuf"] error:&error];
    if (pipeline == nil) return failed("compute pipeline texbuf", error);
    const NSUInteger count = 40000;   // past the descriptor's 15-bit WIDTH
    MTLTextureDescriptor* td = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:count
                                                                            resourceOptions:MTLResourceStorageModeShared
                                                                                      usage:MTLTextureUsageShaderRead];
    id<MTLTexture> in = [device newTextureWithDescriptor:td];
    if (in == nil) return failed("a texture buffer from the device", nil);
    uint32_t* values = malloc(count * 4);
    for (NSUInteger i = 0; i < count; i++) values[i] = (uint32_t)(i * 7 + 5);
    [in replaceRegion:MTLRegionMake1D(0, count) mipmapLevel:0 withBytes:values bytesPerRow:count * 4];
    id<MTLBuffer> backing = [device newBufferWithLength:count * 4 + 256 options:MTLResourceStorageModeShared];
    td.usage = MTLTextureUsageShaderWrite;
    id<MTLTexture> out = [backing newTextureWithDescriptor:td offset:256 bytesPerRow:count * 4];
    if (out == nil) return failed("a texture buffer over an MTLBuffer", nil);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
    [compute setComputePipelineState:pipeline];
    [compute setTexture:in atIndex:0];
    [compute setTexture:out atIndex:1];
    [compute dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [compute endEncoding];
    if (waited(cb, "texture buffers")) return 1;
    const uint32_t* got = (const uint32_t*)((const uint8_t*)backing.contents + 256);
    for (NSUInteger i = 0; i < count; i++) {
        if (got[i] != values[i] * 3 + 1) {
            fprintf(stderr, "Metal guest: texture buffer element %lu is %u, expected %u\n", (unsigned long)i, got[i], values[i] * 3 + 1);
            return 1;
        }
    }
    free(values);
    printf("metal-api texture buffers ok: kernel texbuf read %lu elements of a device texture buffer and wrote them through one over an "
           "MTLBuffer, every element checked\n", (unsigned long)count);
    return 0;
}

// A 64 x 64 R16Float cube a kernel writes, as RealityKit's environment maps are made: kernel cubewrite stores into each
// face (the storage view is the 2D array of the six faces), and every texel of every face is read back with getBytes.
static int cubes(id<MTLDevice> device, id<MTLCommandQueue> queue, const char* path) {
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    if (library == nil) return failed("newLibraryWithURL", error);
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"cubewrite"] error:&error];
    if (pipeline == nil) return failed("compute pipeline cubewrite", error);
    const NSUInteger side = 64;
    MTLTextureDescriptor* td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatR16Float size:side mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> cube = [device newTextureWithDescriptor:td];
    if (cube == nil) return failed("a 64 x 64 R16Float cube, read and written", nil);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> compute = [cb computeCommandEncoder];
    [compute setComputePipelineState:pipeline];
    [compute setTexture:cube atIndex:0];
    [compute dispatchThreads:MTLSizeMake(side, side, 6) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [compute endEncoding];
    if (waited(cb, "cube writes")) return 1;
    __fp16 face[64 * 64];
    for (NSUInteger f = 0; f < 6; f++) {
        [cube getBytes:face bytesPerRow:side * 2 bytesPerImage:side * side * 2 fromRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0 slice:f];
        for (NSUInteger y = 0; y < side; y++) {
            for (NSUInteger x = 0; x < side; x++) {
                const float want = (float)(f * 100 + (x + y) % 64), got = (float)face[y * side + x];
                if (got != want) {
                    fprintf(stderr, "Metal guest: cube face %lu texel (%lu, %lu) is %g, expected %g\n", (unsigned long)f, (unsigned long)x,
                            (unsigned long)y, got, want);
                    return 1;
                }
            }
        }
    }
    printf("metal-api cubes ok: kernel cubewrite stored into all six faces of a 64 x 64 R16Float cube, every texel checked\n");
    return 0;
}

// A 512 x 512 'BGRA' IOSurface as a render target (newTextureWithDescriptor:iosurface:plane:). The CPU fills it with
// one colour through the surface's own mapping; the pass loads what is there and draws the triangle over it; the CPU
// reads the result from the same mapping. The fill must survive outside the triangle (the GPU read the surface's
// memory) and the triangle must be in it (the GPU wrote there). Then the CPU's speed over the surface's memory:
// guest RAM, cached, which is why surfaces live there (Documentation/roadmap.md, "IOSurfaces in the VM").
static int surfaces(id<MTLDevice> device, id<MTLCommandQueue> queue, const char* path) {
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
    if (library == nil) return failed("newLibraryWithURL", error);
    const NSUInteger side = 512;
    const uint32_t fill = 0xff336699u;   // B 0x99, G 0x66, R 0x33, A 0xff
    NSDictionary* props = @{(id)kIOSurfaceWidth: @(side), (id)kIOSurfaceHeight: @(side), (id)kIOSurfaceBytesPerElement: @4,
                            (id)kIOSurfaceBytesPerRow: @(side * 4), (id)kIOSurfacePixelFormat: @(0x42475241)};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (surface == NULL) return failed("IOSurfaceCreate of a 512 x 512 'BGRA' surface", nil);
    const size_t row = IOSurfaceGetBytesPerRow(surface) / 4;
    IOSurfaceLock(surface, 0, NULL);
    uint32_t* px = IOSurfaceGetBaseAddress(surface);
    for (NSUInteger y = 0; y < side; y++)
        for (NSUInteger x = 0; x < side; x++) px[y * row + x] = fill;
    IOSurfaceUnlock(surface, 0, NULL);

    MTLRenderPipelineDescriptor* rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [library newFunctionWithName:@"triangle_vs"];
    rd.fragmentFunction = [library newFunctionWithName:@"triangle_fs"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:rd error:&error];
    if (pipeline == nil) return failed("render pipeline (BGRA8Unorm)", error);
    MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:side height:side mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [device newTextureWithDescriptor:td iosurface:surface plane:0];
    if (target == nil) return failed("newTextureWithDescriptor:iosurface:plane:", nil);
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    const float positions[] = {0, 0.8f, -0.8f, -0.8f, 0.8f, -0.8f};
    const float colours[] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
    [render setRenderPipelineState:pipeline];
    [render setVertexBytes:positions length:sizeof(positions) atIndex:0];
    [render setVertexBytes:colours length:sizeof(colours) atIndex:1];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render endEncoding];
    if (waited(cb, "render into the IOSurface")) return 1;

    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    NSUInteger kept = 0, drawn = 0;
    for (NSUInteger y = 0; y < side; y++)
        for (NSUInteger x = 0; x < side; x++) kept += px[y * row + x] == fill;
    // (BGRA in memory: byte 2 is red, 1 green, 0 blue)
    struct { unsigned x, y, channel; const char* name; } at[] = {{256, 80, 2, "red, near the top"},
        {90, 440, 1, "green, near the bottom left"}, {422, 440, 0, "blue, near the bottom right"}};
    int bad = 0;
    const uint32_t corner = px[2 * row + 2];
    if (corner != fill) {
        fprintf(stderr, "Metal guest: the surface's corner is %#x, the CPU's fill %#x: the pass did not load the surface\n", corner, fill);
        bad = 1;
    }
    for (unsigned i = 0; i < 3 && !bad; i++) {
        const uint8_t* p = (const uint8_t*)&px[at[i].y * row + at[i].x];
        unsigned mine = p[at[i].channel], other = p[(at[i].channel + 1) % 3] + p[(at[i].channel + 2) % 3];
        if (mine < 160 || other > 120 || p[3] != 255) {
            fprintf(stderr, "Metal guest: surface pixel (%u,%u) B%u G%u R%u A%u is not %s\n", at[i].x, at[i].y, p[0], p[1], p[2], p[3], at[i].name);
            bad = 1;
        }
        drawn++;
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    if (bad) return 1;
    printf("metal-api iosurface ok: IOSurface %u (%zu bytes) drawn into in place: %lu of %lu pixels kept the CPU's fill, "
           "the triangle's %lu corners read back through IOSurfaceGetBaseAddress\n", IOSurfaceGetID(surface),
           IOSurfaceGetAllocSize(surface), (unsigned long)kept, (unsigned long)(side * side), (unsigned long)drawn);

    // the CPU over the surface's memory, as CoreGraphics and the window server use it
    const size_t bytes = side * side * 4;
    void* own = malloc(bytes);
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    for (int r = 0; r < 16; r++) memcpy(own, px, bytes);
    CFAbsoluteTime t1 = CFAbsoluteTimeGetCurrent();
    for (int r = 0; r < 16; r++) memcpy(px, own, bytes);
    CFAbsoluteTime t2 = CFAbsoluteTimeGetCurrent();
    printf("metal-api cpu IOSurface memory           copy out %5.0f MB/s, copy in %5.0f MB/s\n",
           16 * bytes / 1e6 / (t1 - t0), 16 * bytes / 1e6 / (t2 - t1));
    free(own);
    target = nil;
    CFRelease(surface);
    return 0;
}

int main(int argc, char** argv) {
    @autoreleasepool {
        sayDiscovery();
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil) {
            fprintf(stderr, "Metal guest: MTLCreateSystemDefaultDevice returned nil\n");
            return 1;
        }
        printf("metal-api device \"%s\" (%s)\n", device.name.UTF8String, object_getClassName(device));
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const NSUInteger size = 16 << 20, filled = 4096;   // (past the 4 MB a buffer was held to before)
        id<MTLBuffer> from = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLBuffer> to = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
        if (queue == nil || from == nil || to == nil) {
            fprintf(stderr, "Metal guest: queue %p, buffers %p %p\n", (void*)queue, (void*)from, (void*)to);
            return 1;
        }
        // the guest CPU over a GPU buffer (the host window, mapped write-combined and non-cacheable) and over its own RAM
        {
            void* own = malloc(size);
            void* places[2] = {to.contents, own};
            const char* names[2] = {"GPU buffer (host window)", "malloc'd guest RAM"};
            for (int k = 0; k < 2; k++) {
                memset(places[k], 1, size);   // (first touch)
                CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
                for (int r = 0; r < 4; r++) memset(places[k], r, size);
                CFAbsoluteTime t1 = CFAbsoluteTimeGetCurrent();
                volatile uint64_t sum = 0;
                for (int r = 0; r < 4; r++) for (NSUInteger j = 0; j < size / 8; j++) sum += ((const uint64_t*)places[k])[j];
                CFAbsoluteTime t2 = CFAbsoluteTimeGetCurrent();
                CFAbsoluteTime t3 = t2;
                for (int r = 0; r < 4; r++) memcpy(places[1 - k], places[k], size);
                t3 = CFAbsoluteTimeGetCurrent();
                printf("metal-api cpu %-26s write %5.0f MB/s, read %5.0f MB/s, copy out %5.0f MB/s\n", names[k],
                       4 * size / 1e6 / (t1 - t0), 4 * size / 1e6 / (t2 - t1), 4 * size / 1e6 / (t3 - t2));
                (void)sum;
            }
            free(own);
        }
        uint32_t* words = from.contents;
        for (NSUInteger i = 0; i < size / 4; i++) words[i] = (uint32_t)(i * 2654435761u);
        memset(to.contents, 0, size);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:size];
        [blit fillBuffer:to range:NSMakeRange(size - filled, filled) value:0x5a];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "Metal guest: command buffer status %ld: %s\n", (long)cb.status,
                    cb.error.localizedDescription.UTF8String ?: "(no error)");
            return 1;
        }
        const uint32_t* got = to.contents;
        for (NSUInteger i = 0; i < (size - filled) / 4; i++) {
            if (got[i] != words[i]) {
                fprintf(stderr, "Metal guest: word %lu got %#x expected %#x\n", (unsigned long)i, got[i], words[i]);
                return 1;
            }
        }
        for (NSUInteger i = size - filled; i < size; i++) {
            if (((const uint8_t*)got)[i] != 0x5a) {
                fprintf(stderr, "Metal guest: filled byte %lu is %#x\n", (unsigned long)i, ((const uint8_t*)got)[i]);
                return 1;
            }
        }
        printf("metal-api blit ok: %lu bytes copied and %lu filled through MTLBlitCommandEncoder, every byte checked\n",
               (unsigned long)(size - filled), (unsigned long)filled);
        if (argc < 2) return 0;
        if (shaders(device, queue, argv[1])) return 1;
        if (textureBuffers(device, queue, argv[1])) return 1;
        if (cubes(device, queue, argv[1])) return 1;
        if (queries(device, queue, argv[1])) return 1;
        return surfaces(device, queue, argv[1]);
    }
}
