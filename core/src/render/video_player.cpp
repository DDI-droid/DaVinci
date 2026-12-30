#include "davinci/render/video_player.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <utility>

#include "davinci/lib/board.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/description.hpp"

namespace dv::render {

namespace {

using Clock = std::chrono::steady_clock;
using video::File;
using video::Video;

constexpr uint32_t kHere = 1u << uint32_t(RenderMethod::IPadNative);
// Pictures that are there before they are due, so one that takes long to decode comes in time.
constexpr size_t kAhead = 3;
// The codecs give a picture at most this many places before its turn, as others build on it.
constexpr size_t kReordered = 16;
// How long one frame has pictures decoded, so a dv.render that is switched off soon has none.
constexpr std::chrono::milliseconds kWatch{500};
// A decoder takes memory, so one that has nothing to do is closed.
constexpr std::chrono::seconds kKeepDecoder{3};
constexpr std::chrono::seconds kAskAgain{1};
// A video that its decoder is too slow for still moves: after this long a picture is shown though it comes late.
constexpr std::chrono::milliseconds kStill{50};
// The most that the last pictures of videos out of view take together.
constexpr uint64_t kUnseenBytes = 128u << 20;
constexpr const char* kCantDecode = "holds pictures that this iPad can't decode: ffmpeg -i <the file> -pix_fmt yuv420p out.mp4 makes one that plays";
constexpr const char* kHdr = "is in HDR, as many phones film, which an iPad can't show here yet: ffmpeg -i <the file> -vf zscale=p=bt709:t=bt709:m=bt709:r=tv:npl=203,format=yuv420p out.mp4 makes one that plays";
const std::string kTooMany = std::string(model::kItsFile) + "waits, as this iPad decodes no more videos at once, and is shown as soon as another stops";

} // namespace

// The thread that decodes one video.
class VideoPlayer::Feed {
public:
    Feed(std::shared_ptr<const PayloadBytes> bytes, std::shared_ptr<const File> file, std::unique_ptr<PictureDecoder> decoder)
        : bytes_(std::move(bytes)), decoder_(std::move(decoder)), file_(std::move(file)), thread_([this] { run(); }) {}
    ~Feed() {
        end();
        thread_.join();
    }

    void end() {
        {
            const std::lock_guard lock(mutex_);
            ending_ = true;
        }
        changed_.notify_one();
    }
    // It also ends by itself, once it had nothing to do for a while or can do nothing.
    bool ended() const { return ended_; }
    bool decoding() const { return open_; }
    void rest() {
        const std::lock_guard lock(mutex_);
        watched_until_ = {};
    }
    // What it knows of the file so far.
    void learn(std::shared_ptr<const File>& file, std::string& problem) const {
        const std::lock_guard lock(mutex_);
        file = file_;
        problem = problem_;
    }
    // Whether this picture was tried and can't be decoded.
    bool gave_up(size_t place) const {
        const std::lock_guard lock(mutex_);
        return spoilt_.contains(place);
    }

    struct Ready {
        size_t place = 0;
        std::shared_ptr<const DecodedPicture> picture;
    };
    // Says which picture is due in this frame and whether those after it are too soon, and gives one that is nearer to it than what is shown.
    std::optional<Ready> newest(size_t due, bool plays, bool loops, size_t shown) {
        std::optional<Ready> out;
        bool news = false;
        {
            const std::lock_guard lock(mutex_);
            const auto now = Clock::now();
            news = now >= watched_until_ || due != due_ || plays != plays_ || loops != loops_;
            watched_until_ = now + kWatch;
            due_ = due;
            plays_ = plays;
            loops_ = loops;
            const auto away = [&](size_t place) { return place > due ? place - due : due - place; };
            if (const auto after = ready_.upper_bound(due); after != ready_.begin()) {
                const auto& [place, picture] = *std::prev(after);
                if (shown == kNone || away(place) < away(shown)) out = {place, picture};
            }
            std::erase_if(ready_, [&](const auto& ready) { return !soon(ready.first); });
        }
        if (news) changed_.notify_one();
        return out;
    }

private:
    void run() {
        if (read())
            while (const std::optional<size_t> place = wait_for_missing()) decode_towards(*place);
        decoder_.reset();
        open_ = false;
        ended_ = true;
    }

