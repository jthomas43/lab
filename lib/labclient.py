"""labclient: the lab server's protocol, for `lab` and for test programs.

The lab server listens on a unix socket on this machine. A test is a
connection to it:

    with labclient.Test(["dev1", "dev2"], "ping") as test:
        code, out = test.run("dev1", "ping -c 3 192.0.2.1")

Opening the Test takes the devices and every network they are on, all or
nothing. Closing it, or this process dying in any way, ends the test: the
server has each device kill what the test started there and frees it.

Each command on a device is a connection of its own (an Exec), which the
server joins to the device's agent. See src/server/control.c for the protocol.

Environment:
  LAB_SOCKET      the lab server's unix socket (default: lab.sock next to bin/)
  LAB_DB          path to the SQLite database (default: lab.db next to bin/)
  LAB_RESULTS_DIR where test directories are created (default: results/ next to bin/)
  LAB_HOLDER      name recorded as the holder of a test (default: $USER)
  LAB_TEST_LIMIT  seconds a test may run before the server ends it; 0 for no
                  limit (default: what the test program asks for, or 30 minutes)

Standard library only.
"""

import contextlib
import os
import re
import socket
import sqlite3
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
WORD_RE = re.compile(r"^[A-Za-z0-9._-]{1,64}$")  # what the lab server takes as one word
FRAME_MAX = 16384
DATA_MAX = FRAME_MAX - 1  # a stream's frame is a type byte and data
COMMAND_MAX = 4000  # bytes of command the server will carry in one line
SERVER_TIMEOUT = 15  # seconds to wait for an answer
TAKE_WAIT = 20  # seconds to wait for devices that are cleaning up after a test

EXIT_CONFLICT = 3
EXIT_TIMEOUT = 124
EXIT_LOST = 255

# The first byte of a stream's frame.
DATA, STDOUT, STDERR, EXIT, FAILED, RESIZE = 0, 1, 2, 3, 4, 5


class LabError(Exception):
    """A failure to report to the user without a traceback."""

    def __init__(self, message, code=1):
        super().__init__(message)
        self.code = code


class Busy(LabError):
    """Another test holds a device or network. `conflicts` says which."""

    def __init__(self, conflicts):
        text = "; ".join(f"{c['kind']} {c['id']} is held by {c['holder']} (test {c['test_id']})" for c in conflicts)
        super().__init__(text, EXIT_CONFLICT)
        self.conflicts = conflicts


def socket_path():
    return os.environ.get("LAB_SOCKET") or os.path.join(ROOT, "lab.sock")


def db_path():
    return os.environ.get("LAB_DB") or os.path.join(ROOT, "lab.db")


def results_dir():
    return os.path.abspath(os.environ.get("LAB_RESULTS_DIR") or os.path.join(ROOT, "results"))


def _db():
    db = sqlite3.connect(db_path(), timeout=10, isolation_level=None)
    db.row_factory = sqlite3.Row
    return db


