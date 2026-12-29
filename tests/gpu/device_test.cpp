#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>

#include "davinci/lib/board.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/renderer.hpp"
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"
#include "test_world.hpp"

// What every backend's device does alike without shaders: resources, CPU writes in order, clears and readbacks.
using namespace dv;
using namespace dv::render;

namespace {

constexpr uint64_t kBufferBytes = 64;
constexpr uint32_t kSide = 8;
// Odd and unequal sides catch row pitch and height mix-ups.
constexpr uint32_t kOddWidth = 7, kOddHeight = 5;
constexpr Format kAllFormats[] = {Format::RGBA8Unorm, Format::RGBA16Float, Format::RGBA32Float, Format::R8Unorm, Format::R16Float,
                                  Format::R32Float,   Format::RG16Float,   Format::RG32Float,   Format::R32Uint, Format::Depth32Float, Format::RGBA8Srgb};

void check_clean() {
    std::string p = gpu::problems();
    INFO(p);
    CHECK(p.empty());
}

std::vector<std::byte> counting(size_t n, uint8_t from) {
    std::vector<std::byte> out(n);
    for (size_t i = 0; i < n; ++i) out[i] = std::byte(uint8_t(from + i));
    return out;
}

std::vector<std::byte> read_all(Device& d, DeviceHandle buffer, uint64_t bytes) {
    std::vector<std::byte> out;
    REQUIRE(d.read_buffer(buffer, 0, bytes, out));
    return out;
}

template <class T> void put_value(std::vector<std::byte>& out, size_t i, T v) { std::memcpy(out.data() + i * sizeof(T), &v, sizeof(T)); }

// Pixels every backend stores exactly: finite floats, and depths within 0 to 1.
std::vector<std::byte> pixels(Format f, uint32_t count) {
    std::vector<std::byte> out(size_t(count) * bytes_per_pixel(f));
    switch (f) {
    case Format::RGBA8Unorm:
    case Format::RGBA8Srgb:
    case Format::R8Unorm:
        for (size_t i = 0; i < out.size(); ++i) out[i] = std::byte(uint8_t(i % 251));
        break;
    case Format::RGBA16Float:
    case Format::R16Float:
    case Format::RG16Float:
        for (size_t i = 0; i < out.size() / 2; ++i) put_value(out, i, to_half(float(i % 512) / 8));
        break;
    case Format::RGBA32Float:
    case Format::R32Float:
    case Format::RG32Float:
        for (size_t i = 0; i < out.size() / 4; ++i) put_value(out, i, float(i) / 4);
        break;
    case Format::R32Uint:
        for (size_t i = 0; i < out.size() / 4; ++i) put_value(out, i, uint32_t(i * 2654435761u));
        break;
    case Format::Depth32Float:
        for (size_t i = 0; i < count; ++i) put_value(out, i, float(i) / float(count));
        break;
    }
    return out;
}

std::vector<std::byte> read_texture(Device& d, DeviceHandle t) {
    std::vector<std::byte> out;
    REQUIRE(d.read_texture(t, out));
    return out;
}

// Every pixel of a texture read back equals `pixel`.
void check_every_pixel(const std::vector<std::byte>& got, std::span<const std::byte> pixel) {
    REQUIRE(got.size() % pixel.size() == 0);
    for (size_t at = 0; at < got.size(); at += pixel.size()) {
        INFO("byte " << at);
        REQUIRE(std::equal(pixel.begin(), pixel.end(), got.begin() + at));
    }
}

} // namespace

TEST_CASE("device: an upload buffer reads back what the CPU wrote") {
    Device* d = gpu::device();
    if (!d) return;
    DeviceHandle b = d->create_buffer({kBufferBytes, kUseUniform | kUseUpload});
    REQUIRE(b);
    std::vector<std::byte> bytes = counting(kBufferBytes, 1);
    d->write_buffer(b, 0, bytes);
    CHECK(read_all(*d, b, kBufferBytes) == bytes);
    d->destroy(b);
    check_clean();
}

TEST_CASE("device: writes to a GPU buffer reach it in the order they are made") {
    Device* d = gpu::device();
    if (!d) return;
    DeviceHandle b = d->create_buffer({kBufferBytes, kUseStorage});
    REQUIRE(b);
    std::vector<std::byte> first = counting(kBufferBytes, 1), second = counting(16, 200), want = first;
    d->write_buffer(b, 0, first);
    d->write_buffer(b, 16, second);
    std::copy(second.begin(), second.end(), want.begin() + 16);
    CHECK(read_all(*d, b, kBufferBytes) == want);
    d->destroy(b);
    check_clean();
}

