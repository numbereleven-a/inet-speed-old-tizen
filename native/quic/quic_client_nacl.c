#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <pthread.h>

#include "ppapi/c/pp_bool.h"
#include "ppapi/c/pp_completion_callback.h"
#include "ppapi/c/pp_errors.h"
#include "ppapi/c/pp_instance.h"
#include "ppapi/c/pp_module.h"
#include "ppapi/c/pp_resource.h"
#include "ppapi/c/pp_var.h"
#include "ppapi/c/ppb.h"
#include "ppapi/c/ppb_core.h"
#include "ppapi/c/ppb_host_resolver.h"
#include "ppapi/c/ppb_messaging.h"
#include "ppapi/c/ppb_net_address.h"
#include "ppapi/c/ppb_tcp_socket.h"
#include "ppapi/c/ppb_udp_socket.h"
#include "ppapi/c/ppb_var.h"
#include "ppapi/c/ppp.h"
#include "ppapi/c/ppp_instance.h"
#include "ppapi/c/ppp_messaging.h"

#include "picotls.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/ssl.h"
#include "mbedtls/error.h"
#include "psa/crypto.h"
#include "ptls_mbedtls.h"
#include "picoquic.h"
#include "picoquic_internal.h"
#include "picoquic_utils.h"
#include "h3zero.h"
#include "h3zero_common.h"

static const struct PPB_Core_1_0* ppb_core = NULL;
static const struct PPB_Messaging_1_0* ppb_msg = NULL;
static const struct PPB_Var_1_1* ppb_var = NULL;
static const struct PPB_TCPSocket_1_1* ppb_tcp = NULL;
static const struct PPB_UDPSocket_1_0* ppb_udp = NULL;
static const struct PPB_NetAddress_1_0* ppb_addr = NULL;
static const struct PPB_HostResolver_1_0* ppb_resolver = NULL;

static PP_Instance g_instance = 0;

/* Persistent trusted CA certificate store loaded from widget ca-roots.pem */
static mbedtls_x509_crt g_ca_store;
static int g_ca_initialized = 0;
static int g_ca_count = 0;

static void post_msg_raw(const char* s) {
  if (!ppb_msg || !ppb_var || !g_instance || !s) return;
  struct PP_Var v = ppb_var->VarFromUtf8(s, (uint32_t)strlen(s));
  ppb_msg->PostMessage(g_instance, v);
  ppb_var->Release(v);
}

static void post_log(const char* fmt, ...) {
  char buf[1536];
  int n = snprintf(buf, sizeof(buf), "LOG:");
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
  va_end(ap);
  post_msg_raw(buf);
}

static void json_escape(const char* src, char* dst, size_t dst_sz) {
  size_t j = 0;
  for (size_t i = 0; src && src[i] && j + 6 < dst_sz; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c == '"' || c == '\\') {
      dst[j++] = '\\'; dst[j++] = (char)c;
    } else if (c == '\n') {
      dst[j++] = '\\'; dst[j++] = 'n';
    } else if (c == '\r') {
      dst[j++] = '\\'; dst[j++] = 'r';
    } else if (c == '\t') {
      dst[j++] = '\\'; dst[j++] = 't';
    } else if (c >= 0x20 && c < 0x7f) {
      dst[j++] = (char)c;
    } else {
      dst[j++] = '.';
    }
  }
  dst[j] = '\0';
}

static int parse_ipv4(const char* s, uint8_t out[4]) {
  unsigned a, b, c, d;
  char trail;
  if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &trail) != 4) return 0;
  if (a > 255 || b > 255 || c > 255 || d > 255) return 0;
  out[0] = (uint8_t)a; out[1] = (uint8_t)b; out[2] = (uint8_t)c; out[3] = (uint8_t)d;
  return 1;
}

static PP_Resource make_pp_ipv4(const uint8_t ip[4], uint16_t port_host) {
  struct PP_NetAddress_IPv4 v4;
  v4.port = htons(port_host);
  memcpy(v4.addr, ip, 4);
  return ppb_addr->CreateFromIPv4Address(g_instance, &v4);
}

static void free_verifier_keep_ca(ptls_verify_certificate_t* v) {
  if (!v) return;
  ptls_mbedtls_verify_certificate_t* mv = (ptls_mbedtls_verify_certificate_t*)v;
  mv->trust_ca = NULL; /* do NOT free shared g_ca_store */
  mv->trust_crl = NULL;
  free(mv);
}

/* Streaming RFC 9114 HTTP/3 response parser + QPACK static/literal :status extractor */
#define H3_HDR_BUF_MAX 16384

typedef struct {
  int state; /* 0=type varint, 1=len varint, 2=payload */
  uint8_t vbuf[8];
  size_t vpos;
  size_t vneed;
  uint64_t frame_type;
  uint64_t frame_rem;
  uint8_t* hdr_buf;
  size_t hdr_len;
  size_t hdr_cap;
  int status;
} H3RespParser;

static void h3p_reset_for_next_stream(H3RespParser* hp) {
  hp->state = 0;
  hp->vpos = 0;
  hp->vneed = 0;
  hp->frame_type = 0;
  hp->frame_rem = 0;
  hp->hdr_len = 0;
  hp->status = 0;
}

static uint64_t decode_quic_varint_exact(const uint8_t* b, size_t n) {
  uint64_t v = b[0] & 0x3F;
  for (size_t i = 1; i < n; i++) v = (v << 8) | b[i];
  return v;
}

static int qpack_static_status_from_idx(uint64_t idx) {
  switch (idx) {
    case 24: return 103;
    case 25: return 200;
    case 26: return 304;
    case 27: return 404;
    case 28: return 503;
    case 63: return 100;
    case 64: return 204;
    case 65: return 206;
    case 66: return 302;
    case 67: return 400;
    case 68: return 403;
    case 69: return 421;
    case 70: return 425;
    case 71: return 500;
    default: return 0;
  }
}

static int qpack_is_status_idx(uint64_t idx) {
  return (idx >= 24 && idx <= 28) || (idx >= 63 && idx <= 71);
}

static const uint8_t* qpack_read_prefixed_int(const uint8_t* p, const uint8_t* end, uint8_t mask, uint64_t* out) {
  if (!p || p >= end) return NULL;
  uint64_t v = (*p++) & mask;
  if (v == mask) {
    unsigned shift = 0;
    while (p < end) {
      uint8_t b = *p++;
      v += ((uint64_t)(b & 0x7F)) << shift;
      if ((b & 0x80) == 0) break;
      shift += 7;
      if (shift > 56) return NULL;
    }
  }
  *out = v;
  return p;
}

static int parse_qpack_status(const uint8_t* buf, size_t len) {
  const uint8_t* p = buf;
  const uint8_t* end = buf + len;
  uint64_t ric = 0, db = 0;
  p = qpack_read_prefixed_int(p, end, 0xFF, &ric);
  if (!p) return 0;
  p = qpack_read_prefixed_int(p, end, 0x7F, &db);
  if (!p) return 0;

  while (p < end) {
    uint8_t b = *p;
    if ((b & 0x80) != 0) {
      int is_static = (b & 0x40) != 0;
      uint64_t idx = 0;
      p = qpack_read_prefixed_int(p, end, 0x3F, &idx);
      if (!p) break;
      if (is_static) {
        int st = qpack_static_status_from_idx(idx);
        if (st > 0) return st;
      }
    } else if ((b & 0xC0) == 0x40) {
      int is_static = (b & 0x10) != 0;
      uint64_t idx = 0;
      p = qpack_read_prefixed_int(p, end, 0x0F, &idx);
      if (!p || p >= end) break;
      int vhuff = (*p & 0x80) != 0;
      uint64_t vlen = 0;
      p = qpack_read_prefixed_int(p, end, 0x7F, &vlen);
      if (!p || vlen > (uint64_t)(end - p)) break;
      if (is_static && qpack_is_status_idx(idx)) {
        uint8_t dec[32];
        size_t dlen = 0;
        if (vhuff) {
          if (hzero_qpack_huffman_decode((uint8_t*)p, (uint8_t*)(p + vlen), dec, sizeof(dec) - 1, &dlen) == 0) {
            dec[dlen] = '\0';
            int st = atoi((const char*)dec);
            if (st >= 100 && st <= 599) return st;
          }
        } else {
          dlen = (vlen < sizeof(dec) - 1) ? (size_t)vlen : sizeof(dec) - 1;
          memcpy(dec, p, dlen);
          dec[dlen] = '\0';
          int st = atoi((const char*)dec);
          if (st >= 100 && st <= 599) return st;
        }
      }
      p += vlen;
    } else if ((b & 0xE0) == 0x20) {
      int nhuff = (b & 0x08) != 0;
      uint64_t nlen = 0;
      p = qpack_read_prefixed_int(p, end, 0x07, &nlen);
      if (!p || nlen > (uint64_t)(end - p)) break;
      const uint8_t* nptr = p;
      p += nlen;
      if (p >= end) break;
      int vhuff = (*p & 0x80) != 0;
      uint64_t vlen = 0;
      p = qpack_read_prefixed_int(p, end, 0x7F, &vlen);
      if (!p || vlen > (uint64_t)(end - p)) break;
      int is_status_name = 0;
      if (!nhuff && nlen == 7 && memcmp(nptr, ":status", 7) == 0) {
        is_status_name = 1;
      } else if (nhuff && nlen <= 16) {
        uint8_t ndec[32];
        size_t ndlen = 0;
        if (hzero_qpack_huffman_decode((uint8_t*)nptr, (uint8_t*)(nptr + nlen), ndec, sizeof(ndec) - 1, &ndlen) == 0 &&
            ndlen == 7 && memcmp(ndec, ":status", 7) == 0) {
          is_status_name = 1;
        }
      }
      if (is_status_name) {
        uint8_t dec[32];
        size_t dlen = 0;
        if (vhuff) {
          if (hzero_qpack_huffman_decode((uint8_t*)p, (uint8_t*)(p + vlen), dec, sizeof(dec) - 1, &dlen) == 0) {
            dec[dlen] = '\0';
            int st = atoi((const char*)dec);
            if (st >= 100 && st <= 599) return st;
          }
        } else {
          dlen = (vlen < sizeof(dec) - 1) ? (size_t)vlen : sizeof(dec) - 1;
          memcpy(dec, p, dlen);
          dec[dlen] = '\0';
          int st = atoi((const char*)dec);
          if (st >= 100 && st <= 599) return st;
        }
      }
      p += vlen;
    } else if ((b & 0xF0) == 0x10) {
      uint64_t idx = 0;
      p = qpack_read_prefixed_int(p, end, 0x0F, &idx);
      if (!p) break;
    } else {
      uint64_t idx = 0;
      p = qpack_read_prefixed_int(p, end, 0x07, &idx);
      if (!p || p >= end) break;
      uint64_t vlen = 0;
      p = qpack_read_prefixed_int(p, end, 0x7F, &vlen);
      if (!p || vlen > (uint64_t)(end - p)) break;
      p += vlen;
    }
  }
  return 0;
}

