#pragma once

#include <cstdint>
#include <cstddef>

namespace wa1 {

inline std::uint64_t fnv1a_64(const std::uint8_t* data, std::size_t len) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (std::size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

inline const char* glsl_vs_for_hash(std::uint64_t h) {
    switch (h) {
    case 0xcd55f745d8b817cdull: // #03: mat4(sb[0..3]) * pos, v_color=a_color, v_uv=a_uv
        return R"GLSL(
#version 410 core
layout(location = 0) in vec4 a_pos;
layout(location = 2) in vec4 a_color;
layout(location = 3) in vec2 a_uv;
uniform vec4 u_vs_sb[10];
uniform float u_flip_y;
out vec4 v_color;
out vec2 v_uv;
void main() {
    mat4 m = mat4(u_vs_sb[0], u_vs_sb[1], u_vs_sb[2], u_vs_sb[3]);
    vec4 p = m * a_pos;
    gl_Position = vec4(p.x, p.y * u_flip_y, p.z * 2.0 - p.w, p.w);
    v_color = a_color;
    v_uv = a_uv;
}
)GLSL";

    case 0xb6eb2be9ec8e0322ull: // #10: mat4(sb[0..3]) * pos, v_color=a_color
        return R"GLSL(
#version 410 core
layout(location = 0) in vec4 a_pos;
layout(location = 2) in vec4 a_color;
uniform vec4 u_vs_sb[10];
uniform float u_flip_y;
out vec4 v_color;
out vec2 v_uv;
void main() {
    mat4 m = mat4(u_vs_sb[0], u_vs_sb[1], u_vs_sb[2], u_vs_sb[3]);
    vec4 p = m * a_pos;
    gl_Position = vec4(p.x, p.y * u_flip_y, p.z * 2.0 - p.w, p.w);
    v_color = a_color;
    v_uv = vec2(0.0);
}
)GLSL";

    case 0x80d7f4db8111a135ull: // #14: mat4(sb[0..3]) * pos, v_color=vec4(1)
        return R"GLSL(
#version 410 core
layout(location = 0) in vec4 a_pos;
uniform vec4 u_vs_sb[10];
uniform float u_flip_y;
out vec4 v_color;
out vec2 v_uv;
void main() {
    mat4 m = mat4(u_vs_sb[0], u_vs_sb[1], u_vs_sb[2], u_vs_sb[3]);
    vec4 p = m * a_pos;
    gl_Position = vec4(p.x, p.y * u_flip_y, p.z * 2.0 - p.w, p.w);
    v_color = vec4(1.0);
    v_uv = vec2(0.0);
}
)GLSL";

    case 0xe8a08056b09600f9ull: // #20: mat4(sb[0..3]) * pos, v_color=vec4(1), v_uv=a_uv
        return R"GLSL(
#version 410 core
layout(location = 0) in vec4 a_pos;
layout(location = 3) in vec2 a_uv;
uniform vec4 u_vs_sb[10];
uniform float u_flip_y;
out vec4 v_color;
out vec2 v_uv;
void main() {
    mat4 m = mat4(u_vs_sb[0], u_vs_sb[1], u_vs_sb[2], u_vs_sb[3]);
    vec4 p = m * a_pos;
    gl_Position = vec4(p.x, p.y * u_flip_y, p.z * 2.0 - p.w, p.w);
    v_color = vec4(1.0);
    v_uv = a_uv;
}
)GLSL";

    case 0x0c5cb9295fa05919ull: // #07: row-dot pos, z=0, v_color=sb[8], v_uv=a_uv
        return R"GLSL(
