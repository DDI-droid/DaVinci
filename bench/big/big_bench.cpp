// How big a board can be: a main node and an iPad as two programs, each doing what it is told on standard input and printing what it measured.
#include <algorithm>
#include <cmath>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>

#include "board.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/network.hpp"
#include "davinci/net/quic/quic_stack.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/plan.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/save.hpp"
#include "measure.hpp"
#include "show.hpp"

namespace big {
namespace {

using dv::Id;
using dv::Placement;
using dv::World;

constexpr uint64_t kBoardId = 1;
constexpr double kMainHz = 60, kIPadHz = 120;
constexpr std::chrono::seconds kPatience{60};
// A Pencil writes for half a second, then the next stroke.
constexpr int kSamplesASecond = 240, kStrokeSamples = 120;
constexpr double kEraserRadius = 8, kHitRadius = 4;
constexpr double kPanPointsASecond = 6000;
constexpr const char* kUsage =
    "bench_big make DIR handwriting|mixed|centred|photos THINGS MAIN.pem MAIN.key IPAD.pem IPAD.key\n"
    "bench_big main DIR LISTEN MAIN.pem MAIN.key shaders=DIR [snapshot_every=STEPS] [records=N]\n"
    "bench_big ipad DIR ENDPOINT IPAD.pem IPAD.key [ask_again=STEPS] [records=N] [draws=no]\n"
    "bench_big alone DIR shaders=DIR    the iPad's side on a board from the disk, without a main node\n"
    "shaders: the scene's, as the GPU tests hand them on; records: how many a link queues at a time; ask_again: steps until an iPad asks again for a payload that hasn't come\n";

using Words = std::vector<std::string>;

// The value of name=value among the arguments, or nothing.
std::string setting(const Words& args, const std::string& name) {
    for (const std::string& a : args)
        if (a.starts_with(name + "=")) return a.substr(name.size() + 1);
    return {};
}

uint64_t number(const Words& args, const std::string& name) {
    const std::string value = setting(args, name);
    return value.empty() ? 0 : std::stoull(value);
}

struct Identity {
    std::string certificate, key;
};

// The product's limits, or with `records` as many places for records as that, each on a channel of its own.
dv::net::QueueLimits limits(size_t records) {
    dv::net::QueueLimits q = dv::net::default_limits();
    if (!records) return q;
    q.data.records_total = std::max(q.data.records_total, q.data.records_total / q.data.records_per_link * records);
    q.data.records_per_link = q.data.channels_per_kind = records;
    return q;
}

dv::net::QuicConfig quic_config(const Identity& identity, const std::string& listen, size_t records = 0) {
    dv::net::QuicConfig c;
    c.limits = limits(records);
    c.identity.certificate_file = identity.certificate;
    c.identity.key_file = identity.key;
    c.accept_peer = dv::net::Network::peer_hook(!listen.empty());
    if (!listen.empty()) c.listen = {listen};
    return c;
}

dv::net::NetworkConfig network_config(const std::string& main_endpoint) {
    dv::net::NetworkConfig c;
    c.main = main_endpoint.empty();
    c.kind = dv::MachineKind::IPad;
    c.main_endpoint = main_endpoint;
    return c;
}

dv::sync::SyncConfig sync_config(bool main, const Words& args) {
    dv::sync::SyncConfig c;
    c.main = main;
    c.board = main ? kBoardId : 0;
    if (const uint64_t steps = number(args, "ask_again")) c.timing.pull_wait = uint32_t(steps);
    return c;
}

std::string endpoint(const dv::net::QuicStack& stack) { return stack.local_addresses().front() + "#" + stack.key(); }

std::unique_ptr<World> new_world(uint16_t device) {
    std::unique_ptr<World> w = World::create(device);
    dv::register_framework(*w);
    return w;
}

// Lines from standard input, read on a thread of its own, the last one "quit".
class Commands {
public:
    Commands() : thread_([this] {
        std::string line = "quit";
        do {
            if (!std::getline(std::cin, line)) line = "quit";
            const std::lock_guard<std::mutex> g(lock_);
            lines_.push_back(line);
        } while (line != "quit");
    }) {}
    ~Commands() { thread_.join(); }
    std::optional<Words> next() {
        const std::lock_guard<std::mutex> g(lock_);
        if (lines_.empty()) return std::nullopt;
        std::istringstream line(lines_.front());
        lines_.pop_front();
        return Words{std::istream_iterator<std::string>(line), {}};
    }

private:
    std::mutex lock_;
    std::deque<std::string> lines_;
    std::thread thread_;
};

// Work at a steady rate; one that comes late starts the next at once and is not caught up.
class Pace {
public:
    explicit Pace(double hz) : period_(std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1 / hz))) {}
    void wait() {
        next_ = std::max(next_ + period_, Clock::now());
        std::this_thread::sleep_until(next_);
    }

private:
    Clock::duration period_;
    Clock::time_point next_ = Clock::now();
};