typedef struct QuicSession QuicSession;

/* Request mode for QuicSession */
#define QUIC_MODE_SINGLE 0
#define QUIC_MODE_STREAM 1 /* multi-chunk with ?range=start-end */
#define QUIC_MODE_SPEED  2 /* multi-chunk repeated GET of path with optional duration cap */

struct QuicSession {
  int refcount;
  int active;
  int finished;
  int closing_scheduled;
  uint32_t session_id;
  char test_id[64];
  char host[256];
  char ip_override[64];
  char sni[256];
  char path[4096];
  uint16_t port;
  int verify_tls;
  int cipher_mode; /* 0=default, 1=ChaCha20-Poly1305, 2=AES-128-GCM */
  int timeout_ms;
  int duration_ms; /* >0: stop gracefully once transfer exceeds duration_ms */

  int mode;
  uint64_t chunk_size;
  int num_chunks;
  int chunks_done;
  uint64_t cur_stream_id;
  uint64_t cur_chunk_bytes;
  uint64_t cur_chunk_fnv;
  uint64_t cur_chunk_start_us;
  uint64_t chunk0_fnv;
  int h3_inited;

  uint8_t peer_ip[4];
  char peer_ip_str[64];
  struct sockaddr_in peer_sa;
  struct sockaddr_in local_sa;
  PP_Resource pp_peer_addr;

  PP_Resource resolver;
  PP_Resource udp_sock;
  int recv_pending;
  int recv_resched_pending;
  uint8_t rx_buf[2048];
  PP_Resource rx_addr;

  int tx_pending;
  uint8_t tx_buf[PICOQUIC_MAX_PACKET_SIZE];
  PP_Resource tx_to_addr;

  picoquic_quic_t* quic;
  picoquic_cnx_t* cnx;
  H3RespParser h3p;

  int req_sent;
  int handshake_done;
  int http_status;
  uint64_t body_bytes;
  uint64_t fnv_hash;
  char body_preview[360];
  size_t body_preview_len;

  char cert_subject[192];
  uint32_t cert_verify_flags;
  int cert_cb_seen;

  uint32_t quic_version;
  char alpn_negotiated[32];
  char err_msg[256];

  uint64_t t_start_us;
  uint64_t t_dns_done_us;
  uint64_t t_hs_start_us;
  uint64_t t_hs_done_us;
  uint64_t t_first_byte_us;
  uint64_t t_done_us;
  uint64_t t_last_progress_us;

  uint64_t udp_tx_pkts;
  uint64_t udp_rx_pkts;
  uint64_t udp_tx_errs;

  uint32_t wake_gen;
};

static QuicSession* g_sess = NULL;
static uint32_t g_next_session_id = 1;

static void session_ref(QuicSession* s) {
  if (s) s->refcount++;
}

static void session_close_handles(QuicSession* s) {
  if (!s) return;
  s->active = 0;
  s->wake_gen++;
  if (s->udp_sock) {
    ppb_udp->Close(s->udp_sock);
    ppb_core->ReleaseResource(s->udp_sock);
    s->udp_sock = 0;
  }
  if (s->resolver) {
    ppb_core->ReleaseResource(s->resolver);
    s->resolver = 0;
  }
}

static void session_unref(QuicSession* s) {
  if (!s) return;
  s->refcount--;
  if (s->refcount > 0) return;

  session_close_handles(s);
  if (s->pp_peer_addr) {
    ppb_core->ReleaseResource(s->pp_peer_addr);
    s->pp_peer_addr = 0;
  }
  if (s->rx_addr) {
    ppb_core->ReleaseResource(s->rx_addr);
    s->rx_addr = 0;
  }
  if (s->tx_to_addr) {
    ppb_core->ReleaseResource(s->tx_to_addr);
    s->tx_to_addr = 0;
  }
  if (s->h3p.hdr_buf) {
    free(s->h3p.hdr_buf);
    s->h3p.hdr_buf = NULL;
  }
  if (s->quic) {
    picoquic_free(s->quic);
    s->quic = NULL;
    s->cnx = NULL;
  }
  free(s);
}

static void emit_quic_progress(QuicSession* s, uint64_t now_us) {
  if (!s || s->mode != QUIC_MODE_SPEED || !s->handshake_done || s->t_hs_done_us == 0) return;
  if (s->t_last_progress_us > 0 && (now_us - s->t_last_progress_us) < 250000ULL) return;
  s->t_last_progress_us = now_us;
  double xfer_ms = (double)(now_us - s->t_hs_done_us) / 1000.0;
  double mbps = (xfer_ms > 50.0 && s->body_bytes > 0)
      ? ((double)s->body_bytes * 8.0) / (xfer_ms * 1000.0) : 0.0;
  char msg[320];
  snprintf(msg, sizeof(msg),
           "PROGRESS:{\"id\":\"%s\",\"proto\":\"quic\",\"body_bytes\":%llu,\"xfer_ms\":%.1f,\"mbps\":%.2f,\"chunks_done\":%d,\"num_chunks\":%d}",
           s->test_id, (unsigned long long)s->body_bytes, xfer_ms, mbps, s->chunks_done, s->num_chunks);
  post_msg_raw(msg);
}

static void h3_consume_body_bytes(QuicSession* s, const uint8_t* data, size_t len) {
  if (len == 0) return;
  uint64_t now = picoquic_current_time();
  if (s->t_first_byte_us == 0) s->t_first_byte_us = now;
  uint64_t h = s->fnv_hash;
  uint64_t ch = s->cur_chunk_fnv;
  for (size_t i = 0; i < len; i++) {
    uint64_t b = (uint64_t)data[i];
    h = (h ^ b) * 1099511628211ULL;
    ch = (ch ^ b) * 1099511628211ULL;
  }
  s->fnv_hash = h;
  s->cur_chunk_fnv = ch;
  if (s->body_preview_len < sizeof(s->body_preview) - 1) {
    size_t copy_n = len;
    size_t rem = sizeof(s->body_preview) - 1 - s->body_preview_len;
    if (copy_n > rem) copy_n = rem;
    memcpy(s->body_preview + s->body_preview_len, data, copy_n);
    s->body_preview_len += copy_n;
    s->body_preview[s->body_preview_len] = '\0';
  }
  s->body_bytes += len;
  s->cur_chunk_bytes += len;
  if (s->mode == QUIC_MODE_SPEED) {
    emit_quic_progress(s, now);
  }
}

static void h3_feed_stream_data(QuicSession* s, const uint8_t* data, size_t len) {
  H3RespParser* hp = &s->h3p;
  size_t off = 0;
  while (off < len) {
    if (hp->state == 0 || hp->state == 1) {
      if (hp->vpos == 0) {
        hp->vneed = (size_t)1 << (data[off] >> 6);
      }
      hp->vbuf[hp->vpos++] = data[off++];
      if (hp->vpos == hp->vneed) {
        uint64_t val = decode_quic_varint_exact(hp->vbuf, hp->vneed);
        hp->vpos = 0;
        hp->vneed = 0;
        if (hp->state == 0) {
          hp->frame_type = val;
          hp->state = 1;
        } else {
          hp->frame_rem = val;
          if (hp->frame_type == 0x01) hp->hdr_len = 0;
          hp->state = (hp->frame_rem == 0) ? 0 : 2;
        }
      }
    } else {
      size_t take = len - off;
      if ((uint64_t)take > hp->frame_rem) take = (size_t)hp->frame_rem;
      if (hp->frame_type == 0x00) {
        h3_consume_body_bytes(s, data + off, take);
      } else if (hp->frame_type == 0x01) {
        if (hp->hdr_len < H3_HDR_BUF_MAX) {
          size_t room = H3_HDR_BUF_MAX - hp->hdr_len;
          size_t cp = take < room ? take : room;
          if (hp->hdr_len + cp > hp->hdr_cap) {
            size_t new_cap = hp->hdr_cap ? hp->hdr_cap * 2 : 1024;
            while (new_cap < hp->hdr_len + cp) new_cap *= 2;
            if (new_cap > H3_HDR_BUF_MAX) new_cap = H3_HDR_BUF_MAX;
            uint8_t* nb = (uint8_t*)realloc(hp->hdr_buf, new_cap);
            if (nb) { hp->hdr_buf = nb; hp->hdr_cap = new_cap; }
          }
          if (hp->hdr_buf && hp->hdr_len + cp <= hp->hdr_cap) {
            memcpy(hp->hdr_buf + hp->hdr_len, data + off, cp);
            hp->hdr_len += cp;
          }
        }
      }
      off += take;
      hp->frame_rem -= take;
      if (hp->frame_rem == 0) {
        if (hp->frame_type == 0x01 && hp->hdr_buf && hp->hdr_len > 0 && hp->status == 0) {
          int st = parse_qpack_status(hp->hdr_buf, hp->hdr_len);
          if (st > 0) {
            hp->status = st;
            s->http_status = st;
          }
        }
        hp->state = 0;
      }
    }
  }
}

static int cert_verify_inspect_cb(void* data, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
  QuicSession* s = (QuicSession*)data;
  if (!s) return 0;
  s->cert_cb_seen = 1;
  if (depth == 0) {
    char subj[192];
    memset(subj, 0, sizeof(subj));
    mbedtls_x509_dn_gets(subj, sizeof(subj) - 1, &crt->subject);
    snprintf(s->cert_subject, sizeof(s->cert_subject), "%s", subj);
    s->cert_verify_flags |= *flags;
  } else {
    s->cert_verify_flags |= *flags;
  }
  return 0;
}

static void schedule_wake(QuicSession* s);
static void pump_send(QuicSession* s);
static void pump_recv(QuicSession* s);

static void on_deferred_close(void* user_data, int32_t result) {
  (void)result;
  QuicSession* s = (QuicSession*)user_data;
  if (!s) return;
  if (s->quic && s->udp_sock) {
    pump_send(s);
  }
  session_close_handles(s);
  if (g_sess == s) {
    g_sess = NULL;
    session_unref(s);
  }
  session_unref(s);
}

