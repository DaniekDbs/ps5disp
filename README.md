# ps5disp — PS5 USB-C portable display bridge

Turn a rooted Android USB-C tablet into a **zero-Wi-Fi, single-cable portable PS5 monitor**: video, audio, and controller input tunneled over the PS5's front USB-C port using a custom Linux FunctionFS + AIO vendor interface (`FF:55:01`) on the tablet and a raw FreeBSD `ugen` async bulk host on the PS5.

> **Status: Real PS5 Gates 1, 2 (TV-less 1080p60 HEVC), 3 (Wi-Fi-OFF Moonlight + Artemis live stream), and 4 (UDC unbind/rebind) ALL PASS on PS5 (`192.168.1.10`, FW `11.60`) ↔ Redmi Pad Pro (`2405CRPFDG`).**
> Gate 1 (5-min `ugen` bulk soak) passes at **`357.72` / `357.71 Mbps`** (`13.41 GB`, `204,692` frames, `0` drops/CRC/errors, `200/200` RTT `p50=345 µs`, `p95=496 µs`, `max=812 µs`, clean gadget restore). Gate 2 (TV-less HDMI unplugged) passes at `1080p60 HEVC` with **no `rc=0x81950009` stall**. Gate 3 streams live over `127.0.0.1` with **Wi-Fi OFF** on both Moonlight `v12.2` (`54–61.6 Mbps H.264`, `1–2 ms` RTT) and **Artemis `v20.2.6`** (`HEVC 1080p60`, `1–2 ms` network RTT / `1 ms` variance, `20.7 ms` PS5 host, `9.83 ms` Snapdragon 7s Gen 2 decode, `0` steady-state recoveries). Gate 4 electrical UDC disconnect/rebind recovered automatically in **`1,249 ms`**.
> **Path A verdict:** Confirmed winner (`ps5disp` USB-C is only `1–2 ms` / `4%` of pipeline latency). Optional physical follow-ups: 240 fps optical glass-to-glass capture and a physical cable-pull sanity check.
>
> **Engineering handoff & full runbook:** See **[HANDOFF.md](HANDOFF.md)** for prerequisites, wire protocols, CLI flags, HTTP/SSE API reference, interactive `sim-usb` demo commands, physical tablet ↔ Linux USB-C test steps, PS5 go/no-go checklist, known real-hardware pitfalls, and emergency gadget recovery.

---

## Architecture

```
 PS5 (USB Host)                                      Tablet (USB Device / Gadget)
┌──────────────────────────┐                      ┌──────────────────────────────┐
│ ps5_usb_mux.elf          │                      │ tablet_usb_mux               │
│  ├─ ProsperoSunshine     │   ep1 Bulk OUT 64KB  │  ├─ TCP/UDP fan-out          │
│  │   127.0.0.1:479xx     │ ◄─────────────────── │  │   127.0.0.1:479xx         │
│  ├─ 4-lane priority TXQ  │   ZLP-safe batches   │  ├─ FunctionFS ffs.ps5disp   │
│  └─ ugen USB_FS_* async  │   ep2 Bulk IN  64KB  │  │   Linux AIO + eventfd     │
│     ep_out=0x01          │ ───────────────────► │  ├─ Offline UI (127.0.0.1:   │
│     ep_in=0x82           │                      │  │   47900, embedded HTML/JS)  │
│                          │                      │  └─ Moonlight (127.0.0.1)    │
└──────────────────────────┘                      └──────────────────────────────┘
          front USB-C, USB 2.0 High-Speed (~280–340 Mbps bulk ceiling)
```

