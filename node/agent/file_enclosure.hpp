#pragma once

namespace dv::agents {

// Call only in a short-lived file worker after closing inherited descriptors; failure means do not access files.
// This confines filesystem access to the given directory, but is not a shell or process-tree sandbox.
bool enclose_file_worker(const char* directory);

} // namespace dv::agents
