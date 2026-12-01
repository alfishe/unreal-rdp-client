#!/bin/bash
# Benchmark: does this machine receive and decode what the server sends,
# per desktop size, without falling behind?
#
# For each size urdpc-probe connects with --decode: every picture goes
# through the platform decoder as in urdpc (no window), and a frame is
# acknowledged once decoded, so a decoder that cannot keep up lowers the
# frame rate the server sends. After a warm-up it reports, from the steady
# part:
#   fps          frames received and decoded per second (median of
#                seconds, and the worst second)
#   decode       time to decode one frame (all its surfaces), p50/p95/max
#                of the per second figures, ms
#   errors       pictures the decoder refused
#   Mbit/s       what was received
# One line per size goes to stdout and is appended to RESULTS with the
# date, the commit and the machine, to compare runs over time.
#
# The server must be busy drawing: unreal-rdp's tests/bench/max_fps.sh with
# CLIENT=external runs a benchmark server with a full screen animation for
# one client. SERVER_CMD starts one per size (SIZE, DURATION and PORT are
# in its environment), e.g. over ssh:
#   SERVER_CMD='ssh HOST "cd unreal-rdp && CLIENT=external BIND=0.0.0.0 PORT=$PORT SIZES=$SIZE DURATION=$((DURATION+3)) tests/bench/max_fps.sh build"'
# Without SERVER_CMD it connects to HOST:PORT as it is, once per size.
#
# usage: tests/bench/decode.sh HOST
# env:   URDPC_PROBE (default: build/urdpc-probe), SIZES ("1920x1080
#        2560x1440 3840x2160"), DURATION (12 s, the first 4 are warm-up),
#        PORT (3395), SERVER_CMD, MIN_FPS (fail below it at any size),
#        RESULTS (scratch/bench/decode.tsv), KEEP=1 keeps the logs
set -u
host=${1:?usage: $0 HOST}
root=$(cd "$(dirname "$0")/../.." && pwd)
probe=${URDPC_PROBE:-$root/build/urdpc-probe}
sizes=${SIZES:-1920x1080 2560x1440 3840x2160}
secs=${DURATION:-12}
port=${PORT:-3395}
results=${RESULTS:-$root/scratch/bench/decode.tsv}
mkdir -p "$root/scratch" "$(dirname "$results")"
work=$(mktemp -d "$root/scratch/decode.XXXXXX")
[ -n "${KEEP:-}" ] || trap 'rm -rf "$work"' EXIT

# numbers of an unoptimised build mean nothing
bt=$(sed -n 's/^CMAKE_BUILD_TYPE:STRING=//p' "$(dirname "$probe")/CMakeCache.txt" 2>/dev/null)
case "$bt" in
Release | RelWithDebInfo | MinSizeRel) ;;
*)
    echo "$probe: build type \"$bt\" is not optimised (ALLOW_DEBUG=1 to measure anyway)" >&2
    [ -n "${ALLOW_DEBUG:-}" ] || exit 2
    ;;
esac
commit=$(git -C "$root" rev-parse --short HEAD 2>/dev/null || echo -)
git -C "$root" diff --quiet HEAD 2>/dev/null || commit="$commit+"
machine=$( (sysctl -n hw.model 2>/dev/null || uname -m) | tr ' ' '_')
[ -s "$results" ] || printf "date\tcommit\tmachine\tsize\tfps\tfps_min\tdec_p50\tdec_p95\tdec_max\terrors\tmbit\tserver_in\n" >"$results"

fail=0
printf "%-10s %7s %8s %20s %7s %7s %10s\n" size fps "worst s" "decode p50/p95/max" errors Mbit/s "server in"
for size in $sizes; do
    d=$work/$size
    mkdir -p "$d"
    srv=
    if [ -n "${SERVER_CMD:-}" ]; then
        SIZE=$size DURATION=$secs PORT=$port bash -c "$SERVER_CMD" >"$d/server.txt" 2>&1 &
        srv=$!
        # the server is up once it accepts connections
        for _ in $(seq 1 120); do
            nc -z -w 1 "$host" "$port" 2>/dev/null && break
            sleep 0.5
        done
    fi
    # the animation starts ~2 s after the connection: 3 s more than DURATION
    "$probe" --decode -s "$size" -t "$((secs + 3))" "$host:$port" >"$d/probe.log" 2>"$d/probe.err"
    [ -n "$srv" ] && wait "$srv"

    line=$(python3 - "$d" "$size" <<'PY'
import os, re, statistics, sys
d, size = sys.argv[1], sys.argv[2]
per = [l for l in open(d + "/probe.log") if l.startswith("fps ")]
steady = per[5:-1] or per
num = lambda pat: [float(m.group(1)) for l in steady for m in [re.search(pat, l)] if m]
fps = num(r"^fps +([0-9.]+)")
mbit = num(r"^fps +[0-9.]+ +([0-9.]+) Mbit")
p50, p95, mx = num(r"decode p50 +([0-9.]+)"), num(r"decode p50 +[0-9.]+ p95 +([0-9.]+)"), num(r"max +([0-9.]+) ms$")
total = [l for l in open(d + "/probe.log") if l.startswith("decode:")]
errors = re.search(r"([0-9]+) error", total[0]).group(1) if total else "-"
# the server's own figure, when SERVER_CMD ran max_fps.sh: frames captured
srv_in = "-"
if os.path.exists(d + "/server.txt"):
    for l in open(d + "/server.txt"):
        f = l.split()
        if f and f[0] == size and len(f) > 5:
            srv_in = f[5]
med = lambda v: statistics.median(v) if v else 0.0
print("\t".join([size, "%.1f" % med(fps), "%.1f" % (min(fps) if fps else 0), "%.2f" % med(p50),
                 "%.2f" % med(p95), "%.2f" % (max(mx) if mx else 0), errors, "%.1f" % med(mbit), srv_in]))
PY
)
    IFS=$'\t' read -r s f fmin p50 p95 mx err mb sin <<<"$line"
    printf "%-10s %7s %8s %20s %7s %7s %10s\n" "$s" "$f" "$fmin" "$p50/$p95/$mx" "$err" "$mb" "$sin"
    printf "%s\t%s\t%s\t%s\n" "$(date +%F_%T)" "$commit" "$machine" "$line" >>"$results"
    if grep -q "no platform decoder\|failed:" "$d/probe.err"; then
        echo "FAIL: $size: $(grep -m1 "no platform decoder\|failed:" "$d/probe.err")"
        fail=1
    fi
    if [ "$err" != 0 ]; then
        echo "FAIL: $size: $err decode error(s)"
        fail=1
    fi
    if [ -n "${MIN_FPS:-}" ] && ! python3 -c "import sys; sys.exit(0 if float('$f') >= float('$MIN_FPS') else 1)"; then
        echo "FAIL: $size: $f fps, below MIN_FPS $MIN_FPS"
        fail=1
    fi
done
echo "results: $results"
exit $fail
