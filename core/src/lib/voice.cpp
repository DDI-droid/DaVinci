#include "davinci/lib/voice.hpp"
#include "davinci/lib/wires.hpp"

namespace dv::voice {

void register_types(World& w) {
    w.type<Words>();
    w.type<Speak>();
    w.type<Hush>();
    w.type<Spoken>();
    w.type<SendTo<Words>>();
    w.type<SendTo<Speak>>();
    w.type<SendTo<Hush>>();
    w.type<SendTo<Spoken>>();
}

} // namespace dv::voice
