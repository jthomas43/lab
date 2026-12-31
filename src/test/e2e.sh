#!/bin/sh
# The lab server, agents and `lab` together, on loopback with a throwaway
# database. Run by `make test` in src/.
set -u

root=$(cd "$(dirname "$0")/../.." && pwd)
lab=$root/bin/lab
ask=$root/src/test/ask.py
agent=$root/agents/linux-$(uname -m)/lab-agent
server=$root/src/server/build/lab-server   # the sanitizer build
[ -x "$server" ] || server=$root/bin/lab-server

tmp=$(mktemp -d)
port=$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
export LAB_DB=$tmp/lab.db LAB_SOCKET=$tmp/lab.sock LAB_RESULTS_DIR=$tmp/results LAB_HOLDER=tester
unset LAB_TEST_ID LAB_TEST_DIR
pids=
failed=0

cleanup() {
    [ -n "$pids" ] && kill -CONT $pids 2>/dev/null
    [ -n "$pids" ] && kill $pids 2>/dev/null
    wait 2>/dev/null
    [ $failed = 0 ] && rm -rf "$tmp" || echo "logs kept in $tmp"
}
trap cleanup EXIT

check() { # check DESCRIPTION COMMAND...
    what=$1; shift
    if "$@" >/dev/null 2>&1; then echo "ok    $what"; else echo "FAIL  $what"; failed=1; fi
}

wait_for() { # wait_for SECONDS COMMAND...: until the command succeeds
    n=$(($1 * 10)); shift
    while [ $n -gt 0 ]; do
        "$@" >/dev/null 2>&1 && return 0
        sleep 0.1; n=$((n - 1))
    done
    return 1
}

start_server() {
    "$server" --port "$port" --bind 127.0.0.1 >>"$tmp/server.log" 2>&1 &
    server_pid=$!
    pids="$pids $server_pid"
    wait_for 5 "$lab" devices --json
}

start_agent() { # start_agent ID [KEYFILE]: sets agent_pid
    "$agent" connect --id "$1" --server "127.0.0.1:$port" --key "${2:-$tmp/$1.key}" 2>>"$tmp/$1.log" &
    agent_pid=$!
    pids="$pids $agent_pid"
}

device() { # device ID PYTHON-EXPRESSION-ON-d: true of the device as `lab devices` shows it
    "$lab" devices --json | python3 -c '
import json, sys
d = {d["id"]: d for d in json.load(sys.stdin)}[sys.argv[1]]
sys.exit(0 if eval(sys.argv[2]) else 1)' "$1" "$2"
}
connected() { device "$1" 'd["online"] and d["os"] == "linux" and d["arch"] and d["agent"]["version"]'; }
free() { device "$1" 'd["online"] and d["test"] is None'; }
held() { device "$1" 'd["online"] and d["test"]["holder"] == "tester"'; }

sql() { python3 -c 'import sqlite3, sys; print(*[r[0] for r in sqlite3.connect(sys.argv[1]).execute(sys.argv[2])])' "$LAB_DB" "$1"; }
last_test() { sql "SELECT status FROM test ORDER BY id DESC LIMIT 1"; }
ask() { echo "$1" | "$ask" "$LAB_SOCKET"; } # one request, and the reply

"$lab" migrate >/dev/null || exit 1
# Agents here kill what a test left behind by its id, on this machine. Start
# the ids somewhere no real test's can be.
first=$((900000000 + $$))
python3 -c 'import sqlite3, sys; db = sqlite3.connect(sys.argv[1]); db.execute(sys.argv[2]); db.commit()' "$LAB_DB" \
    "INSERT INTO test (id, type, holder, status, started_at, ended_at) VALUES ($first, 'e2e', 'e2e', 'done', 0, 0)"

