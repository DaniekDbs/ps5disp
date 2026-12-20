#include "ps5disp_direct_proto.h"

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <arpa/inet.h>
#include <errno.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define LOG_TAG "Ps5DispDirect"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

static uint64_t mono_ns() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
         static_cast<uint64_t>(ts.tv_nsec);
}

static uint64_t mono_us() {
  return mono_ns() / 1000ull;
}

/* Lock-free SPSC ring buffer for 48 kHz stereo INT16 PCM (4 bytes/frame). */
struct PcmRing {
  static constexpr uint32_t kCapFrames = 8192;
  static constexpr uint32_t kCapMask = kCapFrames - 1;
  static constexpr uint32_t kMaxBufferedFrames = 3072; /* 64 ms cap (~3 Avcap2 21.3 ms packets) */

  int16_t buf[kCapFrames * 2];
  std::atomic<uint32_t> write_idx{0};
  std::atomic<uint32_t> read_idx{0};

  void reset() {
    read_idx.store(write_idx.load(std::memory_order_relaxed),
                   std::memory_order_relaxed);
  }

  void push(const int16_t *samples, uint32_t frames) {
    if (frames == 0) return;
    if (frames > kMaxBufferedFrames) {
      samples += (frames - kMaxBufferedFrames) * 2;
      frames = kMaxBufferedFrames;
    }
    uint32_t w = write_idx.load(std::memory_order_relaxed);
    uint32_t r = read_idx.load(std::memory_order_acquire);
    uint32_t used = w - r;
    if (used + frames > kMaxBufferedFrames) {
      uint32_t skip = (used + frames) - kMaxBufferedFrames;
      if (skip > used) skip = used;
      read_idx.store(r + skip, std::memory_order_release);
    }
    for (uint32_t i = 0; i < frames; ++i) {
      uint32_t p = ((w + i) & kCapMask) * 2;
      buf[p] = samples[i * 2];
      buf[p + 1] = samples[i * 2 + 1];
    }
    write_idx.store(w + frames, std::memory_order_release);
  }

  uint32_t pop(int16_t *out, uint32_t frames) {
    uint32_t r = read_idx.load(std::memory_order_relaxed);
    uint32_t w = write_idx.load(std::memory_order_acquire);
    uint32_t avail = w - r;
    uint32_t n = std::min(avail, frames);
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t p = ((r + i) & kCapMask) * 2;
      out[i * 2] = buf[p];
      out[i * 2 + 1] = buf[p + 1];
    }
    read_idx.store(r + n, std::memory_order_release);
    if (n < frames) {
      std::memset(out + n * 2, 0, (frames - n) * 2 * sizeof(int16_t));
    }
    return n;
  }
};

struct QueuedAu {
  std::vector<uint8_t> data;
  bool is_key = false;
  uint64_t rx_us = 0;
};

struct DirectState {
  JavaVM *jvm = nullptr;
  jclass bridge_cls = nullptr;
  jmethodID mid_pad_output = nullptr;

  std::atomic<bool> running{false};
  std::atomic<bool> connected{false};
  std::atomic<bool> streaming{false};
  std::atomic<bool> smooth_pacing{true};
  std::atomic<int> sock_fd{-1};
  std::mutex tx_mu;

  std::string host = "127.0.0.1";
  int port = static_cast<int>(PS5DISP_DIRECT_TCP_PORT);
  std::thread net_thread;

  /* Decoupled video AU queue feeding decoder input thread */
  std::mutex au_mu;
  std::condition_variable au_cv;
  std::deque<QueuedAu> au_queue;
  static constexpr size_t kMaxAuQueue = 4;

  /* Surface + Decoder lifecycle protected by codec_mu */
  std::mutex codec_mu;
  ANativeWindow *window = nullptr;
  AMediaCodec *codec = nullptr;
  std::thread in_thread;
  std::thread out_thread;
  std::atomic<bool> codec_stop{false};
  std::atomic<uint32_t> codec_gen{0};
  bool cfg_hevc = true;
  uint32_t cfg_w = 0;
  uint32_t cfg_h = 0;
  uint32_t cfg_fps = 60;
  std::string codec_impl;
  std::vector<uint8_t> cfg_csd;
  std::atomic<bool> awaiting_keyframe{true};
  std::atomic<uint64_t> last_kf_req_us{0};

  /* Audio */
  std::mutex audio_mu;
  PcmRing pcm_ring;
  AAudioStream *audio_stream = nullptr;
  uint32_t audio_sr = 0;
  uint32_t audio_ch = 0;
  std::atomic<uint64_t> audio_cbs{0};

  /* Stats & Host Info */
  std::atomic<uint64_t> bytes_rx{0};
  std::atomic<uint64_t> frames_rendered{0};
  std::atomic<uint64_t> drops{0};
  std::atomic<uint64_t> pad_tx{0};
  std::atomic<uint64_t> last_rtt_us{0};
  std::atomic<uint32_t> seq_ctrl{0};
  std::atomic<uint32_t> seq_pad{0};

  std::mutex stat_mu;
  double last_fps = 0.0;
  double last_mbps = 0.0;
  double last_dec_avg = 0.0;
  double last_dec_p95 = 0.0;
  double last_pace_p95 = 0.0;
  std::string host_info_json = "null";
  std::string daemon_status_json = "null";
  std::vector<uint32_t> dec_samples_us;
  std::vector<uint32_t> pace_dev_us;

  void record_dec_us(uint32_t us) {
    if (us > 500000u) return;
    std::lock_guard<std::mutex> lk(stat_mu);
    if (dec_samples_us.size() >= 256) dec_samples_us.erase(dec_samples_us.begin());
    dec_samples_us.push_back(us);
  }

  void record_pace_dev_us(uint32_t dev_us) {
    if (dev_us > 100000u) return;
    std::lock_guard<std::mutex> lk(stat_mu);
    if (pace_dev_us.size() >= 256) pace_dev_us.erase(pace_dev_us.begin());
    pace_dev_us.push_back(dev_us);
  }