class Connection:
    """A connection to the lab server's unix socket.

    Everything travels in frames of a two-byte length and that many bytes.
    Requests and replies are lines, which can span frames.
    """

    def __init__(self):
        path = socket_path()
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(SERVER_TIMEOUT)
        try:
            self.sock.connect(path)
        except OSError as e:
            self.sock.close()
            raise LabError(
                f"cannot reach the lab server at {path} ({e.strerror or e}): is lab-server running?"
            ) from None
        self.sock.settimeout(None)
        self.data = b""
        self.text = b""

    def send_frame(self, data):
        try:
            self.sock.sendall(len(data).to_bytes(2, "big") + data)
        except OSError as e:
            raise LabError(f"lab server: {e.strerror or e}") from None

    def send(self, line):
        self.send_frame(line.encode() + b"\n")

    def frame(self, timeout=SERVER_TIMEOUT):
        """The next frame. None when the server has closed the connection."""
        while len(self.data) < 2 or len(self.data) < 2 + int.from_bytes(self.data[:2], "big"):
            self.sock.settimeout(timeout)
            try:
                more = self.sock.recv(65536)
            except socket.timeout:
                raise LabError(f"lab server: no answer within {timeout}s") from None
            except OSError:
                return None
            if not more:
                return None
            self.data += more
        size = int.from_bytes(self.data[:2], "big")
        frame, self.data = self.data[2 : 2 + size], self.data[2 + size :]
        return frame

    def line(self, timeout=SERVER_TIMEOUT):
        """The next line. None when the server has closed the connection."""
        while b"\n" not in self.text:
            frame = self.frame(timeout)
            if frame is None:
                return None
            self.text += frame
        text, _, self.text = self.text.partition(b"\n")
        return text.decode(errors="replace")

    def request(self, line):
        """Send one line and return the reply's lines and how it ended: "ok",
        or the reason after "err"."""
        self.send(line)
        reply = []
        while True:
            text = self.line()
            if text is None:
                raise LabError("lab server: closed the connection")
            if text == "ok":
                return reply, "ok"
            if text.startswith("err "):
                return reply, text[4:]
            if text.startswith("taken "):
                return [text], "ok"
            reply.append(text)

    def close(self):
        # shutdown, not just close: it wakes a thread blocked in recv
        with contextlib.suppress(OSError):
            self.sock.shutdown(socket.SHUT_RDWR)
        with contextlib.suppress(OSError):
            self.sock.close()


def agents():
    """Agents connected to the lab server, as {device id: details}."""
    server = Connection()
    try:
        reply, result = server.request("devices")
    finally:
        server.close()
    if result != "ok":
        raise LabError(f"lab server: {result}")
    found = {}
    for line in reply:
        words = line.split()
        if len(words) != 9 or words[0] != "device":
            raise LabError(f"lab server: unexpected reply: {line!r}")
        _, device_id, address, seconds, version, system, arch, test, usable = words
        found[device_id] = {
            "address": address,
            "connected_s": int(seconds),
            "version": None if version == "-" else version,
            "os": None if system == "-" else system,
            "arch": None if arch == "-" else arch,
            "test_id": None if test == "-" else int(test),
            # "ok", or "old" or "new": the agent speaks a protocol the server does not
            "usable": usable,
        }
    return found


def _sink(target):
    """A function that writes bytes to a file object, binary or text.

    A real file is written through a descriptor of our own, as a child
    process would: the caller may close its file while the command runs.
    """
    try:
        target.flush()
        fd = os.dup(target.fileno())
    except (AttributeError, OSError, ValueError):
        fd = None
        target = getattr(target, "buffer", target)

    def write(data):
        with contextlib.suppress(OSError, ValueError):  # nowhere to write: the command carries on
            if data is None:
                if fd is not None:
                    os.close(fd)
            elif fd is not None:
                while data:
                    data = data[os.write(fd, data) :]
            else:
                target.write(data)
                target.flush()

    return write


