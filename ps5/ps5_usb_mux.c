#include "ps5_usb.h"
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
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#if !defined(PS5DISP_HOST_SIM)
#include <ifaddrs.h>
#include <net/if.h>
#endif

#define LOG(fmt, ...) fprintf(stderr, "ps5-usb-mux: " fmt "\n", ##__VA_ARGS__)

#define MAX_TCP_FLOWS 32
#define MAX_UDP_FLOWS 64
#define TCP_READ_CHUNK 16384
#define MUX_OUT_SLOTS 4
#define MUX_IN_SLOTS 4
#define MUX_USB_TIMEOUT_MS 2000u
#define PEER_TIMEOUT_NS 3000000000ull
#define STATS_INTERVAL_NS 500000000ull
#define UDP_IDLE_NS 60000000000ull
#define PS5_MUX_PIDFILE "/data/ps5disp_mux.pid"

struct options {
  const char *target_host;
  const char *dev_path;
  const char *sim_usb;
  int port_offset;
  int quiet;
};

struct tcp_flow {
  int used;
  int fd;
  uint32_t flow_id;
  uint16_t svc_port;
  int connecting;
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
  int fd;
  uint32_t flow_id;
  uint16_t svc_port;
  uint64_t last_active_ns;
};

struct mux_state {
  const struct options *opt;
  struct in_addr target_addr;
  struct ps5disp_mux_txq txq;
  struct tcp_flow tcp[MAX_TCP_FLOWS];
  struct udp_flow udp[MAX_UDP_FLOWS];
  uint32_t session_epoch;
  uint32_t peer_epoch;
  int connected;
  uint64_t last_rx_ns;
  uint64_t last_stats_ns;
  uint64_t tx_bytes;
  uint64_t rx_bytes;
  uint32_t usb_errors;
  uint32_t usb_speed;
  uint64_t bad_batches;
  int need_reset;
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static void tcp_flow_close(struct tcp_flow *f) {
  if (!f->used) return;
  if (f->fd >= 0) close(f->fd);
  free(f->tx_buf);
  memset(f, 0, sizeof(*f));
  f->fd = -1;
}

static void udp_flow_close(struct udp_flow *u) {
  if (!u->used) return;
  if (u->fd >= 0) close(u->fd);
  memset(u, 0, sizeof(*u));
  u->fd = -1;
}

static void close_all_flows(struct mux_state *m) {
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) tcp_flow_close(&m->tcp[i]);
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) udp_flow_close(&m->udp[i]);
  ps5disp_mux_txq_clear(&m->txq);
}

static int is_allowed_tcp_port(uint16_t port) {
  for (int i = 0; i < PS5DISP_NUM_TCP_PORTS; ++i) {
    if (ps5disp_tcp_ports[i] == port) return 1;
  }
  return 0;
}

static int is_allowed_udp_port(uint16_t port) {
  for (int i = 0; i < PS5DISP_NUM_UDP_PORTS; ++i) {
    if (ps5disp_udp_ports[i] == port) return 1;
  }
  return 0;
}

static struct tcp_flow *find_tcp(struct mux_state *m, uint32_t flow_id) {
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) {
    if (m->tcp[i].used && m->tcp[i].flow_id == flow_id) return &m->tcp[i];
  }
  return NULL;
}

