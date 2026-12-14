// The host bridge (boot-arg metal_host=1, with metal_nogpu=1): a guest under QEMU with hvf has its draws done by the
// Mac's GPU instead of nowhere. Included by c_api.cpp after its handles' structs.
//
// The core goes on as with no GPU -- its buffers are this process's own memory, its textures rows in them, its
// submissions finished at once -- and beside it each draw, clear, copy and blit becomes a record of
// components/metal/host/hostgpu_protocol.h in its command buffer's stream, sent at the commit (HAKIOS_HOSTGPU_SUBMIT,
// /dev/hakios-hostgpu) and done by the host before the commit returns. What the records name:
//   memory    a Buffer's pages, registered once (HAKIOS_HOSTGPU_REGISTER) and from then on the host's as they are
//   texture   a Texture: rows in registered memory, or the host's own (depth, stencil, mipmapped, multisample)
//   program   a program's two functions' AIR as the pipeline gave it, with its constants, and the core's pipeline state
// Objects are made on the host by records of a stream every submission begins with (made before any buffer of this
// process names them, in whatever order the buffers are committed), and let go when the core has let go of them.
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <unordered_map>

#include "../../../../include/board/hostgpu.h"
#include "../../host/hostgpu_protocol.h"

namespace hostbridge {

bool on() {
    static int v = -1;
    if (v < 0) {
        char args[1024] = "";
        size_t size = sizeof(args) - 1;
        v = sysctlbyname("kern.bootargs", args, &size, nullptr, 0) == 0 && strstr(args, "metal_host=1") != nullptr;
    }
    return v == 1;
}

void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char* fmt, ...) {
    static int fd = -1;
    static char who[96];
    if (fd < 0) {
        fd = open("/dev/console", O_WRONLY | O_NOCTTY);
        if (fd < 0) fd = 2;
        snprintf(who, sizeof(who), "HakiosMetal[%s %d]: host: ", getprogname(), getpid());
    }
    char line[600];
    const int n = snprintf(line, sizeof(line), "%s", who);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - size_t(n), fmt, ap);
    va_end(ap);
    (void)!write(fd, line, strlen(line));
}

// what this process has made on the host, by the core object it stands for
// (KEEP: the buffer held while it is registered, let go of in sweep() only after its UNREGISTER -- the host must be
// done with pages before the process frees them: freed first, a 2.6 GB guest's kernel found its own structures
// overwritten while host compute kernels ran, run mac124-126)
struct MemoryEntry { std::weak_ptr<Buffer> buffer; uint32_t handle; std::shared_ptr<Buffer> keep; };
struct TextureEntry { std::weak_ptr<Texture> texture; uint32_t id; };
struct ProgramEntry { std::weak_ptr<CompiledProgram> program; uint32_t id; };

std::mutex lock;   // all below
int device = -2;
std::unordered_map<const Buffer*, MemoryEntry> memory;
std::unordered_map<const Texture*, TextureEntry> textures;
// A texture the host holds as its own, by its GPU address: a view or a swizzled view of a compressed render target (the
// whole of it, as Texture::view serves one) is another core object over the same memory, and on the host the same
// texture -- given its parent's id, not an empty one of its own (backboardd draws its glass into one and samples a view).
// An id is let go of on the host when the last core object with it is.
struct OwnEntry { uint32_t id; uint32_t type, width, height, depth, levels, samples; };
std::unordered_map<uint64_t, OwnEntry> ownByAddress;
std::unordered_map<uint32_t, unsigned> textureRefs;
// a view as the core made it (Texture::view, Texture::swizzled): its parent and what of it, so that a view of a
// texture the host holds as its own is a view of that texture there too, not rows of the guest's memory apart from it
struct ViewEntry { std::weak_ptr<Texture> view, parent; uint32_t format, type, baseLevel, levels, baseSlice, slices; uint8_t swizzle[4]; };
std::unordered_map<const Texture*, ViewEntry> views;
std::unordered_map<uint32_t, std::shared_ptr<Texture>> hostViewParents;   // by the view's host id
std::unordered_map<const Texture*, std::weak_ptr<Texture>> shaderWrite;   // depth textures the core made without their write usage
std::unordered_map<const CompiledProgram*, ProgramEntry> programs;
struct KernelEntry { std::weak_ptr<CompiledKernel> kernel; uint32_t id; };
std::unordered_map<const CompiledKernel*, KernelEntry> kernels;
std::unordered_map<std::string, uint32_t> samplers;   // by the descriptor's bytes
std::vector<uint32_t> freeHandles;
uint32_t nextHandle = 1, nextTexture = 1, nextProgram = 1, nextSampler = 1, nextKernel = 1;
std::vector<uint64_t> making;    // records that make objects, sent at the start of the next submission
unsigned aliased, submits, draws, refusedDraws, registerFailures, patched, unnamedWords, uploads, blits, notSent, scaledBlits, dispatches, sentDispatches, unsentDispatches;
uint64_t uploadBytes;
double lastSaid;

int deviceLocked() {
    if (device == -2) {
        device = open(HAKIOS_HOSTGPU_DEVICE, O_RDWR);
        if (device < 0) say("no %s (%s): nothing is drawn\n", HAKIOS_HOSTGPU_DEVICE, strerror(errno));
        else say("drawing on the Mac's GPU (%s)\n", HAKIOS_HOSTGPU_DEVICE);
    }
    return device;
}

