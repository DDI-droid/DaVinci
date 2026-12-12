#include "agent/once.hpp"

#include <exception>

#include "agent/api.hpp"
#include "davinci/bytes.hpp"

namespace dv::board_process {

namespace {
thread_local uint64_t t_request = OnceQueue::kReplay;
thread_local std::string* t_out = nullptr;
} // namespace

OnceQueue& OnceQueue::get() {
    static OnceQueue q;
    return q;
}

OnceQueue::Scope::Scope(uint64_t request, std::string* out) : request_(t_request), out_(t_out) {
    t_request = request;
    t_out = out;
}

OnceQueue::Scope::~Scope() {
    t_request = request_;
    t_out = out_;
}

// While a session reloads, what a snippet queued is already in the world: it is not queued again.
void OnceQueue::add(std::function<void(World&)> action) {
    if (t_request == kReplay) return;
    std::lock_guard lock(mu_);
    actions_.push_back({t_request, std::move(action)});
}

void OnceQueue::print(std::string_view text) {
    if (t_out) t_out->append(text);
}

size_t OnceQueue::queued(uint64_t request) {
    std::lock_guard lock(mu_);
    size_t n = 0;
    for (const Action& a : actions_) n += a.request == request;
    return n;
}

void OnceQueue::drop(uint64_t request) {
    std::lock_guard lock(mu_);
    std::erase_if(actions_, [&](const Action& a) { return a.request == request; });
}

std::vector<OnceOutput> OnceQueue::run_all(World& w, const std::function<void(uint64_t)>& running) {
    std::vector<Action> now;
    {
        std::lock_guard lock(mu_);
        now.swap(actions_);
    }
    std::vector<OnceOutput> outputs;
    for (Action& a : now) {
        if (outputs.empty() || outputs.back().request != a.request) outputs.push_back({a.request, {}});
        Scope scope(a.request, &outputs.back().output);
        running(a.request);
        try {
            a.fn(w);
        } catch (const std::exception& e) {
            outputs.back().output += std::string("a once-action threw: ") + e.what() + "\n";
        } catch (...) {
            outputs.back().output += "a once-action threw\n";
        }
        running(0);
    }
    return outputs;
}

std::vector<std::byte> encode(const OnceAnswer& a) {
    Writer out;
    out.var(a.outputs.size());
    for (const OnceOutput& o : a.outputs) {
        out.u64(o.request);
        out.str(o.output);
    }
    out.bytes(a.commands.data(), a.commands.size());
    return std::move(out.buf());
}

bool decode(std::span<const std::byte> b, OnceAnswer& a) {
    Reader r(b.data(), b.size());
    a.outputs.resize(size_t(std::min<uint64_t>(r.var(), r.left())));
    for (OnceOutput& o : a.outputs) {
        o.request = r.u64();
        o.output = r.str();
    }
    std::pair<const std::byte*, size_t> commands = r.bytes();
    if (!r.failed()) a.commands.assign(commands.first, commands.first + commands.second);
    return !r.failed() && r.done();
}

void once(std::function<void(World&)> action) { OnceQueue::get().add(std::move(action)); }

void print(std::string_view text) { OnceQueue::get().print(text); }

} // namespace dv::board_process
