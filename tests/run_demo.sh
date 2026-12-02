#!/bin/bash
#
# run_demo.sh - end-to-end scenario test using the REAL ./server and ./client
# binaries.  Every client runs as a background process whose stdin is a named
# pipe (FIFO); the script "types" commands into the pipes and then looks for the
# expected text in each client's captured output.
#
#   make demo            (or)   bash tests/run_demo.sh
#   PORT=6000 bash tests/run_demo.sh      # choose the TCP port
#
# Prints PASS/FAIL per scenario; exit status 0 only if everything passed.

set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 1
if [ ! -x ./server ] || [ ! -x ./client ]; then
    echo "build first:  make"
    exit 1
fi

TMP=$(mktemp -d /tmp/osmsg_demo.XXXXXX)
PORT=${PORT:-$((20000 + RANDOM % 20000))}
PASS=0
FAIL=0
RC=0

# ------------------------------------------------------------------ helpers
ok()  { echo "PASS: $1"; PASS=$((PASS + 1)); }
bad() { echo "FAIL: $1"; FAIL=$((FAIL + 1)); }

# result <name> <0|1>   (0 = scenario passed)
result() { if [ "$2" -eq 0 ]; then ok "$1"; else bad "$1"; fi; }

# wait_for <file> <fixed text> [tenths of a second]   -> 0 once the text appears
wait_for() {
    local f=$1 p=$2 n=${3:-50}
    while [ "$n" -gt 0 ]; do
        grep -qF -- "$p" "$f" 2>/dev/null && return 0
        sleep 0.1
        n=$((n - 1))
    done
    return 1
}

# wait_for_re <file> <extended regex>
wait_for_re() {
    local f=$1 p=$2 n=50
    while [ "$n" -gt 0 ]; do
        grep -qE -- "$p" "$f" 2>/dev/null && return 0
        sleep 0.1
        n=$((n - 1))
    done
    return 1
}

# line_no <file> <fixed text>  -> first matching line number (0 if none)
line_no() {
    local n
    n=$(grep -nF -- "$2" "$1" 2>/dev/null | head -1 | cut -d: -f1)
    echo "${n:-0}"
}

# start_client <name>   : client process reading commands from a FIFO
start_client() {
    local name=$1
    mkfifo "$TMP/in_$name"
    sleep 3600 > "$TMP/in_$name" &          # keeps the FIFO open for writing
    echo $! > "$TMP/hold_$name"
    disown $!                               # so bash does not print "Killed" when we stop it
    ./client < "$TMP/in_$name" > "$TMP/out_$name" 2>&1 &
    echo $! > "$TMP/pid_$name"
}

# say <name> <command...> : type a line into that client
say() {
    local n=$1
    shift
    echo "$*" > "$TMP/in_$n"
}

# connect <name> <user>
connect() { say "$1" "connect 127.0.0.1 $2 $PORT"; }

# wait_exit <name> [tenths] : wait for the process; sets RC to its exit status
wait_exit() {
    local pid n=${2:-60}
    pid=$(cat "$TMP/pid_$1")
    while kill -0 "$pid" 2>/dev/null; do
        n=$((n - 1))
        if [ "$n" -le 0 ]; then
            kill -9 "$pid" 2>/dev/null
            RC=137
            return 1
        fi
        sleep 0.1
    done
    wait "$pid" 2>/dev/null
    RC=$?
    return 0
}

# start_server <logname> : server reading console commands from a FIFO
start_server() {
    local name=$1
    rm -f "$TMP/in_$name"
    mkfifo "$TMP/in_$name"
    sleep 3600 > "$TMP/in_$name" &
    echo $! > "$TMP/hold_$name"
    disown $!
    ./server "$PORT" "$ROOT/users.txt" "$TMP/messages.db" < "$TMP/in_$name" > "$TMP/out_$name" 2>&1 &
    echo $! > "$TMP/pid_$name"
}

cleanup() {
    local f
    for f in "$TMP"/hold_* "$TMP"/pid_*; do
        [ -f "$f" ] && kill -9 "$(cat "$f")" 2>/dev/null
    done
    wait 2>/dev/null
    if [ "$FAIL" -eq 0 ]; then rm -rf "$TMP"; fi
}
trap cleanup EXIT

# --------------------------------------------------------------- scenarios
echo "== demo: server on port $PORT, files in $TMP =="

# S1 ---------------------------------------------------------------------
start_server srv1
wait_for "$TMP/out_srv1" "listening on port $PORT"
result "S1  server starts and listens" $?