// a record appended to STREAM: SIZE bytes of struct T (its header filled), padded to 8
template <typename T>
T* append(std::vector<uint64_t>& stream, uint32_t op, size_t extra = 0) {
    const size_t bytes = (sizeof(T) + extra + 7) & ~size_t(7);
    const size_t at = stream.size();
    stream.resize(at + bytes / 8, 0);
    T* r = reinterpret_cast<T*>(stream.data() + at);
    r->h.op = op;
    r->h.bytes = uint32_t(bytes);
    return r;
}

// the memory handle of BUFFER, registered now if it is not yet (0: none)
uint32_t memoryOf(const std::shared_ptr<Buffer>& buffer) {
    if (buffer == nullptr || buffer->contents() == nullptr || buffer->length() == 0) return 0;
    auto it = memory.find(buffer.get());
    if (it != memory.end()) {
        if (it->second.buffer.lock() == buffer) return it->second.handle;
        // a buffer gone and another at its address: the old handle goes first
        (void)ioctl(device, HAKIOS_HOSTGPU_UNREGISTER, &it->second.handle);
        freeHandles.push_back(it->second.handle);
        memory.erase(it);
    }
    if (deviceLocked() < 0) return 0;
    uint32_t handle;
    if (!freeHandles.empty()) {
        handle = freeHandles.back();
        freeHandles.pop_back();
    } else if (nextHandle < HAKIOS_HOSTGPU_HANDLES) {
        handle = nextHandle++;
    } else {
        if (registerFailures++ < 5) say("no memory handle left (%u in use)\n", HAKIOS_HOSTGPU_HANDLES - 1);
        return 0;
    }
    struct hakios_hostgpu_register r = {};
    r.address = uint64_t(uintptr_t(buffer->contents()));
    r.length = buffer->length();
    r.handle = handle;
    if (ioctl(device, HAKIOS_HOSTGPU_REGISTER, &r) != 0) {
        if (registerFailures++ < 5) say("memory of %llu bytes not registered: %s\n", (unsigned long long)r.length, strerror(errno));
        freeHandles.push_back(handle);
        return 0;
    }
    memory[buffer.get()] = MemoryEntry{buffer, handle, buffer};
    return handle;
}

bool hostOwn(const Texture& t) {
    const uint32_t f = uint32_t(t.format());
    const bool depthOrStencil = f == 252 || f == 253 || f == 255 || f == 260 || f == 261;
    // (an array of one layer is a view of its rows; of more, the host's own: Metal views buffer rows as one 2D image)
    return depthOrStencil || t.levels() > 1 || t.samples() > 1 || t.contents() == nullptr ||
           (t.type() != TextureType::k2D && t.type() != TextureType::k2DArray) || (t.type() == TextureType::k2DArray && t.depth() > 1);
}

std::vector<uint32_t> staleTextures;   // ids of entries replaced by a texture at their address, let go of in sweep()

// one entry's hold on host texture ID let go of; the host's texture freed with the last (lock held)
void releaseTexture(uint32_t id) {
    if (--textureRefs[id] != 0) return;
    textureRefs.erase(id);
    for (auto a = ownByAddress.begin(); a != ownByAddress.end(); ++a) {
        if (a->second.id == id) {
            ownByAddress.erase(a);
            break;
        }
    }
    append<hg_free>(making, HG_TEXTURE_FREE)->id = id;
    hostViewParents.erase(id);
}

uint32_t textureOf(const std::shared_ptr<Texture>& texture) {
    if (texture == nullptr) return 0;
    auto it = textures.find(texture.get());
    if (it != textures.end() && it->second.texture.lock() == texture) return it->second.id;
    // (an entry of a texture gone whose address this one has now -- malloc hands the same address to the next frame's:
    // let go of its id first, or the map's entry is overwritten, the id's count never reaches zero and the host keeps
    // that texture for ever: backboardd's 1920x1080 depth targets, 1.2 GB a minute of the Mac's memory, run mac150)
    // (let go of in sweep(), as an entry found expired there is: freed now, the free went out ahead of a command buffer
    // still being made that drew into it -- "a pass into a texture the host does not have", run mac151)
    if (it != textures.end()) {
        staleTextures.push_back(it->second.id);
        textures.erase(it);
    }
    auto v = views.find(texture.get());
    if (v != views.end() && v->second.view.lock() == texture) {
        std::shared_ptr<Texture> parent = v->second.parent.lock();
        if (parent != nullptr && hostOwn(*parent)) {
            const uint32_t parentId = textureOf(parent);
            if (parentId != 0) {
                const uint32_t id = nextTexture++;
                textureRefs[id] = 1;
                auto* r = append<hg_texture_view>(making, HG_TEXTURE_VIEW);
                r->id = id;
                r->parent = parentId;
                r->pixel_format = v->second.format;
                r->type = v->second.type;
                r->base_level = v->second.baseLevel;
                r->levels = v->second.levels;
                r->base_slice = v->second.baseSlice;
                r->slices = v->second.slices;
                memcpy(r->swizzle, v->second.swizzle, 4);
                textures[texture.get()] = TextureEntry{texture, id};
                // (the parent kept while its view is: the core's view shares its memory, not the object)
                hostViewParents[id] = parent;
                aliased++;
                return id;
            }
        }
    }
    const bool own = hostOwn(*texture);
    if (own) {
        auto a = ownByAddress.find(texture->gpuAddress());
        if (a != ownByAddress.end()) {
            const OwnEntry& o = a->second;
            if (o.type == uint32_t(texture->type()) && o.width == texture->width() && o.height == texture->height() &&
                o.depth == texture->depth() && o.levels == texture->levels() && o.samples == texture->samples()) {
                textures[texture.get()] = TextureEntry{texture, o.id};
                textureRefs[o.id]++;
                aliased++;
                return o.id;
            }
        }
    }
    const uint32_t handle = own ? 0 : memoryOf(texture->buffer());
    if (!own && handle == 0) return 0;
    const uint32_t id = nextTexture++;
    textureRefs[id] = 1;
    if (own) ownByAddress[texture->gpuAddress()] = OwnEntry{id, uint32_t(texture->type()), texture->width(), texture->height(), texture->depth(),
                                                           texture->levels(), texture->samples()};
    auto* r = append<hg_texture>(making, HG_TEXTURE);
    r->id = id;
    r->handle = handle;
    r->offset = own ? 0 : uint64_t(static_cast<uint8_t*>(texture->contents()) - static_cast<uint8_t*>(texture->buffer()->contents()));
    r->type = uint32_t(texture->type());
    r->pixel_format = uint32_t(texture->format());
    r->width = texture->width();
    r->height = texture->height();
    // (the core keeps an array's layers in DEPTH, a 3D texture's slices too)
    const bool array = texture->type() == TextureType::k2DArray || texture->type() == TextureType::k1DArray ||
                       texture->type() == TextureType::kCubeArray;
    r->depth = texture->type() == TextureType::k3D ? texture->depth() : 1;
    r->array_length = array ? texture->depth() : 1;
    r->levels = texture->levels();
    r->samples = texture->samples();
    r->usage = texture->usage();
    {
        auto w = shaderWrite.find(texture.get());
        if (w != shaderWrite.end()) {
            if (w->second.lock() == texture) r->usage |= 2u;
            shaderWrite.erase(w);
        }
    }
    r->row_bytes = uint32_t(texture->bytesPerRow());
    textures[texture.get()] = TextureEntry{texture, id};
    return id;
}

