#include "record/export_cli.h"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "record/export_plan.h"
#include "record/export_session.h"
#include "record/path_utf8.h"
#include "record/record_flow.h"

namespace vj::rec {

bool parseShaderSizeText(const std::string& text, ShaderOutputSize& out, std::string& err)
{
    std::string t = text;
    const bool multiple = !t.empty() && (t.back() == 'x' || t.back() == 'X');
    if (multiple) t.pop_back();
    const bool lines = !multiple && t.size() > 1 && (t.back() == 'p' || t.back() == 'P');   // "1080p" is read as 1080 lines
    if (lines) t.pop_back();
    if (t.empty() || t.size() > 5 || t.find_first_not_of("0123456789") != std::string::npos) {
        err = "'" + text + "' is not a size: use a multiple such as 4x, or a height in lines such as 1080";
        return false;
    }
    const unsigned v = (unsigned)std::stoul(t);
    ShaderOutputSize s;
    s.kind = multiple ? ShaderOutputSize::Kind::Multiple : ShaderOutputSize::Kind::Lines;
    s.value = v;
    unsigned w = 0, h = 0;
    if (!shaderOutputSize(320, 240, 0, s, w, h, err)) return false;   // the range check
    out = s;
    return true;
}

int runExportCli(const ExportCliArgs& args, const PresetStore& store, const FfmpegHandle::Config& ffmpeg, std::FILE* out, std::FILE* err,
                 const std::function<bool()>& quit, const ExportCliShaders* shaders)
{
    if (args.files.empty()) {
        std::fprintf(err, "--export wants a file\n");
        return 2;
    }
    for (const std::string& f : args.files) {
        if (f.empty()) {
            std::fprintf(err, "--export wants a file name, and the one given is empty\n");
            return 2;
        }
    }
    ExportRequest req;
    req.inputs = args.files;
    req.folder = args.dir;
    const std::vector<std::string> names = args.presets.empty() ? std::vector<std::string>{builtinPresets().front().name} : args.presets;
    for (const std::string& n : names) {
        const Preset* p = store.find(n);
        if (!p) {
            std::fprintf(err, "unknown --export-preset '%s'\n", n.c_str());
            return 2;
        }
        const std::vector<std::string> bad = presetErrors(*p);
        if (!bad.empty()) {
            std::fprintf(err, "--export-preset '%s': %s\n", n.c_str(), bad.front().c_str());
            return 2;
        }
        req.presets.push_back(*p);
    }

    if (!args.shaders.empty()) {
        if (!shaders || !shaders->host) {
            std::fprintf(err, "--export-shader needs a window\n");
            return 2;
        }
        if (req.presets.size() != 1) {   // each shader's output is "<file> <shader>", made with one encoder preset: which of several would it be?
            std::fprintf(err, "--export-shader takes one --export-preset (the encoder for the shaded files), not %llu\n", (unsigned long long)req.presets.size());
            return 2;
        }
        std::string serr;
        if (!args.shaderSize.empty() && !parseShaderSizeText(args.shaderSize, req.shaderSize, serr)) {
            std::fprintf(err, "--export-shader-size: %s\n", serr.c_str());
            return 2;
        }
        for (const std::string& n : args.shaders) {
            const std::string path = shaders->resolve ? shaders->resolve(n) : std::string();
            if (path.empty()) {
                std::fprintf(err, "unknown --export-shader '%s' (a name in the bundled shaders folder such as vj-scanlines or slang-shaders/crt/crt-easymode, or a .slangp file)\n", n.c_str());
                return 2;
            }
            ShaderChoice c;
            c.path = path;
            c.name = pathToUtf8(pathFromUtf8(path).stem());
            req.shaders.push_back(c);
        }
        req.shaderEncoder = req.presets.front();
        req.presets.clear();   // with shaders, only the shaded files are made (the plain re-encode is --export without --export-shader)
    } else if (!args.shaderSize.empty()) {
        std::fprintf(err, "--export-shader-size needs --export-shader\n");
        return 2;
    }

    ExportSession session(ffmpeg);
    if (shaders) session.setShaderHost(shaders->host);
    if (session.start(req).empty()) {   // (cannot happen with a file and a preset, but a run that did nothing must not read as success)
        std::fprintf(err, "--export: nothing to export\n");
        return 2;
    }
    bool cancelled = false;
    while (!session.queue().waitIdle(shaders && shaders->pump ? 4 : 100)) {
        if (shaders && shaders->pump) shaders->pump();   // the GL thread's turn
        if (!cancelled && quit && quit()) {
            cancelled = true;
            session.queue().cancelAll();
        }
    }
    size_t failed = 0;
    const std::vector<JobView> jobs = session.queue().snapshot();
    for (const JobView& v : jobs) {
        if (v.state == JobState::Done) {
            std::fprintf(out, "export: OK %s [%s] -> %s\n", v.info.input.c_str(), v.info.preset.c_str(), v.info.output.c_str());
        } else {
            ++failed;
            std::fprintf(err, "export: FAIL %s [%s]: %s\n", v.info.input.c_str(), v.info.preset.c_str(),
                         v.error.empty() ? "failed" : v.error.c_str());
        }
    }
    std::fprintf(out, "export: %llu job(s), %llu failed\n", (unsigned long long)jobs.size(), (unsigned long long)failed);
    std::fflush(out);
    return failed ? 1 : 0;
}

}  // namespace vj::rec
