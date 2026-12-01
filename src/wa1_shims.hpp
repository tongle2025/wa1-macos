#pragma once
#include <winrecomp/process.hpp>
#include <filesystem>

namespace wa1 {

struct HostConfig {
    std::filesystem::path game_root;
    std::filesystem::path save_dir;
    bool trace_apis{true};
};

void install_wa1_shims(wr::Process& process, const HostConfig& config);

} // namespace wa1