// the records made so far sent now, alone (lock held): what an upload adds is kept from piling up -- the stream is
// the process's memory and wired while the host reads it, and a 3 GB guest let go of backboardd for 265 MB
void flushMaking() {
    if (making.empty() || deviceLocked() < 0) return;
    std::vector<uint64_t> stream;
    stream.swap(making);
    struct hakios_hostgpu_submit sub = {};
    sub.address = uint64_t(uintptr_t(stream.data()));
    sub.length = stream.size() * 8;
    const int e = ioctl(device, HAKIOS_HOSTGPU_SUBMIT, &sub) == 0 ? 0 : errno;
    submits++;
    if (e != 0 && submits < 50) say("records of %llu bytes not sent: %s\n", (unsigned long long)sub.length, strerror(e));
}

// what the guest's processor wrote into TEXTURE (-replaceRegion:), sent when the host has the texture as its own (the
// guest's memory is the host's for the others); LAYERED: the 3D form, Z a slice or a layer and D their count. In bands
// of at most 4 MB, each sent once 8 MB of records wait.
void upload(const std::shared_ptr<Texture>& texture, unsigned level, unsigned x, unsigned y, unsigned z, unsigned w, unsigned h, unsigned d,
            const void* bytes, uint64_t bytesPerRow, uint64_t bytesPerImage, bool layered) {
    if (texture == nullptr || bytes == nullptr || w == 0 || h == 0 || !hostOwn(*texture)) return;
    std::lock_guard<std::mutex> g(lock);
    const unsigned images = layered && d ? d : 1;
    const uint64_t band = 4u << 20;
    const unsigned rows = bytesPerRow != 0 && bytesPerRow < band ? unsigned(std::min<uint64_t>(h, band / bytesPerRow)) : 1;
    // (a compressed format's rows are rows of blocks: bands of whole blocks, four texel rows of the bands' height)
    const FormatInfo* info = formatInfo(texture->format());
    const unsigned blockH = info != nullptr && info->blockH ? info->blockH : 1;
    const unsigned step = std::max(blockH, blockH > 1 ? rows / blockH * blockH : rows);
    for (unsigned image = 0; image < images; image++) {
        for (unsigned top = 0; top < h; top += step) {
            const unsigned n = std::min(step, h - top);
            uint64_t length = 0;
            if (!texture->sourceBytes(w, n, 0, bytesPerRow, 0, &length) || length == 0 || length > (64u << 20)) return;
            const uint32_t id = textureOf(texture);
            if (id == 0) return;
            const auto* from = static_cast<const uint8_t*>(bytes) + uint64_t(image) * bytesPerImage + uint64_t(top / blockH) * bytesPerRow;
            auto* r = append<hg_upload>(making, HG_UPLOAD, length);
            r->id = id;
            r->level = level;
            r->x = x;
            r->y = y + top;
            r->z = layered ? z + image : 0;
            r->w = w;
            r->height = n;
            r->d = 1;
            r->bytes_per_row = bytesPerRow;
            r->bytes_per_image = bytesPerRow * n;
            r->length = length;
            memcpy(r + 1, from, length);
            uploads++;
            uploadBytes += length;
            if (making.size() * 8 > (8u << 20)) flushMaking();
        }
    }
}

uint32_t textureOf(hakios_metal_texture* t) { return t != nullptr ? textureOf(t->texture) : 0; }

