// Shared pixel check for a two-eye composite on KGSL and in the XNU guest.
#pragma once
#include <cstdio>
#include <cstring>
#include "hakios-metal/command.hpp"
#include "hakios-metal/texture.hpp"

namespace hakios::metal {
// EYES_OUT, when given, gets the rendered 2-layer target
inline bool stereoPass(Gpu& gpu, const Program& program, std::string& why, std::shared_ptr<Texture>* eyesOut = nullptr) {
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return false;
    TextureDesc desc;
    desc.width = 8;
    desc.height = 4;
    desc.usage = kTextureUsageRead;
    auto atlas = Texture::make(gpu, desc, &why);
    if (!atlas) return false;
    for (unsigned y = 0; y < 4; ++y) {
        for (unsigned x = 0; x < 8; ++x) {
            const uint8_t rgba[] = {uint8_t(16 + 30*x), uint8_t(24 + 48*y), uint8_t(x < 4 ? 64 : 192), 255};
            memcpy(static_cast<uint8_t*>(atlas->contents()) + y*atlas->bytesPerRow() + 4*x, rgba, 4);
        }
    }
    Sampler sampler;
    if (!makeSampler(SamplerDesc{}, &sampler, &why)) return false;
    desc.width = desc.height = 64;
    desc.type = TextureType::k2DArray;
    desc.depth = 2;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto eyes = Texture::make(gpu, desc, &why);
    if (!eyes) return false;
    RenderPass pass;
    pass.color0 = eyes.get();
    pass.layers = 2;
    pass.load = LoadAction::kClear;
    Draw draw;
    draw.views = 2;
    draw.vertexCount = 6;
    draw.viewport = Viewport{0, 0, 64, 64, 0, 1};
    Bindings bindings;
    bindings.textures = {atlas.get()};
    bindings.samplers = {&sampler};
    auto cb = queue->commandBuffer();
    if (!cb->draw(program, pass, draw, {}, bindings)) { why = cb->error(); return false; }
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) { why = cb->error(); return false; }
    for (unsigned eye = 0; eye < 2; ++eye) {
        for (unsigned y = 0; y < 64; ++y) {
            for (unsigned x = 0; x < 64; ++x) {
                const auto* expected = static_cast<uint8_t*>(atlas->contents()) + (y/16)*atlas->bytesPerRow() + (eye*4 + x/16)*4;
                const auto* actual = static_cast<uint8_t*>(eyes->contents()) + eye*eyes->sliceBytes() + y*eyes->bytesPerRow() + 4*x;
                if (memcmp(expected, actual, 4)) {
                    char detail[160];
                    snprintf(detail, sizeof detail, "eye %u pixel (%u,%u) got %u,%u,%u,%u expected %u,%u,%u,%u",
                             eye, x, y, actual[0], actual[1], actual[2], actual[3], expected[0], expected[1], expected[2], expected[3]);
                    why = detail;
                    return false;
                }
            }
        }
    }
    if (eyesOut) *eyesOut = eyes;
    printf("stereo   ok chip %#x, stereo atlas composite, 4096 exact pixels per eye\n", gpu.chipId());
    return true;
}
} // namespace hakios::metal
