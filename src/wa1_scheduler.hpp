#pragma once
#include <winrecomp/process.hpp>

namespace wa1 {

void install_scheduler(wr::Process& process, wr::U32 peb_addr, wr::U32 tls_template_addr, wr::U32 tls_template_size);
void scheduler_set_env(wr::U32 peb_addr, wr::U32 tls_template_addr, wr::U32 tls_template_size);
void scheduler_pump(wr::Process& process, unsigned rounds = 1);
void scheduler_dump(wr::Process& process);
std::uint64_t scheduler_take_sleep_ns();

} // namespace wa1