- **Path A (primary full-featured bridge, Rung 2):** `ProsperoSunshine` runs on the PS5 at `127.0.0.1` (`TCP 47984, 47989, 48010`; `UDP 47998, 47999, 48000, 48002, 48010`). `ps5_usb_mux.elf` and `tablet_usb_mux` multiplex those flows across two bulk endpoints with strict 4-lane priority scheduling and ZLP-avoidance framing. Moonlight/Artemis on the tablet connects to `127.0.0.1` with Wi-Fi completely OFF, including DualSense/gamepad input forwarding.
- **Path B v4 (zero-Sunshine direct display + integrated kernel `hidraw0` DualSense adapter, `direct/`):** `ps5_direct_disp.elf` runs standby-first (reporting PS5 FW & profiles via `DIRECT_OP_HOST_INFO`) and binds a native virtual DualSense directly onto the chosen PS5 user profile via `libSceMbus` (`bind_rc=0`, zero profile prompt) — either alongside `Avcap2` Annex-B HEVC/H.264 + 48 kHz stereo `float32` PCM (`int16` `AAudio`) OR standalone in **`Pad Adapter`** mode (`DIRECT_CTRL_PAD_ONLY`). Inside `ps5disp_direct_daemon`, `dualsense_hidraw.c` reads raw DualSense BT/USB reports directly from `/dev/hidraw0` (`<0.3 ms` tablet hop, bypassing Android InputDispatcher), locks DualSense gamepad + touchpad `evdev` nodes with `EVIOCGRAB` while active (fixing the touchpad-as-mouse bug and stopping Android from stealing the physical PS button), and writes PS5 rumble, RGB lightbar, and **adaptive triggers (L2/R2)** back over BT Output Report `0x31` (IEEE CRC-32).

---

## What was fixed & built

### Rung 1 hardware-blocker fixes
1. **FunctionFS async I/O (`tablet/ffs_aio.h/.c`):** Replaced broken `poll()` directly on `ep1` (Linux `f_fs.c` has no `.poll` for data endpoints) with direct Linux AIO syscalls (`__NR_io_setup`, `__NR_io_submit`, `__NR_io_getevents`, `__NR_io_cancel`, `__NR_io_destroy`) + `IOCB_FLAG_RESFD` + `eventfd`. Zero `libaio` dependency.
2. **Guardian signal deadlock (`tablet/ffs_gadget.c`):** The parent guardian now catches `SIGINT/SIGTERM/SIGHUP` (without `SA_RESTART`), forwards them to the worker, escalates to `SIGKILL` after 3 s if needed, holds a single-instance `flock`, and always restores gadget state (`30 ms` verified shutdown on SIGINT).
3. **Configfs & UDC hardening (`tablet/ffs_gadget.c`):** Dynamically allocates the lowest free `function0..function15` slot (never collides with `mtp.gs0` or `ffs.adb`), removes only symlinks targeting `ffs.ps5disp`, ignores `dummy_udc*` in favor of `<root>/UDC` → `vendor.usb.controller` → `/sys/class/udc`, retries `rmdir` on `EBUSY`, holds a best-effort `/sys/power/wake_lock`, and uses explicit little-endian FunctionFS V2 descriptors (`bMaxBurst=15` for SS).
4. **PS5 endpoint direction bit & Orbis fallback (`ps5/ps5_usb.h/.c`):** Preserves full `bEndpointAddress` (`0x82` with bit 7 `0x80`) when calling `USB_FS_OPEN`, detaches/claims interface and disables USB autosuspend (`USB_POWER_MODE_ON`, warning non-fatally if unsupported), tracks opened slots separately during cleanup, and adds automatic single-slot fallback if multi-slot open returns `EBUSY`/`EINVAL`.
5. **Fast IEEE 802.3 CRC-32 (`common/ps5disp_crc32.c`):** Replaced nibble-by-nibble CRC with slice-by-8 (`~582–616 MB/s` measured under ASan/UBSan on host) plus runtime-dispatched ARMv8 hardware CRC-32 (`__crc32d`/`__crc32w`/`__crc32h`/`__crc32b`, IEEE polynomial — not Castagnoli).
6. **Active-window throughput & bidirectional RTT probes (`ps5/ps5disp_bench.c`, `tablet/ps5disp_sink.c`, `scripts/soak_rung1.sh`):** Measures `active_mbps` strictly over `[first_frame_ns, last_frame_ns]`, adds `PS5DISP_FLAG_ECHO_REQ`/`ECHO_REP` RTT probes (1056-byte non-512-multiple frames), `PS5DISP_FLAG_END_STREAM`, per-slot PRNG seeds, and stdin option passing via `prospero-deploy -i`.

