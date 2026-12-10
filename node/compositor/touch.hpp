#pragma once
#include <map>

#include "davinci/process/display.hpp"
#include "server.hpp"

namespace dv::compositor {

// Native multitouch: each contact stays with the surface it went down on until it lifts or is cancelled.
class Touch {
public:
    void start(Server& server) { server_ = &server; }
    void contact(const process::display::Touch& t);

private:
    struct Origin {
        double x = 0, y = 0;
    };
    void down(const process::display::Touch& t);
    void cancel(int32_t id);

    Server* server_ = nullptr;
    std::map<int32_t, Origin> origins_; // each contact's surface top left
};

} // namespace dv::compositor
