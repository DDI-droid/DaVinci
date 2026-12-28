// What the Python package calls through ctypes: this process's copy of the board. A call that failed says why in dv_error.
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "agent/shared_world.hpp"
#include "davinci/copy.hpp"
#include "davinci/framework.hpp"
#include "python/handover.hpp"
#include "python/loop.hpp"

#define DV_CALL extern "C" __attribute__((visibility("default")))

namespace {

using namespace dv;

// What the package calls each kind of field.
constexpr const char* kKinds[] = {"bytes", "f32", "f64", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "bool", "id", "hash"};

struct Heard {
    uint32_t observer = 0;
    Id id;
    std::vector<std::byte> value;
};

// This process's copy, and what Python holds of it.
struct OwnCopy {
    process::Fd socket;
    code_process::WorldPlace place;
    void* block = nullptr;
    std::shared_ptr<World> world;
    std::thread::id thread = std::this_thread::get_id();
    // Events that observers heard and that Python takes one by one, the one it took last apart.
    std::deque<Heard> heard;
    Heard taken;
    // Entities made inside a loop, which are there once it ends.
    std::vector<Id> made;
    // What the last call gave that is longer than a number.
    std::string text;
    std::vector<Id> children;
};

// Never freed: the end of the process does that.
OwnCopy* own = nullptr;
thread_local std::string error;

[[noreturn]] void refuse(const std::string& why) { throw std::runtime_error(why); }

template <class F> auto checked(F&& f) -> decltype(f()) {
    try {
        return f();
    } catch (const std::exception& e) {
        error = e.what();
    }
    return static_cast<decltype(f())>(-1);
}

OwnCopy& mine() {
    if (!own) refuse("this process has no copy of the board: call davinci.connect() in it");
    if (own->thread != std::this_thread::get_id()) refuse("a copy of the board is for the thread that called davinci.connect()");
    return *own;
}
World& world() { return *mine().world; }

World& outside_loops(const char* call) {
    World& w = world();
    if (w.iterating()) refuse(std::string(call) + " can't be called inside a loop over the copy");
    return w;
}

const TypeInfo& type_in(World& w, TypeId t) {
    const TypeInfo& type = w.store().type(t);
    if (type.next_version != kNoType || type.flags & kTypeDead)
        refuse(std::string(type.name.view()) + " has another layout on the board now: get it again with w.type(\"" + std::string(type.name.view()) + "\")");
    return type;
}

void need(OwnCopy& c, Id id) {
    if (!c.world->iterating()) c.made.clear();
    if (!c.world->alive(id) && std::find(c.made.begin(), c.made.end(), id) == c.made.end())
        refuse("entity " + std::to_string(id.v) + " is gone, or was never there");
}

// The world, once the entity is known to be there and the type to be the board's.
World& with(uint64_t id, TypeId t) {
    OwnCopy& c = mine();
    type_in(*c.world, t);
    need(c, Id(id));
    return *c.world;
}

uint64_t made(OwnCopy& c, Id id) {
    if (c.world->iterating()) c.made.push_back(id);
    return id.v;
}

std::vector<TypeId> types_of(World& w, const uint32_t* types, uint32_t n) {
    for (uint32_t k = 0; k < n; ++k) type_in(w, types[k]);
    return {types, types + n};
}

const char* put(std::string text) { return (mine().text = std::move(text)).c_str(); }

// The end of a socket over which the board answers this thread with a copy, once it was asked.
thread_local process::Fd asked;

void ask(int channel) {
    int kind = 0;
    socklen_t size = sizeof(kind);
    if (::getsockopt(channel, SOL_SOCKET, SO_TYPE, &kind, &size) != 0 || kind != SOCK_SEQPACKET)
        refuse("the way to the board, descriptor " + std::to_string(channel) + ", isn't open in this process: whatever started it has to pass it on, as subprocess does with pass_fds");
    int ends[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends) != 0) refuse(std::string("no socket: ") + std::strerror(errno));
    process::Fd answer(ends[0]);
    const process::Fd boards(ends[1]);
    const char asks = 1;
    if (!python::send_files(channel, &asks, sizeof(asks), {boards.get()}, 0)) refuse(std::string("the board can't be asked: ") + std::strerror(errno));
    asked = std::move(answer);
}

