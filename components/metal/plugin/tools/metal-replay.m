// metal-replay LIBRARY CAPTURE [OUT.ppm]: draws again the one draw boot-arg metal_capture=NAME captured
// (tools/capture-from-log.py makes CAPTURE from the log), through whatever Metal device this runs on: on the Mac its own
// GPU with Apple's compiler -- what the draw should look like, from the system's own shader in LIBRARY (CoreRE's
// default.metallib for RealityKit) -- and in the guest this plug-in on the Adreno -- what it does look like. It says what
// the draw left in colour attachment 0: how many pixels it changed from the clear, where, their mean, and the centre's.
//
// The capture names the pipeline's functions with the constants they were specialised by (index and bits; the types
// come from LIBRARY's own declarations), the attachments' formats and blending, the vertex descriptor, the pass, the
// depth and raster state, each buffer bound (the bytes the draw could read, from its offset) with the buffers its words
// point into -- an argument buffer's GPU addresses, rewritten here to this device's addresses of the same bytes -- each
// texture (level 0) and sampler, and the draw.
//
// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXN 128

static int fail(const char *what, NSError *error) {
    fprintf(stderr, "metal-replay: %s%s%s\n", what, error ? ": " : "", error ? error.description.UTF8String : "");
    return 1;
}

static size_t unhex(const char *hex, uint8_t *out, size_t max) {
    size_t n = 0;
    for (; hex[0] && hex[1] && n < max; hex += 2) {
        unsigned v;
        if (sscanf(hex, "%2x", &v) != 1) break;
        out[n++] = (uint8_t)v;
    }
    return n;
}

