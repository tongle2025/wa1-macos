#import <Cocoa/Cocoa.h>
#include <SDL.h>
#include <SDL_syswm.h>
#include "wa1_macos_window.hpp"

namespace wa1 {

void macos_configure_window(SDL_Window* win) {
    if (!win) return;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(win, &info)) return;
    NSWindow* nsWin = info.info.cocoa.window;
    if (!nsWin) return;

    // Force explicit sRGB colorspace to prevent washed-out P3 rendering on Retina displays
    [nsWin setColorSpace:[NSColorSpace sRGBColorSpace]];

    // Enable native macOS Spaces fullscreen
    NSWindowCollectionBehavior behavior = [nsWin collectionBehavior];
    behavior |= NSWindowCollectionBehaviorFullScreenPrimary;
    [nsWin setCollectionBehavior:behavior];

    // Enforce sensible minimum size (16:9)
    [nsWin setContentMinSize:NSMakeSize(640, 360)];
}

void macos_toggle_fullscreen(SDL_Window* win) {
    if (!win) return;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(win, &info)) return;
    NSWindow* nsWin = info.info.cocoa.window;
    if (!nsWin) return;
    [nsWin toggleFullScreen:nil];
}

} // namespace wa1
