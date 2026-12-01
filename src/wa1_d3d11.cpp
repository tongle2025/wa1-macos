#include "wa1_d3d11.hpp"
#include "wa1_audio.hpp"
#include "wa1_host.hpp"
#include "wa1_macos_window.hpp"
#include "wa1_scheduler.hpp"
#include "wa1_shaders.hpp"
#include <winrecomp/win32_state.hpp>

#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#include <SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace wa1 {
namespace {

using wr::U32;
inline U32 arg(wr::Process& p, unsigned i) { return p.argument(i); }

inline void read_guest_bytes(wr::Process& q, U32 addr, std::uint8_t* dst, std::size_t len) {
    if (!addr || !dst || !len) return;
    q.memory.copy_out(addr, std::span<std::uint8_t>(dst, len));
}

struct InputElem {
    int loc = -1;
    int comps = 4;
    GLenum type = GL_FLOAT;
    bool normalized = false;
    bool bgra = false;
    U32 slot = 0;
    U32 offset = 0;
};

struct BlendStateData {
    bool enabled = false;
    U32 src_blend = 2;       // ONE
    U32 dst_blend = 1;       // ZERO
    U32 blend_op = 1;        // ADD
    U32 src_alpha = 2;       // ONE
    U32 dst_alpha = 1;       // ZERO
    U32 alpha_op = 1;        // ADD
    U32 write_mask = 0xF;
};

struct DepthStateData {
    bool depth_enable = false;
    bool depth_write = false;
    U32 depth_func = 2; // LESS
};

struct RasterStateData {
    U32 cull_mode = 1; // NONE
    bool front_ccw = false;
    bool scissor_enable = false;
};

struct SamplerData {
    U32 filter = 0x15; // LINEAR
    U32 addr_u = 3;    // CLAMP
    U32 addr_v = 3;    // CLAMP
};

struct ComObj {
    std::string kind;
    U32 guest_ptr = 0;
    U32 vtbl_ptr = 0;
    U32 refcount = 1;
    U32 width = 0;
    U32 height = 0;
    U32 format = 0;
    U32 byte_width = 0;
    U32 row_pitch = 0;
    U32 bind_flags = 0;
    U32 mapped_ptr = 0;
    U32 mapped_size = 0;
    U32 last_map_type = 0;
    bool gpu_dirty_for_cpu = false; // set by CopyResource/CopySubresourceRegion so Map(READ/WRITE/READ_WRITE) reads back GPU pixels
    U32 target_res = 0; // for RTV/DSV/SRV -> underlying texture or buffer

    // OpenGL resources
    GLuint gl_tex = 0;
    GLuint gl_buf = 0;
    GLsizeiptr gl_buf_size = 0;
    bool gl_buf_dirty = false;
    GLuint gl_fbo = 0;
    GLuint attached_dsv_tex = 0;
    GLuint gl_shader = 0;
    bool tex_allocated = false;
    bool is_backbuffer = false;
    std::uint64_t shader_hash = 0;
    // Cached GL texture sampler parameters to avoid redundant glTexParameteri
    GLint tex_flt = GL_LINEAR;
    GLenum tex_wrap_s = GL_CLAMP_TO_EDGE;
    GLenum tex_wrap_t = GL_CLAMP_TO_EDGE;

    // CPU mirror for buffers (StructuredBuffer / VB / IB)
    std::vector<std::uint8_t> cpu_data;
    // State descriptors
    std::vector<InputElem> input_elems;
    BlendStateData blend;
    DepthStateData depth;
    RasterStateData raster;
    SamplerData sampler;
};

static GLenum d3d_blend_to_gl(U32 b) {
    switch (b) {
    case 1: return GL_ZERO;
    case 2: return GL_ONE;
    case 3: return GL_SRC_COLOR;
    case 4: return GL_ONE_MINUS_SRC_COLOR;
    case 5: return GL_SRC_ALPHA;
    case 6: return GL_ONE_MINUS_SRC_ALPHA;
    case 7: return GL_DST_ALPHA;
    case 8: return GL_ONE_MINUS_DST_ALPHA;
    case 9: return GL_DST_COLOR;
    case 10: return GL_ONE_MINUS_DST_COLOR;
    case 11: return GL_SRC_ALPHA_SATURATE;
    case 14: return GL_CONSTANT_COLOR;
    case 15: return GL_ONE_MINUS_CONSTANT_COLOR;
    default: return GL_ONE;
    }
}

static GLenum d3d_blend_op_to_gl(U32 op) {
    switch (op) {
    case 1: return GL_FUNC_ADD;
    case 2: return GL_FUNC_SUBTRACT;
    case 3: return GL_FUNC_REVERSE_SUBTRACT;
    case 4: return GL_MIN;
    case 5: return GL_MAX;
    default: return GL_FUNC_ADD;
    }
}

static GLenum d3d_cmp_to_gl(U32 fn) {
    switch (fn) {
    case 1: return GL_NEVER;
    case 2: return GL_LESS;
    case 3: return GL_EQUAL;
    case 4: return GL_LEQUAL;
    case 5: return GL_GREATER;
    case 6: return GL_NOTEQUAL;
    case 7: return GL_GEQUAL;
    case 8: return GL_ALWAYS;
    default: return GL_LESS;
    }
}

static GLenum d3d_addr_to_gl(U32 m) {
    switch (m) {
    case 1: return GL_REPEAT;
    case 2: return GL_MIRRORED_REPEAT;
    case 3: return GL_CLAMP_TO_EDGE;
    default: return GL_CLAMP_TO_EDGE;
    }
}

static GLenum d3d_topo_to_gl(U32 t) {
    switch (t) {
    case 1: return GL_POINTS;
    case 2: return GL_LINES;
    case 3: return GL_LINE_STRIP;
    case 4: return GL_TRIANGLES;
    case 5: return GL_TRIANGLE_STRIP;
    default: return GL_TRIANGLES;
    }
}

static void tex_format_info(U32 fmt, GLint& internal_fmt, GLenum& src_fmt, GLenum& src_type, U32& bpp) {
    switch (fmt) {
    case 28: // R8G8B8A8_UNORM
    case 29: // R8G8B8A8_UNORM_SRGB
        internal_fmt = GL_RGBA8; src_fmt = GL_RGBA; src_type = GL_UNSIGNED_BYTE; bpp = 4; break;
    case 87: // B8G8R8A8_UNORM
    case 91: // B8G8R8A8_UNORM_SRGB
        internal_fmt = GL_RGBA8; src_fmt = GL_BGRA; src_type = GL_UNSIGNED_BYTE; bpp = 4; break;
    case 61: // R8_UNORM
    case 65: // A8_UNORM
        internal_fmt = GL_R8; src_fmt = GL_RED; src_type = GL_UNSIGNED_BYTE; bpp = 1; break;
    case 45: // D24_UNORM_S8_UINT
        internal_fmt = GL_DEPTH24_STENCIL8; src_fmt = GL_DEPTH_STENCIL; src_type = GL_UNSIGNED_INT_24_8; bpp = 4; break;
    default:
        internal_fmt = GL_RGBA8; src_fmt = GL_RGBA; src_type = GL_UNSIGNED_BYTE; bpp = 4; break;
    }
}

struct ProgEntry {
    GLuint prog = 0;
    GLint loc_flip_y = -1;
    GLint loc_vs_sb = -1;
    GLint loc_ps_sb = -1;
};

struct PairHash {
    std::size_t operator()(const std::pair<std::uint64_t, std::uint64_t>& k) const noexcept {
        return std::size_t(k.first ^ (k.second * 0x9e3779b97f4a7c15ULL));
    }
};

struct D3D11State {
    std::map<std::string, U32> vtables;
    std::unordered_map<U32, std::unique_ptr<ComObj>> objects;
    U32 next_thunk = 0xf2000000u;
    U32 obj_pool_cur = 0;
    U32 obj_pool_end = 0;

    U32 factory_ptr = 0;
    U32 adapter_ptr = 0;
    U32 swapchain_ptr = 0;
    U32 backbuffer_ptr = 0;
    U32 device_ptr = 0;
    U32 context_ptr = 0;

    // GL state & caches
    bool gl_ready = false;
    GLuint default_vao = 0;
    GLuint white_tex = 0;
    GLuint blit_fbo[2] = {0, 0};
    GLuint bound_fbo = 0xFFFFFFFFu;
    GLuint bound_prog = 0;
    std::unordered_map<std::pair<std::uint64_t, std::uint64_t>, ProgEntry, PairHash> prog_cache;
    std::vector<std::uint8_t> upload_scratch;

    // Per-60-frame profiling counters
    Uint64 perf_draw_ticks = 0;
    Uint64 perf_map_ticks = 0;
    Uint64 perf_swap_ticks = 0;
    U32 perf_draws_60 = 0;
    U32 perf_maps_60 = 0;
    std::uint64_t perf_tex_bytes_60 = 0;
    std::uint64_t perf_buf_bytes_60 = 0;

    // Live diagnostic trace (Cmd+D) & profiler (Cmd+P)
    bool tracing_this_frame = false;
    U32 trace_draw_idx = 0;
    std::ofstream trace_file;
    std::ofstream bg_log;
    bool live_profiling = false;
    unsigned (*saved_block_step)(wr::Cpu&, wr::Memory&, std::uint64_t&, unsigned, wr::U32) = nullptr;

    void log_bg(const char* fmt, ...) {
        static const bool enabled = (std::getenv("WA1_TRACE_BG") != nullptr);
        if (!enabled) return;
        if (!bg_log.is_open()) bg_log.open("/tmp/wa1_bg.log", std::ios::trunc);
        char buf[512];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        bg_log << buf << "\n";
        bg_log.flush();
    }

    // Pipeline bindings
    U32 cur_rtv = 0;
    U32 cur_dsv = 0;
    U32 cur_vs = 0;
    U32 cur_ps = 0;
    U32 cur_il = 0;
    U32 cur_blend = 0;
    float cur_blend_factor[4] = {1.f, 1.f, 1.f, 1.f};
    U32 cur_depth = 0;
    U32 cur_raster = 0;
    U32 cur_topo = 4; // TRIANGLELIST
    U32 cur_vb[4] = {};
    U32 cur_vb_stride[4] = {};
    U32 cur_vb_offset[4] = {};
    U32 cur_ib = 0;
    U32 cur_ib_fmt = 57; // R16_UINT
    U32 cur_ib_offset = 0;
    U32 cur_vs_srv[4] = {};
    U32 cur_ps_srv[4] = {};
    U32 cur_ps_samp[4] = {};
    float vp_x = 0.f, vp_y = 0.f, vp_w = 1920.f, vp_h = 1080.f;
    bool has_scissor = false;
    int sc_left = 0, sc_top = 0, sc_right = 1920, sc_bottom = 1080;

    U32 present_count = 0;
    U32 draw_calls = 0;

    // OpenGL driver state cache to eliminate redundant state switches across 300+ draws/frame
    bool gl_cache_valid = false;
    GLint gl_vp[4] = {-1, -1, -1, -1};
    bool gl_scissor_en = false;
    GLint gl_scissor[4] = {-1, -1, -1, -1};
    bool gl_cull_en = false;
    GLenum gl_cull_face = 0;
    GLenum gl_front_face = 0;
    bool gl_depth_en = false;
    GLboolean gl_depth_write = GL_FALSE;
    GLenum gl_depth_func = 0;
    bool gl_blend_en = false;
    GLenum gl_blend_src = 0, gl_blend_dst = 0, gl_blend_src_a = 0, gl_blend_dst_a = 0;
    GLenum gl_blend_op = 0, gl_blend_op_a = 0;
    float gl_blend_color[4] = {-1.f, -1.f, -1.f, -1.f};
    U32 gl_color_mask = 0xFFFFFFFFu;
    int gl_active_unit = -1;
    GLuint gl_bound_tex[3] = {~0u, ~0u, ~0u};
    U32 gl_attrib_mask = 0;

    void invalidate_tex_cache() {
        gl_bound_tex[0] = gl_bound_tex[1] = gl_bound_tex[2] = ~0u;
    }

