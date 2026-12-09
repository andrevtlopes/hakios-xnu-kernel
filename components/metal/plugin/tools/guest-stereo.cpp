// A visionOS executable for the HakiOS guest. Open the public device, then run
// the same offscreen pass as kgsl-probe with offline FD740v3 shader fixtures.
#include "hakios-metal/a7xx.hpp"
#include "hakios-metal/hakios_metal.h"
#include "../../../../include/board/virtio_gpu_user.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "stereo-pass.hpp"
#include "stereo_fs_740.hpp"
#include "tri_flat_vs_740.hpp"

using namespace hakios::metal;

// The chip query as raw words, so a failure says whether the kernel or the host refused it.
static void rawChipQuery() {
    int fd = open(HAKIOS_VGPU_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "Metal guest: raw open: %s\n", strerror(errno));
        return;
    }
    hakios_vgpu_caps caps{};
    int r = ioctl(fd, HAKIOS_VGPU_CAPS, &caps);
    fprintf(stderr, "Metal guest: caps r=%d errno=%d size=%u data[4]=%u\n", r, r ? errno : 0, caps.size, caps.data[4]);
    static hakios_vgpu_command c;
    c.command = 2;            // MSM_CCMD_IOCTL_SIMPLE
    c.words = 7;
    c.response_words = 8;
    c.data[0] = 0xc0186440;   // DRM_IOCTL_MSM_GET_PARAM
    c.data[1] = 0x10;         // MSM_PIPE_3D0
    c.data[2] = 3;            // MSM_PARAM_CHIP_ID
    r = ioctl(fd, HAKIOS_VGPU_COMMAND, &c);
    fprintf(stderr, "Metal guest: GET_PARAM r=%d errno=%d async=%u rsp", r, r ? errno : 0, c.async_error);
    for (unsigned i = 0; i < 8; ++i) fprintf(stderr, " %#x", c.response[i]);
    fprintf(stderr, "\n");
    close(fd);
}

int main() {
    rawChipQuery();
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
        if (stereoPass(gpu, program, why)) return 0;
    }
    fprintf(stderr, "Metal guest: %s\n", why.c_str());
    return 1;
}
