#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ffs_aio.h"
#include "ffs_gadget.h"
#include "http_ui.h"
#include "ps5disp_mux.h"
#include "ps5disp_proto.h"
#include "ps5disp_sim_wire.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define LOG(fmt, ...) fprintf(stderr, "tablet-usb-mux: " fmt "\n", ##__VA_ARGS__)

#define MUX_RX_SLOTS 4
#define MUX_TX_SLOTS 4
#define MAX_TCP_FLOWS 32
#define MAX_UDP_FLOWS 64
#define TCP_READ_CHUNK 16384
#define PING_INTERVAL_NS 100000000ull /* 10 Hz */
#define PROBE_TARGET 50u
#define PROBE_INTERVAL_NS 5000000ull /* 5 ms spacing */
#define UDP_IDLE_NS 60000000000ull
#define HIST_INTERVAL_NS 1000000000ull
#define MAX_POLL_FDS (4 + PS5DISP_NUM_TCP_PORTS + PS5DISP_NUM_UDP_PORTS + MAX_TCP_FLOWS + 1 + HTTP_UI_MAX_CLIENTS)

struct options {
  const char *root;
  const char *service;
  const char *udc;
  const char *sim_usb;
  const char *listen_host;
  const char *http_bind;
  const char *ui_dir;
  int port_offset;
  int http_port;
  int no_gadget;
  int no_http;
  int quiet;
};

struct tcp_flow {
  int used;
  int fd;
  uint32_t flow_id;
  uint16_t svc_port;
  int open_ok;
  int local_fin;
  int remote_fin;
  int fin_shutdown_done;
  uint32_t send_win;
  uint32_t recv_unacked;
  uint8_t *tx_buf;
  size_t tx_len;
  size_t tx_cap;
  size_t tx_off;
};

struct udp_flow {
  int used;
  uint32_t flow_id;
  uint16_t svc_port;
  int listener_idx;
  struct sockaddr_in client_addr;
  uint64_t last_active_ns;
};

struct tm_state {
  const struct options *opt;
  struct ffs_gadget *g;
  struct in_addr listen_addr;
  int tcp_listeners[PS5DISP_NUM_TCP_PORTS];
  int udp_listeners[PS5DISP_NUM_UDP_PORTS];
  struct tcp_flow tcp[MAX_TCP_FLOWS];
  struct udp_flow udp[MAX_UDP_FLOWS];
  struct ps5disp_mux_txq txq;
  struct http_ui_server http;

  uint32_t next_flow_id;
  uint32_t session_epoch;
  uint32_t peer_epoch;
  int connected;
  int force_reconnect;
  uint64_t start_ns;
  uint64_t last_ping_ns;
  uint64_t last_hist_ns;
  uint64_t last_rx_ns;
  uint64_t prev_tx_bytes;
  uint64_t prev_rx_bytes;
  uint64_t prev_drops;
  char pending_event[32];

  /* Telemetry counters */
  struct ps5disp_lat_tracker rtt_tracker;
  struct ps5disp_lat_tracker probe_tracker;
  int probe_active;
  uint32_t probe_sent;
  uint32_t probe_ok;
  uint64_t last_probe_tx_ns;
  const char *probe_state;

  uint64_t batches_tx;
  uint64_t batches_rx;
  uint64_t frame_errors;
  uint64_t usb_errors;
  uint64_t total_tx_bytes;
  uint64_t total_rx_bytes;
  uint32_t reconnects;
  int ps5_connected;
  struct ps5disp_peer_stats ps5;
  struct mux_telemetry tel;
  uint64_t wall_epoch_base_ms;
  uint64_t mono_base_ns;
  int link_is_sim;
  int ffs_enabled;
  const char *link_state_str;
  const char *usb_speed_str;
};

static volatile sig_atomic_t g_stop;
static int g_sigpipe[2] = {-1, -1};

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
  uint8_t b = 1;
  if (g_sigpipe[1] >= 0) {
    ssize_t n = write(g_sigpipe[1], &b, 1);
    (void)n;
  }
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t now_wall_ms(const struct tm_state *m) {
  uint64_t dt_ms = (mono_ns() - m->mono_base_ns) / 1000000ull;
  return m->wall_epoch_base_ms + dt_ms;
}

static void add_event(struct tm_state *m, const char *level, const char *fmt,
                      ...) {
  struct mux_event *e = &m->tel.events[m->tel.event_head];
  e->ts_ms = now_wall_ms(m);
  snprintf(e->level, sizeof(e->level), "%.7s", level);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(e->msg, sizeof(e->msg), fmt, ap);
  va_end(ap);
  m->tel.event_head = (m->tel.event_head + 1) % HTTP_UI_MAX_EVENTS;
  if (m->tel.event_count < HTTP_UI_MAX_EVENTS) m->tel.event_count++;
}

static void set_pending_event(struct tm_state *m, const char *tag) {
  snprintf(m->pending_event, sizeof(m->pending_event), "%.31s", tag);
}

static void make_signal_pipe(void) {
  if (pipe(g_sigpipe) != 0) {
    g_sigpipe[0] = g_sigpipe[1] = -1;
    return;
  }
  fcntl(g_sigpipe[0], F_SETFL, O_NONBLOCK);
  fcntl(g_sigpipe[1], F_SETFL, O_NONBLOCK);
  fcntl(g_sigpipe[0], F_SETFD, FD_CLOEXEC);
  fcntl(g_sigpipe[1], F_SETFD, FD_CLOEXEC);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
}

static void close_signal_pipe(void) {
  if (g_sigpipe[0] >= 0) close(g_sigpipe[0]);
  if (g_sigpipe[1] >= 0) close(g_sigpipe[1]);
  g_sigpipe[0] = g_sigpipe[1] = -1;
}

static void set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void init_port_metadata(struct tm_state *m) {
  static const char *const tcp_roles[PS5DISP_NUM_TCP_PORTS] = {
      "HTTPS Pair / Control",
      "HTTP Info / AppList",
      "RTSP Session",
  };
  static const char *const udp_roles[PS5DISP_NUM_UDP_PORTS] = {
      "HEVC Video Stream",
      "DualSense / ENet Input",
      "Opus Audio",
      "Aux Audio / Mic",
      "UDP Control",
  };
  static const char *const udp_lanes[PS5DISP_NUM_UDP_PORTS] = {
      "Video (L2)",
      "RT (L1)",
      "RT (L1)",
      "RT (L1)",
      "RT (L1)",
  };
  for (int i = 0; i < PS5DISP_NUM_TCP_PORTS; ++i) {
    struct mux_port_stat *p = &m->tel.ports[i];
    snprintf(p->proto, sizeof(p->proto), "TCP");
    p->port = ps5disp_tcp_ports[i];
    p->role = tcp_roles[i];
    p->lane = "TCP (L3)";
  }
  for (int i = 0; i < PS5DISP_NUM_UDP_PORTS; ++i) {
    struct mux_port_stat *p = &m->tel.ports[PS5DISP_NUM_TCP_PORTS + i];
    snprintf(p->proto, sizeof(p->proto), "UDP");
    p->port = ps5disp_udp_ports[i];
    p->role = udp_roles[i];
    p->lane = udp_lanes[i];
  }
}

