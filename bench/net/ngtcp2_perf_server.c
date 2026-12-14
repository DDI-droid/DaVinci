/* SPDX-License-Identifier: MIT */
/* QUICPerf server adapter for ngtcp2 v1.26.0 on the BoringSSL backend, for loopback benchmarks only. */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_boringssl.h>
#include <ngtcp2/version.h>

#if NGTCP2_VERSION_NUM != 0x011a00
#error "ngtcp2_perf_server.c is pinned to ngtcp2 v1.26.0"
#endif

#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#define PERF_DEFAULT_PORT 4433
#define PERF_MAX_CONNECTIONS 32
#define PERF_MAX_STREAMS 256
#define PERF_EVENT_MAX_RESPONSE 4096u
#define PERF_MAX_CONNECTION_CIDS 64
#define PERF_SERVER_SCIDLEN 18
#define PERF_RESPONSE_CHUNK_SIZE (16u * 1024u)
#define PERF_MAX_WRITE_BURST 128
#define PERF_MIN_SEND_QUANTUM (10u * 1200u)
#define PERF_CONNECTION_IDLE_TIMEOUT (60 * NGTCP2_SECONDS)
#define PERF_HANDSHAKE_TIMEOUT (10 * NGTCP2_SECONDS)
#define PERF_INITIAL_STREAM_WINDOW (1u * 1024u * 1024u)
#define PERF_INITIAL_CONNECTION_WINDOW (4u * 1024u * 1024u)
#define PERF_APP_ERROR_BAD_REQUEST 0x100u
#define PERF_APP_ERROR_CANCELLED 0x101u

struct perf_server;

struct perf_stream {
  int64_t stream_id;
  uint64_t request_offset;
  uint8_t header[8];
  size_t header_length;
  uint64_t response_length;
  uint64_t bytes_sent;
  uint64_t shutdown_error_code;
  bool used;
  bool header_ready;
  bool request_fin;
  bool response_ready;
  bool response_is_infinite;
  bool local_fin_sent;
  bool send_stopped;
  bool bad_request;
  bool request_cancelled;
  bool write_shutdown_pending;
};

struct perf_connection {
  struct perf_server *server;
  ngtcp2_conn *conn;
  SSL *ssl;
  ngtcp2_crypto_conn_ref conn_ref;
  ngtcp2_cid original_dcid;
  ngtcp2_cid source_cids[PERF_MAX_CONNECTION_CIDS];
  size_t source_cid_count;
  struct perf_stream streams[PERF_MAX_STREAMS];
  size_t next_stream;
  bool active;
  bool write_pending;
};

struct perf_server {
  int fd;
  bool events_first;
  bool bbr;
  SSL_CTX *ssl_ctx;
  struct sockaddr_storage local_addr;
  socklen_t local_addrlen;
  struct perf_connection connections[PERF_MAX_CONNECTIONS];
};

struct server_options {
  const char *bind_address;
  const char *certificate;
  const char *private_key;
  int port;
  bool events_first;
  bool bbr;
};

static volatile sig_atomic_t g_running = 1;
static uint8_t g_response_chunk[PERF_RESPONSE_CHUNK_SIZE];

static void stop_server(int signo) {
  (void)signo;
  g_running = 0;
}

static ngtcp2_tstamp timestamp(void) {
  struct timespec ts;

  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    fprintf(stderr, "clock_gettime: %s\n", strerror(errno));
    exit(EXIT_FAILURE);
  }

  return (ngtcp2_tstamp)ts.tv_sec * NGTCP2_SECONDS +
         (ngtcp2_tstamp)ts.tv_nsec;
}

static ngtcp2_conn *get_conn(ngtcp2_crypto_conn_ref *conn_ref) {
  struct perf_connection *connection = conn_ref->user_data;
  return connection->conn;
}