#version 410 core
layout(location = 0) in vec4 a_pos;
layout(location = 3) in vec2 a_uv;
uniform vec4 u_vs_sb[10];
uniform float u_flip_y;
out vec4 v_color;
out vec2 v_uv;
void main() {
    vec4 p = vec4(dot(a_pos, u_vs_sb[0]), dot(a_pos, u_vs_sb[1]), 0.0, dot(a_pos, u_vs_sb[3]));
    gl_Position = vec4(p.x, p.y * u_flip_y, -p.w, p.w);
    v_color = u_vs_sb[8];
    v_uv = a_uv;
}
)GLSL";

    case 0xaa829d3b640232eaull: // #13: row-dot pos, z=0, v_color=sb[8]*a_color, v_uv=a_uv
        return R"GLSL(
#version 410 core
layout(location = 0) in vec4 a_pos;
layout(location = 2) in vec4 a_color;
layout(location = 3) in vec2 a_uv;
uniform vec4 u_vs_sb[10];
uniform float u_flip_y;
out vec4 v_color;
out vec2 v_uv;
void main() {
    vec4 p = vec4(dot(a_pos, u_vs_sb[0]), dot(a_pos, u_vs_sb[1]), 0.0, dot(a_pos, u_vs_sb[3]));
    gl_Position = vec4(p.x, p.y * u_flip_y, -p.w, p.w);
    v_color = u_vs_sb[8] * a_color;
    v_uv = a_uv;
}
)GLSL";

    case 0xd29d705b6436a55bull: // #23: passthrough
    case 0xeed208f91d82d6a8ull: // #24: passthrough (blit & YUV)
    case 0x7027cba7459067cdull: // #25: passthrough
    default:
        return R"GLSL(
#version 410 core
layout(location = 0) in vec4 a_pos;
layout(location = 2) in vec4 a_color;
layout(location = 3) in vec2 a_uv;
uniform float u_flip_y;
out vec4 v_color;
out vec2 v_uv;
void main() {
    gl_Position = vec4(a_pos.x, a_pos.y * u_flip_y, a_pos.z * 2.0 - a_pos.w, a_pos.w);
    v_color = a_color;
    v_uv = a_uv;
}
)GLSL";
    }
}

inline const char* glsl_ps_for_hash(std::uint64_t h) {
    switch (h) {
    case 0x01f6375e458f37acull: // #04: texture(t0, uv) * v_color
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
out vec4 o_color;
void main() {
    o_color = texture(u_tex0, v_uv) * v_color;
}
)GLSL";

    case 0x5d30a9787f3c9bc4ull: // #22: blit texture(t0, uv)
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
out vec4 o_color;
void main() {
    o_color = texture(u_tex0, v_uv);
}
)GLSL";

    case 0x22f9f2de57afd72aull: // #06: solid color
    case 0x0ad0743b671fe978ull: // #19: solid color
        return R"GLSL(
#version 410 core
in vec4 v_color;
out vec4 o_color;
void main() {
    o_color = v_color;
}
)GLSL";

    case 0xad0611807e43e1acull: // #21: BT.709 YUV420P movie shader
        return R"GLSL(
