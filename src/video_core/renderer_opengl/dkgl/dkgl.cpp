// The OpenGL gl_backend.cpp uses, on deko3d (the Switch's own graphics library) instead of Mesa: built with -DDKGL, this file defines the
// function pointers glad declares and the EGL calls, and neither libglad, libEGL nor Mesa is linked. gl_backend.cpp stays what it is, with
// all it knows about the 3DS's render targets, and what's under it changes:
//
// - No shader is compiled on the console. deko3d takes shaders compiled on the PC (uam, to .dksh), so glCreateShaderProgramv and
//   glCompileShader look the text up by its hash in sdmc:/3ds-nx/dksh (<v|f>_<fnv64>.dksh). One that isn't there is written beside them
//   as .glsl and reported as not compiled; gl_backend.cpp then draws with the uber shader or shades the vertices on the CPU, and
//   tools/switch/dk_shaders.py compiles what was written for the next start. The shaders every game needs (shader_text.h, the uber and
//   pass-through shaders) come with the build.
// - A draw is a few words in a command list, with none of Mesa's validation: state is recorded as GL sets it and sent at the next draw,
//   only what changed.
//
// Conventions. The device is made GL's way: DkDeviceFlags_OriginLowerLeft (clip y = -1 is an image's row 0, as GL has a framebuffer
// object; deko3d turns the winding and has the display flip what it's given, so the window is right side up too) and
// DkDeviceFlags_DepthMinusOneToOne (clip z -1..1). With that, textures, render targets, gl_FragCoord, scissors and viewports are the
// same numbers as GL's, and deko3d's copies and blits work on rows as memory has them. Checked against deko3d's source
// (dk_device.h's viewportFlipY and windingFlip, dk_swapchain.cpp, gpu_3d_base.cpp), not yet on a console: sdmc:/3ds-nx/dkgl.txt can
// turn the winding or the final picture round (flip_winding = 1, flip_present = 1) if one of them is wrong after all.
// Framebuffer 0 is an image of this file's, copied to the display's at eglSwapBuffers.
// Depth and stencil images only ever meet the 3D engine here (the 2D engine doesn't take them): their uploads, read-backs and copies
// are draws, the depth through gl_FragDepth and the stencil a bit at a time.
//
// Not here: transform feedback (gpu_vs = 2's check), program binaries, and whatever GL gl_backend.cpp doesn't call.
#ifdef DKGL
#include <switch.h>

#include <deko3d.h>

#include <EGL/egl.h>
#include <glad/glad.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <unordered_set>
#include <cstdarg>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "rt.h"
#include "shader_text.h"
#include "dk_lsfg.h"
namespace kernel { std::string save_root(); }  // (kernel.h's: the game's folder of saves, where dk_swap looks for its lsfg file)

