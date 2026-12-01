#include "wa1_fs.hpp"
#include <winrecomp/win32_state.hpp>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>

namespace wa1 {
namespace {

using wr::U32;
namespace fs = std::filesystem;

inline U32 arg(wr::Process& p, unsigned i) { return p.argument(i); }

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

std::string to_lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

fs::path resolve_case_insensitive(const fs::path& root, const std::string& rel) {
    fs::path cur = root;
    std::string seg;
    auto push_seg = [&](const std::string& part) {
        if (part.empty() || part == ".") return;
        if (part == "..") { cur = cur.parent_path(); return; }
        fs::path direct = cur / part;
        std::error_code ec;
        if (fs::exists(direct, ec)) { cur = direct; return; }
        if (fs::is_directory(cur, ec)) {
            const std::string low = to_lower(part);
            for (const auto& entry : fs::directory_iterator(cur, ec)) {
                if (to_lower(entry.path().filename().string()) == low) {
                    cur = entry.path();
                    return;
                }
            }
        }
        cur = direct;
    };
    for (char c : rel) {
        if (c == '/' || c == '\\') { push_seg(seg); seg.clear(); }
        else seg.push_back(c);
    }
    push_seg(seg);
    return cur;
}

struct OpenFile {
    FILE* fp{nullptr};
    fs::path host_path;
    bool writable{false};
    ~OpenFile() { if (fp) std::fclose(fp); }
};

struct FsState {
    fs::path game_root;
    fs::path save_dir;
    U32 next_file_handle{0x80001000u};
    std::map<U32, std::shared_ptr<OpenFile>> files;
    mutable std::unordered_map<std::string, fs::path> game_path_cache;

    fs::path map_path(const std::string& raw) const {
        std::string s = raw;
        std::replace(s.begin(), s.end(), '\\', '/');
        if (s.rfind("//?/", 0) == 0) s = s.substr(4);
        std::string low = to_lower(s);
        // Strip C:/WA1/ prefix
        if (low.rfind("c:/wa1/save", 0) == 0) {
            std::string sub = s.size() > 11 ? s.substr(11) : "";
            while (!sub.empty() && sub.front() == '/') sub.erase(sub.begin());
            return resolve_case_insensitive(save_dir, sub);
        }
        if (low.rfind("c:/wa1/", 0) == 0) {
            s = s.substr(7);
        } else if (low.rfind("c:/winrecomp/", 0) == 0) {
            s = s.substr(13);
        } else if (low.rfind("./", 0) == 0) {
            s = s.substr(2);
        }
        if (low.find("aquaplus") != std::string::npos || low.find("system.dat") != std::string::npos) {
            // Route save files to save_dir
            auto pos = s.find_last_of('/');
            std::string fname = (pos == std::string::npos) ? s : s.substr(pos + 1);
            return save_dir / fname;
        }
        std::string key = to_lower(s);
        if (auto it = game_path_cache.find(key); it != game_path_cache.end()) {
            return it->second;
        }
        fs::path resolved = resolve_case_insensitive(game_root, s);
        game_path_cache.emplace(std::move(key), resolved);
        return resolved;
    }