  void compute_stats(double *avg_ms, double *p95_ms, double *pace_p95_ms) {
    std::vector<uint32_t> ds, ps;
    {
      std::lock_guard<std::mutex> lk(stat_mu);
      ds.swap(dec_samples_us);
      ps.swap(pace_dev_us);
    }
    if (ds.empty()) {
      *avg_ms = 0.0;
      *p95_ms = 0.0;
    } else {
      double sum = 0.0;
      for (uint32_t v : ds) sum += static_cast<double>(v);
      std::sort(ds.begin(), ds.end());
      size_t idx95 = std::min(ds.size() - 1, (ds.size() * 95) / 100);
      *avg_ms = (sum / static_cast<double>(ds.size())) * 1e-3;
      *p95_ms = static_cast<double>(ds[idx95]) * 1e-3;
    }
    if (ps.empty()) {
      *pace_p95_ms = 0.0;
    } else {
      std::sort(ps.begin(), ps.end());
      size_t idx95 = std::min(ps.size() - 1, (ps.size() * 95) / 100);
      *pace_p95_ms = static_cast<double>(ps[idx95]) * 1e-3;
    }
  }
};

static std::mutex g_mu;
static DirectState *g_st = nullptr;

static bool send_record_locked(DirectState *st, uint8_t op, uint16_t flags,
                               uint32_t seq, uint32_t aux, uint64_t pts_us,
                               const void *payload, uint32_t payload_len) {
  int fd = st->sock_fd.load(std::memory_order_acquire);
  if (fd < 0) return false;
  uint8_t buf[PS5DISP_DIRECT_HDR_SIZE + 128];
  if (payload_len > 128) return false;
  size_t n = ps5disp_direct_append(buf, 0, sizeof(buf), op, flags, seq, aux,
                                   pts_us, payload, payload_len);
  if (n == 0) return false;
  std::lock_guard<std::mutex> lk(st->tx_mu);
  size_t sent = 0;
  while (sent < n) {
    ssize_t r = send(fd, buf + sent, n - sent, MSG_NOSIGNAL);
    if (r <= 0) {
      if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
      return false;
    }
    sent += static_cast<size_t>(r);
  }
  return true;
}

static void send_stream_ctrl(DirectState *st,
                             const struct ps5disp_direct_stream_ctrl &sc) {
  uint8_t sbuf[PS5DISP_DIRECT_STREAM_CTRL_SIZE];
  ps5disp_direct_encode_stream_ctrl(sbuf, &sc);
  send_record_locked(st, DIRECT_OP_STREAM_CTRL, 0,
                     st->seq_ctrl.fetch_add(1, std::memory_order_relaxed) + 1,
                     0, mono_us(), sbuf, sizeof(sbuf));
}