// Writes stroke after stroke under a board entity, a few samples each step.
class Writing {
public:
    Writing(World& w, Id board, dv::Vec2d at, double hz) : w_(w), board_(board), at_(at), each_(int(kSamplesASecond / hz)) {}
    ~Writing() { dv::ink::end(w_, stroke_); }
    void step() {
        if (written_ % kStrokeSamples == 0) {
            if (stroke_) dv::ink::end(w_, stroke_);
            Placement place;
            place.pos = {at_.x + 40 * double(written_ / kStrokeSamples % 10), at_.y, 0};
            stroke_ = dv::ink::begin(w_, {}, dv::ink::Pen{1, true, false}, place, board_);
        }
        for (int i = 0; i < each_; ++i, ++written_) {
            const float t = float(written_ % kStrokeSamples) / kStrokeSamples;
            const dv::ink::Sample s{36 * t, 12 * std::sin(20 * t), 0.5f, t * 500, 1, 0.8f, 0};
            dv::ink::add(w_, stroke_, std::span(&s, 1));
        }
    }

private:
    World& w_;
    Id board_, stroke_;
    dv::Vec2d at_;
    int each_, written_ = 0;
};

// Moves things a little every step, as an agent's code does.
class Moving {
public:
    Moving(World& w, const std::vector<Id>& near, size_t n) : w_(w) {
        for (Id id : near)
            if (things_.size() < n && w.alive(id) && w.has<Placement>(id)) things_.emplace_back(id, w.get<Placement>(id)->pos);
    }
    void step() {
        const double turn = double(++steps_) * 0.05;
        for (const auto& [id, from] : things_)
            if (w_.alive(id)) w_.write<Placement>(id)->pos = {from.x + 20 * std::sin(turn), from.y + 20 * std::cos(turn), 0};
    }

private:
    World& w_;
    std::vector<std::pair<Id, dv::Vec3d>> things_;
    uint64_t steps_ = 0;
};

Id board_of(World& w, const Plan& plan) { return w.parent(plan.mark); }

// Of a hundred things on the board this many change: half move, a quarter go, and as many strokes come as go.
void change(World& w, const Plan& plan, double percent) {
    const Id board = board_of(w, plan);
    std::vector<Id> all;
    for (dv::Handle kid : w.kids(board))
        if (kid.id != plan.mark) all.push_back(kid.id);
    Random random{7};
    const size_t n = size_t(double(all.size()) * percent / 100);
    for (size_t i = 0; i < n; ++i) {
        const Id id = all[random.next() % all.size()];
        if (!w.alive(id) || !w.has<Placement>(id)) continue;
        const dv::Vec3d at = w.get<Placement>(id)->pos;
        if (i % 2 == 0) {
            w.write<Placement>(id)->pos.x = at.x + 30;
        } else {
            w.destroy(id);
            write_stroke(w, board, {at.x, at.y}, random);
        }
    }
    print("{\"case\":\"changed\",\"things\":%zu}", n);
}

