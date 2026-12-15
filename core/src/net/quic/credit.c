#include "credit.h"

#include <picoquic_internal.h>

// picoquic has no public call for this; tests/quic/picoquic_internals.py fails CI when these fields or picoquic's own tests of them change.

int dv_quic_stream_has_credit(picoquic_cnx_t* cnx, uint64_t stream_id)
{
    const picoquic_stream_head_t* stream = picoquic_find_stream(cnx, stream_id);
    return stream == NULL || (stream->sent_offset < stream->maxdata_remote && cnx->data_sent < cnx->maxdata_remote);
}