namespace {
constexpr u32 WIN_W = 1280, WIN_H = 720;
const char *const k_shader_dir = "sdmc:/3ds-nx/dksh";

// ---------------------------------------------------------------- the device
DkDevice dev;
DkQueue queue;
DkCmdBuf cmd;
DkSwapchain swapchain;
bool dk_ready;
// depth_clamp: deko3d's rasterizer state without the depth clamp sends 0x181D to the view volume's clip control, whose bit 0 clips
// depth as 0..w whatever the device's depth mode: with GL's -w..w here, everything in the near half of the depth range was cut away.
// That half is where a game's 2D lies: Kirby's lower screen had no background, its texts lost letters, its sparkles came out as bare
// quads (console, 2026-11-23). With the clamp it sends 0x101A: no such clip, and depth beyond the near and far planes clamped
// instead of clipped.
int depth_clamp = 0;  // (on, it changed nothing of that in Kirby: 2026-11-23, the next run. Off again, a knob)
int lsfg_want = 0;  // (dkgl.txt: lsfg) frame generation, see dk_swap
int flip_winding = 0, flip_present = 0, swap_interval = 0;  // sdmc:/3ds-nx/dkgl.txt can turn the first two round, if a convention here is wrong
u64 n_draws, n_skipped, n_submits, n_waits, n_barriers;       // for the log (dkgl_stats)
u64 n_noimg, n_storage_failed;  // draws with a texture bound that has no image; images that couldn't be made
u64 n_alpha_dst;                                              // blend states whose alpha destination factor deko3d doesn't take

u32 align_up(u32 v, u32 a) { return (v + a - 1) / a * a; }

// The GPU refused something: the next start runs with the trace on by itself (TRACE_FLAG), and so names the operation.
#define TRACE_FLAG "sdmc:/3ds-nx/dkgl_trace_next"
void trace_next_start() {
    if (FILE *f = fopen(TRACE_FLAG, "w")) fclose(f);
}

u64 fault_addr;  // (a diagnosis) the address the GPU faulted at, from deko3d's report
struct KnownBlock {
    DkMemBlock b;
    u32 size;
    const char *what;
    bool code;
};
std::vector<KnownBlock> known_blocks;  // every block made, for fault_scan
void dk_error(void *, const char *context, DkResult result, const char *message) {
    if (const char *a = message ? strstr(message, "Address: ") : nullptr) fault_addr = strtoull(a + 9, nullptr, 16);
    static u32 said;
    if (!said) trace_next_start();
    if (said++ < 60) LOG("[dk] error %d in %s: %s\n", (int)result, context ? context : "?", message ? message : "");
}

// (what: for the log, so an address the GPU faults at can be placed)
DkMemBlock make_block(u32 size, u32 flags, const char *what = "?") {
    DkMemBlockMaker m;
    dkMemBlockMakerDefaults(&m, dev, align_up(size, DK_MEMBLOCK_ALIGNMENT));
    m.flags = flags;
    DkMemBlock b = dkMemBlockCreate(&m);
    if (!b) LOG("[dk] no memory block of %u KB (flags %x) for %s\n", size >> 10, flags, what);
    else
        LOG("[dk] memory: %s, %u KB at GPU %010llx to %010llx\n", what, size >> 10, (unsigned long long)dkMemBlockGetGpuAddr(b),
            (unsigned long long)(dkMemBlockGetGpuAddr(b) + align_up(size, DK_MEMBLOCK_ALIGNMENT)));
    if (b && !(flags & DkMemBlockFlags_Image)) known_blocks.push_back({b, (u32)align_up(size, DK_MEMBLOCK_ALIGNMENT), what, (flags & DkMemBlockFlags_Code) != 0});
    return b;
}

// (a diagnosis) where the fault's address is in memory the CPU can read: as the two halves of an address, high first (a command's),
// low first (a pointer), or an address >> 8 (the form deko3d's shader binds use). Only the first 40 places.
void fault_scan() {
    if (!fault_addr) return;
    const u32 hi = (u32)(fault_addr >> 32), page = (u32)fault_addr & ~0xfffu, sh = (u32)(fault_addr >> 8) & ~0xfu;
    u32 found = 0;
    for (const KnownBlock &k : known_blocks) {
        const volatile u32 *w = (const volatile u32 *)dkMemBlockGetCpuAddr(k.b);
        if (!w) continue;
        u32 here = 0;
        for (u32 i = 0; i + 1 < k.size / 4; i++) {
            const u32 a = w[i];
            if ((a & ~0xfu) == sh || (a == hi && (w[i + 1] & ~0xfffu) == page) || ((a & ~0xfffu) == page && w[i + 1] == hi)) {
                here++;
                if (found++ < 40) {
                    LOG("[dk] fault scan: %s, word %u of %u (GPU %010llx): %08x %08x %08x [%08x] %08x %08x %08x\n", k.what, i, k.size / 4,
                        (unsigned long long)dkMemBlockGetGpuAddr(k.b) + i * 4, i > 2 ? w[i - 3] : 0, i > 1 ? w[i - 2] : 0, i ? w[i - 1] : 0, a, w[i + 1], w[i + 2], w[i + 3]);
                }
            }
        }
        LOG("[dk] fault scan: %s (%u KB): %u places\n", k.what, k.size >> 10, here);
    }
    LOG("[dk] fault scan of %010llx done: %u places\n", (unsigned long long)fault_addr, found);
}

// trace = 1 in dkgl.txt: every operation goes to the GPU by itself and is waited for, and the first after which the queue is in its
// error state is described in the log, with the memory it named. Slow (113 of a draw's 132 us: console, 2026-11-23). Left out of
// dkgl.txt (-1) it's off, and on for one start after a start in which the GPU refused something.
int trace = -1;
char trace_text[1024];
bool trace_reported;
u64 trace_ops;
void trace_op(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int ev_from = 0, ev_to = 0;  // (dkgl.txt: ev_from, ev_to) frames whose operations go to the log, one line each
void trace_op(const char *fmt, ...) {
    if ((!trace && !(g_frame >= (u64)ev_from && g_frame < (u64)ev_to)) || trace_reported) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(trace_text, sizeof trace_text, fmt, ap);
    va_end(ap);
}
void trace_check_at(int line);  // below (it submits)
#define trace_check() trace_check_at(__LINE__)
int bsync = 0;  // (dkgl.txt, a test: bits) the GPU's work so far waited for (in its own queue) with what's forgotten: 1 descriptors, 2 code, 4 a list's start, 8 images; 16: descriptor memory zeroed
int bar_at = 0;  // (and where in apply: 0 its start, 1 after the targets, 2 before the shaders, 3 the blocks, 4 the textures, 5 the arrays, 6 the draw itself)
int bar_lo = 0, bar_hi = 1 << 30;  // (and for barrier_all: the draws, by their number since the start)
int barrier_all = 0;  // (dkgl.txt, a test) 1: every cache of the GPU's told to forget before each draw, nothing waited for; 2: and the draws done first
int sync_lo = 0, sync_hi = -1;  // (dkgl.txt, a test) the operations, by this file's line, after which the GPU is waited for

// ---------------------------------------------------------------- command lists
// Six slices of command memory in turn, each with the fence its list signals: a slice is written again once the GPU is done with it.
constexpr u32 CMD_SLICES = 6, CMD_SLICE = 4u << 20;
DkMemBlock cmd_mem;
DkFence slice_fence[CMD_SLICES];
bool slice_used[CMD_SLICES];
u32 slice_now;
std::vector<DkMemBlock> cmd_extra;  // (a list that outgrew its slice: freed once the queue is idle)
u64 submit_serial = 1;              // of the list being written
u32 draws_in_list;

int sync_pool = 0, sync_shader = 0, sync_tex = 0;  // (dkgl.txt, tests) the GPU waited for before a new image pool, a shader's load, a large image
int sk_lo = -1, sk_hi = -1;  // (dkgl.txt, a test) the draws, by their number since the start, left out
u64 n_applied;
int l2 = 0;  // (dkgl.txt, a test: bits) the GPU's L2 cache: 1 forgotten at each list's start, the work before it waited for; 2 the same without waiting; 4 descriptors and 8 shader code in memory it doesn't keep; 16 a gap of 1 KB after each shader's code
u32 ev_count;
#define EV(...) \
    do { \
        if (g_frame >= (u64)ev_from && g_frame < (u64)ev_to && ev_count < 3000) ev_count++, LOG("[ev] " __VA_ARGS__); \
    } while (0)

void cmd_more(void *, DkCmdBuf c, size_t min_size) {
    EV("cmd_more %zu\n", min_size);
    const u32 size = align_up((u32)std::max<size_t>(min_size, 1u << 20), DK_MEMBLOCK_ALIGNMENT);
    DkMemBlock b = make_block(size, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "more command memory");
    cmd_extra.push_back(b);
    dkCmdBufAddMemory(c, b, 0, size);
}

void begin_list() {
    slice_now = (slice_now + 1) % CMD_SLICES;
    if (slice_used[slice_now]) dkFenceWait(&slice_fence[slice_now], -1);
    dkCmdBufClear(cmd);
    dkCmdBufAddMemory(cmd, cmd_mem, slice_now * CMD_SLICE, CMD_SLICE);
    // The GPU's shader cache holds shader code and the uniform buffers' data both (DkInvalidateFlags_Shader): what it kept of memory
    // written again since (a ring's uniforms, after it wrapped; code loaded while the game runs, which the compile thread brings) is
    // forgotten at each list's start. Never done before: the console froze with shaders loaded mid-game (2026-12-01).
    dkCmdBufBarrier(cmd, (bsync & 4) || (l2 & 1) ? DkBarrier_Full : DkBarrier_None,
                    DkInvalidateFlags_Shader | (l2 & 3 ? DkInvalidateFlags_L2Cache | DkInvalidateFlags_Descriptors | DkInvalidateFlags_Image : 0));
    draws_in_list = 0;
}

void release_after_idle();  // below

// the list so far goes to the GPU; wait: until it has done all of it
void submit(bool wait) {
    EV("submit%s: list %llu, slice %u, %u draws\n", wait ? " and wait" : "", (unsigned long long)submit_serial, slice_now, draws_in_list);
    if (g_frame >= (u64)ev_from && g_frame < (u64)ev_to) {  // (a diagnosis) which of the lists before are done
        char st[CMD_SLICES + 1] = {};
        for (u32 i = 0; i < CMD_SLICES; i++)
            st[i] = !slice_used[i] || i == slice_now ? '-' : dkFenceWait(&slice_fence[i], 0) == DkResult_Success ? 'D' : '.';
        EV("fences by slice: %s\n", st);
    }
    dkCmdBufSignalFence(cmd, &slice_fence[slice_now], false);
    slice_used[slice_now] = true;
    dkQueueSubmitCommands(queue, dkCmdBufFinishList(cmd));
    dkQueueFlush(queue);
    submit_serial++;
    n_submits++;
    if (wait) {
        dkQueueWaitIdle(queue);
        n_waits++;
        for (DkMemBlock b : cmd_extra) dkMemBlockDestroy(b);
        cmd_extra.clear();
        release_after_idle();
    }
    begin_list();
}

void trace_check_at(int line) {
    if (!trace && line >= sync_lo && line <= sync_hi) {
        submit(true);
        return;
    }
    if (!trace || trace_reported) return;
    trace_ops++;
    submit(true);
    if (!dkQueueIsInErrorState(queue)) return;
    trace_reported = true;
    LOG("[dk] trace: the GPU's error came with operation %llu: %s\n", (unsigned long long)trace_ops, trace_text);
}

// ---------------------------------------------------------------- memory for images: pools, first fit
struct Pool {
    DkMemBlock block;
    u32 size;
    std::vector<std::pair<u32, u32>> free;  // (offset, size), by offset
};
std::vector<Pool> pools;
struct Alloc {
    int pool = -1;
    u32 off = 0, size = 0;
};
constexpr u32 POOL_SIZE = 32u << 20;

Alloc image_alloc(u32 size, u32 align) {
    size = align_up(size, 0x1000);
    align = std::max<u32>(align, 0x1000);
    for (int pass = 0; pass < 2; pass++) {
        for (size_t p = 0; p < pools.size(); p++) {
            auto &fr = pools[p].free;
            for (size_t i = 0; i < fr.size(); i++) {
                const u32 start = align_up(fr[i].first, align), end = fr[i].first + fr[i].second;
                if (start + size > end) continue;
                const u32 head = start - fr[i].first, tail = end - (start + size), first = fr[i].first;
                fr.erase(fr.begin() + i);
                if (tail) fr.insert(fr.begin() + i, {start + size, tail});
                if (head) fr.insert(fr.begin() + i, {first, head});
                return {(int)p, start, size};
            }
        }
        if (sync_pool && !pools.empty()) submit(true);
        Pool np;
        np.size = std::max(POOL_SIZE, align_up(size, 0x1000));
        np.block = make_block(np.size, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, "an image pool");
        if (!np.block) break;
        np.free.push_back({0, np.size});
        pools.push_back(std::move(np));
    }
    LOG("[dk] no image memory for %u KB\n", size >> 10);
    return {};
}

void image_free(const Alloc &a) {
    if (a.pool < 0) return;
    auto &fr = pools[a.pool].free;
    auto it = std::lower_bound(fr.begin(), fr.end(), std::make_pair(a.off, 0u));
    it = fr.insert(it, {a.off, a.size});
    if (it + 1 != fr.end() && it->first + it->second == (it + 1)->first) {
        it->second += (it + 1)->second;
        fr.erase(it + 1);
    }
    if (it != fr.begin() && (it - 1)->first + (it - 1)->second == it->first) {
        (it - 1)->second += it->second;
        fr.erase(it);
    }
}

// ---------------------------------------------------------------- rings of CPU-written memory the GPU reads
// What's written is read when the GPU gets to the command that names it, so a ring is only written again from its start after the GPU
// has run everything (submit(true)). stage: texture uploads; scratch: glBufferData's buffers, constant attributes, this file's blocks.
void ring_wrapped();  // below: what still points into a ring's old contents is made again
struct Ring {
    DkMemBlock block = nullptr;
    u8 *cpu = nullptr;
    DkGpuAddr gpu = 0;
    u32 size = 0, at = 0;
    void init(u32 bytes, const char *what) {
        block = make_block(bytes, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached, what);
        cpu = (u8 *)dkMemBlockGetCpuAddr(block);
        gpu = dkMemBlockGetGpuAddr(block);
        size = bytes;
    }
    u32 take(u32 bytes, u32 align) {
        u32 a = align_up(at, align);
        if (a + bytes > size) {
            EV("a ring of %u MB wraps (at %u, %u bytes wanted)\n", size >> 20, at, bytes);
            submit(true);
            a = 0;
            ring_wrapped();
        }
        at = a + bytes;
        return a;
    }
};
Ring stage, scratch;
DkMemBlock readback_mem;
constexpr u32 READBACK_SIZE = 8u << 20;

// ---------------------------------------------------------------- descriptors
constexpr u32 MAX_IMAGE_DESC = 8192, MAX_SAMPLER_DESC = 2048;
DkMemBlock desc_mem;
DkImageDescriptor *image_desc;
DkSamplerDescriptor *sampler_desc;
DkGpuAddr image_desc_gpu, sampler_desc_gpu;
std::vector<int> free_image_desc;
int next_image_desc = 1, next_sampler_desc = 1;  // (0 of each: the stand-in texture and sampler)
bool desc_written;                               // new ones since the last barrier
bool code_loaded;  // shader code written since the last barrier (apply invalidates the GPU's shader cache before the next draw)

int take_image_desc() {
    if (!free_image_desc.empty()) {
        const int d = free_image_desc.back();
        free_image_desc.pop_back();
        return d;
    }
    if (next_image_desc >= (int)MAX_IMAGE_DESC) {
        LOG("[dk] out of image descriptors\n");
        return 0;
    }
    return next_image_desc++;
}

// ---------------------------------------------------------------- what's freed once the GPU is done with it
struct Dead {
    u64 serial;  // of the last list that could have used it
    Alloc mem;
    int desc[2];
};
std::vector<Dead> dead;
struct FrameFence {
    DkFence fence;
    u64 serial = 0;
    bool active = false;
};
constexpr u32 FRAME_FENCES = 8;
FrameFence frame_fence[FRAME_FENCES];
u32 frame_fence_now;

void release_up_to(u64 serial) {
    size_t keep = 0;
    for (size_t i = 0; i < dead.size(); i++) {
        if (dead[i].serial > serial) {
            dead[keep++] = dead[i];
            continue;
        }
        image_free(dead[i].mem);
        for (int d : dead[i].desc)
            if (d > 0) free_image_desc.push_back(d);
    }
    dead.resize(keep);
}
void release_after_idle() {
    release_up_to(submit_serial - 1);
    for (auto &f : frame_fence) f.active = false;
}

// ---------------------------------------------------------------- GL's objects
struct Tex {
    bool alive = false, has_img = false, ds = false, sampler_dirty = true;
    u32 w = 0, h = 0, levels = 1;
    DkImage img;
    Alloc mem;
    int desc = 0, desc_stencil = 0, sampler = 0;
    GLenum min_filter = GL_NEAREST_MIPMAP_LINEAR, mag_filter = GL_LINEAR;
    bool stencil_mode = false;  // GL_DEPTH_STENCIL_TEXTURE_MODE is GL_STENCIL_INDEX
};
struct Sampler {
    bool alive = false, dirty = true;
    int slot = 0;
    GLenum min_filter = GL_NEAREST_MIPMAP_LINEAR, mag_filter = GL_LINEAR, wrap_s = GL_REPEAT, wrap_t = GL_REPEAT;
    float min_lod = -1000, max_lod = 1000, bias = 0;
};
struct Buffer {
    bool alive = false, own_block = false;
    DkMemBlock block = nullptr;
    u8 *cpu = nullptr;
    DkGpuAddr gpu = 0;
    u32 size = 0;
};
struct Fbo {
    bool alive = false;
    GLuint color = 0, depth = 0;
};
struct Attr {
    bool enabled = false;
    GLuint buf = 0;
    u32 comps = 4, stride = 0;
    GLenum type = GL_FLOAT;
    uintptr_t ptr = 0;
};
struct Vao {
    bool alive = false;
    Attr a[16];
    GLuint ibo = 0;
};
struct ShaderEnt {  // a compiled shader, by the hash of its text
    u64 hash = 0;
    DkShader sh;
    void *control = nullptr;
    bool ok = false;
};
struct ShaderObj {
    bool alive = false;
    GLenum type = 0;
    std::string src;
    const ShaderEnt *ent = nullptr;
};
struct Program {
    bool alive = false, linked = false;
    const ShaderEnt *st[2] = {};  // vertex, fragment
    std::vector<GLuint> attached;
    std::string log;
};
struct Pipeline {
    bool alive = false;
    GLuint prog[2] = {};
};

template <typename T>
struct Table {
    std::deque<T> v{1};  // (name 0 is no object; a deque: a new one doesn't move the others, which are pointed at)
    GLuint make() {
        for (size_t i = 1; i < v.size(); i++)
            if (!v[i].alive) {
                v[i] = T();
                v[i].alive = true;
                return (GLuint)i;
            }
        v.emplace_back();
        v.back().alive = true;
        return (GLuint)(v.size() - 1);
    }
    T *get(GLuint id) { return id && id < v.size() && v[id].alive ? &v[id] : nullptr; }
};
Table<Tex> texs;
Table<Sampler> samplers;
Table<Buffer> buffers;
Table<Fbo> fbos;
Table<Vao> vaos;
Table<ShaderObj> shader_objs;
Table<Program> programs;
Table<Pipeline> pipelines;
GLuint window_tex;  // framebuffer 0's colour
constexpr int SWAP_IMAGES = 3;  // (with two, one shown and one queued, the next frame waits for the display whatever the swap interval)
DkImage swap_img[SWAP_IMAGES];
DkMemBlock swap_mem;

// ---------------------------------------------------------------- GL's state, and what of it the GPU doesn't have yet
enum : u32 {
    D_RT = 1 << 0, D_VIEWPORT = 1 << 1, D_SCISSOR = 1 << 2, D_RASTER = 1 << 3, D_COLOR = 1 << 4, D_MASK = 1 << 5, D_BLEND = 1 << 6,
    D_BLENDCONST = 1 << 7, D_DEPTH = 1 << 8, D_STENCIL = 1 << 9, D_SHADERS = 1 << 10, D_UBO = 1 << 11, D_TEX = 1 << 12, D_VERTEX = 1 << 13,
    D_ALL = 0xffffffffu,
};
struct State {
    u32 dirty = D_ALL;
    GLuint draw_fbo = 0, read_fbo = 0, vao = 0, program = 0, pipeline = 0, array_buffer = 0, uniform_buffer = 0, other_buffer = 0;
    u32 unit = 0;
    GLuint tex[16] = {}, samp[16] = {};
    GLint vp[4] = {0, 0, (GLint)WIN_W, (GLint)WIN_H}, sc[4] = {0, 0, (GLint)WIN_W, (GLint)WIN_H};
    bool scissor = false, depth_test = false, stencil_test = false, blend = false, cull = false, logic = false, discard = false;
    bool mask[4] = {true, true, true, true}, depth_mask = true;
    GLenum depth_func = GL_LESS, cull_face = GL_BACK, front = GL_CCW, logic_op = GL_COPY;
    GLenum st_func = GL_ALWAYS, st_fail = GL_KEEP, st_zfail = GL_KEEP, st_zpass = GL_KEEP;
    GLint st_ref = 0;
    GLuint st_mask = 0xff, st_wmask = 0xff;
    GLenum bsrc = GL_ONE, bdst = GL_ZERO, bsrc_a = GL_ONE, bdst_a = GL_ZERO, beq = GL_FUNC_ADD, beq_a = GL_FUNC_ADD;
    float bconst[4] = {}, clear[4] = {};
    struct {
        DkGpuAddr addr = 0;
        u32 size = 0;
    } ubo[4];
    float attr_const[16][4];
    bool const_dirty = true;
    u32 const_off = 0;
} gs;
bool image_written;  // an image changed by other than a draw to the bound targets: the texture cache has to be told (apply)
void ring_wrapped() { gs.const_dirty = true, gs.dirty |= D_VERTEX | D_UBO; }  // (the constant attributes' block is in the scratch ring)

Tex *fbo_color(GLuint fbo) {
    if (!fbo) return texs.get(window_tex);
    Fbo *f = fbos.get(fbo);
    return f ? texs.get(f->color) : nullptr;
}
Tex *fbo_depth(GLuint fbo) {
    Fbo *f = fbos.get(fbo);
    return f ? texs.get(f->depth) : nullptr;
}

// ---------------------------------------------------------------- images
DkImageView view_of(const Tex &t, u32 level = 0, bool stencil = false) {
    DkImageView v;
    dkImageViewDefaults(&v, &t.img);
    if (level) v.mipLevelOffset = (u8)level, v.mipLevelCount = 1;
    if (stencil) v.dsSource = DkDsSource_Stencil;
    return v;
}

void tex_release(Tex &t) {
    if (!t.has_img) return;
    dead.push_back({submit_serial, t.mem, {t.desc, t.desc_stencil}});
    t.has_img = false;
    t.desc = t.desc_stencil = 0;
}

void tex_storage(Tex &t, bool ds, u32 w, u32 h, u32 levels) {
    EV("tex_storage %ux%u levels %u%s (had an image: %d)\n", w, h, levels, ds ? " depth" : "", (int)t.has_img);
    tex_release(t);
    if (!w || !h) return;
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    // (a depth image only meets the 3D engine; a colour one with mip levels is a game's texture, never a target)
    lm.flags = ds ? DkImageFlags_UsageRender : DkImageFlags_Usage2DEngine | (levels == 1 ? DkImageFlags_UsageRender : 0);
    lm.format = ds ? DkImageFormat_Z24S8 : DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = w, lm.dimensions[1] = h;
    lm.mipLevels = levels;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    t.mem = image_alloc((u32)dkImageLayoutGetSize(&layout), dkImageLayoutGetAlignment(&layout));
    if (t.mem.pool < 0) {
        n_storage_failed++;
        return;
    }
    dkImageInitialize(&t.img, &layout, pools[t.mem.pool].block, t.mem.off);
    t.ds = ds, t.w = w, t.h = h, t.levels = levels;
    t.desc = take_image_desc();
    if (ds && t.desc) t.desc_stencil = take_image_desc();
    if (!t.desc || (ds && !t.desc_stencil)) {  // (none left: descriptor 0 is the stand-in's, not this image's to write)
        image_free(t.mem);
        if (t.desc) free_image_desc.push_back(t.desc);
        t.desc = t.desc_stencil = 0;
        n_storage_failed++;
        return;
    }
    t.has_img = true;
    if (sync_tex && (u64)w * h >= 256 * 1024) submit(true);
    DkImageView v = view_of(t);
    dkImageDescriptorInitialize(&image_desc[t.desc], &v, false, false);
    if (ds) {
        v = view_of(t, 0, true);
        dkImageDescriptorInitialize(&image_desc[t.desc_stencil], &v, false, false);
    }
    desc_written = true;
    gs.dirty |= D_TEX | D_RT;
}

// ---------------------------------------------------------------- samplers
DkWrapMode wrap_of(GLenum w) { return w == GL_REPEAT ? DkWrapMode_Repeat : w == GL_MIRRORED_REPEAT ? DkWrapMode_MirroredRepeat : DkWrapMode_ClampToEdge; }

void write_sampler(int slot, GLenum minf, GLenum magf, GLenum ws, GLenum wt, float min_lod, float max_lod, float bias) {
    DkSampler s;
    dkSamplerDefaults(&s);
    s.minFilter = minf == GL_LINEAR || minf == GL_LINEAR_MIPMAP_NEAREST || minf == GL_LINEAR_MIPMAP_LINEAR ? DkFilter_Linear : DkFilter_Nearest;
    s.magFilter = magf == GL_LINEAR ? DkFilter_Linear : DkFilter_Nearest;
    s.mipFilter = minf == GL_NEAREST || minf == GL_LINEAR ? DkMipFilter_None
                  : minf == GL_NEAREST_MIPMAP_LINEAR || minf == GL_LINEAR_MIPMAP_LINEAR ? DkMipFilter_Linear : DkMipFilter_Nearest;
    s.wrapMode[0] = wrap_of(ws), s.wrapMode[1] = wrap_of(wt), s.wrapMode[2] = DkWrapMode_ClampToEdge;
    s.lodClampMin = std::max(0.0f, min_lod), s.lodClampMax = std::max(0.0f, max_lod);
    s.lodBias = bias;
    dkSamplerDescriptorInitialize(&sampler_desc[slot], &s);
    desc_written = true;
}

// A descriptor the GPU may still read isn't written again, so there is one for each set of values, written once and shared by every
// sampler object and texture that says the same (a few dozen in all); one that changes just names another.
int sampler_for(GLenum minf, GLenum magf, GLenum ws, GLenum wt, float min_lod, float max_lod, float bias) {
    struct Key {
        GLenum minf, magf, ws, wt;
        float min_lod, max_lod, bias;
    };
    static std::vector<std::pair<Key, int>> known;
    const Key k{minf, magf, ws, wt, min_lod, max_lod, bias};
    for (auto &e : known)
        if (!memcmp(&e.first, &k, sizeof k)) return e.second;
    if (next_sampler_desc >= (int)MAX_SAMPLER_DESC) {
        static bool said;
        if (!said) LOG("[dk] out of sampler descriptors: the plain one stands in\n"), said = true;
        return 0;
    }
    const int slot = next_sampler_desc++;
    write_sampler(slot, minf, magf, ws, wt, min_lod, max_lod, bias);
    known.push_back({k, slot});
    return slot;
}
int sampler_slot(Sampler &s) {
    if (s.dirty) {
        s.slot = sampler_for(s.min_filter, s.mag_filter, s.wrap_s, s.wrap_t, s.min_lod, s.max_lod, s.bias);
        s.dirty = false;
    }
    return s.slot;
}
int tex_sampler_slot(Tex &t) {
    if (t.sampler_dirty) {
        t.sampler = sampler_for(t.min_filter, t.mag_filter, GL_REPEAT, GL_REPEAT, 0, (float)(t.levels - 1), 0);
        t.sampler_dirty = false;
    }
    return t.sampler;
}

// ---------------------------------------------------------------- shaders: compiled on the PC, found by their text
}  // namespace
extern "C" {
int dkgl_unroll_loops = 1;  // (dkgl.txt: unroll_loops) gl_backend.cpp writes a vertex program's loops out, for the GPU to shade it
int dkgl_test = 0;  // (dkgl.txt: test) gl_backend.cpp's tests of the GPU's vertex shaders, in turn
int dkgl_cpu_floats = 0;  // (dkgl.txt: cpu_floats) 1: draws with an array of floats shaded by the CPU, as before the base-vertex workaround
int dkgl_single_blend = 1;  // blended draws go once: third_party/deko3d sends the alpha's own destination factor (SwitchWakerHD patch 1). 0: in two passes, as for devkitPro's libdeko3d.a (draw_blended)
void dkgl_wait(void);  // (a test) the list so far to the GPU, and until it has done it
unsigned long long dkgl_last_hash;  // the name (its text's hash) of the shader last looked for: gl_backend.cpp keeps it by its own key
char dkgl_game_pack[96];  // (gl_backend.cpp's prepare_cache) the game's folder on the card, sdmc:/3ds-nx/cache/<title id>: its shaders.bin
}
namespace {
u64 fnv64(const char *s, size_t n) {
    u64 h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ (u8)s[i]) * 0x100000001b3ull;
    return h;
}
std::unordered_map<u64, std::unique_ptr<ShaderEnt>> shader_ents;
struct CodeBlock {
    DkMemBlock block;
    u32 at;
};
std::vector<CodeBlock> code_blocks;
constexpr u32 CODE_BLOCK = 8u << 20;
u32 shaders_loaded, shaders_missing;

// Every compiled shader in one file, sdmc:/3ds-nx/dksh/pack.bin, each added the first time it's loaded from its own file, with its
// place in pack.idx: opening one of 900 files in a folder took the card 10 to 30 ms each (29 s for Kirby's 1080 at start, 2026-11-23),
// reading from a file that's open doesn't.
struct PackEntry {
    u64 hash;
    u32 vertex, size;
    u64 off;
};
struct PackAt {
    u64 off;
    u32 size;
    bool vertex;
};
std::unordered_map<u64, PackAt> pack_index;
FILE *pack_r, *pack_w, *pack_idx_w;
bool pack_read;
// The card's loose <v|f>_<hash>.dksh files (the PC's, from before the pack), listed once at start. find_shader opened the file of
// every shader it didn't have, on the GPU thread, to learn that it wasn't there: the card answered after the game's own reads,
// 180 to 250 ms a shader, while Kirby met new ones as an area loaded (console, 2026-12-08: 20 compiled here in 30 ms each, 4 s
// of the GPU thread waiting for the card).
std::unordered_set<u64> loose_dksh;
void loose_list() {
    DIR *d = opendir(k_shader_dir);
    if (!d) return;
    while (dirent *e = readdir(d)) {
        const char *n = e->d_name;
        if (strlen(n) != 23 || (n[0] != 'v' && n[0] != 'f') || n[1] != '_' || strcmp(n + 18, ".dksh")) continue;
        char hex[17];
        memcpy(hex, n + 2, 16);
        hex[16] = 0;
        char *end;
        const u64 h = strtoull(hex, &end, 16);
        if (*end) continue;
        loose_dksh.insert(h ^ (n[0] == 'v' ? 0x7600000000000000ull : 0));
    }
    closedir(d);
}
void pack_preload(u64 pack_size);  // below
void game_pack_load();  // below
void pack_open() {
    if (pack_read) return;
    pack_read = true;
    char path[96];
    snprintf(path, sizeof path, "%s/pack.bin", k_shader_dir);
    // one handle for reading and for adding: a second open of the file for writing, while this one read it, failed every time (the
    // pack never grew past its first session's 902 shaders), and was tried again for every shader after
    pack_r = fopen(path, "r+b");
    if (!pack_r) pack_r = fopen(path, "w+b");
    u64 pack_size = 0;
    if (pack_r) {
        fseek(pack_r, 0, SEEK_END);
        pack_size = (u64)ftell(pack_r);
    }
    snprintf(path, sizeof path, "%s/pack.idx", k_shader_dir);
    if (FILE *f = pack_r ? fopen(path, "rb") : nullptr) {
        PackEntry e;
        while (fread(&e, 1, sizeof e, f) == sizeof e)
            if (e.size && e.off + e.size <= pack_size) pack_index[e.hash ^ (e.vertex ? 0x7600000000000000ull : 0)] = {e.off, e.size, e.vertex != 0};
        fclose(f);
    }
    LOG("[dk] shader pack: %zu shaders in %s/pack.bin (%llu KB)\n", pack_index.size(), k_shader_dir, (unsigned long long)(pack_size >> 10));
    loose_list();
    if (!loose_dksh.empty()) LOG("[dk] %zu loose shader files in %s\n", loose_dksh.size(), k_shader_dir);
    pack_preload(pack_size);
    game_pack_load();
}
// (a test: l2 bit 32) the room for the GPU's stack of branches (its header's crs size, which uam leaves 0 for graphics: "TODO: Proper
// logic") in a program's header, 1 KB a warp
void set_crs(u8 *code, const void *control) {
    if (!(l2 & 32)) return;
    const u32 *c = (const u32 *)control;
    const u32 entry = ((const u32 *)((const u8 *)control + c[4]))[1];
    u32 w;
    memcpy(&w, code + entry + 12, 4);
    w = (w & 0xff000000u) | 0x400u;
    memcpy(code + entry + 12, &w, 4);
}
// A shader from its bytes (a .dksh: the control section, then the code), into the code memory
bool shader_from_bytes(ShaderEnt &se, const u8 *d, u32 size, bool vertex) {
    struct {
        u32 magic, header_size, control_size, code_size, programs_off, num_programs;
    } hd;
    if (size < sizeof hd) return false;
    memcpy(&hd, d, sizeof hd);
    if (hd.magic != 0x48534b44u || hd.control_size < sizeof hd || !hd.code_size || hd.control_size > (1u << 20) ||
        (u64)hd.control_size + hd.code_size > size || hd.code_size >= CODE_BLOCK - DK_SHADER_CODE_UNUSABLE_SIZE)
        return false;
    se.control = malloc(hd.control_size);
    if (!se.control) return false;
    memcpy(se.control, d, hd.control_size);
    const u32 need = align_up(hd.code_size, DK_SHADER_CODE_ALIGNMENT) + (l2 & 16 ? DK_SHADER_CODE_UNUSABLE_SIZE : 0);
    if (code_blocks.empty() || code_blocks.back().at + need + DK_SHADER_CODE_UNUSABLE_SIZE > CODE_BLOCK)
        code_blocks.push_back({make_block(CODE_BLOCK, DkMemBlockFlags_CpuUncached | (l2 & 8 ? DkMemBlockFlags_GpuUncached : DkMemBlockFlags_GpuCached) | DkMemBlockFlags_Code, "shader code"), 0});
    CodeBlock &cb = code_blocks.back();
    if (!cb.block) return false;
    memcpy((u8 *)dkMemBlockGetCpuAddr(cb.block) + cb.at, d + hd.control_size, hd.code_size);
    set_crs((u8 *)dkMemBlockGetCpuAddr(cb.block) + cb.at, se.control);
    DkShaderMaker sm;
    dkShaderMakerDefaults(&sm, cb.block, cb.at);
    sm.control = se.control;
    sm.programId = 0;
    dkShaderInitialize(&se.sh, &sm);
    cb.at += need;
    return dkShaderIsValid(&se.sh) && dkShaderGetStage(&se.sh) == (vertex ? DkStage_Vertex : DkStage_Fragment);
}

// Every shader in the pack, made at start, before the game runs: the pack read whole, in one read. Loaded one by one as the game first
// asked for them, each a seek and a read of the card (and those not packed yet, an open each: 10 to 30 ms), Kirby's first minutes
// with a card of 9000 stuttered all through (console, 2026-11-27).
void pack_preload(u64 pack_size) {
    if (!pack_r || pack_index.empty() || !pack_size) return;
    // (said, not passed over: its shaders are then read one by one as the game asks for them, each a stutter)
    if (pack_size > (256ull << 20)) {
        LOG("[dk] shader pack: %llu MB is more than is read at start (256 MB): its shaders are read as the game asks for them\n",
            (unsigned long long)(pack_size >> 20));
        return;
    }
    const u64 t0 = armTicksToNs(armGetSystemTick());
    u8 *all = (u8 *)malloc((size_t)pack_size);
    if (!all) {
        LOG("[dk] shader pack: no memory for its %llu MB at start: its shaders are read as the game asks for them\n",
            (unsigned long long)(pack_size >> 20));
        return;
    }
    fseek(pack_r, 0, SEEK_SET);
    const size_t got = fread(all, 1, (size_t)pack_size, pack_r);
    const u64 t1 = armTicksToNs(armGetSystemTick());
    u32 made = 0, bad = 0;
    if (got == pack_size)
        for (const auto &[key, at] : pack_index) {
            if (shader_ents.count(key)) continue;
            auto se = std::make_unique<ShaderEnt>();
            const bool vertex = at.vertex;
            se->hash = key ^ (vertex ? 0x7600000000000000ull : 0);
            if (at.off + at.size <= pack_size && shader_from_bytes(*se, all + at.off, at.size, vertex)) {
                se->ok = true;
                made++;
                shader_ents[key] = std::move(se);
            } else {
                bad++;
            }
        }
    free(all);
    shaders_loaded += made;
    LOG("[dk] shader pack: %u shaders made at start (%u not), %llu KB read in %llu ms, made in %llu ms\n", made, bad,
        (unsigned long long)(pack_size >> 10), (unsigned long long)((t1 - t0) / 1000000),
        (unsigned long long)((armTicksToNs(armGetSystemTick()) - t1) / 1000000));
}

// The game's own pack, sdmc:/3ds-nx/cache/<title id>/shaders.bin and shaders.idx (as pack.bin's), made on the PC (tools/switch/
// dk_shaders.py prepare: every shader the game's files show) and only read here: pasted onto a card, it leaves pack.bin alone, where the
// console's own compiles are (they have no other copy), and every other game's. Made at start with pack.bin's, those already made skipped.
void game_pack_load() {
    if (!::dkgl_game_pack[0]) return;
    char path[128];
    snprintf(path, sizeof path, "%s/shaders.idx", ::dkgl_game_pack);
    std::vector<PackEntry> ents;
    if (FILE *x = fopen(path, "rb")) {
        PackEntry e;
        while (fread(&e, 1, sizeof e, x) == sizeof e) ents.push_back(e);
        fclose(x);
    }
    if (ents.empty()) return;
    snprintf(path, sizeof path, "%s/shaders.bin", ::dkgl_game_pack);
    FILE *b = fopen(path, "rb");
    if (!b) return;
    fseek(b, 0, SEEK_END);
    const u64 size = (u64)ftell(b);
    u8 *all = size && size <= (256ull << 20) ? (u8 *)malloc((size_t)size) : nullptr;
    const u64 t0 = armTicksToNs(armGetSystemTick());
    size_t got = 0;
    if (all) {
        fseek(b, 0, SEEK_SET);
        got = fread(all, 1, (size_t)size, b);
    }
    fclose(b);
    u32 made = 0, bad = 0, had = 0;
    if (all && got == size)
        for (const PackEntry &e : ents) {
            const bool vertex = e.vertex != 0;
            const u64 key = e.hash ^ (vertex ? 0x7600000000000000ull : 0);
            if (shader_ents.count(key)) {
                had++;
                continue;
            }
            auto se = std::make_unique<ShaderEnt>();
            se->hash = e.hash;
            if (e.size && e.off + e.size <= size && shader_from_bytes(*se, all + e.off, e.size, vertex)) {
                se->ok = true;
                made++;
                shader_ents[key] = std::move(se);
            } else {
                bad++;
            }
        }
    free(all);
    shaders_loaded += made;
    LOG("[dk] game's shader pack: %u made at start, %u already in pack.bin, %u not (%llu KB, %llu ms)\n", made, had, bad,
        (unsigned long long)(size >> 10), (unsigned long long)((armTicksToNs(armGetSystemTick()) - t0) / 1000000));
}

// a shader loaded from its own file, or compiled here, goes into the pack, for the next start. Written by a thread of its own at the
// lowest priority: done on the GPU thread, each one's write and the two flushes to the card were up to a quarter of a second, the game's
// frames waiting (Kirby with every shader_wait method, Switch 1, 2026-12-08: "the GPU thread making or waiting for shaders 797 ms",
// 223 ms the longest, while the shaders themselves were compiled on another thread). pack_r is that thread's while it runs: a read of
// it elsewhere takes pack_mu (only when the pack was too big to read whole at start).
std::mutex pack_mu, pw_mu;
std::condition_variable pw_cv;
struct PackWrite {
    u64 hash;
    bool vertex;
    std::string bytes;  // (the control section, then the code)
};
std::deque<PackWrite> pw_q;
bool pw_started;
void pack_write_now(const PackWrite &w) {
    std::lock_guard<std::mutex> lk(pack_mu);
    static bool tried;
    if (!tried) {
        tried = true;
        char path[96];
        pack_w = pack_r;
        snprintf(path, sizeof path, "%s/pack.idx", k_shader_dir);
        pack_idx_w = fopen(path, "ab");
    }
    if (!pack_w || !pack_idx_w) return;
    fseek(pack_w, 0, SEEK_END);
    PackEntry e{w.hash, w.vertex ? 1u : 0u, (u32)w.bytes.size(), (u64)ftell(pack_w)};
    if (fwrite(w.bytes.data(), 1, w.bytes.size(), pack_w) != w.bytes.size()) return;
    fflush(pack_w);
    fwrite(&e, 1, sizeof e, pack_idx_w);
    fflush(pack_idx_w);
}
// the lowest priority at or above 'want' that this process may give its threads: a game's own NPDM (applet type 0) can stop at
// 0x3b, and then a thread asked for at 0x3f isn't made at all (Kirby, Switch 1, 2026-12-08: no compile thread, the count grew)
int low_prio(int want) {
    u64 mask = 0;
    if (R_FAILED(svcGetInfo(&mask, InfoType_PriorityMask, CUR_PROCESS_HANDLE, 0)) || !mask) return 0x3b;
    for (int p = want; p >= 0x2c; --p)
        if (mask >> p & 1) return p;
    return 0x3b;
}

void *pack_writer(void *) {
    svcSetThreadPriority(CUR_THREAD_HANDLE, low_prio(0x3f));
    for (;;) {
        PackWrite w;
        {
            std::unique_lock<std::mutex> lk(pw_mu);
            pw_cv.wait(lk, [] { return !pw_q.empty(); });
            w = std::move(pw_q.front());
            pw_q.pop_front();
        }
        pack_write_now(w);
    }
    return nullptr;
}
void pack_add(u64 hash, bool vertex, const void *control, u32 control_size, const void *code, u32 code_size) {
    PackWrite w{hash, vertex, std::string((const char *)control, control_size)};
    w.bytes.append((const char *)code, code_size);
    std::lock_guard<std::mutex> lk(pw_mu);
    if (!pw_started) {
        pw_started = true;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 64 << 10);
        pthread_t t;
        if (pthread_create(&t, &attr, pack_writer, nullptr) == 0) pthread_detach(t);
        else pw_started = false;
        pthread_attr_destroy(&attr);
    }
    if (!pw_started) {  // (no thread: here, as before)
        pack_write_now(w);
        return;
    }
    pw_q.push_back(std::move(w));
    pw_cv.notify_one();
}

}  // namespace
// the build's own shaders, compiled, in the NRO (build_switch.py writes them from port/switch/dksh): found by their text's hash
extern "C" {
struct DkglFixedShader {
    unsigned long long hash;
    int vertex;
    const unsigned char *data;
    unsigned size;
};
extern const DkglFixedShader dkgl_fixed_shaders[];
extern const unsigned dkgl_fixed_count;
}
namespace {
const DkglFixedShader *embedded_shader(u64 h, bool vertex) {
    for (unsigned i = 0; i < dkgl_fixed_count; i++)
        if (dkgl_fixed_shaders[i].hash == h && (dkgl_fixed_shaders[i].vertex != 0) == vertex) return &dkgl_fixed_shaders[i];
    return nullptr;
}

// ---------------------------------------------------------------- shaders compiled on the console
// uam (third_party/uam: devkitPro's deko3d shader compiler, built in) on a thread of its own: a shader the card doesn't have is
// compiled while the game goes on, its draws meanwhile with the uber shader (a fragment state) or on the CPU (a vertex program), and
// it's on the card for every start after (its own file, then the pack). Without it every shader a game meets had to be compiled on a
// PC first: a card that had none ran Kirby at 5 fps, nearly every draw a stand-in (console, 2026-11-27).
extern "C" int uam_compile_file(int vertex, const char *glsl, const char *dksh_path);
extern "C" int uam_compile_mem(int vertex, const char *glsl, void **data, unsigned *size);  // (the .dksh's bytes, malloc'd)
extern "C" const char *uam_id(void);  // (uam_lib.cpp) what this compiler is

// The card's folder of shaders, made by this compiler: one another compiler filled (its uam_id.txt says another, or there is none) is
// moved aside whole to sdmc:/3ds-nx/dksh-old-<n>, so neither its pack.bin nor a loose .dksh is read again. The uam before 2026-12-06
// dual-issued, and some vertex programs it compiled lost a vertex's x, y or w on the GPU (a game's floor in blue stripes); the PC's
// dk_shaders.py (card_folder) does the same to a card it writes to. Nothing is deleted.
void own_compiler_folder() {
    char mark[96], was[160] = "";
    snprintf(mark, sizeof mark, "%s/uam_id.txt", k_shader_dir);
    if (FILE *f = fopen(mark, "r")) {
        if (!fgets(was, sizeof was, f)) was[0] = 0;
        fclose(f);
    }
    was[strcspn(was, "\r\n")] = 0;
    const char *id = uam_id();
    if (!strcmp(was, id)) return;
    bool any = false;
    if (DIR *d = opendir(k_shader_dir)) {
        while (dirent *e = readdir(d)) {
            const size_t n = strlen(e->d_name);
            if ((n > 5 && !strcmp(e->d_name + n - 5, ".dksh")) || (n > 4 && !strcmp(e->d_name + n - 4, ".bin"))) {
                any = true;
                break;
            }
        }
        closedir(d);
    }
    if (any) {
        char old[96];
        struct stat st;
        for (int n = 1; n < 1000; n++) {
            snprintf(old, sizeof old, "%s-old-%d", k_shader_dir, n);
            if (stat(old, &st) != 0) break;
        }
        if (rename(k_shader_dir, old) == 0) {
            LOG("[dk] %s was compiled by another uam (%s): moved to %s\n", k_shader_dir, was[0] ? was : "devkitPro's", old);
            mkdir(k_shader_dir, 0777);
        } else {
            LOG("[dk] %s was compiled by another uam (%s) and could not be moved aside: its shaders are used\n", k_shader_dir,
                was[0] ? was : "devkitPro's");
            return;
        }
    }
    if (FILE *f = fopen(mark, "w")) {
        fprintf(f, "%s\n", id);
        fclose(f);
    }
}
}  // namespace
extern "C" {
int dkgl_compile_here = 1;           // (dkgl.txt: compile) 0: shaders only from the PC
int dkgl_compile_inline = 0;         // set by gl_backend.cpp while its loading bar makes the last sessions' shaders: compiled there and then
unsigned dkgl_compiled_gen;           // grows when a shader the console compiled is ready: gl_backend.cpp tries what failed again
}
namespace {
struct CompileJob {
    u64 key, hash;
    bool vertex;
    std::string text;
};
std::mutex cj_mutex;
std::condition_variable cj_cv;
std::deque<CompileJob> cj_queue;
std::unordered_set<u64> cj_queued, cj_done, cj_failed;
Thread cj_thread;
bool cj_started;
std::atomic<u32> cj_compiled{0}, cj_bad{0};
std::atomic<u64> cj_ns{0};
// compiled, not loaded yet (under cj_mutex): find_shader takes the bytes into the pack, no file of their own. Each shader was a .glsl
// and a .dksh of its own in one folder, and the card took longer for each as the folder grew: Kirby's 2504 behind the bar in about
// 4 minutes, slower towards the end (console, 2026-12-03)
std::unordered_map<u64, std::string> cj_bytes;

// The compiler built for the console checked before anything it makes reaches the GPU: shaders the PC compiled (the build's own, in
// the NRO) compiled again here and compared byte for byte. A compiler that differs from the PC's is never used: the first try, without
// this, left the console with a black screen that HOME couldn't leave, and its network down, at the first shader it compiled (Kirby,
// console, 2026-12-01).
bool compiler_self_test() {
    static const struct {
        bool vertex;
        const char *text;
    } k_tests[] = {{true, shader_text::present_vs}, {false, shader_text::present_fs_gpu}, {false, shader_text::overlay_fs}};
    char path[96];
    snprintf(path, sizeof path, "%s/selftest.dksh", k_shader_dir);
    for (const auto &t : k_tests) {
        std::string text = t.text;
        if (text.compare(0, 12, "#version 430") == 0) text[10] = '5';
        const u64 h = fnv64(text.data(), text.size());
        const DkglFixedShader *ref = embedded_shader(h, t.vertex);
        if (!ref) {
            LOG("[dk] compiler check: no shader of the PC's to compare with (%c_%016llx): not compiling here\n", t.vertex ? 'v' : 'f',
                (unsigned long long)h);
            return false;
        }
        // Up to three tries. One start in about fourteen had the first shader differ from the PC's at the same size, the same build
        // passing before and after: that session compiled nothing, and every new state stayed on the general shader, a results screen at
        // 6 fps with its panels in stripes (console, 2026-12-05). What differed wasn't known, so it is logged now.
        bool same = false;
        for (int attempt = 0; attempt < 3 && !same; attempt++) {
            const u64 t0 = armTicksToNs(armGetSystemTick());
            void *mem = nullptr;
            unsigned msize = 0;
            const bool made = uam_compile_mem(t.vertex, text.c_str(), &mem, &msize) != 0;
            std::string got;
            if (made) got.assign((const char *)mem, msize);
            free(mem);
            same = got.size() == ref->size && !memcmp(got.data(), ref->data, ref->size);
            LOG("[dk] compiler check: %c_%016llx compiled here in %llu ms, %zu bytes, %s the PC's (%u bytes)\n", t.vertex ? 'v' : 'f',
                (unsigned long long)h, (unsigned long long)((armTicksToNs(armGetSystemTick()) - t0) / 1000000), got.size(),
                same ? "the same as" : "DIFFERENT from", ref->size);
            if (!same && got.size() == ref->size) {
                size_t first = 0, last = 0, count = 0;
                for (size_t i = 0; i < got.size(); i++)
                    if ((u8)got[i] != ref->data[i]) {
                        if (!count) first = i;
                        last = i, count++;
                    }
                LOG("[dk] compiler check: %zu bytes differ, from %zu to %zu (try %d of 3); at the first, here %02x and the PC's %02x\n", count, first,
                    last, attempt + 1, (u8)got[first], ref->data[first]);
            }
        }
        if (!same) return false;
    }
    return true;
}

// uam, checked once (compiler_self_test), from the compile thread or the GPU thread (the loading bar), one at a time
std::mutex uam_mu;
// A check that fails is made again with a later shader, up to k_uam_checks times, before the compiler is given up for the session: the
// difference comes and goes (one byte of a register field, the first shader different at one try and the same at the next, the third
// different three times running), and the one session it failed in compiled nothing: 14 vertex programs left to the CPU and every new
// state on the general shader, 7 game frames a second (console, 2026-12-05). The PC's uam made each the same 150 times of 150.
std::atomic<int> uam_state{-1};  // -1: not checked yet (or a check failed: tried again), 0: it differs from the PC's (never used), 1: in use
int uam_check_fails;
constexpr int k_uam_checks = 6;
bool uam_compile(bool vertex, const std::string &text, std::string &out) {
    std::lock_guard<std::mutex> lk(uam_mu);
    if (uam_state < 0) {
        if (compiler_self_test()) {
            uam_state = 1;
            LOG("[dk] the console's compiler makes what the PC's makes: shaders the card doesn't have are compiled here\n");
        } else if (++uam_check_fails >= k_uam_checks) {
            uam_state = 0;
            ::dkgl_compile_here = 0;
            LOG("[dk] the console's compiler differs from the PC's: shaders only from the PC (tools/switch/dk_shaders.py)\n");
        } else {
            LOG("[dk] compiler check failed (%d of %d): checked again with a later shader\n", uam_check_fails, k_uam_checks);
            return false;
        }
    }
    if (!uam_state) return false;
    void *mem = nullptr;
    unsigned n = 0;
    if (!uam_compile_mem(vertex, text.c_str(), &mem, &n)) return false;
    out.assign((const char *)mem, n);
    free(mem);
    return n >= 0x30;
}

// a shader's text beside the others, for the PC (tools/switch/dk_shaders.py): one the console couldn't compile, or with compile = 0
void text_for_pc(u64 h, bool vertex, const char *src, size_t len) {
    char path[96];
    snprintf(path, sizeof path, "%s/%c_%016llx.glsl", k_shader_dir, vertex ? 'v' : 'f', (unsigned long long)h);
    struct stat st;
    if (stat(path, &st) != 0)
        if (FILE *g = fopen(path, "wb")) {
            fwrite(src, 1, len, g);
            fclose(g);
        }
}

void compile_main(void *) {
    for (;;) {
        CompileJob j;
        {
            std::unique_lock<std::mutex> lk(cj_mutex);
            cj_cv.wait(lk, [] { return !cj_queue.empty(); });
            j = std::move(cj_queue.front());
            cj_queue.pop_front();
        }
        const u64 t0 = armTicksToNs(armGetSystemTick());
        std::string bytes;
        const bool ok = uam_compile(j.vertex, j.text, bytes);
        if (!ok && uam_state < 0) {  // (the check failed this time: the shader waits its turn again)
            {
                std::lock_guard<std::mutex> lk(cj_mutex);
                cj_queue.push_back(std::move(j));
            }
            svcSleepThread(2000000000ull);
            continue;
        }
        if (!::dkgl_compile_here) {  // (the compiler differs from the PC's: nothing more here)
            std::lock_guard<std::mutex> lk(cj_mutex);
            cj_failed.insert(j.key);
            for (const CompileJob &q : cj_queue) cj_failed.insert(q.key);
            cj_queue.clear();
            cj_queued.clear();
            return;
        }
        const u64 ns = armTicksToNs(armGetSystemTick()) - t0;
        cj_ns += ns;
        (ok ? cj_compiled : cj_bad)++;
        if (!ok) text_for_pc(j.hash, j.vertex, j.text.data(), j.text.size());
        {
            std::lock_guard<std::mutex> lk(cj_mutex);
            cj_queued.erase(j.key);
            if (ok) {
                cj_bytes[j.key] = std::move(bytes);
                cj_done.insert(j.key);
            } else {
                cj_failed.insert(j.key);
            }
        }
        if (ok) __atomic_add_fetch(&::dkgl_compiled_gen, 1, __ATOMIC_RELEASE);
        static u32 said;
        if (said++ < 40 || !ok)
            LOG("[dk] compiled here: %c_%016llx in %llu ms%s\n", j.vertex ? 'v' : 'f', (unsigned long long)j.hash,
                (unsigned long long)(ns / 1000000), ok ? "" : " - FAILED (uam refused it: its text is in the card's folder for the PC)");
    }
}

// the bytes the compile thread made for a shader, once
bool take_compiled(u64 key, std::string &out) {
    std::lock_guard<std::mutex> lk(cj_mutex);
    auto it = cj_bytes.find(key);
    if (it == cj_bytes.end()) return false;
    out = std::move(it->second);
    cj_bytes.erase(it);
    return true;
}

// compiled on this thread, now (the loading bar: dkgl_compile_inline)
u64 inline_ns;
u32 inline_n;
bool compile_inline(u64 key, bool vertex, const char *src, size_t len, std::string &out) {
    if (!::dkgl_compile_here) return false;
    const u64 t0 = armTicksToNs(armGetSystemTick());
    const bool ok = uam_compile(vertex, std::string(src, len), out);
    inline_ns += armTicksToNs(armGetSystemTick()) - t0;
    if (ok && (++inline_n % 500) == 0)
        LOG("[dk] %u shaders compiled behind the loading bar, %.1f ms each\n", inline_n, inline_ns / 1e6 / inline_n);
    if (!ok && uam_state >= 0) {  // (not when the check failed this time: the shader is asked for again)
        std::lock_guard<std::mutex> lk(cj_mutex);
        cj_failed.insert(key);
    }
    return ok;
}

// a shader the card doesn't have, to the compile thread (once)
void compile_later(u64 key, u64 hash, bool vertex, const char *src, size_t len) {
    if (!::dkgl_compile_here) return;
    std::lock_guard<std::mutex> lk(cj_mutex);
    if (cj_failed.count(key) || cj_done.count(key) || !cj_queued.insert(key).second) return;
    if (!cj_started) {
        cj_started = true;
        // core 0 at the lowest priority (0x3f, or the lowest this process may use: low_prio): what the others there leave of it. At 0x3b, libnx's default, it took turns with the GPU
        // worker on that core, about 80 ms a shader, and the frames that waited for that worker's vertices dropped (Kirby, Switch 1,
        // 2026-12-08: no shader_wait method helped). 1 MB of stack: Mesa's compiler recurses.
        int prio = low_prio(0x3f);
        Result rc = threadCreate(&cj_thread, compile_main, nullptr, nullptr, 1u << 20, prio, 0);
        if (R_FAILED(rc) && prio != 0x3b) rc = threadCreate(&cj_thread, compile_main, nullptr, nullptr, 1u << 20, prio = 0x3b, 0);
        if (R_SUCCEEDED(rc)) {
            threadStart(&cj_thread);
            LOG("[dk] compile thread made at priority %#x\n", prio);
        } else
            LOG("[dk] no compile thread (%#x): shaders only from the PC\n", rc);
    }
    // vertex programs first: their draws are shaded on the CPU meanwhile, the slower stand-in (a fragment state's is the uber shader)
    if (vertex) cj_queue.push_front({key, hash, vertex, std::string(src, len)});
    else cj_queue.push_back({key, hash, vertex, std::string(src, len)});
    cj_cv.notify_one();
}

// a shader the compile thread made since it was last looked for: true once (the caller loads it from its file)
bool compiled_since(u64 key) {
    std::lock_guard<std::mutex> lk(cj_mutex);
    return cj_done.erase(key) != 0;
}

const ShaderEnt *find_shader(bool vertex, const char *src, size_t len) {
    pack_open();
    // "#dksh <hash>": a shader by its name, for a caller that kept it (gl_backend.cpp's list of a game's shaders) and so needn't
    // read the text from the card to name it again
    if (len >= 22 && !memcmp(src, "#dksh ", 6)) {
        const u64 h = strtoull(src + 6, nullptr, 16), key = h ^ (vertex ? 0x7600000000000000ull : 0);
        ::dkgl_last_hash = h;
        if (auto it = shader_ents.find(key); it != shader_ents.end()) {
            if (it->second->ok || !compiled_since(key)) return it->second->ok ? it->second.get() : nullptr;
            shader_ents.erase(it);  // (compiled here since: from its file now)
        } else if (!pack_index.count(key)) {
            return nullptr;  // (not in the pack: the caller goes by the text, which also asks the PC for it)
        }
    }
    const bool by_name = len >= 22 && !memcmp(src, "#dksh ", 6);
    // The same shader whether its first line says 430 or 450: the card's list of a game's shaders holds their texts as the Mesa build
    // wrote them (GL 4.3 there: "#version 430"), and this build reads that list at start, while what it generates itself says 450.
    // One name for both, the 450 one (Kirby's 800 compiled from its Mesa session weren't found for it, 2026-11-23).
    std::string same;
    if (len > 12 && !memcmp(src, "#version 430", 12)) {
        same.assign(src, len);
        same[10] = '5';  // (#version 430 -> 450: the '3'. The '0' after it made 435, a name nothing had: no shader found, no picture)
        src = same.data();
    }
    const u64 h = by_name ? strtoull(src + 6, nullptr, 16) : fnv64(src, len), key = h ^ (vertex ? 0x7600000000000000ull : 0);
    ::dkgl_last_hash = h;
    if (auto it = shader_ents.find(key); it != shader_ents.end()) {
        if (it->second->ok || !compiled_since(key)) return it->second->ok ? it->second.get() : nullptr;
        shader_ents.erase(it);  // (compiled here since: from its file now)
    }
    auto &slot = shader_ents[key];
    slot = std::make_unique<ShaderEnt>();
    slot->hash = h;
    char path[96];
    snprintf(path, sizeof path, "%s/%c_%016llx.dksh", k_shader_dir, vertex ? 'v' : 'f', (unsigned long long)h);
    long base = 0;
    FILE *f = nullptr;
    bool packed = false;
    std::string made;  // (compiled on the console: read from memory, then into the pack)
    if (auto it = pack_index.find(key); it != pack_index.end() && pack_r) {
        {  // (read whole, under pack_mu: the pack's writer thread may be adding to it)
            std::lock_guard<std::mutex> lk(pack_mu);
            made.resize(it->second.size);
            fseek(pack_r, (long)it->second.off, SEEK_SET);
            if (fread(made.data(), 1, made.size(), pack_r) != made.size()) made.clear();
        }
        f = made.empty() ? nullptr : fmemopen(made.data(), made.size(), "rb"), packed = true;
        snprintf(path, sizeof path, "%c_%016llx in the pack", vertex ? 'v' : 'f', (unsigned long long)h);
    } else if (const DkglFixedShader *e = embedded_shader(h, vertex)) {  // one of the build's own (build_switch.py)
        f = fmemopen((void *)e->data, e->size, "rb"), packed = true;
        snprintf(path, sizeof path, "%c_%016llx in the build", vertex ? 'v' : 'f', (unsigned long long)h);
        if (!f) f = fopen(path, "rb"), packed = false;
    } else if (take_compiled(key, made) || (::dkgl_compile_inline && !by_name && compile_inline(key, vertex, src, len, made))) {
        f = fmemopen(made.data(), made.size(), "rb");
        snprintf(path, sizeof path, "%c_%016llx compiled here", vertex ? 'v' : 'f', (unsigned long long)h);
    } else if (loose_dksh.count(key)) {  // (only one the card has: see loose_list)
        f = fopen(path, "rb");
        if (f && sync_shader) submit(true);
    }
    if (!f) {  // not compiled yet: to the compile thread, and its text beside the others, for the PC (tools/switch/dk_shaders.py)
        shaders_missing++;
        if (!by_name) {
            if (::dkgl_compile_here) compile_later(key, h, vertex, src, len);
            else text_for_pc(h, vertex, src, len);  // (the compile thread writes the text of one it can't compile)
        }
        return nullptr;
    }
    struct {
        u32 magic, header_size, control_size, code_size, programs_off, num_programs;
    } hd{};
    bool ok = fread(&hd, 1, sizeof hd, f) == sizeof hd && hd.magic == 0x48534b44u && hd.control_size >= sizeof hd && hd.code_size &&
              hd.control_size < (1u << 20) && hd.code_size < CODE_BLOCK - DK_SHADER_CODE_UNUSABLE_SIZE;
    if (ok) {
        slot->control = malloc(hd.control_size);
        fseek(f, base, SEEK_SET);
        ok = slot->control && fread(slot->control, 1, hd.control_size, f) == hd.control_size;
    }
    if (ok) {
        const u32 need = align_up(hd.code_size, DK_SHADER_CODE_ALIGNMENT) + (l2 & 16 ? DK_SHADER_CODE_UNUSABLE_SIZE : 0);
        if (code_blocks.empty() || code_blocks.back().at + need + DK_SHADER_CODE_UNUSABLE_SIZE > CODE_BLOCK)
            code_blocks.push_back({make_block(CODE_BLOCK, DkMemBlockFlags_CpuUncached | (l2 & 8 ? DkMemBlockFlags_GpuUncached : DkMemBlockFlags_GpuCached) | DkMemBlockFlags_Code,
                                              "shader code"), 0});
        CodeBlock &cb = code_blocks.back();
        // through ordinary memory, never the file service straight into (or, for the pack, out of) memory the GPU has: that service
        // works on the pages with attributes of its own, and the code of other shaders is beside this one's
        std::vector<u8> code(hd.code_size);
        ok = cb.block && fread(code.data(), 1, hd.code_size, f) == hd.code_size;
        if (ok) {
            memcpy((u8 *)dkMemBlockGetCpuAddr(cb.block) + cb.at, code.data(), hd.code_size);
            set_crs((u8 *)dkMemBlockGetCpuAddr(cb.block) + cb.at, slot->control);
            DkShaderMaker sm;
            dkShaderMakerDefaults(&sm, cb.block, cb.at);
            sm.control = slot->control;
            sm.programId = 0;
            dkShaderInitialize(&slot->sh, &sm);
            ok = dkShaderIsValid(&slot->sh) && dkShaderGetStage(&slot->sh) == (vertex ? DkStage_Vertex : DkStage_Fragment);
            if (ok && !packed) pack_add(h, vertex, slot->control, hd.control_size, code.data(), hd.code_size);
            cb.at += need;
        }
    }
    if (!packed || f != pack_r) fclose(f);
    if (!ok) {
        LOG("[dk] %s isn't a shader this build can load\n", path);
        return nullptr;
    }
    slot->ok = true;
    shaders_loaded++;
    code_loaded = true;
    EV("shader loaded: %s, code block %zu at %u\n", path, code_blocks.size(), code_blocks.back().at);
    return slot.get();
}
const ShaderEnt *fixed_shader(bool vertex, const char *text) {
    const ShaderEnt *e = find_shader(vertex, text, strlen(text));
    static u32 said;
    if (!e && said++ < 8) LOG("[dk] a shader of the build's own isn't in it, nor in %s: run tools/switch/dk_shaders.py fixed, then build\n", k_shader_dir);
    return e;
}

// ---------------------------------------------------------------- state to the GPU
DkCompareOp cmp_of(GLenum f) {
    switch (f) {
    case GL_NEVER: return DkCompareOp_Never;
    case GL_LESS: return DkCompareOp_Less;
    case GL_EQUAL: return DkCompareOp_Equal;
    case GL_LEQUAL: return DkCompareOp_Lequal;
    case GL_GREATER: return DkCompareOp_Greater;
    case GL_NOTEQUAL: return DkCompareOp_NotEqual;
    case GL_GEQUAL: return DkCompareOp_Gequal;
    default: return DkCompareOp_Always;
    }
}
DkStencilOp sop_of(GLenum o) {
    switch (o) {
    case GL_ZERO: return DkStencilOp_Zero;
    case GL_REPLACE: return DkStencilOp_Replace;
    case GL_INCR: return DkStencilOp_Incr;
    case GL_DECR: return DkStencilOp_Decr;
    case GL_INVERT: return DkStencilOp_Invert;
    case GL_INCR_WRAP: return DkStencilOp_IncrWrap;
    case GL_DECR_WRAP: return DkStencilOp_DecrWrap;
    default: return DkStencilOp_Keep;
    }
}
DkBlendFactor factor_of(GLenum f) {
    switch (f) {
    case GL_ZERO: return DkBlendFactor_Zero;
    case GL_ONE: return DkBlendFactor_One;
    case GL_SRC_COLOR: return DkBlendFactor_SrcColor;
    case GL_ONE_MINUS_SRC_COLOR: return DkBlendFactor_InvSrcColor;
    case GL_SRC_ALPHA: return DkBlendFactor_SrcAlpha;
    case GL_ONE_MINUS_SRC_ALPHA: return DkBlendFactor_InvSrcAlpha;
    case GL_DST_ALPHA: return DkBlendFactor_DstAlpha;
    case GL_ONE_MINUS_DST_ALPHA: return DkBlendFactor_InvDstAlpha;
    case GL_DST_COLOR: return DkBlendFactor_DstColor;
    case GL_ONE_MINUS_DST_COLOR: return DkBlendFactor_InvDstColor;
    case GL_SRC_ALPHA_SATURATE: return DkBlendFactor_SrcAlphaSaturate;
    case GL_CONSTANT_COLOR: return DkBlendFactor_ConstColor;
    case GL_ONE_MINUS_CONSTANT_COLOR: return DkBlendFactor_InvConstColor;
    case GL_CONSTANT_ALPHA: return DkBlendFactor_ConstAlpha;
    case GL_ONE_MINUS_CONSTANT_ALPHA: return DkBlendFactor_InvConstAlpha;
    default: return DkBlendFactor_One;
    }
}
DkBlendOp beq_of(GLenum e) {
    return e == GL_FUNC_SUBTRACT ? DkBlendOp_Sub : e == GL_FUNC_REVERSE_SUBTRACT ? DkBlendOp_RevSub : e == GL_MIN ? DkBlendOp_Min
           : e == GL_MAX ? DkBlendOp_Max : DkBlendOp_Add;
}
DkLogicOp logic_of(GLenum o) {
    switch (o) {
    case GL_CLEAR: return DkLogicOp_Clear;
    case GL_AND: return DkLogicOp_And;
    case GL_AND_REVERSE: return DkLogicOp_AndReverse;
    case GL_AND_INVERTED: return DkLogicOp_AndInverted;
    case GL_NOOP: return DkLogicOp_NoOp;
    case GL_XOR: return DkLogicOp_Xor;
    case GL_OR: return DkLogicOp_Or;
    case GL_NOR: return DkLogicOp_Nor;
    case GL_EQUIV: return DkLogicOp_Equivalent;
    case GL_INVERT: return DkLogicOp_Invert;
    case GL_OR_REVERSE: return DkLogicOp_OrReverse;
    case GL_COPY_INVERTED: return DkLogicOp_CopyInverted;
    case GL_OR_INVERTED: return DkLogicOp_OrInverted;
    case GL_NAND: return DkLogicOp_Nand;
    case GL_SET: return DkLogicOp_Set;
    default: return DkLogicOp_Copy;
    }
}

// the bound targets, and the scissor (deko3d's is always on: the whole target when GL's is off). False: nothing to draw into.
bool apply_targets() {
    Tex *c = fbo_color(gs.draw_fbo), *d = fbo_depth(gs.draw_fbo);
    if (c && !c->has_img) c = nullptr;
    if (d && !d->has_img) d = nullptr;
    if (!c && !d) return false;
    if (gs.dirty & D_RT) {
        // what was drawn into the last targets may be sampled from now on
        dkCmdBufBarrier(cmd, (bsync & 8) || (desc_written && (bsync & 1)) ? DkBarrier_Full : DkBarrier_Fragments, DkInvalidateFlags_Image | (desc_written ? DkInvalidateFlags_Descriptors : 0));
        n_barriers++;
        image_written = desc_written = false;
        DkImageView cv, dv;
        const DkImageView *cvp = nullptr;
        if (c) cv = view_of(*c), cvp = &cv;
        if (d) dv = view_of(*d);
        dkCmdBufBindRenderTargets(cmd, &cvp, c ? 1 : 0, d ? &dv : nullptr);
        gs.dirty |= D_SCISSOR;
    }
    if (gs.dirty & D_SCISSOR) {
        const u32 w = c ? c->w : d->w, h = c ? c->h : d->h;
        DkScissor s{0, 0, w, h};
        if (gs.scissor) {
            const s32 x0 = std::clamp<s32>(gs.sc[0], 0, (s32)w), y0 = std::clamp<s32>(gs.sc[1], 0, (s32)h);
            const s32 x1 = std::clamp<s32>(gs.sc[0] + gs.sc[2], x0, (s32)w), y1 = std::clamp<s32>(gs.sc[1] + gs.sc[3], y0, (s32)h);
            s = {(u32)x0, (u32)y0, (u32)(x1 - x0), (u32)(y1 - y0)};
        }
        dkCmdBufSetScissors(cmd, 0, &s, 1);
    }
    gs.dirty &= ~(D_RT | D_SCISSOR);
    return true;
}

void bind_constant_attrs() {
    if (gs.const_dirty) {
        gs.const_off = scratch.take(16 * 16, 16);
        memcpy(scratch.cpu + gs.const_off, gs.attr_const, 16 * 16);
        gs.const_dirty = false;
    }
}

GLint base_shift;  // an indexed draw's base vertex, while its state is applied
u32 list_limit = 120;  // draws in a list before it's handed over: the GPU works while the next is written

// everything a draw needs that changed. False: skip it (no targets, or a shader that isn't compiled).
bool apply() {
    if (draws_in_list >= list_limit) submit(false);
    const s64 nth = (s64)n_applied++;
    if (nth >= sk_lo && nth <= sk_hi) {
        n_skipped++;
        return false;
    }
    auto bar = [&](int at) {
        if (barrier_all && bar_at == at && (s64)n_draws >= bar_lo && (s64)n_draws <= bar_hi)
            dkCmdBufBarrier(cmd, DkBarrier_Primitives, 0);
    };
    bar(0);
    if (barrier_all && barrier_all != 5 && (s64)n_draws >= bar_lo && (s64)n_draws <= bar_hi)
        dkCmdBufBarrier(cmd, barrier_all == 4 ? DkBarrier_Fragments : barrier_all == 5 ? DkBarrier_Primitives : barrier_all >= 2 ? DkBarrier_Full : DkBarrier_None,
                        barrier_all >= 3 ? 0 : DkInvalidateFlags_Image | DkInvalidateFlags_Shader | DkInvalidateFlags_Descriptors);
    if (code_loaded) {  // (what the GPU fetched ahead of the last shader can be where a new one now is)
        dkCmdBufBarrier(cmd, bsync & 2 ? DkBarrier_Full : DkBarrier_None, DkInvalidateFlags_Shader);
        code_loaded = false;
    }
    const ShaderEnt *vs = nullptr, *fs = nullptr;
    if (Program *p = programs.get(gs.program)) {
        vs = p->st[0], fs = p->st[1];
    } else if (Pipeline *pl = pipelines.get(gs.pipeline)) {
        if (Program *a = programs.get(pl->prog[0])) vs = a->st[0];
        if (Program *b = programs.get(pl->prog[1])) fs = b->st[1];
    }
    if (!vs || !fs || gs.discard || !apply_targets()) {
        n_skipped++;
        return false;
    }
    bar(1);
    if (image_written || desc_written) {
        dkCmdBufBarrier(cmd, (image_written && (bsync & 8)) || (desc_written && (bsync & 1)) ? DkBarrier_Full : image_written ? DkBarrier_Fragments : DkBarrier_None,
                        (image_written ? DkInvalidateFlags_Image : 0) | (desc_written ? DkInvalidateFlags_Descriptors : 0));
        n_barriers++;
        image_written = desc_written = false;
    }
    if (gs.dirty & D_VERTEX) bind_constant_attrs();  // (may wrap the scratch ring, which marks more of the state: before it's read)
    const u32 d = gs.dirty;
    if (d & D_VIEWPORT) {
        const DkViewport v{(float)gs.vp[0], (float)gs.vp[1], (float)gs.vp[2], (float)gs.vp[3], 0.0f, 1.0f};
        dkCmdBufSetViewports(cmd, 0, &v, 1);
    }
    if (d & D_RASTER) {
        DkRasterizerState r;
        dkRasterizerStateDefaults(&r);
        r.cullMode = !gs.cull ? DkFace_None : gs.cull_face == GL_FRONT ? DkFace_Front : gs.cull_face == GL_FRONT_AND_BACK ? DkFace_FrontAndBack : DkFace_Back;
        r.frontFace = ((gs.front == GL_CCW) != (flip_winding != 0)) ? DkFrontFace_CCW : DkFrontFace_CW;
        r.depthClampEnable = depth_clamp != 0;
        dkCmdBufBindRasterizerState(cmd, &r);
    }
    if (d & D_COLOR) {
        DkColorState c;
        dkColorStateDefaults(&c);
        c.blendEnableMask = gs.blend && !gs.logic ? 1 : 0;
        // (deko3d writes the blend enables only with the copy op, so a logic op after a blended draw would run with both: the copy
        // state first, blending off, then the op)
        dkCmdBufBindColorState(cmd, &c);
        if (gs.logic && logic_of(gs.logic_op) != DkLogicOp_Copy) {
            c.logicOp = logic_of(gs.logic_op);
            dkCmdBufBindColorState(cmd, &c);
        }
    }
    if (d & D_MASK) {
        DkColorWriteState w;
        dkColorWriteStateDefaults(&w);
        dkColorWriteStateSetMask(&w, 0, (gs.mask[0] ? DkColorMask_R : 0) | (gs.mask[1] ? DkColorMask_G : 0) | (gs.mask[2] ? DkColorMask_B : 0) |
                                            (gs.mask[3] ? DkColorMask_A : 0));
        dkCmdBufBindColorWriteState(cmd, &w);
    }
    if (d & D_BLEND) {
        DkBlendState b;
        dkBlendStateDefaults(&b);
        dkBlendStateSetOps(&b, beq_of(gs.beq), beq_of(gs.beq_a));
        dkBlendStateSetFactors(&b, factor_of(gs.bsrc), factor_of(gs.bdst), factor_of(gs.bsrc_a), factor_of(gs.bdst_a));
        dkCmdBufBindBlendStates(cmd, 0, &b, 1);
        // deko3d (its dkCmdBufBindBlendStates, source and library both) sends the colour's destination factor as the alpha's: a
        // blend whose two differ leaves another alpha in the target than GL would. Counted, for the log.
        if (gs.blend && gs.bdst_a != gs.bdst && gs.mask[3]) n_alpha_dst++;
    }
    if (d & D_BLENDCONST) dkCmdBufSetBlendConst(cmd, gs.bconst[0], gs.bconst[1], gs.bconst[2], gs.bconst[3]);
    if (d & (D_DEPTH | D_STENCIL)) {
        DkDepthStencilState z;
        dkDepthStencilStateDefaults(&z);
        z.depthTestEnable = gs.depth_test;
        z.depthWriteEnable = gs.depth_test && gs.depth_mask;
        z.depthCompareOp = cmp_of(gs.depth_func);
        z.stencilTestEnable = gs.stencil_test;
        z.stencilFrontFailOp = z.stencilBackFailOp = sop_of(gs.st_fail);
        z.stencilFrontDepthFailOp = z.stencilBackDepthFailOp = sop_of(gs.st_zfail);
        z.stencilFrontPassOp = z.stencilBackPassOp = sop_of(gs.st_zpass);
        z.stencilFrontCompareOp = z.stencilBackCompareOp = cmp_of(gs.st_func);
        dkCmdBufBindDepthStencilState(cmd, &z);
        dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, (u8)gs.st_wmask, (u8)gs.st_ref, (u8)gs.st_mask);
    }
    bar(2);
    if (d & D_SHADERS) {
        const DkShader *sh[2] = {&vs->sh, &fs->sh};
        dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, sh, 2);
    }
    bar(3);
    if (d & D_UBO)
        for (u32 i = 0; i < 4; i++)
            if (gs.ubo[i].size) {
                dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, i, gs.ubo[i].addr, gs.ubo[i].size);
                dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, i, gs.ubo[i].addr, gs.ubo[i].size);
            }
    bar(4);
    if (d & D_TEX) {
        DkResHandle h[12];
        for (u32 i = 0; i < 12; i++) {
            Tex *t = texs.get(gs.tex[i]);
            if (!t || !t->has_img) {
                if (gs.tex[i] && i < 3) n_noimg++;
                h[i] = dkMakeTextureHandle(0, 0);
                continue;
            }
            Sampler *s = samplers.get(gs.samp[i]);
            h[i] = dkMakeTextureHandle(t->stencil_mode && t->desc_stencil ? t->desc_stencil : t->desc, s ? sampler_slot(*s) : tex_sampler_slot(*t));
        }
        if (desc_written) {
            dkCmdBufBarrier(cmd, bsync & 1 ? DkBarrier_Full : DkBarrier_None, DkInvalidateFlags_Descriptors);
            desc_written = false;
        }
        dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, h, 12);
    }
    bar(5);
    if (d & D_VERTEX) {
        Vao *va = vaos.get(gs.vao);
        DkVtxAttribState as[16];
        DkVtxBufferState bs[16];
        DkBufExtents ex[16];
        for (u32 i = 0; i < 16; i++) {
            const Attr *a = va ? &va->a[i] : nullptr;
            Buffer *b = a && a->enabled ? buffers.get(a->buf) : nullptr;
            as[i] = {};
            as[i].bufferId = i;
            if (b && a->ptr < b->size) {
                static const DkVtxAttribSize k8[4] = {DkVtxAttribSize_1x8, DkVtxAttribSize_2x8, DkVtxAttribSize_3x8, DkVtxAttribSize_4x8};
                static const DkVtxAttribSize k16[4] = {DkVtxAttribSize_1x16, DkVtxAttribSize_2x16, DkVtxAttribSize_3x16, DkVtxAttribSize_4x16};
                static const DkVtxAttribSize k32[4] = {DkVtxAttribSize_1x32, DkVtxAttribSize_2x32, DkVtxAttribSize_3x32, DkVtxAttribSize_4x32};
                const u32 n = std::clamp<u32>(a->comps, 1, 4) - 1;
                switch (a->type) {
                case GL_BYTE: as[i].size = k8[n], as[i].type = DkVtxAttribType_Sscaled; break;
                case GL_UNSIGNED_BYTE: as[i].size = k8[n], as[i].type = DkVtxAttribType_Uscaled; break;
                case GL_SHORT: as[i].size = k16[n], as[i].type = DkVtxAttribType_Sscaled; break;
                case GL_UNSIGNED_SHORT: as[i].size = k16[n], as[i].type = DkVtxAttribType_Uscaled; break;
                default: as[i].size = k32[n], as[i].type = DkVtxAttribType_Float; break;
                }
                bs[i] = {a->stride, 0};
                // (base_shift: an indexed draw's base vertex, as where the array starts. See dk_DrawElementsBaseVertex)
                const s64 shift = (s64)base_shift * (s64)a->stride;
                ex[i] = {(DkGpuAddr)((s64)(b->gpu + a->ptr) + shift), (u32)((s64)(b->size - a->ptr) - shift)};
            } else {
                // a constant: every vertex reads the one value (stride 0). As an array stepped per instance (stride 16, divisor 1)
                // only some vertices got it: Kirby's 2D, whose vertex program takes its colour so, lost letters and quads at random,
                // different ones each frame, and was whole with the CPU shading the vertices (console, 2026-11-23).
                as[i].size = DkVtxAttribSize_4x32, as[i].type = DkVtxAttribType_Float;
                bs[i] = {0, 0};
                ex[i] = {scratch.gpu + gs.const_off + i * 16, 16};
            }
        }
        dkCmdBufBindVtxAttribState(cmd, as, 16);
        dkCmdBufBindVtxBufferState(cmd, bs, 16);
        dkCmdBufBindVtxBuffers(cmd, 0, ex, 16);
    }
    bar(6);
    gs.dirty = 0;
    return true;
}

