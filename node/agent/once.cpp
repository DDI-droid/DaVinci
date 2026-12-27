#include "agent/once.hpp"

#include "agent/api.hpp"
#include "agent/behaviors.hpp"
#include "davinci/framework.hpp"

namespace dv::code_process {

namespace {
thread_local uint64_t t_request = OnceQueue::kReplay;
thread_local std::string* t_out = nullptr;
} // namespace

bool PrintedBefore::news(World& w, const std::string& printed) {
    if (printed.empty() || printed == last_ || w.step_number() < next_step_) return false;
    last_ = printed;
    next_step_ = w.step_number() + uint64_t(steps_per_second(w));
    return true;
}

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

void OnceQueue::add() {
    if (t_request != request_) calls_ = 0;
    request_ = t_request;
    ++calls_;
}

void OnceQueue::print(std::string_view text) {
    if (t_out) t_out->append(text);
}

void once(SystemFn fn) { Behaviors::get().add_once(fn.plain()); }

void print(std::string_view text) { OnceQueue::get().print(text); }

} // namespace dv::code_process