static struct mux_port_stat *find_port_stat(struct tm_state *m, int is_udp,
                                            uint16_t port) {
  int base = is_udp ? PS5DISP_NUM_TCP_PORTS : 0;
  int cnt = is_udp ? PS5DISP_NUM_UDP_PORTS : PS5DISP_NUM_TCP_PORTS;
  for (int i = 0; i < cnt; ++i) {
    if (m->tel.ports[base + i].port == port) return &m->tel.ports[base + i];
  }
  return NULL;
}

static int open_listeners(struct tm_state *m) {
  for (int i = 0; i < PS5DISP_NUM_TCP_PORTS; ++i) m->tcp_listeners[i] = -1;
  for (int i = 0; i < PS5DISP_NUM_UDP_PORTS; ++i) m->udp_listeners[i] = -1;

  for (int i = 0; i < PS5DISP_NUM_TCP_PORTS; ++i) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    set_nonblock(fd);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr = m->listen_addr;
    a.sin_port = htons((uint16_t)(ps5disp_tcp_ports[i] + m->opt->port_offset));
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 ||
        listen(fd, 16) != 0) {
      LOG("bind/listen TCP %u failed: %s",
          (unsigned)(ps5disp_tcp_ports[i] + m->opt->port_offset),
          strerror(errno));
      close(fd);
      return -1;
    }
    m->tcp_listeners[i] = fd;
  }

  for (int i = 0; i < PS5DISP_NUM_UDP_PORTS; ++i) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int buf_sz = 2 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    set_nonblock(fd);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr = m->listen_addr;
    a.sin_port = htons((uint16_t)(ps5disp_udp_ports[i] + m->opt->port_offset));
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
      LOG("bind UDP %u failed: %s",
          (unsigned)(ps5disp_udp_ports[i] + m->opt->port_offset),
          strerror(errno));
      close(fd);
      return -1;
    }
    m->udp_listeners[i] = fd;
  }
  return 0;
}

static void close_listeners(struct tm_state *m) {
  for (int i = 0; i < PS5DISP_NUM_TCP_PORTS; ++i) {
    if (m->tcp_listeners[i] >= 0) close(m->tcp_listeners[i]);
    m->tcp_listeners[i] = -1;
  }
  for (int i = 0; i < PS5DISP_NUM_UDP_PORTS; ++i) {
    if (m->udp_listeners[i] >= 0) close(m->udp_listeners[i]);
    m->udp_listeners[i] = -1;
  }
}

static void tcp_flow_close(struct tcp_flow *f) {
  if (!f->used) return;
  if (f->fd >= 0) close(f->fd);
  free(f->tx_buf);
  memset(f, 0, sizeof(*f));
  f->fd = -1;
}

static void close_all_flows(struct tm_state *m) {
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) tcp_flow_close(&m->tcp[i]);
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    m->udp[i].used = 0;
  }
  ps5disp_mux_txq_clear(&m->txq);
}

static struct tcp_flow *find_tcp(struct tm_state *m, uint32_t flow_id) {
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) {
    if (m->tcp[i].used && m->tcp[i].flow_id == flow_id) return &m->tcp[i];
  }
  return NULL;
}

static int tcp_flow_enqueue_tx(struct tcp_flow *f, const uint8_t *data,
                               size_t len) {
  if (!len) return 0;
  size_t avail = f->tx_len - f->tx_off;
  if (f->tx_off > 0 && (f->tx_off >= 65536 || avail == 0)) {
    if (avail > 0) memmove(f->tx_buf, f->tx_buf + f->tx_off, avail);
    f->tx_len = avail;
    f->tx_off = 0;
  }
  if (f->tx_len + len > f->tx_cap) {
    size_t ncap = f->tx_cap ? f->tx_cap * 2u : 32768u;
    while (ncap < f->tx_len + len) ncap *= 2u;
    if (ncap > 2u * 1024u * 1024u) return -1;
    uint8_t *nb = realloc(f->tx_buf, ncap);
    if (!nb) return -1;
    f->tx_buf = nb;
    f->tx_cap = ncap;
  }
  memcpy(f->tx_buf + f->tx_len, data, len);
  f->tx_len += len;
  return 0;
}

static void tcp_flow_flush_tx(struct tm_state *m, struct tcp_flow *f) {
  while (f->used && f->fd >= 0 && f->tx_off < f->tx_len) {
    size_t rem = f->tx_len - f->tx_off;
    ssize_t n = send(f->fd, f->tx_buf + f->tx_off, rem,
#ifdef MSG_NOSIGNAL
                     MSG_NOSIGNAL
#else
                     0
#endif
    );
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, f->svc_port,
                           f->flow_id, 0, NULL, 0);
      tcp_flow_close(f);
      return;
    }
    if (n == 0) break;
    f->tx_off += (size_t)n;
    f->recv_unacked += (uint32_t)n;
    if (f->recv_unacked >= PS5DISP_MUX_TCP_WIN_UPDATE_THRESH) {
      ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_WINDOW, MUX_LANE_CTRL,
                           f->svc_port, f->flow_id, f->recv_unacked, NULL, 0);
      f->recv_unacked = 0;
    }
  }
  if (f->used && f->tx_off == f->tx_len) {
    f->tx_off = 0;
    f->tx_len = 0;
    if (f->recv_unacked > 0 && f->remote_fin) {
      ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_WINDOW, MUX_LANE_CTRL,
                           f->svc_port, f->flow_id, f->recv_unacked, NULL, 0);
      f->recv_unacked = 0;
    }
    if (f->remote_fin && !f->fin_shutdown_done && f->fd >= 0) {
      shutdown(f->fd, SHUT_WR);
      f->fin_shutdown_done = 1;
      if (f->local_fin) tcp_flow_close(f);
    }
  }
}

