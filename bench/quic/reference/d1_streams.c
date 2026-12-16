// Plain picoquic for the D1 check: a channel's records go back to back on one shared stream (mode A) or each on its own unidirectional stream (mode B).
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <picoquic.h>
#include <picoquic_internal.h>
#include <picoquic_utils.h>
#include <picosocks.h>
#include <picoquic_packet_loop.h>

#define ALPN "d1check"
#define REC_HDR 24
#define CHUNK_HDR 4
#define CHUNK_START 1
#define CHUNK_END 2
#define MAX_CH 2
#define MAX_PHASE 4
#define MAX_PLAN 512
#define TX_RING (1u << 19)
#define RX_RING (1u << 18)
#define TICK_US 1000
#define PRIORITY_FIFO 9
#define PRIORITY_RR 8
#define MAX_RATE_STREAMS 2
#define LINGER_US 1500000
#define PATTERN_BYTES 65536
#define BULK_START_SHARE 0.3
#define SERIES_EVERY_NS 50000000ull
#define SERIES_MAX 8192
#define PACKET_BYTES 1500

typedef struct {
    uint64_t seq, t_release;
    uint32_t size, written;
    uint8_t ch, phase, done;
} rec_t;

typedef struct {
    rec_t* ring;
    uint64_t head, open, tail, active;
    uint32_t size;
    uint64_t produced[MAX_PHASE];
    uint64_t written_records;
} txchan_t;

typedef struct {
    uint64_t t_release, t_done;
    uint32_t size;
    uint8_t phase, valid;
} slot_t;

typedef struct {
    uint32_t* v;
    size_t n, cap;
} samples_t;

typedef struct {
    slot_t* ring;
    uint64_t next_seq;
    uint8_t hdr[REC_HDR];
    uint32_t hdr_used;
    uint64_t bytes;
    uint64_t records[MAX_PHASE], payload[MAX_PHASE];
    samples_t delivery[MAX_PHASE], completion[MAX_PHASE];
    uint64_t out_of_order, max_gap;
} rxchan_t;

typedef struct {
    uint8_t hdr[REC_HDR];
    uint32_t hdr_used;
    uint64_t bytes;
} rxstream_t;

typedef struct {
    int open, closed, closed_at_end;
    uint64_t t0, t1, cpu0, cpu1;
    picoquic_path_quality_t q0, q1;
    uint64_t records, payload;
} window_t;

// The queue measurements: one row every 50 ms on each end, and what held the sender between ticks.
typedef struct {
    uint64_t t_ns, in_transit, cwin, pacing_rate, rtt_us, cc_state, cc_bw, stream_sent, stream_limit, data_sent, data_limit;
    uint64_t acks, acks_app_limited, acked_bytes, packets_sent, packets_received, credit_us, cwin_us, open_us;
    uint64_t rx_consumed, rx_limit, grants, ack_gap, ack_delay_us, ack_frequency;
} series_row_t;

typedef struct {
    uint64_t acks, acks_app_limited, acked_bytes;
} ack_count_t;

typedef struct {
    int is_client, per_record, loss, rr, nch;
    uint64_t max_streams_uni, default_max_streams_uni;
    picoquic_cnx_t* cnx;
    int ready, producing, draining, drained, printed, finished, closed, phase;
    uint64_t t0_ns, drain_t0_ns, printed_us, released;
    double rate, warmup_s, window_s, tail_s, drain_s, idle_s, bulk_s, settle_s;
    uint64_t x_period_ns, next_x_ns;
    txchan_t tx[MAX_CH];
    uint64_t shared_id;
    int shared_active, turn;
    uint64_t drops, streams_opened, stream_errors;
    uint64_t sb_signals;
    int sb_prev, blocked;
    uint64_t blocked_since_ns, blocked_ns, blocked_episodes;
    window_t win;
    rxchan_t rx[MAX_CH];
    uint8_t chdr[CHUNK_HDR];
    uint32_t chdr_used, chunk_left;
    int chunk_ch, chunk_flags;
    uint64_t rx_errors, rx_overflow, rx_streams;
    const char* samples_path;
    uint64_t local_err, remote_err;
    uint64_t rx_fixed_window, rx_ack_gap, rx_granted, rx_consumed, rx_grants, rx_sid;
    int rx_flow_set, rx_sid_set;
    const char* series_prefix;
    series_row_t* series;
    size_t series_n;
    uint64_t series_next_ns, held_at_ns, credit_us, cwin_us, open_us;
    int held;
} ctx_t;

static ctx_t G;
static ack_count_t g_acks;
static picoquic_congestion_algorithm_t g_counting;
static picoquic_congestion_algorithm_t const* g_wrapped;

// Every acknowledgement the congestion controller hears of, counted before it does.
static void counting_notify(picoquic_cnx_t* cnx, picoquic_path_t* path_x, picoquic_congestion_notification_t notification, picoquic_per_ack_state_t* ack_state,
    uint64_t current_time)
{
    if (notification == picoquic_congestion_notification_acknowledgement && ack_state != NULL) {
        g_acks.acks++;
        g_acks.acks_app_limited += ack_state->is_app_limited;
        g_acks.acked_bytes += ack_state->nb_bytes_acknowledged;
    }
    g_wrapped->alg_notify(cnx, path_x, notification, ack_state, current_time);
}

static picoquic_congestion_algorithm_t const* counting_algorithm(picoquic_congestion_algorithm_t const* inner)
{
    g_wrapped = inner;
    memcpy(&g_counting, inner, sizeof(g_counting));
    g_counting.alg_notify = counting_notify;
    return &g_counting;
}

static void print_queue_counts(void);
static void write_series(void);
static void series_push(uint64_t t);
static uint8_t g_pattern[PATTERN_BYTES];

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t cpu_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int end_phase(void) { return G.loss ? 3 : 2; }

static void window_mark(window_t* w, int closing)
{
    if (closing) {
        w->closed = 1;
        w->t1 = now_ns();
        w->cpu1 = cpu_ns();
        picoquic_get_default_path_quality(G.cnx, &w->q1);
    } else {
        w->open = 1;
        w->t0 = now_ns();
        w->cpu0 = cpu_ns();
        picoquic_get_default_path_quality(G.cnx, &w->q0);
    }
}

