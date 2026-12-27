#include "agent/async_process.hpp"

#include <cstdlib>
#include <vector>

namespace dv::code_process {

namespace {

// Never does anything yet.
class ProcessRun final : public AsyncRun {
public:
    explicit ProcessRun(const CopyStart& start) : memory_(copy_block_bytes() / sizeof(uint64_t) + 8), block_(make_copy_block(aligned(), start)) {}
    CopyBlock& block() override { return block_; }
    bool gone(std::string&) override { return false; }
    bool end() override { return false; }

private:
    void* aligned() { return reinterpret_cast<void*>((uintptr_t(memory_.data()) + 63) / 64 * 64); }
    std::vector<uint64_t> memory_;
    CopyBlock& block_;
};

} // namespace

AsyncStart in_own_process(SharedWorld&, std::string, std::string) {
    return [](const CopyStart& start) { return std::make_unique<ProcessRun>(start); };
}

void run_async_process(int, char**, const std::function<World::SystemFn(const std::string& what)>&) { std::_Exit(1); }

} // namespace dv::code_process
