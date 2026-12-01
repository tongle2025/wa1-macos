#include "wa1_scheduler.hpp"
#include "wa1_audio.hpp"
#include "wa1_host.hpp"
#include <winrecomp/win32_state.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <thread>
#include <vector>

namespace wa1 {
namespace {

using wr::U32;
constexpr U32 kThreadReturn = 0xffffffc0u;
constexpr U32 kTimeout = 258u;
constexpr U32 kInfinite = 0xffffffffu;

inline U32 arg(wr::Process& p, unsigned i) { return p.argument(i); }

std::uint64_t now_ns() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

std::uint64_t make_deadline(U32 ms) {
    if (ms == kInfinite) return std::numeric_limits<std::uint64_t>::max();
    return now_ns() + static_cast<std::uint64_t>(ms) * 1'000'000ull;
}

struct EventObj {
    bool manual{false};
    bool signaled{false};
    bool is_timer{false};
    std::uint64_t timer_due{0};
    std::uint64_t timer_period_ns{0};
};

struct GuestThread {
    wr::Cpu cpu{};
    U32 id{0};
    U32 handle{0};
    U32 stack_base{0};
    U32 stack_size{0};
    U32 teb{0};
    U32 last_error{0};
    U32 exit_code{259};
    unsigned suspended{0};
    bool done{false};

    // Non-reentrant blocking wait state (replays API call on resume)
    bool replay_pending{false};
    U32 replay_pc{0};
    U32 replay_sp{0};
    bool waiting_event{false};
    U32 wait_handle{0};
    std::uint64_t wait_deadline{0};
    bool wait_timed_out{false};
    U32 waiting_cs{0};

    std::uint64_t wake_ns{0};
    std::uint64_t run_count{0};
    std::uint64_t inst_count{0};
    std::uint64_t api_count{0};
    std::map<U32, U32> tls;
};

struct Scheduler {
    wr::Process& p;
    U32 peb_addr{0};
    U32 tls_template_addr{0};
    U32 tls_template_size{0};

    U32 next_tid{2};
    U32 next_handle{0x90001000u};
    U32 next_stack{0x68000000u};
    U32 next_teb{0x7ffe0000u};

    std::map<U32, std::shared_ptr<EventObj>> events;
    std::map<U32, std::shared_ptr<GuestThread>> threads;
    std::vector<std::shared_ptr<GuestThread>> ready_buf;
    std::shared_ptr<GuestThread> active;
    bool in_poll{false};
    std::uint64_t sleep_ns_accum{0};

    Scheduler(wr::Process& proc, U32 peb, U32 tls_addr, U32 tls_sz)
        : p(proc), peb_addr(peb), tls_template_addr(tls_addr), tls_template_size(tls_sz) {}

    bool is_event_ready(U32 h, std::uint64_t now, bool consume) {
        if (auto it = threads.find(h); it != threads.end()) {
            return it->second->done;
        }
        auto it = events.find(h);
        if (it == events.end()) return true;
        auto& ev = *it->second;
        if (ev.is_timer && ev.timer_due && now >= ev.timer_due) {
            ev.signaled = true;
            if (ev.timer_period_ns) ev.timer_due = now + ev.timer_period_ns;
            else ev.timer_due = 0;
        }
        if (!ev.signaled) return false;
        if (consume && !ev.manual) ev.signaled = false;
        return true;
    }

    bool runnable(GuestThread& t, std::uint64_t now) {
        if (t.done || t.suspended) return false;
        if (t.wake_ns && now < t.wake_ns) return false;
        t.wake_ns = 0;
        if (t.waiting_cs) {
            auto& depth = p.state().critical_depth[t.waiting_cs];
            auto& owner = p.state().critical_owner[t.waiting_cs];
            if (depth == 0 || owner == t.id) {
                t.waiting_cs = 0;
                return true;
            }
            return false;
        }
        if (t.waiting_event) {
            if (is_event_ready(t.wait_handle, now, false)) {
                t.waiting_event = false;
                t.wait_timed_out = false;
                return true;
            }
            if (now >= t.wait_deadline) {
                t.waiting_event = false;
                t.wait_timed_out = true;
                return true;
            }
            return false;
        }
        return true;
    }