"$lab" network add e2e-net --kind other >/dev/null 2>&1
"$lab" network add e2e-far --kind other >/dev/null 2>&1
# `lab device add` prints the device's key, and nothing else, on stdout.
"$lab" device add e2e-a --kind other --network e2e-net >"$tmp/e2e-a.key" 2>/dev/null
"$lab" device add e2e-b --kind other --network e2e-net >"$tmp/e2e-b.key" 2>/dev/null
"$lab" device add e2e-c --kind other --network e2e-far >"$tmp/e2e-c.key" 2>/dev/null
"$lab" device add e2e-off --kind other >/dev/null 2>&1
"$lab" device add e2e-gone --kind other >"$tmp/e2e-gone.key" 2>/dev/null
"$lab" device add e2e-rm --kind other >"$tmp/e2e-rm.key" 2>/dev/null
"$lab" device rekey e2e-gone >"$tmp/e2e-gone.new" 2>/dev/null
is_key() { grep -qxE '[0-9a-f]{64}' "$1" && test "$(wc -l <"$1")" = 1; }
check "adding a device prints its key alone" is_key "$tmp/e2e-a.key"
rekeyed() { is_key "$tmp/e2e-gone.new" && ! cmp -s "$tmp/e2e-gone.key" "$tmp/e2e-gone.new"; }
check "rekeying a device prints a different key" rekeyed
no_such() { ! "$lab" device rekey e2e-nobody >/dev/null 2>&1; }
check "  and is refused for a device that does not exist" no_such

check "the server starts" start_server
socket_is_private() { test "$(stat -c %a "$LAB_SOCKET")" = 700; }
check "its socket is for its owner only" socket_is_private
second_server() { ! "$server" --port "$port" --bind 127.0.0.1 2>&1 | grep -q listening; }
check "a second server on the same socket refuses to start" second_server

start_agent e2e-a; a_pid=$agent_pid
start_agent e2e-b; b_pid=$agent_pid
start_agent e2e-c
check "an agent connects and is listed with its OS" wait_for 5 connected e2e-a
check "  and the others" wait_for 5 connected e2e-b && wait_for 5 connected e2e-c
no_agent() { device e2e-off 'not d["online"] and d["agent"] is None'; }
table() { "$lab" devices | grep "^e2e-a .*linux/$(uname -m) .*online .*$("$agent" version)"; }
check "a device with no agent is listed as offline" no_agent
check "the table shows the agent's OS, state and version" table

# An agent whose protocol this server does not speak.
"$lab" device add e2e-next --kind other >"$tmp/e2e-next.key" 2>/dev/null
"$root/build/lab-agent-next" connect --id e2e-next --server "127.0.0.1:$port" --key "$tmp/e2e-next.key" 2>>"$tmp/e2e-next.log" &
next_pid=$!; pids="$pids $next_pid"
too_new() { device e2e-next 'd["online"] and d["agent"]["usable"] == "new"'; }
check "an agent with a protocol the server does not speak is listed as unusable" wait_for 5 too_new
check "  and the table says so" sh -c "'$lab' devices | grep -q '^e2e-next .*unusable: agent too new'"
check "  and the agent is told why" grep -q "speaks protocol 99 and the server 1 to 2: upgrade the server" "$tmp/e2e-next.log"
not_taken() {
    ! PYTHONPATH=$root/lib python3 -c 'from labclient import Test; Test(["e2e-next"])' 2>"$tmp/next.err" &&
        grep -q "too new for this lab server" "$tmp/next.err"
}
check "  and no test can take it" not_taken
check "  and the others are unaffected" device e2e-a 'd["agent"]["usable"] == "ok"'
kill $next_pid; wait $next_pid 2>/dev/null