    bool read() {
        std::string problem;
        std::shared_ptr<const File> file = file_;
        if (!file)
            if (std::optional<File> read = video::read({bytes_->data(), bytes_->size()}, problem)) file = std::make_shared<const File>(std::move(*read));
        if (file) {
            place_of_.assign(file->pictures.size(), kNone);
            for (size_t place = 0; place < file->in_time.size(); ++place) place_of_[file->in_time[place]] = place;
        }
        const std::lock_guard lock(mutex_);
        file_ = std::move(file);
        if (!file_) problem_ = model::kItsFile + problem;
        return file_ != nullptr;
    }

    // The first picture that is needed and isn't there; nothing once the thread is to end.
    std::optional<size_t> wait_for_missing() {
        std::unique_lock lock(mutex_);
        std::optional<size_t> place;
        const auto needed = [&] {
            place = Clock::now() < watched_until_ ? missing() : std::nullopt;
            return ending_ || place;
        };
        while (!changed_.wait_for(lock, kKeepDecoder, needed)) {
            if (plays_ && Clock::now() < watched_until_) continue;
            // One that waits for a decoder says so only while it is in view.
            problem_.clear();
            ending_ = true;
        }
        return ending_ ? std::nullopt : place;
    }

    std::optional<size_t> missing() const {
        const size_t count = file_->in_time.size();
        for (size_t k = 0; k <= (plays_ ? kAhead : 0); ++k) {
            const size_t place = loops_ ? (due_ + k) % count : due_ + k;
            if (place >= count) break;
            if (!ready_.contains(place) && !spoilt_.contains(place)) return place;
        }
        return std::nullopt;
    }

    // Whether it is due now or in the next few pictures.
    bool soon(size_t place) const {
        if (place == kNone) return false;
        const size_t round = loops_ && place < due_ ? file_->in_time.size() : 0;
        return place + round >= due_ && place + round - due_ <= kAhead + kReordered;
    }

    // One picture: the next if the way there leads on from it, or else the key picture that is nearest before the one that is needed.
    void decode_towards(size_t place) {
        if (!open_ && !open()) return;
        const size_t needed = file_->in_time[place], start = file_->start_for(needed);
        const bool goes_on = next_ <= needed && start <= next_;
        const size_t now = goes_on ? next_ : start;
        next_ = now + 1;
        const bool wanted = place_of_[now] != kNone && (!goes_on || is_wanted(place_of_[now]));
        std::shared_ptr<const DecodedPicture> decoded = decoder_->decode(now, wanted ? std::optional(0u) : std::nullopt);
        if (wanted && now == needed) {
            if (!decoded) return begin_again(place);
            failed_ = 0;
        }
        if (decoded) take(place_of_[now], std::move(decoded));
    }

    bool is_wanted(size_t place) const {
        const std::lock_guard lock(mutex_);
        return soon(place) || (plays_ && place > taken_ && Clock::now() - taken_at_ > kStill);
    }

    bool open() {
        next_ = kNone;
        const PictureDecoder::Opened opened = decoder_->open(*file_, {bytes_->data(), bytes_->size()});
        open_ = opened == PictureDecoder::Opened::Yes;
        std::unique_lock lock(mutex_);
        problem_ = opened == PictureDecoder::Opened::TooMany ? kTooMany : std::string();
        if (opened == PictureDecoder::Opened::No) give_up(kCantDecode);
        if (opened == PictureDecoder::Opened::Hdr) give_up(kHdr);
        if (opened == PictureDecoder::Opened::TooMany) changed_.wait_for(lock, kAskAgain, [&] { return ending_; });
        return open_;
    }

