#include "wa1_host.hpp"
#include "wa1_macos_window.hpp"
#include <SDL.h>
#include <algorithm>
#include <cmath>

namespace wa1 {

HostState& host() {
    static HostState s;
    return s;
}

static void compute_letterbox(int container_w, int container_h, int target_w, int target_h,
                              int& out_x, int& out_y, int& out_w, int& out_h) {
    if (container_w <= 0 || container_h <= 0 || target_w <= 0 || target_h <= 0) {
        out_x = out_y = 0;
        out_w = std::max(1, container_w);
        out_h = std::max(1, container_h);
        return;
    }
    double scale_x = double(container_w) / double(target_w);
    double scale_y = double(container_h) / double(target_h);
    double scale = std::min(scale_x, scale_y);
    out_w = std::max(1, int(std::lround(target_w * scale)));
    out_h = std::max(1, int(std::lround(target_h * scale)));
    out_x = (container_w - out_w) / 2;
    out_y = (container_h - out_h) / 2;
}

void host_update_viewport() {
    auto& h = host();
    if (!h.window) return;
    int ww = 0, wh = 0, dw = 0, dh = 0;
    SDL_GetWindowSize(h.window, &ww, &wh);
    SDL_GL_GetDrawableSize(h.window, &dw, &dh);
    h.drawable_w = std::max(1, dw);
    h.drawable_h = std::max(1, dh);
    compute_letterbox(h.drawable_w, h.drawable_h, h.logical_w, h.logical_h,
                      h.render_x, h.render_y, h.render_w, h.render_h);
    compute_letterbox(ww, wh, h.logical_w, h.logical_h,
                      h.win_content_x, h.win_content_y, h.win_content_w, h.win_content_h);
}

static std::uint8_t sdl_scancode_to_vk(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_RETURN:
    case SDL_SCANCODE_KP_ENTER: return 0x0D; // VK_RETURN
    case SDL_SCANCODE_ESCAPE: return 0x1B; // VK_ESCAPE
    case SDL_SCANCODE_BACKSPACE: return 0x08; // VK_BACK
    case SDL_SCANCODE_TAB: return 0x09; // VK_TAB
    case SDL_SCANCODE_SPACE: return 0x20; // VK_SPACE
    case SDL_SCANCODE_LSHIFT:
    case SDL_SCANCODE_RSHIFT: return 0x10; // VK_SHIFT
    case SDL_SCANCODE_LCTRL:
    case SDL_SCANCODE_RCTRL: return 0x11; // VK_CONTROL
    case SDL_SCANCODE_LALT:
    case SDL_SCANCODE_RALT: return 0x12; // VK_MENU
    case SDL_SCANCODE_PAGEUP: return 0x21; // VK_PRIOR
    case SDL_SCANCODE_PAGEDOWN: return 0x22; // VK_NEXT
    case SDL_SCANCODE_END: return 0x23; // VK_END
    case SDL_SCANCODE_HOME: return 0x24; // VK_HOME
    case SDL_SCANCODE_LEFT: return 0x25; // VK_LEFT
    case SDL_SCANCODE_UP: return 0x26; // VK_UP
    case SDL_SCANCODE_RIGHT: return 0x27; // VK_RIGHT
    case SDL_SCANCODE_DOWN: return 0x28; // VK_DOWN
    case SDL_SCANCODE_DELETE: return 0x2E; // VK_DELETE
    default: break;
    }
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
        return static_cast<std::uint8_t>('A' + (sc - SDL_SCANCODE_A));
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9)
        return static_cast<std::uint8_t>('1' + (sc - SDL_SCANCODE_1));
    if (sc == SDL_SCANCODE_0) return '0';
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12)
        return static_cast<std::uint8_t>(0x70 + (sc - SDL_SCANCODE_F1));
    return 0;
}

static std::uint32_t make_lparam(int x, int y) {
    return (std::uint32_t(y & 0xFFFF) << 16) | std::uint32_t(x & 0xFFFF);
}

static std::uint32_t current_mouse_wparam(const HostState& h) {
    std::uint32_t wp = 0;
    if (h.mouse_left) wp |= 0x0001;
    if (h.mouse_right) wp |= 0x0002;
    if (h.mouse_middle) wp |= 0x0010;
    if (h.key_down[0x10]) wp |= 0x0004;
    if (h.key_down[0x11]) wp |= 0x0008;
    return wp;
}

static void update_mouse_pos(HostState& h, int wx, int wy) {
    int cx = h.win_content_w > 0
        ? int(std::lround(double(wx - h.win_content_x) * double(h.logical_w) / double(h.win_content_w)))
        : wx;
    int cy = h.win_content_h > 0
        ? int(std::lround(double(wy - h.win_content_y) * double(h.logical_h) / double(h.win_content_h)))
        : wy;
    h.mouse_x = std::clamp(cx, 0, h.logical_w - 1);
    h.mouse_y = std::clamp(cy, 0, h.logical_h - 1);
}

