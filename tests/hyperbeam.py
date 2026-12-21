#!/usr/bin/env python3
"""hyperbeam test: time to send SIZE bytes through a hyperbeam pipe.

  tests/hyperbeam.py dev1 dev2

Copies a hyperbeam checkout (default ~/hyperbeam, or $HYPERBEAM_DIR) with the
node_modules it has right now to both devices, so the test runs exactly the
udx-native, hyperdht and friends in that tree. The receiver announces on the
DHT, the sender connects and sends SIZE bytes (default 1G) of random data.
The time is measured on the receiver, from the first byte to the end of the
stream. Needs node on both devices and internet access for the DHT.

Android has no node: there the test runs under Bare, which is sent along with
the package, and swaps in the few modules that need it: see bare_overlay().
"""

import argparse
import base64
import hashlib
import io
import ipaddress
import json
import os
import re
import shutil
import subprocess
import tarfile
import time

import labtest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_HYPERBEAM = os.environ.get("HYPERBEAM_DIR") or os.path.expanduser("~/hyperbeam")
# How node names the platforms in a package's prebuilds/ directory.
NODE_PLATFORM = {"linux-aarch64": "linux-arm64", "linux-x86_64": "linux-x64", "windows-x86_64": "win32-x64", "android-aarch64": "android-arm64"}
# Platforms that run the test under Bare instead of node.
BARE_PLATFORMS = {"android-aarch64"}
# The Bare runtime to use, and the date its companion modules are taken as of.
# A native module only loads in a Bare of about its own age, so these go with
# the udx-native the checkout has (1.14.0, October 2024): move them together
# with it. Bare 1.40 cannot load that udx-native.
BARE_VERSION = "1.12.3"
BARE_AS_OF = "2024-12-14"
# Under Bare these replace what the checkout has: the checkout's own version
# cannot load there. Everything else, udx-native included, comes from the checkout.
BARE_REPLACED = {"sodium-native": "4"}
# Modules Bare needs that node has built in, and what beam.js uses to write to stdout.
BARE_ADDED = ["events", "bare-crypto", "bare-fs"]
# Node's built-in names, pointed at their Bare equivalents.
BARE_SHIMS = {"crypto": "bare-crypto", "fs": "bare-fs", "path": "bare-path"}
REPORTED = ("hyperdht", "dht-rpc", "udx-native", "sodium-native", "@hyperswarm/secret-stream", "streamx")


def parse_size(text):
    m = re.fullmatch(r"(\d+)([KMG]?)", text.upper())
    if not m or int(m.group(1)) == 0:
        raise labtest.TestError(f"bad size {text!r}: use e.g. 500M, 1G or a number of bytes")
    return int(m.group(1)) * {"": 1, "K": 2**10, "M": 2**20, "G": 2**30}[m.group(2)]


def bare_overlay():
    """A node_modules directory with what a Bare device needs besides the checkout.

    Installed from npm once, into builds/bare-overlay, and reused: delete that
    directory to fetch current versions. The checkout itself is never touched.
    """
    overlay = os.path.join(ROOT, "builds", "bare-overlay")
    wanted = [f"--before={BARE_AS_OF}"] + [f"{name}@{version}" for name, version in BARE_REPLACED.items()] + BARE_ADDED
    stamp = os.path.join(overlay, "installed.txt")
    if not os.path.exists(stamp) or open(stamp).read().split() != wanted:
        shutil.rmtree(os.path.join(overlay, "node_modules"), ignore_errors=True)
        os.makedirs(overlay, exist_ok=True)
        with open(os.path.join(overlay, "package.json"), "w") as f:
            json.dump({"name": "lab-bare-overlay", "private": True}, f)
        done = subprocess.run(
            ["npm", "install", "--ignore-scripts", "--no-audit", "--no-fund", *wanted],
            cwd=overlay, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )  # fmt: skip
        if done.returncode != 0:
            raise labtest.TestError(f"could not install modules for Bare:\n{done.stdout[-2000:]}")
        with open(stamp, "w") as f:
            f.write(" ".join(wanted) + "\n")
    return os.path.join(overlay, "node_modules")


