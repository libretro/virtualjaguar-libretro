// The export job that puts a recording through a shader chain (#1274): decode with the user's ffmpeg, shade each picture on the GL thread,
// encode with a second ffmpeg that takes the original's audio.
//
//   decoder ffmpeg --raw bgr0 pictures--> [worker] --lane--> [GL thread: the shader chain] --lane--> [worker] --raw bgr0--> encoder ffmpeg
//
// The job is the worker's half (shader_lane.h has the hand-over and export_shader_gl.h the GL half).  It never touches GL.  Pictures cross in
// the order the file has them, one for one: the chain's frame counter rises by one per picture; the encoder is given the file's own rate, so
// picture n is shown at n / rate and the audio, copied or re-encoded from the original, stays in step to the last frame.
//
// Output ownership, cancel and cleanup are the ffmpeg job's: the output is created exclusively before anything is written, a failed or
// cancelled job removes what it made, and a cancel ends both children (on this thread: nothing aborts a Child) and releases the lane.
#pragma once

#include <memory>
#include <string>

#include "record/export_job_ffmpeg.h"
#include "record/export_shader_plan.h"
#include "record/record_presets.h"
#include "record/shader_lane.h"

namespace vj::rec {

struct ShaderJobSpec {
    Preset preset;            // the encoder (container, codec, quality, audio); its own scaling is not applied
    std::string input;        // the recording
    std::string output;       // a file, or for container "images" a folder
    std::string shaderPath;   // the .slangp
    std::string shaderName;   // its name for messages
    ShaderOutputSize size;    // how big the shaded picture is
};

// `host` supplies the lanes (the app's ExportShaderHost); nullptr = no window, and the job fails at once saying so.  It must outlive the job.
std::unique_ptr<ExportJob> makeShaderExportJob(std::shared_ptr<FfmpegHandle> ffmpeg, ShaderLaneHost* host, const ShaderJobSpec& spec);

}  // namespace vj::rec