void host_poll_sdl_events() {
    auto& h = host();
    if (!h.window) return;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_QUIT:
            h.quit_requested = true;
            h.msg_queue.push_back({0x0010u /*WM_CLOSE*/, 0, 0});
            h.msg_queue.push_back({0x0012u /*WM_QUIT*/, 0, 0});
            break;
        case SDL_WINDOWEVENT:
            if (ev.window.event == SDL_WINDOWEVENT_RESIZED ||
                ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                ev.window.event == SDL_WINDOWEVENT_EXPOSED) {
                host_update_viewport();
            } else if (ev.window.event == SDL_WINDOWEVENT_CLOSE) {
                h.quit_requested = true;
                h.msg_queue.push_back({0x0010u, 0, 0});
                h.msg_queue.push_back({0x0012u, 0, 0});
            }
            break;
        case SDL_KEYDOWN: {
            const SDL_Keymod mods = static_cast<SDL_Keymod>(ev.key.keysym.mod);
            // Cmd+F or Alt+Enter -> native macOS fullscreen
            if ((ev.key.keysym.scancode == SDL_SCANCODE_F && (mods & KMOD_GUI)) ||
                (ev.key.keysym.scancode == SDL_SCANCODE_RETURN && (mods & KMOD_ALT))) {
                macos_toggle_fullscreen(h.window);
                break;
            }
            // Cmd+Q -> clean quit
            if (ev.key.keysym.scancode == SDL_SCANCODE_Q && (mods & KMOD_GUI)) {
                h.quit_requested = true;
                h.msg_queue.push_back({0x0010u, 0, 0});
                h.msg_queue.push_back({0x0012u, 0, 0});
                break;
            }
            // F3 or Cmd+I -> toggle built-in performance HUD overlay
            if (ev.key.keysym.scancode == SDL_SCANCODE_F3 ||
                (ev.key.keysym.scancode == SDL_SCANCODE_I && (mods & KMOD_GUI))) {
                macos_hud_toggle(h.window);
                break;
            }
            // Cmd+D -> dump next frame's D3D11 draw calls + textures
            if (ev.key.keysym.scancode == SDL_SCANCODE_D && (mods & KMOD_GUI)) {
                h.trace_next_frame = true;
                std::fprintf(stderr, "[WA1-DIAG] Armed 1-frame D3D11 draw trace -> /tmp/wa1_frame_trace.txt\n");
                break;
            }
            // Cmd+P -> capture 30-frame live CPU/API hotspot profile
            if (ev.key.keysym.scancode == SDL_SCANCODE_P && (mods & KMOD_GUI)) {
                h.live_profile_frames = 30;
                std::fprintf(stderr, "[WA1-DIAG] Armed 30-frame live CPU/API profile -> /tmp/wa1_live_profile.json\n");
                break;
            }
            const std::uint8_t vk = sdl_scancode_to_vk(ev.key.keysym.scancode);
            if (vk) {
                h.key_down[vk] = true;
                h.msg_queue.push_back({0x0100u /*WM_KEYDOWN*/, vk, 1u});
            }
            break;
        }
        case SDL_KEYUP: {
            const std::uint8_t vk = sdl_scancode_to_vk(ev.key.keysym.scancode);
            if (vk) {
                h.key_down[vk] = false;
                h.msg_queue.push_back({0x0101u /*WM_KEYUP*/, vk, 0xC0000001u});
            }
            break;
        }
        case SDL_MOUSEMOTION:
            update_mouse_pos(h, ev.motion.x, ev.motion.y);
            h.msg_queue.push_back({0x0200u /*WM_MOUSEMOVE*/, current_mouse_wparam(h), make_lparam(h.mouse_x, h.mouse_y)});
            break;
        case SDL_MOUSEBUTTONDOWN:
            update_mouse_pos(h, ev.button.x, ev.button.y);
            if (ev.button.button == SDL_BUTTON_LEFT) {
                h.mouse_left = true;
                h.key_down[0x01] = true;
                h.msg_queue.push_back({0x0201u /*WM_LBUTTONDOWN*/, current_mouse_wparam(h), make_lparam(h.mouse_x, h.mouse_y)});
            } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                h.mouse_right = true;
                h.key_down[0x02] = true;
                h.msg_queue.push_back({0x0204u /*WM_RBUTTONDOWN*/, current_mouse_wparam(h), make_lparam(h.mouse_x, h.mouse_y)});
            } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
                h.mouse_middle = true;
                h.key_down[0x04] = true;
                h.msg_queue.push_back({0x0207u /*WM_MBUTTONDOWN*/, current_mouse_wparam(h), make_lparam(h.mouse_x, h.mouse_y)});
            }
            break;
        case SDL_MOUSEBUTTONUP:
            update_mouse_pos(h, ev.button.x, ev.button.y);
            if (ev.button.button == SDL_BUTTON_LEFT) {
                h.mouse_left = false;
                h.key_down[0x01] = false;
                h.msg_queue.push_back({0x0202u /*WM_LBUTTONUP*/, current_mouse_wparam(h), make_lparam(h.mouse_x, h.mouse_y)});
            } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                h.mouse_right = false;
                h.key_down[0x02] = false;
                h.msg_queue.push_back({0x0205u /*WM_RBUTTONUP*/, current_mouse_wparam(h), make_lparam(h.mouse_x, h.mouse_y)});
            } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
                h.mouse_middle = false;
                h.key_down[0x04] = false;
                h.msg_queue.push_back({0x0208u /*WM_MBUTTONUP*/, current_mouse_wparam(h), make_lparam(h.mouse_x, h.mouse_y)});
            }
            break;
        case SDL_MOUSEWHEEL: {
            const int delta = ev.wheel.y * 120;
            const std::uint32_t wp = (std::uint32_t(delta & 0xFFFF) << 16) | (current_mouse_wparam(h) & 0xFFFF);
            h.msg_queue.push_back({0x020Au /*WM_MOUSEWHEEL*/, wp, make_lparam(h.mouse_x, h.mouse_y)});
            break;
        }
        default:
            break;
        }
    }
}

void host_shutdown() {
    auto& h = host();
    if (h.gl_context) {
        SDL_GL_DeleteContext(h.gl_context);
        h.gl_context = nullptr;
    }
    if (h.window) {
        SDL_DestroyWindow(h.window);
        h.window = nullptr;
    }
    SDL_Quit();
}

} // namespace wa1
