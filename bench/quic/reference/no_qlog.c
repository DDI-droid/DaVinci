// picoquic's log library is not built here; the harness only calls this when RT_QLOG is set, which the bench never does.
#include <picoquic.h>
#include <picoquic_qlog.h>

int picoquic_set_qlog(picoquic_quic_t* quic, char const* qlog_dir)
{
    (void)quic;
    (void)qlog_dir;
    return -1;
}