static int window_counts(const window_t* w) { return w->open && !w->closed; }

static int sender_phase(double el)
{
    if (G.loss) {
        if (el < G.idle_s) return 0;
        if (el < G.idle_s + BULK_START_SHARE * G.bulk_s) return 1;
        if (el < G.idle_s + G.bulk_s) return 2;
        if (el < G.idle_s + G.bulk_s + G.settle_s) return 3;
        return -1;
    }
    if (el < G.warmup_s) return 0;
    if (el < G.warmup_s + G.window_s) return 1;
    if (el < G.warmup_s + G.window_s + G.tail_s) return 2;
    return -1;
}

// Records made when the transport asks: the bulk channel during the bulk, or the only channel when the rate is "as fast as possible".
static int wants_more(int c)
{
    if (!G.producing) return 0;
    if (G.loss) return c == 1 && (G.phase == 1 || G.phase == 2);
    return c == 0 && G.rate <= 0;
}

static rec_t* new_record(int c)
{
    txchan_t* t = &G.tx[c];
    rec_t* r;
    if (t->tail - t->head >= TX_RING) {
        G.drops++;
        return NULL;
    }
    r = &t->ring[t->tail & (TX_RING - 1)];
    r->seq = t->tail;
    r->t_release = now_ns();
    r->size = t->size;
    r->written = 0;
    r->ch = (uint8_t)c;
    r->phase = (uint8_t)G.phase;
    r->done = 0;
    t->tail++;
    t->produced[G.phase]++;
    return r;
}

static void write_record_bytes(const rec_t* r, uint8_t* dst, uint32_t n)
{
    uint32_t off = r->written, done = 0;
    if (off < REC_HDR) {
        uint8_t hdr[REC_HDR];
        uint32_t k = REC_HDR - off;
        memset(hdr, 0, sizeof(hdr));
        memcpy(hdr, &r->seq, 8);
        memcpy(hdr + 8, &r->t_release, 8);
        hdr[16] = r->ch;
        hdr[17] = r->phase;
        if (k > n) k = n;
        memcpy(dst, hdr + off, k);
        done = k;
    }
    while (done < n) {
        uint32_t k = n - done;
        if (k > PATTERN_BYTES) k = PATTERN_BYTES;
        memcpy(dst + done, g_pattern, k);
        done += k;
    }
}

static void count_payload(uint32_t n)
{
    if (window_counts(&G.win)) G.win.payload += n;
}

static void finish_record(const rec_t* r)
{
    G.tx[r->ch].written_records++;
    if (window_counts(&G.win)) G.win.records++;
}

static void track_blocked(void)
{
    uint64_t opened = STREAM_RANK_FROM_ID(picoquic_get_next_local_stream_id(G.cnx, 1)) - 1;
    int now_blocked = opened > G.cnx->max_streams_unidir_remote;
    uint64_t t = now_ns();
    if (now_blocked && !G.blocked) {
        G.blocked = 1;
        G.blocked_since_ns = t;
        G.blocked_episodes++;
    } else if (!now_blocked && G.blocked) {
        G.blocked = 0;
        G.blocked_ns += t - G.blocked_since_ns;
    }
}

static void track_streams_blocked_signal(void)
{
    int sent = G.cnx->stream_blocked_unidir_sent;
    if (sent && !G.sb_prev) G.sb_signals++;
    G.sb_prev = sent;
}

// Mode B: a stream per queued record, at most one past the peer's limit so picoquic itself signals STREAMS_BLOCKED.
static void open_streams(void)
{
    int c;
    for (c = 0; c < G.nch; c++) {
        txchan_t* t = &G.tx[c];
        while (t->open < t->tail) {
            uint64_t id = picoquic_get_next_local_stream_id(G.cnx, 1);
            rec_t* r = &t->ring[t->open & (TX_RING - 1)];
            if (STREAM_RANK_FROM_ID(id) > G.cnx->max_streams_unidir_remote + 1) break;
            if (picoquic_mark_active_stream(G.cnx, id, 1, r) != 0) {
                G.stream_errors++;
                break;
            }
            t->open++;
            t->active++;
            G.streams_opened++;
        }
    }
    track_blocked();
}

static int unopened(void)
{
    int c;
    for (c = 0; c < G.nch; c++) {
        if (G.tx[c].open < G.tx[c].tail) return 1;
    }
    return 0;
}

static void refill_streams(void)
{
    int c;
    for (c = 0; c < G.nch; c++) {
        txchan_t* t = &G.tx[c];
        uint64_t target = G.loss ? 1 : MAX_RATE_STREAMS;
        while (wants_more(c) && t->active + (t->tail - t->open) < target && new_record(c) != NULL) {
        }
    }
    open_streams();
}

static int shared_has_data(void)
{
    int c;
    for (c = 0; c < G.nch; c++) {
        if (G.tx[c].head < G.tx[c].tail || wants_more(c)) return 1;
    }
    return 0;
}

static void kick(void)
{
    if (G.per_record) {
        refill_streams();
    } else if (!G.shared_active && shared_has_data()) {
        if (picoquic_mark_active_stream(G.cnx, G.shared_id, 1, NULL) != 0) G.stream_errors++;
        else G.shared_active = 1;
    }
}