// ---------------------------------------------------------------- this file's own passes
// a full-target triangle with the fixed vertex shader, the state set here (GL's goes to the GPU again at its next draw)
struct Pass {
    void begin(const Tex *color, const Tex *depth, u32 w, u32 h) {
        dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image | DkInvalidateFlags_Descriptors);
        n_barriers++;
        image_written = desc_written = false;
        DkImageView cv, dv;
        const DkImageView *cvp = nullptr;
        if (color) cv = view_of(*color), cvp = &cv;
        if (depth) dv = view_of(*depth);
        dkCmdBufBindRenderTargets(cmd, &cvp, color ? 1 : 0, depth ? &dv : nullptr);
        const DkViewport v{0, 0, (float)w, (float)h, 0, 1};
        const DkScissor s{0, 0, w, h};
        dkCmdBufSetViewports(cmd, 0, &v, 1);
        dkCmdBufSetScissors(cmd, 0, &s, 1);
        DkRasterizerState r;
        dkRasterizerStateDefaults(&r);
        r.cullMode = DkFace_None;
        r.depthClampEnable = depth_clamp != 0;
        dkCmdBufBindRasterizerState(cmd, &r);
        DkColorState c;
        dkColorStateDefaults(&c);
        dkCmdBufBindColorState(cmd, &c);
        const DkVtxAttribState none{};
        dkCmdBufBindVtxAttribState(cmd, &none, 0);  // (the fixed vertex shader reads gl_VertexID alone)
    }
    void color_mask(u32 m) {
        DkColorWriteState w;
        dkColorWriteStateDefaults(&w);
        dkColorWriteStateSetMask(&w, 0, m);
        dkCmdBufBindColorWriteState(cmd, &w);
    }
    // depth: written whatever is there; stencil_bit: the stencil's bits in it set where a fragment isn't discarded
    void depth_stencil(bool depth, u32 stencil_bit) {
        DkDepthStencilState z;
        dkDepthStencilStateDefaults(&z);
        z.depthTestEnable = depth, z.depthWriteEnable = depth;
        z.depthCompareOp = DkCompareOp_Always;
        z.stencilTestEnable = stencil_bit != 0;
        z.stencilFrontPassOp = z.stencilBackPassOp = DkStencilOp_Replace;
        z.stencilFrontDepthFailOp = z.stencilBackDepthFailOp = DkStencilOp_Replace;
        dkCmdBufBindDepthStencilState(cmd, &z);
        dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, (u8)stencil_bit, 0xff, 0xff);
    }
    bool shaders(const char *fs_text) {
        const ShaderEnt *vs = fixed_shader(true, shader_text::present_vs), *fs = fixed_shader(false, fs_text);
        if (!vs || !fs) return false;
        const DkShader *sh[2] = {&vs->sh, &fs->sh};
        dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, sh, 2);
        return true;
    }
    void texture(Tex &t, bool stencil) {
        const int nearest = sampler_for(GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, 0, 0, 0);
        if (desc_written) dkCmdBufBarrier(cmd, bsync & 1 ? DkBarrier_Full : DkBarrier_None, DkInvalidateFlags_Descriptors), desc_written = false;
        dkCmdBufBindTexture(cmd, DkStage_Fragment, 0, dkMakeTextureHandle(stencil ? t.desc_stencil : t.desc, nearest));
    }
    void draw() { dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0); }
    void end() {
        gs.dirty = D_ALL;
        image_written = true;
    }
};