static struct tcp_flow *alloc_tcp(struct mux_state *m) {
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) {
    if (!m->tcp[i].used) return &m->tcp[i];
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

static void tcp_flow_flush_tx(struct mux_state *m, struct tcp_flow *f) {
  while (f->used && f->fd >= 0 && !f->connecting && f->tx_off < f->tx_len) {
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

static struct udp_flow *get_or_open_udp(struct mux_state *m, uint16_t svc_port,
                                        uint32_t flow_id, uint64_t now) {
  int free_idx = -1;
  int oldest_idx = 0;
  uint64_t oldest_ns = UINT64_MAX;
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    if (m->udp[i].used && m->udp[i].svc_port == svc_port &&
        m->udp[i].flow_id == flow_id) {
      m->udp[i].last_active_ns = now;
      return &m->udp[i];
    }
    if (!m->udp[i].used && free_idx < 0) free_idx = i;
    if (m->udp[i].used && m->udp[i].last_active_ns < oldest_ns) {
      oldest_ns = m->udp[i].last_active_ns;
      oldest_idx = i;
    }
  }
  int idx = free_idx >= 0 ? free_idx : oldest_idx;
  if (m->udp[idx].used) udp_flow_close(&m->udp[idx]);

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return NULL;
  set_nonblock(fd);
  int buf_sz = 2 * 1024 * 1024;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));

  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_addr = m->target_addr;
  dst.sin_port = htons((uint16_t)(svc_port + m->opt->port_offset));
  if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) != 0) {
    close(fd);
    return NULL;
  }

  m->udp[idx].used = 1;
  m->udp[idx].fd = fd;
  m->udp[idx].flow_id = flow_id;
  m->udp[idx].svc_port = svc_port;
  m->udp[idx].last_active_ns = now;
  return &m->udp[idx];
}

static void send_hello(struct mux_state *m) {
  uint8_t pl[8];
  ps5disp_putle32(pl, m->session_epoch);
  ps5disp_putle32(pl + 4, m->usb_speed);
  ps5disp_mux_txq_push(&m->txq, MUX_OP_HELLO, MUX_LANE_CTRL, 0, 0,
                       m->session_epoch, pl, sizeof(pl));
}

static void send_stats(struct mux_state *m) {
  struct ps5disp_peer_stats st;
  memset(&st, 0, sizeof(st));
  st.tx_bytes = m->tx_bytes;
  st.rx_bytes = m->rx_bytes;
  st.usb_errors = m->usb_errors;
  st.video_drops = (uint32_t)m->txq.video_drops_backpressure;
  for (int i = 0; i < MAX_TCP_FLOWS; ++i)
    if (m->tcp[i].used) st.active_tcp++;
  for (int i = 0; i < MAX_UDP_FLOWS; ++i)
    if (m->udp[i].used) st.active_udp++;
  st.usb_speed = m->usb_speed;
  uint8_t pl[PS5DISP_PEER_STATS_SIZE];
  ps5disp_peer_stats_encode(pl, &st);
  ps5disp_mux_txq_push(&m->txq, MUX_OP_STATS, MUX_LANE_CTRL, 0, 0, 0, pl,
                       sizeof(pl));
}