TEST_CASE("device: a write that starts and ends inside a word changes only its bytes") {
    Device* d = gpu::device();
    if (!d) return;
    for (uint32_t usage : {uint32_t(kUseStorage), uint32_t(kUseStorage | kUseUpload)}) {
        INFO("usage " << usage);
        DeviceHandle b = d->create_buffer({kBufferBytes, usage});
        REQUIRE(b);
        std::vector<std::byte> base = counting(kBufferBytes, 1), patch = counting(3, 100), want = base;
        d->write_buffer(b, 0, base);
        d->write_buffer(b, 5, patch);
        std::copy(patch.begin(), patch.end(), want.begin() + 5);
        CHECK(read_all(*d, b, kBufferBytes) == want);
        d->destroy(b);
    }
    check_clean();
}

TEST_CASE("device: a range of a buffer is copied into another, after what was written before it and before what is written after") {
    Device* d = gpu::device();
    if (!d) return;
    DeviceHandle from = d->create_buffer({kBufferBytes, kUseStorage}), to = d->create_buffer({kBufferBytes, kUseStorage});
    REQUIRE((from && to));
    const std::vector<std::byte> old = counting(kBufferBytes, 1), bytes = counting(kBufferBytes, 100), last = counting(4, 200);
    d->write_buffer(to, 0, old);
    d->write_buffer(from, 0, bytes);
    d->copy_buffer(from, to, 16, 32);
    d->write_buffer(from, 0, old);
    d->write_buffer(to, 20, last);
    std::vector<std::byte> want = old;
    std::copy(bytes.begin() + 16, bytes.begin() + 48, want.begin() + 16);
    std::copy(last.begin(), last.end(), want.begin() + 20);
    CHECK(read_all(*d, to, kBufferBytes) == want);
    for (DeviceHandle b : {from, to}) d->destroy(b);
    check_clean();
}

TEST_CASE("device: a range of a buffer reads back alone, and a range past its end is refused") {
    Device* d = gpu::device();
    if (!d) return;
    DeviceHandle b = d->create_buffer({kBufferBytes, kUseStorage});
    REQUIRE(b);
    std::vector<std::byte> bytes = counting(kBufferBytes, 1), out;
    d->write_buffer(b, 0, bytes);
    REQUIRE(d->read_buffer(b, 6, 5, out));
    CHECK(out == std::vector<std::byte>(bytes.begin() + 6, bytes.begin() + 11));
    CHECK_FALSE(d->read_buffer(b, kBufferBytes - 4, 8, out));
    d->destroy(b);
    check_clean();
}

TEST_CASE("device: every texture format reads back the pixels written to it") {
    Device* d = gpu::device();
    if (!d) return;
    for (Format f : kAllFormats) {
        INFO("format " << int(f));
        DeviceHandle t = d->create_texture({kOddWidth, kOddHeight, f, f == Format::Depth32Float ? uint32_t(kUseAttachment) : uint32_t(kUseSampled)});
        REQUIRE(t);
        std::vector<std::byte> want = pixels(f, kOddWidth * kOddHeight);
        d->write_texture(t, want);
        CHECK(read_texture(*d, t) == want);
        d->destroy(t);
    }
    check_clean();
}

TEST_CASE("device: a texture written a few rows at a time holds all of them, with a submit between two") {
    Device* d = gpu::device();
    if (!d) return;
    for (Format f : {Format::RGBA8Unorm, kWorkingFormat}) {
        INFO("format " << int(f));
        const DeviceHandle t = d->create_texture({kOddWidth, kOddHeight, f, kUseSampled});
        REQUIRE(t);
        const std::vector<std::byte> want = pixels(f, kOddWidth * kOddHeight);
        const size_t row = want.size() / kOddHeight;
        d->write_rows(t, 0, std::span(want).first(row));
        CHECK(d->submit(nullptr));
        d->write_rows(t, 1, std::span(want).subspan(row));
        CHECK(read_texture(*d, t) == want);
        d->destroy(t);
    }
    check_clean();
}