// what a sampler's id names, for the words of argument buffers (hakios_metal_sampler_new tells each)
std::unordered_map<uint64_t, hakios_metal_sampler_desc> samplerDescs;
void noteView(const std::shared_ptr<Texture>& view, const std::shared_ptr<Texture>& parent, uint32_t format, uint32_t type, uint32_t baseLevel,
              uint32_t levels, uint32_t baseSlice, uint32_t slices, const uint8_t swizzle[4]) {
    std::lock_guard<std::mutex> g(lock);
    for (auto it = views.begin(); it != views.end();) it = it->second.view.expired() ? views.erase(it) : std::next(it);
    ViewEntry e{view, parent, format, type, baseLevel, levels, baseSlice, slices, {2, 3, 4, 5}};
    if (swizzle != nullptr) memcpy(e.swizzle, swizzle, 4);
    views[view.get()] = e;
}

void noteShaderWrite(const std::shared_ptr<Texture>& t) {
    std::lock_guard<std::mutex> g(lock);
    for (auto it = shaderWrite.begin(); it != shaderWrite.end();) it = it->second.expired() ? shaderWrite.erase(it) : std::next(it);
    shaderWrite[t.get()] = t;
}

void noteSampler(uint64_t id, const hakios_metal_sampler_desc& d) {
    std::lock_guard<std::mutex> g(lock);
    samplerDescs[id] = d;
}

uint32_t samplerOf(const hakios_metal_sampler_desc* d);

// the words of the argument buffers STAGE's function reads, named for the host: Metal on the host reads the buffers
// themselves, and what the guest wrote in them is its own addresses and ids
void patchesOf(const std::vector<Resource>& resources, uint32_t stage, hakios_metal_buffer* const* buffers, const uint64_t* offsets,
               unsigned count, std::vector<hg_patch>* out, std::vector<std::shared_ptr<void>>* keep) {
    for (const Resource& r : resources) {
        if (r.argbufSet == ~0u || r.argbufOffset == kArgbufWhole || r.argbufSet >= count || buffers[r.argbufSet] == nullptr) continue;
        const std::shared_ptr<Buffer>& set = buffers[r.argbufSet]->buffer;
        const uint64_t from = offsets != nullptr ? offsets[r.argbufSet] : 0;
        if (set == nullptr || set->contents() == nullptr || from > set->length() || r.argbufOffset > set->length() - from ||
            8 > set->length() - from - r.argbufOffset) {
            continue;
        }
        uint64_t word = 0;
        memcpy(&word, static_cast<const uint8_t*>(set->contents()) + from + r.argbufOffset, 8);
        if (word == 0) continue;
        hg_patch pt = {stage, r.argbufSet, r.argbufOffset, HG_PATCH_NONE, 0, 0, 0};
        switch (r.kind) {
        case Resource::kConstantBuffer:
        case Resource::kDeviceBuffer: {
            uint64_t offset = 0;
            std::shared_ptr<Buffer> b = bufferAt(word, &offset);
            if (b != nullptr && (pt.handle = memoryOf(b)) != 0) {
                pt.kind = HG_PATCH_BUFFER;
                pt.offset = offset;
                keep->push_back(b);
            }
            break;
        }
        case Resource::kTexture:
        case Resource::kImage: {
            std::shared_ptr<Texture> t = Texture::byResourceId(word);
            if (t != nullptr && (pt.handle = textureOf(t)) != 0) {
                pt.kind = HG_PATCH_TEXTURE;
                keep->push_back(t);
            }
            break;
        }
        case Resource::kSampler: {
            auto it = samplerDescs.find(word);
            if (it != samplerDescs.end() && (pt.handle = samplerOf(&it->second)) != 0) pt.kind = HG_PATCH_SAMPLER;
            break;
        }
        default:
            continue;
        }
        if (pt.kind == HG_PATCH_NONE) unnamedWords++;
        out->push_back(pt);
    }
}

uint32_t samplerOf(const hakios_metal_sampler_desc* d) {
    if (d == nullptr) return 0;
    std::string key(reinterpret_cast<const char*>(d), sizeof(*d));
    auto it = samplers.find(key);
    if (it != samplers.end()) return it->second;
    const uint32_t id = nextSampler++;
    auto* r = append<hg_sampler>(making, HG_SAMPLER);
    r->id = id;
    r->min_filter = d->min_filter;
    r->mag_filter = d->mag_filter;
    r->mip_filter = d->mip_filter;
    r->s = d->s_address;
    r->t = d->t_address;
    r->r = d->r_address;
    r->compare = d->compare_function;
    r->max_anisotropy = d->max_anisotropy;
    r->normalized = d->normalized_coordinates != 0;
    r->border = d->border_color;
    r->lod_min = d->lod_min_clamp;
    r->lod_max = d->lod_max_clamp;
    samplers[key] = id;
    return id;
}

