#include "pictures.hpp"

namespace dv::stream {

Pictures::Pictures(World& w, const order::Index& order, PicturesConfig config)
    : w_(w), config_(std::move(config)), device_(*config_.device), renderer_(w, device_, order) {}

std::unique_ptr<Pictures> Pictures::make(World& w, const order::Index& order, PicturesConfig config, std::string*) {
    return std::unique_ptr<Pictures>(new Pictures(w, order, std::move(config)));
}

Pictures::~Pictures() = default;

void Pictures::render() {}

const Picture* Pictures::picture(Id) const { return nullptr; }

} // namespace dv::stream
