#include "program_pictures.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <span>

#include "davinci/process/hook.hpp"
#include "gpu_file.hpp"
#include "pictures.hpp"

namespace dv::stream {

using namespace render;
using process::Fd;
namespace display = process::display;

namespace {

// After this many messages of one connection the others have their turn.
constexpr int kMessagesAtOnce = 16;
// More than the buffers a compositor or a swapchain takes turns with.
constexpr size_t kImages = 8;
// How soon a frame looks again whether it has its turn and room.
constexpr int kLookAgainMs = 1;
constexpr const char* kNoPicture = "what its program sends is not a picture: ";

bool blue_first(uint32_t format) { return format == display::fourcc('X', 'R', '2', '4') || format == display::fourcc('A', 'R', '2', '4'); }

// Opaque and red first, as the GPU's texture has it.
uint32_t opaque(uint32_t pixel, bool blue_first) {
    constexpr uint32_t kAlpha = 0xFF000000, kGreen = 0x0000FF00, kByte = 0xFF;
    return blue_first ? kAlpha | (pixel & kGreen) | (pixel >> 16 & kByte) | (pixel & kByte) << 16 : kAlpha | pixel;
}

// Where the picture's far corner is on the entity that shows it.
Vec2 far_corner(const ProgramPictures::Show& show, Vec2 frame) {
    return show.max.x > show.min.x && show.max.y > show.min.y ? show.max : Vec2{show.min.x + frame.x, show.min.y + frame.y};
}

surface::Surface surface_of(const ProgramPictures::Show& show, const display::Frame& f) {
    surface::Surface s;
    s.width = f.width;
    s.height = f.height;
    s.min = show.min;
    s.max = far_corner(show, {float(f.width), float(f.height)});
    s.colours = surface::Colours::Srgb;
    return s;
}

void finished(int connection, uint64_t sequence) {
    display::FrameDone done;
    done.sequence = sequence;
    ::send(connection, &done, sizeof(done), MSG_NOSIGNAL | MSG_DONTWAIT);
}

bool same(const surface::Surface& a, const surface::Surface& b) {
    return a.width == b.width && a.height == b.height && a.min.x == b.min.x && a.min.y == b.min.y && a.max.x == b.max.x && a.max.y == b.max.y;
}

} // namespace

ProgramPictures::ProgramPictures(std::string shaders, OpenGpu open)
    : shaders_(std::move(shaders)), open_gpu_(std::move(open)), wake_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)), thread_([this](std::stop_token stop) { run(stop); }) {}

ProgramPictures::~ProgramPictures() {
    thread_.request_stop();
    ::eventfd_write(wake_.get(), 1);
    thread_.join();
}

void ProgramPictures::read(From from, Fd channel) {
    {
        const std::lock_guard lock(mu_);
        started_.push_back({from, std::move(channel)});
    }
    ::eventfd_write(wake_.get(), 1);
}

process::Windows ProgramPictures::windows() {
    process::Windows out;
    out.frames = [this](Id program, bool hook, Fd channel) { read({program, hook}, std::move(channel)); };
    out.part = [this](Id stream, Vec2 at) { return part(stream, at); };
    out.rate = [this](Id program) { return rate(program); };
    out.pointer = [this](Id program) { return pointer(program); };
    out.gpu = gpu_file;
    return out;
}

void ProgramPictures::follow(const std::map<uint64_t, Show>& shows, float steps_a_second, uint64_t step, const OpenStream& open_stream) {
    steps_a_second_ = steps_a_second;
    step_ = step;
    bool other = false;
    {
        const std::lock_guard lock(mu_);
        other = std::erase_if(wanted_, [&](const auto& w) { return !shows.contains(w.first); });
        for (const auto& [stream, show] : shows) {
            const auto [at, fresh] = wanted_.try_emplace(stream);
            if (fresh) at->second.records = open_stream(Id(stream));
            at->second.show = show;
            other |= fresh;
        }
    }
    if (other) ::eventfd_write(wake_.get(), 1);
}

std::optional<Vec2> ProgramPictures::size(From from) const {
    const std::lock_guard lock(mu_);
    const auto at = sizes_.find(from);
    return at == sizes_.end() ? std::nullopt : std::optional(at->second);
}

std::optional<Vec2> ProgramPictures::part(Id stream, Vec2 at) const {
    const std::lock_guard lock(mu_);
    const auto wanted = wanted_.find(stream.v);
    const auto size = wanted == wanted_.end() ? sizes_.end() : sizes_.find(wanted->second.show.from);
    if (size == sizes_.end()) return std::nullopt;
    const Vec2 min = wanted->second.show.min, max = far_corner(wanted->second.show, size->second);
    return Vec2{(at.x - min.x) / (max.x - min.x), (at.y - min.y) / (max.y - min.y)};
}

