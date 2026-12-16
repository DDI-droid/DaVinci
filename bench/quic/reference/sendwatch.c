/* Settings audit only: each connection's sends and arrivals, seen where a loop calls picoquic, the same way for our stack and for plain picoquic.
 * Linked in with --wrap; it counts only when DV_SENDWATCH names a file prefix, and writes <prefix>.<pid> as JSON lines. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <netinet/in.h>
#include <picoquic.h>

#define SW_SLOTS 512
#define SW_SIZES 65
#define SW_GAPS 26

typedef struct {
    picoquic_cnx_t* cnx;
    unsigned port;
    uint64_t sends, packets, last_send, arrivals, last_arrival;
    uint64_t sizes[SW_SIZES];
    uint64_t send_gaps[SW_GAPS];
    uint64_t arrival_gaps[SW_GAPS];
} sw_entry_t;

static sw_entry_t sw_table[SW_SLOTS];
static int sw_state = -1;
static char sw_path[1024];

void dv_sendwatch_dump(void);

static int sw_on(void)
{
    if (sw_state < 0) {
        const char* prefix = getenv("DV_SENDWATCH");
        sw_state = prefix != NULL && prefix[0] != 0;
        if (sw_state) {
            snprintf(sw_path, sizeof(sw_path), "%s.%d", prefix, (int)getpid());
            atexit(dv_sendwatch_dump);
        }
    }
    return sw_state;
}

/* Bucket 0 is no gap; bucket b holds gaps of 2^(b-1) to 2^b - 1 microseconds. */
static int sw_bucket(uint64_t gap)
{
    int b = 0;
    while (gap > 0 && b < SW_GAPS - 1) {
        gap >>= 1;
        b++;
    }
    return b;
}

static sw_entry_t* sw_find(picoquic_cnx_t* cnx)
{
    size_t h = (size_t)(((uintptr_t)cnx >> 4) * 2654435761u);
    size_t i;
    for (i = 0; i < SW_SLOTS; i++) {
        sw_entry_t* e = &sw_table[(h + i) & (SW_SLOTS - 1)];
        if (e->cnx == cnx) return e;
        if (e->cnx == NULL) {
            e->cnx = cnx;
            return e;
        }
    }
    return NULL;
}

static void sw_list(FILE* f, const char* name, const uint64_t* values, int count)
{
    int k;
    fprintf(f, ",\"%s\":[", name);
    for (k = 0; k < count; k++) fprintf(f, "%s%llu", k ? "," : "", (unsigned long long)values[k]);
    fprintf(f, "]");
}

void dv_sendwatch_dump(void)
{
    FILE* f;
    int i;
    if (sw_state != 1) return;
    f = fopen(sw_path, "w");
    if (f == NULL) return;
    for (i = 0; i < SW_SLOTS; i++) {
        const sw_entry_t* e = &sw_table[i];
        if (e->cnx == NULL) continue;
        fprintf(f, "{\"port\":%u,\"sends\":%llu,\"packets\":%llu,\"arrivals\":%llu", e->port, (unsigned long long)e->sends, (unsigned long long)e->packets,
            (unsigned long long)e->arrivals);
        sw_list(f, "sizes", e->sizes, SW_SIZES);
        sw_list(f, "send_gaps", e->send_gaps, SW_GAPS);
        sw_list(f, "arrival_gaps", e->arrival_gaps, SW_GAPS);
        fprintf(f, "}\n");
    }
    fclose(f);
}

int __real_picoquic_prepare_next_packet_ex(picoquic_quic_t* quic, uint64_t current_time, uint8_t* send_buffer, size_t send_buffer_max, size_t* send_length,
    struct sockaddr_storage* p_addr_to, struct sockaddr_storage* p_addr_from, int* if_index, picoquic_connection_id_t* log_cid, picoquic_cnx_t** p_last_cnx,
    size_t* send_msg_size);

int __wrap_picoquic_prepare_next_packet_ex(picoquic_quic_t* quic, uint64_t current_time, uint8_t* send_buffer, size_t send_buffer_max, size_t* send_length,
    struct sockaddr_storage* p_addr_to, struct sockaddr_storage* p_addr_from, int* if_index, picoquic_connection_id_t* log_cid, picoquic_cnx_t** p_last_cnx,
    size_t* send_msg_size)
{
    int ret = __real_picoquic_prepare_next_packet_ex(quic, current_time, send_buffer, send_buffer_max, send_length, p_addr_to, p_addr_from, if_index, log_cid,
        p_last_cnx, send_msg_size);
    if (ret == 0 && *send_length > 0 && p_last_cnx != NULL && *p_last_cnx != NULL && sw_on()) {
        sw_entry_t* e = sw_find(*p_last_cnx);
        if (e != NULL) {
            size_t segment = (send_msg_size != NULL && *send_msg_size > 0) ? *send_msg_size : *send_length;
            size_t packets = (*send_length + segment - 1) / segment;
            e->sends++;
            e->packets += packets;
            e->sizes[packets < SW_SIZES ? packets : SW_SIZES - 1]++;
            if (e->last_send != 0 && current_time >= e->last_send) e->send_gaps[sw_bucket(current_time - e->last_send)]++;
            e->last_send = current_time;
            if (e->port == 0 && p_addr_to != NULL && p_addr_to->ss_family == AF_INET) e->port = ntohs(((struct sockaddr_in*)p_addr_to)->sin_port);
        }
    }
    return ret;
}

int __real_picoquic_incoming_packet_ex(picoquic_quic_t* quic, uint8_t* bytes, size_t packet_length, struct sockaddr* addr_from, struct sockaddr* addr_to,
    int if_index_to, unsigned char received_ecn, picoquic_cnx_t** first_cnx, uint64_t current_time);

int __wrap_picoquic_incoming_packet_ex(picoquic_quic_t* quic, uint8_t* bytes, size_t packet_length, struct sockaddr* addr_from, struct sockaddr* addr_to,
    int if_index_to, unsigned char received_ecn, picoquic_cnx_t** first_cnx, uint64_t current_time)
{
    picoquic_cnx_t* own = NULL;
    picoquic_cnx_t** found = first_cnx != NULL ? first_cnx : &own;
    int ret = __real_picoquic_incoming_packet_ex(quic, bytes, packet_length, addr_from, addr_to, if_index_to, received_ecn, found, current_time);
    if (*found != NULL && sw_on()) {
        sw_entry_t* e = sw_find(*found);
        if (e != NULL) {
            e->arrivals++;
            if (e->last_arrival != 0 && current_time >= e->last_arrival) e->arrival_gaps[sw_bucket(current_time - e->last_arrival)]++;
            e->last_arrival = current_time;
        }
    }
    return ret;
}