struct constant { char stage[3]; unsigned index; uint64_t bits[4]; };
struct pointer { unsigned from; uint64_t at; unsigned to; uint64_t offset; };
struct binding { char stage[3]; unsigned slot, id; uint64_t offset; };

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) {
            fprintf(stderr, "usage: metal-replay LIBRARY CAPTURE [OUT.ppm]\n");
            return 2;
        }
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil) return fail("no Metal device", nil);
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])] error:&error];
        if (library == nil) return fail("the library", error);
        FILE *f = fopen(argv[2], "r");
        if (f == NULL) return fail("the capture cannot be opened", nil);

        char vsName[128] = "", fsName[128] = "";
        static struct constant constants[256];
        unsigned nconstants = 0;
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        MTLVertexDescriptor *vd = nil;
        unsigned long passW = 0, passH = 0, passFormat = 0, depthFormat = 0;
        unsigned loadAction = 0, depthLoad = 0;
        double clear[4] = {0}, clearDepth = 1;
        int depthSet = 0, depthWrite = 0;
        unsigned depthCompare = 7, cull = 0, winding = 0;
        BOOL hasViewport = NO, hasScissor = NO;
        MTLViewport viewport = {0};
        MTLScissorRect scissor = {0};
        id<MTLBuffer> buffers[MAXN] = {nil};
        static struct pointer pointers[4096];
        unsigned npointers = 0;
        static struct binding bindings[256], textureBindings[256];
        unsigned nbindings = 0, ntextureBindings = 0;
        id<MTLTexture> textures[MAXN] = {nil};
        unsigned texelBytes[MAXN] = {0};
        id<MTLSamplerState> vsSamplers[16] = {nil}, fsSamplers[16] = {nil};
        unsigned long prim = 3, start = 0, count = 0, instances = 1, indexType = 0, indexOffset = 0, baseInstance = 0;
        unsigned indexId = ~0u;
        long baseVertex = 0;
        BOOL ended = NO;

        static char line[1 << 12];
        static uint8_t chunk[256];
        while (fgets(line, sizeof(line), f) != NULL) {
            line[strcspn(line, "\n")] = 0;
            char word[32] = "";
            sscanf(line, "%31s", word);
            const char *rest = line + strlen(word) + (line[strlen(word)] == ' ');
            if (!strcmp(word, "function")) {
                char stage[4], name[128];
                if (sscanf(rest, "%3s %127s", stage, name) == 2) strcpy(!strcmp(stage, "vs") ? vsName : fsName, name);
            } else if (!strcmp(word, "constant") && nconstants < 256) {
                struct constant *k = &constants[nconstants];
                unsigned long long b[4];
                if (sscanf(rest, "%2s %u %llx %llx %llx %llx", k->stage, &k->index, &b[0], &b[1], &b[2], &b[3]) == 6) {
                    for (int i = 0; i < 4; i++) k->bits[i] = b[i];
                    nconstants++;
                }
            } else if (!strcmp(word, "color")) {
                unsigned i; unsigned long fmt, rgbOp, aOp, sRGB, dRGB, sA, dA, mask; int blend;
                if (sscanf(rest, "%u %lu %d %lu %lu %lu %lu %lu %lu %lu", &i, &fmt, &blend, &rgbOp, &aOp, &sRGB, &dRGB, &sA, &dA, &mask) == 10) {
                    MTLRenderPipelineColorAttachmentDescriptor *a = rd.colorAttachments[i];
                    a.pixelFormat = fmt; a.blendingEnabled = blend; a.rgbBlendOperation = rgbOp; a.alphaBlendOperation = aOp;
                    a.sourceRGBBlendFactor = sRGB; a.destinationRGBBlendFactor = dRGB; a.sourceAlphaBlendFactor = sA;
                    a.destinationAlphaBlendFactor = dA; a.writeMask = mask;
                }
            } else if (!strcmp(word, "formats")) {
                unsigned long dfmt, sfmt, samples;
                if (sscanf(rest, "%lu %lu %lu", &dfmt, &sfmt, &samples) == 3) {
                    rd.depthAttachmentPixelFormat = dfmt; rd.stencilAttachmentPixelFormat = sfmt; rd.rasterSampleCount = samples ? samples : 1;
                }
            } else if (!strcmp(word, "attribute")) {
                unsigned i; unsigned long fmt, off, buf;
                if (sscanf(rest, "%u %lu %lu %lu", &i, &fmt, &off, &buf) == 4) {
                    if (vd == nil) vd = [MTLVertexDescriptor vertexDescriptor];
                    vd.attributes[i].format = fmt; vd.attributes[i].offset = off; vd.attributes[i].bufferIndex = buf;
                }
            } else if (!strcmp(word, "layout")) {
                unsigned i; unsigned long stride, step, rate;
                if (sscanf(rest, "%u %lu %lu %lu", &i, &stride, &step, &rate) == 4) {
                    if (vd == nil) vd = [MTLVertexDescriptor vertexDescriptor];
                    vd.layouts[i].stride = stride; vd.layouts[i].stepFunction = step; vd.layouts[i].stepRate = rate;
                }
            } else if (!strcmp(word, "pass")) {
                sscanf(rest, "%lu %lu %lu %u %lf %lf %lf %lf %lu %u %lf", &passW, &passH, &passFormat, &loadAction, &clear[0], &clear[1],
                       &clear[2], &clear[3], &depthFormat, &depthLoad, &clearDepth);
            } else if (!strcmp(word, "depthstate")) {
                sscanf(rest, "%d %u %d", &depthSet, &depthCompare, &depthWrite);
            } else if (!strcmp(word, "raster")) {
                sscanf(rest, "%u %u", &cull, &winding);
            } else if (!strcmp(word, "viewport")) {
                hasViewport = sscanf(rest, "%lf %lf %lf %lf %lf %lf", &viewport.originX, &viewport.originY, &viewport.width, &viewport.height,
                                     &viewport.znear, &viewport.zfar) == 6;
            } else if (!strcmp(word, "scissor")) {
                unsigned x, y, w, h;
                if (sscanf(rest, "%u %u %u %u", &x, &y, &w, &h) == 4) { scissor = (MTLScissorRect){x, y, w, h}; hasScissor = YES; }
            } else if (!strcmp(word, "pointer") && npointers < 4096) {
                struct pointer *p = &pointers[npointers];
                unsigned long long at, off;
                if (sscanf(rest, "%u %llu %u %llu", &p->from, &at, &p->to, &off) == 4) { p->at = at; p->offset = off; npointers++; }
            } else if (!strcmp(word, "buffer")) {
                unsigned i; unsigned long length;
                if (sscanf(rest, "%u %lu", &i, &length) == 2 && i < MAXN) {
                    buffers[i] = [device newBufferWithLength:MAX(length, 16ul) options:MTLResourceStorageModeShared];
                    if (buffers[i] == nil) return fail("a buffer of the capture's size", nil);
                    memset(buffers[i].contents, 0, buffers[i].length);
                }
            } else if (!strcmp(word, "bytes")) {
                unsigned i, slice; unsigned long long off; char hex[300];
                if (sscanf(rest, "%u %u %llu %299s", &i, &slice, &off, hex) == 4 && i < MAXN && buffers[i] != nil) {
                    size_t n = unhex(hex, chunk, sizeof(chunk));
                    if (off + n <= buffers[i].length) memcpy((uint8_t *)buffers[i].contents + off, chunk, n);
                }
            } else if (!strcmp(word, "bind") && nbindings < 256) {
                struct binding *b = &bindings[nbindings];
                unsigned long long off;
                if (sscanf(rest, "%2s %u %u %llu", b->stage, &b->slot, &b->id, &off) == 4) { b->offset = off; nbindings++; }
            } else if (!strcmp(word, "texture")) {
                unsigned i, bpp; unsigned long type, fmt, w, h, d, array, mips;
                if (sscanf(rest, "%u %lu %lu %lu %lu %lu %lu %lu %u", &i, &type, &fmt, &w, &h, &d, &array, &mips, &bpp) == 9 && i < MAXN) {
                    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
                    td.textureType = type; td.pixelFormat = fmt; td.width = w; td.height = h; td.depth = d; td.arrayLength = array;
                    td.mipmapLevelCount = 1;   /* level 0 is what was captured */
                    td.usage = MTLTextureUsageShaderRead;
                    td.storageMode = MTLStorageModeShared;
                    textures[i] = [device newTextureWithDescriptor:td];
                    texelBytes[i] = bpp;
                    if (textures[i] == nil) fprintf(stderr, "metal-replay: texture %u (type %lu, format %lu, %lux%lu) not made\n", i, type, fmt, w, h);
                }
            } else if (!strcmp(word, "texel")) {
                unsigned i, slice; unsigned long long off; char hex[300];
                if (sscanf(rest, "%u %u %llu %299s", &i, &slice, &off, hex) == 4 && i < MAXN && textures[i] != nil && texelBytes[i] != 0) {
                    size_t n = unhex(hex, chunk, sizeof(chunk));
                    id<MTLTexture> t = textures[i];
                    const uint64_t row = t.width * texelBytes[i];
                    // a chunk may cross rows: each row's part apart
                    for (size_t done = 0; done < n;) {
                        const uint64_t at = off + done, y = at / row, x = (at % row) / texelBytes[i];
                        const size_t k = (size_t)MIN((uint64_t)(n - done), row - at % row);
                        if (k % texelBytes[i] != 0 || (at % row) % texelBytes[i] != 0) break;
                        [t replaceRegion:MTLRegionMake2D(x, y, k / texelBytes[i], 1) mipmapLevel:0 slice:slice withBytes:chunk + done
                             bytesPerRow:row bytesPerImage:row];
                        done += k;
                    }
                }
            } else if (!strcmp(word, "bindtexture") && ntextureBindings < 256) {
                struct binding *b = &textureBindings[ntextureBindings];
                if (sscanf(rest, "%2s %u %u", b->stage, &b->slot, &b->id) == 3) ntextureBindings++;
            } else if (!strcmp(word, "sampler")) {
                char stage[4]; unsigned slot; unsigned long minf, magf, mipf, sa, ta, ra, aniso, cmp, border; int norm; float lodMin, lodMax;
                if (sscanf(rest, "%3s %u %lu %lu %lu %lu %lu %lu %d %f %f %lu %lu %lu", stage, &slot, &minf, &magf, &mipf, &sa, &ta, &ra, &norm,
                           &lodMin, &lodMax, &aniso, &cmp, &border) == 14 && slot < 16) {
                    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                    sd.minFilter = minf; sd.magFilter = magf; sd.mipFilter = mipf; sd.sAddressMode = sa; sd.tAddressMode = ta;
                    sd.rAddressMode = ra; sd.normalizedCoordinates = norm; sd.lodMinClamp = lodMin; sd.lodMaxClamp = lodMax;
                    sd.maxAnisotropy = aniso ? aniso : 1; sd.compareFunction = cmp; sd.borderColor = border;
                    sd.supportArgumentBuffers = YES;
                    (!strcmp(stage, "vs") ? vsSamplers : fsSamplers)[slot] = [device newSamplerStateWithDescriptor:sd];
                }
            } else if (!strcmp(word, "draw")) {
                sscanf(rest, "%lu %lu %lu %lu %u %lu %lu %ld %lu", &prim, &start, &count, &instances, &indexId, &indexType, &indexOffset,
                       &baseVertex, &baseInstance);
            } else if (!strcmp(word, "end")) {
                ended = YES;
            }
        }
        fclose(f);
        if (!ended) return fail("the capture has no end line", nil);

        // the argument buffers' GPU addresses, as this device has the same bytes
        for (unsigned i = 0; i < npointers; i++) {
            const struct pointer *p = &pointers[i];
            if (p->from >= MAXN || p->to >= MAXN || buffers[p->from] == nil || buffers[p->to] == nil || p->at + 8 > buffers[p->from].length) continue;
            const uint64_t address = buffers[p->to].gpuAddress + p->offset;
            memcpy((uint8_t *)buffers[p->from].contents + p->at, &address, 8);
        }

        // the functions, specialised as the capture says, the types from the library's own declarations
        id<MTLFunction> stages[2] = {nil, nil};
        const char *names[2] = {vsName, fsName};
        for (int s = 0; s < 2; s++) {
            id<MTLFunction> plain = [library newFunctionWithName:@(names[s])];
            if (plain == nil) return fail(s == 0 ? "the vertex function is not in the library" : "the fragment function is not in the library", nil);
            NSDictionary<NSString *, MTLFunctionConstant *> *declared = plain.functionConstantsDictionary;
            MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
            unsigned set = 0;
            for (unsigned i = 0; i < nconstants; i++) {
                if (strcmp(constants[i].stage, s == 0 ? "vs" : "fs") != 0) continue;
                for (MTLFunctionConstant *k in declared.allValues) {
                    if (k.index != constants[i].index) continue;
                    [values setConstantValue:constants[i].bits type:k.type atIndex:k.index];
                    set++;
                    break;
                }
            }
            stages[s] = [library newFunctionWithName:@(names[s]) constantValues:values error:&error];
            if (stages[s] == nil) return fail(names[s], error);
            printf("metal-replay: %s, %u constants set of %lu declared\n", names[s], set, (unsigned long)declared.count);
        }
        rd.vertexFunction = stages[0];
        rd.fragmentFunction = stages[1];
        if (vd != nil) rd.vertexDescriptor = vd;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:rd error:&error];
        if (pipeline == nil) return fail("the render pipeline", error);

        // the pass: colour attachment 0 as the capture's, and a depth attachment when it had one
        MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:passFormat width:passW height:passH mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        cd.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [device newTextureWithDescriptor:cd];
        if (target == nil) return fail("the colour attachment", nil);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;   /* (a Load reads what was never drawn here: the clear stands for it) */
        pass.colorAttachments[0].clearColor = MTLClearColorMake(clear[0], clear[1], clear[2], clear[3]);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        if (depthFormat != 0) {
            MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:depthFormat width:passW height:passH mipmapped:NO];
            dd.usage = MTLTextureUsageRenderTarget;
            dd.storageMode = MTLStorageModePrivate;
            pass.depthAttachment.texture = [device newTextureWithDescriptor:dd];
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = depthLoad == 2 ? clearDepth : 1.0;
            pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setRenderPipelineState:pipeline];
        if (depthSet) {
            MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
            ds.depthCompareFunction = depthCompare;
            ds.depthWriteEnabled = depthWrite;
            [e setDepthStencilState:[device newDepthStencilStateWithDescriptor:ds]];
        }
        [e setCullMode:cull];
        [e setFrontFacingWinding:winding];
        if (hasViewport) [e setViewport:viewport];
        if (hasScissor) [e setScissorRect:scissor];
        for (unsigned i = 0; i < MAXN; i++)
            if (buffers[i] != nil) [e useResource:buffers[i] usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        for (unsigned i = 0; i < nbindings; i++) {
            const struct binding *b = &bindings[i];
            if (b->id >= MAXN || buffers[b->id] == nil) continue;
            if (!strcmp(b->stage, "vs")) [e setVertexBuffer:buffers[b->id] offset:b->offset atIndex:b->slot];
            else [e setFragmentBuffer:buffers[b->id] offset:b->offset atIndex:b->slot];
        }
        for (unsigned i = 0; i < ntextureBindings; i++) {
            const struct binding *b = &textureBindings[i];
            if (b->id >= MAXN || textures[b->id] == nil) continue;
            if (!strcmp(b->stage, "vs")) [e setVertexTexture:textures[b->id] atIndex:b->slot];
            else [e setFragmentTexture:textures[b->id] atIndex:b->slot];
        }
        for (unsigned i = 0; i < 16; i++) {
            if (vsSamplers[i] != nil) [e setVertexSamplerState:vsSamplers[i] atIndex:i];
            if (fsSamplers[i] != nil) [e setFragmentSamplerState:fsSamplers[i] atIndex:i];
        }
        if (indexId != ~0u) {
            if (indexId >= MAXN || buffers[indexId] == nil) return fail("the index buffer is not in the capture", nil);
            [e drawIndexedPrimitives:prim indexCount:count indexType:indexType indexBuffer:buffers[indexId] indexBufferOffset:indexOffset
                       instanceCount:instances baseVertex:baseVertex baseInstance:baseInstance];
        } else {
            [e drawPrimitives:prim vertexStart:start vertexCount:count instanceCount:instances baseInstance:baseInstance];
        }
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return fail("the draw", cb.error);

        // what it left: pixels unlike the clear, where, their mean (as stored: BGRA for the BGRA formats), the centre's
        const size_t row = passW * 4;
        uint8_t *px = malloc(row * passH);
        [target getBytes:px bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, passW, passH) mipmapLevel:0];
        uint8_t clearPx[4];
        memcpy(clearPx, px, 4);   /* (the corner: the clear, unless the draw covers it -- said below) */
        unsigned long changed = 0, x0 = passW, y0 = passH, x1 = 0, y1 = 0;
        double sum[4] = {0};
        for (unsigned long y = 0; y < passH; y++)
            for (unsigned long x = 0; x < passW; x++) {
                const uint8_t *p = px + y * row + x * 4;
                if (!memcmp(p, clearPx, 4)) continue;
                changed++;
                x0 = MIN(x0, x), y0 = MIN(y0, y), x1 = MAX(x1, x), y1 = MAX(y1, y);
                for (int k = 0; k < 4; k++) sum[k] += p[k];
            }
        const uint8_t *c = px + (passH / 2) * row + (passW / 2) * 4;
        printf("metal-replay: %s on %s: %lux%lu format %lu, corner %02x%02x%02x%02x; %lu pixels unlike it", argv[2], device.name.UTF8String, passW,
               passH, passFormat, clearPx[0], clearPx[1], clearPx[2], clearPx[3], changed);
        if (changed)
            printf(", in (%lu,%lu)-(%lu,%lu), mean bytes %.1f %.1f %.1f %.1f", x0, y0, x1, y1, sum[0] / changed, sum[1] / changed, sum[2] / changed,
                   sum[3] / changed);
        printf("; centre %02x%02x%02x%02x\n", c[0], c[1], c[2], c[3]);
        if (argc > 3) {
            FILE *o = fopen(argv[3], "wb");
            if (o != NULL) {
                fprintf(o, "P6\n%lu %lu\n255\n", passW, passH);
                const BOOL bgra = passFormat == MTLPixelFormatBGRA8Unorm || passFormat == MTLPixelFormatBGRA8Unorm_sRGB;
                for (size_t i = 0; i < passW * passH; i++) {
                    const uint8_t *p = px + i * 4;
                    uint8_t rgb[3] = {bgra ? p[2] : p[0], p[1], bgra ? p[0] : p[2]};
                    fwrite(rgb, 1, 3, o);
                }
                fclose(o);
            }
        }
        free(px);
        return 0;
    }
}