// None when a signal came first.
OwnCopy* new_copy() {
    auto c = std::make_unique<OwnCopy>();
    std::vector<process::Fd> files;
    const ssize_t came = python::receive_files(asked.get(), &c->place, sizeof(c->place), files, 0);
    if (came < 0 && errno == EINTR) return nullptr;
    c->socket = std::move(asked);
    if (came != sizeof(c->place) || files.size() != 2) refuse("the board gave no copy, as it is closing");
    if (const std::string why = code_process::check_place(c->place); !why.empty()) refuse("the board can't be mapped here: " + why);
    void* const place = reinterpret_cast<void*>(c->place.address);
    if (::mmap(place, c->place.reserve, PROT_READ, MAP_SHARED | MAP_FIXED_NOREPLACE | MAP_NORESERVE, files[0].get(), 0) != place)
        refuse(std::string("the board can't be mapped: ") + std::strerror(errno));
    c->block = ::mmap(nullptr, copy_block_bytes(), PROT_READ | PROT_WRITE, MAP_SHARED, files[1].get(), 0);
    if (c->block == MAP_FAILED) refuse(std::string("what is shared with the board can't be mapped: ") + std::strerror(errno));
    c->world = open_copy(*static_cast<CopyBlock*>(c->block));
    pull(*c->world);
    return c.release();
}

bool lost(const OwnCopy& c) { return was_let_go(*static_cast<CopyBlock*>(c.block)); }

void hand_in() {
    push(outside_loops("push"));
    if (lost(*own)) refuse("the board let go of this copy, as when its agent was switched off, and takes no push of it: get a new one with davinci.connect()");
}

} // namespace

DV_CALL const char* dv_error() { return error.c_str(); }

// 0 when a signal came first: Python's handlers run, and the next call waits on.
DV_CALL int dv_connect(int channel) {
    return checked([&] {
        if (!asked) ask(channel);
        OwnCopy* const c = new_copy();
        if (c) own = c;
        return int(c != nullptr);
    });
}

// Whether the program needs a new copy; not inside a loop over the one it had.
DV_CALL int dv_lost() { return own && !own->world->iterating() && lost(*own); }

// Hands in the rest, as the program is done; the thread that connected may have ended before.
DV_CALL int dv_close() {
    return checked([] {
        if (own) own->thread = std::this_thread::get_id();
        hand_in();
        let_go(*static_cast<CopyBlock*>(own->block));
        own = nullptr;
        return 0;
    });
}

// The process can connect for itself again: it was just forked and the copy stays its parent's, or the board let go of it.
DV_CALL void dv_forget() {
    asked.reset();
    if (!own) return;
    own->socket.reset();
    ::munmap(reinterpret_cast<void*>(own->place.address), own->place.reserve);
    ::munmap(own->block, copy_block_bytes());
    own = nullptr;
}

DV_CALL int dv_pull() {
    return checked([] { return int(pull(outside_loops("pull"))); });
}
DV_CALL int dv_push() {
    return checked([] {
        hand_in();
        return 0;
    });
}
DV_CALL int dv_wait(uint64_t entity, double seconds) {
    return checked([&] {
        World& w = outside_loops("wait");
        if (entity) need(mine(), Id(entity));
        return int(wait(w, Id(entity), seconds));
    });
}

// With the next push, to whoever asked for the program.
DV_CALL int dv_tell_author(const char* text) {
    return checked([&] {
        tell_author(world(), text);
        return 0;
    });
}

// Every component of the board by name, one to a line.
DV_CALL const char* dv_type_names() {
    Store& s = world().store();
    std::string names;
    for (TypeId t = 0; t < s.type_count(); ++t)
        if (s.type(t).next_version == kNoType && !(s.type(t).flags & kTypeDead)) names += std::string(s.type(t).name.view()) + "\n";
    return put(std::move(names));
}

// A type's number, -2 when the board has none of that name.
DV_CALL int64_t dv_type(const char* name) {
    return checked([&]() -> int64_t {
        const TypeId t = world().store().find_type(name);
        return t == kNoType ? -2 : int64_t(t);
    });
}

DV_CALL uint32_t dv_size(uint32_t t) { return world().store().type(t).size; }

// Each field on a line: its name, offset, kind, the bytes of one, and how many.
DV_CALL const char* dv_fields(uint32_t t) {
    std::string fields;
    for (const FieldInfo& f : world().store().type(t).fields)
        fields += std::string(f.name.view()) + " " + std::to_string(f.offset) + " " + kKinds[size_t(f.kind)] + " " + std::to_string(f.size) + " " + std::to_string(f.count) + "\n";
    return put(std::move(fields));
}

// What a new value starts from; null when that is zeros.
DV_CALL const void* dv_defaults(uint32_t t) { return world().store().type(t).defaults.data; }

DV_CALL int dv_get(uint32_t t, uint64_t id, void* value) {
    return checked([&] {
        World& w = with(id, t);
        const void* now = w.store().get(Id(id), t);
        if (now) std::memcpy(value, now, w.store().type(t).size);
        return int(now != nullptr);
    });
}
DV_CALL int dv_set(uint32_t t, uint64_t id, const void* value) {
    return checked([&] { return int(with(id, t).set_raw(Id(id), t, value)); });
}
DV_CALL int dv_has(uint32_t t, uint64_t id) {
    return checked([&] {
        World& w = world();
        type_in(w, t);
        return int(w.store().has(Id(id), t));
    });
}
DV_CALL int dv_remove(uint32_t t, uint64_t id) {
    return checked([&] { return int(with(id, t).remove_raw(Id(id), t)); });
}
DV_CALL int dv_send(uint32_t t, uint64_t id, const void* event) {
    return checked([&] {
        World& w = with(id, t);
        if (!w.send_raw(Id(id), t, event, w.store().type(t).size)) refuse("entity " + std::to_string(id) + " gets events once this loop has ended");
        return 0;
    });
}

