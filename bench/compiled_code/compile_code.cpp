// The process that compiles agents' C++. Clang-REPL only parses and makes code here; there is no JIT, so no snippet can run.
#include <malloc.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#include <map>

#include "other_threads.hpp"
#include "session.hpp"
#include "spare.hpp"
#include "try_first.hpp"

namespace {

After after_named(const std::string& name) {
    static const std::map<std::string, After> all = {{"nothing", After::Nothing}, {"undo", After::Undo},   {"mend", After::Mend},  {"renew", After::Renew},
                                                     {"parse_first", After::ParseFirst}, {"child", After::Child}, {"spare", After::Spare}};
    auto it = all.find(name);
    if (it == all.end()) fail("compile_code: no way called " + name);
    return it->second;
}

Options parse_options(int argc, char** argv) {
    Options o;
    o.engine.resource_dir = DV_CLANG_RESOURCE_DIR;
    o.engine.include_dirs = {DV_CORE_INCLUDE_DIR, DV_NODE_INCLUDE_DIR, DV_BENCH_INCLUDE_DIR};
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--object") o.object = true;
        else if (a == "--library") o.library = true;
        else if (a == "--once") o.once = true;
        else if (a == "--lean") o.once = o.lean = true;
        else if (a == "--other-machine") o.other_machine = true;
        else if (a == "--clang") o.clang.push_back(argv[++i]);
        else if (a == "--exports") o.exports.push_back(argv[++i]);
        else if (a == "--after") o.after = after_named(argv[++i]);
        else if (a == "--others") o.others = true;
        else if (a == "--keep-files") o.keep_files = true;
        else if (a == "--deadline") o.deadline = std::atoi(argv[++i]);
        else fail("compile_code: unknown argument " + a);
    }
    std::string scratch = "/dev/shm/dv-link-XXXXXX";
    if (!mkdtemp(scratch.data())) fail("cannot make a scratch folder");
    o.scratch = scratch;
    return o;
}

// The board's compiler: one session, what its snippets may use, and what happens after one that fails.
class Server {
public:
    explicit Server(const Options& o) : options_(o), names_(o.exports), session_(std::make_unique<Session>(o)), first_(o.deadline, o.keep_files) {
        if (o.after == After::Spare) spare_ = std::make_unique<Spare>(o);
    }

    CompiledCode compile(const Snippet& s, uint64_t received) {
        last_ = s;
        CompiledCode c;
        c.ok = true;
        if (options_.after == After::ParseFirst) c = in_child(s, [&] { return session_->try_out(s, received); });
        if (options_.after == After::Child) c = in_child(s, [&] { return session_->compile(s, names_, received); });
        else if (c.ok) c = session_->compile(s, names_, received);
        damaged_ = c.damaged;
        defines_.strong = c.strong;
        defines_.weak = c.weak;
        return c;
    }

    // Makes the session usable again; called once the answer about the failed snippet is out.
    void recover() {
        if (!damaged_) return;
        damaged_ = false;
        switch (options_.after) {
        case After::Undo: session_->undo(); break;
        case After::Mend: session_->mend(); break;
        case After::Renew:
        case After::ParseFirst:
            session_.reset();
            session_ = fresh_session(options_, good_);
            break;
        case After::Spare: session_ = spare_->take_over(std::move(session_), good_); break;
        case After::Nothing:
        case After::Child: break;
        }
    }

    // Later snippets may use the last one only if its code has started.
    void started(bool ok) {
        if (ok) {
            if (options_.after == After::Child) declare(last_);
            keep(last_, defines_);
        } else if (options_.after != After::Child) {
            damaged_ = true;
            recover();
        }
    }

    // A snippet compiled before this process began.
    void take(const CompiledCode& c) {
        Snippet s{c.number, c.source};
        declare(s);
        keep(s, c);
    }

    void wait_until_idle() {
        if (spare_) spare_->wait();
    }

