#pragma once

#include <cstring>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/world.hpp"

// Stands in for N4 in N3's tests: carries a machine's tree from the main node's world down to the machine's own world, and what the machine writes back up.
namespace quic_test {

// Sets or removes one component on an element of another world with the store's own calls, as sync does, so no right is checked.
template <class T> void carry_value(dv::World& from, dv::World& to, dv::Id id) {
    dv::Store& store = to.store();
    const dv::Handle handle = store.handle(id);
    if (!handle.slot) return;
    const dv::TypeId type = to.type<T>();
    const T* value = from.get<T>(id);
    const T* had = to.get<T>(id);
    if (value && (!had || std::memcmp(had, value, sizeof(T)) != 0)) store.add(handle, type, value);
    if (!value && had) store.remove(handle, type);
}

template <class T> void carry_tag(dv::World& from, dv::World& to, dv::Id id) {
    dv::Store& store = to.store();
    const dv::Handle handle = store.handle(id);
    if (!handle.slot) return;
    const bool wanted = from.has<T>(id);
    if (wanted && !to.has<T>(id)) store.add(handle, to.type<T>(), nullptr);
    if (!wanted && to.has<T>(id)) store.remove(handle, to.type<T>());
}

// The machine's element and its connection ends, as the main node wrote them; the machine owns its ends so it writes their state.
inline void carry_down(dv::World& main, dv::World& machine, dv::Id element) {
    dv::Store& store = machine.store();
    if (!main.alive(element)) return;
    if (!machine.alive(element)) store.create_with_id(element);
    carry_tag<dv::Node>(main, machine, element);
    carry_value<dv::IPad>(main, machine, element);
    carry_value<dv::MachineKey>(main, machine, element);
    carry_value<dv::Version>(main, machine, element);
    std::vector<dv::Id> ends;
    for (dv::Handle kid : main.kids(element))
        if (main.has<dv::Connection>(kid)) ends.push_back(kid.id);
    for (dv::Id end : ends) {
        if (!machine.alive(end)) store.create_with_id(end, element);
        carry_value<dv::Connection>(main, machine, end);
        const dv::Authority own{element.device(), 0, 0};
        if (!machine.has<dv::Authority>(end)) store.add(store.handle(end), machine.type<dv::Authority>(), &own);
    }
    std::vector<dv::Id> gone;
    for (dv::Handle kid : machine.kids(element))
        if (machine.has<dv::Connection>(kid) && !main.alive(kid.id)) gone.push_back(kid.id);
    for (dv::Id end : gone) store.destroy(store.handle(end));
}

// What the machine writes: its addresses and its ends' state.
inline void carry_up(dv::World& main, dv::World& machine, dv::Id element) {
    if (!main.alive(element) || !machine.alive(element)) return;
    carry_value<dv::Addresses>(machine, main, element);
    for (dv::Handle kid : machine.kids(element))
        if (main.alive(kid.id)) carry_value<dv::ConnectionState>(machine, main, kid.id);
}

} // namespace quic_test
