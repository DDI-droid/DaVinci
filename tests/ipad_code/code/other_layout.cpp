#include "agent/api.hpp"
#include "davinci/framework.hpp"

namespace falling {
struct Falls {
    double speed = 0;
    float bounce = 0.8f;
};
} // namespace falling
DV_FIELDS(falling::Falls, speed, bounce)

dv::code_process::system("other layout", [](dv::World& w) {
    w.query<falling::Falls>().each([](dv::Id, falling::Falls& f) { f.speed = 0; });
});