    // A fresh session beside the old one takes the board's sources in, one by one or at once, and replaces it.
    void renew(bool at_once, Writer& out) {
        Memory before = memory_now();
        uint64_t from = now_ns();
        auto fresh = std::make_unique<Session>(options_);
        uint64_t made = now_ns();
        bool taken = !at_once || fresh->declare(good_.text, good_.path);
        if (!at_once)
            for (const Snippet& s : good_.snippets) taken = taken && fresh->declare(s);
        if (!taken) fail("a snippet that compiled before no longer does");
        uint64_t ready = now_ns();
        Memory both = memory_now();
        session_ = std::move(fresh);
        malloc_trim(0);
        out.u64(made - from);
        out.u64(ready - from);
        out.put(before);
        out.put(both);
        out.put(memory_now());
    }

private:
    template <class F> CompiledCode in_child(const Snippet& s, F&& compile) {
        return first_.run(s.number, [&](const auto& answer) {
            session_->when_too_many_errors([&](const std::string& messages) {
                CompiledCode c;
                c.diagnostics = messages;
                answer(c);
            });
            return compile();
        });
    }
    void declare(const Snippet& s) {
        if (!session_->declare(s)) fail("the session does not take a good snippet");
    }
    void keep(const Snippet& s, const CompiledCode& defines) {
        names_.add(defines);
        good_.add(s, *session_);
        if (spare_) spare_->take(s);
    }

    Options options_;
    Names names_;
    std::unique_ptr<Session> session_;
    TryFirst first_;
    std::unique_ptr<Spare> spare_;
    Good good_;
    Snippet last_;
    CompiledCode defines_;
    bool damaged_ = false;
};

// Memory of this process that has nothing to do with compiling, such as agents' copies of a board; a forked child gets it too, or not.
void fill(size_t bytes, bool forked) {
    if (!bytes) return;
    void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) fail("no memory");
    if (!forked) madvise(p, bytes, MADV_DONTFORK);
    std::memset(p, 1, bytes);
}

} // namespace

int main(int argc, char** argv) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    init_targets();
    Options options = parse_options(argc, argv);
    Server server(options);
    std::unique_ptr<OtherThreads> others;
    if (options.others) others = std::make_unique<OtherThreads>();
    Writer ready;
    ready.put(memory_now());
    ready.u64(now_ns());
    send_frame(kSocketFd, kReady, ready.buf());

    Frame f;
    while (recv_frame(kSocketFd, f)) {
        uint64_t received = now_ns();
        Reader r(f.body);
        Writer out;
        if (f.kind == kCompile) {
            uint32_t number = r.u32();
            put_with_names(out, server.compile({number, r.str()}, received));
        } else if (f.kind == kStarted) {
            server.started(r.u32() != 0);
        } else if (f.kind == kTake) {
            for (uint64_t n = r.var(); n; --n) server.take(get_with_names(r));
        } else if (f.kind == kIdle) {
            server.wait_until_idle();
        } else if (f.kind == kFill) {
            uint64_t bytes = r.u64();
            fill(bytes, r.u32() != 0);
        } else if (f.kind == kOthers) {
            out.put(others->seen());
        } else if (f.kind == kRenew) {
            server.renew(r.u32() != 0, out);
        } else if (f.kind == kCombine) {
            // Every object in one library, for a restart.
            std::vector<Bytes> parts(size_t(r.var()));
            std::vector<const Bytes*> all;
            for (Bytes& b : parts) {
                b = get_bytes(r);
                all.push_back(&b);
            }
            uint64_t from = now_ns();
            std::string error;
            put_bytes(out, link(all, options.scratch, &error));
            out.u64(now_ns() - from);
            out.str(error);
        } else if (f.kind == kMemory) {
            out.put(memory_now());
        }
        send_frame(kSocketFd, f.kind, out.buf());
        server.recover();
    }
    rmdir(options.scratch.c_str());
    std::_Exit(0);
}
