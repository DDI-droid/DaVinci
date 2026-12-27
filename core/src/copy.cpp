#include "davinci/copy.hpp"

namespace dv {

bool pull(World&) { return false; }
void push(World&) {}
bool wait(World&, Id, double) { return false; }
bool wait(World&, double) { return false; }
void async_system(World&, const std::string&, World::SystemFn, Author) {}
void on_async_crash(World&, std::function<void(Author, const std::string&)>) {}

} // namespace dv
