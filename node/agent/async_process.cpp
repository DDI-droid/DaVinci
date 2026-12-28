#include "agent/async_process.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "agent/agent_components.hpp"
#include "agent/child_process.hpp"
#include "agent/turn_commands.hpp"
#include "davinci/bytes.hpp"

namespace dv::code_process {

namespace {

// In the place of the code process's turns: what the system shares with the board.
constexpr int kSharedFd = kTurnsFd;
// The lowest of the normal ones.
constexpr int kLastPriority = 19;
// Room behind the copy's block for what the system threw.
constexpr size_t kWordsBytes = 512, kWordsAlign = 64;

size_t words_at() { return align_up(copy_block_bytes(), kWordsAlign); }
size_t shared_bytes() { return words_at() + kWordsBytes; }

struct Descriptor {
    int fd;
    ~Descriptor() {
        if (fd >= 0) close(fd);
    }
};

std::byte* map_shared(int fd) {
    void* p = mmap(nullptr, shared_bytes(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return p == MAP_FAILED ? nullptr : static_cast<std::byte*>(p);
}

// The board's memory again, for reading only, however the program uses it.
int read_only(int fd) { return open(("/proc/self/fd/" + std::to_string(fd)).c_str(), O_RDONLY | O_CLOEXEC); }

class ProcessRun final : public AsyncRun {
public:
    ProcessRun(const SharedWorld& world, const std::string& program, const std::string& what, const CopyStart& copy, int code_file) {
        const Descriptor shared{memfd_create("davinci-copy", MFD_CLOEXEC)}, board{read_only(world.fd())}, code{code_file};
        if (shared.fd >= 0 && board.fd >= 0 && ftruncate(shared.fd, off_t(shared_bytes())) == 0) memory_ = map_shared(shared.fd);
        if (!memory_) throw std::runtime_error(std::string("no memory to share with it: ") + strerror(errno));
        block_ = &make_copy_block(memory_, copy);
        std::vector<int> files = {board.fd, shared.fd};
        if (code.fd >= 0) files.push_back(code.fd);
        process_ = ChildProcess::start({program, "--world", world_arg(world.place()), "--parent", std::to_string(getpid()), "--system", what}, files, &how_);
    }
    ~ProcessRun() override {
        process_.reset();
        munmap(memory_, shared_bytes());
    }
    CopyBlock& block() override { return *block_; }
    bool gone(std::string& why) override {
        if (process_ && !process_->alive()) {
            const char* words = reinterpret_cast<const char*>(memory_ + words_at());
            const std::string ended = exit_text(process_->end());
            how_ = *words ? std::string(words, strnlen(words, kWordsBytes)) : ended;
            process_.reset();
        }
        if (!process_) why = how_;
        return !process_;
    }
    // It is waited for once it is gone: that takes long for one with much memory.
    bool end() override { return process_ && kill(process_->pid(), SIGKILL) == 0; }
    TypeId type_for(World& board, const TypeDesc& d) override { return bring_type(board, d); }

private:
    std::byte* memory_ = nullptr;
    CopyBlock* block_ = nullptr;
    std::unique_ptr<ChildProcess> process_;
    std::string how_;
};

} // namespace

std::unique_ptr<AsyncRun> run_in_own_process(const SharedWorld& world, const std::string& program, const std::string& what, const CopyStart& copy, int code_file) {
    return std::make_unique<ProcessRun>(world, program, what, copy, code_file);
}

void run_async_process(const ProgramArgs& args, const std::function<World::SystemFn(const std::string& what)>& find) {
    if (const std::string why = check_place(args.place); !why.empty()) quit("%s", why.c_str());
    void* const place = reinterpret_cast<void*>(args.place.address);
    if (mmap(place, args.place.reserve, PROT_READ, MAP_SHARED | MAP_FIXED_NOREPLACE | MAP_NORESERVE, kWorldFd, 0) != place) quit("cannot map the board: %s", strerror(errno));
    std::byte* const memory = map_shared(kSharedFd);
    if (!memory) quit("cannot map what is shared: %s", strerror(errno));
    begin_program(args);
    // The steps come first. At idle priority it gets almost no time beside other programs that keep every core busy.
    setpriority(PRIO_PROCESS, 0, kLastPriority);

    try {
        run_on_copy(*reinterpret_cast<CopyBlock*>(memory), find(args.system), put_ask);
        std::_Exit(0);
    } catch (const std::exception& e) {
        std::snprintf(reinterpret_cast<char*>(memory + words_at()), kWordsBytes, "it threw: %s", e.what());
    } catch (...) {
        std::snprintf(reinterpret_cast<char*>(memory + words_at()), kWordsBytes, "it threw");
    }
    std::_Exit(1);
}

} // namespace dv::code_process
