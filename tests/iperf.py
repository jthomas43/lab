#!/usr/bin/env python3
"""iperf test: TCP throughput from one device to another.

  tests/iperf.py dev1 dev2

The receiver runs an iperf3 server; the sender sends to it for TIME seconds
(default 30). Needs iperf3 on both devices.
"""

import argparse
import json
import os
import time

import labtest


def run():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("sender")
    parser.add_argument("receiver")
    parser.add_argument("--time", type=int, default=30, help="seconds to send for (default: 30)")
    parser.add_argument("--port", type=int, default=5201, help="server port on the receiver (default: 5201)")
    args = parser.parse_args()
    if args.sender == args.receiver:
        raise labtest.TestError("sender and receiver must be different devices")
    test_dir = labtest.start("iperf", [args.sender, args.receiver], expect=args.time)

    address, kind, seen = labtest.reach(args.sender, args.receiver)
    tools = {}
    for role, device in (("sender", args.sender), ("receiver", args.receiver)):
        tools[f"iperf3_{role}"] = labtest.tool_version(device, "iperf3 --version")
        if tools[f"iperf3_{role}"] is None:
            raise labtest.TestError(f"iperf3 is not installed on {device}")
    params = {"time": args.time, "port": args.port, "protocol": "tcp"}
    labtest.write_json(
        test_dir,
        "manifest.json",
        labtest.manifest("iperf", args.sender, args.receiver, address, kind, seen, params, tools),
    )

    # -1: serve one client and exit. If the test dies first, ending the test
    # kills the server on the device.
    with open(os.path.join(test_dir, "server.txt"), "w") as server_log:
        server = labtest.spawn(args.receiver, f"iperf3 -s -1 -p {args.port}", stdout=server_log, stderr=labtest.STDOUT)
    try:
        # The server needs a moment to start listening: retry while refused.
        client = f"iperf3 -c {address} -p {args.port} -t {args.time} -J"
        for attempt in range(20):
            started = labtest.now()
            code, out = labtest.remote(args.sender, client, timeout=args.time + 30, check=False)
            try:
                report = json.loads(out)
            except ValueError:
                raise labtest.TestError(f"iperf3 client on {args.sender} gave no report (exit status {code})")
            error = report.get("error", "")
            if "unable to connect" not in error or server.poll() is not None:
                break
            time.sleep(0.5)
        labtest.write_text(test_dir, "iperf.json", out)
        if error:
            raise labtest.TestError(f"iperf3: {error}")
        server.wait(timeout=15)
    finally:
        if server.poll() is None:
            server.kill()

    end = report["end"]
    sent, received = end["sum_sent"], end["sum_received"]
    result = {
        "seconds": sent["seconds"],
        "sent_bytes": sent["bytes"],
        "received_bytes": received["bytes"],
        "sent_bits_per_second": sent["bits_per_second"],
        "received_bits_per_second": received["bits_per_second"],
        "retransmits": sent.get("retransmits"),
        "sender_cpu_percent": end["cpu_utilization_percent"]["host_total"],
        "receiver_cpu_percent": end["cpu_utilization_percent"]["remote_total"],
    }
    path = dict(
        src=args.sender, dst=args.receiver, address_kind=kind, tool="iperf3", protocol="tcp",
        at=started, seconds=received["seconds"],
    )
    labtest.measure("throughput_bps", result["received_bits_per_second"], **path)
    labtest.measure("transfer_bytes", result["received_bytes"], **path)
    labtest.measure("retransmits", result["retransmits"], **path)
    labtest.measure("cpu_sender_pct", result["sender_cpu_percent"], **path)
    labtest.measure("cpu_receiver_pct", result["receiver_cpu_percent"], **path)
    labtest.write_result(test_dir, result)
    mbit = result["received_bits_per_second"] / 1e6
    print(f"{args.sender} -> {args.receiver} ({address}): {mbit:.1f} Mbit/s over {result['seconds']:.1f}s")


if __name__ == "__main__":
    labtest.main(run)
