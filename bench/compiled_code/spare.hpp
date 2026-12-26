#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "session.hpp"

namespace {

// The snippets that started: each as written, and all of them as Clang was given them.
struct Good {
    std::vector<Snippet> snippets;
    std::string text, path{kSessionNs};
    void add(const Snippet& s, const Session& session) {
        snippets.push_back(s);
        text += session.text();
        path = session.path();
    }
};

// A new session that knows the board's sources, given to Clang as one text.
std::unique_ptr<Session> fresh_session(const Options& o, const Good& good) {
    auto fresh = std::make_unique<Session>(o);
    if (!good.snippets.empty() && !fresh->declare(good.text, good.path)) fail("the board's sources no longer compile");
    return fresh;
}

// A second session on a thread of its own: it takes in every good snippet, and takes over when the first one breaks.
class Spare {
public:
    explicit Spare(const Options& o) : options_(o), session_(std::make_unique<Session>(o)), thread_([this] { work(); }) {}

    void take(const Snippet& s) {
        add([this, s] {
            if (!session_->declare(s)) fail("the spare session does not take a good snippet");
        });
    }

    // Hands the spare over for the broken session; a third one is made meanwhile.
    std::unique_ptr<Session> take_over(std::unique_ptr<Session> broken, Good good) {
        wait();
        std::unique_ptr<Session> ready = std::move(session_);
        add([this, broken = broken.release(), good = std::move(good)] {
            delete broken;
            session_ = fresh_session(options_, good);
        });
        return ready;
    }

    void wait() {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return jobs_.empty() && !busy_; });
    }

private:
    void add(std::function<void()> job) {
        std::lock_guard lock(mutex_);
        jobs_.push_back(std::move(job));
        changed_.notify_all();
    }

    void work() {
        std::unique_lock lock(mutex_);
        for (;;) {
            changed_.wait(lock, [&] { return !jobs_.empty(); });
            std::function<void()> job = std::move(jobs_.front());
            jobs_.pop_front();
            busy_ = true;
            lock.unlock();
            job();
            lock.lock();
            busy_ = false;
            changed_.notify_all();
        }
    }

    Options options_;
    std::unique_ptr<Session> session_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::function<void()>> jobs_;
    bool busy_ = false;
    std::thread thread_;
};

} // namespace