static struct udp_flow *find_or_alloc_udp_by_addr(
    struct tm_state *m, uint16_t svc_port, int listener_idx,
    const struct sockaddr_in *addr, uint64_t now) {
  int free_idx = -1;
  int oldest_idx = 0;
  uint64_t oldest_ns = UINT64_MAX;
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    struct udp_flow *u = &m->udp[i];
    if (u->used && u->svc_port == svc_port &&
        u->client_addr.sin_addr.s_addr == addr->sin_addr.s_addr &&
        u->client_addr.sin_port == addr->sin_port) {
      u->last_active_ns = now;
      return u;
    }
    if (!u->used && free_idx < 0) free_idx = i;
    if (u->used && u->last_active_ns < oldest_ns) {
      oldest_ns = u->last_active_ns;
      oldest_idx = i;
    }
  }
  int idx = free_idx >= 0 ? free_idx : oldest_idx;
  struct udp_flow *u = &m->udp[idx];
  memset(u, 0, sizeof(*u));
  u->used = 1;
  u->flow_id = ++m->next_flow_id;
  if (!u->flow_id) u->flow_id = ++m->next_flow_id;
  u->svc_port = svc_port;
  u->listener_idx = listener_idx;
  u->client_addr = *addr;
  u->last_active_ns = now;
  return u;
}

static struct udp_flow *find_udp_by_id(struct tm_state *m, uint16_t svc_port,
                                       uint32_t flow_id) {
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    struct udp_flow *u = &m->udp[i];
    if (u->used && u->svc_port == svc_port && u->flow_id == flow_id) return u;
  }
  return NULL;
}

static void send_hello(struct tm_state *m) {
  uint8_t pl[8];
  ps5disp_putle32(pl, m->session_epoch);
  ps5disp_putle32(pl + 4, 3u);
  ps5disp_mux_txq_push(&m->txq, MUX_OP_HELLO, MUX_LANE_CTRL, 0, 0,
                       m->session_epoch, pl, sizeof(pl));
}

static void send_ping(struct tm_state *m, uint64_t now, uint32_t tag) {
  uint8_t pl[12];
  ps5disp_putle64(pl, now);
  ps5disp_putle32(pl + 8, tag);
  ps5disp_mux_txq_push(&m->txq, MUX_OP_PING, MUX_LANE_CTRL, 0, 0, tag, pl,
                       sizeof(pl));
}