class Exec:
    """A command running on a device, on a connection of its own.

    `command` is a list of arguments, or a string for the device's sh.
    `stdout` and `stderr` are file objects to write to as output arrives.
    With no `stdout` the output is kept in `self.output`; with no `stderr` it
    goes to this process's stderr; `stderr=Exec.STDOUT` puts it with stdout.

    `terminal` is (rows, columns, TERM) to run the command on a terminal of
    its own on the device: its output then all arrives as stdout, input is
    what is typed, and resize() says when the size changes. Not on Windows.

    The command is killed if this process dies, the test ends, or kill() is
    called. `returncode` is its exit status once it has ended: 255 with
    `error` set if it ended some other way than by exiting.
    """

    STDOUT = object()

    def __init__(self, test_id, device, command, stdout=None, stderr=None, terminal=None):
        argv = ["sh", "-c", command] if isinstance(command, str) else list(command)
        packed = b"\0".join(os.fsencode(a) for a in argv)
        if not argv or len(packed) > COMMAND_MAX:
            raise LabError(f"the command for {device} is empty or longer than {COMMAND_MAX} bytes")
        self.device = device
        self.output = b""
        self.returncode = None
        self.error = None
        self._killed = False
        self._done = threading.Event()
        self._on_done = None
        if stdout is None:
            self._out = self._keep
        else:
            self._out = _sink(stdout)
        self._err = self._out if stderr is Exec.STDOUT else _sink(sys.stderr if stderr is None else stderr)
        self._conn = Connection()
        on = " {}x{} {}".format(*terminal) if terminal else ""
        self._conn.send(f"exec {test_id} {device} {packed.hex()}{on}")
        threading.Thread(target=self._read, daemon=True).start()

    def _keep(self, data):
        if data is not None:
            self.output += data

    def _read(self):
        code = None
        while True:
            try:
                frame = self._conn.frame(timeout=None)
            except LabError:
                frame = None
            if frame is None:
                break
            kind, data = frame[:1], frame[1:]
            if kind == bytes([STDOUT]):
                self._out(data)
            elif kind == bytes([STDERR]):
                self._err(data)
            elif kind == bytes([EXIT]):
                with contextlib.suppress(ValueError):
                    code = int(data)
                break
            elif kind == bytes([FAILED]):
                self.error = data.decode(errors="replace")
                break
        self._conn.close()
        for sink in {self._out, self._err}:
            sink(None)  # the end: let go of the file
        if code is None:
            if self.error is None:
                self.error = "killed" if self._killed else f"the connection to {self.device} closed"
            code = EXIT_LOST
        self.returncode = code
        self._done.set()
        if self._on_done:
            self._on_done(self)

    def send_input(self, data):
        """Write to the command's stdin. Blocks while the command is not reading."""
        try:
            for i in range(0, len(data), DATA_MAX):
                self._conn.send_frame(bytes([DATA]) + data[i : i + DATA_MAX])
        except LabError:
            pass  # it has ended, and how is in returncode

    def resize(self, rows, columns):
        """Tell a command on a terminal the terminal's new size."""
        with contextlib.suppress(LabError):
            self._conn.send_frame(bytes([RESIZE]) + f"{rows}x{columns}".encode())

    def close_input(self):
        with contextlib.suppress(LabError):
            self._conn.send_frame(bytes([DATA]))

    def poll(self):
        return self.returncode

    def wait(self, timeout=None):
        """The exit status, or None if the command is still running after `timeout` seconds."""
        self._done.wait(timeout)
        return self.returncode

    def kill(self):
        """Stop the command, and everything it started, and wait for that to be known here."""
        if self.returncode is None:
            self._killed = True
            self._conn.close()
            self._done.wait(SERVER_TIMEOUT)

    terminate = kill


# An agent the server cannot use, by which of the two is behind.
INCOMPATIBLE = {
    "old": "{}: its agent is too old for this lab server: upgrade the agent",
    "new": "{}: its agent is too new for this lab server: upgrade the server",
}

LIMIT_MAX = 30 * 24 * 3600  # as the server's TEST_LIMIT_MAX_S


def _duration(seconds):
    for size, unit in ((3600, "h"), (60, "m")):
        if seconds >= size and seconds % size == 0:
            return f"{seconds // size}{unit}"
    return f"{seconds}s"


