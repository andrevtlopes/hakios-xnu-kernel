// The msm requests on Qualcomm's own GPU driver, kgsl (/dev/kgsl-3d0), for Linux and Android: the Metal driver run as a
// plain program on a device with an Adreno, without HakiosGPU and without a VM in between. It is how the driver is
// brought up on the Quest 3's Adreno 740 (Documentation/metal-a7xx.md): each attempt is a program run, not a boot.
//
// The mapping is the one the virglrenderer kgsl backend makes (tools/qemu/quest/virgl-kgsl.patch), simpler: here kgsl
// chooses every buffer's GPU address, as the msm kernel does (GEM_INFO's IOVA is the address kgsl gave).
//   - GEM_NEW        GPUOBJ_ALLOC (write-combined, as HakiosGPU makes them), its address from GPUOBJ_INFO
//   - map            mmap of the device at the object's id in pages
//   - SUBMITQUEUE    a draw context each; queue 0, msm's default, is made at open
//   - GEM_SUBMIT     GPU_COMMAND, an IB per command run; the fence is kgsl's timestamp on that context, which counts
//                    up from 1 per context as msm's fences do per queue
//   - WAIT_FENCE     WAITTIMESTAMP_CTXTID; msm's timeout is a deadline, kgsl's milliseconds from now
//   - GEM_CPU_PREP   a wait for the last submission that named the buffer
// Meta's kgsl refuses the legacy GPUMEM_* allocation calls; only GPUOBJ_* are used. The structures are kgsl's UAPI
// (msm_kgsl.h, Linux-syscall-note), only the parts used here.
#if defined(__linux__)

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>

#include "hakios-metal/gpu.hpp"

namespace hakios::metal {

namespace {

namespace kgsl {
constexpr unsigned kIocType = 0x09;
struct DevInfo { unsigned device_id, chip_id, mmu_enabled; unsigned long gmem_gpubaseaddr; unsigned gpu_id; size_t gmem_sizebytes; };
struct GetProperty { unsigned type; void* value; size_t sizebytes; };
struct GpuobjAlloc { uint64_t size, flags, va_len, mmapsize; unsigned id, metadata_len; uint64_t metadata; };
struct GpuobjFree { uint64_t flags, priv; unsigned id, type, len; };
struct GpuobjInfo { uint64_t gpuaddr, flags, size, va_len, va_addr; unsigned id; };
struct DrawctxtCreate { unsigned flags, drawctxt_id; };
struct DrawctxtDestroy { unsigned drawctxt_id; };
struct WaitTimestamp { unsigned context_id, timestamp, timeout; };
struct CommandObject { uint64_t offset, gpuaddr, size; unsigned flags, id; };
struct GpuCommand {
    uint64_t flags, cmdlist;
    unsigned cmdsize, numcmds;
    uint64_t objlist;
    unsigned objsize, numobjs;
    uint64_t synclist;
    unsigned syncsize, numsyncs, context_id, timestamp;
};
constexpr unsigned long kGetProperty = _IOWR(kIocType, 0x2, GetProperty);
constexpr unsigned long kWaitTimestampCtx = _IOW(kIocType, 0x7, WaitTimestamp);
constexpr unsigned long kDrawctxtCreate = _IOWR(kIocType, 0x13, DrawctxtCreate);
constexpr unsigned long kDrawctxtDestroy = _IOW(kIocType, 0x14, DrawctxtDestroy);
constexpr unsigned long kGpuobjAlloc = _IOWR(kIocType, 0x45, GpuobjAlloc);
constexpr unsigned long kGpuobjFree = _IOW(kIocType, 0x46, GpuobjFree);
constexpr unsigned long kGpuobjInfo = _IOWR(kIocType, 0x47, GpuobjInfo);
constexpr unsigned long kGpuCommand = _IOWR(kIocType, 0x4A, GpuCommand);
constexpr unsigned kPropDeviceInfo = 0x1;
constexpr unsigned kPropUcheGmemVaddr = 0x13;
constexpr unsigned kContextSaveGmem = 0x1, kContextNoGmemAlloc = 0x2, kContextPreamble = 0x10;
constexpr unsigned kContextTypeGl = 1, kContextTypeShift = 20;
constexpr unsigned kCmdlistIb = 0x1;
constexpr uint64_t kCmdbatchSubmitIbList = 0x4;
constexpr uint64_t kMemflagsGpuReadOnly = 0x1;
}  // namespace kgsl

class KgslGpu : public Transport {
public:
    explicit KgslGpu(int fd) : fd_(fd) {}
    ~KgslGpu() override {
        for (auto& [q, ctx] : queues_) {
            kgsl::DrawctxtDestroy d{ctx};
            ioctl(fd_, kgsl::kDrawctxtDestroy, &d);
        }
        close(fd_);
    }