    U32 create_thread(U32 entry, U32 param, U32 flags, U32 tid_ptr) {
        auto t = std::make_shared<GuestThread>();
        t->id = next_tid++;
        t->handle = next_handle;
        next_handle += 16;
        t->stack_size = 0x40000; // 256 KB
        t->stack_base = next_stack;
        next_stack += 0x100000;
        p.memory.map(t->stack_base, t->stack_size, wr::Memory::Read | wr::Memory::Write);
        p.memory.protect(t->stack_base, 4096, 0);

        t->teb = next_teb;
        next_teb += 0x2000;
        p.memory.map(t->teb, 4096, wr::Memory::Read | wr::Memory::Write);
        p.memory.store(t->teb + 0x00, 0xffffffffu, 32);
        p.memory.store(t->teb + 0x04, t->stack_base + t->stack_size, 32);
        p.memory.store(t->teb + 0x08, t->stack_base + 4096, 32);
        p.memory.store(t->teb + 0x18, t->teb, 32);
        p.memory.store(t->teb + 0x20, 1u, 32);
        p.memory.store(t->teb + 0x24, t->id, 32);
        if (peb_addr) p.memory.store(t->teb + 0x30, peb_addr, 32);

        const U32 tls_page = t->teb + 0x1000;
        p.memory.map(tls_page, 4096, wr::Memory::Read | wr::Memory::Write);
        const U32 tls_data = tls_page + 64;
        p.memory.store(tls_page, tls_data, 32);
        for (U32 i = 0; i < tls_template_size && i < 4000; ++i) {
            p.memory.store(tls_data + i, p.memory.load(tls_template_addr + i, 8), 8);
        }
        p.memory.store(t->teb + 0x2c, tls_page, 32);

        t->cpu = wr::Cpu{};
        t->cpu.fs_base = t->teb;
        t->cpu.fs_valid = true;
        t->cpu.eip = entry;
        t->cpu.r[wr::ESP] = t->stack_base + t->stack_size - 16;
        wr::push(t->cpu, p.memory, param);
        wr::push(t->cpu, p.memory, kThreadReturn);

        t->suspended = (flags & 0x4u) ? 1u : 0u;
        if (tid_ptr) p.memory.store(tid_ptr, t->id, 32);
        threads[t->handle] = t;

        std::fprintf(stderr, "[WA1-SCHED] CreateThread tid=%u handle=0x%08x entry=0x%08x param=0x%08x susp=%u\n",
                     t->id, t->handle, entry, param, t->suspended);
        return t->handle;
    }

