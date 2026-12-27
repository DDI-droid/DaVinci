#pragma once
#include "davinci/framework.hpp"

// Hit testing is DaVinci's own; its names are here so that the events in routing.hpp compile.
namespace dv {
struct Box2;
}
namespace dv::input {
class Picking;
enum class Absent : uint8_t;
struct Hit {
    Handle entity;
};
} // namespace dv::input