# S2 ---------------------------------------------------------------------
start_client alice
connect alice alice
r=0
wait_for "$TMP/out_alice" "valid user confirmed" || r=1
wait_for "$TMP/out_alice" "No unread messages." || r=1
wait_for "$TMP/out_srv1" "user alice connected" || r=1
result "S2  valid login: confirmation, unread notice, server log" $r

# S3 ---------------------------------------------------------------------
for u in bob carol dave eve frank; do start_client "$u"; done
for u in bob carol dave eve frank; do connect "$u" "$u"; done
r=0
for u in bob carol dave eve frank; do
    wait_for "$TMP/out_$u" "valid user confirmed" || r=1
done
say alice getuserlist
wait_for "$TMP/out_alice" "Connected users: alice,bob,carol,dave,eve,frank" || r=1
result "S3  6 clients connected concurrently; getuserlist shows all" $r

# S4 ---------------------------------------------------------------------
say alice "sendmessage bob hello bob, are you there?"
r=0
wait_for "$TMP/out_bob" "Message from alice: hello bob, are you there?" || r=1
wait_for "$TMP/out_alice" "delivered to bob" || r=1
wait_for "$TMP/out_srv1" "alice -> bob: message sent (delivered)" || r=1
say bob "sendmessage alice hi alice, yes"
wait_for "$TMP/out_alice" "Message from bob: hi alice, yes" || r=1
result "S4  real-time delivery in both directions" $r

# S5 ---------------------------------------------------------------------
start_client alice2
connect alice2 alice
r=0
wait_for "$TMP/out_alice2" "already connected" || r=1
wait_exit alice2 || r=1
[ "$RC" -eq 1 ] || r=1
say alice getuserlist                       # original session unaffected
wait_for "$TMP/out_alice" "Connected users: alice,bob,carol,dave,eve,frank" || r=1
result "S5  duplicate login rejected, original session unaffected" $r

# S6 ---------------------------------------------------------------------
start_client mal
connect mal mallory
r=0
wait_for "$TMP/out_mal" "unknown user 'mallory'" || r=1
wait_exit mal || r=1
[ "$RC" -eq 1 ] || r=1
result "S6  unknown username rejected with clear error, client exits" $r

# S7 ---------------------------------------------------------------------
say alice "sendmessage zed hi"
r=0
wait_for "$TMP/out_alice" "Error: unknown user 'zed'" || r=1
say alice "sendmessage bad|name hi"
wait_for "$TMP/out_alice" "Error: invalid user name 'bad|name'" || r=1
say alice "getmessages zed"
sleep 0.3
[ "$(grep -cF "Error: unknown user 'zed'" "$TMP/out_alice")" -ge 2 ] || r=1
say alice "deletemessages zed"
sleep 0.3
[ "$(grep -cF "Error: unknown user 'zed'" "$TMP/out_alice")" -ge 3 ] || r=1
result "S7  invalid user: error for sendmessage/getmessages/deletemessages" $r

# S8 ---------------------------------------------------------------------
say dave shutdown
r=0
wait_exit dave || r=1
[ "$RC" -eq 0 ] || r=1
wait_for "$TMP/out_srv1" "user dave disconnected" || r=1
say alice "sendmessage dave while you were away 1"
say alice "sendmessage dave while you were away 2"
wait_for "$TMP/out_alice" "queued for dave (offline)" || r=1
start_client dave2
connect dave2 dave
wait_for "$TMP/out_dave2" "Message from alice: while you were away 1" || r=1
wait_for "$TMP/out_dave2" "Message from alice: while you were away 2" || r=1
wait_for "$TMP/out_dave2" "2 unread message(s)" || r=1
[ "$(line_no "$TMP/out_dave2" "away 1")" -lt "$(line_no "$TMP/out_dave2" "away 2")" ] || r=1
result "S8  offline messages delivered, in order, at next login" $r

# S9 ---------------------------------------------------------------------
say alice "getmessages bob"
r=0
wait_for "$TMP/out_alice" "end of history (2 message(s))" || r=1
wait_for_re "$TMP/out_alice" '^\[20[0-9]{2}-[0-9]{2}-[0-9]{2} [0-9:]{8}\] You -> bob: hello bob, are you there\?' || r=1
wait_for_re "$TMP/out_alice" '\] bob -> You: hi alice, yes' || r=1
[ "$(line_no "$TMP/out_alice" "You -> bob: hello bob")" -lt "$(line_no "$TMP/out_alice" "bob -> You: hi alice")" ] || r=1
result "S9  getmessages: both directions, timestamps, correct order" $r