float ProgramPictures::rate(Id program) const {
    const std::lock_guard lock(mu_);
    float most = 0;
    for (const auto& [stream, wanted] : wanted_) {
        const Show& show = wanted.show;
        if (show.from.program == program) most = std::max(most, show.settings.video_rate > 0 ? std::min(show.settings.video_rate, show.rate) : show.rate);
    }
    return most > 0 ? most : Show{}.rate;
}

process::PointerNews ProgramPictures::pointer(Id program) const {
    const std::lock_guard lock(mu_);
    const auto at = pointers_.find(From{program});
    return at == pointers_.end() ? process::PointerNews{} : at->second;
}

std::string ProgramPictures::failure(uint64_t stream) const {
    const std::lock_guard lock(mu_);
    const auto at = failures_.find(stream);
    return at == failures_.end() ? std::string() : at->second;
}

std::vector<std::string> ProgramPictures::problems() {
    const std::lock_guard lock(mu_);
    return std::exchange(problems_, {});
}

void ProgramPictures::report(std::string problem) {
    const std::lock_guard lock(mu_);
    problems_.push_back(std::move(problem));
}

void ProgramPictures::run(std::stop_token stop) {
    while (!stop.stop_requested()) {
        hear();
        open();
        for (auto& [of, source] : sources_) read(source);
        std::erase_if(shown_, [](const auto& s) { return s.second.leaving && (!s.second.picture || s.second.picture->end()); });
        for (auto& [stream, s] : shown_)
            if (s.picture && !s.leaving) show(s);
        for (auto& [of, source] : sources_) {
            if (source.reads) gpu_->device->wait(std::exchange(source.reads, 0));
            if (!std::exchange(source.wanted, false)) give_back(source);
        }
        std::erase_if(sources_, [&](auto& s) {
            const bool ended = !s.second.shared && s.second.connections.empty();
            if (ended) forget(s.second);
            return ended;
        });
        tell();
        wait();
    }
    shown_.clear();
}

// What the other threads asked for since.
void ProgramPictures::hear() {
    eventfd_t count;
    ::eventfd_read(wake_.get(), &count);
    const std::lock_guard lock(mu_);
    for (auto& [from, channel] : started_) {
        Source& source = sources_[from];
        forget(source);
        source = {};
        (from.hook ? source.shared : source.connections.emplace_back().channel) = std::move(channel);
    }
    started_.clear();
    for (auto& [stream, wanted] : wanted_) shown_[stream].show = wanted.show;
    for (auto& [stream, s] : shown_) {
        const auto wanted = wanted_.find(stream);
        // One that was taken away and wired again meanwhile begins anew.
        s.leaving |= wanted == wanted_.end() || (s.picture && wanted->second.records);
        if (s.leaving || s.picture || !gpu_ || !gpu_->passes) continue;
        s.picture = std::make_unique<Picture>(*gpu_->device, *gpu_->passes, gpu_->encoders.get(), std::move(wanted->second.records));
    }
}