    bool open(std::string* why) {
        kgsl::DevInfo info{};
        kgsl::GetProperty p{kgsl::kPropDeviceInfo, &info, sizeof(info)};
        if (k(kgsl::kGetProperty, &p)) {
            *why = std::string("kgsl gave no device info: ") + strerror(errno);
            return false;
        }
        chip_ = info.chip_id;
        gmemSize_ = info.gmem_sizebytes;
        kgsl::GetProperty g{kgsl::kPropUcheGmemVaddr, &gmemBase_, sizeof(gmemBase_)};
        if (k(kgsl::kGetProperty, &g)) gmemBase_ = 0;
        uint32_t id = 0;
        int e = newContext(&id);
        if (e) {
            *why = std::string("kgsl made no draw context: ") + strerror(e);
            return false;
        }
        queues_[0] = id;
        return true;
    }

    int call(uint32_t request, void* data, size_t size) override {
        std::lock_guard<std::mutex> hold(lock_);
        switch (request) {
        case kGetParam: {
            if (size != sizeof(MsmParam)) return EINVAL;
            auto* p = static_cast<MsmParam*>(data);
            switch (p->param) {
            case kParamChipId: p->value = chip_; return 0;
            case kParamGpuId: p->value = 0; return 0;
            case kParamGmemSize: p->value = gmemSize_; return 0;
            case kParamGmemBase: p->value = gmemBase_; return 0;
            case kParamFaults: p->value = 0; return 0;
            case kParamTimestamp: p->value = uint64_t(nowNs()); return 0;
            default: return EINVAL;
            }
        }
        case kGemNew: {
            auto* n = static_cast<MsmGemNew*>(data);
            kgsl::GpuobjAlloc a{};
            a.size = (n->size + 4095) & ~uint64_t(4095);
            a.flags = (n->flags & kBoGpuReadOnly) ? kgsl::kMemflagsGpuReadOnly : 0;   // write-combined (cache mode 0)
            if (k(kgsl::kGpuobjAlloc, &a)) return errno;
            kgsl::GpuobjInfo i{};
            i.id = a.id;
            if (k(kgsl::kGpuobjInfo, &i)) {
                int e = errno;
                kgsl::GpuobjFree f{};
                f.id = a.id;
                k(kgsl::kGpuobjFree, &f);
                return e;
            }
            n->handle = a.id;
            objects_[a.id] = Object{i.gpuaddr, a.size, 0, 0};
            return 0;
        }
        case kGemInfo: {
            auto* i = static_cast<MsmGemInfo*>(data);
            auto o = objects_.find(i->handle);
            if (o == objects_.end()) return ENOENT;
            if (i->info == kInfoGetIova) { i->value = o->second.iova; return 0; }
            if (i->info == kInfoGetOffset) { i->value = uint64_t(i->handle) << 12; return 0; }
            return EINVAL;
        }
        case kGemClose: {
            auto* c = static_cast<DrmGemClose*>(data);
            auto o = objects_.find(c->handle);
            if (o == objects_.end()) return ENOENT;
            objects_.erase(o);
            kgsl::GpuobjFree f{};
            f.id = c->handle;
            return k(kgsl::kGpuobjFree, &f) ? errno : 0;
        }
        case kSubmitQueueNew: {
            auto* q = static_cast<MsmSubmitQueue*>(data);
            uint32_t ctx = 0;
            if (int e = newContext(&ctx)) return e;
            q->id = nextQueue_++;
            queues_[q->id] = ctx;
            return 0;
        }
        case kSubmitQueueClose: {
            auto* q = static_cast<MsmSubmitQueue*>(data);
            auto it = queues_.find(q->id);
            if (it == queues_.end() || q->id == 0) return ENOENT;
            kgsl::DrawctxtDestroy d{it->second};
            k(kgsl::kDrawctxtDestroy, &d);
            queues_.erase(it);
            return 0;
        }
        case kGemSubmit: return submit(*static_cast<MsmGemSubmit*>(data));
        case kWaitFence: {
            auto* w = static_cast<MsmWaitFence*>(data);
            auto it = queues_.find(w->queueid);
            if (it == queues_.end()) return ENOENT;
            uint32_t ctx = it->second;
            int64_t deadline = w->timeout.seconds * 1000000000LL + w->timeout.nanoseconds;
            lock_.unlock();
            int e = waitTs(ctx, w->fence, deadline);
            lock_.lock();
            return e;
        }
        case kGemCpuPrep: {
            auto* p = static_cast<MsmGemCpuPrep*>(data);
            auto o = objects_.find(p->handle);
            if (o == objects_.end()) return ENOENT;
            uint32_t ctx = o->second.busyCtx, ts = o->second.busyTs;
            if (!ts) return 0;
            int64_t deadline = p->timeout.seconds * 1000000000LL + p->timeout.nanoseconds;
            lock_.unlock();
            int e = waitTs(ctx, ts, deadline);
            lock_.lock();
            return e;
        }
        case kGemCpuFini: return 0;
        default: return ENOSYS;   // kHakiosSurface: there are no IOSurfaces here
        }
    }

