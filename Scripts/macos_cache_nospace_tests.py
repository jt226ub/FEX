#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The code cache when its volume runs out of space, on macOS: each write path.

    python3 Scripts/macos_cache_nospace_tests.py --cache-test build/Bin/FEXCoreCacheTest --work DIR

Makes a small HFS+ disk image with hdiutil (no administrator rights needed), attaches it
under DIR, puts the cache on it and fills the volume with a file before the run whose
write is to fail:
  - new file: no space for the database's first records (the files are created empty);
  - append: an existing database, new entries that do not fit;
  - rotation: DISKCACHEMAXFILESIZE reached, no space for the next generation's files;
  - pre-translation-sized: one batch of several megabytes (the size a pre-translation job
    or a large first run writes) into a volume with less space than that.
Each run with the volume full must give the right answer and exit normally, the cache
must not report a damaged database, and what could not be saved must be counted as
dropped. Then the filler file is removed and the same programs run again: they must give
the right answers, reject nothing, and after one more run compile nothing (so nothing
half-written was left in a form that is either used wrongly or blocks saving).

The image is detached and deleted at the end (also after a failure).
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

CACHE_LINE = re.compile(r"^Code cache: compiled (\d+) loaded (\d+) rejected (\d+) queued (\d+)$", re.M)
STATE_LINE = re.compile(r"^Code cache state: (\d+) dropped (\d+) replaced (\d+) reset (\d+)$", re.M)
OFF, ACTIVE, READ_ONLY, UNTRUSTED, UNAVAILABLE = range(5)
BASE_ENV = {"FEX_SILENTLOG": "0", "FEX_TSOENABLED": "0", "FEX_MAXINST": "500", "FEX_MULTIBLOCK": "0", "FEX_SMCCHECKS": "none"}
TIMEOUT = 120

failures = []
passes = 0


def check(name, condition, detail=""):
    global passes
    if condition:
        passes += 1
        print("  ok   %s" % name)
    else:
        failures.append(name)
        print("  FAIL %s %s" % (name, detail))