void ProgramPictures::open() {
    if (gpu_ || shown_.empty()) return;
    if (!opening_.valid()) opening_ = std::async(std::launch::async, open_gpu_, shaders_);
    if (opening_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    gpu_ = opening_.get();
    for (const std::string& problem : {gpu_->passes ? std::string() : gpu_->why, gpu_->no_video})
        if (!problem.empty()) report(problem);
}

void ProgramPictures::read(Source& from) {
    for (int i = 0; i < kMessagesAtOnce && from.shared; ++i) {
        std::string why;
        if (auto connection = process::hook::accept(from.shared.get(), &why)) from.connections.push_back({std::move(*connection)});
        else if (why.empty()) break;
        else if (why == process::hook::kClosed) from.shared.reset();
        else if (from.broken.empty()) from.broken = kNoPicture + why;
    }
    for (Connection& connection : from.connections)
        for (int i = 0; i < kMessagesAtOnce && connection.channel && read_message(from, connection); ++i) {}
    std::erase_if(from.connections, [](const Connection& c) { return !c.channel; });
}

// Whether one was there. An older frame that no picture took is left out, also when the GPU drew it so slowly that a newer one is here.
bool ProgramPictures::read_message(Source& from, Connection& connection) {
    const int channel = connection.channel.get();
    std::string why;
    std::optional<display::Message> message = display::receive(channel, &why);
    if (auto* f = message ? std::get_if<display::ReceivedFrame>(&*message) : nullptr) {
        if (f->frame.sequence < connection.newest) {
            finished(channel, f->frame.sequence);
            return true;
        }
        connection.newest = f->frame.sequence;
        give_back(from);
        from.newest = std::move(*f);
        from.owed = channel;
        from.frame = ++came_;
    } else if (auto* cursor = message ? std::get_if<display::ReceivedCursor>(&*message) : nullptr) {
        from.pointer.cursor = std::make_shared<const display::ReceivedCursor>(std::move(*cursor));
    } else if (const auto* state = message ? std::get_if<display::PointerState>(&*message) : nullptr) {
        from.pointer.state = *state;
        from.pointer.moves += state->constraint != display::Constraint::Locked;
    } else if (why == display::kClosed) {
        if (from.owed == channel) from.owed = -1;
        connection.channel.reset();
    } else if (!why.empty() && from.broken.empty()) {
        from.broken = kNoPicture + why;
    }
    return message || !why.empty();
}

// Its pixels can still be read after that, until the program draws its next frame there.
void ProgramPictures::give_back(Source& from) {
    if (from.owed >= 0) finished(std::exchange(from.owed, -1), from.newest->frame.sequence);
}

// Takes the newest frame into a stream's picture, once it is its turn and there is room.
void ProgramPictures::show(Shown& s) {
    const Clock::time_point now = Clock::now();
    if (!s.waits) s.steps += std::chrono::duration<double>(now - s.looked).count() * double(steps_a_second_);
    s.looked = now;
    s.picture->listen();
    if (std::string problem = s.picture->problem(); !problem.empty()) report(std::move(problem));
    Sending how = sending(s.show.settings, steps_a_second_, uint64_t(s.steps));
    // A program draws by itself and in its display's size, so its video has the rate that code wrote or else the iPad's, and no side is too long for it.
    how.rate = std::max(s.show.settings.video_rate > 0 ? s.show.settings.video_rate : s.show.rate, kLeastRate);
    how.video_side = 0;
    const auto source = sources_.find(s.show.from);
    Source* from = source == sources_.end() || !source->second.newest || !source->second.broken.empty() ? nullptr : &source->second;
    s.waits = from && s.show.seen && (s.frame != from->frame || !s.failed.empty() || !same(surface_of(s.show, from->newest->frame), s.picture->surface()));
    if (s.waits && now >= s.turn && s.picture->free()) take(s, *from, how);
    else s.picture->sharpen(how);
    // What failed is tried again without holding up the program, as its pixels can still be read then.
    if (s.waits && s.failed.empty()) from->wanted = true;
}

void ProgramPictures::take(Shown& s, Source& from, const Sending& how) {
    const display::Frame& f = from.newest->frame;
    const surface::Surface next = surface_of(s.show, f);
    const bool other = !s.picture->pixels() || !same(next, s.picture->surface());
    if (other && !s.picture->idle()) return;
    s.waits = false;
    s.frame = from.frame;
    s.failed.clear();
    const auto fail = [&](std::string why) {
        s.failed = std::move(why);
        s.turn = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(kTryAgainSeconds));
    };
    VulkanDevice& device = *gpu_->device;
    if (std::max(f.width, f.height) > surface::kMaxSide)
        return fail("its program's window is larger than a picture can be, " + std::to_string(surface::kMaxSide) + " pixels a side");
    std::string why;
    const DeviceHandle drawn = f.shared_memory ? upload(from, &why) : import(from, &why);
    if (!drawn) return fail(why);
    if (other && !s.picture->begin(next, how)) return fail("the GPU has no memory for its picture");
    if (!f.shared_memory) device.borrow(drawn);
    const bool taken = s.picture->take(drawn, step_, how, &why, true);
    if (!f.shared_memory) from.reads = device.hand_back(drawn, nullptr);
    if (!taken) return fail(why.empty() ? "the GPU took nothing of it" : why);
    ++taken_;
    const auto now = Clock::now();
    const double rate = s.picture->plays(how) ? how.rate : std::max(s.show.settings.exact_rate, kLeastRate);
    s.turn = std::max(s.turn + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1 / rate)), now);
}