static int on_mux_record(const struct ps5disp_mux_rec_hdr *rec,
                         const uint8_t *payload, void *ctx) {
  struct tm_state *m = (struct tm_state *)ctx;
  uint64_t now = mono_ns();
  m->last_rx_ns = now;

  switch (rec->op) {
    case MUX_OP_HELLO:
      if (m->peer_epoch != rec->aux) {
        m->peer_epoch = rec->aux;
        m->ps5_connected = 1;
        add_event(m, "INFO", "PS5 peer HELLO epoch=%u", rec->aux);
      }
      break;
    case MUX_OP_PING:
      ps5disp_mux_txq_push(&m->txq, MUX_OP_PONG, MUX_LANE_CTRL, rec->port,
                           rec->flow_id, rec->aux, payload, rec->payload_len);
      break;
    case MUX_OP_PONG:
      if (rec->payload_len >= 12u) {
        uint64_t t0 = ps5disp_getle64(payload);
        uint32_t tag = ps5disp_getle32(payload + 8);
        uint64_t us = (now >= t0) ? (now - t0) / 1000ull : 0;
        uint32_t us32 = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us;
        ps5disp_lat_add(&m->rtt_tracker, us32);
        if (tag == 1u && m->probe_active) {
          ps5disp_lat_add(&m->probe_tracker, us32);
          m->probe_ok++;
          if (m->probe_ok >= PROBE_TARGET) {
            m->probe_active = 0;
            m->probe_state = "done";
            struct ps5disp_lat_summary ps;
            ps5disp_lat_summary(&m->probe_tracker, &ps);
            add_event(m, "INFO",
                      "RTT probe done: %u/%u ok, p50=%uus p95=%uus p99=%uus",
                      m->probe_ok, PROBE_TARGET, ps.p50_us, ps.p95_us,
                      ps.p99_us);
          }
        }
      }
      break;
    case MUX_OP_STATS:
      if (rec->payload_len >= PS5DISP_PEER_STATS_SIZE) {
        ps5disp_peer_stats_decode(payload, &m->ps5);
        m->ps5_connected = 1;
        if (m->ps5.usb_speed == 5u) m->usb_speed_str = "super";
        else if (m->ps5.usb_speed == 3u) m->usb_speed_str = "high";
        else if (m->ps5.usb_speed == 2u) m->usb_speed_str = "full";
      }
      break;
    case MUX_OP_TCP_OPEN_OK: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (f) {
        f->open_ok = 1;
        f->send_win = rec->aux ? rec->aux : PS5DISP_MUX_TCP_INIT_WIN;
      }
      break;
    }
    case MUX_OP_TCP_DATA: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (!f) break;
      struct mux_port_stat *ps = find_port_stat(m, 0, f->svc_port);
      if (ps) {
        ps->rx_bytes += rec->payload_len;
        ps->rx_pkts++;
      }
      if (tcp_flow_enqueue_tx(f, payload, rec->payload_len) != 0) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL,
                             f->svc_port, f->flow_id, 0, NULL, 0);
        tcp_flow_close(f);
        break;
      }
      tcp_flow_flush_tx(m, f);
      break;
    }
    case MUX_OP_TCP_WINDOW: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (f) f->send_win += rec->aux;
      break;
    }
    case MUX_OP_TCP_FIN: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (!f) break;
      f->remote_fin = 1;
      tcp_flow_flush_tx(m, f);
      break;
    }
    case MUX_OP_TCP_RST: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (f) tcp_flow_close(f);
      break;
    }
    case MUX_OP_UDP_DATA: {
      struct udp_flow *u = find_udp_by_id(m, rec->port, rec->flow_id);
      if (!u) break;
      u->last_active_ns = now;
      struct mux_port_stat *ps = find_port_stat(m, 1, rec->port);
      if (ps) {
        ps->rx_bytes += rec->payload_len;
        ps->rx_pkts++;
      }
      int lfd = m->udp_listeners[u->listener_idx];
      if (lfd >= 0) {
        ssize_t s = sendto(lfd, payload, rec->payload_len,
#ifdef MSG_NOSIGNAL
                           MSG_NOSIGNAL,
#else
                           0,
#endif
                           (struct sockaddr *)&u->client_addr,
                           sizeof(u->client_addr));
        (void)s;
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

static void handle_rx_batch(struct tm_state *m, const uint8_t *buf,
                            size_t len) {
  struct ps5disp_mux_batch_hdr bh;
  int rc = ps5disp_mux_batch_parse(buf, len, &bh, on_mux_record, m);
  if (rc != PS5DISP_MUX_OK) {
    m->frame_errors++;
    add_event(m, "ERROR", "bad mux batch rc=%d len=%zu", rc, len);
    return;
  }
  m->batches_rx++;
  m->total_rx_bytes += (uint64_t)len;
}

static void refresh_telemetry(struct tm_state *m, uint64_t now) {
  m->tel.link_state = m->link_state_str;
  m->tel.usb_speed = m->usb_speed_str;
  m->tel.session_epoch = m->session_epoch;
  m->tel.uptime_s = (double)(now - m->start_ns) / 1e9;
  m->tel.reconnects = m->reconnects;
  m->tel.udc = m->g ? m->g->udc : "sim-usb";
  m->tel.config_link =
      (m->g && m->g->link_name[0]) ? m->g->link_name : (m->link_is_sim ? "sim" : "pending");
  m->tel.wakelock = m->g ? m->g->wakelock_held : 0;
  m->tel.sim_mode = m->link_is_sim;
  m->tel.total_tx_bytes = m->total_tx_bytes;
  m->tel.total_rx_bytes = m->total_rx_bytes;
  m->tel.budget_ms = 20.0;
  ps5disp_lat_summary(&m->rtt_tracker, &m->tel.rtt);
  m->tel.probe_state = m->probe_state;
  m->tel.probe_sent = m->probe_sent;
  m->tel.probe_ok = m->probe_ok;
  m->tel.probe_target = PROBE_TARGET;
  ps5disp_lat_summary(&m->probe_tracker, &m->tel.probe_rtt);
  m->tel.batches_tx = m->batches_tx;
  m->tel.batches_rx = m->batches_rx;
  m->tel.frame_errors = m->frame_errors;
  m->tel.usb_errors = m->usb_errors;
  m->tel.video_drops_backpressure = m->txq.video_drops_backpressure;
  m->tel.zlp_pads = m->txq.zlp_pads;
  m->tel.ps5_connected = m->ps5_connected;
  m->tel.ps5 = m->ps5;

  for (int i = 0; i < HTTP_UI_MAX_PORTS; ++i)
    m->tel.ports[i].active_flows = 0;
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) {
    if (!m->tcp[i].used) continue;
    struct mux_port_stat *ps = find_port_stat(m, 0, m->tcp[i].svc_port);
    if (ps) ps->active_flows++;
  }
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    if (!m->udp[i].used) continue;
    struct mux_port_stat *ps = find_port_stat(m, 1, m->udp[i].svc_port);
    if (ps) ps->active_flows++;
  }

  if (now - m->last_hist_ns >= HIST_INTERVAL_NS) {
    double dt = (double)(now - m->last_hist_ns) / 1e9;
    uint64_t dtx = m->total_tx_bytes >= m->prev_tx_bytes
                       ? (m->total_tx_bytes - m->prev_tx_bytes)
                       : 0;
    uint64_t drx = m->total_rx_bytes >= m->prev_rx_bytes
                       ? (m->total_rx_bytes - m->prev_rx_bytes)
                       : 0;
    uint64_t ddrops = m->txq.video_drops_backpressure >= m->prev_drops
                          ? (m->txq.video_drops_backpressure - m->prev_drops)
                          : 0;
    m->tel.tx_mbps = dt > 0.0 ? (double)dtx * 8.0 / (dt * 1e6) : 0.0;
    m->tel.rx_mbps = dt > 0.0 ? (double)drx * 8.0 / (dt * 1e6) : 0.0;
    if (m->tel.tx_mbps > m->tel.peak_tx_mbps)
      m->tel.peak_tx_mbps = m->tel.tx_mbps;
    if (m->tel.rx_mbps > m->tel.peak_rx_mbps)
      m->tel.peak_rx_mbps = m->tel.rx_mbps;

    struct mux_hist_pt *pt = &m->tel.hist[m->tel.hist_head];
    pt->t_s = (uint32_t)((now - m->start_ns) / 1000000000ull);
    pt->tx_mbps = m->tel.tx_mbps;
    pt->rx_mbps = m->tel.rx_mbps;
    pt->rtt_p95_us = m->tel.rtt.p95_us;
    pt->video_drops = (uint32_t)ddrops;
    if (m->pending_event[0]) {
      snprintf(pt->event, sizeof(pt->event), "%.31s", m->pending_event);
      m->pending_event[0] = '\0';
    } else if (ddrops > 0) {
      snprintf(pt->event, sizeof(pt->event), "drop");
    } else {
      pt->event[0] = '\0';
    }
    m->tel.hist_head = (m->tel.hist_head + 1) % HTTP_UI_HIST_LEN;
    if (m->tel.hist_count < HTTP_UI_HIST_LEN) m->tel.hist_count++;

    m->prev_tx_bytes = m->total_tx_bytes;
    m->prev_rx_bytes = m->total_rx_bytes;
    m->prev_drops = m->txq.video_drops_backpressure;
    m->last_hist_ns = now;
  }
}

static const struct mux_telemetry *cb_get_telemetry(void *ctx) {
  struct tm_state *m = (struct tm_state *)ctx;
  refresh_telemetry(m, mono_ns());
  return &m->tel;
}

static int cb_on_probe(void *ctx) {
  struct tm_state *m = (struct tm_state *)ctx;
  if (!m->connected) return -1;
  ps5disp_lat_reset(&m->probe_tracker);
  m->probe_active = 1;
  m->probe_sent = 0;
  m->probe_ok = 0;
  m->last_probe_tx_ns = 0;
  m->probe_state = "running";
  add_event(m, "INFO", "started 50-packet RTT probe burst");
  return 0;
}

static void cb_on_reset(void *ctx) {
  struct tm_state *m = (struct tm_state *)ctx;
  ps5disp_lat_reset(&m->rtt_tracker);
  ps5disp_lat_reset(&m->probe_tracker);
  m->probe_active = 0;
  m->probe_sent = 0;
  m->probe_ok = 0;
  m->probe_state = "idle";
  m->batches_tx = 0;
  m->batches_rx = 0;
  m->frame_errors = 0;
  m->usb_errors = 0;
  m->total_tx_bytes = 0;
  m->total_rx_bytes = 0;
  m->prev_tx_bytes = 0;
  m->prev_rx_bytes = 0;
  m->prev_drops = m->txq.video_drops_backpressure = 0;
  m->txq.zlp_pads = 0;
  m->tel.tx_mbps = 0.0;
  m->tel.rx_mbps = 0.0;
  m->tel.peak_tx_mbps = 0.0;
  m->tel.peak_rx_mbps = 0.0;
  m->tel.hist_head = 0;
  m->tel.hist_count = 0;
  for (int i = 0; i < HTTP_UI_MAX_PORTS; ++i) {
    m->tel.ports[i].tx_bytes = 0;
    m->tel.ports[i].rx_bytes = 0;
    m->tel.ports[i].tx_pkts = 0;
    m->tel.ports[i].rx_pkts = 0;
  }
  add_event(m, "INFO", "telemetry counters reset by operator");
}

