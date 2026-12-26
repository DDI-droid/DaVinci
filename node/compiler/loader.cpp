#include "compiler/loader.hpp"

namespace dv::compiler {

std::vector<std::string> exporting_files() { return {}; }

Loader::Loader() = default;
Loader::Started Loader::start(const Code&) { return {}; }
void* Loader::symbol(std::string_view) const { return nullptr; }

} // namespace dv::compiler
