// R11c harness for picoquic (pi/R11 bench/rt/rt_picoquic.c at 7369478): one end sends a bulk stream and events, the other echoes events.
// Settings audit additions: --peers N connections in one process (to --ports K server ports), --event-hz, and congestion options as name-options.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <picoquic.h>
#include <picosocks.h>
#include <picoquic_utils.h>
#include <picoquic_packet_loop.h>
#include <picoquic_internal.h>
#if defined(__has_include)
#if __has_include(<picoquic_qlog.h>)
#include <picoquic_qlog.h>
#define RT_HAVE_QLOG 1
#endif
#endif

#define REC 64
#define TAG_EVENT 1
#define TAG_BULK 2
#define TAG_ECHO 3
#define ALPN "r11b"

typedef struct rt_stream_s {
    int tag, echo_tagged;
    uint8_t rec[REC];
    size_t used;
} rt_stream_t;

typedef struct rt_ctx_s {
    int is_client;
    int sender;
    uint64_t total;
    double cap_s, warmup_s, baseline_s;
    uint64_t period_us;
    const char* samples_path;
    picoquic_cnx_t* cnx;
    int state;
    uint64_t t0_us, next_us, bulk_t0_us, seq;
    uint64_t e1_id, bulk_id, e2_id;
    int e1_open, e2_open, bulk_hdr;
    uint64_t bulk_sent, bulk_t0_ns, cpu0_ns;
    uint32_t* rtt;
    uint8_t* phase;
    uint64_t* sent;
    size_t n, cap;
    int peer;
    uint64_t p_bytes, p_first_ns, p_now_ns, p_cpu_ns;
    int p_done;
    uint64_t rx_bytes, rx_first_ns, rx_last_ns, rx_cpu0_ns, rx_cpu_end_ns;
    int rx_done;
    int closed, finished, printed;
    uint64_t printed_us, local_err, remote_err;
    int cap_on, cap_active, paused;
    double cap_factor;
    uint64_t cap_bytes, rtt_min_ns, rtt_base_ns, last_est_ns, bw_ref, last_growth_ns;
} rt_ctx_t;

#define CAP_FLOOR 262144ull
#define EST_HIST 2048
#define EST_RATES 600

static uint64_t g_hist_t[EST_HIST], g_hist_b[EST_HIST], g_rates[EST_RATES];
static size_t g_hist_n, g_rates_n;

static rt_ctx_t G;
static uint8_t g_pattern[65536];
/* Settings audit only: several connections in one process, each with its own context. */
#define MAX_CONNS 256
static rt_ctx_t* g_conns[MAX_CONNS];
static int g_nconns, g_multi, g_expect = 1;
/* Settings audit, seventh wave: the sender's summed bytes in flight and congestion windows every 10 ms. */
#define INFLIGHT_MAX 40000
static const char* g_inflight_path;
static uint64_t g_if_t[INFLIGHT_MAX], g_if_b[INFLIGHT_MAX], g_if_c[INFLIGHT_MAX], g_if_next_ns;
static uint32_t g_if_a[INFLIGHT_MAX];
static size_t g_if_n;
/* Settings audit, eighth wave: each connection's BBR bandwidth, pacing rate, window and bytes in flight every 10 ms, and the send watch (sendwatch.c). */
static const char* g_ls_path;
static uint64_t* g_ls_rows;
static size_t g_ls_n, g_ls_cap;
void dv_sendwatch_dump(void);

/* ACK frames that acknowledged new packets, per connection, as the congestion controller hears them (core/src/net/quic/probe.c counts ours the same way) */
static picoquic_congestion_algorithm_t const* g_cc_inner;
static picoquic_congestion_algorithm_t g_cc_counting;
static struct {
    picoquic_cnx_t* cnx;
    uint64_t acks;
} g_acks[256];

static uint64_t* acks_of(picoquic_cnx_t* cnx, int create)
{
    int i;
    for (i = 0; i < 256; i++) {
        if (g_acks[i].cnx == cnx) return &g_acks[i].acks;
    }
    if (!create) return NULL;
    for (i = 0; i < 256; i++) {
        if (g_acks[i].cnx == NULL) {
            g_acks[i].cnx = cnx;
            return &g_acks[i].acks;
        }
    }
    return NULL;
}

static void counting_notify(picoquic_cnx_t* cnx, picoquic_path_t* path_x, picoquic_congestion_notification_t notification, picoquic_per_ack_state_t* ack_state,
    uint64_t current_time)
{
    if (notification == picoquic_congestion_notification_acknowledgement && ack_state != NULL) {
        uint64_t* acks = acks_of(cnx, 1);
        if (acks != NULL) (*acks)++;
    }
    g_cc_inner->alg_notify(cnx, path_x, notification, ack_state, current_time);
}

static uint64_t acks_heard(picoquic_cnx_t* cnx)
{
    uint64_t* acks = cnx == NULL ? NULL : acks_of(cnx, 0);
    return acks == NULL ? 0 : *acks;
}

