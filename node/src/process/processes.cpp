#include "davinci/process/processes.hpp"

#include <sys/socket.h>

#include <cerrno>
#include <cstdio>
#include <utility>

#include "davinci/framework.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/payloads.hpp"
#include "python/handover.hpp"
#include "python/program_run.hpp"
#include "window_input.hpp"

namespace dv::process {

namespace {

constexpr const char* kSystem = "dv.processes";
constexpr const char* kInput = "dv.processes.input";
constexpr const char* kArrived = "dv.processes.arrived";
constexpr const char* kAsked = "dv.processes.asked";
// Then the program's entity and a number for each of its processes that connected.
constexpr const char* kConnected = "dv.program.";
// How many copies one program gets in a step; it gets the rest in the next ones.
constexpr int kCopiesInStep = 4;
constexpr const char* kStoppedByRestart = "its board was opened again, which stops every program";

SupervisorSettings with_python(SupervisorSettings settings) {
    if (settings.python.empty()) settings.python = beside_this_program("python");
    return settings;
}

} // namespace

Processes::Processes(World& w, SupervisorSettings settings, const code_process::SharedWorld* shared, Windows windows)
    : w_(w), keeper_(with_python(std::move(settings)), shared != nullptr, windows), window_input_(std::make_unique<WindowInput>(w, std::move(windows))), shared_(shared) {
    register_types(w);
    w.type<TouchMode>();
    for (Id program : programs()) reset(program);
    library_system(w, kSystem, [this](World&) { step(); });
    w.on<input::Input>(kInput, [this](World&, Id on, const input::Input& in) {
        move_control(on, in);
        window_input_->take(on, in);
    });
    w.on<MachineArrived>(kArrived, [this](World&, Id, const MachineArrived& machine) { window_input_->arrived(machine); });
    w.on_set<DaVinciProcess>(kAsked, [this](World&, Id program, const DaVinciProcess&) {
        if (runs_here(program)) askers_[program] = asker(program);
    });
}

Processes::~Processes() {
    w_.remove_observer(kInput);
    w_.remove_observer(kArrived);
    w_.remove_observer(kAsked);
    w_.remove_system(kSystem);
}

bool Processes::runs_here(Id program) { return w_.has<DaVinciProcess>(program) && machines::in_own_tree(w_, program); }

std::vector<Id> Processes::programs() {
    std::vector<Id> here;
    w_.query<const DaVinciProcess>().each([&](Id program, const DaVinciProcess&) {
        if (runs_here(program)) here.push_back(program);
    });
    return here;
}

void Processes::reset(Id program) {
    want(program, Wanted::Stopped);
    const ProcessState* state = w_.get<ProcessState>(program);
    if (!state || state->doing == Doing::Ended) return;
    ProcessState stopped;
    std::snprintf(stopped.why, sizeof(stopped.why), "%s", kStoppedByRestart);
    w_.set(program, stopped);
}

void Processes::want(Id program, Wanted wanted) {
    DaVinciProcess asked = *w_.get<DaVinciProcess>(program);
    if (asked.wanted == wanted) return;
    asked.wanted = wanted;
    w_.set(program, asked);
}

void Processes::step() {
    std::erase_if(asked_, [&](const auto& asked) {
        if (runs_here(asked.first)) return false;
        keeper_.ask(asked.first, {});
        window_input_->close(asked.first);
        w_.remove<ProcessState>(asked.first);
        askers_.erase(asked.first);
        return true;
    });
    News news = keeper_.news();
    for (const RunNews& run : news.runs) take(run);
    for (const auto& [device, plugged] : news.plugged) plugged_[device] = plugged;
    for (auto& [program, channel] : news.channels) channels_[program] = std::move(channel);
    for (auto& [program, display] : news.displays) window_input_->open(program, std::move(display));
    for (const std::string& problem : news.problems) w_.report("%s", problem.c_str());
    for (Id program : programs()) ask(program);
    for (const auto& [program, wish] : asked_) window_input_->resize(program, wish.spec.display);
    window_input_->step();
    read_devices();
    connect_programs();
}

void Processes::take(const RunNews& run) {
    const auto asked = asked_.find(run.program);
    if (asked == asked_.end()) return;
    w_.set(run.program, run.state);
    if (run.state.doing == Doing::Ended) window_input_->close(run.program);
    // Only code starts it again, unless it asked for something else in the meantime.
    const bool latest = run.asking == asked->second.asking && *w_.get<DaVinciProcess>(run.program) == asked->second.program;
    if (run.used_up && latest) want(run.program, Wanted::Stopped);
}

// Sends the keeper what the program's entity asks for, when that changed and everything it names is here.
void Processes::ask(Id program) {
    const DaVinciProcess& wanted = *w_.get<DaVinciProcess>(program);
    std::map<Id, DeviceWish> devices = devices_under(program);
    const auto last = asked_.find(program);
    const bool anew = last == asked_.end() || last->second.program != wanted;
    if (!anew && last->second.devices == devices) return;

    Wish wish = anew ? Wish{wanted, ++askings_, {}, {}} : last->second;
    if (anew && wanted.wanted != Wanted::Stopped && wanted.launch) {
        const PayloadBytes* launch = w_.payloads().held(wanted.launch, w_.step_number());
        if (!launch) return;
        wish.spec = launch_spec(*launch).value_or(LaunchSpec{});
    }
    wish.devices = std::move(devices);
    asked_[program] = wish;
    keeper_.ask(program, std::move(wish));
}

std::map<Id, DeviceWish> Processes::devices_under(Id program) {
    std::map<Id, DeviceWish> devices;
    w_.children(program, [&](Id child) {
        const input::HidDescription* description = w_.get<input::HidDescription>(child);
        if (!description || !w_.has<input::InputDevice>(child) || !w_.payloads().held(description->descriptor, w_.step_number())) return;
        devices[child] = {*description, w_.payloads().share(description->descriptor)};
    });
    return devices;
}

// What the programs sent their devices, as events on the devices' entities.
void Processes::read_devices() {
    std::erase_if(plugged_, [&](const auto& entry) {
        const auto device = entry.second.lock();
        if (!device || !w_.alive(entry.first)) return true;
        while (const auto report = device->read()) w_.emit(entry.first, *report);
        return false;
    });
}

// Each process that asks gets a copy of the board and is on its list of systems, in the name of whoever asked for the program.
void Processes::connect_programs() {
    std::erase_if(channels_, [&](const auto& entry) {
        const auto& [program, channel] = entry;
        for (int copies = 0; copies < kCopiesInStep; ++copies) {
            char asks = 0;
            std::vector<Fd> connection;
            const ssize_t came = python::receive_files(channel.get(), &asks, sizeof(asks), connection, MSG_DONTWAIT);
            if (came <= 0) return came == 0 || errno != EAGAIN;
            const std::string name = kConnected + std::to_string(program.v) + "." + std::to_string(++connected_);
            if (connection.size() == 1) python::add_program(w_, name, askers_[program], *shared_, std::move(connection[0]));
        }
        return false;
    });
}

Author Processes::asker(Id program) {
    const TypeId type = w_.type<DaVinciProcess>();
    Author who;
    for (const LoggedOp& o : w_.step_ops())
        if (o.op.id == program && (o.op.op == Op::Create || (o.op.op == Op::Add && o.op.type == type))) who = o.author;
    for (const Change& c : w_.step_changes())
        if (c.id == program && c.type == type) who = c.author;
    return who;
}

void Processes::move_control(Id device, const input::Input& in) {
    const auto plugged = plugged_.find(device);
    if (plugged == plugged_.end()) return;
    const auto control = input::control_of(in);
    const auto to = plugged->second.lock();
    if (control && to) to->set(*control);
}

} // namespace dv::process
