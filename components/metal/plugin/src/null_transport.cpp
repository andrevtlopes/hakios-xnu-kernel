// A GPU that does nothing (boot-arg metal_nogpu=1): every request answered as the Quest's Adreno 740 answers it, the
// buffers plain memory of this process, and a submission finished as soon as it is made, its command stream never
// read. Nothing is drawn: a render target keeps what was in it.
//
// What it is for: visionOS's window server, compositor and apps get a Metal device where the guest has no GPU at all
// (QEMU on a Mac with hvf, where the guest runs on the Mac's own CPU, tens of times faster than TCG on the Quest), so
// that everything they do besides drawing -- the scenes, the reveal, which process waits on which -- can be watched at
// that speed. The pixels are the Quest's to show.
//
// A slow GPU (boot-arg metal_nogpu_cost=MS[,PROCESS:MS...], with metal_nogpu=1): each submission takes MS milliseconds
// (a decimal; PROCESS's own where it is named) of one GPU that every process shares, in the order submitted -- a clock
// in POSIX shared memory ("the GPU is busy until"), as kgsl serves the Quest's Adreno 740 -- and its fence passes, and
// the buffers it named become idle to the CPU, only when it is done. What the Quest's GPU being seconds behind does to
// visionOS (backboardd drew only clears there, 12 December) can then be watched on the Mac. Each 10 s a process says
// "nogpu: N submissions in T s, their GPU time X ms, waited behind others Y ms (the longest Z ms)". With
// metal_nogpu_shared=0 each process has a GPU of its own instead, as if the GPU switched to another's work at once
// (on the Quest wakeboardd's composites went on at 27 a second while each of backboardd's submissions took 2-8 s).
//
// An IOSurface (kHakiosSurface) is described as the virtio transport describes it, and its buffer is the surface's own
// pages in this process.
#include "hakios-metal/gpu.hpp"
#include "hakios-metal/a7xx.hpp"

#include <IOSurface/IOSurfaceRef.h>

#include <atomic>
#include <chrono>
#include <thread>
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
#include <sys/stat.h>

namespace hakios::metal {
namespace {

constexpr uint64_t kPage = 16ull << 10;          // the guest's page
constexpr uint64_t kVaAlign = 64ull << 10;       // where a buffer's GPU address may start (as virtgpu_transport.cpp)
constexpr uint64_t kVaStart = 0x100000000ull;    // the first GPU address handed out; they only grow
constexpr uint64_t kA7xxGmemBase = 0x1000000;     // fake_gpu.cpp's, the A7XX GMEM aperture
constexpr uint64_t kSpeedBin = 0;

// metal_nogpu_cost=: this process's cost of a submission in ns (0: none, finished at once)
int64_t costFromBootArgs() {
    char args[1024] = "";
    size_t size = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &size, nullptr, 0) != 0) return 0;
    const char* at = strstr(args, "metal_nogpu_cost=");
    if (!at || (at != args && at[-1] != ' ')) return 0;
    at += strlen("metal_nogpu_cost=");
    const char* end = at + strcspn(at, " ");
    double ms = strtod(at, nullptr);   // the default, before the first comma
    const char* me = getprogname();
    for (const char* c = strchr(at, ','); c && c < end; c = strchr(c + 1, ',')) {
        const char* name = c + 1;
        const char* colon = strchr(name, ':');
        if (!colon || colon > end) break;
        if (size_t(colon - name) == strlen(me) && strncmp(name, me, size_t(colon - name)) == 0) ms = strtod(colon + 1, nullptr);
    }
    return ms > 0 ? int64_t(ms * 1e6) : 0;
}

// the one GPU every process shares: when it will have done what it has been given
std::atomic<int64_t>* sharedClock(bool* shared) {
    static std::atomic<int64_t>* clock = nullptr;
    static bool isShared = false;
    static std::once_flag once;
    std::call_once(once, [] {
        char args[1024] = "";
        size_t size = sizeof(args) - 1;
        const bool own = sysctlbyname("kern.bootargs", args, &size, nullptr, 0) == 0 && strstr(args, "metal_nogpu_shared=0");
        int fd = own ? -1 : shm_open("hakios.nogpu.clock", O_RDWR | O_CREAT, 0666);
        if (fd >= 0) {
            (void)fchmod(fd, 0666);
            (void)ftruncate(fd, 16384);   // the first to open it sizes it; the others' refusal is fine
            void* m = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            close(fd);
            if (m != MAP_FAILED) {
                clock = static_cast<std::atomic<int64_t>*>(m);
                isShared = true;
            }
        }
        if (!clock) clock = new std::atomic<int64_t>(0);   // this process's own GPU: no sharing with the others
    });
    *shared = isShared;
    return clock;
}