### Rung 2 bidirectional USB multiplexer (`common/ps5disp_mux.*`, `ps5/ps5_usb_mux.c`, `tablet/tablet_usb_mux.c`)
- **Wire framing:** 16-byte LE batch header (`magic="PS5M"`, `version=1`, `flags`, `body_len`, `batch_seq`) + packed 16-byte LE records (`op`, `priority`, `port`, `flow_id`, `payload_len`, `aux`).
- **ZLP-avoidance invariant:** Any TX batch with `0 < total < 65536 && (total % 512) == 0` automatically appends a 16-byte `MUX_OP_NOP` record and sets `PS5DISP_MUX_BFLAG_ZLP_PAD`, eliminating High-Speed zero-length packet stalls.
- **4-lane priority scheduler:**
  - Lane 0 (`CTRL`): `HELLO`, `PING`, `PONG`, `STATS`, TCP control (`OPEN`, `OPEN_OK`, `FIN`, `RST`, `WINDOW`)
  - Lane 1 (`RT`): UDP `47999` (ENet input), `48000` (Opus audio), `48002` (aux audio), `48010` (UDP ctrl)
  - Lane 2 (`VIDEO`): UDP `47998` (HEVC video, bounded 200 KiB / 128-packet drop-oldest ring to prevent bufferbloat)
  - Lane 3 (`TCP`): TCP bulk payload (`47984, 47989, 48010`) with per-flow 256 KiB credit window
- **Fairness & auto-recovery:** Event loop caps TX packing to 2 batches per tick so newly arrived input/audio packets preempt video immediately. Peer disconnect or 3 s silence tears down stale proxy sockets and reconnects automatically in `<2 s`.

### Offline Operator Console (`ui/`, `scripts/embed_ui.py`, `tablet/http_ui.*`)
- Zero-dependency HTML/CSS/JS dashboard embedded directly into `tablet_usb_mux` (`tablet/ui_bundle.h`, 47 KB raw) and served on `http://127.0.0.1:47900` (optional `--ui-dir` dev override).
- Works 100% offline with tablet Wi-Fi OFF; live SSE (`/api/stream`, 500 ms push) with polling fallback (`/api/status`).
- Shows bidirectional signal-path rates, 20 ms glass-to-glass budget bar (USB RTT p95 vs target), 60-second onset-marked Canvas chart, filterable/sortable 8-port matrix, severity-filterable event log, 50-packet on-demand RTT probe (`POST /api/probe`), counter reset, inline-confirmed session re-handshake, `127.0.0.1` copy + `moonlight://` launch, and diagnostic JSON export (`GET /api/diagnostics`).
- Explicitly tags `sim-usb` runs so host simulation is never mistaken for physical hardware metrics.

---

## Verified host-side results (ASan/UBSan + wire simulator)

Run on Linux x86-64 host via `bash scripts/build_all.sh` (all C code built with `-Wall -Wextra -Werror`, zero warnings):