    void* map(uint32_t handle, uint64_t size) override {
        void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, off_t(handle) << 12);
        if (p == MAP_FAILED) return nullptr;
        std::lock_guard<std::mutex> hold(lock_);
        sizes_[p] = size;
        return p;
    }

    void unmap(uint32_t, void* address) override {
        size_t size = 0;
        {
            std::lock_guard<std::mutex> hold(lock_);
            auto it = sizes_.find(address);
            if (it == sizes_.end()) return;
            size = it->second;
            sizes_.erase(it);
        }
        munmap(address, size);
    }

    int64_t nowNs() override {
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        return t.tv_sec * 1000000000LL + t.tv_nsec;
    }

private:
    struct Object { uint64_t iova, size; uint32_t busyCtx, busyTs; };

    int k(unsigned long request, void* arg) {
        int r;
        do {
            r = ioctl(fd_, request, arg);
        } while (r == -1 && (errno == EINTR || errno == EAGAIN));
        return r;
    }

    int newContext(uint32_t* id) {
        kgsl::DrawctxtCreate c{kgsl::kContextSaveGmem | kgsl::kContextNoGmemAlloc | kgsl::kContextPreamble |
                               kgsl::kContextTypeGl << kgsl::kContextTypeShift, 0};
        if (k(kgsl::kDrawctxtCreate, &c)) return errno;
        *id = c.drawctxt_id;
        return 0;
    }

    int submit(MsmGemSubmit& s) {
        auto it = queues_.find(s.queueid);
        if (it == queues_.end()) return ENOENT;
        auto* bos = reinterpret_cast<const MsmSubmitBo*>(uintptr_t(s.bos));
        auto* cmds = reinterpret_cast<const MsmSubmitCmd*>(uintptr_t(s.cmds));
        std::vector<kgsl::CommandObject> ibs;
        for (uint32_t i = 0; i < s.nr_cmds; i++) {
            const MsmSubmitCmd& c = cmds[i];
            if (c.type != kSubmitCmdBuf) continue;
            if (c.submit_idx >= s.nr_bos) return EINVAL;
            auto o = objects_.find(bos[c.submit_idx].handle);
            if (o == objects_.end() || uint64_t(c.submit_offset) + c.size > o->second.size) return EINVAL;
            kgsl::CommandObject ib{};
            ib.gpuaddr = o->second.iova + c.submit_offset;
            ib.size = c.size;
            ib.flags = kgsl::kCmdlistIb;
            ib.id = bos[c.submit_idx].handle;
            ibs.push_back(ib);
        }
        kgsl::GpuCommand g{};
        g.flags = kgsl::kCmdbatchSubmitIbList;
        g.cmdlist = uint64_t(uintptr_t(ibs.data()));
        g.cmdsize = sizeof(kgsl::CommandObject);
        g.numcmds = uint32_t(ibs.size());
        g.context_id = it->second;
        if (k(kgsl::kGpuCommand, &g)) {
            int e = errno;
            fprintf(stderr, "hakios-metal: kgsl GPU_COMMAND: %s (%zu IBs)\n", strerror(e), ibs.size());
            return e;
        }
        s.fence = g.timestamp;
        for (uint32_t i = 0; i < s.nr_bos; i++) {
            auto o = objects_.find(bos[i].handle);
            if (o != objects_.end()) {
                o->second.busyCtx = it->second;
                o->second.busyTs = g.timestamp;
            }
        }
        return 0;
    }

    int waitTs(uint32_t ctx, uint32_t ts, int64_t deadlineNs) {
        int64_t left = deadlineNs - nowNs();
        kgsl::WaitTimestamp w{ctx, ts, unsigned(left <= 0 ? 0 : (left + 999999) / 1000000)};
        if (k(kgsl::kWaitTimestampCtx, &w) == 0) return 0;
        return errno == ETIMEDOUT || errno == EBUSY ? ETIMEDOUT : errno;
    }

    int fd_;
    std::mutex lock_;
    uint32_t chip_ = 0;
    uint64_t gmemSize_ = 0, gmemBase_ = 0;
    uint32_t nextQueue_ = 1;
    std::map<uint32_t, uint32_t> queues_;       // msm queue -> kgsl draw context
    std::map<uint32_t, Object> objects_;        // kgsl object id (the msm handle) -> its address and last use
    std::map<void*, uint64_t> sizes_;           // mappings, for munmap
};

}  // namespace

std::unique_ptr<Transport> openKgslGpu(std::string* why) {
    int fd = ::open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        *why = std::string("/dev/kgsl-3d0: ") + strerror(errno);
        return nullptr;
    }
    auto t = std::make_unique<KgslGpu>(fd);
    if (!t->open(why)) return nullptr;
    return t;
}

}  // namespace hakios::metal

#endif