static int on_mux_record(const struct ps5disp_mux_rec_hdr *rec,
                         const uint8_t *payload, void *ctx) {
  struct mux_state *m = (struct mux_state *)ctx;
  uint64_t now = mono_ns();
  m->last_rx_ns = now;

  switch (rec->op) {
    case MUX_OP_HELLO:
      if (m->peer_epoch != rec->aux) {
        if (!m->opt->quiet)
          LOG("peer HELLO epoch=%u (was %u); resetting flows", rec->aux,
              m->peer_epoch);
        close_all_flows(m);
        m->peer_epoch = rec->aux;
        m->connected = 1;
        send_hello(m);
      } else if (!m->connected) {
        m->connected = 1;
        send_hello(m);
      }
      break;
    case MUX_OP_PING:
      ps5disp_mux_txq_push(&m->txq, MUX_OP_PONG, MUX_LANE_CTRL, rec->port,
                           rec->flow_id, rec->aux, payload, rec->payload_len);
      break;
    case MUX_OP_PONG:
    case MUX_OP_STATS:
      break;
    case MUX_OP_TCP_OPEN: {
      if (!is_allowed_tcp_port(rec->port)) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, rec->port,
                             rec->flow_id, 0, NULL, 0);
        break;
      }
      struct tcp_flow *old = find_tcp(m, rec->flow_id);
      if (old) tcp_flow_close(old);
      struct tcp_flow *f = alloc_tcp(m);
      if (!f) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, rec->port,
                             rec->flow_id, 0, NULL, 0);
        break;
      }
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      if (fd < 0) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, rec->port,
                             rec->flow_id, 0, NULL, 0);
        break;
      }
      set_nonblock(fd);
      int one = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      struct sockaddr_in dst;
      memset(&dst, 0, sizeof(dst));
      dst.sin_family = AF_INET;
      dst.sin_addr = m->target_addr;
      dst.sin_port = htons((uint16_t)(rec->port + m->opt->port_offset));
      int cr = connect(fd, (struct sockaddr *)&dst, sizeof(dst));
      if (cr < 0 && errno != EINPROGRESS) {
        close(fd);
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL, rec->port,
                             rec->flow_id, 0, NULL, 0);
        break;
      }
      memset(f, 0, sizeof(*f));
      f->used = 1;
      f->fd = fd;
      f->flow_id = rec->flow_id;
      f->svc_port = rec->port;
      f->connecting = (cr < 0);
      f->send_win = rec->aux ? rec->aux : PS5DISP_MUX_TCP_INIT_WIN;
      if (!f->connecting) {
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_OPEN_OK, MUX_LANE_CTRL,
                             f->svc_port, f->flow_id, PS5DISP_MUX_TCP_INIT_WIN,
                             NULL, 0);
      }
      break;
    }
    case MUX_OP_TCP_DATA: {
      struct tcp_flow *f = find_tcp(m, rec->flow_id);
      if (!f) break;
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
      if (!is_allowed_udp_port(rec->port) || rec->payload_len == 0) break;
      struct udp_flow *u = get_or_open_udp(m, rec->port, rec->flow_id, now);
      if (!u) break;
      ssize_t s = send(u->fd, payload, rec->payload_len,
#ifdef MSG_NOSIGNAL
                       MSG_NOSIGNAL
#else
                       0
#endif
      );
      (void)s;
      break;
    }
    default:
      break;
  }
  return 0;
}

static void handle_rx_batch(struct mux_state *m, const uint8_t *buf,
                            size_t len) {
  struct ps5disp_mux_batch_hdr bh;
  int rc = ps5disp_mux_batch_parse(buf, len, &bh, on_mux_record, m);
  if (rc != PS5DISP_MUX_OK) {
    m->bad_batches++;
    return;
  }
  m->rx_bytes += (uint64_t)len;
}

