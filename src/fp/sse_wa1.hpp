#pragma once
#include "x87_kernel.hpp"
#include <winrecomp/runtime.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace wa1::fp {

using Vec16 = std::array<std::uint8_t, 16>;

inline Vec16 load_xmm(const wr::FpState& st, unsigned idx) {
    Vec16 v{};
    std::memcpy(v.data(), st.bytes.data() + 160 + idx * 16, 16);
    return v;
}
inline void store_xmm(wr::FpState& st, unsigned idx, const Vec16& v) {
    std::memcpy(st.bytes.data() + 160 + idx * 16, v.data(), 16);
}
template <typename T>
inline T get_lane(const Vec16& v, unsigned idx) {
    T val{};
    std::memcpy(&val, v.data() + idx * sizeof(T), sizeof(T));
    return val;
}
template <typename T>
inline void set_lane(Vec16& v, unsigned idx, T val) {
    std::memcpy(v.data() + idx * sizeof(T), &val, sizeof(T));
}
inline void finish_sse(wr::FpState& st, std::uint32_t mxcsr) {
    st.put32(24, mxcsr);
    st.put32(28, 0xffff);
    st.clear_x87_padding();
}
inline std::int32_t cvt_double_to_i32(double v, std::uint32_t mxcsr, bool trunc) {
    if (!std::isfinite(v)) return std::numeric_limits<std::int32_t>::min();
    double r = v;
    if (trunc) {
        r = std::trunc(v);
    } else {
        switch ((mxcsr >> 13) & 3u) {
            case 0: r = std::nearbyint(v); break;
            case 1: r = std::floor(v); break;
            case 2: r = std::ceil(v); break;
            case 3: r = std::trunc(v); break;
        }
    }
    if (r < -2147483648.0 || r > 2147483647.0) return std::numeric_limits<std::int32_t>::min();
    return static_cast<std::int32_t>(r);
}
inline bool cmp_pred(double a, double b, unsigned pred) {
    const bool unordered = std::isnan(a) || std::isnan(b);
    switch (pred & 7u) {
        case 0: return !unordered && a == b;
        case 1: return !unordered && a < b;
        case 2: return !unordered && a <= b;
        case 3: return unordered;
        case 4: return unordered || a != b;
        case 5: return unordered || !(a < b);
        case 6: return unordered || !(a <= b);
        case 7: return !unordered;
    }
    return false;
}
inline void set_comi_flags(double a, double b, std::uint32_t* flags) {
    *flags &= ~wr::STATUS_FLAGS;
    if (std::isnan(a) || std::isnan(b)) {
        *flags |= wr::ZF | wr::PF | wr::CF;
    } else if (a == b) {
        *flags |= wr::ZF;
    } else if (a < b) {
        *flags |= wr::CF;
    }
}

template <unsigned Opcode, unsigned Rm, bool Memory>
void sse_to_i32(void* raw, void* operand, std::uint32_t* out) {
    auto& st = *static_cast<wr::FpState*>(raw);
    const auto mxcsr = st.get32(24);
    double v = 0.0;
    if constexpr (Memory) {
        std::memcpy(&v, operand, 8);
    } else {
        auto vec = load_xmm(st, Rm);
        v = get_lane<double>(vec, 0);
    }
    const bool trunc = (Opcode == 0x2c); // CVTTSD2SI
    const std::int32_t iv = cvt_double_to_i32(v, mxcsr, trunc);
    *out = static_cast<std::uint32_t>(iv);
    finish_sse(st, mxcsr);
}

