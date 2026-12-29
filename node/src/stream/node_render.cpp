#include "node_render.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <utility>

#include "davinci/lib/machines.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/payloads.hpp"
#include "davinci/process/hook.hpp"
#include "davinci/render/description.hpp"

namespace dv::stream {

namespace {

constexpr const char* kSystem = "dv.render";

// The way into one of this node's streams.
class ToStream final : public Records {
public:
    explicit ToStream(streams::Producer to) : to_(std::move(to)) {}

    bool put(std::vector<std::byte> record, uint64_t step, bool begins) override {
        const auto bytes = std::make_shared<const std::vector<std::byte>>(std::move(record));
        return to_.put({std::make_shared<const net::Buffer>(bytes, *bytes), step, begins, true});
    }
    bool ready() const override { return to_.ready(); }
    bool beginning_wanted() const override { return to_.beginning_wanted(); }
    // A reader that loses a record of an Ordered stream waits for a beginning, so none is missed for good.
    std::vector<uint64_t> lost() override { return {}; }

private:
    streams::Producer to_;
};

bool by_program(RenderMethod m) { return m == RenderMethod::Process || m == RenderMethod::VulkanHook; }

// Whether a view shows the entity; one without bounds is as large as the program's window.
bool seen(World& w, const std::vector<View>& all, Id id, Vec2 window) {
    const WorldPlacement* at = w.get<WorldPlacement>(id);
    if (!at) return false;
    const Bounds whole{{}, {window.x, window.y, 0}};
    const WorldPlacement covers = w.has<Bounds>(id) ? *at : compose(*at, Placement{}, &whole);
    return std::any_of(all.begin(), all.end(), [&](const View& v) { return v.shows(machines::machine_of(w, id), covers); });
}

// The most pictures a second that an iPad with one of the entities can show, or as many as any while none is connected.
float shown_rate(World& w, const std::vector<View>& all, const std::vector<Id>& by) {
    float most = 0;
    w.query<const Screen>().each([&](Id part, const Screen& screen) {
        const Id iPad = machines::machine_of(w, part);
        const bool connected = std::any_of(all.begin(), all.end(), [&](const View& v) { return v.tree == iPad; });
        if (connected && std::any_of(by.begin(), by.end(), [&](Id id) { return machines::machine_of(w, id) == iPad; })) most = std::max(most, screen.refresh_hz);
    });
    return most > 0 ? most : ProgramPictures::Show{}.rate;
}

std::string ended(const process::ProcessState& state) {
    if (state.why[0]) return "its program doesn't run: " + std::string(state.why);
    if (state.signal) return "its program was ended by signal " + std::to_string(state.signal);
    return "its program ended with exit code " + std::to_string(state.exit_code);
}

RenderFailure no_picture(const std::string& why) {
    RenderFailure f;
    std::strncpy(f.why, why.c_str(), sizeof(f.why) - 1);
    return f;
}

} // namespace

NodeRender::NodeRender(World& w, const order::Index& order, streams::Streams& streams, std::string shaders, Hash128 scene_cull, Hash128 scene_draw,
                       ProgramPictures& programs)
    : w_(w), order_(order), streams_(streams), shaders_(std::move(shaders)), scene_cull_(scene_cull), scene_draw_(scene_draw), programs_(programs), missed_(w) {
    library_system(w_, kSystem, [this](World&) { step(); });
}

NodeRender::~NodeRender() { w_.remove_system(kSystem); }

std::unique_ptr<Records> NodeRender::into(Id stream) { return std::make_unique<ToStream>(streams_.producer(stream)); }

void NodeRender::step() {
    const std::vector<Id> here = drawn_on_node(w_);
    if (!here.empty() && !std::exchange(asked_, true)) opening_ = std::async(std::launch::async, open_gpu, shaders_);
    if (opening_.valid() && opening_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) begin();
    tell(here, follow_programs());
    if (missed_(w_) && pictures_) pictures_->look_again();
    if (pictures_) pictures_->render();
}

void NodeRender::begin() {
    gpu_ = opening_.get();
    if (gpu_->passes) {
        PicturesConfig config;
        config.device = gpu_->device.get();
        config.encoders = gpu_->encoders.get();
        config.passes = std::move(gpu_->passes);
        config.scene_cull = scene_cull_;
        config.scene_draw = scene_draw_;
        config.open_stream = [this](World& w, Id id) { return into(w.get<StreamSink>(id)->stream); };
        pictures_ = std::make_unique<Pictures>(w_, order_, std::move(config));
    }
    if (const std::string& problem = pictures_ ? gpu_->no_video : gpu_->why; !problem.empty()) w_.report("%s", problem.c_str());
}

// Has the streams sent that show a program, and gives why the others don't.
NodeRender::Reasons NodeRender::follow_programs() {
    Reasons out;
    std::map<uint64_t, std::vector<Id>> shown;
    w_.query<const RenderOn>().each([&](Id id, const RenderOn& on) {
        if (!by_program(on.method)) return;
        if (std::string why = unshown(id, on.method == RenderMethod::VulkanHook); !why.empty()) out[id.v] = std::move(why);
        else if (const Id stream = w_.get<StreamSink>(id)->stream; machines::in_own_tree(w_, stream)) shown[stream.v].push_back(id);
    });
    const std::vector<View> all = shown.empty() ? std::vector<View>() : views(w_);
    std::map<uint64_t, ProgramPictures::Show> shows;
    std::unordered_map<uint64_t, Id> followed;
    for (const auto& [stream, by] : shown) {
        const auto was = followed_.find(stream);
        const Id first = followed[stream] = made_for(by, was == followed_.end() ? Id{} : was->second);
        ProgramPictures::Show& show = shows[stream];
        show.from = {w_.parent(Id(stream)), w_.get<RenderOn>(first)->method == RenderMethod::VulkanHook};
        show.settings = settings_of(w_, first);
        if (const Bounds* b = w_.get<Bounds>(first)) {
            show.min = {b->min.x, b->min.y};
            show.max = {b->max.x, b->max.y};
        }
        show.rate = shown_rate(w_, all, by);
        const Vec2 window = programs_.size(show.from).value_or(Vec2{});
        show.seen = show.settings.unseen ? !all.empty() : std::any_of(by.begin(), by.end(), [&](Id id) { return seen(w_, all, id, window); });
    }
    followed_ = std::move(followed);
    programs_.follow(shows, steps_per_second(w_), w_.step_number(), [this](Id stream) { return into(stream); });
    for (const std::string& problem : programs_.problems()) w_.report("%s", problem.c_str());
    for (const auto& [stream, by] : shown)
        if (const std::string why = programs_.failure(stream); !why.empty())
            for (const Id id : by) out[id.v] = why;
    return out;
}

// Read once for each launch spec; nothing while its payload isn't here.
const NodeRender::Sends* NodeRender::sends(Hash128 launch) {
    if (const auto known = launches_.find(launch); known != launches_.end()) return &known->second;
    const PayloadBytes* bytes = w_.payloads().held(launch, w_.step_number());
    const auto spec = bytes ? process::launch_spec(*bytes) : std::nullopt;
    if (!spec) return nullptr;
    const auto is_hook = [](const process::Channel& c) { return c.name == process::hook::kChannelName; };
    return &(launches_[launch] = {spec->display.width > 0, std::any_of(spec->channels.begin(), spec->channels.end(), is_hook)});
}

// Why an entity that this node is to draw has no picture, or nothing; without a GPU no wire helps.
std::string NodeRender::undrawn(Id id) const {
    if (gpu_ && !pictures_) return gpu_->why;
    if (pictures_ && !pictures_->stopped().empty()) return pictures_->stopped();
    if (const char* why = unwired(w_, id)) return why;
    return pictures_ ? pictures_->failure(id) : std::string();
}

// Why an entity shows no picture of a program, as far as the board tells it.
std::string NodeRender::unshown(Id id, bool hook) {
    const StreamSink* sink = w_.get<StreamSink>(id);
    if (!sink) return "its picture is a program's, but it has no StreamSink, so none comes: create an entity with a StreamSource under the program, and name it in a StreamSink here";
    if (!w_.has<StreamSource>(sink->stream)) return kNoSource;
    // Another node runs that program, and says it.
    if (!machines::in_own_tree(w_, sink->stream)) return {};
    const Id program = w_.parent(sink->stream);
    const auto* asked = w_.get<process::DaVinciProcess>(program);
    if (!asked) return "its picture is a program's, but the stream its StreamSink names is under none: its StreamSource has to be on a child of the program";
    const auto* state = w_.get<process::ProcessState>(program);
    if (!state && asked->wanted != process::Wanted::Running) return "its program has not been started";
    if (state && state->doing == process::Doing::Ended) return ended(*state);
    const Sends* has = sends(asked->launch);
    if (has && hook && !has->hook) return "its program's launch spec has no Vulkan hook, which would take its pictures";
    if (has && !hook && !has->window) return "its program's launch spec has no display, so it shows no window: give it a size";
    return {};
}

// Why an entity gets no picture is said on it once, and taken off when that no longer holds; why its description failed stays.
void NodeRender::tell(const std::vector<Id>& here, Reasons now) {
    for (const Id id : here)
        if (std::string why = undrawn(id); !why.empty()) now[id.v] = std::move(why);
    for (const auto& [id, why] : told_) {
        const RenderFailure* stands = now.contains(id) || !w_.alive(Id(id)) ? nullptr : w_.get<RenderFailure>(Id(id));
        if (stands && !stands->description) w_.remove<RenderFailure>(Id(id));
    }
    for (const auto& [id, why] : now)
        if (const auto told = told_.find(id); told == told_.end() || told->second != why) w_.set(Id(id), no_picture(why));
    told_ = std::move(now);
}

} // namespace dv::stream