# An agent from before terminals: usable, but not for one.
"$lab" device add e2e-prev --kind other >"$tmp/e2e-prev.key" 2>/dev/null
"$root/build/lab-agent-prev" connect --id e2e-prev --server "127.0.0.1:$port" --key "$tmp/e2e-prev.key" 2>>"$tmp/e2e-prev.log" &
prev_pid=$!; pids="$pids $prev_pid"
check "an agent with an older protocol the server speaks is usable" wait_for 5 device e2e-prev 'd["online"] and d["agent"]["usable"] == "ok"'
check "  and runs commands" "$lab" exec e2e-prev -- true
no_terminal() { printf 'exec 0 e2e-prev 00 24x80 xterm\n' | "$ask" "$LAB_SOCKET" | grep -q "too old to run a terminal"; }
check "  but is not asked for a terminal" no_terminal
kill $prev_pid; wait $prev_pid 2>/dev/null

# Who may connect.
"$lab" device rm e2e-rm >/dev/null 2>&1
start_agent e2e-a "$tmp/e2e-b.key"; kill_later=$agent_pid   # e2e-a.log gets the refusal
start_agent e2e-gone; kill_later="$kill_later $agent_pid"
start_agent e2e-rm; kill_later="$kill_later $agent_pid"
check "a wrong key is refused, and the agent says why" wait_for 5 grep -q "wrong key" "$tmp/e2e-a.log"
check "a device's old key is refused after a rekey" wait_for 5 grep -q "wrong key" "$tmp/e2e-gone.log"
check "a removed device's key is refused" wait_for 5 grep -q "wrong key" "$tmp/e2e-rm.log"
check "  and the agent that holds the right key is still connected" connected e2e-a
kill $kill_later; wait $kill_later 2>/dev/null

