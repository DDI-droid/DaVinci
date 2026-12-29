#include "davinci/process/keeper.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>

#include "davinci/process/display.hpp"
#include "davinci/process/hook.hpp"
#include "python/handover.hpp"

namespace dv::process {

namespace {

// By which wlroots knows the GPU it is to draw with.
constexpr const char* kGpuVar = "WLR_RENDER_DRM_DEVICE=";

// Whether a program that was launched so is as asked: its display takes another size while it runs.
bool as_asked(const LaunchSpec& launched, LaunchSpec asked) {
    if (launched.display.width && asked.display.width) asked.display = launched.display;
    return launched == asked;
}

} // namespace

Keeper::Keeper(SupervisorSettings settings, bool connects, const Windows& windows)
    : settings_(std::move(settings)), connects_(connects), frames_(windows.frames), find_gpu_(windows.gpu), wake_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)), thread_([this] { keep(); }) {}

Keeper::~Keeper() {
    {
        const std::lock_guard lock(mutex_);
        closing_ = true;
    }
    ::eventfd_write(wake_.get(), 1);
    thread_.join();
}

void Keeper::ask(Id program, Wish wish) {
    {
        const std::lock_guard lock(mutex_);
        wishes_.push_back({program, std::move(wish)});
    }
    ::eventfd_write(wake_.get(), 1);
}

News Keeper::news() {
    const std::lock_guard lock(mutex_);
    return std::exchange(news_, {});
}

void Keeper::keep() {
    // Programs that outlived a crash of the board process are stopped now, not at the first launch.
    open(nullptr);
    std::vector<Event> events;
    for (;;) {
        std::vector<std::pair<Id, Wish>> wishes;
        {
            const std::lock_guard lock(mutex_);
            if (closing_) break;
            wishes.swap(wishes_);
        }
        for (auto& [program, wish] : wishes) {
            Run& run = runs_[program];
            if (wish.asking != run.wish.asking) run.used_up = false;
            run.wish = std::move(wish);
            follow(program, run);
        }
        events.clear();
        if (supervisor_) supervisor_->poll(0, events);
        for (const Event& event : events) hear(event);
        std::erase_if(runs_, [](const auto& entry) { return !entry.second.handle && entry.second.wish.program.wanted != Wanted::Running; });
        if (events.empty()) wait();
    }
    if (supervisor_) supervisor_->stop_all();
    supervisor_.reset();
}

void Keeper::wait() {
    pollfd sources[] = {{wake_.get(), POLLIN, 0}, {supervisor_ ? supervisor_->fd() : -1, POLLIN, 0}};
    ::poll(sources, 2, -1);
    eventfd_t count;
    ::eventfd_read(wake_.get(), &count);
}

bool Keeper::open(std::string* error) {
    if (!supervisor_) supervisor_ = Supervisor::open(settings_, error);
    return supervisor_ != nullptr;
}

void Keeper::hear(const Event& event) {
    const auto at = std::find_if(runs_.begin(), runs_.end(), [&](const auto& entry) { return entry.second.handle == event.process; });
    if (at == runs_.end()) return;
    auto& [program, run] = *at;
    ProcessState state;
    switch (event.kind) {
    case Event::Kind::Paused: state.doing = Doing::Paused; break;
    case Event::Kind::Resumed: state.doing = Doing::Running; break;
    case Event::Kind::Ended:
        state.exit_code = event.status.code;
        state.signal = event.status.signal;
        run.handle = {};
        run.devices.clear();
        run.used_up = !event.requested;
        break;
    case Event::Kind::MainExited:
    case Event::Kind::OutOfMemory: return;
    }
    tell(program, run, state);
    follow(program, run);
}

// Moves the program one change toward what its entity asks for; the supervisor's event about it brings the next.
void Keeper::follow(Id program, Run& run) {
    const Wanted wanted = run.wish.program.wanted;
    if (!run.handle) {
        if (wanted == Wanted::Running && !run.used_up) start(program, run);
        return;
    }
    const State state = supervisor_->state(run.handle);
    if (wanted == Wanted::Stopped || !as_asked(run.launched, run.wish.spec)) supervisor_->stop(run.handle);
    else if (state == State::Stopping) return;
    else if (wanted == Wanted::Paused && state != State::Paused) supervisor_->pause(run.handle);
    else if (wanted == Wanted::Running && state != State::Running) supervisor_->resume(run.handle);
    else match_devices(run);
}

