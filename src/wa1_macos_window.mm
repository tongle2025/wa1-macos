#import <Cocoa/Cocoa.h>
#include <SDL.h>
#include <SDL_syswm.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/resource.h>
#include <unistd.h>
#include "wa1_macos_window.hpp"

@interface WA1HudView : NSView
@property (nonatomic, strong) NSTextField* label;
@end

@implementation WA1HudView
- (NSView*)hitTest:(NSPoint)point {
    (void)point;
    return nil; // Click-through: never steal mouse events from the game
}
@end

namespace wa1 {

namespace {
WA1HudView* g_hud_view = nil;
bool g_hud_visible = false;

struct RusageSampler {
    bool initialized = false;
    uint64_t last_wall_ns = 0;
    uint64_t last_cpu_ns = 0;
    uint64_t last_energy_nj = 0;
    uint64_t last_wkups = 0;
    double timebase_num = 1.0;
    double timebase_den = 1.0;

    void init_timebase() {
        static bool tb_ready = false;
        if (!tb_ready) {
            mach_timebase_info_data_t tb{};
            mach_timebase_info(&tb);
            timebase_num = double(tb.numer);
            timebase_den = double(tb.denom ? tb.denom : 1);
            tb_ready = true;
        }
    }

    uint64_t mach_to_ns(uint64_t ticks) const {
        return uint64_t(double(ticks) * timebase_num / timebase_den);
    }

    void sample(double& cpu_pct, double& power_w, double& mem_mb, double& wkups_s) {
        init_timebase();
        rusage_info_v6 ru{};
        if (proc_pid_rusage(getpid(), RUSAGE_INFO_V6, reinterpret_cast<rusage_info_t*>(&ru)) != 0) {
            cpu_pct = power_w = mem_mb = wkups_s = 0.0;
            return;
        }
        const uint64_t now_ns = mach_to_ns(mach_absolute_time());
        const uint64_t cpu_ns = mach_to_ns(ru.ri_user_time + ru.ri_system_time);
        mem_mb = double(ru.ri_phys_footprint) / (1024.0 * 1024.0);

        if (!initialized || now_ns <= last_wall_ns) {
            initialized = true;
            last_wall_ns = now_ns;
            last_cpu_ns = cpu_ns;
            last_energy_nj = ru.ri_energy_nj;
            last_wkups = ru.ri_pkg_idle_wkups;
            cpu_pct = power_w = wkups_s = 0.0;
            return;
        }
        const double dt_ns = double(now_ns - last_wall_ns);
        const double dt_s = dt_ns / 1e9;
        cpu_pct = (cpu_ns >= last_cpu_ns) ? (double(cpu_ns - last_cpu_ns) / dt_ns) * 100.0 : 0.0;
        power_w = (ru.ri_energy_nj >= last_energy_nj) ? (double(ru.ri_energy_nj - last_energy_nj) / dt_ns) : 0.0;
        wkups_s = (ru.ri_pkg_idle_wkups >= last_wkups && dt_s > 0.0)
            ? double(ru.ri_pkg_idle_wkups - last_wkups) / dt_s : 0.0;

        last_wall_ns = now_ns;
        last_cpu_ns = cpu_ns;
        last_energy_nj = ru.ri_energy_nj;
        last_wkups = ru.ri_pkg_idle_wkups;
    }
};

RusageSampler g_sampler;

void ensure_hud_view(SDL_Window* win) {
    if (g_hud_view || !win) return;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(win, &info)) return;
    NSWindow* nsWin = info.info.cocoa.window;
    if (!nsWin || !nsWin.contentView) return;

    NSView* content = nsWin.contentView;
    const CGFloat hudW = 430.0;
    const CGFloat hudH = 62.0;
    const CGFloat pad = 12.0;
    NSRect frame = NSMakeRect(pad, content.bounds.size.height - hudH - pad, hudW, hudH);

    WA1HudView* v = [[WA1HudView alloc] initWithFrame:frame];
    v.autoresizingMask = NSViewMaxXMargin | NSViewMinYMargin;
    v.wantsLayer = YES;
    v.layer.backgroundColor = [NSColor colorWithSRGBRed:0.05 green:0.07 blue:0.11 alpha:0.78].CGColor;
    v.layer.cornerRadius = 8.0;
    v.layer.borderWidth = 1.0;
    v.layer.borderColor = [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.16].CGColor;

    NSTextField* lbl = [[NSTextField alloc] initWithFrame:NSMakeRect(10.0, 6.0, hudW - 20.0, hudH - 12.0)];
    lbl.editable = NO;
    lbl.selectable = NO;
    lbl.bezeled = NO;
    lbl.drawsBackground = NO;
    lbl.font = [NSFont monospacedSystemFontOfSize:11.5 weight:NSFontWeightMedium];
    lbl.textColor = [NSColor colorWithSRGBRed:0.92 green:0.96 blue:1.0 alpha:0.96];
    lbl.stringValue = @"WA1 Performance HUD (F3 / Cmd+I to hide)\nSampling...";
    [v addSubview:lbl];
    v.label = lbl;
    v.hidden = !g_hud_visible;

