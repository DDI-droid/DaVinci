#include "agent/once.hpp"

#include <exception>

#include "agent/api.hpp"
#include "davinci/bytes.hpp"

namespace dv::agent {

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

std::vector<std::byte> OnceQueue::run_all(World& w, const std::function<void(uint64_t)>& running) {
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
    Writer out;
    out.var(outputs.size());
    for (const OnceOutput& o : outputs) {
        out.u64(o.request);
        out.str(o.output);
    }
    return std::move(out.buf());
}

std::vector<OnceOutput> decode_once_outputs(std::span<const std::byte> b, bool* ok) {
    Reader r(b.data(), b.size());
    std::vector<OnceOutput> out(size_t(std::min<uint64_t>(r.var(), r.left())));
    for (OnceOutput& o : out) {
        o.request = r.u64();
        o.output = r.str();
    }
    if (ok) *ok = !r.failed() && r.done();
    return out;
}

void once(std::function<void(World&)> action) { OnceQueue::get().add(std::move(action)); }

void print(std::string_view text) { OnceQueue::get().print(text); }

} // namespace dv::agent
