// `--export` (#1273): the headless batch export.  The App has loaded its settings (the ffmpeg chosen in Settings, the user's presets
// in the data folder) and loaded no game; this runs the queue to completion and returns the exit status.  No emulator hook, no Recorder.
#include <SDL3/SDL.h>

#include <cstdio>
#include <string>

#include "app.h"
#include "gl_context.h"
#include "paths.h"
#include "record/export_cli.h"
#include "record/export_shader_gl.h"
#include "record/ffmpeg_probe.h"
#include "shaders.h"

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
    if (a.exportShaders.empty()) return rec::runExportCli(args, store, ff, stdout, stderr, [this] { return quitRequested(); });

    // Shaders (#1274) need a GL context and nothing else of a window: a hidden one (it never shows and takes no focus), made here, current on
    // this thread, which is also the pump's.  Without one the shaders are refused, as in a headless run.
    args.shaders = a.exportShaders;
    args.shaderSize = a.exportShaderSize;
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "--export-shader needs a graphics system and this system has none: %s\n", SDL_GetError());
        return 2;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#ifdef __APPLE__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#endif
    SDL_Window* win = SDL_CreateWindow("Virtual Jaguar export", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext ctx = win ? SDL_GL_CreateContext(win) : nullptr;
    if (!win || !ctx || !SDL_GL_MakeCurrent(win, ctx) || !initOpenGLLoader()) {
        std::fprintf(stderr, "--export-shader needs OpenGL 3.3 and this system has none: %s\n", SDL_GetError());
        if (ctx) SDL_GL_DestroyContext(ctx);
        if (win) SDL_DestroyWindow(win);
        return 2;
    }
    int rc = 2;
    {
        rec::ExportShaderHost host(paths.root);
        rec::ExportCliShaders sh;
        sh.host = &host;
        sh.resolve = [](const std::string& n) { return ShaderChain::resolvePresetArg(n); };
        sh.pump = [&host] { host.run(8000000); };
        rc = rec::runExportCli(args, store, ff, stdout, stderr, [this] { return quitRequested(); }, &sh);
        host.shutdown();   // the GL objects of a lane that was cut short, while the context is still current
    }
    SDL_GL_DestroyContext(ctx);
    SDL_DestroyWindow(win);
    return rc;
}

}  // namespace vj
