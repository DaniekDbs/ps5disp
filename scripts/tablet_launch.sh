#!/usr/bin/env sh
# One-tap Termux / root launcher for the Redmi Pad Pro (runs offline with Wi-Fi OFF).
# Starts tablet_usb_mux, waits for UDC binding, opens the operator console and optionally Artemis/Moonlight.
set -eu

BIN="${BIN:-/data/local/tmp/tablet_usb_mux}"
LOG="${LOG:-/data/local/tmp/tablet_usb_mux.log}"
PIDFILE="${PIDFILE:-/data/local/tmp/tablet_usb_mux.pid}"
HTTP_PORT="${HTTP_PORT:-47900}"
LAUNCH_MOONLIGHT="${LAUNCH_MOONLIGHT:-0}"
LAUNCH_CLIENT="${LAUNCH_CLIENT:-}"

if [ "$(id -u)" -ne 0 ]; then
  exec su -c "BIN='$BIN' LOG='$LOG' PIDFILE='$PIDFILE' HTTP_PORT='$HTTP_PORT' LAUNCH_MOONLIGHT='$LAUNCH_MOONLIGHT' LAUNCH_CLIENT='$LAUNCH_CLIENT' sh '$0'"
fi

UDC_SPEED=""
for f in /sys/class/udc/*/maximum_speed; do
  if [ -r "$f" ]; then
    UDC_SPEED="$(basename "$(dirname "$f")"):$(cat "$f" 2>/dev/null || echo unknown)"
    break
  fi
done
[ -n "$UDC_SPEED" ] && echo "UDC maximum_speed: $UDC_SPEED"

if [ -f "$PIDFILE" ] && kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
  echo "ps5disp mux already running (pid=$(cat "$PIDFILE"))"
else
  rm -f "$LOG" "$PIDFILE"
  nohup "$BIN" --http-port "$HTTP_PORT" >"$LOG" 2>&1 </dev/null &
  echo "$!" >"$PIDFILE"
  echo "started tablet_usb_mux pid=$(cat "$PIDFILE")"
  i=0
  while [ "$i" -lt 40 ]; do
    if grep -q "UDC bound" "$LOG" 2>/dev/null; then
      echo "FunctionFS UDC bound"
      break
    fi
    if ! kill -0 "$(cat "$PIDFILE")" 2>/dev/null; then
      echo "ERROR: tablet_usb_mux exited early:" >&2
      cat "$LOG" >&2 || true
      exit 1
    fi
    sleep 0.25
    i=$((i + 1))
  done
fi

echo "Operator Console: http://127.0.0.1:${HTTP_PORT}"
echo "Client Host:      127.0.0.1"

if command -v settings >/dev/null 2>&1; then
  settings put system peak_refresh_rate 120.0 >/dev/null 2>&1 || true
  settings put system min_refresh_rate 120.0 >/dev/null 2>&1 || true
  settings put system user_refresh_rate 120 >/dev/null 2>&1 || true
  settings put system miui_refresh_rate 120 >/dev/null 2>&1 || true
  settings put secure user_refresh_rate 120 >/dev/null 2>&1 || true
fi

for _p in $(pidof tablet_usb_mux 2>/dev/null || cat "$PIDFILE" 2>/dev/null || true); do
  command -v taskset >/dev/null 2>&1 && taskset -p f0 "$_p" >/dev/null 2>&1 || true
  if command -v chrt >/dev/null 2>&1 && chrt -f -p "$_p" 50 >/dev/null 2>&1; then
    :
  else
    renice -n -20 -p "$_p" >/dev/null 2>&1 || true
  fi
done

if [ "$LAUNCH_MOONLIGHT" = "1" ] && [ -z "$LAUNCH_CLIENT" ]; then
  LAUNCH_CLIENT="auto"
fi

if command -v am >/dev/null 2>&1; then
  am start -a android.intent.action.VIEW -d "http://127.0.0.1:${HTTP_PORT}" >/dev/null 2>&1 || true
  if [ "$LAUNCH_CLIENT" = "artemis" ]; then
    am start -n com.limelight.noir/com.limelight.PcView >/dev/null 2>&1 || true
  elif [ "$LAUNCH_CLIENT" = "moonlight" ]; then
    am start -n com.limelight/.PcView >/dev/null 2>&1 || true
  elif [ "$LAUNCH_CLIENT" = "auto" ]; then
    if pm list packages 2>/dev/null | grep -q '^package:com.limelight.noir$'; then
      am start -n com.limelight.noir/com.limelight.PcView >/dev/null 2>&1 || true
    else
      am start -n com.limelight/.PcView >/dev/null 2>&1 || true
    fi
  fi
fi
