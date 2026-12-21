"""Shared plumbing for lab test programs.

A test is a program that takes its devices from the lab server and holds them
for as long as it runs:

    def run():
        args = parser.parse_args()
        test_dir = labtest.start("ping", [args.sender, args.receiver])
        code, out = labtest.remote(args.sender, "ping -c 3 ...")
        ...

    labtest.main(run)

start() opens the test: the devices and their networks are this program's
until it exits, however it exits, and then the server has the devices kill
whatever the test left running. It returns the test's directory, where the
program leaves two files:

  manifest.json  what was run: devices, roles, addresses, tool versions, parameters
  result.json    what was measured: the test's own fields, plus a "measurements"
                 list of numbers in units shared by all tests (see measure())

Exit status: 0 done, 1 failed, 3 a device or network is in use.

Standard library only.
"""

import datetime
import json
import os
import signal
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "lib"))

import labclient  # noqa: E402

LAB = os.path.join(ROOT, "bin", "lab")
STDOUT = labclient.Exec.STDOUT

_test = None


class TestError(Exception):
    """The test could not be carried out. Reported without a traceback."""


def _interrupted(signum, frame):
    raise KeyboardInterrupt


def main(run):
    """Entry point for a test program: run(), then end the test it started
    as done, failed or aborted."""
    name = os.path.basename(sys.argv[0])
    signal.signal(signal.SIGTERM, _interrupted)
    signal.signal(signal.SIGHUP, _interrupted)
    status, code = "failed", 1
    try:
        run()
        if _test:
            _test.check()
        status, code = "done", 0
    except (TestError, labclient.LabError) as e:
        # Whatever went wrong, a device dropping out is the reason to report.
        lost = f"lost {', '.join(_test.lost)}" if _test and _test.lost else None
        print(f"{name}: {lost or e}", file=sys.stderr)
        code = getattr(e, "code", 1)
    except KeyboardInterrupt:
        status, code = "aborted", 130
    finally:
        if _test:
            signal.signal(signal.SIGINT, signal.SIG_IGN)  # finish the cleanup
            _test.end(status)
    sys.exit(code)


def start(test_type, devices, expect=None):
    """Take the devices and begin the test. Returns the test's directory.

    The server ends a test that holds its devices for more than 30 minutes.
    A test that knows it will measure for `expect` seconds says so here, and
    gets that long and ten minutes for everything around it, if that is more.
    Whoever runs the program can set any limit with $LAB_TEST_LIMIT.
    """
    global _test
    if _test:
        raise TestError("this program has already started its test")
    limit = expect + 600 if expect is not None and expect + 600 > 1800 else None
    _test = labclient.Test(devices, test_type, limit=limit)
    return _test.dir


def test_id():
    return _test.id


def lab(*args, check=True):
    """Run a lab command inside this test and return its CompletedProcess, stdout captured as text."""
    result = subprocess.run([LAB, *args], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True)
    if check and result.returncode != 0:
        raise TestError(f"`lab {' '.join(args)}` failed with status {result.returncode}")
    return result


def remote(device, command, timeout=None, check=True):
    """Run a shell command on a device. Returns (exit status, stdout).

    The status is 124 if the command had to be killed after `timeout` seconds.
    """
    code, out = _test.run(device, command, timeout=timeout)
    if check and code != 0:
        raise TestError(f"on {device}: `{command}` failed with status {code}")
    return code, out.decode(errors="replace")


def spawn(device, command, stdout=None, stderr=None):
    """Start a shell command on a device without waiting for it.

    Returns a labclient.Exec: poll(), wait(timeout) and kill(). `stdout` is a
    file to write its output to as it arrives; stderr=labtest.STDOUT sends
    stderr there too. Ending the test kills it if it is still running.
    """
    return _test.spawn(device, command, stdout, stderr)


def tool_version(device, command):
    """First line of a version command's output, or None if the tool is missing."""
    code, out = remote(device, f"{command} 2>&1", check=False)
    return out.strip().splitlines()[0] if code == 0 and out.strip() else None


def devices():
    """Inventory as {device id: device}, from `lab devices --json`."""
    return {d["id"]: d for d in json.loads(lab("devices", "--json").stdout)}


def probe(device, network=None):
    """Fresh result of `lab network probe` for a device (addresses, firewall).

    `network` says which of the device's networks to probe, if it has several.
    """
    args = ["network", "probe", device, "--json"] + (["--network", network] if network else [])
    result = lab(*args, check=False)
    try:
        return json.loads(result.stdout)
    except ValueError:
        raise TestError(f"could not probe {device}: is LAB_REFLECTORS set and the agent installed?")


