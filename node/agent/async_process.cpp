#include "agent/async_process.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <set>
#include <stdexcept>
#include <vector>

#include "agent/agent_components.hpp"
#include "agent/child_process.hpp"
#include "agent/turn_commands.hpp"
#include "davinci/bytes.hpp"
#include "davinci/copy.hpp"

namespace dv::code_process {

namespace {

// In the place of the code process's turns: what the system shares with the board.
constexpr int kSharedFd = kTurnsFd;
// The lowest of the normal ones.
constexpr int kLastPriority = 19;
// The largest pages that Linux has on the machines DaVinci runs on.
constexpr size_t kLargestPage = size_t(64) << 10;

// Behind a copy's block: how its system ended.
struct Ending {
    char words[512] = {};
    // Its thread in the agent process is done with this memory.
    std::atomic<bool> done{false};

    // What it threw; empty when it returned.
    std::string threw() const { return {words, strnlen(words, sizeof(words))}; }
};

size_t ending_at() { return align_up(copy_block_bytes(), alignof(Ending)); }
size_t shared_bytes() { return align_up(ending_at() + sizeof(Ending), kLargestPage); }

int checked(int result) {
    if (result < 0) throw std::runtime_error(std::string("no memory to share with it: ") + strerror(errno));
    return result;
}

int new_memory() { return checked(memfd_create("davinci-copy", MFD_CLOEXEC)); }
void make_room(int fd, size_t copies) { checked(ftruncate(fd, off_t(copies * shared_bytes()))); }

struct Descriptor {
    int fd;
    ~Descriptor() {
        if (fd >= 0) close(fd);
    }
};

// The memory that a system in another process shares with its board, as this process has it.
class SharedCopy {
public:
    SharedCopy(int fd, uint32_t place) {
        void* p = mmap(nullptr, shared_bytes(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, off_t(place * shared_bytes()));
        checked(p == MAP_FAILED ? -1 : 0);
        memory_ = static_cast<std::byte*>(p);
    }
    ~SharedCopy() { munmap(memory_, shared_bytes()); }
    SharedCopy(const SharedCopy&) = delete;
    SharedCopy& operator=(const SharedCopy&) = delete;

    void begin(const CopyStart& copy) {
        make_copy_block(memory_, copy);
        new (memory_ + ending_at()) Ending;
    }
    CopyBlock& block() const { return *reinterpret_cast<CopyBlock*>(memory_); }
    Ending& ending() const { return *reinterpret_cast<Ending*>(memory_ + ending_at()); }

private:
    std::byte* memory_;
};

// Runs a system on its copy, on this thread; false when it threw, which is then said beside the copy.
bool run_shared(const SharedCopy& copy, const std::function<World::SystemFn()>& find) {
    // The steps come first. At idle priority it gets almost no time beside other programs that keep every core busy.
    setpriority(PRIO_PROCESS, 0, kLastPriority);
    char(&words)[sizeof(Ending::words)] = copy.ending().words;
    try {
        run_on_copy(copy.block(), find(), put_ask);
        return true;
    } catch (const std::exception& e) {
        std::snprintf(words, sizeof(words), "it threw: %s", e.what());
    } catch (...) {
        std::snprintf(words, sizeof(words), "it threw");
    }
    return false;
}

// The board's memory again, for reading only, however the program uses it.
int read_only(int fd) { return checked(open(("/proc/self/fd/" + std::to_string(fd)).c_str(), O_RDONLY | O_CLOEXEC)); }

class ProcessRun final : public AsyncRun {
public:
    ProcessRun(const SharedWorld& world, const std::string& program, const std::string& what, const CopyStart& copy, std::span<const std::byte> code) {
        const Descriptor shared{new_memory()}, board{read_only(world.fd())}, code_file{new_memory()};
        make_room(shared.fd, 1);
        copy_.emplace(shared.fd, 0);
        copy_->begin(copy);
        if (write(code_file.fd, code.data(), code.size()) != ssize_t(code.size())) throw std::runtime_error(std::string("its code could not be written: ") + strerror(errno));
        const int files[] = {board.fd, shared.fd, code_file.fd};
        process_ = ChildProcess::start({program, "--world", world_arg(world.place()), "--parent", std::to_string(getpid()), "--system", what}, files, &how_);
    }
    CopyBlock& block() override { return copy_->block(); }
    bool gone(std::string& why) override {
        if (process_ && !process_->alive()) {
            const std::string ended = exit_text(process_->end()), threw = copy_->ending().threw();
            how_ = threw.empty() ? ended : threw;
            process_.reset();
        }
        if (!process_) why = how_;
        return !process_;
    }
    // It is waited for once it is gone: that takes long for one with much memory.
    bool end() override { return process_ && kill(process_->pid(), SIGKILL) == 0; }
    TypeId type_for(World& board, const TypeDesc& d) override { return bring_type(board, d); }

private:
    std::optional<SharedCopy> copy_;
    std::unique_ptr<ChildProcess> process_;
    std::string how_;
};

} // namespace

std::unique_ptr<AsyncRun> run_in_own_process(const SharedWorld& world, const std::string& program, const std::string& what, const CopyStart& copy, std::span<const std::byte> code) {
    return std::make_unique<ProcessRun>(world, program, what, copy, code);
}

void map_board(const WorldPlace& where) {
    if (const std::string why = check_place(where); !why.empty()) quit("%s", why.c_str());
    void* const place = reinterpret_cast<void*>(where.address);
    if (mmap(place, where.reserve, PROT_READ, MAP_SHARED | MAP_FIXED_NOREPLACE | MAP_NORESERVE, kWorldFd, 0) != place) quit("cannot map the board: %s", strerror(errno));
}

void run_async_process(const ProgramArgs& args, const std::function<World::SystemFn(const std::string& what)>& find) {
    // Ctrl-C, a service's stop and a closed terminal reach every process of the node. The board hears them, and this one ends with it.
    for (const int stop : {SIGINT, SIGTERM, SIGHUP}) signal(stop, SIG_IGN);
    map_board(args.place);
    const SharedCopy copy(kSharedFd, 0);
    begin_program(args);
    std::_Exit(run_shared(copy, [&] { return find(args.system); }) ? 0 : 1);
}

void run_agent_copy(uint32_t place, const std::function<World::SystemFn()>& find) {
    const SharedCopy copy(kCopiesFd, place);
    run_shared(copy, find);
    copy.ending().done.store(true);
}

struct AgentCopies::Memory {
    explicit Memory(int board_fd) : board{board_fd}, copies{new_memory()} {}