static void service_sockets_poll(struct mux_state *m, int usb_fd,
                                 short usb_events, uint64_t now) {
  struct pollfd fds[1 + MAX_TCP_FLOWS + MAX_UDP_FLOWS];
  int map_kind[1 + MAX_TCP_FLOWS + MAX_UDP_FLOWS]; /* 0=usb, 1=tcp, 2=udp */
  int map_idx[1 + MAX_TCP_FLOWS + MAX_UDP_FLOWS];
  nfds_t nfds = 0;

  fds[nfds].fd = usb_fd;
  fds[nfds].events = usb_events;
  fds[nfds].revents = 0;
  map_kind[nfds] = 0;
  map_idx[nfds] = 0;
  nfds++;

  int tcp_space = ps5disp_mux_txq_lane_space(&m->txq, MUX_LANE_TCP);
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) {
    struct tcp_flow *f = &m->tcp[i];
    if (!f->used || f->fd < 0) continue;
    short ev = 0;
    if (f->connecting) {
      ev = POLLOUT;
    } else {
      if (!f->local_fin && f->send_win > 0 && tcp_space > 0) ev |= POLLIN;
      if (f->tx_off < f->tx_len) ev |= POLLOUT;
    }
    if (!ev) continue;
    fds[nfds].fd = f->fd;
    fds[nfds].events = ev;
    fds[nfds].revents = 0;
    map_kind[nfds] = 1;
    map_idx[nfds] = i;
    nfds++;
  }

  for (int i = 0; i < MAX_UDP_FLOWS; ++i) {
    struct udp_flow *u = &m->udp[i];
    if (!u->used || u->fd < 0) continue;
    if (now - u->last_active_ns > UDP_IDLE_NS) {
      udp_flow_close(u);
      continue;
    }
    fds[nfds].fd = u->fd;
    fds[nfds].events = POLLIN;
    fds[nfds].revents = 0;
    map_kind[nfds] = 2;
    map_idx[nfds] = i;
    nfds++;
  }

  int timeout = ps5disp_mux_txq_empty(&m->txq) ? 1 : 0;
  int pr = poll(fds, nfds, timeout);
  if (pr <= 0) return;

  uint8_t io_buf[PS5DISP_MUX_MAX_RECORD_PAYLOAD];
  for (nfds_t k = 1; k < nfds; ++k) {
    if (!fds[k].revents) continue;
    if (map_kind[k] == 1) {
      struct tcp_flow *f = &m->tcp[map_idx[k]];
      if (!f->used) continue;
      if (f->connecting && (fds[k].revents & (POLLOUT | POLLERR | POLLHUP))) {
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(f->fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 ||
            err != 0) {
          ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_RST, MUX_LANE_CTRL,
                               f->svc_port, f->flow_id, 0, NULL, 0);
          tcp_flow_close(f);
          continue;
        }
        f->connecting = 0;
        ps5disp_mux_txq_push(&m->txq, MUX_OP_TCP_OPEN_OK, MUX_LANE_CTRL,
                             f->svc_port, f->flow_id, PS5DISP_MUX_TCP_INIT_WIN,
                             NULL, 0);
      }
      if (f->used && (fds[k].revents & POLLOUT)) {
        tcp_flow_flush_tx(m, f);
      }
      if (f->used && (fds[k].revents & (POLLIN | POLLHUP | POLLERR)) &&
          !f->local_fin) {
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
    } else if (map_kind[k] == 2) {
      struct udp_flow *u = &m->udp[map_idx[k]];
      if (!u->used) continue;
      uint8_t lane = ps5disp_mux_udp_lane(u->svc_port);
      for (int burst = 0; burst < 64; ++burst) {
        ssize_t n = recv(u->fd, io_buf, sizeof(io_buf), 0);
        if (n <= 0) break;
        u->last_active_ns = now;
        ps5disp_mux_txq_push(&m->txq, MUX_OP_UDP_DATA, lane, u->svc_port,
                             u->flow_id, 0, io_buf, (uint32_t)n);
      }
    }
  }
}

#if defined(PS5DISP_HOST_SIM)
static void run_sim_mux(struct mux_state *m) {
  uint8_t *rx_buf = malloc(PS5DISP_MUX_XFER_SIZE);
  uint8_t *tx_buf = malloc(PS5DISP_MUX_XFER_SIZE);
  if (!rx_buf || !tx_buf) {
    free(rx_buf);
    free(tx_buf);
    return;
  }

  while (!g_stop) {
    int fd = ps5disp_sim_connect(m->opt->sim_usb);
    if (fd < 0) {
      usleep(150 * 1000);
      continue;
    }
    struct ps5disp_sim_wire wire;
    ps5disp_sim_wire_init(&wire, fd);
    m->session_epoch++;
    if (m->session_epoch == 0) m->session_epoch = 1;
    m->peer_epoch = 0;
    m->connected = 1;
    m->usb_speed = 3; /* simulated High-Speed */
    m->last_rx_ns = mono_ns();
    m->last_stats_ns = m->last_rx_ns;
    close_all_flows(m);
    send_hello(m);
    if (!m->opt->quiet)
      LOG("sim-usb connected epoch=%u target=%s", m->session_epoch,
          m->opt->target_host);

    while (!g_stop && !wire.closed) {
      /* Drain incoming USB batches first. */
      for (;;) {
        int n = ps5disp_sim_wire_recv(&wire, rx_buf, PS5DISP_MUX_XFER_SIZE);
        if (n == 0) break;
        if (n < 0) {
          wire.closed = 1;
          break;
        }
        handle_rx_batch(m, rx_buf, (size_t)n);
      }
      if (wire.closed) break;

      /* Flush pending partial TX or pack up to 2 priority batches per tick so
       * newly arrived RT input/audio packets can preempt video immediately. */
      if (ps5disp_sim_wire_want_write(&wire)) {
        if (ps5disp_sim_wire_flush(&wire) < 0) break;
      }
      for (int tb = 0; tb < 2 && !ps5disp_sim_wire_want_write(&wire) &&
                       !ps5disp_mux_txq_empty(&m->txq);
           ++tb) {
        size_t wlen =
            ps5disp_mux_txq_pack_batch(&m->txq, tx_buf, PS5DISP_MUX_XFER_SIZE);
        if (!wlen) break;
        int sr = ps5disp_sim_wire_send(&wire, tx_buf, (uint32_t)wlen);
        if (sr < 0) {
          wire.closed = 1;
          break;
        }
        m->tx_bytes += (uint64_t)wlen;
        if (sr == 0) break;
      }
      if (wire.closed) break;

      uint64_t now = mono_ns();
      if (now - m->last_stats_ns >= STATS_INTERVAL_NS) {
        send_stats(m);
        m->last_stats_ns = now;
      }
      if (now - m->last_rx_ns > PEER_TIMEOUT_NS) {
        if (!m->opt->quiet) LOG("peer silent >3s; resetting session");
        break;
      }

      short ev = POLLIN | (ps5disp_sim_wire_want_write(&wire) ? POLLOUT : 0);
      service_sockets_poll(m, wire.fd, ev, now);
    }

    ps5disp_sim_wire_close(&wire);
    close_all_flows(m);
    m->connected = 0;
    if (!g_stop) {
      if (!m->opt->quiet) LOG("sim-usb disconnected; reconnecting");
      usleep(150 * 1000);
    }
  }

  free(rx_buf);
  free(tx_buf);
}
#endif

