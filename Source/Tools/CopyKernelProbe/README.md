# CopyKernelProbe

Round 3, task A1: why an ordered 16-byte copy is so expensive, by working-set size and
core type. Native arm64, standalone, macOS only, not linked against FEX.

```
clang -O2 -mcpu=apple-m1 -o CopyKernelProbe Source/Tools/CopyKernelProbe/Main.c
./CopyKernelProbe --list                                   # the variants
./CopyKernelProbe --type super --reps 7 --ms 10            # every variant, 4K ... 512M
./CopyKernelProbe --type perf  --only jit-on,jit-on-pfst256 --sizes 1M,8M
./CopyKernelProbe --type eff   --pf 256,1024,4096 --pf-only --only today,merged
./CopyKernelProbe --type super --sizes 1M --only jit-on --spinners 6 --spin-type eff
```

Each variant copies SIZE bytes, 16 bytes at a time, from one buffer to another (a separate
mapping, offset by 4K + 128), repeated until a sample takes about `--ms` milliseconds. The
figure is cycles per 16 bytes: wall time x the clock measured by a calibration loop of
dependent adds just before each sample, median of `--reps` samples.

Variants (`--list`): the handoff's set (plain; today's load + `dmb ishld` and `dmb ish` +
store; one merged `dmb ish`; a barrier every 64 bytes and every 4K, unsound, for the shape;
two 8-byte acquire loads and release stores, which tear) and, added because the first
measurements pointed there, load-only and store-only streams with each barrier kind,
`dmb ishst` stores, address-dependency-ordered loads, `ldp`/`stp` of X registers, CASPL
16-byte release stores, and the `copy_loop` inner loop exactly as the port's JIT emits it
(`JitCopyLoop.h`, from a dump of the translated block) with barriers removed or replaced
one kind at a time and with a prefetch-for-store or for-load placed where a translator
would place it. `--pf D` runs the generic variants with `prfm pldl1keep`/`pstl1keep` D
bytes ahead in both streams.

Core type: macOS has no affinity interface. `--type super` runs at user-interactive QoS,
`--type perf` starts two user-interactive blocker threads (they take the two Super cores)
and runs at utility QoS, `--type eff` runs at background QoS with the creating thread
polling (a thread blocked in `pthread_join` lends its priority). Only samples that started
and ended on a CPU of the requested type count (M6 map: Efficiency 0-5, Super 6-7,
Performance 8-11; `--cpus E,S,P` gives other first CPU numbers); the report says how many
were dropped. See `round1-work/r3-reports/M6-core-map.md`.

`--spinners N --spin-type super|perf|eff [--spin-mem]` starts N busy threads (ALU loops, or
streaming copies of a private 16 MB buffer) of that type first.

Timings depend on the machine's load; the tool prints the load average at start and end.
