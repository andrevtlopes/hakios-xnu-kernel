// The Metal driver on a kgsl device (Linux or Android), stage by stage: what runs on this GPU as the driver writes it
// today. It is how the driver is brought up on the Quest 3's Adreno 740 (Documentation/metal-a7xx.md).
//
//     kgsl-probe [STAGE...]      (no stage: all of them, in order; each one under a watchdog)
//
//   params   what kgsl says of the GPU
//   write    a CP_MEM_WRITE of 4 words, read back
//   memcpy   a CP_MEMCPY of 64 KiB, read back
//   blit     the driver's CommandQueue: a fill and a copy (its own stream, its own fences and tail)
//   compute  the driver's compute dispatch of the fill_id kernel (tools/kernels/fill_id.asm, 16 groups of 64): every
//            word must be gid * 0x9e3779b1 + 0x1234
//   clear    a pass with no draw (CommandBuffer::clear): the 2D engine fills a 64x64 RGBA8 target with the clear
//            colour, every pixel must be it
//   draw     one sysmem draw of tri_color into the same target over a green clear: some pixels must differ from the
//            clear (the triangle landed), the centre among them
//   copy     the 2D engine's copies: a 16x16 rectangle between two 64x64 RGBA8 textures and an unaligned buffer
//            copy of 20000 bytes (CommandBuffer::blit and ::copy): texel and byte exact, the rest untouched
//   blend    two draws in one pass with additive blending (One, One) over a 0x40 grey clear, against an unblended
//            reference of the same quad: every channel must be min(0x40 + 2 x reference, 0xff), within 2
//   views    hardware multiview: a pass over both layers of a 64x64x2 RGBA8 2D array cleared green, tri_color drawn
//            with 2 views (Draw::views): both layers must hold the triangle, pixel for pixel the same; then a 1-view draw
//            in a fresh 2-layer pass must leave layer 1 green
//   amp      the view index in the VS: tri_amp_vs ([[amplification_id]]: red for view 0, blue for view 1) with 2 views
//            into a 2-layer target cleared green: every drawn pixel of layer 0 red, of layer 1 blue
//   ampfs    the view index in the FS: tri_color_vs with tri_amp_fs (the VS's colours for view 0, blue for view 1) with 2
//            views into a 2-layer target cleared to transparent black: as many pixels drawn in each layer, every one of
//            layer 1 blue, layer 0 in the VS's colours (some red); then 1 view: layer 0 again in the colours, not blue
//   zviews   a depth array in a layered pass: tri_amp_vs with 2 views (Less, writing) over a 2-layer Depth32Float array
//            cleared to 1, then tri_color joining the pass at the same z: Less refuses all of it, layer 0 stays red and
//            layer 1 blue; each layer's depth plane holds as many 0.0 as its layer has pixels drawn
//   gmem     tiled rendering: a 1920x1080 RGBA8 pass cleared green with tri_color's triangle drawn, once in GMEM (the
//            clear and the draw in each of the 740's 2x2 bins, loaded nothing, stored) and once in sysmem: the two
//            pictures byte for byte the same, the first counted as one GMEM pass of 4 tiles
//   binning matches the four-tile clear and load passes against sysmem with visibility streams enabled
//   gmem-z   compares tiled depth testing and 2x/4x resolves against sysmem
//   gmem-fb  checks two dependent framebuffer fetches across multiple tiles
//   sviews   clears and updates stencil across two views starting at depth/stencil slice one
//   mesa-fb  compiles a per-sample fetch shader and checks two dependent draws and the 4x resolve (MESA=1)
//   tex      the whole 64x64 quad (six vertices) with tri_tex's FS sampling a 4x4 texture nearest/clamp at tri_color's
//            varying: every pixel must be one of the 16 texels, and exactly the ten reachable ones must be seen (the FS prefetch and the
//            texture and sampler state on this GPU)
//
// Every stage prints one line, `ok` or `FAIL` with why. A hang ends in the watchdog's line and exit status 3.
#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

#include "hakios-metal/command.hpp"
#include "hakios-metal/compiler.hpp"
#include "stereo-pass.hpp"
#include "hakios-metal/gpu.hpp"
#include "hakios-metal/pm4.hpp"
#include "hakios-metal/render.hpp"
#include "hakios-metal/texture.hpp"
#include "../tests/fixtures/fill_id.hpp"
#include "../tests/fixtures/tri_color_fs_air.hpp"
#include "../tests/fixtures/tri_color_vs_air.hpp"
#include "../tests/fixtures/tri_fb_fs_air.hpp"
#include "../tests/fixtures/tri_flat_fs_air.hpp"
#include "../tests/fixtures/tri_flat_vs_air.hpp"
#include "../tests/fixtures/tri_flat_vs_bc.hpp"
#include "../tests/fixtures/tri_fb_fs_bc.hpp"
#include "../tests/fixtures/tri_tex_fs_air.hpp"
#include "../tests/fixtures/stereo_fs_bc.hpp"
#include "../tests/fixtures/tri_amp_vs_air.hpp"
#include "../tests/fixtures/tri_amp_fs_air.hpp"

using namespace hakios::metal;

