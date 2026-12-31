#pragma once
#include <optional>
#include <string>

#include "node_process.hpp"
#include "pairing.hpp"

// The node process on a machine that has joined a main node: it keeps a connection to that cluster, and starts a board process here for each board that runs there.
namespace dv::node_process {

// Joins the main node a link names, or without one the main node this machine joined before; runs until a stop is asked for, or until that main node turns this machine away, and returns this process's exit code.
int run_joined(const Settings& settings, const std::optional<pairing::Invited>& invited);

} // namespace dv::node_process
