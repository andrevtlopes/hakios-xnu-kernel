// A visionOS executable for the HakiOS guest. Open the public device, then run
// the same offscreen pass as kgsl-probe with offline FD740v3 shader fixtures,
// and put the two eyes side by side on the display.
#include "hakios-metal/a7xx.hpp"
#include "hakios-metal/hakios_metal.h"
#include "stereo-pass.hpp"
#include "stereo_fs_740.hpp"
#include "tri_flat_vs_740.hpp"

#include <unistd.h>

using namespace hakios::metal;

namespace {

constexpr uint32_t kEye = 512;   // each eye's side on the display

// The 2D engine scales each eye's layer into its half of a linear frame, which the scanout then shows.
bool presentEyes(Gpu& gpu, const std::shared_ptr<Texture>& eyes, std::string& why) {
    auto queue = CommandQueue::make(gpu, &why);
    if (!queue) return false;
    TextureDesc desc;
    desc.width = 2 * kEye;
    desc.height = kEye;
    desc.usage = kTextureUsageRenderTarget | kTextureUsageRead;
    auto frame = Texture::make(gpu, desc, &why);
    if (!frame) return false;
    if (frame->bytesPerRow() != 4ull * desc.width) {
        why = "the frame's rows are not width * 4 bytes, as the scanout reads them";
        return false;
    }
    auto cb = queue->commandBuffer();
    for (uint32_t eye = 0; eye < 2; ++eye) {
        auto layer = Texture::view(eyes, eyes->format(), TextureType::k2D, 0, 1, eye, 1, &why);
        if (!layer) return false;
        if (!cb->blit(*layer, 0, {0, 0, layer->width(), layer->height()}, *frame, 0, {eye * kEye, 0, kEye, kEye}, false)) {
            why = cb->error();
            return false;
        }
    }
    cb->commit();
    cb->waitUntilCompleted();
    if (cb->status() != CommandBuffer::kCompleted) {
        why = cb->error();
        return false;
    }
    // the scaled copy, checked where each eye's 16-pixel blocks land: the centre of every block, eight to one
    for (uint32_t eye = 0; eye < 2; ++eye) {
        for (uint32_t y = 0; y < 64; y += 16) {
            for (uint32_t x = 0; x < 64; x += 16) {
                const auto* want = static_cast<uint8_t*>(eyes->contents()) + eye * eyes->sliceBytes() + (y + 8) * eyes->bytesPerRow() + 4 * (x + 8);
                const auto* got = static_cast<uint8_t*>(frame->contents()) + (8 * y + 64) * frame->bytesPerRow() + 4 * (eye * kEye + 8 * x + 64);
                if (memcmp(want, got, 4)) {
                    char detail[128];
                    snprintf(detail, sizeof detail, "frame: eye %u block (%u,%u) got %u,%u,%u expected %u,%u,%u", eye, x / 16, y / 16,
                             got[0], got[1], got[2], want[0], want[1], want[2]);
                    why = detail;
                    return false;
                }
            }
        }
    }
    if (int e = gpu.present(frame->buffer()->bo(), desc.width, desc.height)) {
        why = std::string("present: ") + strerror(e);
        return false;
    }
    printf("present  ok %ux%u, the two eyes side by side on the display\n", desc.width, desc.height);
    sleep(2);   // on the display long enough for the capture's flush
    return true;
}

} // namespace

int main() {
    auto* device = hakios_metal_open();
    if (!device) {
        fprintf(stderr, "Metal guest: open failed: %s\n", hakios_metal_error());
        return 1;
    }
    const auto chip = hakios_metal_gpu_id(device);
    hakios_metal_close(device);
    if (chip != a7xx::kQuest3ChipId) {
        fprintf(stderr, "Metal guest: expected the Quest GPU, got %#llx\n", static_cast<unsigned long long>(chip));
        return 1;
    }
    std::string why;
    auto transport = openKernelGpu(&why);
    if (transport) {
        Gpu gpu(std::move(transport));
        Program program{kernels::tri_flat_vs_740, kernels::stereo_fs_740, {}, "stereo"};
        std::shared_ptr<Texture> eyes;
        if (stereoPass(gpu, program, why, &eyes) && presentEyes(gpu, eyes, why)) return 0;
    }
    fprintf(stderr, "Metal guest: %s\n", why.c_str());
    return 1;
}
