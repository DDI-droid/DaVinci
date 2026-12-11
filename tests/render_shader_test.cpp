#include <doctest/doctest.h>

#include "davinci/payloads.hpp"
#include "davinci/render/shader.hpp"
#include "test_world.hpp"

namespace rendertest {
// A component whose C++ layout packs b right after a.
struct Pair {
    float a;
    dv::Vec2 b;
};
} // namespace rendertest

DV_FIELDS(rendertest::Pair, a, b)

using namespace dv;
using namespace dv::render;

namespace {

Shader quad_shader() {
    Shader s;
    s.entries = {{"quad_vertex", Stage::Vertex, {1, 1, 1}, {5, 1}}, {"quad_fragment", Stage::Fragment, {1, 1, 1}, {5, 2}},
                 {"cull", Stage::Compute, {64, 1, 1}, {5, 3}}};
    s.params = {{"view", ParamKind::Uniform, 0, 0, 0}, {"element", ParamKind::Storage, 0, 1, 1}, {"image", ParamKind::Texture, 0, 2, 0}};
    s.spirv = {1, 2};
    s.compilers = "slang 2026.23.1; spirv-cross vulkan-sdk-1.4.363.0";
    return s;
}

Description quad_use(std::string vertex, std::vector<Bind> binds) {
    Description d;
    Resource target;
    target.name = "target";
    target.kind = Kind::Texture;
    target.origin = Origin::World;
    d.resources.push_back(target);
    Resource view = target;
    view.name = "view";
    view.kind = Kind::Buffer;
    view.world.source = Source::View;
    d.resources.push_back(view);
    Pipeline p;
    p.shader = {7, 7};
    p.vertex = std::move(vertex);
    p.fragment = "quad_fragment";
    d.pipelines.push_back(p);
    Command c;
    c.pipeline = 0;
    c.binds = std::move(binds);
    c.count[0] = Count::of(4);
    Pass pass;
    pass.name = "draw";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {c};
    d.passes.push_back(pass);
    return d;
}

} // namespace

TEST_CASE("render shader: a shader record survives encoding and is one payload") {
    Shader s = quad_shader();
    REQUIRE(validate(s).empty());
    std::vector<std::byte> bytes = encode(s);
    std::optional<Shader> back = decode_shader(bytes);
    REQUIRE(back);
    CHECK(encode(*back) == bytes);
    CHECK(find_entry(*back, "cull")->threads[0] == 64);
    CHECK(find_param(*back, "element")->metal_index == 1);
    CHECK(find_entry(*back, "quad_fragment")->msl == Hash128{5, 2});
    CHECK(back->compilers == s.compilers);

    auto w = test_world(0, size_t(1) << 30);
    Hash128 h = put(*w, s);
    CHECK(put(*w, s) == h);
    REQUIRE(get_shader(*w, h));
    for (size_t cut = 0; cut < bytes.size(); ++cut) CHECK_FALSE(decode_shader(std::span(bytes.data(), cut)));
}

// A shader record naming its code by content hash, and that code: SPIR-V, then each entry point's Metal source.
struct ShaderWithCode {
    Shader shader = quad_shader();
    std::vector<std::byte> spirv = std::vector<std::byte>(12, std::byte{3});
    std::vector<std::string> msl{"vertex source", "fragment source", "kernel source"};
    ShaderWithCode() {
        shader.spirv = content_hash(spirv.data(), spirv.size());
        for (size_t i = 0; i < msl.size(); ++i) shader.entries[i].msl = content_hash(msl[i].data(), msl[i].size());
    }
    std::vector<std::span<const std::byte>> code() const {
        std::vector<std::span<const std::byte>> out{spirv};
        for (const std::string& m : msl) out.push_back(std::as_bytes(std::span(m)));
        return out;
    }
};

TEST_CASE("render shader: a shader file puts its record and code into a world, pinned, so a sweep keeps them") {
    ShaderWithCode c;
    std::vector<std::byte> file = encode_shader_file(c.shader, c.code());
    auto w = test_world(0, size_t(1) << 30);
    std::string error;
    std::optional<Hash128> h = put_shader_file(*w, file, &error);
    REQUIRE_MESSAGE(h, error);
    CHECK(*h == content_hash(encode(c.shader).data(), encode(c.shader).size()));
    const char loose[] = "named by nothing";
    Hash128 unpinned = w->payloads().put(loose, sizeof(loose));
    constexpr uint64_t kLongAfter = uint64_t(1) << 40;
    w->payloads().sweep(kLongAfter, 0);
    CHECK_FALSE(w->payloads().has(unpinned));
    std::optional<Shader> back = get_shader(*w, *h);
    REQUIRE(back);
    CHECK(encode(*back) == encode(c.shader));
    for (std::span<const std::byte> code : c.code()) CHECK(w->payloads().has(content_hash(code.data(), code.size())));
}

