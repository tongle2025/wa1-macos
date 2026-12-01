#include "wa1_ffmpeg.hpp"
#include "wa1_host.hpp"
#include <cstdlib>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace wa1 {
namespace {

using wr::U32;
namespace fs = std::filesystem;

inline U32 arg(wr::Process& p, unsigned i) { return p.argument(i); }

static std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static fs::path resolve_movie_path(const fs::path& root, const std::string& raw) {
    std::string s = raw;
    std::replace(s.begin(), s.end(), '\\', '/');
    auto lower = to_lower_ascii(s);
    for (const char* pfx : {"c:/winrecomp/./", "c:/winrecomp/", "c:/wa1/./", "c:/wa1/", "./"}) {
        if (lower.rfind(pfx, 0) == 0) {
            s = s.substr(std::strlen(pfx));
            lower = to_lower_ascii(s);
        }
    }
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    fs::path cur = root;
    std::size_t pos = 0;
    while (pos < s.size()) {
        std::size_t slash = s.find('/', pos);
        std::string comp = (slash == std::string::npos) ? s.substr(pos) : s.substr(pos, slash - pos);
        pos = (slash == std::string::npos) ? s.size() : slash + 1;
        if (comp.empty() || comp == ".") continue;
        fs::path direct = cur / comp;
        if (fs::exists(direct)) {
            cur = direct;
        } else if (fs::is_directory(cur)) {
            std::string cl = to_lower_ascii(comp);
            bool found = false;
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(cur, ec)) {
                if (to_lower_ascii(entry.path().filename().string()) == cl) {
                    cur = entry.path();
                    found = true;
                    break;
                }
            }
            if (!found) cur = direct;
        } else {
            cur = direct;
        }
    }
    return cur;
}

static void write_guest_bytes(wr::Process& q, U32 addr, const void* src, std::size_t len) {
    if (!addr || !src || !len) return;
    q.memory.copy_in(addr, std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(src), len));
}

struct GuestFormatCtx {
    AVFormatContext* fmt = nullptr;
    U32 guest_addr = 0;
    std::vector<U32> stream_addrs;
    std::vector<U32> codec_addrs;
};

struct GuestCodecCtx {
    AVCodecContext* ctx = nullptr;
    AVStream* stream = nullptr;
    U32 guest_addr = 0;
};

struct GuestFrame {
    AVFrame* frame = nullptr;
    U32 guest_addr = 0;
    U32 guest_buf = 0;
    U32 guest_buf_cap = 0;
    int pic_w = 0, pic_h = 0;
};

struct GuestSws {
    SwsContext* sws = nullptr;
    int dst_w = 0, dst_h = 0;
    AVPixelFormat dst_fmt = AV_PIX_FMT_RGBA;
};

struct FfmpegState {
    fs::path game_root;
    std::map<U32, std::shared_ptr<GuestFormatCtx>> fmts;
    std::map<U32, std::shared_ptr<GuestCodecCtx>> codecs;
    std::map<U32, const AVCodec*> codec_descs;
    std::map<U32, std::shared_ptr<GuestFrame>> frames;
    std::map<U32, std::shared_ptr<GuestSws>> sws_map;
    std::map<U32, AVPacket*> pkts; // keyed by guest AVPacket* address
    AVPacket* last_read_pkt = nullptr;
    U32 next_codec_desc = 0x76000000u;
    U32 next_sws = 0x76100000u;

    AVPacket* get_pkt(U32 guest_pkt) {
        auto it = pkts.find(guest_pkt);
        if (it != pkts.end()) return it->second;
        AVPacket* p = av_packet_alloc();
        pkts[guest_pkt] = p;
        return p;
    }
};

} // namespace

