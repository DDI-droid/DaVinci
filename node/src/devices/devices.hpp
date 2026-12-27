#pragma once
#include <map>

#include "davinci/lib/device.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/world.hpp"
#include "devices/reader.hpp"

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
    std::map<Id, Hardware> parts();
    void describe(Id part, const Opened& opened);

    World& w_;
    // Sends each input to what its part is bound to, and a key's release to where its press went.
    input::Router router_;
    std::map<Id, Hardware> parts_;
    Reader reader_;
};

} // namespace dv::device