int make(const Words& args) {
    const std::string dir = args.at(1);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::unique_ptr<World> w = new_world(dv::kNodeDevice);
    dv::net::QuicStack stack(quic_config({args.at(4), args.at(5)}, "127.0.0.1:0"));
    dv::net::Network network(*w, stack, network_config({}));
    dv::board::Library library(*w);
    library.open();
    dv::sync::TreeSync tree_sync(*w, network, sync_config(true, {}));
    Id board;
    {
        const std::unique_ptr<World> ipad = new_world(dv::kLocalDevice);
        dv::net::QuicStack ipad_stack(quic_config({args.at(6), args.at(7)}, {}));
        dv::net::Network ipad_network(*ipad, ipad_stack, network_config(endpoint(stack)));
        dv::sync::TreeSync ipad_sync(*ipad, ipad_network, sync_config(false, {}));
        dv::board::Library ipad_library(*ipad);
        ipad_library.open();
        for (const auto began = Clock::now(); !board; std::this_thread::sleep_for(std::chrono::milliseconds(1))) {
            if (Clock::now() - began > kPatience) throw std::runtime_error("the iPad did not join");
            w->step();
            ipad->step();
            if (ipad_sync.joined()) board = dv::machines::own_board(*ipad);
        }
    }
    const Clock::time_point began = Clock::now();
    const Plan plan = fill(*w, board, args.at(2), std::stoull(args.at(3)), [&] { w->step(); });
    const double filled = ms_since(began);
    // Where the iPad looked last, as its app leaves it.
    dv::ViewState view;
    view.camera = {plan.middle.x, plan.middle.y, 0};
    w->set(w->create(w->parent(board)), view);
    w->step();
    dv::save::Saver saver(*w, dir, kBoardId);
    saver.flush();
    plan.save(dir);
    print("{\"case\":\"made\",\"kind\":\"%s\",\"things\":%zu,\"in_view\":%zu,\"fill_ms\":%.0f,\"save_ms\":%.0f,\"memory_mb\":%.0f,\"payloads\":%zu,\"payload_mb\":%.1f}", plan.kind.c_str(),
          plan.things, plan.in_view, filled, ms_since(began) - filled, memory_mb(), w->payloads().count(), double(w->payloads().bytes()) / 1e6);
    return 0;
}

uint64_t clock_us() { return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count()); }

// Whether the main node has what an iPad made as it joined; it says how long that took.
bool has_own_work(World& w) {
    uint64_t made = 0;
    w.query<const Mark>().each([&](Id, const Mark& m) { made = std::max(made, m.times); });
    if (made < 1000000) return false;
    print("{\"case\":\"own_work\",\"ms\":%.0f}", double(clock_us() - made) / 1000);
    return true;
}

double disk_mb(const std::string& dir) {
    double bytes = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir))
        if (e.is_regular_file()) bytes += double(e.file_size());
    return bytes / 1e6;
}

std::string newest_snapshot(const std::string& dir) {
    std::string newest;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        const std::string name = e.path().filename().string();
        if (name.starts_with("snap-") && name.ends_with(".dvs")) newest = std::max(newest, name);
    }
    return newest;
}