    const Descriptor board, copies;
    // How many copies it has room for, and the places that are taken.
    uint32_t room = 0;
    std::set<uint32_t> taken;
};

// One of the agents' own systems, on a thread of the agent process.
class AgentCopies::Run final : public AsyncRun {
public:
    Run(std::shared_ptr<Memory> memory, std::shared_ptr<const bool> process_runs, uint32_t place, const CopyStart& copy)
        : memory_(std::move(memory)), process_runs_(std::move(process_runs)), place_(place), copy_(memory_->copies.fd, place) {
        copy_.begin(copy);
    }
    ~Run() override { memory_->taken.erase(place_); }
    CopyBlock& block() override { return copy_.block(); }
    bool gone(std::string& why) override {
        if (!done()) return !*process_runs_;
        why = copy_.ending().threw();
        return true;
    }
    bool again() const override { return !done(); }
    // The other systems of its process would end with it.
    bool end() override { return false; }
    TypeId type_for(World& board, const TypeDesc& d) override { return bring_type(board, d); }

private:
    bool done() const { return copy_.ending().done.load(); }

    std::shared_ptr<Memory> memory_;
    std::shared_ptr<const bool> process_runs_;
    uint32_t place_;
    SharedCopy copy_;
};

AgentCopies::AgentCopies(const SharedWorld& world) : memory_(std::make_shared<Memory>(read_only(world.fd()))), process_runs_(std::make_shared<bool>(true)) {}

std::array<int, 2> AgentCopies::files() const { return {memory_->board.fd, memory_->copies.fd}; }

std::unique_ptr<AsyncRun> AgentCopies::run(const CopyStart& copy, const std::function<void(uint32_t place)>& ask) {
    uint32_t place = 0;
    while (!memory_->taken.insert(place).second) ++place;
    if (place >= memory_->room) make_room(memory_->copies.fd, ++memory_->room);
    auto run = std::make_unique<Run>(memory_, process_runs_, place, copy);
    ask(place);
    return run;
}

void AgentCopies::ended() {
    *process_runs_ = false;
    process_runs_ = std::make_shared<bool>(true);
}

} // namespace dv::code_process
