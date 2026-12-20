#!/usr/bin/env python3
"""Ping test: round-trip time from one device to another.

  tests/ping.py dev1 dev2

The sender pings the receiver COUNT times (default 1). Fails if no reply
comes back.
"""

import argparse
import re

import labtest

RTT_RE = re.compile(r"(?:rtt|round-trip) min/avg/max(?:/mdev)? = ([\d.]+)/([\d.]+)/([\d.]+)(?:/([\d.]+))?")
COUNT_RE = re.compile(r"(\d+) packets transmitted, (\d+) (?:packets )?received")
# Windows ping: whole milliseconds, no deviation.
WIN_RTT_RE = re.compile(r"Minimum = (\d+)ms, Maximum = (\d+)ms, Average = (\d+)ms")
WIN_COUNT_RE = re.compile(r"Sent = (\d+), Received = (\d+)")


def run():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("sender")
    parser.add_argument("receiver")
    parser.add_argument("--count", type=int, default=1, help="pings to send (default: 1)")
    args = parser.parse_args()
    if args.sender == args.receiver:
        raise labtest.TestError("sender and receiver must be different devices")
    test_dir = labtest.start("ping", [args.sender, args.receiver])

    address, kind, seen = labtest.reach(args.sender, args.receiver)
    windows = labtest.platform(args.sender).startswith("windows")
    tools = {"ping": "Windows ping" if windows else labtest.tool_version(args.sender, "ping -V")}
    labtest.write_json(
        test_dir,
        "manifest.json",
        labtest.manifest("ping", args.sender, args.receiver, address, kind, seen, {"count": args.count}, tools),
    )

    # Give up on each reply after 5s, so a dead path fails instead of hanging.
    command = f"ping -n {args.count} -w 5000 {address}" if windows else f"ping -c {args.count} -W 5 {address}"
    started = labtest.now()
    code, out = labtest.remote(args.sender, command, timeout=args.count * 6 + 10, check=False)
    labtest.write_text(test_dir, "ping.txt", out)

    if windows:
        counts, rtt = WIN_COUNT_RE.search(out), WIN_RTT_RE.search(out)
        names = ("min", "max", "avg")
    else:
        counts, rtt = COUNT_RE.search(out), RTT_RE.search(out)
        names = ("min", "avg", "max", "mdev")
    result = {
        "transmitted": int(counts.group(1)) if counts else None,
        "received": int(counts.group(2)) if counts else None,
        "rtt_ms": None,
    }
    if rtt:
        result["rtt_ms"] = {n: float(v) for n, v in zip(names, rtt.groups()) if v is not None}
    path = dict(src=args.sender, dst=args.receiver, address_kind=kind, tool="ping", protocol="icmp", at=started)
    if windows:
        path["precision"] = "whole milliseconds"
    for name, value in (result["rtt_ms"] or {}).items():
        labtest.measure(f"rtt_{name}_ms", value, **path)
    if result["transmitted"]:
        lost = result["transmitted"] - result["received"]
        labtest.measure("loss_ratio", lost / result["transmitted"], packets=result["transmitted"], **path)
    labtest.write_result(test_dir, result)

    if not rtt:
        raise labtest.TestError(f"no reply from {args.receiver} at {address} (ping exit status {code})")
    print(f"{args.sender} -> {args.receiver} ({address}): rtt {result['rtt_ms']['avg']} ms")


if __name__ == "__main__":
    labtest.main(run)
