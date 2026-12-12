// HakiOS's single-client MSM native context over virtio-gpu. The guest ioctl owns
// blob mappings and accepts one outstanding submission (virtio_gpu_user.inc).
// An IOSurface (kHakiosSurface) is the surface's own pages in this process, imported
// in place (HAKIOS_VGPU_IMPORT): the GPU draws into the memory everyone else maps.
#include "hakios-metal/gpu.hpp"
#include "../../../../include/board/virtio_gpu_user.h"

#include <IOSurface/IOSurfaceRef.h>

#include <array>
#include <cerrno>
#include <map>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <sys/sysctl.h>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <thread>
#include <unistd.h>

namespace hakios::metal {
int64_t fencePatienceNs();   // (command.cpp: 5 s unless metal_patience= said otherwise)
namespace {

constexpr uint32_t kHandles = 2048;           // the kernel's USER_BO_COUNT (virtio_gpu_user.inc)
constexpr uint64_t kVaAlign = 64ull << 10;     // where a buffer's GPU address may start
constexpr uint64_t kPage = 16ull << 10;        // the guest's page: an import is whole ones
constexpr uint32_t kMsmPipe3D0 = 0x10;
constexpr uint32_t kSimple = 2, kCpuPrep = 5, kSubmit = 7, kWait = 10;

int invoke(int fd, unsigned long code, void* arg) {
    return ioctl(fd, code, arg) == 0 ? 0 : errno;
}

// boot-arg metal_vgpu_stats=1: every 10 s, how many commands this process sent the GPU, how long they took (the
// device lock's wait and the host's round trip: the kernel has one request in flight for every process), and the
// longest -- what made a fence the GPU had passed reach its waiter seconds late on the Quest
bool statsOn() {
    static int on = -1;
    if (on < 0) {
        char args[1024] = "";
        size_t size = sizeof(args) - 1;
        on = sysctlbyname("kern.bootargs", args, &size, nullptr, 0) == 0 && strstr(args, "metal_vgpu_stats=1") != nullptr;
    }
    return on;
}

void stats(uint32_t kind, int64_t ns) {
    static std::mutex m;
    static uint64_t count, waits, submits, total, longest, since;
    static uint32_t longestKind;
    const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    std::lock_guard<std::mutex> g(m);
    if (!since) since = now;
    count++;
    waits += kind == kWait;
    submits += kind == kSubmit;
    total += uint64_t(ns);
    if (uint64_t(ns) > longest) longest = uint64_t(ns), longestKind = kind;
    if (now - since >= 10000000000ull) {
        fprintf(stderr, "vgpu: %s[%d] %.1f s: %llu commands (%llu waits, %llu submits), %.1f ms in them, the longest "
                "%.1f ms (command %u)\n", getprogname(), getpid(), (now - since) / 1e9, (unsigned long long)count,
                (unsigned long long)waits, (unsigned long long)submits, total / 1e6, longest / 1e6, longestKind);
        count = waits = submits = total = longest = 0;
        since = now;
    }
}

int command(int fd, hakios_vgpu_command& c) {
    const auto began = statsOn() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
    int e = invoke(fd, HAKIOS_VGPU_COMMAND, &c);
    if (statsOn())
        stats(c.command, std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
    if (e || !c.response_words) return e;
    // Linux errnos on the wire, Darwin errnos to Transport callers.
    switch (int32_t(c.response[1])) {
    case 0: return 0;
    case -2: return ENOENT;
    case -12: return ENOMEM;
    case -16: return EBUSY;
    case -22: return EINVAL;
    case -110: return ETIMEDOUT;
    default: return EIO;
    }
}

class VirtGpu final : public Transport {
public:
    VirtGpu(int fd, uint64_t start, uint64_t size) : fd_(fd), start_(start), size_(size) {}
    ~VirtGpu() override {
        close(fd_);   // (the kernel lets go of every import with the file)
        for (auto& surface : surfaces_)
            if (surface.ref) CFRelease(surface.ref);
    }

    int64_t nowNs() override {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void* map(uint32_t handle, uint64_t) override {
        hakios_vgpu_map m{handle, 0, 0};
        return invoke(fd_, HAKIOS_VGPU_MAP, &m) ? nullptr : reinterpret_cast<void*>(uintptr_t(m.address));
    }
    void unmap(uint32_t, void*) override {} // HAKIOS_VGPU_CLOSE releases the mapping.
    int present(uint32_t handle, uint32_t width, uint32_t height) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!valid(handle)) return ENOENT;
        hakios_vgpu_present p{handle, width, height, HAKIOS_VGPU_RGBX};
        return invoke(fd_, HAKIOS_VGPU_PRESENT, &p);
    }

    int call(uint32_t request, void* arg, size_t bytes) override {
        std::lock_guard<std::mutex> lock(mutex_);
        switch (request) {
        case kGetParam: {
            // msm's pipe number on the wire (MSM_PIPE_3D0): the host refuses kPipe3D, HakiosGPU's own
            auto p = *static_cast<MsmParam*>(arg);
            if (bytes != sizeof(p)) return EINVAL;
            p.pipe = kMsmPipe3D0;
            int e = simple(0xc0186440, &p, sizeof(p), true);
            if (!e) static_cast<MsmParam*>(arg)->value = p.value;
            return e;
        }
        case kSubmitQueueNew: return simple(0xc00c644a, arg, bytes, true);
        case kSubmitQueueClose: return simple(0x4004644b, arg, bytes, false);
        case kGemNew: return allocate(*static_cast<MsmGemNew*>(arg));
        case kGemInfo: {
            auto& i = *static_cast<MsmGemInfo*>(arg);
            if (i.info != kInfoGetIova || !valid(i.handle)) return EINVAL;
            i.value = bos_[i.handle].iova;
            return 0;
        }
        case kGemClose: {
            auto handle = static_cast<DrmGemClose*>(arg)->handle;
            if (!valid(handle)) return ENOENT;
            int e = invoke(fd_, HAKIOS_VGPU_CLOSE, &handle);
            if (!e) {
                bos_[handle] = {};
                if (surfaces_[handle].ref) {
                    byId_.erase(surfaces_[handle].id);
                    CFRelease(surfaces_[handle].ref);
                }
                surfaces_[handle] = {};
            }
            return e;
        }
        case kGemSubmit: return submit(*static_cast<MsmGemSubmit*>(arg));
        case kWaitFence: {
            const auto& w = *static_cast<MsmWaitFence*>(arg);
            return wait(w.queueid, w.fence, w.timeout.seconds * 1000000000 + w.timeout.nanoseconds);
        }
        case kGemCpuPrep: {
            const auto& p = *static_cast<MsmGemCpuPrep*>(arg);
            if (!valid(p.handle)) return ENOENT;
            hakios_vgpu_command c{kCpuPrep, 2, 2, 0, {bos_[p.handle].resource, p.op}, {}};
            return command(fd_, c);
        }
        case kGemCpuFini: return 0;
        case kHakiosSurface:
            if (bytes != sizeof(HakiosSurface)) return EINVAL;
            return surface(*static_cast<HakiosSurface*>(arg));
        default: return ENOTSUP;
        }
    }

private:
    bool valid(uint32_t h) const { return h && h <= kHandles && bos_[h].resource; }

    int simple(uint32_t ioctlNumber, void* arg, size_t bytes, bool output) {
        if (bytes != ((ioctlNumber >> 16) & 0x3fff)) return EINVAL;
        uint32_t words = uint32_t(bytes / 4);
        hakios_vgpu_command c{kSimple, 1 + words, output ? 2 + words : 2, 0, {ioctlNumber}, {}};
        memcpy(c.data + 1, arg, bytes);
        int e = command(fd_, c);
        if (!e && output) memcpy(arg, c.response + 2, bytes);
        return e;
    }
    // The first gap in the GPU's address window that holds the buffer, first fit, past every live one it meets
    uint64_t place(uint64_t size) const {
        auto rounded = [](uint64_t n) { return (n + kVaAlign - 1) & ~(kVaAlign - 1); };
        uint64_t at = start_;
        for (;;) {
            uint64_t next = at;
            for (const auto& bo : bos_) {
                const uint64_t end = bo.iova + rounded(bo.size);
                if (bo.resource && bo.iova < at + rounded(size) && end > at && end > next) next = end;
            }
            if (next == at) return rounded(size) <= start_ + size_ - at ? at : 0;
            at = next;
        }
    }
    int allocate(MsmGemNew& n) {
        if (!n.size || n.size > UINT32_MAX || n.size > size_) return EINVAL;
        const uint64_t va = place(n.size);
        if (!va) return ENOSPC;
        hakios_vgpu_create c{va, uint32_t(n.size), n.flags, 0, 0};
        int e = invoke(fd_, HAKIOS_VGPU_CREATE, &c);
        if (e) return e;
        if (!c.handle || c.handle > kHandles || !c.resource) {
            invoke(fd_, HAKIOS_VGPU_CLOSE, &c.handle);
            return EIO;
        }
        bos_[c.handle] = c;
        n.handle = c.handle;
        return 0;
    }
    // IOSurface S.SURFACE: described, and unless S.HANDLE is kHakiosDescribe, its pages imported at an address of the
    // window's (the same handle again while it is open, as the phone's kernel answers). The surface is held while the
    // buffer is. Two planes are served as the phone's kernel lays them out: the chroma right after the luma, at the
    // luma's pitch; another layout is ENOTSUP.
    int surface(HakiosSurface& s) {
        IOSurfaceRef ref = IOSurfaceLookup(s.surface);
        if (!ref) return ENOENT;
        auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(ref));
        const size_t planes = IOSurfaceGetPlaneCount(ref);
        const uint32_t height = uint32_t(IOSurfaceGetHeight(ref));
        const uint32_t rowBytes = uint32_t(planes ? IOSurfaceGetBytesPerRowOfPlane(ref, 0) : IOSurfaceGetBytesPerRow(ref));
        auto* pixels = planes ? static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(ref, 0)) : base;
        const uint64_t size = (uint64_t(IOSurfaceGetAllocSize(ref)) + kPage - 1) & ~(kPage - 1);
        if (!base || (uintptr_t(base) & (kPage - 1)) || pixels < base || planes > 2 || !size || size > UINT32_MAX ||
            (planes == 2 && (IOSurfaceGetBaseAddressOfPlane(ref, 1) != pixels + uint64_t(rowBytes) * height ||
                             IOSurfaceGetBytesPerRowOfPlane(ref, 1) != rowBytes))) {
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
        const uint64_t va = place(size);
        if (!va) {
            CFRelease(ref);
            return ENOSPC;
        }
        hakios_vgpu_import in{uint64_t(uintptr_t(base)), va, uint32_t(size), 0, 0, 0};
        int e = invoke(fd_, HAKIOS_VGPU_IMPORT, &in);
        if (!e && (!in.handle || in.handle > kHandles || !in.resource)) {
            invoke(fd_, HAKIOS_VGPU_CLOSE, &in.handle);
            e = EIO;
        }
        if (e) {
            CFRelease(ref);
            return e;
        }
        bos_[in.handle] = hakios_vgpu_create{va, uint32_t(size), 0, in.handle, in.resource};
        surfaces_[in.handle] = {ref, s.surface};
        byId_[s.surface] = in.handle;
        s.handle = in.handle;
        return 0;
    }
    int wait(uint32_t queue, uint32_t fence, int64_t deadline) {
        hakios_vgpu_command c{kWait, 2, 2, 0, {queue, fence}, {}};
        for (;;) {
            int e = command(fd_, c);
            if (e != ETIMEDOUT || nowNs() >= deadline) return e;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    int submit(MsmGemSubmit& s) {
        const uint64_t words = 5 + 4ull * s.nr_bos + 8ull * s.nr_cmds;
        if (words > HAKIOS_VGPU_WORDS || !s.nr_bos || !s.nr_cmds) return E2BIG;
        uint32_t fence = ++sequence_;
        if (!fence) fence = ++sequence_;
        hakios_vgpu_command c{kSubmit, uint32_t(words), 0, 0, {s.flags | 0x02000000u, s.queueid, s.nr_bos, s.nr_cmds, fence}, {}};
        auto* bos = reinterpret_cast<const MsmSubmitBo*>(uintptr_t(s.bos));
        auto* dest = c.data + 5;
        for (uint32_t i = 0; i < s.nr_bos; ++i) {
            if (!valid(bos[i].handle)) return ENOENT;
            auto wire = bos[i];
            wire.handle = bos_[wire.handle].resource;
            memcpy(dest, &wire, sizeof(wire));
            dest += sizeof(wire) / sizeof(*dest);
        }
        memcpy(dest, reinterpret_cast<const void*>(uintptr_t(s.cmds)), s.nr_cmds * sizeof(MsmSubmitCmd));
        std::atomic_thread_fence(std::memory_order_release);
        int e = command(fd_, c);
        if (e) return e;
        // Keep BO closes and later submits behind the guest's one pending fence: as long as any fence is waited for
        // (metal_patience=; a fixed 5 s here failed backboardd's submissions on the Quest under TCG with ETIMEDOUT)
        e = wait(s.queueid, fence, nowNs() + fencePatienceNs());
        if (!e) {
            std::atomic_thread_fence(std::memory_order_acquire);
            s.fence = fence;
        }
        return e;
    }

    int fd_;
    uint64_t start_, size_;
    uint32_t sequence_ = 0;
    std::mutex mutex_;
    std::array<hakios_vgpu_create, kHandles + 1> bos_{};
    struct Surface {
        IOSurfaceRef ref;
        uint32_t id;
    };
    std::array<Surface, kHandles + 1> surfaces_{};   // an imported surface's, by handle
    std::map<uint32_t, uint32_t> byId_;              // an open surface's handle, by its ID
};
} // namespace

std::unique_ptr<Transport> openVirtGpu(std::string* why) {
    int fd = open(HAKIOS_VGPU_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        *why = std::string(HAKIOS_VGPU_PATH " open failed: ") + strerror(errno);
        return nullptr;
    }
    hakios_vgpu_caps caps{};
    int e = invoke(fd, HAKIOS_VGPU_CAPS, &caps);
    uint64_t start = 0, size = 0;
    memcpy(&start, caps.data + 8, sizeof(start));
    memcpy(&size, caps.data + 10, sizeof(size));
    if (e || caps.size < 48 || caps.data[4] != 1 || !start || (start & 4095) || !size || size > UINT64_MAX - start) {
        *why = e ? strerror(e) : "invalid MSM native-context capability set";
        close(fd);
        return nullptr;
    }
    return std::make_unique<VirtGpu>(fd, start, size);
}
} // namespace hakios::metal