// Mode A: fill the packet's room from the channels in turn, one chunk header per record piece, the channel taking the turn first.
static int prepare_shared(uint8_t* context, size_t room)
{
    struct {
        rec_t* r;
        uint32_t n;
    } plan[MAX_PLAN];
    uint64_t idx_end[MAX_CH];
    size_t np = 0, total = 0, i;
    int k, more = 0;
    uint8_t* buf;
    for (k = 0; k < G.nch; k++) {
        int c = (G.turn + k) % G.nch;
        txchan_t* t = &G.tx[c];
        uint64_t idx = t->head;
        while (np < MAX_PLAN && room > total + CHUNK_HDR) {
            rec_t* r;
            uint32_t left, n;
            if (idx == t->tail && !(wants_more(c) && new_record(c) != NULL)) break;
            r = &t->ring[idx & (TX_RING - 1)];
            left = r->size - r->written;
            n = (uint32_t)(room - total - CHUNK_HDR);
            if (n > left) n = left;
            plan[np].r = r;
            plan[np].n = n;
            np++;
            total += CHUNK_HDR + n;
            if (n < left) break;
            idx++;
        }
        idx_end[c] = idx;
    }
    if (np == 0) {
        G.shared_active = 0;
        return 0;
    }
    for (k = 0; k < G.nch; k++) {
        if (idx_end[k] < G.tx[k].tail || wants_more(k)) more = 1;
    }
    buf = picoquic_provide_stream_data_buffer(context, total, 0, more);
    if (buf == NULL) return -1;
    for (i = 0; i < np; i++) {
        rec_t* r = plan[i].r;
        uint32_t n = plan[i].n;
        buf[0] = r->ch;
        buf[1] = (uint8_t)((r->written == 0 ? CHUNK_START : 0) | (r->written + n == r->size ? CHUNK_END : 0));
        buf[2] = (uint8_t)(n & 0xff);
        buf[3] = (uint8_t)(n >> 8);
        write_record_bytes(r, buf + CHUNK_HDR, n);
        buf += CHUNK_HDR + n;
        r->written += n;
        count_payload(n);
        if (r->written == r->size) {
            finish_record(r);
            G.tx[r->ch].head++;
        }
    }
    if (!more) G.shared_active = 0;
    if (G.nch > 1) G.turn = (G.turn + 1) % G.nch;
    return 0;
}

static int prepare_record(uint8_t* context, size_t room, rec_t* r)
{
    uint32_t left, n;
    int fin;
    uint8_t* buf;
    if (r == NULL) return 0;
    left = r->size - r->written;
    n = room < left ? (uint32_t)room : left;
    fin = n == left;
    buf = picoquic_provide_stream_data_buffer(context, n, fin, !fin);
    if (buf == NULL) return -1;
    write_record_bytes(r, buf, n);
    r->written += n;
    count_payload(n);
    if (fin) {
        txchan_t* t = &G.tx[r->ch];
        r->done = 1;
        t->active--;
        finish_record(r);
        while (t->head < t->open && t->ring[t->head & (TX_RING - 1)].done) t->head++;
        refill_streams();
    }
    return 0;
}

static void print_quality(const char* name, const picoquic_path_quality_t* q)
{
    printf("\"%s\":{\"sent\":%llu,\"lost\":%llu,\"spurious\":%llu,\"timer_losses\":%llu,\"bytes_sent\":%llu,\"bytes_received\":%llu,\"rtt_min_us\":%llu,\"rtt_us\":%llu,\"cwin\":%llu}",
        name, (unsigned long long)q->sent, (unsigned long long)q->lost, (unsigned long long)q->spurious_losses, (unsigned long long)q->timer_losses,
        (unsigned long long)q->bytes_sent, (unsigned long long)q->bytes_received, (unsigned long long)q->rtt_min, (unsigned long long)q->rtt,
        (unsigned long long)q->cwin);
}

static void print_window(const window_t* w)
{
    printf("\"window\":{\"open\":%d,\"closed_at_end\":%d,\"s\":%.6f,\"cpu_ns\":%llu,\"records\":%llu,\"payload\":%llu,\"bytes_sent\":%llu,\"bytes_received\":%llu,\"packets_sent\":%llu}",
        w->open, w->closed_at_end, w->open ? (double)(w->t1 - w->t0) / 1e9 : 0.0, (unsigned long long)(w->open ? w->cpu1 - w->cpu0 : 0),
        (unsigned long long)w->records, (unsigned long long)w->payload, (unsigned long long)(w->open ? w->q1.bytes_sent - w->q0.bytes_sent : 0),
        (unsigned long long)(w->open ? w->q1.bytes_received - w->q0.bytes_received : 0), (unsigned long long)(w->open ? w->q1.sent - w->q0.sent : 0));
}

static void close_window_at_end(window_t* w)
{
    if (w->open && !w->closed) {
        window_mark(w, 1);
        w->closed_at_end = 1;
    }
}

static void finalize_sender(void)
{
    picoquic_path_quality_t q;
    int c, p;
    if (G.printed) return;
    G.printed = 1;
    close_window_at_end(&G.win);
    if (G.per_record) {
        track_streams_blocked_signal();
        if (G.blocked) {
            G.blocked_ns += now_ns() - G.blocked_since_ns;
            G.blocked_since_ns = now_ns();
        }
    }
    memset(&q, 0, sizeof(q));
    picoquic_get_default_path_quality(G.cnx, &q);
    printf("SENDER {\"mode\":\"%s\",\"level\":\"%s\",\"scenario\":\"%s\",\"max_streams_uni\":%llu,\"default_max_streams_uni\":%llu,\"rate\":%.1f,\"size\":[",
        G.per_record ? "per-record" : "shared", G.rr ? "rr" : "fifo", G.loss ? "loss" : "rate", (unsigned long long)G.max_streams_uni,
        (unsigned long long)G.default_max_streams_uni, G.rate);
    for (c = 0; c < G.nch; c++) printf("%s%u", c ? "," : "", G.tx[c].size);
    printf("],\"produced\":[");
    for (c = 0; c < G.nch; c++) {
        printf("%s[", c ? "," : "");
        for (p = 0; p < MAX_PHASE; p++) printf("%s%llu", p ? "," : "", (unsigned long long)G.tx[c].produced[p]);
        printf("]");
    }
    printf("],\"written_records\":[");
    for (c = 0; c < G.nch; c++) printf("%s%llu", c ? "," : "", (unsigned long long)G.tx[c].written_records);
    printf("],\"unwritten\":[");
    for (c = 0; c < G.nch; c++) printf("%s%llu", c ? "," : "", (unsigned long long)(G.tx[c].tail - G.tx[c].head));
    printf("],\"drops\":%llu,", (unsigned long long)G.drops);
    print_window(&G.win);
    printf(",");
    print_quality("path", &q);
    printf(",\"streams_opened\":%llu,\"streams_blocked_signals\":%llu,\"blocked_episodes\":%llu,\"blocked_ms\":%.3f,\"max_streams_unidir_remote\":%llu,\"stream_errors\":%llu,"
           "\"drained\":%d,\"closed_early\":%d,\"local_error\":%llu,\"remote_error\":%llu",
        (unsigned long long)G.streams_opened, (unsigned long long)G.sb_signals, (unsigned long long)G.blocked_episodes, (double)G.blocked_ns / 1e6,
        (unsigned long long)G.cnx->max_streams_unidir_remote, (unsigned long long)G.stream_errors, G.drained, G.closed,
        (unsigned long long)G.local_err, (unsigned long long)G.remote_err);
    print_queue_counts();
    printf("}\n");
    fflush(stdout);
    write_series();
    G.printed_us = picoquic_current_time();
}

