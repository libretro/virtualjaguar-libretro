// `--export FILE` (#1273): batch export from the command line, no window and no game.  The same session the export window drives.
#pragma once

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "record/export_job_ffmpeg.h"
#include "record/record_presets.h"

namespace vj::rec {

struct ExportCliArgs {
    std::vector<std::string> files;     // --export FILE (repeatable)
    std::vector<std::string> presets;   // --export-preset NAME (repeatable); none = the default preset
    std::string dir;                    // --export-dir DIR; "" = beside each input
};

// Runs every file against every preset to completion and prints one line per job: "export: OK <input> [<preset>] -> <output>" on `out`,
// "export: FAIL <input> [<preset>]: <why>" on `err`; then "export: <n> job(s), <m> failed" on `out`.  Presets are looked up in `store`
// (the built-in ones and the user's).  Returns 0 when every job is Done, 1 when any failed or was cancelled, 2 for a bad request (an
// unknown or unusable preset, nothing to export), said on `err`.  `quit` (may be empty) is polled while waiting: once true every job
// is cancelled (their partial outputs are removed) and the run ends with 1.
int runExportCli(const ExportCliArgs& args, const PresetStore& store, const FfmpegHandle::Config& ffmpeg, std::FILE* out, std::FILE* err,
                 const std::function<bool()>& quit = {});

}  // namespace vj::rec
