// The ffmpeg command line for one recording (#1261).  Pure: nothing is executed here.
#pragma once

#include <string>
#include <vector>

#include "record/record_presets.h"

namespace vj::rec {

// The VAAPI device used when none was chosen or found (vaapi_device.h looks for one).
extern const char* const kDefaultVaapiDevice;

// The whole-step upscale a preset gives a picture `height` lines tall: its "scale up by" N, else the least step that reaches "until this tall",
// else 1.  buildFfmpegArgs applies it with ffmpeg's nearest-neighbour (or bilinear) scale unless the Format says the pictures are prescaled.
unsigned presetScale(const Preset& p, unsigned height);

// `encoder` is the concrete ffmpeg encoder the caller resolved (the preset's "auto-*" names are not valid here).
// `out` is the file, or for container "images" the folder, which the caller creates.  `vaapiDevice`: the render node a VAAPI
// encoder opens ("" = kDefaultVaapiDevice); no other encoder uses it.
std::vector<std::string> buildFfmpegArgs(const Preset& p, const Format& f, const std::string& encoder, const std::string& out,
                                         const std::string& vaapiDevice = std::string());

// The preset's extra ffmpeg arguments as the list they stand for.  Blanks separate them; double quotes group (a quoted part keeps its
// blanks inside one argument, and the quotes are removed), and "" inside quotes is one literal ".  Backslashes and single quotes are
// ordinary characters everywhere, so Windows paths (C:\clips\a.png, \\srv\share) and ffmpeg's own escapes (subtitles=C\:/x.srt,
// text=It\'s) pass through untouched; an unclosed double quote runs to the end, and a standalone "" is an empty argument.  This is what the old split did, plus
// the grouping.  It cannot fail.
std::vector<std::string> splitExtraArgs(const std::string& s);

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
// The pixel format the hardware test asks `encoder` for: yuv422p10le for ProRes (the Editing preset's), yuv420p for the rest.
std::string probePixFmt(const std::string& encoder);

}  // namespace vj::rec
