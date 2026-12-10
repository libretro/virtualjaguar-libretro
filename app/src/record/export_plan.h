// Batch export without a window or a process (#1273): which jobs a request makes, what their outputs are called, which presets this
// ffmpeg can run, and the text the job table shows.  Pure (it only looks at which files exist); tests/record_export_test.cpp.
#pragma once

#include <set>
#include <string>
#include <vector>

#include "record/export_queue.h"
#include "record/export_shader_plan.h"
#include "record/ffmpeg_probe.h"
#include "record/record_presets.h"

namespace vj::rec {

// A shader the export can apply (#1274): what its outputs are called and the .slangp to run.
struct ShaderChoice {
    std::string name;   // "crt-easymode": the preset file's name without its folder and extension
    std::string path;   // the full path of the .slangp
};

struct ExportRequest {
    std::vector<std::string> inputs;
    std::vector<Preset> presets;
    // Shaders on the recordings (#1274): every input against every shader, each shaded and encoded with the one `shaderEncoder` preset (an
    // empty name = the first built-in one), `shaderSize` big.  Planned after the input's plain re-encodes (`presets`), which may be none.
    std::vector<ShaderChoice> shaders;
    Preset shaderEncoder;
    ShaderOutputSize shaderSize;
    std::string folder;   // where the outputs go; "" = beside each input
    std::vector<std::string> taken;   // outputs of jobs queued earlier that may not be on disk yet: not used again
};

// What the window has on it: the files, the presets (all of them, in the store's order), which are ticked, the folder box and the folder
// it shows when the box is empty.
struct ExportSelection {
    std::vector<std::string> files;
    std::vector<Preset> presets;
    std::set<std::string> ticked;
    std::string folderText;
    std::string defaultFolder;
    // Shaders (#1274): every one the window lists, the paths of those ticked, the encoder preset for them (by name; "" or unknown = the first
    // ticked preset, else the first one), the size, and whether the plain re-encodes of the ticked presets are wanted too (the "None" choice).
    std::vector<ShaderChoice> shaders;
    std::set<std::string> tickedShaders;
    std::string shaderEncoderName;
    ShaderOutputSize shaderSize;
    bool plain = true;
};
// The request Start makes of it.  Every ticked preset goes in, usable or not: one this ffmpeg cannot run becomes a Failed job that says why
// (a silent skip would leave the person wondering where the file is).  A blank folder box means the default folder; spaces around the
// text are not part of the name.
ExportRequest requestFromSelection(const ExportSelection& sel);

struct PlannedJob {
    std::string input;
    Preset preset;
    std::string output;   // a file (the container's extension), or for "images" a folder
    // A shader job (#1274) has the shader here (the path is empty for a plain re-encode); `preset` is then its encoder.
    std::string shaderName, shaderPath;
    ShaderOutputSize shaderSize;
};

// The jobs of a request: every input against every preset, input by input (an input's presets stay together), in the order given.
// A repeated input counts once, a repeated preset name counts once.  An output is "<folder>/<input stem> <preset name>.<ext>" (names cleaned
// by safeFileStem; an image sequence is a folder with no extension), made free with " (2)", " (3)", ... before the extension when a file or
// folder of that name exists, when another job of this request has it, or when it is any of the inputs: an output is never the input
// (compared without regard to case, so a case-folding file system cannot make two jobs share a file either).
// A shader job's output is "<folder>/<input stem> <shader name>.<ext>" by the same rules (the ext from its encoder preset); a repeated shader
// path counts once.
std::vector<PlannedJob> planExport(const ExportRequest& req);
// How many jobs the request makes before names and repeats are looked at: inputs x (presets + shaders).  What the window shows beside Start.
size_t exportJobCount(const ExportRequest& req);

// ---- which presets this ffmpeg can run ------------------------------------------------------------------------------------------------
struct PresetChoice {
    std::string name;
    bool usable = true;
    std::string why;   // when not usable: one plain sentence
};
// Judged by what is known without running anything: the preset's own rules (presetErrors), and for a software encoder or an encoder
// name, whether this ffmpeg lists it.  A hardware encoder is judged only by being listed (it is tested on first use; a failed test makes
// the job Failed with the reason).  An `info` with no path (ffmpeg not probed yet) judges nothing but the preset's rules.
std::vector<PresetChoice> exportPresetChoices(const std::vector<Preset>& presets, const FfmpegInfo& info);

// ---- the job table ------------------------------------------------------------------------------------------------------------------------
std::string jobStateText(const JobView& v);     // "Waiting", "Encoding 42%", "Encoding", "Done", "Cancelled", "Failed"
std::string jobDescription(const JobView& v);   // "<input file name>  ->  <preset name>" (a shader job: "<shader name> + <preset name>")
std::string fileNameOf(const std::string& path);
// "3 of 5 done, 1 failed" for the line above the table; "" for no jobs.
std::string exportSummary(const std::vector<JobView>& jobs);
// Whether Show in folder makes sense: the job is Done.
bool canReveal(const JobView& v);
// The path to reveal: the file, or for an image sequence its folder (which is the output itself).
std::string revealTarget(const JobView& v);

}  // namespace vj::rec