// Set up as node/main.cpp's run_board does it, each part timed.
int run_main(const Words& args) {
    const std::string dir = args.at(1);
    const Plan plan = Plan::load(dir);
    MemoryPeak memory;
    Clock::time_point began = Clock::now();
    const auto lap = [&] {
        const double ms = ms_since(began);
        began = Clock::now();
        return ms;
    };
    const double disk = disk_mb(dir);
    lap();
    dv::save::Loaded loaded = dv::save::load(dir, [] { return World::create(dv::kNodeDevice); });
    if (!loaded.world) throw std::runtime_error("cannot load the board: " + loaded.error);
    World& w = *loaded.world;
    const double load_ms = lap();
    w.set_threads(dv::threads_for_systems());
    w.payloads().backing = dv::save::payload_reader(dir);
    dv::register_framework(w);
    dv::net::QuicStack stack(quic_config({args.at(3), args.at(4)}, args.at(2), number(args, "records")));
    dv::net::Network network(w, stack, network_config({}));
    if (!stack.error().empty() || !network.error().empty()) throw std::runtime_error(stack.error() + network.error());
    lap();
    dv::board::Library library(w);
    library.open();
    const double library_ms = lap();
    dv::save::Config save_config;
    const uint64_t snapshot_every = number(args, "snapshot_every");
    if (snapshot_every) save_config.snapshot_every = snapshot_every;
    dv::save::Saver saver(w, dir, kBoardId, save_config);
    const double saver_ms = lap();
    dv::sync::TreeSync tree_sync(w, network, sync_config(true, args));
    dv::wires::Wires wires(w, network);
    dv::streams::Streams streams(w, network);
    share_scene(w, setting(args, "shaders"));
    const double sync_ms = lap();
    w.step();
    const double step_ms = lap();
    print("{\"case\":\"opened\",\"things\":%zu,\"load_ms\":%.0f,\"library_ms\":%.0f,\"saver_ms\":%.0f,\"sync_ms\":%.0f,\"first_step_ms\":%.1f,\"memory_mb\":%.0f,\"peak_mb\":%.0f,"
          "\"disk_mb\":%.1f}",
          plan.things, load_ms, library_ms, saver_ms, sync_ms, step_ms, memory_mb(), memory.take(), disk);
    print("{\"endpoint\":\"%s\"}", endpoint(stack).c_str());

    const Clock::time_point loading = Clock::now();
    bool loaded_all = false, own_work = false;
    const std::string snapshot = newest_snapshot(dir);
    Clock::time_point snapshot_began = Clock::now();
    const uint64_t snapshot_at = snapshot_every ? w.step_number() + snapshot_every : 0;
    bool snapshot_told = !snapshot_every;
    Series steps;
    double cpu = cpu_seconds();
    Clock::time_point since = Clock::now();
    std::optional<Moving> moving;
    std::optional<Writing> writing;
    Commands commands;
    for (Pace pace(kMainHz);; pace.wait()) {
        if (moving) moving->step();
        if (writing) writing->step();
        const Clock::time_point step = Clock::now();
        w.step();
        steps.add(ms_since(step));
        if (!own_work) own_work = has_own_work(w);
        if (!loaded_all && w.payloads().loader->idle()) {
            print("{\"case\":\"loaded\",\"ms\":%.0f,\"step\":%s,\"memory_mb\":%.0f,\"payloads\":%zu,\"payload_mb\":%.1f}", ms_since(loading), steps.json().c_str(), memory_mb(),
                  w.payloads().count(), double(w.payloads().bytes()) / 1e6);
            steps.clear();
            loaded_all = true;
        }
        if (w.step_number() == snapshot_at) {
            print("{\"case\":\"before_snapshot\",\"step\":%s,\"peak_mb\":%.0f}", steps.json().c_str(), memory.take());
            steps.clear();
            snapshot_began = Clock::now();
        }
        if (!snapshot_told && w.step_number() > snapshot_at && w.step_number() % 30 == 0 && newest_snapshot(dir) != snapshot) {
            print("{\"case\":\"snapshot\",\"ms\":%.0f,\"step\":%s,\"peak_mb\":%.0f,\"snapshot_mb\":%.1f}", ms_since(snapshot_began), steps.json().c_str(), memory.take(),
                  double(std::filesystem::file_size(dir + "/" + newest_snapshot(dir))) / 1e6);
            steps.clear();
            snapshot_told = true;
        }
        const std::optional<Words> command = commands.next();
        if (!command || command->empty()) continue;
        const std::string& what = command->front();
        const double number = command->size() > 1 ? std::atof(command->at(1).c_str()) : 0;
        if (what == "quit") break;
        if (what == "stats") {
            uint64_t sent = 0;
            w.query<const dv::IPad>().each([&](Id ipad, const dv::IPad&) {
                const auto link = stack.link_stats(network.link_of(dv::machines::end_to(w, dv::kMainMachine, ipad)));
                sent += link ? link->bytes_sent : 0;
            });
            print("{\"case\":\"main\",\"during\":\"%s\",\"step\":%s,\"cores\":%.3f,\"memory_mb\":%.0f,\"peak_mb\":%.0f,\"sent_mb\":%.3f,\"sync\":\"%s\"}", command->at(1).c_str(),
                  steps.json().c_str(), (cpu_seconds() - cpu) * 1000 / ms_since(since), memory_mb(), memory.take(), double(sent) / 1e6, tree_sync.describe().c_str());
            steps.clear();
            cpu = cpu_seconds();
            since = Clock::now();
        } else if (what == "move") {
            moving.reset();
            if (number > 0) moving.emplace(w, plan.near, size_t(number));
        } else if (what == "draw") {
            writing.reset();
            if (number > 0) writing.emplace(w, library.root(), plan.middle, kMainHz);
        } else if (what == "change") {
            change(w, plan, number);
        } else if (what == "mark") {
            ++w.write<Mark>(plan.mark)->times;
        }
    }
    writing.reset();
    saver.flush();
    return 0;
}

