#pragma once
#include "davinci/lib/picking.hpp"
#include "davinci/world.hpp"

namespace dv::device {

// dv.devices: reads the devices plugged into this machine that its parts say they are, and raises their input where agents' code bound it.
class Devices {
public:
    Devices(World& w, input::Picking& picking);
    ~Devices();
    Devices(const Devices&) = delete;
    Devices& operator=(const Devices&) = delete;

private:
    void step();

    World& w_;
};

} // namespace dv::device