| Judge | Measured result | Status |
|---|---|---|
| `tests/test_proto` (ASan/UBSan) | CRC-32 `582.4 MB/s`, vector `0xCBF43926`, ZLP sweep `0..65536` passed, 4-lane priority & video drop-oldest cap passed, composite USB descriptor parser (`FF:55:01`, `0x82` preserved) passed | **PASS** |
| `tests/test_ffs_descs` (ASan/UBSan) | Byte-exact FunctionFS V2 validation (`105B` descriptors, `27B` strings, FS/HS/SS `64/512/1024`, SS `bMaxBurst=15`) | **PASS** |
| `tests/test_gadget_restore.sh` | All 6 scenarios passed: stale cleanup, foreign `function1` (`mtp.gs0`) preserved, `dummy_udc.0` skipped, guardian `SIGINT` restore in `30 ms`, worker `SIGKILL` restore, `flock` contention rejected | **PASS** |
| `tests/test_rung1_loopback.sh` | Bench `11,826.12 Mbps` / Sink `11,824.56 Mbps` (`45,114` frames, `2.96 GB`, `0` dropped, `0` bad CRC), RTT `100/100` ok (`p50=30 µs`, `p95=38 µs`, `p99=42 µs`) | **PASS (host sim)** |
| `tests/test_rung2_mux.sh` (ASan/UBSan, `--check-zlp`) | TCP SHA-256 + half-close `FIN` across `47984/47989/48010`; `1,189.9 Mbps` UDP video saturation (`106,240` pkts) with concurrent input RTT `p50=169 µs`, **`p99=531 µs`** (fixed from `43,805 µs` after 2-batch fairness cap + realistic 8-slot wire depth); HTTP API & `50/50` probe burst passed; hot-unplug recovered in **`52 ms`**; `zlp_violations=0`, `oversize=0` | **PASS (host sim)** |
| Cross-builds | `ps5/ps5disp_bench.elf` (190K), `ps5/ps5_usb_mux.elf` (190K), `tablet/ps5disp_sink-aarch64` (46K), `tablet/tablet_usb_mux-aarch64` (114K) | **PASS** |
| `impeccable detect --json` | `[]` (0 anti-pattern / contrast / typography findings) | **PASS** |

### Verified physical Redmi Pad Pro USB-C results (tablet ↔ Linux x86-64 `libusb-1.0`)

Hardware: Redmi Pad Pro (`2405CRPFDG`, Android `16`, kernel `5.10.246`, KernelSU root, SELinux `Enforcing`, `a600000.dwc3`, composite alongside `ffs.adb`: `iface=0` ADB, `iface=1` `FF:55:01` `"PS5 Disp"` with DWC3-remapped `ep_out=0x02`, `ep_in=0x82`, `wMaxPacketSize=512`).

| Physical Gate | Measured result | Status |
|---|---|---|
| Rung 1 USB-C bulk soak ([linux_usb_bench.c](tests/linux_usb_bench.c) → `ps5disp_sink`) | Host `356.34 Mbps` / Tablet **`356.37 Mbps`** (`min 351.78`, `max 357.50`), `15.003 s`, `10,198` frames (`668,336,128` B), `dropped=0`, `bad_crc=0`, `short=0`, `read_errors=0` | **PASS (real USB-C)** |
| Rung 1 RTT echoes (`1056B` non-512-multiple frames) | **`200/200` ok**, `p50=195 µs`, `p95=461 µs`, `p99=748 µs`, `max=1197 µs` | **PASS (real USB-C)** |
| Rung 2 mux TCP SHA-256 + console ([test_phys_mux.py](tests/test_phys_mux.py), [linux_usb_mux.c](tests/linux_usb_mux.c)) | `47984/47989/48010` SHA-256 verified (`1.31 MiB / 1.33 MiB`), `50/50` probe burst (`p50=354 µs`, `p95=595 µs`, `p99=1198 µs`), `frame_errors=0`, `usb_errors=0`, `wakelock=true`, `sim_mode=false` | **PASS (real USB-C)** |
| Real-hardware configfs bugs found & fixed | (1) `configfs` `symlink()` requires absolute target `<root>/functions/ffs.ps5disp`; (2) `adbd` reopen race on `USB_STATE=DISCONNECTED` fixed via `350 ms` settle in prepare/restore + `ffs_gadget_rebind_if_empty()`; (3) gated periodic `PING`s on `peer_epoch != 0` so pre-connect queued pings don't skew RTT | **FIXED & VERIFIED** |
| Guardian physical `SIGINT` restore | Forwarded `SIGINT` to worker, removed `function1`, unmounted FunctionFS, removed `ffs.ps5disp`, rebound `a600000.dwc3`, restarted `vendor.usbgadget-hal-1-2` | **PASS (real USB-C)** |