// the block this file's shaders read (binding 3 of the fragment stage): a scale, a mode and a stencil bit
u32 zblit_block(float sx, float sy, int mode, int bit) {
    struct {
        float scale[4];
        s32 mode[4];
    } b = {{sx, sy, 0, 0}, {mode, bit, 0, 0}};
    const u32 off = scratch.take(DK_UNIFORM_BUF_ALIGNMENT, DK_UNIFORM_BUF_ALIGNMENT);
    memcpy(scratch.cpu + off, &b, sizeof b);
    dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 3, scratch.gpu + off, DK_UNIFORM_BUF_ALIGNMENT);
    return off;
}

// A depth and stencil image filled from another, at any size, or from a colour image holding the same as bytes (stencil, then the
// depth's three: what glReadPixels of GL_UNSIGNED_INT_24_8 has a pixel's bytes be, last to first). The depth in one pass, the stencil
// cleared and then set a bit a pass.
void fill_depth_stencil(Tex &dst, Tex &src, bool src_is_bytes) {
    EV("fill_depth_stencil %ux%u from %ux%u (%s)\n", dst.w, dst.h, src.w, src.h, src_is_bytes ? "bytes" : "an image");
    Pass p;
    p.begin(nullptr, &dst, dst.w, dst.h);
    const float sx = (float)src.w / dst.w, sy = (float)src.h / dst.h;
    if (p.shaders(shader_text::zdepth_fs)) {
        zblit_block(sx, sy, src_is_bytes ? 1 : 0, 0);
        p.texture(src, false);
        p.depth_stencil(true, 0);
        p.draw();
    }
    dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, 0xff, 0, 0xff);
    dkCmdBufClearDepthStencil(cmd, false, 0, 0xff, 0);
    if (p.shaders(src_is_bytes ? shader_text::zstencil_bytes_fs : shader_text::zstencil_fs)) {
        p.texture(src, !src_is_bytes);
        for (u32 bit = 1; bit < 256; bit <<= 1) {
            zblit_block(sx, sy, 0, (int)bit);
            p.depth_stencil(false, bit);
            p.draw();
        }
    }
    dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Zcull);  // (depths written whatever was there: what zcull kept of the old ones is stale)
    p.end();
}