class Test:
    """A running test: the devices it holds, for as long as its connection lasts."""

    def __init__(self, devices, test_type="adhoc", holder=None, wait=TAKE_WAIT, limit=None):
        """limit: seconds the test may hold its devices before the server
        ends it, 0 for no limit, None for the server's default (30 minutes).
        $LAB_TEST_LIMIT, set by whoever runs the program, comes first."""
        self.devices = sorted(set(devices))
        self.type = test_type
        self.holder = holder or os.environ.get("LAB_HOLDER") or os.environ.get("USER") or "unknown"
        for label, word in [("test type", self.type), ("holder", self.holder)] + [("device id", d) for d in self.devices]:
            if not WORD_RE.match(word):
                raise LabError(f"bad {label}: {word!r} (letters, digits, . _ - only, at most 64)", 2)
        if not self.devices:
            raise LabError("a test needs at least one device", 2)

        if os.environ.get("LAB_TEST_LIMIT"):
            limit = os.environ["LAB_TEST_LIMIT"]
        if limit is not None and not (str(limit).isdigit() and int(limit) <= LIMIT_MAX):
            raise LabError(f"bad test limit: {limit!r} (seconds, at most {LIMIT_MAX}, or 0 for none)", 2)
        self.limit = None if limit is None else int(limit)

        self.lost = []
        self.stopped = None  # why, if the server ended the test: `lab test end`, or its limit
        self._execs = set()
        self._lock = threading.Lock()
        self._ended = threading.Event()
        self._closed = False
        self._conn = Connection()
        try:
            self.id = self._take(wait)
        except BaseException:
            self._conn.close()
            raise

        self.dir = os.path.join(results_dir(), str(self.id))
        os.makedirs(self.dir, exist_ok=True)
        with contextlib.closing(_db()) as db:
            db.execute("UPDATE test SET dir = ? WHERE id = ?", (self.dir, self.id))
            self.networks = [
                r[0]
                for r in db.execute(
                    "SELECT resource_id FROM test_resource WHERE test_id = ? AND kind = 'network' ORDER BY 1", (self.id,)
                )
            ]
        # For the `lab` commands this process runs: they act inside this test.
        os.environ["LAB_TEST_ID"] = str(self.id)
        os.environ["LAB_TEST_DIR"] = self.dir
        threading.Thread(target=self._watch, daemon=True).start()

    def _take(self, wait):
        deadline = time.monotonic() + wait
        while True:
            limit = [] if self.limit is None else [f"limit={self.limit}"]
            reply, result = self._conn.request(" ".join(["take", self.type, self.holder] + limit + self.devices))
            if result == "ok":
                return int(reply[0].split()[1])
            if result == "offline":
                raise LabError(f"offline: {', '.join(line.split()[1] for line in reply)}")
            if result == "incompatible":
                raise LabError("; ".join(INCOMPATIBLE[line.split()[2]].format(line.split()[1]) for line in reply))
            if result != "busy":
                raise LabError(f"lab server: {result}")
            busy = [line.split() for line in reply]
            # A device still killing what its last test left is free in a moment.
            if all(b[4:5] == ["ending"] for b in busy) and time.monotonic() < deadline:
                time.sleep(0.2)
                continue
            conflicts = []
            with contextlib.closing(_db()) as db:
                for _, kind, resource_id, test_id, *_ in busy:
                    row = db.execute("SELECT holder FROM test WHERE id = ?", (test_id,)).fetchone()
                    conflicts.append(
                        {"kind": kind, "id": resource_id, "test_id": int(test_id), "holder": row["holder"] if row else "?"}
                    )
            raise Busy(conflicts)

    def _watch(self):
        # Everything the server says from here on: "lost DEVICE", then the
        # answer to "end". None means the server itself is gone.
        while True:
            try:
                line = self._conn.line(timeout=None)
            except LabError:
                line = None
            if line == "ok":
                self._ended.set()
                return
            if line is not None and line.split()[:1] == ["stopped"]:
                words = line.split()
                if words[1:2] == ["limit"]:
                    self.stopped = (
                        f"it ran past its time limit of {_duration(int(words[2]))}"
                        " (set LAB_TEST_LIMIT to a number of seconds, or 0 for none)"
                    )
                else:
                    self.stopped = "ended by `lab test end`"
            elif line is not None and not line.startswith("lost "):
                continue
            if self._closed:
                self._ended.set()
                return
            if not self.stopped:
                self.lost.append(line[5:] if line else "the lab server")
            # Nothing the test is waiting for can be trusted to finish now.
            with self._lock:
                running = list(self._execs)
            for e in running:
                e.kill()
            if line is None or self.stopped:
                self._ended.set()
                return

    def check(self):
        """Raise if the test cannot go on: it was ended from outside, or a
        device or the server has dropped out."""
        if self.stopped:
            raise LabError(f"test {self.id}: {self.stopped}")
        if self.lost:
            raise LabError(f"test {self.id}: lost {', '.join(self.lost)}")

    def _forget(self, e):
        with self._lock:
            self._execs.discard(e)

    def spawn(self, device, command, stdout=None, stderr=None):
        """Start a command on one of the test's devices and return its Exec at once."""
        self.check()
        if device not in self.devices:
            raise LabError(f"{device} is not one of test {self.id}'s devices")
        e = Exec(self.id, device, command, stdout, stderr)
        e._on_done = self._forget
        with self._lock:
            self._execs.add(e)
        if e.returncode is not None:
            self._forget(e)
        return e

    def run(self, device, command, input=None, timeout=None, stdout=None, stderr=None):
        """Run a command to its end. Returns (exit status, stdout as bytes).

        The status is 124 if it had to be killed after `timeout` seconds.
        """
        e = self.spawn(device, command, stdout, stderr)
        if input:
            e.send_input(input)
        e.close_input()
        code = e.wait(timeout)
        if code is None:
            e.kill()
            return EXIT_TIMEOUT, e.output
        if e.error:
            # The stream closed with no status. If that is because a device or
            # the server dropped out, the watcher is about to say so: its
            # reason is the one worth reporting.
            deadline = time.monotonic() + 1
            while not (self.lost or self.stopped) and time.monotonic() < deadline:
                time.sleep(0.02)
        self.check()
        if e.error:
            raise LabError(f"{device}: {e.error}")
        return code, e.output

    def push(self, device, local, remote):
        """Copy a local file to a path on the device, keeping its permissions."""
        if os.path.isdir(local):
            raise LabError(f"{local} is a directory: only files can be pushed so far")
        if remote.endswith("/"):
            remote += os.path.basename(local)
        mode = f"{os.stat(local).st_mode & 0o777:o}"
        script = 'mkdir -p "$(dirname "$1")" && cat >"$1.part" && chmod "$2" "$1.part" && mv -f "$1.part" "$1"'
        e = self.spawn(device, ["sh", "-c", script, "sh", remote, mode])
        with open(local, "rb") as f:
            while e.poll() is None:
                data = f.read(DATA_MAX)
                if not data:
                    break
                e.send_input(data)
        e.close_input()
        code = e.wait()
        self.check()
        if code != 0:
            raise LabError(f"could not copy {local} to {device}:{remote}" + (f": {e.error}" if e.error else ""))

    def pull(self, device, remote, local):
        """Copy a file on the device to a local path, or into a local directory."""
        if os.path.isdir(local):
            local = os.path.join(local, os.path.basename(remote.rstrip("/")))
        with open(local + ".part", "wb") as f:
            code, _ = self.run(device, ["sh", "-c", 'cat "$1"', "sh", remote], stdout=f)
        if code != 0:
            os.unlink(local + ".part")
            raise LabError(f"could not copy {device}:{remote}")
        os.replace(local + ".part", local)
        return local

    def end(self, status="done"):
        """End the test, as "done", "failed" or "aborted". Returns once every
        device has killed what the test started, so they are free again."""
        if self._closed:
            return
        self._closed = True
        if not self._ended.is_set():
            with contextlib.suppress(LabError):
                self._conn.send(f"end {status}")
            if not self._ended.wait(SERVER_TIMEOUT + 5):
                print(f"test {self.id}: the lab server did not confirm the devices were cleaned up", file=sys.stderr)
        self._conn.close()

    def __enter__(self):
        return self

    def __exit__(self, kind, value, traceback):
        if kind is None:
            self.end("failed" if self.lost or self.stopped else "done")
        else:
            self.end("aborted" if issubclass(kind, KeyboardInterrupt) else "failed")
        return False
