#include "picture.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace dv::stream {

using namespace render;

namespace {

// A record of exact squares is closed at this size, so video never waits long behind one.
constexpr size_t kRecordBytes = 128 << 10;
// The most exact bytes one shot sends; the rest goes with the next ones, after anything that moved meanwhile.
constexpr size_t kShotBytes = 512 << 10;
// Beside a video that plays, still squares take turns: this many are looked at and this much is sent with each of its pictures.
constexpr size_t kSquaresBesideVideo = 32, kBytesBesideVideo = 64 << 10;
// An encoder without a picture for this long is given back.
constexpr std::chrono::seconds kKeepEncoder{2};
// How long after an encoder was refused or failed the next one is asked for.
constexpr std::chrono::seconds kAskAgain{2};
// Records remembered, for one that is lost.
constexpr size_t kRemembered = 256;
constexpr uint32_t kLeastVideoSide = 256;
constexpr uint32_t kStrideAlign = 256;
// A video this many times larger than its surface gives way to a smaller one.
constexpr uint64_t kMuchLarger = 4;

// The next of four sizes to each doubling, so that a surface can grow by about a fifth in its video.
uint32_t roomy(uint32_t side) {
    side = std::max(side, kLeastVideoSide);
    const uint32_t quarter = std::bit_floor(side) / 4;
    return std::min(uint32_t(align_up(side, quarter)), surface::kMaxSide);
}

// Bits a second for a video of this many pixels: 20 million at 1080p, 50 million at 4K.
uint32_t usual_bits(uint32_t width, uint32_t height) {
    constexpr double kFullHd = 1920 * 1080, kAtFullHd = 20e6, kMorePerFullHd = 10e6;
    const double full_hds = double(width) * height / kFullHd;
    return uint32_t(full_hds <= 1 ? std::max(0.1, full_hds) * kAtFullHd : kAtFullHd + (full_hds - 1) * kMorePerFullHd);
}

uint32_t bits_for(const Sending& how, uint32_t width, uint32_t height) {
    return how.bits_per_second ? how.bits_per_second : usual_bits(width, height);
}

// Whether a surface goes on in this video, which it does at a new scale, so that needs no new beginning.
bool goes_on(const VideoFormat& f, const surface::Surface& s, const Sending& how) {
    const bool fits = s.width <= f.width && s.height <= f.height && uint64_t(f.width) * f.height <= kMuchLarger * roomy(s.width) * roomy(s.height);
    return fits && f.rate == how.rate && f.bits_per_second == bits_for(how, f.width, f.height);
}

Layout layout_of(const surface::Surface& s, bool first) {
    return {s.width, s.height, (s.width + surface::kSquare - 1) / surface::kSquare, uint32_t(first)};
}

} // namespace

Picture::Picture(VulkanDevice& device, const Passes& passes, Encoders* encoders, std::unique_ptr<Records> records)
    : device_(device), passes_(passes), encoders_(encoders), records_(std::move(records)) {
    for (size_t i = 0; i < kShots; ++i) shots_[i].number = i;
    thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
}

Picture::~Picture() {
    thread_.request_stop();
    thread_.join();
    drop_inputs();
    drop_buffers();
}

bool Picture::end() {
    thread_.request_stop();
    return ended_.load(std::memory_order_acquire);
}

void Picture::listen() {
    const std::vector<uint64_t> lost = records_->lost();
    const bool beginning = records_->beginning_wanted();
    std::lock_guard g(mu_);
    for (uint64_t record : lost)
        for (const Sent& s : sent_) {
            if (s.record != record) continue;
            squares_.lose(s.squares);
            if (s.picture) lost_picture_ = lost_picture_ ? std::min(lost_picture_, s.picture) : s.picture;
        }
    if (!beginning || begins_) return;
    squares_.lose();
    begins_ = from_nothing_ = true;
}

bool Picture::free() const { return !shots_[next_].busy.load(std::memory_order_acquire) && records_->ready(); }

