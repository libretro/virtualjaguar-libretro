// The OS recording backend on a platform that has none (#1271): Linux records through ffmpeg only (the Flatpak bundles it);
// a Windows Media Foundation backend will replace this file's definition there.
#include "record/backend_select.h"

#ifndef __APPLE__
namespace vj::rec {

std::unique_ptr<RecordBackend> makeOsBackend() { return nullptr; }

}  // namespace vj::rec
#endif
