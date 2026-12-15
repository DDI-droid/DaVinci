#pragma once

#include <picoquic.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Whether the peer's flow control lets the stream send another byte, read from the transport's own state.
int dv_quic_stream_has_credit(picoquic_cnx_t* cnx, uint64_t stream_id);

#ifdef __cplusplus
}
#endif