def bare_runtime(node_platform):
    """The Bare executable for a platform, downloaded from npm once."""
    directory = os.path.join(ROOT, "builds", "bare-overlay", f"runtime-{BARE_VERSION}-{node_platform}")
    binary = os.path.join(directory, "package", "bin", "bare")
    if not os.path.exists(binary):
        shutil.rmtree(directory, ignore_errors=True)
        os.makedirs(directory)
        packed = subprocess.run(
            ["npm", "pack", "--silent", f"bare-runtime-{node_platform}@{BARE_VERSION}"], cwd=directory, stdout=subprocess.PIPE, text=True
        )
        if packed.returncode != 0:
            raise labtest.TestError(f"could not download Bare {BARE_VERSION} for {node_platform}")
        with tarfile.open(os.path.join(directory, packed.stdout.strip().splitlines()[-1])) as tar:
            tar.extractall(directory, filter="data")
    return binary


def tree(root, keep):
    """Files of one package directory, with only the prebuilt binaries for `keep`."""
    files = []
    for base, dirs, names in os.walk(root):
        if os.path.basename(base) == "prebuilds":
            dirs[:] = [d for d in dirs if d == keep]
        dirs[:] = sorted(d for d in dirs if d not in (".git", "node_modules"))
        files += [os.path.join(base, n) for n in sorted(names)]
    return files


def package(directory, platform):
    """Tarball of hyperbeam and its runtime dependencies for one platform. Returns (path, cache key).

    Only the dependencies `npm ls --omit=dev` lists are included, and of their
    prebuilt binaries only those for the platform. The key changes whenever any
    included file does.
    """
    listed = subprocess.run(
        ["npm", "ls", "--omit=dev", "--all", "--parseable"], cwd=directory, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True
    ).stdout.split("\n")
    modules = os.path.join(directory, "node_modules")
    roots = [p for p in listed[1:] if p.startswith(modules + os.sep)]
    if not roots:
        raise labtest.TestError(f"could not list hyperbeam's dependencies in {directory}: is npm installed and node_modules present?")

    keep = NODE_PLATFORM[platform]
    bare = platform in BARE_PLATFORMS
    # (file, name in the tarball)
    entries = [(os.path.join(directory, f), f) for f in ("index.js", "package.json")]
    present = set()
    for root in sorted(set(roots)):
        name = os.path.relpath(root, modules)
        present.add(name)
        if bare and name in BARE_REPLACED:
            continue
        entries += [(f, os.path.relpath(f, directory)) for f in tree(root, keep)]
    shims = {}
    if bare:
        overlay = bare_overlay()
        for name in sorted(os.listdir(overlay)):
            if name.startswith(".") or (name in present and name not in BARE_REPLACED):
                continue
            root = os.path.join(overlay, name)
            entries += [(f, os.path.join("node_modules", os.path.relpath(f, overlay))) for f in tree(root, keep)]
        entries.append((bare_runtime(keep), "bare"))
        shims = {f"node_modules/{name}/index.js": f"module.exports = require('{target}')\n" for name, target in BARE_SHIMS.items()}

    digest = hashlib.sha256(f"2\0{keep}\0{sorted(shims.items())}\n".encode())  # the 2: bump when the layout changes
    for path, name in entries:
        info = os.stat(path)
        digest.update(f"{name}\0{info.st_size}\0{info.st_mtime_ns}\n".encode())
    key = digest.hexdigest()[:12]

    out = os.path.join(ROOT, "builds", "hyperbeam", f"{key}.tar.gz")
    if not os.path.exists(out):
        os.makedirs(os.path.dirname(out), exist_ok=True)
        with tarfile.open(out + ".tmp", "w:gz", compresslevel=1) as tar:
            for path, name in entries:
                info = tar.gettarinfo(path, arcname=name)
                if name == "bare":
                    info.mode = 0o755  # npm packs it without the execute bit
                with open(path, "rb") as f:
                    tar.addfile(info, f)
            for name, text in shims.items():
                info = tarfile.TarInfo(name)
                info.size, info.mode = len(text), 0o644
                tar.addfile(info, io.BytesIO(text.encode()))
        os.replace(out + ".tmp", out)
    return out, key