TEST_CASE("render shader: a shader file cut short, or carrying code its record does not name, puts nothing") {
    ShaderWithCode c;
    auto refused = [](std::span<const std::byte> file) {
        auto w = test_world(0, size_t(1) << 30);
        size_t before = w->payloads().count();
        std::string error;
        bool none = !put_shader_file(*w, file, &error);
        CHECK_FALSE(error.empty());
        CHECK(w->payloads().count() == before);
        return none;
    };
    std::vector<std::byte> file = encode_shader_file(c.shader, c.code());
    CHECK(refused({}));
    for (size_t cut : {size_t(3), size_t(9), file.size() / 2, file.size() - 1}) CHECK(refused(std::span(file.data(), cut)));

    std::vector<std::span<const std::byte>> missing = c.code();
    missing.pop_back();
    CHECK(refused(encode_shader_file(c.shader, missing)));

    std::string other = "other source";
    std::vector<std::span<const std::byte>> swapped = c.code();
    swapped[2] = std::as_bytes(std::span(other));
    CHECK(refused(encode_shader_file(c.shader, swapped)));

    std::vector<std::span<const std::byte>> extra = c.code();
    extra.push_back(std::as_bytes(std::span(other)));
    CHECK(refused(encode_shader_file(c.shader, extra)));
}

TEST_CASE("render shader: a description's use of a shader is checked against its entry points and parameters") {
    Shader s = quad_shader();
    CHECK(check_use(quad_use("quad_vertex", {{"view", 1}}), 0, s).empty());
    CHECK(check_use(quad_use("missing", {{"view", 1}}), 0, s) == "the shader has no entry point 'missing'");
    CHECK(check_use(quad_use("cull", {{"view", 1}}), 0, s) == "entry point 'cull' is for another stage");
    CHECK(check_use(quad_use("quad_vertex", {{"camera", 1}}), 0, s) == "the shader has no parameter 'camera'");
    CHECK(check_use(quad_use("quad_vertex", {{"image", 1}}), 0, s) == "parameter 'image' takes another kind of resource");
}

TEST_CASE("render shader: the compilers are part of the record, so a different compiler makes a different record") {
    auto w = test_world(0, size_t(1) << 30);
    Shader s = quad_shader();
    Hash128 a = put(*w, s);
    s.compilers = "slang 2026.24.0; spirv-cross vulkan-sdk-1.4.363.0";
    CHECK(put(*w, s) != a);
}

TEST_CASE("render shader: Metal source alone, one per entry point, is compiled code") {
    Shader s = quad_shader();
    s.spirv = {};
    CHECK(validate(s).empty());
}

TEST_CASE("render shader: malformed records are refused") {
    Shader s = quad_shader();
    s.entries[2].threads[1] = 0;
    CHECK(validate(s) == "a compute entry point needs a group size");
    s = quad_shader();
    s.params[1].name = "view";
    CHECK(validate(s) == "parameter names are unique and short");
    s = quad_shader();
    s.spirv = {};
    s.entries[1].msl = {};
    CHECK(validate(s) == "a shader needs compiled code");
}

namespace {

// quad_shader plus a writable buffer, for what a description may write.
Shader writing_shader() {
    Shader s = quad_shader();
    s.params.push_back({"out", ParamKind::StorageRW, 0, 3, 2});
    return s;
}

uint32_t add_buffer(Description& d, std::string name, Origin origin) {
    Resource r;
    r.name = std::move(name);
    r.origin = origin;
    r.bytes = 16;
    if (origin == Origin::Constant) r.data.resize(16);
    d.resources.push_back(r);
    return uint32_t(d.resources.size() - 1);
}

} // namespace

TEST_CASE("render shader: a writable parameter binds only the description's own transient or persistent resources") {
    Shader s = writing_shader();
    const Shader* shaders[] = {&s};
    for (Origin own : {Origin::Transient, Origin::Persistent}) {
        Description d = quad_use("quad_vertex", {});
        d.passes[0].commands[0].binds = {{"out", add_buffer(d, "mine", own)}};
        CHECK(check_access(d, shaders).empty());
    }
    Description shared = quad_use("quad_vertex", {});
    shared.passes[0].commands[0].binds = {{"out", add_buffer(shared, "table", Origin::Constant)}};
    CHECK(check_access(shared, shaders) == "parameter 'out' writes 'table', which is shared; only transient and persistent resources are written");
    Description world = quad_use("quad_vertex", {{"out", 1}});
    CHECK(check_access(world, shaders) == "parameter 'out' writes 'view', which is shared; only transient and persistent resources are written");
}

