#include "davinci/lib/process.hpp"

#include "davinci/bytes.hpp"
#include "davinci/lib/vulkan_hook.hpp"
#include "davinci/payloads.hpp"

namespace dv::process {

namespace {

template <class T, class F> void put_list(Writer& w, const std::vector<T>& list, F&& put) {
    w.var(list.size());
    for (const T& item : list) put(item);
}

template <class T, class F> void get_list(Reader& r, std::vector<T>& list, F&& get) {
    for (uint64_t n = r.var(); n > 0 && !r.failed(); --n) list.push_back(get());
}

} // namespace

Hash128 store(World& w, const LaunchSpec& spec) {
    Writer out;
    const auto text = [&](const std::string& s) { out.str(s); };
    put_list(out, spec.argv, text);
    put_list(out, spec.env, text);
    out.str(spec.cwd);
    out.str(spec.log);
    put_list(out, spec.preload, [&](const Preload& p) {
        out.put(p.kind);
        out.str(p.path);
        out.str(p.layer);
    });
    put_list(out, spec.channels, [&](const Channel& c) {
        out.str(c.name);
        out.str(c.env);
        out.put(c.kind);
    });
    out.u64(spec.limits.memory_max);
    out.u64(spec.limits.memory_high);
    out.put(spec.limits.cpus);
    out.u32(spec.limits.cpu_weight);
    out.u32(spec.limits.pids_max);
    out.u32(spec.display.width);
    out.u32(spec.display.height);
    out.u8(spec.outlives_main);
    out.u32(spec.stop_grace_ms);
    return w.payloads().put(out.buf().data(), out.size(), w.step_number());
}

std::optional<LaunchSpec> launch_spec(std::span<const std::byte> payload) {
    Reader in(payload.data(), payload.size());
    LaunchSpec spec;
    const auto text = [&] { return in.str(); };
    get_list(in, spec.argv, text);
    get_list(in, spec.env, text);
    spec.cwd = in.str();
    spec.log = in.str();
    get_list(in, spec.preload, [&] {
        Preload p;
        p.kind = in.get<PreloadKind>();
        p.path = in.str();
        p.layer = in.str();
        return p;
    });
    get_list(in, spec.channels, [&] {
        Channel c;
        c.name = in.str();
        c.env = in.str();
        c.kind = in.get<ChannelKind>();
        return c;
    });
    spec.limits.memory_max = in.u64();
    spec.limits.memory_high = in.u64();
    spec.limits.cpus = in.get<double>();
    spec.limits.cpu_weight = in.u32();
    spec.limits.pids_max = in.u32();
    spec.display.width = in.u32();
    spec.display.height = in.u32();
    spec.outlives_main = in.u8() != 0;
    spec.stop_grace_ms = in.u32();
    if (in.failed() || !in.done()) return std::nullopt;
    return spec;
}

void hook::add(LaunchSpec& spec, const std::string& manifest) {
    spec.preload.push_back({PreloadKind::VulkanLayer, manifest, kLayerName});
    spec.channels.push_back({kChannelName, kChannelEnv, ChannelKind::Packets});
}

void register_types(World& w) {
    w.component<DaVinciProcess>(Storage::Sparse);
    // A copy of a program's entity has no program yet.
    w.component<ProcessState>(Storage::Sparse, kTypeNoCopy);
}

} // namespace dv::process