// a depth and stencil image as bytes in a colour one of its size (gl_backend.cpp's depth_colour shaders: the stencil in red, the depth
// in green, blue and alpha)
void depth_stencil_to_bytes(Tex &src, Tex &dst) {
    Pass p;
    p.begin(&dst, nullptr, dst.w, dst.h);
    p.depth_stencil(false, 0);
    if (p.shaders(shader_text::depth_colour_fs)) {
        p.texture(src, false);
        p.color_mask(DkColorMask_G | DkColorMask_B | DkColorMask_A);
        p.draw();
    }
    if (p.shaders(shader_text::stencil_colour_fs)) {
        p.texture(src, true);
        p.color_mask(DkColorMask_R);
        p.draw();
    }
    p.end();
}

// a colour image of a size, kept for the trips above
Tex &scratch_color(u32 w, u32 h) {
    static std::unordered_map<u64, GLuint> cache;
    GLuint &id = cache[(u64)w << 32 | h];
    if (!id) {
        id = texs.make();
        tex_storage(*texs.get(id), false, w, h, 1);
    }
    return *texs.get(id);
}

void upload_color(Tex &t, u32 level, u32 x, u32 y, u32 w, u32 h, const void *data) {
    EV("upload %ux%u at %u,%u level %u of %ux%u (%u levels), desc %d\n", w, h, x, y, level, t.w, t.h, t.levels, t.desc);
    // More than half the upload ring: in strips of rows. A texture pack's 4096x4096 picture (Majora's Mask 3D's letters, 64 MB) went into
    // the 24 MB ring in one piece: 40 MB written past its end, the letters' rows swapped for others in the dialogs, and a crash (2026-12-07)
    const u32 most = stage.size / 2;
    if ((u64)w * h * 4 > most && h > 1) {
        const u32 rows = std::max(1u, most / (w * 4));
        for (u32 r = 0; r < h; r += rows)
            upload_color(t, level, x, y + r, w, std::min(rows, h - r), (const u8 *)data + (size_t)r * w * 4);
        return;
    }
    const u32 bytes = w * h * 4, off = stage.take(bytes, 64);
    memcpy(stage.cpu + off, data, bytes);
    const DkImageView v = view_of(t, level);
    const DkCopyBuf src{stage.gpu + off, 0, 0};
    const DkImageRect r{x, y, 0, w, h, 1};
    if (t.levels == 1) dkCmdBufBarrier(cmd, DkBarrier_Fragments, 0);  // (it may be a target with draws still on their way)
    trace_op("an upload of %ux%u at %u,%u into level %u of a %ux%u image with %u levels, from %010llx (%u bytes)", w, h, x, y, level, t.w, t.h, t.levels,
             (unsigned long long)(stage.gpu + off), bytes);
    dkCmdBufCopyBufferToImage(cmd, &src, &v, &r, 0);
    image_written = true;
    trace_check();
}

// ---------------------------------------------------------------- fences
struct Sync {
    DkFence fence;
    u64 serial;  // the list that signals it
};

// ---------------------------------------------------------------- GL
void APIENTRY dk_Enable(GLenum cap) {
    switch (cap) {
    case GL_SCISSOR_TEST: gs.scissor = true, gs.dirty |= D_SCISSOR; break;
    case GL_DEPTH_TEST: gs.depth_test = true, gs.dirty |= D_DEPTH; break;
    case GL_STENCIL_TEST: gs.stencil_test = true, gs.dirty |= D_STENCIL; break;
    case GL_BLEND: gs.blend = true, gs.dirty |= D_COLOR; break;
    case GL_CULL_FACE: gs.cull = true, gs.dirty |= D_RASTER; break;
    case 0x864F: depth_clamp = 1, gs.dirty |= D_RASTER; break;  // GL_DEPTH_CLAMP (gl_backend.cpp's gl_depth_clamp)
    case GL_COLOR_LOGIC_OP: gs.logic = true, gs.dirty |= D_COLOR; break;
    case GL_RASTERIZER_DISCARD: gs.discard = true; break;
    }
}
void APIENTRY dk_Disable(GLenum cap) {
    switch (cap) {
    case GL_SCISSOR_TEST: gs.scissor = false, gs.dirty |= D_SCISSOR; break;
    case GL_DEPTH_TEST: gs.depth_test = false, gs.dirty |= D_DEPTH; break;
    case GL_STENCIL_TEST: gs.stencil_test = false, gs.dirty |= D_STENCIL; break;
    case GL_BLEND: gs.blend = false, gs.dirty |= D_COLOR; break;
    case GL_CULL_FACE: gs.cull = false, gs.dirty |= D_RASTER; break;
    case 0x864F: depth_clamp = 0, gs.dirty |= D_RASTER; break;
    case GL_COLOR_LOGIC_OP: gs.logic = false, gs.dirty |= D_COLOR; break;
    case GL_RASTERIZER_DISCARD: gs.discard = false; break;
    }
}
void APIENTRY dk_Viewport(GLint x, GLint y, GLsizei w, GLsizei h) { gs.vp[0] = x, gs.vp[1] = y, gs.vp[2] = w, gs.vp[3] = h, gs.dirty |= D_VIEWPORT; }
void APIENTRY dk_Scissor(GLint x, GLint y, GLsizei w, GLsizei h) { gs.sc[0] = x, gs.sc[1] = y, gs.sc[2] = w, gs.sc[3] = h, gs.dirty |= D_SCISSOR; }
void APIENTRY dk_ColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    gs.mask[0] = r, gs.mask[1] = g, gs.mask[2] = b, gs.mask[3] = a, gs.dirty |= D_MASK;
}
void APIENTRY dk_DepthMask(GLboolean m) { gs.depth_mask = m, gs.dirty |= D_DEPTH; }
void APIENTRY dk_DepthFunc(GLenum f) { gs.depth_func = f, gs.dirty |= D_DEPTH; }
void APIENTRY dk_StencilMask(GLuint m) { gs.st_wmask = m, gs.dirty |= D_STENCIL; }
void APIENTRY dk_StencilFunc(GLenum f, GLint ref, GLuint mask) { gs.st_func = f, gs.st_ref = ref, gs.st_mask = mask, gs.dirty |= D_STENCIL; }
void APIENTRY dk_StencilOp(GLenum fail, GLenum zfail, GLenum zpass) { gs.st_fail = fail, gs.st_zfail = zfail, gs.st_zpass = zpass, gs.dirty |= D_STENCIL; }
void APIENTRY dk_CullFace(GLenum f) { gs.cull_face = f, gs.dirty |= D_RASTER; }
void APIENTRY dk_FrontFace(GLenum f) { gs.front = f, gs.dirty |= D_RASTER; }
void APIENTRY dk_LogicOp(GLenum o) { gs.logic_op = o, gs.dirty |= D_COLOR; }
void APIENTRY dk_BlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da) { gs.bsrc = s, gs.bdst = d, gs.bsrc_a = sa, gs.bdst_a = da, gs.dirty |= D_BLEND; }
void APIENTRY dk_BlendEquationSeparate(GLenum e, GLenum ea) { gs.beq = e, gs.beq_a = ea, gs.dirty |= D_BLEND; }
void APIENTRY dk_BlendEquation(GLenum e) { dk_BlendEquationSeparate(e, e); }
void APIENTRY dk_BlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { gs.bconst[0] = r, gs.bconst[1] = g, gs.bconst[2] = b, gs.bconst[3] = a, gs.dirty |= D_BLENDCONST; }
void APIENTRY dk_ClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { gs.clear[0] = r, gs.clear[1] = g, gs.clear[2] = b, gs.clear[3] = a; }
void APIENTRY dk_PixelStorei(GLenum, GLint) {}
void APIENTRY dk_DrawBuffer(GLenum) {}
void APIENTRY dk_ReadBuffer(GLenum) {}
GLenum APIENTRY dk_GetError() { return GL_NO_ERROR; }

u32 color_mask_bits() {
    return (gs.mask[0] ? DkColorMask_R : 0) | (gs.mask[1] ? DkColorMask_G : 0) | (gs.mask[2] ? DkColorMask_B : 0) | (gs.mask[3] ? DkColorMask_A : 0);
}
void clear_depth_stencil(bool do_depth, float depth, bool do_stencil, int stencil) {
    dkCmdBufSetStencil(cmd, DkFace_FrontAndBack, (u8)gs.st_wmask, (u8)gs.st_ref, (u8)gs.st_mask);
    dkCmdBufClearDepthStencil(cmd, do_depth && gs.depth_mask, depth, do_stencil ? (u8)gs.st_wmask : 0, (u8)stencil);
}
void APIENTRY dk_Clear(GLbitfield mask) {
    EV("glClear %x\n", (unsigned)mask);
    if (!apply_targets()) return;
    trace_op("glClear %x of framebuffer %u (scissor %d: %d %d %d %d)", (unsigned)mask, gs.draw_fbo, (int)gs.scissor, gs.sc[0], gs.sc[1], gs.sc[2], gs.sc[3]);
    if ((mask & GL_COLOR_BUFFER_BIT) && fbo_color(gs.draw_fbo) && color_mask_bits()) dkCmdBufClearColor(cmd, 0, color_mask_bits(), gs.clear);
    if ((mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) && fbo_depth(gs.draw_fbo))
        clear_depth_stencil(mask & GL_DEPTH_BUFFER_BIT, 1.0f, mask & GL_STENCIL_BUFFER_BIT, 0);
    trace_check();
}
void APIENTRY dk_ClearBufferfv(GLenum buffer, GLint, const GLfloat *v) {
    if (buffer != GL_COLOR || !apply_targets() || !fbo_color(gs.draw_fbo) || !color_mask_bits()) return;
    trace_op("glClearBufferfv of framebuffer %u", gs.draw_fbo);
    dkCmdBufClearColor(cmd, 0, color_mask_bits(), v);
    trace_check();
}
void APIENTRY dk_ClearBufferfi(GLenum, GLint, GLfloat depth, GLint stencil) {
    if (!apply_targets() || !fbo_depth(gs.draw_fbo)) return;
    trace_op("glClearBufferfi of framebuffer %u", gs.draw_fbo);
    clear_depth_stencil(true, depth, true, stencil);
    trace_check();
}

// ---- textures
void APIENTRY dk_GenTextures(GLsizei n, GLuint *out) {
    for (GLsizei i = 0; i < n; i++) out[i] = texs.make();
}
void APIENTRY dk_DeleteTextures(GLsizei n, const GLuint *ids) {
    EV("glDeleteTextures %d (first %u)\n", (int)n, n ? ids[0] : 0);
    for (GLsizei i = 0; i < n; i++)
        if (Tex *t = texs.get(ids[i])) {
            tex_release(*t);
            t->alive = false;
            for (auto &b : gs.tex)
                if (b == ids[i]) b = 0, gs.dirty |= D_TEX;
            gs.dirty |= D_RT;
        }
}
void APIENTRY dk_ActiveTexture(GLenum unit) { gs.unit = std::min<u32>(unit - GL_TEXTURE0, 15); }
void APIENTRY dk_BindTexture(GLenum, GLuint id) {
    if (gs.tex[gs.unit] != id) gs.tex[gs.unit] = id, gs.dirty |= D_TEX;
}
void APIENTRY dk_BindSampler(GLuint unit, GLuint id) {
    if (unit < 16 && gs.samp[unit] != id) gs.samp[unit] = id, gs.dirty |= D_TEX;
}
void APIENTRY dk_TexParameteri(GLenum, GLenum pname, GLint v) {
    Tex *t = texs.get(gs.tex[gs.unit]);
    if (!t) return;
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER:
        if (t->min_filter != (GLenum)v) t->min_filter = v, t->sampler_dirty = true, gs.dirty |= D_TEX;
        break;
    case GL_TEXTURE_MAG_FILTER:
        if (t->mag_filter != (GLenum)v) t->mag_filter = v, t->sampler_dirty = true, gs.dirty |= D_TEX;
        break;
    case GL_DEPTH_STENCIL_TEXTURE_MODE:
        t->stencil_mode = v == GL_STENCIL_INDEX;
        gs.dirty |= D_TEX;
        break;
    }
}
void APIENTRY dk_TexStorage2D(GLenum, GLsizei levels, GLenum internal, GLsizei w, GLsizei h) {
    if (Tex *t = texs.get(gs.tex[gs.unit])) tex_storage(*t, internal == GL_DEPTH24_STENCIL8, w, h, std::max(1, levels));
}
void APIENTRY dk_TexSubImage2D(GLenum, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum, const void *data) {
    Tex *t = texs.get(gs.tex[gs.unit]);
    if (!t || !t->has_img || !data || w <= 0 || h <= 0) return;
    if (format != GL_DEPTH_STENCIL) {
        upload_color(*t, level, x, y, w, h, data);
        return;
    }
    // depth and stencil (whole images, as gl_backend.cpp uploads them): as bytes into a colour image, then drawn into the depth one
    Tex &bytes = scratch_color(t->w, t->h);
    static std::vector<u32> px;
    px.resize((size_t)w * h);
    const u32 *in = (const u32 *)data;
    for (size_t i = 0; i < px.size(); i++) px[i] = (in[i] & 0xff) | (in[i] >> 16 & 0xff00) | (in[i] & 0xff0000) | (in[i] << 16 & 0xff000000u);
    upload_color(bytes, 0, x, y, w, h, px.data());
    trace_op("a depth and stencil upload into a %ux%u image (ten draws)", t->w, t->h);
    fill_depth_stencil(*t, bytes, true);
    trace_check();
}
void APIENTRY dk_TexImage2D(GLenum, GLint level, GLint internal, GLsizei w, GLsizei h, GLint, GLenum format, GLenum type, const void *data) {
    Tex *t = texs.get(gs.tex[gs.unit]);
    if (!t || level) return;
    tex_storage(*t, internal == GL_DEPTH24_STENCIL8, w, h, 1);
    if (data) dk_TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, format, type, data);
}
void APIENTRY dk_CopyImageSubData(GLuint src, GLenum, GLint, GLint sx, GLint sy, GLint, GLuint dst, GLenum, GLint, GLint dx, GLint dy, GLint, GLsizei w,
                                  GLsizei h, GLsizei) {
    Tex *s = texs.get(src), *d = texs.get(dst);
    if (!s || !d || !s->has_img || !d->has_img || s->ds || d->ds) return;
    const DkImageView sv = view_of(*s), dv = view_of(*d);
    const DkImageRect sr{(u32)sx, (u32)sy, 0, (u32)w, (u32)h, 1}, dr{(u32)dx, (u32)dy, 0, (u32)w, (u32)h, 1};
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, 0);
    trace_op("glCopyImageSubData %dx%d from %d,%d of a %ux%u image to %d,%d of a %ux%u one", (int)w, (int)h, (int)sx, (int)sy, s->w, s->h, (int)dx, (int)dy,
             d->w, d->h);
    dkCmdBufCopyImage(cmd, &sv, &sr, &dv, &dr, 0);
    image_written = true;
    trace_check();
}

