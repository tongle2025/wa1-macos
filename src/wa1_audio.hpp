#pragma once
#include <winrecomp/process.hpp>

namespace wa1 {

void install_audio_wasapi(wr::Process& process);
void audio_pump(wr::Process& process);

} // namespace wa1