    void poll_once() {
        if (in_poll || threads.empty() || p.exited()) return;
        const auto now = now_ns();
        ready_buf.clear();
        for (auto& [h, t] : threads) {
            if (runnable(*t, now)) ready_buf.push_back(t);
        }
        if (ready_buf.empty()) {
            // Sleep until the earliest wake/timer deadline (capped at 4ms to halve idle wakeups & power)
            std::uint64_t next_due = now + 4'000'000ull;
            for (auto& [eh, ev] : events) {
                if (ev->is_timer && ev->timer_due && ev->timer_due < next_due) next_due = ev->timer_due;
            }
            for (auto& [h, t] : threads) {
                if (!t->done && !t->suspended) {
                    if (t->wake_ns && t->wake_ns < next_due) next_due = t->wake_ns;
                    if (t->waiting_event && t->wait_deadline && t->wait_deadline < next_due) next_due = t->wait_deadline;
                }
            }
            if (next_due > now) {
                const auto s0 = now_ns();
                std::this_thread::sleep_for(std::chrono::nanoseconds(next_due - now));
                sleep_ns_accum += (now_ns() - s0);
            }
            audio_pump(p);
            const auto now2 = now_ns();
            for (auto& [h, t] : threads) {
                if (runnable(*t, now2)) ready_buf.push_back(t);
            }
            if (ready_buf.empty()) return;
        }

        in_poll = true;
        const auto saved_cpu = p.cpu;
        const auto saved_err = p.last_error;
        const auto saved_tid = p.state().current_thread_id;
        auto saved_tls = std::move(p.state().tls);
        const auto saved_yield = p.state().yield_requested;

        auto restore = [&] {
            p.cpu = saved_cpu;
            p.state().tls = std::move(saved_tls);
            p.state().current_thread_id = saved_tid;
            p.set_error(saved_err);
            p.state().yield_requested = saved_yield;
            active.reset();
            in_poll = false;
        };

        try {
            for (auto& t : ready_buf) {
                if (p.exited()) break;
                active = t;
                p.cpu = t->cpu;
                p.state().tls = std::move(t->tls);
                p.state().current_thread_id = t->id;
                p.set_error(t->last_error);
                p.state().yield_requested = false;
                ++t->run_count;

                const auto i0 = p.executed_instructions;
                const auto a0 = p.api_calls;
                p.state().execute_slice(kThreadReturn, 262144);
                t->inst_count += (p.executed_instructions - i0);
                t->api_count += (p.api_calls - a0);

                if (t->replay_pending) {
                    // Rewind CPU back to the blocked API thunk entry so it re-executes cleanly when woken!
                    p.cpu.eip = t->replay_pc;
                    p.cpu.r[wr::ESP] = t->replay_sp;
                    t->replay_pending = false;
                } else if (p.cpu.eip == kThreadReturn) {
                    t->exit_code = p.cpu.r[wr::EAX];
                    t->done = true;
                    std::fprintf(stderr, "[WA1-SCHED] Thread tid=%u exited rc=%u\n", t->id, t->exit_code);
                }
                t->cpu = p.cpu;
                t->last_error = p.last_error;
                t->tls = std::move(p.state().tls);
            }
            restore();
            audio_pump(p);
        } catch (...) {
            restore();
            throw;
        }
    }
};

std::weak_ptr<Scheduler> g_sched;

} // namespace

void install_scheduler(wr::Process& process, U32 peb_addr, U32 tls_template_addr, U32 tls_template_size) {
    auto sched = std::make_shared<Scheduler>(process, peb_addr, tls_template_addr, tls_template_size);
    g_sched = sched;

    auto k32 = [&](const char* name, unsigned argc, std::function<U32(wr::Process&)> fn) {
        process.replace_api("KERNEL32.dll", name, argc, std::move(fn), false);
    };

    k32("CreateThread", 6, [sched](wr::Process& q) {
        return sched->create_thread(arg(q, 2), arg(q, 3), arg(q, 4), arg(q, 5));
    });
    k32("ResumeThread", 1, [sched](wr::Process& q) {
        U32 h = arg(q, 0);
        if (auto it = sched->threads.find(h); it != sched->threads.end()) {
            U32 prev = it->second->suspended;
            if (it->second->suspended > 0) --it->second->suspended;
            return prev;
        }
        return 0u;
    });
    k32("SuspendThread", 1, [sched](wr::Process& q) {
        U32 h = arg(q, 0);
        if (auto it = sched->threads.find(h); it != sched->threads.end()) {
            U32 prev = it->second->suspended;
            ++it->second->suspended;
            if (sched->active && sched->active == it->second) {
                q.state().yield_requested = true;
            }
            return prev;
        }
        return 0u;
    });
    k32("ExitThread", 1, [sched](wr::Process& q) {
        if (sched->active) {
            sched->active->exit_code = arg(q, 0);
            sched->active->done = true;
            q.state().yield_requested = true;
        }
        return 0u;
    });
    k32("FreeLibraryAndExitThread", 2, [sched](wr::Process& q) {
        if (sched->active) {
            sched->active->exit_code = arg(q, 1);
            sched->active->done = true;
            q.state().yield_requested = true;
        }
        return 0u;
    });
    k32("TerminateThread", 2, [sched](wr::Process& q) {
        if (auto it = sched->threads.find(arg(q, 0)); it != sched->threads.end()) {
            it->second->done = true;
            it->second->exit_code = arg(q, 1);
        }
        return 1u;
    });
    k32("Sleep", 1, [sched](wr::Process& q) {
        const U32 ms = arg(q, 0);
        if (sched->active) {
            if (ms > 0) {
                const U32 clamped = std::clamp<U32>(ms, 2u, 16u);
                sched->active->wake_ns = now_ns() + static_cast<std::uint64_t>(clamped) * 1'000'000ull;
            } else {
                sched->active->wake_ns = 0;
            }
            q.state().yield_requested = true;
            return 0u;
        }
        sched->poll_once();
        return 0u;
    });
    k32("CreateEventA", 4, [sched](wr::Process& q) {
        U32 h = sched->next_handle;
        sched->next_handle += 16;
        sched->events[h] = std::make_shared<EventObj>(EventObj{arg(q, 1) != 0, arg(q, 2) != 0, false, 0, 0});
        std::fprintf(stderr, "[WA1-SCHED] CreateEventA -> 0x%08x (manual=%u init=%u)\n", h, arg(q, 1), arg(q, 2));
        return h;
    });
    k32("CreateEventW", 4, [sched](wr::Process& q) {
        U32 h = sched->next_handle;
        sched->next_handle += 16;
        sched->events[h] = std::make_shared<EventObj>(EventObj{arg(q, 1) != 0, arg(q, 2) != 0, false, 0, 0});
        std::fprintf(stderr, "[WA1-SCHED] CreateEventW -> 0x%08x (manual=%u init=%u)\n", h, arg(q, 1), arg(q, 2));
        return h;
    });
    k32("SetThreadPriority", 2, [sched](wr::Process& q) {
        return 1u;
    });
    k32("SetEvent", 1, [sched](wr::Process& q) {
        U32 h = arg(q, 0);
        if (auto it = sched->events.find(h); it != sched->events.end()) it->second->signaled = true;
        return 1u;
    });
    k32("ResetEvent", 1, [sched](wr::Process& q) {
        if (auto it = sched->events.find(arg(q, 0)); it != sched->events.end()) it->second->signaled = false;
        return 1u;
    });
    k32("CreateWaitableTimerA", 3, [sched](wr::Process& q) {
        U32 h = sched->next_handle;
        sched->next_handle += 16;
        sched->events[h] = std::make_shared<EventObj>(EventObj{arg(q, 1) != 0, false, true, 0, 0});
        return h;
    });
    k32("SetWaitableTimer", 6, [sched](wr::Process& q) {
        U32 h = arg(q, 0);
        U32 due_ptr = arg(q, 1);
        U32 period_ms = arg(q, 2);
        if (auto it = sched->events.find(h); it != sched->events.end()) {
            std::int64_t due_100ns = 0;
            if (due_ptr) {
                U32 lo = q.memory.load(due_ptr, 32);
                U32 hi = q.memory.load(due_ptr + 4, 32);
                due_100ns = static_cast<std::int64_t>((std::uint64_t(hi) << 32) | lo);
            }
            std::uint64_t delay_ns = (due_100ns < 0) ? static_cast<std::uint64_t>(-due_100ns) * 100ull : 4'000'000ull;
            delay_ns = std::clamp<std::uint64_t>(delay_ns, 4'000'000ull, 16'000'000ull);
            it->second->signaled = false;
            it->second->timer_due = now_ns() + delay_ns;
            it->second->timer_period_ns = static_cast<std::uint64_t>(period_ms) * 1'000'000ull;
        }
        return 1u;
    });
    auto do_wait = [sched](wr::Process& q, U32 h, U32 ms) -> U32 {
        if (sched->active && sched->active->wait_timed_out) {
            sched->active->wait_timed_out = false;
            return kTimeout;
        }
        if (sched->is_event_ready(h, now_ns(), true)) return 0u; // WAIT_OBJECT_0
        if (ms == 0) return kTimeout;
        if (sched->active) {
            sched->active->waiting_event = true;
            sched->active->wait_handle = h;
            sched->active->wait_deadline = make_deadline(ms);
            sched->active->replay_pending = true;
            sched->active->replay_pc = q.cpu.eip;
            sched->active->replay_sp = q.cpu.r[wr::ESP];
            q.state().yield_requested = true;
            return 0u;
        }
        const auto dl = make_deadline(std::min<U32>(ms, 200));
        while (!q.exited() && now_ns() < dl) {
            sched->poll_once();
            if (sched->is_event_ready(h, now_ns(), true)) return 0u;
        }
        return kTimeout;
    };
    k32("WaitForSingleObject", 2, [do_wait](wr::Process& q) { return do_wait(q, arg(q, 0), arg(q, 1)); });
    k32("WaitForSingleObjectEx", 3, [do_wait](wr::Process& q) { return do_wait(q, arg(q, 0), arg(q, 1)); });

    k32("EnterCriticalSection", 1, [sched](wr::Process& q) {
        const U32 cs = arg(q, 0);
        const U32 me = q.state().current_thread_id;
        auto& depth = q.state().critical_depth[cs];
        auto& owner = q.state().critical_owner[cs];
        if (depth == 0 || owner == me) {
            owner = me;
            ++depth;
            return 0u;
        }
        if (sched->active) {
            sched->active->waiting_cs = cs;
            sched->active->replay_pending = true;
            sched->active->replay_pc = q.cpu.eip;
            sched->active->replay_sp = q.cpu.r[wr::ESP];
            q.state().yield_requested = true;
            return 0u;
        }
        while (!q.exited() && depth != 0 && owner != me) sched->poll_once();
        owner = me;
        ++depth;
        return 0u;
    });
    k32("LeaveCriticalSection", 1, [](wr::Process& q) {
        const U32 cs = arg(q, 0);
        auto& d = q.state().critical_depth[cs];
        if (d > 0) --d;
        if (d == 0) q.state().critical_owner[cs] = 0;
        return 0u;
    });
    process.certify_leaf_api("KERNEL32.dll", "LeaveCriticalSection");
    process.certify_leaf_api("KERNEL32.dll", "GetCurrentThreadId");
    process.certify_leaf_api("KERNEL32.dll", "QueryPerformanceCounter");
    process.certify_leaf_api("KERNEL32.dll", "QueryPerformanceFrequency");
    process.certify_leaf_api("KERNEL32.dll", "GetLastError");
    process.certify_leaf_api("KERNEL32.dll", "SetLastError");
    process.certify_leaf_api("KERNEL32.dll", "SetEvent");
    process.certify_leaf_api("KERNEL32.dll", "ResetEvent");
    process.certify_leaf_api("KERNEL32.dll", "SetThreadPriority");
    process.certify_leaf_api("KERNEL32.dll", "GetTickCount");
    process.certify_leaf_api("USER32.dll", "GetAsyncKeyState");
    process.certify_leaf_api("WINMM.dll", "timeGetTime");
    k32("Sleep", 1, [sched](wr::Process& q) {
        const U32 ms = arg(q, 0);
        if (sched->active) {
            // Clamp 1ms CThread ticker to 2ms to balance snappy async .tex loads with low CPU overhead
            U32 eff_ms = (ms == 1) ? 2u : std::min<U32>(ms, 50u);
            if (eff_ms > 0) sched->active->wake_ns = now_ns() + std::uint64_t(eff_ms) * 1'000'000ull;
            q.state().yield_requested = true;
            return 0u;
        }
        if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(std::min<U32>(ms, 10)));
        return 0u;
    });
    k32("RaiseException", 4, [sched](wr::Process& q) {
        const U32 code = arg(q, 0);
        if (code == 0xE06D7363u && sched->active) {
            // STING CThread::Exit() throws a C++ exception (bool) caught by the thread wrapper to exit cleanly.
            std::fprintf(stderr, "[WA1-SCHED] Worker tid=%u exiting cleanly via C++ exception (0x%08x)\n",
                         sched->active->id, code);
            sched->active->done = true;
            sched->active->exit_code = 0;
            q.state().yield_requested = true;
            return 0u;
        }
        std::fprintf(stderr, "[WA1-SCHED] RaiseException(code=0x%08x, tid=%u)\n",
                     code, sched->active ? sched->active->id : 1u);
        return 0u;
    });