// ---- samplers
void APIENTRY dk_GenSamplers(GLsizei n, GLuint *out) {
    for (GLsizei i = 0; i < n; i++) out[i] = samplers.make();
}
void APIENTRY dk_DeleteSamplers(GLsizei n, const GLuint *ids) {
    for (GLsizei i = 0; i < n; i++)
        if (Sampler *s = samplers.get(ids[i])) {
            s->alive = false;
            for (auto &b : gs.samp)
                if (b == ids[i]) b = 0, gs.dirty |= D_TEX;
        }
}
void APIENTRY dk_SamplerParameteri(GLuint id, GLenum pname, GLint v) {
    Sampler *s = samplers.get(id);
    if (!s) return;
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER: s->min_filter = v; break;
    case GL_TEXTURE_MAG_FILTER: s->mag_filter = v; break;
    case GL_TEXTURE_WRAP_S: s->wrap_s = v; break;
    case GL_TEXTURE_WRAP_T: s->wrap_t = v; break;
    default: return;
    }
    s->dirty = true, gs.dirty |= D_TEX;
}
void APIENTRY dk_SamplerParameterf(GLuint id, GLenum pname, GLfloat v) {
    Sampler *s = samplers.get(id);
    if (!s) return;
    switch (pname) {
    case GL_TEXTURE_MIN_LOD: s->min_lod = v; break;
    case GL_TEXTURE_MAX_LOD: s->max_lod = v; break;
    case GL_TEXTURE_LOD_BIAS: s->bias = v; break;
    default: return;
    }
    s->dirty = true, gs.dirty |= D_TEX;
}

// ---- framebuffers
void APIENTRY dk_GenFramebuffers(GLsizei n, GLuint *out) {
    for (GLsizei i = 0; i < n; i++) out[i] = fbos.make();
}
void APIENTRY dk_DeleteFramebuffers(GLsizei n, const GLuint *ids) {
    for (GLsizei i = 0; i < n; i++)
        if (Fbo *f = fbos.get(ids[i])) {
            f->alive = false;
            if (gs.draw_fbo == ids[i]) gs.draw_fbo = 0, gs.dirty |= D_RT;
            if (gs.read_fbo == ids[i]) gs.read_fbo = 0;
        }
}
void APIENTRY dk_BindFramebuffer(GLenum target, GLuint id) {
    if (target != GL_READ_FRAMEBUFFER && gs.draw_fbo != id) gs.draw_fbo = id, gs.dirty |= D_RT;
    if (target != GL_DRAW_FRAMEBUFFER) gs.read_fbo = id;
}
void APIENTRY dk_FramebufferTexture2D(GLenum target, GLenum attachment, GLenum, GLuint tex, GLint) {
    const GLuint id = target == GL_READ_FRAMEBUFFER ? gs.read_fbo : gs.draw_fbo;
    Fbo *f = fbos.get(id);
    if (!f) return;
    GLuint &slot = attachment == GL_COLOR_ATTACHMENT0 ? f->color : f->depth;
    if (slot != tex) {
        slot = tex;
        if (id == gs.draw_fbo) gs.dirty |= D_RT;
    }
}
GLenum APIENTRY dk_CheckFramebufferStatus(GLenum) { return GL_FRAMEBUFFER_COMPLETE; }

void APIENTRY dk_BlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter) {
    EV("glBlitFramebuffer %d,%d-%d,%d to %d,%d-%d,%d mask %x\n", sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, (unsigned)mask);
    if (mask & GL_COLOR_BUFFER_BIT) {
        Tex *s = fbo_color(gs.read_fbo), *d = fbo_color(gs.draw_fbo);
        if (s && d && s->has_img && d->has_img) {
            u32 flags = filter == GL_LINEAR ? DkBlitFlag_FilterLinear : DkBlitFlag_FilterNearest;
            if ((sx1 < sx0) != (dx1 < dx0)) flags |= DkBlitFlag_FlipX;
            if ((sy1 < sy0) != (dy1 < dy0)) flags |= DkBlitFlag_FlipY;
            const DkImageRect sr{(u32)std::min(sx0, sx1), (u32)std::min(sy0, sy1), 0, (u32)abs(sx1 - sx0), (u32)abs(sy1 - sy0), 1};
            const DkImageRect dr{(u32)std::min(dx0, dx1), (u32)std::min(dy0, dy1), 0, (u32)abs(dx1 - dx0), (u32)abs(dy1 - dy0), 1};
            const DkImageView sv = view_of(*s), dv = view_of(*d);
            dkCmdBufBarrier(cmd, DkBarrier_Fragments, 0);
            trace_op("a colour blit %u,%u %ux%u of a %ux%u image to %u,%u %ux%u of a %ux%u one, flags %x", sr.x, sr.y, sr.width, sr.height, s->w, s->h,
                     dr.x, dr.y, dr.width, dr.height, d->w, d->h, flags);
            dkCmdBufBlitImage(cmd, &sv, &sr, &dv, &dr, flags, 0);
            image_written = true;
            trace_check();
        }
    }
    if (mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) {  // (whole images, as gl_backend.cpp blits them)
        Tex *s = fbo_depth(gs.read_fbo), *d = fbo_depth(gs.draw_fbo);
        if (s && d && s->has_img && d->has_img && s != d) {
            trace_op("a depth and stencil blit, %ux%u to %ux%u (ten draws)", s->w, s->h, d->w, d->h);
            fill_depth_stencil(*d, *s, false);
            trace_check();
        }
    }
}

void APIENTRY dk_ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum, void *out) {
    EV("glReadPixels %dx%d\n", (int)w, (int)h);
    if (w <= 0 || h <= 0) return;
    if ((u32)w * h * 4 > READBACK_SIZE) {
        memset(out, 0, (size_t)w * h * 4);
        return;
    }
    Tex *src = format == GL_DEPTH_STENCIL ? fbo_depth(gs.read_fbo) : fbo_color(gs.read_fbo);
    if (!src || !src->has_img) {
        memset(out, 0, (size_t)w * h * 4);
        return;
    }
    if (format == GL_DEPTH_STENCIL) {
        Tex &bytes = scratch_color(src->w, src->h);
        depth_stencil_to_bytes(*src, bytes);
        src = &bytes;
    }
    const DkImageView v = view_of(*src);
    const DkImageRect r{(u32)x, (u32)y, 0, (u32)w, (u32)h, 1};
    const DkCopyBuf dst{dkMemBlockGetGpuAddr(readback_mem), 0, 0};
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, 0);
    trace_op("glReadPixels %d,%d %dx%d of a %ux%u image (%s)", (int)x, (int)y, (int)w, (int)h, src->w, src->h,
             format == GL_DEPTH_STENCIL ? "depth and stencil, as bytes" : "colour");
    dkCmdBufCopyImageToBuffer(cmd, &v, &r, &dst, 0);
    trace_check();
    submit(true);
    const u32 *in = (const u32 *)dkMemBlockGetCpuAddr(readback_mem);
    if (format == GL_DEPTH_STENCIL) {  // bytes stencil, depth 23-16, 15-8, 7-0 -> the depth in the top 24 bits, the stencil below
        u32 *o = (u32 *)out;
        for (size_t i = 0, n = (size_t)w * h; i < n; i++)
            o[i] = (in[i] & 0xff) | (in[i] >> 16 & 0xff00) | (in[i] & 0xff0000) | (in[i] << 16 & 0xff000000u);
    } else {
        memcpy(out, in, (size_t)w * h * 4);
    }
}

// ---- buffers
void APIENTRY dk_GenBuffers(GLsizei n, GLuint *out) {
    for (GLsizei i = 0; i < n; i++) out[i] = buffers.make();
}
void APIENTRY dk_DeleteBuffers(GLsizei n, const GLuint *ids) {
    for (GLsizei i = 0; i < n; i++)
        if (Buffer *b = buffers.get(ids[i])) b->alive = false;  // (a block of its own stays: the GPU may still read it, and there are few)
}
GLuint *buffer_binding(GLenum target) {
    if (target == GL_ARRAY_BUFFER) return &gs.array_buffer;
    if (target == GL_ELEMENT_ARRAY_BUFFER) {
        Vao *v = vaos.get(gs.vao);
        return v ? &v->ibo : &gs.other_buffer;
    }
    if (target == GL_UNIFORM_BUFFER) return &gs.uniform_buffer;
    return &gs.other_buffer;
}
void APIENTRY dk_BindBuffer(GLenum target, GLuint id) { *buffer_binding(target) = id; }
void APIENTRY dk_BufferData(GLenum target, GLsizeiptr size, const void *data, GLenum) {
    EV("glBufferData %lld\n", (long long)size);
    Buffer *b = buffers.get(*buffer_binding(target));
    if (!b || size <= 0) return;
    const u32 off = scratch.take((u32)size, 256);  // new memory each time: the GPU may not have read the last yet
    if (data) memcpy(scratch.cpu + off, data, size);
    b->cpu = scratch.cpu + off, b->gpu = scratch.gpu + off, b->size = (u32)size;
    gs.dirty |= D_VERTEX;
}
void APIENTRY dk_BufferStorage(GLenum target, GLsizeiptr size, const void *data, GLbitfield) {
    Buffer *b = buffers.get(*buffer_binding(target));
    if (!b || size <= 0) return;
    // (the GPU not caching it: a test, 2026-11-24. Draws of few vertices, or of floats, came out wrong at random: if what the GPU
    // read of this memory was what it had cached of it before the CPU wrote the rest, this ends it)
    b->block = make_block((u32)size, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuUncached, "a buffer with storage (the stream ring)");
    if (!b->block) return;
    b->own_block = true;
    b->cpu = (u8 *)dkMemBlockGetCpuAddr(b->block), b->gpu = dkMemBlockGetGpuAddr(b->block), b->size = (u32)size;
    if (data) memcpy(b->cpu, data, size);
}
void *APIENTRY dk_MapBufferRange(GLenum target, GLintptr off, GLsizeiptr, GLbitfield) {
    Buffer *b = buffers.get(*buffer_binding(target));
    return b && b->cpu ? b->cpu + off : nullptr;
}
void APIENTRY dk_BindBufferRange(GLenum target, GLuint index, GLuint id, GLintptr off, GLsizeiptr size) {
    if (target != GL_UNIFORM_BUFFER || index >= 4) return;
    gs.uniform_buffer = id;
    Buffer *b = buffers.get(id);
    if (!b || !b->cpu) return;
    gs.ubo[index].addr = b->gpu + off;
    gs.ubo[index].size = align_up((u32)size, DK_UNIFORM_BUF_ALIGNMENT);
    gs.dirty |= D_UBO;
}
void APIENTRY dk_BindBufferBase(GLenum, GLuint, GLuint) {}
void APIENTRY dk_GetBufferSubData(GLenum, GLintptr, GLsizeiptr size, void *out) { memset(out, 0, size); }

// ---- vertex arrays
void APIENTRY dk_GenVertexArrays(GLsizei n, GLuint *out) {
    for (GLsizei i = 0; i < n; i++) out[i] = vaos.make();
}
void APIENTRY dk_BindVertexArray(GLuint id) {
    if (gs.vao != id) gs.vao = id, gs.dirty |= D_VERTEX;
}
void APIENTRY dk_EnableVertexAttribArray(GLuint i) {
    Vao *v = vaos.get(gs.vao);
    if (v && i < 16 && !v->a[i].enabled) v->a[i].enabled = true, gs.dirty |= D_VERTEX;
}
void APIENTRY dk_DisableVertexAttribArray(GLuint i) {
    Vao *v = vaos.get(gs.vao);
    if (v && i < 16 && v->a[i].enabled) v->a[i].enabled = false, gs.dirty |= D_VERTEX;
}
void APIENTRY dk_VertexAttribPointer(GLuint i, GLint comps, GLenum type, GLboolean, GLsizei stride, const void *ptr) {
    Vao *v = vaos.get(gs.vao);
    if (!v || i >= 16) return;
    static const u32 k_bytes[] = {1, 1, 2, 2, 4, 4, 4};  // GL_BYTE .. GL_FLOAT
    Attr &a = v->a[i];
    a.buf = gs.array_buffer, a.comps = comps, a.type = type, a.ptr = (uintptr_t)ptr;
    a.stride = stride ? stride : comps * k_bytes[std::min<u32>(type - GL_BYTE, 6)];
    gs.dirty |= D_VERTEX;
}
void APIENTRY dk_VertexAttrib4fv(GLuint i, const GLfloat *v) {
    if (i >= 16 || !memcmp(gs.attr_const[i], v, 16)) return;
    memcpy(gs.attr_const[i], v, 16);
    gs.const_dirty = true, gs.dirty |= D_VERTEX;
}

// ---- shaders and programs
GLuint APIENTRY dk_CreateShader(GLenum type) {
    const GLuint id = shader_objs.make();
    shader_objs.get(id)->type = type;
    return id;
}
void APIENTRY dk_ShaderSource(GLuint id, GLsizei n, const GLchar *const *strings, const GLint *) {
    ShaderObj *s = shader_objs.get(id);
    if (!s) return;
    s->src.clear();
    for (GLsizei i = 0; i < n; i++) s->src += strings[i];
}
void APIENTRY dk_CompileShader(GLuint id) {
    if (ShaderObj *s = shader_objs.get(id)) s->ent = find_shader(s->type == GL_VERTEX_SHADER, s->src.data(), s->src.size());
}
void APIENTRY dk_GetShaderiv(GLuint id, GLenum, GLint *out) {
    ShaderObj *s = shader_objs.get(id);
    *out = s && s->ent;
}
const char *const k_not_compiled = "not among the shaders compiled on the PC (its text is in sdmc:/3ds-nx/dksh: run tools/switch/dk_shaders.py)";
void APIENTRY dk_GetShaderInfoLog(GLuint, GLsizei max, GLsizei *len, GLchar *out) {
    snprintf(out, max, "%s", k_not_compiled);
    if (len) *len = (GLsizei)strlen(out);
}
void APIENTRY dk_DeleteShader(GLuint id) {
    if (ShaderObj *s = shader_objs.get(id)) s->alive = false;
}
GLuint APIENTRY dk_CreateProgram() { return programs.make(); }
void APIENTRY dk_AttachShader(GLuint p, GLuint s) {
    Program *pr = programs.get(p);
    ShaderObj *so = shader_objs.get(s);
    if (pr && so) pr->st[so->type == GL_VERTEX_SHADER ? 0 : 1] = so->ent;
}
void APIENTRY dk_LinkProgram(GLuint p) {
    if (Program *pr = programs.get(p)) pr->linked = pr->st[0] && pr->st[1];
}
GLuint APIENTRY dk_CreateShaderProgramv(GLenum type, GLsizei n, const GLchar *const *strings) {
    const GLuint id = programs.make();
    Program *p = programs.get(id);
    std::string src;
    for (GLsizei i = 0; i < n; i++) src += strings[i];
    const bool vertex = type == GL_VERTEX_SHADER;
    p->st[vertex ? 0 : 1] = find_shader(vertex, src.data(), src.size());
    p->linked = p->st[vertex ? 0 : 1] != nullptr;
    return id;
}
void APIENTRY dk_GetProgramiv(GLuint id, GLenum pname, GLint *out) {
    Program *p = programs.get(id);
    *out = pname == GL_LINK_STATUS ? (p && p->linked) : 0;
}
void APIENTRY dk_GetProgramInfoLog(GLuint, GLsizei max, GLsizei *len, GLchar *out) {
    snprintf(out, max, "%s", k_not_compiled);
    if (len) *len = (GLsizei)strlen(out);
}
void APIENTRY dk_DeleteProgram(GLuint id) {
    if (Program *p = programs.get(id)) {
        p->alive = false;
        if (gs.program == id) gs.program = 0;
        gs.dirty |= D_SHADERS;
    }
}
void APIENTRY dk_UseProgram(GLuint id) {
    if (gs.program != id) gs.program = id, gs.dirty |= D_SHADERS;
}
void APIENTRY dk_GenProgramPipelines(GLsizei n, GLuint *out) {
    for (GLsizei i = 0; i < n; i++) out[i] = pipelines.make();
}
void APIENTRY dk_DeleteProgramPipelines(GLsizei n, const GLuint *ids) {
    for (GLsizei i = 0; i < n; i++)
        if (Pipeline *p = pipelines.get(ids[i])) {
            p->alive = false;
            if (gs.pipeline == ids[i]) gs.pipeline = 0;
            gs.dirty |= D_SHADERS;
        }
}
void APIENTRY dk_UseProgramStages(GLuint id, GLbitfield stages, GLuint program) {
    Pipeline *p = pipelines.get(id);
    if (!p) return;
    if (stages & GL_VERTEX_SHADER_BIT) p->prog[0] = program;
    if (stages & GL_FRAGMENT_SHADER_BIT) p->prog[1] = program;
    if (gs.pipeline == id) gs.dirty |= D_SHADERS;
}
void APIENTRY dk_BindProgramPipeline(GLuint id) {
    if (gs.pipeline != id) gs.pipeline = id, gs.dirty |= D_SHADERS;
}
void APIENTRY dk_TransformFeedbackVaryings(GLuint, GLsizei, const GLchar *const *, GLenum) {}
void APIENTRY dk_BeginTransformFeedback(GLenum) {}
void APIENTRY dk_EndTransformFeedback() {}

// ---- draws
// deko3d sends the colour's destination factor as the alpha's too (dkCmdBufBindBlendStates, its source and both libraries). A blended
// draw whose two differ goes twice instead: its alpha alone, with the alpha's factor in the colour's place and nothing else written, then
// its colour as it is. Not when the colour's factors read the target's alpha (the first pass would have changed it): those go once, as
// before, and are counted.
bool reads_dst_alpha(GLenum f) { return f == GL_DST_ALPHA || f == GL_ONE_MINUS_DST_ALPHA || f == GL_SRC_ALPHA_SATURATE; }
u64 n_alpha_split;
template <class Draw> void draw_blended(Draw draw) {
    const bool rgb = gs.mask[0] || gs.mask[1] || gs.mask[2];
    if (::dkgl_single_blend || !gs.blend || gs.logic || gs.bdst_a == gs.bdst || !gs.mask[3]) {
        draw();
        return;
    }
    n_alpha_split++;
    {  // each such blend once, for the log
        static std::vector<u64> seen;
        const u64 key = (u64)gs.bsrc << 48 ^ (u64)gs.bdst << 32 ^ (u64)gs.bsrc_a << 16 ^ gs.bdst_a ^ (u64)gs.beq << 20 ^ (u64)gs.beq_a << 40;
        if (seen.size() < 24 && std::find(seen.begin(), seen.end(), key) == seen.end()) {
            seen.push_back(key);
            LOG("[dk] a blend in two passes: colour %x %x (equation %x), alpha %x %x (equation %x), write mask %d%d%d%d, depth test %d write %d, stencil %d\n",
                (unsigned)gs.bsrc, (unsigned)gs.bdst, (unsigned)gs.beq, (unsigned)gs.bsrc_a, (unsigned)gs.bdst_a, (unsigned)gs.beq_a, (int)gs.mask[0],
                (int)gs.mask[1], (int)gs.mask[2], (int)gs.mask[3], (int)gs.depth_test, (int)gs.depth_mask, (int)gs.stencil_test);
        }
    }
    DkBlendState b;
    dkBlendStateDefaults(&b);
    dkBlendStateSetOps(&b, beq_of(gs.beq), beq_of(gs.beq_a));
    if (rgb && (reads_dst_alpha(gs.bsrc) || reads_dst_alpha(gs.bdst))) {
        // The colour reads the target's alpha (a background drawn behind what is there, say): the colour first, the alpha left as it
        // is, then the alpha over the same pixels: those whose depth the first pass wrote, if it wrote any.
        DkColorWriteState w;
        dkColorWriteStateDefaults(&w);
        dkColorWriteStateSetMask(&w, 0, (gs.mask[0] ? DkColorMask_R : 0) | (gs.mask[1] ? DkColorMask_G : 0) | (gs.mask[2] ? DkColorMask_B : 0));
        dkCmdBufBindColorWriteState(cmd, &w);
        draw();
        dkBlendStateSetFactors(&b, factor_of(gs.bsrc), factor_of(gs.bdst_a), factor_of(gs.bsrc_a), factor_of(gs.bdst_a));
        dkCmdBufBindBlendStates(cmd, 0, &b, 1);
        dkColorWriteStateSetMask(&w, 0, DkColorMask_A);
        dkCmdBufBindColorWriteState(cmd, &w);
        const bool wrote_depth = gs.depth_test && gs.depth_mask;
        const bool wrote_stencil = gs.stencil_test && (gs.st_fail != GL_KEEP || gs.st_zfail != GL_KEEP || gs.st_zpass != GL_KEEP);
        DkDepthStencilState z;
        dkDepthStencilStateDefaults(&z);
        z.depthTestEnable = gs.depth_test;
        z.depthWriteEnable = false;
        z.depthCompareOp = wrote_depth ? DkCompareOp_Equal : cmp_of(gs.depth_func);
        z.stencilTestEnable = gs.stencil_test && !wrote_stencil;
        z.stencilFrontFailOp = z.stencilBackFailOp = DkStencilOp_Keep;
        z.stencilFrontDepthFailOp = z.stencilBackDepthFailOp = DkStencilOp_Keep;
        z.stencilFrontPassOp = z.stencilBackPassOp = DkStencilOp_Keep;
        z.stencilFrontCompareOp = z.stencilBackCompareOp = cmp_of(gs.st_func);
        dkCmdBufBindDepthStencilState(cmd, &z);
        draw();
        gs.dirty |= D_MASK | D_BLEND | D_DEPTH;
        return;
    }
    dkBlendStateSetFactors(&b, factor_of(gs.bsrc), factor_of(gs.bdst_a), factor_of(gs.bsrc_a), factor_of(gs.bdst_a));
    dkCmdBufBindBlendStates(cmd, 0, &b, 1);
    DkColorWriteState w;
    dkColorWriteStateDefaults(&w);
    dkColorWriteStateSetMask(&w, 0, DkColorMask_A);
    dkCmdBufBindColorWriteState(cmd, &w);
    if (rgb) {  // the alpha pass leaves depth and stencil as they are, for the colour pass to test against the same
        DkDepthStencilState z;
        dkDepthStencilStateDefaults(&z);
        z.depthTestEnable = gs.depth_test;
        z.depthWriteEnable = false;
        z.depthCompareOp = cmp_of(gs.depth_func);
        z.stencilTestEnable = gs.stencil_test;
        z.stencilFrontFailOp = z.stencilBackFailOp = DkStencilOp_Keep;
        z.stencilFrontDepthFailOp = z.stencilBackDepthFailOp = DkStencilOp_Keep;
        z.stencilFrontPassOp = z.stencilBackPassOp = DkStencilOp_Keep;
        z.stencilFrontCompareOp = z.stencilBackCompareOp = cmp_of(gs.st_func);
        dkCmdBufBindDepthStencilState(cmd, &z);
    }
    draw();
    if (rgb) {
        DkDepthStencilState z;
        dkDepthStencilStateDefaults(&z);
        z.depthTestEnable = gs.depth_test;
        z.depthWriteEnable = gs.depth_test && gs.depth_mask;
        z.depthCompareOp = cmp_of(gs.depth_func);
        z.stencilTestEnable = gs.stencil_test;
        z.stencilFrontFailOp = z.stencilBackFailOp = sop_of(gs.st_fail);
        z.stencilFrontDepthFailOp = z.stencilBackDepthFailOp = sop_of(gs.st_zfail);
        z.stencilFrontPassOp = z.stencilBackPassOp = sop_of(gs.st_zpass);
        z.stencilFrontCompareOp = z.stencilBackCompareOp = cmp_of(gs.st_func);
        dkCmdBufBindDepthStencilState(cmd, &z);
        dkBlendStateSetFactors(&b, factor_of(gs.bsrc), factor_of(gs.bdst), factor_of(gs.bsrc_a), factor_of(gs.bdst_a));
        dkCmdBufBindBlendStates(cmd, 0, &b, 1);
        dkColorWriteStateSetMask(&w, 0, (gs.mask[0] ? DkColorMask_R : 0) | (gs.mask[1] ? DkColorMask_G : 0) | (gs.mask[2] ? DkColorMask_B : 0));
        dkCmdBufBindColorWriteState(cmd, &w);
        draw();
    }
    gs.dirty |= D_MASK | D_BLEND;  // the next draw's own
}

