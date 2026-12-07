#!/bin/bash
# Integration test: urdpc when the GPU hangs under its Vulkan presenter.
#
# Starts an unreal-rdp server in headless mode on loopback and connects urdpc
# on a private X server (xvfb-run) with URDPC_TEST_VK_HANG=N: the N-th frame's
# GPU work waits for an event no one sets, as on a GPU that hangs; a test
# pattern plays in the session meanwhile (ffplay), so that frames keep coming
# (a still desktop presents nothing, and nothing waits). urdpc must
# not freeze: it gives up within the presenter's deadline (3 s) and says so.
#
# Needs: unreal-rdp with its headless session (gnome-shell), xvfb-run, a
# Vulkan device that presents to Xvfb (NVIDIA's does), ffplay with SDL
# Wayland support.
#
# What hangs on the GPU cannot be freed, so urdpc starts itself again
# without the GPU (app/gpu_fallback.h): decoding on the CPU, SDL's software
# renderer, the same login. The session must go on there: pictures shown
# (stats, a snapshot of the test pattern), and urdpc ends at its script's
# quit with exit code 0.
# usage: tests/integration/gpu_hang.sh URDPC SERVER
# env:   TLS_CERT, TLS_KEY (default ~/.config/unreal-rdp/tls.{crt,key}),
#        PORT (3396), FRAME (10), LIMIT (45 s for urdpc in all), KEEP=1 keeps the work directory
set -u
urdpc=${1:?usage: $0 URDPC SERVER}
server=${2:?usage: $0 URDPC SERVER}
cert=${TLS_CERT:-$HOME/.config/unreal-rdp/tls.crt}
key=${TLS_KEY:-$HOME/.config/unreal-rdp/tls.key}
port=${PORT:-3396}
frame=${FRAME:-10}
limit=${LIMIT:-45}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/gpu_hang.XXXXXX")
srv=
app=
cleanup()
{
    [ -n "$app" ] && kill "$app" 2>/dev/null
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    [ -n "${KEEP:-}" ] || rm -rf "$work"
}
trap cleanup EXIT

timeout 150 "$server" --session headless --bind 127.0.0.1 --port "$port" \
    --cert "$cert" --key "$key" --insecure-no-auth >"$work/server.log" 2>&1 &
srv=$!
for _ in $(seq 1 60); do grep -q listening "$work/server.log" && break; sleep 0.5; done
if ! grep -q listening "$work/server.log"; then
    echo "FAIL: server did not start"
    tail -20 "$work/server.log"
    exit 1
fi

display=$(sed -n 's/.*wayland display \([^,]*\),.*/\1/p' "$work/server.log")

start=$(date +%s)
URDPC_TEST_VK_HANG=$frame timeout -s KILL "$limit" xvfb-run -a -s "-screen 0 1280x720x24" \
    "$urdpc" -u user -p x --trust-any-cert --stats --script "16:snapshot=$work/snap.bmp,20:quit" \
    127.0.0.1:"$port" >"$work/urdpc.log" 2>&1 &
cl=$!
for _ in $(seq 1 40); do grep -q "session active" "$work/urdpc.log" && break; sleep 0.25; done
sleep 2  # the headless monitor exists once a client streams
WAYLAND_DISPLAY=$display SDL_VIDEODRIVER=wayland timeout "$limit" \
    ffplay -loglevel error -an -fs -f lavfi -i "testsrc2=size=1280x720:rate=60" >"$work/app.log" 2>&1 &
app=$!
wait "$cl"
rc=$?
took=$(( $(date +%s) - start ))
grep -E "presenter|made to hang|hangs|again|session" "$work/urdpc.log"
fail=0
if ! grep -q "presenter vulkan" "$work/urdpc.log"; then
    echo "SKIP: no Vulkan presenter here"
    exit 77
fi
grep -q "made to hang" "$work/urdpc.log" || { echo "FAIL: no frame made to hang (the session drew fewer than $frame?)"; fail=1; }
grep -q "the GPU hangs, nothing can be shown" "$work/urdpc.log" || { echo "FAIL: urdpc did not say the GPU hangs"; fail=1; }
# the image started again: no GPU, the session on with the same login
after=$(sed -n '/started again without the GPU/,$p' "$work/urdpc.log")
if [ -z "$after" ]; then
    echo "FAIL: urdpc did not start again without the GPU"
    fail=1
else
    echo "$after" | grep -q "presenter sdl software" || { echo "FAIL: not SDL's software renderer after the hang"; fail=1; }
    echo "$after" | grep -qE "decoder: [^ ]+ \(software" || { echo "FAIL: not decoding on the CPU after the hang"; echo "$after" | grep -a "decoder" | head -3; fail=1; }
    echo "$after" | grep -q "session active" || { echo "FAIL: no session after the hang"; fail=1; }
    shown=$(echo "$after" | sed -n 's/.*stats frames shown \([0-9]*\).*/\1/p' | awk '{s += $1} END {print s + 0}')
    echo "pictures shown without the GPU: $shown"
    [ "$shown" -ge 30 ] || { echo "FAIL: fewer than 30 pictures shown without the GPU"; fail=1; }
    if [ -s "$work/snap.bmp" ]; then
        colours=$(python3 -c '
import sys
d = open(sys.argv[1], "rb").read()
off = int.from_bytes(d[10:14], "little")
px = d[off:]
print(len(set(px[i:i + 3] for i in range(0, min(len(px), 3000000), 12))))' "$work/snap.bmp")
        echo "snapshot without the GPU: $colours colours"
        [ "$colours" -ge 50 ] || { echo "FAIL: the snapshot is not the test pattern ($colours colours)"; fail=1; }
    else
        echo "FAIL: no snapshot without the GPU"
        fail=1
    fi
fi
if [ "$rc" -eq 137 ]; then
    echo "FAIL: urdpc still running after $limit s (killed)"
    fail=1
elif [ "$rc" -ne 0 ]; then
    echo "FAIL: urdpc exited with $rc, want 0 (its script's quit)"
    fail=1
fi
[ "$fail" -eq 0 ] && echo "ok: urdpc went on without the GPU after it hung, ended with 0 in $took s"
[ "$fail" -eq 0 ] || tail -20 "$work/urdpc.log"
exit "$fail"
