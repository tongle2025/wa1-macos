#include "wa1_audio.hpp"
#include "wa1_host.hpp"
#include <winrecomp/win32_state.hpp>
#include <SDL.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace wa1 {
namespace {

using wr::U32;
inline U32 arg(wr::Process& p, unsigned i) { return p.argument(i); }

std::function<void(wr::Process&)>& g_audio_pump_ptr() {
    static std::function<void(wr::Process&)> fn;
    return fn;
}

struct WasapiState {
    std::map<std::string, U32> vtables;
    U32 render_buf{0};
    U32 mix_fmt_buf{0};
    U32 buffer_frames{2048};
    U32 block_align{4};
    std::uint64_t frames_written{0};

    U32 reg(wr::Process& p, const std::string& cls, unsigned slot, unsigned argc,
            std::function<U32(wr::Process&)> fn) {
        std::string name = cls + "::m" + std::to_string(slot);
        U32 th = p.resolve("wasapi_com.dll", name, false);
        if (!th) {
            p.register_api("wasapi_com.dll", name, argc, std::move(fn), false);
            th = p.resolve("wasapi_com.dll", name, false);
        }
        return th;
    }

    U32 build_vtbl(wr::Process& p, const std::string& cls, unsigned count,
                   const std::map<unsigned, std::pair<unsigned, std::function<U32(wr::Process&)>>>& methods) {
        if (auto it = vtables.find(cls); it != vtables.end()) return it->second;
        U32 vtbl = p.virtual_alloc(0, 4096, 0x3000, 0x04);
        for (unsigned s = 0; s < count; ++s) {
            U32 th = 0;
            if (auto it = methods.find(s); it != methods.end()) {
                th = reg(p, cls, s, it->second.first, it->second.second);
            } else {
                th = reg(p, cls, s, 1, [cls, s](wr::Process&) -> U32 {
                    std::fprintf(stderr, "[WA1-AUDIO] UNHANDLED %s::slot[%u]\n", cls.c_str(), s);
                    return 0u;
                });
            }
            p.memory.store(vtbl + s * 4, th, 32);
        }
        vtables[cls] = vtbl;
        return vtbl;
    }

    U32 make_obj(wr::Process& p, U32 vtbl) {
        U32 obj = p.virtual_alloc(0, 64, 0x3000, 0x04);
        p.memory.store(obj, vtbl, 32);
        return obj;
    }

    U32 ensure_render_client(wr::Process& p) {
        return build_vtbl(p, "IAudioRenderClient", 8, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {3, {3, [this](wr::Process& q) { // GetBuffer(NumFrames, ppData)
                if (!render_buf) render_buf = q.virtual_alloc(0, 65536, 0x3000, 0x04);
                if (arg(q, 2)) q.memory.store(arg(q, 2), render_buf, 32);
                return 0u;
            }}},
            {4, {3, [this](wr::Process& q) { // ReleaseBuffer(NumFramesWritten, dwFlags)
                frames_written += arg(q, 1);
                return 0u;
            }}},
        });
    }