static void session_finish(QuicSession* s, int ok, const char* err) {
  if (!s || s->finished) return;
  s->finished = 1;
  s->t_done_us = picoquic_current_time();
  if (err && err[0]) {
    snprintf(s->err_msg, sizeof(s->err_msg), "%s", err);
  }

  picoquic_path_quality_t pq;
  memset(&pq, 0, sizeof(pq));
  uint64_t local_err = 0, remote_err = 0, app_err = 0;
  if (s->cnx) {
    picoquic_get_default_path_quality(s->cnx, &pq);
    local_err = picoquic_get_local_error(s->cnx);
    remote_err = picoquic_get_remote_error(s->cnx);
    app_err = picoquic_get_application_error(s->cnx);
    if (s->quic_version == 0) {
      s->quic_version = picoquic_supported_versions[s->cnx->version_index].version;
    }
    const char* alpn = picoquic_tls_get_negotiated_alpn(s->cnx);
    if (alpn && alpn[0]) {
      snprintf(s->alpn_negotiated, sizeof(s->alpn_negotiated), "%s", alpn);
    }
  }

  double dns_ms = (s->t_dns_done_us >= s->t_start_us)
      ? (double)(s->t_dns_done_us - s->t_start_us) / 1000.0 : 0.0;
  double hs_ms = (s->t_hs_done_us > 0 && s->t_hs_done_us >= s->t_hs_start_us)
      ? (double)(s->t_hs_done_us - s->t_hs_start_us) / 1000.0 : 0.0;
  double xfer_ms = (s->t_hs_done_us > 0 && s->t_done_us >= s->t_hs_done_us)
      ? (double)(s->t_done_us - s->t_hs_done_us) / 1000.0 : 0.0;
  double total_ms = (s->t_done_us >= s->t_start_us)
      ? (double)(s->t_done_us - s->t_start_us) / 1000.0 : 0.0;
  double mbps = (xfer_ms > 0.1 && s->body_bytes > 0)
      ? ((double)s->body_bytes * 8.0) / (xfer_ms * 1000.0) : 0.0;

  char esc_err[384], esc_preview[420], esc_cert[256], esc_path[200];
  char short_path[128];
  snprintf(short_path, sizeof(short_path), "%.120s", s->path);
  json_escape(s->err_msg, esc_err, sizeof(esc_err));
  json_escape(s->body_preview, esc_preview, sizeof(esc_preview));
  json_escape(s->cert_subject, esc_cert, sizeof(esc_cert));
  json_escape(short_path, esc_path, sizeof(esc_path));

  char out[2600];
  snprintf(out, sizeof(out),
    "RESULT:{"
    "\"id\":\"%s\",\"ok\":%s,\"host\":\"%s\",\"ip\":\"%s\",\"port\":%u,\"path\":\"%s\","
    "\"verify_tls\":%d,\"cert_verified\":%s,\"cert_flags\":%u,\"cert_subject\":\"%s\","
    "\"quic_version\":\"0x%08x\",\"alpn\":\"%s\",\"cipher\":\"TLSv1.3\",\"http_status\":%d,"
    "\"chunks_done\":%d,\"num_chunks\":%d,\"chunk0_fnv64\":\"0x%016llx\","
    "\"body_bytes\":%llu,\"fnv64\":\"0x%016llx\","
    "\"dns_ms\":%.2f,\"hs_ms\":%.2f,\"xfer_ms\":%.2f,\"total_ms\":%.2f,\"mbps\":%.2f,"
    "\"rtt_ms\":%.2f,\"rtt_min_ms\":%.2f,\"pkts_sent\":%llu,\"pkts_lost\":%llu,"
    "\"udp_tx\":%llu,\"udp_rx\":%llu,\"udp_tx_err\":%llu,"
    "\"local_err\":\"0x%llx\",\"remote_err\":\"0x%llx\",\"app_err\":\"0x%llx\","
    "\"err\":\"%s\",\"preview\":\"%s\""
    "}",
    s->test_id, ok ? "true" : "false", s->host, s->peer_ip_str, (unsigned)s->port, esc_path,
    s->verify_tls, (s->verify_tls && s->cert_cb_seen && s->cert_verify_flags == 0) ? "true" : "false",
    (unsigned)s->cert_verify_flags, esc_cert,
    (unsigned)s->quic_version, s->alpn_negotiated, s->http_status,
    s->chunks_done, (s->mode != QUIC_MODE_SINGLE) ? s->num_chunks : 1, (unsigned long long)s->chunk0_fnv,
    (unsigned long long)s->body_bytes, (unsigned long long)s->fnv_hash,
    dns_ms, hs_ms, xfer_ms, total_ms, mbps,
    (double)pq.rtt / 1000.0, (double)pq.rtt_min / 1000.0,
    (unsigned long long)pq.sent, (unsigned long long)pq.lost,
    (unsigned long long)s->udp_tx_pkts, (unsigned long long)s->udp_rx_pkts, (unsigned long long)s->udp_tx_errs,
    (unsigned long long)local_err, (unsigned long long)remote_err, (unsigned long long)app_err,
    esc_err, esc_preview);

  post_msg_raw(out);

  if (!s->closing_scheduled) {
    s->closing_scheduled = 1;
    session_ref(s);
    ppb_core->CallOnMainThread(0, PP_MakeCompletionCallback(on_deferred_close, s), 0);
  }
}

static int send_next_h3_request(QuicSession* s, picoquic_cnx_t* cnx) {
  if (!s->h3_inited) {
    s->h3_inited = 1;
    if (h3zero_protocol_init(cnx) != 0) {
      session_finish(s, 0, "h3zero_protocol_init failed");
      return -1;
    }
  }

  char full_path[4200];
  if (s->mode == QUIC_MODE_STREAM) {
    uint64_t r_start = (uint64_t)s->chunks_done * s->chunk_size;
    uint64_t r_end = r_start + s->chunk_size - 1;
    const char* sep = strchr(s->path, '?') ? "&" : "?";
    snprintf(full_path, sizeof(full_path), "%s%srange=%llu-%llu",
             s->path, sep, (unsigned long long)r_start, (unsigned long long)r_end);
  } else {
    snprintf(full_path, sizeof(full_path), "%s", s->path);
  }

  uint8_t req_buf[4608];
  size_t req_len = 0;
  int rc_req = h3zero_client_create_stream_request(
      req_buf, sizeof(req_buf),
      (const uint8_t*)full_path, strlen(full_path),
      0, s->sni, &req_len);
  if (rc_req != 0 || req_len == 0) {
    session_finish(s, 0, "h3zero_client_create_stream_request failed");
    return -1;
  }

  h3p_reset_for_next_stream(&s->h3p);
  s->cur_chunk_bytes = 0;
  s->cur_chunk_fnv = 14695981039346656037ULL;
  s->cur_chunk_start_us = picoquic_current_time();

  int rc_add = picoquic_add_to_stream(cnx, s->cur_stream_id, req_buf, req_len, 1);
  if (rc_add != 0) {
    session_finish(s, 0, "picoquic_add_to_stream failed");
    return -1;
  }
  return 0;
}

static int quic_stream_cb(picoquic_cnx_t* cnx, uint64_t stream_id,
                          uint8_t* bytes, size_t length,
                          picoquic_call_back_event_t fin_or_event,
                          void* callback_ctx, void* v_stream_ctx) {
  (void)v_stream_ctx;
  QuicSession* s = (QuicSession*)callback_ctx;
  if (!s || !s->active || s->finished) return 0;

  switch (fin_or_event) {
    case picoquic_callback_ready:
      if (!s->handshake_done) {
        s->handshake_done = 1;
        s->t_hs_done_us = picoquic_current_time();
        s->quic_version = picoquic_supported_versions[cnx->version_index].version;
        const char* alpn = picoquic_tls_get_negotiated_alpn(cnx);
        if (alpn) snprintf(s->alpn_negotiated, sizeof(s->alpn_negotiated), "%s", alpn);
      }
      if (!s->req_sent) {
        s->req_sent = 1;
        s->cur_stream_id = 0;
        send_next_h3_request(s, cnx);
      }
      break;

    case picoquic_callback_stream_data:
    case picoquic_callback_stream_fin:
      if (stream_id == s->cur_stream_id) {
        if (bytes && length > 0) {
          h3_feed_stream_data(s, bytes, length);
        }
        if (fin_or_event == picoquic_callback_stream_fin) {
          if (s->mode == QUIC_MODE_STREAM || s->mode == QUIC_MODE_SPEED) {
            uint64_t now = picoquic_current_time();
            if (s->chunks_done == 0) s->chunk0_fnv = s->cur_chunk_fnv;
            if (s->h3p.status != 200 && s->h3p.status != 206) {
              char eb[96];
              snprintf(eb, sizeof(eb), "chunk %d HTTP status=%d", s->chunks_done + 1, s->h3p.status);
              picoquic_close(cnx, 0);
              session_finish(s, 0, eb);
              return 0;
            }
            s->chunks_done++;
            if (s->mode == QUIC_MODE_SPEED) {
              emit_quic_progress(s, now);
            }
            if (s->duration_ms > 0 && s->t_hs_done_us > 0 &&
                (now - s->t_hs_done_us) >= (uint64_t)s->duration_ms * 1000ULL) {
              picoquic_close(cnx, 0);
              session_finish(s, 1, "");
              return 0;
            }
            if (s->chunks_done < s->num_chunks) {
              s->cur_stream_id += 4;
              send_next_h3_request(s, cnx);
              return 0;
            }
            picoquic_close(cnx, 0);
            session_finish(s, 1, "");
            return 0;
          } else {
            s->chunks_done = 1;
            s->chunk0_fnv = s->cur_chunk_fnv;
            picoquic_close(cnx, 0);
            session_finish(s, (s->http_status > 0), (s->http_status > 0) ? "" : "stream FIN without HTTP/3 status");
            return 0;
          }
        }
      }
      break;

    case picoquic_callback_close:
    case picoquic_callback_application_close:
    case picoquic_callback_stateless_reset:
      if (!s->finished) {
        uint64_t le = picoquic_get_local_error(cnx);
        uint64_t re = picoquic_get_remote_error(cnx);
        uint64_t ae = picoquic_get_application_error(cnx);
        char eb[192];
        snprintf(eb, sizeof(eb), "closed ev=%d local=0x%llx remote=0x%llx app=0x%llx cert_flags=%u",
                 (int)fin_or_event, (unsigned long long)le, (unsigned long long)re,
                 (unsigned long long)ae, (unsigned)s->cert_verify_flags);
        session_finish(s, 0, eb);
      }
      break;

    case picoquic_callback_stream_reset:
    case picoquic_callback_stop_sending:
      if (stream_id == s->cur_stream_id && !s->finished) {
        session_finish(s, 0, "HTTP/3 stream reset by server");
      }
      break;

    default:
      break;
  }
  return 0;
}

static void on_tx_done(void* user_data, int32_t result) {
  QuicSession* s = (QuicSession*)user_data;
  if (!s) return;
  if (s->tx_to_addr) {
    ppb_core->ReleaseResource(s->tx_to_addr);
    s->tx_to_addr = 0;
  }
  s->tx_pending = 0;
  if (result < 0) s->udp_tx_errs++;
  else s->udp_tx_pkts++;
  if (s->active && !s->finished) {
    pump_send(s);
    schedule_wake(s);
  }
  session_unref(s);
}