static void cb_on_reconnect(void *ctx) {
  struct tm_state *m = (struct tm_state *)ctx;
  m->force_reconnect = 1;
  add_event(m, "WARN", "operator requested session re-handshake");
}

static void tick_probes(struct tm_state *m, uint64_t now) {
  /* Only send RTT pings after peer mux completes HELLO (prevents queued pre-connect pings from skewing RTT). */
  if (!m->connected || m->peer_epoch == 0) return;
  if (now - m->last_ping_ns >= PING_INTERVAL_NS) {
    send_ping(m, now, 0u);
    m->last_ping_ns = now;
  }
  if (m->probe_active) {
    if (m->probe_sent < PROBE_TARGET &&
        now - m->last_probe_tx_ns >= PROBE_INTERVAL_NS) {
      send_ping(m, now, 1u);
      m->probe_sent++;
      m->last_probe_tx_ns = now;
    } else if (m->probe_sent >= PROBE_TARGET &&
               now - m->last_probe_tx_ns > 2000000000ull) {
      m->probe_active = 0;
      m->probe_state = "done";
      add_event(m, "WARN", "RTT probe timed out: %u/%u replied", m->probe_ok,
                PROBE_TARGET);
    }
  }
}

static void service_local_and_http(struct tm_state *m, int fd0, short ev0,
                                   int fd1, short ev1, int *rev0, int *rev1,
                                   uint64_t now) {
  struct pollfd fds[MAX_POLL_FDS];
  int kind[MAX_POLL_FDS]; /* 0=fd0, 1=fd1, 2=sig, 3=tcpl, 4=udpl, 5=tcp, 6=http */
  int idx[MAX_POLL_FDS];
  int nfds = 0;
  *rev0 = 0;
  *rev1 = 0;

  if (fd0 >= 0) {
    fds[nfds].fd = fd0;
    fds[nfds].events = ev0;
    fds[nfds].revents = 0;
    kind[nfds] = 0;
    idx[nfds] = 0;
    nfds++;
  }
  if (fd1 >= 0) {
    fds[nfds].fd = fd1;
    fds[nfds].events = ev1;
    fds[nfds].revents = 0;
    kind[nfds] = 1;
    idx[nfds] = 0;
    nfds++;
  }
  if (g_sigpipe[0] >= 0) {
    fds[nfds].fd = g_sigpipe[0];
    fds[nfds].events = POLLIN;
    fds[nfds].revents = 0;
    kind[nfds] = 2;
    idx[nfds] = 0;
    nfds++;
  }

  for (int i = 0; i < PS5DISP_NUM_TCP_PORTS && nfds < MAX_POLL_FDS; ++i) {
    if (m->tcp_listeners[i] < 0) continue;
    fds[nfds].fd = m->tcp_listeners[i];
    fds[nfds].events = POLLIN;
    fds[nfds].revents = 0;
    kind[nfds] = 3;
    idx[nfds] = i;
    nfds++;
  }
  for (int i = 0; i < PS5DISP_NUM_UDP_PORTS && nfds < MAX_POLL_FDS; ++i) {
    if (m->udp_listeners[i] < 0) continue;
    fds[nfds].fd = m->udp_listeners[i];
    fds[nfds].events = POLLIN;
    fds[nfds].revents = 0;
    kind[nfds] = 4;
    idx[nfds] = i;
    nfds++;
  }

  int tcp_space = ps5disp_mux_txq_lane_space(&m->txq, MUX_LANE_TCP);
  for (int i = 0; i < MAX_TCP_FLOWS && nfds < MAX_POLL_FDS; ++i) {
    struct tcp_flow *f = &m->tcp[i];
    if (!f->used || f->fd < 0) continue;
    short ev = 0;
    if (m->connected && f->open_ok && !f->local_fin && f->send_win > 0 &&
        tcp_space > 0)
      ev |= POLLIN;
    if (f->tx_off < f->tx_len) ev |= POLLOUT;
    if (!ev) continue;
    fds[nfds].fd = f->fd;
    fds[nfds].events = ev;
    fds[nfds].revents = 0;
    kind[nfds] = 5;
    idx[nfds] = i;
    nfds++;
  }

  int http_start = nfds;
  int http_cnt = 0;
  if (m->http.listen_fd >= 0) {
    http_cnt = http_ui_fill_pollfds(&m->http, fds + nfds, MAX_POLL_FDS - nfds);
    for (int i = 0; i < http_cnt; ++i) {
      kind[nfds + i] = 6;
      idx[nfds + i] = i;
    }
    nfds += http_cnt;
  }

  int timeout = (!ps5disp_mux_txq_empty(&m->txq) || m->probe_active) ? 0 : 1;
  int pr = poll(fds, (nfds_t)nfds, timeout);
  if (pr < 0) return;

  if (http_cnt > 0) {
    http_ui_service(&m->http, fds, http_start, http_cnt, now);
  }

  uint8_t io_buf[PS5DISP_MUX_MAX_RECORD_PAYLOAD];
  for (int k = 0; k < http_start; ++k) {
    if (!fds[k].revents) continue;
    if (kind[k] == 0) {
      *rev0 = fds[k].revents;
    } else if (kind[k] == 1) {
      *rev1 = fds[k].revents;
    } else if (kind[k] == 2) {
      uint8_t drain[16];
      while (read(g_sigpipe[0], drain, sizeof(drain)) > 0) {
      }
    } else if (kind[k] == 3) {
      int li = idx[k];
      uint16_t svc_port = ps5disp_tcp_ports[li];
      for (;;) {
        int cfd = accept(m->tcp_listeners[li], NULL, NULL);
        if (cfd < 0) break;
        if (!m->connected) {
          close(cfd);
          continue;
        }
        int slot = -1;
        for (int i = 0; i < MAX_TCP_FLOWS; ++i) {
          if (!m->tcp[i].used) {
            slot = i;
            break;
          }
        }
        if (slot < 0) {
          close(cfd);
          continue;
        }
        set_nonblock(cfd);
        int one = 1;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct tcp_flow *f = &m->tcp[slot];
        memset(f, 0, sizeof(*f));
        f->used = 1;
        f->fd = cfd;
        f->flow_id = ++m->next_flow_id;
        if (!f->flow_id) f->flow_id = ++m->next_flow_id;
        f->svc_port = svc_port;
        f->send_win = PS5DISP_MUX_TCP_INIT_WIN;
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_OPEN, MUX_LANE_CTRL, svc_port,
                             f->flow_id, PS5DISP_MUX_TCP_INIT_WIN, NULL, 0);
      }
    } else if (kind[k] == 4) {
      int li = idx[k];
      uint16_t svc_port = ps5disp_udp_ports[li];
      uint8_t lane = ps5disp_mux_udp_lane(svc_port);
      for (int burst = 0; burst < 32; ++burst) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof(cli);
        ssize_t n = recvfrom(m->udp_listeners[li], io_buf, sizeof(io_buf), 0,
                             (struct sockaddr *)&cli, &clen);
        if (n <= 0) break;
        if (!m->connected) continue;
        struct udp_flow *u =
            find_or_alloc_udp_by_addr(m, svc_port, li, &cli, now);
        if (ps5disp_mux_txq_push(&m->txq, MUX_OP_UDP_DATA, lane, svc_port,
                                 u->flow_id, 0, io_buf, (uint32_t)n) == 0) {
          struct mux_port_stat *ps = find_port_stat(m, 1, svc_port);
          if (ps) {
            ps->tx_bytes += (uint64_t)n;
            ps->tx_pkts++;
          }
        }
      }
    } else if (kind[k] == 5) {
      struct tcp_flow *f = &m->tcp[idx[k]];
      if (!f->used) continue;
      if (fds[k].revents & POLLOUT) tcp_flow_flush_tx(m, f);
      if (f->used && (fds[k].revents & (POLLIN | POLLHUP | POLLERR)) &&
          m->connected && f->open_ok && !f->local_fin) {
        if (f->send_win > 0 &&
            ps5disp_mux_txq_lane_space(&m->txq, MUX_LANE_TCP) > 0) {
          size_t maxr = TCP_READ_CHUNK;
          if (f->send_win < maxr) maxr = f->send_win;
          ssize_t n = recv(f->fd, io_buf, maxr, 0);
          if (n > 0) {
            if (ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_DATA, MUX_LANE_TCP,
                                     f->svc_port, f->flow_id, 0, io_buf,
                                     (uint32_t)n) == 0) {
              f->send_win -= (uint32_t)n;
              struct mux_port_stat *ps = find_port_stat(m, 0, f->svc_port);
              if (ps) {
                ps->tx_bytes += (uint64_t)n;
                ps->tx_pkts++;
              }
            }
          } else if (n == 0) {
            f->local_fin = 1;
            ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_FIN, MUX_LANE_CTRL,
                                 f->svc_port, f->flow_id, 0, NULL, 0);
            if (f->fin_shutdown_done) tcp_flow_close(f);
          } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL,
                                 f->svc_port, f->flow_id, 0, NULL, 0);
            tcp_flow_close(f);
          }
        }
      }
    }
  }

  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    if (m->udp[i].used && now - m->udp[i].last_active_ns > UDP_IDLE_NS)
      m->udp[i].used = 0;
  }
}

