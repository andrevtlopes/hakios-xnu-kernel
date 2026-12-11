// A GPU that does nothing (boot-arg metal_nogpu=1): every request answered as the Quest's Adreno 740 answers it, the
// buffers plain memory of this process, and a submission finished as soon as it is made, its command stream never
// read. Nothing is drawn: a render target keeps what was in it.
//
// What it is for: visionOS's window server, compositor and apps get a Metal device where the guest has no GPU at all
// (QEMU on a Mac with hvf, where the guest runs on the Mac's own CPU, tens of times faster than TCG on the Quest), so
// that everything they do besides drawing -- the scenes, the reveal, which process waits on which -- can be watched at
// that speed. The pixels are the Quest's to show.
//
// An IOSurface (kHakiosSurface) is described as the virtio transport describes it, and its buffer is the surface's own
// pages in this process.
#include "hakios-metal/gpu.hpp"
#include "hakios-metal/a7xx.hpp"

#include <IOSurface/IOSurfaceRef.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <sys/sysctl.h>

namespace hakios::metal {
namespace {

constexpr uint64_t kPage = 16ull << 10;          // the guest's page
constexpr uint64_t kVaAlign = 64ull << 10;       // where a buffer's GPU address may start (as virtgpu_transport.cpp)
constexpr uint64_t kVaStart = 0x100000000ull;    // the first GPU address handed out; they only grow
constexpr uint64_t kA7xxGmemBase = 0x1000000;     // fake_gpu.cpp's, the A7XX GMEM aperture
constexpr uint64_t kSpeedBin = 0;

class NullGpu final : public Transport {
public:
    ~NullGpu() override {
        for (auto& [handle, bo] : bos_) release(bo);
    }

    int64_t nowNs() override {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void* map(uint32_t handle, uint64_t) override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto bo = bos_.find(handle);
        return bo == bos_.end() ? nullptr : bo->second.memory;
    }
    void unmap(uint32_t, void*) override {}   // (the memory goes with the buffer: kGemClose)
    int present(uint32_t handle, uint32_t, uint32_t) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return bos_.count(handle) ? 0 : ENOENT;
    }

    int call(uint32_t request, void* arg, size_t bytes) override {
        std::lock_guard<std::mutex> lock(mutex_);
        switch (request) {
        case kGetParam: {
            if (bytes != sizeof(MsmParam)) return EINVAL;
            auto& p = *static_cast<MsmParam*>(arg);
            switch (p.param) {
            case kParamGpuId: p.value = 0; return 0;
            case kParamGmemSize: p.value = a7xx::kGmemBytes; return 0;
            case kParamChipId: p.value = a7xx::kQuest3ChipId | kSpeedBin << 32; return 0;
            case kParamMaxFreq: p.value = 680000000; return 0;
            case kParamTimestamp: p.value = uint64_t(nowNs()); return 0;
            case kParamGmemBase: p.value = kA7xxGmemBase; return 0;
            case kParamPriorities: p.value = 1; return 0;
            case kParamPpPgtable: p.value = 0; return 0;
            case kParamFaults: p.value = 0; return 0;
            case kParamSuspends: p.value = 0; return 0;
            case kParamHighestBankBit: p.value = 16; return 0;
            case kParamRaytracing: p.value = 0; return 0;
            case kParamUbwcSwizzle: p.value = 6; return 0;
            case kParamMacrotileMode: p.value = 1; return 0;
            default: return EINVAL;
            }
        }
        case kSubmitQueueNew: static_cast<MsmSubmitQueue*>(arg)->id = ++queues_; return 0;
        case kSubmitQueueClose: return 0;
        case kGemNew: {
            auto& n = *static_cast<MsmGemNew*>(arg);
            if (!n.size || n.size > UINT32_MAX) return EINVAL;
            const uint64_t size = (n.size + kPage - 1) & ~(kPage - 1);
            void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            if (memory == MAP_FAILED) return ENOMEM;
            n.handle = ++handles_;
            bos_[n.handle] = Bo{memory, size, place(size), nullptr};
            return 0;
        }
        case kGemInfo: {
            auto& i = *static_cast<MsmGemInfo*>(arg);
            auto bo = bos_.find(i.handle);
            if (bo == bos_.end()) return ENOENT;
            if (i.info == kInfoGetIova) i.value = bo->second.iova;
            else if (i.info == kInfoGetOffset) i.value = 0;
            else return EINVAL;
            return 0;
        }
        case kGemClose: {
            auto bo = bos_.find(static_cast<DrmGemClose*>(arg)->handle);
            if (bo == bos_.end()) return ENOENT;
            release(bo->second);
            bos_.erase(bo);
            return 0;
        }
        case kGemCpuPrep:
        case kGemCpuFini: return 0;
        case kGemSubmit: {
            auto& s = *static_cast<MsmGemSubmit*>(arg);
            s.fence = ++fence_ ? fence_ : ++fence_;   // finished already: every wait on it ends at once
            noteSurfaces(s);
            return 0;
        }
        case kWaitFence: return 0;
        case kHakiosSurface:
            if (bytes != sizeof(HakiosSurface)) return EINVAL;
            return surface(*static_cast<HakiosSurface*>(arg));
        default: return ENOTSUP;
        }
    }

private:
    struct Bo {
        void* memory;
        uint64_t size, iova;
        IOSurfaceRef surface;   // a surface's buffer: its pages, held while the buffer is (else the memory is ours)
        uint32_t surfaceId = 0;
    };

