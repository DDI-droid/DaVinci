#include "squares.hpp"

#include <algorithm>

namespace dv::stream {

void Squares::reset(uint32_t count) {
    squares_.assign(count, {});
    missing_ = inexact_ = count;
}

void Squares::set(Square& s, Has has) {
    missing_ += uint32_t(has == Has::Nothing) - uint32_t(s.has == Has::Nothing);
    inexact_ += uint32_t(has != Has::Exact) - uint32_t(s.has != Has::Exact);
    s.has = has;
}

void Squares::lose() {
    for (Square& s : squares_) set(s, Has::Nothing);
}

void Squares::lose(std::span<const uint32_t> squares) {
    for (uint32_t i : squares)
        if (i < count()) set(squares_[i], Has::Nothing);
}

void Squares::changed(uint32_t square, uint64_t step, const SwitchRule&) {
    Square& s = squares_[square];
    s.changed = step;
    s.drawn = true;
    if (s.has != Has::Nothing) set(s, Has::Older);
}

void Squares::sent_exactly(uint32_t square) { set(squares_[square], Has::Exact); }

void Squares::sent_as_video(std::span<const uint32_t> squares) {
    for (uint32_t i : squares) set(squares_[i], Has::Video);
}

bool Squares::keeps_changing(uint32_t square, uint64_t step, const SwitchRule& rule) const {
    const Square& s = squares_[square];
    return s.drawn && step - s.changed <= rule.still_steps;
}

bool Squares::as_video(std::span<const uint32_t> changed, uint64_t step, const SwitchRule& rule) const {
    return changed.size() > rule.few_squares || std::any_of(changed.begin(), changed.end(), [&](uint32_t i) { return keeps_changing(i, step, rule); });
}

std::vector<uint32_t> Squares::for_video(uint64_t, const SwitchRule&) const { return {}; }

std::vector<uint32_t> Squares::owed() const {
    std::vector<uint32_t> out;
    for (uint32_t i = 0; i < count(); ++i)
        if (squares_[i].has < Has::Video) out.push_back(i);
    return out;
}

std::vector<uint32_t> Squares::due(uint64_t step, const SwitchRule& rule) const {
    std::vector<uint32_t> out;
    if (exact()) return out;
    for (uint32_t i = 0; i < count(); ++i) {
        const Square& s = squares_[i];
        if (s.has < Has::Video || (s.has == Has::Video && step - s.changed > rule.still_steps)) out.push_back(i);
    }
    return out;
}

} // namespace dv::stream