static void window_update(int phase)
{
    if (!G.win.open && phase >= 1) window_mark(&G.win, 0);
    if (window_counts(&G.win) && (phase >= end_phase() || phase < 0)) window_mark(&G.win, 1);
}

static void check_drain(uint64_t t)
{
    picoquic_path_quality_t q;
    int c, idle = 1;
    for (c = 0; c < G.nch; c++) {
        if (G.tx[c].head < G.tx[c].tail) idle = 0;
    }
    memset(&q, 0, sizeof(q));
    picoquic_get_default_path_quality(G.cnx, &q);
    if (idle && q.bytes_in_transit == 0) G.drained = 1;
    if (G.drained || (double)(t - G.drain_t0_ns) / 1e9 > G.drain_s) {
        finalize_sender();
        picoquic_close(G.cnx, 0);
    }
}

enum { HELD_IDLE, HELD_CWIN, HELD_CREDIT, HELD_OPEN };

static int stream_credit(uint64_t* sent, uint64_t* limit)
{
    picoquic_stream_head_t* stream = G.per_record ? NULL : picoquic_find_stream(G.cnx, G.shared_id);
    *sent = stream == NULL ? 0 : stream->sent_offset;
    *limit = stream == NULL ? 0 : stream->maxdata_remote;
    return stream != NULL;
}

static void series_push(uint64_t t)
{
    series_row_t* row;
    picoquic_path_t* path = G.cnx->path[0];
    picoquic_path_quality_t q;
    if (G.series == NULL || G.series_n >= SERIES_MAX || t < G.series_next_ns) return;
    G.series_next_ns = t + SERIES_EVERY_NS;
    row = &G.series[G.series_n++];
    memset(row, 0, sizeof(*row));
    memset(&q, 0, sizeof(q));
    picoquic_get_default_path_quality(G.cnx, &q);
    row->t_ns = t;
    row->in_transit = q.bytes_in_transit;
    row->cwin = q.cwin;
    row->pacing_rate = q.pacing_rate;
    row->rtt_us = q.rtt;
    if (G.cnx->congestion_alg != NULL && G.cnx->congestion_alg->alg_observe != NULL && path->congestion_alg_state != NULL) {
        G.cnx->congestion_alg->alg_observe(path, &row->cc_state, &row->cc_bw);
    }
    if (G.is_client) {
        stream_credit(&row->stream_sent, &row->stream_limit);
    } else if (G.rx_sid_set) {
        picoquic_stream_head_t* stream = picoquic_find_stream(G.cnx, G.rx_sid);
        if (stream != NULL) {
            row->rx_consumed = stream->consumed_offset;
            row->rx_limit = stream->maxdata_local;
        }
    }
    row->data_sent = G.cnx->data_sent;
    row->data_limit = G.cnx->maxdata_remote;
    row->acks = g_acks.acks;
    row->acks_app_limited = g_acks.acks_app_limited;
    row->acked_bytes = g_acks.acked_bytes;
    row->packets_sent = G.cnx->nb_packets_sent;
    row->packets_received = G.cnx->nb_packets_received;
    row->credit_us = G.credit_us;
    row->cwin_us = G.cwin_us;
    row->open_us = G.open_us;
    row->grants = G.rx_grants;
    row->ack_gap = G.cnx->ack_gap_remote;
    row->ack_delay_us = G.cnx->ack_delay_remote;
    row->ack_frequency = G.cnx->is_ack_frequency_negotiated;
}

static void track_held(uint64_t t)
{
    picoquic_path_quality_t q;
    uint64_t sent, limit, elapsed;
    int known;
    if (G.held_at_ns != 0 && t > G.held_at_ns) {
        elapsed = (t - G.held_at_ns) / 1000;
        if (G.held == HELD_CWIN) G.cwin_us += elapsed;
        else if (G.held == HELD_CREDIT) G.credit_us += elapsed;
        else if (G.held == HELD_OPEN) G.open_us += elapsed;
    }
    G.held_at_ns = t;
    memset(&q, 0, sizeof(q));
    picoquic_get_default_path_quality(G.cnx, &q);
    known = stream_credit(&sent, &limit);
    if (!G.producing || G.per_record || !known) G.held = HELD_IDLE;
    else if (q.cwin <= q.bytes_in_transit + PACKET_BYTES) G.held = HELD_CWIN;
    else if (limit < sent + PACKET_BYTES || G.cnx->maxdata_remote < G.cnx->data_sent + PACKET_BYTES) G.held = HELD_CREDIT;
    else G.held = HELD_OPEN;
}

static void write_series(void)
{
    char name[512];
    FILE* f;
    size_t i;
    if (G.series_prefix == NULL || G.series == NULL) return;
    snprintf(name, sizeof(name), "%s.%s.csv", G.series_prefix, G.is_client ? "sender" : "receiver");
    f = fopen(name, "w");
    if (f == NULL) return;
    fprintf(f, "t_ns,in_transit,cwin,pacing_rate,rtt_us,cc_state,cc_bw,stream_sent,stream_limit,data_sent,data_limit,acks,acks_app_limited,acked_bytes,packets_sent,"
               "packets_received,credit_us,cwin_us,open_us,rx_consumed,rx_limit,grants,ack_gap,ack_delay_us,ack_frequency\n");
    for (i = 0; i < G.series_n; i++) {
        const series_row_t* r = &G.series[i];
        fprintf(f, "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            (unsigned long long)r->t_ns, (unsigned long long)r->in_transit, (unsigned long long)r->cwin, (unsigned long long)r->pacing_rate,
            (unsigned long long)r->rtt_us, (unsigned long long)r->cc_state, (unsigned long long)r->cc_bw, (unsigned long long)r->stream_sent,
            (unsigned long long)r->stream_limit, (unsigned long long)r->data_sent, (unsigned long long)r->data_limit, (unsigned long long)r->acks,
            (unsigned long long)r->acks_app_limited, (unsigned long long)r->acked_bytes, (unsigned long long)r->packets_sent, (unsigned long long)r->packets_received,
            (unsigned long long)r->credit_us, (unsigned long long)r->cwin_us, (unsigned long long)r->open_us, (unsigned long long)r->rx_consumed,
            (unsigned long long)r->rx_limit, (unsigned long long)r->grants, (unsigned long long)r->ack_gap, (unsigned long long)r->ack_delay_us,
            (unsigned long long)r->ack_frequency);
    }
    fclose(f);
}