// Where a view goes: the middle, all of the board, or fast across it.
struct Look {
    std::string at = "normal";
    double moved = 0;
    dv::render::ViewParams next(const Plan& plan) {
        const double fit = std::min(double(kScreen.x), double(kScreen.y)) / std::max(plan.side, 1.0);
        dv::render::ViewParams v{{plan.middle.x, plan.middle.y, 0}, at == "whole" ? float(fit) : 1.f, kScreen, kScreenScale};
        if (at == "pan") {
            moved += kPanPointsASecond / kIPadHz;
            v.camera.x = std::fmod(plan.middle.x + moved, std::max(plan.side, 1.0));
        }
        return v;
    }
};

// What an iPad of the bench is once its world and library stand: it steps, draws and does what the Pencil does.
class IPadSide {
public:
    IPadSide(World& w, dv::board::Library& library, const Plan& plan, bool draws = true) : w_(w), library_(library), plan_(plan), drawn_(!draws) {
        if (!draws) return;
        show_.emplace(w, library.order());
        w_.system_after("dv.scene", kDraws, [this](World&) { draw(); });
    }
    ~IPadSide() {
        if (show_) w_.remove_system(kDraws);
    }
    IPadSide(const IPadSide&) = delete;
    IPadSide& operator=(const IPadSide&) = delete;

    // Whether the last frame had the board in it; always, for one that never draws.
    bool drawn() const { return drawn_; }

    // A step with its frame at the end, as the app has them; how long it took without the frame.
    double step() {
        if (writing_) writing_->step();
        const Clock::time_point began = Clock::now();
        w_.step();
        steps_.add(ms_since(began) - drawing_ms_);
        return ms_since(began) - drawing_ms_;
    }

    void stats(const std::string& during, const std::string& network = {}) {
        print("{\"case\":\"ipad\",\"during\":\"%s\",\"step\":%s,\"frame_cpu\":%s,\"frame_gpu\":%s,\"memory_mb\":%.0f,\"peak_mb\":%.0f,\"gpu_mb\":%.0f%s}", during.c_str(),
              steps_.json().c_str(), frames_.json().c_str(), gpu_.json().c_str(), memory_mb(), memory_.take(), show_ ? show_->gpu_mb() : 0, network.c_str());
        steps_.clear();
        frames_.clear();
        gpu_.clear();
    }

    // Everything but what needs the network.
    void does(const Words& command) {
        const std::string& what = command.front();
        const int number = command.size() > 1 ? std::atoi(command[1].c_str()) : 0;
        if (what == "look") look_ = {command.at(1), 0};
        else if (what == "hit") hit(number);
        else if (what == "erase") erase(number);
        else if (what == "cut") cut();
        else if (what == "draw") {
            writing_.reset();
            if (number) writing_.emplace(w_, board_of(w_, plan_), plan_.middle, kIPadHz);
        }
    }

private:
    static constexpr const char* kDraws = "dv.render";

    void draw() {
        const Clock::time_point began = Clock::now();
        const Frame f = show_->frame(look_.next(plan_), std::chrono::duration<double>(began.time_since_epoch()).count());
        frames_.add(f.cpu_ms);
        gpu_.add(f.gpu_ms);
        if (!f.problem.empty() && f.problem != problem_) print("{\"case\":\"problem\",\"ms\":%.0f,\"why\":\"%s\"}", ms_since(began_), f.problem.c_str());
        problem_ = f.problem;
        drawn_ = f.drawn;
        frame_ms_ = f.cpu_ms;
        drawing_ms_ = ms_since(began);
    }

