#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

struct SDL_Window;

namespace wa1 {

struct QueuedWinMsg {
    std::uint32_t msg = 0;
    std::uint32_t wparam = 0;
    std::uint32_t lparam = 0;
};

struct ScriptEvent {
    int frame = 0;
    std::string cmd; // "move", "click", "key", "dump", "trace"
    int a = 0;
    int b = 0;
    std::string str;
};

struct HostState {
    SDL_Window* window = nullptr;
    void* gl_context = nullptr;

    int logical_w = 1280;
    int logical_h = 720;
    int drawable_w = 1280;
    int drawable_h = 720;
    // Aspect-preserving content rect inside drawable (pixels) and logical window (points)
    int render_x = 0, render_y = 0, render_w = 1280, render_h = 720;
    int win_content_x = 0, win_content_y = 0, win_content_w = 1280, win_content_h = 720;

    bool quit_requested = false;
    bool headless = false;
    int max_frames = 0; // 0 = unlimited
    int present_count = 0;
    std::string dump_frame_path;
    int dump_frame_num = 0;
    int auto_click_interval = 0; // if > 0, synthesize left-click every N frames (for smoke tests)
    bool trace_next_frame = false; // Cmd+D: dump next frame's D3D11 draw calls to /tmp/wa1_frame_trace.txt
    int live_profile_frames = 0;   // Cmd+P: profile next N frames to /tmp/wa1_live_profile.json
    std::string dump_audio_path;   // --dump-audio: record raw PCM + timing log for automated analysis
    std::vector<ScriptEvent> script_events; // --script: frame-accurate automated input/dump playback

    // Input state (Windows VK codes 0..255)
    bool key_down[256] = {};
    int mouse_x = 640; // in game client coordinates (0..logical_w)
    int mouse_y = 360; // in game client coordinates (0..logical_h)
    bool mouse_left = false;
    bool mouse_right = false;
    bool mouse_middle = false;
    std::deque<QueuedWinMsg> msg_queue;
};

HostState& host();
void host_update_viewport();
void host_poll_sdl_events();
void host_shutdown();

} // namespace wa1
