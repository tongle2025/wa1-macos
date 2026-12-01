#pragma once

struct SDL_Window;

namespace wa1 {

void macos_configure_window(SDL_Window* win);
void macos_toggle_fullscreen(SDL_Window* win);

} // namespace wa1