    U32 ensure_audio_client(wr::Process& p) {
        return build_vtbl(p, "IAudioClient", 16, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {3, {9, [this](wr::Process& q) { // Initialize(this, shareMode, flags, durLo, durHi, perLo, perHi, pFmt, pGuid)
                U32 fmt = arg(q, 7);
                if (fmt) {
                    U32 tag = q.memory.load(fmt + 0, 16);
                    U32 ch = q.memory.load(fmt + 2, 16);
                    U32 rate = q.memory.load(fmt + 4, 32);
                    U32 align = q.memory.load(fmt + 12, 16);
                    U32 bits = q.memory.load(fmt + 14, 16);
                    if (align) block_align = align;
                    std::fprintf(stderr, "[WA1-AUDIO] IAudioClient::Initialize(tag=%u, %uch, %uHz, %ubit)\n",
                                 tag, ch, rate, bits);
                }
                return 0u;
            }}},
            {4, {2, [this](wr::Process& q) { // GetBufferSize
                if (arg(q, 1)) q.memory.store(arg(q, 1), buffer_frames, 32);
                return 0u;
            }}},
            {5, {2, [](wr::Process& q) { // GetStreamLatency
                if (arg(q, 1)) { q.memory.store(arg(q, 1), 100000, 32); q.memory.store(arg(q, 1) + 4, 0, 32); }
                return 0u;
            }}},
            {6, {2, [](wr::Process& q) { // GetCurrentPadding
                if (arg(q, 1)) q.memory.store(arg(q, 1), 0u, 32);
                return 0u;
            }}},
            {7, {4, [](wr::Process&) { return 0u; }}}, // IsFormatSupported -> S_OK
            {8, {2, [this](wr::Process& q) { // GetMixFormat(ppDeviceFormat) -> WAVEFORMATEX (18 bytes)
                if (!mix_fmt_buf) {
                    mix_fmt_buf = q.virtual_alloc(0, 4096, 0x3000, 0x04);
                    q.memory.store(mix_fmt_buf + 0, 1u, 16);       // WAVE_FORMAT_PCM
                    q.memory.store(mix_fmt_buf + 2, 2u, 16);       // 2 channels
                    q.memory.store(mix_fmt_buf + 4, 48000u, 32);   // 48000 Hz
                    q.memory.store(mix_fmt_buf + 8, 192000u, 32);  // nAvgBytesPerSec
                    q.memory.store(mix_fmt_buf + 12, 4u, 16);      // nBlockAlign
                    q.memory.store(mix_fmt_buf + 14, 16u, 16);     // wBitsPerSample
                    q.memory.store(mix_fmt_buf + 16, 0u, 16);      // cbSize
                }
                if (arg(q, 1)) q.memory.store(arg(q, 1), mix_fmt_buf, 32);
                return 0u;
            }}},
            {9, {3, [](wr::Process& q) { // GetDevicePeriod
                if (arg(q, 1)) { q.memory.store(arg(q, 1), 100000, 32); q.memory.store(arg(q, 1) + 4, 0, 32); }
                if (arg(q, 2)) { q.memory.store(arg(q, 2), 100000, 32); q.memory.store(arg(q, 2) + 4, 0, 32); }
                return 0u;
            }}},
            {10, {1, [](wr::Process&) { return 0u; }}}, // Start
            {11, {1, [](wr::Process&) { return 0u; }}}, // Stop
            {12, {1, [](wr::Process&) { return 0u; }}}, // Reset
            {13, {2, [](wr::Process&) { return 0u; }}}, // SetEventHandle
            {14, {3, [this](wr::Process& q) { // GetService -> IAudioRenderClient
                U32 rc = make_obj(q, ensure_render_client(q));
                if (arg(q, 2)) q.memory.store(arg(q, 2), rc, 32);
                return 0u;
            }}},
        });
    }

    U32 ensure_device(wr::Process& p) {
        return build_vtbl(p, "IMMDevice", 8, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {3, {5, [this](wr::Process& q) { // Activate -> IAudioClient
                U32 ac = make_obj(q, ensure_audio_client(q));
                if (arg(q, 4)) q.memory.store(arg(q, 4), ac, 32);
                return 0u;
            }}},
        });
    }

    U32 ensure_enumerator(wr::Process& p) {
        return build_vtbl(p, "IMMDeviceEnumerator", 10, {
            {0, {3, [](wr::Process& q) { if (arg(q, 2)) q.memory.store(arg(q, 2), arg(q, 0), 32); return 0u; }}},
            {1, {1, [](wr::Process&) { return 2u; }}},
            {2, {1, [](wr::Process&) { return 1u; }}},
            {4, {4, [this](wr::Process& q) { // GetDefaultAudioEndpoint
                U32 dev = make_obj(q, ensure_device(q));
                if (arg(q, 3)) q.memory.store(arg(q, 3), dev, 32);
                return 0u;
            }}},
            {6, {2, [](wr::Process&) { return 0u; }}}, // RegisterEndpointNotificationCallback
            {7, {2, [](wr::Process&) { return 0u; }}}, // UnregisterEndpointNotificationCallback
        });
    }
};

} // namespace