static void pump_send(QuicSession* s) {
  if (!s || !s->active || !s->quic || !s->udp_sock || s->tx_pending) return;

  for (int iter = 0; iter < 64; iter++) {
    if (s->tx_pending) break;

    size_t send_len = 0;
    struct sockaddr_storage addr_to, addr_from;
    int if_index = 0;
    picoquic_connection_id_t log_cid;
    picoquic_cnx_t* last_cnx = NULL;
    memset(&addr_to, 0, sizeof(addr_to));
    memset(&addr_from, 0, sizeof(addr_from));

    uint64_t now = picoquic_current_time();
    int rc = picoquic_prepare_next_packet(
        s->quic, now, s->tx_buf, sizeof(s->tx_buf), &send_len,
        &addr_to, &addr_from, &if_index, &log_cid, &last_cnx);
    if (rc != 0 || send_len == 0) break;

    PP_Resource dst = s->pp_peer_addr;
    if (addr_to.ss_family == AF_INET) {
      struct sockaddr_in* sin = (struct sockaddr_in*)&addr_to;
      uint8_t ip4[4];
      memcpy(ip4, &sin->sin_addr.s_addr, 4);
      dst = make_pp_ipv4(ip4, ntohs(sin->sin_port));
    } else {
      ppb_core->AddRefResource(dst);
    }

    s->tx_to_addr = dst;
    session_ref(s);
    struct PP_CompletionCallback cb = PP_MakeOptionalCompletionCallback(on_tx_done, s);
    int32_t src = ppb_udp->SendTo(s->udp_sock, (const char*)s->tx_buf, (int32_t)send_len, dst, cb);
    if (src == PP_OK_COMPLETIONPENDING) {
      s->tx_pending = 1;
      break;
    }
    ppb_core->ReleaseResource(s->tx_to_addr);
    s->tx_to_addr = 0;
    if (src < 0) s->udp_tx_errs++;
    else s->udp_tx_pkts++;
    session_unref(s);
  }
}

static void handle_rx_packet(QuicSession* s, int32_t nbytes) {
  if (!s || !s->active || s->finished || !s->quic || nbytes <= 0) return;
  s->udp_rx_pkts++;
  struct sockaddr_in from_sa;
  memset(&from_sa, 0, sizeof(from_sa));
  from_sa = s->peer_sa;
  if (s->rx_addr) {
    struct PP_NetAddress_IPv4 v4;
    if (ppb_addr->DescribeAsIPv4Address(s->rx_addr, &v4)) {
      from_sa.sin_family = AF_INET;
      from_sa.sin_port = v4.port;
      memcpy(&from_sa.sin_addr.s_addr, v4.addr, 4);
    }
    ppb_core->ReleaseResource(s->rx_addr);
    s->rx_addr = 0;
  }
  uint64_t now = picoquic_current_time();
  session_ref(s);
  picoquic_incoming_packet(
      s->quic, s->rx_buf, (size_t)nbytes,
      (struct sockaddr*)&from_sa, (struct sockaddr*)&s->local_sa,
      0, 0, now);
  session_unref(s);
}

static void on_continue_recv(void* user_data, int32_t result) {
  (void)result;
  QuicSession* s = (QuicSession*)user_data;
  if (!s) return;
  s->recv_resched_pending = 0;
  if (s->active && !s->finished) {
    pump_recv(s);
    schedule_wake(s);
  }
  session_unref(s);
}

static void on_rx_done(void* user_data, int32_t result) {
  QuicSession* s = (QuicSession*)user_data;
  if (!s) return;
  s->recv_pending = 0;
  if (!s->active || s->finished) {
    if (s->rx_addr) { ppb_core->ReleaseResource(s->rx_addr); s->rx_addr = 0; }
    session_unref(s);
    return;
  }
  if (result > 0) {
    handle_rx_packet(s, result);
    pump_send(s);
    if (!s->finished) {
      pump_recv(s);
      schedule_wake(s);
    }
  } else if (result < 0 && result != PP_ERROR_ABORTED) {
    post_log("[%s] UDP RecvFrom err=%d", s->test_id, result);
  }
  session_unref(s);
}

static void pump_recv(QuicSession* s) {
  if (!s || !s->active || s->finished || !s->udp_sock || s->recv_pending) return;

  for (int iter = 0; iter < 64; iter++) {
    if (!s->active || s->finished) break;
    s->rx_addr = 0;
    session_ref(s);
    struct PP_CompletionCallback cb = PP_MakeOptionalCompletionCallback(on_rx_done, s);
    int32_t rc = ppb_udp->RecvFrom(s->udp_sock, (char*)s->rx_buf, (int32_t)sizeof(s->rx_buf), &s->rx_addr, cb);
    if (rc == PP_OK_COMPLETIONPENDING) {
      s->recv_pending = 1;
      break;
    }
    session_unref(s);
    if (rc > 0) {
      handle_rx_packet(s, rc);
      if ((iter & 7) == 7) pump_send(s);
    } else {
      if (s->rx_addr) { ppb_core->ReleaseResource(s->rx_addr); s->rx_addr = 0; }
      break;
    }
  }
  pump_send(s);

  /* If all 64 RecvFrom calls completed synchronously, re-schedule recv immediately */
  if (s->active && !s->finished && !s->recv_pending && !s->recv_resched_pending) {
    s->recv_resched_pending = 1;
    session_ref(s);
    ppb_core->CallOnMainThread(0, PP_MakeCompletionCallback(on_continue_recv, s), 0);
  }
}

typedef struct {
  QuicSession* sess;
  uint32_t wake_gen;
} WakeCtx;

static void on_wake_timer(void* user_data, int32_t result) {
  (void)result;
  WakeCtx* w = (WakeCtx*)user_data;
  QuicSession* s = w->sess;
  uint32_t gen = w->wake_gen;
  free(w);

  if (s && s->active && !s->finished && gen == s->wake_gen) {
    uint64_t now = picoquic_current_time();
    if (s->mode == QUIC_MODE_SPEED && s->duration_ms > 0 && s->handshake_done &&
        s->t_hs_done_us > 0 && s->body_bytes > 0 &&
        (now - s->t_hs_done_us) >= (uint64_t)s->duration_ms * 1000ULL &&
        (now - s->t_hs_done_us) >= 500000ULL) {
      if (s->cnx) picoquic_close(s->cnx, 0);
      session_finish(s, 1, "");
    } else if ((now - s->t_start_us) > (uint64_t)s->timeout_ms * 1000ULL) {
      session_finish(s, 0, "test timeout");
    } else {
      pump_send(s);
      schedule_wake(s);
    }
  }
  session_unref(s);
}

static void schedule_wake(QuicSession* s) {
  if (!s || !s->active || s->finished || !s->quic) return;
  uint64_t now = picoquic_current_time();
  int64_t delay_us = picoquic_get_next_wake_delay(s->quic, now, 100000);
  if (delay_us < 0) delay_us = 0;
  if (delay_us > 100000) delay_us = 100000;
  int32_t delay_ms = (int32_t)((delay_us + 999) / 1000);
  if (delay_ms < 1) delay_ms = 1;

  s->wake_gen++;
  WakeCtx* w = (WakeCtx*)malloc(sizeof(WakeCtx));
  if (!w) return;
  w->sess = s;
  w->wake_gen = s->wake_gen;
  session_ref(s);
  ppb_core->CallOnMainThread(delay_ms, PP_MakeCompletionCallback(on_wake_timer, w), 0);
}

static void start_quic_handshake(QuicSession* s) {
  if (!s || !s->active || s->finished) return;
  s->t_hs_start_us = picoquic_current_time();

  s->quic = picoquic_create(
      4, NULL, NULL, NULL, "h3",
      quic_stream_cb, s,
      NULL, NULL, NULL,
      s->t_hs_start_us, NULL, NULL, NULL, 0);
  if (!s->quic) {
    session_finish(s, 0, "picoquic_create failed");
    return;
  }

  picoquic_set_default_congestion_algorithm_by_name(s->quic, "bbr");
  picoquic_set_default_tp_value(s->quic, 1, 20000);             /* max_idle_timeout 20s */
  picoquic_set_default_tp_value(s->quic, 4, 32 * 1024 * 1024);  /* initial_max_data 32 MiB */
  picoquic_set_default_tp_value(s->quic, 5, 16 * 1024 * 1024);  /* initial_max_stream_data_bidi_local 16 MiB */
  picoquic_set_default_tp_value(s->quic, 6, 16 * 1024 * 1024);  /* initial_max_stream_data_bidi_remote 16 MiB */
  picoquic_set_default_tp_value(s->quic, 7, 256 * 1024);        /* initial_max_stream_data_uni */

  if (s->cipher_mode == 1) {
    picoquic_set_cipher_suite(s->quic, PICOQUIC_CHACHA20_POLY1305_SHA256);
  } else if (s->cipher_mode == 2) {
    picoquic_set_cipher_suite(s->quic, PICOQUIC_AES_128_GCM_SHA256);
  }

  if (s->verify_tls) {
    if (!g_ca_initialized || g_ca_count == 0) {
      session_finish(s, 0, "TLS verification requested but CA bundle not loaded");
      return;
    }
    ptls_mbedtls_verify_certificate_t* verifier =
        ptls_mbedssl_init_verify_certificate_complete(&g_ca_store, NULL, cert_verify_inspect_cb, s);
    if (!verifier) {
      session_finish(s, 0, "ptls_mbedssl_init_verify_certificate_complete failed");
      return;
    }
    picoquic_set_verify_certificate_callback(s->quic, &verifier->super, free_verifier_keep_ca);
    s->quic->is_cert_store_not_empty = 1;
    picoquic_set_client_cert_verification_policy(s->quic, 1);
  } else {
    picoquic_set_null_verifier(s->quic);
  }

  s->cnx = picoquic_create_client_cnx(
      s->quic, (struct sockaddr*)&s->peer_sa, s->t_hs_start_us,
      0x00000001, s->sni, "h3", quic_stream_cb, s);
  if (!s->cnx) {
    session_finish(s, 0, "picoquic_create_client_cnx failed");
    return;
  }

  pump_recv(s);
  pump_send(s);
  schedule_wake(s);
}

static void on_opt_noop(void* user_data, int32_t result) {
  (void)user_data; (void)result;
}

static void on_udp_bind_done(void* user_data, int32_t result) {
  QuicSession* s = (QuicSession*)user_data;
  if (s && s->active && !s->finished) {
    if (result != PP_OK) {
      char eb[64];
      snprintf(eb, sizeof(eb), "UDPSocket Bind failed rc=%d", result);
      session_finish(s, 0, eb);
    } else {
      PP_Resource bound = ppb_udp->GetBoundAddress(s->udp_sock);
      struct PP_NetAddress_IPv4 bv4;
      memset(&bv4, 0, sizeof(bv4));
      if (bound) {
        ppb_addr->DescribeAsIPv4Address(bound, &bv4);
        ppb_core->ReleaseResource(bound);
      }
      memset(&s->local_sa, 0, sizeof(s->local_sa));
      s->local_sa.sin_family = AF_INET;
      s->local_sa.sin_port = bv4.port;
      memcpy(&s->local_sa.sin_addr.s_addr, bv4.addr, 4);

      struct PP_Var v512 = PP_MakeInt32(512 * 1024);
      ppb_udp->SetOption(s->udp_sock, PP_UDPSOCKET_OPTION_RECV_BUFFER_SIZE, v512,
                         PP_MakeCompletionCallback(on_opt_noop, NULL));
      ppb_udp->SetOption(s->udp_sock, PP_UDPSOCKET_OPTION_SEND_BUFFER_SIZE, v512,
                         PP_MakeCompletionCallback(on_opt_noop, NULL));
      start_quic_handshake(s);
    }
  }
  session_unref(s);
}

