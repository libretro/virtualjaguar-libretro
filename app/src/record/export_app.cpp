// `--export` (#1273): the headless batch export.  The App has loaded its settings (the ffmpeg chosen in Settings, the user's presets
// in the data folder) and loaded no game; this runs the queue to completion and returns the exit status.  No emulator hook, no Recorder.
#include <SDL3/SDL.h>

#include <cstdio>
#include <string>

#include "app.h"
#include "paths.h"
#include "record/export_cli.h"
#include "record/ffmpeg_probe.h"

namespace vj {

int App::runExport(const CliArgs& a)
{
    rec::ExportCliArgs args;
    args.files = a.exportFiles;
    args.presets = a.exportPresets;
    args.dir = a.exportDir;
    rec::FfmpegHandle::Config ff;
    ff.userPath = recFfmpegUser_;
    ff.vaapiDevice = recVaapiDevice_;
    const char* base = SDL_GetBasePath();
    ff.exeDir = base ? base : "";
    ff.dirs = rec::ffmpegSearchDirs();
    const rec::PresetStore store(paths.root + "recording-presets.ini");
    return rec::runExportCli(args, store, ff, stdout, stderr, [this] { return quitRequested(); });
}

}  // namespace vj
