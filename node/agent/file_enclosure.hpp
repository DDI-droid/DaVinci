#pragma once

namespace dv::agents {

// Call in a short-lived file worker after closing inherited descriptors; failure forbids file access, and this is not a shell sandbox.
bool enclose_file_worker(const char* directory);

} // namespace dv::agents
