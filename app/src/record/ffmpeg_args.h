// The ffmpeg command line for one recording (#1261).  Pure: nothing is executed here.
#pragma once

#include <string>
#include <vector>

#include "record/record_presets.h"

namespace vj::rec {

// `encoder` is the concrete ffmpeg encoder the caller resolved (the preset's "auto-*" names are not valid here).
// `out` is the file, or for container "images" the folder, which the caller creates.
std::vector<std::string> buildFfmpegArgs(const Preset& p, const Format& f, const std::string& encoder, const std::string& out);

// The ffmpeg encoder a preset needs to exist: its videoEncoder, or for container "images" the image format's own (png, mjpeg,
// libwebp): an image sequence ignores the preset's videoEncoder (and so the "record.encoder" override), so it must not be required.
std::string videoEncoderFor(const Preset& p);

// The arguments (after the program) of the hardware test: one 320x240 frame of black through the same video-encode arguments
// a recording with the built-in presets' settings uses (the codec, quality, speed, pixel format, colour tags, and the VAAPI
// device and filters), to nowhere.  No container, audio or user arguments: an encoder that fails this fails the real run too.
std::vector<std::string> buildProbeArgs(const std::string& encoder);

}  // namespace vj::rec
