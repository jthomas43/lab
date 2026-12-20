"""Build libudx's udxperf for the platforms lab devices run on.

  tests/udxbuild.py [--libudx DIR] PLATFORM...

Builds straight from a libudx checkout, whatever state it is in, so a test
measures exactly the code in that tree. Output goes to builds/ next to tests/:

  builds/libuv-<version>/<platform>/   libuv, built once per platform
  builds/udxperf/<platform>/udxperf    rebuilt on every call (it takes seconds)

The only addition to libudx's own code is udxperf-shim.c, which turns off
stdout buffering. Everything is linked statically, so the binary runs on a
device with nothing installed. Other platforms are cross-compiled and need the matching compiler.
"""

import os
import platform as host
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILDS = os.path.join(ROOT, "builds")
DEFAULT_LIBUDX = os.environ.get("LIBUDX_DIR") or os.path.expanduser("~/libudx")
CFLAGS = ["-O2", "-std=gnu99"]

WINDOWS_LIBS = ["-lws2_32", "-liphlpapi", "-luserenv", "-lpsapi", "-luser32", "-ladvapi32", "-ldbghelp", "-lole32", "-lshell32", "-luuid"]
TARGETS = {
    "linux-aarch64": {"cc": "aarch64-linux-gnu-gcc", "system": "Linux", "cpu": "aarch64", "io": "io_posix.c", "libs": ["-lpthread", "-ldl", "-lm"], "exe": ""},
    "linux-x86_64": {"cc": "x86_64-linux-gnu-gcc", "system": "Linux", "cpu": "x86_64", "io": "io_posix.c", "libs": ["-lpthread", "-ldl", "-lm"], "exe": ""},
    # Android: static musl, as for lab-agent. An Android app may run it, as long
    # as it keeps to the system calls Android allows apps.
    "android-aarch64": {"cc": "musl-gcc", "system": "Linux", "cpu": "aarch64", "io": "io_posix.c", "libs": ["-lpthread", "-ldl", "-lm"], "exe": "", "kernel_headers": True},
    "windows-x86_64": {"cc": "x86_64-w64-mingw32-gcc", "system": "Windows", "cpu": "x86_64", "io": "io_win.c", "libs": WINDOWS_LIBS, "exe": ".exe"},
}  # fmt: skip


class BuildError(Exception):
    pass


def run(command, what):
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if result.returncode != 0:
        raise BuildError(f"{what} failed:\n{result.stdout[-3000:]}")


def compiler(target):
    spec = TARGETS[target]
    if shutil.which(spec["cc"]):
        return spec["cc"]
    if spec["system"] == "Linux" and host.system() == "Linux" and host.machine() == spec["cpu"]:
        return "cc"
    raise BuildError(f"no compiler for {target}: {spec['cc']} not found")


def extra_flags(target):
    """Compiler flags a target needs beyond CFLAGS."""
    if not TARGETS[target].get("kernel_headers"):
        return []
    # musl-gcc only sees musl's own headers. libuv wants a few of the kernel's
    # as well: offer those, and nothing else from /usr/include, through links.
    include = os.path.join(BUILDS, "kernel-headers", TARGETS[target]["cpu"])
    multiarch = f"/usr/include/{TARGETS[target]['cpu']}-linux-gnu/asm"
    for name, source in (("linux", "/usr/include/linux"), ("asm-generic", "/usr/include/asm-generic"), ("asm", multiarch)):
        if not os.path.isdir(source):
            raise BuildError(f"kernel headers not found at {source}: install linux-libc-dev")
        if not os.path.islink(os.path.join(include, name)):
            os.makedirs(include, exist_ok=True)
            os.symlink(source, os.path.join(include, name))
    # __ANDROID_API__ makes libuv keep to the system calls Android allows apps
    # (no io_uring, statx or getrandom): 26 is the oldest Android the app runs on.
    return ["-idirafter", include, "-D__ANDROID_API__=26"]


def libuv(libudx, target, cc):
    """Path to (libuv.a, include dir) for a target, building libuv if needed."""
    source = os.path.join(libudx, "build", "_deps", "github+libuv+libuv-src")
    if not os.path.isdir(source):
        raise BuildError(f"libuv source not found at {source}: configure libudx with cmake once so it is fetched")
    with open(os.path.join(libudx, "CMakeLists.txt")) as f:
        version = re.search(r"libuv/libuv@([\w.]+)", f.read())
    out = os.path.join(BUILDS, f"libuv-{version.group(1) if version else 'unknown'}", target)
    archive = os.path.join(out, "libuv.a")
    if not os.path.exists(archive):
        spec = TARGETS[target]
        run(
            ["cmake", "-S", source, "-B", out, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
             f"-DCMAKE_SYSTEM_NAME={spec['system']}", f"-DCMAKE_SYSTEM_PROCESSOR={spec['cpu']}",
             f"-DCMAKE_C_COMPILER={cc}", f"-DCMAKE_C_FLAGS={' '.join(extra_flags(target))}", "-DLIBUV_BUILD_SHARED=OFF", "-DLIBUV_BUILD_TESTS=OFF", "-DLIBUV_BUILD_BENCH=OFF"],
            f"configuring libuv for {target}",
        )  # fmt: skip
        run(["ninja", "-C", out], f"building libuv for {target}")
    return archive, os.path.join(source, "include")


def sources(libudx, target):
    """libudx's source files, as its CMakeLists.txt lists them, plus the platform's io file."""
    with open(os.path.join(libudx, "CMakeLists.txt")) as f:
        names = sorted(set(re.findall(r"src/(\w+\.c)\b", f.read())) - {"io_posix.c", "io_win.c"})
    if not names:
        raise BuildError(f"no sources found in {libudx}/CMakeLists.txt")
    return [os.path.join(libudx, "src", n) for n in names + [TARGETS[target]["io"]]]


def build(target, libudx=DEFAULT_LIBUDX):
    """Build udxperf for one target and return the path of the binary."""
    if target not in TARGETS:
        raise BuildError(f"udxperf cannot be built for {target} (known: {', '.join(TARGETS)})")
    libudx = os.path.abspath(libudx)
    cc = compiler(target)
    archive, include = libuv(libudx, target, cc)
    out = os.path.join(BUILDS, "udxperf", target, "udxperf" + TARGETS[target]["exe"])
    os.makedirs(os.path.dirname(out), exist_ok=True)
    run(
        [cc, *CFLAGS, *extra_flags(target), "-I", os.path.join(libudx, "include"), "-I", include,
         *sources(libudx, target), os.path.join(libudx, "examples", "udxperf.c"),
         os.path.join(ROOT, "tests", "udxperf-shim.c"),
         archive, "-static", *TARGETS[target]["libs"], "-o", out],
        f"compiling udxperf for {target}",
    )  # fmt: skip
    return out


if __name__ == "__main__":
    args = sys.argv[1:]
    directory = DEFAULT_LIBUDX
    if args[:1] == ["--libudx"] and len(args) > 1:
        directory, args = args[1], args[2:]
    if not args or args[0].startswith("-"):
        sys.exit(__doc__.strip())
    try:
        for name in args:
            print(build(name, directory))
    except BuildError as e:
        sys.exit(f"udxbuild: {e}")