    // Nothing is drawn, so what a frame would be is told instead: each submission that names a surface's buffer (the
    // display's surfaces among them, whose IDs MiniIOMobileFramebuffer's swap lines give), on the console as
    // "HakiosMetal[PROCESS PID]: nogpu: ...". A surface's 1st to 4th submissions are told, then its 8th, 16th, 32nd, ...
    void noteSurfaces(const MsmGemSubmit& s) {
        const auto* list = reinterpret_cast<const MsmSubmitBo*>(uintptr_t(s.bos));
        for (uint32_t i = 0; list && i < s.nr_bos; i++) {
            auto bo = bos_.find(list[i].handle);
            if (bo == bos_.end() || !bo->second.surface) continue;
            const uint32_t n = ++submits_[bo->second.surfaceId];
            if (n > 4 && (n & (n - 1))) continue;
            IOSurfaceRef ref = bo->second.surface;
            const uint32_t f = IOSurfaceGetPixelFormat(ref);
            say("nogpu: submit %u (queue %u, %u cmds, %u buffers) names surface %u (%zux%zu '%c%c%c%c', flags 0x%x): its "
                "submission %u\n", s.fence, s.queueid, s.nr_cmds, s.nr_bos, bo->second.surfaceId, IOSurfaceGetWidth(ref),
                IOSurfaceGetHeight(ref), char(f >> 24), char(f >> 16), char(f >> 8), char(f), list[i].flags, n);
        }
    }
    static void say(const char* fmt, ...) {
        static int fd = -1;
        static char who[96];
        if (fd < 0) {
            fd = open("/dev/console", O_WRONLY | O_NOCTTY);
            if (fd < 0) fd = 2;
            snprintf(who, sizeof(who), "HakiosMetal[%s %d]: ", getprogname(), getpid());
        }
        char line[512];
        const int n = snprintf(line, sizeof(line), "%s", who);
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(line + n, sizeof(line) - size_t(n), fmt, ap);
        va_end(ap);
        (void)!write(fd, line, strlen(line));
    }

    uint64_t place(uint64_t size) {
        const uint64_t at = nextVa_;
        nextVa_ += (size + kVaAlign - 1) & ~(kVaAlign - 1);
        return at;
    }
    void release(Bo& bo) {
        if (bo.surface) {
            byId_.erase(bo.surfaceId);
            CFRelease(bo.surface);
        } else if (bo.memory) {
            munmap(bo.memory, bo.size);
        }
    }

    // as virtgpu_transport.cpp's surface(): described, and unless S.HANDLE is kHakiosDescribe, a buffer whose memory is
    // the surface's own pages (the same handle again while it is open)
    int surface(HakiosSurface& s) {
        IOSurfaceRef ref = IOSurfaceLookup(s.surface);
        if (!ref) return ENOENT;
        auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(ref));
        const size_t planes = IOSurfaceGetPlaneCount(ref);
        const uint32_t height = uint32_t(IOSurfaceGetHeight(ref));
        const uint32_t rowBytes = uint32_t(planes ? IOSurfaceGetBytesPerRowOfPlane(ref, 0) : IOSurfaceGetBytesPerRow(ref));
        auto* pixels = planes ? static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(ref, 0)) : base;
        const uint64_t size = (uint64_t(IOSurfaceGetAllocSize(ref)) + kPage - 1) & ~(kPage - 1);
        if (!base || pixels < base || planes > 2 || !size || size > UINT32_MAX) {
            CFRelease(ref);
            return ENOTSUP;
        }
        s.size = size;
        s.offset = uint32_t(pixels - base);
        s.rowBytes = rowBytes;
        s.width = uint32_t(IOSurfaceGetWidth(ref));
        s.height = height;
        s.pixelFormat = IOSurfaceGetPixelFormat(ref);
        s.planes = planes ? uint32_t(planes) : 1;
        if (s.handle == kHakiosDescribe) {
            CFRelease(ref);
            return 0;
        }
        auto open = byId_.find(s.surface);
        if (open != byId_.end()) {
            CFRelease(ref);
            s.handle = open->second;
            return 0;
        }
        s.handle = ++handles_;
        bos_[s.handle] = Bo{base, size, place(size), ref, s.surface};
        byId_[s.surface] = s.handle;
        return 0;
    }

    std::mutex mutex_;
    std::map<uint32_t, Bo> bos_;
    std::map<uint32_t, uint32_t> byId_;   // an open surface's handle, by its ID
    std::map<uint32_t, uint32_t> submits_;   // submissions that named a surface, by its ID
    uint32_t handles_ = 0, queues_ = 0, fence_ = 0;
    uint64_t nextVa_ = kVaStart;
};

}  // namespace

bool nullGpuRequested() {
    char args[1024] = "";
    size_t size = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &size, nullptr, 0) != 0) return false;
    for (const char* at = strstr(args, "metal_nogpu=1"); at; at = strstr(at + 1, "metal_nogpu=1")) {
        if ((at == args || at[-1] == ' ') && (at[13] == 0 || at[13] == ' ')) return true;
    }
    return false;
}

std::unique_ptr<Transport> openNullGpu() { return std::make_unique<NullGpu>(); }

}  // namespace hakios::metal
