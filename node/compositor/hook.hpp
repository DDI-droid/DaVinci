#pragma once
#include <type_traits>

#include "wlr.hpp"

namespace dv::compositor {

// A wl_listener bound to a callback; the listener comes first so a Hook can be found from it.
struct Hook {
    wl_listener listener{};
    void (*fn)(void* self, void* data) = nullptr;
    void* self = nullptr;

    Hook() = default;
    Hook(const Hook&) = delete;
    Hook& operator=(const Hook&) = delete;

    void connect(wl_signal* signal, void* owner, void (*callback)(void*, void*)) {
        disconnect();
        self = owner;
        fn = callback;
        listener.notify = [](wl_listener* l, void* data) {
            Hook* h = reinterpret_cast<Hook*>(l);
            h->fn(h->self, data);
        };
        wl_signal_add(signal, &listener);
    }
    void disconnect() {
        if (fn) wl_list_remove(&listener.link);
        fn = nullptr;
    }
    ~Hook() { disconnect(); }
};

template <class M>
struct SignalData;
template <class O, class A>
struct SignalData<void (O::*)(A*)> {
    using type = A;
};

// Connects hook to signal so that it calls owner's Method, with the signal's data when Method takes it.
template <auto Method, class Owner>
void bind(Hook& hook, wl_signal* signal, Owner* owner) {
    hook.connect(signal, owner, [](void* self, [[maybe_unused]] void* data) {
        Owner* o = static_cast<Owner*>(self);
        if constexpr (std::is_invocable_v<decltype(Method), Owner*>) {
            (o->*Method)();
        } else {
            (o->*Method)(static_cast<typename SignalData<decltype(Method)>::type*>(data));
        }
    });
}

} // namespace dv::compositor