bool Picture::idle() const {
    return std::none_of(shots_.begin(), shots_.end(), [](const Shot& s) { return s.busy.load(std::memory_order_acquire); });
}

bool Picture::moves(const Sending& how) const {
    std::lock_guard g(mu_);
    return how.encoder && squares_.moving(how.counted, how.rule);
}

std::string Picture::problem() {
    std::lock_guard g(mu_);
    return std::exchange(problem_, {});
}

void Picture::refuse(const std::string& why) {
    std::lock_guard g(mu_);
    refused_ = true;
    refused_at_ = Clock::now();
    if (!std::exchange(told_, true)) problem_ = "no video encoder: " + why;
}

bool Picture::waits() const {
    std::lock_guard g(mu_);
    return refused_ && Clock::now() - refused_at_ < kAskAgain;
}

void Picture::drop() {
    drop_inputs();
    drop_buffers();
}

void Picture::drop_buffers() {
    for (DeviceHandle* h : {&pixels_, &found_}) device_.destroy(std::exchange(*h, kNoHandle));
    for (Shot& s : shots_) {
        device_.destroy(std::exchange(s.asks, kNoHandle));
        for (ReadBack* r : {&s.found, &s.copied}) device_.destroy(std::exchange(*r, {}).buffer);
    }
    pixel_bytes_ = square_room_ = 0;
}

bool Picture::make_buffers(uint64_t bytes, uint32_t squares) {
    if (bytes <= pixel_bytes_ && squares <= square_room_) return true;
    drop_buffers();
    if (bytes > device_.limits().storage_range) return false;
    const uint64_t each = uint64_t(squares) * sizeof(uint32_t);
    pixels_ = device_.create_buffer({bytes, kUseStorage});
    found_ = device_.create_buffer({each, kUseStorage});
    bool made = pixels_ && found_;
    for (Shot& s : shots_) {
        s.asks = device_.create_buffer({kAsksAt + each, kUseStorage | kUseUniform | kUseUpload});
        s.found = device_.create_read_back(each).value_or(ReadBack{});
        s.copied = device_.create_read_back(bytes).value_or(ReadBack{});
        made = made && s.asks && s.found.buffer && s.copied.buffer;
    }
    if (!made) {
        drop_buffers();
        return false;
    }
    pixel_bytes_ = bytes;
    square_room_ = squares;
    return true;
}

void Picture::drop_inputs() {
    for (DeviceHandle h : input_buffers_) device_.destroy(h);
    input_buffers_.clear();
    video_.reset();
}

void Picture::clear_inputs() {
    for (DeviceHandle h : input_buffers_) device_.zero_buffer(h);
}

void Picture::fit_video(const surface::Surface& s, const Sending& how) {
    if (!how.encoder || (how.video_side && std::max(s.width, s.height) > how.video_side)) return drop_inputs();
    if (video_ && goes_on(video_->format, s, how)) return;
    drop_inputs();
    if (waits()) return;
    if (!encoders_) return refuse("this machine has none");
    auto video = std::make_shared<Video>();
    VideoFormat& f = video->format;
    f.width = roomy(s.width);
    f.height = roomy(s.height);
    f.stride = uint32_t(align_up(size_t(f.width) * surface::kPixelBytes, kStrideAlign));
    f.rate = how.rate;
    f.bits_per_second = bits_for(how, f.width, f.height);
    for (size_t i = 0; i < kShots; ++i) {
        std::unique_ptr<EncoderInput> input = encoders_->make_input(device_, uint64_t(f.stride) * f.height);
        if (!input) {
            drop_inputs();
            return refuse("it cannot read this GPU's memory");
        }
        input_buffers_.push_back(input->buffer);
        video->inputs.push_back(std::move(input));
    }
    clear_inputs();
    video_ = std::move(video);
}

