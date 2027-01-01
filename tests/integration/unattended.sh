#!/bin/bash
# Integration test: urdpc without a window (SDL_VIDEODRIVER=dummy) asks
# nothing in one (Linux, macOS).
#
#   1. a refused password ends urdpc with status 1 and the reason: no login
#      form, no second connection
#   2. the same with another login remembered for the server: not tried
#   3. a changed certificate ends it: no message box
#
# usage: tests/integration/unattended.sh URDPC FAKE_RDP_SERVER
# env:   KEEP=1 keeps the work directory
set -u
urdpc=${1:?usage: $0 URDPC FAKE_RDP_SERVER}
fake=${2:?usage: $0 URDPC FAKE_RDP_SERVER}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/unattended.XXXXXX")
srv=
cli=
cleanup()
{
    for p in $cli $srv; do kill -KILL "$p" 2>/dev/null; done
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

openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=test -keyout "$work/key" -out "$work/crt" 2>/dev/null ||
    { echo "FAIL: openssl"; exit 1; }
# a free port: the server says so, or ends
for _ in $(seq 1 20); do
    port=$((20000 + RANDOM % 20000))
    "$fake" $port "$work/crt" "$work/key" 200 denied >"$work/server" 2>&1 &
    srv=$!
    for _ in $(seq 1 100); do
        grep -q listening "$work/server" && break 2
        kill -0 "$srv" 2>/dev/null || break
        sleep 0.1
    done
    kill "$srv" 2>/dev/null
    wait "$srv" 2>/dev/null
    srv=
done
[ -n "$srv" ] || { echo "FAIL: no server"; exit 1; }

export URDPC_CONFIG_DIR=$work/config URDPC_FRONTEND=sdl SDL_VIDEODRIVER=dummy
unset URDPC_PASSWORD URDPC_NO_NATIVE_DIALOGS URDPC_NO_WEB_DIALOGS
mkdir -p "$URDPC_CONFIG_DIR"

accepted() { grep -c accepted "$work/server"; }
# NAME: urdpc until it ends by itself; $code: its status, or "hung"
run()
{
    local before
    before=$(accepted)
    "$urdpc" -u test -p wrong --decoder sw --presenter sdl --no-audio --no-clipboard \
        127.0.0.1:$port >"$work/$1.client" 2>&1 </dev/null &
    cli=$!
    code=hung
    for _ in $(seq 1 400); do
        if ! kill -0 "$cli" 2>/dev/null; then
            wait "$cli"
            code=$?
            break
        fi
        sleep 0.1
    done
    [ "$code" = hung ] && kill -KILL "$cli" && wait "$cli" 2>/dev/null
    cli=
    connections=$(($(accepted) - before))
}

run refused
check "refused: ends with status 1 ($code)" [ "$code" = 1 ]
check "refused: says why" grep -q "The server refused the user name or password" "$work/refused.client"
check "refused: one connection ($connections)" [ "$connections" = 1 ]

printf '127.0.0.1:%s\ttest\tremembered\n' $port >"$URDPC_CONFIG_DIR/logins"
chmod 600 "$URDPC_CONFIG_DIR/logins"
cp "$URDPC_CONFIG_DIR/logins" "$work/logins"
run remembered
check "remembered login: ends with status 1 ($code)" [ "$code" = 1 ]
check "remembered login: not tried ($connections)" [ "$connections" = 1 ]
check "remembered login: kept" cmp -s "$URDPC_CONFIG_DIR/logins" "$work/logins"

# the certificate remembered at the first connection becomes another one
awk '{ gsub(/[0-9a-fA-F]/, "0", $2); print }' "$URDPC_CONFIG_DIR/known_hosts" >"$work/known"
cp "$work/known" "$URDPC_CONFIG_DIR/known_hosts"
run changed
check "changed certificate: ends with an error ($code)" [ "$code" != 0 -a "$code" != hung ]
check "changed certificate: not trusted" grep -q "was not trusted" "$work/changed.client"
check "changed certificate: one connection ($connections)" [ "$connections" = 1 ]
check "changed certificate: the old one stays remembered" cmp -s "$URDPC_CONFIG_DIR/known_hosts" "$work/known"

if [ $fail -ne 0 ]; then
    for f in "$work"/*.client "$work/server"; do echo "== $(basename "$f")"; tail -n 15 "$f"; done
fi
[ $fail = 0 ] && echo "all passed"
exit $fail