class NullGpu final : public Transport {
public:
    NullGpu() : cost_(costFromBootArgs()) {
        if (cost_) {
            bool shared = false;
            clock_ = sharedClock(&shared);
            say("nogpu: a submission takes %.3f ms of %s\n", cost_ / 1e6,
                shared ? "the GPU every process shares (hakios.nogpu.clock)"
                       : "a GPU of this process's own (metal_nogpu_shared=0, or the shared clock could not be opened)");
        }
    }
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
        if (cost_ && request == kWaitFence) {
            const auto& w = *static_cast<MsmWaitFence*>(arg);
            return sleepUntil(finishOf(w.fence), w.timeout.seconds * 1000000000 + w.timeout.nanoseconds);
        }
        if (cost_ && request == kGemCpuPrep) {
            const auto& p = *static_cast<MsmGemCpuPrep*>(arg);
            int64_t idle = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto bo = bos_.find(p.handle);
                if (bo == bos_.end()) return ENOENT;
                idle = bo->second.busyUntil;
            }
            return sleepUntil(idle, p.timeout.seconds * 1000000000 + p.timeout.nanoseconds);
        }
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
            if (cost_) schedule(s);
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
        int64_t busyUntil = 0;  // (a slow GPU) when the last submission that named it is done
    };

    // (a slow GPU; mutex_ held) S is given its place on the shared GPU: after whatever it is still doing, COST_ long
    void schedule(const MsmGemSubmit& s) {
        const int64_t now = nowNs();
        int64_t busy = clock_->load(std::memory_order_relaxed), start, finish;
        do {
            start = busy > now ? busy : now;
            finish = start + cost_;
        } while (!clock_->compare_exchange_weak(busy, finish, std::memory_order_relaxed));
        finish_[s.fence % kFences] = Finish{s.fence, finish};
        const auto* list = reinterpret_cast<const MsmSubmitBo*>(uintptr_t(s.bos));
        for (uint32_t i = 0; list && i < s.nr_bos; i++) {
            auto bo = bos_.find(list[i].handle);
            if (bo != bos_.end()) bo->second.busyUntil = finish;
        }
        // what it says each 10 s
        statSubmits_++;
        statBehind_ += start - now;
        if (start - now > statLongest_) statLongest_ = start - now;
        if (!statSince_) statSince_ = now;
        if (now - statSince_ >= 10000000000ll) {
            say("nogpu: %u submissions in %.1f s, their GPU time %.1f ms, waited behind others %.1f ms (the longest %.1f "
                "ms)\n", statSubmits_, (now - statSince_) / 1e9, statSubmits_ * cost_ / 1e6, statBehind_ / 1e6,
                statLongest_ / 1e6);
            statSince_ = now;
            statSubmits_ = 0;
            statBehind_ = statLongest_ = 0;
        }
    }
    // when FENCE is done (one long gone, its slot taken by a later one, is done)
    int64_t finishOf(uint32_t fence) {
        std::lock_guard<std::mutex> lock(mutex_);
        const Finish& f = finish_[fence % kFences];
        return f.fence == fence ? f.at : 0;
    }
    // until AT, unless DEADLINE (of nowNs's clock) comes first: ETIMEDOUT then, as the driver says it
    int sleepUntil(int64_t at, int64_t deadline) {
        for (;;) {
            const int64_t now = nowNs();
            if (now >= at) return 0;
            if (now >= deadline) return ETIMEDOUT;
            const int64_t until = at < deadline ? at : deadline;
            std::this_thread::sleep_for(std::chrono::nanoseconds(until - now));
        }
    }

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
    // a slow GPU (metal_nogpu_cost=)
    static constexpr uint32_t kFences = 4096;   // fences still in flight, far fewer than this
    struct Finish { uint32_t fence; int64_t at; };
    const int64_t cost_;
    std::atomic<int64_t>* clock_ = nullptr;
    Finish finish_[kFences] = {};
    int64_t statSince_ = 0, statBehind_ = 0, statLongest_ = 0;
    uint32_t statSubmits_ = 0;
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