    void take(size_t place, std::shared_ptr<const DecodedPicture> picture) {
        worked_ = true;
        taken_ = place;
        taken_at_ = Clock::now();
        const std::lock_guard lock(mutex_);
        ready_[place] = std::move(picture);
    }

    // The app may have been away and lost its decoder, so one that fails is tried once more with another.
    void begin_again(size_t place) {
        open_ = false;
        if (++failed_ < 2) return;
        const std::lock_guard lock(mutex_);
        spoilt_.insert(place);
        if (!worked_) give_up(kCantDecode);
    }

    void give_up(const char* why) {
        problem_ = std::string(model::kItsFile) + why;
        ending_ = true;
    }

    const std::shared_ptr<const PayloadBytes> bytes_;
    std::unique_ptr<PictureDecoder> decoder_;

    // The thread's own: each picture's place among those shown, the one that the decoder goes on with, how often the one that is needed failed, and the last that came.
    std::vector<size_t> place_of_;
    size_t next_ = kNone, failed_ = 0, taken_ = 0;
    Clock::time_point taken_at_;
    bool worked_ = false;

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    // Set once, by the thread, which reads it freely.
    std::shared_ptr<const File> file_;
    std::string problem_;
    std::map<size_t, std::shared_ptr<const DecodedPicture>> ready_;
    std::set<size_t> spoilt_;
    size_t due_ = 0;
    bool plays_ = false, loops_ = false, ending_ = false;
    Clock::time_point watched_until_;
    std::atomic<bool> open_ = false, ended_ = false;
    std::thread thread_;
};

VideoPlayer::VideoPlayer(World& w, Device& device, GpuScene& scene, Decoders decoders)
    : w_(w), device_(device), scene_(scene), decoders_(std::move(decoders)) {}

VideoPlayer::~VideoPlayer() {
    for (auto& [v, s] : shown_) take_away(Id(v), s);
}

void VideoPlayer::update(const ViewParams& view) {
    const Clock::time_point now = Clock::now();
    std::vector<Id> here;
    w_.query<const Video>().each([&](Id id, const Video&) {
        if (draws(id)) here.push_back(id);
    });
    for (const Id id : here) {
        Shown& s = shown_[id.v];
        s.before.reset();
        learn(id, s);
        const Video& v = *w_.get<Video>(id);
        if (s.source != v.source) read_another(s, v.source);
        const WorldPlacement* at = scene_.drawn_at(id);
        if (!at || !in_view(view, *at, w_.has<Bounds>(id))) continue;
        s.seen = now;
        follow(id, v, s);
    }
    std::erase_if(shown_, [&](auto& known) {
        const bool gone = !draws(Id(known.first));
        if (gone) take_away(Id(known.first), known.second);
        return gone;
    });
    drop_unseen(now);
    std::erase_if(ending_, [](const auto& feed) { return feed->ended(); });
}

void VideoPlayer::rest() {
    for (const auto& [v, s] : shown_)
        if (s.feed) s.feed->rest();
}

uint32_t VideoPlayer::decoding() const {
    return uint32_t(std::ranges::count_if(shown_, [](const auto& known) { return known.second.feed && known.second.feed->decoding(); }));
}

bool VideoPlayer::draws(Id id) const {
    if (!w_.alive(id) || !w_.has<Video>(id) || w_.has<RenderDescription>(id)) return false;
    const auto known = shown_.find(id.v);
    return scene_.draws(id, kHere) || (known != shown_.end() && shows(id, known->second));
}

bool VideoPlayer::shows(Id id, const Shown& s) const {
    const NodePicture* picture = scene_.picture(id);
    return picture && s.texture && picture->texture == s.texture;
}

void VideoPlayer::learn(Id id, Shown& s) {
    if (!s.feed) return;
    const bool ended = s.feed->ended();
    s.feed->learn(s.file, s.problem);
    if (ended) s.feed.reset();
    if (s.file || !s.problem.empty()) model::tell_of_file(w_, id, s.problem);
}

// The picture stays until there is one of the new file.
void VideoPlayer::read_another(Shown& s, Hash128 source) {
    end(std::move(s.feed));
    s.source = source;
    s.file.reset();
    s.problem.clear();
    s.place = s.gave_up = kNone;
}

void VideoPlayer::follow(Id id, const Video& v, Shown& s) {
    if (!s.feed && !s.problem.empty()) return;
    const size_t due = s.file ? s.file->place_at(video::position(w_, id, scene_.shown_time())) : 0;
    const bool plays = v.playing && v.rate > 0;
    if (s.gave_up != due) s.gave_up = kNone;
    if (!s.feed) {
        if (s.file && (s.place == due || s.gave_up == due) && !plays) return;
        s.feed = open_feed(id, s);
    }
    if (!s.feed || !s.file) return;
    if (auto ready = s.feed->newest(due, plays, v.loop, s.place)) show(id, s, ready->place, std::move(ready->picture));
    if (s.feed->gave_up(due)) s.gave_up = due;
}

std::unique_ptr<VideoPlayer::Feed> VideoPlayer::open_feed(Id id, const Shown& s) {
    const Payloads::For look(w_.payloads(), id);
    if (!w_.payloads().fetch(s.source, w_.step_number())) return nullptr;
    std::unique_ptr<PictureDecoder> decoder = decoders_();
    return decoder ? std::make_unique<Feed>(w_.payloads().share(s.source), s.file, std::move(decoder)) : nullptr;
}

void VideoPlayer::show(Id id, Shown& s, size_t place, std::shared_ptr<const DecodedPicture> picture) {
    const DeviceHandle texture = picture->texture(device_);
    Bounds b;
    if (!texture || !video::bounds(w_, id, b)) return;
    surface::Surface area;
    area.width = s.file->turns % 2 ? s.file->height : s.file->width;
    area.height = s.file->turns % 2 ? s.file->width : s.file->height;
    area.min = {b.min.x, b.min.y};
    area.max = {b.max.x, b.max.y};
    scene_.show_picture(id, {texture, area, scene_.shown_step()});
    device_.destroy(std::exchange(s.texture, texture));
    s.before = std::exchange(s.picture, std::move(picture));
    s.place = place;
}

void VideoPlayer::take_away(Id id, Shown& s) {
    if (shows(id, s)) scene_.drop_picture(id);
    device_.destroy(std::exchange(s.texture, kNoHandle));
    s.picture.reset();
    s.place = s.gave_up = kNone;
    end(std::move(s.feed));
    if (s.problem != kTooMany) return;
    s.problem.clear();
    if (w_.alive(id)) model::tell_of_file(w_, id, {});
}

void VideoPlayer::end(std::unique_ptr<Feed> feed) {
    if (!feed) return;
    feed->end();
    ending_.push_back(std::move(feed));
}

// Those that were in view last stay.
void VideoPlayer::drop_unseen(Clock::time_point now) {
    const auto bytes = [](const Shown& s) { return s.file ? uint64_t(s.file->width) * s.file->height * 4 : 0; };
    uint64_t kept = 0;
    std::vector<std::pair<Clock::time_point, uint64_t>> unseen;
    for (auto& [v, s] : shown_) {
        if (s.seen == now || !s.texture) continue;
        kept += bytes(s);
        unseen.push_back({s.seen, v});
    }
    if (kept <= kUnseenBytes) return;
    std::ranges::sort(unseen);
    for (const auto& [seen, v] : unseen) {
        if (kept <= kUnseenBytes) break;
        Shown& s = shown_.at(v);
        kept -= bytes(s);
        take_away(Id(v), s);
    }
}

} // namespace dv::render
