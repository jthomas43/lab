#!/usr/bin/env python3
"""udxperf test: UDX stream throughput from one device to another.

  tests/udxperf.py dev1 dev2

Builds udxperf from a libudx checkout (default ~/libudx, or $LIBUDX_DIR) for
both devices' platforms, copies it to them, and has the sender stream to the
receiver for TIME seconds (default 30). The manifest records the commit that
was built and whether the tree had uncommitted changes.
"""

import argparse
import os
import re
import time

import labtest
import udxbuild

# [  1] 0.0000-30.0000 sec  2.67 GByte  763 Mbit/sec cwnd=12 ... max_bw=123
LINE = re.compile(r"^\[\s*\d+\]\s+([\d.]+)-([\d.]+) sec\s+([\d.]+) ([KMGTP]?)Byte\s+([\d.]+) ([KMGTP]?)bit/sec(.*)$")
BYTES = {"": 1, "K": 2**10, "M": 2**20, "G": 2**30, "T": 2**40, "P": 2**50}
BITS = {"": 1, "K": 1e3, "M": 1e6, "G": 1e9, "T": 1e12, "P": 1e15}


def intervals(text):
    """Every report line udxperf printed, parsed. udxperf rounds to 3-4 digits."""
    out = []
    for line in text.splitlines():
        m = LINE.match(line.strip())
        if not m:
            continue
        entry = {
            "start": float(m.group(1)),
            "end": float(m.group(2)),
            "bytes": float(m.group(3)) * BYTES[m.group(4)],
            "bits_per_second": float(m.group(5)) * BITS[m.group(6)],
        }
        for key, value in re.findall(r"(\w+)=(-?[\d.]+)", m.group(7)):
            entry[key] = float(value) if "." in value else int(value)
        out.append(entry)
    return out


def summary(text):
    """The whole-run line: the one starting at zero that reaches furthest."""
    whole = [i for i in intervals(text) if i["start"] == 0]
    return max(whole, key=lambda i: i["end"]) if whole else None


def run():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("sender")
    parser.add_argument("receiver")
    parser.add_argument("--time", type=int, default=30, help="seconds to send for (default: 30)")
    parser.add_argument("--port", type=int, default=5001, help="UDP port on the receiver (default: 5001)")
    parser.add_argument("--libudx", default=udxbuild.DEFAULT_LIBUDX, help="libudx checkout to build (default: %(default)s)")
    args = parser.parse_args()
    if args.sender == args.receiver:
        raise labtest.TestError("sender and receiver must be different devices")
    test_dir = labtest.start("udxperf", [args.sender, args.receiver], expect=args.time)

    address, kind, seen = labtest.reach(args.sender, args.receiver)

    # Build for each device and put the binary in a directory of this test's own.
    remote_dir = {}
    binary = {}
    for device in (args.sender, args.receiver):
        target = labtest.platform(device)
        try:
            local = udxbuild.build(target, args.libudx)
        except udxbuild.BuildError as e:
            raise labtest.TestError(str(e))
        remote_dir[device] = f".lab/tmp/test{labtest.test_id()}-{device}"
        labtest.remote(device, f"mkdir -p {remote_dir[device]}")
        labtest.push(device, local, f"{remote_dir[device]}/{os.path.basename(local)}")
        binary[device] = f"{remote_dir[device]}/udxperf"
        labtest.remote(device, f"chmod 755 {binary[device]}*")

    params = {"time": args.time, "port": args.port, "protocol": "udx"}
    tools = {"libudx": labtest.git_version(args.libudx), "build_flags": " ".join(udxbuild.CFLAGS)}
    labtest.write_json(
        test_dir,
        "manifest.json",
        labtest.manifest("udxperf", args.sender, args.receiver, address, kind, seen, params, tools),
    )

    server_path = os.path.join(test_dir, "server.txt")
    try:
        with open(server_path, "w") as server_log:
            server = labtest.spawn(
                args.receiver, f"{binary[args.receiver]} -s -p {args.port} -i 1", stdout=server_log, stderr=labtest.STDOUT
            )
        try:
            # udxperf's client sends its handshake once, so the server must be
            # listening first: wait for it to say so.
            deadline = time.time() + 15
            while "Server listening" not in open(server_path).read():
                if server.poll() is not None or time.time() > deadline:
                    raise labtest.TestError(f"udxperf server did not start on {args.receiver}: see {server_path}")
                time.sleep(0.1)

            client = f"{binary[args.sender]} -c {address} -p {args.port} -t {args.time} -i 1 -x 2>&1"
            started = labtest.now()
            code, out = labtest.remote(args.sender, client, timeout=args.time + 30, check=False)
            labtest.write_text(test_dir, "client.txt", out)
            sent = summary(out)
            if code != 0 or sent is None:
                raise labtest.TestError(f"udxperf client on {args.sender} gave no report (exit status {code})")

            # The server reports when the stream ends, then keeps running.
            deadline = time.time() + 10
            received = None
            while time.time() < deadline:
                received = summary(open(server_path).read())
                if received and received["end"] >= args.time - 1:
                    break
                time.sleep(0.2)
        finally:
            if server.poll() is None:
                server.kill()
    finally:
        for device, path in remote_dir.items():
            labtest.remote(device, f"rm -rf {path}", check=False)

    if received is None:
        raise labtest.TestError(f"udxperf server on {args.receiver} gave no report: see {server_path}")
    result = {
        "seconds": received["end"],
        "sent_bytes": sent["bytes"],
        "received_bytes": received["bytes"],
        "sent_bits_per_second": sent["bits_per_second"],
        "received_bits_per_second": received["bits_per_second"],
        "retransmits": sent.get("rtx_count"),
        "rto_count": sent.get("rto_count"),
        "fast_recovery_count": sent.get("fast_recovery_count"),
        "precision": "udxperf prints 3-4 significant digits",
    }
    path = dict(
        src=args.sender, dst=args.receiver, address_kind=kind, tool="udxperf", protocol="udx",
        at=started, seconds=result["seconds"],
    )
    labtest.measure("throughput_bps", result["received_bits_per_second"], precision="3-4 significant digits", **path)
    labtest.measure("transfer_bytes", result["received_bytes"], precision="3-4 significant digits", **path)
    labtest.measure("retransmits", result["retransmits"], **path)
    labtest.write_result(test_dir, result)
    mbit = result["received_bits_per_second"] / 1e6
    print(f"{args.sender} -> {args.receiver} ({address}): {mbit:.1f} Mbit/s over {result['seconds']:.1f}s")


if __name__ == "__main__":
    labtest.main(run)