static aaudio_data_callback_result_t on_audio_data(AAudioStream * /*stream*/,
                                                   void *user_data,
                                                   void *audio_data,
                                                   int32_t num_frames) {
  auto *st = static_cast<DirectState *>(user_data);
  if (!st || num_frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
  st->pcm_ring.pop(static_cast<int16_t *>(audio_data),
                   static_cast<uint32_t>(num_frames));
  st->audio_cbs.fetch_add(1, std::memory_order_relaxed);
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void close_audio(DirectState *st) {
  std::lock_guard<std::mutex> lk(st->audio_mu);
  if (st->audio_stream) {
    AAudioStream_requestStop(st->audio_stream);
    AAudioStream_close(st->audio_stream);
    st->audio_stream = nullptr;
    st->audio_sr = 0;
    st->audio_ch = 0;
  }
  st->pcm_ring.reset();
}

static void ensure_audio(DirectState *st, uint32_t sr, uint32_t ch) {
  if (sr == 0) sr = 48000;
  if (ch == 0) ch = 2;
  std::lock_guard<std::mutex> lk(st->audio_mu);
  if (st->audio_stream && st->audio_sr == sr && st->audio_ch == ch) return;
  if (st->audio_stream) {
    AAudioStream_requestStop(st->audio_stream);
    AAudioStream_close(st->audio_stream);
    st->audio_stream = nullptr;
  }
  AAudioStreamBuilder *b = nullptr;
  if (AAudio_createStreamBuilder(&b) != AAUDIO_OK || !b) return;
  AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setSampleRate(b, static_cast<int32_t>(sr));
  AAudioStreamBuilder_setChannelCount(b, static_cast<int32_t>(ch));
  AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_EXCLUSIVE);
  AAudioStreamBuilder_setDataCallback(b, on_audio_data, st);

  AAudioStream *stream = nullptr;
  aaudio_result_t rc = AAudioStreamBuilder_openStream(b, &stream);
  AAudioStreamBuilder_delete(b);
  if (rc != AAUDIO_OK || !stream) {
    LOGW("AAudio open failed rc=%d (%s)", rc, AAudio_convertResultToText(rc));
    return;
  }
  int32_t bpc = AAudioStream_getFramesPerBurst(stream);
  if (bpc > 0) AAudioStream_setBufferSizeInFrames(stream, bpc * 2);
  if (AAudioStream_requestStart(stream) != AAUDIO_OK) {
    AAudioStream_close(stream);
    return;
  }
  st->audio_stream = stream;
  st->audio_sr = sr;
  st->audio_ch = ch;
  LOGI("AAudio live: %u Hz %u ch burst=%d sharing=%d perf=%d", sr, ch, bpc,
       AAudioStream_getSharingMode(stream),
       AAudioStream_getPerformanceMode(stream));
}

static void split_avc_csd(const uint8_t *csd, size_t len,
                          std::vector<uint8_t> &sps,
                          std::vector<uint8_t> &pps) {
  sps.clear();
  pps.clear();
  struct Nal { size_t start; size_t end; uint8_t type; };
  std::vector<Nal> nals;
  size_t i = 0;
  while (i + 3 < len) {
    size_t sc = 0;
    if (csd[i] == 0 && csd[i + 1] == 0 && csd[i + 2] == 1) sc = 3;
    else if (i + 4 < len && csd[i] == 0 && csd[i + 1] == 0 &&
             csd[i + 2] == 0 && csd[i + 3] == 1) sc = 4;
    if (sc > 0) {
      if (!nals.empty()) nals.back().end = i;
      size_t ns = i + sc;
      if (ns < len) nals.push_back({i, len, static_cast<uint8_t>(csd[ns] & 0x1fu)});
      i = ns + 1;
      continue;
    }
    i++;
  }
  for (const auto &n : nals) {
    if (n.type == 7 && sps.empty()) sps.assign(csd + n.start, csd + n.end);
    else if (n.type == 8 && pps.empty()) pps.assign(csd + n.start, csd + n.end);
  }
}

static void clear_au_queue(DirectState *st) {
  std::lock_guard<std::mutex> qlk(st->au_mu);
  st->au_queue.clear();
}

static void enqueue_au(DirectState *st, const uint8_t *au, size_t len,
                       bool is_key, uint64_t rx_us) {
  if (len == 0 || !st->streaming.load(std::memory_order_acquire)) return;
  QueuedAu q;
  q.data.assign(au, au + len);
  q.is_key = is_key;
  q.rx_us = rx_us;
  {
    std::lock_guard<std::mutex> qlk(st->au_mu);
    if (st->au_queue.size() >= DirectState::kMaxAuQueue) {
      /* Drop oldest non-keyframe if queue backs up */
      auto it = st->au_queue.begin();
      while (it != st->au_queue.end() && it->is_key) ++it;
      if (it != st->au_queue.end()) st->au_queue.erase(it);
      else st->au_queue.pop_front();
      st->drops.fetch_add(1, std::memory_order_relaxed);
    }
    st->au_queue.push_back(std::move(q));
  }
  st->au_cv.notify_one();
}

static void stop_decoder_locked(DirectState *st) {
  st->codec_stop.store(true, std::memory_order_release);
  st->codec_gen.fetch_add(1, std::memory_order_release);
  st->au_cv.notify_all();
  AMediaCodec *c = st->codec;
  st->codec = nullptr;
  std::thread in_t = std::move(st->in_thread);
  std::thread out_t = std::move(st->out_thread);
  st->codec_mu.unlock();
  if (in_t.joinable()) in_t.join();
  if (out_t.joinable()) out_t.join();
  st->codec_mu.lock();
  clear_au_queue(st);
  if (c) {
    AMediaCodec_stop(c);
    AMediaCodec_delete(c);
  }
  st->cfg_csd.clear();
  st->cfg_w = 0;
  st->cfg_h = 0;
  st->codec_impl.clear();
}

static void decoder_input_loop(DirectState *st, AMediaCodec *codec,
                               uint32_t gen) {
  setpriority(PRIO_PROCESS, 0, -10);
  LOGI("decoder input thread started gen=%u", gen);
  while (st->running.load(std::memory_order_acquire) &&
         !st->codec_stop.load(std::memory_order_acquire) &&
         st->codec_gen.load(std::memory_order_acquire) == gen) {
    QueuedAu au;
    {
      std::unique_lock<std::mutex> qlk(st->au_mu);
      st->au_cv.wait_for(qlk, std::chrono::milliseconds(15), [&] {
        return !st->au_queue.empty() ||
               st->codec_stop.load(std::memory_order_acquire) ||
               !st->running.load(std::memory_order_acquire) ||
               st->codec_gen.load(std::memory_order_acquire) != gen;
      });
      if (st->codec_stop.load(std::memory_order_acquire) ||
          !st->running.load(std::memory_order_acquire) ||
          st->codec_gen.load(std::memory_order_acquire) != gen) {
        break;
      }
      if (st->au_queue.empty()) continue;
      au = std::move(st->au_queue.front());
      st->au_queue.pop_front();
    }

    if (st->awaiting_keyframe.load(std::memory_order_acquire) && !au.is_key) {
      st->drops.fetch_add(1, std::memory_order_relaxed);
      uint64_t now = mono_us();
      uint64_t prev = st->last_kf_req_us.load(std::memory_order_relaxed);
      if (now - prev >= 500000ull) {
        st->last_kf_req_us.store(now, std::memory_order_relaxed);
        send_record_locked(st, DIRECT_OP_KEYFRAME_REQ, 0, 0, 1, now, nullptr, 0);
      }
      continue;
    }

    /* 30 ms timeout so momentary heavy HEVC frames wait instead of causing IDR hitches */
    ssize_t in_idx = AMediaCodec_dequeueInputBuffer(codec, 30000);
    if (in_idx < 0) {
      st->drops.fetch_add(1, std::memory_order_relaxed);
      st->awaiting_keyframe.store(true, std::memory_order_release);
      send_record_locked(st, DIRECT_OP_KEYFRAME_REQ, 0, 0, 2, mono_us(), nullptr, 0);
      continue;
    }
    size_t cap = 0;
    uint8_t *dst = AMediaCodec_getInputBuffer(codec, static_cast<size_t>(in_idx), &cap);
    if (!dst || au.data.size() > cap) {
      AMediaCodec_queueInputBuffer(codec, static_cast<size_t>(in_idx), 0, 0, 0, 0);
      st->drops.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    std::memcpy(dst, au.data.data(), au.data.size());
    uint32_t flags = au.is_key ? AMEDIACODEC_BUFFER_FLAG_KEY_FRAME : 0;
    if (AMediaCodec_queueInputBuffer(codec, static_cast<size_t>(in_idx), 0,
                                     au.data.size(), au.rx_us, flags) == AMEDIA_OK &&
        au.is_key) {
      st->awaiting_keyframe.store(false, std::memory_order_release);
    }
  }
  LOGI("decoder input thread exited gen=%u", gen);
}

static void decoder_output_loop(DirectState *st, AMediaCodec *codec,
                                uint32_t gen) {
  setpriority(PRIO_PROCESS, 0, -10);
  LOGI("decoder output thread started gen=%u", gen);
  int64_t next_pts_ns = 0;
  int64_t last_render_ns = 0;
  constexpr int64_t kFrameNs = 16666667LL;      /* 60 Hz */
  constexpr int64_t kCushionNs = 4000000LL;     /* 4 ms pacing cushion */

  while (st->running.load(std::memory_order_acquire) &&
         !st->codec_stop.load(std::memory_order_acquire) &&
         st->codec_gen.load(std::memory_order_acquire) == gen) {
    AMediaCodecBufferInfo info;
    ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 10000);
    if (idx >= 0) {
      int64_t now_ns = static_cast<int64_t>(mono_ns());
      uint64_t now_us = static_cast<uint64_t>(now_ns / 1000LL);
      if (info.presentationTimeUs > 0 &&
          now_us >= static_cast<uint64_t>(info.presentationTimeUs)) {
        st->record_dec_us(static_cast<uint32_t>(
            now_us - static_cast<uint64_t>(info.presentationTimeUs)));
      }

      int64_t render_ns = now_ns;
      if (st->smooth_pacing.load(std::memory_order_relaxed)) {
        if (next_pts_ns == 0 ||
            next_pts_ns < now_ns - 25000000LL ||
            next_pts_ns > now_ns + 45000000LL) {
          next_pts_ns = now_ns + kCushionNs;
        } else {
          next_pts_ns += kFrameNs;
          int64_t err = (now_ns + kCushionNs) - next_pts_ns;
          next_pts_ns += err / 16;
        }
        render_ns = (next_pts_ns < now_ns) ? now_ns : next_pts_ns;
        AMediaCodec_releaseOutputBufferAtTime(codec, static_cast<size_t>(idx),
                                              render_ns);
      } else {
        next_pts_ns = 0;
        AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(idx), true);
      }

      if (last_render_ns > 0 && render_ns > last_render_ns) {
        int64_t interval_us = (render_ns - last_render_ns) / 1000LL;
        int64_t dev_us = std::llabs(interval_us - 16667LL);
        st->record_pace_dev_us(static_cast<uint32_t>(dev_us));
      }
      last_render_ns = render_ns;
      st->frames_rendered.fetch_add(1, std::memory_order_relaxed);
    } else if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
      AMediaFormat *fmt = AMediaCodec_getOutputFormat(codec);
      if (fmt) {
        int32_t w = 0, h = 0;
        AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, &w);
        AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
        LOGI("output format changed: %dx%d", w, h);
        AMediaFormat_delete(fmt);
      }
    }
  }
  LOGI("decoder output thread exited gen=%u", gen);
}