namespace {

const char* g_stage = "";

void watchdog(int) {
    // (only async-signal-safe calls)
    const char a[] = "kgsl-probe: watchdog: stage ";
    write(2, a, sizeof(a) - 1);
    write(2, g_stage, strlen(g_stage));
    const char b[] = " did not finish (a GPU hang?)\n";
    write(2, b, sizeof(b) - 1);
    _exit(3);
}

bool fail(const char* stage, const std::string& why) {
    printf("%-8s FAIL %s\n", stage, why.c_str());
    return false;
}

// STREAM's words in a fresh buffer, run on queue 0, waited for
bool run(Gpu& gpu, const pm4::Stream& stream, const std::vector<BoUse>& uses, std::string* why) {
    int e = 0;
    auto cmd = gpu.newBo(stream.size() * 4, 0, &e);
    if (!cmd) { *why = "no command buffer: " + std::string(strerror(e)); return false; }
    memcpy(cmd->cpu(), stream.words().data(), stream.size() * 4);
    std::vector<BoUse> all = uses;
    all.push_back({cmd.get(), false});
    uint32_t fence = 0;
    if ((e = gpu.submit(0, *cmd, 0, uint32_t(stream.size()), all, &fence)) != 0) {
        *why = "submit: " + std::string(strerror(e));
        return false;
    }
    if ((e = gpu.wait(0, fence, 5'000'000'000LL)) != 0) {
        *why = "fence " + std::to_string(fence) + ": " + strerror(e);
        return false;
    }
    return true;
}

bool params(Gpu& gpu) {
    uint64_t gmem = 0, base = 0;
    gpu.param(kParamGmemSize, &gmem);
    gpu.param(kParamGmemBase, &base);
    printf("params   ok chip %#010x, gmem %llu KiB at %#llx\n", gpu.chipId(), (unsigned long long)(gmem >> 10),
           (unsigned long long)base);
    return true;
}

bool memWrite(Gpu& gpu) {
    int e = 0;
    auto dst = gpu.newBo(4096, 0, &e);
    if (!dst) return fail("write", "no buffer: " + std::string(strerror(e)));
    auto* w = static_cast<uint32_t*>(dst->cpu());
    for (int i = 0; i < 1024; i++) w[i] = 0xdeadbeef;
    const uint32_t v[4] = {0xcafe0001, 0xcafe0002, 0xcafe0003, 0xcafe0004};
    pm4::Stream s;
    s.memWrite(dst->gpuAddress() + 16, v, 4);
    s.waitMemWrites();
    std::string why;
    if (!run(gpu, s, {{dst.get(), true}}, &why)) return fail("write", why);
    for (int i = 0; i < 8; i++) {
        uint32_t want = (i >= 4 && i < 8) ? v[i - 4] : 0xdeadbeef;
        if (w[i] != want) {
            char m[96];
            snprintf(m, sizeof m, "word %d is %#x, not %#x", i, w[i], want);
            return fail("write", m);
        }
    }
    printf("write    ok 4 words at %#llx\n", (unsigned long long)dst->gpuAddress() + 16);
    return true;
}

bool memCopy(Gpu& gpu) {
    constexpr uint32_t kWords = 16384;
    int e = 0;
    auto src = gpu.newBo(kWords * 4, 0, &e);
    auto dst = gpu.newBo(kWords * 4, 0, &e);
    if (!src || !dst) return fail("memcpy", "no buffer: " + std::string(strerror(e)));
    auto* a = static_cast<uint32_t*>(src->cpu());
    auto* b = static_cast<uint32_t*>(dst->cpu());
    for (uint32_t i = 0; i < kWords; i++) { a[i] = i * 2654435761u; b[i] = 0; }
    pm4::Stream s;
    s.memcpy(dst->gpuAddress(), src->gpuAddress(), kWords);
    s.waitMemWrites();
    std::string why;
    if (!run(gpu, s, {{src.get(), false}, {dst.get(), true}}, &why)) return fail("memcpy", why);
    for (uint32_t i = 0; i < kWords; i++) {
        if (b[i] != a[i]) {
            char m[96];
            snprintf(m, sizeof m, "word %u is %#x, not %#x", i, b[i], a[i]);
            return fail("memcpy", m);
        }
    }
    printf("memcpy   ok %u words\n", kWords);
    return true;
}

bool blit(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("blit", "no queue: " + why);
    constexpr uint64_t kBytes = 100000;
    auto a = newBuffer(gpu, kBytes, &why);
    auto b = newBuffer(gpu, kBytes, &why);
    if (!a || !b) return fail("blit", "no buffer: " + why);
    memset(a->contents(), 0, kBytes);
    memset(b->contents(), 0, kBytes);
    auto cb = queue->commandBuffer();
    if (!cb->fill(*a, 4, kBytes - 8, 0x5a) || !cb->copy(*a, 0, *b, 0, kBytes)) return fail("blit", "refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) {
        return fail("blit", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    }
    auto* p = static_cast<const uint8_t*>(b->contents());
    for (uint64_t i = 0; i < kBytes; i++) {
        uint8_t want = (i >= 4 && i < kBytes - 4) ? 0x5a : 0;
        if (p[i] != want) {
            char m[96];
            snprintf(m, sizeof m, "byte %llu is %#x, not %#x", (unsigned long long)i, p[i], want);
            return fail("blit", m);
        }
    }
    printf("blit     ok fill of %llu bytes and a copy, %.3f ms on the GPU\n", (unsigned long long)(kBytes - 8),
           cb->gpuNanoseconds() / 1e6);
    return true;
}

bool fillId(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("compute", "no queue: " + why);
    auto out = newBuffer(gpu, 4096, &why);
    if (!out) return fail("compute", "no buffer: " + why);
    memset(out->contents(), 0xee, 4096);
    auto cb = queue->commandBuffer();
    const uint32_t groups[3] = {16, 1, 1};
    if (!cb->dispatch(kernels::fill_id, groups, nullptr, {Binding{out.get(), 0}})) return fail("compute", "refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) {
        return fail("compute", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    }
    const auto* w = static_cast<const uint32_t*>(out->contents());
    uint32_t wrong = 0, first = 0;
    for (uint32_t i = 0; i < 1024; i++) {
        if (w[i] != i * 0x9e3779b1u + 0x1234u) {
            if (wrong++ == 0) first = i;
        }
    }
    if (wrong) {
        char m[160];
        snprintf(m, sizeof m, "%u of 1024 words wrong; word %u is %#x, not %#x (words 0-3: %#x %#x %#x %#x)", wrong, first, w[first],
                 first * 0x9e3779b1u + 0x1234u, w[0], w[1], w[2], w[3]);
        return fail("compute", m);
    }
    printf("compute  ok fill_id over 1024 invocations, gen %u stream, %.3f ms on the GPU\n", gpu.generation(), cb->gpuNanoseconds() / 1e6);
    return true;
}

// a 64x64 RGBA8 render target, seeded with 0xa5 so a fill that never lands shows
std::shared_ptr<Texture> probeTarget(Gpu& gpu, std::string* why) {
    TextureDesc d;
    d.format = PixelFormat::kRGBA8Unorm;
    d.width = 64;
    d.height = 64;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(gpu, d, why);
    if (t != nullptr) memset(t->contents(), 0xa5, t->buffer()->length());
    return t;
}

const uint8_t* pixelAt(const Texture& t, uint32_t x, uint32_t y) {
    return static_cast<const uint8_t*>(t.contents()) + y * t.bytesPerRow() + x * 4;
}

// the target T (its width a multiple of 4: BMP rows unpadded) as a 24-bit BMP at PATH, for pulling back over adb and looking at (rows bottom-up, BGR)
void writeBmp(const Texture& t, const char* path) {
    FILE* f = fopen(path, "wb");
    if (f == nullptr) return;
    const uint32_t W = t.width(), H = t.height(), rowBytes = W * 3, imageBytes = rowBytes * H;
    uint8_t header[54] = {};
    header[0] = 'B';
    header[1] = 'M';
    uint32_t total = 54 + imageBytes;
    memcpy(header + 2, &total, 4);
    uint32_t offset = 54;
    memcpy(header + 10, &offset, 4);
    uint32_t infoSize = 40, width = W, height = H;
    uint16_t planes = 1, bpp = 24;
    memcpy(header + 14, &infoSize, 4);
    memcpy(header + 18, &width, 4);
    memcpy(header + 22, &height, 4);
    memcpy(header + 26, &planes, 2);
    memcpy(header + 28, &bpp, 2);
    memcpy(header + 34, &imageBytes, 4);
    fwrite(header, 1, sizeof header, f);
    for (int y = int(H) - 1; y >= 0; y--) {
        for (uint32_t x = 0; x < W; x++) {
            const uint8_t* px = pixelAt(t, x, uint32_t(y));
            uint8_t bgr[3] = {px[2], px[1], px[0]};
            fwrite(bgr, 1, 3, f);
        }
    }
    fclose(f);
}

bool clearStage(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("clear", "no queue: " + why);
    auto t = probeTarget(gpu, &why);
    if (!t) return fail("clear", "no texture: " + why);
    RenderPass pass;
    pass.color0 = t.get();
    pass.load = LoadAction::kClear;
    pass.clearColor[0] = 0.25;
    pass.clearColor[1] = 0.5;
    pass.clearColor[2] = 0.75;
    pass.clearColor[3] = 1.0;
    auto cb = queue->commandBuffer();
    if (!cb->clear(pass)) return fail("clear", "refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) {
        return fail("clear", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    }
    const uint8_t want[4] = {0x40, 0x80, 0xbf, 0xff};
    for (uint32_t y = 0; y < 64; y++) {
        for (uint32_t x = 0; x < 64; x++) {
            if (memcmp(pixelAt(*t, x, y), want, 4) != 0) {
                const uint8_t* p = pixelAt(*t, x, y);
                char m[160];
                snprintf(m, sizeof m, "pixel (%u,%u) is %02x%02x%02x%02x, not 4080bfff", x, y, p[0], p[1], p[2], p[3]);
                return fail("clear", m);
            }
        }
    }
    printf("clear    ok 64x64 RGBA8 filled through the 2D engine, gen %u stream, %.3f ms on the GPU\n", gpu.generation(),
           cb->gpuNanoseconds() / 1e6);
    return true;
}

bool drawStage(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("draw", "no queue: " + why);
    auto t = probeTarget(gpu, &why);
    if (!t) return fail("draw", "no texture: " + why);
    const Program program{kernels::tri_color_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_color"};
    RenderPass pass;
    pass.color0 = t.get();
    pass.load = LoadAction::kClear;
    pass.clearColor[0] = 0.0;
    pass.clearColor[1] = 1.0;
    pass.clearColor[2] = 0.0;
    pass.clearColor[3] = 1.0;
    Draw draw;
    draw.vertexCount = 3;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    auto cb = queue->commandBuffer();
    if (!cb->draw(program, pass, draw, Bindings{}, Bindings{})) return fail("draw", "refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) {
        return fail("draw", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    }
    const uint8_t green[4] = {0x00, 0xff, 0x00, 0xff};
    uint32_t drawn = 0, x0 = 64, y0 = 64, x1 = 0, y1 = 0;
    const uint8_t* first = nullptr;
    for (uint32_t y = 0; y < 64; y++) {
        for (uint32_t x = 0; x < 64; x++) {
            if (memcmp(pixelAt(*t, x, y), green, 4) != 0) {
                if (first == nullptr) first = pixelAt(*t, x, y);
                drawn++;
                if (x < x0) x0 = x;
                if (y < y0) y0 = y;
                if (x > x1) x1 = x;
                if (y > y1) y1 = y;
            }
        }
    }
    if (drawn == 0) {
        return fail("draw", "every pixel is still the clear colour (the triangle did not land)");
    }
    writeBmp(*t, "/data/local/tmp/hakios-metal/draw.bmp");
    const uint8_t* centre = pixelAt(*t, 32, 32);
    printf("draw     ok tri_color sysmem over a clear, %u pixels drawn in (%u,%u)-(%u,%u), first %02x%02x%02x%02x centre %02x%02x%02x%02x, "
           "gen %u stream, %.3f ms on the GPU\n",
           drawn, x0, y0, x1, y1, first[0], first[1], first[2], first[3], centre[0], centre[1], centre[2], centre[3],
           gpu.generation(), cb->gpuNanoseconds() / 1e6);
    return true;
}

bool copyStage(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("copy", "no queue: " + why);
    auto t = probeTarget(gpu, &why), u = probeTarget(gpu, &why);
    if (!t || !u) return fail("copy", "no texture: " + why);
    auto* p = static_cast<uint8_t*>(t->contents());
    for (uint64_t i = 0; i < t->buffer()->length(); i++) p[i] = uint8_t(i * 7 + 3);
    auto a = newBuffer(gpu, 65536, &why), b = newBuffer(gpu, 65536, &why);
    if (!a || !b) return fail("copy", "no buffer: " + why);
    auto* pa = static_cast<uint8_t*>(a->contents());
    auto* pb = static_cast<uint8_t*>(b->contents());
    for (uint32_t i = 0; i < 65536; i++) pa[i] = uint8_t(i % 251 + 1);
    memset(pb, 0xee, 65536);
    auto cb = queue->commandBuffer();
    if (!cb->blit(*t, 0, render::BlitRect{4, 8, 16, 16}, *u, 0, render::BlitRect{20, 2, 16, 16}, false)) {
        return fail("copy", "texture copy refused: " + cb->error());
    }
    if (!cb->copy(*a, 3, *b, 1029, 20000)) return fail("copy", "buffer copy refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) {
        return fail("copy", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    }
    const auto* q = static_cast<const uint8_t*>(u->contents());
    for (uint32_t y = 0; y < 64; y++) {
        for (uint32_t x = 0; x < 64; x++) {
            const bool in = x >= 20 && x < 36 && y >= 2 && y < 18;
            const uint8_t* want = in ? p + (y - 2 + 8) * t->bytesPerRow() + (x - 20 + 4) * 4 : nullptr;
            const uint8_t seeded[4] = {0xa5, 0xa5, 0xa5, 0xa5};
            if (memcmp(q + y * u->bytesPerRow() + x * 4, in ? want : seeded, 4) != 0) {
                char m[128];
                snprintf(m, sizeof m, "texture copy: texel (%u,%u) %s", x, y, in ? "is not the source's" : "outside the rectangle changed");
                return fail("copy", m);
            }
        }
    }
    if (memcmp(pb + 1029, pa + 3, 20000) != 0) {
        uint32_t i = 0;
        while (pb[1029 + i] == pa[3 + i]) i++;
        return fail("copy", "buffer copy: byte " + std::to_string(i) + " differs");
    }
    if (pb[1028] != 0xee || pb[21029] != 0xee) return fail("copy", "buffer copy: a byte beside the range changed");
    printf("copy     ok a 16x16 texture rectangle and 20000 unaligned bytes through the 2D engine, gen %u stream, %.3f ms on the GPU\n",
           gpu.generation(), cb->gpuNanoseconds() / 1e6);
    return true;
}

bool blendStage(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("blend", "no queue: " + why);
    auto ref = probeTarget(gpu, &why), t = probeTarget(gpu, &why);
    if (!ref || !t) return fail("blend", "no target: " + why);
    Program plain{kernels::tri_color_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_color"};
    Program added = plain;
    added.blend.enabled = true;
    added.blend.srcRgb = added.blend.dstRgb = added.blend.srcAlpha = added.blend.dstAlpha = 1;   // One, One
    Draw draw;
    draw.vertexCount = 6;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    RenderPass a;
    a.color0 = ref.get();
    a.load = LoadAction::kClear;
    a.clearColor[3] = 1.0;
    RenderPass b;
    b.color0 = t.get();
    b.load = LoadAction::kClear;
    b.clearColor[0] = b.clearColor[1] = b.clearColor[2] = 0.25;
    b.clearColor[3] = 1.0;
    auto cb = queue->commandBuffer();
    if (!cb->draw(plain, a, draw, Bindings{}, Bindings{})) return fail("blend", "reference refused: " + cb->error());
    // the second draw joins the pass: the same attachments with no Clear (a draw whose pass asks for one begins a new
    // pass and clears again: render.cpp, CommandBuffer::draw)
    RenderPass joined = b;
    joined.load = LoadAction::kLoad;
    if (!cb->draw(added, b, draw, Bindings{}, Bindings{}) || !cb->draw(added, joined, draw, Bindings{}, Bindings{})) {
        return fail("blend", "refused: " + cb->error());
    }
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) {
        return fail("blend", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    }
    writeBmp(*t, "/data/local/tmp/hakios-metal/blend.bmp");
    uint32_t saturated = 0;
    for (uint32_t y = 0; y < 64; y++) {
        for (uint32_t x = 0; x < 64; x++) {
            const uint8_t *r = pixelAt(*ref, x, y), *p = pixelAt(*t, x, y);
            for (int c = 0; c < 4; c++) {
                const int want = std::min(0x40 + 2 * int(r[c]), 0xff);
                if (want == 0xff) saturated++;
                if (std::abs(int(p[c]) - want) > 2) {
                    char m[160];
                    snprintf(m, sizeof m, "pixel (%u,%u) channel %d is %02x, not %02x (0x40 + 2 x %02x)", x, y, c, p[c], want, r[c]);
                    return fail("blend", m);
                }
            }
        }
    }
    printf("blend    ok two One/One draws in one pass over a grey clear (the second joining it), every channel 0x40 + 2 x the reference (%u saturated), "
           "gen %u stream, %.3f ms on the GPU\n", saturated, gpu.generation(), cb->gpuNanoseconds() / 1e6);
    return true;
}

bool viewsStage(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("views", "no queue: " + why);
    TextureDesc d;
    d.type = TextureType::k2DArray;
    d.format = PixelFormat::kRGBA8Unorm;
    d.width = 64;
    d.height = 64;
    d.depth = 2;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(gpu, d, &why);
    if (!t) return fail("views", "no 2D array: " + why);
    const Program program{kernels::tri_color_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_color"};
    const uint8_t green[4] = {0x00, 0xff, 0x00, 0xff};
    auto layerPixel = [&](uint32_t layer, uint32_t x, uint32_t y) {
        return static_cast<const uint8_t*>(t->contents()) + layer * t->sliceBytes() + y * t->bytesPerRow() + x * 4;
    };
    auto drawnIn = [&](uint32_t layer) {
        uint32_t n = 0;
        for (uint32_t y = 0; y < 64; y++) for (uint32_t x = 0; x < 64; x++) n += memcmp(layerPixel(layer, x, y), green, 4) != 0;
        return n;
    };
    for (uint32_t views : {2u, 1u}) {
        memset(t->contents(), 0xa5, t->buffer()->length());
        RenderPass pass;
        pass.color0 = t.get();
        pass.layers = 2;
        pass.load = LoadAction::kClear;
        pass.clearColor[1] = 1.0;
        pass.clearColor[3] = 1.0;
        Draw draw;
        draw.vertexCount = 3;
        draw.views = views;
        draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
        auto cb = queue->commandBuffer();
        if (!cb->draw(program, pass, draw, Bindings{}, Bindings{})) return fail("views", "refused: " + cb->error());
        cb->commit();
        cb->waitUntilCompleted();
        if (cb->status() != CommandBuffer::kCompleted) {
            return fail("views", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
        }
        const uint32_t n0 = drawnIn(0), n1 = drawnIn(1);
        if (views == 2) {
            if (n0 == 0 || n1 == 0) return fail("views", "2 views: drawn pixels per layer " + std::to_string(n0) + " and " + std::to_string(n1) + ": both must hold the triangle");
            if (memcmp(layerPixel(0, 0, 0), layerPixel(1, 0, 0), t->sliceBytes()) != 0) return fail("views", "2 views: the two layers differ");
            printf("views    2 views: %u pixels drawn in each layer, the layers identical, %.3f ms on the GPU\n", n0, cb->gpuNanoseconds() / 1e6);
        } else {
            if (n0 == 0 || n1 != 0) return fail("views", "1 view: drawn pixels per layer " + std::to_string(n0) + " and " + std::to_string(n1) + ": layer 0 alone must hold it");
        }
    }
    printf("views    ok hardware multiview into a 2-layer target (and 1 view into layer 0 alone), gen %u stream\n", gpu.generation());
    return true;
}

bool ampStage(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("amp", "no queue: " + why);
    TextureDesc d;
    d.type = TextureType::k2DArray;
    d.width = 64;
    d.height = 64;
    d.depth = 2;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(gpu, d, &why);
    if (!t) return fail("amp", "no 2D array: " + why);
    memset(t->contents(), 0xa5, t->buffer()->length());
    const Program program{kernels::tri_amp_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_amp"};
    RenderPass pass;
    pass.color0 = t.get();
    pass.layers = 2;
    pass.load = LoadAction::kClear;
    pass.clearColor[1] = 1.0;
    pass.clearColor[3] = 1.0;
    Draw draw;
    draw.vertexCount = 3;
    draw.views = 2;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    auto cb = queue->commandBuffer();
    if (!cb->draw(program, pass, draw, Bindings{}, Bindings{})) return fail("amp", "refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) return fail("amp", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    const uint8_t green[4] = {0x00, 0xff, 0x00, 0xff}, want[2][4] = {{0xff, 0x00, 0x00, 0xff}, {0x00, 0x00, 0xff, 0xff}};
    uint32_t drawn[2] = {};
    for (uint32_t layer = 0; layer < 2; layer++) {
        for (uint32_t y = 0; y < 64; y++) {
            for (uint32_t x = 0; x < 64; x++) {
                const uint8_t* p = static_cast<const uint8_t*>(t->contents()) + layer * t->sliceBytes() + y * t->bytesPerRow() + x * 4;
                if (memcmp(p, green, 4) == 0) continue;
                drawn[layer]++;
                if (memcmp(p, want[layer], 4) != 0) {
                    char m[160];
                    snprintf(m, sizeof m, "layer %u pixel (%u,%u) is %02x%02x%02x%02x, not %02x%02x%02x%02x", layer, x, y, p[0], p[1], p[2], p[3],
                             want[layer][0], want[layer][1], want[layer][2], want[layer][3]);
                    return fail("amp", m);
                }
            }
        }
    }
    if (drawn[0] == 0 || drawn[1] == 0) return fail("amp", "a layer holds no triangle: " + std::to_string(drawn[0]) + " and " + std::to_string(drawn[1]));
    // one view: the VS still reads its view register, which must hold 0 (red) with multiview off
    {
        Draw one = draw;
        one.views = 1;
        memset(t->contents(), 0xa5, t->buffer()->length());
        auto cb1 = queue->commandBuffer();
        if (!cb1->draw(program, pass, one, Bindings{}, Bindings{})) return fail("amp", "1 view refused: " + cb1->error());
        cb1->commit();
        cb1->waitUntilCompleted();
        if (cb1->status() != CommandBuffer::kCompleted) return fail("amp", "1 view: status " + std::to_string(int(cb1->status())) + ": " + cb1->error());
        uint32_t red = 0, other = 0;
        for (uint32_t y = 0; y < 64; y++) {
            for (uint32_t x = 0; x < 64; x++) {
                const uint8_t* p = static_cast<const uint8_t*>(t->contents()) + y * t->bytesPerRow() + x * 4;
                if (memcmp(p, green, 4) == 0) continue;
                if (memcmp(p, want[0], 4) == 0) red++; else other++;
            }
        }
        if (red == 0 || other != 0) {
            return fail("amp", "1 view: " + std::to_string(red) + " red pixels and " + std::to_string(other) + " others in layer 0 (the view register is not 0)");
        }
    }
    printf("amp      ok [[amplification_id]] in the VS: layer 0's %u pixels red, layer 1's %u blue, gen %u stream, %.3f ms on the GPU\n", drawn[0],
           drawn[1], gpu.generation(), cb->gpuNanoseconds() / 1e6);
    return true;
}

bool ampFsStage(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("ampfs", "no queue: " + why);
    TextureDesc d;
    d.type = TextureType::k2DArray;
    d.width = 64;
    d.height = 64;
    d.depth = 2;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(gpu, d, &why);
    if (!t) return fail("ampfs", "no 2D array: " + why);
    const Program program{kernels::tri_color_vs_air, kernels::tri_amp_fs_air, Linkage{}, "tri_amp_fs"};
    RenderPass pass;
    pass.color0 = t.get();
    pass.layers = 2;
    pass.load = LoadAction::kClear;   // transparent black: a drawn pixel is one whose alpha is 0xff
    Draw draw;
    draw.vertexCount = 3;
    draw.views = 2;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    // per layer: pixels drawn, of them pure blue, of them with red past 0x80
    struct Count { uint32_t drawn, blue, red; };
    auto count = [&](uint32_t layer) {
        Count c{};
        for (uint32_t y = 0; y < 64; y++) {
            for (uint32_t x = 0; x < 64; x++) {
                const uint8_t* p = static_cast<const uint8_t*>(t->contents()) + layer * t->sliceBytes() + y * t->bytesPerRow() + x * 4;
                if (p[3] != 0xff) continue;
                c.drawn++;
                if (p[0] == 0 && p[1] == 0 && p[2] == 0xff) c.blue++;
                if (p[0] > 0x80) c.red++;
            }
        }
        return c;
    };
    memset(t->contents(), 0xa5, t->buffer()->length());
    auto cb = queue->commandBuffer();
    if (!cb->draw(program, pass, draw, Bindings{}, Bindings{})) return fail("ampfs", "refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) return fail("ampfs", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    const Count l0 = count(0), l1 = count(1);
    char m[200];
    if (l0.drawn == 0 || l0.drawn != l1.drawn || l1.blue != l1.drawn || l0.red == 0) {
        snprintf(m, sizeof m, "layer 0: %u drawn, %u blue, %u red; layer 1: %u drawn, %u blue (want layer 1 all blue, layer 0 the VS's colours)",
                 l0.drawn, l0.blue, l0.red, l1.drawn, l1.blue);
        return fail("ampfs", m);
    }
    // one view: the FS's view must read 0 -- the VS's colours, not blue
    Draw one = draw;
    one.views = 1;
    memset(t->contents(), 0xa5, t->buffer()->length());
    auto cb1 = queue->commandBuffer();
    if (!cb1->draw(program, pass, one, Bindings{}, Bindings{})) return fail("ampfs", "1 view refused: " + cb1->error());
    cb1->commit();
    cb1->waitUntilCompleted();
    if (cb1->status() != CommandBuffer::kCompleted) return fail("ampfs", "1 view: status " + std::to_string(int(cb1->status())) + ": " + cb1->error());
    const Count one0 = count(0);
    if (one0.drawn != l0.drawn || one0.red == 0) {
        snprintf(m, sizeof m, "1 view: layer 0 %u drawn, %u blue, %u red (want %u drawn in the VS's colours)", one0.drawn, one0.blue, one0.red, l0.drawn);
        return fail("ampfs", m);
    }
    printf("ampfs    ok [[amplification_id]] in the FS: layer 0's %u pixels in the VS's colours (%u red), layer 1's all blue; 1 view the colours too, %.3f ms on the GPU\n",
           l0.drawn, l0.red, cb->gpuNanoseconds() / 1e6);
    return true;
}

bool zViewsRun(Gpu& gpu, uint32_t L) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("zviews", "no queue: " + why);
    TextureDesc d;
    d.type = TextureType::k2DArray;
    d.width = 64;
    d.height = 64;
    d.depth = 2;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto t = Texture::make(gpu, d, &why);
    if (!t) return fail("zviews", "no 2D array: " + why);
    TextureDesc zd = d;
    zd.format = PixelFormat::kDepth32Float;
    zd.usage = kTextureUsageRenderTarget;
    auto z = Texture::make(gpu, zd, &why);
    if (!z) return fail("zviews", "no depth array: " + why);
    memset(t->contents(), 0xa5, t->buffer()->length());
    memset(z->contents(), 0xa5, z->buffer()->length());
    const Program amp{kernels::tri_amp_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_amp"};
    const Program plain{kernels::tri_color_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_color"};
    RenderPass pass;
    pass.color0 = t.get();
    pass.layers = L;
    pass.load = LoadAction::kClear;
    pass.clearColor[1] = 1.0;
    pass.clearColor[3] = 1.0;
    pass.depth = z.get();
    pass.depthLoad = LoadAction::kClear;
    pass.depthStore = StoreAction::kStore;
    pass.clearDepth = 1.0;
    Draw draw;
    draw.vertexCount = 3;
    draw.views = L;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    draw.depth = DepthState{1, true};   // Less, write
    auto cb = queue->commandBuffer();
    if (!cb->draw(amp, pass, draw, Bindings{}, Bindings{})) return fail("zviews", "refused: " + cb->error());
    RenderPass join = pass;   // the second draw joins the pass: Load, not a Clear that would begin another
    join.load = LoadAction::kLoad;
    join.depthLoad = LoadAction::kLoad;
    if (!cb->draw(plain, join, draw, Bindings{}, Bindings{})) return fail("zviews", "second draw refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) return fail("zviews", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    const uint8_t green[4] = {0x00, 0xff, 0x00, 0xff}, want[2][4] = {{0xff, 0x00, 0x00, 0xff}, {0x00, 0x00, 0xff, 0xff}};
    uint32_t drawn[2] = {};
    char m[200];
    for (uint32_t layer = 0; layer < L; layer++) {
        for (uint32_t y = 0; y < 64; y++) {
            for (uint32_t x = 0; x < 64; x++) {
                const uint8_t* p = static_cast<const uint8_t*>(t->contents()) + layer * t->sliceBytes() + y * t->bytesPerRow() + x * 4;
                if (memcmp(p, green, 4) == 0) continue;
                drawn[layer]++;
                if (memcmp(p, want[layer], 4) != 0) {
                    snprintf(m, sizeof m, "layer %u pixel (%u,%u) is %02x%02x%02x%02x, not %02x%02x%02x%02x (the second draw passed the depth test?)", layer, x, y,
                             p[0], p[1], p[2], p[3], want[layer][0], want[layer][1], want[layer][2], want[layer][3]);
                    return fail("zviews", m);
                }
            }
        }
    }
    // (the whole triangle: 2016 pixels, as the draw stage counts it without depth -- a depth test reading what the Clear did
    // not leave there drops pixels, as a 740 depth buffer without its TILEMODE did)
    if (drawn[0] != 2016 || (L == 2 && drawn[0] != drawn[1])) return fail("zviews", "layers drew " + std::to_string(drawn[0]) + " and " + std::to_string(drawn[1]) + " pixels");
    // the depth planes (tiled: positions scrambled, counts kept): as many 0.0 as pixels drawn, the rest of 64x64 1.0
    for (uint32_t layer = 0; layer < L; layer++) {
        const auto* f = reinterpret_cast<const float*>(static_cast<const uint8_t*>(z->contents()) + layer * z->sliceBytes());
        uint32_t zeros = 0, ones = 0;
        for (uint64_t i = 0; i < z->sliceBytes() / 4; i++) {
            if (f[i] == 0.0f) zeros++;
            else if (f[i] == 1.0f) ones++;
        }
        if (zeros != drawn[layer] || ones < 64 * 64 - drawn[layer]) {
            snprintf(m, sizeof m, "%u layer(s): depth layer %u: %u at 0.0 and %u at 1.0 (want %u and at least %u)", L, layer, zeros, ones, drawn[layer], 64 * 64 - drawn[layer]);
            return fail("zviews", m);
        }
    }
    printf("zviews   ok a %u-layer depth array in a %u-view pass: %u pixels a layer at depth 0, the second draw refused by Less in both, %.3f ms on the GPU\n",
           L, L, drawn[0], cb->gpuNanoseconds() / 1e6);
    return true;
}

// one layer and one view first (the depth attachment on the A7XX at all), then two
bool zViewsStage(Gpu& gpu) { return zViewsRun(gpu, 1) && zViewsRun(gpu, 2); }

bool stencilViewsStage(Gpu& gpu) {
    const char* stage = "sviews";
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail(stage, why);
    TextureDesc desc;
    desc.type = TextureType::k2DArray;
    desc.width = desc.height = 64;
    desc.depth = 2;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto color = Texture::make(gpu, desc, &why);
    desc.depth = 3;
    desc.format = PixelFormat::kDepth32FloatStencil8;
    auto zs = Texture::make(gpu, desc, &why);
    if (!color || !zs) return fail(stage, why);
    memset(zs->contents(), 0xa5, zs->buffer()->length());
    const Program amp{kernels::tri_amp_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_amp"};
    const Program plain{kernels::tri_color_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_color"};
    RenderPass pass;
    pass.color0 = color.get();
    pass.layers = 2;
    pass.load = LoadAction::kClear;
    pass.clearColor[1] = pass.clearColor[3] = 1.0;
    pass.depth = pass.stencil = zs.get();
    pass.depthSlice = 1;
    pass.depthLoad = pass.stencilLoad = LoadAction::kClear;
    pass.depthStore = pass.stencilStore = StoreAction::kStore;
    pass.clearDepth = 1.0;
    pass.clearStencil = 0x35;
    Draw draw;
    draw.vertexCount = 3;
    draw.views = 2;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    draw.stencil.enabled = true;
    draw.stencil.front.compare = draw.stencil.back.compare = 2; // Equal.
    draw.stencil.front.pass = draw.stencil.back.pass = 3;       // IncrementClamp.
    draw.stencil.frontReference = draw.stencil.backReference = pass.clearStencil;
    auto cb = queue->commandBuffer();
    if (!cb->draw(amp, pass, draw, Bindings{}, Bindings{})) return fail(stage, cb->error());
    pass.load = pass.depthLoad = pass.stencilLoad = LoadAction::kLoad;
    if (!cb->draw(plain, pass, draw, Bindings{}, Bindings{})) return fail(stage, cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted || cb->counts().passes != 1) return fail(stage, "layered stencil pass did not complete: " + cb->error());
    const auto* zsBytes = static_cast<const uint8_t*>(zs->contents());
    if (!std::all_of(zsBytes, zsBytes + zs->sliceBytes(), [](uint8_t x) { return x == 0xa5; })) return fail(stage, "depth/stencil slice zero was modified");
    const uint8_t green[] = {0, 0xff, 0, 0xff}, expected[2][4] = {{0xff, 0, 0, 0xff}, {0, 0, 0xff, 0xff}};
    for (uint32_t view = 0; view < 2; view++) {
        uint32_t drawn = 0;
        const auto* layer = static_cast<const uint8_t*>(color->contents()) + view * color->sliceBytes();
        for (uint32_t y = 0; y < desc.height; y++) {
            for (uint32_t x = 0; x < desc.width; x++) {
                const auto* pixel = layer + y * color->bytesPerRow() + 4 * x;
                if (memcmp(pixel, green, 4) == 0) continue;
                if (memcmp(pixel, expected[view], 4) != 0) return fail(stage, "the second draw passed the stencil test in view " + std::to_string(view));
                drawn++;
            }
        }
        const auto* stencil = zsBytes + (view + 1) * zs->sliceBytes() + zs->stencilOffset();
        const auto increments = std::count(stencil, stencil + zs->stencilPlaneBytes(), uint8_t(0x36));
        const auto cleared = std::count(stencil, stencil + zs->stencilPlaneBytes(), uint8_t(0x35));
        if (drawn != 2016 || increments != 2016 || cleared != 2080) {
            return fail(stage, "view " + std::to_string(view) + " drew " + std::to_string(drawn) + ", updated " +
                               std::to_string(increments) + " and left " + std::to_string(cleared) + " stencil values at the clear");
        }
    }
    printf("%-8s ok 2016 stencil increments in each of two views, slice zero preserved\n", stage);
    return true;
}

bool gmemRun(Gpu& gpu, bool binning) {
    const char* stage = binning ? "binning" : "gmem";
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail(stage, "no queue: " + why);
    const uint32_t W = 1920, H = 1080;
    TextureDesc d;
    d.width = W;
    d.height = H;
    d.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto tiled = Texture::make(gpu, d, &why);
    auto plain = tiled ? Texture::make(gpu, d, &why) : nullptr;
    if (!tiled || !plain) return fail(stage, "no target: " + why);
    memset(tiled->contents(), 0xa5, tiled->buffer()->length());
    memset(plain->contents(), 0x5a, plain->buffer()->length());
    const Program program{kernels::tri_color_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_color"};
    double ms[2] = {};
    // (k 0 and 1: the Clear and the triangle, in GMEM and in sysmem; 2 and 3: a pass that loads each and draws the triangle
    // again, smaller and to the right -- what the tiles load must be what the first pass stored)
    for (int k = 0; k < 4; k++) {
        RenderPass pass;
        pass.color0 = k % 2 == 0 ? tiled.get() : plain.get();
        pass.load = k < 2 ? LoadAction::kClear : LoadAction::kLoad;
        pass.clearColor[1] = 1.0;
        pass.clearColor[3] = 1.0;
        Draw draw;
        draw.vertexCount = 3;
        draw.viewport = k < 2 ? Viewport{0, 0, double(W), double(H), 0, 1} : Viewport{double(W) / 2, double(H) / 4, double(W) / 3, double(H) / 2, 0, 1};
        auto cb = queue->commandBuffer();
        cb->setGmem(k % 2 == 0);
        cb->setGmemBinning(binning && k % 2 == 0);
        if (binning) cb->setGmemOff(CommandBuffer::kGmemWholeArea);
        if (!cb->draw(program, pass, draw, Bindings{}, Bindings{})) return fail(stage, std::string(k % 2 == 0 ? "GMEM" : "sysmem") + " draw refused: " + cb->error());
        if (binning && k < 2) {
            pass.load = LoadAction::kLoad;
            draw.viewport = Viewport{64, 64, 256, 256, 0, 1};
            if (!cb->draw(program, pass, draw, Bindings{}, Bindings{})) return fail(stage, "second draw refused: " + cb->error());
        }
        cb->commit();
        cb->waitUntilCompleted();
        if (cb->status() != CommandBuffer::kCompleted) {
            return fail(stage, std::string(k % 2 == 0 ? "GMEM" : "sysmem") + " status " + std::to_string(int(cb->status())) + ": " + cb->error());
        }
        const auto& c = cb->counts();
        if (k % 2 == 0 && (c.gmemPasses != 1 || c.tiles == 0)) {
            return fail(stage, "pass " + std::to_string(k / 2) + " went " + std::to_string(c.gmemPasses) + " GMEM passes of " + std::to_string(c.tiles) + " tiles: " + cb->gmemRefusal());
        }
        if (k == 0 && c.tiles != 4) return fail(stage, "the cleared pass used " + std::to_string(c.tiles) + " tiles instead of 4");
        if (c.binnedPasses != uint32_t(binning && k % 2 == 0)) return fail(stage, "unexpected binned pass count: " + std::to_string(c.binnedPasses));
        if (binning && !queue->binningOk()) return fail(stage, "visibility stream overflow");
        if (k < 2) ms[k] = cb->gpuNanoseconds() / 1e6;
    }
    uint32_t differ = 0, drawn = 0, firstX = 0, firstY = 0;
    const uint8_t green[4] = {0x00, 0xff, 0x00, 0xff};
    for (uint32_t y = 0; y < H; y++) {
        const uint8_t* a = static_cast<const uint8_t*>(tiled->contents()) + y * tiled->bytesPerRow();
        const uint8_t* b = static_cast<const uint8_t*>(plain->contents()) + y * plain->bytesPerRow();
        for (uint32_t x = 0; x < W; x++) {
            if (memcmp(b + 4 * x, green, 4) != 0) drawn++;
            if (memcmp(a + 4 * x, b + 4 * x, 4) != 0 && differ++ == 0) firstX = x, firstY = y;
        }
    }
    if (!binning) writeBmp(*tiled, "/data/local/tmp/hakios-metal/gmem.bmp");
    if (drawn == 0) return fail(stage, "the sysmem reference drew nothing");
    if (differ != 0) {
        const uint8_t* a = static_cast<const uint8_t*>(tiled->contents()) + firstY * tiled->bytesPerRow() + 4 * firstX;
        const uint8_t* b = static_cast<const uint8_t*>(plain->contents()) + firstY * plain->bytesPerRow() + 4 * firstX;
        char m[200];
        snprintf(m, sizeof m, "%u of %u pixels differ from sysmem; the first (%u,%u) %02x%02x%02x%02x against %02x%02x%02x%02x", differ, W * H, firstX, firstY,
                 a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
        return fail(stage, m);
    }
    printf("%-8s ok 1920x1080 drawn in 4 %sGMEM tiles, then loaded and drawn again: every pixel matches sysmem (%u drawn), %.3f ms in GMEM against %.3f in sysmem\n",
           stage, binning ? "binned " : "", drawn, ms[0], ms[1]);
    return true;
}

bool gmemStage(Gpu& gpu) { return gmemRun(gpu, false); }
bool binningStage(Gpu& gpu) { return gmemRun(gpu, true); }

bool gmemDepthRun(Gpu& gpu, uint32_t samples) {
    const char* stage = "gmem-z";
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail(stage, why);
    TextureDesc desc;
    desc.width = 768;
    desc.height = 512;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto output = Texture::make(gpu, desc, &why);
    auto reference = Texture::make(gpu, desc, &why);
    if (samples > 1) desc.type = TextureType::k2DMultisample;
    desc.samples = samples;
    auto color = samples > 1 ? Texture::make(gpu, desc, &why) : nullptr;
    desc.format = PixelFormat::kDepth32Float;
    auto depth = Texture::make(gpu, desc, &why);
    if (!output || !reference || !depth || (samples > 1 && !color)) return fail(stage, why);
    Program first{kernels::tri_color_vs_air, kernels::tri_color_fs_air, Linkage{}, "tri_color"};
    Program second{kernels::tri_flat_vs_air, kernels::tri_flat_fs_air, Linkage{}, "tri_flat"};
    first.samples = second.samples = samples;
    for (bool tiled : {false, true}) {
        RenderPass pass;
        const Texture* target = tiled ? output.get() : reference.get();
        pass.color0 = samples > 1 ? color.get() : target;
        if (samples > 1) {
            pass.resolve = target;
            pass.store = StoreAction::kDontCare;
        }
        pass.load = LoadAction::kClear;
        pass.clearColor[3] = 1.0;
        pass.depth = depth.get();
        pass.depthLoad = LoadAction::kClear;
        pass.depthStore = StoreAction::kDontCare;
        pass.clearDepth = 1.0;
        Draw draw;
        draw.vertexCount = 3;
        draw.viewport = Viewport{0, 0, double(desc.width), double(desc.height), 0, 1};
        draw.depth = DepthState{1, true};
        auto cb = queue->commandBuffer();
        cb->setGmem(tiled);
        if (!cb->draw(first, pass, draw, Bindings{}, Bindings{})) return fail(stage, cb->error());
        pass.load = pass.depthLoad = LoadAction::kLoad;
        if (!cb->draw(second, pass, draw, Bindings{}, Bindings{})) return fail(stage, cb->error());
        cb->commit();
        cb->waitUntilCompleted();
        if (cb->status() != CommandBuffer::kCompleted) return fail(stage, cb->error());
        if (cb->counts().passes != 1 || cb->counts().gmemPasses != uint32_t(tiled)) return fail(stage, "unexpected pass count: " + cb->gmemRefusal());
        if (tiled && cb->counts().tiles < 2) return fail(stage, "expected a multi-tile depth pass");
    }
    uint32_t different = 0, colorful = 0, tiledColorful = 0, rejectedColor = 0;
    char detail[120] = {};
    const uint8_t flat[] = {0x20, 0x40, 0x80, 0xff};
    for (uint32_t y = 0; y < desc.height; y++) {
        const auto* a = static_cast<const uint8_t*>(output->contents()) + y * output->bytesPerRow();
        const auto* b = static_cast<const uint8_t*>(reference->contents()) + y * reference->bytesPerRow();
        for (uint32_t x = 0; x < desc.width; x++, a += 4, b += 4) {
            if (std::abs(int(a[0]) - b[0]) > 1 || std::abs(int(a[1]) - b[1]) > 1 || std::abs(int(a[2]) - b[2]) > 1 || a[3] != b[3]) {
                if (different++ == 0) snprintf(detail, sizeof detail, "first mismatch at (%u,%u): %02x%02x%02x%02x vs %02x%02x%02x%02x",
                                               x, y, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
            }
            if (b[0] || b[1] || b[2]) colorful++;
            if (a[0] || a[1] || a[2]) tiledColorful++;
            if (memcmp(b, flat, 4) == 0) rejectedColor++;
        }
    }
    if (different != 0 || colorful == 0 || rejectedColor != 0) {
        return fail(stage, std::to_string(samples) + "x: " + std::to_string(different) + " pixels differ, " +
                               std::to_string(tiledColorful) + "/" + std::to_string(colorful) + " pixels drawn, " +
                               std::to_string(rejectedColor) + " reference pixels of the rejected draw's color. " + detail);
    }
    printf("%-8s ok %ux depth test and color store match sysmem (%u drawn)\n", stage, samples, colorful);
    return true;
}

bool gmemDepthStage(Gpu& gpu) {
    bool ok = true;
    for (uint32_t samples : {1u, 2u, 4u}) ok = gmemDepthRun(gpu, samples) && ok;
    return ok;
}

bool gmemFetchRun(Gpu& gpu, const Program& p, const char* stage) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail(stage, why);
    TextureDesc desc;
    desc.width = desc.height = 1024;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto output = Texture::make(gpu, desc, &why);
    if (!output) return fail(stage, why);
    RenderPass pass;
    std::shared_ptr<Texture> color;
    if (p.samples > 1) {
        desc.type = TextureType::k2DMultisample;
        desc.samples = p.samples;
        color = Texture::make(gpu, desc, &why);
        if (!color) return fail(stage, why);
        pass.resolve = output.get();
        pass.store = StoreAction::kDontCare;
    }
    pass.color0 = color ? color.get() : output.get();
    pass.load = LoadAction::kClear;
    pass.clearColor[0] = 0.25;
    pass.clearColor[1] = 0.5;
    pass.clearColor[2] = 0.75;
    pass.clearColor[3] = 1.0;
    Draw draw;
    draw.vertexCount = 6;
    draw.viewport = Viewport{0, 0, double(desc.width), double(desc.height), 0, 1};
    auto cb = queue->commandBuffer();
    cb->setGmem(true);
    if (!cb->draw(p, pass, draw, Bindings{}, Bindings{})) return fail(stage, cb->error());
    pass.load = LoadAction::kLoad;
    if (!cb->draw(p, pass, draw, Bindings{}, Bindings{})) return fail(stage, cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) return fail(stage, cb->error());
    if (cb->counts().gmemPasses != 1 || cb->counts().passes != 1 || cb->counts().tiles < 2) return fail(stage, "expected one multi-tile GMEM pass");
    const uint8_t expected[] = {0xbf, 0x40, 0x80, 0xff};
    for (uint32_t y = 0; y < desc.height; y++) {
        const auto* row = static_cast<const uint8_t*>(output->contents()) + y * output->bytesPerRow();
        for (uint32_t x = 0; x < desc.width; x++) {
            const uint8_t* pixel = row + 4 * x;
            if (memcmp(pixel, expected, 4) != 0) {
                char message[100];
                snprintf(message, sizeof message, "pixel (%u,%u) is %02x%02x%02x%02x, expected bf4080ff", x, y, pixel[0], pixel[1], pixel[2], pixel[3]);
                return fail(stage, message);
            }
        }
    }
    printf("%-8s ok two dependent fetches at %ux across %u tiles\n", stage, p.samples, cb->counts().tiles);
    return true;
}

bool gmemFetchStage(Gpu& gpu) {
    const Program p{kernels::tri_flat_vs_air, kernels::tri_fb_fs_air, Linkage{}, "tri_fb"};
    return gmemFetchRun(gpu, p, "gmem-fb");
}

bool mesaFetchStage(Gpu& gpu) {
    const char* stage = "mesa-fb";
    if (!hasCompiler()) return fail(stage, "build the probe with MESA=1");
    std::string why;
    std::shared_ptr<CompiledStage> vs = compileStage(kernels::tri_flat_vs_bc, kernels::tri_flat_vs_bc_size, &why);
    if (!vs) return fail(stage, why);
    std::shared_ptr<CompiledStage> fs = compileStage(kernels::tri_fb_fs_bc, kernels::tri_fb_fs_bc_size, &why, {}, 0, nullptr, 4);
    if (!fs) return fail(stage, why);
    auto linked = linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why);
    if (!linked) return fail(stage, why);
    linked->program.samples = 4;
    return gmemFetchRun(gpu, linked->program, stage);
}

bool stereoStage(Gpu& gpu) {
    using namespace kernels;
    std::string why;
    std::shared_ptr<CompiledStage> vs = compileStage(tri_flat_vs_bc, tri_flat_vs_bc_size, &why);
    if (!vs) return fail("stereo", why);
    std::shared_ptr<CompiledStage> fs = compileStage(stereo_fs_bc, stereo_fs_bc_size, &why);
    if (!fs) return fail("stereo", why);
    auto program = linkProgram(vs, fs, PixelFormat::kRGBA8Unorm, &why);
    if (!program) return fail("stereo", why);
    return stereoPass(gpu, program->program, why) || fail("stereo", why);
}

bool texStage(Gpu& gpu) {
    std::string why;
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return fail("tex", "no queue: " + why);
    auto t = probeTarget(gpu, &why);
    if (!t) return fail("tex", "no target: " + why);
    TextureDesc sd;
    sd.format = PixelFormat::kRGBA8Unorm;
    sd.width = 4;
    sd.height = 4;
    sd.usage = kTextureUsageRead;
    auto src = Texture::make(gpu, sd, &why);
    if (!src) return fail("tex", "no source texture: " + why);
    // texel (i, j): red i*64+32, green j*64+32, blue 0x80: sixteen colours, none of them the clear's
    uint8_t texels[16][4];
    for (uint32_t j = 0; j < 4; j++) {
        for (uint32_t i = 0; i < 4; i++) {
            uint8_t* p = static_cast<uint8_t*>(src->contents()) + j * src->bytesPerRow() + i * 4;
            p[0] = uint8_t(i * 64 + 32);
            p[1] = uint8_t(j * 64 + 32);
            p[2] = 0x80;
            p[3] = 0xff;
            memcpy(texels[j * 4 + i], p, 4);
        }
    }
    Sampler smp;
    if (!makeSampler(SamplerDesc{}, &smp, &why)) return fail("tex", "no sampler: " + why);
    const Program program{kernels::tri_color_vs_air, kernels::tri_tex_fs_air, Linkage{}, "tri_tex"};
    RenderPass pass;
    pass.color0 = t.get();
    pass.load = LoadAction::kClear;
    pass.clearColor[1] = 1.0;
    pass.clearColor[3] = 1.0;
    Draw draw;
    draw.vertexCount = 6;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    Bindings fsb;
    fsb.textures = {src.get()};
    fsb.samplers = {&smp};
    auto cb = queue->commandBuffer();
    if (!cb->draw(program, pass, draw, Bindings{}, fsb)) return fail("tex", "refused: " + cb->error());
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) {
        return fail("tex", "status " + std::to_string(int(cb->status())) + ": " + cb->error());
    }
    writeBmp(*t, "/data/local/tmp/hakios-metal/tex.bmp");
    uint32_t seen = 0;
    for (uint32_t y = 0; y < 64; y++) {
        for (uint32_t x = 0; x < 64; x++) {
            const uint8_t* p = pixelAt(*t, x, y);
            int k = -1;
            for (int n = 0; n < 16; n++) if (memcmp(p, texels[n], 4) == 0) k = n;
            if (k < 0) {
                char m[160];
                snprintf(m, sizeof m, "pixel (%u,%u) is %02x%02x%02x%02x, no texel's colour", x, y, p[0], p[1], p[2], p[3]);
                return fail("tex", m);
            }
            seen |= 1u << k;
        }
    }
    // the coordinate is tri_color's (red, green), and red + green + blue = 1 across the triangle: only texels with
    // i + j <= 3 are reachable, and nearest/clamp must reach every one of them (ten)
    uint32_t reachable = 0;
    for (uint32_t j = 0; j < 4; j++) for (uint32_t i = 0; i + j <= 3; i++) reachable |= 1u << (j * 4 + i);
    const int distinct = __builtin_popcount(seen);
    if (seen != reachable) {
        char m[96];
        snprintf(m, sizeof m, "texels seen %04x, not the reachable %04x", seen, reachable);
        return fail("tex", m);
    }
    printf("tex      ok 64x64 quad sampling a 4x4 texture at a varying, %d of 16 texels seen, gen %u stream, %.3f ms on the GPU\n",
           distinct, gpu.generation(), cb->gpuNanoseconds() / 1e6);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
#ifdef HAKIOS_METAL_MESA
    // Mesa's ir3 disk cache discovers its build ID through dladdr, which fails in the static Android probe.
    const char* ir3Debug = getenv("IR3_SHADER_DEBUG");
    const std::string debugFlags = ir3Debug && *ir3Debug ? std::string(ir3Debug) + ",nocache" : "nocache";
    if (setenv("IR3_SHADER_DEBUG", debugFlags.c_str(), 1) != 0) {
        fprintf(stderr, "kgsl-probe: could not disable Mesa's disk cache\n");
        return 2;
    }
#endif
    std::string why;
    auto t = openKgslGpu(&why);
    if (!t) {
        fprintf(stderr, "kgsl-probe: %s\n", why.c_str());
        return 2;
    }
    Gpu gpu(std::move(t));
    if (!selectCompilerChip(gpu.chipId())) {
        fprintf(stderr, "kgsl-probe: unsupported GPU %#x\n", gpu.chipId());
        return 2;
    }
    struct Stage { const char* name; bool (*fn)(Gpu&); bool needsCompiler = false; };
    const Stage stages[] = {
        {"params", params}, {"write", memWrite}, {"memcpy", memCopy}, {"blit", blit}, {"compute", fillId},
        {"clear", clearStage}, {"draw", drawStage}, {"copy", copyStage}, {"blend", blendStage}, {"tex", texStage},
        {"views", viewsStage}, {"amp", ampStage}, {"ampfs", ampFsStage}, {"zviews", zViewsStage},
        {"gmem", gmemStage}, {"binning", binningStage}, {"gmem-z", gmemDepthStage}, {"gmem-fb", gmemFetchStage},
        {"sviews", stencilViewsStage}, {"mesa-fb", mesaFetchStage, true}, {"stereo", stereoStage, true},
    };
    std::vector<const Stage*> chosen;
    for (int i = 1; i < argc; i++) {
        for (const Stage& s : stages) if (!strcmp(argv[i], s.name)) chosen.push_back(&s);
    }
    if (chosen.empty()) {
        for (const Stage& s : stages) {
            if (!s.needsCompiler || hasCompiler()) chosen.push_back(&s);
        }
    }
    signal(SIGALRM, watchdog);
    int failed = 0;
    for (const Stage* s : chosen) {
        g_stage = s->name;
        alarm(15);
        if (!s->fn(gpu)) failed++;
        alarm(0);
    }
    return failed ? 1 : 0;
}
