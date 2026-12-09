// The ffmpeg command line for one recording (#1261).  Pure: nothing is executed here.
#pragma once

#include <string>
#include <vector>

#include "record/record_presets.h"

namespace vj::rec {

// `encoder` is the concrete ffmpeg encoder the caller resolved (the preset's "auto-*" names are not valid here).
// `out` is the file, or for container "images" the folder, which the caller creates.
std::vector<std::string> buildFfmpegArgs(const Preset& p, const Format& f, const std::string& encoder, const std::string& out);

}  // namespace vj::rec