static void link_row(uint64_t t, int k, picoquic_cnx_t* cnx, const picoquic_path_quality_t* q)
{
    uint64_t state = 0, bw = 0;
    if (g_ls_n + 7 > g_ls_cap) {
        size_t nc = g_ls_cap ? g_ls_cap * 2 : (size_t)1 << 16;
        uint64_t* r = (uint64_t*)realloc(g_ls_rows, nc * sizeof(uint64_t));
        if (r == NULL) return;
        g_ls_rows = r;
        g_ls_cap = nc;
    }
    if (cnx->congestion_alg != NULL && cnx->congestion_alg->alg_observe != NULL && cnx->path != NULL && cnx->path[0] != NULL &&
        cnx->path[0]->congestion_alg_state != NULL)
        cnx->congestion_alg->alg_observe(cnx->path[0], &state, &bw);
    g_ls_rows[g_ls_n++] = t;
    g_ls_rows[g_ls_n++] = (uint64_t)k;
    g_ls_rows[g_ls_n++] = bw;
    g_ls_rows[g_ls_n++] = q->pacing_rate;
    g_ls_rows[g_ls_n++] = q->cwin;
    g_ls_rows[g_ls_n++] = q->bytes_in_transit;
    g_ls_rows[g_ls_n++] = state & 0xff;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t cpu_ns(void)
{
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return ((uint64_t)r.ru_utime.tv_sec + (uint64_t)r.ru_stime.tv_sec) * 1000000000ull +
           ((uint64_t)r.ru_utime.tv_usec + (uint64_t)r.ru_stime.tv_usec) * 1000ull;
}

static void add_sample(rt_ctx_t* c, uint8_t phase, uint32_t rtt_us, uint64_t sent_ns)
{
    if (c->n == c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 4096;
        uint32_t* r = (uint32_t*)realloc(c->rtt, nc * sizeof(uint32_t));
        uint8_t* p = (uint8_t*)realloc(c->phase, nc);
        uint64_t* s = (uint64_t*)realloc(c->sent, nc * sizeof(uint64_t));
        if (r != NULL) c->rtt = r;
        if (p != NULL) c->phase = p;
        if (s != NULL) c->sent = s;
        if (r == NULL || p == NULL || s == NULL) return;
        c->cap = nc;
    }
    c->rtt[c->n] = rtt_us;
    c->phase[c->n] = phase;
    c->sent[c->n] = sent_ns;
    c->n++;
}

static void finalize_sender(rt_ctx_t* c, int completed)
{
    size_t i, nb = 0, nl = 0;
    double secs, mbit;
    picoquic_path_quality_t q;
    if (c->printed) return;
    c->printed = 1;
    memset(&q, 0, sizeof(q));
    if (c->cnx != NULL) picoquic_get_default_path_quality(c->cnx, &q);
    secs = (c->p_first_ns && c->p_now_ns > c->p_first_ns) ? (double)(c->p_now_ns - c->p_first_ns) / 1e9 : 0.0;
    mbit = secs > 0 ? (double)c->p_bytes * 8.0 / secs / 1e6 : 0.0;
    for (i = 0; i < c->n; i++) {
        if (c->phase[i] == 0) nb++;
        else nl++;
    }
    if (c->samples_path != NULL && !g_multi) {
        FILE* f = fopen(c->samples_path, "w");
        if (f != NULL) {
            for (i = 0; i < c->n; i++) fprintf(f, "%u,%u\n", (unsigned)c->phase[i], (unsigned)c->rtt[i]);
            fclose(f);
        }
    } else if (c->samples_path != NULL) {
        char name[1024];
        FILE* f;
        snprintf(name, sizeof(name), "%s.%d", c->samples_path, c->peer);
        f = fopen(name, "w");
        if (f != NULL) {
            for (i = 0; i < c->n; i++) fprintf(f, "%u,%u,%llu\n", (unsigned)c->phase[i], (unsigned)c->rtt[i], (unsigned long long)c->sent[i]);
            fclose(f);
        }
    }
    printf("RESULT {\"lib\":\"picoquic\",\"duty\":\"sender\",\"peer\":%d,\"bulk_first_ns\":%llu,\"bulk_end_ns\":%llu,\"completed\":%s,\"bulk_bytes\":%llu,\"bulk_s\":%.4f,"
           "\"goodput_mbit_s\":%.2f,\"sender_cpu_ns\":%llu,\"receiver_cpu_ns\":%llu,\"events_baseline\":%zu,"
           "\"events_loaded\":%zu,\"closed_early\":%d,\"local_error\":%llu,\"remote_error\":%llu,\"connection_error\":\"%s\","
           "\"packets\":%llu,\"lost\":%llu,\"timer_losses\":%llu,\"spurious\":%llu,\"trains\":%llu,\"trains_short\":%llu,\"trains_cwin\":%llu,"
           "\"trains_pacing\":%llu,\"trains_other\":%llu,\"cnx_packets\":%llu,\"acks\":%llu}\n",
           c->peer, (unsigned long long)c->p_first_ns, (unsigned long long)c->p_now_ns, completed ? "true" : "false", (unsigned long long)c->p_bytes, secs, mbit,
           (unsigned long long)(cpu_ns() - c->cpu0_ns), (unsigned long long)c->p_cpu_ns, nb, nl,
           (c->closed && !completed) ? 1 : 0, (unsigned long long)c->local_err, (unsigned long long)c->remote_err,
           (c->closed && !completed) ? "connection closed before completion" : "",
           (unsigned long long)q.sent, (unsigned long long)q.lost, (unsigned long long)q.timer_losses, (unsigned long long)q.spurious_losses,
           (unsigned long long)(c->cnx ? c->cnx->nb_trains_sent : 0), (unsigned long long)(c->cnx ? c->cnx->nb_trains_short : 0),
           (unsigned long long)(c->cnx ? c->cnx->nb_trains_blocked_cwin : 0), (unsigned long long)(c->cnx ? c->cnx->nb_trains_blocked_pacing : 0),
           (unsigned long long)(c->cnx ? c->cnx->nb_trains_blocked_others : 0), (unsigned long long)(c->cnx ? c->cnx->nb_packets_sent : 0),
           (unsigned long long)acks_heard(c->cnx));
    fflush(stdout);
    c->printed_us = picoquic_current_time();
}

static void put64(uint8_t* p, uint64_t v) { memcpy(p, &v, 8); }
static uint64_t get64(const uint8_t* p)
{
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static void open_echo(rt_ctx_t* c, picoquic_cnx_t* cnx)
{
    uint8_t tag = TAG_ECHO;
    c->e2_id = picoquic_get_next_local_stream_id(cnx, 1);
    picoquic_add_to_stream(cnx, c->e2_id, &tag, 1, 0);
    picoquic_set_stream_priority(cnx, c->e2_id, 0);
    c->e2_open = 1;
}

static void echo_record(rt_ctx_t* c, picoquic_cnx_t* cnx, uint64_t stream_id, rt_stream_t* s, const uint8_t* rec)
{
    uint8_t out[REC];
    uint32_t flags = c->rx_done ? 1u : 0u;
    uint64_t nowv, cpu, target = c->e2_id, t_send = get64(rec + 8), arrived = now_ns();
    uint32_t phase;
    int bidi = (stream_id & 2) == 0;
    memcpy(&phase, rec + 16, 4);
    if (phase < 2 && arrived > t_send) add_sample(c, (uint8_t)phase, (uint32_t)((arrived - t_send) / 1000), t_send);
    if (bidi) {
        target = stream_id;
        if (!s->echo_tagged) {
            uint8_t tag = TAG_ECHO;
            picoquic_add_to_stream_with_ctx(cnx, target, &tag, 1, 0, s);
            s->echo_tagged = 1;
        }
    } else if (!c->e2_open) {
        return;
    }
    memcpy(out, rec, REC);
    memcpy(out + 20, &flags, 4);
    put64(out + 24, c->rx_bytes);
    put64(out + 32, c->rx_first_ns);
    nowv = c->rx_done ? c->rx_last_ns : now_ns();
    put64(out + 40, nowv);
    cpu = c->rx_first_ns ? ((c->rx_done ? c->rx_cpu_end_ns : cpu_ns()) - c->rx_cpu0_ns) : 0;
    put64(out + 48, cpu);
    {
        static int failures;
        int rc = picoquic_add_to_stream_with_ctx(cnx, target, out, REC, 0, bidi ? (void*)s : NULL);
        if (rc != 0 && failures < 10) {
            failures++;
            fprintf(stderr, "echo add_to_stream rc=%d stream=%llu\n", rc, (unsigned long long)target);
        }
    }
}

static void cap_update(rt_ctx_t* c, uint64_t now)
{
    uint64_t rtt = c->rtt_base_ns != 0 ? c->rtt_base_ns : (c->rtt_min_ns == UINT64_MAX ? 100000000ull : c->rtt_min_ns);
    uint64_t window = 2 * rtt > 500000000ull ? 2 * rtt : 500000000ull;
    uint64_t rate = 0, bw = 0;
    size_t k, i, span;
    if (now - c->last_est_ns < 5000000ull) return;
    c->last_est_ns = now;
    g_hist_t[g_hist_n % EST_HIST] = now;
    g_hist_b[g_hist_n % EST_HIST] = c->p_bytes;
    g_hist_n++;
    span = g_hist_n < EST_HIST ? g_hist_n : EST_HIST;
    for (k = 1; k < span; k++) {
        i = (g_hist_n - 1 - k) % EST_HIST;
        if (g_hist_t[i] + window <= now) {
            rate = (c->p_bytes - g_hist_b[i]) * 1000000000ull / (now - g_hist_t[i]);
            break;
        }
    }
    g_rates[g_rates_n % EST_RATES] = rate;
    g_rates_n++;
    span = g_rates_n < EST_RATES ? g_rates_n : EST_RATES;
    for (k = 0; k < span; k++) {
        if (g_rates[k] > bw) bw = g_rates[k];
    }
    if ((double)bw > 1.25 * (double)c->bw_ref) {
        c->bw_ref = bw;
        c->last_growth_ns = now;
    }
    if (!c->cap_active && c->bw_ref > 0 && now - c->last_growth_ns >= (3 * window > 300000000ull ? 3 * window : 300000000ull)) c->cap_active = 1;
    c->cap_bytes = (uint64_t)(c->cap_factor * (double)bw * (double)rtt / 1e9);
    if (c->cap_bytes < CAP_FLOOR) c->cap_bytes = CAP_FLOOR;
    if (g_hist_n % 200 == 0 && c->cnx != NULL) {
        picoquic_path_quality_t q;
        memset(&q, 0, sizeof(q));
        picoquic_get_default_path_quality(c->cnx, &q);
        fprintf(stderr, "cap active=%d bytes=%llu bw=%llu rtt_base_us=%llu transit=%llu cwin=%llu rtt_us=%llu paused=%d echo_bytes=%llu\n", c->cap_active, (unsigned long long)c->cap_bytes,
            (unsigned long long)bw, (unsigned long long)(rtt / 1000), (unsigned long long)q.bytes_in_transit, (unsigned long long)q.cwin,
            (unsigned long long)q.rtt, c->paused, (unsigned long long)c->p_bytes);
    }
}

static void sender_echo(rt_ctx_t* c, const uint8_t* rec)
{
    uint64_t t_send = get64(rec + 8), now = now_ns(), bytes = get64(rec + 24);
    uint32_t phase, flags;
    memcpy(&phase, rec + 16, 4);
    memcpy(&flags, rec + 20, 4);
    if (now > t_send && now - t_send < c->rtt_min_ns) c->rtt_min_ns = now - t_send;
    if (phase < 2 && now > t_send) add_sample(c, (uint8_t)phase, (uint32_t)((now - t_send) / 1000), t_send);
    if (bytes >= c->p_bytes) {
        c->p_bytes = bytes;
        c->p_first_ns = get64(rec + 32);
        c->p_now_ns = get64(rec + 40);
        c->p_cpu_ns = get64(rec + 48);
    }
    if (flags & 1u) c->p_done = 1;
}

static int on_data(rt_ctx_t* c, picoquic_cnx_t* cnx, uint64_t stream_id, uint8_t* data, size_t len, int fin, void* v)
{
    rt_stream_t* s = (rt_stream_t*)v;
    size_t i = 0;
    if (s == NULL) {
        s = (rt_stream_t*)calloc(1, sizeof(rt_stream_t));
        if (s == NULL) return -1;
        if (picoquic_set_app_stream_ctx(cnx, stream_id, s) != 0) {
            free(s);
            return -1;
        }
    }
    if (s->tag == 0 && len > 0) {
        s->tag = data[0];
        i = 1;
    }
    if (s->tag == TAG_BULK) {
        if (len > i) {
            if (c->rx_first_ns == 0) {
                c->rx_first_ns = now_ns();
                c->rx_cpu0_ns = cpu_ns();
            }
            c->rx_bytes += len - i;
        }
        if (fin) {
            c->rx_last_ns = now_ns();
            c->rx_cpu_end_ns = cpu_ns();
            c->rx_done = 1;
        }
    } else if (s->tag == TAG_EVENT || s->tag == TAG_ECHO) {
        while (i < len) {
            size_t take = REC - s->used;
            if (take > len - i) take = len - i;
            memcpy(s->rec + s->used, data + i, take);
            s->used += take;
            i += take;
            if (s->used == REC) {
                if (s->tag == TAG_EVENT) echo_record(c, cnx, stream_id, s, s->rec);
                else sender_echo(c, s->rec);
                s->used = 0;
            }
        }
    }
    return 0;
}

static uint64_t bytes_in_transit(picoquic_cnx_t* cnx)
{
    picoquic_path_quality_t q;
    memset(&q, 0, sizeof(q));
    picoquic_get_default_path_quality(cnx, &q);
    return q.bytes_in_transit;
}

static void cap_resume(rt_ctx_t* c, picoquic_cnx_t* cnx)
{
    if (c->paused && (!c->cap_active || bytes_in_transit(cnx) < c->cap_bytes)) {
        c->paused = 0;
        picoquic_mark_active_stream(cnx, c->bulk_id, 1, NULL);
    }
}

static int bulk_prepare(rt_ctx_t* c, picoquic_cnx_t* cnx, uint64_t stream_id, uint8_t* ctx, size_t length)
{
    size_t want, n, o = 0;
    int fin;
    uint8_t* buf;
    if (!c->sender || stream_id != c->bulk_id) return 0;
    if (c->cap_on && c->cap_active && c->bulk_hdr && bytes_in_transit(cnx) >= c->cap_bytes) {
        c->paused = 1;
        return 0;
    }
    want = (c->total - c->bulk_sent) + (c->bulk_hdr ? 0 : 1);
    n = want < length ? want : length;
    fin = (n == want);
    buf = picoquic_provide_stream_data_buffer(ctx, n, fin, !fin);
    if (buf == NULL) return -1;
    if (!c->bulk_hdr) {
        buf[o++] = TAG_BULK;
        c->bulk_hdr = 1;
    }
    while (o < n) {
        size_t k = n - o;
        if (k > sizeof(g_pattern)) k = sizeof(g_pattern);
        memcpy(buf + o, g_pattern, k);
        o += k;
        c->bulk_sent += k;
    }
    return 0;
}

static int cmp_u32(const void* a, const void* b)
{
    uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static uint64_t baseline_median_ns(rt_ctx_t* c)
{
    size_t i, k = 0;
    uint32_t* tmp = (uint32_t*)malloc((c->n + 1) * sizeof(uint32_t));
    uint64_t median = 0;
    if (tmp == NULL) return 0;
    for (i = 0; i < c->n; i++) {
        if (c->phase[i] == 0) tmp[k++] = c->rtt[i];
    }
    if (k > 0) {
        qsort(tmp, k, sizeof(uint32_t), cmp_u32);
        median = (uint64_t)tmp[k / 2] * 1000ull;
    }
    free(tmp);
    return median;
}

static void sender_tick(rt_ctx_t* c, picoquic_cnx_t* cnx)
{
    uint64_t now_us = picoquic_current_time();
    double el;
    uint8_t rec[REC];
    uint32_t phase;
    if (c->finished || c->printed) return;
    if (!c->e1_open) {
        uint8_t tag = TAG_EVENT;
        c->e1_id = picoquic_get_next_local_stream_id(cnx, 1);
        picoquic_add_to_stream(cnx, c->e1_id, &tag, 1, 0);
        picoquic_set_stream_priority(cnx, c->e1_id, 0);
        c->e1_open = 1;
    }
    el = (double)(now_us - c->t0_us) / 1e6;
    if (c->state == 1 && el >= c->warmup_s) c->state = 2;
    if (c->state == 2 && el >= c->warmup_s + c->baseline_s) {
        c->state = 3;
        c->rtt_base_ns = baseline_median_ns(c);
        c->bulk_t0_us = now_us;
        c->bulk_t0_ns = now_ns();
        c->cpu0_ns = cpu_ns();
        c->bulk_id = picoquic_get_next_local_stream_id(cnx, 1);
        picoquic_mark_active_stream(cnx, c->bulk_id, 1, NULL);
        picoquic_set_stream_priority(cnx, c->bulk_id, 9);
    }
    if (c->state == 3) {
        if (c->p_done) {
            finalize_sender(c, 1);
            picoquic_close(cnx, 0);
            return;
        }
        if ((double)(now_us - c->bulk_t0_us) / 1e6 > c->cap_s) {
            finalize_sender(c, 0);
            picoquic_close(cnx, 0);
            return;
        }
    }
    memset(rec, 0, sizeof(rec));
    c->seq++;
    put64(rec, c->seq);
    put64(rec + 8, now_ns());
    phase = c->state == 1 ? 2u : (c->state == 2 ? 0u : 1u);
    memcpy(rec + 16, &phase, 4);
    picoquic_add_to_stream(cnx, c->e1_id, rec, REC, 0);
    c->next_us += c->period_us;
    if (c->next_us <= now_us) c->next_us = now_us + c->period_us;
}

static void sender_wake(rt_ctx_t* c, picoquic_cnx_t* cnx)
{
    uint64_t now_us = picoquic_current_time(), wake;
    if (c->finished || c->printed) return;
    if (now_us >= c->next_us) sender_tick(c, cnx);
    if (c->finished || c->printed) return;
    wake = c->next_us;
    if (c->cap_on && c->state == 3) {
        cap_update(c, now_ns());
        cap_resume(c, cnx);
    }
    picoquic_set_app_wake_time(cnx, wake);
}

static void on_close(rt_ctx_t* c, picoquic_cnx_t* cnx)
{
    c->closed = 1;
    c->local_err = picoquic_get_local_error(cnx);
    c->remote_err = picoquic_get_remote_error(cnx);
    if (c->sender) {
        finalize_sender(c, 0);
    } else if (!c->printed) {
        picoquic_path_quality_t q;
        memset(&q, 0, sizeof(q));
        picoquic_get_default_path_quality(cnx, &q);
        c->printed = 1;
        if (c->samples_path != NULL) {
            /* one-way event delays at the receiver: phase, microseconds, send time */
            char name[1024];
            FILE* f;
            size_t i;
            snprintf(name, sizeof(name), "%s.%d", c->samples_path, c->peer);
            f = fopen(name, "w");
            if (f != NULL) {
                for (i = 0; i < c->n; i++) fprintf(f, "%u,%u,%llu\n", (unsigned)c->phase[i], (unsigned)c->rtt[i], (unsigned long long)c->sent[i]);
                fclose(f);
            }
        }
        printf("RECEIVER {\"lib\":\"picoquic\",\"conn\":%d,\"bulk_bytes\":%llu,\"done\":%s,\"rx_first_ns\":%llu,\"rx_last_ns\":%llu,\"events\":%zu,\"local_error\":%llu,\"remote_error\":%llu,"
               "\"packets_sent\":%llu,\"ack_gap\":%llu,\"ack_delay_us\":%llu,\"ack_frequency\":%d}\n",
               c->peer, (unsigned long long)c->rx_bytes, c->rx_done ? "true" : "false", (unsigned long long)c->rx_first_ns, (unsigned long long)c->rx_last_ns, c->n,
               (unsigned long long)c->local_err, (unsigned long long)c->remote_err, (unsigned long long)q.sent, (unsigned long long)cnx->ack_gap_remote,
               (unsigned long long)cnx->ack_delay_remote, cnx->is_ack_frequency_negotiated ? 1 : 0);
        fflush(stdout);
        dv_sendwatch_dump();
    }
    c->finished = 1;
}

static rt_ctx_t* adopt(picoquic_cnx_t* cnx);

static int rt_callback(picoquic_cnx_t* cnx, uint64_t stream_id, uint8_t* bytes, size_t length,
    picoquic_call_back_event_t ev, void* callback_ctx, void* v_stream_ctx)
{
    rt_ctx_t* c = (callback_ctx != NULL && callback_ctx != (void*)&G) ? (rt_ctx_t*)callback_ctx : (g_multi ? adopt(cnx) : &G);
    static int traced;
    if (c == NULL) return -1;
    if (traced < 400 && (ev != picoquic_callback_stream_data || traced < 20) && getenv("RT_TRACE") != NULL) {
        traced++;
        fprintf(stderr, "cb ev=%d stream=%llu len=%zu\n", (int)ev, (unsigned long long)stream_id, length);
    }
    if (c->cnx == NULL) c->cnx = cnx;
    switch (ev) {
    case picoquic_callback_ready:
        if (c->sender) {
            c->t0_us = picoquic_current_time();
            c->next_us = c->t0_us + c->period_us;
            c->state = 1;
            picoquic_set_app_wake_time(cnx, c->next_us);
        } else {
            open_echo(c, cnx);
        }
        break;
    case picoquic_callback_app_wakeup:
        if (c->sender) sender_wake(c, cnx);
        break;
    case picoquic_callback_stream_data:
        return on_data(c, cnx, stream_id, bytes, length, 0, v_stream_ctx);
    case picoquic_callback_stream_fin:
        return on_data(c, cnx, stream_id, bytes, length, 1, v_stream_ctx);
    case picoquic_callback_prepare_to_send:
        return bulk_prepare(c, cnx, stream_id, bytes, length);
    case picoquic_callback_stateless_reset:
    case picoquic_callback_close:
    case picoquic_callback_application_close:
        on_close(c, cnx);
        break;
    default:
        break;
    }
    return 0;
}

/* A server connection gets its own context, a copy of the settings in G. */
static rt_ctx_t* adopt(picoquic_cnx_t* cnx)
{
    rt_ctx_t* c;
    if (g_nconns >= MAX_CONNS) return NULL;
    c = (rt_ctx_t*)malloc(sizeof(rt_ctx_t));
    if (c == NULL) return NULL;
    *c = G;
    c->peer = g_nconns;
    c->cnx = cnx;
    g_conns[g_nconns++] = c;
    picoquic_set_callback(cnx, rt_callback, c);
    return c;
}

static int multi_loop_cb(picoquic_packet_loop_cb_enum mode)
{
    int k, all_finished = g_nconns >= g_expect, all_printed = g_nconns >= g_expect;
    uint64_t last_printed = 0;
    if ((g_inflight_path != NULL || g_ls_path != NULL) && G.sender && g_if_n < INFLIGHT_MAX && now_ns() >= g_if_next_ns) {
        uint64_t flight = 0, cwin = 0, t = now_ns();
        uint32_t sending = 0;
        g_if_next_ns = t + 10000000ull;
        for (k = 0; k < g_nconns; k++) {
            picoquic_path_quality_t q;
            if (g_conns[k]->cnx == NULL || g_conns[k]->finished) continue;
            memset(&q, 0, sizeof(q));
            picoquic_get_default_path_quality(g_conns[k]->cnx, &q);
            flight += q.bytes_in_transit;
            cwin += q.cwin;
            if (g_ls_path != NULL) link_row(t, k, g_conns[k]->cnx, &q);
            if (g_conns[k]->state == 3 && !g_conns[k]->printed) sending++;
        }
        g_if_t[g_if_n] = t;
        g_if_b[g_if_n] = flight;
        g_if_c[g_if_n] = cwin;
        g_if_a[g_if_n] = sending;
        g_if_n++;
    }
    if (mode != picoquic_packet_loop_after_send) return 0;
    for (k = 0; k < g_nconns; k++) {
        if (!g_conns[k]->finished) all_finished = 0;
        if (!g_conns[k]->printed) all_printed = 0;
        else if (g_conns[k]->printed_us > last_printed) last_printed = g_conns[k]->printed_us;
    }
    if (all_finished) return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
    if (G.sender && all_printed && picoquic_current_time() > last_printed + 1500000) return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
    return 0;
}

static int rt_loop_cb(picoquic_quic_t* quic, picoquic_packet_loop_cb_enum mode, void* ctx, void* arg)
{
    rt_ctx_t* c = (rt_ctx_t*)ctx;
    (void)quic;
    (void)arg;
    if (g_multi) return multi_loop_cb(mode);
    if (mode == picoquic_packet_loop_after_receive && c->cap_on && c->sender && c->paused && c->cnx != NULL) cap_resume(c, c->cnx);
    if (mode == picoquic_packet_loop_after_send) {
        if (c->finished) return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
        if (c->sender && c->printed && picoquic_current_time() > c->printed_us + 1500000) return PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP;
    }
    return 0;
}

int main(int argc, char** argv)
{
    const char *host = "127.0.0.1", *cert = NULL, *key = NULL, *cc = "cubic";
    int port = 4455, i, sockbuf = 0, no_gso = 0, ports = 1, force_multi = 0;
    uint64_t win_stream = 8ull << 20, win_conn = 16ull << 20;
    uint32_t hz = 200;
    picoquic_quic_t* quic;
    picoquic_cnx_t* cnx = NULL;
    uint64_t t = picoquic_current_time();
    int ret;
    const picoquic_tp_t* d;

    memset(&G, 0, sizeof(G));
    G.total = 256ull << 20;
    G.cap_s = 30;
    G.warmup_s = 0.5;
    G.baseline_s = 3.0;
    for (i = 1; i + 1 < argc; i += 2) {
        const char* a = argv[i];
        const char* v = argv[i + 1];
        if (strcmp(a, "--role") == 0) G.is_client = strcmp(v, "client") == 0;
        else if (strcmp(a, "--duty") == 0) G.sender = strcmp(v, "sender") == 0;
        else if (strcmp(a, "--host") == 0) host = v;
        else if (strcmp(a, "--port") == 0) port = atoi(v);
        else if (strcmp(a, "--cert") == 0) cert = v;
        else if (strcmp(a, "--key") == 0) key = v;
        else if (strcmp(a, "--cc") == 0) cc = v;
        else if (strcmp(a, "--bulk-bytes") == 0) G.total = strtoull(v, NULL, 10);
        else if (strcmp(a, "--cap-seconds") == 0) G.cap_s = atof(v);
        else if (strcmp(a, "--samples") == 0) G.samples_path = v;
        else if (strcmp(a, "--warmup") == 0) G.warmup_s = atof(v);
        else if (strcmp(a, "--baseline") == 0) G.baseline_s = atof(v);
        else if (strcmp(a, "--win-stream") == 0) win_stream = strtoull(v, NULL, 10);
        else if (strcmp(a, "--win-conn") == 0) win_conn = strtoull(v, NULL, 10);
        else if (strcmp(a, "--socket-buffer") == 0) sockbuf = atoi(v);
        else if (strcmp(a, "--cap") == 0) G.cap_on = strcmp(v, "bdp") == 0;
        else if (strcmp(a, "--cap-factor") == 0) G.cap_factor = atof(v);
        else if (strcmp(a, "--cap-check") == 0 || strcmp(a, "--poll-us") == 0) continue;
        else if (strcmp(a, "--no-gso") == 0) no_gso = atoi(v);
        else if (strcmp(a, "--peers") == 0) g_expect = atoi(v);
        else if (strcmp(a, "--ports") == 0) ports = atoi(v);
        else if (strcmp(a, "--event-hz") == 0) hz = (uint32_t)atoi(v);
        else if (strcmp(a, "--multi") == 0) force_multi = atoi(v);
        else if (strcmp(a, "--inflight-series") == 0) g_inflight_path = v;
        else if (strcmp(a, "--link-series") == 0) g_ls_path = v;
        else if (strcmp(a, "--chunk") == 0 || strcmp(a, "--exec") == 0 || strcmp(a, "--send-buffering") == 0 || strcmp(a, "--ideal-mult") == 0) continue;
        else return 2;
    }
    if (g_expect < 1 || g_expect > MAX_CONNS || ports < 1 || hz < 1) return 2;
    g_multi = g_expect > 1 || force_multi;
    G.period_us = 1000000ull / hz;
    G.rtt_min_ns = UINT64_MAX;
    G.cap_bytes = CAP_FLOOR;
    if (G.cap_factor <= 0) G.cap_factor = 1.25;
    memset(g_pattern, 0x5a, sizeof(g_pattern));

    quic = picoquic_create(g_multi ? (uint32_t)(2 * g_expect + 8) : 8, G.is_client ? NULL : cert, G.is_client ? NULL : key, NULL, ALPN, rt_callback, &G, NULL, NULL, NULL, t,
        NULL, NULL, NULL, 0);
    if (quic == NULL) return 10;
    picoquic_register_all_congestion_control_algorithms();
    if (strchr(cc, '-') != NULL) {
        /* name-options, such as bbr-R for BBR without its quick probes after startup */
        char name[32];
        size_t len = (size_t)(strchr(cc, '-') - cc);
        picoquic_congestion_algorithm_t const* alg;
        if (len >= sizeof(name)) return 11;
        memcpy(name, cc, len);
        name[len] = 0;
        alg = picoquic_get_congestion_algorithm(name);
        if (alg == NULL) return 11;
        g_cc_inner = alg;
        memcpy(&g_cc_counting, alg, sizeof(g_cc_counting));
        g_cc_counting.alg_notify = counting_notify;
        picoquic_set_default_congestion_algorithm_ex(quic, &g_cc_counting, cc + len + 1);
    } else if (picoquic_set_default_congestion_algorithm_by_name(quic, cc) != 0) {
        return 11;
    }
    if (G.is_client) picoquic_set_null_verifier(quic);
#ifdef RT_HAVE_QLOG
    if (getenv("RT_QLOG") != NULL) {
        picoquic_set_qlog(quic, getenv("RT_QLOG"));
        picoquic_set_log_level(quic, 1);
    }
#endif
    d = picoquic_get_default_tp(quic);
    if (d != NULL) {
        picoquic_tp_t tp;
        memcpy(&tp, d, sizeof(tp));
        tp.initial_max_data = win_conn;
        tp.initial_max_stream_data_uni = win_stream;
        tp.initial_max_streams_uni = 16;
        tp.initial_max_streams_bidi = 16;
        tp.initial_max_stream_data_bidi_remote = win_stream;
        tp.max_idle_timeout = 120000;
        picoquic_set_default_tp(quic, &tp);
    }

    if (G.is_client && g_multi) {
        struct sockaddr_storage addr;
        int is_name = 0, k;
        for (k = 0; k < g_expect; k++) {
            rt_ctx_t* nc = (rt_ctx_t*)malloc(sizeof(rt_ctx_t));
            if (nc == NULL) return 13;
            *nc = G;
            nc->peer = k;
            if (picoquic_get_server_address(host, port + k % ports, &addr, &is_name) != 0) return 12;
            cnx = picoquic_create_cnx(quic, picoquic_null_connection_id, picoquic_null_connection_id, (struct sockaddr*)&addr, t, 0,
                "localhost", ALPN, 1);
            if (cnx == NULL) return 13;
            picoquic_set_callback(cnx, rt_callback, nc);
            nc->cnx = cnx;
            g_conns[g_nconns++] = nc;
            if (picoquic_start_client_cnx(cnx) < 0) return 14;
        }
        ret = picoquic_packet_loop(quic, 0, addr.ss_family, 0, sockbuf, no_gso, rt_loop_cb, &G);
        for (k = 0; k < g_nconns; k++) {
            if (G.sender && !g_conns[k]->printed) finalize_sender(g_conns[k], 0);
        }
    } else if (G.is_client) {
        struct sockaddr_storage addr;
        int is_name = 0;
        if (picoquic_get_server_address(host, port, &addr, &is_name) != 0) return 12;
        cnx = picoquic_create_cnx(quic, picoquic_null_connection_id, picoquic_null_connection_id, (struct sockaddr*)&addr, t, 0,
            "localhost", ALPN, 1);
        if (cnx == NULL) return 13;
        picoquic_set_callback(cnx, rt_callback, &G);
        G.cnx = cnx;
        if (picoquic_start_client_cnx(cnx) < 0) return 14;
        ret = picoquic_packet_loop(quic, 0, addr.ss_family, 0, sockbuf, no_gso, rt_loop_cb, &G);
    } else {
        printf("LISTENING\n");
        fflush(stdout);
        ret = picoquic_packet_loop(quic, port, AF_INET, 0, sockbuf, no_gso, rt_loop_cb, &G);
    }
    if (G.sender && !G.printed && !g_multi) finalize_sender(&G, 0);
    if (g_inflight_path != NULL && G.sender) {
        FILE* f = fopen(g_inflight_path, "w");
        size_t k;
        if (f != NULL) {
            for (k = 0; k < g_if_n; k++)
                fprintf(f, "%llu,%llu,%llu,%u\n", (unsigned long long)g_if_t[k], (unsigned long long)g_if_b[k], (unsigned long long)g_if_c[k], (unsigned)g_if_a[k]);
            fclose(f);
        }
    }
    if (g_ls_path != NULL && G.sender) {
        FILE* f = fopen(g_ls_path, "w");
        size_t k;
        if (f != NULL) {
            for (k = 0; k + 7 <= g_ls_n; k += 7)
                fprintf(f, "%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", (unsigned long long)g_ls_rows[k], (unsigned long long)g_ls_rows[k + 1],
                    (unsigned long long)g_ls_rows[k + 2], (unsigned long long)g_ls_rows[k + 3], (unsigned long long)g_ls_rows[k + 4],
                    (unsigned long long)g_ls_rows[k + 5], (unsigned long long)g_ls_rows[k + 6]);
            fclose(f);
        }
    }
    dv_sendwatch_dump();
    (void)ret;
    fflush(stdout);
    _exit(0);
}
