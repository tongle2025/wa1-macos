#include "wa1_shims.hpp"
#include "wa1_host.hpp"
#include "wa1_fs.hpp"
#include "wa1_scheduler.hpp"
#include "wa1_d3d11.hpp"
#include "wa1_audio.hpp"
#include "wa1_ffmpeg.hpp"
#include <winrecomp/image.hpp>
#include <winrecomp/process.hpp>
#include <winrecomp/win32_state.hpp>
#include <opus.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_map>

bool compiled_step(wr::Cpu&, wr::Memory&, std::uint64_t&);
unsigned compiled_block_step(wr::Cpu&, wr::Memory&, std::uint64_t&, unsigned, wr::U32);

struct NativeOpusEntry {
    OpusDecoder* dec = nullptr;
    int channels = 0;
    int fs = 0;
};
static std::unordered_map<wr::U32, NativeOpusEntry> g_opus_decoders;

static void destroy_native_opus(wr::U32 st_va) {
    auto it = g_opus_decoders.find(st_va);
    if (it != g_opus_decoders.end()) {
        if (it->second.dec) opus_decoder_destroy(it->second.dec);
        g_opus_decoders.erase(it);
    }
}

static bool wa1_step(wr::Cpu& cpu, wr::Memory& mem, std::uint64_t& budget) {
    // Native ARM64 fast path for STING LZ77 decompressor loop (0x004b57d0..0x004b5858)
    if (__builtin_expect(cpu.eip == 0x004b57d0u, 0)) {
        const wr::U32 hdr = cpu.r[wr::EAX];
        const wr::U32 dst_va = cpu.r[wr::ESI];
        const wr::U32 uncomp_size = mem.load(hdr + 4, 32);
        const wr::U32 token_count = mem.load(hdr + 8, 32);
        const wr::U32 data_off = mem.load(hdr + 12, 32);
        if (token_count > 0 && uncomp_size > 0 && uncomp_size <= 128u * 1024u * 1024u) {
            const wr::U32 flag_va = hdr + 16u;
            const wr::U32 flag_bytes = (token_count + 7u) >> 3;
            static thread_local std::vector<std::uint8_t> flags_buf;
            static thread_local std::vector<std::uint8_t> out_buf;
            flags_buf.resize(flag_bytes);
            out_buf.resize(uncomp_size);
            mem.copy_out(flag_va, std::span<std::uint8_t>(flags_buf.data(), flag_bytes));

            wr::U32 data_va = hdr + data_off;
            std::size_t out_pos = 0;
            std::size_t flag_idx = 0;
            std::uint8_t fbyte = 0;
            unsigned bits = 0;

            auto scope = mem.execution_scope();
            const std::uint8_t* dp = nullptr;
            std::size_t dp_rem = 0;
            auto refill = [&]() -> bool {
                auto sp = scope.readable(data_va, 4096);
                if (sp.empty()) sp = scope.readable(data_va, 1);
                if (sp.empty()) return false;
                dp = sp.data();
                dp_rem = sp.size();
                return true;
            };
            auto read_u8 = [&]() -> std::uint8_t {
                if (dp_rem == 0) {
                    if (!refill()) return static_cast<std::uint8_t>(mem.load(data_va++, 8));
                }
                std::uint8_t v = *dp++;
                --dp_rem;
                ++data_va;
                return v;
            };

            for (wr::U32 t = 0; t < token_count; ++t) {
                if (bits == 0) {
                    fbyte = flags_buf[flag_idx++];
                    bits = 8;
                }
                const std::uint8_t b0 = read_u8();
                if (fbyte & 0x80u) {
                    const std::uint8_t b1 = read_u8();
                    const std::size_t dist = b0;
                    const std::size_t len = std::size_t(b1) + 3u;
                    std::size_t src_pos = out_pos - dist;
                    for (std::size_t k = 0; k < len && out_pos < uncomp_size; ++k) {
                        out_buf[out_pos++] = out_buf[src_pos++];
                    }
                } else {
                    if (out_pos < uncomp_size) out_buf[out_pos++] = b0;
                }
                fbyte <<= 1;
                --bits;
            }
            mem.copy_in(dst_va, std::span<const std::uint8_t>(out_buf.data(), out_pos));
        }
        cpu.eip = 0x004b5858u;
        return true;
    }
    // Native ARM64 fast path #2: 0x00427e08 linear ID scan loop
    if (__builtin_expect(cpu.eip == 0x00427e08u, 0)) {
        wr::U32 idx = cpu.r[wr::EAX];
        const wr::U32 cnt = cpu.r[wr::ESI];
        wr::U32 ptr = cpu.r[wr::EDI];
        const wr::U32 key = cpu.r[wr::EDX];
        while (idx < cnt) {
            if (mem.load(ptr, 32) == key) {
                cpu.r[wr::EAX] = idx;
                cpu.r[wr::EDI] = ptr;
                cpu.eip = 0x00427e16u;
                return true;
            }
            ++idx;
            ptr += 12u;
        }
        cpu.r[wr::EAX] = idx;
        cpu.r[wr::EDI] = ptr;
        cpu.eip = 0x00427e1au;
        return true;
    }
    // Native ARM64 fast path #3: 0x004b6803 Opus/Vorbis float->int16 PCM clamp loop
    if (__builtin_expect(cpu.eip == 0x004b6803u, 0)) {
        const wr::U32 src_va = cpu.r[wr::EBX];
        const wr::U32 dst_va = cpu.r[wr::ECX];
        const std::int32_t start = static_cast<std::int32_t>(cpu.r[wr::EDX]);
        const std::int32_t total = static_cast<std::int32_t>(mem.load(cpu.r[wr::EDI] + 8u, 32) * cpu.r[wr::ESI]);
        float scale = 0.f, min_v = 0.f, max_v = 0.f;
        std::memcpy(&scale, cpu.fp.bytes.data() + 160 + 4 * 16, 4);
        std::memcpy(&min_v, cpu.fp.bytes.data() + 160 + 3 * 16, 4);
        std::memcpy(&max_v, cpu.fp.bytes.data() + 160 + 2 * 16, 4);
        const std::int32_t n = std::max<std::int32_t>(1, total - start);
        static thread_local std::vector<float> fbuf;
        static thread_local std::vector<std::int16_t> ibuf;
        fbuf.resize(static_cast<std::size_t>(n));
        ibuf.resize(static_cast<std::size_t>(n));
        mem.copy_out(src_va + wr::U32(start) * 4u,
                     std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(fbuf.data()), std::size_t(n) * 4u));
        for (std::int32_t i = 0; i < n; ++i) {
            float v = fbuf[i] * scale;
            if (v <= min_v) v = min_v;
            else if (v >= max_v) v = max_v;
            ibuf[i] = static_cast<std::int16_t>(std::lrintf(v));
        }
        mem.copy_in(dst_va + wr::U32(start) * 2u,
                    std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(ibuf.data()), std::size_t(n) * 2u));
        cpu.r[wr::EDX] = static_cast<wr::U32>(start + n);
        cpu.eip = 0x004b6840u;
        return true;
    }
    // Native ARM64 fast path #4: 0x004bc4b0 CELT/Opus vector gain multiply loop
    if (__builtin_expect(cpu.eip == 0x004bc4b0u, 0)) {
        const wr::U32 src_va = cpu.r[wr::EBX];
        const wr::U32 dst_va = cpu.r[wr::EDI];
        const std::int32_t start = static_cast<std::int32_t>(cpu.r[wr::ESI]);
        const std::int32_t limit_i = static_cast<std::int32_t>(cpu.r[wr::EAX]);
        const std::int32_t n = std::max<std::int32_t>(1, limit_i - start);
        float scale = 0.f;
        std::memcpy(&scale, cpu.fp.bytes.data() + 160 + 1 * 16, 4);
        static thread_local std::vector<float> vbuf;
        vbuf.resize(static_cast<std::size_t>(n));
        mem.copy_out(src_va, std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(vbuf.data()), std::size_t(n) * 4u));
        for (std::int32_t i = 0; i < n; ++i) vbuf[i] *= scale;
        mem.copy_in(dst_va, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(vbuf.data()), std::size_t(n) * 4u));
        cpu.r[wr::ESI] = static_cast<wr::U32>(start + n);
        cpu.r[wr::EBX] = src_va + wr::U32(n) * 4u;
        cpu.r[wr::EDI] = dst_va + wr::U32(n) * 4u;
        cpu.eip = 0x004bc4c7u;
        return true;
    }
    // Native ARM64 fast path #5: 0x004be040 CELT/Opus PRNG noise-fill loop
    if (__builtin_expect(cpu.eip == 0x004be040u, 0)) {
        wr::U32 seed = cpu.r[wr::EAX];
        const wr::U32 dst_va = cpu.r[wr::ECX];
        const wr::U32 src_va = cpu.r[wr::ESI] + dst_va;
        const wr::U32 n = cpu.r[wr::EDX];
        float c3 = 0.f, c2 = 0.f;
        std::memcpy(&c3, cpu.fp.bytes.data() + 160 + 3 * 16, 4);
        std::memcpy(&c2, cpu.fp.bytes.data() + 160 + 2 * 16, 4);
        if (n > 0) {
            static thread_local std::vector<float> nbuf;
            nbuf.resize(n);
            mem.copy_out(src_va, std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(nbuf.data()), std::size_t(n) * 4u));
            for (wr::U32 i = 0; i < n; ++i) {
                seed = seed * 0x19660du + 0x3c6ef35fu;
                nbuf[i] += (seed & 0x8000u) ? c3 : c2;
            }
            mem.copy_in(dst_va, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(nbuf.data()), std::size_t(n) * 4u));
        }
        cpu.r[wr::EAX] = seed;
        cpu.r[wr::ECX] = dst_va + n * 4u;
        cpu.r[wr::EDX] = 0u;
        cpu.eip = 0x004be06du;
        return true;
    }
    // Native ARM64 fast path #6: 0x0049cfcc state checksum loop (Adler-like dword sum)
    if (__builtin_expect(cpu.eip == 0x0049cfccu, 0)) {
        const wr::U32 ebp = cpu.r[wr::EBP];
        const wr::U32 n = mem.load(ebp - 0x18u, 32);
        wr::U32 i = mem.load(ebp - 0x0cu, 32);
        if (i < n) {
            const wr::U32 data_va = mem.load(ebp - 0x10u, 32);
            wr::U32 s0 = mem.load(ebp - 0x2cu, 32);
            wr::U32 s1 = mem.load(ebp - 0x28u, 32);
            const wr::U32 rem = n - i;
            static thread_local std::vector<wr::U32> hbuf;
            hbuf.resize(rem);
            mem.copy_out(data_va + i * 4u,
                         std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(hbuf.data()), std::size_t(rem) * 4u));
            for (wr::U32 k = 0; k < rem; ++k) {
                s0 += hbuf[k];
                s1 -= s0;
            }
            mem.store(ebp - 0x2cu, s0, 32);
            mem.store(ebp - 0x28u, s1, 32);
            mem.store(ebp - 0x0cu, n, 32);
        }
        cpu.eip = 0x0049d01bu;
        return true;
    }
    // Optional bitmask to A/B-test MotionPortrait / Mutex hooks via WA1_HOOK_MASK (hex, default all-on)
    static const wr::U32 hook_mask = []() -> wr::U32 {
        if (const char* s = std::getenv("WA1_HOOK_MASK")) return static_cast<wr::U32>(std::strtoul(s, nullptr, 0));
        return 0xFFFFFFFFu;
    }();
    // Native ARM64 fast path #7: 0x00439d7b MotionPortrait mesh VB packing loop (~10.5% of Yuki scene)
    if (__builtin_expect((hook_mask & 1u) && cpu.eip == 0x00439d7bu, 0)) {
        const wr::U32 esi = cpu.r[wr::ESI];
        const wr::U32 count = mem.load(esi, 32);
        const wr::U32 dst_va = cpu.r[wr::EAX];
        if (count > 0 && dst_va) {
            const wr::U32 scale_bits = mem.load(0x00614010u, 32);
            float scale = 255.0f;
            std::memcpy(&scale, &scale_bits, 4);
            const wr::U32 pos_va = mem.load(esi + 0x18u, 32);
            const wr::U32 col_va = mem.load(esi + 0x1cu, 32);
            const wr::U32 uv_va  = mem.load(esi + 0x20u, 32);
            static thread_local std::vector<float> pos_buf, col_buf, uv_buf;
            static thread_local std::vector<std::uint8_t> dst_buf;
            pos_buf.resize(std::size_t(count) * 3u);
            uv_buf.resize(std::size_t(count) * 2u);
            dst_buf.resize(std::size_t(count) * 36u);
            mem.copy_out(pos_va, std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(pos_buf.data()), std::size_t(count) * 12u));
            mem.copy_out(uv_va,  std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(uv_buf.data()),  std::size_t(count) * 8u));
            mem.copy_out(dst_va, std::span<std::uint8_t>(dst_buf.data(), std::size_t(count) * 36u));
            if (col_va) {
                col_buf.resize(std::size_t(count) * 4u);
                mem.copy_out(col_va, std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(col_buf.data()), std::size_t(count) * 16u));
            }
            for (wr::U32 i = 0; i < count; ++i) {
                std::uint8_t* v = dst_buf.data() + std::size_t(i) * 36u;
                std::memcpy(v + 0,  &pos_buf[std::size_t(i) * 3u], 12);
                std::memcpy(v + 28, &uv_buf[std::size_t(i) * 2u],  8);
                wr::U32 rgba = 0xFFFFFFFFu;
                if (col_va) {
                    const float* c = &col_buf[std::size_t(i) * 4u];
                    const std::uint8_t r = static_cast<std::uint8_t>(static_cast<std::int32_t>(c[0] * scale));
                    const std::uint8_t g = static_cast<std::uint8_t>(static_cast<std::int32_t>(c[1] * scale));
                    const std::uint8_t b = static_cast<std::uint8_t>(static_cast<std::int32_t>(c[2] * scale));
                    const std::uint8_t a = static_cast<std::uint8_t>(static_cast<std::int32_t>(c[3] * scale));
                    rgba = (wr::U32(a) << 24) | (wr::U32(b) << 16) | (wr::U32(g) << 8) | wr::U32(r);
                }
                std::memcpy(v + 24, &rgba, 4);
            }
            mem.copy_in(dst_va, std::span<const std::uint8_t>(dst_buf.data(), std::size_t(count) * 36u));
        }
        cpu.r[wr::EDI] = count;
        cpu.r[wr::EBX] = count * 16u;
        cpu.r[wr::EDX] = dst_va + 8u + count * 36u;
        cpu.eip = 0x00439e43u;
        return true;
    }
    // Native ARM64 fast path #8: 0x004222f0 MotionPortrait Debug-compiled part-ID getter (~9.1% of Yuki scene)
    if (__builtin_expect((hook_mask & 2u) && cpu.eip == 0x004222f0u, 0)) {
        const wr::U32 esp = cpu.r[wr::ESP];
        const wr::U32 ret = mem.load(esp, 32);
        const wr::U32 obj = mem.load(esp + 4u, 32);
        const std::int32_t idx = static_cast<std::int32_t>(mem.load(esp + 8u, 32));
        const std::int32_t cnt = static_cast<std::int32_t>(mem.load(obj + 0x1c90u, 32));
        wr::U32 res = 0xFFFFFFFFu;
        if (idx < cnt) {
            const wr::U32 arr = mem.load(obj + 0x1c8cu, 32);
            res = mem.load(arr + static_cast<wr::U32>(idx) * 0x54u + 4u, 32);
        } else if (idx == cnt) {
            res = 0x83u;
        }
        cpu.r[wr::EAX] = res;
        cpu.r[wr::ESP] = esp + 4u;
        cpu.eip = ret;
        return true;
    }
    // Native ARM64 fast path #9: 0x004222a0 MotionPortrait Debug-compiled part-count getter
    if (__builtin_expect((hook_mask & 2u) && cpu.eip == 0x004222a0u, 0)) {
        const wr::U32 esp = cpu.r[wr::ESP];
        const wr::U32 ret = mem.load(esp, 32);
        const wr::U32 obj = mem.load(esp + 4u, 32);
        const wr::U32 cnt = mem.load(obj + 0x1c90u, 32);
        cpu.r[wr::EAX] = cnt ? (cnt + 1u) : 0u;
        cpu.r[wr::ESP] = esp + 4u;
        cpu.eip = ret;
        return true;
    }
    // Native ARM64 fast path #10: 0x00421e70 MotionPortrait Debug-compiled part-pointer lookup
    if (__builtin_expect((hook_mask & 2u) && cpu.eip == 0x00421e70u, 0)) {
        const wr::U32 esp = cpu.r[wr::ESP];
        const wr::U32 ret = mem.load(esp, 32);
        const wr::U32 obj = mem.load(esp + 4u, 32);
        const wr::U32 target = mem.load(esp + 8u, 32);
        const std::int32_t cnt = static_cast<std::int32_t>(mem.load(obj + 0x1c90u, 32));
        const std::int32_t n_parts = cnt ? (cnt + 1) : 0;
        wr::U32 res = 0u;
        if (n_parts == 0) {
            const wr::U32 idx = (target == 2u) ? 2u : 0u;
            const wr::U32 tbl = mem.load(obj + 0x2648u, 32);
            res = mem.load(tbl + idx * 4u, 32);
        } else {
            const wr::U32 arr = mem.load(obj + 0x1c8cu, 32);
            for (std::int32_t i = 0; i < n_parts; ++i) {
                const wr::U32 pid = (i < cnt) ? mem.load(arr + static_cast<wr::U32>(i) * 0x54u + 4u, 32) : 0x83u;
                if (pid == target) {
                    const wr::U32 b = mem.load(obj + pid + 0x2650u, 8);
                    const wr::U32 tbl = mem.load(obj + 0x2648u, 32);
                    res = mem.load(tbl + b * 4u, 32);
                    break;
                }
            }
        }
        cpu.r[wr::EAX] = res;
        cpu.r[wr::ESP] = esp + 4u;
        cpu.eip = ret;
        return true;
    }
    // Native ARM64 fast path #11: 0x0041c258 MotionPortrait inner blendshape dot-product loop (~2.5% of Yuki scene)
    if (__builtin_expect((hook_mask & 4u) && cpu.eip == 0x0041c258u, 0)) {
        const wr::U32 ebp = cpu.r[wr::EBP];
        std::int32_t k = static_cast<std::int32_t>(mem.load(ebp - 0x1b0u, 32)) - 1;
        if (k >= 0) {
            auto load_f = [&](wr::U32 va) -> float {
                wr::U32 bits = mem.load(va, 32);
                float f; std::memcpy(&f, &bits, 4); return f;
            };
            float acc_x = load_f(ebp - 0x1e0u);
            float acc_y = load_f(ebp - 0x1ecu);
            const wr::U32 idx_arr = mem.load(ebp - 0x1d4u, 32);
            const wr::U32 stride = mem.load(ebp - 0x1f8u, 32);
            const wr::U32 base_ptr = mem.load(ebp - 0x12cu, 32);
            const wr::U32 weights_ptr = mem.load(ebp + 0x0cu, 32);
            for (; k >= 0; --k) {
                const wr::U32 idx = mem.load(idx_arr + static_cast<wr::U32>(k) * 4u, 32);
                const wr::U32 p = base_ptr + idx * stride * 4u;
                const float w = load_f(weights_ptr + idx * 4u);
                acc_x += w * load_f(p);
                acc_y += w * load_f(p + 4u);
            }
            wr::U32 bx, by;
            std::memcpy(&bx, &acc_x, 4);
            std::memcpy(&by, &acc_y, 4);
            mem.store(ebp - 0x1e0u, bx, 32);
            mem.store(ebp - 0x1ecu, by, 32);
        }
        mem.store(ebp - 0x14u, static_cast<wr::U32>(k), 32);
        cpu.eip = 0x0041c2e6u;
        return true;
    }
    // Native ARM64 fast path #12: 0x0041d92f MotionPortrait 3x4 matrix + weight vertex morph loop (~3.3% of Yuki scene)
    if (__builtin_expect((hook_mask & 8u) && cpu.eip == 0x0041d92fu, 0)) {
        const wr::U32 ebp = cpu.r[wr::EBP];
        const std::int32_t i0 = static_cast<std::int32_t>(mem.load(ebp - 0x08u, 32));
        const std::int32_t count = static_cast<std::int32_t>(mem.load(ebp - 0x230u, 32));
        if (i0 < count) {
            auto load_f = [&](wr::U32 va) -> float {
                wr::U32 bits = mem.load(va, 32);
                float f; std::memcpy(&f, &bits, 4); return f;
            };
            auto store_f = [&](wr::U32 va, float f) {
                wr::U32 bits; std::memcpy(&bits, &f, 4); mem.store(va, bits, 32);
            };
            const float c_mul  = load_f(0x00613ea8u);
            const float c_add  = load_f(0x006141a4u);
            const float c_zero = load_f(0x00613cf8u);
            const float c_one  = load_f(0x00613de8u);
            wr::U32 idx_ptr    = mem.load(ebp - 0x224u, 32);
            const wr::U32 xy_arr  = mem.load(ebp - 0x260u, 32);
            const wr::U32 z_arr   = mem.load(ebp - 0x254u, 32);
            const wr::U32 w_arr   = mem.load(ebp - 0x248u, 32);
            const wr::U32 stride  = mem.load(ebp - 0x0f8u, 32);
            const wr::U32 out_base= mem.load(ebp - 0x0e0u, 32);
            const float arg18  = load_f(ebp + 0x18u);
            const float arg14  = load_f(ebp + 0x14u);
            const float z_off  = load_f(ebp - 0x23cu);
            const float m00 = load_f(ebp - 0x128u), m01 = load_f(ebp - 0x14cu), m02 = load_f(ebp - 0x170u), m03 = load_f(ebp - 0x194u);
            const float m10 = load_f(ebp - 0x134u), m11 = load_f(ebp - 0x158u), m12 = load_f(ebp - 0x17cu), m13 = load_f(ebp - 0x1a0u);
            const float m20 = load_f(ebp - 0x140u), m21 = load_f(ebp - 0x164u), m22 = load_f(ebp - 0x188u), m23 = load_f(ebp - 0x1acu);
            static const bool trace_mp = (std::getenv("WA1_TRACE_MP") != nullptr);
            if (trace_mp && count == 446 && wa1::host().present_count >= 1050 && wa1::host().present_count <= 1350) {
                std::fprintf(stderr, "[MP-M] f=%d m01=%.5f m03=%.5f m13=%.5f\n",
                             wa1::host().present_count, m01, m03, m13);
            }
            for (std::int32_t i = i0; i < count; ++i) {
                const wr::U32 vidx = mem.load(idx_ptr, 16);
                idx_ptr += 2u;
                const float x = load_f(xy_arr + vidx * 12u) * c_mul + c_add;
                const float y = load_f(xy_arr + vidx * 12u + 4u) * c_mul + c_add;
                const float z = load_f(z_arr + vidx * 4u);
                const wr::U32 out_p = out_base + vidx * stride;
                const float w = arg18 * load_f(w_arr + vidx * 4u);
                if (w == c_zero) {
                    store_f(out_p + 0u, x);
                    store_f(out_p + 4u, y);
                    store_f(out_p + 8u, z + z_off + arg14);
                } else {
                    const float ow = c_one - w;
                    const float tx = m00 * x + m01 * y + m02 * z + m03;
                    const float ty = m10 * x + m11 * y + m12 * z + m13;
                    const float tz = m20 * x + m21 * y + m22 * z + m23;
                    store_f(out_p + 0u, w * tx + ow * x);
                    store_f(out_p + 4u, w * ty + ow * y);
                    store_f(out_p + 8u, w * tz + (z + z_off) * ow + arg14);
                }
            }
            mem.store(ebp - 0x224u, idx_ptr, 32);
            mem.store(ebp - 0x08u, static_cast<wr::U32>(count), 32);
        }
        cpu.eip = 0x0041dae6u;
        return true;
    }
    // Native ARM64 fast path #13: 0x004e9afc _RTC_CheckEsp (MSVC Debug stack check)
    if (__builtin_expect(cpu.eip == 0x004e9afcu, 0)) {
        if (cpu.flags & wr::ZF) {
            const wr::U32 esp = cpu.r[wr::ESP];
            cpu.eip = mem.load(esp, 32);
            cpu.r[wr::ESP] = esp + 4u;
            return true;
        }
    }
    // Native ARM64 fast path #14: 0x0045e660 / 0x0045e6a4 / 0x0045e72f 1920x1080 CPU pixel filters (invert/gray/desat)
    if (__builtin_expect(cpu.eip == 0x0045e660u || cpu.eip == 0x0045e6a4u || cpu.eip == 0x0045e72fu, 0)) {
        const wr::U32 va = cpu.r[wr::EAX];
        const wr::U32 count = cpu.r[wr::ESI];
        if (count > 0 && va) {
            static thread_local std::vector<std::uint8_t> px;
            const std::size_t bytes = std::size_t(count) * 4u;
            px.resize(bytes);
            mem.copy_out(va, std::span<std::uint8_t>(px.data(), bytes));
            std::uint8_t* p = px.data();
            if (cpu.eip == 0x0045e660u) {
                for (wr::U32 i = 0; i < count; ++i, p += 4) {
                    p[0] ^= 0xFFu; p[1] ^= 0xFFu; p[2] ^= 0xFFu;
                }
            } else if (cpu.eip == 0x0045e6a4u) {
                for (wr::U32 i = 0; i < count; ++i, p += 4) {
                    const std::uint8_t g = static_cast<std::uint8_t>((p[0] * 29u + p[1] * 150u + p[2] * 76u) >> 8);
                    p[0] = g; p[1] = g; p[2] = g;
                }
            } else {
                for (wr::U32 i = 0; i < count; ++i, p += 4) {
                    const wr::U32 g = (p[0] * 29u + p[1] * 150u + p[2] * 76u) >> 8;
                    p[0] = static_cast<std::uint8_t>((g + p[0]) >> 1);
                    p[1] = static_cast<std::uint8_t>((g + p[1]) >> 1);
                    p[2] = static_cast<std::uint8_t>((g + p[2]) >> 1);
                }
            }
            mem.copy_in(va, std::span<const std::uint8_t>(px.data(), bytes));
        }
        if (cpu.eip == 0x0045e660u) {
            cpu.r[wr::EAX] = va + count * 4u;
            cpu.r[wr::ESI] = 0u;
            cpu.eip = 0x0045e66eu;
        } else if (cpu.eip == 0x0045e6a4u) {
            cpu.r[wr::ESI] = 0u;
            cpu.eip = 0x0045e6e0u;
        } else {
            mem.store(cpu.r[wr::ESP] + 0x14u, 0u, 32);
            cpu.r[wr::EBP] = mem.load(cpu.r[wr::ESP] + 0x18u, 32);
            cpu.eip = 0x0045e777u;
        }
        return true;
    }
    // Native ARM64 fast path #15: 0x004a9d00 SSE2 1024-sample audio volume scale & saturating channel mix
    if (__builtin_expect(cpu.eip == 0x004a9d00u, 0)) {
        const wr::U32 edx = cpu.r[wr::EDX];
        const wr::U32 edi = cpu.r[wr::EDI];
        const wr::U32 esi = cpu.r[wr::ESI];
        auto load_f = [&](wr::U32 va) -> float {
            wr::U32 b = mem.load(va, 32); float f; std::memcpy(&f, &b, 4); return f;
        };
        const float vol = load_f(edx + 0x44u + edi * 4u) * load_f(0x0062df34u) * load_f(0x0061416cu);
        const std::int16_t gain = static_cast<std::int16_t>(static_cast<std::int32_t>(vol));
        std::int16_t ch[1024];
        mem.copy_out(esi, std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(ch), sizeof(ch)));
        auto sat16 = [](std::int32_t v) -> std::int16_t {
            if (v > 32767) return 32767;
            if (v < -32768) return -32768;
            return static_cast<std::int16_t>(v);
        };
        for (int i = 0; i < 1024; ++i) {
            const std::int32_t hi = (std::int32_t(ch[i]) * std::int32_t(gain)) >> 16;
            ch[i] = sat16(hi + hi);
        }
        mem.copy_in(esi, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(ch), sizeof(ch)));
        if (edi != 0u) {
            const wr::U32 ring = mem.load(edx + 0x30d0u, 32) & 3u;
            const wr::U32 dst_va = edx + 0xd0u + (ring << 11);
            std::int16_t dst[1024];
            mem.copy_out(dst_va, std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(dst), sizeof(dst)));
            for (int i = 0; i < 1024; ++i) dst[i] = sat16(std::int32_t(dst[i]) + std::int32_t(ch[i]));
            mem.copy_in(dst_va, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(dst), sizeof(dst)));
        }
        cpu.eip = 0x004a9d89u;
        return true;
    }
    // Native ARM64 fast path #16: 0x00422750 / 0x00422800 MotionPortrait Debug-compiled grid_x / grid_y lookup (~9.5% of Yuki scene)
    if (__builtin_expect((hook_mask & 16u) && (cpu.eip == 0x00422750u || cpu.eip == 0x00422800u), 0)) {
        const bool is_y = (cpu.eip == 0x00422800u);
        const wr::U32 esp = cpu.r[wr::ESP];
        const wr::U32 ret = mem.load(esp, 32);
        const wr::U32 grid = mem.load(esp + 4u, 32);
        auto load_f = [&](wr::U32 va) -> float {
            wr::U32 b = mem.load(va, 32); float f; std::memcpy(&f, &b, 4); return f;
        };
        float coord = load_f(esp + 8u);
        if (coord < 0.0f) coord = 0.0f;
        if (coord > 1.0f) coord = 1.0f;
        const float scale = load_f(0x00613f9cu);
        const std::int32_t lut_idx = static_cast<std::int32_t>(scale * coord);
        const wr::U32 lut = mem.load(grid + (is_y ? 0x4cu : 0x48u), 32);
        std::int32_t k = static_cast<std::int32_t>(mem.load(lut + static_cast<wr::U32>(lut_idx), 8));
        const wr::U32 pts = mem.load(grid + 0x1cu, 32);
        if (!is_y) {
            const std::int32_t max_x = static_cast<std::int32_t>(mem.load(grid + 0x08u, 32));
            while (k < max_x) {
                if (!(load_f(pts + static_cast<wr::U32>(k) * 8u) <= coord)) break;
                ++k;
            }
        } else {
            const std::int32_t max_y = static_cast<std::int32_t>(mem.load(grid + 0x0cu, 32));
            const std::int32_t stride = static_cast<std::int32_t>(mem.load(grid + 0x08u, 32)) + 1;
            while (k < max_y) {
                if (!(load_f(pts + static_cast<wr::U32>(k * stride) * 8u + 4u) >= coord)) break;
                ++k;
            }
        }
        cpu.r[wr::EAX] = static_cast<wr::U32>(k - 1);
        cpu.r[wr::ESP] = esp + 4u;
        cpu.eip = ret;
        return true;
    }
    // Native ARM64 fast path #17: 0x0048d080 CMutex::Unlock & 0x0048e430 UnlockWrapper uncontended fast path (99.99% of unlocks)
    if (__builtin_expect((hook_mask & 32u) && (cpu.eip == 0x0048d080u || cpu.eip == 0x0048e430u), 0)) {
        const wr::U32 mtx = (cpu.eip == 0x0048e430u) ? (cpu.r[wr::ECX] + 4u) : cpu.r[wr::ECX];
        const wr::U32 ref = mem.load(mtx + 8u, 32);
        if (ref > 1u) {
            mem.store(mtx + 8u, ref - 1u, 32);
            const wr::U32 esp = cpu.r[wr::ESP];
            cpu.eip = mem.load(esp, 32);
            cpu.r[wr::ESP] = esp + 4u;
            return true;
        }
        if (ref == 1u && mem.load(mtx + 0x0cu, 32) == 0u) {
            mem.store(mtx + 0x10u, 0xFFFFFFFFu, 32);
            mem.store(mtx + 8u, 0u, 32);
            const wr::U32 esp = cpu.r[wr::ESP];
            cpu.eip = mem.load(esp, 32);
            cpu.r[wr::ESP] = esp + 4u;
            return true;
        }
    }
    // Native ARM64 fast path #17b: 0x0048e3f0 LockWrapper & 0x0048d170 CMutex::Lock uncontended fast path (#1 hotspot on Yuki & Save/Load)
    if (__builtin_expect((hook_mask & 32u) && (cpu.eip == 0x0048e3f0u || cpu.eip == 0x0048d170u), 0)) {
        const wr::U32 mtx = (cpu.eip == 0x0048e3f0u) ? (cpu.r[wr::ECX] + 4u) : cpu.r[wr::ECX];
        if (mem.load(mtx + 8u, 32) == 0u) {
            wr::U32 owner = 0u;
            const wr::U32 tm = mem.load(0x10661a2cu, 32);
            if (tm) {
                const wr::U32 cur_tid = cpu.fs_valid ? mem.load(cpu.fs_base + 0x24u, 32) : 1u;
                for (wr::U32 off = 8u; off < 0x28u && !owner; off += 4u) {
                    wr::U32 node = mem.load(tm + off, 32);
                    while (node) {
                        const wr::U32 ptr = mem.load(node + 0xb8u, 32);
                        if (ptr && mem.load(ptr, 32) == cur_tid) {
                            owner = mem.load(node + 0xecu, 32);
                            break;
                        }
                        node = mem.load(node + 0xc4u, 32);
                    }
                }
            }
            mem.store(mtx + 8u, 1u, 32);
            mem.store(mtx + 16u, owner, 32);
            cpu.r[wr::EAX] &= ~0xFFu;
            const wr::U32 esp = cpu.r[wr::ESP];
            cpu.eip = mem.load(esp, 32);
            cpu.r[wr::ESP] = esp + 4u;
            return true;
        }
    }
    // Native ARM64 fast path #18: 0x0048e380 / 0x0048e3a0 conditional ThreadManager Lock/Unlock wrappers
    if (__builtin_expect((hook_mask & 32u) && (cpu.eip == 0x0048e380u || cpu.eip == 0x0048e3a0u), 0)) {
        const wr::U32 obj = cpu.r[wr::ECX];
        if (mem.load(obj + 0x35u, 8) == 0u) {
            const wr::U32 esp = cpu.r[wr::ESP];
            cpu.eip = mem.load(esp, 32);
            cpu.r[wr::ESP] = esp + 4u;
            return true;
        }
    }
    // Native ARM64 std::sin (0x0050ef30) & std::cos (0x0050dcb0): fixes SSE2 CRT trig sawtooth bug in MotionPortrait!
    if (__builtin_expect(cpu.eip == 0x0050ef30u || cpu.eip == 0x0050dcb0u, 0)) {
        double x = 0.0;
        std::memcpy(&x, cpu.fp.bytes.data() + 160, 8);
        double r = (cpu.eip == 0x0050ef30u) ? std::sin(x) : std::cos(x);
        std::memcpy(cpu.fp.bytes.data() + 160, &r, 8);
        const wr::U32 esp = cpu.r[wr::ESP];
        cpu.eip = mem.load(esp, 32);
        cpu.r[wr::ESP] = esp + 4u;
        return true;
    }
    // Cleanup native OpusDecoder when guest stream destructor frees [esi+0x330] at 0x004b21de
    if (__builtin_expect(cpu.eip == 0x004b21deu, 0)) {
        if (cpu.r[wr::EAX]) destroy_native_opus(cpu.r[wr::EAX]);
    }
    return compiled_step(cpu, mem, budget);
}

