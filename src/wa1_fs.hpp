#pragma once
#include <winrecomp/process.hpp>
#include <filesystem>

namespace wa1 {

void install_filesystem(wr::Process& process,
                        const std::filesystem::path& game_root,
                        const std::filesystem::path& save_dir);

} // namespace wa1
