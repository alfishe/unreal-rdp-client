#!/bin/bash
# Integration test: urdpc-probe against an unreal-rdp server in headless mode.
#
# Starts the server on loopback, connects the probe, plays an animated test
# pattern in the headless session and checks that
#   - the connection reaches the graphics pipeline (surfaces created),
#   - frames keep arriving at a minimum rate,
#   - the H.264 stream of every surface decodes with ffprobe.
#
# Needs: unreal-rdp with its headless session (gnome-shell), ffplay with SDL
# Wayland support, ffprobe.
# usage: tests/integration/probe_server.sh PROBE SERVER
# env:   TLS_CERT, TLS_KEY (default ~/.config/unreal-rdp/tls.{crt,key}),
#        PORT (3393), SECONDS_RUN (12), MIN_FPS (30), SIZE (1280x720)
set -u
probe=${1:?usage: $0 PROBE SERVER}
server=${2:?usage: $0 PROBE SERVER}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3393}
secs=${SECONDS_RUN:-12}
min_fps=${MIN_FPS:-30}
size=${SIZE:-1280x720}
work=$(mktemp -d)
srv=
app=
cleanup()
{
    [ -n "$app" ] && kill "$app" 2>/dev/null
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    rm -rf "$work"
}
trap cleanup EXIT

"$server" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
display=$(sed -n 's/.*wayland display \([^,]*\),.*/\1/p' "$work/server.log")
if [ -z "$display" ]; then
    echo "FAIL: server did not start"
    tail -20 "$work/server.log"
    exit 1
fi

mkdir "$work/dump"
"$probe" -s "$size" -t "$secs" --dump-h264 "$work/dump" 127.0.0.1:"$port" >"$work/probe.log" 2>&1 &
pr=$!
sleep 3  # the headless monitor exists once a client streams
WAYLAND_DISPLAY=$display SDL_VIDEODRIVER=wayland timeout $((secs - 2)) \
    ffplay -loglevel error -fs -f lavfi -i "testsrc2=size=$size:rate=120" >"$work/app.log" 2>&1 &
app=$!
wait "$pr"
rc=$?
grep -E '^(fps|total)' "$work/probe.log"
fail=0
if [ "$rc" -ne 0 ]; then
    echo "FAIL: probe exited with $rc"
    tail -5 "$work/probe.log"
    fail=1
fi
grep -q '^surface ' "$work/probe.log" || { echo "FAIL: no surfaces"; fail=1; }

# best one-second period, so start-up and the tail do not count
best=$(awk '/^fps/ { if ($2 > m) m = $2 } END { printf "%d", m }' "$work/probe.log")
if [ "${best:-0}" -lt "$min_fps" ]; then
    echo "FAIL: best rate $best fps, want at least $min_fps"
    fail=1
else
    echo "ok: best rate $best fps"
fi

n=0
for f in "$work"/dump/*.h264; do
    [ -e "$f" ] || break
    n=$((n + 1))
    frames=$(ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames \
        -of csv=p=0 "$f")
    if [ "${frames:-0}" -lt 1 ]; then
        echo "FAIL: $(basename "$f") does not decode"
        fail=1
    else
        echo "ok: $(basename "$f") decodes, $frames frame(s)"
    fi
done
[ "$n" -gt 0 ] || { echo "FAIL: no H.264 received"; fail=1; }

[ "$fail" -eq 0 ] && echo PASS || echo FAIL
exit "$fail"