### Verified physical PS5 hardware gates (PS5 ↔ Redmi Pad Pro USB-C)

Tested on jailbroken PS5 (`192.168.1.10`, `ugen2.7`, `HS`) ↔ Redmi Pad Pro (`2405CRPFDG`, `a600000.dwc3`, `iface=1`, `bulk_out=0x02`, `bulk_in=0x82`).

| Gate | Measured result | Target | Status |
|---|---|---|---|
| 1. Sustained PS5 `ugen` → tablet bulk soak (`300 s`, `200` RTT) | Bench **`357.72 Mbps`** / Sink **`357.71 Mbps`** (`min 351.63`, `max 359.55`), **`204,692` frames (`13.41 GB`)**, `dropped=0`, `bad_crc=0`, `read_errors=0`, `200/200` RTT (`p50=345 µs`, `p95=496 µs`, `p99=737 µs`, `max=812 µs`), **4 OUT + 2 IN** async slots, gadget restored | >150 Mbps, 0 errors | **PASS (real PS5)** |
| 2. `Avcap2` TV-less cold boot check (`klog` `:3232`) | HDMI unplugged: `video out mode 0x10 → OpenVideo rc=0 → Start rc=0 → grid=aligned`, **no `rc=0x81950009`** (`1440p`/`4K` returns `rc=0x81950008` without a 1440p/4K sink, so an EDID dummy plug is only needed for native 1440p/4K while TV-less) | TV-less capture | **PASS (1080p60 HEVC; dummy plug only for 1440p/4K)** |
| 3. Rung 2 live mux + `ProsperoSunshine v0.9.4` + Moonlight `v12.2` / Artemis `v20.2.6` | **4 OUT + 4 IN** slots (2 reserved for `CTRL`/`RT`, `1024 pkts / 1.5 MiB` VIDEO ring); Wi-Fi-OFF `127.0.0.1` streaming verified on Moonlight (`54–61.6 Mbps H.264`, `1–2 ms` RTT) and **Artemis** (`HEVC 1080p60`, `83.8 Mbps` cap, `1–2 ms` net RTT / `1 ms` var, `20.7 ms` host, `9.83 ms` decode, `pads=1`, `0` steady-state recoveries); helper UI at [scripts/ps5_control_ui.py](scripts/ps5_control_ui.py) | live Wi-Fi-OFF stream | **PASS (real PS5)** |
| 4. Electrical UDC disconnect/rebind recovery | Auto-rebound `a600000.dwc3` & re-handshook in **`1,249 ms`**, `/serverinfo` HTTP `200 OK`, post-recovery `50/50` RTT (`p50=611 µs`, `p95=1,247 µs`), `frame_errors=0`, `usb_errors=0` | <2 s auto-recovery | **PASS (UDC unbind/rebind; cable pull optional)** |
| 5. Latency breakdown & Path A verdict | Artemis overlay: **`1–2 ms` USB-C (`4%`)**, `20.7 ms` PS5 `Avcap2` host (`65%`), `9.83 ms` Snapdragon 7s Gen 2 decode (`31%`) | Path A baseline | **PASS (Path A)** |
| 6. Path B (`ps5disp-direct`) live end-to-end A/B (`direct/`) | `HEVC 1920x1080@60` (`80 Mbps` cap, `3.50–4.78 Mbps` on idle PS5 menu) + raw 48 kHz stereo PCM (`AAudio` `burst=192`, `EXCLUSIVE`, `LOW_LATENCY`, `266 cb/s`); 10 s steady state at `120 Hz`: **`59.93 fps`**, **`dec=6.59 ms avg` (`5.91–7.29`) / `8.58 ms p95` (`7.71–10.03`)**, `usb_rtt` median **`1.39 ms`** (`1.00–4.23`, `0.87–1.16` in first run), **`0` steady-state drops** (`10` startup pre-IDR), **`0` USB errors** on both ends | Beat Path A decode & remove Sunshine overhead | **PASS (`-3.24 ms` / `-33%` decode)** |

