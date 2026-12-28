#include "python/program_run.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

#include "python/handover.hpp"

namespace dv::python {

namespace {

class ProgramRun final : public AsyncRun {
public:
    ProgramRun(const code_process::SharedWorld& world, process::Fd connection, const CopyStart& start) : connection_(std::move(connection)) {
        // The board's memory again, for reading only, however the program uses it.
        const process::Fd board(::open(("/proc/self/fd/" + std::to_string(world.fd())).c_str(), O_RDONLY | O_CLOEXEC));
        const process::Fd shared(::memfd_create("davinci-copy", MFD_CLOEXEC));
        if (board && shared && ::ftruncate(shared.get(), off_t(copy_block_bytes())) == 0)
            memory_ = ::mmap(nullptr, copy_block_bytes(), PROT_READ | PROT_WRITE, MAP_SHARED, shared.get(), 0);
        if (memory_ == MAP_FAILED) throw std::runtime_error(std::string("no memory to share with it: ") + std::strerror(errno));
        block_ = &make_copy_block(memory_, start);
        // The board never waits: a program that is gone, or that left its socket full, gets no copy.
        if (!send_files(connection_.get(), &world.place(), sizeof(code_process::WorldPlace), {board.get(), shared.get()}, MSG_DONTWAIT)) end();
    }
    ~ProgramRun() override { ::munmap(memory_, copy_block_bytes()); }
    CopyBlock& block() override { return *block_; }
    // Its entity says how the program ended.
    bool gone(std::string&) override {
        pollfd connection{connection_.get(), POLLIN, 0};
        if (!ended_ && ::poll(&connection, 1, 0) > 0) end();
        return ended_;
    }
    // The program itself goes on: only its entity stops it.
    bool end() override {
        let_go(*block_);
        return ended_ = true;
    }

private:
    process::Fd connection_;
    void* memory_ = MAP_FAILED;
    CopyBlock* block_ = nullptr;
    bool ended_ = false;
};

} // namespace

void add_program(World& w, const std::string& name, const Author& author, const code_process::SharedWorld& shared, process::Fd connection) {
    const auto once = std::make_shared<process::Fd>(std::move(connection));
    async_system(w, name, [&w, name, &shared, once](const CopyStart& start) -> std::unique_ptr<AsyncRun> {
        if (*once) return std::make_unique<ProgramRun>(shared, std::move(*once), start);
        // Its copy was let go, as its agent was off: the program asks for a new one.
        w.remove_system(name);
        return nullptr;
    }, author);
}

} // namespace dv::python
