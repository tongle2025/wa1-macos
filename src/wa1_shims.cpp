#include "wa1_shims.hpp"
#include "wa1_host.hpp"
#include "wa1_macos_window.hpp"
#include "wa1_scheduler.hpp"
#include <winrecomp/win32_state.hpp>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace wa1 {
namespace {

using wr::U32;

inline U32 arg(wr::Process& p, unsigned index) { return p.argument(index); }

std::string utf16_to_utf8(const std::u16string& s) {
    std::string out;
    out.reserve(s.size());
    for (char16_t c : s) {
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

void write_guest_cstr(wr::Process& p, U32 addr, const std::string& s, U32 max_len) {
    if (!addr || !max_len) return;
    const std::size_t n = std::min<std::size_t>(s.size(), max_len - 1);
    for (std::size_t i = 0; i < n; ++i) p.memory.store(addr + U32(i), static_cast<std::uint8_t>(s[i]), 8);
    p.memory.store(addr + U32(n), 0, 8);
}

void write_guest_wstr(wr::Process& p, U32 addr, const std::string& s, U32 max_chars) {
    if (!addr || !max_chars) return;
    const std::size_t n = std::min<std::size_t>(s.size(), max_chars - 1);
    for (std::size_t i = 0; i < n; ++i) p.memory.store(addr + U32(i * 2), static_cast<std::uint8_t>(s[i]), 16);
    p.memory.store(addr + U32(n * 2), 0, 16);
}

std::uint64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::uint64_t now_qpc() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

struct ShimState {
    HostConfig cfg;
    U32 next_event{0x90001000};
    std::map<U32, bool> events;
    U32 steam_apps_obj{0};
    U32 steam_lang_str{0};
    std::uint64_t start_ms{now_ms()};
    struct WorkerThread {
        U32 handle{};
        U32 entry{};
        U32 param{};
        bool started{};
    };
    std::vector<WorkerThread> workers;
    U32 next_thread{0x90009000};
    U32 wnd_proc{0};
    U32 main_hwnd{0x10001u};
};

// Allocate a guest string once
U32 alloc_guest_cstr(wr::Process& p, const std::string& s) {
    U32 ptr = p.virtual_alloc(0, U32(s.size() + 1), 0x3000, 0x04);
    write_guest_cstr(p, ptr, s, U32(s.size() + 1));
    return ptr;
}

} // namespace

void install_wa1_shims(wr::Process& process, const HostConfig& config) {
    auto st = std::make_shared<ShimState>();
    st->cfg = config;

    auto k32 = [&](const char* name, unsigned argc, std::function<U32(wr::Process&)> fn) {
        process.replace_api("KERNEL32.dll", name, argc, std::move(fn), false);
    };
    auto u32 = [&](const char* name, unsigned argc, std::function<U32(wr::Process&)> fn) {
        process.replace_api("USER32.dll", name, argc, std::move(fn), false);
    };
    auto sh32 = [&](const char* name, unsigned argc, std::function<U32(wr::Process&)> fn) {
        process.replace_api("SHELL32.dll", name, argc, std::move(fn), false);
    };
    auto winmm = [&](const char* name, unsigned argc, std::function<U32(wr::Process&)> fn) {
        process.replace_api("WINMM.dll", name, argc, std::move(fn), false);
    };
    auto stub_log = [&](const char* dll, const char* name, unsigned argc, U32 ret, bool cdecl_call = false) {
        std::string d(dll), n(name);
        process.replace_api(dll, name, argc, [st, d, n, ret](wr::Process& q) -> U32 {
            if (st->cfg.trace_apis) {
                std::fprintf(stderr, "[WA1-STUB] %s!%s -> 0x%x\n", d.c_str(), n.c_str(), ret);
            }
            return ret;
        }, cdecl_call);
    };

    // --- KERNEL32.dll ---
    k32("IsProcessorFeaturePresent", 1, [](auto& q) {
        const U32 feat = arg(q, 0);
        // Report SSE/SSE2/RDTSC/CMPXCHG8B/FASTFAIL as present, AVX/AVX2 as absent
        if (feat == 0 || feat == 6 || feat == 10 || feat == 12 || feat == 13 || feat == 23) return 1u;
        return 0u;
    });
    k32("EncodePointer", 1, [](auto& q) { return arg(q, 0) ^ 0x5A5A5A5Au; });
    k32("DecodePointer", 1, [](auto& q) { return arg(q, 0) ^ 0x5A5A5A5Au; });
    k32("IsDebuggerPresent", 0, [](auto&) { return 0; });
    k32("IsValidCodePage", 1, [](auto&) { return 1; });
    k32("WideCharToMultiByte", 8, [](auto& q) -> U32 {
        U32 src_ptr = arg(q, 2);
        std::int32_t src_len = static_cast<std::int32_t>(arg(q, 3));
        U32 dst_ptr = arg(q, 4);
        std::int32_t dst_cap = static_cast<std::int32_t>(arg(q, 5));
        if (!src_ptr) return 0u;
        std::u16string ws;
        if (src_len < 0) {
            ws = q.read_wstring(src_ptr, 32768);
            ws.push_back(u'\0');
        } else {
            ws.reserve(src_len);
            for (std::int32_t i = 0; i < src_len; ++i) ws.push_back(char16_t(q.memory.load(src_ptr + U32(i * 2), 16)));
        }
        std::string u8 = utf16_to_utf8(ws);
        if (dst_cap == 0 || !dst_ptr) return U32(u8.size());
        const std::size_t n = std::min<std::size_t>(u8.size(), std::size_t(dst_cap));
        if (n > 0) q.memory.copy_in(dst_ptr, std::span(reinterpret_cast<const std::uint8_t*>(u8.data()), n));
        return U32(n);
    });
    k32("MultiByteToWideChar", 6, [](auto& q) -> U32 {
        U32 cp = arg(q, 0);
        U32 src_ptr = arg(q, 2);
        std::int32_t src_len = static_cast<std::int32_t>(arg(q, 3));
        U32 dst_ptr = arg(q, 4);
        std::int32_t dst_cap = static_cast<std::int32_t>(arg(q, 5));
        if (!src_ptr) return 0u;
        std::string s;
        if (src_len < 0) {
            s = q.read_string(src_ptr, 32768);
            s.push_back('\0');
        } else {
            s.resize(src_len);
            if (src_len > 0) q.memory.copy_out(src_ptr, std::span(reinterpret_cast<std::uint8_t*>(s.data()), src_len));
        }
        std::u16string ws;
        if (cp == 65001) {
            for (std::size_t i = 0; i < s.size();) {
                unsigned char c = static_cast<unsigned char>(s[i]);
                if (c < 0x80) { ws.push_back(c); ++i; }
                else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
                    ws.push_back(char16_t(((c & 0x1F) << 6) | (s[i + 1] & 0x3F))); i += 2;
                } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
                    ws.push_back(char16_t(((c & 0x0F) << 12) | ((s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F))); i += 3;
                } else { ws.push_back(c); ++i; }
            }
        } else {
            ws.reserve(s.size());
            for (unsigned char c : s) ws.push_back(c);
        }
        if (dst_cap == 0 || !dst_ptr) return U32(ws.size());
        const std::size_t n = std::min<std::size_t>(ws.size(), std::size_t(dst_cap));
        for (std::size_t i = 0; i < n; ++i) q.memory.store(dst_ptr + U32(i * 2), U32(ws[i]), 16);
        return U32(n);
    });
    k32("SetUnhandledExceptionFilter", 1, [](auto&) { return 0; });
    k32("UnhandledExceptionFilter", 1, [](auto&) { return 0; });
    k32("InitializeSListHead", 1, [](auto& q) {
        U32 p = arg(q, 0);
        if (p) { q.memory.store(p, 0, 32); q.memory.store(p + 4, 0, 32); }
        return 0;
    });
    k32("InitializeCriticalSectionEx", 3, [](auto& q) {
        U32 cs = arg(q, 0);
        if (cs) {
            for (U32 i = 0; i < 24; i += 4) q.memory.store(cs + i, 0, 32);
            q.memory.store(cs + 4, 0xffffffffu, 32);
            q.state().critical_sections.insert(cs);
            q.state().critical_depth[cs] = 0;
        }
        return 1u;
    });
    k32("GetProcAddress", 2, [st](auto& q) -> U32 {
        U32 hmod = arg(q, 0);
        U32 name_or_ord = arg(q, 1);
        std::string mod = q.module_name(hmod);
        std::string name = (name_or_ord <= 0xffffu) ? ("#" + std::to_string(name_or_ord)) : q.read_string(name_or_ord, 260);
        try {
            return q.resolve(mod, name, false);
        } catch (...) {
            if (st->cfg.trace_apis) std::fprintf(stderr, "[WA1] GetProcAddress(%s, %s) -> NULL\n", mod.c_str(), name.c_str());
            q.set_error(127); // ERROR_PROC_NOT_FOUND
            return 0u;
        }
    });
    k32("InitializeCriticalSectionAndSpinCount", 2, [](auto& q) {
        U32 cs = arg(q, 0);
        if (cs) {
            for (U32 i = 0; i < 24; i += 4) q.memory.store(cs + i, 0, 32);
            q.memory.store(cs + 4, 0xffffffffu, 32);
            q.state().critical_sections.insert(cs);
            q.state().critical_depth[cs] = 0;
        }
        return 1;
    });
    k32("TryEnterCriticalSection", 1, [](auto& q) {
        U32 cs = arg(q, 0);
        const U32 tid = q.state().current_thread_id;
        auto& depth = q.state().critical_depth[cs];
        auto& owner = q.state().critical_owner[cs];
        if (depth == 0) {
            owner = tid;
            depth = 1;
            return 1u;
        }
        if (owner == tid) {
            ++depth;
            return 1u;
        }
        return 0u;
    });
    k32("GetLocalTime", 1, [](auto& q) {
        U32 ptr = arg(q, 0);
        if (ptr) {
            const auto now = std::chrono::system_clock::now();
            const std::time_t t = std::chrono::system_clock::to_time_t(now);
            std::tm tm{};
            localtime_r(&t, &tm);
            const auto ms = static_cast<unsigned>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
            const std::array<unsigned, 8> fields{
                unsigned(tm.tm_year + 1900), unsigned(tm.tm_mon + 1), unsigned(tm.tm_wday),
                unsigned(tm.tm_mday), unsigned(tm.tm_hour), unsigned(tm.tm_min), unsigned(tm.tm_sec), ms
            };
            for (unsigned i = 0; i < 8; ++i) q.memory.store(ptr + i * 2, fields[i], 16);
        }
        return 0u;
    });
    k32("GetTimeZoneInformation", 1, [](auto& q) {
        U32 out = arg(q, 0);
        if (out) {
            for (U32 i = 0; i < 172; i += 4) q.memory.store(out + i, 0u, 32);
            const std::time_t t = std::time(nullptr);
            std::tm tm{};
            localtime_r(&t, &tm);
            // Win32 Bias is in minutes: UTC = local + Bias => Bias = -tm_gmtoff / 60
            const std::int32_t bias = static_cast<std::int32_t>(-tm.tm_gmtoff / 60);
            q.memory.store(out + 0, static_cast<U32>(bias), 32);
            const char* tz = tm.tm_zone ? tm.tm_zone : "LOC";
            for (unsigned i = 0; tz[i] && i < 31; ++i) {
                q.memory.store(out + 4 + i * 2, static_cast<U32>(static_cast<unsigned char>(tz[i])), 16);
                q.memory.store(out + 88 + i * 2, static_cast<U32>(static_cast<unsigned char>(tz[i])), 16);
            }
        }
        return 1u; // TIME_ZONE_ID_STANDARD
    });
    k32("FileTimeToLocalFileTime", 2, [](auto& q) {
        U32 in_ptr = arg(q, 0), out_ptr = arg(q, 1);
        if (!in_ptr || !out_ptr) return 0u;
        const std::uint64_t ticks = (std::uint64_t(q.memory.load(in_ptr + 4, 32)) << 32) | q.memory.load(in_ptr, 32);
        const std::time_t now_t = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now_t, &tm);
        const std::int64_t offset_ticks = static_cast<std::int64_t>(tm.tm_gmtoff) * 10000000ll;
        const std::uint64_t local_ticks = static_cast<std::uint64_t>(static_cast<std::int64_t>(ticks) + offset_ticks);
        q.memory.store(out_ptr + 0, U32(local_ticks & 0xffffffffu), 32);
        q.memory.store(out_ptr + 4, U32(local_ticks >> 32), 32);
        return 1u;
    });
    k32("SystemTimeToTzSpecificLocalTime", 3, [](auto& q) {
        U32 tz_ptr = arg(q, 0), utc_ptr = arg(q, 1), loc_ptr = arg(q, 2);
        if (!utc_ptr || !loc_ptr) return 0u;
        std::tm utc_tm{};
        utc_tm.tm_year = int(q.memory.load(utc_ptr + 0, 16)) - 1900;
        utc_tm.tm_mon  = int(q.memory.load(utc_ptr + 2, 16)) - 1;
        utc_tm.tm_mday = int(q.memory.load(utc_ptr + 6, 16));
        utc_tm.tm_hour = int(q.memory.load(utc_ptr + 8, 16));
        utc_tm.tm_min  = int(q.memory.load(utc_ptr + 10, 16));
        utc_tm.tm_sec  = int(q.memory.load(utc_ptr + 12, 16));
        const unsigned ms = q.memory.load(utc_ptr + 14, 16);
        std::time_t t = timegm(&utc_tm);
        std::tm loc_tm{};
        if (tz_ptr) {
            const std::int32_t bias_min = static_cast<std::int32_t>(q.memory.load(tz_ptr + 0, 32));
            t -= static_cast<std::time_t>(bias_min) * 60;
            gmtime_r(&t, &loc_tm);
        } else {
            localtime_r(&t, &loc_tm);
        }
        const std::array<unsigned, 8> fields{
            unsigned(loc_tm.tm_year + 1900), unsigned(loc_tm.tm_mon + 1), unsigned(loc_tm.tm_wday),
            unsigned(loc_tm.tm_mday), unsigned(loc_tm.tm_hour), unsigned(loc_tm.tm_min), unsigned(loc_tm.tm_sec), ms
        };
        for (unsigned i = 0; i < 8; ++i) q.memory.store(loc_ptr + i * 2, fields[i], 16);
        return 1u;
    });
    k32("GetSystemTimeAsFileTime", 1, [](auto& q) {
        U32 ptr = arg(q, 0);
        if (ptr) {
            // Unix epoch -> Windows FILETIME (100ns since 1601)
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            const std::uint64_t ft = static_cast<std::uint64_t>(ns / 100) + 116444736000000000ull;
            q.memory.store(ptr, U32(ft & 0xffffffffu), 32);
            q.memory.store(ptr + 4, U32(ft >> 32), 32);
        }
        return 0;
    });
    k32("QueryPerformanceFrequency", 1, [](auto& q) {
        U32 ptr = arg(q, 0);
        if (ptr) {
            const std::uint64_t freq = 10000000ull; // Standard Windows 10 MHz QPC (avoids 32-bit overflow on delta*1000)
            q.memory.store(ptr, U32(freq & 0xffffffffu), 32);
            q.memory.store(ptr + 4, U32(freq >> 32), 32);
        }
        return 1;
    });
    k32("QueryPerformanceCounter", 1, [](auto& q) {
        U32 ptr = arg(q, 0);
        if (ptr) {
            const std::uint64_t t = now_qpc() / 100ull;
            q.memory.store(ptr, U32(t & 0xffffffffu), 32);
            q.memory.store(ptr + 4, U32(t >> 32), 32);
        }
        return 1;
    });
    k32("Sleep", 1, [](auto& q) {
        const U32 ms = arg(q, 0);
        if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(std::min<U32>(ms, 50)));
        return 0;
    });
    k32("GetSystemInfo", 1, [](auto& q) {
        U32 ptr = arg(q, 0);
        if (ptr) {
            for (U32 i = 0; i < 36; i += 4) q.memory.store(ptr + i, 0, 32);
            q.memory.store(ptr + 4, 4096, 32);       // dwPageSize
            q.memory.store(ptr + 8, 0x00010000, 32); // lpMinimumApplicationAddress
            q.memory.store(ptr + 12, 0x7ffeffff, 32);// lpMaximumApplicationAddress
            q.memory.store(ptr + 16, 0xFFFF, 32);    // dwActiveProcessorMask
            q.memory.store(ptr + 20, 16, 32);        // dwNumberOfProcessors
            q.memory.store(ptr + 24, 586, 32);       // dwProcessorType
            q.memory.store(ptr + 28, 65536, 32);     // dwAllocationGranularity
        }
        return 0;
    });
    k32("GetStartupInfoW", 1, [](auto& q) {
        U32 ptr = arg(q, 0);
        if (ptr) {
            for (U32 i = 0; i < 68; i += 4) q.memory.store(ptr + i, 0, 32);
            q.memory.store(ptr, 68, 32);
        }
        return 0;
    });
    k32("GetModuleHandleW", 1, [](auto& q) {
        U32 name_ptr = arg(q, 0);
        if (!name_ptr) return q.image_base;
        std::string name = utf16_to_utf8(q.read_wstring(name_ptr, 260));
        return q.module(name, false);
    });
    k32("GetModuleHandleExW", 3, [](auto& q) {
        U32 flags = arg(q, 0);
        U32 name_ptr = arg(q, 1);
        U32 out_ptr = arg(q, 2);
        U32 mod = q.image_base;
        if (!(flags & 4u) && name_ptr) {
            std::string name = utf16_to_utf8(q.read_wstring(name_ptr, 260));
            mod = q.module(name, false);
        }
        if (out_ptr) q.memory.store(out_ptr, mod, 32);
        return mod ? 1u : 0u;
    });
    k32("GetModuleFileNameW", 3, [st](auto& q) {
        U32 buf = arg(q, 1), sz = arg(q, 2);
        std::string s = "C:\\WA1\\WHITE ALBUM Memories like Falling Snow.exe";
        write_guest_wstr(q, buf, s, sz);
        return U32(std::min<std::size_t>(s.size(), sz ? sz - 1 : 0));
    });
    k32("GetCurrentDirectoryW", 2, [](auto& q) {
        U32 sz = arg(q, 0), buf = arg(q, 1);
        std::string s = "C:\\WA1";
        if (buf && sz > s.size()) write_guest_wstr(q, buf, s, sz);
        return U32(s.size());
    });
    k32("OutputDebugStringW", 1, [](auto& q) {
        U32 p = arg(q, 0);
        if (p) std::fprintf(stderr, "[DBG] %s\n", utf16_to_utf8(q.read_wstring(p, 1024)).c_str());
        return 0;
    });
    k32("CreateEventA", 4, [st](auto& q) {
        U32 h = st->next_event++;
        st->events[h] = (arg(q, 2) != 0);
        return h;
    });
    k32("CreateEventW", 4, [st](auto& q) {
        U32 h = st->next_event++;
        st->events[h] = (arg(q, 2) != 0);
        return h;
    });
    k32("SetEvent", 1, [st](auto& q) { st->events[arg(q, 0)] = true; return 1; });
    k32("ResetEvent", 1, [st](auto& q) { st->events[arg(q, 0)] = false; return 1; });
    k32("WaitForSingleObjectEx", 3, [st](auto& q) {
        U32 h = arg(q, 0);
        if (st->events.contains(h)) return 0u; // WAIT_OBJECT_0
        return 0u;
    });
    k32("GetConsoleCP", 0, [](auto&) { return 65001u; });
    k32("GetConsoleMode", 2, [](auto&) { return 0u; });
    k32("WriteConsoleW", 5, [](auto& q) {
        U32 written = arg(q, 3);
        if (written) q.memory.store(written, arg(q, 2), 32);
        return 1u;
    });
    k32("ReadConsoleW", 5, [](auto&) { return 0u; });
    k32("SetEnvironmentVariableW", 2, [](auto&) { return 1u; });
    k32("LoadLibraryExA", 3, [st](auto& q) {
        std::string name = q.read_string(arg(q, 0), 260);
        if (st->cfg.trace_apis) std::fprintf(stderr, "[WA1] LoadLibraryExA(%s)\n", name.c_str());
        return q.module(name, true);
    });
    k32("LoadLibraryExW", 3, [st](auto& q) {
        std::string name = utf16_to_utf8(q.read_wstring(arg(q, 0), 260));
        if (st->cfg.trace_apis) std::fprintf(stderr, "[WA1] LoadLibraryExW(%s)\n", name.c_str());
        if (name.rfind("api-ms-win-", 0) == 0 || name.rfind("ext-ms-", 0) == 0) {
            q.set_error(126); // ERROR_MOD_NOT_FOUND -> CRT falls back to standard KERNEL32
            return 0u;
        }
        return q.module(name, true);
    });
    k32("FreeLibrary", 1, [](auto&) { return 1u; });
    k32("GetPriorityClass", 1, [](auto&) { return 0x20u; });
    k32("SetPriorityClass", 2, [](auto&) { return 1u; });
    k32("SetThreadPriority", 2, [](auto&) { return 1u; });
    k32("VirtualQuery", 3, [](auto& q) {
        U32 addr = arg(q, 0), buf = arg(q, 1), len = arg(q, 2);
        if (buf && len >= 28) {
            q.memory.store(buf + 0, addr & ~4095u, 32);
            q.memory.store(buf + 4, addr & ~4095u, 32);
            q.memory.store(buf + 8, 0x04, 32);
            q.memory.store(buf + 12, 4096, 32);
            q.memory.store(buf + 16, 0x1000, 32); // MEM_COMMIT
            q.memory.store(buf + 20, 0x04, 32);   // PAGE_READWRITE
            q.memory.store(buf + 24, 0x20000, 32);
            return 28u;
        }
        return 0u;
    });
    stub_log("KERNEL32.dll", "FindFirstFileExW", 6, 0xffffffffu);
    stub_log("KERNEL32.dll", "FindNextFileW", 2, 0);
    stub_log("KERNEL32.dll", "RtlUnwind", 4, 0);

    // --- USER32.dll ---
    u32("GetSystemMetrics", 1, [](auto& q) {
        const U32 idx = arg(q, 0);
        switch (idx) {
            case 0: return 1280u; // SM_CXSCREEN (lock native canvas width per PORTING_GUIDE)
            case 1: return 720u;  // SM_CYSCREEN
            case 4: return 24u;   // SM_CYCAPTION
            case 5: case 6: return 1u;
            case 7: case 8: return 3u;
            case 32: case 33: return 4u;
            default: return 0u;
        }
    });
    u32("LoadCursorA", 2, [](auto&) { return 0x30001u; });
    u32("LoadIconA", 2, [](auto&) { return 0x30002u; });
    u32("RegisterClassExA", 1, [st](auto& q) {
        U32 wc = arg(q, 0);
        if (wc) {
            st->wnd_proc = q.memory.load(wc + 8, 32); // WNDCLASSEXA.lpfnWndProc
            std::fprintf(stderr, "[WA1] RegisterClassExA(lpfnWndProc=0x%08x)\n", st->wnd_proc);
        }
        return 0xC001u;
    });
    u32("AdjustWindowRectEx", 4, [](auto&) { return 1u; });
    u32("ShowWindow", 2, [](auto&) { return 1u; });
    u32("UpdateWindow", 1, [](auto&) { return 1u; });
    u32("SetForegroundWindow", 1, [](auto&) { return 1u; });
    u32("GetDesktopWindow", 0, [](auto&) { return 0x10000u; });
    u32("GetClientRect", 2, [](auto& q) {
        U32 rc = arg(q, 1);
        if (rc) {
            q.memory.store(rc + 0, 0, 32); q.memory.store(rc + 4, 0, 32);
            q.memory.store(rc + 8, static_cast<U32>(host().logical_w), 32);
            q.memory.store(rc + 12, static_cast<U32>(host().logical_h), 32);
        }
        return 1u;
    });
    u32("GetWindowRect", 2, [](auto& q) {
        U32 rc = arg(q, 1);
        if (rc) {
            q.memory.store(rc + 0, 0, 32); q.memory.store(rc + 4, 0, 32);
            q.memory.store(rc + 8, static_cast<U32>(host().logical_w), 32);
            q.memory.store(rc + 12, static_cast<U32>(host().logical_h), 32);
        }
        return 1u;
    });
    u32("SetRect", 5, [](auto& q) {
        U32 rc = arg(q, 0);
        if (rc) {
            q.memory.store(rc + 0, arg(q, 1), 32); q.memory.store(rc + 4, arg(q, 2), 32);
            q.memory.store(rc + 8, arg(q, 3), 32); q.memory.store(rc + 12, arg(q, 4), 32);
        }
        return 1u;
    });
    u32("GetWindowLongA", 2, [](auto&) { return 0x10CF0000u; });
    u32("SetWindowLongA", 3, [](auto&) { return 0x10CF0000u; });
    u32("SetWindowPos", 7, [](auto& q) {
        const U32 cx = arg(q, 4), cy = arg(q, 5), flags = arg(q, 6);
        if (!(flags & 0x0001u /*SWP_NOSIZE*/) && cx >= 320 && cy >= 200 && cx <= 7680 && cy <= 4320) {
            auto& hs = host();
            std::fprintf(stderr, "[WA1] SetWindowPos(%ux%u flags=0x%x)\n", cx, cy, flags);
            hs.logical_w = int(cx);
            hs.logical_h = int(cy);
            if (!hs.headless && hs.window) {
                macos_resize_window(hs.window, int(cx), int(cy));
                host_update_viewport();
            }
        }
        return 1u;
    });
    u32("ShowCursor", 1, [](auto&) { return 1u; });
    u32("SetCursor", 1, [](auto& q) { return arg(q, 0); });
    auto destroy_main_window = [st](wr::Process& q, U32 hwnd) {
        std::fprintf(stderr, "[WA1] DestroyWindow(0x%08x)\n", hwnd);
        if (st->wnd_proc) {
            std::array<U32, 4> a_destroy{hwnd, 0x0002u /*WM_DESTROY*/, 0u, 0u};
            q.callback(st->wnd_proc, a_destroy, true);
            std::array<U32, 4> a_ncdestroy{hwnd, 0x0082u /*WM_NCDESTROY*/, 0u, 0u};
            q.callback(st->wnd_proc, a_ncdestroy, true);
        }
        if (!host().quit_requested) {
            host().quit_requested = true;
            host().msg_queue.push_back({0x0012u /*WM_QUIT*/, 0, 0});
        }
    };
    u32("DestroyWindow", 1, [destroy_main_window](auto& q) {
        destroy_main_window(q, arg(q, 0));
        return 1u;
    });
    u32("DefWindowProcA", 4, [destroy_main_window](auto& q) {
        const U32 hwnd = arg(q, 0), msg = arg(q, 1);
        if (msg == 0x0010u /*WM_CLOSE*/) {
            destroy_main_window(q, hwnd);
        }
        return 0u;
    });
    u32("GetCursorPos", 1, [](auto& q) {
        U32 pt = arg(q, 0);
        if (pt) {
            q.memory.store(pt, static_cast<U32>(host().mouse_x), 32);
            q.memory.store(pt + 4, static_cast<U32>(host().mouse_y), 32);
        }
        return 1u;
    });
    u32("ScreenToClient", 2, [](auto&) { return 1u; });
    u32("GetAsyncKeyState", 1, [](auto& q) {
        const U32 vk = arg(q, 0) & 0xFFu;
        return host().key_down[vk] ? 0x8001u : 0u;
    });
    u32("GetMessageA", 4, [st](auto& q) {
        U32 lpMsg = arg(q, 0);
        auto& hs = host();
        while (!q.exited()) {
            host_poll_sdl_events();
            if (!hs.msg_queue.empty()) {
                auto m = hs.msg_queue.front();
                hs.msg_queue.pop_front();
                // Pump cooperative worker threads on WM_CLOSE/WM_USER so self-reposting
                // shutdown polls (PostMessageA(WM_USER)) never starve worker thread teardown.
                if (m.msg == 0x0010u || m.msg >= 0x0400u) {
                    scheduler_pump(q, 4);
                }
                if (lpMsg) {
                    q.memory.store(lpMsg + 0, st->main_hwnd, 32);
                    q.memory.store(lpMsg + 4, m.msg, 32);
                    q.memory.store(lpMsg + 8, m.wparam, 32);
                    q.memory.store(lpMsg + 12, m.lparam, 32);
                    q.memory.store(lpMsg + 16, 0u, 32);
                    q.memory.store(lpMsg + 20, static_cast<U32>(hs.mouse_x), 32);
                    q.memory.store(lpMsg + 24, static_cast<U32>(hs.mouse_y), 32);
                }
                return (m.msg == 0x0012u /*WM_QUIT*/) ? 0u : 1u;
            }
            if (hs.quit_requested) {
                return 0u;
            }
            scheduler_pump(q, 8);
        }
        return 0u;
    });
    u32("TranslateMessage", 1, [](auto&) { return 1u; });
    u32("DispatchMessageA", 1, [st](auto& q) {
        U32 lpMsg = arg(q, 0);
        if (lpMsg && st->wnd_proc) {
            U32 hwnd = q.memory.load(lpMsg + 0, 32);
            U32 msg = q.memory.load(lpMsg + 4, 32);
            U32 wp = q.memory.load(lpMsg + 8, 32);
            U32 lp = q.memory.load(lpMsg + 12, 32);
            std::array<U32, 4> a{hwnd, msg, wp, lp};
            return q.callback(st->wnd_proc, a, true);
        }
        return 0u;
    });
    u32("PostMessageA", 4, [](auto& q) {
        const U32 msg = arg(q, 1);
        if (msg == 0x0012u /*WM_QUIT*/) host().quit_requested = true;
        host().msg_queue.push_back({msg, arg(q, 2), arg(q, 3)});
        return 1u;
    });
    u32("SendMessageA", 4, [st](auto& q) {
        const U32 msg = arg(q, 1);
        if (msg == 0x0012u /*WM_QUIT*/) {
            host().quit_requested = true;
            host().msg_queue.push_back({0x0012u, arg(q, 2), arg(q, 3)});
            return 0u;
        }
        // On Windows, SendMessage from a worker thread marshals to the window's owner thread (tid=1).
        // Running WndProc(WM_USER) directly on tid=4 deadlocks when shutdown stops/waits on tid=4.
        if (q.state().current_thread_id != 1u) {
            host().msg_queue.push_back({msg, arg(q, 2), arg(q, 3)});
            if (msg == 0x0400u /*WM_USER shutdown*/) {
                host().msg_queue.push_back({0x0010u /*WM_CLOSE*/, 0u, 0u});
            }
            q.state().yield_requested = true;
            return 0u;
        }
        if (st->wnd_proc) {
            std::array<U32, 4> a{arg(q, 0), msg, arg(q, 2), arg(q, 3)};
            return q.callback(st->wnd_proc, a, true);
        }
        return 0u;
    });
    u32("PostQuitMessage", 1, [](auto&) {
        host().quit_requested = true;
        host().msg_queue.push_back({0x0012u, 0, 0});
        return 0u;
    });
    u32("CreateWindowExW", 12, [st](auto& q) {
        std::string cls = arg(q, 1) > 0xffff ? utf16_to_utf8(q.read_wstring(arg(q, 1), 128)) : "#atom";
        std::string title = arg(q, 2) ? utf16_to_utf8(q.read_wstring(arg(q, 2), 256)) : "";
        std::fprintf(stderr, "[WA1] CreateWindowExW(class=%s, title=%s, w=%u, h=%u)\n",
                     cls.c_str(), title.c_str(), arg(q, 6), arg(q, 7));
        if (st->wnd_proc) {
            auto send = [&](U32 msg, U32 wp, U32 lp) {
                std::array<U32, 4> a{st->main_hwnd, msg, wp, lp};
                q.callback(st->wnd_proc, a, true);
            };
            send(0x0001, 0, 0);                        // WM_CREATE
            send(0x0005, 0, (720u << 16) | 1280u);     // WM_SIZE
            send(0x0006, 1, 0);                        // WM_ACTIVATE (WA_ACTIVE)
            send(0x001C, 1, 0);                        // WM_ACTIVATEAPP (TRUE)
            send(0x0007, 0, 0);                        // WM_SETFOCUS
        }
        return st->main_hwnd;
    });
    u32("SetWindowTextW", 2, [](auto& q) {
        if (arg(q, 1)) std::fprintf(stderr, "[WA1] SetWindowTextW(%s)\n", utf16_to_utf8(q.read_wstring(arg(q, 1), 256)).c_str());
        return 1u;
    });
    u32("MessageBoxA", 4, [](auto& q) {
        std::string txt = arg(q, 1) ? q.read_string(arg(q, 1), 512) : "";
        std::string cap = arg(q, 2) ? q.read_string(arg(q, 2), 256) : "";
        std::fprintf(stderr, "[WA1] MessageBoxA(caption=\"%s\", text=\"%s\")\n", cap.c_str(), txt.c_str());
        return 1u; // IDOK
    });
    u32("DialogBoxParamA", 5, [](auto&) {
        return 1u; // IDOK
    });
    stub_log("USER32.dll", "ClipCursor", 1, 1);
    u32("TrackMouseEvent", 1, [](auto&) { return 1u; });
    stub_log("USER32.dll", "SetMenuItemInfoA", 4, 1);
    stub_log("USER32.dll", "MessageBeep", 1, 1);
    stub_log("USER32.dll", "MonitorFromWindow", 2, 0x20001u);
    stub_log("USER32.dll", "MonitorFromPoint", 3, 0x20001u);
    stub_log("USER32.dll", "SetWinEventHook", 7, 0x20002u);
    stub_log("USER32.dll", "UnhookWinEvent", 1, 1);

    // --- SHELL32.dll (save directory -> --save-dir) ---
    sh32("SHGetSpecialFolderPathA", 4, [st](auto& q) {
        U32 buf = arg(q, 1);
        std::string s = "C:\\WA1\\Save";
        write_guest_cstr(q, buf, s, 260);
        return 1u;
    });
    sh32("SHGetSpecialFolderLocation", 3, [](auto& q) {
        U32 out = arg(q, 2);
        if (out) q.memory.store(out, 0x55550000u, 32);
        return 0u; // S_OK
    });
    sh32("SHGetPathFromIDListW", 2, [](auto& q) {
        U32 buf = arg(q, 1);
        write_guest_wstr(q, buf, "C:\\WA1\\Save", 260);
        return 1u;
    });

    // --- GDI32.dll ---
    process.replace_api("GDI32.dll", "GetStockObject", 1, [](auto&) { return 0x40001u; }, false);

    // --- ole32.dll / IMM32 / dbghelp ---
    stub_log("ole32.dll", "CoInitializeEx", 2, 0);
    stub_log("ole32.dll", "CoUninitialize", 0, 0);
    stub_log("ole32.dll", "CoTaskMemFree", 1, 0);
    process.replace_api("ole32.dll", "CoCreateInstance", 5, [st](wr::Process& q) -> U32 {
        U32 clsid = arg(q, 0), riid = arg(q, 3), ppv = arg(q, 4);
        auto fmt_guid = [&](U32 a) {
            if (!a) return std::string("null");
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                q.memory.load(a, 32), q.memory.load(a+4, 16), q.memory.load(a+6, 16),
                q.memory.load(a+8, 8), q.memory.load(a+9, 8), q.memory.load(a+10, 8),
                q.memory.load(a+11, 8), q.memory.load(a+12, 8), q.memory.load(a+13, 8),
                q.memory.load(a+14, 8), q.memory.load(a+15, 8));
            return std::string(buf);
        };
        std::fprintf(stderr, "[WA1] CoCreateInstance(clsid=%s, riid=%s)\n",
                     fmt_guid(clsid).c_str(), fmt_guid(riid).c_str());
        return 0x80004002u;
    }, false);
    stub_log("IMM32.dll", "ImmGetDefaultIMEWnd", 1, 0);
    stub_log("dbghelp.dll", "MiniDumpWriteDump", 7, 0);

    // --- WINMM.dll ---
    winmm("timeGetTime", 0, [st](auto&) { return U32(now_ms() - st->start_ms); });
    winmm("timeBeginPeriod", 1, [](auto&) { return 0u; });
    winmm("timeEndPeriod", 1, [](auto&) { return 0u; });
    // waveOut* registered by wa1_audio.cpp (SDL2 Audio)

    // --- steam_api.dll (cdecl!) ---
    stub_log("steam_api.dll", "SteamAPI_RestartAppIfNecessary", 1, 0, true);
    stub_log("steam_api.dll", "SteamAPI_Init", 0, 1, true);
    stub_log("steam_api.dll", "SteamAPI_Shutdown", 0, 0, true);
    process.replace_api("steam_api.dll", "SteamAPI_RunCallbacks", 0, [](auto&) { return 0u; }, true);
    stub_log("steam_api.dll", "SteamAPI_RegisterCallback", 2, 0, true);
    stub_log("steam_api.dll", "SteamAPI_UnregisterCallback", 1, 0, true);
    stub_log("steam_api.dll", "SteamAPI_GetHSteamUser", 0, 1, true);
    process.replace_api("steam_api.dll", "SteamInternal_ContextInit", 1, [st](wr::Process& q) -> U32 {
        U32 data = arg(q, 0);
        U32 pfn = q.memory.load(data + 0, 32);
        U32 counter = q.memory.load(data + 4, 32);
        U32 ctx = data + 8;
        if (counter != 1) {
            q.memory.store(data + 4, 1, 32);
            if (pfn) {
                std::array<U32, 1> cb_args{ctx};
                q.callback(pfn, cb_args, false); // cdecl callback
            }
        }
        return ctx;
    }, true);
    process.replace_api("steam_api.dll", "SteamInternal_FindOrCreateUserInterface", 2, [st](wr::Process& q) -> U32 {
        U32 ver_ptr = arg(q, 1);
        std::string ver = ver_ptr ? q.read_string(ver_ptr, 128) : "";
        std::fprintf(stderr, "[WA1] SteamInternal_FindOrCreateUserInterface(%s)\n", ver.c_str());
        U32 obj = q.virtual_alloc(0, 4096, 0x3000, 0x04);
        U32 vtbl = obj + 64;
        q.memory.store(obj, vtbl, 32);
        if (!st->steam_lang_str) st->steam_lang_str = alloc_guest_cstr(q, "tchinese");
        const bool is_stats = (ver.find("STEAMUSERSTATS") != std::string::npos);
        const bool is_apps = (ver.find("STEAMAPPS_INTERFACE") != std::string::npos);
        const bool is_utils = (ver.find("SteamUtils") != std::string::npos);
        const bool is_input = (ver.find("SteamInput") != std::string::npos);
        for (unsigned slot = 0; slot < 64; ++slot) {
            std::string mname = ver + "::v" + std::to_string(slot);
            U32 thunk = q.resolve("steam_mock.dll", mname, false);
            if (!thunk) {
                // C++ __thiscall (ecx = this, callee cleans stack args!)
                unsigned argc = 0;
                if (is_stats && slot == 6) argc = 2;       // GetAchievement(pchName, pbAchieved)
                else if (is_stats && slot == 7) argc = 1;  // SetAchievement(pchName)
                else if (is_stats && slot == 8) argc = 1;  // ClearAchievement(pchName)
                else if (is_input && slot == 2) argc = 1;  // SetInputActionManifestFilePath
                else if (is_input && slot == 4) argc = 1;  // GetConnectedControllers
                bool is_apps_lang = (is_apps && slot == 8);
                bool is_utils_appid = (is_utils && slot == 9);
                bool is_stats_get_ach = (is_stats && slot == 6);
                q.register_api("steam_mock.dll", mname, argc, [st, is_apps_lang, is_utils_appid, is_stats_get_ach](wr::Process& p) -> U32 {
                    if (is_apps_lang) return st->steam_lang_str;
                    if (is_utils_appid) return 2432110u;
                    if (is_stats_get_ach) {
                        U32 pb = arg(p, 1);
                        if (pb) p.memory.store(pb, 0u, 8);
                        return 1u;
                    }
                    return 0u;
                }, false); // __thiscall = callee cleans stack!
                thunk = q.resolve("steam_mock.dll", mname, false);
            }
            q.memory.store(vtbl + slot * 4, thunk, 32);
        }
        return obj;
    }, true);

    // --- DINPUT8 / XINPUT ---
    process.replace_api("DINPUT8.dll", "DirectInput8Create", 5, [st](wr::Process& q) -> U32 {
        U32 ppv = arg(q, 3);
        U32 obj = q.virtual_alloc(0, 4096, 0x3000, 0x04);
        U32 vtbl = obj + 64;
        q.memory.store(obj, vtbl, 32);
        auto reg = [&](unsigned slot, unsigned argc, U32 ret) {
            std::string name = "IDirectInput8::m" + std::to_string(slot);
            U32 th = q.resolve("dinput_mock.dll", name, false);
            if (!th) {
                q.register_api("dinput_mock.dll", name, argc, [name, ret](wr::Process&) -> U32 {
                    return ret;
                }, false);
                th = q.resolve("dinput_mock.dll", name, false);
            }
            q.memory.store(vtbl + slot * 4, th, 32);
        };
        reg(0, 3, 0u); // QueryInterface
        reg(1, 1, 2u); // AddRef
        reg(2, 1, 1u); // Release
        reg(3, 4, 0x80004005u); // CreateDevice -> fail gracefully (no gamepad)
        reg(4, 5, 0u); // EnumDevices -> S_OK (0 devices)
        reg(5, 2, 0u); // GetDeviceStatus
        reg(6, 3, 0u); // RunControlPanel
        reg(7, 3, 0u); // Initialize
        if (ppv) q.memory.store(ppv, obj, 32);
        std::fprintf(stderr, "[WA1] DirectInput8Create -> 0x%08x\n", obj);
        return 0u; // DI_OK
    }, false);
    stub_log("XINPUT1_3.dll", "#2", 2, 1167u); // ERROR_DEVICE_NOT_CONNECTED
    stub_log("XINPUT1_3.dll", "#3", 2, 1167u);
    stub_log("XINPUT1_3.dll", "#4", 3, 1167u);

    // --- D3D11 / DXGI ---
    stub_log("d3d11.dll", "D3D11CreateDevice", 10, 0x80004005u);
    stub_log("dxgi.dll", "CreateDXGIFactory", 2, 0x80004005u);

    // --- FFmpeg (cdecl!) ---
    stub_log("avcodec-58.dll", "avcodec_register_all", 0, 0, true);
    stub_log("avcodec-58.dll", "avcodec_open2", 3, 0xffffffffu, true);
    stub_log("avcodec-58.dll", "avcodec_decode_video2", 4, 0xffffffffu, true);
    stub_log("avcodec-58.dll", "avcodec_decode_audio4", 4, 0xffffffffu, true);
    stub_log("avcodec-58.dll", "av_packet_unref", 1, 0, true);
    stub_log("avcodec-58.dll", "avpicture_get_size", 3, 0, true);
    stub_log("avcodec-58.dll", "avpicture_fill", 5, 0, true);
    stub_log("avfilter-7.dll", "avfilter_register_all", 0, 0, true);
    stub_log("avformat-58.dll", "av_register_all", 0, 0, true);
    stub_log("avformat-58.dll", "avformat_alloc_context", 0, 0, true);
    stub_log("avformat-58.dll", "avformat_free_context", 1, 0, true);
    stub_log("avformat-58.dll", "avformat_open_input", 4, 0xffffffffu, true);
    stub_log("avformat-58.dll", "avformat_close_input", 1, 0, true);
    stub_log("avformat-58.dll", "avformat_find_stream_info", 2, 0xffffffffu, true);
    stub_log("avformat-58.dll", "av_find_best_stream", 6, 0xffffffffu, true);
    stub_log("avformat-58.dll", "av_read_frame", 2, 0xffffffffu, true);
    stub_log("avutil-56.dll", "av_log_set_level", 1, 0, true);
    stub_log("avutil-56.dll", "av_malloc", 1, 0, true);
    stub_log("avutil-56.dll", "av_freep", 1, 0, true);
    stub_log("avutil-56.dll", "av_frame_alloc", 0, 0, true);
    stub_log("avutil-56.dll", "av_frame_free", 1, 0, true);
    stub_log("avutil-56.dll", "av_frame_unref", 1, 0, true);
    stub_log("swscale-5.dll", "sws_getContext", 10, 0, true);
    stub_log("swscale-5.dll", "sws_scale", 7, 0, true);
    stub_log("swscale-5.dll", "sws_freeContext", 1, 0, true);
}

} // namespace wa1