TEST_CASE("render shader: in a render pass, a resource one command writes is used by no other command") {
    Shader s = writing_shader();
    const Shader* shaders[] = {&s};
    Description d = quad_use("quad_vertex", {});
    uint32_t buf = add_buffer(d, "mine", Origin::Transient);
    d.passes[0].commands[0].binds = {{"out", buf}};
    Command reader = d.passes[0].commands[0];
    reader.binds = {{"element", buf}};
    d.passes[0].commands.push_back(reader);
    CHECK(check_access(d, shaders) == "pass 'draw' writes 'mine' and another of its commands uses it");
    d.passes[0].commands[1].binds = {};
    d.passes[0].commands[1].indirect = buf;
    CHECK(check_access(d, shaders) == "pass 'draw' writes 'mine' and another of its commands uses it");
    d.passes[0].commands.pop_back();
    CHECK(check_access(d, shaders).empty());
}

TEST_CASE("render shader: bindings stay within what every device has, and no two parameters share one") {
    auto refused = [](auto&& change, std::string_view why) {
        Shader s = quad_shader();
        change(s);
        CHECK(validate(s) == why);
    };
    refused([](Shader& s) { s.params[1].vulkan_set = kMaxSets; }, "parameter 'element' is bound past the Vulkan sets every device has");
    refused([](Shader& s) { s.params[1].vulkan_set = 0xFFFFFFF0u; }, "parameter 'element' is bound past the Vulkan sets every device has");
    refused([](Shader& s) { s.params[1].vulkan_binding = kMaxBindings; }, "parameter 'element' is bound past the Vulkan sets every device has");
    refused([](Shader& s) { s.params[1].metal_index = kMetalBuffers; }, "parameter 'element' is bound past Metal's argument table");
    refused([](Shader& s) { s.params[1].vulkan_binding = 0; }, "parameter 'element' shares a Vulkan binding");
    refused([](Shader& s) { s.params[1].metal_index = 0; }, "parameter 'element' shares a Metal index");
    refused([](Shader& s) { s.entries[0].params = {7}; }, "entry point 'quad_vertex' uses a parameter the shader lacks");
}

TEST_CASE("render shader: every parameter an entry point uses must be bound, and the record keeps which") {
    Shader s = quad_shader();
    s.entries[0].params = {0, 1};
    REQUIRE(validate(s).empty());
    std::optional<Shader> back = decode_shader(encode(s));
    REQUIRE(back);
    CHECK(back->entries[0].params == std::vector<uint32_t>{0, 1});
    Description d = quad_use("quad_vertex", {{"view", 1}});
    CHECK(check_use(d, 0, s) == "parameter 'element', which 'quad_vertex' uses, is not bound");
    Resource element;
    element.name = "element";
    element.origin = Origin::World;
    element.world.source = Source::Element;
    d.resources.push_back(element);
    d.passes[0].commands[0].binds.push_back({"element", 2});
    CHECK(check_use(d, 0, s).empty());
}

TEST_CASE("render shader: raw component bytes bind only to a parameter that lays them out as C++ does") {
    auto w = test_world(0, size_t(1) << 30);
    w->component<rendertest::Pair>(Storage::Table);
    const TypeInfo& pair = w->store().type(w->type<rendertest::Pair>());
    Param packed{"pair", ParamKind::Storage, 0, 0, 0, 12, {{"a", 0, 0}, {"b.x", 4, 0}, {"b.y", 8, 0}}};
    CHECK(check_component_layout(packed, pair).empty());
    Param std140 = packed;
    std140.kind = ParamKind::Uniform;
    std140.element = 16;
    std140.fields = {{"a", 0, 0}, {"b.x", 8, 0}, {"b.y", 12, 0}};
    CHECK(check_component_layout(std140, pair) == "'b.x' is at byte 4 in rendertest::Pair but 8 in the shader");
    Param more = packed;
    more.fields.push_back({"c", 12, 0});
    CHECK(check_component_layout(more, pair) == "parameter 'pair' reads 'c', which rendertest::Pair lacks");
    Param whole{"pair", ParamKind::Storage, 0, 0, 0, 16, {}};
    CHECK(check_component_layout(whole, pair) == "parameter 'pair' reads 16 bytes a value, and rendertest::Pair is 12");
    whole.element = 12;
    CHECK(check_component_layout(whole, pair).empty());
}
