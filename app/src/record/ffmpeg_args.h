// The ffmpeg command line for one recording (#1261).  Pure: nothing is executed here.
#pragma once

#include <string>
#include <vector>

#include "record/record_presets.h"

namespace vj::rec {

// The VAAPI device used when none was chosen or found (vaapi_device.h looks for one).
extern const char* const kDefaultVaapiDevice;

// `encoder` is the concrete ffmpeg encoder the caller resolved (the preset's "auto-*" names are not valid here).
// `out` is the file, or for container "images" the folder, which the caller creates.  `vaapiDevice`: the render node a VAAPI
// encoder opens ("" = kDefaultVaapiDevice); no other encoder uses it.
std::vector<std::string> buildFfmpegArgs(const Preset& p, const Format& f, const std::string& encoder, const std::string& out,
                                         const std::string& vaapiDevice = std::string());

// The preset's extra ffmpeg arguments as the list they stand for, split like a shell would: blanks separate; "double quotes" and
// 'single quotes' group (single: everything literal; double: a backslash escapes only " and \, so a Windows path keeps its
// backslashes); outside quotes a backslash escapes only a blank, a quote or a backslash and is a plain backslash before anything else
// (so C:\clips\a.png works unquoted, as before quoting existed).  "" and '' are empty arguments.  False with a plain sentence in
// `err` (and `out` empty) for a quote that is never closed.
bool splitExtraArgs(const std::string& s, std::vector<std::string>& out, std::string& err);

// Why `speed` (a preset's "Encoder speed") cannot be given to `encoder`, one plain sentence; "" when it can, when the encoder takes
// no speed (it is then not passed), or when the encoder is not one this code knows.  The words are x264's; NVENC, Quick Sync and
// SVT-AV1 have their own scales, onto which the x264 words are mapped (see presetFor in ffmpeg_args.cpp).
std::string speedError(const std::string& encoder, const std::string& speed);

// The ffmpeg encoder a preset needs to exist: its videoEncoder, or for container "images" the image format's own (png, mjpeg,
// libwebp): an image sequence ignores the preset's videoEncoder (and so the "record.encoder" override), so it must not be required.
std::string videoEncoderFor(const Preset& p);

// The arguments (after the program) of the hardware test: one 320x240 frame of black through the same video-encode arguments
// a recording with the built-in presets' settings uses (the codec, quality, speed, pixel format, colour tags, and the VAAPI
// device and filters), to nowhere.  No container, audio or user arguments: an encoder that fails this fails the real run too.
std::vector<std::string> buildProbeArgs(const std::string& encoder, const std::string& vaapiDevice = std::string());
// The pixel format the hardware test asks `encoder` for ("" = none: ffmpeg picks one the encoder takes).
std::string probePixFmt(const std::string& encoder);

}  // namespace vj::rec
