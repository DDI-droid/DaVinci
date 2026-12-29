#include "davinci/lib/loader.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iterator>
#include <limits>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "../copy_block.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/steady.hpp"

namespace dv {

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kLoad = "dv.load";
// What comes in from the threads between two runs of dv.payloads: a stroke costs the step about 3 us, and a picture its way to the GPU.
constexpr size_t kDonePerStep = 500, kBytesPerStep = size_t(32) << 20;
// The threads stop ahead of the steps at this many bytes.
constexpr size_t kBytesAhead = 2 * kBytesPerStep;
// Jobs put in order at a time: a share of all, at least so many.
constexpr size_t kOrderedShare = 16, kLeastOrdered = 64;
// Ordering again takes at most about a tenth of one thread.
constexpr int kBetweenOrders = 10;

// Readers mostly wait for the disk; decoding and compiling take a quarter of the cores each, from 1 to 4.
constexpr unsigned kReaders = 4;
unsigned computing_threads() { return std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u); }

// The job of a payload that was sent, whose file may be looked for at the same time.
Hash128 sent(Hash128 h) { return {h.hi, h.lo}; }

// A rectangle on the board.
struct Area {
    double x0, y0, x1, y1;
    bool operator==(const Area&) const = default;
};

constexpr double kFar = std::numeric_limits<double>::infinity();
// What no entity asks for, or one without a place, is as near as what is in view.
constexpr Area kAnywhere{-kFar, -kFar, kFar, kFar};

double squared_distance(const Area& a, const Area& b) {
    const double x = std::max({0.0, a.x0 - b.x1, b.x0 - a.x1}), y = std::max({0.0, a.y0 - b.y1, b.y0 - a.y1});
    return x * x + y * y;
}

// What each screen shows of the board.
std::vector<Area> views(World& w) {
    std::vector<Area> out;
    w.query<const Screen, const ScreenView>().each([&](Id, const Screen& screen, const ScreenView& shows) {
        const ViewState* v = w.get<ViewState>(shows.view);
        if (!v || !(v->zoom > 0)) return;
        const double x = screen.size.x / 2 / v->zoom, y = screen.size.y / 2 / v->zoom;
        out.push_back({v->camera.x - x, v->camera.y - y, v->camera.x + x, v->camera.y + y});
    });
    return out;
}

} // namespace

// Threads that do the nearest job first, then the one asked for first.
class Loader::Pool {
public:
    explicit Pool(unsigned threads) : size_(threads) {}
    ~Pool() { stop(); }

    // The step's side.
    void ask(Hash128 key, Id entity, Work work);
    bool under_way(Hash128 key) const { return under_way_.contains(key); }
    bool idle() const { return under_way_.empty(); }
    bool hand_over(World& w, const std::vector<Area>& views);
    // As much of what is done as a step has room for, first come first.
    std::vector<Done> take();
    // This one, if it is done and the step has room.
    std::optional<Done> take(Hash128 key);

    void start();
    void ask_to_stop();
    void stop();
    bool stopped() const { return !running_.load(); }

private:
    struct Asked {
        Hash128 key;
        Id entity;
        Work work;
        Area at;
    };
    struct Job {
        uint64_t number = 0;
        std::vector<Area> places;
        Work work;
    };
    struct Result {
        Hash128 key;
        Done done;
    };
    void run();
    void put_in_order(std::unique_lock<std::mutex>& g);
    bool room() const { return taken_ < kDonePerStep && taken_bytes_ < kBytesPerStep; }
    Done take_out(std::list<Result>::iterator at);

    // What was taken since dv.payloads last took what is done.
    size_t taken_ = 0, taken_bytes_ = 0;
    SteadySet<Hash128, Hash128Hash> under_way_;
    std::vector<Asked> asked_;

    std::mutex m_;
    std::condition_variable wake_;
    std::vector<Asked> handed_;
    std::vector<Area> views_;
    std::list<Result> done_;
    SteadyMap<Hash128, std::list<Result>::iterator, Hash128Hash> done_at_;
    size_t done_bytes_ = 0;
    bool stop_ = false;
    // Whether something came or a view moved since the jobs were put in order, and when that may be done again.
    bool moved_ = false;
    Clock::time_point order_again_{};
    // The keys to take next, the nearest last.
    std::vector<Hash128> next_;
    // Touched by the thread that puts them in order, which needs no lock, or under the lock while none does.
    std::unordered_map<Hash128, Job, Hash128Hash> jobs_;
    bool ordering_ = false;
    uint64_t numbered_ = 0;

    const unsigned size_;
    std::vector<std::thread> threads_;
    std::atomic<int> running_{0};
};

void Loader::Pool::ask(Hash128 key, Id entity, Work work) {
    if (!under_way_.insert(key)) work = nullptr;
    asked_.push_back({key, entity, std::move(work), kAnywhere});
}

