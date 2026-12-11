// The OS recording backend on a platform that has none (#1271): Linux records through ffmpeg only (the Flatpak bundles it).
#include "record/backend_select.h"

#if !defined(__APPLE__) && !defined(_WIN32)
namespace vj::rec {

std::unique_ptr<RecordBackend> makeOsBackend() { return nullptr; }

bool osBackendAvailable() { return false; }

}  // namespace vj::rec
#endif