    [content addSubview:v];
    g_hud_view = v;
}
} // namespace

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

    if (const char* e = std::getenv("WA1_HUD"); e && e[0] == '1') {
        g_hud_visible = true;
        ensure_hud_view(win);
    }
}

void macos_hud_set_visible(SDL_Window* win, bool visible) {
    g_hud_visible = visible;
    if (visible) {
        ensure_hud_view(win);
        g_sampler.initialized = false;
    }
    if (g_hud_view) {
        g_hud_view.hidden = !visible;
    }
}

void macos_hud_toggle(SDL_Window* win) {
    macos_hud_set_visible(win, !g_hud_visible);
}

bool macos_hud_is_visible() {
    return g_hud_visible;
}

void macos_hud_update(SDL_Window* win, const HudMetrics& m) {
    if (!g_hud_visible || !win) return;
    ensure_hud_view(win);
    if (!g_hud_view || !g_hud_view.label) return;

    double cpu_pct = 0.0, power_w = 0.0, mem_mb = 0.0, wkups_s = 0.0;
    g_sampler.sample(cpu_pct, power_w, mem_mb, wkups_s);

    char buf[256];
    if (power_w > 0.001) {
        std::snprintf(buf, sizeof(buf),
            "FPS %5.1f (%4.1f ms)  CPU %5.1f%%  |  %.2f W\n"
            "Work %4.1fms  Draw %4.2fms  Map %4.2fms  Sleep %4.1fms\n"
            "Mem %4.0f MB  Draws %5.1f/f  %4.0f kInst/f  Wake %3.0f/s",
            m.fps, m.frame_ms, cpu_pct, power_w,
            m.cpu_ms, m.draw_ms, m.map_ms, m.sleep_ms,
            mem_mb, m.draws_per_frame, m.kinst_per_frame, wkups_s);
    } else {
        std::snprintf(buf, sizeof(buf),
            "FPS %5.1f (%4.1f ms)  CPU %5.1f%%  |  Wake %3.0f/s\n"
            "Work %4.1fms  Draw %4.2fms  Map %4.2fms  Sleep %4.1fms\n"
            "Mem %4.0f MB  Draws %5.1f/f  %4.0f kInst/f",
            m.fps, m.frame_ms, cpu_pct, wkups_s,
            m.cpu_ms, m.draw_ms, m.map_ms, m.sleep_ms,
            mem_mb, m.draws_per_frame, m.kinst_per_frame);
    }

    NSColor* tint = (m.fps >= 55.0)
        ? [NSColor colorWithSRGBRed:0.65 green:0.98 blue:0.74 alpha:0.98]
        : (m.fps >= 40.0)
            ? [NSColor colorWithSRGBRed:1.0 green:0.88 blue:0.48 alpha:0.98]
            : [NSColor colorWithSRGBRed:1.0 green:0.52 blue:0.52 alpha:0.98];
    g_hud_view.label.textColor = tint;
    g_hud_view.label.stringValue = [NSString stringWithUTF8String:buf];
}

bool macos_is_fullscreen(SDL_Window* win) {
    if (!win) return false;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(win, &info)) return false;
    NSWindow* nsWin = info.info.cocoa.window;
    if (!nsWin) return false;
    return (([nsWin styleMask] & NSWindowStyleMaskFullScreen) != 0);
}

void macos_set_fullscreen(SDL_Window* win, bool want) {
    if (!win) return;
    if (macos_is_fullscreen(win) == want) return;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(win, &info)) return;
    NSWindow* nsWin = info.info.cocoa.window;
    if (!nsWin) return;
    [nsWin toggleFullScreen:nil];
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

void macos_resize_window(SDL_Window* win, int w, int h) {
    if (!win || w <= 0 || h <= 0) return;
    if (macos_is_fullscreen(win)) return;
    int cw = w, ch = h;
    int disp = SDL_GetWindowDisplayIndex(win);
    SDL_Rect usable{};
    if (disp >= 0 && SDL_GetDisplayUsableBounds(disp, &usable) == 0 && usable.w > 0 && usable.h > 0) {
        // Leave room for macOS title bar (~32pt) and clamp proportionally if larger than screen
        int max_w = usable.w;
        int max_h = std::max(360, usable.h - 32);
        if (cw > max_w || ch > max_h) {
            double s = std::min(double(max_w) / double(cw), double(max_h) / double(ch));
            cw = std::max(640, int(cw * s));
            ch = std::max(360, int(ch * s));
        }
    }
    int cur_w = 0, cur_h = 0;
    SDL_GetWindowSize(win, &cur_w, &cur_h);
    if (cur_w != cw || cur_h != ch) {
        SDL_SetWindowSize(win, cw, ch);
        SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
}

} // namespace wa1