bool Loader::Pool::hand_over(World& w, const std::vector<Area>& views) {
    const TypeId placed = w.store().find_type(Reflect<WorldPlacement>::name);
    for (Asked& a : asked_)
        if (const auto* at = a.entity && placed != kNoType ? static_cast<const WorldPlacement*>(w.store().get(a.entity, placed)) : nullptr)
            a.at = {at->bmin.x, at->bmin.y, at->bmax.x, at->bmax.y};
    const bool any = !asked_.empty();
    {
        std::lock_guard<std::mutex> g(m_);
        moved_ |= any || views != views_;
        views_ = views;
        handed_.insert(handed_.end(), std::make_move_iterator(asked_.begin()), std::make_move_iterator(asked_.end()));
    }
    asked_.clear();
    if (any) wake_.notify_all();
    return any;
}

// Under the lock.
Loader::Done Loader::Pool::take_out(std::list<Result>::iterator at) {
    Done done = std::move(at->done);
    ++taken_;
    taken_bytes_ += done.bytes;
    done_bytes_ -= done.bytes;
    under_way_.erase(at->key);
    done_at_.erase(at->key);
    done_.erase(at);
    return done;
}

std::vector<Loader::Done> Loader::Pool::take() {
    std::vector<Done> out;
    {
        std::lock_guard<std::mutex> g(m_);
        while (!done_.empty() && room()) out.push_back(take_out(done_.begin()));
    }
    taken_ = taken_bytes_ = 0;
    if (!out.empty()) wake_.notify_all();
    return out;
}

std::optional<Loader::Done> Loader::Pool::take(Hash128 key) {
    if (!room() || !under_way(key)) return std::nullopt;
    std::optional<Done> out;
    {
        std::lock_guard<std::mutex> g(m_);
        const auto* at = done_at_.find(key);
        if (!at) return std::nullopt;
        out = take_out(*at);
    }
    if (out->bytes) wake_.notify_all();
    return out;
}

void Loader::Pool::start() {
    stop();
    stop_ = false;
    for (unsigned n = 0; n < size_; ++n) {
        running_.fetch_add(1);
        threads_.emplace_back([this] { run(); });
    }
}

void Loader::Pool::ask_to_stop() {
    {
        std::lock_guard<std::mutex> g(m_);
        stop_ = true;
    }
    wake_.notify_all();
}

void Loader::Pool::stop() {
    ask_to_stop();
    for (std::thread& t : threads_) t.join();
    threads_.clear();
}

void Loader::Pool::run() {
    std::unique_lock<std::mutex> g(m_);
    for (;;) {
        wake_.wait(g, [&] { return stop_ || (!ordering_ && done_bytes_ < kBytesAhead && (!handed_.empty() || !jobs_.empty())); });
        if (stop_) break;
        if (next_.empty() || (moved_ && Clock::now() >= order_again_)) put_in_order(g);
        if (stop_ || next_.empty()) continue;
        auto job = jobs_.extract(next_.back());
        next_.pop_back();
        g.unlock();
        Done done = job.mapped().work();
        g.lock();
        done_bytes_ += done.bytes;
        done_.push_back({job.key(), std::move(done)});
        done_at_.try_emplace(job.key(), std::prev(done_.end()));
    }
    running_.fetch_sub(1);
}

void Loader::Pool::put_in_order(std::unique_lock<std::mutex>& g) {
    ordering_ = true;
    moved_ = false;
    std::vector<Asked> handed = std::exchange(handed_, {});
    const std::vector<Area> views = views_;
    g.unlock();

    const Clock::time_point began = Clock::now();
    for (Asked& a : handed) {
        // Another place for a job that is done by now is nobody's.
        const auto at = a.work ? jobs_.try_emplace(a.key).first : jobs_.find(a.key);
        if (at == jobs_.end()) continue;
        Job& job = at->second;
        job.places.push_back(a.at);
        if (!a.work) continue;
        job.number = ++numbered_;
        job.work = std::move(a.work);
    }
    using Rank = std::tuple<double, uint64_t, Hash128>;
    const auto before = [](const Rank& a, const Rank& b) { return std::tie(std::get<0>(a), std::get<1>(a)) < std::tie(std::get<0>(b), std::get<1>(b)); };
    std::vector<Rank> ranks;
    ranks.reserve(jobs_.size());
    for (const auto& [key, job] : jobs_) {
        double nearest = views.empty() ? 0 : kFar;
        for (const Area& view : views)
            for (const Area& place : job.places) nearest = std::min(nearest, squared_distance(view, place));
        ranks.push_back({nearest, job.number, key});
    }
    const auto ordered = ranks.begin() + long(std::min(ranks.size(), std::max(kLeastOrdered, ranks.size() / kOrderedShare)));
    std::partial_sort(ranks.begin(), ordered, ranks.end(), before);
    std::vector<Hash128> next;
    for (auto at = ordered; at != ranks.begin();) next.push_back(std::get<Hash128>(*--at));

    g.lock();
    next_ = std::move(next);
    ordering_ = false;
    const Clock::time_point ended = Clock::now();
    order_again_ = ended + kBetweenOrders * (ended - began);
    wake_.notify_all();
}

