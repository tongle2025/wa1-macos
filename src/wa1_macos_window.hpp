#pragma once

struct SDL_Window;

namespace wa1 {

struct HudMetrics {
    double fps = 0.0;
    double frame_ms = 0.0;
    double cpu_ms = 0.0;
    double draw_ms = 0.0;
    double map_ms = 0.0;
    double swap_ms = 0.0;
    double sleep_ms = 0.0;
    double draws_per_frame = 0.0;
    double kinst_per_frame = 0.0;
};

void macos_configure_window(SDL_Window* win);
bool macos_is_fullscreen(SDL_Window* win);
void macos_set_fullscreen(SDL_Window* win, bool want);
void macos_toggle_fullscreen(SDL_Window* win);
void macos_resize_window(SDL_Window* win, int w, int h);
void macos_hud_toggle(SDL_Window* win);
void macos_hud_set_visible(SDL_Window* win, bool visible);
bool macos_hud_is_visible();
void macos_hud_update(SDL_Window* win, const HudMetrics& m);

} // namespace wa1