DkPrimitive prim_of(GLenum m) {
    return m == GL_TRIANGLE_STRIP ? DkPrimitive_TriangleStrip : m == GL_TRIANGLE_FAN ? DkPrimitive_TriangleFan : m == GL_POINTS ? DkPrimitive_Points
           : DkPrimitive_Triangles;
}
// a draw, for the trace: the shaders, the targets, the buffers each attribute reads, the blocks and the textures
void trace_draw(const char *kind, GLsizei count, DkGpuAddr index_addr, GLint base) {
    const bool ev = g_frame >= (u64)ev_from && g_frame < (u64)ev_to;
    if ((!trace && !ev) || trace_reported) return;
    char at[400] = "";
    int n = 0;
    if (Vao *va = vaos.get(gs.vao))
        for (u32 i = 0; i < 16 && n < 340; i++) {
            Buffer *b = va->a[i].enabled ? buffers.get(va->a[i].buf) : nullptr;
            if (b && va->a[i].ptr < b->size)
                n += snprintf(at + n, sizeof at - n, " a%u=%010llx+%x/%u", i, (unsigned long long)b->gpu, (unsigned)va->a[i].ptr, va->a[i].stride);
        }
    const ShaderEnt *vs = nullptr, *fs = nullptr;
    if (Program *p = programs.get(gs.program)) vs = p->st[0], fs = p->st[1];
    else if (Pipeline *pl = pipelines.get(gs.pipeline)) {
        if (Program *a = programs.get(pl->prog[0])) vs = a->st[0];
        if (Program *b = programs.get(pl->prog[1])) fs = b->st[1];
    }
    Tex *c = fbo_color(gs.draw_fbo), *d = fbo_depth(gs.draw_fbo);
    trace_op("%s of %d (base %d, indices at %010llx), shaders v_%016llx f_%016llx, into colour %ux%u depth %ux%u (framebuffer %u), viewport %d %d %d "
             "%d, attributes:%s; constants at %010llx; blocks %010llx+%x %010llx+%x %010llx+%x; textures %u %u %u, 8: %u %u %u %u",
             kind, (int)count, (int)base, (unsigned long long)index_addr, (unsigned long long)(vs ? vs->hash : 0), (unsigned long long)(fs ? fs->hash : 0),
             c ? c->w : 0, c ? c->h : 0, d ? d->w : 0, d ? d->h : 0, gs.draw_fbo, gs.vp[0], gs.vp[1], gs.vp[2], gs.vp[3], at,
             (unsigned long long)(scratch.gpu + gs.const_off), (unsigned long long)gs.ubo[0].addr, gs.ubo[0].size, (unsigned long long)gs.ubo[1].addr,
             gs.ubo[1].size, (unsigned long long)gs.ubo[2].addr, gs.ubo[2].size, gs.tex[0], gs.tex[1], gs.tex[2], gs.tex[8], gs.tex[9], gs.tex[10],
             gs.tex[11]);
    if (ev)
        EV("[full %llu] %s; blend %d (%x %x %x %x) depth %d stencil %d scissor %d cull %d; samplers %u %u %u\n", (unsigned long long)n_draws, trace_text, (int)gs.blend,
           (unsigned)gs.bsrc, (unsigned)gs.bdst, (unsigned)gs.bsrc_a, (unsigned)gs.bdst_a, (int)gs.depth_test, (int)gs.stencil_test, (int)gs.scissor, (int)gs.cull,
           gs.samp[0], gs.samp[1], gs.samp[2]);
}
void APIENTRY dk_DrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (count <= 0 || !apply()) return;
    trace_draw("a draw", count, 0, first);
    // Drawn with indices all the same, the indices 0, 1, 2...: deko3d's indexed draw sets the base vertex itself each time, its draw
    // without indices takes whatever the last draw left there. Kirby's draws without indices (its 2D, its particles) were the ones
    // that came out wrong, at random, after its models' indexed ones (console, 2026-11-23 and 24).
    static DkMemBlock seq;
    static bool seq_tried;
    if (!seq_tried) {
        seq_tried = true;
        seq = make_block(65536 * 2, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "the indices 0, 1, 2...");
        if (seq) {
            u16 *v = (u16 *)dkMemBlockGetCpuAddr(seq);
            for (u32 i = 0; i < 65536; i++) v[i] = (u16)i;
        }
    }
    if (seq && first >= 0 && (u32)first + (u32)count <= 65536) {
        dkCmdBufBindIdxBuffer(cmd, DkIdxFormat_Uint16, dkMemBlockGetGpuAddr(seq));
        draw_blended([&] { dkCmdBufDrawIndexed(cmd, prim_of(mode), count, 1, first, 0, 0); });
    } else
        draw_blended([&] { dkCmdBufDraw(cmd, prim_of(mode), count, 1, first, 0); });
    n_draws++, draws_in_list++;
    trace_check();
}
// The base vertex goes into where each vertex array starts, never to deko3d: its draw macro, done with a draw whose base isn't 0,
// "resets" the base vertex register by writing the register's own number into it (draw.mme: DrawBaseVertex'0 to addr'mem), and
// every draw without indices after that read its vertices that far past its arrays. gl_backend.cpp's indexed draws all have a base
// (minus their first vertex), so Kirby's 2D and particles, drawn without indices after its models, had letters and quads missing
// or flat, different ones each frame; a screen with no models before them was whole (console, 2026-11-23).
void APIENTRY dk_DrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices, GLint base) {
    if (count <= 0) return;
    if (base != base_shift) base_shift = base, gs.dirty |= D_VERTEX;
    const bool ok = apply();
    if (base_shift) base_shift = 0, gs.dirty |= D_VERTEX;  // (the next draw's arrays start where they start)
    if (!ok) return;
    base = 0;
    Vao *v = vaos.get(gs.vao);
    Buffer *b = v ? buffers.get(v->ibo) : nullptr;
    if (!b || !b->cpu) return;
    dkCmdBufBindIdxBuffer(cmd, type == GL_UNSIGNED_BYTE ? DkIdxFormat_Uint8 : type == GL_UNSIGNED_SHORT ? DkIdxFormat_Uint16 : DkIdxFormat_Uint32,
                          b->gpu + (uintptr_t)indices);
    trace_draw(type == GL_UNSIGNED_BYTE ? "an indexed draw (8-bit)" : type == GL_UNSIGNED_SHORT ? "an indexed draw (16-bit)" : "an indexed draw (32-bit)",
               count, b->gpu + (uintptr_t)indices, base);
    EV("draw %llu indexed %d (type %x), fbo %u, pipeline %u program %u, tex %u %u %u\n", (unsigned long long)n_draws, (int)count, (unsigned)type, gs.draw_fbo, gs.pipeline, gs.program,
       gs.tex[0], gs.tex[1], gs.tex[2]);
    draw_blended([&] { dkCmdBufDrawIndexed(cmd, prim_of(mode), count, 1, 0, base, 0); });
    n_draws++, draws_in_list++;
    trace_check();
}
void APIENTRY dk_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) { dk_DrawElementsBaseVertex(mode, count, type, indices, 0); }

}  // namespace
extern "C" void dkgl_wait(void) {
    if (draws_in_list) submit(true);
}
// (the test) a storage buffer for the vertex stage, slot 0, zeroed: what a check shader writes there, read after dkgl_wait
extern "C" void *dkgl_vertex_storage(unsigned bytes) {
    const u32 off = scratch.take(bytes, 256);
    memset(scratch.cpu + off, 0, bytes);
    dkCmdBufBindStorageBuffer(cmd, DkStage_Vertex, 0, scratch.gpu + off, bytes);
    return scratch.cpu + off;
}
// (the test) a shader the card doesn't have, compiled now: dkgl_compile_inline around one glCreateShaderProgramv
extern "C" void dkgl_set_compile_inline(int on) { ::dkgl_compile_inline = on; }
// (the vertex compare) switches of uam's Maxwell scheduling for the compiles until it's called with 0 (uam_lib.cpp's uam_set_test), set
// under the compile lock; only once the console's compiler passed its check (the check compiles with none)
extern "C" void uam_set_test(int flags);
extern "C" int dkgl_uam_test(int flags) {
    std::lock_guard<std::mutex> lk(uam_mu);
    if (flags && uam_state != 1) return 0;
    uam_set_test(flags);
    return 1;
}
// the shaders the console is compiling while the game runs: how many wait (the one being compiled included), and how many it has made
// so far (refused ones too): gl_backend.cpp's gl_runtime_shaders, for the frontend's bar
extern "C" void dkgl_compile_status(unsigned *waiting, unsigned *made) {
    {
        std::lock_guard<std::mutex> lk(cj_mutex);
        *waiting = (unsigned)cj_queued.size();
    }
    *made = cj_compiled + cj_bad;
}
// gl_backend.cpp's shader_wait (2026-12-08), for a shader find_shader gave to the compile thread, by its name (its text's hash).
// 1: the thread still has it; 2: compiled, and loaded when it is asked for again; 0: neither (it failed, or was never given)
extern "C" int dkgl_shader_pending(unsigned long long hash, int vertex) {
    const u64 key = hash ^ (vertex ? 0x7600000000000000ull : 0);
    std::lock_guard<std::mutex> lk(cj_mutex);
    return cj_bytes.count(key) ? 2 : cj_queued.count(key) ? 1 : 0;
}
// its turn next with the compile thread, and waited for, us microseconds at most. 1: compiled (asked for again, it is loaded)
extern "C" int dkgl_compile_wait(unsigned long long hash, int vertex, unsigned us) {
    const u64 key = hash ^ (vertex ? 0x7600000000000000ull : 0), t0 = armTicksToNs(armGetSystemTick());
    for (bool first = true;; first = false) {
        {
            std::lock_guard<std::mutex> lk(cj_mutex);
            if (cj_bytes.count(key)) return 1;
            if (!cj_queued.count(key)) return 0;
            if (first)
                for (auto j = cj_queue.begin(); j != cj_queue.end(); ++j)
                    if (j->key == key) {
                        CompileJob job = std::move(*j);
                        cj_queue.erase(j);
                        cj_queue.push_front(std::move(job));
                        break;
                    }
        }
        if (armTicksToNs(armGetSystemTick()) - t0 >= (u64)us * 1000) return 0;
        svcSleepThread(250000);
    }
}
namespace {
// ---- fences
GLsync APIENTRY dk_FenceSync(GLenum, GLbitfield) {
    Sync *s = new Sync();
    memset(&s->fence, 0, sizeof s->fence);
    dkCmdBufSignalFence(cmd, &s->fence, false);
    s->serial = submit_serial;
    return (GLsync)s;
}
GLenum APIENTRY dk_ClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    Sync *s = (Sync *)sync;
    if (!s) return GL_ALREADY_SIGNALED;
    if (s->serial >= submit_serial) {  // its list hasn't gone to the GPU
        if (!(flags & GL_SYNC_FLUSH_COMMANDS_BIT)) return GL_TIMEOUT_EXPIRED;
        submit(false);
    }
    return dkFenceWait(&s->fence, (s64)timeout) == DkResult_Success ? GL_ALREADY_SIGNALED : GL_TIMEOUT_EXPIRED;
}
void APIENTRY dk_DeleteSync(GLsync sync) { delete (Sync *)sync; }

// ---- questions
void APIENTRY dk_GetIntegerv(GLenum pname, GLint *out) {
    switch (pname) {
    case GL_MAJOR_VERSION: *out = 4; break;
    case GL_MINOR_VERSION: *out = 6; break;
    case GL_NUM_EXTENSIONS: *out = 1; break;
    case GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT: *out = DK_UNIFORM_BUF_ALIGNMENT; break;
    case GL_VERTEX_ARRAY_BINDING: *out = (GLint)gs.vao; break;
    case GL_ACTIVE_TEXTURE: *out = (GLint)(GL_TEXTURE0 + gs.unit); break;
    default: *out = 0; break;
    }
}
const GLubyte *APIENTRY dk_GetString(GLenum name) {
    return (const GLubyte *)(name == GL_RENDERER ? "deko3d (dkgl)" : name == GL_VERSION ? "4.6 dkgl" : name == GL_VENDOR ? "3ds-nx" : "");
}
const GLubyte *APIENTRY dk_GetStringi(GLenum, GLuint) { return (const GLubyte *)"GL_ARB_buffer_storage"; }
void APIENTRY dk_GetProgramBinary(GLuint, GLsizei, GLsizei *len, GLenum *, void *) {
    if (len) *len = 0;
}

// ---------------------------------------------------------------- the device, made and shown
void read_knobs() {
    FILE *f = fopen("sdmc:/3ds-nx/dkgl.txt", "r");
    if (!f) return;
    char line[128], key[32];
    int v;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, " %31[a-z_] = %d", key, &v) == 2) {
            if (!strcmp(key, "flip_winding")) flip_winding = v;
            else if (!strcmp(key, "flip_present")) flip_present = v;
            else if (!strcmp(key, "lsfg")) lsfg_want = v;
            else if (!strcmp(key, "list_draws")) list_limit = (u32)std::clamp(v, 16, 4000);
            else if (!strcmp(key, "trace")) trace = v;
            else if (!strcmp(key, "depth_clamp")) depth_clamp = v;
            else if (!strcmp(key, "unroll_loops")) ::dkgl_unroll_loops = v;
            else if (!strcmp(key, "test")) ::dkgl_test = v;
            else if (!strcmp(key, "cpu_floats")) ::dkgl_cpu_floats = v;
            else if (!strcmp(key, "compile")) ::dkgl_compile_here = v;
            else if (!strcmp(key, "ev_from")) ev_from = v;
            else if (!strcmp(key, "sync_pool")) sync_pool = v;
            else if (!strcmp(key, "sync_lo")) sync_lo = v;
            else if (!strcmp(key, "bsync")) bsync = v;
            else if (!strcmp(key, "sk_lo")) sk_lo = v;
            else if (!strcmp(key, "sk_hi")) sk_hi = v;
            else if (!strcmp(key, "l2")) l2 = v;
            else if (!strcmp(key, "bar_lo")) bar_lo = v;
            else if (!strcmp(key, "bar_at")) bar_at = v;
            else if (!strcmp(key, "bar_hi")) bar_hi = v;
            else if (!strcmp(key, "barrier_all")) barrier_all = v;
            else if (!strcmp(key, "sync_hi")) sync_hi = v;
            else if (!strcmp(key, "sync_shader")) sync_shader = v;
            else if (!strcmp(key, "sync_tex")) sync_tex = v;
            else if (!strcmp(key, "ev_to")) ev_to = v;
        }
    fclose(f);
    LOG("[dk] dkgl.txt: flip_winding %d, flip_present %d, %u draws a list, trace %d\n", flip_winding, flip_present, list_limit, trace);
}

bool dk_start() {
    if (dk_ready) return true;
    mkdir(k_shader_dir, 0777);
    read_knobs();
    own_compiler_folder();
    if (trace < 0) {
        trace = 0;
        if (FILE *t = fopen(TRACE_FLAG, "r")) {
            fclose(t);
            remove(TRACE_FLAG);
            trace = 1;
            LOG("[dk] the GPU refused something in the last start: this one runs with the trace on (slow), to name the operation\n");
        }
    }
    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.cbDebug = dk_error;
    dm.flags = DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginLowerLeft;
    dev = dkDeviceCreate(&dm);
    if (!dev) return false;
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, dev);
    qm.flags = DkQueueFlags_Graphics;
    queue = dkQueueCreate(&qm);
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, dev);
    cm.cbAddMem = cmd_more;
    cmd = dkCmdBufCreate(&cm);
    cmd_mem = make_block(CMD_SLICES * CMD_SLICE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "command memory");
    desc_mem = make_block(MAX_IMAGE_DESC * sizeof(DkImageDescriptor) + MAX_SAMPLER_DESC * sizeof(DkSamplerDescriptor),
                          DkMemBlockFlags_CpuUncached | (l2 & 4 ? DkMemBlockFlags_GpuUncached : DkMemBlockFlags_GpuCached), "descriptors");
    readback_mem = make_block(READBACK_SIZE, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, "read-backs");
    if (!queue || !cmd || !cmd_mem || !desc_mem || !readback_mem) return false;
    image_desc = (DkImageDescriptor *)dkMemBlockGetCpuAddr(desc_mem);
    sampler_desc = (DkSamplerDescriptor *)((u8 *)image_desc + MAX_IMAGE_DESC * sizeof(DkImageDescriptor));
    if (bsync & 16) memset(image_desc, 0, dkMemBlockGetSize(desc_mem));
    image_desc_gpu = dkMemBlockGetGpuAddr(desc_mem);
    sampler_desc_gpu = image_desc_gpu + MAX_IMAGE_DESC * sizeof(DkImageDescriptor);
    stage.init(24u << 20, "the upload ring");
    scratch.init(8u << 20, "the scratch ring");
    if (!stage.block || !scratch.block) return false;
    slice_now = CMD_SLICES - 1;
    begin_list();
    dkCmdBufBindImageDescriptorSet(cmd, image_desc_gpu, MAX_IMAGE_DESC);
    dkCmdBufBindSamplerDescriptorSet(cmd, sampler_desc_gpu, MAX_SAMPLER_DESC);
    for (auto &c : gs.attr_const) c[0] = c[1] = c[2] = 0, c[3] = 1;

    // descriptor 0 of each: a black texel and a plain sampler, for a unit with nothing bound
    write_sampler(0, GL_NEAREST, GL_NEAREST, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, 0, 0, 0);
    const GLuint black = texs.make();
    tex_storage(*texs.get(black), false, 4, 4, 1);
    {
        Tex &b = *texs.get(black);
        const u32 zero[16] = {};
        upload_color(b, 0, 0, 0, 4, 4, zero);
        const DkImageView v = view_of(b);
        dkImageDescriptorInitialize(&image_desc[0], &v, false, false);
    }
    window_tex = texs.make();
    tex_storage(*texs.get(window_tex), false, WIN_W, WIN_H, 1);
    dk_ready = true;
    LOG("[dk] deko3d device made: %u MB of command memory, %u MB for uploads; trace %s\n", CMD_SLICES * CMD_SLICE >> 20, stage.size >> 20,
        trace ? "on (every operation waited for: slow; trace = 0 in sdmc:/3ds-nx/dkgl.txt turns it off)" : "off");
    return true;
}

bool dk_window(void *native_window) {
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = WIN_W, lm.dimensions[1] = WIN_H;
    DkImageLayout layout;
    dkImageLayoutInitialize(&layout, &lm);
    const u32 size = align_up((u32)dkImageLayoutGetSize(&layout), std::max<u32>(dkImageLayoutGetAlignment(&layout), 0x1000));
    swap_mem = make_block(SWAP_IMAGES * size, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, "the display's images");
    if (!swap_mem) return false;
    const DkImage *imgs[SWAP_IMAGES];
    for (int i = 0; i < SWAP_IMAGES; i++) {
        dkImageInitialize(&swap_img[i], &layout, swap_mem, i * size);
        imgs[i] = &swap_img[i];
    }
    DkSwapchainMaker sm;
    dkSwapchainMakerDefaults(&sm, dev, native_window, imgs, SWAP_IMAGES);
    swapchain = dkSwapchainCreate(&sm);
    if (!swapchain) return false;
    dkSwapchainSetSwapInterval(swapchain, swap_interval);
    return true;
}