static bool try_configure_codec(AMediaCodec *codec, const char *mime, bool is_hevc,
                                uint32_t w, uint32_t h,
                                const std::vector<uint8_t> &csd,
                                ANativeWindow *win, bool with_picture_order) {
  AMediaFormat *fmt = AMediaFormat_new();
  AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, static_cast<int32_t>(w));
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, static_cast<int32_t>(h));
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_PRIORITY, 0);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_OPERATING_RATE, 240);
#ifdef AMEDIAFORMAT_KEY_LOW_LATENCY
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_LOW_LATENCY, 1);
#else
  AMediaFormat_setInt32(fmt, "low-latency", 1);
#endif
  AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-low-latency.enable", 1);
  AMediaFormat_setInt32(fmt, "vendor.rtc-ext-dec-low-latency.enable", 1);
  if (with_picture_order) {
    AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-picture-order.enable", 1);
  }

  if (!csd.empty()) {
    if (is_hevc) {
      AMediaFormat_setBuffer(fmt, "csd-0", csd.data(), csd.size());
    } else {
      std::vector<uint8_t> sps, pps;
      split_avc_csd(csd.data(), csd.size(), sps, pps);
      if (!sps.empty()) AMediaFormat_setBuffer(fmt, "csd-0", sps.data(), sps.size());
      else AMediaFormat_setBuffer(fmt, "csd-0", csd.data(), csd.size());
      if (!pps.empty()) AMediaFormat_setBuffer(fmt, "csd-1", pps.data(), pps.size());
    }
  }

  media_status_t st_cfg = AMediaCodec_configure(codec, fmt, win, nullptr, 0);
  AMediaFormat_delete(fmt);
  if (st_cfg != AMEDIA_OK) {
    LOGW("AMediaCodec_configure(%s pic_order=%d) failed status=%d",
         mime, with_picture_order ? 1 : 0, st_cfg);
    return false;
  }
  media_status_t st_start = AMediaCodec_start(codec);
  if (st_start != AMEDIA_OK) {
    LOGW("AMediaCodec_start(%s) failed status=%d", mime, st_start);
    return false;
  }
  return true;
}

static bool configure_decoder(DirectState *st, bool is_hevc, uint32_t w,
                              uint32_t h, uint32_t fps,
                              const std::vector<uint8_t> &csd) {
  std::lock_guard<std::mutex> lk(st->codec_mu);
  if (!st->window || w == 0 || h == 0) return false;
  if (st->codec && st->cfg_hevc == is_hevc && st->cfg_w == w &&
      st->cfg_h == h && st->cfg_csd == csd) {
    return true;
  }
  stop_decoder_locked(st);

  const char *mime = is_hevc ? "video/hevc" : "video/avc";
  const char *ll_name = is_hevc
      ? "c2.qti.hevc.decoder.low_latency"
      : "c2.qti.avc.decoder.low_latency";

  std::string chosen = ll_name;
  AMediaCodec *codec = AMediaCodec_createCodecByName(ll_name);
  if (!codec) {
    LOGW("createCodecByName(%s) returned null; falling back to mime %s",
         ll_name, mime);
    chosen = mime;
    codec = AMediaCodec_createDecoderByType(mime);
  }
  if (!codec) {
    LOGE("failed to create decoder for %s", mime);
    return false;
  }

  bool ok = try_configure_codec(codec, mime, is_hevc, w, h, csd, st->window, true);
  if (!ok) {
    /* Retry once without vendor picture-order key in case HAL rejects it */
    AMediaCodec_delete(codec);
    codec = (chosen == ll_name) ? AMediaCodec_createCodecByName(ll_name)
                                : AMediaCodec_createDecoderByType(mime);
    if (codec) {
      ok = try_configure_codec(codec, mime, is_hevc, w, h, csd, st->window, false);
    }
  }
  if (!ok && chosen == ll_name) {
    if (codec) AMediaCodec_delete(codec);
    chosen = mime;
    codec = AMediaCodec_createDecoderByType(mime);
    if (codec) {
      ok = try_configure_codec(codec, mime, is_hevc, w, h, csd, st->window, false);
    }
  }
  if (!ok || !codec) {
    if (codec) AMediaCodec_delete(codec);
    LOGE("all decoder configure attempts failed for %s %ux%u", mime, w, h);
    return false;
  }

  st->codec = codec;
  st->cfg_hevc = is_hevc;
  st->cfg_w = w;
  st->cfg_h = h;
  st->cfg_fps = fps ? fps : 60;
  st->cfg_csd = csd;
  st->codec_impl = chosen;
  st->awaiting_keyframe.store(true, std::memory_order_release);
  st->codec_stop.store(false, std::memory_order_release);
  uint32_t gen = st->codec_gen.load(std::memory_order_relaxed);
  st->in_thread = std::thread(decoder_input_loop, st, codec, gen);
  st->out_thread = std::thread(decoder_output_loop, st, codec, gen);
  LOGI("AMediaCodec live: %s (%s %ux%u@%u csd=%zuB)", chosen.c_str(), mime,
       w, h, st->cfg_fps, csd.size());
  return true;
}

