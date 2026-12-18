#!/bin/bash
# Integration test: what urdpc does when its connection ends (Linux).
#
#   1. the network goes away (packets dropped) and comes back: the window
#      stays, the session is connected to again, in the same process
#   2. the server closes or resets the connection, or says that another one
#      took over: urdpc ends and does not connect again
#   3. SIGTERM (as the window's close) while it waits to connect again, and
#      while the server accepts but says nothing: it ends at once
#
# Everything runs in a network namespace of its own, on a private Xvfb: the
# host's network and firewall are not touched.
# Needs: sudo without a password (unshare -n, nft), Xvfb, openssl.
# usage: tests/integration/reconnect.sh URDPC FAKE_RDP_SERVER
# env:   KEEP=1 keeps the work directory
set -u
urdpc=$(realpath "${1:?usage: $0 URDPC FAKE_RDP_SERVER}")
fake=$(realpath "${2:?usage: $0 URDPC FAKE_RDP_SERVER}")
if [ -z "${URDPC_TEST_NETNS:-}" ]; then
    exec sudo -n unshare -n -- sudo -n -u "$USER" env URDPC_TEST_NETNS=1 KEEP="${KEEP:-}" HOME="$HOME" \
        bash "$0" "$urdpc" "$fake"
fi
[ "$(ip -o link | wc -l)" = 1 ] || { echo "FAIL: not in a network namespace of its own"; exit 1; }
sudo -n ip link set lo up
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/reconnect.XXXXXX")
port=3393
pids=()
cleanup()
{
    for p in "${pids[@]}"; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    if [ -n "${KEEP:-}" ]; then echo "kept: $work"; else rm -rf "$work"; fi
}
trap cleanup EXIT
fail=0
check()  # WHAT COMMAND...
{
    local what=$1
    shift
    if "$@"; then echo "PASS: $what"; else echo "FAIL: $what"; fail=1; fi
}
until_line()  # FILE TEXT SECONDS
{
    for _ in $(seq 1 $(($3 * 10))); do grep -q "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done
    return 1
}
ends_within()  # PID SECONDS
{
    for _ in $(seq 1 $(($2 * 10))); do kill -0 "$1" 2>/dev/null || return 0; sleep 0.1; done
    return 1
}
alive() { kill -0 "$1" 2>/dev/null; }
accepted() { grep -c accepted "$work/$1.server"; }

openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=test -keyout "$work/key" -out "$work/crt" 2>/dev/null
exec 5>"$work/display"
Xvfb -displayfd 5 -screen 0 1280x800x24 -nolisten tcp >"$work/xvfb.log" 2>&1 &
pids+=($!)
for _ in $(seq 1 50); do [ -s "$work/display" ] && break; sleep 0.1; done
[ -s "$work/display" ] || { echo "FAIL: no Xvfb"; exit 1; }
export DISPLAY=:$(cat "$work/display")
unset WAYLAND_DISPLAY
export XDG_CONFIG_HOME=$work/config SDL_VIDEODRIVER=x11

# NAME SERVER_ARGS...: a server and urdpc on it; $srv, $cli
start()
{
    local name=$1
    shift
    "$fake" $port "$work/crt" "$work/key" "$@" >"$work/$name.server" 2>&1 &
    srv=$!
    pids+=($srv)
    until_line "$work/$name.server" listening 5 || echo "FAIL: no server"
    # no system bus in here: the window is SDL's
    URDPC_PASSWORD=x "$urdpc" -u test --decoder sw --presenter sdl --no-audio --no-clipboard --trust-any-cert \
        127.0.0.1:$port >"$work/$name.client" 2>&1 &
    cli=$!
    pids+=($cli)
}
stop()
{
    kill "$cli" "$srv" 2>/dev/null
    wait "$cli" "$srv" 2>/dev/null
}
network()  # off|on
{
    if [ "$1" = off ]; then
        sudo -n nft -f - <<<"table inet t { chain c { type filter hook input priority 0; tcp dport $port drop; tcp sport $port drop; }; }"
    else
        sudo -n nft delete table inet t
    fi
}

start loss
check "the desktop shows" until_line "$work/loss.server" "connection 1: desktop up" 20
[ $fail = 0 ] || { tail -n 15 "$work"/loss.client "$work"/loss.server; exit 1; }
sleep 1
network off
check "the loss is noticed within 30 s" until_line "$work/loss.client" "connecting again" 30
check "the window stays" alive "$cli"
sleep 3
network on
check "the desktop shows again" until_line "$work/loss.server" "connection [2-9][0-9]*: desktop up" 30
check "connected again" until_line "$work/loss.client" "connected again" 30
sleep 2
check "the same process goes on" alive "$cli"
network off
check "a second loss is noticed" eval 'for _ in $(seq 1 300); do [ "$(grep -c "connecting again" "$work/loss.client")" -ge 2 ] && break; sleep 0.1; done; [ "$(grep -c "connecting again" "$work/loss.client")" -ge 2 ]'
sleep 2
kill -TERM "$cli"
check "ends at once while it waits to connect" ends_within "$cli" 3
network on
stop

for how in close reset other; do
    start "$how" 1500 "$how"
    check "$how: the desktop shows" until_line "$work/$how.server" "desktop up" 20
    check "$how: urdpc ends" ends_within "$cli" 6
    check "$how: no second connection" [ "$(accepted "$how")" = 1 ]
    stop
done

start silent 0 silent
check "silent server: accepted" until_line "$work/silent.server" accepted 20
sleep 1
kill -TERM "$cli"
check "silent server: ends at once" ends_within "$cli" 3
stop

if [ $fail -ne 0 ]; then
    for f in "$work"/*.client "$work"/*.server; do echo "== $(basename "$f")"; tail -n 15 "$f"; done
fi
[ $fail = 0 ] && echo "all passed"
exit $fail
