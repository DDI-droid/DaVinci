#pragma once
#include <string>

namespace dv::stream {

// The device file of the GPU that makes this node's pictures, such as /dev/dri/renderD128; empty when it has none that this user can open, as Mesa's software GPU. Opens that GPU, so not on the stepping thread.
std::string gpu_file();

} // namespace dv::stream