# S10 --------------------------------------------------------------------
say alice "deletemessages bob"
r=0
wait_for "$TMP/out_alice" "deleted 2 message(s)" || r=1
say alice "getmessages bob"
wait_for "$TMP/out_alice" "(no messages)" || r=1
say bob "getmessages alice"
wait_for "$TMP/out_bob" "(no messages)" || r=1
grep -qE '\|(alice\|bob|bob\|alice)\|' "$TMP/messages.db" && r=1
grep -qF "while you were away 1" "$TMP/messages.db" || r=1     # others untouched
result "S10 deletemessages removes the conversation from the server DB" $r

# S11 --------------------------------------------------------------------
say alice "sendmessage carol   spaces   and | pipes  stay"
r=0
wait_for "$TMP/out_carol" "Message from alice: spaces   and | pipes  stay" || r=1
LONG=$(head -c 1100 /dev/zero | tr '\0' 'x')
say alice "sendmessage carol $LONG"
wait_for "$TMP/out_alice" "message too long" || r=1
result "S11 message with spaces/pipes ok; 1100-char message rejected" $r

# S12 --------------------------------------------------------------------
say alice "sendmessage bob c1"
say bob "sendmessage carol c2"
say carol "sendmessage dave c3"
say eve "sendmessage frank c4"
say frank "sendmessage alice c5"
say dave2 "sendmessage eve c6"
r=0
wait_for "$TMP/out_bob" "Message from alice: c1" || r=1
wait_for "$TMP/out_carol" "Message from bob: c2" || r=1
wait_for "$TMP/out_dave2" "Message from carol: c3" || r=1
wait_for "$TMP/out_frank" "Message from eve: c4" || r=1
wait_for "$TMP/out_alice" "Message from frank: c5" || r=1
wait_for "$TMP/out_eve" "Message from dave: c6" || r=1
result "S12 six simultaneous senders, every message arrives" $r

# S13 --------------------------------------------------------------------
say carol shutdown
r=0
wait_exit carol || r=1
say alice "sendmessage carol persist me across restart"
wait_for "$TMP/out_alice" "queued for carol (offline)" || r=1
echo "shutdown" > "$TMP/in_srv1"                        # console command
for u in alice bob dave2 eve frank; do
    wait_for "$TMP/out_$u" "Server shutting down..." || r=1
done
for u in alice bob dave2 eve frank; do
    wait_exit "$u" || r=1
    [ "$RC" -eq 0 ] || r=1
done
wait_exit srv1 || r=1
[ "$RC" -eq 0 ] || r=1
wait_for "$TMP/out_srv1" "shutdown complete" || r=1
result "S13 'shutdown' on server console: broadcast, clients exit 0, server exits 0" $r

# S14 --------------------------------------------------------------------
start_server srv2
r=0
wait_for "$TMP/out_srv2" "listening on port $PORT" || r=1
start_client carol2
connect carol2 carol
wait_for "$TMP/out_carol2" "Message from alice: persist me across restart" || r=1
result "S14 messages survive a server restart (offline msg delivered)" $r

# S15 --------------------------------------------------------------------
kill -INT "$(cat "$TMP/pid_srv2")"
r=0
wait_for "$TMP/out_carol2" "Server shutting down..." || r=1
wait_exit carol2 || r=1
[ "$RC" -eq 0 ] || r=1
wait_exit srv2 || r=1
[ "$RC" -eq 0 ] || r=1
wait_for "$TMP/out_srv2" "signal received" || r=1
wait_for "$TMP/out_srv2" "shutdown complete" || r=1
result "S15 Ctrl+C (SIGINT) shuts down cleanly and notifies clients" $r

# S16 --------------------------------------------------------------------
# (only meaningful when built with `make asan` / `make tsan`, harmless otherwise)
r=0
if grep -lE "Sanitizer|runtime error" "$TMP"/out_* > /dev/null 2>&1; then r=1; fi
result "S16 no sanitizer / runtime-error reports in any server or client output" $r

# ------------------------------------------------------------------ summary
echo
echo "== demo result: $PASS passed, $FAIL failed =="
if [ "$FAIL" -ne 0 ]; then
    echo "(outputs kept in $TMP)"
    for f in "$TMP"/out_*; do
        echo "---- $f"
        tail -n 12 "$f"
    done
    exit 1
fi
exit 0