uint32_t programOf(hakios_metal_program* p) {
    if (p == nullptr || p->program == nullptr || p->host == nullptr) return 0;
    const CompiledProgram* cp = p->program.get();
    auto it = programs.find(cp);
    if (it != programs.end() && it->second.program.lock() == p->program) return it->second.id;
    const HostSource& s = *p->host;
    const Program& state = p->program->program;
    const size_t extra = (s.vsConstants.size() + s.fsConstants.size()) * sizeof(hg_constant) + s.vs.size() + s.fs.size();
    const uint32_t id = nextProgram++;
    auto* r = append<hg_program>(making, HG_PROGRAM, extra);
    r->id = id;
    r->samples = state.samples ? state.samples : 1;
    r->vs_bytes = uint32_t(s.vs.size());
    r->fs_bytes = uint32_t(s.fs.size());
    r->vs_constants = uint32_t(s.vsConstants.size());
    r->fs_constants = uint32_t(s.fsConstants.size());
    for (uint32_t i = 0; i < 8; i++) {
        const ColorBlend& b = i == 0 ? state.blend : state.moreBlend[i - 1];
        r->blend[i] = hg_blend{b.enabled ? 1u : 0u, b.rgbOp, b.alphaOp, b.srcRgb, b.dstRgb, b.srcAlpha, b.dstAlpha, b.writeMask};
    }
    for (uint32_t i = 0; i < HG_ATTRIBUTES && i < kMaxVertexAttributes; i++) {
        const VertexAttribute& a = state.vertexDescriptor.attributes[i];
        r->attribute[i] = hg_vertex_attribute{a.format != VertexFormat::kInvalid ? 1u : 0u, uint32_t(a.format), a.offset, a.bufferIndex};
    }
    for (uint32_t i = 0; i < HG_LAYOUTS && i < kMaxVertexBuffers; i++) {
        const VertexLayout& l = state.vertexDescriptor.layouts[i];
        r->layout[i] = hg_vertex_layout{l.stride != 0 ? 1u : 0u, l.stride, uint32_t(l.step), l.stepRate};
    }
    snprintf(r->name, sizeof(r->name), "%s", p->program->name.c_str());
    auto* k = reinterpret_cast<hg_constant*>(r + 1);
    for (const auto& c : s.vsConstants) *k++ = hg_constant{c.index, 0, {c.bits, c.more[0], c.more[1], c.more[2]}};
    for (const auto& c : s.fsConstants) *k++ = hg_constant{c.index, 0, {c.bits, c.more[0], c.more[1], c.more[2]}};
    auto* code = reinterpret_cast<uint8_t*>(k);
    if (!s.vs.empty()) memcpy(code, s.vs.data(), s.vs.size());
    if (!s.fs.empty()) memcpy(code + s.vs.size(), s.fs.data(), s.fs.size());
    programs[cp] = ProgramEntry{p->program, id};
    return id;
}

hg_attachment attachmentOf(hakios_metal_texture* t, unsigned load, unsigned store, const double* clear, unsigned level, unsigned slice) {
    hg_attachment a = {};
    a.texture = textureOf(t);
    a.load = load;
    a.store = store;
    a.level = level;
    a.slice = slice;
    if (clear != nullptr) memcpy(a.clear, clear, sizeof(a.clear));
    return a;
}

void passOf(const struct hakios_metal_render_pass* p, hg_pass* out) {
    memset(out, 0, sizeof(*out));
    out->color[0] = attachmentOf(p->color0, p->load_action, p->store_action, p->clear_color, p->color0_level, p->color0_slice);
    for (int i = 0; i < 7; i++) {
        const auto& m = p->more[i];
        if (m.texture != nullptr) out->color[i + 1] = attachmentOf(m.texture, m.load_action, m.store_action, m.clear_color, m.level, m.slice);
    }
    if (p->depth != nullptr) {
        const double d[4] = {p->clear_depth, 0, 0, 0};
        out->depth = attachmentOf(p->depth, p->depth_load_action, p->depth_store_action, d, p->depth_level, p->depth_slice);
    }
    if (p->stencil != nullptr) {
        const double s[4] = {double(p->clear_stencil), 0, 0, 0};
        out->stencil = attachmentOf(p->stencil, p->stencil_load_action, p->stencil_store_action, s, 0, 0);
    }
    out->depth_state_set = uint32_t(p->depth_state_set);
    out->depth_compare = p->depth_compare;
    out->depth_write = uint32_t(p->depth_write);
    out->stencil_state_set = uint32_t(p->stencil_state_set);
    out->front = hg_stencil_face{p->stencil_front.compare, p->stencil_front.stencil_fail, p->stencil_front.depth_fail, p->stencil_front.pass,
                                 p->stencil_front.read_mask, p->stencil_front.write_mask};
    out->back = hg_stencil_face{p->stencil_back.compare, p->stencil_back.stencil_fail, p->stencil_back.depth_fail, p->stencil_back.pass,
                                p->stencil_back.read_mask, p->stencil_back.write_mask};
    out->front_reference = p->stencil_front_reference;
    out->back_reference = p->stencil_back_reference;
    out->cull_mode = p->cull_mode;
    out->winding = p->winding;
    memcpy(out->blend_color, p->blend_color, sizeof(out->blend_color));
    out->depth_hidden = uint32_t(p->depth_hidden);
}

// a pass's attachments held by CB until it is sent: a target let go of before then was freed on the host by another
// buffer's sweep() ahead of this one's records ("a pass into a texture the host does not have", run mac151)
void keepPass(hakios_metal_cb* cb, const struct hakios_metal_render_pass* p) {
    if (p->color0 != nullptr) cb->hostKeep.push_back(p->color0->texture);
    for (int i = 0; i < 7; i++) if (p->more[i].texture != nullptr) cb->hostKeep.push_back(p->more[i].texture->texture);
    if (p->depth != nullptr) cb->hostKeep.push_back(p->depth->texture);
    if (p->stencil != nullptr) cb->hostKeep.push_back(p->stencil->texture);
}

