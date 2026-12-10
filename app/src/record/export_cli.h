// `--export FILE` (#1273): batch export from the command line, no window and no game.  The same session the export window drives.
#pragma once

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "record/export_job_ffmpeg.h"
#include "record/export_plan.h"
#include "record/shader_lane.h"
#include "record/record_presets.h"

namespace vj::rec {

struct ExportCliArgs {
    std::vector<std::string> files;     // --export FILE (repeatable)
    std::vector<std::string> presets;   // --export-preset NAME (repeatable); none = the default preset
    std::string dir;                    // --export-dir DIR; "" = beside each input
    std::vector<std::string> shaders;   // --export-shader NAME (repeatable, #1274): each file is also made through each shader
    std::string shaderSize;             // --export-shader-size N ("4x" a multiple of the input, "1080" lines); "" = 4x
};

// What a run with a window supplies for shaders (#1274); a run without one passes none, and --export-shader is then refused.
struct ExportCliShaders {
    ShaderLaneHost* host = nullptr;                              // where the jobs' GL work goes
    std::function<std::string(const std::string&)> resolve;      // a name, or a .slangp path, to the preset file ("" = no such preset)
    std::function<void()> pump;                                  // called every few milliseconds while the jobs run: the GL thread's turn
};

// The size a --export-shader-size text means: "4x" (a whole multiple of the input) or "1080" (lines).  False + `err` for anything else.
bool parseShaderSizeText(const std::string& text, ShaderOutputSize& out, std::string& err);

// Runs every file against every preset (and, with --export-shader, every shader through the one preset) to completion and prints one line per job: "export: OK <input> [<preset>] -> <output>" on `out`,
// "export: FAIL <input> [<preset>]: <why>" on `err`; then "export: <n> job(s), <m> failed" on `out`.  Presets are looked up in `store`
// (the built-in ones and the user's).  Returns 0 when every job is Done, 1 when any failed or was cancelled, 2 for a bad request (an
// unknown or unusable preset, an unknown shader or --export-shader without `shaders`, nothing to export), said on `err`.  `quit` (may be empty) is polled while waiting: once true every job
// is cancelled (their partial outputs are removed) and the run ends with 1.
int runExportCli(const ExportCliArgs& args, const PresetStore& store, const FfmpegHandle::Config& ffmpeg, std::FILE* out, std::FILE* err,
                 const std::function<bool()>& quit = {}, const ExportCliShaders* shaders = nullptr);

}  // namespace vj::rec