TEST_CASE("device: a render pass clears its colour and depth targets") {
    Device* d = gpu::device();
    if (!d) return;
    DeviceHandle working = d->create_texture({kSide, kSide, kWorkingFormat, kUseAttachment});
    DeviceHandle unorm = d->create_texture({kSide, kSide, Format::RGBA8Unorm, kUseAttachment});
    DeviceHandle depth = d->create_texture({kSide, kSide, Format::Depth32Float, kUseAttachment});
    REQUIRE((working && unorm && depth));
    RenderPassInfo pass;
    // Values each format holds exactly: halves, and multiples of 1/255.
    pass.colors = {{working, Load::Clear, {0.25f, 0.5f, 0.75f, 1}}, {unorm, Load::Clear, {51 / 255.f, 102 / 255.f, 153 / 255.f, 204 / 255.f}}};
    pass.depth = {depth, Load::Clear, {0.5f, 0, 0, 0}};
    pass.width = pass.height = kSide;
    pass.uses = {{working, Access::Color}, {unorm, Access::Color}, {depth, Access::Depth}};
    d->begin_render_pass(pass);
    d->end_render_pass();
    CHECK(d->submit(nullptr));

    const uint16_t halves[4] = {to_half(0.25f), to_half(0.5f), to_half(0.75f), to_half(1)};
    const uint8_t bytes[4] = {51, 102, 153, 204};
    const float half_depth = 0.5f;
    check_every_pixel(read_texture(*d, working), std::as_bytes(std::span(halves)));
    check_every_pixel(read_texture(*d, unorm), std::as_bytes(std::span(bytes)));
    check_every_pixel(read_texture(*d, depth), std::as_bytes(std::span(&half_depth, 1)));
    for (DeviceHandle t : {working, unorm, depth}) d->destroy(t);
    check_clean();
}

TEST_CASE("device: a render pass that keeps its target leaves the pixels as they were") {
    Device* d = gpu::device();
    if (!d) return;
    DeviceHandle t = d->create_texture({kSide, kSide, Format::RGBA8Unorm, kUseAttachment});
    REQUIRE(t);
    std::vector<std::byte> want = pixels(Format::RGBA8Unorm, kSide * kSide);
    d->write_texture(t, want);
    RenderPassInfo pass;
    pass.colors = {{t, Load::Keep, {}}};
    pass.width = pass.height = kSide;
    pass.uses = {{t, Access::Color}};
    d->begin_render_pass(pass);
    d->end_render_pass();
    CHECK(d->submit(nullptr));
    CHECK(read_texture(*d, t) == want);
    d->destroy(t);
    check_clean();
}

TEST_CASE("device: a resource destroyed while recorded work still uses it is safe, and destroying twice does nothing") {
    Device* d = gpu::device();
    if (!d) return;
    TextureInfo info{kSide, kSide, Format::RGBA8Unorm, kUseSampled};
    std::vector<std::byte> want = pixels(info.format, kSide * kSide);
    DeviceHandle t = d->create_texture(info);
    REQUIRE(t);
    d->write_texture(t, want);
    d->destroy(t);
    d->destroy(t);
    d->destroy(kNoHandle);
    CHECK(d->submit(nullptr));
    DeviceHandle again = d->create_texture(info);
    REQUIRE(again);
    d->write_texture(again, want);
    CHECK(read_texture(*d, again) == want);
    d->destroy(again);
    check_clean();
}

TEST_CASE("device: binding alignment is a power of two of at least 16 bytes") {
    Device* d = gpu::device();
    if (!d) return;
    uint64_t a = d->binding_alignment();
    CHECK(a >= 16);
    CHECK((a & (a - 1)) == 0);
}

TEST_CASE("device: an element's persistent buffer and texture start zeroed") {
    Device* d = gpu::device();
    if (!d) return;
    auto w = test_world(0);
    board::Library lib{*w};
    lib.open();
    Resource counter;
    counter.name = "counter";
    counter.origin = Origin::Persistent;
    counter.bytes = 18; // not whole words
    Resource field;
    field.name = "field";
    field.kind = Kind::Texture;
    field.origin = Origin::Persistent;
    field.extent = {false, float(kOddWidth), float(kOddHeight)};
    // A pass that keeps the texture, so it is made as an attachment; no shaders run.
    Pass keep;
    keep.name = "keep";
    keep.color = {{1, Load::Keep, {}}};
    Description kept;
    kept.resources = {counter, field};
    kept.passes = {keep};
    REQUIRE(validate(kept).empty());
    Hash128 h = put(*w, kept);
    Id id = w->create(lib.root());
    w->set(id, Placement{});
    w->set(id, RenderDescription{h});
    w->step();

    DeviceHandle target = d->create_texture({kSide, kSide, kWorkingFormat, kUseAttachment});
    Renderer r(*w, *d, lib.order());
    ViewParams view{{kSide / 2.0, kSide / 2.0, 0}, 1, {float(kSide), float(kSide)}, 1};
    CHECK(render_whole(*w, r, view, target, kSide, kSide).drawn == 1);
    DeviceHandle buffer = r.persistent(id, h, "counter"), texture = r.persistent(id, h, "field");
    REQUIRE((buffer && texture));
    CHECK(read_all(*d, buffer, counter.bytes) == std::vector<std::byte>(counter.bytes));
    CHECK(read_texture(*d, texture) == std::vector<std::byte>(size_t(kOddWidth) * kOddHeight * bytes_per_pixel(kWorkingFormat)));
    d->destroy(target);
    check_clean();
}