void install_audio_wasapi(wr::Process& process) {
    auto st = std::make_shared<WasapiState>();

    process.replace_api("ole32.dll", "CoCreateInstance", 5, [st](wr::Process& q) -> U32 {
        U32 ppv = arg(q, 4);
        U32 obj = st->make_obj(q, st->ensure_enumerator(q));
        if (ppv) q.memory.store(ppv, obj, 32);
        std::fprintf(stderr, "[WA1-AUDIO] CoCreateInstance(IMMDeviceEnumerator) -> 0x%08x\n", obj);
        return 0u; // S_OK
    }, false);

    struct WaveOutState {
        SDL_AudioDeviceID dev = 0;
        U32 sample_rate = 48000;
        U32 channels = 2;
        U32 bits = 16;
        U32 bytes_per_sec = 192000;
        U32 cb_fn = 0;
        U32 cb_inst = 0;
        U32 cb_flags = 0;
        std::deque<U32> pending_hdrs;
        std::uint64_t writes = 0;
        std::uint64_t total_bytes = 0;
        bool muted = false;

        void fire_done(wr::Process& q, U32 hdr) {
            q.memory.store(hdr + 16, q.memory.load(hdr + 16, 32) | 0x01u, 32); // WHDR_DONE
            if ((cb_flags & 0x70000u) == 0x30000u && cb_fn) { // CALLBACK_FUNCTION
                std::array<U32, 5> a{0x77770001u, 0x3BDu /*WOM_DONE*/, cb_inst, hdr, 0u};
                q.callback(cb_fn, a, true);
            }
        }
    };
    static std::weak_ptr<WaveOutState> g_wo;
    auto wo = std::make_shared<WaveOutState>();
    g_wo = wo;
    if (const char* m = std::getenv("WA1_MUTE"); m && m[0] == '1') wo->muted = true;

    auto winmm = [&](const char* name, unsigned argc, std::function<U32(wr::Process&)> fn) {
        process.replace_api("WINMM.dll", name, argc, std::move(fn), false);
    };

    winmm("waveOutOpen", 6, [wo](wr::Process& q) -> U32 {
        U32 phwo = arg(q, 0), pwfx = arg(q, 2), cb = arg(q, 3), inst = arg(q, 4), flags = arg(q, 5);
        wo->cb_fn = cb;
        wo->cb_inst = inst;
        wo->cb_flags = flags;
        U32 tag = 1, ch = 2, rate = 48000, bits = 16;
        if (pwfx) {
            tag = q.memory.load(pwfx + 0, 16);
            ch = q.memory.load(pwfx + 2, 16);
            rate = q.memory.load(pwfx + 4, 32);
            bits = q.memory.load(pwfx + 14, 16);
        }
        wo->sample_rate = rate ? rate : 48000;
        wo->channels = ch ? ch : 2;
        wo->bits = bits ? bits : 16;
        wo->bytes_per_sec = wo->sample_rate * wo->channels * (wo->bits / 8);

        if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
            SDL_AudioSpec want{}, have{};
            want.freq = int(wo->sample_rate);
            want.channels = Uint8(wo->channels);
            want.format = (tag == 3 || wo->bits == 32) ? AUDIO_F32LSB : AUDIO_S16LSB;
            want.samples = 1024;
            want.callback = nullptr; // SDL_QueueAudio push mode
            wo->dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
            if (wo->dev) {
                SDL_PauseAudioDevice(wo->dev, 0);
            }
        }
        if (phwo) q.memory.store(phwo, 0x77770001u, 32);
        std::fprintf(stderr, "[WA1-AUDIO] waveOutOpen(tag=%u %uch %uHz %ubit cb=0x%x flags=0x%x) -> sdl_dev=%u\n",
                     tag, wo->channels, wo->sample_rate, wo->bits, cb, flags, wo->dev);
        return 0u;
    });
    winmm("waveOutPrepareHeader", 3, [](wr::Process& q) -> U32 {
        U32 hdr = arg(q, 1);
        if (hdr) q.memory.store(hdr + 16, q.memory.load(hdr + 16, 32) | 0x02u, 32); // WHDR_PREPARED
        return 0u;
    });
    winmm("waveOutUnprepareHeader", 3, [](wr::Process& q) -> U32 {
        U32 hdr = arg(q, 1);
        if (hdr) q.memory.store(hdr + 16, q.memory.load(hdr + 16, 32) & ~0x02u, 32);
        return 0u;
    });
    winmm("waveOutWrite", 3, [wo](wr::Process& q) -> U32 {
        U32 hdr = arg(q, 1);
        if (hdr) {
            U32 data_ptr = q.memory.load(hdr + 0, 32);
            U32 len = q.memory.load(hdr + 4, 32);
            if (data_ptr && len > 0 && len <= 1048576u) {
                static thread_local std::vector<std::uint8_t> pcm;
                pcm.resize(len);
                q.memory.copy_out(data_ptr, std::span<std::uint8_t>(pcm.data(), len));
                if (!host().dump_audio_path.empty()) {
                    static std::ofstream pcm_out;
                    static std::ofstream csv_out;
                    static Uint64 t_start = SDL_GetPerformanceCounter();
                    if (!pcm_out.is_open()) {
                        pcm_out.open(host().dump_audio_path, std::ios::binary | std::ios::trunc);
                        csv_out.open(host().dump_audio_path + ".csv", std::ios::trunc);
                        csv_out << "frame,wall_ms,len,queued_before,rms,zero_samples\n";
                    }
                    pcm_out.write(reinterpret_cast<const char*>(pcm.data()), std::streamsize(len));
                    const std::size_t n_samp = len / 2;
                    const auto* s16 = reinterpret_cast<const std::int16_t*>(pcm.data());
                    double sum2 = 0.0;
                    std::size_t zeros = 0;
                    for (std::size_t i = 0; i < n_samp; ++i) {
                        if (s16[i] == 0) ++zeros;
                        sum2 += double(s16[i]) * double(s16[i]);
                    }
                    const double rms = n_samp ? std::sqrt(sum2 / double(n_samp)) : 0.0;
                    const double wall_ms = double(SDL_GetPerformanceCounter() - t_start) * 1000.0 / double(SDL_GetPerformanceFrequency());
                    csv_out << host().present_count << "," << wall_ms << "," << len << ","
                            << (wo->dev ? SDL_GetQueuedAudioSize(wo->dev) : 0u) << "," << rms << "," << zeros << "\n";
                }
                if (wo->dev && !wo->muted) {
                    SDL_QueueAudio(wo->dev, pcm.data(), len);
                }
            }
            ++wo->writes;
            wo->total_bytes += len;
            const Uint32 qsz = wo->dev ? SDL_GetQueuedAudioSize(wo->dev) : 0u;
            static int underrun_logs = 0;
            if (wo->dev && wo->writes > 10 && qsz <= len && underrun_logs < 15) {
                ++underrun_logs;
                std::fprintf(stderr, "[WA1-AUDIO] UNDERRUN write#%llu len=%u queued_after=%u pending=%zu\n",
                             (unsigned long long)wo->writes, len, qsz, wo->pending_hdrs.size());
            }
            if (wo->writes <= 5 || wo->writes == 100 || wo->writes == 500) {
                std::fprintf(stderr, "[WA1-AUDIO] waveOutWrite #%llu (len=%u, total=%llu B, queued=%u)\n",
                             (unsigned long long)wo->writes, len, (unsigned long long)wo->total_bytes, qsz);
            }
            // Pace WOM_DONE with ~160ms target queue so long frames/scene transitions never underrun audio,
            // while still preventing mixer thread (tid=9) from outrunning async voice decoder threads.
            const U32 target_q = std::max<U32>(wo->bytes_per_sec / 6u, len * 8u);
            if (!wo->dev || qsz < target_q) {
                wo->fire_done(q, hdr);
            } else {
                wo->pending_hdrs.push_back(hdr);
            }
        }
        return 0u;
    });
    winmm("waveOutReset", 1, [wo](wr::Process& q) -> U32 {
        if (wo->dev) SDL_ClearQueuedAudio(wo->dev);
        while (!wo->pending_hdrs.empty()) {
            U32 h = wo->pending_hdrs.front();
            wo->pending_hdrs.pop_front();
            wo->fire_done(q, h);
        }
        return 0u;
    });
    winmm("waveOutClose", 1, [wo](wr::Process&) -> U32 {
        wo->pending_hdrs.clear();
        if (wo->dev) { SDL_CloseAudioDevice(wo->dev); wo->dev = 0; }
        return 0u;
    });

    static std::function<void(wr::Process&)> g_pump_fn;
    g_pump_fn = [wo](wr::Process& p) {
        // Release up to 4 completed buffers per poll when queued < ~160ms so audio never starves after a heavy frame
        const U32 target_q = std::max<U32>(wo->bytes_per_sec / 6u, 16384u);
        int released = 0;
        while (!wo->pending_hdrs.empty() && released < 4 &&
               (!wo->dev || SDL_GetQueuedAudioSize(wo->dev) < target_q)) {
            U32 h = wo->pending_hdrs.front();
            wo->pending_hdrs.pop_front();
            wo->fire_done(p, h);
            ++released;
        }
    };
    g_audio_pump_ptr() = g_pump_fn;
}

void audio_pump(wr::Process& process) {
    if (auto& fn = g_audio_pump_ptr()) fn(process);
}

} // namespace wa1