### Path A vs Path B measured A/B comparison (same PS5 `192.168.1.10` ↔ Redmi Pad Pro `2405CRPFDG`)

| Metric | Path A (`ProsperoSunshine` + `ps5_usb_mux` + Artemis) | Path B (`ps5disp-direct`, zero-Sunshine) | Delta |
|---|---|---|---|
| Transport stack | Sunshine + ENet + FEC + RTSP + Opus + 4-lane mux | Raw `"PS5V"` (28 B hdr) + FunctionFS AIO + `127.0.0.1:47950` | Zero middleware |
| Video codec / res | HEVC `1920x1080@60` (`83.8 Mbps` cap) | HEVC `1920x1080@60` (`80 Mbps` cap; `3.50–4.78 Mbps` idle menu) | Parity |
| Audio | Opus over UDP `48000` | Raw 48 kHz stereo `float32` PCM → `int16` `AAudio` (`burst=192`, `EXCLUSIVE`, `64 ms` cap) | Zero Opus latency |
| Measured `dec_avg_ms` | `9.83 ms` | **`6.59 ms`** (`5.91–7.29 ms` over 10 s) | **`-3.24 ms` (`-33%`)** |
| Measured `dec_p95_ms` | N/A (avg only in overlay) | **`8.58 ms`** (`7.71–10.03 ms` over 10 s) | Below Path A avg |
| USB / transport RTT | `1–2 ms` (`1 ms` var) | **`1.39 ms`** median (`1.00–4.23 ms`; `0.87–1.16 ms` first run) | Parity / tighter |
| Steady-state drops / USB errors | `0` recoveries | `0` steady-state drops (`10` startup pre-IDR), `0` USB errors | Parity |
| Controller forwarding | **Yes** (`pads=1`, tablet-attached gamepad) | **Yes** (`libSceMbus` bound virtual DualSense, `054C:0CE6` batt/touchpad/rumble/lightbar/gyro) | **Feature parity** |

> **Path B v2/v3 live hardware verification (`Ps5DispDirect.apk` `205K`, static `libc++`):**
> - Auto-detected PS5 FW `11.60` + profiles (`AsherRob20`, `User1`), calibrated invariant **`tsc=1596406.3 ticks/ms`**, reserved 1/4 Bulk OUT slots for RT audio/PONG/pad output, and drained DualSense IN transfers mid-keyframe.
> - Bluetooth DualSense (`054C:0CE6`, `batt=45%`, `vib=true`, `light=true`, `touch=true`, `gyro=true`) bound silently via `libSceMbus` (`bind_rc=0`, `waits=0`, zero profile prompt: `[onDeviceAdded] Assigned device userId:0x11d0ae05`).
> - Explicit Qualcomm **`c2.qti.*.decoder.low_latency`** silicon (`70 Mbps` SM7435 hardware ceiling, `vendor.qti-ext-dec-picture-order.enable=1`), decoupled decode-input queue thread (`30 ms` timeout), and **60 Hz `releaseOutputBufferAtTime` PLL (`Smooth Pacing`)**.
> - **Live v3 measured gameplay (`H.264 70 Mbps` cap, `13–41 Mbps` active 3D scene):** **`c2.qti.avc.decoder.low_latency`**, **`59.5–60.5 fps`**, **`dec=7.62–8.75 ms avg / 9.29–11.88 ms p95`** (`-2.2 ms` vs generic decoder), **`pace_p95=0.14–0.26 ms`** deviation from `16.667 ms`, **`usb_rtt=0.80–1.45 ms`**, **`pad_tx=602 == pad_rx=602` (`pad_err=0`, `usb_errs=0`, `0` steady-state drops)**.
> - **v4 integrated kernel `hidraw0` DualSense adapter (`Ps5DispDirect.apk` `205K`):** Verified `/dev/hidraw0` (`054C:0CE6` BT), **`EVIOCGRAB` locked on `event11` (gamepad) + `event13` (touchpad)** while streaming / `Pad Adapter` active (eliminating touchpad-as-mouse cursor & PS button hijacking) and cleanly released on exit; `mode=PAD_ONLY` verified **`+61 pkts/s` 1:1 `hid_tx → pad_rx`**, `bind_rc=0`, `pad_err=0`, `usb_errs=0`. Extends `PAD_OUTPUT` to `32 B` carrying exact PS5 adaptive trigger blocks (`L2`/`R2`) to BT Report `0x31`.
> - **13-minute live v3 gameplay audit (`c2.qti.hevc.decoder.low_latency` @ `70 Mbps`, `N = 751 s`):** **`59.94 fps` mean**, **`dec_avg=7.49 ms p50` (`7.72` mean / `8.96` p95)**, **`dec_p95=10.13 ms p50`**, **`pace_p95=0.30 ms p50`**, **`usb_rtt=1.20 ms p50`**, **`4` mid-stream drops in `~46,600` frames (`99.991%`)**, `0` USB / daemon / pad errors (`30,655` pkts).
> - Keep `/data/prosperosunshine/control_lan` deleted on untrusted LANs when returning to Path A.