    process.state().poll.push_back([sched] { sched->poll_once(); });
}

void scheduler_set_env(U32 peb_addr, U32 tls_template_addr, U32 tls_template_size) {
    if (auto s = g_sched.lock()) {
        s->peb_addr = peb_addr;
        s->tls_template_addr = tls_template_addr;
        s->tls_template_size = tls_template_size;
    }
}

void scheduler_pump(wr::Process& process, unsigned rounds) {
    if (auto s = g_sched.lock()) {
        for (unsigned i = 0; i < rounds && !process.exited(); ++i) {
            s->poll_once();
        }
    }
}

void scheduler_dump(wr::Process& process) {
    if (auto s = g_sched.lock()) {
        std::fprintf(stderr, "[WA1-SCHED] Thread dump (%zu threads):\n", s->threads.size());
        for (auto& [h, t] : s->threads) {
            auto eit = s->events.find(t->wait_handle);
            const int is_t = (eit != s->events.end()) ? int(eit->second->is_timer) : -1;
            const int sig = (eit != s->events.end()) ? int(eit->second->signaled) : -1;
            std::fprintf(stderr, "  tid=%u runs=%llu insts=%llu apis=%llu eip=0x%08x wait_ev=%d(0x%08x sig=%d) stack:",
                         t->id, static_cast<unsigned long long>(t->run_count),
                         static_cast<unsigned long long>(t->inst_count),
                         static_cast<unsigned long long>(t->api_count),
                         t->cpu.eip, int(t->waiting_event), t->wait_handle, sig);
            if (t->cpu.r[wr::ESP] >= t->stack_base && t->cpu.r[wr::ESP] < t->stack_base + t->stack_size) {
                int printed = 0;
                for (U32 off = 0; off <= 512 && t->cpu.r[wr::ESP] + off + 4 <= t->stack_base + t->stack_size && printed < 6; off += 4) {
                    U32 v = process.memory.load(t->cpu.r[wr::ESP] + off, 32);
                    if (v >= 0x401000 && v < 0x5139e4) {
                        std::fprintf(stderr, " 0x%08x", v);
                        ++printed;
                    }
                }
            }
            std::fprintf(stderr, "\n");
        }
        std::fprintf(stderr, "[WA1-SCHED] Last 10 API calls:\n");
        unsigned start = process.recent_transfers.size() > 10 ? process.recent_transfers.size() - 10 : 0;
        for (unsigned i = start; i < process.recent_transfers.size(); ++i) {
            const auto& tr = process.recent_transfers[i];
            std::fprintf(stderr, "  ret=0x%08x api=%.*s\n", tr.return_address, int(tr.api.size()), tr.api.data());
        }
    }
}

std::uint64_t scheduler_take_sleep_ns() {
    if (auto s = g_sched.lock()) {
        std::uint64_t v = s->sleep_ns_accum;
        s->sleep_ns_accum = 0;
        return v;
    }
    return 0;
}

} // namespace wa1