void Keeper::start(Id program, Run& run) {
    ProcessState state;
    if (const auto why = launch(run)) {
        run.used_up = true;
        run.devices.clear();
        std::snprintf(state.why, sizeof(state.why), "%s", why->c_str());
    } else {
        state.doing = Doing::Running;
        tell_channels(program, run.handle);
    }
    tell(program, run, state);
}

// Why the program could not start, or nothing.
std::optional<std::string> Keeper::launch(Run& run) {
    std::string why;
    if (!open(&why)) return why;
    std::vector<std::shared_ptr<UhidDevice>> devices;
    for (const auto& [device, wish] : run.wish.devices) {
        devices.push_back(UhidDevice::create(wish.description, *wish.descriptor, &why));
        if (!devices.back()) return why;
        run.devices[device] = {wish, devices.back()};
    }
    LaunchSpec spec = connects_ ? with_board(run.wish.spec, settings_.python) : run.wish.spec;
    if (frames_ && spec.display.width) add_display(spec);
    const Launched launched = supervisor_->launch(spec, devices);
    if (!launched.handle) return launched.error;
    run.handle = launched.handle;
    run.launched = run.wish.spec;
    for (const auto& [device, plugged] : run.devices) tell_plugged(device, plugged.device);
    return std::nullopt;
}

// The program draws on the GPU that its compositor has, which is the one that makes its pictures; what code wrote comes later in the environment, and wins.
void Keeper::add_display(LaunchSpec& spec) {
    spec.channels.push_back({display::kChannelName, display::kChannelEnv, ChannelKind::Packets});
    if (!gpu_) gpu_ = find_gpu_ ? find_gpu_() : std::string();
    if (!gpu_->empty()) spec.env.insert(spec.env.begin(), kGpuVar + *gpu_);
}

// Unplugs the devices whose entity is gone or describes another one now, then plugs in the new ones.
void Keeper::match_devices(Run& run) {
    std::erase_if(run.devices, [&](const auto& entry) {
        const auto& [device, plugged] = entry;
        const auto wish = run.wish.devices.find(device);
        if (wish != run.wish.devices.end() && wish->second == plugged.wish) return false;
        if (plugged.device) tell_problem(supervisor_->unplug(run.handle, *plugged.device));
        return true;
    });
    for (const auto& [device, wish] : run.wish.devices)
        if (!run.devices.contains(device)) run.devices[device] = {wish, plug(run.handle, device, wish)};
}

// The device, plugged into the running program; none when that fails, which is not tried again until its entity changes.
std::shared_ptr<UhidDevice> Keeper::plug(Handle handle, Id device, const DeviceWish& wish) {
    std::string why;
    std::shared_ptr<UhidDevice> plugged = UhidDevice::create(wish.description, *wish.descriptor, &why);
    const std::optional<std::string> problem = plugged ? supervisor_->plug(handle, plugged) : why;
    tell_problem(problem);
    if (problem) return nullptr;
    tell_plugged(device, plugged);
    return plugged;
}

void Keeper::tell(Id program, const Run& run, const ProcessState& state) {
    const std::lock_guard lock(mutex_);
    news_.runs.push_back({program, state, run.wish.asking, run.used_up});
}

void Keeper::tell_plugged(Id device, const std::shared_ptr<UhidDevice>& plugged) {
    const std::lock_guard lock(mutex_);
    news_.plugged.push_back({device, plugged});
}

Fd Keeper::channel(Handle handle, const char* name) const { return Fd(::fcntl(supervisor_->channel(handle, name), F_DUPFD_CLOEXEC, 0)); }

void Keeper::tell_channels(Id program, Handle handle) {
    if (frames_) {
        if (Fd window = channel(handle, display::kChannelName)) frames_(program, false, std::move(window));
        if (Fd hook = channel(handle, hook::kChannelName)) frames_(program, true, std::move(hook));
    }
    const std::lock_guard lock(mutex_);
    if (Fd display = channel(handle, display::kChannelName)) news_.displays.push_back({program, std::move(display)});
    if (connects_) news_.channels.push_back({program, channel(handle, python::kChannel)});
}

void Keeper::tell_problem(const std::optional<std::string>& why) {
    if (!why) return;
    const std::lock_guard lock(mutex_);
    news_.problems.push_back(*why);
}

} // namespace dv::process
