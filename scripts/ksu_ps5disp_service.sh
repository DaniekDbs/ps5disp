#!/usr/bin/env sh
# KernelSU / Magisk late_start service for zero-touch ps5disp tablet startup.
# Install once on a rooted tablet:
#   adb push scripts/ksu_ps5disp_service.sh /data/local/tmp/ps5disp_autostart.sh
#   adb shell "su -c 'mkdir -p /data/adb/service.d && cp /data/local/tmp/ps5disp_autostart.sh /data/adb/service.d/ps5disp_autostart.sh && chmod 755 /data/adb/service.d/ps5disp_autostart.sh'"
set -eu

BIN="/data/local/tmp/tablet_usb_mux"
LOG="/data/local/tmp/tablet_usb_mux.log"
PIDFILE="/data/local/tmp/tablet_usb_mux.pid"
BOOT_LOG="/data/local/tmp/ps5disp_autostart.log"
HTTP_PORT="47900"

[ -x "$BIN" ] || exit 0

# Wait for Android boot completion so configfs/vendor.usb.controller are ready.
i=0
while [ "$(getprop sys.boot_completed 2>/dev/null || echo 0)" != "1" ] && [ "$i" -lt 60 ]; do
  sleep 2
  i=$((i + 1))
done
sleep 3

{
  echo "[$(date '+%Y-%m-%d %H:%M:%S')] ps5disp autostart"
  for f in /sys/class/udc/*/maximum_speed; do
    [ -r "$f" ] && echo "udc $(basename "$(dirname "$f")") maximum_speed=$(cat "$f" 2>/dev/null || echo unknown)"
  done
  if [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
    echo "tablet_usb_mux already running pid=$(cat "$PIDFILE")"
  else
    rm -f "$LOG" "$PIDFILE"
    nohup "$BIN" --http-port "$HTTP_PORT" >"$LOG" 2>&1 </dev/null &
    echo "$!" >"$PIDFILE"
    echo "started tablet_usb_mux pid=$(cat "$PIDFILE")"
  fi
  if command -v settings >/dev/null 2>&1; then
    settings put system peak_refresh_rate 120.0 >/dev/null 2>&1 || true
    settings put system min_refresh_rate 120.0 >/dev/null 2>&1 || true
    settings put system user_refresh_rate 120 >/dev/null 2>&1 || true
    settings put system miui_refresh_rate 120 >/dev/null 2>&1 || true
    settings put secure user_refresh_rate 120 >/dev/null 2>&1 || true
  fi
  sleep 1
  for _p in $(pidof tablet_usb_mux 2>/dev/null || cat "$PIDFILE" 2>/dev/null || true); do
    command -v taskset >/dev/null 2>&1 && taskset -p f0 "$_p" >/dev/null 2>&1 && echo "taskset f0 pid=$_p" || true
    if command -v chrt >/dev/null 2>&1 && chrt -f -p "$_p" 50 >/dev/null 2>&1; then
      echo "chrt SCHED_FIFO 50 pid=$_p"
    else
      renice -n -20 -p "$_p" >/dev/null 2>&1 && echo "renice -20 pid=$_p" || true
    fi
  done
} >>"$BOOT_LOG" 2>&1