static void print_queue_counts(void)
{
    printf(",\"acks\":%llu,\"acks_app_limited\":%llu,\"acked_bytes\":%llu,\"packets_sent_total\":%llu,\"packets_received_total\":%llu,\"credit_us\":%llu,"
           "\"cwin_us\":%llu,\"open_us\":%llu,\"rx_grants\":%llu,\"rx_fixed_window\":%llu,\"rx_ack_gap\":%llu,\"ack_gap\":%llu,\"ack_delay_us\":%llu,"
           "\"ack_frequency\":%d,\"t0_ns\":%llu",
        (unsigned long long)g_acks.acks, (unsigned long long)g_acks.acks_app_limited, (unsigned long long)g_acks.acked_bytes,
        (unsigned long long)(G.cnx ? G.cnx->nb_packets_sent : 0), (unsigned long long)(G.cnx ? G.cnx->nb_packets_received : 0), (unsigned long long)G.credit_us,
        (unsigned long long)G.cwin_us, (unsigned long long)G.open_us, (unsigned long long)G.rx_grants, (unsigned long long)G.rx_fixed_window,
        (unsigned long long)G.rx_ack_gap, (unsigned long long)(G.cnx ? G.cnx->ack_gap_remote : 0), (unsigned long long)(G.cnx ? G.cnx->ack_delay_remote : 0),
        G.cnx ? (int)G.cnx->is_ack_frequency_negotiated : 0, (unsigned long long)G.t0_ns);
}

static void sender_tick(void)
{
    uint64_t t = now_ns();
    track_held(t);
    series_push(t);
    double el = (double)(t - G.t0_ns) / 1e9;
    int phase = sender_phase(el);
    if (phase >= 0) G.phase = phase;
    if (phase < 0 && G.producing) {
        G.producing = 0;
        G.draining = 1;
        G.drain_t0_ns = t;
    }
    window_update(phase);
    if (G.producing) {
        if (G.loss) {
            if (t >= G.next_x_ns) {
                new_record(0);
                G.next_x_ns += G.x_period_ns;
                if (G.next_x_ns <= t) G.next_x_ns = t + G.x_period_ns;
            }
        } else if (G.rate > 0) {
            uint64_t due = (uint64_t)(el * G.rate);
            while (G.released < due) {
                G.released++;
                new_record(0);
            }
        }
        kick();
    }
    if (G.draining) {
        check_drain(t);
        if (G.printed) return;
    }
    picoquic_set_app_wake_time(G.cnx, picoquic_current_time() + TICK_US);
}

static void start_sender(void)
{
    G.ready = 1;
    G.producing = 1;
    G.t0_ns = now_ns();
    G.next_x_ns = G.t0_ns;
    G.phase = 0;
    if (!G.per_record) G.shared_id = picoquic_get_next_local_stream_id(G.cnx, 1);
    sender_tick();
}

static void push(samples_t* s, uint64_t us)
{
    if (s->n == s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 4096;
        uint32_t* v = (uint32_t*)realloc(s->v, nc * sizeof(uint32_t));
        if (v == NULL) return;
        s->v = v;
        s->cap = nc;
    }
    s->v[s->n++] = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
}

static int window_boundary(int phase)
{
    if (!G.win.open && phase >= 1) {
        window_mark(&G.win, 0);
        return 1;
    }
    if (window_counts(&G.win) && phase >= end_phase()) {
        window_mark(&G.win, 1);
        return 1;
    }
    return 0;
}

static void deliver(int ch, const slot_t* s, uint64_t t)
{
    rxchan_t* r = &G.rx[ch];
    int p = s->phase;
    if (!window_boundary(p) && window_counts(&G.win)) {
        G.win.records++;
        G.win.payload += s->size;
    }
    r->records[p]++;
    r->payload[p] += s->size;
    push(&r->delivery[p], (t - s->t_release) / 1000);
    push(&r->completion[p], (s->t_done - s->t_release) / 1000);
}

static void record_complete(const uint8_t* hdr, uint64_t size, uint64_t t)
{
    uint64_t seq, rel;
    uint8_t ch = hdr[16], phase = hdr[17];
    rxchan_t* r;
    slot_t* s;
    memcpy(&seq, hdr, 8);
    memcpy(&rel, hdr + 8, 8);
    if (ch >= MAX_CH || phase >= MAX_PHASE) {
        G.rx_errors++;
        return;
    }
    r = &G.rx[ch];
    if (seq < r->next_seq) {
        G.rx_errors++;
        return;
    }
    if (seq - r->next_seq >= RX_RING) {
        G.rx_overflow++;
        return;
    }
    s = &r->ring[seq & (RX_RING - 1)];
    s->t_release = rel;
    s->t_done = t;
    s->size = (uint32_t)size;
    s->phase = phase;
    s->valid = 1;
    if (seq != r->next_seq) {
        r->out_of_order++;
        if (seq - r->next_seq > r->max_gap) r->max_gap = seq - r->next_seq;
        return;
    }
    while (r->ring[r->next_seq & (RX_RING - 1)].valid) {
        slot_t* d = &r->ring[r->next_seq & (RX_RING - 1)];
        deliver(ch, d, t);
        d->valid = 0;
        r->next_seq++;
    }
}

static void feed_header(uint8_t* hdr, uint32_t* used, const uint8_t* p, size_t n)
{
    if (*used < REC_HDR) {
        size_t k = REC_HDR - *used;
        if (k > n) k = n;
        memcpy(hdr + *used, p, k);
        *used += (uint32_t)k;
    }
}

