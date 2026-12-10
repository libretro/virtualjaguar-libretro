#include "record/export_plan.h"

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "record/ffmpeg_args.h"
#include "record/path_utf8.h"
#include "record/record_flow.h"

namespace vj::rec {

namespace {

namespace fs = std::filesystem;

// The key two paths are compared by: absolute, normalised, ASCII-lowercased.
std::string key(const std::string& path)
{
    std::error_code ec;
    fs::path a = fs::absolute(pathFromUtf8(path), ec);
    std::string s = pathToUtf8(ec ? pathFromUtf8(path).lexically_normal() : a.lexically_normal());
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// The same file?  Two paths that both exist are the same when the filesystem says so (a symlink, a hard link, or a case-insensitive
// volume's other spelling); a name that is not there yet can only be compared by its text, which is the lowercased key.
bool sameFile(const std::string& a, const std::string& b)
{
    std::error_code ec;
    const fs::path pa = pathFromUtf8(a), pb = pathFromUtf8(b);
    if (fs::exists(pa, ec) && fs::exists(pb, ec)) {
        const bool eq = fs::equivalent(pa, pb, ec);
        if (!ec) return eq;
    }
    return key(a) == key(b);
}

}  // namespace

std::vector<PlannedJob> planExport(const ExportRequest& req)
{
    std::vector<PlannedJob> out;
    std::set<std::string> reserved;   // keys of every input, and of every output made so far
    for (const std::string& t : req.taken) reserved.insert(key(t));
    std::vector<std::string> inputs;
    for (const std::string& in : req.inputs) {
        if (in.empty()) continue;
        bool dup = false;
        for (const std::string& t : req.taken) dup = dup || sameFile(in, t);
        for (const std::string& i : inputs) dup = dup || sameFile(in, i);
        if (dup) continue;
        reserved.insert(key(in));   // (a name an output must not take, whatever the filesystem's case rules)
        inputs.push_back(in);
    }
    std::vector<const Preset*> presets;
    std::set<std::string> seen;
    for (const Preset& p : req.presets)
        if (seen.insert(p.name).second) presets.push_back(&p);

    std::vector<const ShaderChoice*> shaders;
    std::set<std::string> seenShaders;
    for (const ShaderChoice& s : req.shaders)
        if (!s.path.empty() && seenShaders.insert(s.path).second) shaders.push_back(&s);
    const Preset encoder = req.shaderEncoder.name.empty() ? builtinPresets().front() : req.shaderEncoder;

    for (const std::string& in : inputs) {
        const fs::path inPath = pathFromUtf8(in);
        const std::string stem = safeFileStem(pathToUtf8(inPath.stem()));
        const fs::path dir = req.folder.empty() ? inPath.parent_path() : pathFromUtf8(req.folder);
        // The first free name for "<stem> <what>.<ext>" (never an input, an output of this request, or a file that exists).
        auto freePath = [&](const std::string& what, const Preset& p) {
            const std::string ext = p.container == "images" ? std::string() : "." + p.container;
            const std::string name = stem + " " + safeFileStem(what);
            std::string path = pathToUtf8(dir / pathFromUtf8(name + ext));
            std::error_code ec;
            for (int n = 2; reserved.count(key(path)) || fs::exists(pathFromUtf8(path), ec); ++n)
                path = pathToUtf8(dir / pathFromUtf8(name + " (" + std::to_string(n) + ")" + ext));
            reserved.insert(key(path));
            return path;
        };
        for (const Preset* p : presets) out.push_back({in, *p, freePath(p->name, *p), std::string(), std::string(), ShaderOutputSize()});
        for (const ShaderChoice* s : shaders) out.push_back({in, encoder, freePath(s->name, encoder), s->name, s->path, req.shaderSize});
    }
    return out;
}

size_t exportJobCount(const ExportRequest& req) { return req.inputs.size() * (req.presets.size() + req.shaders.size()); }

ExportRequest requestFromSelection(const ExportSelection& sel)
{
    ExportRequest r;
    r.inputs = sel.files;
    if (sel.plain)
        for (const Preset& p : sel.presets)
            if (sel.ticked.count(p.name)) r.presets.push_back(p);
    for (const ShaderChoice& s : sel.shaders)
        if (sel.tickedShaders.count(s.path)) r.shaders.push_back(s);
    if (!r.shaders.empty()) {   // its encoder: the one named, else the first ticked, else the first there is
        const Preset* enc = nullptr;
        for (const Preset& p : sel.presets)
            if (!sel.shaderEncoderName.empty() && p.name == sel.shaderEncoderName) enc = &p;
        for (const Preset& p : sel.presets)
            if (!enc && sel.ticked.count(p.name)) enc = &p;
        if (!enc && !sel.presets.empty()) enc = &sel.presets.front();
        if (enc) r.shaderEncoder = *enc;
    }
    r.shaderSize = sel.shaderSize;
    const size_t a = sel.folderText.find_first_not_of(" \t");
    r.folder = a == std::string::npos ? sel.defaultFolder : sel.folderText.substr(a, sel.folderText.find_last_not_of(" \t") - a + 1);
    return r;
}

std::vector<PresetChoice> exportPresetChoices(const std::vector<Preset>& presets, const FfmpegInfo& info)
{
    std::vector<PresetChoice> out;
    for (const Preset& p : presets) {
        PresetChoice c;
        c.name = p.name;
        const std::vector<std::string> errs = presetErrors(p);
        if (!errs.empty()) {
            c.usable = false;
            c.why = errs.front();
        } else if (!info.path.empty()) {
            const std::string want = videoEncoderFor(p);
            if (resolveEncoder(want, info).empty()) {
                c.usable = false;
                c.why = want == "auto-h264" || want == "auto-hevc" ? "This ffmpeg has no " + std::string(want == "auto-h264" ? "H.264" : "HEVC") + " encoder"
                                                                    : "This ffmpeg has no " + want + " encoder";
            }
        }
        out.push_back(std::move(c));
    }
    return out;
}

std::string fileNameOf(const std::string& path)
{
    const size_t s = path.find_last_of("/\\");
    return s == std::string::npos ? path : path.substr(s + 1);
}

std::string jobStateText(const JobView& v)
{
    switch (v.state) {
    case JobState::Queued: return "Waiting";
    case JobState::Running:
        if (v.progress < 0) return "Encoding";
        return "Encoding " + std::to_string((int)(v.progress * 100.0 + 0.5)) + "%";
    case JobState::Done: return "Done";
    case JobState::Failed: return "Failed";
    case JobState::Cancelled: return "Cancelled";
    }
    return {};
}

std::string jobDescription(const JobView& v) { return fileNameOf(v.info.input) + "  ->  " + v.info.preset; }

std::string exportSummary(const std::vector<JobView>& jobs)
{
    if (jobs.empty()) return {};
    size_t done = 0, failed = 0, cancelled = 0;
    for (const JobView& v : jobs) {
        if (v.state == JobState::Done) ++done;
        else if (v.state == JobState::Failed) ++failed;
        else if (v.state == JobState::Cancelled) ++cancelled;
    }
    std::string s = std::to_string(done) + " of " + std::to_string(jobs.size()) + " done";
    if (failed) s += ", " + std::to_string(failed) + " failed";
    if (cancelled) s += ", " + std::to_string(cancelled) + " cancelled";
    return s;
}

bool canReveal(const JobView& v) { return v.state == JobState::Done && !v.info.output.empty(); }

std::string revealTarget(const JobView& v) { return absoluteOperand(v.info.output); }   // absolute, as the Recording tab's Show in folder is

}  // namespace vj::rec