bool Picture::begin(surface::Surface next, const Sending& how) {
    const uint32_t squares = surface::square_count(next.width, next.height);
    next.number = surface_.number + 1;
    surface_ = next;
    first_ = true;
    // A video that goes on would keep the last surface's pixels beside a smaller one.
    clear_inputs();
    fit_video(next, how);
    if (!make_buffers(uint64_t(next.width) * next.height * surface::kPixelBytes, squares)) {
        drop_inputs();
        return false;
    }
    std::lock_guard g(mu_);
    squares_.reset(squares);
    return true;
}

Picture::Shot* Picture::next_shot() {
    Shot& s = shots_[next_];
    if (s.busy.load(std::memory_order_acquire)) return nullptr;
    next_ = (next_ + 1) % kShots;
    return &s;
}

bool Picture::send_shot(Shot& shot, const Layout& layout, DeviceHandle drawn, std::string* error) {
    device_.write_buffer(shot.asks, 0, std::as_bytes(std::span(&layout, 1)));
    device_.write_buffer(shot.asks, kAsksAt, std::as_bytes(std::span(shot.asked)));
    const Buffers b = buffers(shot);
    if (shot.drawn) passes_.take_drawing(layout, drawn, b);
    passes_.copy_squares(layout, b);
    const uint64_t each = shot.asked.size() * sizeof(uint32_t);
    device_.copy_rows(found_, each, shot.found.buffer, each, each, 1);
    if (shot.drawn && shot.video) {
        const uint64_t row = uint64_t(surface_.width) * surface::kPixelBytes;
        device_.copy_rows(pixels_, row, shot.video->inputs[shot.number]->buffer, shot.video->format.stride, row, surface_.height);
    }
    const DeviceHandle read_back[] = {shot.found.buffer, shot.copied.buffer};
    shot.sending = device_.send(read_back, error);
    if (!shot.sending) return false;
    shot.busy.store(true, std::memory_order_release);
    {
        std::lock_guard g(mu_);
        queue_.push_back(&shot);
    }
    wake_.notify_one();
    return true;
}

// What keeps changing goes as video, so its pixels stay on the GPU; what is still by now goes exactly, whatever moves beside it.
void Picture::ask(Shot& shot) {
    std::lock_guard g(mu_);
    const Sending& how = shot.how;
    std::vector<uint32_t> due = squares_.due(how.counted, how.rule);
    if (encoding_) {
        for (uint32_t i = 0; i < shot.asked.size(); ++i)
            if (squares_.keeps_changing(i, how.counted, how.rule)) shot.asked[i] = kNever;
        std::erase_if(due, [&](uint32_t i) { return squares_.moves(i, how.counted, how.rule); });
        due.resize(std::min(due.size(), kSquaresBesideVideo));
    }
    for (uint32_t i : due) shot.asked[i] = kAlways;
}

bool Picture::take(DeviceHandle drawn, uint64_t step, const Sending& how, std::string* error, bool encoded) {
    Shot* shot = next_shot();
    if (!shot) return false;
    if (idle()) fit_video(surface_, how);
    shot->drawn = true;
    shot->step = taken_at_ = step;
    shot->surface = surface_;
    shot->how = how;
    shot->video = how.encoder ? video_ : nullptr;
    shot->asked.assign(surface::square_count(surface_.width, surface_.height), kIfChanged);
    ask(*shot);
    Layout layout = layout_of(surface_, first_);
    layout.encoded = encoded;
    const bool sent = send_shot(*shot, layout, drawn, error);
    if (sent) first_ = false;
    return sent;
}

void Picture::sharpen(const Sending& how) {
    if (first_ || !idle() || !records_->ready()) return;
    std::vector<uint32_t> due;
    {
        std::lock_guard g(mu_);
        due = squares_.due(how.counted, how.rule);
    }
    if (due.empty()) return;
    Shot* shot = next_shot();
    shot->drawn = false;
    shot->step = taken_at_;
    shot->surface = surface_;
    shot->how = how;
    shot->video = nullptr;
    shot->asked.assign(surface::square_count(surface_.width, surface_.height), kNever);
    for (uint32_t i : due) shot->asked[i] = kAlways;
    send_shot(*shot, layout_of(surface_, false), kNoHandle, nullptr);
}

