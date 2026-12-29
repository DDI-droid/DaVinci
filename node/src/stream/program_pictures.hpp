#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

#include "davinci/lib/surface_stream.hpp"
#include "davinci/process/fd.hpp"
#include "records.hpp"

namespace dv::stream {

// The pictures of programs.
class ProgramPictures {
public:
    struct From {
        Id program;
        bool hook = false;
    };
    struct Show {
        From from;
        Vec2 min, max;
        bool seen = false;
        PictureStream settings;
    };
    using OpenStream = std::function<std::unique_ptr<Records>(Id stream)>;

    explicit ProgramPictures(const std::string&) {}
    void read(From, process::Fd) {}
    void follow(const std::map<uint64_t, Show>&, float, uint64_t, const OpenStream&) {}
    std::string failure(uint64_t) const { return {}; }
    uint64_t came() const { return 0; }
    uint64_t taken() const { return 0; }
};

} // namespace dv::stream