static int connect_loopback(const std::string &host, int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  int rcvbuf = 4 * 1024 * 1024;
  int sndbuf = 512 * 1024;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
  setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  struct timeval tv;
  tv.tv_sec = 0;
  tv.tv_usec = 200000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  struct sockaddr_in sin;
  std::memset(&sin, 0, sizeof(sin));
  sin.sin_family = AF_INET;
  sin.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, host.c_str(), &sin.sin_addr) != 1) {
    close(fd);
    return -1;
  }
  if (connect(fd, reinterpret_cast<struct sockaddr *>(&sin), sizeof(sin)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static size_t find_magic(const uint8_t *buf, size_t len) {
  const uint8_t m[4] = {0x56, 0x35, 0x53, 0x50};
  for (size_t i = 0; i + 4 <= len; ++i) {
    if (std::memcmp(buf + i, m, 4) == 0) return i;
  }
  return len;
}

static void net_loop(DirectState *st) {
  setpriority(PRIO_PROCESS, 0, -10);
  JNIEnv *env = nullptr;
  bool attached = false;
  if (st->jvm && st->jvm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
    attached = true;
  }

  std::vector<uint8_t> rx(256 * 1024);
  size_t rx_len = 0;
  std::vector<uint8_t> au(2 * 1024 * 1024);
  size_t au_len = 0;
  uint32_t au_seq = 0;
  bool au_active = false;
  bool au_key = false;

  uint64_t stat_t0 = mono_us();
  uint64_t stat_b0 = 0;
  uint64_t stat_f0 = 0;
  uint64_t last_ping_us = 0;
  uint32_t ping_seq = 0;

  while (st->running.load(std::memory_order_acquire)) {
    int fd = connect_loopback(st->host, st->port);
    if (fd < 0) {
      st->connected.store(false, std::memory_order_release);
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      continue;
    }

    st->sock_fd.store(fd, std::memory_order_release);
    st->connected.store(true, std::memory_order_release);
    rx_len = 0;
    au_active = false;
    au_len = 0;
    last_ping_us = 0;
    LOGI("connected to %s:%d", st->host.c_str(), st->port);

    struct ps5disp_direct_stream_ctrl q;
    std::memset(&q, 0, sizeof(q));
    q.action = DIRECT_CTRL_QUERY_INFO;
    send_stream_ctrl(st, q);

    while (st->running.load(std::memory_order_acquire)) {
      uint64_t now = mono_us();
      if (now - last_ping_us >= 500000ull) {
        last_ping_us = now;
        send_record_locked(st, DIRECT_OP_PING, 0, ++ping_seq, 0, now, nullptr, 0);
      }

      if (rx_len == rx.size()) rx.resize(rx.size() * 2);
      ssize_t n = recv(fd, rx.data() + rx_len, rx.size() - rx_len, 0);
      if (n == 0) {
        LOGW("daemon closed connection");
        break;
      }
      if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          LOGW("recv error: %s", strerror(errno));
          break;
        }
      } else {
        rx_len += static_cast<size_t>(n);
        st->bytes_rx.fetch_add(static_cast<uint64_t>(n),
                               std::memory_order_relaxed);
      }

      size_t off = 0;
      while (off + PS5DISP_DIRECT_HDR_SIZE <= rx_len) {
        struct ps5disp_direct_hdr h;
        if (ps5disp_direct_decode_hdr(rx.data() + off, &h) != 0) {
          size_t next = find_magic(rx.data() + off + 1, rx_len - off - 1);
          off += 1 + next;
          continue;
        }
        size_t rec_len = PS5DISP_DIRECT_HDR_SIZE + static_cast<size_t>(h.payload_len);
        if (off + rec_len > rx_len) break;
        const uint8_t *payload = rx.data() + off + PS5DISP_DIRECT_HDR_SIZE;

        if (h.op == DIRECT_OP_HOST_INFO) {
          std::string js(reinterpret_cast<const char *>(payload), h.payload_len);
          {
            std::lock_guard<std::mutex> lk(st->stat_mu);
            st->host_info_json = js;
          }
          LOGI("host_info: %s", js.c_str());
        } else if (h.op == DIRECT_OP_DAEMON_STATUS) {
          std::string js(reinterpret_cast<const char *>(payload), h.payload_len);
          std::lock_guard<std::mutex> lk(st->stat_mu);
          st->daemon_status_json = js;
        } else if (h.op == DIRECT_OP_PAD_OUTPUT) {
          struct ps5disp_direct_pad_output po;
          if (ps5disp_direct_decode_pad_output(payload, h.payload_len, &po) == 0 &&
              attached && env && st->bridge_cls && st->mid_pad_output) {
            env->CallStaticVoidMethod(
                st->bridge_cls, st->mid_pad_output,
                static_cast<jint>(po.motor_heavy),
                static_cast<jint>(po.motor_light),
                static_cast<jint>(po.color_r),
                static_cast<jint>(po.color_g),
                static_cast<jint>(po.color_b));
            if (env->ExceptionCheck()) env->ExceptionClear();
          }
        } else if (h.op == DIRECT_OP_CONFIG) {
          if (st->streaming.load(std::memory_order_acquire)) {
            bool is_hevc = (h.flags & DIRECT_CFG_HEVC) != 0;
            uint32_t w = (h.aux >> 16) & 0xffffu;
            uint32_t ht = h.aux & 0xffffu;
            uint32_t fps = static_cast<uint32_t>((h.pts_us >> 32) & 0xffffu);
            std::vector<uint8_t> csd(payload, payload + h.payload_len);
            configure_decoder(st, is_hevc, w, ht, fps, csd);
          }
        } else if (h.op == DIRECT_OP_VIDEO_AU) {
          bool first = (h.flags & DIRECT_VFLAG_FIRST_CHUNK) != 0;
          bool last = (h.flags & DIRECT_VFLAG_LAST_CHUNK) != 0;
          bool is_key = (h.flags & DIRECT_VFLAG_KEYFRAME) != 0;
          if (first) {
            if (au_active && st->streaming.load(std::memory_order_relaxed)) {
              st->drops.fetch_add(1, std::memory_order_relaxed);
            }
            au_active = true;
            au_len = 0;
            au_seq = h.seq;
            au_key = is_key;
          } else if (!au_active || h.seq != au_seq) {
            au_active = false;
            au_len = 0;
            off += rec_len;
            continue;
          }
          if (au_len + h.payload_len <= au.size()) {
            std::memcpy(au.data() + au_len, payload, h.payload_len);
            au_len += h.payload_len;
          } else {
            au_active = false;
            au_len = 0;
          }
          if (au_active && last) {
            enqueue_au(st, au.data(), au_len, au_key || is_key, mono_us());
            au_active = false;
            au_len = 0;
          }
        } else if (h.op == DIRECT_OP_AUDIO_PCM) {
          if (st->streaming.load(std::memory_order_acquire)) {
            uint32_t sr = (h.aux >> 16) & 0xffffu;
            uint32_t ch = h.aux & 0xffffu;
            if (ch == 0) ch = 2;
            ensure_audio(st, sr ? sr : 48000, ch);
            /* Avcap2 encoder=0 emits interleaved float32 stereo 48 kHz PCM (1024 frames = 8192 B). */
            uint32_t frames = h.payload_len / (ch * sizeof(float));
            if (ch == 2 && frames > 0) {
              std::vector<int16_t> pcm16(static_cast<size_t>(frames) * 2u);
              const uint8_t *src = payload;
              for (uint32_t i = 0; i < frames * 2u; ++i) {
                float v = 0.0f;
                std::memcpy(&v, src + static_cast<size_t>(i) * sizeof(float), sizeof(float));
                if (!std::isfinite(v)) v = 0.0f;
                else if (v > 1.0f) v = 1.0f;
                else if (v < -1.0f) v = -1.0f;
                pcm16[i] = static_cast<int16_t>(std::lrintf(v * 32767.0f));
              }
              st->pcm_ring.push(pcm16.data(), frames);
            }
          }
        } else if (h.op == DIRECT_OP_PONG) {
          uint64_t t_now = mono_us();
          if (h.pts_us > 0 && t_now >= h.pts_us && t_now - h.pts_us < 2000000ull) {
            st->last_rtt_us.store(t_now - h.pts_us, std::memory_order_relaxed);
          }
        }
        off += rec_len;
      }
      if (off > 0 && off < rx_len) {
        std::memmove(rx.data(), rx.data() + off, rx_len - off);
        rx_len -= off;
      } else if (off >= rx_len) {
        rx_len = 0;
      }

      now = mono_us();
      if (now - stat_t0 >= 1000000ull) {
        double dt = static_cast<double>(now - stat_t0) * 1e-6;
        uint64_t b = st->bytes_rx.load(std::memory_order_relaxed);
        uint64_t f = st->frames_rendered.load(std::memory_order_relaxed);
        double mbps = static_cast<double>(b - stat_b0) * 8.0 / dt / 1e6;
        double fps = static_cast<double>(f - stat_f0) / dt;
        double dec_avg = 0.0, dec_p95 = 0.0, pace_p95 = 0.0;
        st->compute_stats(&dec_avg, &dec_p95, &pace_p95);
        std::string cimpl;
        {
          std::lock_guard<std::mutex> lk(st->stat_mu);
          st->last_fps = fps;
          st->last_mbps = mbps;
          st->last_dec_avg = dec_avg;
          st->last_dec_p95 = dec_p95;
          st->last_pace_p95 = pace_p95;
        }
        {
          std::lock_guard<std::mutex> clk(st->codec_mu);
          cimpl = st->codec_impl;
        }
        if (st->streaming.load(std::memory_order_relaxed)) {
          double rtt_ms = static_cast<double>(
                              st->last_rtt_us.load(std::memory_order_relaxed)) *
                          1e-3;
          LOGI("%s %ux%u [%s] | %.1f fps | %.2f Mbps | dec=%.2f/%.2f ms (avg/p95) | "
               "pace_p95=%.2f ms | usb_rtt=%.2f ms | audio_cb=%llu | drops=%llu | pad_tx=%llu",
               st->cfg_hevc ? "HEVC" : "H264", st->cfg_w, st->cfg_h,
               cimpl.c_str(), fps, mbps, dec_avg, dec_p95, pace_p95, rtt_ms,
               static_cast<unsigned long long>(st->audio_cbs.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(st->drops.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(st->pad_tx.load(std::memory_order_relaxed)));
        }
        stat_t0 = now;
        stat_b0 = b;
        stat_f0 = f;
      }
    }

    st->sock_fd.store(-1, std::memory_order_release);
    st->connected.store(false, std::memory_order_release);
    close(fd);
    if (st->running.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
  }

  if (attached && st->jvm) st->jvm->DetachCurrentThread();
}

static void shutdown_state() {
  DirectState *st = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    st = g_st;
    g_st = nullptr;
  }
  if (!st) return;
  st->streaming.store(false, std::memory_order_release);
  st->running.store(false, std::memory_order_release);
  int fd = st->sock_fd.load(std::memory_order_acquire);
  if (fd >= 0) shutdown(fd, SHUT_RDWR);
  if (st->net_thread.joinable()) st->net_thread.join();
  {
    std::lock_guard<std::mutex> lk(st->codec_mu);
    stop_decoder_locked(st);
    if (st->window) {
      ANativeWindow_release(st->window);
      st->window = nullptr;
    }
  }
  close_audio(st);
  if (st->jvm && st->bridge_cls) {
    JNIEnv *env = nullptr;
    if (st->jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_OK && env) {
      env->DeleteGlobalRef(st->bridge_cls);
    }
  }
  delete st;
}

} /* namespace */

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeInit(JNIEnv *env, jclass cls,
                                                jstring jhost, jint jport) {
  shutdown_state();
  auto *st = new DirectState();
  env->GetJavaVM(&st->jvm);
  st->bridge_cls = reinterpret_cast<jclass>(env->NewGlobalRef(cls));
  st->mid_pad_output = env->GetStaticMethodID(cls, "onNativePadOutput", "(IIIII)V");
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (jhost) {
    const char *cs = env->GetStringUTFChars(jhost, nullptr);
    if (cs) {
      st->host = cs;
      env->ReleaseStringUTFChars(jhost, cs);
    }
  }
  st->port = static_cast<int>(jport);
  st->running.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_st = st;
  }
  st->net_thread = std::thread(net_loop, st);
  LOGI("nativeInit host=%s port=%d", st->host.c_str(), st->port);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeShutdown(JNIEnv * /*env*/, jclass /*cls*/) {
  shutdown_state();
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeAttachSurface(JNIEnv *env, jclass /*cls*/,
                                                         jobject surface) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st) return;
  ANativeWindow *win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
  std::lock_guard<std::mutex> clk(g_st->codec_mu);
  stop_decoder_locked(g_st);
  if (g_st->window) ANativeWindow_release(g_st->window);
  g_st->window = win;
  LOGI("surface attached=%d", win ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeDetachSurface(JNIEnv * /*env*/, jclass /*cls*/) {
  DirectState *st = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    st = g_st;
  }
  if (!st) return;
  st->streaming.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> clk(st->codec_mu);
    stop_decoder_locked(st);
    if (st->window) {
      ANativeWindow_release(st->window);
      st->window = nullptr;
    }
  }
  close_audio(st);
  LOGI("surface detached");
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeStartStream(
    JNIEnv * /*env*/, jclass /*cls*/, jint codec, jint resMode, jint bitrateMbps,
    jboolean audioEnable, jboolean padEnable, jboolean rumbleEnable, jint userId) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st) return;
  g_st->drops.store(0, std::memory_order_relaxed);
  g_st->awaiting_keyframe.store(true, std::memory_order_release);
  clear_au_queue(g_st);
  g_st->streaming.store(true, std::memory_order_release);
  struct ps5disp_direct_stream_ctrl sc;
  std::memset(&sc, 0, sizeof(sc));
  sc.action = DIRECT_CTRL_START;
  sc.codec = static_cast<uint8_t>(codec ? 1 : 0);
  sc.res_mode = static_cast<uint8_t>(resMode == 5 ? 5 : 4);
  sc.audio_enable = static_cast<uint8_t>(audioEnable ? 1 : 0);
  sc.bitrate_mbps = static_cast<uint16_t>(bitrateMbps);
  uint16_t fl = 0;
  if (padEnable) fl |= DIRECT_CTRL_FLAG_PAD;
  if (rumbleEnable) fl |= DIRECT_CTRL_FLAG_RUMBLE;
  sc.flags = fl;
  sc.user_id = static_cast<uint32_t>(userId);
  send_stream_ctrl(g_st, sc);
  LOGI("StartStream codec=%d res=%d mbps=%d audio=%d pad=%d rumble=%d user=0x%x",
       sc.codec, sc.res_mode, sc.bitrate_mbps, sc.audio_enable,
       padEnable ? 1 : 0, rumbleEnable ? 1 : 0, sc.user_id);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeStopStream(JNIEnv * /*env*/, jclass /*cls*/) {
  DirectState *st = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    st = g_st;
  }
  if (!st) return;
  st->streaming.store(false, std::memory_order_release);
  struct ps5disp_direct_stream_ctrl sc;
  std::memset(&sc, 0, sizeof(sc));
  sc.action = DIRECT_CTRL_STOP;
  send_stream_ctrl(st, sc);
  {
    std::lock_guard<std::mutex> clk(st->codec_mu);
    stop_decoder_locked(st);
  }
  close_audio(st);
  LOGI("StopStream sent");
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeQueryHostInfo(JNIEnv * /*env*/, jclass /*cls*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st) return;
  struct ps5disp_direct_stream_ctrl sc;
  std::memset(&sc, 0, sizeof(sc));
  sc.action = DIRECT_CTRL_QUERY_INFO;
  send_stream_ctrl(g_st, sc);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeRequestKeyframe(JNIEnv * /*env*/, jclass /*cls*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st) return;
  g_st->awaiting_keyframe.store(true, std::memory_order_release);
  send_record_locked(g_st, DIRECT_OP_KEYFRAME_REQ, 0, 0, 3, mono_us(), nullptr, 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeSetSmoothPacing(JNIEnv * /*env*/,
                                                           jclass /*cls*/,
                                                           jboolean enabled) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st) return;
  g_st->smooth_pacing.store(enabled ? true : false, std::memory_order_release);
  LOGI("smooth_pacing=%d", enabled ? 1 : 0);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeSetDaemonCfg(
    JNIEnv * /*env*/, jclass /*cls*/, jboolean hidrawForward, jboolean rumble,
    jboolean lightbar, jboolean triggers, jboolean gyro, jboolean grabEvdev) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st) return;
  struct ps5disp_direct_daemon_cfg dc;
  dc.hidraw_forward = hidrawForward ? 1 : 0;
  dc.rumble_en = rumble ? 1 : 0;
  dc.lightbar_en = lightbar ? 1 : 0;
  dc.triggers_en = triggers ? 1 : 0;
  dc.gyro_en = gyro ? 1 : 0;
  dc.grab_evdev = grabEvdev ? 1 : 0;
  dc.reserved[0] = 0;
  dc.reserved[1] = 0;
  uint8_t buf[PS5DISP_DIRECT_DAEMON_CFG_SIZE];
  ps5disp_direct_encode_daemon_cfg(buf, &dc);
  send_record_locked(g_st, DIRECT_OP_DAEMON_CFG, 0,
                     g_st->seq_ctrl.fetch_add(1, std::memory_order_relaxed) + 1,
                     0, mono_us(), buf, sizeof(buf));
  LOGI("DaemonCfg fwd=%d rumble=%d light=%d trig=%d gyro=%d grab=%d",
       dc.hidraw_forward, dc.rumble_en, dc.lightbar_en,
       dc.triggers_en, dc.gyro_en, dc.grab_evdev);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeStartPadOnly(
    JNIEnv * /*env*/, jclass /*cls*/, jboolean rumbleEnable, jint userId) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st) return;
  g_st->streaming.store(false, std::memory_order_release);
  struct ps5disp_direct_stream_ctrl sc;
  std::memset(&sc, 0, sizeof(sc));
  sc.action = DIRECT_CTRL_PAD_ONLY;
  sc.flags = DIRECT_CTRL_FLAG_PAD | (rumbleEnable ? DIRECT_CTRL_FLAG_RUMBLE : 0);
  sc.user_id = static_cast<uint32_t>(userId);
  send_stream_ctrl(g_st, sc);
  LOGI("StartPadOnly rumble=%d user=0x%x", rumbleEnable ? 1 : 0, sc.user_id);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeSendPadState(
    JNIEnv * /*env*/, jclass /*cls*/, jint buttons, jint lx, jint ly, jint rx, jint ry,
    jint l2, jint r2, jint touchCount, jint t0Id, jint t0x, jint t0y,
    jint t1Id, jint t1x, jint t1y) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st || !g_st->streaming.load(std::memory_order_relaxed)) return;
  struct ps5disp_direct_pad_state p;
  std::memset(&p, 0, sizeof(p));
  p.buttons = static_cast<uint32_t>(buttons);
  p.lx = static_cast<uint8_t>(std::clamp(lx, 0, 255));
  p.ly = static_cast<uint8_t>(std::clamp(ly, 0, 255));
  p.rx = static_cast<uint8_t>(std::clamp(rx, 0, 255));
  p.ry = static_cast<uint8_t>(std::clamp(ry, 0, 255));
  p.l2 = static_cast<uint8_t>(std::clamp(l2, 0, 255));
  p.r2 = static_cast<uint8_t>(std::clamp(r2, 0, 255));
  p.touch_count = static_cast<uint8_t>(std::clamp(touchCount, 0, 2));
  p.touch0_id = static_cast<uint8_t>(t0Id & 0x7f);
  p.touch0_x = static_cast<uint16_t>(std::clamp(t0x, 0, 1919));
  p.touch0_y = static_cast<uint16_t>(std::clamp(t0y, 0, 1079));
  p.touch1_id = static_cast<uint8_t>(t1Id & 0x7f);
  p.touch1_x = static_cast<uint16_t>(std::clamp(t1x, 0, 1919));
  p.touch1_y = static_cast<uint16_t>(std::clamp(t1y, 0, 1079));
  uint8_t buf[PS5DISP_DIRECT_PAD_STATE_SIZE];
  ps5disp_direct_encode_pad(buf, &p);
  if (send_record_locked(g_st, DIRECT_OP_PAD_STATE, 0,
                         g_st->seq_pad.fetch_add(1, std::memory_order_relaxed) + 1,
                         0, mono_us(), buf, sizeof(buf))) {
    g_st->pad_tx.fetch_add(1, std::memory_order_relaxed);
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeSendPadMotion(
    JNIEnv * /*env*/, jclass /*cls*/, jfloat gx, jfloat gy, jfloat gz,
    jfloat ax, jfloat ay, jfloat az) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st || !g_st->streaming.load(std::memory_order_relaxed)) return;
  struct ps5disp_direct_pad_motion m = {{gx, gy, gz}, {ax, ay, az}};
  uint8_t buf[PS5DISP_DIRECT_PAD_MOTION_SIZE];
  ps5disp_direct_encode_motion(buf, &m);
  send_record_locked(g_st, DIRECT_OP_PAD_MOTION, 0,
                     g_st->seq_pad.fetch_add(1, std::memory_order_relaxed) + 1,
                     0, mono_us(), buf, sizeof(buf));
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_ps5disp_direct_DirectBridge_nativeGetTelemetryJson(JNIEnv *env,
                                                            jclass /*cls*/) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_st) return env->NewStringUTF("{\"connected\":false,\"host_info\":null}");
  double fps = 0.0, mbps = 0.0, davg = 0.0, dp95 = 0.0, pp95 = 0.0;
  std::string hinfo, dstat, cimpl;
  {
    std::lock_guard<std::mutex> slk(g_st->stat_mu);
    fps = g_st->last_fps;
    mbps = g_st->last_mbps;
    davg = g_st->last_dec_avg;
    dp95 = g_st->last_dec_p95;
    pp95 = g_st->last_pace_p95;
    hinfo = g_st->host_info_json;
    dstat = g_st->daemon_status_json;
  }
  {
    std::lock_guard<std::mutex> clk(g_st->codec_mu);
    cimpl = g_st->codec_impl;
  }
  double rtt = static_cast<double>(g_st->last_rtt_us.load(std::memory_order_relaxed)) * 1e-3;
  char buf[2800];
  std::snprintf(
      buf, sizeof(buf),
      "{\"connected\":%s,\"streaming\":%s,\"usb_rtt_ms\":%.2f,\"codec\":\"%s\","
      "\"codec_impl\":\"%s\",\"smooth_pacing\":%s,"
      "\"width\":%u,\"height\":%u,\"fps\":%.1f,\"mbps\":%.2f,"
      "\"dec_avg_ms\":%.2f,\"dec_p95_ms\":%.2f,\"pace_p95_ms\":%.2f,"
      "\"audio_cb\":%llu,\"drops\":%llu,\"pad_tx\":%llu,"
      "\"host_info\":%s,\"daemon_status\":%s}",
      g_st->connected.load(std::memory_order_relaxed) ? "true" : "false",
      g_st->streaming.load(std::memory_order_relaxed) ? "true" : "false",
      rtt, g_st->cfg_hevc ? "HEVC" : "H.264", cimpl.c_str(),
      g_st->smooth_pacing.load(std::memory_order_relaxed) ? "true" : "false",
      g_st->cfg_w, g_st->cfg_h, fps, mbps, davg, dp95, pp95,
      static_cast<unsigned long long>(g_st->audio_cbs.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(g_st->drops.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(g_st->pad_tx.load(std::memory_order_relaxed)),
      hinfo.c_str(), dstat.c_str());
  return env->NewStringUTF(buf);
}