def run(cache_test, cache_dir, args, extra_env=None):
    env = dict(os.environ)
    env.update(BASE_ENV)
    env.update({"FEX_DISKCACHE": "1", "FEX_DISKCACHEPATH": cache_dir})
    if extra_env:
        env.update(extra_env)
    try:
        result = subprocess.run([cache_test] + args, capture_output=True, text=True, errors="replace", env=env, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return {"rc": "timeout", "out": ""}
    info = {"rc": result.returncode, "out": result.stdout + result.stderr, "pass": "PASS: 0 wrong" in result.stdout}
    match = CACHE_LINE.search(result.stdout)
    if match:
        info.update(zip(("compiled", "loaded", "rejected", "queued"), map(int, match.groups())))
    match = STATE_LINE.search(result.stdout)
    if match:
        info.update(zip(("state", "dropped", "replaced", "reset"), map(int, match.groups())))
    return info


def summary(info):
    return "rc=%s pass=%s compiled=%s loaded=%s rejected=%s queued=%s state=%s dropped=%s reset=%s" % (
        info["rc"], info.get("pass"), info.get("compiled"), info.get("loaded"), info.get("rejected"), info.get("queued"),
        info.get("state"), info.get("dropped"), info.get("reset"))


def free_bytes(path):
    s = os.statvfs(path)
    return s.f_bavail * s.f_frsize


def fill(volume, leave=0):
    """Fills the volume with filler files, leaving about `leave` bytes free."""
    index = 0
    while True:
        avail = free_bytes(volume) - leave
        if avail <= 0:
            break
        path = os.path.join(volume, "filler-%d" % index)
        index += 1
        try:
            with open(path, "wb", buffering=0) as f:
                chunk = b"\0" * 4096
                written = 0
                while written < avail:
                    f.write(chunk)
                    written += len(chunk)
        except OSError:
            break
        if index > 64:
            break
    # The last bytes, in small writes, until the volume refuses.
    if leave == 0:
        try:
            with open(os.path.join(volume, "filler-last"), "wb", buffering=0) as f:
                while True:
                    f.write(b"\0" * 512)
        except OSError:
            pass


def unfill(volume):
    for name in os.listdir(volume):
        if name.startswith("filler-"):
            os.unlink(os.path.join(volume, name))


def fresh_cache(volume, name):
    path = os.path.join(volume, name)
    if os.path.exists(path):
        shutil.rmtree(path)
    os.mkdir(path, 0o700)
    return path


ONLY = None


def case(cache_test, volume, name, setup_args, full_args, env, leave=0, capacity_limited=False):
    if ONLY and ONLY != name.replace(" ", "-"):
        return
    """setup_args (if any) run with space; then the volume is filled (leaving `leave`
    bytes) and full_args run; then space is given back and full_args and setup_args run
    twice more."""
    print("== %s" % name)
    cache = fresh_cache(volume, name.replace(" ", "-"))
    if setup_args:
        info = run(cache_test, cache, setup_args, env)
        check("%s: setup run with space" % name, info["rc"] == 0 and info.get("pass") and info.get("state") == ACTIVE, summary(info))
    fill(volume, leave)
    print("  free bytes on the volume: %d" % free_bytes(volume))
    full = run(cache_test, cache, full_args, env)
    print("  volume full: %s" % summary(full))
    print("  files: %s" % sorted(f for _, _, files in os.walk(cache) for f in files))
    check("%s: right answer and normal exit with the volume full" % name, full["rc"] == 0 and full.get("pass"), summary(full))
    check("%s: no damaged database reported" % name, full.get("reset", 0) == 0, summary(full))
    check("%s: what was not saved is counted (dropped %s of %s queued), or the cache is not used (state %s)" %
          (name, full.get("dropped"), full.get("queued"), full.get("state")),
          full.get("dropped", 0) > 0 or full.get("state") in (UNAVAILABLE,), summary(full))
    unfill(volume)
    again = run(cache_test, cache, full_args, env)
    print("  space back: %s" % summary(again))
    check("%s: with space back, right answer, nothing rejected, no reset" % name,
          again["rc"] == 0 and again.get("pass") and again.get("rejected") == 0 and again.get("reset", 0) == 0 and again.get("state") == ACTIVE,
          summary(again))
    warm = run(cache_test, cache, full_args, env)
    print("  warm: %s" % summary(warm))
    expected = 0
    if capacity_limited:
        # The file size limit keeps two generations, which hold less than the program:
        # compare with the same runs on a cache that never ran out of space.
        control = fresh_cache(volume, name.replace(" ", "-") + "-control")
        run(cache_test, control, full_args, env)
        run(cache_test, control, full_args, env)
        expected = run(cache_test, control, full_args, env).get("compiled")
        print("  control (never full), third run: compiled %s" % expected)
    check("%s: the next run compiles %s (as a cache that never ran out of space) and rejects nothing" % (name, expected),
          warm["rc"] == 0 and warm.get("pass") and expected is not None and warm.get("compiled") <= expected and warm.get("rejected") == 0,
          summary(warm))
    if setup_args:
        old = run(cache_test, cache, setup_args, env)
        check("%s: what was saved before the volume filled still loads" % name,
              old["rc"] == 0 and old.get("pass") and old.get("compiled") == 0 and old.get("rejected") == 0, summary(old))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cache-test", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--size", default="16m", help="size of the disk image")
    parser.add_argument("--only", help="run only this case (new-file, append, rotation, pre-translation-sized)")
    args = parser.parse_args()
    global ONLY
    ONLY = args.only
    cache_test = os.path.abspath(args.cache_test)
    work = os.path.abspath(args.work)
    os.makedirs(work, exist_ok=True)
    image = os.path.join(work, "nospace.dmg")
    # The mount point is a new private directory under the temporary directory: hdiutil
    # refuses to mount on a directory of another (external) volume ("Permission denied").
    # When TMPDIR is on such a volume, the system's temporary directory (on the boot
    # volume) is used for the mount point instead; the image itself stays under --work.
    mount_parent = tempfile.gettempdir()
    if os.stat(mount_parent).st_dev != os.stat("/private/tmp").st_dev:
        mount_parent = "/private/tmp"
    volume = tempfile.mkdtemp(prefix="fexmac-nospace-", dir=mount_parent)
    for cmd in (["hdiutil", "create", "-size", args.size, "-fs", "HFS+", "-volname", "fexnospace", "-ov", image],
                ["hdiutil", "attach", "-nobrowse", "-mountpoint", volume, image]):
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        if r.returncode != 0:
            print("cannot %s the disk image (%s): %s" % (cmd[1], " ".join(cmd), (r.stderr or r.stdout).strip()))
            if os.path.exists(image):
                os.unlink(image)
            if os.path.isdir(volume) and not os.listdir(volume):
                os.rmdir(volume)
            print("0 passed, 1 failed")
            print("FAIL: setup")
            return 1
    try:
        print("volume %s, %d bytes free" % (volume, free_bytes(volume)))
        # New file: nothing on the volume yet for this cache.
        case(cache_test, volume, "new file", None, ["--threads", "1", "--blocks", "50", "--distinct"], {})
        # Append: a database made with space, then other blocks into a full volume.
        case(cache_test, volume, "append", ["--threads", "1", "--blocks", "50", "--distinct"],
             ["--threads", "1", "--blocks", "200", "--distinct", "--base", "0x8000000000"], {})
        # Rotation: a small file size limit, many blocks: the current generation fills and
        # the next one's files cannot be written. Leave room for the first generation only.
        case(cache_test, volume, "rotation", None, ["--threads", "1", "--blocks", "1500", "--distinct"],
             {"FEX_DISKCACHEMAXFILESIZE": "16384"}, leave=40 * 1024, capacity_limited=True)
        # Pre-translation-sized: one batch of several MB, into about 1MB of space.
        case(cache_test, volume, "pre-translation-sized", None, ["--threads", "1", "--blocks", "20000", "--unique"], {}, leave=1 << 20)
    finally:
        unfill(volume)
        subprocess.run(["hdiutil", "detach", volume], capture_output=True, timeout=120)
        if os.path.exists(image):
            os.unlink(image)
        if os.path.isdir(volume) and not os.listdir(volume):
            os.rmdir(volume)
    print("%d passed, %d failed" % (passes, len(failures)))
    for name in failures:
        print("FAIL: %s" % name)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