template <unsigned Prefix, unsigned Opcode, unsigned Encoding, bool Memory, unsigned Imm = 0>
void sse(void* raw, void* operand, std::uint32_t* flags) {
    auto& st = *static_cast<wr::FpState*>(raw);
    constexpr unsigned reg = Memory ? Encoding : (Encoding >> 3);
    constexpr unsigned rm = Encoding & 7;
    const auto left = load_xmm(st, reg);
    Vec16 right{};
    if constexpr (Memory) {
        std::memcpy(right.data(), operand, 16);
    } else {
        right = load_xmm(st, rm);
    }
    auto res = left;
    const auto mxcsr = st.get32(24);

    // --- Moves ---
    if constexpr (Opcode == 0x28 || Opcode == 0x6f || (Opcode == 0x10 && (Prefix == 0x00 || Prefix == 0x66))) {
        // MOVAPS/MOVAPD/MOVUPS/MOVUPD/MOVDQA/MOVDQU (load)
        res = right;
    } else if constexpr (Opcode == 0x29 || Opcode == 0x7f || (Opcode == 0x11 && (Prefix == 0x00 || Prefix == 0x66))) {
        // MOVAPS/MOVAPD/MOVUPS/MOVUPD/MOVDQA/MOVDQU (store)
        if constexpr (Memory) {
            std::memcpy(operand, left.data(), 16);
            finish_sse(st, mxcsr);
            return;
        } else {
            store_xmm(st, rm, left);
            finish_sse(st, mxcsr);
            return;
        }
    } else if constexpr (Opcode == 0x10 && Prefix == 0xf3) {
        // MOVSS load
        set_lane<float>(res, 0, get_lane<float>(right, 0));
        if constexpr (Memory) {
            set_lane<float>(res, 1, 0.0f);
            set_lane<float>(res, 2, 0.0f);
            set_lane<float>(res, 3, 0.0f);
        }
    } else if constexpr (Opcode == 0x11 && Prefix == 0xf3) {
        // MOVSS store
        if constexpr (Memory) {
            float f = get_lane<float>(left, 0);
            std::memcpy(operand, &f, 4);
        } else {
            auto dst = load_xmm(st, rm);
            set_lane<float>(dst, 0, get_lane<float>(left, 0));
            store_xmm(st, rm, dst);
        }
        finish_sse(st, mxcsr);
        return;
    } else if constexpr (Opcode == 0x10 && Prefix == 0xf2) {
        // MOVSD load
        set_lane<double>(res, 0, get_lane<double>(right, 0));
        if constexpr (Memory) set_lane<double>(res, 1, 0.0);
    } else if constexpr (Opcode == 0x11 && Prefix == 0xf2) {
        // MOVSD store
        if constexpr (Memory) {
            double d = get_lane<double>(left, 0);
            std::memcpy(operand, &d, 8);
        } else {
            auto dst = load_xmm(st, rm);
            set_lane<double>(dst, 0, get_lane<double>(left, 0));
            store_xmm(st, rm, dst);
        }
        finish_sse(st, mxcsr);
        return;
    } else if constexpr (Opcode == 0x7e && Prefix == 0xf3) {
        // MOVQ load
        res = {};
        set_lane<std::uint64_t>(res, 0, get_lane<std::uint64_t>(right, 0));
    } else if constexpr (Opcode == 0xd6 && Prefix == 0x66) {
        // MOVQ store
        if constexpr (Memory) {
            std::uint64_t q = get_lane<std::uint64_t>(left, 0);
            std::memcpy(operand, &q, 8);
        } else {
            Vec16 dst{};
            set_lane<std::uint64_t>(dst, 0, get_lane<std::uint64_t>(left, 0));
            store_xmm(st, rm, dst);
        }
        finish_sse(st, mxcsr);
        return;
    } else if constexpr (Opcode == 0x12 && Prefix == 0x66) {
        // MOVLPD load
        set_lane<std::uint64_t>(res, 0, get_lane<std::uint64_t>(right, 0));
    } else if constexpr (Opcode == 0x13 && Prefix == 0x66) {
        // MOVLPD store
        std::uint64_t q = get_lane<std::uint64_t>(left, 0);
        std::memcpy(operand, &q, 8);
        finish_sse(st, mxcsr);
        return;
    } else if constexpr (Opcode == 0x12 && Prefix == 0x00) {
        // MOVLPS load / MOVHLPS
        if constexpr (Memory) {
            set_lane<std::uint64_t>(res, 0, get_lane<std::uint64_t>(right, 0));
        } else {
            set_lane<std::uint64_t>(res, 0, get_lane<std::uint64_t>(right, 1));
        }
    } else if constexpr (Opcode == 0x16 && Prefix == 0x00) {
        // MOVHPS load / MOVLHPS
        if constexpr (Memory) {
            set_lane<std::uint64_t>(res, 1, get_lane<std::uint64_t>(right, 0));
        } else {
            set_lane<std::uint64_t>(res, 1, get_lane<std::uint64_t>(right, 0));
        }
    }
    // --- Bitwise ---
    else if constexpr (Opcode == 0x54 || Opcode == 0xdb) { // ANDPS/ANDPD/PAND
        for (int i = 0; i < 16; ++i) res[i] = left[i] & right[i];
    } else if constexpr (Opcode == 0x55 || Opcode == 0xdf) { // ANDNPS/ANDNPD/PANDN
        for (int i = 0; i < 16; ++i) res[i] = static_cast<std::uint8_t>(~left[i]) & right[i];
    } else if constexpr (Opcode == 0x56 || Opcode == 0xeb) { // ORPS/ORPD/POR
        for (int i = 0; i < 16; ++i) res[i] = left[i] | right[i];
    } else if constexpr (Opcode == 0x57 || Opcode == 0xef) { // XORPS/XORPD/PXOR
        for (int i = 0; i < 16; ++i) res[i] = left[i] ^ right[i];
    }
    // --- Unpack ---
    else if constexpr (Opcode == 0x14 && Prefix == 0x66) { // UNPCKLPD
        set_lane<std::uint64_t>(res, 1, get_lane<std::uint64_t>(right, 0));
    } else if constexpr (Opcode == 0x15 && Prefix == 0x66) { // UNPCKHPD
        set_lane<std::uint64_t>(res, 0, get_lane<std::uint64_t>(left, 1));
        set_lane<std::uint64_t>(res, 1, get_lane<std::uint64_t>(right, 1));
    } else if constexpr (Opcode == 0x14 && Prefix == 0x00) { // UNPCKLPS
        set_lane<std::uint32_t>(res, 0, get_lane<std::uint32_t>(left, 0));
        set_lane<std::uint32_t>(res, 1, get_lane<std::uint32_t>(right, 0));
        set_lane<std::uint32_t>(res, 2, get_lane<std::uint32_t>(left, 1));
        set_lane<std::uint32_t>(res, 3, get_lane<std::uint32_t>(right, 1));
    } else if constexpr (Opcode == 0x60 && Prefix == 0x66) { // PUNPCKLBW
        for (int i = 0; i < 8; ++i) { res[2*i] = left[i]; res[2*i+1] = right[i]; }
    } else if constexpr (Opcode == 0x61 && Prefix == 0x66) { // PUNPCKLWD
        for (int i = 0; i < 4; ++i) {
            set_lane<std::uint16_t>(res, 2*i, get_lane<std::uint16_t>(left, i));
            set_lane<std::uint16_t>(res, 2*i+1, get_lane<std::uint16_t>(right, i));
        }
    } else if constexpr (Opcode == 0x62 && Prefix == 0x66) { // PUNPCKLDQ
        for (int i = 0; i < 2; ++i) {
            set_lane<std::uint32_t>(res, 2*i, get_lane<std::uint32_t>(left, i));
            set_lane<std::uint32_t>(res, 2*i+1, get_lane<std::uint32_t>(right, i));
        }
    } else if constexpr (Opcode == 0x6c && Prefix == 0x66) { // PUNPCKLQDQ
        set_lane<std::uint64_t>(res, 1, get_lane<std::uint64_t>(right, 0));
    } else if constexpr (Opcode == 0x6d && Prefix == 0x66) { // PUNPCKHQDQ
        set_lane<std::uint64_t>(res, 0, get_lane<std::uint64_t>(left, 1));
        set_lane<std::uint64_t>(res, 1, get_lane<std::uint64_t>(right, 1));
    } else if constexpr (Opcode == 0x68 && Prefix == 0x66) { // PUNPCKHBW
        for (int i = 0; i < 8; ++i) { res[2*i] = left[8+i]; res[2*i+1] = right[8+i]; }
    } else if constexpr (Opcode == 0x69 && Prefix == 0x66) { // PUNPCKHWD
        for (int i = 0; i < 4; ++i) {
            set_lane<std::uint16_t>(res, 2*i, get_lane<std::uint16_t>(left, 4+i));
            set_lane<std::uint16_t>(res, 2*i+1, get_lane<std::uint16_t>(right, 4+i));
        }
    } else if constexpr (Opcode == 0x6a && Prefix == 0x66) { // PUNPCKHDQ
        for (int i = 0; i < 2; ++i) {
            set_lane<std::uint32_t>(res, 2*i, get_lane<std::uint32_t>(left, 2+i));
            set_lane<std::uint32_t>(res, 2*i+1, get_lane<std::uint32_t>(right, 2+i));
        }
    }
    // --- Pack ---
    else if constexpr (Opcode == 0x63 && Prefix == 0x66) { // PACKSSWB
        auto sat = [](std::int16_t x) -> std::int8_t { return static_cast<std::int8_t>(std::clamp<int>(x, -128, 127)); };
        for (int i = 0; i < 8; ++i) set_lane<std::int8_t>(res, i, sat(get_lane<std::int16_t>(left, i)));
        for (int i = 0; i < 8; ++i) set_lane<std::int8_t>(res, 8+i, sat(get_lane<std::int16_t>(right, i)));
    } else if constexpr (Opcode == 0x67 && Prefix == 0x66) { // PACKUSWB
        auto sat = [](std::int16_t x) -> std::uint8_t { return static_cast<std::uint8_t>(std::clamp<int>(x, 0, 255)); };
        for (int i = 0; i < 8; ++i) res[i] = sat(get_lane<std::int16_t>(left, i));
        for (int i = 0; i < 8; ++i) res[8+i] = sat(get_lane<std::int16_t>(right, i));
    } else if constexpr (Opcode == 0x6b && Prefix == 0x66) { // PACKSSDW
        auto sat = [](std::int32_t x) -> std::int16_t { return static_cast<std::int16_t>(std::clamp<std::int32_t>(x, -32768, 32767)); };
        for (int i = 0; i < 4; ++i) set_lane<std::int16_t>(res, i, sat(get_lane<std::int32_t>(left, i)));
        for (int i = 0; i < 4; ++i) set_lane<std::int16_t>(res, 4+i, sat(get_lane<std::int32_t>(right, i)));
    }
    // --- Scalar Single (Prefix 0xf3) ---
    else if constexpr (Prefix == 0xf3 && (Opcode == 0x51 || Opcode == 0x52 || Opcode == 0x53 || Opcode == 0x58 || Opcode == 0x59 || Opcode == 0x5c || Opcode == 0x5d || Opcode == 0x5e || Opcode == 0x5f)) {
        const float a = get_lane<float>(left, 0), b = get_lane<float>(right, 0);
        float r = a;
        if constexpr (Opcode == 0x51) r = std::sqrt(b);
        else if constexpr (Opcode == 0x52) r = 1.0f / std::sqrt(b);
        else if constexpr (Opcode == 0x53) r = 1.0f / b;
        else if constexpr (Opcode == 0x58) r = a + b;
        else if constexpr (Opcode == 0x59) r = a * b;
        else if constexpr (Opcode == 0x5c) r = a - b;
        else if constexpr (Opcode == 0x5d) r = (a < b) ? a : b;
        else if constexpr (Opcode == 0x5e) r = a / b;
        else if constexpr (Opcode == 0x5f) r = (a > b) ? a : b;
        set_lane<float>(res, 0, r);
    }
    // --- Packed Single (Prefix 0x00) ---
    else if constexpr (Prefix == 0x00 && (Opcode == 0x51 || Opcode == 0x52 || Opcode == 0x53 || Opcode == 0x58 || Opcode == 0x59 || Opcode == 0x5c || Opcode == 0x5d || Opcode == 0x5e || Opcode == 0x5f)) {
        for (int i = 0; i < 4; ++i) {
            const float a = get_lane<float>(left, i), b = get_lane<float>(right, i);
            float r = a;
            if constexpr (Opcode == 0x51) r = std::sqrt(b);
            else if constexpr (Opcode == 0x52) r = 1.0f / std::sqrt(b);
            else if constexpr (Opcode == 0x53) r = 1.0f / b;
            else if constexpr (Opcode == 0x58) r = a + b;
            else if constexpr (Opcode == 0x59) r = a * b;
            else if constexpr (Opcode == 0x5c) r = a - b;
            else if constexpr (Opcode == 0x5d) r = (a < b) ? a : b;
            else if constexpr (Opcode == 0x5e) r = a / b;
            else if constexpr (Opcode == 0x5f) r = (a > b) ? a : b;
            set_lane<float>(res, i, r);
        }
    }
    // --- Scalar Double (Prefix 0xf2) ---
    else if constexpr (Prefix == 0xf2 && (Opcode == 0x51 || Opcode == 0x58 || Opcode == 0x59 || Opcode == 0x5c || Opcode == 0x5d || Opcode == 0x5e || Opcode == 0x5f)) {
        const double a = get_lane<double>(left, 0), b = get_lane<double>(right, 0);
        double r = a;
        if constexpr (Opcode == 0x51) r = std::sqrt(b);
        else if constexpr (Opcode == 0x58) r = a + b;
        else if constexpr (Opcode == 0x59) r = a * b;
        else if constexpr (Opcode == 0x5c) r = a - b;
        else if constexpr (Opcode == 0x5d) r = (a < b) ? a : b;
        else if constexpr (Opcode == 0x5e) r = a / b;
        else if constexpr (Opcode == 0x5f) r = (a > b) ? a : b;
        set_lane<double>(res, 0, r);
    }
    // --- Packed Double (Prefix 0x66) ---
    else if constexpr (Prefix == 0x66 && (Opcode == 0x51 || Opcode == 0x58 || Opcode == 0x59 || Opcode == 0x5c || Opcode == 0x5d || Opcode == 0x5e || Opcode == 0x5f)) {
        for (int i = 0; i < 2; ++i) {
            const double a = get_lane<double>(left, i), b = get_lane<double>(right, i);
            double r = a;
            if constexpr (Opcode == 0x51) r = std::sqrt(b);
            else if constexpr (Opcode == 0x58) r = a + b;
            else if constexpr (Opcode == 0x59) r = a * b;
            else if constexpr (Opcode == 0x5c) r = a - b;
            else if constexpr (Opcode == 0x5d) r = (a < b) ? a : b;
            else if constexpr (Opcode == 0x5e) r = a / b;
            else if constexpr (Opcode == 0x5f) r = (a > b) ? a : b;
            set_lane<double>(res, i, r);
        }
    }
    // --- Comparisons ---
    else if constexpr ((Opcode == 0x2e || Opcode == 0x2f) && Prefix == 0x00) { // UCOMISS / COMISS
        set_comi_flags(get_lane<float>(left, 0), get_lane<float>(right, 0), flags);
        finish_sse(st, mxcsr);
        return;
    } else if constexpr ((Opcode == 0x2e || Opcode == 0x2f) && Prefix == 0x66) { // UCOMISD / COMISD
        set_comi_flags(get_lane<double>(left, 0), get_lane<double>(right, 0), flags);
        finish_sse(st, mxcsr);
        return;
    } else if constexpr (Opcode == 0xc2 && Prefix == 0x66) { // CMPPD
        for (int i = 0; i < 2; ++i)
            set_lane<std::uint64_t>(res, i, cmp_pred(get_lane<double>(left, i), get_lane<double>(right, i), Imm) ? ~0ull : 0ull);
    } else if constexpr (Opcode == 0xc2 && Prefix == 0xf2) { // CMPSD
        set_lane<std::uint64_t>(res, 0, cmp_pred(get_lane<double>(left, 0), get_lane<double>(right, 0), Imm) ? ~0ull : 0ull);
    } else if constexpr (Opcode == 0xc2 && Prefix == 0x00) { // CMPPS
        for (int i = 0; i < 4; ++i)
            set_lane<std::uint32_t>(res, i, cmp_pred(get_lane<float>(left, i), get_lane<float>(right, i), Imm) ? ~0u : 0u);
    }
    // --- Conversions ---
    else if constexpr (Opcode == 0x2a && Prefix == 0xf2) { // CVTSI2SD
        set_lane<double>(res, 0, static_cast<double>(get_lane<std::int32_t>(right, 0)));
    } else if constexpr (Opcode == 0x2a && Prefix == 0xf3) { // CVTSI2SS
        set_lane<float>(res, 0, static_cast<float>(get_lane<std::int32_t>(right, 0)));
    } else if constexpr (Opcode == 0x5a && Prefix == 0xf3) { // CVTSS2SD
        set_lane<double>(res, 0, static_cast<double>(get_lane<float>(right, 0)));
    } else if constexpr (Opcode == 0x5a && Prefix == 0xf2) { // CVTSD2SS
        set_lane<float>(res, 0, static_cast<float>(get_lane<double>(right, 0)));
    } else if constexpr (Opcode == 0x5a && Prefix == 0x00) { // CVTPS2PD
        set_lane<double>(res, 0, static_cast<double>(get_lane<float>(right, 0)));
        set_lane<double>(res, 1, static_cast<double>(get_lane<float>(right, 1)));
    } else if constexpr (Opcode == 0x5a && Prefix == 0x66) { // CVTPD2PS
        res = {};
        set_lane<float>(res, 0, static_cast<float>(get_lane<double>(right, 0)));
        set_lane<float>(res, 1, static_cast<float>(get_lane<double>(right, 1)));
    } else if constexpr (Opcode == 0x5b && Prefix == 0x00) { // CVTDQ2PS
        for (int i = 0; i < 4; ++i) set_lane<float>(res, i, static_cast<float>(get_lane<std::int32_t>(right, i)));
    } else if constexpr (Opcode == 0x5b && (Prefix == 0x66 || Prefix == 0xf3)) { // CVTPS2DQ / CVTTPS2DQ
        for (int i = 0; i < 4; ++i) set_lane<std::int32_t>(res, i, cvt_double_to_i32(get_lane<float>(right, i), mxcsr, Prefix == 0xf3));
    } else if constexpr (Opcode == 0xe6 && Prefix == 0xf3) { // CVTDQ2PD
        set_lane<double>(res, 0, static_cast<double>(get_lane<std::int32_t>(right, 0)));
        set_lane<double>(res, 1, static_cast<double>(get_lane<std::int32_t>(right, 1)));
    } else if constexpr (Opcode == 0xe6 && (Prefix == 0x66 || Prefix == 0xf2)) { // CVTTPD2DQ / CVTPD2DQ
        res = {};
        set_lane<std::int32_t>(res, 0, cvt_double_to_i32(get_lane<double>(right, 0), mxcsr, Prefix == 0x66));
        set_lane<std::int32_t>(res, 1, cvt_double_to_i32(get_lane<double>(right, 1), mxcsr, Prefix == 0x66));
    }
    // --- Integer Arithmetic / Compare / Shift (Prefix 0x66) ---
    else if constexpr (Prefix == 0x66 && Opcode == 0xfc) { // PADDB
        for (int i = 0; i < 16; ++i) res[i] = static_cast<std::uint8_t>(left[i] + right[i]);
    } else if constexpr (Prefix == 0x66 && Opcode == 0xfd) { // PADDW
        for (int i = 0; i < 8; ++i) set_lane<std::uint16_t>(res, i, get_lane<std::uint16_t>(left, i) + get_lane<std::uint16_t>(right, i));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xfe) { // PADDD
        for (int i = 0; i < 4; ++i) set_lane<std::uint32_t>(res, i, get_lane<std::uint32_t>(left, i) + get_lane<std::uint32_t>(right, i));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xd4) { // PADDQ
        for (int i = 0; i < 2; ++i) set_lane<std::uint64_t>(res, i, get_lane<std::uint64_t>(left, i) + get_lane<std::uint64_t>(right, i));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xf8) { // PSUBB
        for (int i = 0; i < 16; ++i) res[i] = static_cast<std::uint8_t>(left[i] - right[i]);
    } else if constexpr (Prefix == 0x66 && Opcode == 0xf9) { // PSUBW
        for (int i = 0; i < 8; ++i) set_lane<std::uint16_t>(res, i, get_lane<std::uint16_t>(left, i) - get_lane<std::uint16_t>(right, i));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xfa) { // PSUBD
        for (int i = 0; i < 4; ++i) set_lane<std::uint32_t>(res, i, get_lane<std::uint32_t>(left, i) - get_lane<std::uint32_t>(right, i));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xfb) { // PSUBQ
        for (int i = 0; i < 2; ++i) set_lane<std::uint64_t>(res, i, get_lane<std::uint64_t>(left, i) - get_lane<std::uint64_t>(right, i));
    } else if constexpr (Prefix == 0x66 && Opcode == 0x74) { // PCMPEQB
        for (int i = 0; i < 16; ++i) res[i] = (left[i] == right[i]) ? 0xff : 0;
    } else if constexpr (Prefix == 0x66 && Opcode == 0x75) { // PCMPEQW
        for (int i = 0; i < 8; ++i) set_lane<std::uint16_t>(res, i, get_lane<std::uint16_t>(left, i) == get_lane<std::uint16_t>(right, i) ? 0xffff : 0);
    } else if constexpr (Prefix == 0x66 && Opcode == 0x76) { // PCMPEQD
        for (int i = 0; i < 4; ++i) set_lane<std::uint32_t>(res, i, get_lane<std::uint32_t>(left, i) == get_lane<std::uint32_t>(right, i) ? 0xffffffffu : 0);
    } else if constexpr (Prefix == 0x66 && Opcode == 0x64) { // PCMPGTB
        for (int i = 0; i < 16; ++i) res[i] = (static_cast<std::int8_t>(left[i]) > static_cast<std::int8_t>(right[i])) ? 0xff : 0;
    } else if constexpr (Prefix == 0x66 && Opcode == 0x65) { // PCMPGTW
        for (int i = 0; i < 8; ++i) set_lane<std::uint16_t>(res, i, get_lane<std::int16_t>(left, i) > get_lane<std::int16_t>(right, i) ? 0xffff : 0);
    } else if constexpr (Prefix == 0x66 && Opcode == 0x66) { // PCMPGTD
        for (int i = 0; i < 4; ++i) set_lane<std::uint32_t>(res, i, get_lane<std::int32_t>(left, i) > get_lane<std::int32_t>(right, i) ? 0xffffffffu : 0);
    } else if constexpr (Prefix == 0x66 && Opcode == 0xd5) { // PMULLW
        for (int i = 0; i < 8; ++i) set_lane<std::int16_t>(res, i, static_cast<std::int16_t>(get_lane<std::int16_t>(left, i) * get_lane<std::int16_t>(right, i)));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xe5) { // PMULHW
        for (int i = 0; i < 8; ++i) set_lane<std::int16_t>(res, i, static_cast<std::int16_t>((std::int32_t(get_lane<std::int16_t>(left, i)) * std::int32_t(get_lane<std::int16_t>(right, i))) >> 16));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xe4) { // PMULHUW
        for (int i = 0; i < 8; ++i) set_lane<std::uint16_t>(res, i, static_cast<std::uint16_t>((std::uint32_t(get_lane<std::uint16_t>(left, i)) * std::uint32_t(get_lane<std::uint16_t>(right, i))) >> 16));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xf4) { // PMULUDQ
        for (int i = 0; i < 2; ++i) set_lane<std::uint64_t>(res, i, std::uint64_t(get_lane<std::uint32_t>(left, 2*i)) * std::uint64_t(get_lane<std::uint32_t>(right, 2*i)));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xf5) { // PMADDWD
        for (int i = 0; i < 4; ++i) {
            std::int32_t p0 = std::int32_t(get_lane<std::int16_t>(left, 2*i)) * std::int32_t(get_lane<std::int16_t>(right, 2*i));
            std::int32_t p1 = std::int32_t(get_lane<std::int16_t>(left, 2*i+1)) * std::int32_t(get_lane<std::int16_t>(right, 2*i+1));
            set_lane<std::int32_t>(res, i, p0 + p1);
        }
    } else if constexpr (Prefix == 0x66 && Opcode == 0xee) { // PMAXSW
        for (int i = 0; i < 8; ++i) set_lane<std::int16_t>(res, i, std::max(get_lane<std::int16_t>(left, i), get_lane<std::int16_t>(right, i)));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xea) { // PMINSW
        for (int i = 0; i < 8; ++i) set_lane<std::int16_t>(res, i, std::min(get_lane<std::int16_t>(left, i), get_lane<std::int16_t>(right, i)));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xde) { // PMAXUB
        for (int i = 0; i < 16; ++i) res[i] = std::max(left[i], right[i]);
    } else if constexpr (Prefix == 0x66 && Opcode == 0xda) { // PMINUB
        for (int i = 0; i < 16; ++i) res[i] = std::min(left[i], right[i]);
    } else if constexpr (Prefix == 0x66 && (Opcode == 0xd1 || Opcode == 0xd2 || Opcode == 0xd3 || Opcode == 0xe1 || Opcode == 0xe2 || Opcode == 0xf1 || Opcode == 0xf2 || Opcode == 0xf3)) {
        const auto cnt = get_lane<std::uint64_t>(right, 0);
        if constexpr (Opcode == 0xd1) for (int i = 0; i < 8; ++i) set_lane<std::uint16_t>(res, i, cnt >= 16 ? 0 : get_lane<std::uint16_t>(left, i) >> cnt);
        else if constexpr (Opcode == 0xd2) for (int i = 0; i < 4; ++i) set_lane<std::uint32_t>(res, i, cnt >= 32 ? 0 : get_lane<std::uint32_t>(left, i) >> cnt);
        else if constexpr (Opcode == 0xd3) for (int i = 0; i < 2; ++i) set_lane<std::uint64_t>(res, i, cnt >= 64 ? 0 : get_lane<std::uint64_t>(left, i) >> cnt);
        else if constexpr (Opcode == 0xe1) for (int i = 0; i < 8; ++i) set_lane<std::int16_t>(res, i, get_lane<std::int16_t>(left, i) >> std::min<std::uint64_t>(cnt, 15));
        else if constexpr (Opcode == 0xe2) for (int i = 0; i < 4; ++i) set_lane<std::int32_t>(res, i, get_lane<std::int32_t>(left, i) >> std::min<std::uint64_t>(cnt, 31));
        else if constexpr (Opcode == 0xf1) for (int i = 0; i < 8; ++i) set_lane<std::uint16_t>(res, i, cnt >= 16 ? 0 : get_lane<std::uint16_t>(left, i) << cnt);
        else if constexpr (Opcode == 0xf2) for (int i = 0; i < 4; ++i) set_lane<std::uint32_t>(res, i, cnt >= 32 ? 0 : get_lane<std::uint32_t>(left, i) << cnt);
        else if constexpr (Opcode == 0xf3) for (int i = 0; i < 2; ++i) set_lane<std::uint64_t>(res, i, cnt >= 64 ? 0 : get_lane<std::uint64_t>(left, i) << cnt);
    } else if constexpr (Prefix == 0x66 && Opcode == 0xd8) { // PSUBUSB
        for (int i = 0; i < 16; ++i) res[i] = left[i] > right[i] ? static_cast<std::uint8_t>(left[i] - right[i]) : 0;
    } else if constexpr (Prefix == 0x66 && Opcode == 0xd9) { // PSUBUSW
        for (int i = 0; i < 8; ++i) { auto a = get_lane<std::uint16_t>(left, i), b = get_lane<std::uint16_t>(right, i); set_lane<std::uint16_t>(res, i, a > b ? a - b : 0); }
    } else if constexpr (Prefix == 0x66 && Opcode == 0xdc) { // PADDUSB
        for (int i = 0; i < 16; ++i) res[i] = static_cast<std::uint8_t>(std::min<int>(255, int(left[i]) + int(right[i])));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xdd) { // PADDUSW
        for (int i = 0; i < 8; ++i) set_lane<std::uint16_t>(res, i, static_cast<std::uint16_t>(std::min<int>(65535, int(get_lane<std::uint16_t>(left, i)) + int(get_lane<std::uint16_t>(right, i)))));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xe8) { // PSUBSB
        for (int i = 0; i < 16; ++i) set_lane<std::int8_t>(res, i, static_cast<std::int8_t>(std::clamp<int>(int(get_lane<std::int8_t>(left, i)) - int(get_lane<std::int8_t>(right, i)), -128, 127)));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xe9) { // PSUBSW
        for (int i = 0; i < 8; ++i) set_lane<std::int16_t>(res, i, static_cast<std::int16_t>(std::clamp<int>(int(get_lane<std::int16_t>(left, i)) - int(get_lane<std::int16_t>(right, i)), -32768, 32767)));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xec) { // PADDSB
        for (int i = 0; i < 16; ++i) set_lane<std::int8_t>(res, i, static_cast<std::int8_t>(std::clamp<int>(int(get_lane<std::int8_t>(left, i)) + int(get_lane<std::int8_t>(right, i)), -128, 127)));
    } else if constexpr (Prefix == 0x66 && Opcode == 0xed) { // PADDSW
        for (int i = 0; i < 8; ++i) set_lane<std::int16_t>(res, i, static_cast<std::int16_t>(std::clamp<int>(int(get_lane<std::int16_t>(left, i)) + int(get_lane<std::int16_t>(right, i)), -32768, 32767)));
    } else {
        std::fprintf(stderr, "[WA1] UNIMPLEMENTED SSE: prefix=0x%x opcode=0x%x enc=%u mem=%d imm=%u\n", Prefix, Opcode, Encoding, int(Memory), Imm);
        throw std::runtime_error("unimplemented SSE opcode");
    }

    store_xmm(st, reg, res);
    finish_sse(st, mxcsr);
}

} // namespace wa1::fp
