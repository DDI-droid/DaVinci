#pragma once

namespace dv::agents {

// Only the agent-process worker entry point calls this, before doing any file work.
int file_worker(const char* directory);

} // namespace dv::agents