static void parse_shared(const uint8_t* p, size_t n, uint64_t t)
{
    while (n > 0) {
        if (G.chunk_left == 0) {
            size_t k = CHUNK_HDR - G.chdr_used;
            if (k > n) k = n;
            memcpy(G.chdr + G.chdr_used, p, k);
            G.chdr_used += (uint32_t)k;
            p += k;
            n -= k;
            if (G.chdr_used < CHUNK_HDR) return;
            G.chdr_used = 0;
            G.chunk_ch = G.chdr[0];
            G.chunk_flags = G.chdr[1];
            G.chunk_left = (uint32_t)G.chdr[2] | ((uint32_t)G.chdr[3] << 8);
            if (G.chunk_ch >= MAX_CH || G.chunk_left == 0) {
                G.rx_errors++;
                G.chunk_left = 0;
            } else if (G.chunk_flags & CHUNK_START) {
                G.rx[G.chunk_ch].hdr_used = 0;
                G.rx[G.chunk_ch].bytes = 0;
            }
        } else {
            rxchan_t* r = &G.rx[G.chunk_ch];
            size_t k = G.chunk_left < n ? G.chunk_left : n;
            feed_header(r->hdr, &r->hdr_used, p, k);
            r->bytes += k;
            G.chunk_left -= (uint32_t)k;
            p += k;
            n -= k;
            if (G.chunk_left == 0 && (G.chunk_flags & CHUNK_END)) {
                if (r->hdr_used == REC_HDR) record_complete(r->hdr, r->bytes, t);
                else G.rx_errors++;
            }
        }
    }
}

// Our stack's rule: credit stays a fixed window ahead of what was read, raised once the raise is worth a quarter window, or the peer is within half a window of the limit.
static void fixed_window(picoquic_cnx_t* cnx, uint64_t sid, size_t length)
{
    picoquic_stream_head_t* stream;
    uint64_t limit;
    if (G.rx_fixed_window == 0) return;
    if (!G.rx_flow_set) {
        G.rx_flow_set = 1;
        G.rx_granted = G.rx_fixed_window;
        picoquic_set_app_flow_control(cnx, sid, 1);
    }
    G.rx_consumed += length;
    limit = G.rx_consumed + G.rx_fixed_window;
    if (limit <= G.rx_granted) return;
    if (G.rx_granted > G.rx_consumed + G.rx_fixed_window / 2 && limit - G.rx_granted < G.rx_fixed_window / 4) return;
    stream = picoquic_find_stream(cnx, sid);
    if (stream == NULL || picoquic_open_flow_control(cnx, sid, limit - stream->consumed_offset) != 0) return;
    G.rx_granted = limit;
    G.rx_grants++;
}

static int receive(picoquic_cnx_t* cnx, uint64_t sid, const uint8_t* bytes, size_t length, int fin, void* v)
{
    uint64_t t = now_ns();
    rxstream_t* s = (rxstream_t*)v;
    if (!G.per_record) {
        G.rx_sid = sid;
        G.rx_sid_set = 1;
        parse_shared(bytes, length, t);
        fixed_window(cnx, sid, length);
        return 0;
    }
    if (s == NULL) {
        G.rx_streams++;
        if (fin && length >= REC_HDR) {
            record_complete(bytes, length, t);
            return 0;
        }
        s = (rxstream_t*)calloc(1, sizeof(rxstream_t));
        if (s == NULL) return -1;
        if (picoquic_set_app_stream_ctx(cnx, sid, s) != 0) {
            free(s);
            return -1;
        }
    }
    feed_header(s->hdr, &s->hdr_used, bytes, length);
    s->bytes += length;
    if (fin) {
        picoquic_unlink_app_stream_ctx(cnx, sid);
        if (s->hdr_used == REC_HDR) record_complete(s->hdr, s->bytes, t);
        else G.rx_errors++;
        free(s);
    }
    return 0;
}

