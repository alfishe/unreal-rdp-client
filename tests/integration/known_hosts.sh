#!/bin/bash
# Integration test: server certificate checks (trust on first use).
#
# Starts an unreal-rdp server with one self-signed certificate, then with
# another, and connects urdpc-probe --known-hosts FILE:
#   1. first connection: accepted, the certificate is remembered in FILE
#   2. same certificate again: accepted, FILE unchanged
#   3. a different certificate: refused, FILE unchanged
#   4. the same with --trust-any-cert: accepted, FILE unchanged
#   5. without --known-hosts (no check): accepted
#
# Needs: unreal-rdp with its headless session (gnome-shell), openssl.
# usage: tests/integration/known_hosts.sh PROBE SERVER
# env:   PORT (3394), KEEP=1 keeps the work directory
set -u
probe=${1:?usage: $0 PROBE SERVER}
server=${2:?usage: $0 PROBE SERVER}
port=${PORT:-3394}
root=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$root/scratch"
work=$(mktemp -d "$root/scratch/known_hosts.XXXXXX")
srv=
cleanup()
{
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    [ -n "${KEEP:-}" ] || rm -rf "$work"
}
trap cleanup EXIT

fail=0
bad()
{
    echo "FAIL: $*"
    fail=1
}

for c in a b; do
    openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj "/CN=test-$c" \
        -keyout "$work/$c.key" -out "$work/$c.crt" >/dev/null 2>&1 || { echo "FAIL: openssl"; exit 1; }
done

# CERT: server with that certificate
start_server()
{
    [ -n "$srv" ] && kill -TERM "$srv" 2>/dev/null && wait "$srv" 2>/dev/null
    "$server" --session headless --bind 127.0.0.1 --port "$port" \
        --cert "$work/$1.crt" --key "$work/$1.key" --insecure-no-auth >"$work/server-$1.log" 2>&1 &
    srv=$!
    for _ in $(seq 1 60); do grep -q listening "$work/server-$1.log" && break; sleep 0.5; done
}

# NAME ARGS...: runs the probe, returns its status
run()
{
    local name=$1
    shift
    "$probe" -s 1280x720 -t 3 "$@" 127.0.0.1:"$port" >"$work/$name.log" 2>&1
}

kh=$work/known_hosts
start_server a
run first --known-hosts "$kh" || bad "first connection refused"
grep -q "remembered" "$work/first.log" || bad "first connection: not remembered"
[ "$(wc -l <"$kh" 2>/dev/null)" -eq 1 ] || bad "known_hosts should have one line"
cp "$kh" "$work/kh.1"
run again --known-hosts "$kh" || bad "known certificate refused"
grep -q "certificate:" "$work/again.log" && bad "known certificate: should be silent"
cmp -s "$kh" "$work/kh.1" || bad "known_hosts changed on a known certificate"

start_server b
run changed --known-hosts "$kh" && bad "a changed certificate was accepted"
grep -q "certificate changed" "$work/changed.log" || bad "changed: no reason given"
grep -q "^reset graphics" "$work/changed.log" && bad "changed: the session went on"
cmp -s "$kh" "$work/kh.1" || bad "known_hosts changed on a refused certificate"
run trusted --known-hosts "$kh" --trust-any-cert || bad "--trust-any-cert refused"
grep -q "not checked" "$work/trusted.log" || bad "--trust-any-cert: no note"
cmp -s "$kh" "$work/kh.1" || bad "--trust-any-cert wrote known_hosts"
run unchecked || bad "no --known-hosts: refused"

if [ $fail -ne 0 ]; then
    for f in first again changed trusted unchecked; do
        echo "--- $f"
        grep -v "^fps" "$work/$f.log" | tail -8
    done
fi
[ $fail -eq 0 ] && echo PASS
exit $fail
