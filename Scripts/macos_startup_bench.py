#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""What a caller waits for when many guest threads enter new code at once (round 5, 1c).

A measurement, not a pass/fail test. It builds a guest of plausible compiled x86-64 code
(generated C, compiled by clang for x86-64 at -O2), runs it through fexmac_startup_bench,
and reports the time until every guest thread has run through its share of new code once,
that is until every block it reaches has been translated once and run.

    # build the guest (once; about 50 MB of x86-64 code by default) and run the whole set:
    python3 Scripts/macos_startup_bench.py --bench build/Bin/fexmac_startup_bench --out startup-out
    # one configuration by hand:
    build/Bin/fexmac_startup_bench --image startup-out/guest/guest.bin --mb 10 --threads 8 --code distinct --core fast

The guest. The generator writes F functions f_0 .. f_{F-1} in C, each a few hundred bytes
of compiled code: integer arithmetic, short loops over a per-thread 64K scratch area,
loads and stores, 8-way switches (jump tables), calls to small helpers of their own,
double arithmetic, 32-bit division, and an if/else. Function i ends with a tail call of
f_{i+1} (clang's musttail), so running "the first n functions" runs n functions in
address order, each once, without any loop back over code already translated. Every
256th function also calls a host-call point (where the bench program records which CPU
the thread is on). It is linked as a static image at a fixed address and flattened to
one file (guest.bin: its bytes from the image base, the entry point and the start of
every function in guest.json). Only RIP-relative addressing is used (no pointers in
data), so the bench program can map copies of it at other addresses: copy t is thread
t's "distinct" code. The same C is compiled for arm64 natively (guest-native), whose
results the bench program's checksums must equal: proof the translated code ran.

Host-call points. By default the bench program registers one (fexmac_host_call_add), as an
embedder that uses host calls does; --bench-args --no-host-call registers none (the guest's
call there runs a `ret`). The two differ a great deal with several threads (round 5, 1c).

Sizes are megabytes of guest code from f_0 to f_n. The bench program's first run of the
chain on each thread is the figure (translation plus running); a second run of the same
chain on the same threads, with everything translated, is the running time alone.
"""
import argparse
import json
import os
import random
import shutil
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GUEST_BASE = 0x20000000000
HOST_CALL = 0x30000000000
X86 = ["-target", "x86_64-apple-macos11", "-march=x86-64-v2"]
CFLAGS = ["-O2", "-std=c11", "-ffreestanding", "-fno-stack-protector", "-fno-stack-check", "-ffp-contract=off",
          "-Wall", "-Wextra", "-Werror", "-Wno-unused-function"]


def body(rng, i):
    """One function's statements (C), deterministic in rng."""
    helpers = []
    lines = []
    for k in range(rng.randint(4, 9)):
        t = rng.randint(0, 9)
        c1, c2 = rng.getrandbits(32) | 1, rng.getrandbits(32)
        s = rng.randint(1, 31)
        if t == 0:
            lines.append(f"a = a * 0x{c1:x}ull + 0x{c2:x}ull; a ^= a >> {s};")
        elif t == 1:
            lines.append(f"for (uint32_t j = 0; j < (uint32_t)(a & 3) + 2; ++j) a += (uint64_t)m[(a + j * {s}) & 0xffff] * 0x{c1:x}ull;")
        elif t == 2:
            lines.append(f"((uint64_t*)m)[(a >> {s}) & 0x1fff] ^= a + 0x{c2:x}ull;")
        elif t == 3:
            cases = []
            for c in range(8):
                v = rng.getrandbits(32)
                op = rng.choice(["a += 0x%xull;" % v, "a ^= 0x%xull;" % v, "a = (a << %d) | (a >> %d);" % (s, 64 - s),
                                 "a -= a >> %d;" % rng.randint(1, 63), "a *= 0x%xull;" % (v | 1),
                                 "a += ((uint64_t*)m)[(a >> 9) & 0x1fff];"])
                cases.append(f"case {c}: {op} break;")
            lines.append(f"switch ((a >> {s}) & 7) {{ {' '.join(cases)} }}")
        elif t == 4:
            h = f"h_{i}_{k}"
            helpers.append(f"static __attribute__((noinline)) uint64_t {h}(uint64_t a) {{ a ^= a >> {rng.randint(1, 63)}; "
                           f"a *= 0x{rng.getrandbits(48) | 1:x}ull; return a + 0x{rng.getrandbits(32):x}ull; }}")
            lines.append(f"if (a & (1ull << {rng.randint(0, 63)})) a = {h}(a); else a -= 0x{c2:x}ull;")
        elif t == 5:
            lines.append(f"{{ double d = (double)(a & 0xfffff) * {rng.uniform(0.5, 3.5):.6f} + {rng.uniform(0, 100):.6f}; "
                         f"a += (uint64_t)(d * d) & 0xffffffffull; }}")
        elif t == 6:
            lines.append(f"{{ uint32_t x = (uint32_t)a; x = (x << {s}) | (x >> {32 - s}); a = (a & ~0xffffffffull) | x; }}")
        elif t == 7:
            lines.append("a += (uint64_t)(int64_t)((int32_t)(a >> 32) / (int32_t)((a & 0xff) | 1));")
        elif t == 8:
            lines.append(f"{{ uint64_t* p = (uint64_t*)(m + ((a >> {s}) & 0xff00)); uint64_t t0 = p[0], t1 = p[1]; "
                         f"p[2] = t1 ^ a; p[3] = t0 + a; a += t0 >> 3; }}")
        else:
            lines.append(f"if ((int64_t)a < 0) {{ a = ~a + 0x{c1:x}ull; }} else if ((a & 0xff) > 0x{rng.randint(0, 255):x}) "
                         f"{{ a = a * 3 + 1; }} else {{ a >>= 1; a |= 0x{c2:x}ull; }}")
    return helpers, lines


def generate(out, functions, per_file, seed):
    os.makedirs(out, exist_ok=True)
    files = []
    rng = random.Random(seed)
    decl = "#include <stdint.h>\n#include <stddef.h>\n"
    for f0 in range(0, functions, per_file):
        f1 = min(functions, f0 + per_file)
        src = [decl]
        # The next file's first function is the only one called across files.
        src.append(f"uint64_t f_{f1}(uint64_t a, uint64_t n, uint8_t* m);\n" if f1 < functions else "")
        for i in range(f0, f1):
            src.append(f"uint64_t f_{i}(uint64_t a, uint64_t n, uint8_t* m);\n")
        for i in range(f0, f1):
            helpers, lines = body(rng, i)
            src.extend(h + "\n" for h in helpers)
            src.append(f"uint64_t f_{i}(uint64_t a, uint64_t n, uint8_t* m) {{\n")
            if i % 256 == 0:
                src.append(f"#ifdef __x86_64__\n  ((void (*)(void))0x{HOST_CALL:x}ull)();\n#endif\n")
            src.extend("  " + l + "\n" for l in lines)
            if i + 1 < functions:
                src.append(f"  if (--n == 0) return a;\n  __attribute__((musttail)) return f_{i + 1}(a, n, m);\n}}\n")
            else:
                src.append("  (void)n;\n  return a;\n}\n")
        name = os.path.join(out, "g%04d.c" % (f0 // per_file))
        with open(name, "w") as handle:
            handle.write("".join(src))
        files.append(name)
    with open(os.path.join(out, "entry.c"), "w") as handle:
        handle.write(decl + "uint64_t f_0(uint64_t a, uint64_t n, uint8_t* m);\n"
                     "__attribute__((noreturn)) void guest_start(uint64_t seed, uint64_t n, uint8_t* m, uint64_t* out) {\n"
                     "  *out = f_0(seed, n, m);\n  for (;;) __asm__ volatile(\"hlt\");\n}\n")
    with open(os.path.join(out, "native_main.c"), "w") as handle:
        handle.write("#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n"
                     "uint64_t f_0(uint64_t a, uint64_t n, uint8_t* m);\n"
                     "int main(int argc, char** argv) {\n"
                     "  /* guest-native <n> <seed>...: the checksum of the first n functions for each seed,\n"
                     "     with the scratch area the bench program gives each thread (zeroed). */\n"
                     "  if (argc < 3) return 2;\n  uint64_t n = strtoull(argv[1], 0, 0);\n"
                     "  for (int i = 2; i < argc; ++i) {\n    static uint8_t m[65536 + 256] __attribute__((aligned(64)));\n"
                     "    memset(m, 0, sizeof m);\n    uint64_t s = strtoull(argv[i], 0, 0);\n"
                     "    printf(\"%llu %llx\\n\", (unsigned long long)s, (unsigned long long)f_0(s, n, m));\n  }\n  return 0;\n}\n")
    return files


def compile_all(files, out, jobs):
    """x86-64 objects and arm64 objects of every file, `jobs` at a time."""
    procs = []
    objs86, objsarm = [], []
    queue = []
    for f in files:
        o86 = f[:-2] + ".x86.o"
        oarm = f[:-2] + ".arm.o"
        objs86.append(o86)
        queue.append(["clang", *X86, *CFLAGS, "-c", f, "-o", o86])
        if not f.endswith("entry.c"):  # the entry point is x86-64 only (hlt)
            objsarm.append(oarm)
            queue.append(["clang", "-target", "arm64-apple-macos11", *CFLAGS, "-c", f, "-o", oarm])
    while queue or procs:
        while queue and len(procs) < jobs:
            cmd = queue.pop(0)
            procs.append((cmd, subprocess.Popen(cmd)))
        cmd, p = procs.pop(0)
        if p.wait() != 0:
            sys.exit("failed: " + " ".join(cmd))
    return objs86, objsarm


def macho_flatten(path, base):
    """The bytes of a static x86-64 Mach-O from `base` to its end, and its entry point."""
    data = open(path, "rb").read()
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IiiIIIII", data, 0)
    if magic != 0xFEEDFACF:
        sys.exit(path + ": not a 64-bit Mach-O")
    off = 32
    segs = []
    entry = None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            name = data[off + 8:off + 24].rstrip(b"\0").decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", data, off + 24)
            if vmsize and name != "__PAGEZERO" and name != "__LINKEDIT":
                segs.append((name, vmaddr, vmsize, fileoff, filesize))
        elif cmd == 0x5:  # LC_UNIXTHREAD: x86_THREAD_STATE64, rip is the 17th register
            flavor, count = struct.unpack_from("<II", data, off + 8)
            entry = struct.unpack_from("<Q", data, off + 16 + 16 * 8)[0]
        off += size
    if entry is None or not segs or min(s[1] for s in segs) != base:
        sys.exit(path + ": no entry point or the image does not start at the base")
    end = max(s[1] + s[2] for s in segs)
    image = bytearray(end - base)
    for name, vmaddr, vmsize, fileoff, filesize in segs:
        image[vmaddr - base:vmaddr - base + filesize] = data[fileoff:fileoff + filesize]
    return bytes(image), entry, segs


def build_guest(out, functions, per_file, seed, jobs):
    gdir = os.path.join(out, "guest")
    meta_path = os.path.join(gdir, "guest.json")
    if os.path.exists(meta_path):
        meta = json.load(open(meta_path))
        if meta.get("functions") == functions and meta.get("seed") == seed and meta.get("per_file") == per_file:
            print("guest already built: %s" % meta_path)
            return meta
    shutil.rmtree(gdir, ignore_errors=True)
    t0 = time.time()
    files = generate(gdir, functions, per_file, seed)
    objs86, objsarm = compile_all(files + [os.path.join(gdir, "entry.c")], gdir, jobs)
    macho = os.path.join(gdir, "guest.macho")
    subprocess.run(["clang", *X86, "-nostdlib", "-static", "-e", "_guest_start", "-Wl,-image_base,0x%x" % GUEST_BASE,
                    "-Wl,-no_pie", *objs86, "-o", macho], check=True)
    native_main = os.path.join(gdir, "native_main.c")
    subprocess.run(["clang", "-target", "arm64-apple-macos11", "-O2", "-std=c11", *objsarm, native_main, "-o", os.path.join(gdir, "guest-native")], check=True)
    image, entry, segs = macho_flatten(macho, GUEST_BASE)
    with open(os.path.join(gdir, "guest.bin"), "wb") as handle:
        handle.write(image)
    syms = {}
    for line in subprocess.run(["nm", "-U", macho], capture_output=True, text=True, check=True).stdout.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2].startswith("_f_"):
            syms[int(parts[2][3:])] = int(parts[0], 16) - GUEST_BASE
    starts = [syms[i] for i in range(functions)]
    if starts != sorted(starts):
        sys.exit("the functions are not laid out in order")
    text = [s for s in segs if s[0] == "__TEXT"][0]
    meta = {"functions": functions, "seed": seed, "per_file": per_file, "base": GUEST_BASE, "host_call": HOST_CALL,
            "entry_offset": entry - GUEST_BASE, "image_bytes": len(image), "text_bytes": text[2],
            "function_offsets": starts, "build_seconds": round(time.time() - t0, 1),
            "clang": subprocess.run(["clang", "--version"], capture_output=True, text=True).stdout.splitlines()[0]}
    # For the bench program: the entry point's offset, then the offset of every function.
    with open(os.path.join(gdir, "offsets.txt"), "w") as handle:
        handle.write("%d\n" % meta["entry_offset"] + "".join("%d\n" % s for s in starts))
    json.dump(meta, open(meta_path, "w"))
    for f in os.listdir(gdir):  # sources and objects are large and no longer needed
        if f.endswith(".o") or (f.startswith("g") and f.endswith(".c")):
            os.remove(os.path.join(gdir, f))
    print("guest: %d functions, %.1f MB of image, entry +0x%x, built in %.0f s"
          % (functions, len(image) / 1e6, meta["entry_offset"], meta["build_seconds"]))
    return meta


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bench", help="fexmac_startup_bench")
    ap.add_argument("--out", required=True)
    ap.add_argument("--functions", type=int, default=120000)
    ap.add_argument("--per-file", type=int, default=1000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--build-only", action="store_true")
    ap.add_argument("--sizes", default="1,10,50")
    ap.add_argument("--cores", default="fast,efficiency")
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--shapes", default="t1,t1x8,t8,t8same,p8",
                    help="t1: one thread; t1x8: one thread, 8 copies in turn (the same total work as t8); t8: 8 threads, "
                         "distinct code; t8same: 8 threads, the same code; p8: 8 processes, one thread each")
    ap.add_argument("--bench-args", default="", help="more arguments for every run, e.g. --no-host-call")
    ap.add_argument("--caches", default="none,cold,warm", help="none: cache off; cold: an empty cache; warm: the cold run's cache")
    a = ap.parse_args()
    meta = build_guest(a.out, a.functions, a.per_file, a.seed, a.jobs)
    if a.build_only:
        return 0
    if not a.bench:
        sys.exit("--bench is needed to run")
    image = os.path.join(a.out, "guest", "guest.bin")
    log = open(os.path.join(a.out, "runs.txt"), "a")
    shapes = {"t1": ["--threads", "1"], "t1x8": ["--threads", "1", "--copies", "8"],
              "t8": ["--threads", "8", "--code", "distinct"], "t8same": ["--threads", "8", "--code", "same"],
              "p8": ["--processes", "8"]}
    caches = a.caches.split(",")
    for core in a.cores.split(","):
        for mb in a.sizes.split(","):
            # The machine's load for this group, measured the way the benchmark's gate does.
            m = subprocess.run([sys.executable, os.path.join(ROOT, "Scripts", "macos_bench.py"), "--measure-load", "10"],
                               capture_output=True, text=True)
            line = "== core %s, %s MiB: other processes' load before the group: %s" % (core, mb, m.stdout.strip().replace("\n", " / "))
            print(line, flush=True)
            log.write(line + "\n")
            for rep in range(a.reps):
                for cache in caches:
                    for name in a.shapes.split(","):
                        shape = shapes[name]
                        cmd = [a.bench, "--image", image, "--mb", mb, "--core", core, *shape, *a.bench_args.split()]
                        cdir = os.path.join(a.out, "cache-%s-%s-%s%s" % (core, mb, name, a.bench_args.replace(" ", "").replace("-", "")))
                        if cache == "cold":
                            shutil.rmtree(cdir, ignore_errors=True)
                        if cache != "none":
                            cmd += ["--cache", cdir]
                        load = os.getloadavg()[0]
                        r = subprocess.run(cmd, capture_output=True, text=True, timeout=3600)
                        line = "load %.1f | %s %s rep %d | %s | exit %d | %s" % (load, name, cache, rep, " ".join(cmd[1:]), r.returncode,
                                                                            (r.stdout.strip().splitlines() or [""])[-1])
                        print(line, flush=True)
                        log.write(line + "\n" + r.stdout + r.stderr + "\n")
                        log.flush()
                        if r.returncode != 0:
                            print(r.stdout[-2000:], r.stderr[-2000:])
            for name in shapes:
                shutil.rmtree(os.path.join(a.out, "cache-%s-%s-%s%s" % (core, mb, name, a.bench_args.replace(" ", "").replace("-", ""))),
                              ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