int clear(hakios_metal_cb* cb, const struct hakios_metal_render_pass* pass) {
    std::lock_guard<std::mutex> g(lock);
    auto* r = append<hg_clear>(cb->host, HG_CLEAR);
    passOf(pass, &r->pass);
    keepPass(cb, pass);
    return 0;
}

int draw(hakios_metal_cb* cb, hakios_metal_program* p, const struct hakios_metal_render_pass* pass, const struct hakios_metal_viewport* viewport,
         const struct hakios_metal_scissor* scissor, unsigned primitive, unsigned vertexStart, unsigned vertexCount, unsigned instanceCount,
         hakios_metal_buffer* indexBuffer, unsigned indexType, uint64_t indexOffset, int baseVertex, unsigned baseInstance,
         hakios_metal_buffer* const* vsBuffers, const uint64_t* vsOffsets, unsigned vsCount, hakios_metal_buffer* const* fsBuffers,
         const uint64_t* fsOffsets, unsigned fsCount, hakios_metal_texture* const* fsTextures, unsigned fsTextureCount,
         hakios_metal_sampler* const* fsSamplers, unsigned fsSamplerCount) {
    std::lock_guard<std::mutex> g(lock);
    if (cb->indirect != nullptr) {
        cb->indirect = nullptr;   // (an indirect draw: not yet; said in the counts)
        refusedDraws++;
        return 0;
    }
    const uint32_t program = programOf(p);
    if (program == 0) {
        refusedDraws++;
        return 0;
    }
    const unsigned vsTex = unsigned(cb->hostVsTextures.size()), vsSamp = unsigned(cb->hostVsSamplers.size());
    const size_t bindings = vsCount + fsCount + vsTex + fsTextureCount + vsSamp + fsSamplerCount;
    std::vector<hg_patch> patches;
    std::vector<std::shared_ptr<void>> named;
    patchesOf(p->program->vs->resources, 0, vsBuffers, vsOffsets, vsCount, &patches, &named);
    patchesOf(p->program->fs->resources, 1, fsBuffers, fsOffsets, fsCount, &patches, &named);
    for (auto& k : named) cb->hostKeep.push_back(std::move(k));
    auto* r = append<hg_draw>(cb->host, HG_DRAW, bindings * sizeof(hg_binding) + patches.size() * sizeof(hg_patch));
    const size_t at = size_t(reinterpret_cast<uint64_t*>(r) - cb->host.data());   // (the stream may move as objects are made: by index)
    hg_pass ps;
    passOf(pass, &ps);
    keepPass(cb, pass);
    for (unsigned i = 0; i < vsTex; i++) if (cb->hostVsTextures[i]) cb->hostKeep.push_back(cb->hostVsTextures[i]);
    std::vector<hg_binding> b;
    b.reserve(bindings);
    for (unsigned i = 0; i < vsCount; i++) b.push_back(hg_binding{vsBuffers[i] ? memoryOf(vsBuffers[i]->buffer) : 0, 0, vsOffsets ? vsOffsets[i] : 0});
    for (unsigned i = 0; i < fsCount; i++) b.push_back(hg_binding{fsBuffers[i] ? memoryOf(fsBuffers[i]->buffer) : 0, 0, fsOffsets ? fsOffsets[i] : 0});
    for (unsigned i = 0; i < vsTex; i++) b.push_back(hg_binding{textureOf(cb->hostVsTextures[i]), 0, 0});
    for (unsigned i = 0; i < fsTextureCount; i++) b.push_back(hg_binding{textureOf(fsTextures[i]), 0, 0});
    for (unsigned i = 0; i < vsSamp; i++) b.push_back(hg_binding{cb->hostVsSamplers[i], 0, 0});
    for (unsigned i = 0; i < fsSamplerCount; i++) b.push_back(hg_binding{fsSamplers[i] ? samplerOf(&fsSamplers[i]->desc) : 0, 0, 0});
    const uint32_t index = indexBuffer != nullptr ? memoryOf(indexBuffer->buffer) : 0;
    r = reinterpret_cast<hg_draw*>(cb->host.data() + at);
    r->pass = ps;
    r->program = program;
    r->primitive = primitive;
    r->vertex_start = vertexStart;
    r->vertex_count = vertexCount;
    r->instance_count = instanceCount ? instanceCount : 1;
    r->base_instance = baseInstance;
    r->index_handle = index;
    r->index_type = indexType;
    r->index_offset = indexOffset;
    r->base_vertex = baseVertex;
    r->has_viewport = viewport != nullptr;
    if (viewport != nullptr) {
        const double v[6] = {viewport->x, viewport->y, viewport->width, viewport->height, viewport->znear, viewport->zfar};
        memcpy(r->viewport, v, sizeof(v));
    }
    r->has_scissor = scissor != nullptr;
    if (scissor != nullptr) {
        const uint32_t s[4] = {scissor->x, scissor->y, scissor->width, scissor->height};
        memcpy(r->scissor, s, sizeof(s));
    }
    r->vs_buffers = vsCount;
    r->fs_buffers = fsCount;
    r->vs_textures = vsTex;
    r->fs_textures = fsTextureCount;
    r->vs_samplers = vsSamp;
    r->fs_samplers = fsSamplerCount;
    if (!b.empty()) memcpy(r + 1, b.data(), b.size() * sizeof(hg_binding));
    r->patches = uint32_t(patches.size());
    if (!patches.empty()) memcpy(reinterpret_cast<hg_binding*>(r + 1) + b.size(), patches.data(), patches.size() * sizeof(hg_patch));
    patched += r->patches;
    // what the stream names lives until it is sent
    if (indexBuffer != nullptr) cb->hostKeep.push_back(indexBuffer->buffer);
    for (unsigned i = 0; i < vsCount; i++) if (vsBuffers[i]) cb->hostKeep.push_back(vsBuffers[i]->buffer);
    for (unsigned i = 0; i < fsCount; i++) if (fsBuffers[i]) cb->hostKeep.push_back(fsBuffers[i]->buffer);
    for (unsigned i = 0; i < fsTextureCount; i++) if (fsTextures[i]) cb->hostKeep.push_back(fsTextures[i]->texture);
    draws++;
    return 0;
}