static void begin_udp_bind(QuicSession* s) {
  s->t_dns_done_us = picoquic_current_time();
  snprintf(s->peer_ip_str, sizeof(s->peer_ip_str), "%u.%u.%u.%u",
           s->peer_ip[0], s->peer_ip[1], s->peer_ip[2], s->peer_ip[3]);

  memset(&s->peer_sa, 0, sizeof(s->peer_sa));
  s->peer_sa.sin_family = AF_INET;
  s->peer_sa.sin_port = htons(s->port);
  memcpy(&s->peer_sa.sin_addr.s_addr, s->peer_ip, 4);
  s->pp_peer_addr = make_pp_ipv4(s->peer_ip, s->port);

  s->udp_sock = ppb_udp->Create(g_instance);
  if (!s->udp_sock) {
    session_finish(s, 0, "UDPSocket Create failed");
    return;
  }

  uint8_t any4[4] = {0, 0, 0, 0};
  PP_Resource bind_addr = make_pp_ipv4(any4, 0);
  session_ref(s);
  int32_t rc = ppb_udp->Bind(s->udp_sock, bind_addr, PP_MakeCompletionCallback(on_udp_bind_done, s));
  ppb_core->ReleaseResource(bind_addr);
  if (rc != PP_OK_COMPLETIONPENDING) {
    on_udp_bind_done(s, rc);
  }
}

static void on_resolve_done(void* user_data, int32_t result) {
  QuicSession* s = (QuicSession*)user_data;
  if (s && s->active && !s->finished) {
    if (result != PP_OK) {
      char eb[96];
      snprintf(eb, sizeof(eb), "HostResolver(%s) failed rc=%d", s->host, result);
      session_finish(s, 0, eb);
    } else {
      uint32_t cnt = ppb_resolver->GetNetAddressCount(s->resolver);
      int found = 0;
      for (uint32_t i = 0; i < cnt; i++) {
        PP_Resource a = ppb_resolver->GetNetAddress(s->resolver, i);
        struct PP_NetAddress_IPv4 v4;
        if (ppb_addr->GetFamily(a) == PP_NETADDRESS_FAMILY_IPV4 &&
            ppb_addr->DescribeAsIPv4Address(a, &v4)) {
          memcpy(s->peer_ip, v4.addr, 4);
          found = 1;
          ppb_core->ReleaseResource(a);
          break;
        }
        ppb_core->ReleaseResource(a);
      }
      ppb_core->ReleaseResource(s->resolver);
      s->resolver = 0;
      if (!found) {
        session_finish(s, 0, "HostResolver returned no IPv4 address");
      } else {
        begin_udp_bind(s);
      }
    }
  }
  session_unref(s);
}

static void abort_quic_session(void) {
  if (g_sess) {
    QuicSession* old = g_sess;
    g_sess = NULL;
    old->finished = 1;
    session_close_handles(old);
    session_unref(old);
  }
}

static void start_command(const char* args, int mode) {
  abort_quic_session();

  QuicSession* s = (QuicSession*)calloc(1, sizeof(QuicSession));
  if (!s) return;
  s->refcount = 1;
  g_sess = s;
  s->active = 1;
  s->mode = mode;
  s->session_id = g_next_session_id++;
  s->fnv_hash = 14695981039346656037ULL;
  s->cur_chunk_fnv = 14695981039346656037ULL;
  s->t_start_us = picoquic_current_time();
  s->timeout_ms = 20000;

  char* copy = (char*)malloc(strlen(args) + 1);
  if (!copy) {
    session_finish(s, 0, "oom");
    return;
  }
  strcpy(copy, args);

  char* fields[11] = {0};
  int nf = 0;
  char* p = copy;
  while (nf < 11) {
    fields[nf++] = p;
    char* bar = strchr(p, '|');
    if (!bar) break;
    *bar = '\0';
    p = bar + 1;
  }

  if (nf < 6) {
    free(copy);
    session_finish(s, 0, "invalid command syntax");
    return;
  }
  snprintf(s->test_id, sizeof(s->test_id), "%s", fields[0]);
  snprintf(s->host, sizeof(s->host), "%s", fields[1]);
  snprintf(s->ip_override, sizeof(s->ip_override), "%s", fields[2]);
  s->port = (uint16_t)atoi(fields[3]);
  snprintf(s->path, sizeof(s->path), "%s", fields[4][0] ? fields[4] : "/");
  s->verify_tls = atoi(fields[5]);
  if (nf >= 7 && fields[6][0]) snprintf(s->sni, sizeof(s->sni), "%s", fields[6]);
  else snprintf(s->sni, sizeof(s->sni), "%s", s->host);

  if (mode == QUIC_MODE_STREAM) {
    s->chunk_size = (nf >= 8 && strtoull(fields[7], NULL, 10) > 0) ? strtoull(fields[7], NULL, 10) : (2ULL * 1024 * 1024);
    s->num_chunks = (nf >= 9 && atoi(fields[8]) > 0) ? atoi(fields[8]) : 5;
    if (nf >= 10 && atoi(fields[9]) > 0) s->timeout_ms = atoi(fields[9]);
    else s->timeout_ms = 45000;
    if (nf >= 11) s->cipher_mode = atoi(fields[10]);
  } else if (mode == QUIC_MODE_SPEED) {
    s->num_chunks = (nf >= 8 && atoi(fields[7]) > 0) ? atoi(fields[7]) : 4;
    if (nf >= 9 && atoi(fields[8]) > 0) s->duration_ms = atoi(fields[8]);
    if (nf >= 10 && atoi(fields[9]) > 0) s->timeout_ms = atoi(fields[9]);
    else s->timeout_ms = 30000;
    if (nf >= 11) s->cipher_mode = atoi(fields[10]);
  } else {
    if (nf >= 8 && atoi(fields[7]) > 0) s->timeout_ms = atoi(fields[7]);
    if (nf >= 9) s->cipher_mode = atoi(fields[8]);
  }
  free(copy);

  if (s->ip_override[0] && parse_ipv4(s->ip_override, s->peer_ip)) {
    begin_udp_bind(s);
    return;
  }
  if (parse_ipv4(s->host, s->peer_ip)) {
    begin_udp_bind(s);
    return;
  }

  s->resolver = ppb_resolver->Create(g_instance);
  struct PP_HostResolver_Hint hint;
  hint.family = PP_NETADDRESS_FAMILY_IPV4;
  hint.flags = 0;
  session_ref(s);
  int32_t rc = ppb_resolver->Resolve(s->resolver, s->host, s->port, &hint,
                                     PP_MakeCompletionCallback(on_resolve_done, s));
  if (rc != PP_OK_COMPLETIONPENDING) {
    on_resolve_done(s, rc);
  }
}

static void load_ca_bundle(const char* pem, uint32_t len) {
  if (g_ca_initialized) {
    mbedtls_x509_crt_free(&g_ca_store);
  }
  mbedtls_x509_crt_init(&g_ca_store);
  g_ca_initialized = 1;
  g_ca_count = 0;

  unsigned char* buf = (unsigned char*)malloc((size_t)len + 1);
  if (!buf) {
    post_msg_raw("CA_LOADED:0:oom");
    return;
  }
  memcpy(buf, pem, len);
  buf[len] = '\0';

  int rc = mbedtls_x509_crt_parse(&g_ca_store, buf, (size_t)len + 1);
  free(buf);

  mbedtls_x509_crt* cur = &g_ca_store;
  while (cur && cur->raw.len > 0) {
    g_ca_count++;
    cur = cur->next;
  }
  char msg[128];
  snprintf(msg, sizeof(msg), "CA_LOADED:%d:rc=%d", g_ca_count, rc);
  post_msg_raw(msg);
}

/* ===== Blocking TCP + mbedTLS HTTP/1.1 benchmark on worker pthread ===== */
typedef struct {
  int refcount;
  int active;
  int done;
  int aborted;
  int timed_out;
  PP_Resource sock;

  char test_id[64];
  char host[256];
  char ip_override[64];
  char sni[256];
  char path[4096];
  uint16_t port;
  int verify_tls;
  uint64_t chunk_size; /* >0: range mode; 0 with num_chunks>1: repeated GET speed mode */
  int num_chunks;
  int cipher_mode; /* 0=default, 1=ChaCha20-Poly1305, 2=AES-128-GCM */
  int timeout_ms;
  int duration_ms;
} TcpSession;

static pthread_mutex_t g_tcp_mu = PTHREAD_MUTEX_INITIALIZER;
static TcpSession* g_tcp_active = NULL;

static void tcp_session_unref_locked(TcpSession* s) {
  if (!s) return;
  s->refcount--;
  if (s->refcount <= 0) {
    free(s);
  }
}

static void abort_tcp_session(void) {
  pthread_mutex_lock(&g_tcp_mu);
  if (g_tcp_active) {
    g_tcp_active->aborted = 1;
    PP_Resource sock = g_tcp_active->sock;
    if (sock) {
      ppb_tcp->Close(sock);
    }
    g_tcp_active = NULL;
  }
  pthread_mutex_unlock(&g_tcp_mu);
}

static void on_tcp_timeout(void* user_data, int32_t result) {
  (void)result;
  TcpSession* s = (TcpSession*)user_data;
  if (!s) return;
  pthread_mutex_lock(&g_tcp_mu);
  if (s->active && !s->done && !s->aborted) {
    s->timed_out = 1;
    if (s->sock) {
      ppb_tcp->Close(s->sock);
    }
  }
  tcp_session_unref_locked(s);
  pthread_mutex_unlock(&g_tcp_mu);
}

static int tcp_psa_rng(void* ctx, unsigned char* out, size_t len) {
  (void)ctx;
  return (psa_generate_random(out, len) == PSA_SUCCESS) ? 0 : -1;
}

typedef struct {
  PP_Resource sock;
  unsigned char buf[65536];
  size_t pos;
  size_t len;
  uint64_t read_calls;
} TcpBioCtx;