    dv::Vec2d near_the_middle() { return {plan_.middle.x + random_.between(-300, 300), plan_.middle.y + random_.between(-300, 300)}; }

    void hit(int n) {
        Series took;
        size_t found = 0;
        for (int i = 0; i < n; ++i) {
            const dv::Vec2d at = near_the_middle();
            const Clock::time_point began = Clock::now();
            found += !library_.picking().at(at, w_.board_step(), dv::input::Source::Pencil, kHitRadius).empty();
            took.add(ms_since(began));
        }
        print("{\"case\":\"hit\",\"found\":%zu,\"hit\":%s}", found, took.json().c_str());
    }

    // The object eraser's work on one stroke, the step and the frame after it, and the next hit test.
    void erase(int n) {
        Series touching, step, frame, hit;
        size_t gone = 0;
        for (int i = 0; i < n; ++i) {
            const dv::Vec2d at = near_the_middle();
            Clock::time_point began = Clock::now();
            const std::vector<dv::Handle> touched = library_.picking().touching(at, {at.x + 10, at.y}, w_.board_step(), kEraserRadius);
            touching.add(ms_since(began));
            if (touched.empty()) continue;
            gone += w_.destroy(touched.front());
            step.add(this->step());
            frame.add(frame_ms_);
            w_.destroy(plan_.near.at(size_t(i)));
            this->step();
            began = Clock::now();
            library_.picking().at(at, w_.board_step(), dv::input::Source::Pencil, kHitRadius);
            hit.add(ms_since(began));
        }
        print("{\"case\":\"erase\",\"gone\":%zu,\"touching\":%s,\"step\":%s,\"frame_cpu\":%s,\"next_hit\":%s}", gone, touching.json().c_str(), step.json().c_str(), frame.json().c_str(),
              hit.json().c_str());
    }

    // The partial eraser cuts through one stroke, whose samples may have to come from the main node first.
    void cut() {
        Id stroke;
        for (Id id : plan_.near)
            if (!stroke && w_.alive(id) && w_.has<dv::ink::Stroke>(id)) stroke = id;
        const Clock::time_point began = Clock::now();
        double took = 0;
        bool done = false;
        while (!done && Clock::now() - began < kPatience) {
            const Clock::time_point call = Clock::now();
            done = dv::ink::cut(w_, stroke, {20, -50}, {20, 50}, 2);
            took = ms_since(call);
            if (!done) step();
        }
        print("{\"case\":\"cut\",\"done\":%d,\"after_ms\":%.1f,\"cut_ms\":%.3f}", int(done), ms_since(began), took);
    }

    World& w_;
    dv::board::Library& library_;
    const Plan& plan_;
    MemoryPeak memory_;
    std::optional<Show> show_;
    std::optional<Writing> writing_;
    Look look_;
    Random random_{11};
    Series steps_, frames_, gpu_;
    // The last frame: its CPU time, and all of the step it took.
    double frame_ms_ = 0, drawing_ms_ = 0;
    bool drawn_;
    std::string problem_;
    const Clock::time_point began_ = Clock::now();
};

// What a joining iPad still lacks: its first view, then everything; it notes how far that is, ever less often.
class Arriving {
public:
    explicit Arriving(const Plan& plan) : plan_(plan), view_(plan.near.begin(), plan.near.begin() + long(plan.in_view)) {}