    void init_gl(U32 w, U32 h) {
        if (gl_ready) return;
        auto& hs = host();
        hs.logical_w = int(w ? w : 1280);
        hs.logical_h = int(h ? h : 720);

        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
            std::fprintf(stderr, "[WA1-GL] SDL_InitSubSystem(VIDEO) failed: %s\n", SDL_GetError());
            return;
        }
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
        SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

        Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE;
        if (hs.headless) flags |= SDL_WINDOW_HIDDEN;
        hs.window = SDL_CreateWindow("白色相簿：編綴的冬日回憶",
                                     SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     hs.logical_w, hs.logical_h, flags);
        if (!hs.window) {
            std::fprintf(stderr, "[WA1-GL] SDL_CreateWindow failed: %s\n", SDL_GetError());
            return;
        }
        macos_configure_window(hs.window);
        hs.gl_context = SDL_GL_CreateContext(hs.window);
        if (!hs.gl_context) {
            std::fprintf(stderr, "[WA1-GL] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
            return;
        }
        SDL_GL_MakeCurrent(hs.window, hs.gl_context);
        // WA1 paces frames via its own 60Hz waitable timer; blocking VSync (SwapInterval=1)
        // stalls the entire cooperative scheduler (tid=24 MotionPortrait & tid=9 audio) for ~15ms
        // whenever a frame slightly exceeds 16.67ms, causing visible animation hitching/twitching.
        SDL_GL_SetSwapInterval(0);
        host_update_viewport();

        glGenVertexArrays(1, &default_vao);
        glBindVertexArray(default_vao);
        // Set default values for unbound generic vertex attributes once
        glVertexAttrib4f(0, 0.f, 0.f, 0.f, 1.f);
        glVertexAttrib3f(1, 0.f, 0.f, 1.f);
        glVertexAttrib4f(2, 1.f, 1.f, 1.f, 1.f);
        glVertexAttrib2f(3, 0.f, 0.f);

        glGenTextures(1, &white_tex);
        glBindTexture(GL_TEXTURE_2D, white_tex);
        const std::uint32_t px = 0xFFFFFFFFu;
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindTexture(GL_TEXTURE_2D, 0);

        gl_ready = true;
        std::fprintf(stderr, "[WA1-GL] OpenGL %s (%s) ready, drawable=%dx%d\n",
                     glGetString(GL_VERSION), glGetString(GL_RENDERER),
                     hs.drawable_w, hs.drawable_h);
    }

    GLuint compile_shader(GLenum type, const char* src) {
        GLuint sh = glCreateShader(type);
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[WA1-GL] Shader compile error: %s\n", log);
        }
        return sh;
    }

