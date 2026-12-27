#include "davinci/lib/loader.hpp"

namespace dv {

class Loader::Pool {};

Loader::Loader(World& w) : w_(w) {}
Loader::~Loader() = default;

bool Loader::idle() const { return true; }

} // namespace dv
