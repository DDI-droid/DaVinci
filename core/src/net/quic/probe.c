#include "probe.h"

#include <picoquic_internal.h>
#include <string.h>

#define DV_PROBE_CONNECTIONS 16

static picoquic_congestion_algorithm_t counting;
static picoquic_congestion_algorithm_t const* wrapped;
static struct {
    picoquic_cnx_t* cnx;
    dv_probe_acks_t acks;
} table[DV_PROBE_CONNECTIONS];

static dv_probe_acks_t* entry_of(picoquic_cnx_t* cnx, int create)
{
    int i;
    for (i = 0; i < DV_PROBE_CONNECTIONS; i++) {
        if (table[i].cnx == cnx) return &table[i].acks;
    }
    if (!create) return NULL;
    for (i = 0; i < DV_PROBE_CONNECTIONS; i++) {
        if (table[i].cnx == NULL) {
            table[i].cnx = cnx;
            return &table[i].acks;
        }
    }
    return NULL;
}

static void counting_notify(picoquic_cnx_t* cnx, picoquic_path_t* path_x, picoquic_congestion_notification_t notification, picoquic_per_ack_state_t* ack_state,
    uint64_t current_time)
{
    if (notification == picoquic_congestion_notification_acknowledgement && ack_state != NULL) {
        dv_probe_acks_t* acks = entry_of(cnx, 1);
        if (acks != NULL) {
            acks->acks++;
            acks->acks_app_limited += ack_state->is_app_limited;
            acks->acked_bytes += ack_state->nb_bytes_acknowledged;
        }
    }
    wrapped->alg_notify(cnx, path_x, notification, ack_state, current_time);
}

picoquic_congestion_algorithm_t const* dv_probe_wrap(picoquic_congestion_algorithm_t const* inner)
{
    if (inner == NULL) return NULL;
    wrapped = inner;
    memcpy(&counting, inner, sizeof(counting));
    counting.alg_notify = counting_notify;
    return &counting;
}

dv_probe_acks_t dv_probe_acks(picoquic_cnx_t* cnx)
{
    dv_probe_acks_t none;
    const dv_probe_acks_t* acks = entry_of(cnx, 0);
    memset(&none, 0, sizeof(none));
    return acks == NULL ? none : *acks;
}

void dv_probe_connection(picoquic_cnx_t* cnx, dv_probe_connection_t* out)
{
    memset(out, 0, sizeof(*out));
    out->data_sent = cnx->data_sent;
    out->maxdata_remote = cnx->maxdata_remote;
    out->packets_sent = cnx->nb_packets_sent;
    out->packets_received = cnx->nb_packets_received;
    out->trains = cnx->nb_trains_sent;
    out->trains_short = cnx->nb_trains_short;
    out->trains_cwin = cnx->nb_trains_blocked_cwin;
    out->trains_pacing = cnx->nb_trains_blocked_pacing;
    out->trains_other = cnx->nb_trains_blocked_others;
    out->ack_gap = cnx->ack_gap_remote;
    out->ack_delay_us = cnx->ack_delay_remote;
    out->ack_frequency = cnx->is_ack_frequency_negotiated;
    out->local_max_ack_delay_us = cnx->local_parameters.max_ack_delay;
    out->peer_max_ack_delay_us = cnx->remote_parameters.max_ack_delay;
    out->local_max_streams_uni = cnx->local_parameters.initial_max_streams_uni;
    out->reset_stream_at = cnx->is_reset_stream_at_enabled;
    out->pmtud_required = cnx->pmtud_policy == picoquic_pmtud_required;
    out->packet_train_mode = cnx->quic->packet_train_mode;
    out->datagram_priority = cnx->datagram_priority;
    if (cnx->congestion_alg != NULL && cnx->congestion_alg->congestion_algorithm_id != NULL)
        strncpy(out->congestion, cnx->congestion_alg->congestion_algorithm_id, sizeof(out->congestion) - 1);
    if (cnx->congestion_alg_option_string != NULL) strncpy(out->congestion_options, cnx->congestion_alg_option_string, sizeof(out->congestion_options) - 1);
    if (cnx->congestion_alg != NULL && cnx->congestion_alg->alg_observe != NULL && cnx->path != NULL && cnx->path[0] != NULL &&
        cnx->path[0]->congestion_alg_state != NULL) {
        cnx->congestion_alg->alg_observe(cnx->path[0], &out->cc_state, &out->cc_bw);
    }
}

int dv_probe_stream(picoquic_cnx_t* cnx, uint64_t stream_id, uint64_t* sent_offset, uint64_t* maxdata_remote)
{
    const picoquic_stream_head_t* stream = picoquic_find_stream(cnx, stream_id);
    if (stream == NULL) return 0;
    *sent_offset = stream->sent_offset;
    *maxdata_remote = stream->maxdata_remote;
    return 1;
}