// Null when it has to stop, or when an encoder has had nothing to do for long enough.
Picture::Shot* Picture::next_queued(std::stop_token stop) {
    std::unique_lock lock(mu_);
    const auto queued = [&] { return !queue_.empty(); };
    if (playing_ ? !wake_.wait_until(lock, stop, encoded_at_ + kKeepEncoder, queued) : !wake_.wait(lock, stop, queued)) return nullptr;
    Shot* shot = queue_.front();
    queue_.pop_front();
    return shot;
}

void Picture::run(std::stop_token stop) {
    while (!stop.stop_requested()) {
        if (Shot* shot = next_queued(stop)) {
            process(*shot);
            shot->video.reset();
            shot->busy.store(false, std::memory_order_release);
        }
        if (playing_ && Clock::now() - encoded_at_ >= kKeepEncoder) stop_playing();
    }
    stop_playing();
    ended_.store(true, std::memory_order_release);
}

void Picture::stop_playing() {
    encoding_ = false;
    if (playing_) playing_->encoder.reset();
    playing_.reset();
}

std::vector<uint32_t> Picture::changed_squares(const Shot& shot) {
    const uint32_t* found = reinterpret_cast<const uint32_t*>(shot.found.bytes);
    std::vector<uint32_t> out;
    bool alpha = false;
    for (uint32_t i = 0; i < shot.asked.size(); ++i) {
        if (found[i] & kChanged) out.push_back(i);
        alpha = alpha || (found[i] & kSeeThrough);
    }
    alpha_ = alpha;
    return out;
}

void Picture::process(Shot& shot) {
    if (!device_.wait(shot.sending)) return;
    std::vector<uint32_t> changed;
    bool video = false;
    if (shot.drawn && !shot.video) stop_playing();
    if (shot.drawn) {
        std::lock_guard g(mu_);
        changed = changed_squares(shot);
        for (uint32_t i : changed) squares_.changed(i, shot.how.counted, shot.how.rule);
        video = shot.video && !squares_.for_video(shot.how.counted, shot.how.rule).empty();
    }
    const std::vector<uint32_t> moving = video ? encode(shot) : std::vector<uint32_t>{};
    pack(shot, exact_squares(shot, changed, moving), moving.empty() ? kShotBytes : kBytesBesideVideo);
}

// What this shot sends besides its video, the most urgent first.
std::vector<uint32_t> Picture::exact_squares(const Shot& shot, const std::vector<uint32_t>& changed, const std::vector<uint32_t>& moving) {
    std::vector<uint32_t> exact;
    size_t next = 0;
    for (uint32_t i = 0; i < shot.asked.size(); ++i) {
        const bool now = next < changed.size() && changed[next] == i;
        next += now;
        if (now ? shot.asked[i] != kNever : shot.asked[i] == kAlways) exact.push_back(i);
    }
    std::erase_if(exact, [&](uint32_t i) { return std::binary_search(moving.begin(), moving.end(), i); });
    // From where the last one stopped, so that none waits forever when more changes than goes out.
    std::rotate(exact.begin(), std::lower_bound(exact.begin(), exact.end(), turn_), exact.end());
    // The newest image at once: what only gets sharper goes after what the iPad lacks.
    std::lock_guard g(mu_);
    std::stable_partition(exact.begin(), exact.end(), [&](uint32_t i) { return squares_.lacks(i); });
    return exact;
}

bool Picture::has_encoder(const Shot& shot) {
    // One made without transparency cannot show it.
    if (playing_ && (playing_ != shot.video || (alpha_ && !playing_->format.alpha))) stop_playing();
    if (playing_) return true;
    if (waits()) return false;
    Video& video = *shot.video;
    video.format.alpha = alpha_;
    std::string why;
    video.encoder = encoders_->open(video.format, video.inputs, &why);
    if (!video.encoder) {
        refuse(why);
        return false;
    }
    playing_ = shot.video;
    encoded_at_ = Clock::now();
    encoding_ = true;
    std::lock_guard g(mu_);
    refused_ = false;
    from_nothing_ = true;
    return true;
}