static int tcp_bio_send(void* ctx, const unsigned char* buf, size_t len) {
  TcpBioCtx* b = (TcpBioCtx*)ctx;
  int32_t rc = ppb_tcp->Write(b->sock, (const char*)buf, (int32_t)len, PP_BlockUntilComplete());
  if (rc < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  return (int)rc;
}

static int tcp_bio_recv(void* ctx, unsigned char* buf, size_t len) {
  TcpBioCtx* b = (TcpBioCtx*)ctx;
  if (b->pos < b->len) {
    size_t avail = b->len - b->pos;
    size_t cp = (len < avail) ? len : avail;
    memcpy(buf, b->buf + b->pos, cp);
    b->pos += cp;
    return (int)cp;
  }
  b->pos = 0;
  b->len = 0;
  b->read_calls++;
  int32_t rc = ppb_tcp->Read(b->sock, (char*)b->buf, (int32_t)sizeof(b->buf), PP_BlockUntilComplete());
  if (rc < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
  if (rc == 0) return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
  b->len = (size_t)rc;
  size_t cp = (len < b->len) ? len : b->len;
  memcpy(buf, b->buf, cp);
  b->pos = cp;
  return (int)cp;
}

static void post_msg_on_main_cb(void* user_data, int32_t result) {
  (void)result;
  char* msg = (char*)user_data;
  if (msg) {
    post_msg_raw(msg);
    free(msg);
  }
}

static void post_msg_threadsafe(const char* s) {
  char* dup = strdup(s);
  if (dup) ppb_core->CallOnMainThread(0, PP_MakeCompletionCallback(post_msg_on_main_cb, dup), 0);
}

static int tcp_is_cancelled(TcpSession* a) {
  int c;
  pthread_mutex_lock(&g_tcp_mu);
  c = (a->aborted || a->timed_out);
  pthread_mutex_unlock(&g_tcp_mu);
  return c;
}

static int tcp_ssl_fill(mbedtls_ssl_context* ssl, unsigned char* rbuf, size_t* rbuf_len, size_t cap, int* got_eof, char* err_msg, size_t err_sz) {
  if (*rbuf_len >= cap) return 0;
  int rn = mbedtls_ssl_read(ssl, rbuf + *rbuf_len, cap - *rbuf_len);
  if (rn == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rn == 0) {
    *got_eof = 1;
    return 0;
  }
  if (rn < 0) {
    snprintf(err_msg, err_sz, "ssl_read err=-0x%04x", (unsigned)(-rn));
    return -1;
  }
  *rbuf_len += (size_t)rn;
  return rn;
}

static void* tcp_bench_thread(void* arg) {
  TcpSession* a = (TcpSession*)arg;
  psa_crypto_init();

  uint64_t t_start = picoquic_current_time();
  uint64_t t_dns = t_start, t_tcp = 0, t_hs = 0, t_done = 0, t_last_prog = 0;
  uint8_t ip4[4] = {0};
  char ip_str[64] = "";
  char err_msg[256] = "";
  char cipher_name[96] = "";
  char cert_subject[192] = "";
  int ok = 0, http_status = 0, chunks_done = 0;
  int cert_verified = 0;
  uint64_t total_bytes = 0, total_fnv = 14695981039346656037ULL, chunk0_fnv = 0;
  int is_speed = (a->chunk_size == 0 && a->num_chunks > 1);
  int is_range = (a->chunk_size > 0 && a->num_chunks > 0);
  int total_reqs = (a->num_chunks > 0) ? a->num_chunks : 1;

  PP_Resource sock = 0;
  PP_Resource peer_addr = 0;

  if (!tcp_is_cancelled(a)) {
    if (a->ip_override[0] && parse_ipv4(a->ip_override, ip4)) {
      peer_addr = make_pp_ipv4(ip4, a->port);
    } else if (parse_ipv4(a->host, ip4)) {
      peer_addr = make_pp_ipv4(ip4, a->port);
    } else {
      PP_Resource res = ppb_resolver->Create(g_instance);
      struct PP_HostResolver_Hint hint;
      hint.family = PP_NETADDRESS_FAMILY_IPV4;
      hint.flags = 0;
      int32_t rrc = ppb_resolver->Resolve(res, a->host, a->port, &hint, PP_BlockUntilComplete());
      if (rrc == PP_OK) {
        uint32_t cnt = ppb_resolver->GetNetAddressCount(res);
        for (uint32_t i = 0; i < cnt; i++) {
          PP_Resource cand = ppb_resolver->GetNetAddress(res, i);
          struct PP_NetAddress_IPv4 v4;
          if (ppb_addr->GetFamily(cand) == PP_NETADDRESS_FAMILY_IPV4 &&
              ppb_addr->DescribeAsIPv4Address(cand, &v4)) {
            memcpy(ip4, v4.addr, 4);
            peer_addr = cand;
            break;
          }
          ppb_core->ReleaseResource(cand);
        }
      } else {
        snprintf(err_msg, sizeof(err_msg), "DNS failed rc=%d", rrc);
      }
      ppb_core->ReleaseResource(res);
    }
  }
  t_dns = picoquic_current_time();
  snprintf(ip_str, sizeof(ip_str), "%u.%u.%u.%u", ip4[0], ip4[1], ip4[2], ip4[3]);

  mbedtls_ssl_context ssl;
  mbedtls_ssl_config conf;
  mbedtls_ssl_init(&ssl);
  mbedtls_ssl_config_init(&conf);

  static const int cs_chacha[] = {
    MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
    0
  };
  static const int cs_aes128[] = {
    MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    0
  };

  if (peer_addr && !tcp_is_cancelled(a)) {
    sock = ppb_tcp->Create(g_instance);
    pthread_mutex_lock(&g_tcp_mu);
    if (a->aborted || a->timed_out) {
      pthread_mutex_unlock(&g_tcp_mu);
    } else {
      a->sock = sock;
      pthread_mutex_unlock(&g_tcp_mu);

      int32_t crc = sock ? ppb_tcp->Connect(sock, peer_addr, PP_BlockUntilComplete()) : -1;
      t_tcp = picoquic_current_time();
      if (crc != PP_OK) {
        snprintf(err_msg, sizeof(err_msg), "TCP Connect failed rc=%d", crc);
      } else if (!tcp_is_cancelled(a)) {
        ppb_tcp->SetOption(sock, PP_TCPSOCKET_OPTION_NO_DELAY, PP_MakeBool(PP_TRUE), PP_BlockUntilComplete());
        ppb_tcp->SetOption(sock, PP_TCPSOCKET_OPTION_RECV_BUFFER_SIZE, PP_MakeInt32(512 * 1024), PP_BlockUntilComplete());
        TcpBioCtx* bio = (TcpBioCtx*)calloc(1, sizeof(TcpBioCtx));
        bio->sock = sock;

        mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
        mbedtls_ssl_conf_rng(&conf, tcp_psa_rng, NULL);
        if (a->verify_tls && g_ca_initialized && g_ca_count > 0) {
          mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
          mbedtls_ssl_conf_ca_chain(&conf, &g_ca_store, NULL);
        } else {
          mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
        }
        if (a->cipher_mode == 1) mbedtls_ssl_conf_ciphersuites(&conf, cs_chacha);
        else if (a->cipher_mode == 2) mbedtls_ssl_conf_ciphersuites(&conf, cs_aes128);

        mbedtls_ssl_setup(&ssl, &conf);
        mbedtls_ssl_set_hostname(&ssl, a->sni);
        mbedtls_ssl_set_bio(&ssl, bio, tcp_bio_send, tcp_bio_recv, NULL);

        int hrc;
        while ((hrc = mbedtls_ssl_handshake(&ssl)) == MBEDTLS_ERR_SSL_WANT_READ || hrc == MBEDTLS_ERR_SSL_WANT_WRITE) {
          if (tcp_is_cancelled(a)) break;
        }
        t_hs = picoquic_current_time();
        if (hrc != 0) {
          snprintf(err_msg, sizeof(err_msg), "TLS handshake err=-0x%04x", (unsigned)(-hrc));
        } else {
          cert_verified = (a->verify_tls && mbedtls_ssl_get_verify_result(&ssl) == 0) ? 1 : 0;
          snprintf(cipher_name, sizeof(cipher_name), "%s/%s",
                   mbedtls_ssl_get_version(&ssl), mbedtls_ssl_get_ciphersuite(&ssl));
          const mbedtls_x509_crt* peer_crt = mbedtls_ssl_get_peer_cert(&ssl);
          if (peer_crt) {
            mbedtls_x509_dn_gets(cert_subject, sizeof(cert_subject) - 1, &peer_crt->subject);
          }

          size_t rbuf_cap = 65536;
          unsigned char* rbuf = (unsigned char*)malloc(rbuf_cap);
          size_t rbuf_len = 0;
          int failed = 0;
          int duration_hit = 0;

          for (int ci = 0; ci < total_reqs && !failed && !duration_hit && !tcp_is_cancelled(a); ci++) {
            char req[5120];
            int req_n;
            int keep_alive = (total_reqs > 1 && ci + 1 < total_reqs);
            if (is_range) {
              uint64_t r0 = (uint64_t)ci * a->chunk_size;
              uint64_t r1 = r0 + a->chunk_size - 1;
              const char* sep = strchr(a->path, '?') ? "&" : "?";
              req_n = snprintf(req, sizeof(req),
                "GET %s%srange=%llu-%llu HTTP/1.1\r\nHost: %s\r\nUser-Agent: TizenNetDiag/1.2\r\nConnection: %s\r\n\r\n",
                a->path, sep, (unsigned long long)r0, (unsigned long long)r1, a->sni,
                keep_alive ? "keep-alive" : "close");
            } else {
              req_n = snprintf(req, sizeof(req),
                "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: TizenNetDiag/1.2\r\nConnection: %s\r\n\r\n",
                a->path, a->sni, keep_alive ? "keep-alive" : "close");
            }

            int woff = 0;
            while (woff < req_n) {
              int wn = mbedtls_ssl_write(&ssl, (const unsigned char*)req + woff, (size_t)(req_n - woff));
              if (wn <= 0) { snprintf(err_msg, sizeof(err_msg), "ssl_write err=%d", wn); failed = 1; break; }
              woff += wn;
            }
            if (failed) break;

            /* Read HTTP response headers */
            int hdr_end = -1;
            int got_eof = 0;
            while (hdr_end < 0) {
              for (size_t k = 0; k + 3 < rbuf_len; k++) {
                if (rbuf[k] == '\r' && rbuf[k+1] == '\n' && rbuf[k+2] == '\r' && rbuf[k+3] == '\n') {
                  hdr_end = (int)(k + 4);
                  break;
                }
              }
              if (hdr_end >= 0) break;
              if (rbuf_len >= 32768) { snprintf(err_msg, sizeof(err_msg), "HTTP header >32KB"); failed = 1; break; }
              int rc_fill = tcp_ssl_fill(&ssl, rbuf, &rbuf_len, 32768, &got_eof, err_msg, sizeof(err_msg));
              if (rc_fill < 0 || got_eof) {
                if (!err_msg[0]) snprintf(err_msg, sizeof(err_msg), "EOF reading HTTP headers");
                failed = 1;
                break;
              }
            }
            if (failed) break;

            /* Parse status, Content-Length, and Transfer-Encoding: chunked */
            int st = 0;
            int64_t content_len = -1;
            int is_chunked = 0;
            sscanf((const char*)rbuf, "HTTP/%*s %d", &st);
            http_status = st;
            for (int k = 0; k < hdr_end; k++) {
              if (k == 0 || rbuf[k-1] == '\n') {
                if (strncasecmp((const char*)rbuf + k, "content-length:", 15) == 0) {
                  content_len = strtoll((const char*)rbuf + k + 15, NULL, 10);
                } else if (strncasecmp((const char*)rbuf + k, "transfer-encoding:", 18) == 0) {
                  int line_end = k;
                  while (line_end < hdr_end && rbuf[line_end] != '\n') line_end++;
                  char te_line[128];
                  size_t te_n = (size_t)(line_end - k);
                  if (te_n >= sizeof(te_line)) te_n = sizeof(te_line) - 1;
                  memcpy(te_line, rbuf + k, te_n);
                  te_line[te_n] = '\0';
                  for (size_t t_i = 0; t_i < te_n; t_i++) {
                    if (te_line[t_i] >= 'A' && te_line[t_i] <= 'Z') te_line[t_i] = (char)(te_line[t_i] + 32);
                  }
                  if (strstr(te_line, "chunked") != NULL) is_chunked = 1;
                }
              }
            }
            if (st == 204 || st == 304 || (st >= 100 && st < 200)) {
              content_len = 0;
              is_chunked = 0;
            }

            /* Shift leftover bytes after headers to start of rbuf */
            size_t leftover = rbuf_len - (size_t)hdr_end;
            if (leftover > 0) memmove(rbuf, rbuf + hdr_end, leftover);
            rbuf_len = leftover;

            uint64_t c_bytes = 0;
            uint64_t c_fnv = 14695981039346656037ULL;

            if (is_chunked) {
              /* RFC 9112 chunked transfer decoding */
              int chunk_done = 0;
              while (!chunk_done && !failed && !duration_hit && !tcp_is_cancelled(a)) {
                /* Find CRLF ending chunk-size line */
                int crlf = -1;
                while (crlf < 0) {
                  for (size_t k = 0; k + 1 < rbuf_len; k++) {
                    if (rbuf[k] == '\r' && rbuf[k+1] == '\n') { crlf = (int)k; break; }
                  }
                  if (crlf >= 0) break;
                  if (rbuf_len >= 4096) { snprintf(err_msg, sizeof(err_msg), "bad chunk header"); failed = 1; break; }
                  int rc_fill = tcp_ssl_fill(&ssl, rbuf, &rbuf_len, rbuf_cap, &got_eof, err_msg, sizeof(err_msg));
                  if (rc_fill < 0 || got_eof) { failed = 1; break; }
                }
                if (failed) break;

                char sz_line[64];
                size_t sz_n = (size_t)crlf < sizeof(sz_line) - 1 ? (size_t)crlf : sizeof(sz_line) - 1;
                memcpy(sz_line, rbuf, sz_n);
                sz_line[sz_n] = '\0';
                char* semi = strchr(sz_line, ';');
                if (semi) *semi = '\0';
                uint64_t chunk_rem = strtoull(sz_line, NULL, 16);

                size_t after_line = (size_t)crlf + 2;
                rbuf_len -= after_line;
                if (rbuf_len > 0) memmove(rbuf, rbuf + after_line, rbuf_len);

                if (chunk_rem == 0) {
                  /* Consume optional trailers + final CRLF */
                  while (!chunk_done && !failed) {
                    if (rbuf_len >= 2 && rbuf[0] == '\r' && rbuf[1] == '\n') {
                      rbuf_len -= 2;
                      if (rbuf_len > 0) memmove(rbuf, rbuf + 2, rbuf_len);
                      chunk_done = 1;
                      break;
                    }
                    int t_end = -1;
                    for (size_t k = 0; k + 3 < rbuf_len; k++) {
                      if (rbuf[k] == '\r' && rbuf[k+1] == '\n' && rbuf[k+2] == '\r' && rbuf[k+3] == '\n') {
                        t_end = (int)(k + 4);
                        break;
                      }
                    }
                    if (t_end >= 0) {
                      rbuf_len -= (size_t)t_end;
                      if (rbuf_len > 0) memmove(rbuf, rbuf + t_end, rbuf_len);
                      chunk_done = 1;
                      break;
                    }
                    int rc_fill = tcp_ssl_fill(&ssl, rbuf, &rbuf_len, rbuf_cap, &got_eof, err_msg, sizeof(err_msg));
                    if (rc_fill < 0) { failed = 1; break; }
                    if (got_eof) { chunk_done = 1; break; }
                  }
                  break;
                }

                /* Read chunk_rem data bytes + trailing CRLF */
                uint64_t need_with_crlf = chunk_rem + 2;
                while (need_with_crlf > 0 && !failed && !duration_hit && !tcp_is_cancelled(a)) {
                  if (rbuf_len == 0) {
                    int rc_fill = tcp_ssl_fill(&ssl, rbuf, &rbuf_len, rbuf_cap, &got_eof, err_msg, sizeof(err_msg));
                    if (rc_fill < 0 || got_eof) { failed = 1; break; }
                  }
                  size_t consume = rbuf_len;
                  if ((uint64_t)consume > need_with_crlf) consume = (size_t)need_with_crlf;
                  size_t data_part = (chunk_rem > 0) ? ((uint64_t)consume <= chunk_rem ? consume : (size_t)chunk_rem) : 0;
                  for (size_t i = 0; i < data_part; i++) {
                    uint64_t b = rbuf[i];
                    total_fnv = (total_fnv ^ b) * 1099511628211ULL;
                    c_fnv = (c_fnv ^ b) * 1099511628211ULL;
                  }
                  c_bytes += data_part;
                  total_bytes += data_part;
                  chunk_rem -= data_part;
                  need_with_crlf -= consume;
                  rbuf_len -= consume;
                  if (rbuf_len > 0) memmove(rbuf, rbuf + consume, rbuf_len);

                  if (is_speed) {
                    uint64_t now = picoquic_current_time();
                    if (t_last_prog == 0 || (now - t_last_prog) >= 250000ULL) {
                      t_last_prog = now;
                      double xm = (double)(now - t_hs) / 1000.0;
                      double mb = (xm > 50.0 && total_bytes > 0) ? ((double)total_bytes * 8.0) / (xm * 1000.0) : 0.0;
                      char pmsg[320];
                      snprintf(pmsg, sizeof(pmsg),
                               "PROGRESS:{\"id\":\"%s\",\"proto\":\"tcptls\",\"body_bytes\":%llu,\"xfer_ms\":%.1f,\"mbps\":%.2f,\"chunks_done\":%d,\"num_chunks\":%d}",
                               a->test_id, (unsigned long long)total_bytes, xm, mb, chunks_done, total_reqs);
                      post_msg_threadsafe(pmsg);
                    }
                    if (a->duration_ms > 0 && total_bytes > 0 &&
                        (now - t_hs) >= (uint64_t)a->duration_ms * 1000ULL &&
                        (now - t_hs) >= 500000ULL) {
                      duration_hit = 1;
                      break;
                    }
                  }
                }
              }
            } else {
              /* Content-Length or read-until-EOF */
              if (rbuf_len > 0) {
                size_t take_now = rbuf_len;
                if (content_len >= 0 && (int64_t)take_now > content_len) take_now = (size_t)content_len;
                for (size_t i = 0; i < take_now; i++) {
                  uint64_t b = rbuf[i];
                  total_fnv = (total_fnv ^ b) * 1099511628211ULL;
                  c_fnv = (c_fnv ^ b) * 1099511628211ULL;
                }
                c_bytes += take_now;
                total_bytes += take_now;
                rbuf_len -= take_now;
                if (rbuf_len > 0) memmove(rbuf, rbuf + take_now, rbuf_len);
              }
              while ((content_len < 0 || (int64_t)c_bytes < content_len) && !failed && !duration_hit && !tcp_is_cancelled(a)) {
                size_t want = rbuf_cap;
                if (content_len >= 0) {
                  uint64_t left = (uint64_t)content_len - c_bytes;
                  if (left < want) want = (size_t)left;
                }
                int rn = mbedtls_ssl_read(&ssl, rbuf, want);
                if (rn == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || rn == 0) {
                  if (content_len < 0) break;
                  snprintf(err_msg, sizeof(err_msg), "EOF before content_len (%llu/%lld)", (unsigned long long)c_bytes, (long long)content_len);
                  failed = 1;
                  break;
                }
                if (rn < 0) {
                  snprintf(err_msg, sizeof(err_msg), "ssl_read body err=-0x%04x", (unsigned)(-rn));
                  failed = 1;
                  break;
                }
                for (int i = 0; i < rn; i++) {
                  uint64_t b = rbuf[i];
                  total_fnv = (total_fnv ^ b) * 1099511628211ULL;
                  c_fnv = (c_fnv ^ b) * 1099511628211ULL;
                }
                c_bytes += (uint64_t)rn;
                total_bytes += (uint64_t)rn;
                if (is_speed) {
                  uint64_t now = picoquic_current_time();
                  if (t_last_prog == 0 || (now - t_last_prog) >= 250000ULL) {
                    t_last_prog = now;
                    double xm = (double)(now - t_hs) / 1000.0;
                    double mb = (xm > 50.0 && total_bytes > 0) ? ((double)total_bytes * 8.0) / (xm * 1000.0) : 0.0;
                    char pmsg[320];
                    snprintf(pmsg, sizeof(pmsg),
                             "PROGRESS:{\"id\":\"%s\",\"proto\":\"tcptls\",\"body_bytes\":%llu,\"xfer_ms\":%.1f,\"mbps\":%.2f,\"chunks_done\":%d,\"num_chunks\":%d}",
                             a->test_id, (unsigned long long)total_bytes, xm, mb, chunks_done, total_reqs);
                    post_msg_threadsafe(pmsg);
                  }
                  if (a->duration_ms > 0 && total_bytes > 0 &&
                      (now - t_hs) >= (uint64_t)a->duration_ms * 1000ULL &&
                      (now - t_hs) >= 500000ULL) {
                    duration_hit = 1;
                    break;
                  }
                }
              }
            }

            if (failed) break;
            if (is_speed && st != 200 && st != 206) {
              snprintf(err_msg, sizeof(err_msg), "HTTP status=%d", st);
              failed = 1;
              break;
            }
            if (ci == 0) chunk0_fnv = c_fnv;
            chunks_done++;
          }
          free(rbuf);
          if (!failed && !tcp_is_cancelled(a) && http_status > 0) ok = 1;
        }
        if (!tcp_is_cancelled(a)) {
          mbedtls_ssl_close_notify(&ssl);
        }
        free(bio);
      }
    }
  }

  t_done = picoquic_current_time();
  mbedtls_ssl_free(&ssl);
  mbedtls_ssl_config_free(&conf);

  int was_aborted = 0;
  int was_timed_out = 0;
  pthread_mutex_lock(&g_tcp_mu);
  a->done = 1;
  a->active = 0;
  was_aborted = a->aborted;
  was_timed_out = a->timed_out;
  a->sock = 0;
  if (g_tcp_active == a) g_tcp_active = NULL;
  pthread_mutex_unlock(&g_tcp_mu);

  if (sock) { ppb_tcp->Close(sock); ppb_core->ReleaseResource(sock); }
  if (peer_addr) ppb_core->ReleaseResource(peer_addr);

  if (was_timed_out && !ok) {
    snprintf(err_msg, sizeof(err_msg), "test timeout");
  }

  if (!was_aborted) {
    double dns_ms = (double)(t_dns - t_start) / 1000.0;
    double tcp_ms = (t_tcp > t_dns) ? (double)(t_tcp - t_dns) / 1000.0 : 0.0;
    double hs_ms  = (t_hs > t_dns) ? (double)(t_hs - t_dns) / 1000.0 : 0.0;
    double xfer_ms = (t_hs > 0 && t_done >= t_hs) ? (double)(t_done - t_hs) / 1000.0 : 0.0;
    double total_ms = (double)(t_done - t_start) / 1000.0;
    double mbps = (xfer_ms > 0.1 && total_bytes > 0) ? ((double)total_bytes * 8.0) / (xfer_ms * 1000.0) : 0.0;

    char esc_err[320], esc_cipher[128], esc_cert[256];
    json_escape(err_msg, esc_err, sizeof(esc_err));
    json_escape(cipher_name, esc_cipher, sizeof(esc_cipher));
    json_escape(cert_subject, esc_cert, sizeof(esc_cert));

    char out[1792];
    snprintf(out, sizeof(out),
      "RESULT:{"
      "\"id\":\"%s\",\"ok\":%s,\"host\":\"%s\",\"ip\":\"%s\",\"port\":%u,\"path\":\"\","
      "\"verify_tls\":%d,\"cert_verified\":%s,\"cert_flags\":0,\"cert_subject\":\"%s\","
      "\"quic_version\":\"TCP+TLS\",\"alpn\":\"http/1.1\",\"cipher\":\"%s\",\"http_status\":%d,"
      "\"chunks_done\":%d,\"num_chunks\":%d,\"chunk0_fnv64\":\"0x%016llx\","
      "\"body_bytes\":%llu,\"fnv64\":\"0x%016llx\","
      "\"dns_ms\":%.2f,\"tcp_ms\":%.2f,\"hs_ms\":%.2f,\"xfer_ms\":%.2f,\"total_ms\":%.2f,\"mbps\":%.2f,"
      "\"rtt_ms\":%.2f,\"rtt_min_ms\":%.2f,\"pkts_sent\":0,\"pkts_lost\":0,"
      "\"udp_tx\":0,\"udp_rx\":0,\"udp_tx_err\":0,"
      "\"local_err\":\"0x0\",\"remote_err\":\"0x0\",\"app_err\":\"0x0\","
      "\"err\":\"%s\",\"preview\":\"\""
      "}",
      a->test_id, ok ? "true" : "false", a->host, ip_str, (unsigned)a->port,
      a->verify_tls, cert_verified ? "true" : "false", esc_cert,
      esc_cipher, http_status, chunks_done, total_reqs, (unsigned long long)chunk0_fnv,
      (unsigned long long)total_bytes, (unsigned long long)total_fnv,
      dns_ms, tcp_ms, hs_ms, xfer_ms, total_ms, mbps, tcp_ms, tcp_ms, esc_err);

    post_msg_threadsafe(out);
  }

  pthread_mutex_lock(&g_tcp_mu);
  tcp_session_unref_locked(a);
  pthread_mutex_unlock(&g_tcp_mu);
  return NULL;
}

static void start_tcptls_command(const char* args) {
  abort_tcp_session();

  TcpSession* a = (TcpSession*)calloc(1, sizeof(TcpSession));
  if (!a) return;
  a->refcount = 2; /* 1 for worker thread + 1 for watchdog timer */
  a->active = 1;
  a->timeout_ms = 15000;

  char* copy = strdup(args);
  if (!copy) {
    free(a);
    return;
  }
  char* fields[12] = {0};
  int nf = 0;
  char* p = copy;
  while (nf < 12) {
    fields[nf++] = p;
    char* bar = strchr(p, '|');
    if (!bar) break;
    *bar = '\0';
    p = bar + 1;
  }
  if (nf >= 6) {
    snprintf(a->test_id, sizeof(a->test_id), "%s", fields[0]);
    snprintf(a->host, sizeof(a->host), "%s", fields[1]);
    snprintf(a->ip_override, sizeof(a->ip_override), "%s", fields[2]);
    a->port = (uint16_t)atoi(fields[3]);
    snprintf(a->path, sizeof(a->path), "%s", fields[4][0] ? fields[4] : "/");
    a->verify_tls = atoi(fields[5]);
    if (nf >= 7 && fields[6][0]) snprintf(a->sni, sizeof(a->sni), "%s", fields[6]);
    else snprintf(a->sni, sizeof(a->sni), "%s", a->host);
    if (nf >= 8) a->chunk_size = strtoull(fields[7], NULL, 10);
    if (nf >= 9) a->num_chunks = atoi(fields[8]);
    if (nf >= 10) a->cipher_mode = atoi(fields[9]);
    if (nf >= 11 && atoi(fields[10]) > 0) a->timeout_ms = atoi(fields[10]);
    if (nf >= 12 && atoi(fields[11]) > 0) a->duration_ms = atoi(fields[11]);
  }
  free(copy);

  pthread_mutex_lock(&g_tcp_mu);
  g_tcp_active = a;
  pthread_mutex_unlock(&g_tcp_mu);

  ppb_core->CallOnMainThread(a->timeout_ms, PP_MakeCompletionCallback(on_tcp_timeout, a), 0);

  pthread_t th;
  if (pthread_create(&th, NULL, tcp_bench_thread, a) == 0) {
    pthread_detach(th);
  } else {
    pthread_mutex_lock(&g_tcp_mu);
    a->done = 1;
    a->active = 0;
    if (g_tcp_active == a) g_tcp_active = NULL;
    tcp_session_unref_locked(a);
    pthread_mutex_unlock(&g_tcp_mu);
  }
}

static PP_Bool Instance_DidCreate(PP_Instance instance, uint32_t argc,
                                  const char* argn[], const char* argv[]) {
  (void)argc; (void)argn; (void)argv;
  g_instance = instance;
  post_log("QUIC/H3 ARM NaCl engine ready (picoquic %s)", PICOQUIC_VERSION);
  post_msg_raw("READY");
  return PP_TRUE;
}

static void Instance_DidDestroy(PP_Instance instance) {
  (void)instance;
  abort_quic_session();
  abort_tcp_session();
  if (g_ca_initialized) {
    mbedtls_x509_crt_free(&g_ca_store);
    g_ca_initialized = 0;
  }
}

static void Instance_DidChangeView(PP_Instance instance, PP_Resource view) {
  (void)instance; (void)view;
}

static void Instance_DidChangeFocus(PP_Instance instance, PP_Bool has_focus) {
  (void)instance; (void)has_focus;
}

static PP_Bool Instance_HandleDocumentLoad(PP_Instance instance, PP_Resource url_loader) {
  (void)instance; (void)url_loader;
  return PP_FALSE;
}

static void Messaging_HandleMessage(PP_Instance instance, struct PP_Var message) {
  (void)instance;
  uint32_t len = 0;
  const char* s = ppb_var->VarToUtf8(message, &len);
  if (!s || len == 0) return;

  if (len == 5 && memcmp(s, "ABORT", 5) == 0) {
    abort_quic_session();
    abort_tcp_session();
  } else if (len > 3 && memcmp(s, "CA:", 3) == 0) {
    load_ca_bundle(s + 3, len - 3);
  } else if (len > 5 && memcmp(s, "TEST:", 5) == 0) {
    char* cmd = (char*)malloc(len - 5 + 1);
    if (!cmd) return;
    memcpy(cmd, s + 5, len - 5);
    cmd[len - 5] = '\0';
    start_command(cmd, QUIC_MODE_SINGLE);
    free(cmd);
  } else if (len > 7 && memcmp(s, "STREAM:", 7) == 0) {
    char* cmd = (char*)malloc(len - 7 + 1);
    if (!cmd) return;
    memcpy(cmd, s + 7, len - 7);
    cmd[len - 7] = '\0';
    start_command(cmd, QUIC_MODE_STREAM);
    free(cmd);
  } else if (len > 6 && memcmp(s, "SPEED:", 6) == 0) {
    char* cmd = (char*)malloc(len - 6 + 1);
    if (!cmd) return;
    memcpy(cmd, s + 6, len - 6);
    cmd[len - 6] = '\0';
    start_command(cmd, QUIC_MODE_SPEED);
    free(cmd);
  } else if (len > 7 && memcmp(s, "TCPTLS:", 7) == 0) {
    char* cmd = (char*)malloc(len - 7 + 1);
    if (!cmd) return;
    memcpy(cmd, s + 7, len - 7);
    cmd[len - 7] = '\0';
    start_tcptls_command(cmd);
    free(cmd);
  }
}

static struct PPP_Instance_1_1 g_instance_iface = {
  Instance_DidCreate,
  Instance_DidDestroy,
  Instance_DidChangeView,
  Instance_DidChangeFocus,
  Instance_HandleDocumentLoad
};

static struct PPP_Messaging_1_0 g_messaging_iface = {
  Messaging_HandleMessage
};

PP_EXPORT int32_t PPP_InitializeModule(PP_Module a_module_id,
                                       PPB_GetInterface get_browser_interface) {
  (void)a_module_id;
  ppb_core = (const struct PPB_Core_1_0*)get_browser_interface(PPB_CORE_INTERFACE_1_0);
  ppb_msg = (const struct PPB_Messaging_1_0*)get_browser_interface(PPB_MESSAGING_INTERFACE_1_0);
  ppb_var = (const struct PPB_Var_1_1*)get_browser_interface(PPB_VAR_INTERFACE_1_1);
  ppb_tcp = (const struct PPB_TCPSocket_1_1*)get_browser_interface(PPB_TCPSOCKET_INTERFACE_1_1);
  ppb_udp = (const struct PPB_UDPSocket_1_0*)get_browser_interface(PPB_UDPSOCKET_INTERFACE_1_0);
  ppb_addr = (const struct PPB_NetAddress_1_0*)get_browser_interface(PPB_NETADDRESS_INTERFACE_1_0);
  ppb_resolver = (const struct PPB_HostResolver_1_0*)get_browser_interface(PPB_HOSTRESOLVER_INTERFACE_1_0);
  if (!ppb_core || !ppb_msg || !ppb_var || !ppb_tcp || !ppb_udp || !ppb_addr || !ppb_resolver) {
    return PP_ERROR_NOINTERFACE;
  }
  return PP_OK;
}

PP_EXPORT const void* PPP_GetInterface(const char* interface_name) {
  if (strcmp(interface_name, PPP_INSTANCE_INTERFACE_1_1) == 0) return &g_instance_iface;
  if (strcmp(interface_name, PPP_MESSAGING_INTERFACE_1_0) == 0) return &g_messaging_iface;
  return NULL;
}

PP_EXPORT void PPP_ShutdownModule(void) {}