// the blit encoder's work, in CB's order with its draws: with metal_nogpu the guest does none of it itself
int copy(hakios_metal_cb* cb, hakios_metal_buffer* from, uint64_t fromOffset, hakios_metal_buffer* to, uint64_t toOffset, uint64_t length) {
    std::lock_guard<std::mutex> g(lock);
    const uint32_t a = memoryOf(from->buffer), b = memoryOf(to->buffer);
    if (a == 0 || b == 0 || length == 0) return notSent++, 0;
    auto* r = append<hg_copy>(cb->host, HG_COPY);
    r->from = a;
    r->to = b;
    r->from_offset = fromOffset;
    r->to_offset = toOffset;
    r->length = length;
    cb->hostKeep.push_back(from->buffer);
    cb->hostKeep.push_back(to->buffer);
    blits++;
    return 0;
}

int fill(hakios_metal_cb* cb, hakios_metal_buffer* buffer, uint64_t offset, uint64_t length, uint8_t value) {
    std::lock_guard<std::mutex> g(lock);
    const uint32_t h = memoryOf(buffer->buffer);
    if (h == 0 || length == 0) return notSent++, 0;
    auto* r = append<hg_fill>(cb->host, HG_FILL);
    r->handle = h;
    r->value = value;
    r->offset = offset;
    r->length = length;
    cb->hostKeep.push_back(buffer->buffer);
    blits++;
    return 0;
}

// a copy of one size (a scale is not sent yet: counted)
int blit(hakios_metal_cb* cb, hakios_metal_texture* from, unsigned fromLevel, unsigned sx, unsigned sy, unsigned sw, unsigned sh,
         hakios_metal_texture* to, unsigned toLevel, unsigned dx, unsigned dy, unsigned dw, unsigned dh) {
    std::lock_guard<std::mutex> g(lock);
    if (sw != dw || sh != dh) return scaledBlits++, 0;
    const uint32_t a = textureOf(from), b = textureOf(to);
    if (a == 0 || b == 0) return notSent++, 0;
    auto* r = append<hg_blit>(cb->host, HG_BLIT);
    r->from = a;
    r->to = b;
    r->from_level = fromLevel;
    r->sx = sx;
    r->sy = sy;
    r->width = sw;
    r->height = sh;
    r->to_level = toLevel;
    r->dx = dx;
    r->dy = dy;
    cb->hostKeep.push_back(from->texture);
    cb->hostKeep.push_back(to->texture);
    blits++;
    return 0;
}

int mipmaps(hakios_metal_cb* cb, hakios_metal_texture* t) {
    std::lock_guard<std::mutex> g(lock);
    const uint32_t id = textureOf(t);
    if (id == 0) return notSent++, 0;
    append<hg_free>(cb->host, HG_MIPMAPS)->id = id;
    cb->hostKeep.push_back(t->texture);
    blits++;
    return 0;
}

// K's id on the host, its function sent first if it is not there yet (0: a kernel the host is not given)
uint32_t kernelOf(hakios_metal_kernel* k) {
    if (k == nullptr || k->kernel == nullptr || k->host == nullptr) return 0;
    const CompiledKernel* ck = k->kernel.get();
    auto it = kernels.find(ck);
    if (it != kernels.end() && it->second.kernel.lock() == k->kernel) return it->second.id;
    const HostSource& s = *k->host;
    const size_t extra = s.vsConstants.size() * sizeof(hg_constant) + s.vs.size();
    const uint32_t id = nextKernel++;
    auto* r = append<hg_program>(making, HG_KERNEL, extra);
    r->id = id;
    r->samples = 1;
    r->vs_bytes = uint32_t(s.vs.size());
    r->vs_constants = uint32_t(s.vsConstants.size());
    snprintf(r->name, sizeof(r->name), "%s", k->kernel->name.c_str());
    auto* c = reinterpret_cast<hg_constant*>(r + 1);
    for (const auto& x : s.vsConstants) *c++ = hg_constant{x.index, 0, {x.bits, x.more[0], x.more[1], x.more[2]}};
    memcpy(c, s.vs.data(), s.vs.size());
    kernels[ck] = KernelEntry{k->kernel, id};
    return id;
}