#if !defined(PS5DISP_HOST_SIM)
static void ps5_pidfile_takeover(void) {
  pid_t me = getpid();
  FILE *rf = fopen(PS5_MUX_PIDFILE, "r");
  if (rf) {
    long old_l = 0;
    if (fscanf(rf, "%ld", &old_l) == 1 && old_l > 1 && (pid_t)old_l != me) {
      pid_t old_pid = (pid_t)old_l;
      if (kill(old_pid, 0) == 0) {
        LOG("replacing previous ps5_usb_mux pid=%ld", old_l);
        kill(old_pid, SIGTERM);
        int alive = 1;
        for (int i = 0; i < 30; ++i) {
          usleep(50 * 1000);
          if (kill(old_pid, 0) != 0) {
            alive = 0;
            break;
          }
        }
        if (alive) {
          LOG("previous pid=%ld ignored SIGTERM; sending SIGKILL", old_l);
          kill(old_pid, SIGKILL);
          usleep(100 * 1000);
        }
      }
    }
    fclose(rf);
  }
  FILE *wf = fopen(PS5_MUX_PIDFILE, "w");
  if (wf) {
    fprintf(wf, "%ld\n", (long)me);
    fclose(wf);
  } else {
    LOG("warn: could not write %s: %s", PS5_MUX_PIDFILE, strerror(errno));
  }
}

static void ps5_pidfile_release(void) {
  pid_t me = getpid();
  FILE *rf = fopen(PS5_MUX_PIDFILE, "r");
  if (!rf) return;
  long cur = 0;
  int ours = (fscanf(rf, "%ld", &cur) == 1 && (pid_t)cur == me);
  fclose(rf);
  if (ours) unlink(PS5_MUX_PIDFILE);
}

static int is_rfc1918_ipv4(uint32_t host_order) {
  if ((host_order & 0xff000000u) == 0x0a000000u) return 1; /* 10.0.0.0/8 */
  if ((host_order & 0xfff00000u) == 0xac100000u) return 1; /* 172.16.0.0/12 */
  if ((host_order & 0xffff0000u) == 0xc0a80000u) return 1; /* 192.168.0.0/16 */
  return 0;
}