static void run_sim_loop(struct tm_state *m) {
  uint8_t *rx_buf = malloc(PS5DISP_MUX_XFER_SIZE);
  uint8_t *tx_buf = malloc(PS5DISP_MUX_XFER_SIZE);
  if (!rx_buf || !tx_buf) {
    free(rx_buf);
    free(tx_buf);
    return;
  }

  struct ps5disp_sim_wire wire;
  ps5disp_sim_wire_init(&wire, -1);
  uint64_t last_try_ns = 0;
  m->link_state_str = "waiting";
  m->usb_speed_str = "high";
  int had_first = 0;

  while (!g_stop) {
    uint64_t now = mono_ns();
    if (wire.closed && now - last_try_ns >= 150000000ull) {
      last_try_ns = now;
      int fd = ps5disp_sim_connect(m->opt->sim_usb);
      if (fd >= 0) {
        ps5disp_sim_wire_init(&wire, fd);
        m->session_epoch++;
        if (!m->session_epoch) m->session_epoch = 1;
        m->peer_epoch = 0;
        m->connected = 1;
        m->last_rx_ns = now;
        m->last_ping_ns = 0;
        m->link_state_str = "connected";
        close_all_flows(m);
        if (had_first) {
          m->reconnects++;
          set_pending_event(m, "reconnect");
          add_event(m, "INFO", "sim-usb reconnected epoch=%u",
                    m->session_epoch);
        } else {
          had_first = 1;
          set_pending_event(m, "connected");
          add_event(m, "INFO", "sim-usb connected epoch=%u", m->session_epoch);
        }
        send_hello(m);
      }
    }

    if (m->force_reconnect) {
      m->force_reconnect = 0;
      ps5disp_sim_wire_close(&wire);
      close_all_flows(m);
      m->connected = 0;
      m->ps5_connected = 0;
      m->link_state_str = "reconnecting";
      set_pending_event(m, "reconnect");
      last_try_ns = 0;
    }

    if (!wire.closed) {
      tick_probes(m, now);
      if (ps5disp_sim_wire_want_write(&wire)) {
        if (ps5disp_sim_wire_flush(&wire) < 0) goto dropped;
      }
      for (int tb = 0; tb < 2 && !ps5disp_sim_wire_want_write(&wire) &&
                       !ps5disp_mux_txq_empty(&m->txq);
           ++tb) {
        size_t wlen =
            ps5disp_mux_txq_pack_batch(&m->txq, tx_buf, PS5DISP_MUX_XFER_SIZE);
        if (!wlen) break;
        int sr = ps5disp_sim_wire_send(&wire, tx_buf, (uint32_t)wlen);
        if (sr < 0) goto dropped;
        m->batches_tx++;
        m->total_tx_bytes += (uint64_t)wlen;
        if (sr == 0) break;
      }
    }

    refresh_telemetry(m, now);
    int rev0 = 0, rev1 = 0;
    short ev0 = wire.closed
                    ? 0
                    : (POLLIN | (ps5disp_sim_wire_want_write(&wire) ? POLLOUT : 0));
    service_local_and_http(m, wire.closed ? -1 : wire.fd, ev0, -1, 0, &rev0,
                           &rev1, mono_ns());

    if (!wire.closed && (rev0 & POLLOUT)) {
      if (ps5disp_sim_wire_flush(&wire) < 0) goto dropped;
    }
    if (!wire.closed && (rev0 & (POLLIN | POLLHUP | POLLERR))) {
      for (;;) {
        int n = ps5disp_sim_wire_recv(&wire, rx_buf, PS5DISP_MUX_XFER_SIZE);
        if (n == 0) break;
        if (n < 0) goto dropped;
        handle_rx_batch(m, rx_buf, (size_t)n);
      }
    }
    continue;

  dropped:
    ps5disp_sim_wire_close(&wire);
    close_all_flows(m);
    m->connected = 0;
    m->ps5_connected = 0;
    m->link_state_str = "reconnecting";
    set_pending_event(m, "disconnect");
    add_event(m, "WARN", "sim-usb link lost; auto-reconnecting");
    last_try_ns = mono_ns();
  }

  ps5disp_sim_wire_close(&wire);
  free(rx_buf);
  free(tx_buf);
}