void install_ffmpeg(wr::Process& process, const fs::path& game_root) {
    auto st = std::make_shared<FfmpegState>();
    st->game_root = game_root;

    auto ff = [&](const char* dll, const char* name, unsigned argc, std::function<U32(wr::Process&)> fn) {
        process.replace_api(dll, name, argc, std::move(fn), true); // cdecl!
    };

    // Registration / logging no-ops
    ff("avcodec-58.dll", "avcodec_register_all", 0, [](auto&) { return 0u; });
    ff("avfilter-7.dll", "avfilter_register_all", 0, [](auto&) { return 0u; });
    ff("avformat-58.dll", "av_register_all", 0, [](auto&) { return 0u; });
    ff("avutil-56.dll", "av_log_set_level", 1, [](auto& q) {
        av_log_set_level(static_cast<int>(arg(q, 0)));
        return 0u;
    });

    // Memory helpers
    ff("avutil-56.dll", "av_malloc", 1, [](auto& q) {
        U32 sz = std::max<U32>(arg(q, 0), 64u);
        return q.virtual_alloc(0, sz, 0x3000, 0x04);
    });
    ff("avutil-56.dll", "av_freep", 1, [](auto& q) {
        U32 pp = arg(q, 0);
        if (pp) q.memory.store(pp, 0u, 32);
        return 0u;
    });

    // Format context
    ff("avformat-58.dll", "avformat_alloc_context", 0, [st](auto& q) {
        U32 gaddr = q.virtual_alloc(0, 4096, 0x3000, 0x04);
        auto gf = std::make_shared<GuestFormatCtx>();
        gf->guest_addr = gaddr;
        gf->fmt = avformat_alloc_context();
        st->fmts[gaddr] = gf;
        return gaddr;
    });
    ff("avformat-58.dll", "avformat_free_context", 1, [st](auto& q) {
        U32 gaddr = arg(q, 0);
        if (auto it = st->fmts.find(gaddr); it != st->fmts.end()) {
            if (it->second->fmt) {
                avformat_close_input(&it->second->fmt);
            }
            for (U32 ca : it->second->codec_addrs) {
                if (auto cit = st->codecs.find(ca); cit != st->codecs.end()) {
                    if (cit->second->ctx) avcodec_free_context(&cit->second->ctx);
                    st->codecs.erase(cit);
                }
            }
            st->fmts.erase(it);
        }
        return 0u;
    });
    ff("avformat-58.dll", "avformat_open_input", 4, [st](auto& q) -> U32 {
        U32 ps = arg(q, 0);
        U32 url_ptr = arg(q, 1);
        std::string url = url_ptr ? q.read_string(url_ptr, 512) : "";
        fs::path resolved = resolve_movie_path(st->game_root, url);
        U32 gaddr = ps ? q.memory.load(ps, 32) : 0;
        std::shared_ptr<GuestFormatCtx> gf;
        if (gaddr && st->fmts.count(gaddr)) {
            gf = st->fmts[gaddr];
        } else {
            gaddr = q.virtual_alloc(0, 4096, 0x3000, 0x04);
            gf = std::make_shared<GuestFormatCtx>();
            gf->guest_addr = gaddr;
            st->fmts[gaddr] = gf;
            if (ps) q.memory.store(ps, gaddr, 32);
        }
        int r = avformat_open_input(&gf->fmt, resolved.c_str(), nullptr, nullptr);
        std::fprintf(stderr, "[WA1-FFMPEG] avformat_open_input(\"%s\") -> %d\n", resolved.c_str(), r);
        if (r < 0) return static_cast<U32>(r);
        return 0u;
    });
    ff("avformat-58.dll", "avformat_close_input", 1, [st](auto& q) {
        U32 ps = arg(q, 0);
        U32 gaddr = ps ? q.memory.load(ps, 32) : 0;
        if (auto it = st->fmts.find(gaddr); it != st->fmts.end()) {
            if (it->second->fmt) avformat_close_input(&it->second->fmt);
            for (U32 ca : it->second->codec_addrs) {
                if (auto cit = st->codecs.find(ca); cit != st->codecs.end()) {
                    if (cit->second->ctx) avcodec_free_context(&cit->second->ctx);
                    st->codecs.erase(cit);
                }
            }
            st->fmts.erase(it);
        }
        if (ps) q.memory.store(ps, 0u, 32);
        return 0u;
    });
    ff("avformat-58.dll", "avformat_find_stream_info", 2, [st](auto& q) -> U32 {
        U32 gaddr = arg(q, 0);
        auto it = st->fmts.find(gaddr);
        if (it == st->fmts.end() || !it->second->fmt) return 0xffffffffu;
        auto& gf = it->second;
        int r = avformat_find_stream_info(gf->fmt, nullptr);
        if (r < 0) return static_cast<U32>(r);

        // Populate 32-bit guest shadow AVStream* array at AVFormatContext + 0x1c
        unsigned n = gf->fmt->nb_streams;
        U32 arr = q.virtual_alloc(0, std::max<U32>(n * 4u, 64u), 0x3000, 0x04);
        q.memory.store(gaddr + 0x18, n, 32);
        q.memory.store(gaddr + 0x1c, arr, 32);

        for (unsigned i = 0; i < n; ++i) {
            AVStream* s = gf->fmt->streams[i];
            U32 gs = q.virtual_alloc(0, 512, 0x3000, 0x04);
            U32 gc = q.virtual_alloc(0, 512, 0x3000, 0x04);
            U32 gp = q.virtual_alloc(0, 256, 0x3000, 0x04);

            // AVStream shadow: +0x08 codec, +0x10 time_base.num, +0x14 time_base.den, +0xb0 codecpar
            q.memory.store(gs + 0x08, gc, 32);
            q.memory.store(gs + 0x10, static_cast<U32>(s->time_base.num), 32);
            q.memory.store(gs + 0x14, static_cast<U32>(s->time_base.den), 32);
            q.memory.store(gs + 0xb0, gp, 32);

            // AVCodecParameters shadow: +0x14 format (e.g. AV_SAMPLE_FMT_FLTP = 8)
            q.memory.store(gp + 0x00, static_cast<U32>(s->codecpar->codec_type), 32);
            q.memory.store(gp + 0x04, static_cast<U32>(s->codecpar->codec_id), 32);
            q.memory.store(gp + 0x14, static_cast<U32>(s->codecpar->format), 32);

            // AVCodecContext shadow: +0x5c width, +0x60 height, +0x70 pix_fmt
            q.memory.store(gc + 0x5c, static_cast<U32>(s->codecpar->width), 32);
            q.memory.store(gc + 0x60, static_cast<U32>(s->codecpar->height), 32);
            q.memory.store(gc + 0x70, static_cast<U32>(s->codecpar->format), 32);

            auto gcc = std::make_shared<GuestCodecCtx>();
            gcc->guest_addr = gc;
            gcc->stream = s;
            st->codecs[gc] = gcc;
            gf->stream_addrs.push_back(gs);
            gf->codec_addrs.push_back(gc);
            q.memory.store(arr + i * 4u, gs, 32);
        }
        return 0u;
    });
    ff("avformat-58.dll", "av_find_best_stream", 6, [st](auto& q) -> U32 {
        U32 gaddr = arg(q, 0);
        int type = static_cast<int>(arg(q, 1));
        int wanted = static_cast<int>(arg(q, 2));
        int related = static_cast<int>(arg(q, 3));
        U32 pdecoder = arg(q, 4);
        int flags = static_cast<int>(arg(q, 5));
        auto it = st->fmts.find(gaddr);
        if (it == st->fmts.end() || !it->second->fmt) return 0xffffffffu;
        const AVCodec* dec = nullptr;
        int idx = av_find_best_stream(it->second->fmt, static_cast<AVMediaType>(type), wanted, related, &dec, flags);
        if (idx >= 0 && pdecoder && dec) {
            U32 handle = st->next_codec_desc;
            st->next_codec_desc += 16u;
            st->codec_descs[handle] = dec;
            q.memory.store(pdecoder, handle, 32);
        }
        return static_cast<U32>(idx);
    });
    ff("avcodec-58.dll", "avcodec_open2", 3, [st](auto& q) -> U32 {
        U32 gc = arg(q, 0);
        U32 dec_handle = arg(q, 1);
        auto cit = st->codecs.find(gc);
        auto dit = st->codec_descs.find(dec_handle);
        if (cit == st->codecs.end() || dit == st->codec_descs.end()) return 0xffffffffu;
        const AVCodec* dec = dit->second;
        AVCodecContext* ctx = avcodec_alloc_context3(dec);
        if (!ctx) return 0xffffffffu;
        avcodec_parameters_to_context(ctx, cit->second->stream->codecpar);
        int r = avcodec_open2(ctx, dec, nullptr);
        if (r < 0) { avcodec_free_context(&ctx); return static_cast<U32>(r); }
        cit->second->ctx = ctx;
        // Refresh shadow fields after open
        q.memory.store(gc + 0x5c, static_cast<U32>(ctx->width), 32);
        q.memory.store(gc + 0x60, static_cast<U32>(ctx->height), 32);
        q.memory.store(gc + 0x70, static_cast<U32>(ctx->pix_fmt), 32);
        std::fprintf(stderr, "[WA1-FFMPEG] avcodec_open2(%s %dx%d fmt=%d) -> 0\n",
                     dec->name, ctx->width, ctx->height, int(ctx->pix_fmt));
        return 0u;
    });

    // Packet read / unref
    ff("avformat-58.dll", "av_read_frame", 2, [st](auto& q) -> U32 {
        U32 gaddr = arg(q, 0);
        U32 gpkt = arg(q, 1);
        auto it = st->fmts.find(gaddr);
        if (it == st->fmts.end() || !it->second->fmt) return 0xffffffffu;
        AVPacket* pkt = st->get_pkt(gpkt);
        av_packet_unref(pkt);
        int r = av_read_frame(it->second->fmt, pkt);
        static const bool trace_ff = (std::getenv("WA1_TRACE_FFMPEG") != nullptr);
        static int trace_read_n = 0;
        if (trace_ff && (host().present_count >= 1950) && trace_read_n < 120) {
            ++trace_read_n;
            std::fprintf(stderr, "[FF-T] f=%d av_read_frame -> r=%d stream=%d size=%d pts=%lld dts=%lld\n",
                         host().present_count, r, pkt->stream_index, pkt->size,
                         (long long)pkt->pts, (long long)pkt->dts);
        }
        if (r >= 0) {
            st->last_read_pkt = pkt;
            q.memory.store(gpkt + 0x1c, static_cast<U32>(pkt->size), 32); // AVPacket.size
            q.memory.store(gpkt + 0x20, static_cast<U32>(pkt->stream_index), 32); // AVPacket.stream_index
        } else {
            q.memory.store(gpkt + 0x1c, 0u, 32);
            q.memory.store(gpkt + 0x20, 0xffffffffu, 32);
        }
        return static_cast<U32>(r);
    });
    ff("avcodec-58.dll", "av_packet_unref", 1, [st](auto& q) {
        U32 gpkt = arg(q, 0);
        if (auto it = st->pkts.find(gpkt); it != st->pkts.end() && it->second) {
            av_packet_unref(it->second);
        }
        if (gpkt) q.memory.store(gpkt + 0x20, 0xffffffffu, 32);
        return 0u;
    });

    // Frame alloc / free / unref
    ff("avutil-56.dll", "av_frame_alloc", 0, [st](auto& q) {
        U32 gaddr = q.virtual_alloc(0, 512, 0x3000, 0x04);
        auto gf = std::make_shared<GuestFrame>();
        gf->guest_addr = gaddr;
        gf->frame = av_frame_alloc();
        st->frames[gaddr] = gf;
        return gaddr;
    });
    ff("avutil-56.dll", "av_frame_free", 1, [st](auto& q) {
        U32 pp = arg(q, 0);
        U32 gaddr = pp ? q.memory.load(pp, 32) : 0;
        if (auto it = st->frames.find(gaddr); it != st->frames.end()) {
            if (it->second->frame) av_frame_free(&it->second->frame);
            st->frames.erase(it);
        }
        if (pp) q.memory.store(pp, 0u, 32);
        return 0u;
    });
    ff("avutil-56.dll", "av_frame_unref", 1, [st](auto& q) {
        U32 gaddr = arg(q, 0);
        if (auto it = st->frames.find(gaddr); it != st->frames.end() && it->second->frame) {
            av_frame_unref(it->second->frame);
        }
        return 0u;
    });

    // avpicture_get_size / avpicture_fill (for dst RGBA frame)
    ff("avcodec-58.dll", "avpicture_get_size", 3, [](auto& q) -> U32 {
        int pix_fmt = static_cast<int>(arg(q, 0));
        int w = static_cast<int>(arg(q, 1));
        int h = static_cast<int>(arg(q, 2));
        return static_cast<U32>(av_image_get_buffer_size(static_cast<AVPixelFormat>(pix_fmt), w, h, 1));
    });
    ff("avcodec-58.dll", "avpicture_fill", 5, [st](auto& q) -> U32 {
        U32 gframe = arg(q, 0);
        U32 ptr = arg(q, 1);
        int pix_fmt = static_cast<int>(arg(q, 2));
        int w = static_cast<int>(arg(q, 3));
        int h = static_cast<int>(arg(q, 4));
        if (auto it = st->frames.find(gframe); it != st->frames.end()) {
            it->second->guest_buf = ptr;
            it->second->pic_w = w;
            it->second->pic_h = h;
        }
        q.memory.store(gframe + 0x00, ptr, 32);
        q.memory.store(gframe + 0x20, static_cast<U32>(w * 4), 32);
        return static_cast<U32>(av_image_get_buffer_size(static_cast<AVPixelFormat>(pix_fmt), w, h, 1));
    });

    // Video decode (avcodec_decode_video2 -> avcodec_send_packet + avcodec_receive_frame)
    ff("avcodec-58.dll", "avcodec_decode_video2", 4, [st](auto& q) -> U32 {
        U32 gc = arg(q, 0);
        U32 gframe = arg(q, 1);
        U32 pgot = arg(q, 2);
        U32 gpkt = arg(q, 3);
        if (pgot) q.memory.store(pgot, 0u, 32);
        const int rem_size = gpkt ? static_cast<int>(q.memory.load(gpkt + 0x1c, 32)) : 0;
        if (rem_size <= 0) return 0u;
        auto cit = st->codecs.find(gc);
        auto fit = st->frames.find(gframe);
        if (cit == st->codecs.end() || !cit->second->ctx || fit == st->frames.end()) return 0xffffffffu;
        AVPacket* pkt = st->get_pkt(gpkt);
        if (!pkt || !pkt->data || pkt->size <= 0) return 0u;
        int r = avcodec_send_packet(cit->second->ctx, pkt);
        static const bool trace_ff = (std::getenv("WA1_TRACE_FFMPEG") != nullptr);
        static int trace_vid_n = 0;
        if (r < 0 && r != AVERROR(EAGAIN)) {
            if (trace_ff && host().present_count >= 1950 && trace_vid_n < 120) {
                ++trace_vid_n;
                std::fprintf(stderr, "[FF-T] f=%d decode_video2 send_pkt ERR r=%d\n", host().present_count, r);
            }
            return static_cast<U32>(r);
        }
        r = avcodec_receive_frame(cit->second->ctx, fit->second->frame);
        if (trace_ff && host().present_count >= 1950 && trace_vid_n < 120) {
            ++trace_vid_n;
            std::fprintf(stderr, "[FF-T] f=%d decode_video2 recv r=%d pts=%lld best=%lld pkt_sz=%d\n",
                         host().present_count, r,
                         (long long)fit->second->frame->pts,
                         (long long)fit->second->frame->best_effort_timestamp, pkt->size);
        }
        if (r == 0) {
            if (pgot) q.memory.store(pgot, 1u, 32);
            std::int64_t pts = fit->second->frame->pts;
            if (pts == AV_NOPTS_VALUE) pts = fit->second->frame->best_effort_timestamp;
            if (pts == AV_NOPTS_VALUE) pts = 0;
            q.memory.store(gframe + 0x68, static_cast<U32>(pts & 0xFFFFFFFFull), 32);
            q.memory.store(gframe + 0x6c, static_cast<U32>((static_cast<std::uint64_t>(pts) >> 32) & 0xFFFFFFFFull), 32);
            return static_cast<U32>(pkt->size);
        }
        return static_cast<U32>(pkt->size);
    });

    // Audio decode (avcodec_decode_audio4 -> avcodec_send_packet + avcodec_receive_frame)
    ff("avcodec-58.dll", "avcodec_decode_audio4", 4, [st](auto& q) -> U32 {
        U32 gc = arg(q, 0);
        U32 gframe = arg(q, 1);
        U32 pgot = arg(q, 2);
        U32 gpkt = arg(q, 3);
        if (pgot) q.memory.store(pgot, 0u, 32);
        const int rem_size = gpkt ? static_cast<int>(q.memory.load(gpkt + 0x1c, 32)) : 0;
        if (rem_size <= 0) return 0u;
        auto cit = st->codecs.find(gc);
        auto fit = st->frames.find(gframe);
        if (cit == st->codecs.end() || !cit->second->ctx || fit == st->frames.end()) return 0xffffffffu;
        // Note: WA1 copies AVPacket onto the stack in 0x4ad4a0 before calling decode_audio4!
        // Match by exact guest address if non-empty, otherwise fall back to the most recently read packet.
        AVPacket* pkt = nullptr;
        if (auto pit = st->pkts.find(gpkt); pit != st->pkts.end() && pit->second && pit->second->size > 0) {
            pkt = pit->second;
        } else if (st->last_read_pkt && st->last_read_pkt->size > 0) {
            pkt = st->last_read_pkt;
        }
        if (!pkt || !pkt->data || pkt->size <= 0) return 0u;
        int r = avcodec_send_packet(cit->second->ctx, pkt);
        if (r < 0 && r != AVERROR(EAGAIN)) return 0u;
        AVFrame* fr = fit->second->frame;
        r = avcodec_receive_frame(cit->second->ctx, fr);
        if (r == 0 && fr->nb_samples > 0) {
            if (pgot) q.memory.store(pgot, 1u, 32);
            q.memory.store(gframe + 0x4c, static_cast<U32>(fr->nb_samples), 32);
            // Copy planar float L/R channels into guest buffer (fr->data[0], fr->data[1])
            const U32 ch_bytes = static_cast<U32>(fr->nb_samples) * 4u;
            const U32 need = ch_bytes * 2u;
            if (!fit->second->guest_buf || fit->second->guest_buf_cap < need) {
                fit->second->guest_buf = q.virtual_alloc(0, std::max<U32>(need, 65536u), 0x3000, 0x04);
                fit->second->guest_buf_cap = std::max<U32>(need, 65536u);
            }
            U32 ch0 = fit->second->guest_buf;
            U32 ch1 = ch0 + ch_bytes;
            if (fr->data[0]) write_guest_bytes(q, ch0, fr->data[0], ch_bytes);
            if (fr->data[1]) write_guest_bytes(q, ch1, fr->data[1], ch_bytes);
            else if (fr->data[0]) write_guest_bytes(q, ch1, fr->data[0], ch_bytes);
            q.memory.store(gframe + 0x00, ch0, 32);
            q.memory.store(gframe + 0x04, ch1, 32);
            // Return full packet size so WA1 doesn't loop forever on the same packet
            return static_cast<U32>(pkt->size);
        }
        return static_cast<U32>(pkt->size);
    });

    // swscale
    ff("swscale-5.dll", "sws_getContext", 10, [st](auto& q) -> U32 {
        int sw = static_cast<int>(arg(q, 0));
        int sh = static_cast<int>(arg(q, 1));
        int sfmt = static_cast<int>(arg(q, 2));
        int dw = static_cast<int>(arg(q, 3));
        int dh = static_cast<int>(arg(q, 4));
        int dfmt = static_cast<int>(arg(q, 5));
        int flags = static_cast<int>(arg(q, 6));
        SwsContext* sc = sws_getContext(sw, sh, static_cast<AVPixelFormat>(sfmt),
                                        dw, dh, static_cast<AVPixelFormat>(dfmt),
                                        flags ? flags : SWS_BILINEAR, nullptr, nullptr, nullptr);
        std::fprintf(stderr, "[WA1-FFMPEG] sws_getContext(%dx%d fmt=%d -> %dx%d fmt=%d) -> %p\n", sw, sh, sfmt, dw, dh, dfmt, (void*)sc);
        if (!sc) return 0u;
        U32 h = st->next_sws;
        st->next_sws += 16u;
        auto gs = std::make_shared<GuestSws>();
        gs->sws = sc;
        gs->dst_w = dw;
        gs->dst_h = dh;
        gs->dst_fmt = static_cast<AVPixelFormat>(dfmt);
        st->sws_map[h] = gs;
        return h;
    });
    ff("swscale-5.dll", "sws_scale", 7, [st](auto& q) -> U32 {
        U32 h = arg(q, 0);
        U32 src_frame_addr = arg(q, 1); // &src_frame->data[0] == src_frame
        int src_y = static_cast<int>(arg(q, 3));
        int src_h = static_cast<int>(arg(q, 4));
        U32 dst_frame_addr = arg(q, 5); // &dst_frame->data[0] == dst_frame
        auto sit = st->sws_map.find(h);
        auto sfit = st->frames.find(src_frame_addr);
        auto dfit = st->frames.find(dst_frame_addr);
        if (sit == st->sws_map.end() || sfit == st->frames.end() || dfit == st->frames.end()) return 0u;
        auto& gs = sit->second;
        AVFrame* sfr = sfit->second->frame;
        if (!sfr || !sfr->data[0] || !dfit->second->guest_buf) return 0u;

        std::vector<std::uint8_t> rgba(std::size_t(gs->dst_w) * gs->dst_h * 4);
        std::uint8_t* dst_planes[4] = {rgba.data(), nullptr, nullptr, nullptr};
        int dst_strides[4] = {gs->dst_w * 4, 0, 0, 0};
        int out_h = sws_scale(gs->sws, sfr->data, sfr->linesize, src_y, src_h, dst_planes, dst_strides);
        write_guest_bytes(q, dfit->second->guest_buf, rgba.data(), rgba.size());
        return static_cast<U32>(out_h);
    });
    ff("swscale-5.dll", "sws_freeContext", 1, [st](auto& q) {
        U32 h = arg(q, 0);
        if (auto it = st->sws_map.find(h); it != st->sws_map.end()) {
            if (it->second->sws) sws_freeContext(it->second->sws);
            st->sws_map.erase(it);
        }
        return 0u;
    });
}

} // namespace wa1