// dv.load as it runs: the threads of all pools, and the block that says when it last took and handed in something.
class Loader::Run final : public AsyncRun {
public:
    explicit Run(std::shared_ptr<Loader> loader) : loader_(std::move(loader)), block_(new CopyBlock) {
        loader_->block_ = block_.get();
        loader_->hand_over();
        for (Pool* pool : loader_->pools()) pool->start();
    }
    ~Run() override {
        loader_->stop();
        loader_->block_ = nullptr;
    }
    CopyBlock& block() override { return *block_; }
    bool gone(std::string&) override {
        if (block_->stop.load() == Stop::No) return false;
        const std::array<Pool*, 4> pools = loader_->pools();
        for (Pool* pool : pools) pool->ask_to_stop();
        return std::all_of(pools.begin(), pools.end(), [](const Pool* pool) { return pool->stopped(); });
    }
    bool end() override { return false; }

private:
    std::shared_ptr<Loader> loader_;
    std::unique_ptr<CopyBlock> block_;
};

Loader::Loader(World& w)
    : w_(w), reading_(std::make_unique<Pool>(kReaders)), computing_(std::make_unique<Pool>(computing_threads())), compiling_(std::make_unique<Pool>(computing_threads())), encoding_(std::make_unique<Pool>(computing_threads())) {}
Loader::~Loader() = default;

void Loader::install(World& w) {
    if (w.has_system(kLoad)) return;
    auto loader = std::make_shared<Loader>(w);
    w.payloads().loader = loader;
    library_async_system(w, kLoad, [kept = std::weak_ptr<Loader>(loader)](const CopyStart&) -> std::unique_ptr<AsyncRun> {
        std::shared_ptr<Loader> loader = kept.lock();
        return loader ? std::make_unique<Run>(std::move(loader)) : nullptr;
    });
}

void Loader::remove(World& w) {
    w.remove_system(kLoad);
    if (const std::shared_ptr<Loader> loader = std::exchange(w.payloads().loader, nullptr)) loader->stop();
}

void Loader::stop() {
    for (Pool* pool : pools()) pool->ask_to_stop();
    for (Pool* pool : pools()) pool->stop();
}

void Loader::read(Hash128 h, Id entity) {
    reading_->ask(h, entity, [&payloads = std::as_const(w_.payloads()), h]() -> Done {
        std::shared_ptr<const PayloadBytes> bytes;
        std::string error;
        const auto read = [&] {
            bytes = payloads.read_file(h);
            return true;
        };
        worked(read, error);
        return {[h, bytes, error](World& w) {
                    if (!error.empty()) w.report("payload %016llx%016llx can't be read: %s", (unsigned long long)h.hi, (unsigned long long)h.lo, error.c_str());
                    w.payloads().arrive(h, bytes, w.step_number());
                },
                0};
    });
}

void Loader::check(Hash128 h, Work check) { reading_->ask(sent(h), Id{}, std::move(check)); }

bool Loader::reads(Hash128 h) const { return reading_->under_way(h) || reading_->under_way(sent(h)); }

void Loader::compute(Hash128 key, Id entity, Work work) { computing_->ask(key, entity, std::move(work)); }

void Loader::compile(Hash128 key, Id entity, Work work) { compiling_->ask(key, entity, std::move(work)); }

void Loader::encode(Hash128 key, Id entity, Work work) { encoding_->ask(key, entity, std::move(work)); }

bool Loader::idle() const {
    const std::array<Pool*, 4> all = pools();
    return std::all_of(all.begin(), all.end(), [](const Pool* pool) { return pool->idle(); });
}

void Loader::hand_over() {
    if (idle()) return;
    const std::vector<Area> seen = views(w_);
    bool any = false;
    for (Pool* pool : pools()) any |= pool->hand_over(w_, seen);
    if (block_ && any) block_->last_pull.store(w_.step_number());
}

void Loader::step() {
    hand_over();
    for (Pool* pool : pools())
        for (Done& done : pool->take()) finish(done);
}

bool Loader::take(Hash128 h) {
    std::optional<Done> done = reading_->take(h);
    if (done) finish(*done);
    return done.has_value();
}

void Loader::finish(Done& done) {
    done.finish(w_);
    if (block_) block_->last_push.store(w_.step_number());
}

} // namespace dv