static int open_ep(const struct ffs_gadget *g, const char *name, int flags) {
  char path[512];
  int n = snprintf(path, sizeof(path), "%s/%s", g->mountpoint, name);
  if (n < 0 || (size_t)n >= sizeof(path)) return -1;
  return open(path, flags | O_CLOEXEC);
}

static int start_http_if_enabled(struct tm_state *m) {
  if (m->opt->no_http) return 0;
  struct http_ui_callbacks cb = {
      .ctx = m,
      .get_telemetry = cb_get_telemetry,
      .on_probe = cb_on_probe,
      .on_reset = cb_on_reset,
      .on_reconnect = cb_on_reconnect,
  };
  if (http_ui_start(&m->http, m->opt->http_bind, (uint16_t)m->opt->http_port,
                    m->opt->ui_dir, &cb) != 0) {
    LOG("HTTP UI bind %s:%d failed: %s", m->opt->http_bind, m->opt->http_port,
        strerror(errno));
    return -1;
  }
  LOG("operator console ready at http://%s:%d", m->opt->http_bind,
      m->opt->http_port);
  return 0;
}

static int run_ffs_worker(void *vctx, int notify_fd) {
  struct tm_state *m = (struct tm_state *)vctx;
  make_signal_pipe();

  if (open_listeners(m) != 0) {
    close_listeners(m);
    close_signal_pipe();
    return 1;
  }
  start_http_if_enabled(m);

  const char mark = 'M';
  ssize_t wn = write(notify_fd, &mark, 1);
  (void)wn;

  int ep0 = ffs_gadget_prepare(m->g);
  if (ep0 < 0) {
    LOG("gadget prepare failed");
    http_ui_stop(&m->http);
    close_listeners(m);
    close_signal_pipe();
    return 1;
  }
  if (ffs_gadget_write_descriptors(ep0) != 0) {
    close(ep0);
    http_ui_stop(&m->http);
    close_listeners(m);
    close_signal_pipe();
    return 1;
  }
  int fl = fcntl(ep0, F_GETFL, 0);
  if (fl >= 0) fcntl(ep0, F_SETFL, fl | O_NONBLOCK);

  int ep_out = open_ep(m->g, "ep1", O_RDONLY);
  int ep_in = open_ep(m->g, "ep2", O_WRONLY);
  if (ep_out < 0 || ep_in < 0) {
    LOG("open ep1/ep2 failed: %s", strerror(errno));
    if (ep_out >= 0) close(ep_out);
    if (ep_in >= 0) close(ep_in);
    close(ep0);
    http_ui_stop(&m->http);
    close_listeners(m);
    close_signal_pipe();
    return 1;
  }

  struct ffs_aio aio;
  if (ffs_aio_init(&aio, ep_out, ep_in, MUX_RX_SLOTS, MUX_TX_SLOTS,
                   PS5DISP_MUX_XFER_SIZE) != 0) {
    close(ep_in);
    close(ep_out);
    close(ep0);
    http_ui_stop(&m->http);
    close_listeners(m);
    close_signal_pipe();
    return 1;
  }

  if (ffs_gadget_link_and_bind(m->g) != 0) {
    ffs_aio_destroy(&aio);
    close(ep_in);
    close(ep_out);
    close(ep0);
    http_ui_stop(&m->http);
    close_listeners(m);
    close_signal_pipe();
    return 1;
  }

  m->link_state_str = "waiting";
  m->usb_speed_str = "high";
  add_event(m, "INFO", "FunctionFS bound on %s (%s)", m->g->udc,
            m->g->link_name);

  struct ffs_ep0_state ep0_st;
  memset(&ep0_st, 0, sizeof(ep0_st));
  int rx_armed = 0;
  uint64_t last_rebind_ns = mono_ns();
  int rebind_tries = 0;

  while (!g_stop) {
    uint64_t now = mono_ns();
    if (m->force_reconnect) {
      m->force_reconnect = 0;
      close_all_flows(m);
      m->session_epoch++;
      if (!m->session_epoch) m->session_epoch = 1;
      m->peer_epoch = 0;
      set_pending_event(m, "reconnect");
      if (m->connected) send_hello(m);
    }

    if (m->connected) {
      tick_probes(m, now);
      while (!ps5disp_mux_txq_empty(&m->txq)) {
        int tslot = ffs_aio_find_free_tx(&aio);
        if (tslot < 0) break;
        size_t wlen = ps5disp_mux_txq_pack_batch(
            &m->txq, aio.tx[tslot].buf, PS5DISP_MUX_XFER_SIZE);
        if (!wlen) break;
        if (ffs_aio_submit_tx(&aio, tslot, NULL, wlen) != 0) {
          m->usb_errors++;
          break;
        }
        m->batches_tx++;
        m->total_tx_bytes += (uint64_t)wlen;
      }
    }

    refresh_telemetry(m, now);
    int rev0 = 0, rev1 = 0;
    service_local_and_http(m, ep0, POLLIN, aio.efd, POLLIN, &rev0, &rev1, now);

    if (rev0 & (POLLIN | POLLERR | POLLHUP)) {
      int prev_enabled = ep0_st.enabled;
      if (ffs_ep0_drain(ep0, &ep0_st, m->opt->quiet) < 0) {
        m->usb_errors++;
        break;
      }
      if (ep0_st.enabled && !rx_armed) {
        if (ffs_aio_arm_rx(&aio) == 0) {
          rx_armed = 1;
          m->connected = 1;
          m->session_epoch++;
          if (!m->session_epoch) m->session_epoch = 1;
          m->peer_epoch = 0;
          m->link_state_str = "connected";
          if (ep0_st.enable_count > 1) m->reconnects++;
          set_pending_event(m, "connected");
          add_event(m, "INFO", "USB host enabled interface (epoch=%u)",
                    m->session_epoch);
          send_hello(m);
        }
      } else if (!ep0_st.enabled && prev_enabled && rx_armed) {
        ffs_aio_cancel_all(&aio);
        close_all_flows(m);
        rx_armed = 0;
        m->connected = 0;
        m->ps5_connected = 0;
        m->link_state_str = "disabled";
        set_pending_event(m, "disconnect");
        add_event(m, "WARN", "USB interface disabled; waiting for host");
      }
    }
    if (!ep0_st.enabled && ep0_st.unbound && rebind_tries < 6 &&
        now - last_rebind_ns >= 500000000ull) {
      if (ffs_gadget_rebind_if_empty(m->g) == 0) {
        rebind_tries++;
        add_event(m, "WARN", "UDC cleared externally; rebound %s", m->g->udc);
      }
      last_rebind_ns = now;
    }

    if (rev1 & POLLIN) {
      struct ffs_aio_event evs[FFS_AIO_MAX_SLOTS * 2];
      int n = ffs_aio_reap(&aio, evs, FFS_AIO_MAX_SLOTS * 2);
      for (int i = 0; i < n; ++i) {
        if (evs[i].is_tx) {
          if (evs[i].res < 0 && evs[i].res != -ESHUTDOWN &&
              evs[i].res != -ECANCELED) {
            m->usb_errors++;
            add_event(m, "ERROR", "AIO TX error %lld", (long long)evs[i].res);
          }
          continue;
        }
        if (evs[i].res < 0) {
          if (evs[i].res != -ESHUTDOWN && evs[i].res != -ECANCELED &&
              evs[i].res != -ECONNRESET) {
            m->usb_errors++;
            add_event(m, "ERROR", "AIO RX error %lld", (long long)evs[i].res);
          }
          continue;
        }
        if (evs[i].res > 0) handle_rx_batch(m, evs[i].rx_data, (size_t)evs[i].res);
        if (rx_armed && ep0_st.enabled) {
          if (ffs_aio_rearm_rx_slot(&aio, evs[i].slot) != 0) m->usb_errors++;
        }
      }
    }
  }

  close_all_flows(m);
  ffs_aio_destroy(&aio);
  close(ep_in);
  close(ep_out);
  close(ep0);
  http_ui_stop(&m->http);
  close_listeners(m);
  close_signal_pipe();
  return 0;
}

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s [--listen-host IP] [--port-offset N] [--http-bind IP]\n"
          "          [--http-port N] [--ui-dir DIR] [--no-http]\n"
          "          [--root PATH] [--service NAME] [--udc NAME]\n"
          "          [--sim-usb SOCK] [--no-gadget] [--quiet]\n",
          argv0);
}