    const ProgEntry* get_program(const ComObj* vs, const ComObj* ps) {
        if (!vs || !ps || !vs->gl_shader || !ps->gl_shader) return nullptr;
        auto key = std::make_pair(vs->shader_hash, ps->shader_hash);
        if (auto it = prog_cache.find(key); it != prog_cache.end()) return &it->second;
        GLuint prog = glCreateProgram();
        glAttachShader(prog, vs->gl_shader);
        glAttachShader(prog, ps->gl_shader);
        glLinkProgram(prog);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[WA1-GL] Program link error (vs=%016llx ps=%016llx): %s\n",
                         (unsigned long long)vs->shader_hash, (unsigned long long)ps->shader_hash, log);
        }
        glUseProgram(prog);
        bound_prog = prog;
        if (GLint l = glGetUniformLocation(prog, "u_tex0"); l >= 0) glUniform1i(l, 0);
        if (GLint l = glGetUniformLocation(prog, "u_tex1"); l >= 0) glUniform1i(l, 1);
        if (GLint l = glGetUniformLocation(prog, "u_tex2"); l >= 0) glUniform1i(l, 2);
        ProgEntry pe;
        pe.prog = prog;
        pe.loc_flip_y = glGetUniformLocation(prog, "u_flip_y");
        pe.loc_vs_sb = glGetUniformLocation(prog, "u_vs_sb");
        pe.loc_ps_sb = glGetUniformLocation(prog, "u_ps_sb");
        auto [it, _] = prog_cache.emplace(key, pe);
        return &it->second;
    }

    U32 alloc_thunk(wr::Process& p, const std::string& name, unsigned args, std::function<U32(wr::Process&)> fn, bool /*leaf*/ = false) {
        p.register_api("__wa1_d3d11", name, args, std::move(fn));
        return p.resolve("__wa1_d3d11", name, false);
    }

    U32 get_or_build_vtable(wr::Process& p, const std::string& iface, unsigned slots,
                            const std::map<unsigned, std::pair<unsigned, std::function<U32(wr::Process&)>>>& impls,
                            bool certify_leaf = false) {
        if (auto it = vtables.find(iface); it != vtables.end()) return it->second;
        U32 vtbl = p.virtual_alloc(0, slots * 4u, 0x3000, 0x04);
        for (unsigned i = 0; i < slots; ++i) {
            auto it = impls.find(i);
            if (it != impls.end()) {
                U32 th = alloc_thunk(p, iface + "::slot" + std::to_string(i), it->second.first, it->second.second, certify_leaf);
                p.memory.store(vtbl + i * 4u, th, 32);
            } else {
                U32 th = alloc_thunk(p, iface + "::unhandled_" + std::to_string(i), 1,
                    [iface, i](wr::Process& q) -> U32 {
                        static int warn_cnt = 0;
                        if (warn_cnt < 20) {
                            ++warn_cnt;
                            std::fprintf(stderr, "[WA1-D3D11] UNHANDLED %s::slot[%u] (this=0x%08x)\n",
                                         iface.c_str(), i, arg(q, 0));
                        }
                        return 0u;
                    }, certify_leaf);
                p.memory.store(vtbl + i * 4u, th, 32);
            }
        }
        vtables[iface] = vtbl;
        return vtbl;
    }

    ComObj* make_object(wr::Process& p, const std::string& kind, U32 vtbl) {
        if (obj_pool_cur + 16u > obj_pool_end) {
            obj_pool_cur = p.virtual_alloc(0, 0x100000u, 0x3000, 0x04);
            obj_pool_end = obj_pool_cur + 0x100000u;
        }
        U32 ptr = obj_pool_cur;
        obj_pool_cur += 16u;
        p.memory.store(ptr, vtbl, 32);
        auto obj = std::make_unique<ComObj>();
        obj->kind = kind;
        obj->guest_ptr = ptr;
        obj->vtbl_ptr = vtbl;
        ComObj* raw = obj.get();
        objects[ptr] = std::move(obj);
        return raw;
    }

    ComObj* find_obj(U32 ptr) {
        if (!ptr) return nullptr;
        auto it = objects.find(ptr);
        return (it != objects.end()) ? it->second.get() : nullptr;
    }

    void upload_texture_2d(ComObj* obj, const void* data, U32 row_pitch,
                           int x = 0, int y = 0, int w = -1, int h = -1, bool sub = false) {
        if (!gl_ready || !obj || !obj->gl_tex) return;
        GLint ifmt; GLenum sfmt, stype; U32 bpp;
        tex_format_info(obj->format, ifmt, sfmt, stype, bpp);
        if (w < 0) w = int(obj->width);
        if (h < 0) h = int(obj->height);
        glBindTexture(GL_TEXTURE_2D, obj->gl_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        if (data && row_pitch > 0 && bpp > 0) {
            glPixelStorei(GL_UNPACK_ROW_LENGTH, int(row_pitch / bpp));
        } else {
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        }
        if ((sub || obj->tex_allocated) && data) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, sfmt, stype, data);
        } else {
            glTexImage2D(GL_TEXTURE_2D, 0, ifmt, int(obj->width), int(obj->height), 0, sfmt, stype, data);
            obj->tex_allocated = true;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            obj->tex_flt = GL_LINEAR;
            obj->tex_wrap_s = GL_CLAMP_TO_EDGE;
            obj->tex_wrap_t = GL_CLAMP_TO_EDGE;
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        invalidate_tex_cache();
    }

    void upload_buffer(ComObj* obj, bool force_gl = false) {
        if (!gl_ready || !obj) return;
        // Skip GL buffer uploads for StructuredBuffers / ConstantBuffers (only read from cpu_data via uniforms)
        if (!force_gl && (obj->bind_flags & 0x3u) == 0) { obj->gl_buf_dirty = false; return; }
        const GLsizeiptr sz = GLsizeiptr(obj->cpu_data.size());
        if (!obj->gl_buf) glGenBuffers(1, &obj->gl_buf);
        glBindBuffer(GL_ARRAY_BUFFER, obj->gl_buf);
        // Orphan with GL_STREAM_DRAW to avoid macOS OpenGL CPU-GPU sync stalls on reused dynamic VBs
        glBufferData(GL_ARRAY_BUFFER, sz, obj->cpu_data.data(), GL_STREAM_DRAW);
        obj->gl_buf_size = sz;
        obj->gl_buf_dirty = false;
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    void bind_render_target(bool& is_backbuffer, int& rt_w, int& rt_h) {
        auto* rtv = find_obj(cur_rtv);
        auto& hs = host();
        if (!rtv || rtv->is_backbuffer) {
            is_backbuffer = true;
            rt_w = hs.logical_w;
            rt_h = hs.logical_h;
            if (bound_fbo != 0) {
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                bound_fbo = 0;
            }
            return;
        }
        is_backbuffer = false;
        auto* tex = find_obj(rtv->target_res);
        rt_w = tex ? int(tex->width) : 1920;
        rt_h = tex ? int(tex->height) : 1080;
        if (!rtv->gl_fbo && tex && tex->gl_tex) {
            glGenFramebuffers(1, &rtv->gl_fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, rtv->gl_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex->gl_tex, 0);
            rtv->attached_dsv_tex = 0;
            bound_fbo = rtv->gl_fbo;
        } else if (bound_fbo != rtv->gl_fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER, rtv->gl_fbo);
            bound_fbo = rtv->gl_fbo;
        }
        GLuint want_dsv_tex = 0;
        if (cur_dsv) {
            if (auto* dsv = find_obj(cur_dsv)) {
                if (auto* dtex = find_obj(dsv->target_res)) want_dsv_tex = dtex->gl_tex;
            }
        }
        if (rtv->attached_dsv_tex != want_dsv_tex) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, want_dsv_tex, 0);
            rtv->attached_dsv_tex = want_dsv_tex;
        }
    }

    void execute_draw(bool indexed, U32 count, U32 start, int base_vertex) {
        if (!gl_ready || count == 0) return;
        const Uint64 t0 = SDL_GetPerformanceCounter();
        auto* vs = find_obj(cur_vs);
        auto* ps = find_obj(cur_ps);
        const ProgEntry* pe = get_program(vs, ps);
        if (!pe || !pe->prog) return;

        bool is_bb = false;
        int rt_w = 1920, rt_h = 1080;
        bind_render_target(is_bb, rt_w, rt_h);

        auto& hs = host();
        GLint vx, vy, vw, vh;
        if (is_bb) {
            // Map D3D viewport (0..logical_w, 0..logical_h) into Retina letterbox rect
            float sx = float(hs.render_w) / float(std::max(1, hs.logical_w));
            float sy = float(hs.render_h) / float(std::max(1, hs.logical_h));
            vx = hs.render_x + GLint(std::lround(vp_x * sx));
            vw = std::max(1, GLint(std::lround(vp_w * sx)));
            vh = std::max(1, GLint(std::lround(vp_h * sy)));
            vy = hs.render_y + hs.render_h - GLint(std::lround((vp_y + vp_h) * sy));
        } else {
            // FBO is rendered with u_flip_y = -1 (top of D3D at y=0 of FBO)
            vx = GLint(vp_x);
            vy = GLint(vp_y);
            vw = std::max(1, GLint(vp_w));
            vh = std::max(1, GLint(vp_h));
        }
        if (!gl_cache_valid || gl_vp[0] != vx || gl_vp[1] != vy || gl_vp[2] != vw || gl_vp[3] != vh) {
            glViewport(vx, vy, vw, vh);
            gl_vp[0] = vx; gl_vp[1] = vy; gl_vp[2] = vw; gl_vp[3] = vh;
        }

        // Rasterizer state & scissor
        auto rast = find_obj(cur_raster);
        const bool want_scissor = (rast && rast->raster.scissor_enable && has_scissor);
        if (!gl_cache_valid || gl_scissor_en != want_scissor) {
            if (want_scissor) glEnable(GL_SCISSOR_TEST);
            else glDisable(GL_SCISSOR_TEST);
            gl_scissor_en = want_scissor;
        }
        if (want_scissor) {
            GLint sx0, sy0, sw, sh;
            if (is_bb) {
                float sx = float(hs.render_w) / float(std::max(1, hs.logical_w));
                float sy = float(hs.render_h) / float(std::max(1, hs.logical_h));
                sx0 = hs.render_x + GLint(std::lround(sc_left * sx));
                sw = std::max(0, GLint(std::lround((sc_right - sc_left) * sx)));
                sh = std::max(0, GLint(std::lround((sc_bottom - sc_top) * sy)));
                sy0 = hs.render_y + hs.render_h - GLint(std::lround(sc_bottom * sy));
            } else {
                sx0 = sc_left; sy0 = sc_top;
                sw = std::max(0, sc_right - sc_left);
                sh = std::max(0, sc_bottom - sc_top);
            }
            if (!gl_cache_valid || gl_scissor[0] != sx0 || gl_scissor[1] != sy0 || gl_scissor[2] != sw || gl_scissor[3] != sh) {
                glScissor(sx0, sy0, sw, sh);
                gl_scissor[0] = sx0; gl_scissor[1] = sy0; gl_scissor[2] = sw; gl_scissor[3] = sh;
            }
        }

        const bool want_cull = (rast && rast->raster.cull_mode != 1);
        if (!gl_cache_valid || gl_cull_en != want_cull) {
            if (want_cull) glEnable(GL_CULL_FACE);
            else glDisable(GL_CULL_FACE);
            gl_cull_en = want_cull;
        }
        if (want_cull) {
            const GLenum cf = (rast->raster.cull_mode == 2) ? GL_FRONT : GL_BACK;
            bool ccw = rast->raster.front_ccw;
            if (!is_bb) ccw = !ccw; // flipped Y reverses winding
            const GLenum ff = ccw ? GL_CCW : GL_CW;
            if (!gl_cache_valid || gl_cull_face != cf) { glCullFace(cf); gl_cull_face = cf; }
            if (!gl_cache_valid || gl_front_face != ff) { glFrontFace(ff); gl_front_face = ff; }
        }

        // Depth state
        auto ds = find_obj(cur_depth);
        const bool want_depth = (ds && ds->depth.depth_enable && !is_bb && cur_dsv);
        const GLboolean want_dw = (want_depth && ds->depth.depth_write) ? GL_TRUE : GL_FALSE;
        if (!gl_cache_valid || gl_depth_en != want_depth) {
            if (want_depth) glEnable(GL_DEPTH_TEST);
            else glDisable(GL_DEPTH_TEST);
            gl_depth_en = want_depth;
        }
        if (!gl_cache_valid || gl_depth_write != want_dw) {
            glDepthMask(want_dw);
            gl_depth_write = want_dw;
        }
        if (want_depth) {
            const GLenum df = d3d_cmp_to_gl(ds->depth.depth_func);
            if (!gl_cache_valid || gl_depth_func != df) { glDepthFunc(df); gl_depth_func = df; }
        }

        // Blend state
        auto bs = find_obj(cur_blend);
        const bool want_blend = (bs && bs->blend.enabled);
        if (!gl_cache_valid || gl_blend_en != want_blend) {
            if (want_blend) glEnable(GL_BLEND);
            else glDisable(GL_BLEND);
            gl_blend_en = want_blend;
        }
        if (want_blend) {
            const GLenum sb = d3d_blend_to_gl(bs->blend.src_blend);
            const GLenum db = d3d_blend_to_gl(bs->blend.dst_blend);
            const GLenum sa = d3d_blend_to_gl(bs->blend.src_alpha);
            const GLenum da = d3d_blend_to_gl(bs->blend.dst_alpha);
            if (!gl_cache_valid || gl_blend_src != sb || gl_blend_dst != db || gl_blend_src_a != sa || gl_blend_dst_a != da) {
                glBlendFuncSeparate(sb, db, sa, da);
                gl_blend_src = sb; gl_blend_dst = db; gl_blend_src_a = sa; gl_blend_dst_a = da;
            }
            const GLenum bo = d3d_blend_op_to_gl(bs->blend.blend_op);
            const GLenum ao = d3d_blend_op_to_gl(bs->blend.alpha_op);
            if (!gl_cache_valid || gl_blend_op != bo || gl_blend_op_a != ao) {
                glBlendEquationSeparate(bo, ao);
                gl_blend_op = bo; gl_blend_op_a = ao;
            }
            if (!gl_cache_valid || gl_blend_color[0] != cur_blend_factor[0] || gl_blend_color[1] != cur_blend_factor[1] ||
                gl_blend_color[2] != cur_blend_factor[2] || gl_blend_color[3] != cur_blend_factor[3]) {
                glBlendColor(cur_blend_factor[0], cur_blend_factor[1], cur_blend_factor[2], cur_blend_factor[3]);
                std::memcpy(gl_blend_color, cur_blend_factor, sizeof(gl_blend_color));
            }
        }
        const U32 want_cm = bs ? (bs->blend.write_mask & 0xFu) : 0xFu;
        if (!gl_cache_valid || gl_color_mask != want_cm) {
            glColorMask((want_cm & 1) != 0, (want_cm & 2) != 0, (want_cm & 4) != 0, (want_cm & 8) != 0);
            gl_color_mask = want_cm;
        }
        gl_cache_valid = true;

        if (bound_prog != pe->prog) {
            glUseProgram(pe->prog);
            bound_prog = pe->prog;
        }
        if (pe->loc_flip_y >= 0) {
            glUniform1f(pe->loc_flip_y, is_bb ? 1.0f : -1.0f);
        }

        // Upload VS structured buffer (vs_srv[0]) -> u_vs_sb[10]
        if (pe->loc_vs_sb >= 0) {
            float tmp[40] = {};
            if (auto* srv = find_obj(cur_vs_srv[0])) {
                if (auto* buf = find_obj(srv->target_res)) {
                    std::memcpy(tmp, buf->cpu_data.data(), std::min<std::size_t>(sizeof(tmp), buf->cpu_data.size()));
                }
            }
            glUniform4fv(pe->loc_vs_sb, 10, tmp);
        }
        // Upload PS structured buffer (ps_srv[2]) -> u_ps_sb[4]
        if (pe->loc_ps_sb >= 0) {
            float tmp[16] = {};
            if (auto* srv = find_obj(cur_ps_srv[2])) {
                if (auto* buf = find_obj(srv->target_res)) {
                    std::memcpy(tmp, buf->cpu_data.data(), std::min<std::size_t>(sizeof(tmp), buf->cpu_data.size()));
                }
            }
            glUniform4fv(pe->loc_ps_sb, 4, tmp);
        }

        // Bind PS textures 0..2 (skip redundant glActiveTexture/glBindTexture when unchanged)
        for (int i = 0; i < 3; ++i) {
            GLuint tid = white_tex;
            ComObj* bound_tex_obj = nullptr;
            if (auto* srv = find_obj(cur_ps_srv[i])) {
                if (auto* tex = find_obj(srv->target_res)) {
                    if (tex->gl_tex) { tid = tex->gl_tex; bound_tex_obj = tex; }
                }
            }
            bool activated = false;
            if (gl_bound_tex[i] != tid) {
                if (gl_active_unit != i) { glActiveTexture(GL_TEXTURE0 + i); gl_active_unit = i; }
                glBindTexture(GL_TEXTURE_2D, tid);
                gl_bound_tex[i] = tid;
                activated = true;
            }
            if (bound_tex_obj) {
                if (auto* samp = find_obj(cur_ps_samp[i])) {
                    const GLint flt = (samp->sampler.filter == 0) ? GL_NEAREST : GL_LINEAR;
                    const GLenum ws = d3d_addr_to_gl(samp->sampler.addr_u);
                    const GLenum wt = d3d_addr_to_gl(samp->sampler.addr_v);
                    if (bound_tex_obj->tex_flt != flt || bound_tex_obj->tex_wrap_s != ws || bound_tex_obj->tex_wrap_t != wt) {
                        if (!activated && gl_active_unit != i) { glActiveTexture(GL_TEXTURE0 + i); gl_active_unit = i; }
                        if (bound_tex_obj->tex_flt != flt) {
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, flt);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, flt);
                            bound_tex_obj->tex_flt = flt;
                        }
                        if (bound_tex_obj->tex_wrap_s != ws) {
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ws);
                            bound_tex_obj->tex_wrap_s = ws;
                        }
                        if (bound_tex_obj->tex_wrap_t != wt) {
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wt);
                            bound_tex_obj->tex_wrap_t = wt;
                        }
                    }
                }
            }
        }

        // Bind vertex attributes from InputLayout (only toggle changed attrib array bits)
        U32 new_attrib_mask = 0;
        if (auto* il = find_obj(cur_il)) {
            GLuint last_vb = 0;
            for (const auto& e : il->input_elems) {
                if (e.loc < 0 || e.loc >= 4 || e.slot >= 4) continue;
                auto* vb = find_obj(cur_vb[e.slot]);
                if (!vb) continue;
                if ((!vb->gl_buf || vb->gl_buf_dirty) && !vb->cpu_data.empty()) upload_buffer(vb, true);
                if (!vb->gl_buf) continue;
                if (last_vb != vb->gl_buf) {
                    glBindBuffer(GL_ARRAY_BUFFER, vb->gl_buf);
                    last_vb = vb->gl_buf;
                }
                const U32 bit = 1u << e.loc;
                new_attrib_mask |= bit;
                if (!(gl_attrib_mask & bit)) glEnableVertexAttribArray(GLuint(e.loc));
                GLint sz = e.bgra ? GL_BGRA : e.comps;
                glVertexAttribPointer(GLuint(e.loc), sz, e.type, e.normalized ? GL_TRUE : GL_FALSE,
                                      GLsizei(cur_vb_stride[e.slot]),
                                      reinterpret_cast<const void*>(std::uintptr_t(cur_vb_offset[e.slot] + e.offset)));
            }
        }
        const U32 to_disable = gl_attrib_mask & ~new_attrib_mask;
        for (int a = 0; a < 4; ++a) {
            if (to_disable & (1u << a)) glDisableVertexAttribArray(GLuint(a));
        }
        gl_attrib_mask = new_attrib_mask;

        const GLenum mode = d3d_topo_to_gl(cur_topo);
        if (indexed) {
            auto* ib = find_obj(cur_ib);
            if (ib && (!ib->gl_buf || ib->gl_buf_dirty) && !ib->cpu_data.empty()) upload_buffer(ib, true);
            if (ib && ib->gl_buf) {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ib->gl_buf);
                const bool is32 = (cur_ib_fmt == 42); // DXGI_FORMAT_R32_UINT
                const GLenum itype = is32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
                const std::uintptr_t byte_off = cur_ib_offset + std::uintptr_t(start) * (is32 ? 4u : 2u);
                glDrawElementsBaseVertex(mode, GLsizei(count), itype, reinterpret_cast<const void*>(byte_off), base_vertex);
            }
        } else {
            glDrawArrays(mode, GLint(start), GLsizei(count));
        }
        if (tracing_this_frame && trace_file.is_open()) {
            auto fmt_tex = [&](U32 srv_ptr) -> std::string {
                auto* srv = find_obj(srv_ptr);
                auto* t = srv ? find_obj(srv->target_res) : nullptr;
                if (!t) return "none";
                char buf[96];
                std::snprintf(buf, sizeof(buf), "0x%08x(%ux%u fmt=%u gl=%u)", t->guest_ptr, t->width, t->height, t->format, t->gl_tex);
                return buf;
            };
            // Dump first 4 textures to /tmp/wa1_tex_N.ppm so we can inspect BG vs MotionPortrait directly
            if (trace_draw_idx < 4) {
                if (auto* srv = find_obj(cur_ps_srv[0])) {
                    if (auto* t = find_obj(srv->target_res); t && t->gl_tex && t->width > 0 && t->height > 0 && t->width <= 4096 && t->height <= 4096) {
                        GLuint tfbo = 0;
                        glGenFramebuffers(1, &tfbo);
                        glBindFramebuffer(GL_FRAMEBUFFER, tfbo);
                        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->gl_tex, 0);
                        std::vector<std::uint8_t> px(std::size_t(t->width) * t->height * 4);
                        glPixelStorei(GL_PACK_ALIGNMENT, 1);
                        glReadPixels(0, 0, int(t->width), int(t->height), GL_RGBA, GL_UNSIGNED_BYTE, px.data());
                        glBindFramebuffer(GL_FRAMEBUFFER, 0);
                        glDeleteFramebuffers(1, &tfbo);
                        bound_fbo = 0;
                        std::size_t nz_rgb = 0, nz_a = 0;
                        for (std::size_t i = 0; i < px.size(); i += 4) {
                            if (px[i] | px[i+1] | px[i+2]) ++nz_rgb;
                            if (px[i+3]) ++nz_a;
                        }
                        char ppath[128];
                        std::snprintf(ppath, sizeof(ppath), "/tmp/wa1_draw%u_tex.ppm", trace_draw_idx);
                        std::ofstream pf(ppath, std::ios::binary);
                        if (pf) {
                            pf << "P6\n" << t->width << " " << t->height << "\n255\n";
                            std::vector<std::uint8_t> rgb(std::size_t(t->width) * t->height * 3);
                            for (std::size_t p = 0; p < std::size_t(t->width) * t->height; ++p) {
                                rgb[p*3+0] = px[p*4+0]; rgb[p*3+1] = px[p*4+1]; rgb[p*3+2] = px[p*4+2];
                            }
                            pf.write(reinterpret_cast<const char*>(rgb.data()), std::streamsize(rgb.size()));
                        }
                        trace_file << "  [tex_dump " << ppath << " nz_rgb=" << nz_rgb << "/" << (std::size_t(t->width)*t->height) << " nz_a=" << nz_a << "]\n";
                    }
                }
            }
            char line[512];
            std::snprintf(line, sizeof(line),
                "draw#%03u: %s cnt=%u vs=0x%016llx ps=0x%016llx rtv=%s(%dx%d) dsv=%d depth=%d(%d,%u) blend=%d(%u,%u) t0=%s t1=%s\n",
                trace_draw_idx++, indexed ? "IDX" : "ARR", count,
                (unsigned long long)(vs ? vs->shader_hash : 0),
                (unsigned long long)(ps ? ps->shader_hash : 0),
                is_bb ? "BB" : "FBO", rt_w, rt_h,
                cur_dsv ? 1 : 0, (ds && ds->depth.depth_enable) ? 1 : 0, (ds && ds->depth.depth_write) ? 1 : 0, ds ? ds->depth.depth_func : 0,
                (bs && bs->blend.enabled) ? 1 : 0, bs ? bs->blend.src_blend : 0, bs ? bs->blend.dst_blend : 0,
                fmt_tex(cur_ps_srv[0]).c_str(), fmt_tex(cur_ps_srv[1]).c_str());
            trace_file << line;
        }
        perf_draw_ticks += (SDL_GetPerformanceCounter() - t0);
        ++perf_draws_60;
    }

    void dump_backbuffer_ppm(const std::string& path) {
        if (!gl_ready) return;
        auto& hs = host();
        int w = hs.drawable_w, h = hs.drawable_h;
        bool flip_rows = true;
        GLuint tmp_fbo = 0;
        if (hs.headless) {
            if (auto srv = find_obj(cur_ps_srv[0])) {
                if (auto tex = find_obj(srv->target_res); tex && tex->gl_tex) {
                    w = int(tex->width);
                    h = int(tex->height);
                    glGenFramebuffers(1, &tmp_fbo);
                    glBindFramebuffer(GL_FRAMEBUFFER, tmp_fbo);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex->gl_tex, 0);
                    flip_rows = false; // FBO texture has row 0 = top
                }
            }
        }
        if (!tmp_fbo) glBindFramebuffer(GL_FRAMEBUFFER, 0);
        std::vector<std::uint8_t> pixels(std::size_t(w) * h * 3);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
        if (tmp_fbo) { glBindFramebuffer(GL_FRAMEBUFFER, 0); glDeleteFramebuffers(1, &tmp_fbo); }
        bound_fbo = 0;
        std::ofstream f(path, std::ios::binary);
        if (!f) return;
        f << "P6\n" << w << " " << h << "\n255\n";
        if (flip_rows) {
            for (int y = h - 1; y >= 0; --y) {
                f.write(reinterpret_cast<const char*>(pixels.data() + std::size_t(y) * w * 3), std::streamsize(w * 3));
            }
        } else {
            f.write(reinterpret_cast<const char*>(pixels.data()), std::streamsize(pixels.size()));
        }
        std::fprintf(stderr, "[WA1-GL] Dumped frame #%u (%dx%d) to %s\n", present_count, w, h, path.c_str());
    }

    // Reusable staging buffers for Map/Unmap so 1080p movie frames never exhaust 32-bit guest VA
    std::vector<std::pair<U32, U32>> free_map_bufs; // (va, size)

    U32 acquire_map_buf(wr::Process& q, U32 min_sz) {
        U32 sz = (min_sz + 0xFFFFu) & ~0xFFFFu;
        for (auto it = free_map_bufs.begin(); it != free_map_bufs.end(); ++it) {
            if (it->second >= sz) {
                U32 va = it->first;
                free_map_bufs.erase(it);
                return va;
            }
        }
        return q.virtual_alloc(0, sz, 0x3000, 0x04);
    }

    void release_map_buf(U32 va, U32 sz) {
        if (!va) return;
        free_map_bufs.push_back({va, (sz + 0xFFFFu) & ~0xFFFFu});
    }

    void release_com_obj(U32 ptr) {
        auto it = objects.find(ptr);
        if (it == objects.end()) return;
        auto& obj = it->second;
        if (obj->refcount > 1) { --obj->refcount; return; }
        // Don't destroy core singletons or backbuffer
        if (ptr == factory_ptr || ptr == adapter_ptr || ptr == swapchain_ptr ||
            ptr == backbuffer_ptr || ptr == device_ptr || ptr == context_ptr) return;
        if (obj->mapped_ptr) { release_map_buf(obj->mapped_ptr, obj->mapped_size); obj->mapped_ptr = 0; }
        if (gl_ready) {
            if (obj->gl_tex) { glDeleteTextures(1, &obj->gl_tex); obj->gl_tex = 0; }
            if (obj->gl_buf) { glDeleteBuffers(1, &obj->gl_buf); obj->gl_buf = 0; }
            if (obj->gl_fbo) {
                if (bound_fbo == obj->gl_fbo) bound_fbo = 0xFFFFFFFFu;
                glDeleteFramebuffers(1, &obj->gl_fbo);
                obj->gl_fbo = 0;
            }
        }
        objects.erase(it);
    }

    U32 ensure_generic_vtbl(wr::Process& p, const std::string& name) {
        return get_or_build_vtable(p, name, 12, {
            {0, {3, [this](wr::Process& q) {
                if (auto o = find_obj(arg(q, 0))) ++o->refcount;
                if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32);
                return 0u;
            }}},
            {1, {1, [this](wr::Process& q) {
                if (auto o = find_obj(arg(q, 0))) return ++o->refcount;
                return 2u;
            }}},
            {2, {1, [this](wr::Process& q) {
                U32 self = arg(q, 0);
                U32 rem = 0;
                if (auto o = find_obj(self)) rem = (o->refcount > 1) ? (o->refcount - 1) : 0;
                release_com_obj(self);
                return rem;
            }}},
            {3, {2, [this](wr::Process& q) { if (arg(q, 1)) q.memory.store(arg(q, 1), device_ptr, 32); return 0u; }}},
        });
    }

    U32 ensure_tex2d_vtbl(wr::Process& p) {
        return get_or_build_vtable(p, "ID3D11Texture2D", 14, {
            {0, {3, [this](wr::Process& q) {
                if (auto o = find_obj(arg(q, 0))) ++o->refcount;
                if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32);
                return 0u;
            }}},
            {1, {1, [this](wr::Process& q) {
                if (auto o = find_obj(arg(q, 0))) return ++o->refcount;
                return 2u;
            }}},
            {2, {1, [this](wr::Process& q) {
                U32 self = arg(q, 0);
                U32 rem = 0;
                if (auto o = find_obj(self)) rem = (o->refcount > 1) ? (o->refcount - 1) : 0;
                release_com_obj(self);
                return rem;
            }}},
            {3, {2, [this](wr::Process& q) { if (arg(q, 1)) q.memory.store(arg(q, 1), device_ptr, 32); return 0u; }}},
            {7, {2, [](wr::Process& q) { if (arg(q, 1)) q.memory.store(arg(q, 1), 3u, 32); return 0u; }}}, // GetType -> TEXTURE2D
            {10, {2, [this](wr::Process& q) { // GetDesc
                U32 self = arg(q, 0), out = arg(q, 1);
                if (out) {
                    for (U32 i = 0; i < 44; i += 4) q.memory.store(out + i, 0, 32);
                    if (auto obj = find_obj(self)) {
                        q.memory.store(out + 0, obj->width, 32);
                        q.memory.store(out + 4, obj->height, 32);
                        q.memory.store(out + 8, 1, 32);
                        q.memory.store(out + 12, 1, 32);
                        q.memory.store(out + 16, obj->format, 32);
                        q.memory.store(out + 20, 1, 32);
                        q.memory.store(out + 32, obj->bind_flags ? obj->bind_flags : 0x28u, 32);
                    }
                }
                return 0u;
            }}},
        });
    }

    U32 ensure_output_vtbl(wr::Process& p) {
        return get_or_build_vtable(p, "IDXGIOutput", 20, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {7, {2, [](wr::Process& q) { // GetDesc (sizeof(DXGI_OUTPUT_DESC) == 92 on 32-bit)
                U32 out = arg(q, 1);
                if (out) {
                    for (U32 i = 0; i < 92; i += 4) q.memory.store(out + i, 0, 32);
                    q.memory.store(out + 72, 1920, 32);
                    q.memory.store(out + 76, 1080, 32);
                    q.memory.store(out + 80, 1, 32);
                }
                return 0u;
            }}},
            {8, {5, [](wr::Process& q) { // GetDisplayModeList
                U32 pnum = arg(q, 3), pdesc = arg(q, 4);
                struct Mode { U32 w, h; };
                static constexpr Mode kModes[] = {{1280, 720}, {1920, 1080}};
                if (!pdesc) {
                    if (pnum) q.memory.store(pnum, 2u, 32);
                    return 0u;
                }
                U32 cap = pnum ? q.memory.load(pnum, 32) : 2u;
                U32 n = std::min<U32>(cap, 2u);
                for (U32 i = 0; i < n; ++i) {
                    U32 base = pdesc + i * 28u;
                    q.memory.store(base + 0, kModes[i].w, 32);
                    q.memory.store(base + 4, kModes[i].h, 32);
                    q.memory.store(base + 8, 60, 32);
                    q.memory.store(base + 12, 1, 32);
                    q.memory.store(base + 16, 28, 32);
                    q.memory.store(base + 20, 0, 32);
                    q.memory.store(base + 24, 0, 32);
                }
                if (pnum) q.memory.store(pnum, n, 32);
                return 0u;
            }}},
            {10, {1, [](wr::Process&) { return 0u; }}}, // WaitForVBlank
        });
    }

    U32 ensure_adapter_vtbl(wr::Process& p) {
        return get_or_build_vtable(p, "IDXGIAdapter", 12, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {6, {3, [this](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), factory_ptr, 32); return 0u; }}},
            {7, {3, [this](wr::Process& q) { // EnumOutputs
                if (arg(q, 1) > 0) return 0x887A0002u;
                auto obj = make_object(q, "IDXGIOutput", ensure_output_vtbl(q));
                if (arg(q, 2)) q.memory.store(arg(q, 2), obj->guest_ptr, 32);
                return 0u;
            }}},
            {8, {2, [](wr::Process& q) { // GetDesc
                U32 out = arg(q, 1);
                if (out) {
                    for (U32 i = 0; i < 292; i += 4) q.memory.store(out + i, 0, 32);
                    const char* name = "Apple Silicon GPU";
                    for (U32 i = 0; name[i]; ++i) q.memory.store(out + i * 2, static_cast<U32>(name[i]), 16);
                    q.memory.store(out + 272, 0x40000000u, 32);
                }
                return 0u;
            }}},
        });
    }

    U32 ensure_swapchain_vtbl(wr::Process& p) {
        return get_or_build_vtable(p, "IDXGISwapChain", 18, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {8, {3, [this](wr::Process& q) { // Present(SyncInterval, Flags)
                ++present_count;
                auto& hs = host();
                hs.present_count = int(present_count);
                if (gl_ready && hs.window) {
                    if (!hs.dump_frame_path.empty() && int(present_count) == hs.dump_frame_num) {
                        dump_backbuffer_ppm(hs.dump_frame_path);
                    }
                    const Uint64 ts0 = SDL_GetPerformanceCounter();
                    SDL_GL_SwapWindow(hs.window);
                    perf_swap_ticks += (SDL_GetPerformanceCounter() - ts0);
                    host_poll_sdl_events();
                }
                // Finish / start Cmd+D 1-frame D3D11 draw trace
                if (tracing_this_frame) {
                    tracing_this_frame = false;
                    if (trace_file.is_open()) trace_file.close();
                    std::fprintf(stderr, "[WA1-DIAG] Saved %u draw calls to /tmp/wa1_frame_trace.txt\n", trace_draw_idx);
                }
                if (hs.trace_next_frame) {
                    hs.trace_next_frame = false;
                    tracing_this_frame = true;
                    trace_draw_idx = 0;
                    trace_file.open("/tmp/wa1_frame_trace.txt", std::ios::trunc);
                }
                // Manage Cmd+P live CPU/API hotspot profiler
                if (!live_profiling && hs.live_profile_frames > 0) {
                    live_profiling = true;
                    saved_block_step = q.state().block_step;
                    q.state().block_step = nullptr;
                    q.options.profile_execution = true;
                } else if (live_profiling) {
                    if (--hs.live_profile_frames <= 0) {
                        live_profiling = false;
                        // Call report() BEFORE turning off profile_execution so hot_pcs + wall_profile are included!
                        std::ofstream pf("/tmp/wa1_live_profile.json", std::ios::trunc);
                        pf << q.report();
                        pf.close();
                        q.options.profile_execution = false;
                        q.state().block_step = saved_block_step;
                        scheduler_dump(q);
                        std::fprintf(stderr, "[WA1-DIAG] Live profile written to /tmp/wa1_live_profile.json\n");
                    }
                }
                static Uint64 last_fps_ticks = SDL_GetPerformanceCounter();
                static std::uint64_t last_insts = 0;
                static std::uint64_t last_apis = 0;
                if (present_count % 30 == 0) {
                    const Uint64 now_t = SDL_GetPerformanceCounter();
                    const double freq = double(SDL_GetPerformanceFrequency());
                    const double total_ms = double(now_t - last_fps_ticks) * 1000.0 / freq;
                    const double draw_ms = double(perf_draw_ticks) * 1000.0 / freq;
                    const double map_ms = double(perf_map_ticks) * 1000.0 / freq;
                    const double swap_ms = double(perf_swap_ticks) * 1000.0 / freq;
                    const double sleep_ms = double(scheduler_take_sleep_ns()) / 1e6;
                    const double cpu_ms = std::max(0.0, total_ms - draw_ms - map_ms - swap_ms - sleep_ms);
                    const double kinst_f = double(q.executed_instructions - last_insts) / (30.0 * 1000.0);
                    const double api_f = double(q.api_calls - last_apis) / 30.0;
                    last_insts = q.executed_instructions;
                    last_apis = q.api_calls;
                    last_fps_ticks = now_t;
                    const double fps = total_ms > 0 ? 30000.0 / total_ms : 0.0;
                    if (!hs.headless && hs.window && macos_hud_is_visible()) {
                        HudMetrics hm;
                        hm.fps = fps;
                        hm.frame_ms = total_ms / 30.0;
                        hm.cpu_ms = cpu_ms / 30.0;
                        hm.draw_ms = draw_ms / 30.0;
                        hm.map_ms = map_ms / 30.0;
                        hm.swap_ms = swap_ms / 30.0;
                        hm.sleep_ms = sleep_ms / 30.0;
                        hm.draws_per_frame = double(perf_draws_60) / 30.0;
                        hm.kinst_per_frame = kinst_f;
                        macos_hud_update(hs.window, hm);
                    }
                    if (present_count % 60 == 0) {
                        std::fprintf(stderr,
                            "[WA1-FPS] frame=%u fps=%.1f (%.2f ms/f: cpu=%.2f sleep=%.2f draw=%.2f map=%.2f swap=%.2f | draws/f=%.1f kInst/f=%.0f api/f=%.0f)\n",
                            present_count, fps,
                            total_ms / 30.0, cpu_ms / 30.0, sleep_ms / 30.0, draw_ms / 30.0, map_ms / 30.0, swap_ms / 30.0,
                            double(perf_draws_60) / 30.0, kinst_f, api_f);
                    }
                    perf_draw_ticks = perf_map_ticks = perf_swap_ticks = 0;
                    perf_draws_60 = perf_maps_60 = 0;
                    perf_tex_bytes_60 = perf_buf_bytes_60 = 0;
                }
                audio_pump(q);
                if (hs.auto_click_interval > 0) {
                    const int mod = int(present_count) % hs.auto_click_interval;
                    if (mod == 0) {
                        hs.key_down[0x0D] = true;
                        hs.msg_queue.push_back({0x0100u /*WM_KEYDOWN*/, 0x0Du /*VK_RETURN*/, 1u});
                        hs.msg_queue.push_back({0x0101u /*WM_KEYUP*/, 0x0Du, 0xC0000001u});
                    } else if (mod == 3) {
                        hs.key_down[0x0D] = false;
                    }
                }
                // Automated --script frame-accurate input & dump playback
                for (const auto& ev : hs.script_events) {
                    const int cur = int(present_count);
                    if (cur == ev.frame) {
                        if (ev.cmd == "move") {
                            hs.mouse_x = ev.a; hs.mouse_y = ev.b;
                            const U32 lp = (U32(ev.b & 0xFFFF) << 16) | U32(ev.a & 0xFFFF);
                            hs.msg_queue.push_back({0x0200u, 0u, lp});
                        } else if (ev.cmd == "click") {
                            hs.mouse_x = ev.a; hs.mouse_y = ev.b;
                            hs.mouse_left = true; hs.key_down[0x01] = true;
                            const U32 lp = (U32(ev.b & 0xFFFF) << 16) | U32(ev.a & 0xFFFF);
                            hs.msg_queue.push_back({0x0200u, 0u, lp});
                            hs.msg_queue.push_back({0x0201u, 1u, lp});
                        } else if (ev.cmd == "key") {
                            if (ev.a >= 0 && ev.a < 256) hs.key_down[ev.a] = true;
                            hs.msg_queue.push_back({0x0100u, U32(ev.a), 1u});
                        } else if (ev.cmd == "dump" && !ev.str.empty()) {
                            dump_backbuffer_ppm(ev.str);
                        } else if (ev.cmd == "trace") {
                            hs.trace_next_frame = true;
                        } else if (ev.cmd == "prof") {
                            hs.live_profile_frames = ev.a > 0 ? ev.a : 30;
                        }
                    } else if (cur == ev.frame + 3) {
                        if (ev.cmd == "click") {
                            hs.mouse_left = false; hs.key_down[0x01] = false;
                            const U32 lp = (U32(ev.b & 0xFFFF) << 16) | U32(ev.a & 0xFFFF);
                            hs.msg_queue.push_back({0x0202u, 0u, lp});
                        } else if (ev.cmd == "key") {
                            if (ev.a >= 0 && ev.a < 256) hs.key_down[ev.a] = false;
                            hs.msg_queue.push_back({0x0101u, U32(ev.a), 0xC0000001u});
                        }
                    }
                }
                if (hs.max_frames > 0 && int(present_count) >= hs.max_frames) {
                    hs.quit_requested = true;
                    hs.msg_queue.push_back({0x0012u, 0, 0});
                }
                return 0u;
            }}},
            {9, {4, [this](wr::Process& q) { // GetBuffer(Buffer, riid, ppSurface)
                U32 out = arg(q, 3);
                if (!backbuffer_ptr) {
                    auto bb = make_object(q, "ID3D11Texture2D", ensure_tex2d_vtbl(q));
                    bb->width = U32(host().logical_w);
                    bb->height = U32(host().logical_h);
                    bb->format = 28;
                    bb->is_backbuffer = true;
                    backbuffer_ptr = bb->guest_ptr;
                }
                if (out) q.memory.store(out, backbuffer_ptr, 32);
                return 0u;
            }}},
            {10, {3, [](wr::Process& q) { // SetFullscreenState(Fullscreen, pTarget)
                const bool want = (arg(q, 1) != 0);
                std::fprintf(stderr, "[WA1-GL] IDXGISwapChain::SetFullscreenState(%d)\n", want ? 1 : 0);
                auto& hs = host();
                if (!hs.headless && hs.window) {
                    macos_set_fullscreen(hs.window, want);
                    host_update_viewport();
                }
                return 0u;
            }}},
            {11, {3, [](wr::Process& q) { // GetFullscreenState(pFullscreen, ppTarget)
                const U32 is_fs = (!host().headless && host().window && macos_is_fullscreen(host().window)) ? 1u : 0u;
                if (arg(q, 1)) q.memory.store(arg(q, 1), is_fs, 32);
                if (arg(q, 2)) q.memory.store(arg(q, 2), 0u, 32);
                return 0u;
            }}},
            {12, {2, [](wr::Process& q) { // GetDesc
                U32 out = arg(q, 1);
                if (out) {
                    for (U32 i = 0; i < 60; i += 4) q.memory.store(out + i, 0, 32);
                    q.memory.store(out + 0, U32(host().logical_w), 32);
                    q.memory.store(out + 4, U32(host().logical_h), 32);
                    q.memory.store(out + 16, 28, 32);
                }
                return 0u;
            }}},
            {13, {6, [this](wr::Process& q) { // ResizeBuffers(cnt, w, h, fmt, flags)
                U32 w = arg(q, 2), h = arg(q, 3);
                if (w > 0 && h > 0) {
                    auto& hs = host();
                    hs.logical_w = int(w);
                    hs.logical_h = int(h);
                    if (auto bb = find_obj(backbuffer_ptr)) { bb->width = w; bb->height = h; }
                    if (!hs.headless && hs.window) {
                        macos_resize_window(hs.window, int(w), int(h));
                    }
                    host_update_viewport();
                }
                return 0u;
            }}},
            {14, {2, [](wr::Process& q) { // ResizeTarget(pNewTargetParameters)
                U32 desc = arg(q, 1);
                if (desc) {
                    U32 w = q.memory.load(desc + 0, 32);
                    U32 h = q.memory.load(desc + 4, 32);
                    std::fprintf(stderr, "[WA1-GL] IDXGISwapChain::ResizeTarget(%ux%u)\n", w, h);
                    if (w > 0 && h > 0) {
                        auto& hs = host();
                        hs.logical_w = int(w);
                        hs.logical_h = int(h);
                        if (!hs.headless && hs.window) {
                            macos_resize_window(hs.window, int(w), int(h));
                        }
                        host_update_viewport();
                    }
                }
                return 0u;
            }}},
            {15, {2, [this](wr::Process& q) {
                auto obj = make_object(q, "IDXGIOutput", ensure_output_vtbl(q));
                if (arg(q, 1)) q.memory.store(arg(q, 1), obj->guest_ptr, 32);
                return 0u;
            }}},
        });
    }

    U32 ensure_factory_vtbl(wr::Process& p) {
        return get_or_build_vtable(p, "IDXGIFactory", 16, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {7, {3, [this](wr::Process& q) { // EnumAdapters
                if (arg(q, 1) > 0) return 0x887A0002u;
                if (!adapter_ptr) {
                    auto obj = make_object(q, "IDXGIAdapter", ensure_adapter_vtbl(q));
                    adapter_ptr = obj->guest_ptr;
                }
                if (arg(q, 2)) q.memory.store(arg(q, 2), adapter_ptr, 32);
                return 0u;
            }}},
            {8, {3, [](wr::Process&) { return 0u; }}}, // MakeWindowAssociation
            {10, {4, [this](wr::Process& q) { // CreateSwapChain
                U32 desc = arg(q, 2), out = arg(q, 3);
                U32 w = desc ? q.memory.load(desc + 0, 32) : 1280;
                U32 h = desc ? q.memory.load(desc + 4, 32) : 720;
                U32 fmt = desc ? q.memory.load(desc + 16, 32) : 28;
                std::fprintf(stderr, "[WA1-D3D11] CreateSwapChain(%ux%u fmt=%u)\n", w, h, fmt);
                init_gl(w, h);
                auto sc = make_object(q, "IDXGISwapChain", ensure_swapchain_vtbl(q));
                swapchain_ptr = sc->guest_ptr;
                if (out) q.memory.store(out, swapchain_ptr, 32);
                return 0u;
            }}},
        });
    }

    U32 ensure_context_vtbl(wr::Process& p) {
        return get_or_build_vtable(p, "ID3D11DeviceContext", 116, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {7, {4, [](wr::Process&) { return 0u; }}}, // VSSetConstantBuffers
            {8, {4, [this](wr::Process& q) { // PSSetShaderResources(start, num, ppSRVs)
                U32 st = arg(q, 1), n = arg(q, 2), arr = arg(q, 3);
                for (U32 i = 0; i < n && st + i < 4; ++i) {
                    cur_ps_srv[st + i] = arr ? q.memory.load(arr + i * 4, 32) : 0;
                }
                return 0u;
            }}},
            {9, {4, [this](wr::Process& q) { cur_ps = arg(q, 1); return 0u; }}}, // PSSetShader
            {10, {4, [this](wr::Process& q) { // PSSetSamplers
                U32 st = arg(q, 1), n = arg(q, 2), arr = arg(q, 3);
                for (U32 i = 0; i < n && st + i < 4; ++i) {
                    cur_ps_samp[st + i] = arr ? q.memory.load(arr + i * 4, 32) : 0;
                }
                return 0u;
            }}},
            {11, {4, [this](wr::Process& q) { cur_vs = arg(q, 1); return 0u; }}}, // VSSetShader
            {12, {4, [this](wr::Process& q) { // DrawIndexed(IndexCount, StartIndex, BaseVertex)
                ++draw_calls;
                execute_draw(true, arg(q, 1), arg(q, 2), static_cast<int>(arg(q, 3)));
                return 0u;
            }}},
            {13, {3, [this](wr::Process& q) { // Draw(VertexCount, StartVertex)
                ++draw_calls;
                execute_draw(false, arg(q, 1), arg(q, 2), 0);
                return 0u;
            }}},
            {14, {6, [this](wr::Process& q) { // Map(pRes, subres, mapType, mapFlags, pMapped)
                const Uint64 t0 = SDL_GetPerformanceCounter();
                U32 res = arg(q, 1), map_type = arg(q, 3), mapped = arg(q, 5);
                U32 buf = 0, pitch = 4096, depth_pitch = 4096;
                if (auto* obj = find_obj(res)) {
                    obj->last_map_type = map_type;
                    U32 sz = 65536u;
                    GLint ifmt = GL_RGBA8; GLenum sfmt = GL_RGBA, stype = GL_UNSIGNED_BYTE; U32 bpp = 4;
                    if (obj->kind == "ID3D11Texture2D") {
                        tex_format_info(obj->format, ifmt, sfmt, stype, bpp);
                        pitch = obj->width * bpp;
                        sz = std::max<U32>(pitch * obj->height, 4096u);
                        depth_pitch = sz;
                    } else {
                        sz = std::max<U32>(obj->byte_width, 4096u);
                        pitch = sz;
                        depth_pitch = sz;
                    }
                    if (!obj->mapped_ptr || obj->mapped_size < sz) {
                        if (obj->mapped_ptr) release_map_buf(obj->mapped_ptr, obj->mapped_size);
                        obj->mapped_ptr = acquire_map_buf(q, sz);
                        obj->mapped_size = (sz + 0xFFFFu) & ~0xFFFFu;
                    }
                    buf = obj->mapped_ptr;
                    obj->row_pitch = pitch;
                    // D3D11_MAP_READ (1), D3D11_MAP_READ_WRITE (3), or D3D11_MAP_WRITE (2) on a GPU-updated staging texture:
                    // D3D11 preserves existing staging contents on MAP_WRITE (unlike MAP_WRITE_DISCARD=4).
                    const bool need_readback = (map_type == 1u || map_type == 3u) ||
                                               (map_type == 2u && obj->gpu_dirty_for_cpu);
                    if (need_readback) {
                        if (obj->kind == "ID3D11Texture2D" && gl_ready && obj->gl_tex && obj->width > 0 && obj->height > 0) {
                            const std::size_t bytes = std::size_t(pitch) * obj->height;
                            upload_scratch.resize(bytes);
                            if (!blit_fbo[0]) glGenFramebuffers(2, blit_fbo);
                            glBindFramebuffer(GL_READ_FRAMEBUFFER, blit_fbo[0]);
                            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, obj->gl_tex, 0);
                            glPixelStorei(GL_PACK_ALIGNMENT, 1);
                            glPixelStorei(GL_PACK_ROW_LENGTH, 0);
                            glReadPixels(0, 0, int(obj->width), int(obj->height), sfmt, stype, upload_scratch.data());
                            bound_fbo = 0xFFFFFFFFu;
                            q.memory.copy_in(obj->mapped_ptr, std::span<const std::uint8_t>{upload_scratch.data(), bytes});
                            obj->gpu_dirty_for_cpu = false;
                        } else if (obj->kind == "ID3D11Buffer" && !obj->cpu_data.empty()) {
                            const std::size_t bytes = std::min<std::size_t>(obj->cpu_data.size(), obj->mapped_size);
                            q.memory.copy_in(obj->mapped_ptr, std::span<const std::uint8_t>{obj->cpu_data.data(), bytes});
                            obj->gpu_dirty_for_cpu = false;
                        }
                    }
                } else {
                    buf = acquire_map_buf(q, 65536);
                }
                if (mapped) {
                    q.memory.store(mapped + 0, buf, 32);
                    q.memory.store(mapped + 4, pitch, 32);
                    q.memory.store(mapped + 8, depth_pitch, 32);
                }
                perf_map_ticks += (SDL_GetPerformanceCounter() - t0);
                ++perf_maps_60;
                return 0u;
            }}},
            {15, {3, [this](wr::Process& q) { // Unmap(pRes, subres)
                const Uint64 t0 = SDL_GetPerformanceCounter();
                if (auto* obj = find_obj(arg(q, 1))) {
                    if (obj->mapped_ptr) {
                        if (obj->last_map_type != 1u) { // Skip re-upload for D3D11_MAP_READ
                            if (obj->kind == "ID3D11Buffer") {
                                U32 sz = obj->byte_width;
                                obj->cpu_data.resize(sz);
                                if (sz) read_guest_bytes(q, obj->mapped_ptr, obj->cpu_data.data(), sz);
                                obj->gl_buf_dirty = ((obj->bind_flags & 0x3u) != 0);
                                perf_buf_bytes_60 += sz;
                            } else if (obj->kind == "ID3D11Texture2D") {
                                U32 sz = obj->row_pitch * obj->height;
                                upload_scratch.resize(sz);
                                if (sz) read_guest_bytes(q, obj->mapped_ptr, upload_scratch.data(), sz);
                                if (obj->width == 1920 && obj->height == 1080 && present_count > 600) {
                                    std::size_t nz = 0;
                                    for (std::size_t i = 0; i < upload_scratch.size(); i += 64) if (upload_scratch[i]) ++nz;
                                    log_bg("[WA1-BG] Unmap tex=0x%08x(gl=%u fmt=%u map=%u) sampled_nz=%zu (tid=%u frame=%u)",
                                           obj->guest_ptr, obj->gl_tex, obj->format, obj->last_map_type, nz, q.state().current_thread_id, present_count);
                                }
                                upload_texture_2d(obj, upload_scratch.data(), obj->row_pitch);
                                perf_tex_bytes_60 += sz;
                            }
                        }
                        // Keep small/medium staging buffers pinned on the object; only recycle large (>1MB) staging allocations
                        if (obj->mapped_size > 1024u * 1024u) {
                            release_map_buf(obj->mapped_ptr, obj->mapped_size);
                            obj->mapped_ptr = 0;
                            obj->mapped_size = 0;
                        }
                    }
                }
                perf_map_ticks += (SDL_GetPerformanceCounter() - t0);
                return 0u;
            }}},
            {16, {4, [](wr::Process&) { return 0u; }}}, // PSSetConstantBuffers
            {17, {2, [this](wr::Process& q) { cur_il = arg(q, 1); return 0u; }}}, // IASetInputLayout
            {18, {6, [this](wr::Process& q) { // IASetVertexBuffers(start, num, ppVBs, pStrides, pOffsets)
                U32 st = arg(q, 1), n = arg(q, 2), vbs = arg(q, 3), strs = arg(q, 4), offs = arg(q, 5);
                for (U32 i = 0; i < n && st + i < 4; ++i) {
                    cur_vb[st + i] = vbs ? q.memory.load(vbs + i * 4, 32) : 0;
                    cur_vb_stride[st + i] = strs ? q.memory.load(strs + i * 4, 32) : 0;
                    cur_vb_offset[st + i] = offs ? q.memory.load(offs + i * 4, 32) : 0;
                }
                return 0u;
            }}},
            {19, {4, [this](wr::Process& q) { // IASetIndexBuffer(pIB, fmt, offset)
                cur_ib = arg(q, 1);
                cur_ib_fmt = arg(q, 2);
                cur_ib_offset = arg(q, 3);
                return 0u;
            }}},
            {23, {4, [](wr::Process&) { return 0u; }}}, // GSSetShader
            {24, {2, [this](wr::Process& q) { cur_topo = arg(q, 1); return 0u; }}}, // IASetPrimitiveTopology
            {25, {4, [this](wr::Process& q) { // VSSetShaderResources(start, num, ppSRVs)
                U32 st = arg(q, 1), n = arg(q, 2), arr = arg(q, 3);
                for (U32 i = 0; i < n && st + i < 4; ++i) {
                    cur_vs_srv[st + i] = arr ? q.memory.load(arr + i * 4, 32) : 0;
                }
                return 0u;
            }}},
            {26, {4, [](wr::Process&) { return 0u; }}}, // VSSetSamplers
            {33, {4, [this](wr::Process& q) { // OMSetRenderTargets(num, ppRTVs, pDSV)
                U32 n = arg(q, 1), rtvs = arg(q, 2), dsv = arg(q, 3);
                cur_rtv = (n > 0 && rtvs) ? q.memory.load(rtvs, 32) : 0;
                cur_dsv = dsv;
                return 0u;
            }}},
            {34, {8, [this](wr::Process& q) { // OMSetRenderTargetsAndUnorderedAccessViews
                U32 n = arg(q, 1), rtvs = arg(q, 2), dsv = arg(q, 3);
                if (n != 0xFFFFFFFFu) cur_rtv = (n > 0 && rtvs) ? q.memory.load(rtvs, 32) : 0;
                cur_dsv = dsv;
                return 0u;
            }}},
            {35, {4, [this](wr::Process& q) { // OMSetBlendState(pState, BlendFactor[4], SampleMask)
                cur_blend = arg(q, 1);
                U32 bf = arg(q, 2);
                if (bf) {
                    for (int i = 0; i < 4; ++i) {
                        U32 bits = q.memory.load(bf + i * 4, 32);
                        std::memcpy(&cur_blend_factor[i], &bits, 4);
                    }
                }
                return 0u;
            }}},
            {36, {3, [this](wr::Process& q) { cur_depth = arg(q, 1); return 0u; }}}, // OMSetDepthStencilState
            {43, {2, [this](wr::Process& q) { cur_raster = arg(q, 1); return 0u; }}}, // RSSetState
            {44, {3, [this](wr::Process& q) { // RSSetViewports(num, pVPs)
                U32 n = arg(q, 1), p = arg(q, 2);
                if (n > 0 && p) {
                    U32 bx = q.memory.load(p + 0, 32), by = q.memory.load(p + 4, 32);
                    U32 bw = q.memory.load(p + 8, 32), bh = q.memory.load(p + 12, 32);
                    std::memcpy(&vp_x, &bx, 4); std::memcpy(&vp_y, &by, 4);
                    std::memcpy(&vp_w, &bw, 4); std::memcpy(&vp_h, &bh, 4);
                }
                return 0u;
            }}},
            {45, {3, [this](wr::Process& q) { // RSSetScissorRects(num, pRects)
                U32 n = arg(q, 1), p = arg(q, 2);
                if (n > 0 && p) {
                    has_scissor = true;
                    sc_left = int(q.memory.load(p + 0, 32));
                    sc_top = int(q.memory.load(p + 4, 32));
                    sc_right = int(q.memory.load(p + 8, 32));
                    sc_bottom = int(q.memory.load(p + 12, 32));
                } else {
                    has_scissor = false;
                }
                return 0u;
            }}},
            {46, {9, [this](wr::Process& q) { // CopySubresourceRegion(dst, dstSub, dstX, dstY, dstZ, src, srcSub, pBox)
                auto* dst = find_obj(arg(q, 1));
                auto* src = find_obj(arg(q, 6));
                if (gl_ready && dst && src && dst->gl_tex && src->gl_tex) {
                    int dx = int(arg(q, 3)), dy = int(arg(q, 4));
                    int sx = 0, sy = 0, sw = int(src->width), sh = int(src->height);
                    U32 box = arg(q, 8);
                    if (box) {
                        sx = int(q.memory.load(box + 0, 32));
                        sy = int(q.memory.load(box + 4, 32));
                        sw = int(q.memory.load(box + 12, 32)) - sx;
                        sh = int(q.memory.load(box + 16, 32)) - sy;
                    }
                    if (!gl_cache_valid || gl_scissor_en) { glDisable(GL_SCISSOR_TEST); gl_scissor_en = false; }
                    if (!gl_cache_valid || gl_color_mask != 0xFu) { glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); gl_color_mask = 0xFu; }
                    if (!blit_fbo[0]) glGenFramebuffers(2, blit_fbo);
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, blit_fbo[0]);
                    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src->gl_tex, 0);
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, blit_fbo[1]);
                    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst->gl_tex, 0);
                    glBlitFramebuffer(sx, sy, sx + sw, sy + sh, dx, dy, dx + sw, dy + sh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                    dst->gpu_dirty_for_cpu = true;
                    if (dst->width == 1920 && dst->height == 1080 && present_count > 600) {
                        log_bg("[WA1-BG] CopySubresourceRegion dst=0x%08x(gl=%u) <- src=0x%08x(gl=%u) (%d,%d %dx%d -> %d,%d) (tid=%u frame=%u)",
                               dst->guest_ptr, dst->gl_tex, src->guest_ptr, src->gl_tex, sx, sy, sw, sh, dx, dy,
                               q.state().current_thread_id, present_count);
                    }
                    bound_fbo = 0xFFFFFFFFu;
                }
                return 0u;
            }}},
            {47, {3, [this](wr::Process& q) { // CopyResource(dst, src)
                auto* dst = find_obj(arg(q, 1));
                auto* src = find_obj(arg(q, 2));
                if (gl_ready && dst && src && dst->gl_tex && (src->gl_tex || src->is_backbuffer)) {
                    if (!gl_cache_valid || gl_scissor_en) { glDisable(GL_SCISSOR_TEST); gl_scissor_en = false; }
                    if (!gl_cache_valid || gl_color_mask != 0xFu) { glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); gl_color_mask = 0xFu; }
                    if (!blit_fbo[0]) glGenFramebuffers(2, blit_fbo);
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, blit_fbo[1]);
                    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst->gl_tex, 0);
                    if (src->is_backbuffer) {
                        const auto& hs = host();
                        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
                        glBlitFramebuffer(hs.render_x, hs.render_y + hs.render_h,
                                          hs.render_x + hs.render_w, hs.render_y,
                                          0, 0, int(dst->width), int(dst->height), GL_COLOR_BUFFER_BIT, GL_LINEAR);
                    } else {
                        glBindFramebuffer(GL_READ_FRAMEBUFFER, blit_fbo[0]);
                        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src->gl_tex, 0);
                        glBlitFramebuffer(0, 0, int(src->width), int(src->height),
                                          0, 0, int(dst->width), int(dst->height), GL_COLOR_BUFFER_BIT, GL_NEAREST);
                    }
                    dst->gpu_dirty_for_cpu = true;
                    if (dst->width == 1920 && dst->height == 1080 && present_count > 600) {
                        log_bg("[WA1-BG] CopyResource dst=0x%08x(gl=%u) <- src=0x%08x(gl=%u bb=%d %ux%u fmt=%u) (tid=%u frame=%u)",
                               dst->guest_ptr, dst->gl_tex, src->guest_ptr, src->gl_tex, int(src->is_backbuffer), src->width, src->height, src->format,
                               q.state().current_thread_id, present_count);
                    }
                    bound_fbo = 0xFFFFFFFFu;
                }
                return 0u;
            }}},
            {48, {7, [this](wr::Process& q) { // UpdateSubresource(dst, dstSub, pDstBox, pSrcData, rowPitch, depthPitch)
                const Uint64 t0 = SDL_GetPerformanceCounter();
                auto* dst = find_obj(arg(q, 1));
                U32 box = arg(q, 3), src_ptr = arg(q, 4), row_pitch = arg(q, 5);
                if (!dst || !src_ptr) return 0u;
                if (dst->kind == "ID3D11Buffer") {
                    U32 sz = dst->byte_width;
                    dst->cpu_data.resize(sz);
                    if (sz) read_guest_bytes(q, src_ptr, dst->cpu_data.data(), sz);
                    upload_buffer(dst);
                    perf_buf_bytes_60 += sz;
                } else if (dst->kind == "ID3D11Texture2D") {
                    int x = 0, y = 0, w = int(dst->width), h = int(dst->height);
                    if (box) {
                        x = int(q.memory.load(box + 0, 32));
                        y = int(q.memory.load(box + 4, 32));
                        w = int(q.memory.load(box + 12, 32)) - x;
                        h = int(q.memory.load(box + 16, 32)) - y;
                    }
                    GLint ifmt; GLenum sfmt, stype; U32 bpp;
                    tex_format_info(dst->format, ifmt, sfmt, stype, bpp);
                    U32 rp = row_pitch ? row_pitch : U32(w) * bpp;
                    const std::size_t sz = std::size_t(rp) * h;
                    upload_scratch.resize(sz);
                    if (sz) read_guest_bytes(q, src_ptr, upload_scratch.data(), sz);
                    if (dst->width == 1920 && dst->height == 1080 && present_count > 600) {
                        std::size_t nz = 0;
                        for (std::size_t i = 0; i < sz; i += 64) if (upload_scratch[i]) ++nz;
                        log_bg("[WA1-BG] UpdateSubresource dst=0x%08x(gl=%u fmt=%u) box=(%d,%d,%dx%d) sampled_nz=%zu (tid=%u frame=%u)",
                               dst->guest_ptr, dst->gl_tex, dst->format, x, y, w, h, nz, q.state().current_thread_id, present_count);
                    }
                    upload_texture_2d(dst, upload_scratch.data(), rp, x, y, w, h, box != 0);
                    perf_tex_bytes_60 += sz;
                }
                perf_map_ticks += (SDL_GetPerformanceCounter() - t0);
                ++perf_maps_60;
                return 0u;
            }}},
            {50, {3, [this](wr::Process& q) { // ClearRenderTargetView(pRTV, ColorRGBA[4])
                if (!gl_ready) return 0u;
                U32 rtv_ptr = arg(q, 1), col_ptr = arg(q, 2);
                float rgba[4] = {0, 0, 0, 1};
                if (col_ptr) {
                    for (int i = 0; i < 4; ++i) {
                        U32 b = q.memory.load(col_ptr + i * 4, 32);
                        std::memcpy(&rgba[i], &b, 4);
                    }
                }
                U32 saved_rtv = cur_rtv;
                cur_rtv = rtv_ptr;
                bool is_bb = false; int w = 0, h = 0;
                bind_render_target(is_bb, w, h);
                if (!gl_cache_valid || gl_scissor_en) { glDisable(GL_SCISSOR_TEST); gl_scissor_en = false; }
                if (!gl_cache_valid || gl_color_mask != 0xFu) { glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); gl_color_mask = 0xFu; }
                glClearColor(rgba[0], rgba[1], rgba[2], rgba[3]);
                glClear(GL_COLOR_BUFFER_BIT);
                cur_rtv = saved_rtv;
                return 0u;
            }}},
            {53, {5, [this](wr::Process& q) { // ClearDepthStencilView(pDSV, Flags, Depth, Stencil)
                if (!gl_ready) return 0u;
                U32 flags = arg(q, 2), dbits = arg(q, 3), st = arg(q, 4);
                float d = 1.0f; std::memcpy(&d, &dbits, 4);
                bool is_bb = false; int w = 0, h = 0;
                bind_render_target(is_bb, w, h);
                if (!gl_cache_valid || gl_scissor_en) { glDisable(GL_SCISSOR_TEST); gl_scissor_en = false; }
                GLbitfield mask = 0;
                if (flags & 1) { if (!gl_cache_valid || gl_depth_write != GL_TRUE) { glDepthMask(GL_TRUE); gl_depth_write = GL_TRUE; } glClearDepth(d); mask |= GL_DEPTH_BUFFER_BIT; }
                if (flags & 2) { glClearStencil(GLint(st & 0xFF)); mask |= GL_STENCIL_BUFFER_BIT; }
                if (mask) glClear(mask);
                return 0u;
            }}},
            {59, {4, [](wr::Process&) { return 0u; }}}, // HSSetShaderResources
            {60, {4, [](wr::Process&) { return 0u; }}}, // HSSetShader
            {61, {4, [](wr::Process&) { return 0u; }}}, // HSSetSamplers
            {62, {4, [](wr::Process&) { return 0u; }}}, // HSSetConstantBuffers
            {63, {4, [](wr::Process&) { return 0u; }}}, // DSSetShaderResources
            {64, {4, [](wr::Process&) { return 0u; }}}, // DSSetShader
            {65, {4, [](wr::Process&) { return 0u; }}}, // DSSetSamplers
            {66, {4, [](wr::Process&) { return 0u; }}}, // DSSetConstantBuffers
            {67, {4, [](wr::Process&) { return 0u; }}}, // CSSetShaderResources
            {68, {5, [](wr::Process&) { return 0u; }}}, // CSSetUnorderedAccessViews
            {69, {4, [](wr::Process&) { return 0u; }}}, // CSSetShader
            {70, {4, [](wr::Process&) { return 0u; }}}, // CSSetSamplers
            {71, {4, [](wr::Process&) { return 0u; }}}, // CSSetConstantBuffers
            {110, {1, [](wr::Process&) { return 0u; }}}, // ClearState
            {111, {1, [](wr::Process&) { return 0u; }}}, // Flush
        }, /*certify_leaf=*/true);
    }

    U32 ensure_device_vtbl(wr::Process& p) {
        return get_or_build_vtable(p, "ID3D11Device", 44, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {3, {4, [this](wr::Process& q) { // CreateBuffer(pDesc, pInitData, ppBuf)
                U32 desc = arg(q, 1), init = arg(q, 2), out = arg(q, 3);
                U32 sz = desc ? q.memory.load(desc + 0, 32) : 4096;
                U32 bind = desc ? q.memory.load(desc + 8, 32) : 0;
                auto obj = make_object(q, "ID3D11Buffer", ensure_generic_vtbl(q, "ID3D11Buffer"));
                obj->byte_width = sz;
                obj->bind_flags = bind;
                obj->cpu_data.assign(sz, 0);
                if (init) {
                    U32 src = q.memory.load(init + 0, 32);
                    if (src && sz) read_guest_bytes(q, src, obj->cpu_data.data(), sz);
                }
                if (gl_ready) upload_buffer(obj);
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {5, {4, [this](wr::Process& q) { // CreateTexture2D(pDesc, pInitData, ppTex)
                U32 desc = arg(q, 1), init = arg(q, 2), out = arg(q, 3);
                U32 w = desc ? q.memory.load(desc + 0, 32) : 64;
                U32 h = desc ? q.memory.load(desc + 4, 32) : 64;
                U32 fmt = desc ? q.memory.load(desc + 16, 32) : 28;
                U32 bind = desc ? q.memory.load(desc + 32, 32) : 0x8;
                if (fmt != 28 && fmt != 29 && fmt != 87 && fmt != 91 && fmt != 61 && fmt != 65 && fmt != 45) {
                    std::fprintf(stderr, "[WA1-D3D11] CreateTexture2D UNHANDLED fmt=%u (%ux%u bind=0x%x)\n", fmt, w, h, bind);
                }
                auto obj = make_object(q, "ID3D11Texture2D", ensure_tex2d_vtbl(q));
                obj->width = w; obj->height = h; obj->format = fmt; obj->bind_flags = bind;
                if (gl_ready) {
                    glGenTextures(1, &obj->gl_tex);
                    if (w == 1920 && h == 1080 && present_count > 600) {
                        log_bg("[WA1-BG] CreateTexture2D 0x%08x(gl=%u fmt=%u bind=0x%x init=0x%08x) (tid=%u frame=%u)",
                               obj->guest_ptr, obj->gl_tex, fmt, bind, init, q.state().current_thread_id, present_count);
                    }
                    if (init) {
                        U32 src = q.memory.load(init + 0, 32);
                        U32 pitch = q.memory.load(init + 4, 32);
                        GLint ifmt; GLenum sfmt, stype; U32 bpp;
                        tex_format_info(fmt, ifmt, sfmt, stype, bpp);
                        U32 rp = pitch ? pitch : w * bpp;
                        std::vector<std::uint8_t> tmp(std::size_t(rp) * h);
                        if (src && !tmp.empty()) read_guest_bytes(q, src, tmp.data(), tmp.size());
                        upload_texture_2d(obj, src ? tmp.data() : nullptr, rp);
                    } else {
                        upload_texture_2d(obj, nullptr, 0);
                    }
                }
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {6, {3, [this](wr::Process& q) { // IDXGIObject::GetParent (via QI(IDXGIDevice))
                if (arg(q, 2)) q.memory.store(arg(q, 2), adapter_ptr, 32);
                return 0u;
            }}},
            {7, {4, [this](wr::Process& q) { // CreateShaderResourceView(pRes, pDesc, ppSRV)
                auto obj = make_object(q, "ID3D11ShaderResourceView", ensure_generic_vtbl(q, "ID3D11ShaderResourceView"));
                obj->target_res = arg(q, 1);
                if (arg(q, 3)) q.memory.store(arg(q, 3), obj->guest_ptr, 32);
                return 0u;
            }}},
            {9, {4, [this](wr::Process& q) { // CreateRenderTargetView(pRes, pDesc, ppRTV)
                auto obj = make_object(q, "ID3D11RenderTargetView", ensure_generic_vtbl(q, "ID3D11RenderTargetView"));
                obj->target_res = arg(q, 1);
                if (auto tex = find_obj(obj->target_res)) obj->is_backbuffer = tex->is_backbuffer;
                if (arg(q, 3)) q.memory.store(arg(q, 3), obj->guest_ptr, 32);
                return 0u;
            }}},
            {10, {4, [this](wr::Process& q) { // CreateDepthStencilView(pRes, pDesc, ppDSV)
                auto obj = make_object(q, "ID3D11DepthStencilView", ensure_generic_vtbl(q, "ID3D11DepthStencilView"));
                obj->target_res = arg(q, 1);
                if (arg(q, 3)) q.memory.store(arg(q, 3), obj->guest_ptr, 32);
                return 0u;
            }}},
            {11, {6, [this](wr::Process& q) { // CreateInputLayout(pDescs, NumElements, pBytecode, Len, ppIL)
                U32 descs = arg(q, 1), num = arg(q, 2), out = arg(q, 5);
                auto obj = make_object(q, "ID3D11InputLayout", ensure_generic_vtbl(q, "ID3D11InputLayout"));
                U32 auto_off[4] = {};
                if (descs) {
                    for (U32 i = 0; i < num; ++i) {
                        U32 e = descs + i * 28u;
                        U32 sem_ptr = q.memory.load(e + 0, 32);
                        if (!sem_ptr) continue;
                        std::string sem = q.read_string(sem_ptr, 64);
                    U32 sem_idx = q.memory.load(e + 4, 32);
                    U32 fmt = q.memory.load(e + 8, 32);
                    U32 slot = q.memory.load(e + 12, 32);
                    U32 off = q.memory.load(e + 16, 32);
                    InputElem ie;
                    ie.slot = slot;
                    if (sem == "POSITION" && sem_idx == 0) ie.loc = 0;
                    else if (sem == "NORMAL" && sem_idx == 0) ie.loc = 1;
                    else if (sem == "COLOR" && sem_idx == 0) ie.loc = 2;
                    else if (sem == "TEXCOORD" && sem_idx == 0) ie.loc = 3;
                    U32 byte_sz = 16;
                    switch (fmt) {
                    case 2: ie.comps = 4; ie.type = GL_FLOAT; byte_sz = 16; break;
                    case 6: ie.comps = 3; ie.type = GL_FLOAT; byte_sz = 12; break;
                    case 16: ie.comps = 2; ie.type = GL_FLOAT; byte_sz = 8; break;
                    case 41: ie.comps = 1; ie.type = GL_FLOAT; byte_sz = 4; break;
                    case 28: ie.comps = 4; ie.type = GL_UNSIGNED_BYTE; ie.normalized = true; byte_sz = 4; break;
                    case 87: ie.comps = 4; ie.type = GL_UNSIGNED_BYTE; ie.normalized = true; ie.bgra = true; byte_sz = 4; break;
                    default: ie.comps = 4; ie.type = GL_FLOAT; byte_sz = 16; break;
                    }
                    if (off == 0xFFFFFFFFu && slot < 4) off = auto_off[slot];
                    ie.offset = off;
                    if (slot < 4) auto_off[slot] = off + byte_sz;
                        if (ie.loc >= 0) obj->input_elems.push_back(ie);
                    }
                }
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {12, {5, [this](wr::Process& q) { // CreateVertexShader(pBytecode, len, pLinkage, ppVS)
                U32 ptr = arg(q, 1), len = arg(q, 2), out = arg(q, 4);
                auto obj = make_object(q, "ID3D11VertexShader", ensure_generic_vtbl(q, "ID3D11VertexShader"));
                std::vector<std::uint8_t> bc(len);
                if (ptr && len) read_guest_bytes(q, ptr, bc.data(), len);
                obj->shader_hash = fnv1a_64(bc.data(), bc.size());
                if (gl_ready) obj->gl_shader = compile_shader(GL_VERTEX_SHADER, glsl_vs_for_hash(obj->shader_hash));
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {15, {5, [this](wr::Process& q) { // CreatePixelShader(pBytecode, len, pLinkage, ppPS)
                U32 ptr = arg(q, 1), len = arg(q, 2), out = arg(q, 4);
                auto obj = make_object(q, "ID3D11PixelShader", ensure_generic_vtbl(q, "ID3D11PixelShader"));
                std::vector<std::uint8_t> bc(len);
                if (ptr && len) read_guest_bytes(q, ptr, bc.data(), len);
                obj->shader_hash = fnv1a_64(bc.data(), bc.size());
                if (gl_ready) obj->gl_shader = compile_shader(GL_FRAGMENT_SHADER, glsl_ps_for_hash(obj->shader_hash));
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {20, {3, [this](wr::Process& q) { // CreateBlendState
                U32 d = arg(q, 1), out = arg(q, 2);
                auto obj = make_object(q, "ID3D11BlendState", ensure_generic_vtbl(q, "ID3D11BlendState"));
                if (d) {
                    obj->blend.enabled = q.memory.load(d + 8, 32) != 0;
                    obj->blend.src_blend = q.memory.load(d + 12, 32);
                    obj->blend.dst_blend = q.memory.load(d + 16, 32);
                    obj->blend.blend_op = q.memory.load(d + 20, 32);
                    obj->blend.src_alpha = q.memory.load(d + 24, 32);
                    obj->blend.dst_alpha = q.memory.load(d + 28, 32);
                    obj->blend.alpha_op = q.memory.load(d + 32, 32);
                    obj->blend.write_mask = q.memory.load(d + 36, 8);
                }
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {21, {3, [this](wr::Process& q) { // CreateDepthStencilState
                U32 d = arg(q, 1), out = arg(q, 2);
                auto obj = make_object(q, "ID3D11DepthStencilState", ensure_generic_vtbl(q, "ID3D11DepthStencilState"));
                if (d) {
                    obj->depth.depth_enable = q.memory.load(d + 0, 32) != 0;
                    obj->depth.depth_write = q.memory.load(d + 4, 32) != 0;
                    obj->depth.depth_func = q.memory.load(d + 8, 32);
                }
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {22, {3, [this](wr::Process& q) { // CreateRasterizerState
                U32 d = arg(q, 1), out = arg(q, 2);
                auto obj = make_object(q, "ID3D11RasterizerState", ensure_generic_vtbl(q, "ID3D11RasterizerState"));
                if (d) {
                    obj->raster.cull_mode = q.memory.load(d + 4, 32);
                    obj->raster.front_ccw = q.memory.load(d + 8, 32) != 0;
                    obj->raster.scissor_enable = q.memory.load(d + 28, 32) != 0;
                }
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {23, {3, [this](wr::Process& q) { // CreateSamplerState
                U32 d = arg(q, 1), out = arg(q, 2);
                auto obj = make_object(q, "ID3D11SamplerState", ensure_generic_vtbl(q, "ID3D11SamplerState"));
                if (d) {
                    obj->sampler.filter = q.memory.load(d + 0, 32);
                    obj->sampler.addr_u = q.memory.load(d + 4, 32);
                    obj->sampler.addr_v = q.memory.load(d + 8, 32);
                }
                if (out) q.memory.store(out, obj->guest_ptr, 32);
                return 0u;
            }}},
            {29, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), 0xFFFFFFFFu, 32); return 0u; }}},
            {30, {4, [](wr::Process& q) { if (arg(q, 3)) q.memory.store(arg(q, 3), 1u, 32); return 0u; }}},
            {37, {1, [](wr::Process&) { return 0xb000u; }}}, // GetFeatureLevel -> 11_0
            {40, {2, [this](wr::Process& q) { if (arg(q, 1)) q.memory.store(arg(q, 1), context_ptr, 32); return 0u; }}},
        });
    }
};

} // namespace

void install_d3d11(wr::Process& process) {
    auto st = std::make_shared<D3D11State>();

    auto bind = [&](const std::string& dll, const std::string& name, unsigned args, std::function<U32(wr::Process&)> fn) {
        process.replace_api(dll, name, args, std::move(fn));
    };

    bind("dxgi.dll", "CreateDXGIFactory", 2, [st](wr::Process& q) {
        U32 out = arg(q, 1);
        if (!st->factory_ptr) {
            auto obj = st->make_object(q, "IDXGIFactory", st->ensure_factory_vtbl(q));
            st->factory_ptr = obj->guest_ptr;
        }
        if (out) q.memory.store(out, st->factory_ptr, 32);
        return 0u;
    });

    bind("d3d11.dll", "D3D11CreateDevice", 10, [st](wr::Process& q) {
        U32 ppDev = arg(q, 7), pFL = arg(q, 8), ppCtx = arg(q, 9);
        // Initialize OpenGL context right here so shaders/textures created before SwapChain compile immediately!
        st->init_gl(1280, 720);
        if (!st->device_ptr) {
            auto dev = st->make_object(q, "ID3D11Device", st->ensure_device_vtbl(q));
            auto ctx = st->make_object(q, "ID3D11DeviceContext", st->ensure_context_vtbl(q));
            st->device_ptr = dev->guest_ptr;
            st->context_ptr = ctx->guest_ptr;
        }
        if (ppDev) q.memory.store(ppDev, st->device_ptr, 32);
        if (pFL) q.memory.store(pFL, 0xb000u, 32);
        if (ppCtx) q.memory.store(ppCtx, st->context_ptr, 32);
        return 0u;
    });
}

} // namespace wa1
