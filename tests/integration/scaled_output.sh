#!/bin/bash
# Integration test: surfaces mapped to an output target of another size
# (MAP_SURFACE_TO_SCALED_OUTPUT, [MS-RDPEGFX] 2.2.2.22), over a connection
# and on each way urdpc presents pictures.
#
# The fake server shows a canvas and a video surface scaled up, down and
# with another aspect ratio, mapped again while shown, and mapped without
# scaling; check_scaled.py compares urdpc's snapshots with that.
#
# Linux: on a private Xvfb; where mutter is, also on a headless Wayland
# session of its own (the layers mode). macOS: on the logged-in desktop.
# Windows has no fake server: run it elsewhere (ssh -R PORT:127.0.0.1:PORT)
# and check the snapshots there taken with the script printed by SHOW=1.
# Needs: openssl, python3; Linux: Xvfb.
# usage: tests/integration/scaled_output.sh URDPC FAKE_RDP_SERVER [NAME...]
#   NAME: only these runs (see the end of the script)
# env:   PORT (3393), KEEP=1 keeps the work directory
set -u
urdpc=${1:?usage: $0 URDPC FAKE_RDP_SERVER [NAME...]}
fake=${2:?usage: $0 URDPC FAKE_RDP_SERVER [NAME...]}
shift 2
only=" $* "
port=${PORT:-3393}
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
stream=$root/tests/data/h264/baseline_176x144.h264
# a snapshot a second: each of the three phases (3 s) is met, however long the connection takes
script=$(for i in 1 2 3 4 5 6 7 8 9 10 11; do printf '%d:snapshot=@/%02d.bmp,' $i $i; done)12:quit
if [ -n "${SHOW:-}" ]; then echo "$script"; exit 0; fi
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/scaled.XXXXXX")
pids=()
cleanup()
{
    for p in ${pids[@]+"${pids[@]}"}; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ -n "${KEEP:-}" ]; then echo "kept: $work"; else rm -rf "$work"; fi
}
trap cleanup EXIT
wait_for()  # FILE TEXT
{
    for _ in $(seq 1 100); do grep -q "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done
    return 1
}
fail=0

openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=test -keyout "$work/key" -out "$work/crt" 2>/dev/null
"$fake" "$port" "$work/crt" "$work/key" 0 "scaled=$stream" >"$work/server" 2>&1 &
pids+=($!)
wait_for "$work/server" listening || { echo "FAIL: no server"; cat "$work/server"; exit 1; }
export XDG_CONFIG_HOME=$work/config

# NAME WANT URDPC_ARGS...: WANT, what urdpc's log must say it presents with
run()
{
    local name=$1 want=$2
    shift 2
    [ "$only" = "  " ] || case "$only" in *" $name "*) ;; *) return ;; esac
    mkdir -p "$work/$name"
    local soft=
    case " $* " in *" linear "*) soft=--soft ;; esac
    # its own time is 12 s; one that hangs is killed
    URDPC_PASSWORD=x "$urdpc" -u test --no-audio --no-clipboard --trust-any-cert --no-resize "$@" \
        --script "${script//@/$work/$name}" "127.0.0.1:$port" >"$work/$name.log" 2>&1 &
    local cli=$!
    ( sleep 40; kill -9 $cli 2>/dev/null ) &
    local guard=$!
    wait $cli
    local rc=$?
    kill $guard 2>/dev/null
    wait $guard 2>/dev/null
    if grep -qi "$want" "$work/$name.log"; then
        echo "-- $name"
    else
        echo "FAIL: $name: not presented with \"$want\""
        fail=1
    fi
    if ! python3 "$here/check_scaled.py" $soft "$work/$name"/*.bmp || [ $rc -ne 0 ]; then
        echo "FAIL: $name (urdpc's exit code $rc)"
        tail -n 12 "$work/$name.log"
        fail=1
    fi
}

if [ "$(uname)" = Darwin ]; then
    run layers "layers" --presenter layers
    run render "metal" --presenter render
    run render-sw "metal" --presenter render --decoder sw -s 800x600
    run sdl "sdl" --presenter sdl
    run linear "layers" --presenter layers --scale-filter linear
else
    exec 5>"$work/display"
    Xvfb -displayfd 5 -screen 0 1400x900x24 -nolisten tcp >"$work/xvfb.log" 2>&1 &
    pids+=($!)
    for _ in $(seq 1 50); do [ -s "$work/display" ] && break; sleep 0.1; done
    [ -s "$work/display" ] || { echo "FAIL: no Xvfb"; exit 1; }
    export DISPLAY=:$(cat "$work/display") SDL_VIDEODRIVER=x11
    unset WAYLAND_DISPLAY
    run render "vulkan" --presenter render
    run render-sw "vulkan" --presenter render --decoder sw -s 800x600
    run sdl "sdl" --presenter sdl
    run linear "vulkan" --presenter render --scale-filter linear
    run sdl-sw "sdl" --presenter sdl --decoder sw -s 800x600
    if command -v mutter >/dev/null; then
        export WAYLAND_DISPLAY=urdpc-scaled-$$ SDL_VIDEODRIVER=wayland
        # its own PID kept: ending dbus-run-session leaves mutter running
        dbus-run-session -- sh -c 'echo $$ >"$1"; exec mutter --headless --wayland --no-x11 \
            --virtual-monitor 1400x900 --wayland-display "$WAYLAND_DISPLAY"' sh "$work/mutter.pid" >"$work/mutter.log" 2>&1 &
        for _ in $(seq 1 50); do [ -s "$work/mutter.pid" ] && break; sleep 0.1; done
        pids+=($(cat "$work/mutter.pid"))
        for _ in $(seq 1 100); do [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ] && break; sleep 0.1; done
        run wayland-layers "layers" --presenter layers
        # by name only: a swap chain on NVIDIA in a headless stock mutter 50
        # stalls for seconds now and then (its frame clock)
        case "$only" in *" wayland-render "*) run wayland-render "vulkan" --presenter render ;; esac
    else
        echo "no mutter: the Wayland layers not checked"
    fi
fi
[ $fail = 0 ] && echo "all passed"
exit $fail