> **Real-PS5 fixes applied in this series:**
> 1. **FreeBSD `config_index` vs `bConfigurationValue`** (`ps5/ps5_usb.h/.c`): `USB_GET_CONFIG`/`USB_SET_CONFIG` take 0-based `config_index`, not `bConfigurationValue`; fixed and `data_fd` opened after config switch.
> 2. **Bulk OUT RT/CTRL slot reservation** (`ps5/ps5_usb_mux.c`): 2-batch-per-tick fairness cap + 2 of 4 OUT slots reserved for `CTRL`/`RT` so ENet input/audio never stalls behind 256 KB of queued video in xHCI.
> 3. **High-bitrate VIDEO ring** (`common/ps5disp_mux.h`): expanded `VIDEO` TXQ from `128 pkts / 200 KiB` to `1024 pkts / 1.5 MiB` to absorb 80–150 Mbps HEVC keyframe bursts.
> 4. **Control socket helper & live stats UI** (`scripts/ps5_control_ui.py`): zero-dependency LAN web UI for `ProsperoSunshine` TCP `47995` (PIN pairing, Web UI login setter, 1 s `STATUS`/`STREAMS`/`DEVICES` telemetry + 60 s Canvas bitrate/RTT chart).

---

## Build & hardware procedure

```sh
export PS5_PAYLOAD_SDK="$HOME/.cache/ps5audiobridge/ps5-payload-sdk"

# Build everything and run all offline ASan/UBSan judges + cross-builds
bash scripts/build_all.sh

# Rung 1 hardware soak (requires Wi-Fi ADB + PS5 elf loader on port 9021)
export PS5_HOST=<PS5_IP>
export ADB_SERIAL=<tablet_serial>
SECONDS_TO_RUN=300 RTT_PROBES=200 bash scripts/soak_rung1.sh

# Rung 1 TV-less / Avcap2 klog check
bash scripts/klog_capture.sh ps5_klog.log

# Rung 2 deployment (pushes tablet_usb_mux + launcher, deploys ps5_usb_mux.elf)
bash scripts/deploy_mux.sh
# On tablet (Termux or adb shell):
sh /data/local/tmp/ps5disp_launch.sh
# Operator Console: http://127.0.0.1:47900
# Moonlight Host:   127.0.0.1 (with Wi-Fi OFF)
```

---

## Repository layout