// Sends what moves as one picture of the video, and says which squares those were.
std::vector<uint32_t> Picture::encode(const Shot& shot) {
    if (!has_encoder(shot)) return {};
    bool from_nothing = false;
    uint32_t lost = 0;
    {
        std::lock_guard g(mu_);
        from_nothing = from_nothing_;
        lost = std::exchange(lost_picture_, 0);
    }
    if (lost) playing_->encoder->lost(lost);
    std::optional<EncodedPicture> picture = playing_->encoder->encode(uint32_t(shot.number), ++pictures_, from_nothing);
    if (!picture) {
        stop_playing();
        refuse("it failed");
        return {};
    }
    encoded_at_ = Clock::now();
    std::lock_guard g(mu_);
    told_ = false;
    // Someone who came meanwhile cannot use a picture that builds on others; the next one is for them.
    if (begins_ && picture->after) return {};
    const std::vector<uint32_t> squares = squares_.for_video(shot.how.counted, shot.how.rule);
    Squares after = squares_;
    after.sent_as_video(squares);
    surface::Head head{begins_, after.whole(), after.current(), shot.step, shot.surface};
    head.surface.alpha = alpha_;
    if (!put(surface::write_video(head, {pictures_, picture->after, squares, picture->hevc}), shot.step, head.begins, pictures_, squares)) {
        from_nothing_ = true;
        return {};
    }
    if (picture->after == 0) from_nothing_ = false;
    squares_ = std::move(after);
    return squares;
}

// Packs the squares one after another; a record goes out as soon as it is full.
void Picture::pack(const Shot& shot, const std::vector<uint32_t>& squares, size_t most) {
    const uint8_t* pixels = reinterpret_cast<const uint8_t*>(shot.copied.bytes);
    const size_t stride = size_t(shot.surface.width) * surface::kPixelBytes;
    std::vector<std::byte> packed;
    std::vector<std::pair<uint32_t, size_t>> ends;
    size_t total = 0;
    auto flush = [&] {
        std::vector<surface::Square> ready;
        size_t from = 0;
        for (const auto& [index, end] : ends) {
            ready.push_back({index, std::span(packed).subspan(from, end - from)});
            from = end;
        }
        total += packed.size();
        const bool put = ready.empty() || put_squares(shot, ready);
        packed.clear();
        ends.clear();
        return put && total < most;
    };
    for (uint32_t i : squares) {
        const surface::Area a = surface::square_area(shot.surface.width, shot.surface.height, i);
        surface::pack(pixels + a.y * stride + size_t(a.x) * surface::kPixelBytes, stride, a.width, a.height, packed);
        ends.push_back({i, packed.size()});
        if (packed.size() >= std::min(kRecordBytes, most) && !flush()) return;
    }
    flush();
}

bool Picture::put_squares(const Shot& shot, std::span<const surface::Square> squares) {
    std::vector<uint32_t> indices;
    for (const surface::Square& s : squares) indices.push_back(s.index);
    std::lock_guard g(mu_);
    Squares after = squares_;
    for (uint32_t i : indices) after.sent_exactly(i);
    surface::Head head{begins_, after.whole(), after.current(), shot.step, shot.surface};
    head.surface.alpha = alpha_;
    if (!put(surface::write_squares(head, squares), shot.step, head.begins, 0, std::move(indices))) return false;
    squares_ = std::move(after);
    turn_ = squares.back().index + 1;
    return true;
}

// With the lock held: what is told of the squares and what was put never disagree.
bool Picture::put(std::vector<std::byte> record, uint64_t step, bool begins, uint32_t picture, std::vector<uint32_t> squares) {
    if (!records_->put(std::move(record), step, begins)) return false;
    if (begins) begins_ = false;
    sent_.push_back({++records_put_, picture, std::move(squares)});
    if (sent_.size() > kRemembered) sent_.pop_front();
    return true;
}

} // namespace dv::stream
