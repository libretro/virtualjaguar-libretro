#include "record/export_cli.h"

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "record/export_plan.h"
#include "record/export_session.h"
#include "record/record_flow.h"

namespace vj::rec {

int runExportCli(const ExportCliArgs& args, const PresetStore& store, const FfmpegHandle::Config& ffmpeg, std::FILE* out, std::FILE* err,
                 const std::function<bool()>& quit)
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

    ExportSession session(ffmpeg);
    if (session.start(req).empty()) {   // (cannot happen with a file and a preset, but a run that did nothing must not read as success)
        std::fprintf(err, "--export: nothing to export\n");
        return 2;
    }
    bool cancelled = false;
    while (!session.queue().waitIdle(100)) {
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