static int cmp_u32(const void* a, const void* b)
{
    uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static void print_percentiles(const char* name, const samples_t* a, const samples_t* b)
{
    size_t n = a->n + (b ? b->n : 0);
    uint32_t* v = (uint32_t*)malloc((n + 1) * sizeof(uint32_t));
    if (v == NULL || n == 0) {
        printf("\"%s\":{\"n\":0,\"p50_us\":-1,\"p99_us\":-1,\"max_us\":-1}", name);
        free(v);
        return;
    }
    memcpy(v, a->v, a->n * sizeof(uint32_t));
    if (b && b->n) memcpy(v + a->n, b->v, b->n * sizeof(uint32_t));
    qsort(v, n, sizeof(uint32_t), cmp_u32);
    printf("\"%s\":{\"n\":%zu,\"p50_us\":%u,\"p99_us\":%u,\"max_us\":%u}", name, n, v[n / 2], v[n * 99 / 100], v[n - 1]);
    free(v);
}

static void write_samples(void)
{
    FILE* f;
    int p;
    size_t i;
    if (G.samples_path == NULL) return;
    f = fopen(G.samples_path, "w");
    if (f == NULL) return;
    fprintf(f, "phase,delivery_us,completion_us\n");
    for (p = 0; p < MAX_PHASE; p++) {
        const samples_t* d = &G.rx[0].delivery[p];
        const samples_t* c = &G.rx[0].completion[p];
        for (i = 0; i < d->n && i < c->n; i++) fprintf(f, "%d,%u,%u\n", p, d->v[i], c->v[i]);
    }
    fclose(f);
}

static void finalize_receiver(picoquic_cnx_t* cnx)
{
    picoquic_path_quality_t q;
    int c, p;
    char name[32];
    if (G.printed) return;
    G.printed = 1;
    close_window_at_end(&G.win);
    memset(&q, 0, sizeof(q));
    picoquic_get_default_path_quality(cnx, &q);
    printf("RECEIVER {\"mode\":\"%s\",\"scenario\":\"%s\",\"streams\":%llu,\"errors\":%llu,\"overflow\":%llu,\"max_streams_unidir_local\":%llu,",
        G.per_record ? "per-record" : "shared", G.loss ? "loss" : "rate", (unsigned long long)G.rx_streams, (unsigned long long)G.rx_errors,
        (unsigned long long)G.rx_overflow, (unsigned long long)cnx->max_streams_unidir_local);
    print_window(&G.win);
    printf(",");
    print_quality("path", &q);
    printf(",\"ch\":[");
    for (c = 0; c < G.nch; c++) {
        rxchan_t* r = &G.rx[c];
        printf("%s{\"records\":[", c ? "," : "");
        for (p = 0; p < MAX_PHASE; p++) printf("%s%llu", p ? "," : "", (unsigned long long)r->records[p]);
        printf("],\"payload\":[");
        for (p = 0; p < MAX_PHASE; p++) printf("%s%llu", p ? "," : "", (unsigned long long)r->payload[p]);
        printf("],\"out_of_order\":%llu,\"max_gap\":%llu,\"next_seq\":%llu", (unsigned long long)r->out_of_order, (unsigned long long)r->max_gap,
            (unsigned long long)r->next_seq);
        for (p = 0; p < MAX_PHASE; p++) {
            snprintf(name, sizeof(name), "delivery_%d", p);
            printf(",");
            print_percentiles(name, &r->delivery[p], NULL);
            snprintf(name, sizeof(name), "completion_%d", p);
            printf(",");
            print_percentiles(name, &r->completion[p], NULL);
        }
        printf(",");
        print_percentiles("delivery_bulk", &r->delivery[1], &r->delivery[2]);
        printf(",");
        print_percentiles("completion_bulk", &r->completion[1], &r->completion[2]);
        printf("}");
    }
    printf("],\"local_error\":%llu,\"remote_error\":%llu", (unsigned long long)G.local_err, (unsigned long long)G.remote_err);
    print_queue_counts();
    printf("}\n");
    fflush(stdout);
    write_samples();
    write_series();
}

static void on_close(picoquic_cnx_t* cnx)
{
    if (G.closed) return;
    G.closed = 1;
    G.local_err = picoquic_get_local_error(cnx);
    G.remote_err = picoquic_get_remote_error(cnx);
    if (G.is_client) {
        if (!G.printed && G.ready) finalize_sender();
    } else {
        finalize_receiver(cnx);
    }
    G.cnx = NULL;
    G.finished = 1;
}

static int callback(picoquic_cnx_t* cnx, uint64_t stream_id, uint8_t* bytes, size_t length, picoquic_call_back_event_t ev, void* callback_ctx,
    void* v_stream_ctx)
{
    (void)callback_ctx;
    if (G.closed) return 0;
    if (G.cnx == NULL) G.cnx = cnx;
    switch (ev) {
    case picoquic_callback_ready:
        if (G.is_client) start_sender();
        else G.ready = 1;
        break;
    case picoquic_callback_app_wakeup:
        if (G.is_client && G.ready && !G.printed) sender_tick();
        break;
    case picoquic_callback_prepare_to_send:
        if (!G.is_client || G.printed) return 0;
        return G.per_record ? prepare_record(bytes, length, (rec_t*)v_stream_ctx) : prepare_shared(bytes, length);
    case picoquic_callback_stream_data:
    case picoquic_callback_stream_fin:
        if (G.is_client) return 0;
        return receive(cnx, stream_id, bytes, length, ev == picoquic_callback_stream_fin, v_stream_ctx);
    case picoquic_callback_stateless_reset:
    case picoquic_callback_close:
    case picoquic_callback_application_close:
        on_close(cnx);
        break;
    default:
        break;
    }
    return 0;
}

static int loop_cb(picoquic_quic_t* quic, picoquic_packet_loop_cb_enum mode, void* ctx, void* arg)
{
    (void)quic;
    (void)ctx;
    (void)arg;
    if (mode != picoquic_packet_loop_after_receive && mode != picoquic_packet_loop_after_send) return 0;
    if (G.finished) return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
    if (!G.is_client && G.cnx != NULL && !G.closed) {
        if (G.rx_ack_gap > 0 && mode == picoquic_packet_loop_after_receive) {
            G.cnx->ack_gap_remote = G.rx_ack_gap;
            G.cnx->ack_delay_remote = PICOQUIC_ACK_DELAY_MIN;
        }
        if (G.ready) series_push(now_ns());
    }
    if (G.is_client && G.printed && picoquic_current_time() > G.printed_us + LINGER_US) return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
    if (G.is_client && G.per_record && G.ready && !G.printed && G.cnx != NULL) {
        track_streams_blocked_signal();
        if (mode == picoquic_packet_loop_after_receive && (G.blocked || unopened())) open_streams();
    }
    return 0;
}

static int alloc_channels(void)
{
    int c;
    for (c = 0; c < G.nch; c++) {
        if (G.is_client) {
            G.tx[c].ring = (rec_t*)calloc(TX_RING, sizeof(rec_t));
            if (G.tx[c].ring == NULL) return -1;
        } else {
            G.rx[c].ring = (slot_t*)calloc(RX_RING, sizeof(slot_t));
            if (G.rx[c].ring == NULL) return -1;
        }
    }
    return 0;
}

int main(int argc, char** argv)
{
    const char *host = "127.0.0.1", *cert = NULL, *key = NULL, *cc = "bbr", *cc_options = NULL;
    int port = 4455, i, sockbuf = 8388608, ret;
    uint64_t win_stream = 8ull << 20, win_conn = 16ull << 20, t = picoquic_current_time();
    double x_period_ms = 10;
    long long rx_min_ack_delay = -1;
    int train = 0;
    uint32_t size = 64, x_size = 4096, y_size = 65536;
    picoquic_quic_t* quic;
    const picoquic_tp_t* d;

    memset(&G, 0, sizeof(G));
    G.warmup_s = 1.0;
    G.window_s = 4.0;
    G.tail_s = 0.5;
    G.drain_s = 5.0;
    G.idle_s = 3.0;
    G.bulk_s = 20.0;
    G.settle_s = 1.0;
    for (i = 1; i + 1 < argc; i += 2) {
        const char* a = argv[i];
        const char* v = argv[i + 1];
        if (strcmp(a, "--role") == 0) G.is_client = strcmp(v, "client") == 0;
        else if (strcmp(a, "--host") == 0) host = v;
        else if (strcmp(a, "--port") == 0) port = atoi(v);
        else if (strcmp(a, "--cert") == 0) cert = v;
        else if (strcmp(a, "--key") == 0) key = v;
        else if (strcmp(a, "--cc") == 0) cc = v;
        else if (strcmp(a, "--mode") == 0) G.per_record = strcmp(v, "per-record") == 0;
        else if (strcmp(a, "--level") == 0) G.rr = strcmp(v, "rr") == 0;
        else if (strcmp(a, "--max-streams-uni") == 0) G.max_streams_uni = strtoull(v, NULL, 10);
        else if (strcmp(a, "--scenario") == 0) G.loss = strcmp(v, "loss") == 0;
        else if (strcmp(a, "--size") == 0) size = (uint32_t)strtoul(v, NULL, 10);
        else if (strcmp(a, "--rate") == 0) G.rate = atof(v);
        else if (strcmp(a, "--warmup") == 0) G.warmup_s = atof(v);
        else if (strcmp(a, "--window") == 0) G.window_s = atof(v);
        else if (strcmp(a, "--tail") == 0) G.tail_s = atof(v);
        else if (strcmp(a, "--drain") == 0) G.drain_s = atof(v);
        else if (strcmp(a, "--idle") == 0) G.idle_s = atof(v);
        else if (strcmp(a, "--bulk") == 0) G.bulk_s = atof(v);
        else if (strcmp(a, "--settle") == 0) G.settle_s = atof(v);
        else if (strcmp(a, "--x-size") == 0) x_size = (uint32_t)strtoul(v, NULL, 10);
        else if (strcmp(a, "--x-period-ms") == 0) x_period_ms = atof(v);
        else if (strcmp(a, "--y-size") == 0) y_size = (uint32_t)strtoul(v, NULL, 10);
        else if (strcmp(a, "--samples") == 0) G.samples_path = v;
        else if (strcmp(a, "--win-stream") == 0) win_stream = strtoull(v, NULL, 10);
        else if (strcmp(a, "--win-conn") == 0) win_conn = strtoull(v, NULL, 10);
        else if (strcmp(a, "--socket-buffer") == 0) sockbuf = atoi(v);
        else if (strcmp(a, "--rx-fixed-window") == 0) G.rx_fixed_window = strtoull(v, NULL, 10);
        else if (strcmp(a, "--rx-min-ack-delay") == 0) rx_min_ack_delay = strtoll(v, NULL, 10);
        else if (strcmp(a, "--rx-ack-gap") == 0) G.rx_ack_gap = strtoull(v, NULL, 10);
        else if (strcmp(a, "--series-prefix") == 0) G.series_prefix = v;
        else if (strcmp(a, "--train") == 0) train = atoi(v);
        else if (strcmp(a, "--cc-options") == 0) cc_options = v;
        else return 2;
    }
    if (size < REC_HDR || x_size < REC_HDR || y_size < REC_HDR) return 3;
    G.nch = G.loss ? 2 : 1;
    G.tx[0].size = G.loss ? x_size : size;
    G.tx[1].size = y_size;
    G.x_period_ns = (uint64_t)(x_period_ms * 1e6);
    memset(g_pattern, 0x5a, sizeof(g_pattern));
    if (alloc_channels() != 0) return 4;
    if (G.series_prefix != NULL) {
        G.series = (series_row_t*)calloc(SERIES_MAX, sizeof(series_row_t));
        if (G.series == NULL) return 4;
    }

    quic = picoquic_create(8, G.is_client ? NULL : cert, G.is_client ? NULL : key, NULL, ALPN, callback, &G, NULL, NULL, NULL, t, NULL, NULL, NULL, 0);
    if (quic == NULL) return 10;
    picoquic_register_all_congestion_control_algorithms();
    if (picoquic_set_default_congestion_algorithm_by_name(quic, cc) != 0) return 11;
    picoquic_set_default_congestion_algorithm_ex(quic, counting_algorithm(picoquic_get_congestion_algorithm(cc)), cc_options);
    picoquic_set_default_priority(quic, G.rr ? PRIORITY_RR : PRIORITY_FIFO);
    picoquic_set_packet_train_mode(quic, train);
    if (G.is_client) picoquic_set_null_verifier(quic);
    d = picoquic_get_default_tp(quic);
    if (d != NULL) {
        picoquic_tp_t tp;
        memcpy(&tp, d, sizeof(tp));
        G.default_max_streams_uni = tp.initial_max_streams_uni;
        tp.initial_max_data = win_conn;
        tp.initial_max_stream_data_uni = win_stream;
        tp.initial_max_stream_data_bidi_local = win_stream;
        tp.initial_max_stream_data_bidi_remote = win_stream;
        if (G.max_streams_uni > 0) tp.initial_max_streams_uni = G.max_streams_uni;
        if (!G.is_client && G.rx_fixed_window > 0) tp.initial_max_stream_data_uni = G.rx_fixed_window;
        if (!G.is_client && rx_min_ack_delay >= 0) tp.min_ack_delay = (uint64_t)rx_min_ack_delay;
        tp.max_idle_timeout = 120000;
        picoquic_set_default_tp(quic, &tp);
    }
    if (G.max_streams_uni == 0) G.max_streams_uni = G.default_max_streams_uni;

    if (G.is_client) {
        struct sockaddr_storage addr;
        int is_name = 0;
        picoquic_cnx_t* cnx;
        if (picoquic_get_server_address(host, port, &addr, &is_name) != 0) return 12;
        cnx = picoquic_create_cnx(quic, picoquic_null_connection_id, picoquic_null_connection_id, (struct sockaddr*)&addr, t, 0, "localhost", ALPN, 1);
        if (cnx == NULL) return 13;
        picoquic_set_callback(cnx, callback, &G);
        G.cnx = cnx;
        if (picoquic_start_client_cnx(cnx) < 0) return 14;
        ret = picoquic_packet_loop(quic, 0, addr.ss_family, 0, sockbuf, 0, loop_cb, &G);
    } else {
        printf("LISTENING\n");
        fflush(stdout);
        ret = picoquic_packet_loop(quic, port, AF_INET, 0, sockbuf, 0, loop_cb, &G);
    }
    if (G.is_client && !G.printed) printf("SENDER {\"failed\":\"loop ended before the run finished\",\"loop_ret\":%d,\"ready\":%d}\n", ret, G.ready);
    fflush(stdout);
    _exit(0);
}