def reach(sender, receiver):
    """How `sender` should address `receiver`. Returns (address, kind, probe result).

    - on a shared network: the receiver's local address
    - otherwise, if the receiver's firewall is open: its public address
    - otherwise it cannot be reached directly, and the test cannot run
    """
    inventory = devices()
    for d in (sender, receiver):
        if d not in inventory:
            raise TestError(f"no such device: {d}")
    networks = lambda d: {n["id"] for n in inventory[d]["networks"]}
    shared = networks(sender) & networks(receiver)
    seen = probe(receiver, sorted(shared)[0] if shared else None)
    if shared:
        if not seen.get("local_addr"):
            raise TestError(f"{receiver} shares {', '.join(sorted(shared))} with {sender} but has no local address")
        return seen["local_addr"], "local", seen
    if seen.get("firewall") == "open" and seen.get("public_addr"):
        return seen["public_addr"], "public", seen
    raise TestError(
        f"{receiver} is not directly reachable from {sender}: no shared network and its "
        f"firewall is {seen.get('firewall', 'unknown')}, not open"
    )


ARCHES = {"aarch64": "aarch64", "arm64": "aarch64", "x86_64": "x86_64", "amd64": "x86_64"}


def platform(device):
    """A device's platform as lab names its builds, e.g. "linux-aarch64" or "windows-x86_64"."""
    info = devices().get(device)
    if info is None:
        raise TestError(f"no such device: {device}")
    if not info["os"] or info["arch"] not in ARCHES:
        raise TestError(f"{device} has no known OS and architecture: its agent has never connected")
    return f"{info['os']}-{ARCHES[info['arch']]}"


def push(device, local, remote_path):
    _test.push(device, local, remote_path)


def git_version(directory):
    """Commit, branch and whether tracked files are modified, for a manifest."""

    def git(*args):
        result = subprocess.run(["git", "-C", directory, *args], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        return result.stdout.strip() if result.returncode == 0 else None

    return {
        "path": os.path.abspath(directory),
        "commit": git("rev-parse", "HEAD"),
        "branch": git("branch", "--show-current"),
        "dirty": bool(git("status", "--porcelain", "--untracked-files=no")),
    }


def now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="milliseconds")


def write_json(test_dir, name, data):
    path = os.path.join(test_dir, name)
    with open(path, "w") as f:
        json.dump(data, f, indent=2)
        f.write("\n")
    return path


def write_text(test_dir, name, text):
    with open(os.path.join(test_dir, name), "w") as f:
        f.write(text)


# Every metric a test may report, and its unit. Add a line to add a metric;
# never change a unit, or old results stop being comparable.
METRICS = {
    "throughput_bps": "bit/s",  # as seen by the receiver
    "transfer_bytes": "bytes",  # as seen by the receiver
    "rtt_min_ms": "ms",
    "rtt_avg_ms": "ms",
    "rtt_max_ms": "ms",
    "rtt_mdev_ms": "ms",
    "loss_ratio": "0-1",
    "retransmits": "count",
    "mtu_bytes": "bytes",
    "cpu_sender_pct": "percent",
    "cpu_receiver_pct": "percent",
    "connect_ms": "ms",
}

_measurements = []


def measure(metric, value, *, src, dst, tool, protocol, address_kind=None, at=None, seconds=None, **meta):
    """Record one measured number about the path from `src` to `dst`.

    `src` and `dst` are device ids, in the direction the data flowed. `tool` is
    what measured ("iperf3", "udxperf", "ping"), `protocol` what was carried
    ("tcp", "udx", "icmp"). `at` is when the measurement started (default:
    now), `seconds` how long it ran. Other keyword arguments are kept as `meta`.

    A value of None is skipped, so tools that only sometimes report a number
    need no special handling. Nothing is saved until write_result().
    """
    if metric not in METRICS:
        raise ValueError(f"unknown metric {metric!r}: add it to labtest.METRICS")
    if value is None:
        return
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"{metric} must be a number, not {value!r}")
    _measurements.append(
        {
            "metric": metric,
            "value": value,
            "unit": METRICS[metric],
            "src": src,
            "dst": dst,
            "address_kind": address_kind,
            "tool": tool,
            "protocol": protocol,
            "at": at or now(),
            "seconds": seconds,
            "meta": meta,
        }
    )


def write_result(test_dir, result):
    """Write result.json: the test's own fields plus everything given to measure()."""
    return write_json(test_dir, "result.json", {**result, "measurements": _measurements})


def manifest(test, sender, receiver, address, kind, seen, params, tools):
    """The standard manifest for a one-sender, one-receiver test."""
    return {
        "test": test,
        "test_id": _test.id,
        "started_at": now(),
        "sender": {"device": sender},
        "receiver": {
            "device": receiver,
            "address": address,
            "address_kind": kind,
            "firewall": seen.get("firewall"),
            "local_addr": seen.get("local_addr"),
            "public_addr": seen.get("public_addr"),
        },
        "params": params,
        "tools": tools,
    }