static int detect_ps5_lan_ipv4(char *out, size_t cap) {
  struct ifaddrs *ifas = NULL;
  if (getifaddrs(&ifas) != 0 || !ifas) return -1;
  int found = -1;
  for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
    if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
    if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
    const struct sockaddr_in *sin =
        (const struct sockaddr_in *)ifa->ifa_addr;
    uint32_t ip_h = ntohl(sin->sin_addr.s_addr);
    if (!is_rfc1918_ipv4(ip_h)) continue;
    if (inet_ntop(AF_INET, &sin->sin_addr, out, (socklen_t)cap)) {
      found = 0;
      break;
    }
  }
  freeifaddrs(ifas);
  return found;
}

static void run_ps5_mux(struct mux_state *m) {
  while (!g_stop) {
    struct ps5_usb_dev dev;
    memset(&dev, 0, sizeof(dev));
    if (ps5_usb_discover(&dev, m->opt->dev_path, 1.0, (volatile int *)&g_stop,
                         m->opt->quiet) != 0) {
      usleep(200 * 1000);
      continue;
    }

    struct ps5_usb_session sess;
    if (ps5_usb_session_open(&sess, &dev, MUX_OUT_SLOTS, MUX_IN_SLOTS,
                             PS5DISP_MUX_XFER_SIZE, MUX_USB_TIMEOUT_MS) != 0) {
      m->usb_errors++;
      usleep(250 * 1000);
      continue;
    }

    m->session_epoch++;
    if (m->session_epoch == 0) m->session_epoch = 1;
    m->peer_epoch = 0;
    m->connected = 1;
    m->usb_speed = dev.speed;
    m->last_rx_ns = mono_ns();
    m->last_stats_ns = m->last_rx_ns;
    close_all_flows(m);
    send_hello(m);

    /* Arm all Bulk IN slots. */
    for (int i = 0; i < sess.n_in; ++i) {
      if (ps5_usb_submit_in(&sess, i, PS5DISP_MUX_XFER_SIZE, 0) != 0) {
        m->usb_errors++;
        break;
      }
    }

    int detached = 0;
    while (!g_stop && !detached) {
      /* Drain USB completions. */
      for (;;) {
        int is_in = 0, idx = 0, st = 0;
        uint32_t actual = 0;
        const uint8_t *rx = NULL;
        int rc = ps5_usb_complete(&sess, &is_in, &idx, &actual, &st, &rx);
        if (rc == 0) break;
        if (rc < 0) {
          m->usb_errors++;
          detached = 1;
          break;
        }
        if (st != USB_ERR_NORMAL_COMPLETION) {
          if (st == USB_ERR_TIMEOUT && is_in) {
            if (ps5_usb_submit_in(&sess, idx, PS5DISP_MUX_XFER_SIZE, 0) != 0)
              detached = 1;
            continue;
          }
          if (st == USB_ERR_STALLED)
            ps5_usb_clear_stall(&sess, is_in ? (sess.n_out + idx) : idx);
          m->usb_errors++;
          LOG("USB slot %s[%d] status=%s", is_in ? "IN" : "OUT", idx,
              ps5_usb_err_str(st));
          detached = 1;
          break;
        }
        if (is_in) {
          if (actual > 0) handle_rx_batch(m, rx, actual);
          if (ps5_usb_submit_in(&sess, idx, PS5DISP_MUX_XFER_SIZE, 0) != 0) {
            m->usb_errors++;
            detached = 1;
            break;
          }
        }
      }
      if (detached) break;

      /* Submit priority-packed TX batches onto free Bulk OUT slots.
       * Cap to 2 batches per tick for fairness, and reserve 2 of 4 OUT slots
       * for CTRL/RT traffic so ENet input/audio never waits behind 256 KB
       * (~5.7 ms at HS bulk rate) of video queued inside xHCI. */
      int in_flight_out = 0;
      for (int i = 0; i < sess.n_out; ++i) {
        if (sess.slots[i].in_flight) in_flight_out++;
      }
      int submitted = 0;
      for (int i = 0;
           i < sess.n_out && submitted < 2 && !ps5disp_mux_txq_empty(&m->txq);
           ++i) {
        if (sess.slots[i].in_flight) continue;
        int have_hp = (m->txq.lanes[MUX_LANE_CTRL].count > 0 ||
                       m->txq.lanes[MUX_LANE_RT].count > 0);
        if (!have_hp && sess.n_out >= 4 && in_flight_out >= 2) break;
        size_t wlen = ps5disp_mux_txq_pack_batch(&m->txq, sess.slots[i].buf,
                                                 PS5DISP_MUX_XFER_SIZE);
        if (!wlen) break;
        if (ps5_usb_submit_out(&sess, i, NULL, (uint32_t)wlen,
                               (uint16_t)MUX_USB_TIMEOUT_MS) != 0) {
          m->usb_errors++;
          detached = 1;
          break;
        }
        in_flight_out++;
        submitted++;
        m->tx_bytes += (uint64_t)wlen;
      }
      if (detached) break;

      uint64_t now = mono_ns();
      if (now - m->last_stats_ns >= STATS_INTERVAL_NS) {
        send_stats(m);
        m->last_stats_ns = now;
      }
      if (now - m->last_rx_ns > PEER_TIMEOUT_NS) {
        LOG("peer silent >3s; reconnecting USB");
        break;
      }

      service_sockets_poll(m, sess.data_fd, POLLIN, now);
    }

    ps5_usb_session_close(&sess);
    close_all_flows(m);
    m->connected = 0;
    if (!g_stop) usleep(200 * 1000);
  }
}
#endif