#version 410 core
in vec2 v_uv;
uniform sampler2D u_tex0;
uniform sampler2D u_tex1;
uniform sampler2D u_tex2;
out vec4 o_color;
void main() {
    float y = texture(u_tex0, v_uv).r - 0.0625;
    float u = texture(u_tex1, v_uv).r - 0.5;
    float v = texture(u_tex2, v_uv).r - 0.5;
    float r = clamp(1.1644 * y + 1.7927 * v, 0.0, 1.0);
    float g = clamp(1.1644 * y - 0.2133 * u - 0.5329 * v, 0.0, 1.0);
    float b = clamp(1.1644 * y + 2.1124 * u, 0.0, 1.0);
    o_color = vec4(r, g, b, 1.0);
}
)GLSL";

    case 0xb646a18ab4710938ull: // #00: 3x3 box blur
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
out vec4 o_color;
void main() {
    vec4 acc = vec4(0.0);
    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            vec2 off = vec2(float(x) * 0.0005208333, float(y) * 0.0009259259);
            acc += texture(u_tex0, v_uv + off);
        }
    }
    o_color = acc * v_color * (1.0 / 9.0);
}
)GLSL";

    case 0xfdccaadb6fc2883eull: // #01: vertical edge fade (top/bottom 1/6)
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
out vec4 o_color;
void main() {
    vec4 c = texture(u_tex0, v_uv) * v_color;
    float a = c.a;
    if (a != 0.0) {
        if (v_uv.y < (1.0 / 6.0)) a = c.a * v_uv.y * 6.0;
        else if (v_uv.y >= (5.0 / 6.0)) a = c.a * (6.0 - 6.0 * v_uv.y);
    }
    o_color = vec4(c.rgb, a);
}
)GLSL";

    case 0x15cd08503c1c208aull: // #02: brighten 1.5x + sb[3].x alpha boost
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
uniform vec4 u_ps_sb[4];
out vec4 o_color;
void main() {
    vec4 c = clamp(texture(u_tex0, v_uv) * v_color * 1.5, 0.0, 1.0);
    float a = c.a * u_ps_sb[3].x + c.a;
    o_color = vec4(c.rgb, a);
}
)GLSL";

    case 0x66cc941e84d23bbfull: // #05: solid sb[0..2].x color + mask alpha
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
uniform vec4 u_ps_sb[4];
out vec4 o_color;
void main() {
    vec4 t = texture(u_tex0, v_uv);
    float a = clamp(t.r * v_color.r + u_ps_sb[3].x, 0.0, 1.0);
    o_color = vec4(u_ps_sb[0].x, u_ps_sb[1].x, u_ps_sb[2].x, a);
}
)GLSL";

    case 0xa00f0d9a73bde436ull: // #09: invert alpha
        return R"GLSL(
#version 410 core
in vec2 v_uv;
uniform sampler2D u_tex0;
out vec4 o_color;
void main() {
    vec4 t = texture(u_tex0, v_uv);
    o_color = vec4(t.rgb, 1.0 - t.a);
}
)GLSL";

    case 0xf0dcd2eec83dfd03ull: // #11: zero-alpha fallback solid
        return R"GLSL(
#version 410 core
in vec4 v_color;
out vec4 o_color;
void main() {
    o_color = (v_color.a == 0.0) ? vec4(0.0, 0.0, 0.0, 0.25) : v_color;
}
)GLSL";

    case 0xacc30cf59caa7cecull: // #12: max(t0, t1) + v_color
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
uniform sampler2D u_tex1;
out vec4 o_color;
void main() {
    vec4 t0 = texture(u_tex0, v_uv);
    vec4 t1 = texture(u_tex1, v_uv);
    vec4 m = max(vec4(t0.rgb, t0.r), vec4(t1.rgb, t1.r));
    o_color = clamp(m + v_color, 0.0, 1.0);
}
)GLSL";

    case 0x55ce8c643e3b1662ull: // #15: zero-alpha fallback textured
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
out vec4 o_color;
void main() {
    vec4 c = texture(u_tex0, v_uv) * v_color;
    o_color = (c.a == 0.0) ? vec4(0.0, 0.0, 0.0, 0.25) : c;
}
)GLSL";

    case 0x0cf89556761c571full: // #16: rule/wipe transition
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
uniform sampler2D u_tex1;
uniform vec4 u_ps_sb[4];
out vec4 o_color;
void main() {
    float thresh = u_ps_sb[3].x * 2.0 - 1.0;
    float rule = texture(u_tex1, v_uv).r;
    float a = clamp(thresh - rule + 1.0, 0.0, 1.0);
    vec3 rgb = texture(u_tex0, v_uv).rgb * v_color.rgb;
    o_color = vec4(rgb, a);
}
)GLSL";

    default:
        return R"GLSL(
#version 410 core
in vec4 v_color;
in vec2 v_uv;
uniform sampler2D u_tex0;
out vec4 o_color;
void main() {
    o_color = texture(u_tex0, v_uv) * v_color;
}
)GLSL";
    }
}

} // namespace wa1
