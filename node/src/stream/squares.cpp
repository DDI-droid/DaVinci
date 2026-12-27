#include "squares.hpp"

#include <algorithm>
#include <iterator>

namespace dv::stream {

void Squares::reset(uint32_t count) {
    squares_.assign(count, {});
    missing_ = owed_ = inexact_ = count;
}

void Squares::set(Square& s, Has has) {
    missing_ += uint32_t(has == Has::Nothing) - uint32_t(s.has == Has::Nothing);
    owed_ += uint32_t(has < Has::Video) - uint32_t(s.has < Has::Video);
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

void Squares::changed(uint32_t square, uint64_t step, const SwitchRule& rule) {
    Square& s = squares_[square];
    s.moves = keeps_changing(square, step, rule);
    // The first drawing on a new surface doesn't say what moves, so what moved until now goes on.
    if (s.moves || (!s.drawn && moving(step, rule))) moved_at_ = step;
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

std::vector<uint32_t> Squares::for_video(uint64_t step, const SwitchRule& rule) const {
    const std::vector<uint32_t> all = owed();
    std::vector<uint32_t> moving;
    std::copy_if(all.begin(), all.end(), std::back_inserter(moving), [&](uint32_t i) { return squares_[i].moves && keeps_changing(i, step, rule); });
    return all.size() - moving.size() > rule.few_squares ? all : moving;
}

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