# Strangers cannot fill the server's table: only so many connections from one
# address may be waiting to show a key.
crowd() { python3 -c "
import select, socket, sys, time
socks = [socket.create_connection(('127.0.0.1', $port)) for _ in range(24)]
time.sleep(1)   # not long: the ones let in are closed too, after 10s without a handshake
closed = 0
for s in select.select(socks, [], [], 0)[0]:
    try:
        closed += s.recv(1) == b''
    except ConnectionError:
        closed += 1
sys.exit(0 if closed == 8 else 1)"; }
check "connections past 16 from one address that show no key are refused" crowd
check "  and the agents already connected are untouched" connected e2e-a
start_agent e2e-off "$tmp/e2e-a.key"; crowd_pid=$agent_pid   # a wrong key, but a handshake the server answers
check "  and when they have gone a new connection is let in" wait_for 5 grep -q "wrong key" "$tmp/e2e-off.log"
kill $crowd_pid; wait $crowd_pid 2>/dev/null

# Things that are not the protocol at all.
junk() { python3 -c "
import socket, sys
s = socket.create_connection(('127.0.0.1', $port)); s.sendall(b'GET / HTTP/1.0\\r\\n\\r\\n' * 20)
s.settimeout(5); sys.exit(0 if s.recv(100) == b'' else 1)"; }
long_line() { python3 -c 'print("x" * 9000)' | "$ask" "$LAB_SOCKET" 2; test $? = 1; }
many_requests() {
    python3 -c 'print("devices\n" * 3000, end="")' | "$ask" "$LAB_SOCKET" 1 >"$tmp/many.out"
    test "$(grep -c '^ok$' "$tmp/many.out")" = 3000
}
unknown_command() { ask "frobnicate" | grep -qx "err unknown command"; }
check "junk instead of a handshake is dropped" junk
check "a line longer than the limit closes the connection" long_line
check "many requests on one connection" many_requests
check "an unknown command is refused" unknown_command

# One command on a device: `lab exec` is part of no test.
count_tests() { sql "SELECT count(*) FROM test"; }
before=$(count_tests)
out=$("$lab" exec e2e-a -- 'echo hello; echo oops >&2; exit 7' 2>"$tmp/exec.err"); code=$?
check "exec runs a command and passes its output on" test "$out" = hello
check "  and its stderr, apart" grep -qx oops "$tmp/exec.err"
check "  and its exit status" test $code = 7
check "  and takes no device and records no test" test "$(count_tests)" = "$before"
check "exec passes stdin on, and its end" test "$(echo some input | "$lab" exec e2e-a -- cat)" = "some input"
check "the command starts in the home directory" test "$("$lab" exec e2e-a -- pwd </dev/null)" = "$HOME"
tagged() { test "$("$lab" exec e2e-a -- 'echo $LAB_TEST_ID $LAB_DEVICE' </dev/null)" = "0 e2e-a"; }
check "  tagged with the device, and with no test" tagged
missing() { "$lab" exec e2e-a -- /no/such/program </dev/null 2>"$tmp/missing.err"; test $? = 127; }
check "a command that does not exist is status 127" missing
head -c 3000000 /dev/urandom >"$tmp/blob"
there_and_back() { "$lab" exec e2e-a -- cat <"$tmp/blob" | cmp - "$tmp/blob"; }
check "3 MB through a command and back arrive unchanged" there_and_back
slow_reader() { test "$("$lab" exec e2e-a -- 'head -c 20000000 /dev/zero' </dev/null | (sleep 1; wc -c))" = 20000000; }
check "output waits for a reader that is slow to start" slow_reader
not_reading() { test "$(head -c 2000000 /dev/zero | "$lab" exec e2e-a -- 'sleep 1; echo done')" = done; }
check "a command that never reads its input still finishes" not_reading
timed_out() { "$lab" exec e2e-a --timeout 1 -- sleep 77 </dev/null 2>/dev/null; test $? = 124; }
check "a command that outlives its timeout is status 124" timed_out
check "  and is killed" wait_for 5 sh -c '! pgrep -f "^sleep 77$"'
chmod 754 "$tmp/blob"
copied() { "$lab" push e2e-a "$tmp/blob" "$tmp/remote/dir/blob" && cmp "$tmp/blob" "$tmp/remote/dir/blob" && test "$(stat -c %a "$tmp/remote/dir/blob")" = 754; }
check "push copies a file, making directories and keeping its mode" copied
fetched() { "$lab" pull e2e-a "$tmp/remote/dir/blob" "$tmp/back" && cmp "$tmp/blob" "$tmp/back"; }
check "pull copies it back" fetched
no_file() { ! "$lab" pull e2e-a "$tmp/remote/nothing" "$tmp/back2" 2>/dev/null && test ! -e "$tmp/back2" && test ! -e "$tmp/back2.part"; }
check "pulling a file that is not there fails and leaves nothing" no_file
unknown_device() { "$lab" exec e2e-nope -- true 2>&1 | grep -q "no such device"; }
check "exec on an unknown device is refused" unknown_device
bad_exec() { printf 'exec 1 e2e-a 00\n' | "$ask" "$LAB_SOCKET" | grep -q "e2e-a is not held by test 1"; }
check "exec in a test that does not hold the device is refused" bad_exec
bad_test() { printf 'exec x e2e-a 00\n' | "$ask" "$LAB_SOCKET" | grep -q "usage: exec"; }
check "  and so is a test id that is not a number" bad_test
exec_offline() { "$lab" exec e2e-off -- true 2>&1 | grep -q "e2e-off is offline"; }
check "exec on a device whose agent is not connected says so" exec_offline

# `lab sh`: a command on a terminal of its own, driven here through another.
cat >"$tmp/term.py" <<'EOF2'
import fcntl, os, pty, select, struct, sys, termios, time

lab, device, how = sys.argv[1:4]

def size(fd, rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

pid, fd = pty.fork()
if pid == 0:
    size(0, 30, 100)
    os.environ["TERM"] = "vt100"
    os.execv(lab, [lab, "sh", device, "--", "sh"])
seen = b""

def expect(text):
    global seen
    end = time.monotonic() + 10
    while text not in seen:
        left = end - time.monotonic()
        if left <= 0 or not select.select([fd], [], [], left)[0]:
            sys.exit(f"no {text!r} in {seen!r}")
        try:
            seen += os.read(fd, 4096)
        except OSError:
            sys.exit(f"closed before {text!r}: {seen!r}")
    seen = seen.split(text, 1)[1]

def status():
    return os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])

expect(b"$ ")
os.write(fd, b"tty; stty size; echo $TERM-$((6*7))\n")
expect(b"/dev/pts/"); expect(b"30 100"); expect(b"vt100-42")
if how == "leave":
    os.write(fd, b"sleep 53\n")
    time.sleep(0.5)
    os.write(fd, b"~.")
    sys.exit(0 if status() == 255 else 1)
size(fd, 41, 121)
time.sleep(0.5)
os.write(fd, b"stty size\n")
expect(b"41 121")
os.write(fd, b"sleep 52\n")
time.sleep(0.5)
os.write(fd, b"\x03")
os.write(fd, b"echo back-$((1+1))\n")
expect(b"back-2")
os.write(fd, b"sleep 54 &\nexit 3\n")
sys.exit(0 if status() == 3 else 1)
EOF2
terminal() { python3 "$tmp/term.py" "$lab" e2e-a "$1" 2>>"$tmp/term.err"; }
check "sh runs a shell on a terminal: its size, TERM, a resize, ^C and its status" terminal use
check "  and what the shell left running is killed" wait_for 5 sh -c '! pgrep -f "^sleep 54$"'
check "  and ~. leaves" terminal leave
check "  killing what was running" wait_for 5 sh -c '! pgrep -f "^sleep 53$"'
no_tty() { "$lab" sh e2e-a </dev/null 2>&1 | grep -q "needs a terminal"; }
check "  and without a terminal here it says so" no_tty
bad_size() { printf 'exec 0 e2e-a 00 24 xterm\n' | "$ask" "$LAB_SOCKET" | grep -q "usage: exec"; }
check "  and a size that is not ROWSxCOLS is refused" bad_size

# A test program: a connection that takes devices and runs commands on them.
prelude="import os, sys, time
from labclient import *"
py() { program=$1; shift; PYTHONPATH=$root/lib python3 -c "$prelude
$program" "$@"; }
py_bg() { # py_bg PROGRAM ERRORS-FILE: sets bg to python's own pid
    PYTHONPATH=$root/lib python3 -c "$prelude
$1" 2>"$2" &
    bg=$!
}
program() { py '
with Test(["e2e-a", "e2e-c"], "program") as t:
    assert os.path.isdir(t.dir) and t.dir == os.path.join(os.environ["LAB_RESULTS_DIR"], str(t.id))
    assert t.networks == ["e2e-far", "e2e-net"]
    assert t.run("e2e-a", "echo one") == (0, b"one\n")
    assert t.run("e2e-c", ["sh", "-c", "cat; exit 3"], input=b"two") == (3, b"two")
    assert t.run("e2e-a", ["lab-agent", "version"])[1].decode().strip() == sys.argv[1]
    both = [t.spawn(d, "sleep 0.3; echo $LAB_TEST_ID") for d in t.devices]
    assert [e.wait(5) for e in both] == [0, 0] and both[0].output == both[1].output == b"%d\n" % t.id
' "$("$agent" version)"; }
check "a test program runs commands on its devices" program
check "  and is recorded as done" test "$(last_test)" = done
check "  with its devices and their networks" \
    test "$(sql "SELECT group_concat(resource_id) FROM (SELECT resource_id FROM test_resource WHERE test_id = (SELECT max(id) FROM test) ORDER BY 1)")" = e2e-a,e2e-c,e2e-far,e2e-net
check "  and its devices are free as soon as it returns" free e2e-a
raises() { ! py 'with Test(["e2e-a"]) as t: raise SystemExit(7)'; }
check "a test that ends with an exception is recorded as failed" raises
check "  " test "$(last_test)" = failed
back_to_back() { for i in 1 2 3 4 5; do py 'with Test(["e2e-a", "e2e-b", "e2e-c"]) as t: t.run("e2e-b", "true")' || return 1; done; }
check "five tests back to back on the same devices" back_to_back
# A real test program, start to finish: it finds the receiver's address with a
# probe, which is `lab` run inside the test.
if command -v ping >/dev/null; then
    ports=$(python3 -c 'import socket
s = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(2)]
for x in s: x.bind(("127.0.0.1", 0))
print(*[x.getsockname()[1] for x in s])')
    "$root/bin/reflector" $ports >"$tmp/reflector.log" 2>&1 &
    pids="$pids $!"
    ping_test() { LAB_REFLECTORS=$(echo $ports | sed 's/\([0-9]*\)/127.0.0.1:\1/g; s/ /,/') "$root/tests/ping.py" e2e-a e2e-b >"$tmp/ping.out" 2>&1 &&
        grep -q '"metric": "rtt_avg_ms"' "$LAB_RESULTS_DIR/$(sql "SELECT max(id) FROM test")/result.json"; }
    check "tests/ping.py measures between two devices" ping_test
    check "  and is recorded as a done test of type ping" test "$(sql "SELECT type || ' ' || status FROM test ORDER BY id DESC LIMIT 1")" = "ping done"
fi

not_its_device() { py '
with Test(["e2e-a"]) as t:
    try: t.run("e2e-c", "true")
    except LabError as e: assert "not one of" in str(e)
    else: raise SystemExit(1)'; }
check "a test cannot use a device it did not take" not_its_device

py_bg 'Test(["e2e-a"], "holding").run("e2e-a", "sleep 31")' "$tmp/holding.err"
holding=$bg
check "a running test holds its device" wait_for 5 held e2e-a
holding_id=$(sql "SELECT max(id) FROM test")
shown() { "$lab" devices | grep "^e2e-a " | grep -q "tester (test $holding_id)"; }
check "  and \`lab devices\` says who holds it" shown
take() { py '
try: Test([sys.argv[1]], wait=0).end()
except Busy as e: sys.exit(print(e, file=sys.stderr) or 3)' "$1" 2>"$tmp/busy.err"; }
busy_device() { take e2e-a; test $? = 3 && grep -q "device e2e-a is held by tester" "$tmp/busy.err"; }
busy_network() { take e2e-b; test $? = 3 && grep -q "network e2e-net is held by tester" "$tmp/busy.err"; }
other_network() { take e2e-c; }
outside() { test "$("$lab" exec e2e-a -- 'echo $LAB_TEST_ID' </dev/null)" = 0 && held e2e-a; }
offline() { py 'Test(["e2e-c", "e2e-off"])' 2>"$tmp/offline.err"; test $? != 0 && grep -q "offline: e2e-off" "$tmp/offline.err"; }
before=$(count_tests)
check "  and another test cannot take the device" busy_device
check "  nor a device on the same network" busy_network
check "  and a refused test leaves no record" test "$(count_tests)" = "$before"
check "  but a device on another network is free to use" other_network
check "  and exec outside the test still runs on the held device" outside
check "a test is refused a device whose agent is not connected" offline
inside() { test "$(LAB_TEST_ID=$holding_id "$lab" exec e2e-a -- 'echo $LAB_TEST_ID' </dev/null)" = "$holding_id"; }
check "with LAB_TEST_ID set, exec runs inside that test" inside
check "  and starts no test of its own" test "$(sql "SELECT max(id) FROM test")" = "$((before + first))" -o "$(sql "SELECT count(*) FROM test WHERE id > $holding_id")" = 1

rm_refused() { "$lab" device rm e2e-a 2>"$tmp/rm.err"; test $? = 3 && grep -q "in use by test" "$tmp/rm.err"; }
check "a held device cannot be removed" rm_refused

# The test program dies without a word: the connection closing is the release.
"$lab" exec e2e-a -- sleep 41 </dev/null & outsider=$!
wait_for 5 pgrep -f "^sleep 41$"
kill -9 $holding; wait $holding 2>/dev/null
check "a killed test's device is freed" wait_for 5 free e2e-a
holding_test() { test "$(sql "SELECT status FROM test WHERE type = 'holding'")" = aborted; }
orphan_killed() { ! pgrep -f "^sleep 31$"; }
check "  and the test is recorded as aborted" holding_test
check "  and the command it was running is killed" wait_for 5 orphan_killed
check "  but not a command started outside the test" pgrep -f "^sleep 41$"
kill $outsider; wait $outsider 2>/dev/null
check "  which is killed when its own \`lab exec\` is" wait_for 5 sh -c '! pgrep -f "^sleep 41$"'
right_away() { py 'with Test(["e2e-a"]) as t: pass'; }
py_bg 'Test(["e2e-a"]).run("e2e-a", "sleep 32")' /dev/null; dying=$bg
wait_for 5 held e2e-a; kill -9 $dying; wait $dying 2>/dev/null
check "a test started while the device cleans up waits for it" right_away

# Sweeping: what a test left running on a device is killed when it ends.
py 'with Test(["e2e-a"]) as t: print(t.run("e2e-a", "setsid sleep 600 >/dev/null 2>&1 & echo $!")[1].decode())' >"$tmp/left"
left=$(cat "$tmp/left")
swept() { test -n "$left" && ! kill -0 "$left" 2>/dev/null; }
check "a process the test left behind is killed" swept
[ -n "$left" ] && kill "$left" 2>/dev/null
py 'with Test(["e2e-a"]) as t:
    e = t.spawn("e2e-a", "sleep 78")
    time.sleep(0.5); e.kill()
    assert e.returncode == 255 and e.error == "killed"'
check "killing a command stops it on the device" wait_for 5 sh -c '! pgrep -f "^sleep 78$"'

# A test ended from outside.
py_bg 'with Test(["e2e-a"], "stuck") as t: t.run("e2e-a", "sleep 79")' "$tmp/stuck.err"
stuck=$bg
wait_for 5 held e2e-a; sleep 0.5
stuck_id=$(sql "SELECT max(id) FROM test")
check "lab test end ends a running test" "$lab" test end "$stuck_id"
check "  and its device is free when that returns" free e2e-a
wait $stuck; stuck_status=$?
check "  and its program fails" test $stuck_status != 0
check "  and is told why" grep -q "ended by .lab test end" "$tmp/stuck.err"
check "  and it is recorded as aborted" test "$(last_test)" = aborted
check "  and its command was killed" wait_for 5 sh -c '! pgrep -f "^sleep 79$"'
not_running() { ! "$lab" test end "$stuck_id" 2>"$tmp/end.err" && grep -q "is not running" "$tmp/end.err"; }
check "ending a test that is not running is refused" not_running
py_bg 'Test(["e2e-a"], "frozen").run("e2e-a", "sleep 77")' /dev/null; frozen=$bg
wait_for 5 held e2e-a; sleep 0.5
kill -STOP $frozen
end_frozen() { "$lab" test end "$(sql "SELECT max(id) FROM test")" && free e2e-a; }
check "a test whose program has frozen can be ended too" end_frozen
check "  and its command was killed" wait_for 5 sh -c '! pgrep -f "^sleep 77$"'
kill -KILL $frozen; wait $frozen 2>/dev/null

# A test may only hold its devices for so long.
py_bg 'with Test(["e2e-a"], "long", limit=2) as t: t.run("e2e-a", "sleep 76")' "$tmp/limit.err"
wait $bg; limit_status=$?
check "a test that runs past its limit is ended" test $limit_status != 0
check "  and is told why" grep -q "ran past its time limit of 2s" "$tmp/limit.err"
check "  and it is recorded as aborted" test "$(last_test)" = aborted
check "  and its device is free" wait_for 5 free e2e-a
check "  and its command was killed" wait_for 5 sh -c '! pgrep -f "^sleep 76$"'
within() { LAB_TEST_LIMIT=$1 py 'with Test(["e2e-a"], "short", limit=1) as t: t.run("e2e-a", "sleep 2")'; }
check "LAB_TEST_LIMIT overrides the program's limit" within 60
check "  and 0 means no limit" within 0
check "a test that ends in time is left alone" test "$(last_test)" = done
bad_limit() { ask "take e2e tester limit=x e2e-a" | grep -q "^err bad limit"; }
check "a limit that is not a number is refused" bad_limit

# A device drops out in the middle of a test.
py_bg 'with Test(["e2e-a", "e2e-b"], "losing") as t: t.run("e2e-a", "sleep 30")' "$tmp/lost.err"
losing=$bg
wait_for 5 held e2e-b; sleep 0.5
kill $b_pid; wait $b_pid 2>/dev/null
wait $losing; lost_status=$?
check "losing a device stops the test" test $lost_status != 0
check "  and says which" grep -q "lost e2e-b" "$tmp/lost.err"
check "  and it is recorded as failed" test "$(last_test)" = failed
check "  and the device that stayed is free" wait_for 5 free e2e-a
check "  and the command on it was killed" wait_for 5 sh -c '! pgrep -f "^sleep 30$"'

# An agent that does not answer is dropped, not waited for forever.
kill -STOP $a_pid
slow_end() { timeout 30 env PYTHONPATH="$root/lib" python3 -c 'from labclient import *
with Test(["e2e-a"]) as t: pass'; }
check "a test ends even if an agent does not answer" slow_end
check "  and that agent's connection is closed" grep -q "e2e-a: closed: no answer to sweep" "$tmp/server.log"
kill -CONT $a_pid
check "  and it reconnects, free" wait_for 15 free e2e-a

# An agent that starts kills what an earlier one left behind for its device.
env LAB_DEVICE=e2e-b sleep 601 &
stale=$!
env LAB_DEVICE=e2e-other sleep 602 &
other=$!
sleep 0.5   # until both have their environment
start_agent e2e-b; b_pid=$agent_pid
check "an agent that starts kills what was left running for its device" wait_for 5 sh -c "! kill -0 $stale 2>/dev/null"
check "  and nothing of another device's" kill -0 $other
kill $other $stale 2>/dev/null

# The agent comes back by itself when the server does.
py_bg 'with Test(["e2e-a"], "orphan") as t:
    t.run("e2e-a", "setsid sleep 603 >/dev/null 2>&1 &")
    t.run("e2e-a", "sleep 30")' "$tmp/orphan.err"
orphan=$bg
wait_for 5 held e2e-a; sleep 0.5
kill $server_pid; wait $server_pid 2>/dev/null
wait $orphan; orphan_status=$?
check "a test stops when the server goes away" test $orphan_status != 0
check "  and says so" grep -q "lost the lab server" "$tmp/orphan.err"
check "the server removes its socket when it stops" test ! -e "$LAB_SOCKET"
check "the agent notices the server is gone" wait_for 5 grep -q "trying again in" "$tmp/e2e-a.log"
check "  and kills the command it was running" wait_for 5 sh -c '! pgrep -f "^sleep 30$"'
check "  and what the test had left in the background" wait_for 5 sh -c '! pgrep -f "^sleep 603$"'
check "the server restarts" start_server
check "  and closes the test the last one left running" test "$(last_test)" = aborted
check "the agent reconnects" wait_for 15 connected e2e-a
sanitizer_clean() { ! grep -q "ERROR: AddressSanitizer\|LeakSanitizer\|runtime error" "$tmp/server.log"; }
check "the sanitizer found nothing" sanitizer_clean
no_strays() { ! grep -q "not reading\|did not open" "$tmp/server.log"; }
check "  and the server's log has nothing unexpected" no_strays

rm_device() { "$lab" device rm e2e-c && test -z "$(sql "SELECT id FROM identity WHERE id = 'e2e-c'")"; }
check "removing a device removes its key" rm_device

[ $failed = 0 ] && echo "e2e: ok"
exit $failed
