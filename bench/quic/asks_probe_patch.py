#!/usr/bin/env python3
"""Add diagnostics to the selected join test and payload-late path only."""
from pathlib import Path

root = Path('app')


def replace(path, old, new):
    text = path.read_text(encoding='utf-8')
    if text.count(old) != 1:
        raise RuntimeError(f'expected one match in {path}: {old[:80]!r}')
    path.write_text(text.replace(old, new), encoding='utf-8')


test = root / 'tests/quic/join_test.cpp'
replace(test, '#include <cstring>\n', '#include <cstring>\n#include <cstdio>\n#include <cstdint>\n')
replace(test, 'namespace synctest {\n', 'extern "C" void dv_ask_probe_counts(std::uint64_t* values);\n\nnamespace synctest {\n')
replace(test, '''    int steps = 0;
    CHECK(b.until([&] { return ++steps, b.xw().payloads().get(h) != nullptr; }));
    REQUIRE(steps > 60);
    REQUIRE(b.all_here() < b.shapes);
    CHECK(b.x.sync->asks() - asks == 1);''', '''    int steps = 0;
    const auto start = std::chrono::steady_clock::now();
    auto previous = start;
    uint64_t previous_asks = asks;
    long long max_gap_ms = 0;
    CHECK(b.until([&] {
        ++steps;
        const auto now = std::chrono::steady_clock::now();
        const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - previous).count();
        max_gap_ms = std::max(max_gap_ms, static_cast<long long>(gap));
        previous = now;
        const uint64_t current = b.x.sync->asks();
        if (current != previous_asks) {
            std::fprintf(stderr, "ASK_STEP step=%d delta=%llu total=%llu wanted=%zu records=%llu gap_ms=%lld\\n", steps,
                         (unsigned long long)(current - previous_asks), (unsigned long long)(current - asks), b.x.sync->wanted(),
                         (unsigned long long)b.x.sync->payload_records(), static_cast<long long>(gap));
            previous_asks = current;
        }
        return b.xw().payloads().get(h) != nullptr;
    }));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::fprintf(stderr, "ASK_RESULT elapsed_ms=%lld steps=%d asks=%llu max_gap_ms=%lld wanted=%zu records=%llu\\n",
                 static_cast<long long>(elapsed), steps, (unsigned long long)(b.x.sync->asks() - asks), max_gap_ms, b.x.sync->wanted(),
                 (unsigned long long)b.x.sync->payload_records());
    REQUIRE(steps > 60);
    REQUIRE(b.all_here() < b.shapes);
    CHECK(b.x.sync->asks() - asks == 1);
    b.pass(25);
    std::uint64_t reply_counts[4]{};
    dv_ask_probe_counts(reply_counts);
    std::fprintf(stderr, "ASK_REPLIES unknown=%llu expired=%llu suppressed=%llu records_sent=%llu\\n",
                 (unsigned long long)reply_counts[0], (unsigned long long)reply_counts[1], (unsigned long long)reply_counts[2],
                 (unsigned long long)reply_counts[3]);''')

sync = root / 'core/src/lib/tree_sync.cpp'
replace(sync, '#include <cstdio>\n', '#include <cstdio>\n#include <cstdlib>\n')
replace(sync, 'namespace dv::sync {\n', '''namespace { uint64_t asks_probe_counts[4]{}; }
extern "C" void dv_ask_probe_counts(uint64_t* values) { for (int i = 0; i < 4; ++i) values[i] = asks_probe_counts[i]; }

namespace dv::sync {
''')
replace(sync, '''        if (base) p.has.try_emplace(base);
        if (p.has[h].expired()) push(p, h, base, Turn::Asked);''', '''        if (base) p.has.try_emplace(base);
        if (config_.main && std::getenv("DV_ASK_DIAG")) {
            const auto it = p.has.find(h);
            if (it == p.has.end()) ++asks_probe_counts[0];
            else if (it->second.expired()) ++asks_probe_counts[1];
            else ++asks_probe_counts[2];
        }
        if (p.has[h].expired()) push(p, h, base, Turn::Asked);''')
replace(sync, '''        if (r == Sent::Wait) break;
        if (chain) p.chains.erase(out.base);''', '''        if (r == Sent::Wait) break;
        if (config_.main && out.turn == Turn::Asked && r != Sent::Refused && std::getenv("DV_ASK_DIAG")) ++asks_probe_counts[3];
        if (chain) p.chains.erase(out.base);''')
replace(sync, '''    const uint64_t now = clock_;
    const std::vector<Peer*> peers = joined_peers();
    const auto look_at = [&](auto found) {''', '''    const uint64_t now = clock_;
    const std::vector<Peer*> peers = joined_peers();
    const bool diag = !config_.main && std::getenv("DV_ASK_DIAG") != nullptr;
    const uint64_t asks_before = asks_;
    uint64_t timed = 0, board = 0, passed = 0, read = 0, oldest = UINT64_MAX, newest = 0;
    const auto look_at = [&](auto found) {''')
replace(sync, '''        for (Peer* p : peers)
            if (late(p)) ask(*p, h, want.at ? Hash128{} : w_.payloads().previous(h));
        want.at = now;''', '''        for (Peer* p : peers)
            if (late(p)) {
                if (diag) {
                    timed += want.at != 0;
                    board += want.board;
                    read += want.read;
                    passed += want.at && want.board && want.at < p->passed_board;
                    if (want.at) { oldest = std::min(oldest, want.at); newest = std::max(newest, want.at); }
                }
                ask(*p, h, want.at ? Hash128{} : w_.payloads().previous(h));
            }
        want.at = now;''')
replace(sync, '''    release_waiting();
    // All in one record, so they never hold up a step.
    for (Peer* p : peers)''', '''    release_waiting();
    if (diag && asks_ != asks_before) {
        const Peer* p = peers.empty() ? nullptr : peers.front();
        std::fprintf(stderr, "TREE_ASK clock=%llu delta=%llu timed=%llu board=%llu passed=%llu read=%llu oldest=%llu newest=%llu heard=%llu passed_board=%llu passed_new=%llu board_queue=%zu new_queue=%zu wanted=%zu\\n",
                     (unsigned long long)now, (unsigned long long)(asks_ - asks_before), (unsigned long long)timed, (unsigned long long)board,
                     (unsigned long long)passed, (unsigned long long)read, (unsigned long long)oldest, (unsigned long long)newest,
                     (unsigned long long)(p ? p->heard : 0), (unsigned long long)(p ? p->passed_board : 0), (unsigned long long)(p ? p->passed_new : 0),
                     p ? p->board_to_take.size() : 0, p ? p->new_to_take.size() : 0, wanted_.size());
    }
    // All in one record, so they never hold up a step.
    for (Peer* p : peers)''')