static int select_perf_alpn(SSL *ssl, const unsigned char **out,
                            unsigned char *outlen, const unsigned char *in,
                            unsigned int inlen, void *arg) {
  const unsigned char *cursor = in;
  size_t remaining = inlen;

  (void)ssl;
  (void)arg;

  while (remaining != 0) {
    size_t protocol_length = *cursor++;
    --remaining;
    if (protocol_length == 0 || protocol_length > remaining) {
      return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    if (protocol_length == 4 && memcmp(cursor, "perf", 4) == 0) {
      *out = cursor;
      *outlen = 4;
      return SSL_TLSEXT_ERR_OK;
    }
    cursor += protocol_length;
    remaining -= protocol_length;
  }

  return SSL_TLSEXT_ERR_ALERT_FATAL;
}

static int handshake_completed(ngtcp2_conn *conn, void *user_data) {
  struct perf_connection *connection = user_data;
  const unsigned char *alpn = NULL;
  unsigned int alpn_length = 0;

  (void)conn;
  SSL_get0_alpn_selected(connection->ssl, &alpn, &alpn_length);
  if (alpn_length != 4 || alpn == NULL || memcmp(alpn, "perf", 4) != 0) {
    fprintf(stderr, "rejecting QUIC connection without ALPN perf\n");
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }

  return 0;
}

static void rand_cb(uint8_t *dest, size_t destlen,
                    const ngtcp2_rand_ctx *rand_ctx) {
  (void)rand_ctx;
  if (destlen > INT_MAX || RAND_bytes(dest, (int)destlen) != 1) {
    fprintf(stderr, "BoringSSL RAND_bytes failed in ngtcp2 callback\n");
    abort();
  }
}

static int add_source_cid(struct perf_connection *connection,
                          const ngtcp2_cid *cid) {
  size_t i;

  for (i = 0; i < connection->source_cid_count; ++i) {
    if (ngtcp2_cid_eq(&connection->source_cids[i], cid)) {
      return 0;
    }
  }
  if (connection->source_cid_count >= PERF_MAX_CONNECTION_CIDS) {
    return -1;
  }

  connection->source_cids[connection->source_cid_count++] = *cid;
  return 0;
}

static int get_new_connection_id(ngtcp2_conn *conn, ngtcp2_cid *cid,
                                 ngtcp2_stateless_reset_token *token,
                                 size_t cidlen, void *user_data) {
  struct perf_connection *connection = user_data;

  (void)conn;
  if (cidlen > sizeof(cid->data) || cidlen > INT_MAX ||
      connection->source_cid_count >= PERF_MAX_CONNECTION_CIDS ||
      RAND_bytes(cid->data, (int)cidlen) != 1 ||
      RAND_bytes(token->data, (int)sizeof(token->data)) != 1) {
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }

  cid->datalen = cidlen;
  if (add_source_cid(connection, cid) != 0) {
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }
  return 0;
}

static int remove_connection_id(ngtcp2_conn *conn, const ngtcp2_cid *cid,
                                void *user_data) {
  /* Keep retired IDs in this bounded table for packets already in flight. */
  (void)conn;
  (void)cid;
  (void)user_data;
  return 0;
}

static struct perf_stream *find_stream(struct perf_connection *connection,
                                       int64_t stream_id) {
  size_t i;
  for (i = 0; i < PERF_MAX_STREAMS; ++i) {
    if (connection->streams[i].used &&
        connection->streams[i].stream_id == stream_id) {
      return &connection->streams[i];
    }
  }
  return NULL;
}

static struct perf_stream *open_stream(struct perf_connection *connection,
                                       int64_t stream_id) {
  size_t i;
  struct perf_stream *stream = find_stream(connection, stream_id);
  if (stream != NULL) {
    return stream;
  }

  for (i = 0; i < PERF_MAX_STREAMS; ++i) {
    if (!connection->streams[i].used) {
      stream = &connection->streams[i];
      memset(stream, 0, sizeof(*stream));
      stream->stream_id = stream_id;
      stream->used = true;
      return stream;
    }
  }

  return NULL;
}

static uint64_t decode_be64(const uint8_t bytes[8]) {
  uint64_t value = 0;
  size_t i;
  for (i = 0; i < 8; ++i) {
    value = (value << 8) | bytes[i];
  }
  return value;
}

static int recv_stream_data(ngtcp2_conn *conn, uint32_t flags,
                            int64_t stream_id, uint64_t offset,
                            const uint8_t *data, size_t datalen,
                            void *user_data, void *stream_user_data) {
  struct perf_connection *connection = user_data;
  struct perf_stream *stream;
  size_t copy_length;
  int rv;

  (void)stream_user_data;
  if (!ngtcp2_is_bidi_stream(stream_id)) {
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }

  stream = open_stream(connection, stream_id);
  if (stream == NULL) {
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }

  if (!stream->request_cancelled && !stream->bad_request) {
    if (stream->request_fin || offset != stream->request_offset ||
        datalen > UINT64_MAX - stream->request_offset) {
      stream->bad_request = true;
    } else {
      if (!stream->header_ready && datalen != 0) {
        copy_length = sizeof(stream->header) - stream->header_length;
        if (copy_length > datalen) {
          copy_length = datalen;
        }
        memcpy(stream->header + stream->header_length, data, copy_length);
        stream->header_length += copy_length;
        if (stream->header_length == sizeof(stream->header)) {
          stream->response_length = decode_be64(stream->header);
          stream->response_is_infinite =
              stream->response_length == UINT64_MAX;
          stream->header_ready = true;
        }
      }
      stream->request_offset += datalen;
      if ((flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0) {
        stream->request_fin = true;
        if (!stream->header_ready) {
          stream->bad_request = true;
        } else {
          /* QUICPerf, like MsQuic and Picoquic, replies only after FIN. */
          stream->response_ready = true;
        }
      }
    }
  }

  if (datalen != 0) {
    rv = ngtcp2_conn_extend_max_stream_offset(conn, stream_id, datalen);
    if (rv != 0) {
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    ngtcp2_conn_extend_max_offset(conn, datalen);
  }

  return 0;
}

static int stream_open(ngtcp2_conn *conn, int64_t stream_id,
                       void *user_data) {
  struct perf_connection *connection = user_data;
  (void)conn;

  if (!ngtcp2_is_bidi_stream(stream_id)) {
    return 0;
  }
  return open_stream(connection, stream_id) != NULL
             ? 0
             : NGTCP2_ERR_CALLBACK_FAILURE;
}

static int stream_close(ngtcp2_conn *conn, uint32_t flags,
                        int64_t stream_id, uint64_t app_error_code,
                        void *user_data, void *stream_user_data) {
  struct perf_connection *connection = user_data;
  struct perf_stream *stream = find_stream(connection, stream_id);

  (void)flags;
  (void)app_error_code;
  (void)stream_user_data;

  if (stream != NULL) {
    memset(stream, 0, sizeof(*stream));
  }
  if (ngtcp2_is_bidi_stream(stream_id) &&
      !ngtcp2_conn_is_local_stream2(conn, stream_id)) {
    ngtcp2_conn_extend_max_streams_bidi(conn, 1);
  }
  return 0;
}

static int stream_reset(ngtcp2_conn *conn, int64_t stream_id,
                        uint64_t final_size, uint64_t app_error_code,
                        void *user_data, void *stream_user_data) {
  struct perf_connection *connection = user_data;
  struct perf_stream *stream = find_stream(connection, stream_id);

  (void)conn;
  (void)final_size;
  (void)app_error_code;
  (void)stream_user_data;

  if (stream != NULL) {
    stream->send_stopped = true;
    stream->response_ready = false;
    stream->write_shutdown_pending = true;
    stream->shutdown_error_code = PERF_APP_ERROR_CANCELLED;
  }
  return 0;
}

static int recv_stop_sending(ngtcp2_conn *conn, int64_t stream_id,
                             uint64_t app_error_code, void *user_data,
                             void *stream_user_data) {
  struct perf_connection *connection = user_data;
  struct perf_stream *stream = find_stream(connection, stream_id);

  (void)conn;
  (void)stream_user_data;

  if (stream != NULL) {
    stream->send_stopped = true;
    stream->response_ready = false;
    stream->write_shutdown_pending = true;
    stream->shutdown_error_code = app_error_code;
  }
  return 0;
}

static int initialize_connection(struct perf_server *server,
                                 struct perf_connection *connection,
                                 const ngtcp2_pkt_hd *hd,
                                 const struct sockaddr_storage *remote_addr,
                                 socklen_t remote_addrlen) {
  ngtcp2_callbacks callbacks;
  ngtcp2_settings settings;
  ngtcp2_transport_params params;
  ngtcp2_path path;
  ngtcp2_cid server_scid;
  ngtcp2_cid source_cids[PERF_MAX_CONNECTION_CIDS];
  size_t source_cid_count;
  size_t i;
  int rv;

  memset(connection, 0, sizeof(*connection));
  connection->server = server;
  connection->active = true;
  connection->original_dcid = hd->dcid;
  connection->conn_ref.get_conn = get_conn;
  connection->conn_ref.user_data = connection;

  memset(&server_scid, 0, sizeof(server_scid));
  server_scid.datalen = PERF_SERVER_SCIDLEN;
  if (server_scid.datalen > sizeof(server_scid.data) ||
      RAND_bytes(server_scid.data, (int)server_scid.datalen) != 1 ||
      add_source_cid(connection, &server_scid) != 0) {
    fprintf(stderr, "could not generate server connection ID\n");
    goto fail;
  }

  connection->ssl = SSL_new(server->ssl_ctx);
  if (connection->ssl == NULL) {
    fprintf(stderr, "SSL_new failed\n");
    ERR_print_errors_fp(stderr);
    goto fail;
  }
  SSL_set_app_data(connection->ssl, &connection->conn_ref);
  SSL_set_accept_state(connection->ssl);

  memset(&callbacks, 0, sizeof(callbacks));
  callbacks.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
  callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
  callbacks.handshake_completed = handshake_completed;
  callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
  callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
  callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
  callbacks.recv_stream_data = recv_stream_data;
  callbacks.stream_open = stream_open;
  callbacks.stream_close = stream_close;
  callbacks.rand = rand_cb;
  callbacks.remove_connection_id = remove_connection_id;
  callbacks.update_key = ngtcp2_crypto_update_key_cb;
  callbacks.stream_reset = stream_reset;
  callbacks.delete_crypto_aead_ctx =
      ngtcp2_crypto_delete_crypto_aead_ctx_cb;
  callbacks.delete_crypto_cipher_ctx =
      ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
  callbacks.recv_stop_sending = recv_stop_sending;
  callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
  callbacks.get_new_connection_id2 = get_new_connection_id;
  callbacks.get_path_challenge_data2 =
      ngtcp2_crypto_get_path_challenge_data2_cb;

  ngtcp2_settings_default(&settings);
  settings.initial_ts = timestamp();
  settings.handshake_timeout = PERF_HANDSHAKE_TIMEOUT;
  settings.cc_algo = server->bbr ? NGTCP2_CC_ALGO_BBR : NGTCP2_CC_ALGO_CUBIC;

  ngtcp2_transport_params_default(&params);
  params.initial_max_stream_data_bidi_local = PERF_INITIAL_STREAM_WINDOW;
  params.initial_max_stream_data_bidi_remote = PERF_INITIAL_STREAM_WINDOW;
  params.initial_max_stream_data_uni = 0;
  params.initial_max_data = PERF_INITIAL_CONNECTION_WINDOW;
  params.initial_max_streams_bidi = PERF_MAX_STREAMS;
  params.initial_max_streams_uni = 0;
  params.max_idle_timeout = PERF_CONNECTION_IDLE_TIMEOUT;
  params.disable_active_migration = 1;
  params.original_dcid = hd->dcid;
  params.original_dcid_present = 1;

  memset(&path, 0, sizeof(path));
  path.local.addr = (ngtcp2_sockaddr *)&server->local_addr;
  path.local.addrlen = (ngtcp2_socklen)server->local_addrlen;
  path.remote.addr = (ngtcp2_sockaddr *)remote_addr;
  path.remote.addrlen = (ngtcp2_socklen)remote_addrlen;
  path.user_data = server;

  rv = ngtcp2_conn_server_new(&connection->conn, &hd->scid, &server_scid,
                              &path, hd->version, &callbacks, &settings,
                              &params, NULL, connection);
  if (rv != 0) {
    fprintf(stderr, "ngtcp2_conn_server_new: %s\n", ngtcp2_strerror(rv));
    goto fail;
  }
  ngtcp2_conn_set_tls_native_handle(connection->conn, connection->ssl);

  source_cid_count = ngtcp2_conn_get_scid2(connection->conn, NULL);
  if (source_cid_count > PERF_MAX_CONNECTION_CIDS) {
    fprintf(stderr, "ngtcp2 created too many server connection IDs\n");
    goto fail;
  }
  if (source_cid_count != 0) {
    ngtcp2_conn_get_scid2(connection->conn, source_cids);
    for (i = 0; i < source_cid_count; ++i) {
      if (add_source_cid(connection, &source_cids[i]) != 0) {
        fprintf(stderr, "server connection ID table is full\n");
        goto fail;
      }
    }
  }

  return 0;

fail:
  if (connection->conn != NULL) {
    ngtcp2_conn_del(connection->conn);
    connection->conn = NULL;
  }
  if (connection->ssl != NULL) {
    SSL_set_app_data(connection->ssl, NULL);
    SSL_free(connection->ssl);
    connection->ssl = NULL;
  }
  memset(connection, 0, sizeof(*connection));
  return -1;
}

static void destroy_connection(struct perf_connection *connection) {
  if (connection->conn != NULL) {
    ngtcp2_conn_del(connection->conn);
    connection->conn = NULL;
  }
  if (connection->ssl != NULL) {
    SSL_set_app_data(connection->ssl, NULL);
    SSL_free(connection->ssl);
    connection->ssl = NULL;
  }
  memset(connection, 0, sizeof(*connection));
}

static int send_datagram(struct perf_server *server, const ngtcp2_path *path,
                         const uint8_t *data, size_t datalen) {
  ssize_t sent;

  (void)server;
  if (path == NULL || path->remote.addr == NULL ||
      path->remote.addrlen == 0) {
    fprintf(stderr, "ngtcp2 produced a packet without a remote address\n");
    return -1;
  }

  do {
    sent = sendto(server->fd, data, datalen, 0,
                  (const struct sockaddr *)path->remote.addr,
                  (socklen_t)path->remote.addrlen);
  } while (sent < 0 && errno == EINTR);

  if (sent < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS) {
      /* Dropping a UDP packet is recoverable; ngtcp2 will retransmit data. */
      return 1;
    }
    fprintf(stderr, "sendto: %s\n", strerror(errno));
    return -1;
  }
  if ((size_t)sent != datalen) {
    fprintf(stderr, "sendto wrote a partial UDP datagram\n");
    return -1;
  }
  return 0;
}

static void send_connection_close(struct perf_server *server,
                                  struct perf_connection *connection,
                                  int liberr) {
  uint8_t packet[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
  ngtcp2_path_storage path_storage;
  ngtcp2_pkt_info pi;
  ngtcp2_ccerr ccerr;
  ngtcp2_ssize nwrite;
  const char *reason;
  uint8_t tls_alert;
  int send_rv;

  if (connection->conn == NULL) {
    destroy_connection(connection);
    return;
  }

  reason = ngtcp2_strerror(liberr);
  ngtcp2_ccerr_default(&ccerr);
  if (liberr == NGTCP2_ERR_CRYPTO &&
      (tls_alert = ngtcp2_conn_get_tls_alert2(connection->conn)) != 0) {
    ngtcp2_ccerr_set_tls_alert(&ccerr, tls_alert,
                               (const uint8_t *)reason, strlen(reason));
  } else {
    ngtcp2_ccerr_set_liberr(&ccerr, liberr, (const uint8_t *)reason,
                            strlen(reason));
  }

  ngtcp2_path_storage_zero(&path_storage);
  memset(&pi, 0, sizeof(pi));
  nwrite = ngtcp2_conn_write_connection_close(
      connection->conn, &path_storage.path, &pi, packet, sizeof(packet),
      &ccerr, timestamp());
  if (nwrite > 0) {
    send_rv = send_datagram(server, &path_storage.path, packet,
                            (size_t)nwrite);
    if (send_rv < 0) {
      fprintf(stderr, "could not send QUIC CONNECTION_CLOSE\n");
    }
  } else if (nwrite < 0) {
    fprintf(stderr, "ngtcp2_conn_write_connection_close: %s\n",
            ngtcp2_strerror((int)nwrite));
  }

  destroy_connection(connection);
}

static int perform_pending_stream_ops(struct perf_connection *connection) {
  size_t i;
  int rv;

  for (i = 0; i < PERF_MAX_STREAMS; ++i) {
    struct perf_stream *stream = &connection->streams[i];
    if (!stream->used) {
      continue;
    }

    if (stream->bad_request) {
      rv = ngtcp2_conn_shutdown_stream(connection->conn, 0,
                                       stream->stream_id,
                                       PERF_APP_ERROR_BAD_REQUEST);
      if (rv != 0) {
        return rv;
      }
      stream->bad_request = false;
      stream->request_cancelled = true;
      stream->send_stopped = true;
      stream->response_ready = false;
      stream->write_shutdown_pending = false;
      continue;
    }

    if (stream->write_shutdown_pending) {
      rv = ngtcp2_conn_shutdown_stream_write(
          connection->conn, 0, stream->stream_id,
          stream->shutdown_error_code);
      if (rv != 0 && rv != NGTCP2_ERR_STREAM_SHUT_WR) {
        return rv;
      }
      stream->write_shutdown_pending = false;
      stream->send_stopped = true;
      stream->response_ready = false;
    }
  }

  return 0;
}

static int stream_can_write(const struct perf_stream *stream) {
  return stream->used && stream->response_ready &&
         !stream->send_stopped && !stream->local_fin_sent;
}

static int is_event_stream(const struct perf_stream *stream) {
  return !stream->response_is_infinite &&
         stream->response_length <= PERF_EVENT_MAX_RESPONSE;
}

/* Return 1 after a packet, 0 if blocked/no output, or a negative ngtcp2 error. */
static int write_stream_packet(struct perf_server *server,
                               struct perf_connection *connection,
                               struct perf_stream *stream,
                               ngtcp2_tstamp now, size_t *bytes_out) {
  uint8_t packet[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
  ngtcp2_path_storage path_storage;
  ngtcp2_pkt_info pi;
  ngtcp2_vec vec;
  ngtcp2_ssize accepted = -1;
  ngtcp2_ssize nwrite;
  size_t datalen;
  uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_NONE;
  bool final_chunk = false;
  int send_rv;

  if (stream->response_is_infinite) {
    datalen = sizeof(g_response_chunk);
  } else {
    uint64_t remaining;
    if (stream->bytes_sent > stream->response_length) {
      return NGTCP2_ERR_INVALID_ARGUMENT;
    }
    remaining = stream->response_length - stream->bytes_sent;
    datalen = remaining < sizeof(g_response_chunk)
                  ? (size_t)remaining
                  : sizeof(g_response_chunk);
    final_chunk = remaining <= sizeof(g_response_chunk);
  }

  if (final_chunk) {
    flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
  }
  vec.base = g_response_chunk;
  vec.len = datalen;
  ngtcp2_path_storage_zero(&path_storage);
  memset(&pi, 0, sizeof(pi));
  nwrite = ngtcp2_conn_writev_stream(
      connection->conn, &path_storage.path, &pi, packet, sizeof(packet),
      &accepted, flags, stream->stream_id, datalen == 0 ? NULL : &vec,
      datalen == 0 ? 0 : 1, now);

  if (nwrite == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
    return 0;
  }
  if (nwrite == NGTCP2_ERR_STREAM_NOT_FOUND ||
      nwrite == NGTCP2_ERR_STREAM_SHUT_WR) {
    stream->send_stopped = true;
    stream->response_ready = false;
    stream->local_fin_sent = true;
    return 0;
  }
  if (nwrite < 0) {
    return (int)nwrite;
  }
  if (nwrite == 0) {
    return 0;
  }

  if (accepted >= 0) {
    if ((uint64_t)accepted > datalen) {
      return NGTCP2_ERR_INVALID_ARGUMENT;
    }
    if (!stream->response_is_infinite) {
      stream->bytes_sent += (uint64_t)accepted;
    }
    if (final_chunk && (size_t)accepted == datalen) {
      stream->local_fin_sent = true;
    }
  }

  send_rv = send_datagram(server, &path_storage.path, packet,
                          (size_t)nwrite);
  if (send_rv < 0) {
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }
  *bytes_out += (size_t)nwrite;
  return send_rv == 0 ? 1 : 2;
}

static int write_control_packet(struct perf_server *server,
                                struct perf_connection *connection,
                                ngtcp2_tstamp now, size_t *bytes_out) {
  uint8_t packet[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
  ngtcp2_path_storage path_storage;
  ngtcp2_pkt_info pi;
  ngtcp2_ssize nwrite;
  int send_rv;

  ngtcp2_path_storage_zero(&path_storage);
  memset(&pi, 0, sizeof(pi));
  nwrite = ngtcp2_conn_write_pkt(connection->conn, &path_storage.path, &pi,
                                 packet, sizeof(packet), now);
  if (nwrite < 0) {
    return (int)nwrite;
  }
  if (nwrite == 0) {
    return 0;
  }

  send_rv = send_datagram(server, &path_storage.path, packet,
                          (size_t)nwrite);
  if (send_rv < 0) {
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }
  *bytes_out += (size_t)nwrite;
  return send_rv == 0 ? 1 : 2;
}

static int write_connection(struct perf_server *server,
                            struct perf_connection *connection) {
  uint8_t attempted[PERF_MAX_STREAMS] = {0};
  size_t packet_count = 0;
  size_t burst_bytes = 0;
  size_t quantum = ngtcp2_conn_get_send_quantum2(connection->conn);
  ngtcp2_tstamp now = timestamp();

  if (quantum < PERF_MIN_SEND_QUANTUM) {
    quantum = PERF_MIN_SEND_QUANTUM;
  }
  connection->write_pending = false;
  while (packet_count < PERF_MAX_WRITE_BURST && burst_bytes < quantum) {
    struct perf_stream *stream = NULL;
    size_t stream_index = 0;
    size_t n;
    int pass;
    int rv;

    for (pass = 0; pass < (server->events_first ? 2 : 1) && stream == NULL;
         ++pass) {
      for (n = 0; n < PERF_MAX_STREAMS; ++n) {
        size_t i = (connection->next_stream + n) % PERF_MAX_STREAMS;
        if (attempted[i] || !stream_can_write(&connection->streams[i])) {
          continue;
        }
        if (server->events_first && pass == 0 &&
            !is_event_stream(&connection->streams[i])) {
          continue;
        }
        stream = &connection->streams[i];
        stream_index = i;
        break;
      }
    }

    if (stream != NULL) {
      rv = write_stream_packet(server, connection, stream, now, &burst_bytes);
      connection->next_stream = (stream_index + 1) % PERF_MAX_STREAMS;
      if (rv < 0) {
        return rv;
      }
      if (rv == 2) {
        /* The socket is back-pressured; retry after the next network event. */
        return 0;
      }
      if (rv == 1) {
        ++packet_count;
        continue;
      }
      attempted[stream_index] = 1;
      continue;
    }

    rv = write_control_packet(server, connection, now, &burst_bytes);
    if (rv < 0) {
      return rv;
    }
    if (rv == 0) {
      break;
    }
    if (rv == 2) {
      return 0;
    }
    ++packet_count;
  }

  if (packet_count != 0) {
    ngtcp2_conn_update_pkt_tx_time(connection->conn, now);
  }
  if (packet_count == PERF_MAX_WRITE_BURST || burst_bytes >= quantum) {
    connection->write_pending = true;
  }
  return 0;
}

static int connection_service(struct perf_server *server,
                              struct perf_connection *connection) {
  int rv = perform_pending_stream_ops(connection);
  if (rv != 0) {
    return rv;
  }
  return write_connection(server, connection);
}

static int cid_matches(const uint8_t *bytes, size_t len,
                       const ngtcp2_cid *cid) {
  return len != 0 && cid->datalen == len &&
         memcmp(bytes, cid->data, len) == 0;
}

static struct perf_connection *find_connection(
    struct perf_server *server, const uint8_t *packet, size_t packetlen) {
  ngtcp2_version_cid version_cid;
  size_t i;
  int rv = ngtcp2_pkt_decode_version_cid(&version_cid, packet, packetlen,
                                          PERF_SERVER_SCIDLEN);

  if (rv != 0 && rv != NGTCP2_ERR_VERSION_NEGOTIATION) {
    return NULL;
  }

  for (i = 0; i < PERF_MAX_CONNECTIONS; ++i) {
    struct perf_connection *connection = &server->connections[i];
    size_t j;

    if (!connection->active) {
      continue;
    }
    if (cid_matches(version_cid.dcid, version_cid.dcidlen,
                    &connection->original_dcid)) {
      return connection;
    }
    for (j = 0; j < connection->source_cid_count; ++j) {
      if (cid_matches(version_cid.dcid, version_cid.dcidlen,
                      &connection->source_cids[j])) {
        return connection;
      }
    }
  }
  return NULL;
}

static struct perf_connection *find_free_connection(
    struct perf_server *server) {
  size_t i;
  for (i = 0; i < PERF_MAX_CONNECTIONS; ++i) {
    if (!server->connections[i].active) {
      return &server->connections[i];
    }
  }
  return NULL;
}

static void process_connection_packet(
    struct perf_server *server, struct perf_connection *connection,
    const struct sockaddr_storage *remote_addr, socklen_t remote_addrlen,
    const uint8_t *packet, size_t packetlen) {
  ngtcp2_path path;
  ngtcp2_pkt_info pi;
  int rv;

  if (ngtcp2_conn_in_draining_period2(connection->conn)) {
    destroy_connection(connection);
    return;
  }

  memset(&path, 0, sizeof(path));
  path.local.addr = (ngtcp2_sockaddr *)&server->local_addr;
  path.local.addrlen = (ngtcp2_socklen)server->local_addrlen;
  path.remote.addr = (ngtcp2_sockaddr *)remote_addr;
  path.remote.addrlen = (ngtcp2_socklen)remote_addrlen;
  path.user_data = server;
  memset(&pi, 0, sizeof(pi));

  rv = ngtcp2_conn_read_pkt(connection->conn, &path, &pi, packet, packetlen,
                            timestamp());
  if (rv == 0) {
    return;
  }

  switch (rv) {
  case NGTCP2_ERR_DISCARD_PKT:
    return;
  case NGTCP2_ERR_DRAINING:
  case NGTCP2_ERR_DROP_CONN:
  case NGTCP2_ERR_IDLE_CLOSE:
    destroy_connection(connection);
    return;
  case NGTCP2_ERR_CLOSING:
    destroy_connection(connection);
    return;
  default:
    fprintf(stderr, "ngtcp2_conn_read_pkt: %s\n", ngtcp2_strerror(rv));
    send_connection_close(server, connection, rv);
    return;
  }
}

static void process_datagram(struct perf_server *server,
                             const struct sockaddr_storage *remote_addr,
                             socklen_t remote_addrlen, const uint8_t *packet,
                             size_t packetlen) {
  struct perf_connection *connection =
      find_connection(server, packet, packetlen);
  ngtcp2_pkt_hd hd;
  int rv;

  if (connection != NULL) {
    process_connection_packet(server, connection, remote_addr, remote_addrlen,
                              packet, packetlen);
    return;
  }

  rv = ngtcp2_accept(&hd, packet, packetlen);
  if (rv != 0 || hd.type != NGTCP2_PKT_INITIAL ||
      !ngtcp2_is_supported_version(hd.version) ||
      (hd.version != NGTCP2_PROTO_VER_V1 &&
       hd.version != NGTCP2_PROTO_VER_V2)) {
    return;
  }

  connection = find_free_connection(server);
  if (connection == NULL) {
    fprintf(stderr, "connection limit (%d) reached; dropping Initial\n",
            PERF_MAX_CONNECTIONS);
    return;
  }
  if (initialize_connection(server, connection, &hd, remote_addr,
                            remote_addrlen) != 0) {
    return;
  }
  process_connection_packet(server, connection, remote_addr, remote_addrlen,
                            packet, packetlen);
}

static int poll_timeout(struct perf_server *server) {
  ngtcp2_tstamp now = timestamp();
  uint64_t nearest_ms = UINT64_MAX;
  size_t i;

  for (i = 0; i < PERF_MAX_CONNECTIONS; ++i) {
    struct perf_connection *connection = &server->connections[i];
    ngtcp2_tstamp expiry;
    uint64_t delta;
    uint64_t timeout_ms;

    if (!connection->active) {
      continue;
    }
    if (connection->write_pending) {
      return 0;
    }
    expiry = ngtcp2_conn_get_expiry2(connection->conn);
    if (expiry == UINT64_MAX) {
      continue;
    }
    if (expiry <= now) {
      return 0;
    }
    delta = expiry - now;
    timeout_ms = delta / NGTCP2_MILLISECONDS;
    if (delta % NGTCP2_MILLISECONDS != 0) {
      ++timeout_ms;
    }
    if (timeout_ms < nearest_ms) {
      nearest_ms = timeout_ms;
    }
  }

  if (nearest_ms == UINT64_MAX) {
    return -1;
  }
  return nearest_ms > INT_MAX ? INT_MAX : (int)nearest_ms;
}

static int service_connections(struct perf_server *server) {
  size_t i;

  for (i = 0; i < PERF_MAX_CONNECTIONS; ++i) {
    struct perf_connection *connection = &server->connections[i];
    ngtcp2_tstamp now;
    ngtcp2_tstamp expiry;
    int rv;

    if (!connection->active) {
      continue;
    }

    now = timestamp();
    expiry = ngtcp2_conn_get_expiry2(connection->conn);
    if (expiry != UINT64_MAX && expiry <= now) {
      rv = ngtcp2_conn_handle_expiry(connection->conn, now);
      if (rv == NGTCP2_ERR_IDLE_CLOSE || rv == NGTCP2_ERR_DRAINING ||
          rv == NGTCP2_ERR_DROP_CONN) {
        destroy_connection(connection);
        continue;
      }
      if (rv == NGTCP2_ERR_CLOSING) {
        destroy_connection(connection);
        continue;
      }
      if (rv != 0) {
        fprintf(stderr, "ngtcp2_conn_handle_expiry: %s\n",
                ngtcp2_strerror(rv));
        send_connection_close(server, connection, rv);
        continue;
      }
      if (ngtcp2_conn_in_closing_period2(connection->conn) ||
          ngtcp2_conn_in_draining_period2(connection->conn)) {
        destroy_connection(connection);
        continue;
      }
    }

    rv = connection_service(server, connection);
    if (rv != 0) {
      fprintf(stderr, "ngtcp2 connection write: %s\n", ngtcp2_strerror(rv));
      send_connection_close(server, connection, rv);
    }
  }

  return 0;
}

static int create_socket(struct perf_server *server,
                         const struct server_options *options) {
  struct sockaddr_in addr;
  int flags;
  int reuse = 1;

  server->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (server->fd < 0) {
    fprintf(stderr, "socket: %s\n", strerror(errno));
    return -1;
  }
  if (setsockopt(server->fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                 sizeof(reuse)) != 0) {
    fprintf(stderr, "setsockopt(SO_REUSEADDR): %s\n", strerror(errno));
    close(server->fd);
    server->fd = -1;
    return -1;
  }

  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons((uint16_t)options->port);
  if (inet_pton(AF_INET, options->bind_address, &addr.sin_addr) != 1) {
    fprintf(stderr, "invalid IPv4 bind address: %s\n", options->bind_address);
    close(server->fd);
    server->fd = -1;
    return -1;
  }
  if (bind(server->fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0) {
    fprintf(stderr, "bind: %s\n", strerror(errno));
    close(server->fd);
    server->fd = -1;
    return -1;
  }

  flags = fcntl(server->fd, F_GETFL, 0);
  if (flags < 0 || fcntl(server->fd, F_SETFL, flags | O_NONBLOCK) != 0) {
    fprintf(stderr, "fcntl(O_NONBLOCK): %s\n", strerror(errno));
    close(server->fd);
    server->fd = -1;
    return -1;
  }

  server->local_addrlen = sizeof(server->local_addr);
  if (getsockname(server->fd, (struct sockaddr *)&server->local_addr,
                  &server->local_addrlen) != 0) {
    fprintf(stderr, "getsockname: %s\n", strerror(errno));
    close(server->fd);
    server->fd = -1;
    return -1;
  }

  return 0;
}

static SSL_CTX *create_tls_context(const struct server_options *options) {
  SSL_CTX *ssl_ctx = SSL_CTX_new(TLS_server_method());
  if (ssl_ctx == NULL) {
    fprintf(stderr, "SSL_CTX_new failed\n");
    ERR_print_errors_fp(stderr);
    return NULL;
  }

  if (ngtcp2_crypto_boringssl_configure_server_context(ssl_ctx) != 0) {
    fprintf(stderr, "ngtcp2_crypto_boringssl_configure_server_context failed\n");
    goto fail;
  }
  SSL_CTX_set_alpn_select_cb(ssl_ctx, select_perf_alpn, NULL);
  SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_COMPRESSION);

  if (SSL_CTX_use_certificate_chain_file(ssl_ctx, options->certificate) != 1) {
    fprintf(stderr, "could not load certificate %s\n", options->certificate);
    ERR_print_errors_fp(stderr);
    goto fail;
  }
  if (SSL_CTX_use_PrivateKey_file(ssl_ctx, options->private_key,
                                  SSL_FILETYPE_PEM) != 1) {
    fprintf(stderr, "could not load private key %s\n", options->private_key);
    ERR_print_errors_fp(stderr);
    goto fail;
  }
  if (SSL_CTX_check_private_key(ssl_ctx) != 1) {
    fprintf(stderr, "certificate and private key do not match\n");
    ERR_print_errors_fp(stderr);
    goto fail;
  }

  return ssl_ctx;

fail:
  SSL_CTX_free(ssl_ctx);
  return NULL;
}

static void usage(FILE *out, const char *program) {
  fprintf(out,
          "Usage: %s --certificate FILE --private-key FILE [options]\n"
          "  -b, --bind IPv4       Bind address (default 127.0.0.1)\n"
          "  -p, --port PORT       UDP port (default 4433)\n"
          "  -c, --certificate F   PEM certificate chain\n"
          "  -k, --private-key F   PEM private key\n"
          "  -q, --policy P        fair (default) or events-first\n"
          "  -C, --cc A            cubic (default) or bbr\n",
          program);
}

static int parse_port(const char *text, int *port) {
  char *end = NULL;
  long value;

  errno = 0;
  value = strtol(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0' || value < 1 ||
      value > 65535) {
    return -1;
  }
  *port = (int)value;
  return 0;
}

static int parse_options(int argc, char **argv,
                         struct server_options *options) {
  static const struct option long_options[] = {
      {"bind", required_argument, NULL, 'b'},
      {"port", required_argument, NULL, 'p'},
      {"certificate", required_argument, NULL, 'c'},
      {"private-key", required_argument, NULL, 'k'},
      {"policy", required_argument, NULL, 'q'},
      {"cc", required_argument, NULL, 'C'},
      {"help", no_argument, NULL, 'h'},
      {NULL, 0, NULL, 0},
  };
  int opt;

  options->bind_address = "127.0.0.1";
  options->certificate = NULL;
  options->private_key = NULL;
  options->port = PERF_DEFAULT_PORT;
  options->events_first = false;
  options->bbr = false;

  while ((opt = getopt_long(argc, argv, "b:p:c:k:q:C:h", long_options, NULL)) !=
         -1) {
    switch (opt) {
    case 'b':
      options->bind_address = optarg;
      break;
    case 'p':
      if (parse_port(optarg, &options->port) != 0) {
        fprintf(stderr, "invalid UDP port: %s\n", optarg);
        return -1;
      }
      break;
    case 'c':
      options->certificate = optarg;
      break;
    case 'k':
      options->private_key = optarg;
      break;
    case 'q':
      if (strcmp(optarg, "events-first") == 0) {
        options->events_first = true;
      } else if (strcmp(optarg, "fair") != 0) {
        fprintf(stderr, "invalid policy: %s\n", optarg);
        return -1;
      }
      break;
    case 'C':
      if (strcmp(optarg, "bbr") == 0) {
        options->bbr = true;
      } else if (strcmp(optarg, "cubic") != 0) {
        fprintf(stderr, "invalid cc: %s\n", optarg);
        return -1;
      }
      break;
    case 'h':
      usage(stdout, argv[0]);
      return 1;
    default:
      usage(stderr, argv[0]);
      return -1;
    }
  }

  if (optind != argc || options->certificate == NULL ||
      options->private_key == NULL) {
    usage(stderr, argv[0]);
    return -1;
  }
  return 0;
}

static int run_server(struct perf_server *server) {
  uint8_t packet[65536];
  struct pollfd pfd;

  pfd.fd = server->fd;
  pfd.events = POLLIN;
  pfd.revents = 0;

  while (g_running) {
    int rv = poll(&pfd, 1, poll_timeout(server));
    if (rv < 0) {
      if (errno == EINTR) {
        continue;
      }
      fprintf(stderr, "poll: %s\n", strerror(errno));
      return -1;
    }

    if ((pfd.revents & POLLIN) != 0) {
      for (;;) {
        struct sockaddr_storage remote_addr;
        socklen_t remote_addrlen = sizeof(remote_addr);
        ssize_t packetlen;

        packetlen = recvfrom(server->fd, packet, sizeof(packet), MSG_DONTWAIT,
                             (struct sockaddr *)&remote_addr, &remote_addrlen);
        if (packetlen < 0) {
          if (errno == EINTR) {
            continue;
          }
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
          }
          fprintf(stderr, "recvfrom: %s\n", strerror(errno));
          return -1;
        }
        if (packetlen == 0 || remote_addr.ss_family != AF_INET) {
          continue;
        }
        process_datagram(server, &remote_addr, remote_addrlen, packet,
                         (size_t)packetlen);
      }
    }

    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      int socket_error = 0;
      socklen_t error_length = sizeof(socket_error);
      if (getsockopt(server->fd, SOL_SOCKET, SO_ERROR, &socket_error,
                     &error_length) == 0 && socket_error != 0) {
        fprintf(stderr, "UDP socket: %s\n", strerror(socket_error));
      } else if ((pfd.revents & POLLNVAL) != 0) {
        fprintf(stderr, "poll reported an invalid UDP socket\n");
        return -1;
      }
    }

    if (service_connections(server) != 0) {
      return -1;
    }
  }

  return 0;
}

int main(int argc, char **argv) {
  struct server_options options;
  struct perf_server server;
  struct sigaction action;
  int rv;
  size_t i;

  rv = parse_options(argc, argv, &options);
  if (rv > 0) {
    return 0;
  }
  if (rv < 0) {
    return 2;
  }

  memset(&server, 0, sizeof(server));
  server.fd = -1;
  server.events_first = options.events_first;
  server.bbr = options.bbr;
  server.ssl_ctx = create_tls_context(&options);
  if (server.ssl_ctx == NULL) {
    return 2;
  }
  if (create_socket(&server, &options) != 0) {
    SSL_CTX_free(server.ssl_ctx);
    return 2;
  }

  memset(&action, 0, sizeof(action));
  action.sa_handler = stop_server;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, NULL) != 0 ||
      sigaction(SIGTERM, &action, NULL) != 0) {
    fprintf(stderr, "sigaction: %s\n", strerror(errno));
    close(server.fd);
    SSL_CTX_free(server.ssl_ctx);
    return 2;
  }

  fprintf(stderr, "ngtcp2 QUICPerf server listening on %s:%d (ALPN perf)\n",
          options.bind_address, options.port);
  rv = run_server(&server);

  for (i = 0; i < PERF_MAX_CONNECTIONS; ++i) {
    if (server.connections[i].active) {
      destroy_connection(&server.connections[i]);
    }
  }
  close(server.fd);
  SSL_CTX_free(server.ssl_ctx);

  return rv == 0 ? 0 : 2;
}
