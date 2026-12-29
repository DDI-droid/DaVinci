// The node's side of the display channel: what a compositor sends is checked before anything maps or uses it.
#include <doctest/doctest.h>

#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cmath>
#include <cstring>
#include <numbers>

#include "davinci/process/display.hpp"
#include "packets.hpp"

using namespace dv::process;
using namespace dv::process::display;
using namespace dv::process::test;

namespace {

constexpr uint32_t kWidth = 64, kHeight = 32;
constexpr uint32_t kCursorSide = 16;
constexpr double kHalfPi = std::numbers::pi / 2;
constexpr double kQuarterPi = std::numbers::pi / 4;

struct Pair {
    Fd node, compositor;
    Pair() {
        int sv[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
        node.reset(sv[0]);
        compositor.reset(sv[1]);
    }
};

Fd memory(size_t size) {
    Fd fd(::memfd_create("dv-display-test", MFD_CLOEXEC));
    REQUIRE(::ftruncate(fd.get(), off_t(size)) == 0);
    return fd;
}

Frame good_frame() {
    Frame f;
    f.sequence = 1;
    f.width = kWidth;
    f.height = kHeight;
    f.format = kFormats[0];
    f.planes = 1;
    f.strides[0] = kWidth * kBytesPerPixel;
    f.shared_memory = 1;
    return f;
}

Cursor image_cursor() {
    Cursor c;
    c.kind = CursorKind::Image;
    c.width = c.height = kCursorSide;
    c.stride = kCursorSide * kBytesPerPixel;
    return c;
}

template <class M>
std::string rejection(M m, const std::vector<int>& fds, size_t size = sizeof(M)) {
    Pair p;
    m.header.size = uint32_t(size);
    send_packet(p.compositor.get(), &m, size, fds);
    std::string error;
    auto r = receive(p.node.get(), &error);
    CHECK_FALSE(r);
    return error;
}

template <class M>
std::optional<Message> round_trip(const M& m, const std::vector<int>& fds = {}) {
    Pair p;
    send_packet(p.compositor.get(), &m, sizeof(m), fds);
    std::string error;
    auto r = receive(p.node.get(), &error);
    CHECK_MESSAGE(r, error);
    return r;
}

} // namespace

TEST_CASE("display: a frame whose buffer holds it is accepted with its fd") {
    Pair p;
    Fd buffer = memory(size_t(kWidth) * kBytesPerPixel * kHeight);
    Frame f = good_frame();
    send_packet(p.compositor.get(), &f, sizeof(f), {buffer.get()});
    std::string error;
    auto r = receive(p.node.get(), &error);
    REQUIRE_MESSAGE(r, error);
    auto* frame = std::get_if<ReceivedFrame>(&*r);
    REQUIRE(frame);
    CHECK(frame->frame.width == kWidth);
    CHECK(frame->fds.size() == 1);
    CHECK_FALSE(receive(p.node.get(), &error));
    CHECK(error.empty());
}

TEST_CASE("display: a sender that closed reads as closed, even with the node's messages left unread") {
    for (bool unread : {false, true}) {
        Pair p;
        FrameDone done;
        if (unread) REQUIRE(::send(p.node.get(), &done, sizeof(done), MSG_NOSIGNAL) == ssize_t(sizeof(done)));
        p.compositor.reset();
        std::string error;
        CHECK_FALSE(receive(p.node.get(), &error));
        CHECK(error == kClosed);
    }
}

TEST_CASE("display: forged frames are refused before anything maps them") {
    Fd small = memory(kWidth);
    Fd right = memory(size_t(kWidth) * kBytesPerPixel * kHeight);
    int pipe_fds[2];
    REQUIRE(::pipe(pipe_fds) == 0);
    Fd pipe_read(pipe_fds[0]), pipe_write(pipe_fds[1]);

    CHECK(rejection(good_frame(), {small.get()}) == "frame buffer smaller than the frame");
    CHECK(rejection(good_frame(), {pipe_read.get()}) == "frame fd is not the buffer it claims");
    CHECK(rejection(good_frame(), {}) == "frame planes do not match its fds");
    Frame dmabuf = good_frame();
    dmabuf.shared_memory = 0;
    CHECK(rejection(dmabuf, {right.get()}) == "frame fd is not the buffer it claims");
    Frame huge = good_frame();
    huge.width = kMaxDimension + 1;
    CHECK(rejection(huge, {right.get()}) == "frame size out of range");
    Frame odd = good_frame();
    odd.format = fourcc('N', 'V', '1', '2');
    CHECK(rejection(odd, {right.get()}) == "unknown frame format");
    Frame narrow = good_frame();
    narrow.strides[0] = kWidth;
    CHECK(rejection(narrow, {right.get()}) == "frame stride too small");
    Frame damage = good_frame();
    damage.damage_width = int32_t(kWidth) + 1;
    CHECK(rejection(damage, {right.get()}) == "frame damage outside the frame");
    CHECK(rejection(good_frame(), {right.get()}, sizeof(Frame) - 1) == "message size does not match its kind");
    Frame unknown = good_frame();
    unknown.header.kind = Kind(99);
    CHECK(rejection(unknown, {}) == "unknown message kind");
}

TEST_CASE("display: every plane of a frame has to lie in the frame's one buffer") {
    const Fd buffer = dmabuf(), other = dmabuf(), shared = memory(kDmabufBytes);
    if (!buffer) return;
    Frame f = good_frame();
    f.shared_memory = 0;
    f.planes = 2;
    f.offsets[1] = f.strides[0] * kHeight;
    f.strides[1] = kWidth;
    CHECK(round_trip(f, {buffer.get(), buffer.get()}));
    CHECK(rejection(f, {buffer.get(), other.get()}) == "frame planes are not in one buffer");
    CHECK(rejection(f, {buffer.get(), shared.get()}) == "frame fd is not the buffer it claims");
    Frame past = f;
    past.offsets[1] = uint32_t(kDmabufBytes);
    CHECK(rejection(past, {buffer.get(), buffer.get()}) == "frame buffer smaller than the frame");
    Frame wide = f;
    wide.strides[1] = uint32_t(kDmabufBytes);
    CHECK(rejection(wide, {buffer.get(), buffer.get()}) == "frame buffer smaller than the frame");
    Frame flat = f;
    flat.strides[1] = 0;
    CHECK(rejection(flat, {buffer.get(), buffer.get()}) == "frame stride too small");
}

TEST_CASE("display: cursors arrive hidden, named or as an image in shared memory") {
    auto hidden = round_trip(Cursor{});
    REQUIRE(hidden);
    CHECK(std::get<ReceivedCursor>(*hidden).cursor.kind == CursorKind::Hidden);

    Cursor named;
    named.kind = CursorKind::Named;
    named.shape = kLastCursorShape;
    auto got = round_trip(named);
    REQUIRE(got);
    CHECK(std::get<ReceivedCursor>(*got).cursor.shape == kLastCursorShape);

    Fd pixels = memory(size_t(kCursorSide) * kCursorSide * kBytesPerPixel);
    auto image = round_trip(image_cursor(), {pixels.get()});
    REQUIRE(image);
    CHECK(std::get<ReceivedCursor>(*image).image);
}

TEST_CASE("display: forged cursors are refused") {
    Fd pixels = memory(size_t(kCursorSide) * kCursorSide * kBytesPerPixel);
    Fd small = memory(kCursorSide);
    Cursor shape;
    shape.kind = CursorKind::Named;
    shape.shape = kLastCursorShape + 1;
    CHECK(rejection(shape, {}) == "unknown cursor shape");
    CHECK(rejection(Cursor{}, {pixels.get()}) == "cursor carries fds it should not");
    CHECK(rejection(image_cursor(), {}) == "cursor image needs one fd");
    CHECK(rejection(image_cursor(), {small.get()}) == "cursor buffer smaller than the image");
    Cursor big = image_cursor();
    big.width = kMaxCursorSide + 1;
    CHECK(rejection(big, {pixels.get()}) == "cursor size out of range");
    Cursor hotspot = image_cursor();
    hotspot.hotspot_x = int32_t(kCursorSide);
    CHECK(rejection(hotspot, {pixels.get()}) == "cursor hotspot outside the image");
    Cursor kind;
    kind.kind = CursorKind(7);
    CHECK(rejection(kind, {}) == "unknown cursor kind");
}

TEST_CASE("display: pointer and text field states are checked") {
    PointerState locked;
    locked.constraint = Constraint::Locked;
    locked.x = 11;
    auto got = round_trip(locked);
    REQUIRE(got);
    CHECK(std::get<PointerState>(*got).x == 11);

    PointerState nowhere;
    nowhere.x = NAN;
    CHECK(rejection(nowhere, {}) == "pointer outside the output");
    PointerState odd;
    odd.constraint = Constraint(9);
    CHECK(rejection(odd, {}) == "unknown pointer constraint");

    TextInputState field;
    field.enabled = 1;
    field.caret_width = 7;
    REQUIRE(round_trip(field));
    TextInputState caret;
    caret.caret_height = -1;
    CHECK(rejection(caret, {}) == "text caret out of range");
    Fd stray = memory(1);
    CHECK(rejection(field, {stray.get()}) == "message carries fds it should not");
}

TEST_CASE("display: a Text packet carries its edit, and malformed ones are refused") {
    TextEdit edit;
    edit.commit = "héllo";
    edit.preedit = "に";
    edit.preedit_cursor_begin = 0;
    edit.preedit_cursor_end = 3;
    edit.delete_before = 2;
    auto packet = text_message(edit);
    REQUIRE(packet);
    auto back = parse_text(packet->data(), packet->size());
    REQUIRE(back);
    CHECK(back->commit == edit.commit);
    CHECK(back->preedit == edit.preedit);
    CHECK(back->preedit_cursor_end == 3);
    CHECK(back->delete_before == 2);

    CHECK_FALSE(parse_text(packet->data(), packet->size() - 1));
    TextEdit beyond = edit;
    beyond.preedit_cursor_end = 4;
    auto bad_cursor = text_message(beyond);
    CHECK_FALSE(parse_text(bad_cursor->data(), bad_cursor->size()));
    TextEdit broken;
    broken.commit = "\xC3";
    auto bad_utf8 = text_message(broken);
    CHECK_FALSE(parse_text(bad_utf8->data(), bad_utf8->size()));
    TextEdit huge;
    huge.commit.assign(kMaxTextBytes + 1, 'a');
    CHECK_FALSE(text_message(huge));
}

TEST_CASE("display: UTF-8 is decoded, and overlong forms, surrogates and zero bytes are refused") {
    auto points = decode_utf8("aé€😀");
    REQUIRE(points);
    CHECK(*points == std::u32string{U'a', U'é', U'€', U'😀'});
    CHECK_FALSE(decode_utf8("\xC0\xAF"));
    CHECK_FALSE(decode_utf8("\xED\xA0\x80"));
    CHECK_FALSE(decode_utf8(std::string("a\0b", 3)));
    CHECK_FALSE(decode_utf8("\xF4\x90\x80\x80"));
}

TEST_CASE("display: the Pencil's angles map to tablet tilt as Moonlight's iPad client and Sunshine do") {
    auto upright = pen_tilt(kHalfPi, 0);
    CHECK(upright.x == doctest::Approx(0));
    CHECK(upright.y == doctest::Approx(0));
    auto north = pen_tilt(kQuarterPi, kHalfPi);
    CHECK(north.x == doctest::Approx(0));
    CHECK(north.y == doctest::Approx(45));
    auto east = pen_tilt(kQuarterPi, std::numbers::pi);
    CHECK(east.x == doctest::Approx(-45));
    CHECK(east.y == doctest::Approx(0).epsilon(1e-9));
    CHECK(pen_rotation(-kHalfPi) == doctest::Approx(270));
    CHECK(pen_rotation(2 * std::numbers::pi) == doctest::Approx(0));
}