int main(int argc, char** argv) {
    try {
        std::filesystem::path exe_path = "input/WA1.exe";
        std::filesystem::path game_root = ".";
        std::filesystem::path save_dir = "./save";
        std::string profile_path;
        std::uint64_t budget = ~std::uint64_t(0); // unlimited by default

        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--exe" && i + 1 < argc) exe_path = argv[++i];
            else if (a == "--game-root" && i + 1 < argc) game_root = argv[++i];
            else if (a == "--save-dir" && i + 1 < argc) save_dir = argv[++i];
            else if (a == "--budget" && i + 1 < argc) budget = std::stoull(argv[++i]);
            else if (a == "--headless") wa1::host().headless = true;
            else if (a == "--max-frames" && i + 1 < argc) wa1::host().max_frames = std::stoi(argv[++i]);
            else if (a == "--dump-frame" && i + 1 < argc) wa1::host().dump_frame_path = argv[++i];
            else if (a == "--dump-frame-num" && i + 1 < argc) wa1::host().dump_frame_num = std::stoi(argv[++i]);
            else if (a == "--auto-click" && i + 1 < argc) wa1::host().auto_click_interval = std::stoi(argv[++i]);
            else if (a == "--profile" && i + 1 < argc) profile_path = argv[++i];
            else if (a == "--dump-audio" && i + 1 < argc) wa1::host().dump_audio_path = argv[++i];
            else if (a == "--script" && i + 1 < argc) {
                std::string spec = argv[++i];
                std::size_t pos = 0;
                while (pos < spec.size()) {
                    std::size_t comma = spec.find(',', pos);
                    std::string item = spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                    pos = (comma == std::string::npos) ? spec.size() : comma + 1;
                    if (item.empty()) continue;
                    std::vector<std::string> parts;
                    std::size_t p = 0;
                    while (p <= item.size()) {
                        std::size_t c = item.find(':', p);
                        parts.push_back(item.substr(p, c == std::string::npos ? std::string::npos : c - p));
                        if (c == std::string::npos) break;
                        p = c + 1;
                    }
                    if (parts.size() >= 2) {
                        wa1::ScriptEvent ev;
                        ev.frame = std::stoi(parts[0]);
                        ev.cmd = parts[1];
                        if (ev.cmd == "dump" && parts.size() >= 3) ev.str = parts[2];
                        else {
                            if (parts.size() >= 3) ev.a = std::stoi(parts[2], nullptr, 0);
                            if (parts.size() >= 4) ev.b = std::stoi(parts[3], nullptr, 0);
                        }
                        wa1::host().script_events.push_back(std::move(ev));
                    }
                }
            }
        }

        std::fprintf(stderr, "[WA1] Loading PE image: %s\n", exe_path.c_str());
        const auto image = wr::Image::load(exe_path.string());

        wr::ProcessOptions opts;
        // WA1.exe maps 0x00400000 .. 0x10700000 (~260MB with BSS). Place stack safely at 0x20000000.
        opts.stack_base = 0x20000000;
        opts.stack_size = 0x00200000; // 2MB stack
        opts.instruction_budget = budget;
        opts.data_root = std::filesystem::exists(game_root) ? game_root : std::filesystem::current_path();
        opts.command_line = "\"WHITE ALBUM Memories like Falling Snow.exe\"";
        opts.image_name = "WHITE ALBUM Memories like Falling Snow.exe";
        opts.allow_file_write = true;
        opts.profile_execution = !profile_path.empty();

        wr::Process process(wa1_step, opts);
        wa1::HostConfig cfg{opts.data_root, save_dir, true};
        wa1::install_wa1_shims(process, cfg);
        wa1::install_filesystem(process, opts.data_root, save_dir);
        wa1::install_scheduler(process, 0, 0, 0);
        wa1::install_d3d11(process);
        wa1::install_audio_wasapi(process);
        wa1::install_ffmpeg(process, opts.data_root);
        process.load(image);
        // Enable fast in-page basic-block execution across .text + native ARM64 hot-loop accelerators
        process.state().fast_base = 0x00401000u;
        process.state().fast_entries.assign(0x00114000u, 2u);
        for (wr::U32 hp : {0x004b57d0u, 0x00427e08u, 0x004b6803u, 0x004bc4b0u, 0x004be040u, 0x004b21deu, 0x0049cfccu}) {
            process.state().fast_entries[hp - 0x00401000u] |= 4u;
        }
        process.state().block_step = compiled_block_step;
        auto native_memcpy = [](wr::Process& q) -> std::optional<wr::U32> {
            const wr::U32 dst = q.argument(0), src = q.argument(1), len = q.argument(2);
            if (len > 0) {
                static thread_local std::vector<std::uint8_t> buf;
                buf.resize(len);
                q.memory.copy_out(src, std::span<std::uint8_t>(buf.data(), len));
                q.memory.copy_in(dst, std::span<const std::uint8_t>(buf.data(), len));
            }
            return dst;
        };
        process.register_native_function(0x004eb780u, 3, native_memcpy, true);
        process.register_native_function(0x004ed290u, 3, native_memcpy, true);
        // Native ARM64 MSVC memcmp (0x0050a97e) - #1 hot function on Save/Load screen!
        process.register_native_function(0x0050a97eu, 3, [](wr::Process& q) -> std::optional<wr::U32> {
            const wr::U32 a = q.argument(0), b = q.argument(1), len = q.argument(2);
            if (len == 0 || a == b) return 0u;
            static thread_local std::vector<std::uint8_t> ba, bb;
            ba.resize(len);
            bb.resize(len);
            q.memory.copy_out(a, std::span<std::uint8_t>(ba.data(), len));
            q.memory.copy_out(b, std::span<std::uint8_t>(bb.data(), len));
            const int r = std::memcmp(ba.data(), bb.data(), len);
            return static_cast<wr::U32>(r < 0 ? -1 : (r > 0 ? 1 : 0));
        }, true);
        // Native ARM64 CThreadManager::GetCurrent() (0x004aa880) - eliminates 1.2M GetCurrentThreadId calls
        process.register_native_function(0x004aa880u, 0, [](wr::Process& q) -> std::optional<wr::U32> {
            const wr::U32 tid = q.state().current_thread_id;
            const wr::U32 base = q.cpu.r[wr::ECX];
            for (wr::U32 off = 8u; off < 0x28u; off += 4u) {
                wr::U32 node = q.memory.load(base + off, 32);
                while (node) {
                    const wr::U32 ptr = q.memory.load(node + 0xb8u, 32);
                    if (ptr && q.memory.load(ptr, 32) == tid) return node;
                    node = q.memory.load(node + 0xc4u, 32);
                }
            }
            return 0u;
        }, true);
        // Native ARM64 Lock/TryLock/Unlock (0x004aa740/60/80) - eliminates 2.5M CS API calls
        process.register_native_function(0x004aa740u, 0, [](wr::Process& q) -> std::optional<wr::U32> {
            const wr::U32 self = q.cpu.r[wr::ECX];
            if (q.memory.load(self + 0xceu, 8) == 0) return 0u;
            const wr::U32 cs = self + 0x98u;
            const wr::U32 me = q.state().current_thread_id;
            auto& depth = q.state().critical_depth[cs];
            auto& owner = q.state().critical_owner[cs];
            if (depth == 0 || owner == me) {
                owner = me;
                ++depth;
                return 0u;
            }
            return std::nullopt; // contended: fall back to lifted EnterCriticalSection
        }, true);
        process.register_native_function(0x004aa760u, 0, [](wr::Process& q) -> std::optional<wr::U32> {
            const wr::U32 self = q.cpu.r[wr::ECX];
            if (q.memory.load(self + 0xceu, 8) == 0) return 1u;
            const wr::U32 cs = self + 0x98u;
            const wr::U32 me = q.state().current_thread_id;
            auto& depth = q.state().critical_depth[cs];
            auto& owner = q.state().critical_owner[cs];
            if (depth == 0 || owner == me) {
                owner = me;
                ++depth;
                return 1u;
            }
            return 0u;
        }, true);
        process.register_native_function(0x004aa780u, 0, [](wr::Process& q) -> std::optional<wr::U32> {
            const wr::U32 self = q.cpu.r[wr::ECX];
            if (q.memory.load(self + 0xceu, 8) == 0) return 0u;
            const wr::U32 cs = self + 0x98u;
            auto& depth = q.state().critical_depth[cs];
            if (depth > 0) --depth;
            if (depth == 0) q.state().critical_owner[cs] = 0;
            return 0u;
        }, true);
        // Native ARM64 libopus opus_decode (0x004b6730) - replaces 100% of emulated BGM/Voice/SE Opus decoding!
        process.register_native_function(0x004b6730u, 2, [](wr::Process& q) -> std::optional<wr::U32> {
            const wr::U32 st_va = q.cpu.r[wr::ECX];
            const wr::U32 data_va = q.cpu.r[wr::EDX];
            const int len = static_cast<int>(q.argument(0));
            const wr::U32 pcm_va = q.argument(1);
            if (!st_va || !pcm_va) return static_cast<wr::U32>(-1);
            const int ch = static_cast<int>(q.memory.load(st_va + 8u, 32));
            const int fs = static_cast<int>(q.memory.load(st_va + 12u, 32));
            if ((ch != 1 && ch != 2) || fs <= 0) return std::nullopt;
            auto& entry = g_opus_decoders[st_va];
            if (!entry.dec || entry.channels != ch || entry.fs != fs) {
                if (entry.dec) opus_decoder_destroy(entry.dec);
                int err = OPUS_OK;
                entry.dec = opus_decoder_create(fs, ch, &err);
                entry.channels = ch;
                entry.fs = fs;
                if (!entry.dec || err != OPUS_OK) return std::nullopt;
            }
            static thread_local std::vector<unsigned char> pkt_buf;
            static thread_local std::vector<opus_int16> pcm_buf;
            const unsigned char* pkt_ptr = nullptr;
            if (data_va && len > 0) {
                pkt_buf.resize(static_cast<std::size_t>(len));
                q.memory.copy_out(data_va, std::span<std::uint8_t>(pkt_buf.data(), static_cast<std::size_t>(len)));
                pkt_ptr = pkt_buf.data();
            }
            constexpr int kMaxFrame = 0xf00; // 3840 samples/ch
            pcm_buf.resize(static_cast<std::size_t>(kMaxFrame * ch));
            const int decoded = opus_decode(entry.dec, pkt_ptr, len, pcm_buf.data(), kMaxFrame, 0);
            if (decoded > 0) {
                q.memory.store(st_va + 0x48u, static_cast<wr::U32>(decoded), 32);
                const std::size_t bytes = static_cast<std::size_t>(decoded * ch) * 2u;
                q.memory.copy_in(pcm_va, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(pcm_buf.data()), bytes));
            }
            return static_cast<wr::U32>(decoded);
        }, true);
        process.register_native_function(0x004eb620u, 3, [](wr::Process& q) -> std::optional<wr::U32> {
            const wr::U32 dst = q.argument(0), val = q.argument(1), len = q.argument(2);
            if (len > 0) {
                static thread_local std::vector<std::uint8_t> buf;
                buf.assign(len, static_cast<std::uint8_t>(val & 0xFFu));
                q.memory.copy_in(dst, std::span<const std::uint8_t>(buf.data(), len));
            }
            return dst;
        }, true);
        // Populate minimal PEB & RTL_USER_PROCESS_PARAMETERS at TEB+0x30 for UCRT thread_start
        const wr::U32 peb = process.virtual_alloc(0, 4096, 0x3000, 0x04);
        const wr::U32 params = peb + 0x200;
        process.memory.store(peb + 0x10, params, 32); // PEB.ProcessParameters
        process.memory.store(opts.teb + 0x30, peb, 32); // TEB.ProcessEnvironmentBlock
        wr::U32 tls_raw = 0, tls_len = 0;
        if (image.directories[9].rva) {
            const wr::U32 tls_dir = image.base + image.directories[9].rva;
            tls_raw = process.memory.load(tls_dir + 0, 32);
            const wr::U32 end_raw = process.memory.load(tls_dir + 4, 32);
            tls_len = (end_raw >= tls_raw) ? (end_raw - tls_raw) : 0;
        }
        wa1::scheduler_set_env(peb, tls_raw, tls_len);

        std::fprintf(stderr, "[WA1] Starting execution at EIP=0x%08x ESP=0x%08x (budget=%llu)\n",
                     process.cpu.eip, process.cpu.r[wr::ESP], static_cast<unsigned long long>(budget));
        try {
            const auto rc = process.run();
            if (wa1::host().max_frames > 0) wa1::scheduler_dump(process);
            if (!profile_path.empty()) {
                std::ofstream pf(profile_path);
                pf << process.report();
            }
            std::fprintf(stderr, "[WA1] Process exited cleanly: rc=%u, instructions=%llu, api_calls=%llu\n",
                         rc,
                         static_cast<unsigned long long>(process.executed_instructions),
                         static_cast<unsigned long long>(process.api_calls));
            wa1::host_shutdown();
            return static_cast<int>(rc);
        } catch (const wr::GuestFault& f) {
            std::fprintf(stderr, "[WA1] GuestFault at 0x%08x (EIP=0x%08x ESP=0x%08x): %s\n",
                         f.address, process.cpu.eip, process.cpu.r[wr::ESP], f.what());
            wa1::scheduler_dump(process);
            std::fprintf(stderr, "[WA1] Recent transfers (%u):\n", process.recent_transfers.size());
            for (const auto& t : process.recent_transfers) {
                std::fprintf(stderr, "  pc=0x%08x ret=0x%08x api=%.*s\n",
                             t.pc, t.return_address, int(t.api.size()), t.api.data());
            }
            return 2;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[WA1] Exception: %s\n", e.what());
        return 1;
    }
}