def versions(directory):
    found = {}
    for name in REPORTED:
        try:
            with open(os.path.join(directory, "node_modules", name, "package.json")) as f:
                found[name] = json.load(f)["version"]
        except (OSError, ValueError, KeyError):
            found[name] = None
    return found


def events(text):
    out = {}
    for line in text.splitlines():
        try:
            event = json.loads(line)
            out[event["event"]] = event
        except (ValueError, KeyError, TypeError):
            pass
    return out


def run():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("sender")
    parser.add_argument("receiver")
    parser.add_argument("--size", default="1G", help="how much to send, e.g. 500M, 1G (default: 1G)")
    parser.add_argument("--timeout", type=int, default=900, help="give up after this many seconds (default: 900)")
    parser.add_argument("--hyperbeam", default=DEFAULT_HYPERBEAM, help="hyperbeam checkout to run (default: %(default)s)")
    args = parser.parse_args()
    if args.sender == args.receiver:
        raise labtest.TestError("sender and receiver must be different devices")
    test_dir = labtest.start("hyperbeam", [args.sender, args.receiver], expect=args.timeout)
    size = parse_size(args.size)
    directory = os.path.abspath(args.hyperbeam)
    pair = (args.sender, args.receiver)

    tools = {"hyperbeam": labtest.git_version(directory), "packages": versions(directory)}
    platform = {d: labtest.platform(d) for d in pair}
    for role, device in zip(("sender", "receiver"), pair):
        if platform[device] in BARE_PLATFORMS:
            runtime = f"bare v{BARE_VERSION}"  # sent with the package
        else:
            runtime = labtest.tool_version(device, "node --version")
            runtime = runtime and f"node {runtime}"
        if runtime is None:
            raise labtest.TestError(f"node is not installed on {device}")
        tools[f"runtime_{role}"] = runtime

    # The package is kept on each device under its key, so it is only copied
    # when something in the checkout has changed.
    scratch = {d: f".lab/tmp/test{labtest.test_id()}-{d}" for d in pair}
    module, beam = {}, {}
    tools["package_keys"] = {}
    try:
        for device in pair:
            tarball, key = package(directory, platform[device])
            tools["package_keys"][device] = key
            module[device] = f".lab/cache/hyperbeam-{key}"
            labtest.remote(device, f"mkdir -p .lab/cache {scratch[device]}")
            labtest.push(device, os.path.join(ROOT, "tests", "beam.js"), f"{scratch[device]}/beam.js")
            code, _ = labtest.remote(device, f"test -d {module[device]}", check=False)
            if code != 0:
                labtest.push(device, tarball, f"{scratch[device]}/hyperbeam.tar.gz")
                labtest.remote(
                    device,
                    f"mkdir {scratch[device]}/unpack && tar xzf {scratch[device]}/hyperbeam.tar.gz -C {scratch[device]}/unpack"
                    f" && (mv {scratch[device]}/unpack {module[device]} 2>/dev/null || test -d {module[device]})",
                )
            if platform[device] in BARE_PLATFORMS:
                # Bare is given absolute paths: it has no path module of its own to resolve them.
                beam[device] = f'"$PWD/{module[device]}/bare" "$PWD/{scratch[device]}/beam.js" {{mode}} "$PWD/{module[device]}"'
            else:
                beam[device] = f"node {scratch[device]}/beam.js {{mode}} {module[device]}"

        params = {"bytes": size, "protocol": "hyperbeam"}
        labtest.write_json(
            test_dir, "manifest.json", labtest.manifest("hyperbeam", args.sender, args.receiver, None, "dht", {}, params, tools)
        )

        # Same form as the phrases hyperbeam makes up itself: 32 random bytes in base32.
        phrase = base64.b32encode(os.urandom(32)).decode().rstrip("=").lower()
        receiver_path = os.path.join(test_dir, "receiver.txt")
        with open(receiver_path, "w") as log:
            receiver = labtest.spawn(
                args.receiver, f"{beam[args.receiver].format(mode='recv')} {phrase}", stdout=log, stderr=labtest.STDOUT
            )
        try:
            # The sender can only find the receiver once it has announced.
            deadline = time.time() + 60
            while "listening" not in events(open(receiver_path).read()):
                if receiver.poll() is not None or time.time() > deadline:
                    raise labtest.TestError(f"hyperbeam did not start listening on {args.receiver}: see {receiver_path}")
                time.sleep(0.2)

            started, started_at = time.time(), labtest.now()
            code, out = labtest.remote(
                args.sender,
                f"{beam[args.sender].format(mode='send')} {phrase} {size} 2>&1",
                timeout=args.timeout,
                check=False,
            )
            labtest.write_text(test_dir, "sender.txt", out)
            sent = events(out)
            if code != 0 or "done" not in sent:
                reason = sent.get("error", {}).get("message") or f"exit status {code}"
                raise labtest.TestError(f"hyperbeam sender on {args.sender} failed: {reason}")
            receiver.wait(timeout=30)
        finally:
            if receiver.poll() is None:
                receiver.kill()
    finally:
        for device in pair:
            labtest.remote(device, f"rm -rf {scratch[device]}", check=False)

    got = events(open(receiver_path).read())
    if "done" not in got:
        raise labtest.TestError(f"hyperbeam receiver on {args.receiver} did not finish: see {receiver_path}")
    done = got["done"]
    result = {
        "seconds": done["seconds"],
        "sent_bytes": sent["done"]["bytes"],
        "received_bytes": done["bytes"],
        "received_bits_per_second": done["bytes"] * 8 / done["seconds"] if done["seconds"] else None,
        "sender_seconds": sent["done"]["seconds"],
        "connect_seconds": round(sent["connected"]["t"] / 1000 - started, 3) if "connected" in sent else None,
        "sender_peer": sent.get("connected", {}).get("peer"),
        "receiver_peer": got.get("connected", {}).get("peer"),
    }
    # The peer the sender ended up talking to says what kind of path the DHT
    # found. A private address is the local network; anything else could be
    # the receiver's public address or a relay, which cannot be told apart here.
    peer = (result["sender_peer"] or {}).get("host")
    try:
        kind = "local" if ipaddress.ip_address(peer).is_private else None
    except ValueError:
        kind = None
    path = dict(
        src=args.sender, dst=args.receiver, address_kind=kind, tool="hyperbeam", protocol="hyperbeam",
        at=started_at, peer=peer,
    )
    labtest.measure("throughput_bps", result["received_bits_per_second"], seconds=done["seconds"], **path)
    labtest.measure("transfer_bytes", result["received_bytes"], seconds=done["seconds"], **path)
    if result["connect_seconds"] is not None:
        labtest.measure("connect_ms", round(result["connect_seconds"] * 1000), **path)
    labtest.write_result(test_dir, result)
    if done["bytes"] != size:
        raise labtest.TestError(f"receiver got {done['bytes']} bytes, expected {size}")
    mbit = result["received_bits_per_second"] / 1e6
    print(f"{args.sender} -> {args.receiver}: {size} bytes in {done['seconds']:.1f}s, {mbit:.1f} Mbit/s (connected in {result['connect_seconds']}s)")


if __name__ == "__main__":
    labtest.main(run)