// a compute dispatch, in CB's order with its draws (ARGS not null: the indirect form, GROUPS read from it)
void dispatch(hakios_metal_cb* cb, hakios_metal_kernel* k, const unsigned groups[3], const unsigned threads[3], hakios_metal_buffer* args,
              uint64_t argsOffset, hakios_metal_buffer* const* buffers, const uint64_t* offsets, unsigned count,
              hakios_metal_texture* const* textures, unsigned textureCount, hakios_metal_sampler* const* samplers, unsigned samplerCount) {
    std::lock_guard<std::mutex> g(lock);
    dispatches++;
    const uint32_t kernel = kernelOf(k);
    if (kernel == 0) {
        unsentDispatches++;
        return;
    }
    const uint32_t indirect = args != nullptr ? memoryOf(args->buffer) : 0;
    if (args != nullptr && indirect == 0) {
        unsentDispatches++;
        return;
    }
    std::vector<hg_patch> patches;
    std::vector<std::shared_ptr<void>> named;
    patchesOf(k->kernel->resources, 2, buffers, offsets, count, &patches, &named);
    for (auto& x : named) cb->hostKeep.push_back(std::move(x));
    std::vector<hg_binding> b;
    for (unsigned i = 0; i < count; i++) b.push_back(hg_binding{buffers && buffers[i] ? memoryOf(buffers[i]->buffer) : 0, 0, offsets ? offsets[i] : 0});
    for (unsigned i = 0; i < textureCount; i++) b.push_back(hg_binding{textures ? textureOf(textures[i]) : 0, 0, 0});
    for (unsigned i = 0; i < samplerCount; i++) b.push_back(hg_binding{samplers && samplers[i] ? samplerOf(&samplers[i]->desc) : 0, 0, 0});
    auto* r = append<hg_dispatch>(cb->host, HG_DISPATCH, b.size() * sizeof(hg_binding) + patches.size() * sizeof(hg_patch));
    r->kernel = kernel;
    r->indirect_handle = indirect;
    r->indirect_offset = argsOffset;
    for (int i = 0; i < 3; i++) {
        r->groups[i] = groups[i];
        r->threads[i] = threads[i];
    }
    r->threadgroup[0] = cb->threadgroupLength;
    for (int i = 1; i < 8; i++) r->threadgroup[i] = cb->threadgroupLengths[i];
    r->buffers = count;
    r->textures = textureCount;
    r->samplers = samplerCount;
    r->patches = uint32_t(patches.size());
    auto* at = reinterpret_cast<hg_binding*>(r + 1);
    if (!b.empty()) memcpy(at, b.data(), b.size() * sizeof(hg_binding));
    if (!patches.empty()) memcpy(at + b.size(), patches.data(), patches.size() * sizeof(hg_patch));
    patched += r->patches;
    for (unsigned i = 0; i < count; i++) if (buffers && buffers[i]) cb->hostKeep.push_back(buffers[i]->buffer);
    for (unsigned i = 0; i < textureCount; i++) if (textures && textures[i]) cb->hostKeep.push_back(textures[i]->texture);
    if (args != nullptr) cb->hostKeep.push_back(args->buffer);
    sentDispatches++;
}

// the objects the core has let go of, let go of on the host too (lock held)
void sweep() {
    for (uint32_t id : staleTextures) releaseTexture(id);
    staleTextures.clear();
    for (auto it = textures.begin(); it != textures.end();) {
        if (it->second.texture.expired()) {
            releaseTexture(it->second.id);
            it = textures.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = programs.begin(); it != programs.end();) {
        if (it->second.program.expired()) {
            append<hg_free>(making, HG_PROGRAM_FREE)->id = it->second.id;
            it = programs.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = kernels.begin(); it != kernels.end();) {
        if (it->second.kernel.expired()) {
            append<hg_free>(making, HG_KERNEL_FREE)->id = it->second.id;
            it = kernels.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = memory.begin(); it != memory.end();) {
        if (it->second.keep.use_count() == 1) {   // (only this entry holds it: unregistered, then let go of)
            (void)ioctl(device, HAKIOS_HOSTGPU_UNREGISTER, &it->second.handle);
            it->second.keep.reset();
            freeHandles.push_back(it->second.handle);
            it = memory.erase(it);
        } else {
            ++it;
        }
    }
}

// CB's stream, after the records that make what it names, done by the host now
void submit(hakios_metal_cb* cb) {
    std::lock_guard<std::mutex> g(lock);
    if (cb->host.empty() && making.empty()) return;
    if (deviceLocked() < 0) {
        cb->host.clear();
        making.clear();
        return;
    }
    std::vector<uint64_t> stream;
    stream.swap(making);
    stream.insert(stream.end(), cb->host.begin(), cb->host.end());
    cb->host.clear();
    struct hakios_hostgpu_submit s = {};
    s.address = uint64_t(uintptr_t(stream.data()));
    s.length = stream.size() * 8;
    const int e = ioctl(device, HAKIOS_HOSTGPU_SUBMIT, &s) == 0 ? 0 : errno;
    submits++;
    if (e != 0 && submits < 50) say("a submission of %llu bytes failed: %s\n", (unsigned long long)s.length, strerror(e));
    cb->hostKeep.clear();
    sweep();
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const double now = ts.tv_sec + ts.tv_nsec / 1e9;
    if (now - lastSaid > 10) {
        lastSaid = now;
        say("%u submissions, %u draws (%u not sent); %zu memory, %zu textures (%u views of the host's own), %zu programs on the host; %u argument-buffer words"
            " named (%u not); %u uploads (%llu MB); %u blits, %u of %u dispatches; not sent: %u dispatches, %u scaled blits, %u others\n", submits, draws,
            refusedDraws, memory.size(), textures.size(), aliased, programs.size(), patched, unnamedWords, uploads, (unsigned long long)(uploadBytes >> 20),
            blits, sentDispatches, dispatches, unsentDispatches, scaledBlits, notSent);
    }
}

}  // namespace hostbridge
