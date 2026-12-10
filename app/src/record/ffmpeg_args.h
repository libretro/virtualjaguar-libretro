// The ffmpeg command line for one recording (#1261).  Pure: nothing is executed here.
#pragma once

#include <string>
#include <vector>

#include "record/export_shader_plan.h"
#include "record/ffmpeg_inspect.h"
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

// The command line that re-encodes an existing file with the preset (#1273): the encoder, scaling, rate, pixel format, colour tags,
// audio codec and container are those a live recording with the preset gets (the same functions build them), with the file for
// input in place of the Matroska pipe and the input's own size, rate and display aspect for the game's.  `inputPath` and `out` (the
// file, or for container "images" the folder) are used as given: the caller makes them absolute.  Differences from a recording:
//   - the frame rate: a preset's own rate is passed as `-r`; with none (0), only `-fps_mode cfr`, so the output has the input's rate exactly (ffmpeg
//     knows it to the last digit, where InputInfo::fps has the two decimals ffmpeg prints, which would drop a frame every few minutes); an input
//     that states no rate keeps its timestamps (`-fps_mode passthrough`);
//   - `-y`: the output is a file (or folder) the caller has just created exclusively and so owns; ffmpeg writes onto it.  Overwriting is
//     prevented by that exclusive create, not by ffmpeg;
//   - `-progress pipe:1 -nostats`: stdout carries the progress report (ProgressParser), stderr only warnings and errors;
//   - the audio stream is mapped only when the input has one (a silent input stays silent);
//   - MP4 and MOV get `+faststart`, not the fragmented layout a recording uses so that a crash leaves a playable file.
std::vector<std::string> buildExportArgs(const Preset& p, const InputInfo& in, const std::string& encoder, const std::string& inputPath, const std::string& out,
                                              const std::string& vaapiDevice = std::string());

// The ffmpeg encoder a preset needs to exist: its videoEncoder, or for container "images" the image format's own (png, mjpeg,
// libwebp): an image sequence ignores the preset's videoEncoder (and so the "record.encoder" override), so it must not be required.
std::string videoEncoderFor(const Preset& p);

// The arguments (after the program) of the hardware test: one 320x240 frame of black through the same video-encode arguments
// a recording with the built-in presets' settings uses (the codec, quality, speed, pixel format, colour tags, and the VAAPI
// device and filters), to nowhere.  No container, audio or user arguments: an encoder that fails this fails the real run too.
std::vector<std::string> buildProbeArgs(const std::string& encoder, const std::string& vaapiDevice = std::string());
// The pixel format the hardware test asks `encoder` for: yuv422p10le for ProRes (the Editing preset's), yuv420p for the rest.
std::string probePixFmt(const std::string& encoder);

// ---- shaders on an existing recording (#1274) ----------------------------------------------------------------------------------------
// The decoder: the input's first picture as raw 32-bit frames (bgr0, blue first, the fourth byte unused: what the live shader recording
// reads back) on stdout, at the file's own size, each decoded picture once and in order (`-fps_mode passthrough`: no picture is repeated or
// dropped to fit a rate), a quarter turn applied as ffmpeg does for any re-encode.  No audio.  `inputPath` is used as given.
std::vector<std::string> buildShaderDecodeArgs(const std::string& inputPath);
// The encoder of the shaded pictures: input 0 is the raw bgr0 pictures on stdin, `outW` x `outH`, one every 1/`rate` (picture n is shown
// at n/rate: the file's own timing), input 1 the original file for its audio.  Like buildExportArgs the encoder, rate handling (the
// preset's own rate, else the input's), pixel format, colour tags, audio codec and container are those of a live recording with the preset,
// with these differences:
//   - no scaling of the picture: the preset's scale multiple and minimum lines are not applied (the shader already made it the size asked for);
//   - the display aspect is the input's (`in.displayAspect`, else its width over its height), not the shaded picture's own shape;
//   - the pictures start `startOffsetSec` into the timeline (`-itsoffset` on the pipe: a master whose video starts after its audio, as
//     the container says it does, keeps that gap; the audio keeps the timestamps of the original).  A negative offset puts the audio that
//     much later instead.  A preset with its own frame rate then resamples with the `fps` filter, which keeps the first picture's time;
//   - the audio is the original's first audio stream, copied when the output container holds its codec (containerHoldsAudio), else encoded
//     with the preset's codec; a silent input stays silent.  The streams are not cut to the shorter (no -shortest).
// `inputPath` and `out` are used as given (the caller makes them absolute).
std::vector<std::string> buildShaderEncodeArgs(const Preset& p, const InputInfo& in, unsigned outW, unsigned outH, const FrameRate& rate, const std::string& encoder,
                                               const std::string& inputPath, const std::string& out, const std::string& vaapiDevice = std::string(),
                                               double startOffsetSec = 0.0);

}  // namespace vj::rec