int main(int argc, char **argv) {
  struct options opt;
  memset(&opt, 0, sizeof(opt));
  opt.root = PS5DISP_GADGET_ROOT;
  opt.service = PS5DISP_HAL_SERVICE;
  opt.listen_host = "127.0.0.1";
  opt.http_bind = "127.0.0.1";
  opt.http_port = (int)PS5DISP_MUX_DEFAULT_HTTP_PORT;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--listen-host") && i + 1 < argc) {
      opt.listen_host = argv[++i];
    } else if (!strcmp(argv[i], "--port-offset") && i + 1 < argc) {
      opt.port_offset = (int)strtol(argv[++i], NULL, 10);
    } else if (!strcmp(argv[i], "--http-bind") && i + 1 < argc) {
      opt.http_bind = argv[++i];
    } else if (!strcmp(argv[i], "--http-port") && i + 1 < argc) {
      opt.http_port = (int)strtol(argv[++i], NULL, 10);
    } else if (!strcmp(argv[i], "--ui-dir") && i + 1 < argc) {
      opt.ui_dir = argv[++i];
    } else if (!strcmp(argv[i], "--no-http")) {
      opt.no_http = 1;
    } else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
      opt.root = argv[++i];
    } else if (!strcmp(argv[i], "--service") && i + 1 < argc) {
      opt.service = argv[++i];
    } else if (!strcmp(argv[i], "--udc") && i + 1 < argc) {
      opt.udc = argv[++i];
    } else if (!strcmp(argv[i], "--sim-usb") && i + 1 < argc) {
      opt.sim_usb = argv[++i];
    } else if (!strcmp(argv[i], "--no-gadget")) {
      opt.no_gadget = 1;
    } else if (!strcmp(argv[i], "--quiet")) {
      opt.quiet = 1;
    } else {
      usage(argv[0]);
      return 2;
    }
  }

  signal(SIGPIPE, SIG_IGN);

  struct tm_state m;
  memset(&m, 0, sizeof(m));
  m.opt = &opt;
  m.http.listen_fd = -1;
  m.link_state_str = "waiting";
  m.usb_speed_str = "unknown";
  m.probe_state = "idle";
  m.mono_base_ns = mono_ns();
  m.start_ns = m.mono_base_ns;
  m.last_hist_ns = m.mono_base_ns;
  struct timespec rt;
  clock_gettime(CLOCK_REALTIME, &rt);
  m.wall_epoch_base_ms =
      (uint64_t)rt.tv_sec * 1000ull + (uint64_t)rt.tv_nsec / 1000000ull;

  if (inet_pton(AF_INET, opt.listen_host, &m.listen_addr) != 1) {
    LOG("invalid --listen-host %s", opt.listen_host);
    return 2;
  }
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) m.tcp[i].fd = -1;
  if (ps5disp_mux_txq_init(&m.txq) != 0) {
    LOG("txq init failed");
    return 1;
  }
  init_port_metadata(&m);
  ps5disp_lat_reset(&m.rtt_tracker);
  ps5disp_lat_reset(&m.probe_tracker);

  if (opt.no_gadget) {
    if (!opt.sim_usb) {
      LOG("--no-gadget requires --sim-usb");
      ps5disp_mux_txq_destroy(&m.txq);
      return 2;
    }
    m.link_is_sim = 1;
    make_signal_pipe();
    if (open_listeners(&m) != 0) {
      close_listeners(&m);
      close_signal_pipe();
      ps5disp_mux_txq_destroy(&m.txq);
      return 1;
    }
    start_http_if_enabled(&m);
    add_event(&m, "INFO", "tablet_usb_mux started in sim-usb mode");
    run_sim_loop(&m);
    close_all_flows(&m);
    http_ui_stop(&m.http);
    close_listeners(&m);
    close_signal_pipe();
    ps5disp_mux_txq_destroy(&m.txq);
    return 0;
  }

  struct ffs_gadget g;
  memset(&g, 0, sizeof(g));
  if (opt.udc) ffs_gadget_set_udc_override(&g, opt.udc);
  if (ffs_gadget_snapshot(&g, opt.root, opt.service) != 0) {
    LOG("gadget snapshot failed");
    ps5disp_mux_txq_destroy(&m.txq);
    return 1;
  }
  m.g = &g;
  int rc = ffs_gadget_run_with_guardian(&g, run_ffs_worker, &m);
  ps5disp_mux_txq_destroy(&m.txq);
  return rc;
}