    // After each frame, which had the board in it or not; true once everything is there.
    bool look(World& w, const dv::sync::TreeSync& sync, bool drawn, Clock::time_point dialled) {
        if (ms_since(dialled) >= next_note_) note(w, sync, ms_since(dialled));
        if (!sync.joined()) return false;
        const Id board = dv::machines::own_board(w);
        if (joined_ < 0) {
            print("{\"case\":\"joined\",\"ms\":%.0f}", joined_ = ms_since(dialled));
            w.set(w.create(board), Mark{clock_us()});
            next_note_ = 0;
        }
        if (pictured_ < 0) wait_for_shaders(w, board, dialled);
        if (drawn && pictured_ < 0) print("{\"case\":\"picture\",\"ms\":%.0f,\"shaders_ms\":[%s]}", pictured_ = ms_since(dialled), shaders_ms_.c_str());
        std::erase_if(view_, [&](Id id) {
            const bool here = shows(w, id);
            if (here) (w.has<dv::image::Image>(id) ? images_ms_ : w.has<dv::text::Text>(id) ? texts_ms_ : strokes_ms_) = ms_since(dialled);
            return here;
        });
        if (view_.empty() && drawn && shown_ < 0)
            print("{\"case\":\"view\",\"ms\":%.0f,\"strokes_ms\":%.0f,\"texts_ms\":%.0f,\"images_ms\":%.0f}", shown_ = ms_since(dialled), strokes_ms_, texts_ms_, images_ms_);
        if (!board || w.kids(board).size() < plan_.kids) return false;
        if (!asked_) {
            asked_ = true;
            w.query<const dv::image::Image>().each([&](Id, const dv::image::Image& i) { images_.push_back(i.encoded); });
        }
        std::erase_if(images_, [&](dv::Hash128 h) { return w.payloads().has(h); });
        if (shown_ < 0 || !images_.empty() || sync.held() || sync.wanted()) return false;
        note(w, sync, ms_since(dialled));
        print("{\"case\":\"all\",\"ms\":%.0f,\"payload_mb\":%.1f}", ms_since(dialled), double(sync.payload_bytes()) / 1e6);
        return true;
    }

private:
    // Bytes that arrived more than once show as more arrived than are here.
    void note(World& w, const dv::sync::TreeSync& sync, double ms) {
        next_note_ = ms * 1.1 + 50;
        print("{\"case\":\"arriving\",\"ms\":%.0f,\"arrived_mb\":%.2f,\"here_mb\":%.2f,\"here\":%zu,\"wanted\":%zu,\"asks\":%llu,\"held\":%zu,\"view_left\":%zu,\"images_left\":%zu}", ms,
              double(sync.payload_bytes()) / 1e6, double(w.payloads().bytes()) / 1e6, w.payloads().count(), sync.wanted(), (unsigned long long)sync.asks(), sync.held(), view_.size(),
              images_.size());
    }
    // When each of the scene's shaders came, its records and then the code they name.
    void wait_for_shaders(World& w, Id board, Clock::time_point dialled) {
        const auto* scene = board ? w.get<dv::render::SceneShaders>(board) : nullptr;
        if (!scene) return;
        if (!named_) {
            named_ = true;
            shaders_ = {scene->cull, scene->draw};
            shaders_.insert(shaders_.end(), std::begin(scene->msl), std::end(scene->msl));
        }
        std::erase_if(shaders_, [&](dv::Hash128 h) {
            const bool here = w.payloads().has(h);
            if (here) shaders_ms_ += (shaders_ms_.empty() ? "" : ",") + std::to_string(int(ms_since(dialled)));
            return here;
        });
    }
    static bool shows(World& w, Id id) {
        if (!w.alive(id) || !w.has<dv::WorldPlacement>(id)) return false;
        if (const auto* s = w.get<dv::ink::Stroke>(id)) return w.payloads().has(s->outline);
        if (const auto* t = w.get<dv::text::Text>(id)) return w.payloads().has(t->layout) && w.payloads().has(t->font);
        if (const auto* i = w.get<dv::image::Image>(id)) return w.payloads().has(i->encoded);
        return true;
    }

    const Plan& plan_;
    std::vector<Id> view_;
    std::vector<dv::Hash128> images_, shaders_;
    std::string shaders_ms_;
    double joined_ = -1, pictured_ = -1, shown_ = -1, next_note_ = 0;
    // When the last of each in the view came.
    double strokes_ms_ = 0, texts_ms_ = 0, images_ms_ = 0;
    bool named_ = false, asked_ = false;
};