static void usage(const char *argv0) {
  fprintf(stderr,
          "usage: %s [--target-host IP] [--port-offset N] [--dev PATH]\n"
          "          [--sim-usb SOCK] [--quiet]\n",
          argv0);
}

int main(int argc, char **argv) {
  struct options opt;
  memset(&opt, 0, sizeof(opt));
  opt.target_host = "127.0.0.1";
  int explicit_target = 0;

  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--target-host") && i + 1 < argc) {
      opt.target_host = argv[++i];
      explicit_target = 1;
    } else if (!strcmp(argv[i], "--port-offset") && i + 1 < argc) {
      opt.port_offset = (int)strtol(argv[++i], NULL, 10);
    } else if (!strcmp(argv[i], "--dev") && i + 1 < argc) {
      opt.dev_path = argv[++i];
    } else if (!strcmp(argv[i], "--sim-usb") && i + 1 < argc) {
      opt.sim_usb = argv[++i];
    } else if (!strcmp(argv[i], "--quiet")) {
      opt.quiet = 1;
    } else {
      usage(argv[0]);
      return 2;
    }
  }

  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  struct mux_state m;
  memset(&m, 0, sizeof(m));
  m.opt = &opt;
#if !defined(PS5DISP_HOST_SIM)
  char lan_ip[INET_ADDRSTRLEN];
  if (!explicit_target && detect_ps5_lan_ipv4(lan_ip, sizeof(lan_ip)) == 0) {
    opt.target_host = lan_ip;
    LOG("target_host=%s (PS5 local LAN IP -> kernel loopback, disables "
        "Sunshine internet pacing)",
        opt.target_host);
  }
#endif
  if (inet_pton(AF_INET, opt.target_host, &m.target_addr) != 1) {
    LOG("invalid --target-host %s", opt.target_host);
    return 2;
  }
  for (int i = 0; i < MAX_TCP_FLOWS; ++i) m.tcp[i].fd = -1;
  for (int i = 0; i < MAX_UDP_FLOWS; ++i) m.udp[i].fd = -1;
  if (ps5disp_mux_txq_init(&m.txq) != 0) {
    LOG("txq init failed");
    return 1;
  }

#if defined(PS5DISP_HOST_SIM)
  if (!opt.sim_usb) {
    LOG("ps5_usb_mux-host requires --sim-usb SOCK");
    ps5disp_mux_txq_destroy(&m.txq);
    return 2;
  }
  run_sim_mux(&m);
#else
  ps5_pidfile_takeover();
  run_ps5_mux(&m);
  ps5_pidfile_release();
#endif

  close_all_flows(&m);
  ps5disp_mux_txq_destroy(&m.txq);
  return 0;
}
