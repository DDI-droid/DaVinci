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

#include "agent/agent_components.hpp"
#include "agent/child_process.hpp"
#include "agent/program.hpp"
#include "agent/turn_commands.hpp"
#include "davinci/bytes.hpp"

namespace dv::code_process {

namespace {

// What the program finds open: the board's memory, to read only, and what it shares with its system.
enum : int { kBoardFd = kFirstFd, kSharedFd };
constexpr const char* kSystem = "--system";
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
    ProcessRun(const SharedWorld& world, const std::string& program, const std::string& what, const CopyStart& copy) {
        const Descriptor shared{memfd_create("davinci-copy", MFD_CLOEXEC)}, board{read_only(world.fd())};
        if (shared.fd >= 0 && board.fd >= 0 && ftruncate(shared.fd, off_t(shared_bytes())) == 0) memory_ = map_shared(shared.fd);
        if (!memory_) throw std::runtime_error(std::string("no memory to share with it: ") + strerror(errno));
        block_ = &make_copy_block(memory_, copy);
        const int files[] = {board.fd, shared.fd};
        process_ = ChildProcess::start({program, "--world", world_arg(world.place()), "--parent", std::to_string(getpid()), kSystem, what}, files, &how_);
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

AsyncStart in_own_process(SharedWorld& world, std::string program, std::string what) {
    return [&world, program = std::move(program), what = std::move(what)](const CopyStart& copy) { return std::make_unique<ProcessRun>(world, program, what, copy); };
}

void run_async_process(int argc, char** argv, const std::function<World::SystemFn(const std::string& what)>& find) {
    const ProgramArgs args = parse_program_args(argc, argv);
    if (const std::string why = check_place(args.place); !why.empty()) quit("%s", why.c_str());
    void* const place = reinterpret_cast<void*>(args.place.address);
    if (mmap(place, args.place.reserve, PROT_READ, MAP_SHARED | MAP_FIXED_NOREPLACE | MAP_NORESERVE, kBoardFd, 0) != place) quit("cannot map the board: %s", strerror(errno));
    std::byte* const memory = map_shared(kSharedFd);
    if (!memory) quit("cannot map what is shared: %s", strerror(errno));
    begin_program(args);
    // The steps come first. At idle priority it gets almost no time beside other programs that keep every core busy.
    setpriority(PRIO_PROCESS, 0, kLastPriority);
    std::string what;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], kSystem) == 0) what = argv[i + 1];

    try {
        run_on_copy(*reinterpret_cast<CopyBlock*>(memory), find(what));
        std::_Exit(0);
    } catch (const std::exception& e) {
        std::snprintf(reinterpret_cast<char*>(memory + words_at()), kWordsBytes, "it threw: %s", e.what());
    } catch (...) {
        std::snprintf(reinterpret_cast<char*>(memory + words_at()), kWordsBytes, "it threw");
    }
    std::_Exit(1);
}

} // namespace dv::code_process