```
ps5disp/
├── common/
│   ├── ps5disp_proto.h         # shared LE wire header, flags, frame encode/check, seq tracker
│   ├── ps5disp_crc32.c         # fast slice-by-8 + runtime-dispatched ARMv8 IEEE CRC-32
│   ├── ps5disp_mux.h/.c        # Rung 2 mux framing, ZLP avoidance, 4-lane TXQ, RTT tracker
│   └── ps5disp_sim_wire.h/.c   # AF_UNIX length-prefixed framing for --sim-usb host testing
├── ps5/
│   ├── Makefile                # prospero.mk ELFs + host sim binaries
│   ├── ps5_usb.h/.c            # discovery, config parser, full ep_addr, single-slot fallback
│   ├── ps5disp_bench.c         # Rung 1 bulk OUT bench + RTT echo probes + EOS
│   └── ps5_usb_mux.c           # Rung 2 PS5-side TCP/UDP multiplexer proxy
├── tablet/
│   ├── Makefile                # ui_bundle.h + host + Android NDK r27 aarch64 builds
│   ├── ffs_gadget.h/.c         # configfs, dynamic slot, dummy_udc filter, lock, wakelock, guardian
│   ├── ffs_aio.h/.c            # direct Linux AIO + eventfd wrapper for FunctionFS ep1/ep2
│   ├── http_ui.h/.c            # embedded non-blocking HTTP/1.1 + SSE operator telemetry server
│   ├── ps5disp_sink.c          # Rung 1 FunctionFS AIO sink + echo responder
│   └── tablet_usb_mux.c        # Rung 2 tablet-side mux + embedded operator console
├── ui/
│   ├── index.html              # zero-dependency offline operator console markup
│   ├── styles.css              # calibrated night-room palette & responsive Operate layout
│   └── app.js                  # SSE client, Canvas 60s onset chart, filters, probe controls
├── scripts/
│   ├── embed_ui.py             # inlines ui/* into tablet/ui_bundle.h
│   ├── build_all.sh            # full offline build + ASan/UBSan judges + cross-builds
│   ├── build_rung1.sh          # Rung 1 build + host tests
│   ├── deploy_ps5.sh           # send ELF via prospero-deploy
│   ├── deploy_tablet.sh        # push Rung 1 sink to tablet
│   ├── deploy_mux.sh           # deploy Rung 2 mux to tablet + PS5
│   ├── tablet_launch.sh        # one-tap Termux/su offline launcher
│   ├── soak_rung1.sh           # 5-min Rung 1 soak + RTT + guardian restore check
│   └── klog_capture.sh         # capture PS5:3232 klog for Avcap2/81950009
├── tests/
│   ├── Makefile                # ASan/UBSan default build
│   ├── usb_wire_sim.c          # bidirectional USB wire sim with --check-zlp & disconnect injection
│   ├── test_proto.c            # CRC-32, framing, ZLP sweep, priority TXQ, USB descriptor parser
│   ├── test_ffs_descs.c        # byte-level FunctionFS V2 descriptor validator
│   ├── test_gadget_restore.sh  # 6-scenario guardian/configfs/flock/dummy_udc test
│   ├── test_rung1_loopback.sh  # Rung 1 wire-sim loopback + 100 RTT echoes
│   ├── test_mux_e2e.py         # Rung 2 e2e verifier (TCP SHA, UDP sat vs RT, hot-unplug, HTTP)
│   ├── test_rung2_mux.sh       # Rung 2 e2e runner
│   ├── linux_usb_bench.c       # Linux libusb-1.0 physical Rung 1 host peer
│   ├── linux_usb_mux.c         # Linux libusb-1.0 physical Rung 2 mux host peer
│   └── test_phys_mux.py        # physical USB-C Rung 2 TCP SHA-256 + console probe verifier
├── DESIGN.md                   # Impeccable UI design system tokens & layout spec
├── HANDOFF.md                  # complete engineering handoff & hardware runbook
├── PRODUCT.md
└── README.md
```
