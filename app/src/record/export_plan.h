// Batch export without a window or a process (#1273): which jobs a request makes, what their outputs are called, which presets this
// ffmpeg can run, and the text the job table shows.  Pure (it only looks at which files exist); tests/record_export_test.cpp.
#pragma once

#include <set>
#include <string>
#include <vector>

#include "record/export_queue.h"
#include "record/ffmpeg_probe.h"
#include "record/record_presets.h"

namespace vj::rec {

struct ExportRequest {
    std::vector<std::string> inputs;
    std::vector<Preset> presets;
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
};
// The request Start makes of it.  Every ticked preset goes in, usable or not: one this ffmpeg cannot run becomes a Failed job that says why
// (a silent skip would leave the person wondering where the file is).  A blank folder box means the default folder; spaces around the
// text are not part of the name.
ExportRequest requestFromSelection(const ExportSelection& sel);

struct PlannedJob {
    std::string input;
    Preset preset;
    std::string output;   // a file (the container's extension), or for "images" a folder
};

// The jobs of a request: every input against every preset, input by input (an input's presets stay together), in the order given.
// A repeated input counts once, a repeated preset name counts once.  An output is "<folder>/<input stem> <preset name>.<ext>" (names cleaned
// by safeFileStem; an image sequence is a folder with no extension), made free with " (2)", " (3)", ... before the extension when a file or
// folder of that name exists, when another job of this request has it, or when it is any of the inputs: an output is never the input
// (compared without regard to case, so a case-folding file system cannot make two jobs share a file either).
std::vector<PlannedJob> planExport(const ExportRequest& req);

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
std::string jobDescription(const JobView& v);   // "<input file name>  ->  <preset name>"
std::string fileNameOf(const std::string& path);
// "3 of 5 done, 1 failed" for the line above the table; "" for no jobs.
std::string exportSummary(const std::vector<JobView>& jobs);
// Whether Show in folder makes sense: the job is Done.
bool canReveal(const JobView& v);
// The path to reveal: the file, or for an image sequence its folder (which is the output itself).
std::string revealTarget(const JobView& v);

}  // namespace vj::rec