// The program's buffer itself as a texture, imported when it first comes.
DeviceHandle ProgramPictures::import(Source& from, std::string* why) {
    const display::ReceivedFrame& newest = *from.newest;
    const display::Frame& f = newest.frame;
    struct stat file {};
    ::fstat(newest.fds.front().get(), &file);
    DmaBuf buffer{-1, f.width, f.height, blue_first(f.format), f.modifier, f.planes, std::to_array(f.offsets), std::to_array(f.strides)};
    auto image = std::find_if(from.images.begin(), from.images.end(), [&](const Image& i) { return i.file == file.st_ino && i.buffer == buffer; });
    if (image == from.images.end()) {
        DmaBuf theirs = buffer;
        theirs.fd = newest.fds.front().get();
        const DeviceHandle texture = gpu_->device->import_texture(theirs, why);
        if (!texture) {
            why->insert(0, "the main node's GPU, " + gpu_->device->description() + ", can't read its program's buffers: ");
            return kNoHandle;
        }
        if (from.images.size() == kImages) {
            const auto oldest = std::min_element(from.images.begin(), from.images.end(), [](const Image& a, const Image& b) { return a.used < b.used; });
            gpu_->device->destroy(oldest->texture);
            from.images.erase(oldest);
        }
        from.images.push_back({file.st_ino, buffer, texture});
        image = std::prev(from.images.end());
    }
    image->used = from.frame;
    return image->texture;
}

// The pixels of a program that draws without a GPU. Read and not mapped, as a program that makes its buffer smaller would end whoever has it mapped.
DeviceHandle ProgramPictures::upload(Source& from, std::string* why) {
    if (from.uploaded_frame == from.frame) return from.uploaded;
    const display::Frame& f = from.newest->frame;
    std::vector<uint32_t> pixels(size_t(f.width) * f.height);
    const size_t row = size_t(f.width) * surface::kPixelBytes;
    for (size_t y = 0; y < f.height; ++y) {
        if (::pread(from.newest->fds.front().get(), &pixels[y * f.width], row, off_t(f.offsets[0] + y * f.strides[0])) == ssize_t(row)) continue;
        *why = "its program's buffer is smaller than its picture";
        return kNoHandle;
    }
    const bool blue = blue_first(f.format);
    std::transform(pixels.begin(), pixels.end(), pixels.begin(), [&](uint32_t p) { return opaque(p, blue); });
    VulkanDevice& device = *gpu_->device;
    if (!from.uploaded || from.uploaded_width != f.width || from.uploaded_height != f.height) {
        device.destroy(from.uploaded);
        from.uploaded = device.create_texture({f.width, f.height, Format::RGBA8Unorm, kUseSampled});
        from.uploaded_width = f.width;
        from.uploaded_height = f.height;
    }
    if (from.uploaded) device.write_texture(from.uploaded, std::as_bytes(std::span(pixels)));
    else *why = "the GPU has no memory for its picture";
    from.uploaded_frame = from.uploaded ? from.frame : 0;
    return from.uploaded;
}

void ProgramPictures::forget(Source& from) {
    for (const Image& image : from.images) gpu_->device->destroy(image.texture);
    if (from.uploaded) gpu_->device->destroy(from.uploaded);
}

void ProgramPictures::tell() {
    std::map<From, Vec2> sizes;
    std::map<From, process::PointerNews> pointers;
    for (const auto& [of, source] : sources_) {
        pointers[of] = source.pointer;
        if (source.newest) sizes[of] = {float(source.newest->frame.width), float(source.newest->frame.height)};
    }
    std::map<uint64_t, std::string> failures;
    for (const auto& [stream, s] : shown_) {
        const auto source = sources_.find(s.show.from);
        std::string why = gpu_ && !gpu_->passes ? gpu_->why : source != sources_.end() && !source->second.broken.empty() ? source->second.broken : s.failed;
        if (!why.empty()) failures[stream] = std::move(why);
    }
    const std::lock_guard lock(mu_);
    sizes_ = std::move(sizes);
    pointers_ = std::move(pointers);
    failures_ = std::move(failures);
}

// Until a frame or a wire comes, a frame has its turn, or a picture is due to be looked after, which is once a step.
void ProgramPictures::wait() const {
    std::vector<pollfd> all{{wake_.get(), POLLIN, 0}};
    for (const auto& [of, source] : sources_) {
        if (source.shared) all.push_back({source.shared.get(), POLLIN, 0});
        for (const Connection& connection : source.connections) all.push_back({connection.channel.get(), POLLIN, 0});
    }
    const int step = std::max(kLookAgainMs, int(1000 / steps_a_second_));
    int ms = shown_.empty() ? -1 : step;
    for (const auto& [stream, s] : shown_)
        if (s.waits) ms = std::min(ms, std::max(kLookAgainMs, int(std::chrono::ceil<std::chrono::milliseconds>(s.turn - Clock::now()).count())));
    ::poll(all.data(), all.size(), ms);
}

} // namespace dv::stream
