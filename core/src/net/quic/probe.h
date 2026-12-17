#pragma once

#include <picoquic.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Bench-only reads of picoquic's own state, for the queue measurements.
typedef struct {
    uint64_t data_sent;
    uint64_t maxdata_remote;
    uint64_t cc_state;
    uint64_t cc_bw;
    uint64_t packets_sent;
    uint64_t packets_received;
    uint64_t trains;
    uint64_t trains_short;
    uint64_t trains_cwin;
    uint64_t trains_pacing;
    uint64_t trains_other;
    uint64_t ack_gap;
    uint64_t ack_delay_us;
    int ack_frequency;
    uint64_t local_max_ack_delay_us;
    uint64_t peer_max_ack_delay_us;
    uint64_t local_max_streams_uni;
    int reset_stream_at;
    int pmtud_required;
    int packet_train_mode;
    int datagram_priority;
    char congestion[16];
    char congestion_options[16];
} dv_probe_connection_t;

typedef struct {
    uint64_t acks;
    uint64_t acks_app_limited;
    uint64_t acked_bytes;
} dv_probe_acks_t;

void dv_probe_connection(picoquic_cnx_t* cnx, dv_probe_connection_t* out);
// Zero when the stream is gone.
int dv_probe_stream(picoquic_cnx_t* cnx, uint64_t stream_id, uint64_t* sent_offset, uint64_t* maxdata_remote);
// The algorithm with every acknowledgement counted per connection before it hears of it; one wrapped algorithm per process.
picoquic_congestion_algorithm_t const* dv_probe_wrap(picoquic_congestion_algorithm_t const* inner);
dv_probe_acks_t dv_probe_acks(picoquic_cnx_t* cnx);

#ifdef __cplusplus
}
#endif