DV_CALL uint64_t dv_create(uint64_t parent, uint32_t n, const uint32_t* types, const void* const* values) {
    return checked([&] {
        OwnCopy& c = mine();
        if (parent) need(c, Id(parent));
        std::vector<ComponentValue> all;
        types_of(*c.world, types, n);
        for (uint32_t k = 0; k < n; ++k) all.push_back({types[k], values[k]});
        return made(c, c.world->create_raw(Id(parent), all));
    });
}
DV_CALL int dv_destroy(uint64_t id) {
    return checked([&] {
        need(mine(), Id(id));
        return int(world().destroy(Id(id)));
    });
}
// A copy beside the entity, or under another parent.
DV_CALL uint64_t dv_copy(uint64_t id, int elsewhere, uint64_t parent) {
    return checked([&] {
        OwnCopy& c = mine();
        need(c, Id(id));
        if (parent) need(c, Id(parent));
        return made(c, elsewhere ? c.world->copy(Id(id), Id(parent)) : c.world->copy(Id(id)));
    });
}
DV_CALL int dv_set_parent(uint64_t id, uint64_t parent) {
    return checked([&] {
        need(mine(), Id(id));
        if (parent) need(mine(), Id(parent));
        if (!world().set_parent(Id(id), Id(parent))) refuse("entity " + std::to_string(id) + " can't go under " + std::to_string(parent) + ", which is below it");
        return 0;
    });
}

DV_CALL int dv_alive(uint64_t id) {
    return checked([&] { return int(world().alive(Id(id))); });
}
DV_CALL uint64_t dv_root() {
    return checked([] { return root(world()).v; });
}
DV_CALL uint64_t dv_parent(uint64_t id) {
    return checked([&] {
        need(mine(), Id(id));
        return world().parent(Id(id)).v;
    });
}
DV_CALL int64_t dv_children(uint64_t id, const Id** children) {
    return checked([&] {
        OwnCopy& c = mine();
        need(c, Id(id));
        c.children.clear();
        for (const Id child : c.world->kids(Id(id))) c.children.push_back(child);
        *children = c.children.data();
        return int64_t(c.children.size());
    });
}

// An observer of events, whose number Python knows its function by. One that has the name already ends.
DV_CALL int dv_on(uint32_t t, uint64_t entity, const char* name, uint32_t observer) {
    return checked([&] {
        OwnCopy& c = mine();
        const uint32_t size = type_in(*c.world, t).size;
        if (entity) need(c, Id(entity));
        if (*name && c.world->has_observer(name)) c.world->remove_observer(name);
        c.world->observe(World::Hears::Event, t, name, [&c, observer, size](World&, Id id, const void* event) {
            const auto* bytes = static_cast<const std::byte*>(event);
            c.heard.push_back({observer, id, {bytes, bytes + size}});
        }, {Id(entity)});
        return 0;
    });
}
// The next event that was heard, good until the one after it; 0 when there is none.
DV_CALL int dv_heard(uint32_t* observer, uint64_t* id, const void** event) {
    return checked([&] {
        OwnCopy& c = mine();
        if (c.heard.empty()) return 0;
        c.taken = std::move(c.heard.front());
        c.heard.pop_front();
        *observer = c.taken.observer;
        *id = c.taken.id.v;
        *event = c.taken.value.data();
        return 1;
    });
}

DV_CALL python::Loop* dv_loop(uint32_t n, const uint32_t* types, uint32_t written, uint32_t excluded, const uint32_t* without) {
    try {
        World& w = world();
        return new python::Loop(w, types_of(w, types, n), written, types_of(w, without, excluded));
    } catch (const std::exception& e) {
        error = e.what();
        return nullptr;
    }
}
DV_CALL void dv_loop_end(python::Loop* loop) { delete loop; }
DV_CALL uint64_t dv_loop_count(python::Loop* loop) { return loop->count(); }
DV_CALL uint64_t dv_next_entity(python::Loop* loop, void* const* values) { return loop->next_entity(values).v; }
// How many rows the next table has, 0 after the last.
DV_CALL int64_t dv_next_table(python::Loop* loop, const Id** ids, void** columns) {
    return checked([&]() -> int64_t {
        const Table* t = loop->next_table(columns);
        if (t) *ids = t->ids;
        return t ? t->rows : 0;
    });
}