int run_ipad(const Words& args) {
    const Plan plan = Plan::load(args.at(1));
    const Clock::time_point dialled = Clock::now();
    const std::unique_ptr<World> w = new_world(dv::kLocalDevice);
    dv::net::QuicStack stack(quic_config({args.at(3), args.at(4)}, {}, number(args, "records")));
    dv::net::Network network(*w, stack, network_config(args.at(2)));
    dv::sync::TreeSync tree_sync(*w, network, sync_config(false, args));
    dv::wires::Wires wires(*w, network);
    dv::board::Library library(*w);
    library.open();
    IPadSide ipad(*w, library, plan, setting(args, "draws") != "no");
    Arriving arriving(plan);
    bool here = false;
    uint64_t returns_with = 0;
    Clock::time_point back = Clock::now();
    Commands commands;
    for (Pace pace(kIPadHz);; pace.wait()) {
        ipad.step();
        if (!here) here = arriving.look(*w, tree_sync, ipad.drawn(), dialled);
        if (returns_with) {
            const Mark* mark = w->get<Mark>(plan.mark);
            if (mark && mark->times >= returns_with && tree_sync.joined() && !tree_sync.held() && !tree_sync.wanted()) {
                print("{\"case\":\"back\",\"ms\":%.0f,\"payload_mb\":%.2f}", ms_since(back), double(tree_sync.payload_bytes()) / 1e6);
                returns_with = 0;
            }
        }
        const std::optional<Words> command = commands.next();
        if (!command || command->empty()) continue;
        const std::string& what = command->front();
        if (what == "quit") return 0;
        if (what == "stats") {
            const auto link = stack.link_stats(network.main_link());
            ipad.stats(command->at(1), ",\"held\":" + std::to_string(tree_sync.held()) + ",\"wanted\":" + std::to_string(tree_sync.wanted()) +
                                           ",\"sent_mb\":" + std::to_string(link ? double(link->bytes_sent) / 1e6 : 0) + ",\"sync\":\"" + tree_sync.describe() + "\"");
        } else if (what == "drop") {
            stack.pause();
        } else if (what == "back") {
            returns_with = std::stoull(command->at(1));
            back = Clock::now();
            stack.unpause();
        } else ipad.does(*command);
    }
}

int run_alone(const Words& args) {
    const std::string dir = args.at(1);
    const Plan plan = Plan::load(dir);
    dv::save::Loaded loaded = dv::save::load(dir, [] { return World::create(dv::kNodeDevice); });
    if (!loaded.world) throw std::runtime_error("cannot load the board: " + loaded.error);
    World& w = *loaded.world;
    w.payloads().backing = dv::save::payload_reader(dir);
    dv::register_framework(w);
    dv::board::Library library(w);
    library.open();
    // In this world's own tree, where a Pencil's strokes are shaped.
    w.set_parent(board_of(w, plan), library.root());
    w.step();
    share_scene(w, setting(args, "shaders"));
    IPadSide ipad(w, library, plan);
    for (Pace pace(kIPadHz);; pace.wait()) {
        ipad.step();
        if (w.payloads().loader->idle()) break;
    }
    ipad.step();
    ipad.stats("loading");
    Commands commands;
    for (Pace pace(kIPadHz);; pace.wait()) {
        ipad.step();
        const std::optional<Words> command = commands.next();
        if (!command || command->empty()) continue;
        if (command->front() == "quit") return 0;
        if (command->front() == "stats") ipad.stats(command->at(1));
        else ipad.does(*command);
    }
}

} // namespace
} // namespace big

int main(int argc, char** argv) {
    const big::Words args(argv + 1, argv + argc);
    const std::string what = args.empty() ? std::string() : args.front();
    try {
        if (what == "make") return big::make(args);
        if (what == "main") return big::run_main(args);
        if (what == "ipad") return big::run_ipad(args);
        if (what == "alone") return big::run_alone(args);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "bench_big: %s\n", e.what());
        return 1;
    }
    std::fputs(big::kUsage, stderr);
    return 2;
}