// Frame generation (lsfg = 1 in sdmc:/3ds-nx/dkgl.txt; port/switch/dk_lsfg.cpp, third_party/lsfg-deko3d): a picture made between each
// two of the game's, by compute shaders the PC took from the user's own Lossless.dll (tools/switch/lsfg_prepare.cpp; their folder is
// named in sdmc:/3ds-nx/lsfg/lsfg.txt). The window's image goes into the generator's history; the picture it makes is shown for one
// refresh of the display and the game's own for the next, so the game's pictures are shown at half the display's rate.
static std::unique_ptr<DkLsfg> lsfg;
static bool lsfg_tried;
static u64 lsfg_made, lsfg_plain, lsfg_ns;



extern "C" void dk_lsfg_note(const char *text) {
    LOG("[lsfg] %s\n", text);
    rt_log_sync();
}

static void lsfg_start() {
    lsfg_tried = true;
    dk_lsfg_note("asked for: starting");
    char dir[160] = "", line[200];
    int performance = 1, flow = 4;
    if (FILE *f = fopen("sdmc:/3ds-nx/lsfg/lsfg.txt", "r")) {
        while (fgets(line, sizeof line, f)) {
            char v[160];
            if (sscanf(line, "dir = %159s", v) == 1) snprintf(dir, sizeof dir, "%s", v);
            sscanf(line, "performance = %d", &performance);
            sscanf(line, "flow = %d", &flow);
        }
        fclose(f);
    }
    if (!dir[0]) {
        LOG("[lsfg] asked for, but sdmc:/3ds-nx/lsfg/lsfg.txt names no folder of shaders: off\n");
        return;
    }
    const std::string path = std::string("sdmc:/3ds-nx/lsfg/") + dir;
    std::string error;
    submit(true);
    lsfg = DkLsfg::create(dev, WIN_W, WIN_H, performance != 0, (unsigned)flow, path.c_str(), error);
    if (!lsfg) {
        LOG("[lsfg] not started: %s (%s)\n", error.c_str(), path.c_str());
        return;
    }
    dkSwapchainSetSwapInterval(swapchain, 1);
    LOG("[lsfg] frame generation on: %dx%d, %s, flow at 1/%d, shaders from %s\n", WIN_W, WIN_H, performance ? "performance" : "quality", flow,
        path.c_str());
}

// one image shown: copied to the display's next image and presented (its own list)
static void lsfg_show(const DkImage *img, bool last) {
    const int slot = dkQueueAcquireImage(queue, swapchain);
    DkImageView sv, dv;
    dkImageViewDefaults(&sv, img);
    dkImageViewDefaults(&dv, &swap_img[slot]);
    const DkImageRect r{0, 0, 0, WIN_W, WIN_H, 1};
    dkCmdBufBlitImage(cmd, &sv, &r, &dv, &r, 0, 0);
    if (last) {
        FrameFence &ff = frame_fence[frame_fence_now];
        if (ff.active) dkFenceWait(&ff.fence, -1), release_up_to(ff.serial);
        dkCmdBufSignalFence(cmd, &ff.fence, false);
        ff.serial = submit_serial, ff.active = true;
        frame_fence_now = (frame_fence_now + 1) % FRAME_FENCES;
    }
    submit(false);
    dkQueuePresentImage(queue, swapchain, slot);
}

// the window's image through the generator; false if it can't (the plain copy follows)
static bool lsfg_swap(Tex *win) {
    const u64 t0 = armGetSystemTick();
    DkImageView dv;
    dkImageViewDefaults(&dv, lsfg->input());
    const DkImageView sv = view_of(*win);
    const DkImageRect r{0, 0, 0, WIN_W, WIN_H, 1};
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, 0);
    dkCmdBufBlitImage(cmd, &sv, &r, &dv, &r, flip_present ? DkBlitFlag_FlipY : 0, 0);
    const DkImage *generated = nullptr, *original = nullptr;
    std::string error;
    const bool ok = lsfg->record(cmd, generated, original, error);
    // (the generator bound its own descriptor sets: this file's back, for the draws after)
    dkCmdBufBindImageDescriptorSet(cmd, image_desc_gpu, MAX_IMAGE_DESC);
    dkCmdBufBindSamplerDescriptorSet(cmd, sampler_desc_gpu, MAX_SAMPLER_DESC);
    if (!ok) {
        LOG("[lsfg] stopped: %s\n", error.c_str());
        submit(true);
        lsfg.reset();
        dkSwapchainSetSwapInterval(swapchain, swap_interval);
        return false;
    }
    if (generated) lsfg_show(generated, false), lsfg_made++;
    else lsfg_plain++;
    lsfg_show(original, true);
    lsfg_ns += armTicksToNs(armGetSystemTick() - t0);
    return true;
}

void dk_swap() {
    Tex *win = texs.get(window_tex);
    if (!lsfg_tried && !lsfg_want) {  // (or for this game alone: a file named lsfg in its folder of saves)
        struct stat st;
        if (!stat((::kernel::save_root() + "/lsfg").c_str(), &st)) lsfg_want = 1;
        else lsfg_tried = true;
    }
    if (lsfg_want && !lsfg_tried) lsfg_start();
    if (lsfg && lsfg_swap(win)) {
        for (auto &f : frame_fence)
            if (f.active && dkFenceWait(&f.fence, 0) == DkResult_Success) release_up_to(f.serial), f.active = false;
        gs.dirty |= D_RT;
        static u64 n;
        if (++n % 300 == 0) {
            LOG("[lsfg] last 300 of the game's pictures: %llu with one made between, %llu alone; %llu ms each to record and show\n",
                (unsigned long long)lsfg_made, (unsigned long long)lsfg_plain, (unsigned long long)(lsfg_ns / 300 / 1000000));
            lsfg_made = lsfg_plain = lsfg_ns = 0;
        }
        return;
    }
    const int slot = dkQueueAcquireImage(queue, swapchain);
    DkImageView dv;
    dkImageViewDefaults(&dv, &swap_img[slot]);
    const DkImageView sv = view_of(*win);
    const DkImageRect r{0, 0, 0, WIN_W, WIN_H, 1};
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, 0);
    trace_op("the copy of the window's image to the display's image %d", slot);
    dkCmdBufBlitImage(cmd, &sv, &r, &dv, &r, flip_present ? DkBlitFlag_FlipY : 0, 0);
    trace_check();
    // this frame's fence: what was deleted during it is freed when the GPU has passed it
    FrameFence &ff = frame_fence[frame_fence_now];
    if (ff.active) dkFenceWait(&ff.fence, -1), release_up_to(ff.serial);
    dkCmdBufSignalFence(cmd, &ff.fence, false);
    ff.serial = submit_serial, ff.active = true;
    frame_fence_now = (frame_fence_now + 1) % FRAME_FENCES;
    submit(false);
    static bool refused;
    if (!refused && dkQueueIsInErrorState(queue)) {
        refused = true;
        trace_next_start();
        fault_scan();
        LOG("[dk] the GPU's queue is in its error state: the next start runs with the trace on, to name the operation\n");
    }
    dkQueuePresentImage(queue, swapchain, slot);
    for (auto &f : frame_fence)
        if (f.active && dkFenceWait(&f.fence, 0) == DkResult_Success) release_up_to(f.serial), f.active = false;
    gs.dirty |= D_RT;
    static u64 frames;
    if (++frames % 600 == 0) {
        LOG("[dk] last 600 frames: %llu draws (%llu skipped), %llu lists, %llu waits for the GPU, %llu barriers; shaders %u loaded, %u not "
            "compiled yet; %zu image pools; %llu blend states with an alpha destination factor of their own (deko3d uses the colour's)\n",
            (unsigned long long)n_draws, (unsigned long long)n_skipped, (unsigned long long)n_submits, (unsigned long long)n_waits,
            (unsigned long long)n_barriers, shaders_loaded, shaders_missing, pools.size(), (unsigned long long)(n_alpha_dst - std::min(n_alpha_dst, n_alpha_split)));
        if (cj_compiled || cj_bad) {
            size_t waiting;
            {
                std::lock_guard<std::mutex> lk(cj_mutex);
                waiting = cj_queue.size();
            }
            LOG("[dk] compiled here so far: %u shaders (%u refused), %llu ms in all (%llu ms each); %zu waiting\n", cj_compiled.load(),
                cj_bad.load(), (unsigned long long)(cj_ns / 1000000), (unsigned long long)(cj_ns / 1000000 / std::max<u32>(1, cj_compiled + cj_bad)),
                waiting);
        }
        if (n_noimg || n_storage_failed)
            LOG("[dk] textures: %llu bound to a draw without an image, %llu images that couldn't be made\n",(unsigned long long)n_noimg,
                (unsigned long long)n_storage_failed);
        n_noimg = 0;
        n_draws = n_skipped = n_submits = n_waits = n_barriers = n_alpha_dst = n_alpha_split = 0;
    }
}
}  // namespace

// ---------------------------------------------------------------- glad's and EGL's names
extern "C" {
int gladLoadGL(void) { return 1; }

PFNGLENABLEPROC glad_glEnable = dk_Enable;
PFNGLDISABLEPROC glad_glDisable = dk_Disable;
PFNGLVIEWPORTPROC glad_glViewport = dk_Viewport;
PFNGLSCISSORPROC glad_glScissor = dk_Scissor;
PFNGLCOLORMASKPROC glad_glColorMask = dk_ColorMask;
PFNGLDEPTHMASKPROC glad_glDepthMask = dk_DepthMask;
PFNGLDEPTHFUNCPROC glad_glDepthFunc = dk_DepthFunc;
PFNGLSTENCILMASKPROC glad_glStencilMask = dk_StencilMask;
PFNGLSTENCILFUNCPROC glad_glStencilFunc = dk_StencilFunc;
PFNGLSTENCILOPPROC glad_glStencilOp = dk_StencilOp;
PFNGLCULLFACEPROC glad_glCullFace = dk_CullFace;
PFNGLFRONTFACEPROC glad_glFrontFace = dk_FrontFace;
PFNGLLOGICOPPROC glad_glLogicOp = dk_LogicOp;
PFNGLBLENDFUNCSEPARATEPROC glad_glBlendFuncSeparate = dk_BlendFuncSeparate;
PFNGLBLENDEQUATIONSEPARATEPROC glad_glBlendEquationSeparate = dk_BlendEquationSeparate;
PFNGLBLENDEQUATIONPROC glad_glBlendEquation = dk_BlendEquation;
PFNGLBLENDCOLORPROC glad_glBlendColor = dk_BlendColor;
PFNGLCLEARCOLORPROC glad_glClearColor = dk_ClearColor;
PFNGLCLEARPROC glad_glClear = dk_Clear;
PFNGLCLEARBUFFERFVPROC glad_glClearBufferfv = dk_ClearBufferfv;
PFNGLCLEARBUFFERFIPROC glad_glClearBufferfi = dk_ClearBufferfi;
PFNGLPIXELSTOREIPROC glad_glPixelStorei = dk_PixelStorei;
PFNGLDRAWBUFFERPROC glad_glDrawBuffer = dk_DrawBuffer;
PFNGLREADBUFFERPROC glad_glReadBuffer = dk_ReadBuffer;
PFNGLGETERRORPROC glad_glGetError = dk_GetError;
PFNGLGENTEXTURESPROC glad_glGenTextures = dk_GenTextures;
PFNGLDELETETEXTURESPROC glad_glDeleteTextures = dk_DeleteTextures;
PFNGLACTIVETEXTUREPROC glad_glActiveTexture = dk_ActiveTexture;
PFNGLBINDTEXTUREPROC glad_glBindTexture = dk_BindTexture;
PFNGLBINDSAMPLERPROC glad_glBindSampler = dk_BindSampler;
PFNGLTEXPARAMETERIPROC glad_glTexParameteri = dk_TexParameteri;
PFNGLTEXSTORAGE2DPROC glad_glTexStorage2D = dk_TexStorage2D;
PFNGLTEXSUBIMAGE2DPROC glad_glTexSubImage2D = dk_TexSubImage2D;
PFNGLTEXIMAGE2DPROC glad_glTexImage2D = dk_TexImage2D;
PFNGLCOPYIMAGESUBDATAPROC glad_glCopyImageSubData = dk_CopyImageSubData;
PFNGLGENSAMPLERSPROC glad_glGenSamplers = dk_GenSamplers;
PFNGLDELETESAMPLERSPROC glad_glDeleteSamplers = dk_DeleteSamplers;
PFNGLSAMPLERPARAMETERIPROC glad_glSamplerParameteri = dk_SamplerParameteri;
PFNGLSAMPLERPARAMETERFPROC glad_glSamplerParameterf = dk_SamplerParameterf;
PFNGLGENFRAMEBUFFERSPROC glad_glGenFramebuffers = dk_GenFramebuffers;
PFNGLDELETEFRAMEBUFFERSPROC glad_glDeleteFramebuffers = dk_DeleteFramebuffers;
PFNGLBINDFRAMEBUFFERPROC glad_glBindFramebuffer = dk_BindFramebuffer;
PFNGLFRAMEBUFFERTEXTURE2DPROC glad_glFramebufferTexture2D = dk_FramebufferTexture2D;
PFNGLCHECKFRAMEBUFFERSTATUSPROC glad_glCheckFramebufferStatus = dk_CheckFramebufferStatus;
PFNGLBLITFRAMEBUFFERPROC glad_glBlitFramebuffer = dk_BlitFramebuffer;
PFNGLREADPIXELSPROC glad_glReadPixels = dk_ReadPixels;
PFNGLGENBUFFERSPROC glad_glGenBuffers = dk_GenBuffers;
PFNGLDELETEBUFFERSPROC glad_glDeleteBuffers = dk_DeleteBuffers;
PFNGLBINDBUFFERPROC glad_glBindBuffer = dk_BindBuffer;
PFNGLBUFFERDATAPROC glad_glBufferData = dk_BufferData;
PFNGLMAPBUFFERRANGEPROC glad_glMapBufferRange = dk_MapBufferRange;
PFNGLBINDBUFFERRANGEPROC glad_glBindBufferRange = dk_BindBufferRange;
PFNGLBINDBUFFERBASEPROC glad_glBindBufferBase = dk_BindBufferBase;
PFNGLGETBUFFERSUBDATAPROC glad_glGetBufferSubData = dk_GetBufferSubData;
PFNGLGENVERTEXARRAYSPROC glad_glGenVertexArrays = dk_GenVertexArrays;
PFNGLBINDVERTEXARRAYPROC glad_glBindVertexArray = dk_BindVertexArray;
PFNGLENABLEVERTEXATTRIBARRAYPROC glad_glEnableVertexAttribArray = dk_EnableVertexAttribArray;
PFNGLDISABLEVERTEXATTRIBARRAYPROC glad_glDisableVertexAttribArray = dk_DisableVertexAttribArray;
PFNGLVERTEXATTRIBPOINTERPROC glad_glVertexAttribPointer = dk_VertexAttribPointer;
PFNGLVERTEXATTRIB4FVPROC glad_glVertexAttrib4fv = dk_VertexAttrib4fv;
PFNGLCREATESHADERPROC glad_glCreateShader = dk_CreateShader;
PFNGLSHADERSOURCEPROC glad_glShaderSource = dk_ShaderSource;
PFNGLCOMPILESHADERPROC glad_glCompileShader = dk_CompileShader;
PFNGLGETSHADERIVPROC glad_glGetShaderiv = dk_GetShaderiv;
PFNGLGETSHADERINFOLOGPROC glad_glGetShaderInfoLog = dk_GetShaderInfoLog;
PFNGLDELETESHADERPROC glad_glDeleteShader = dk_DeleteShader;
PFNGLCREATEPROGRAMPROC glad_glCreateProgram = dk_CreateProgram;
PFNGLATTACHSHADERPROC glad_glAttachShader = dk_AttachShader;
PFNGLLINKPROGRAMPROC glad_glLinkProgram = dk_LinkProgram;
PFNGLCREATESHADERPROGRAMVPROC glad_glCreateShaderProgramv = dk_CreateShaderProgramv;
// (only gl_backend.cpp's compile thread asks these, and with deko3d it never starts: async_start)
static GLboolean dk_IsProgram(GLuint p) { return p != 0; }
static GLint dk_GetUniformLocation(GLuint, const GLchar *) { return -1; }
PFNGLISPROGRAMPROC glad_glIsProgram = dk_IsProgram;
PFNGLGETUNIFORMLOCATIONPROC glad_glGetUniformLocation = dk_GetUniformLocation;
PFNGLGETPROGRAMIVPROC glad_glGetProgramiv = dk_GetProgramiv;
PFNGLGETPROGRAMINFOLOGPROC glad_glGetProgramInfoLog = dk_GetProgramInfoLog;
PFNGLDELETEPROGRAMPROC glad_glDeleteProgram = dk_DeleteProgram;
PFNGLUSEPROGRAMPROC glad_glUseProgram = dk_UseProgram;
PFNGLGENPROGRAMPIPELINESPROC glad_glGenProgramPipelines = dk_GenProgramPipelines;
PFNGLDELETEPROGRAMPIPELINESPROC glad_glDeleteProgramPipelines = dk_DeleteProgramPipelines;
PFNGLUSEPROGRAMSTAGESPROC glad_glUseProgramStages = dk_UseProgramStages;
PFNGLBINDPROGRAMPIPELINEPROC glad_glBindProgramPipeline = dk_BindProgramPipeline;
PFNGLTRANSFORMFEEDBACKVARYINGSPROC glad_glTransformFeedbackVaryings = dk_TransformFeedbackVaryings;
PFNGLBEGINTRANSFORMFEEDBACKPROC glad_glBeginTransformFeedback = dk_BeginTransformFeedback;
PFNGLENDTRANSFORMFEEDBACKPROC glad_glEndTransformFeedback = dk_EndTransformFeedback;
PFNGLDRAWARRAYSPROC glad_glDrawArrays = dk_DrawArrays;
PFNGLDRAWELEMENTSPROC glad_glDrawElements = dk_DrawElements;
PFNGLDRAWELEMENTSBASEVERTEXPROC glad_glDrawElementsBaseVertex = dk_DrawElementsBaseVertex;
PFNGLFENCESYNCPROC glad_glFenceSync = dk_FenceSync;
PFNGLCLIENTWAITSYNCPROC glad_glClientWaitSync = dk_ClientWaitSync;
PFNGLDELETESYNCPROC glad_glDeleteSync = dk_DeleteSync;
PFNGLGETINTEGERVPROC glad_glGetIntegerv = dk_GetIntegerv;
PFNGLGETSTRINGPROC glad_glGetString = dk_GetString;
PFNGLGETSTRINGIPROC glad_glGetStringi = dk_GetStringi;
PFNGLGETPROGRAMBINARYPROC glad_glGetProgramBinary = dk_GetProgramBinary;
PFNGLDEBUGMESSAGECALLBACKPROC glad_glDebugMessageCallback = nullptr;

EGLAPI EGLDisplay EGLAPIENTRY eglGetDisplay(EGLNativeDisplayType) { return (EGLDisplay)1; }
EGLAPI EGLBoolean EGLAPIENTRY eglInitialize(EGLDisplay, EGLint *major, EGLint *minor) {
    if (major) *major = 1;
    if (minor) *minor = 5;
    return dk_start() ? EGL_TRUE : EGL_FALSE;
}
EGLAPI EGLBoolean EGLAPIENTRY eglBindAPI(EGLenum) { return EGL_TRUE; }
EGLAPI const char *EGLAPIENTRY eglQueryString(EGLDisplay, EGLint name) { return name == EGL_VERSION ? "1.5 (dkgl: deko3d)" : ""; }
EGLAPI EGLBoolean EGLAPIENTRY eglChooseConfig(EGLDisplay, const EGLint *, EGLConfig *configs, EGLint, EGLint *n) {
    if (configs) configs[0] = (EGLConfig)1;
    if (n) *n = 1;
    return EGL_TRUE;
}
EGLAPI EGLContext EGLAPIENTRY eglCreateContext(EGLDisplay, EGLConfig, EGLContext, const EGLint *) { return (EGLContext)1; }
EGLAPI EGLSurface EGLAPIENTRY eglCreateWindowSurface(EGLDisplay, EGLConfig, EGLNativeWindowType win, const EGLint *) {
    return dk_window((void *)win) ? (EGLSurface)1 : EGL_NO_SURFACE;
}
EGLAPI EGLBoolean EGLAPIENTRY eglMakeCurrent(EGLDisplay, EGLSurface, EGLSurface, EGLContext) { return EGL_TRUE; }
EGLAPI EGLBoolean EGLAPIENTRY eglSwapInterval(EGLDisplay, EGLint interval) {
    swap_interval = interval;
    if (swapchain) dkSwapchainSetSwapInterval(swapchain, interval);
    return EGL_TRUE;
}
EGLAPI EGLBoolean EGLAPIENTRY eglSwapBuffers(EGLDisplay, EGLSurface) {
    dk_swap();
    return EGL_TRUE;
}
EGLAPI EGLint EGLAPIENTRY eglGetError(void) { return EGL_SUCCESS; }
EGLAPI __eglMustCastToProperFunctionPointerType EGLAPIENTRY eglGetProcAddress(const char *name) {
    return !strcmp(name, "glBufferStorage") ? (__eglMustCastToProperFunctionPointerType)dk_BufferStorage : nullptr;
}
}
#endif  // DKGL