    U32 open_file(wr::Process& q, const std::string& raw_path, U32 access, U32 creation) {
        fs::path hp = map_path(raw_path);
        const bool want_write = (access & 0x40000000u) != 0;
        std::error_code ec;
        const bool exists = fs::exists(hp, ec) && !fs::is_directory(hp, ec);

        if (creation == 3 && !exists) { // OPEN_EXISTING
            q.set_error(2); // ERROR_FILE_NOT_FOUND
            return 0xffffffffu;
        }
        const char* mode = "rb";
        if (want_write) {
            fs::create_directories(hp.parent_path(), ec);
            if (creation == 2) mode = "w+b"; // CREATE_ALWAYS
            else if (creation == 4) mode = exists ? "r+b" : "w+b"; // OPEN_ALWAYS
            else mode = exists ? "r+b" : "w+b";
        }
        FILE* fp = std::fopen(hp.c_str(), mode);
        if (!fp) {
            std::fprintf(stderr, "[WA1-FS] fopen FAILED: \"%s\" -> %s\n", raw_path.c_str(), hp.c_str());
            q.set_error(2);
            return 0xffffffffu;
        }
        auto f = std::make_shared<OpenFile>();
        f->fp = fp;
        f->host_path = hp;
        f->writable = want_write;
        U32 h = next_file_handle;
        next_file_handle += 16;
        files[h] = f;
        std::fprintf(stderr, "[WA1-FS] open OK (0x%08x): \"%s\" -> %s\n", h, raw_path.c_str(), hp.c_str());
        q.set_error(0);
        return h;
    }
};

} // namespace

void install_filesystem(wr::Process& process, const fs::path& game_root, const fs::path& save_dir) {
    auto st = std::make_shared<FsState>();
    st->game_root = game_root;
    st->save_dir = save_dir;
    std::error_code ec;
    fs::create_directories(save_dir, ec);

    auto k32 = [&](const char* name, unsigned argc, std::function<U32(wr::Process&)> fn) {
        process.replace_api("KERNEL32.dll", name, argc, std::move(fn), false);
    };

    k32("CreateFileA", 7, [st](wr::Process& q) {
        std::string raw = arg(q, 0) ? q.read_string(arg(q, 0), 512) : "";
        return st->open_file(q, raw, arg(q, 1), arg(q, 4));
    });
    k32("CreateFileW", 7, [st](wr::Process& q) {
        std::string raw = arg(q, 0) ? utf16_to_utf8(q.read_wstring(arg(q, 0), 512)) : "";
        return st->open_file(q, raw, arg(q, 1), arg(q, 4));
    });
    k32("GetFileAttributesA", 1, [st](wr::Process& q) {
        std::string raw = arg(q, 0) ? q.read_string(arg(q, 0), 512) : "";
        fs::path hp = st->map_path(raw);
        std::error_code ec;
        if (!fs::exists(hp, ec)) { q.set_error(2); return 0xffffffffu; }
        return fs::is_directory(hp, ec) ? 0x10u : 0x80u;
    });
    k32("CreateDirectoryA", 2, [st](wr::Process& q) {
        std::string raw = arg(q, 0) ? q.read_string(arg(q, 0), 512) : "";
        std::error_code ec;
        fs::create_directories(st->map_path(raw), ec);
        return 1u;
    });
    k32("CreateDirectoryW", 2, [st](wr::Process& q) {
        std::string raw = arg(q, 0) ? utf16_to_utf8(q.read_wstring(arg(q, 0), 512)) : "";
        std::error_code ec;
        fs::create_directories(st->map_path(raw), ec);
        return 1u;
    });
    k32("GetFileSize", 2, [st](wr::Process& q) {
        auto it = st->files.find(arg(q, 0));
        if (it == st->files.end()) { q.set_error(6); return 0xffffffffu; }
        FILE* fp = it->second->fp;
        const auto cur = std::ftell(fp);
        std::fseek(fp, 0, SEEK_END);
        const auto sz = static_cast<std::uint64_t>(std::ftell(fp));
        std::fseek(fp, cur, SEEK_SET);
        U32 hi_ptr = arg(q, 1);
        if (hi_ptr) q.memory.store(hi_ptr, U32(sz >> 32), 32);
        if (arg(q, 0) >= 0x80001010) {
            std::fprintf(stderr, "[WA1-FS] GetFileSize(0x%08x) -> %llu (tid=%u)\n",
                         arg(q, 0), (unsigned long long)sz, q.state().current_thread_id);
        }
        return U32(sz & 0xffffffffu);
    });
    k32("GetFileSizeEx", 2, [st](wr::Process& q) {
        auto it = st->files.find(arg(q, 0));
        if (it == st->files.end()) { q.set_error(6); return 0u; }
        FILE* fp = it->second->fp;
        const auto cur = std::ftell(fp);
        std::fseek(fp, 0, SEEK_END);
        const auto sz = static_cast<std::uint64_t>(std::ftell(fp));
        std::fseek(fp, cur, SEEK_SET);
        U32 out = arg(q, 1);
        if (out) {
            q.memory.store(out, U32(sz & 0xffffffffu), 32);
            q.memory.store(out + 4, U32(sz >> 32), 32);
        }
        if (arg(q, 0) >= 0x80001010) std::fprintf(stderr, "[WA1-FS] GetFileSizeEx(0x%08x) -> %llu\n", arg(q, 0), (unsigned long long)sz);
        return 1u;
    });
    k32("SetFilePointer", 4, [st](wr::Process& q) {
        auto it = st->files.find(arg(q, 0));
        if (it == st->files.end()) { q.set_error(6); return 0xffffffffu; }
        std::int64_t dist = static_cast<std::int32_t>(arg(q, 1));
        U32 hi_ptr = arg(q, 2);
        if (hi_ptr) {
            std::int64_t hi = static_cast<std::int32_t>(q.memory.load(hi_ptr, 32));
            dist = (hi << 32) | static_cast<std::uint32_t>(arg(q, 1));
        }
        const U32 method = arg(q, 3);
        int whence = (method == 1) ? SEEK_CUR : (method == 2) ? SEEK_END : SEEK_SET;
        ::fseeko(it->second->fp, dist, whence);
        const auto pos = static_cast<std::uint64_t>(::ftello(it->second->fp));
        if (hi_ptr) q.memory.store(hi_ptr, U32(pos >> 32), 32);
        return U32(pos & 0xffffffffu);
    });
    // Correct 5-dword ABI for SetFilePointerEx(HANDLE, LARGE_INTEGER(2 dwords), PLARGE_INTEGER, DWORD)
    process.replace_api("KERNEL32.dll", "SetFilePointerEx", 5, [st](wr::Process& q) -> U32 {
        auto it = st->files.find(arg(q, 0));
        if (it == st->files.end()) { q.set_error(6); return 0u; }
        const std::int64_t dist = static_cast<std::int64_t>((std::uint64_t(arg(q, 2)) << 32) | arg(q, 1));
        const U32 out = arg(q, 3);
        const U32 method = arg(q, 4);
        int whence = (method == 1) ? SEEK_CUR : (method == 2) ? SEEK_END : SEEK_SET;
        ::fseeko(it->second->fp, dist, whence);
        const auto pos = static_cast<std::uint64_t>(::ftello(it->second->fp));
        if (out) {
            q.memory.store(out, U32(pos & 0xffffffffu), 32);
            q.memory.store(out + 4, U32(pos >> 32), 32);
        }
        return 1u;
    }, false);
    k32("ReadFile", 5, [st](wr::Process& q) {
        auto it = st->files.find(arg(q, 0));
        if (it == st->files.end()) { q.set_error(6); return 0u; }
        U32 buf = arg(q, 1), to_read = arg(q, 2), read_ptr = arg(q, 3), ov = arg(q, 4);
        if (ov) {
            const std::uint64_t off_lo = q.memory.load(ov + 8, 32);
            const std::uint64_t off_hi = q.memory.load(ov + 12, 32);
            ::fseeko(it->second->fp, static_cast<off_t>((off_hi << 32) | off_lo), SEEK_SET);
        }
        static thread_local std::vector<std::uint8_t> tmp;
        tmp.resize(to_read);
        const std::size_t n = to_read ? std::fread(tmp.data(), 1, to_read, it->second->fp) : 0;
        if (ov || (n != to_read && it->second->host_path.filename() == "BG.pck")) {
            std::fprintf(stderr, "[WA1-FS] ReadFile(%s, req=%u, got=%zu, ov=0x%08x)\n",
                         it->second->host_path.filename().c_str(), to_read, n, ov);
        }
        if (n > 0) q.memory.copy_in(buf, std::span(tmp.data(), n));
        if (read_ptr) q.memory.store(read_ptr, U32(n), 32);
        return 1u;
    });
    k32("WriteFile", 5, [st](wr::Process& q) {
        U32 h = arg(q, 0), buf = arg(q, 1), to_write = arg(q, 2), written_ptr = arg(q, 3);
        auto it = st->files.find(h);
        if (it == st->files.end()) {
            // stdout/stderr
            if (written_ptr) q.memory.store(written_ptr, to_write, 32);
            return 1u;
        }
        std::vector<std::uint8_t> tmp(to_write);
        if (to_write > 0) q.memory.copy_out(buf, tmp);
        const std::size_t n = std::fwrite(tmp.data(), 1, to_write, it->second->fp);
        if (written_ptr) q.memory.store(written_ptr, U32(n), 32);
        return 1u;
    });
    k32("FlushFileBuffers", 1, [st](wr::Process& q) {
        if (auto it = st->files.find(arg(q, 0)); it != st->files.end()) std::fflush(it->second->fp);
        return 1u;
    });
    k32("GetFileType", 1, [st](wr::Process& q) {
        if (st->files.contains(arg(q, 0))) return 1u; // FILE_TYPE_DISK
        return 2u; // FILE_TYPE_CHAR
    });
    k32("GetFileInformationByHandle", 2, [st](wr::Process& q) {
        auto it = st->files.find(arg(q, 0));
        U32 out = arg(q, 1);
        if (it == st->files.end() || !out) { q.set_error(6); return 0u; }
        struct stat sb{};
        if (::fstat(::fileno(it->second->fp), &sb) != 0) { q.set_error(6); return 0u; }
        auto to_ft = [](const struct timespec& ts) -> std::uint64_t {
            return (static_cast<std::uint64_t>(ts.tv_sec) + 11644473600ull) * 10000000ull +
                   static_cast<std::uint64_t>(ts.tv_nsec / 100);
        };
        const std::uint64_t cft = to_ft(sb.st_birthtimespec);
        const std::uint64_t aft = to_ft(sb.st_atimespec);
        const std::uint64_t mft = to_ft(sb.st_mtimespec);
        const std::uint64_t fsz = static_cast<std::uint64_t>(sb.st_size);
        // BY_HANDLE_FILE_INFORMATION (52 bytes)
        q.memory.store(out + 0,  0x80u /*FILE_ATTRIBUTE_NORMAL*/, 32);
        q.memory.store(out + 4,  U32(cft & 0xffffffffu), 32);
        q.memory.store(out + 8,  U32(cft >> 32), 32);
        q.memory.store(out + 12, U32(aft & 0xffffffffu), 32);
        q.memory.store(out + 16, U32(aft >> 32), 32);
        q.memory.store(out + 20, U32(mft & 0xffffffffu), 32);
        q.memory.store(out + 24, U32(mft >> 32), 32);
        q.memory.store(out + 28, 1u /*dwVolumeSerialNumber*/, 32);
        q.memory.store(out + 32, U32(fsz >> 32), 32);
        q.memory.store(out + 36, U32(fsz & 0xffffffffu), 32);
        q.memory.store(out + 40, 1u /*nNumberOfLinks*/, 32);
        q.memory.store(out + 44, U32(sb.st_ino >> 32), 32);
        q.memory.store(out + 48, U32(sb.st_ino & 0xffffffffu), 32);
        return 1u;
    });
    k32("CloseHandle", 1, [st](wr::Process& q) {
        st->files.erase(arg(q, 0));
        return 1u;
    });
}

} // namespace wa1
