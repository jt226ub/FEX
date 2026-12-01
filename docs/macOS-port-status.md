# macOS port status

This file tracks what the macOS (Apple silicon) port does and does not do yet. Update it
in the same change that closes or opens a gap.

Related documents:

- `docs/macOS-v1.0-plan.md`: what "1.0" means for this port and the work left to get there.
- `docs/macOS-embedding-interface.md`: what a program hosting the core must provide.
- `docs/macOS-code-cache-design.md`: design for loading cached translations on macOS.
- `Scripts/macos_sync_upstream.sh` and `docs/macOS-upstream-sync.md`: bring new upstream FEX
  commits into the port. Upstream merged so far: FEX-Emu/FEX `main` at `a92baf073`
  (27 November 2026).
- `Scripts/macos_asm_tests.py`: runs the instruction tests.
- `docs/macOS-benchmarks.md` and `Scripts/macos_bench.py`: the guest benchmark, its method,
  results and analysis.

## Where it stands

**Supported systems:** built for macOS 26.0 and later; run by the project only on macOS 27
(no machine with macOS 26). Every binary's minimum is 26.0 (`CMAKE_OSX_DEPLOYMENT_TARGET`,
checked by `Scripts/macos_check_linkage.sh`); builds with the command line tools' SDK 27.2,
Xcode 26.5 and Xcode 27.2 compile with no unguarded use of an interface newer than 26.0
(none is used), and no binary has a weak import (round 5).

Branches: the port is on this fork's `main` and on `macos/v1`, the integration branch for
further work (`main` is no longer a mirror of upstream; see `CLAUDE.md`). The 1.0 exit
criteria, criterion by criterion with evidence and limits: "Result" in
`docs/macOS-v1.0-plan.md`. Known limits: "Known limits" below; what is still open: "Open
items" below.

Last full check, all on `macos/v1` at `3b12faa03` (the commits after it change documents
only): the physical-Mac job at full level, every step that ran passed (umbrella
repository run 46083556911; the Xcode 26.5 leg runs a reduced set, see "Test jobs";
corrected in round 2: this said "both toolchains, every step PASS"). Soak level: run once in the job, supervised, on 28 November 2026 (run 46154068943, FEX `macos/v1` `7d859d8b3`): every step that ran passed, including the three soaks (on, off, scalar; default-toolchain leg, hardened copy only; the Xcode leg does not soak). The
hosted-Mac job (run 46083525991) and the Linux arm64 job (run 46083526078) green.
Per-test results are in "Tests" below. Defects found after 1.0, not fixed on `macos/v1`:
"Known defects found after 1.0 (round 2)" below.

**Round 5 integration check** (`macos/wp-r5-integration` at `00593d0b7`: the memory,
host-call registry/undo/assertion and back-patch branches merged, with the integration's
fix and tests; M6, 30 November 2026, clean build, each program as built and as a hardened
copy signed in place, 91 of 91 checks rc 0, `r5-logs/integration/suite-00593d0b7`):
instruction tests 2,266 pass, 19 expected failures, 6 skips, 0 unexpected in each mode;
fault differential 3,156 cases x 4 modes x 4 ways, 8 known differences, 0 failures (and
the `rv` cases with string ordering, the `stub` cases with best full); `fexmac_c_test` 103,
`fexmac_hook_test` 42, `fexmac_library_test` 32, `fexmac_library_hook_test` 4,
`fexmac_hostcall_test` 50, `fexmac_hostcall_hook_test` 62, `fexmac_review_test` 21,
`fexmac_registry_test` 4, `fexmac_registry_hook_test` 7, the registry tables test, the
eleven memory programs (46, 24, 23, 26, 17, 28, 2, 23, 7, 2, 1), `fexmac_backpatch_test`
14, `fexmac_review1b_test` pair, dblstore-mis, overlap, the gap test both sides; ordering
on, off, scalar and best full, the ordering switch, smoke, thread, mutex-wake, the example
twice; code cache script 126, out-of-space script 22; emitter, benchmark quick run,
linkage (minimum 26.0), non-Apple check and `--check-docs` pass. The same suite in an
assertions-enabled build passes with no assertion message. Both Xcode legs (26.5 and 27.2)
pass every step they run, by hand. Interface 2.4; cache port revision 18.

**Round 4 integration check** (`macos/wp-r4-integration` at `0de974d85`, the library,
host-call and ordering branches with the review fixes; M6, 29 November 2026, clean build,
each as built and as a hardened copy): instruction tests in each of the four modes 2,266
pass, 19 expected failures, 6 skips, 0 unexpected; fault differential 2,032 cases x 4 modes x
4 ways, 9 known differences, 0 failures (also with the best full set); `FEXCoreOrderingTest`
on, off, scalar, best full and `TSODEFERRED` pass, a hardened `--soak` at user-interactive QoS
passes, and the round 4 compare-exchange, masked-move, gather and `rep cmps` shapes pass a
100-million-try soak at background QoS with ordering on and off; `fexmac_c_test` 103,
`fexmac_hook_test` 40, `fexmac_library_test` 32, `fexmac_library_hook_test` 4,
`fexmac_hostcall_test` 41, `fexmac_hostcall_hook_test` 45, `fexmac_review_test` 21 subtests;
code cache script 119, out-of-space script 22; smoke, thread and mutex-wake tests, linkage,
non-Apple check and `--check-docs` pass. Interface 2.3. Logs: the umbrella's round 4 logs
(`integration/suite2`).

- **Builds and links on Apple silicon.** The core libraries and the test tools build with
  no errors with the macOS 27 SDK (command line tools, Apple clang 2100.4.1.1) and with
  Xcode 26.5 (macOS 26.5 SDK). The dylib and the test tools depend only on `libSystem`
  and `libc++`; the bundled `fmt` and `range-v3` are always used on macOS, even when
  Homebrew has its own.
- **Passes on a physical Mac.** On a Mac mini (Apple M4, macOS 27.0.1, 16K pages), as
  built and signed for the hardened runtime with only the JIT entitlement: the smoke and
  multi-thread tests pass, and 2,265 of 2,296 instruction tests (upstream's 2,292 and four of the port's) pass in each
  of upstream's three translator modes and in a fourth with x86 memory-ordering emulation
  switched on, with no unexpected failures. The rest are listed under "Tests".
- **Write protection is enforced on real hardware and respected.** `JITWriteProbe` shows
  it; the branch without the runtime fixes dies at its first write to code memory.
  GitHub's hosted Mac is a virtual machine that does not enforce it.
- **Runs eight guest threads at once** with correct, separate results.
- **Keeps x86 memory ordering between threads** with the emulation on: multi-thread litmus
  tests see no forbidden outcome in 100 million tries each, and see them by the million
  with it off; vector and string-instruction ordering are each shown to depend on their
  own setting (physical Mac). Not x87 stores: in 1.0 they bypass the emulation (found in
  round 2, 28 November 2026; "Known defects found after 1.0 (round 2)"). Nor, until round
  4, accesses with RSP as base, `push`/`pop`/`call`/`ret`/`enter`/`leave` or `movntdqa`
  (upstream FEX's rule; found in round 3, ordered since round 4: "Stack-relative accesses
  and `movntdqa` (round 4)" in the ordering section).
- **Runs a real guest program to the right answer** (criterion 7): a freestanding x86-64
  benchmark run through `fexmac` by `FEXCoreBench`. Its literal mode (16 kernels, no
  system call but exit) reports every checksum right; its timed mode (18 kernels, with a
  private write/clock/thread ABI) gives bit-identical checksums to the same C source
  under Rosetta 2 and natively on arm64. Speed is measured (criterion 8): the generated
  summary in "Guest program and benchmark" below gives the figures and says whether they
  are provisional or final.
- **Fault handling for an embedder** (criterion 4, met apart from at-fault-only limits: see
  "Fault handling for an embedder" below): misaligned atomics,
  scratch-buffer restart, self-modifying code detected by write-protecting translated
  pages, stopping a thread from another thread at a safe point, and guest page faults
  delivered as stops with the guest state reconstructed, each tested through the C
  interface as built and hardened. See "Fault handling for an embedder" below.
- **Linux was unaffected when last checked** (the fork's GitHub Actions are off since round 5
  and the fork is to be retired, so the hosted jobs no longer run on push; Linux is advisory,
  `Scripts/macos_check_nonapple.sh` is the check that still runs, by hand and in the
  physical-Mac job).
  A hosted arm64 Ubuntu job builds the core-only configuration and the whole ordinary
  Linux build, and runs upstream's 64-bit instruction tests and unit tests there, on the
  port and on the upstream commit it is based on: identical results, 0 tests differ (run
  46083526078; see "Test jobs" below). It found two Linux breaks, both fixed (the
  scratch-buffer guard page, and a macOS-only function called from a shared handler).

Only the translator core is built on macOS. FEX's Linux process loader, syscall emulation,
FEXServer and thunks are not part of this port.

## Done, using the method macOS provides

| Area | macOS method |
| --- | --- |
| CPU feature detection | `sysctlbyname("hw.optional.arm.FEAT_*")` |
| Thread waiting | `os_sync_wait_on_address` |
| Thread ids and signal masks | `pthread_threadid_np`, `pthread_sigmask` |
| Random numbers | `arc4random_buf` |
| Directory listing | `fdopendir`, `readdir` |
| Executable mappings | `MAP_JIT` flag on allocation |
| Linker options | `-dead_strip`, `-x`, `-dead_strip_dylibs` |
| CPU tuning | `-mcpu=apple-m1` baseline |

## Runtime fixes

Fixed in code (first on `macos/runtime-fixes`, now on `main` and `macos/v1`), and shown on
the physical M4 to be needed (round 1: the branch without them dies at its first write to
code memory; package A: with its change to item 1 reverted, the 24 ordering-mode hangs
return, per the umbrella's progress log):

1. **Writing translated code.** `FEXCore::Allocator::ScopedJITWrite` wraps
   `pthread_jit_write_protect_np`. It surrounds the dispatcher emit, the copy of compiled
   blocks into the code buffer, block linking and unlinking, cached-code loading and the
   fault-time patching of memory accesses. For the patching it covers the whole locked
   region, because the lock word itself sits in the block's tail inside the code buffer:
   with only the patch covered, the lock's first write faulted inside the fault handler
   and the thread hung (24 instruction tests, memory-ordering mode only, physical Mac
   only).
2. **Reserved register.** `x18` is removed from the register allocation and from the
   dynamic save lists on macOS.
3. **Fault page.** The per-thread interrupt fault page and the thread state are aligned to
   the 16K host page.
4. **Code-buffer guard page.** Linux protects the last page of each code buffer with
   `mprotect`; macOS refuses that inside a `MAP_JIT` mapping (and `mach_vm_protect`
   too), and refuses `MAP_JIT` with `MAP_FIXED`, so the guard was first skipped and a
   write past a buffer's end landed in whatever was mapped next. It now replaces the
   buffer's last 16K host page with a `MAP_FIXED` mapping of ordinary `PROT_NONE`
   memory: the rest stays `MAP_JIT`, and a write past the end faults whatever the
   thread's write setting (`JITWriteProbe`'s "Guard:" cases, as built and hardened on
   the M4: the replacement is allowed, the front still runs code and is still
   write-protected, a store past it faults with DFSC 0x07 while the thread is
   writable, one `munmap` frees both). Every write into a code buffer (compiled blocks,
   blocks copied from the code cache, block tails) is bounds-checked before it is made,
   so in normal operation the guard never fires; it is a safety net. If the core's own
   code hits it, the library's handler (when installed; a host that owns the signals
   and calls `fexmac_handle_fault` gets no such line) writes `fexmac: SIGBUS: write
   past the end of a code buffer, at address ... (its guard page) from host pc ...`
   and passes the fault on, and the process dies (`fexmac_hook_test
   code-buffer-overrun-dies`, `-chained`). A guest access from translated code or the
   dispatcher that happens to hit the page is the guest's fault, a page-fault stop at that address
   (`guest-store-code-buffer-guard`). A buffer that cannot be made (its `MAP_JIT`
   `mmap` fails, now checked against `MAP_FAILED`, or the guard cannot be placed) is
   reported with what failed and its errno: for the context's first buffer, made with
   its first thread, `fexmac_thread_create` returns `FEXMAC_ERROR_OUT_OF_MEMORY`
   (`code-buffer-first-fails`); for a later one, made while translating, the process
   ends with that message (`code-buffer-later-fails-dies`). One block may have at most
   64MB of host code (half the largest, 128MB, buffer): the translator gives up beyond
   that, the code cache rejects an entry claiming more (before, an entry above
   128MB-16K made the loader replace code buffers for ever while holding the
   invalidation lock; `macos_code_cache_tests.py`'s 64MB+16 and 128MB crafted
   entries), and the core's buffer allocation refuses such a size instead of looping.
   The debug-only cache validation (`CodeCache::Validate`) skips a section larger than
   the largest buffer instead of looping. Tested filling exactly to a buffer's last
   byte and with 5,014 random-size blocks across six buffers (`code-buffer-fill-exact`,
   `code-buffer-fill-random`). Cost: one
   extra `mmap` per code buffer (0.4 us; buffers are made a handful of times per
   process), no extra address space, 12K less usable space per buffer than the 4K
   page Linux reserves.
5. **Host feature detection.** The Linux kernel version check is kept out of the Mac build.
6. **Clearing memory.** `MADV_DONTNEED` does not zero memory on macOS, but the block
   lookup cache is cleared by relying on that. `VirtualDontNeed` now maps fresh pages
   over the range on macOS.
7. **Reserving addresses.** The Linux-only "do not replace" mapping flag is replaced by a
   hint-and-check, and the address-space size comes from `sysctl`.

Added for embedders (the core expects these from whatever hosts it):

- **`fexmac`, a C embedding interface** (`Source/Embedding/`, header `fexmac.h`), built
  as a static library, as a standalone prelinked archive that needs only `libSystem` and
  `libc++` (`build/Lib/libfexmac_bundle.a`) and as a dylib. It owns context creation and
  option checking, per-thread setup (call and return stack, descriptor tables, allocator
  per-thread initialisation), guest state, running guest code, system calls, the host
  fault handlers and stale-translation invalidation. All three test tools use it; the
  smoke and thread tests use nothing else. `docs/macOS-embedding-interface.md` describes
  it, the signal-handler contract and what the instruction-test runner still takes from
  the core for harness work.
- The fault handlers tell faults apart by the data abort's fault status code
  (ESR_EL1.DFSC, which macOS passes in the signal context), because macOS reports a
  protection fault and an alignment fault alike as SIGBUS with si_code 1. They hand
  alignment faults in translated code to the core (53 instruction tests depend on it),
  restart translation when the translator's scratch buffer fills, and reset the
  call/return stack pointer when deep recursion or unmatched calls and returns run into
  its guard pages. A guest access to a protected page is passed on, never claimed (it
  used to be sent to the misaligned-access rewrite and loop). They can be installed by
  the library (chaining to handlers installed before, honouring their mask and flags) or
  called from the host's own handlers. They are installed with `SA_NODEFER`, so a fault
  inside the library's handler crashes the process instead of hanging it (a reproducer
  hangs without it on the M4); handlers the library chains to are not policed, and a
  fault inside one ends in a stack overflow rather than a hang. The core disarms the
  translator's scratch-buffer guard when a block is emitted (macOS only), so only a
  translation in progress can be restarted.
- **The translator's scratch buffer** (package J). Each block is emitted into a
  per-thread scratch buffer followed by one inaccessible 16K host page; a block whose
  code does not fit runs into it, the handler resumes the thread at the restart point
  set at the start of `Arm64JITCore::EmitJITCode` (per thread, valid exactly while the
  guard is armed), and the translation starts again with twice the bytes per IR node.
  On macOS: the guard address the core records is exactly the first byte of that page
  and the handler claims exactly that page (it used to be inferred from a 4K-based
  address that could sit up to 16K below the real page, and the emitter stopped 4K
  short of it); the guard is disarmed as soon as the emitter stops writing, before the
  copy into the code buffer, so a restart can never skip that copy's write-protect
  switch; a restarted attempt drops the abandoned attempt's guest-instruction records,
  which were written into the block's RIP table before; and growth is bounded: a
  translation that would need more than 64MB (half the largest code buffer, so
  whatever fits can be stored) gives up with `Block at ... still overflows its
  translation buffer` and the run stops as `FEXMAC_STOP_UNSUPPORTED_INSTRUCTION` at
  the block, instead of doubling until the size wraps. The emitter's writes are
  sequential; the largest step it takes without writing is the block tail (under 64
  bytes), so no emit can step over a 16K guard. The extra host page after the scratch
  buffer and the exact guard address are macOS-only (`PooledAllocatorVirtualWithGuard`
  in `ThreadPoolAllocator.h`, `EmitJITCode`): an earlier port commit had given the
  allocator its extra page on every system, so on Linux the guard the core recorded
  (4K short of the buffer's end, as the Linux and Windows fault handlers expect) was
  writable memory and an overflow would have faulted a page later, unclaimed; Linux and
  Windows are now exactly upstream's there. The scratch buffer is ordinary memory,
  written with the thread executable, so the restart leaves the thread in the state it
  had. Translation never nests on a thread (one restart point per thread is enough),
  and nothing else runs on the thread while the guard is armed: guest code and callbacks
  run only between translations (package D's stop requests and guest-fault delivery act
  on translated code and must keep out of the translator). A thread keeps its buffer and only
  claims a larger one when a translation needs it. Measured with `rep movsq` blocks:
  with the default first size, long runs overflow once; starting from 1 byte per IR
  node (a test hook) translations overflow up to 5 times, and every one runs correctly.
- Invalidation discards stale translations when guest code changes, holding the core's
  invalidation lock, for every thread of the context. The self-modifying-code tests
  looped forever until the runner did this. With many threads invalidating at once it
  hung until package E's reader-writer lock fix; `fexmac_c_test invalidate-concurrent`
  now passes.
- `Source/Tools/CommonTools/MacOSHostFaults.h` and `CoreThreadSetup.h`, the previous
  per-tool versions, are gone: `FEXCoreOrderingTest`, the last tool using them, now uses
  `fexmac.h` only.

Checked and found not to need a change:

- **Instruction cache flush.** Already uses `__builtin___clear_cache`, which calls
  `sys_icache_invalidate` on macOS. The dispatcher flushes a second time after switching
  back to executable; the probe shows that is not needed on an M4, but it is kept, as
  not proven unneeded elsewhere.
- **Fault context.** The core does not read `ucontext_t` itself; the embedder does.

Found out about macOS on Apple silicon:

- **The first 4GB cannot be used.** A 64-bit program that reserves less than 4GB at
  address zero is killed at launch (`lowmem-pagezero` in the Mac job exits with 137).
  Guest memory therefore cannot be placed below 4GB.
- **64GB to 448GB is reserved**, observed as one region on the hosted Mac and believed to
  be the GPU's.
- A further region of about 12GB appears at a different address near 32GB in each process.
  What it is has not been identified.

Found out on a physical Mac (Apple M4, macOS 27.0.1), identical as built and hardened,
with `JITWriteProbe`:

- `pthread_jit_write_protect_supported_np` is 1, and write protection is enforced. A
  thread must switch to writable before writing `MAP_JIT` memory (in its default state or
  switched to executable, the write faults with SIGBUS) and back before running it
  (running while writable faults). Atomic operations count as writes.
- **`mprotect` of a page inside a `MAP_JIT` mapping is refused**, and so is
  `mach_vm_protect`; `MAP_JIT` together with `MAP_FIXED` is refused (EINVAL), so a
  `MAP_JIT` mapping cannot be placed over a reserved range. A `MAP_FIXED` `PROT_NONE`
  mapping may replace the tail of the program's own `MAP_JIT` mapping, which is how the
  code buffer gets its guard page (runtime fix 4). A `PROT_NONE` mapping merely hinted
  at the end of a `MAP_JIT` mapping happened to land there in one run and not in
  another, so hints are not relied on. Page-protection self-modifying-code detection
  still cannot be built inside the code buffer.
- **A fault inside a SIGBUS handler hangs the thread** instead of killing the process,
  because the signal is blocked while its handler runs. A hang in a test can be a crash
  in a fault handler.
- **Returning from a signal handler does not restore the thread's write setting.** A
  handler that switches leaves the setting it last chose. The library's fault handler (and
  before it `MacOSHostFaults.h`) handles these kinds of fault. Misaligned accesses in translated code are patched with the setting
  switched, and translated code only runs executable, so the handler ends in the state
  it found. Scratch-buffer guard faults in the translator's own emitter code are
  resumed without touching the setting at all (the emitter writes ordinary memory with
  the thread executable, and the guard is disarmed before the translator switches to
  writable to copy the block into the code buffer). Neither path leaves a wrong setting.
- **Flushing the instruction cache while still writable is enough.** Rewriting the same
  code 50,000 times with a different result each time, flushing before switching back,
  always ran the new code; flushing after switching back did too; never flushing ran
  stale code, which shows the test can detect it. Single thread, one address.
- **Reading `ctr_el0`, `midr_el1` or `id_aa64isar0_el1` from user space faults**
  (SIGILL); the port uses `sysctl` for all of them. **`dc cvau` is allowed.**
- **A protection fault and an alignment fault both arrive as SIGBUS with si_code 1**
  (`BUS_ADRALN`); a sent SIGSEGV arrives with si_code 2 and a sent SIGBUS with 1. The
  syndrome in the signal context tells them apart: DFSC 0x21 is an alignment fault,
  0x04 to 0x0F a translation or permission fault, and a signal the thread sent itself
  carries the SVC exception class. `JITWriteProbe --expect-enforced` asserts the cases.
- Misaligned atomic loads fault only when they cross a 16-byte boundary: an 8-byte
  `ldar` at offset 4 of a 16-byte-aligned buffer runs, at offset 12 it raises SIGBUS.
- GitHub's hosted Mac reports `pthread_jit_write_protect_supported_np` as 0 and lets a
  thread write and run `MAP_JIT` memory in any state, so it cannot test any of this.

(Speed, the interrupt fault page and self-modifying code by write protection, listed as
unproven here before, are measured or tested now: see "Guest program and benchmark" and
"Fault handling for an embedder". What is still not shown is under "Known limits" and
"Open items".)

## Fault handling for an embedder (criterion 4)

`docs/macOS-embedding-interface.md` has the contracts; this is the state after the package
D review and its second rework, on the M4. Criterion 4 is met with documented limits (the
independent reviewer's verdict): the at-fault limits listed in the table, where running
again still gives x86's result, and the 4K-within-16K rule in its last row.

| Fault path | Tests | State |
|---|---|---|
| Misaligned atomics | `faults-*`, `split-locks-concurrent`, `split-lock-faults`, `split-lock-unmap-race`, `guest-misaligned-atomic-prot-none`, `split-emulation-fault-*-dies` | pass; with the second half on an inaccessible page each thread stops with a page fault before anything is written, totals exact after the fix |
| Scratch-buffer restart | `scratch-guard-disarmed-after-translation`, `scratch-overflow-*`; `CodeBufferOverflow` | pass |
| Self-modifying code by page protection | `smc-*`, `split-lock-on-code-page`, `SelfModifyingCode/*` with `--smc mtrack`, the harness's write-protection path | pass; **the default once memory is registered** (no memory registered: nothing detected, as before package D); writes through aliases and to non-writable guest pages sharing a host page with writable ones are not seen |
| Stopping a thread from another thread | `stop-*`, `stop-rep-movs`, `stop-rep-movs-string-tso`, `stop-rep-movs-string-tso-wide` | pass; median 4 to 6 us request to return; also inside a long `rep movs`/`stos` (32 MB, thousands of stops, registers exact at each, final memory x86's), with string ordering off, on, and on with `MEMCPYSETTSOWIDE` (25 shapes each: forward and backward, skewed sources, every element size, overlaps either side of the wide path's limit) |
| Guest fault with correct guest state | `fault-*`, `guest-*`, `Scripts/macos_fault_diff.py` (368 programs at 1.0, 709 since the round 4 integration, each also with three flag preludes, x 4 modes x 4 ways including the get/set-state round trip) | **exact, and running again gives x86's result, for loads, stores, push/pop/call/ret, `pop [m]`, `leave`, `enter`, every read-modify-write form on memory (also locked and misaligned), `xadd`/`cmpxchg`, vector and x87 accesses, 16- and 32-byte stores across a page, and every `rep` string form part-way (also with fs:/gs:), with x86's fault address**; RFLAGS at the fault is the pre-instruction value, every flag; the at-fault differences that remain are in `fault_diff_known.txt` (8 since the final review of round 4: a 32-byte store whose lower page faults, `fxsave` across a page, and six masked-move and gather cases) |
| 4K protections within a 16K host page | `memory-arguments` | refused unless `FEXMAC_PROT_ALLOW_UNENFORCED`; accepted ones are counted and NOT enforced (guard pages, read-only next to writable, SMC protection of the non-writable page): the 1.0 limit, stated in `fexmac.h` and the embedding document with the sound scheme as future work |

How (all macOS-only, `__APPLE__`): a full register-cache flush and x87 stack sync before
every instruction with a memory operand; an undo record (flags) for read-modify-write
instructions on memory and for `pop` to an rsp-based address; `pop [m]` and `leave`
reordered; 32-byte stores upper half first; `rep movs`/`stos` loops that use the guest's
rcx/rsi/rdi as their induction variables, in page-bounded 32-byte chunk runs; interrupt
checks on block entries, back-edges, conditional back-edges and inside `rep` loops; no
code check for undecodable instructions. The code cache's port revision was 3 then (10 after the round 4 integration; the reasons are listed in `DiskCacheMacOS.inl`).

Performance, the review's microbenchmarks (best of 5, `SMCCHECKS none`, M4, machine
shared with other builds, so differences under about 5% are noise). Base: `macos/v1`
before package D; "before": package D before its second rework (no undo record, the core's rep loops);
after: the tip.

| Loop | Multiblock | Base (`macos/v1` before D) | Previous tip `995572564` | Tip |
|---|---|---|---|---|
| counted `jnz` | off / on | 0.153 / 0.150 s | +3% / -1% | +3% / -1% |
| memory mixed (ld/st/adc) | off / on | 0.099 / 0.099 s | +2% / +2% | +2% / +2% |
| memory with carry | off / on | 0.127 / 0.127 s | +0% / -0% | -0% / -0% |
| `memjmp` (two linked blocks) | off / on | 0.051 / 0.036 s | +50% / +21% | +50% / +20% |
| `add [m]; adc [m]; inc [m]` | off / on | 0.185 / 0.174 s | +118% / +123% | -5% / +0% |
| `add/sub/inc/or [m]` | off / on | 0.178 / 0.177 s | +131% / +132% | -0% / +1% |
| `lock add [m]; lock xadd [m]` | off / on | 0.182 / 0.183 s | +70% / +60% | +0% / -2% |
| `adc/sbb/add [m]` | off / on | 0.178 / 0.178 s | +122% / +132% | +2% / +1% |
| `shl [m],1; ror [m],3; bts [m],5` | off / on | 0.176 / 0.183 s | +130% / +130% | +4% / -0% |
| `rol [m],cl; rcl [m],1; sar [m],3` (undo record) | off / on | 0.205 / 0.204 s | +78% / +78% | +16% / +15% |
| `push; pop [m]` | off / on | 0.055 / 0.051 s | +19% / +11% | +16% / +11% |
| `rep movsb` / `movsq` 4K | off / on | 0.034 / 0.035 s | +12 to 16% | +12 to 19% |
| `rep stosq` 4K | off / on | 0.033 / 0.033 s | +23% / +18% | +25% / +32% |
| `rep movsb` 64 bytes | off / on | 0.025 / 0.025 s | +27% / +27% | +27% / +27% |
| `rep movsb` 4K, rdi = rsi + 1 | off / on | 0.21 / 0.24 s | +159% / +131% | -94% / -95% |
| `rep movsb` 4K, rdi = rsi + 8 | off / on | 0.21 / 0.22 s | +128% / +135% | +129% / +131% |
| `rep movsb` 4K, rsi = rdi + 8 | off / on | 0.21 / 0.21 s | +127% / +129% | -95% / -95% |

`Scripts/macos_bench.py` `rep_movs` kernel (median of 3 launches x 5 runs, ms): `tso_on`
331 before, 381 after (+15%); `tso_off` 17.8 before, 21.4 after (+20%); native 16.3.
`copy_loop` unchanged (655 / 651 `tso_on`). The rep cost is the exactness: registers move
after every 32-byte chunk and every element, the page-bounded run setup, and an element
loop that counts elements for the interrupt check. A forward byte copy overlapping by
one (`rdi == rsi + 1`, run-length fills in LZ decoders) is a fill with the first byte,
and an overlap with the source ahead in the direction of the copy uses whole chunks:
both about 16 times faster than `macos/v1` before package D. A destination 2 to 32 bytes ahead of the
source still goes element by element, bound by store-to-load forwarding (about 4 cycles
a byte); chunks narrower than the distance would keep x86's result and progress but are
not done. A
cheaper setup for short counts (one page test for the whole copy instead of the
per-pointer page room) was measured and gave nothing, so it is not in.

Read-modify-writes: `add`/`or`/`and`/`sub`/`xor`/`inc`/`dec`/`neg`/`adc`/`sbb` and
`shl`/`shr` by a constant store first and compute the flags after; lock forms, `xadd`,
`cmpxchg` and bit tests need nothing; only rotates, `sar`, shifts by `cl` and
`shld`/`shrd` keep the undo record (NZCV only for rotates). The record's cost was mostly
in reading PF and AF, which makes them live. The `memjmp` cost is the interrupt check at each
block entry: the check is one store (`str xzr, [x28, #off]`), and a load or even a `nop`
in its place costs the same, so there is no cheaper form; it is the extra instruction in a
two-block loop. A prototype that checks only on exits to a lower or equal guest address
(every cycle of direct jumps has one) brought `memjmp` without multiblock to the base time
(0.049 s against 0.074); it needs the same check on indirect exits with the target's rip
recovered at the stop. That is a documented future option (an embedder setting, default
the current always-on check), not done. With multiblock the
loop's own back-edge check is the cost (+18 to 31%) and is what makes the loop stoppable.
`SMCCHECKS full` costs 2 to 6 times `none` on the same loops (as on `macos/v1`).

## Guest memory changed outside the library (round 5, fexmac 2.4)

Item 1b of round 5 (branch `macos/wp-r5-memory`): `fexmac_memory_changed`,
`fexmac_memory_changed_wait` and `fexmac_memory_limit`, with one owner of `mprotect` for
guest pages (a per-page lock word) and announced changes processed at each thread's
safe point (the interrupt-page check at block entries and back-edges, which also covers
linked branches and predicted returns). Interface: `docs/macOS-embedding-interface.md`,
"Guest memory changed outside the library"; design as built, with what each case did on
`macos/v1`: `docs/macOS-foreign-memory-design.md`.

Fixed on the way (each with a test that failed on `macos/v1`): a `hlt` on translated code
the host made `PROT_NONE` ended the process (now a guest fetch fault, flagged
`FEXMAC_FAULT_HOST_REFUSED`); a jump into registered code the host made `PROT_NONE`
ended the process (the translator read it; also when the page was next to code just
translated, which the frontend's remembered range covered); a stale `rep stos` on such a
page faulting on data ended the process (the handler read its bytes); the message for a
host read of such a page said "wrote".

Cost (M6, user-interactive QoS, load average about 18 on 12 cores from other workers;
`build/Bin/fexmac_memory_bench 31`; medians, mean +- 95% interval in
`r5-logs/1b/bench-run2.log`): `fexmac_memory_changed` 0.07 us (no guest thread running) and
1.2 us (one looping, whose interrupt page it protects); `fexmac_memory_changed` then
`_wait` 0.6 us for one page and 134 us for 1GB with no thread running; with a thread
looping, dominated by that thread's safe point and translating again (0.2 to 5 ms here);
`fexmac_memory_limit` 0.6 us for one page (a raw `mprotect` 0.3 us) and 0.65 ms for 1GB
(a raw `mprotect` 0.7 us: the kernel does not touch untouched pages, the library computes
65,536 pages); a write-watch round trip (guest store, fault, the embedder's handler
lifting the limit, the store completing) 4.9 us per page, against 5.4 us for the same
with native code and a raw `mprotect` watch. Generated code is unchanged (no change under
`FEXCore/Source/Interface/Core/JIT` or `IR` by this part; the cache port revision was 12
then, 14 to 16 for the later core fixes of 1b, 17 after the round 5 integration): the
default path pays two atomic loads at each run's start, one load in the fault handler
before the limit check, and at translation a guarded call per guest-code read and a table
lookup per block, no kernel query (round 5's first version made three region queries per
translation; with one block per translation that cost 2 to 4 times the translation time,
review of 1b, D2). With one translation per block (the review's `TrBench.c`,
`TR_INDIRECT=1`, alternated, load 7 to 13): one thread, ratio to `macos/v1` 1.007 on
registered and 1.024 on unregistered memory (`trbench-review-tool-epoch.log`); after the
second review's redesign, RWX code, four rounds: one thread 1.08 wall and 1.05 CPU (one
noisy round of four), eight threads 0.99 wall and 1.01 CPU (`trbench-rwx-redesign.log`;
before the redesign 1.35 to 1.40 CPU there). Self-modifying workload (a function
rewritten and called 20,000 times, `smc-bench-redesign.log`): one thread 35.2/32.0/36.9 us
per iteration on `macos/v1` against 34.9/35.2/38.1; two threads 34.0/34.8/38.2 (and wrong)
against 15.4/20.2/21.9 (and right). The instruction tests' SMC cases under `mtrack` 0.99
to 1.03 (`asm-smc-mtrack-cost.log`).

**Headline figures and the self-modifying-code default.** Every headline figure in this
document before round 5's second review of 1b was taken with `SMCCHECKS none`:
`FEXCoreBench` states it unless told otherwise, because the benchmark never writes its
code. Embedders get the library's default, `mtrack` (write protection of translated code
with registered memory). `Scripts/macos_bench.py` now has `tso_scalar_mtrack` (the
default, code registered as the benchmark registers it: read-execute, its 4K segments
sharing 16K host pages with data), `tso_scalar_mtrack_rwx` (code registered RWX,
`--code-rwx`) and `tso_scalar_mtrack_rwx2` (RWX and a second guest thread handle that
never runs, `--extra-thread`). Headline (15 kernels, scalar ordering), this branch against
`macos/v1`, 6 rounds x 3 launches, order alternated per round, load 6.5 to 10.5, geometric
mean of per-launch ratios with 95% intervals (`r5-logs/1b/headline-default2/
comparison.txt`):

| configuration | this branch / `macos/v1` |
|---|---|
| `SMCCHECKS none` (what the gate measured so far) | 1.016 +- 0.017 |
| library default `mtrack`, code R+X (the benchmark's layout) | 1.028 +- 0.045 |
| `mtrack`, code RWX | 1.028 +- 0.034 |
| `mtrack`, code RWX, idle second thread | 1.332 +- 0.041 |

| within one build | this branch | `macos/v1` |
|---|---|---|
| `mtrack` R+X against `none` | 1.542 +- 0.052 | 1.529 +- 0.041 |
| `mtrack` RWX against `mtrack` R+X | 0.762 +- 0.013 | 0.760 +- 0.014 |
| `mtrack` RWX, idle second thread, against RWX one thread | 1.296 +- 0.020 | 1.000 +- 0.012 |

What the figures mean for an embedder:
- At the library default the benchmark runs 1.54 times its `SMCCHECKS none` time on both
  builds (interp 2.7, fft 8.1, calls 3.9): its R+X code shares 16K host pages with its
  data, and code on such MIXED pages checks its bytes before every instruction (round 4,
  A6: a guest store to data there would change the code unseen otherwise). Registered RWX
  the same code is write-protected instead, 0.76 of that (a data store to such a page is a
  code write: a fault and a re-translation; the benchmark makes 184 in a run).
- (As measured before the fifth pass of round 5, which made this the rule for one guest
  thread too and fixed the core defect that left some byte-checked loops unchecked: the
  factors of this section are too low by about 8% on the headline, 1.44 to 1.51 → 1.55 to
  1.61 for the default in a short set; to be measured again by the gate.)
  With a second guest thread, RWX code on a host page that the guest WRITES (here: data
  sharing the hot code's 16K page) moves to byte checks at that page's first write
  (one write in the benchmark), and costs 1.30 against one thread. `macos/v1` shows 1.00
  there because it keeps the write-protection window with several threads, which runs
  stale code when a thread writes its own code (the defect this round fixed); write
  protection with several threads cannot tell a data store from a code store on the same
  host page (protection is per 16K page and per process), and completing the store needs
  the page writable for every thread.

**A well-laid-out guest: 16K-aligned segments** (`--guest-align 16k`, the same kernels
and checksums; `FEXCoreBench` reports 0 code writes and 0 byte-checked translations in
every configuration, and the script fails the run otherwise). This branch, headline (15
kernels, scalar ordering) relative to Rosetta 2 and relative to `SMCCHECKS none` in the
same launches, 95% intervals over the launches (`r5-logs/1b/align2/comparison.txt`; load
average 17 to 20 throughout, not an idle machine; Efficiency-core rows from one run each):

| guest, cores | configuration | / Rosetta 2 | / `none` |
|---|---|---|---|
| 16K, fast cores (10 launches) | `SMCCHECKS none`, code R+X | 0.933 +- 0.044 | 1 |
| | library default `mtrack`, code R+X | 0.932 +- 0.040 | 1.003 +- 0.055 |
| | `mtrack`, code RWX | 0.920 +- 0.055 | 0.991 +- 0.070 |
| | `mtrack`, code RWX, idle second thread | 0.949 +- 0.062 | 1.021 +- 0.072 |
| 4K, fast cores (10 launches) | `SMCCHECKS none`, code R+X | 0.928 +- 0.015 | 1 |
| | library default `mtrack`, code R+X | 1.470 +- 0.041 | 1.585 +- 0.034 |
| | `mtrack`, code RWX | 1.065 +- 0.040 | 1.148 +- 0.032 |
| | `mtrack`, code RWX, idle second thread | 1.459 +- 0.061 | 1.573 +- 0.058 |
| 16K, Efficiency cores (5 launches) | `SMCCHECKS none`, code R+X | 0.818 +- 0.080 | 1 |
| | library default `mtrack`, code R+X | 0.800 +- 0.057 | 0.981 +- 0.052 |
| | `mtrack`, code RWX | 0.805 +- 0.067 | 0.986 +- 0.051 |
| | `mtrack`, code RWX, idle second thread | 0.830 +- 0.065 | 1.018 +- 0.055 |
| 4K, Efficiency cores (5 launches) | `SMCCHECKS none`, code R+X | 0.988 +- 0.426 | 1 |
| | library default `mtrack`, code R+X | 2.107 +- 1.326 | 2.014 +- 0.421 |
| | `mtrack`, code RWX | 0.933 +- 0.033 | 1.071 +- 0.283 |
| | `mtrack`, code RWX, idle second thread | 1.324 +- 0.102 | 1.520 +- 0.424 |

So for a 16K-aligned guest the library's default costs nothing measurable against
detection off, with code R+X or RWX and with a second thread (a first, noisier set at a
rising load of 10 to 23 showed 1.12 +- 0.15 for the default; the paired set above, with
more launches, 1.003 +- 0.055). The thread kernels (in no mean) run with their second
threads in every configuration; their spread is large, as always (`r5-logs/1b/align2/
comparison.txt` lists them). For a 4K-aligned guest the default costs about 1.5 to 1.6
times on fast cores, from the mixed host page (R+X) or from its conversion once a second
thread exists (RWX).
- So: put code on 16K host pages of its own (16K-aligned segments, or at least no data on
  a code segment's host pages). Then R+X code is neither write-protected nor checked, and
  RWX code is write-protected and never moved unless the guest really writes its code.

## x86 memory ordering between threads

**Stack-relative accesses are ordered since round 4.** In 1.0 and round 3, accesses with
RSP as base, the stack accesses of `push`, `pop`, `call`, `ret`, `enter` and `leave`, and
`movntdqa` loads were emitted as plain accesses even with every ordering setting on
(upstream FEX's rule; found in round 3, when `GAP-MP-rsp-ld` and `GAP-MP-rsp-st` reported
it). Round 4 orders them under the existing settings ("Stack-relative accesses and
`movntdqa` (round 4)" below). Non-temporal stores stay plain, as x86 orders them only
weakly ("Known limits").

`FEXCoreOrderingTest` runs litmus tests: two guest threads (hand-assembled x86-64) make a
few accesses to shared memory, many times over, meeting at a barrier in guest code before
each try and waiting a small random time after it. Four such pairs run at once on the
same translated code; each run copies the code to a fresh address so it is translated
again, and all eight threads wait at a host-side start barrier before they run. Outcomes
are counted. Pinning threads to cores is not possible on macOS; the threads ask for the
user-interactive quality of service and the tool relies on numbers. The tool uses only
`fexmac.h` (it owns SIGBUS and SIGSEGV and hands each fault to `fexmac_handle_fault`,
counting the alignment faults the library claims).

Every test must also show an outcome that is only possible when its two threads overlap
(for message passing: no flag yet but some data, or part of the flag with all of the
data; for SB: both loads seeing both stores), or it fails as NOT RACING in every mode, so
no test can pass because its threads stopped overlapping. A test that shows none gets up
to two more sets of runs first (reported; their outcomes count too), and with fewer than
four groups every run has proportionally more iterations, because on a machine with few
processors (the hosted virtual Mac) two threads sometimes share a core for a whole run. With
one group and emulation on (or scalar), SB's relaxed outcome is reported but not
required: two threads alone sometimes show none over 24 runs of 400,000 tries on a loaded
M4, since it needs a load-acquire to pass a store-release; they must still overlap.
Likewise a test that must show its forbidden outcome in the mode (`--expect weak` or
`scalar`) and has not gets more sets of runs (at least two, then up to a minute for the
test; reported, every outcome counts) before it fails: on an M6 one set of
`REP-order-stosb-page` in `--tso scalar` misses its rare forbidden outcome in about three
runs of four, and `MP-stosq-long`/`MP-movsq-long` occasionally do. With emulation on no
test needs this, so nothing changes there.
Counting tests instead run one of the locked operations the core emulates from every
thread of every group on one misaligned operand and check the exact result; each thread
takes a native ticket before and after its operations, and a gap between the two is the
evidence that threads ran in between.

In message passing, x86 forbids seeing any part of the flag without all of the data: the
flag is stored after the data, and a store becomes visible only after every earlier one.
(The first version of the tool counted only a whole flag; a partly visible flag with
missing data was counted as overlap. With emulation off that hid most of MP-splitline's
and nearly all of MP-split16K's forbidden outcomes.)

(Round 2, 28 November 2026: x87 stores were not covered by these tests and were not
ordered in 1.0; see "Known defects found after 1.0 (round 2)".)

Results on the Mac mini (M4), hardened runtime, `--soak`: 100 million tries per litmus
test, 2 million locked operations per counting test, in each of the three modes. "On" is
all three settings (`FEX_TSOENABLED`, `FEX_VECTORTSOENABLED`, `FEX_MEMCPYSETTSOENABLED`);
"scalar" is only the first, as upstream's defaults; "off" is none.

| Test | What it checks | Forbidden outcome, off | scalar | on |
|---|---|---|---|---|
| SB | store buffering; allowed by x86 (relaxed outcome counted) | 27.4M relaxed | 0.44M relaxed | 0.60M relaxed |
| SB+mfence, SB+lock | Dekker: `mfence` or a locked instruction between store and load | 0, 0 | 0, 0 | 0, 0 |
| MP, MP+spin | message passing, plain 64-bit moves | 19.2M, 0.64M | 0, 0 | 0, 0 |
| S | store then store against load then store | 182,194 | 0 | 0 |
| 2+2W | two threads each storing twice | 201,416 | 0 | 0 |
| LB | load buffering | 0 | 0 | 0 |
| MP-sse | `movdqu` data, scalar flag | 19.9M | 0 | 0 |
| MP-sse2 | `movdqu` data and flag, both sides | 21.3M | 3.52M | 0 |
| MP-sse-st | `movdqu` stores, scalar loads | 22.0M | 38,514 | 0 |
| MP-sse-ld | scalar stores, `movdqu` loads | 24.8M | 81,651 | 0 |
| MP-movsb, MP-stosq | data by `rep movsb` / `rep stosq`, scalar flag | 24.1M, 21.9M | 0, 0 | 0, 0 |
| MP-stos-stos, MP-movs-movs | data and flag both by `rep stosq` / `rep movsb` | 20.7M, 13.4M | 2,204, 10,129 | 0, 0 |
| MP-movsb-read | scalar flag load, data copied by `rep movsb` | 7.1M | 0 | 0 |
| MP-movsb-read2 | flag and data both copied by `rep movsb` | 7.8M | 5,322 | 0 |
| MP-flag-stosq | scalar data, flag by `rep stosq` | 17.8M | 0 | 0 |
| MP-flag-movsb | scalar data, flag copied by `rep movsb` | 11.5M | 80,798 | 0 |
| MP-split16, MP-splitline | misaligned data and flag across 16 bytes, across a 128-byte line | 21.8M, 56.6M | 0, 0 | 0, 0 |
| MP-split4K | data across a 4K guest page, flag across a 16K host page | 23.3M | 0 | 0 |
| MP-split16K | data across a 16K host page | 3,867 (9,336 in a repeat) | 0 | 0 |
| LOCK-* (17 tests) | `lock xadd` of 16, 32 and 64 bits (64 also across a 128-byte line and the 16K page), `lock add`, `sub`, `xor`, `inc`, `dec`, `not`, `neg`, `or`/`and`, `cmpxchg` and `cmpxchg8b` loops, spin locks by `xchg` (plain release; and a value in both halves, `xchg` release) and by `cmpxchg8b` (plain release), with plain stores to the neighbouring bytes | exact | exact | exact |

So x86 ordering holds between threads with all three settings on, and the same harness
sees it broken with them off: Apple M-series cores reorder loads with loads and stores
with stores. `--expect weak` (the default with `--tso off`) requires each forbidden
outcome above that the M4 showed, except LB, and requires the fence, locked-instruction
and counting tests to hold, except the two spin locks with a plain release
(LOCK-xchg-split16, LOCK-cmpxchg8b-lock), whose release needs TSO and so may lose counts
with emulation off (none did here). Why LB never appears, and why a load that crosses a
16K page reorders far less often than one that crosses a 4K page within it, has not been
established; a plausible but unverified explanation is that the cores do not let a store
become visible before an older load has its value, and perform a page-crossing load
late.

With emulation on and at least two groups, a misaligned test must see some instruction
(host address in translated code) fault on two or more distinct threads over the run, so
that the core's back-patching under the block's spin lock runs concurrently; otherwise it
fails as NOT CONCURRENT. The tool's fault handler records which threads faulted at each
address, so a thread faulting again on its own copy does not count. With the start
barrier up to 3 or 4 distinct threads fault on one instruction; with the barrier removed
every default run failed NOT CONCURRENT (in 5 of 5 runs, three or four of the four
misaligned tests each time). (Translations are not all shared: the misaligned tests fault
at about 9 instruction addresses per run for 4 instructions, so some threads have their
own copy of a block.) The start barrier is what makes the concurrency happen: the guest barrier lines up only the two threads of one group,
which run different code, so the threads that run the same code (the same role in
different groups) used to reach its first, faulting execution at different times; after
the move to `fexmac` that skew left 4.0 to 4.4 faults per run, almost never more than one
thread per instruction (9 to 10 before the move, by the same skew being smaller).

**What each sub-setting protects.** With only the general setting on, scalar loads
become acquire loads (`ldapr`/`ldapur`) and scalar stores release stores
(`stlr`/`stlur`): `DEF_OP(LoadMemTSO)` and `DEF_OP(StoreMemTSO)` in
`FEXCore/Source/Interface/Core/JIT/MemoryOps.cpp`. Vector loads and stores stay plain
`ldr`/`str` unless `FEX_VECTORTSOENABLED` adds a `dmb ishld` after the load or a `dmb ish`
before the store (same functions), and `rep movs`/`rep stos` stay plain copies unless
`FEX_MEMCPYSETTSOENABLED` makes each element an acquire load and release store
(`DEF_OP(MemCpy)`, `DEF_OP(MemSet)`, the `IsAtomic` branch). A release store orders every
earlier access before it and an acquire load orders every later access after it, so a
vector or string access followed by a scalar store, or preceded by a scalar load, is
ordered by the general setting alone: MP-sse, MP-movsb, MP-stosq and MP-movsb-read hold in
the scalar mode. What depends on the sub-settings is order between two vector accesses
(MP-sse-st: stores, MP-sse-ld: loads) and between two string accesses (MP-stos-stos,
MP-movs-movs: stores; MP-movsb-read2: loads), and a plain load before an acquire load
(MP-flag-movsb). A plain store after a release store (MP-flag-stosq) is also allowed to
pass it by the architecture but has not been seen to on the M4. `--expect scalar` (the
default with `--tso scalar`) requires each of those named tests to break and the rest to
hold, so a sub-setting that stopped ordering its accesses would be noticed.

**Round 2 additions** (acceptance tests for the ordering-speed experiments; M4, default
run, numbers in the round 2 report). Tearing: `TEAR-sse` (aligned `movdqa` stores read by
`movdqa`), `TEAR-sse-st` (the store side: `movdqa` stores read by ordered qword loads) and
`TEAR-sse-ld` (the load side: ordered qword stores read by `movdqa`) must show no torn
16-byte access with emulation on, since x86 processors with AVX carry out aligned 16-byte
`movdqa` accesses atomically (Intel SDM vol. 3A, "Guaranteed Atomic Operations"); they hold
today in every mode, and fail with a deliberately broken build that splits a vector TSO
access into two 8-byte acquire loads or release stores. `TEAR-sse-unaligned` and `TEAR-avx`
only report (x86 does not promise atomicity there; 32-byte accesses tear today, being two
16-byte halves). `MP-avx`: message passing with 32-byte `vmovdqu` data and flag (breaks
with scalar only). Strings longer than a page (20K, across 4K guest pages and the 16K host
page): `MP-stosq-long`, `MP-movsq-long` (break with scalar only), `MP-movsq-long-read` and
`MP-before-stosq-long` (hold; not seen to break on the M4 with the setting off, so they
only report there), and `REP-order-within`, which only reports a string's last store seen
before its first (allowed by x86 for fast strings, Intel SDM vol. 3A, "Memory-Ordering
Model for String Operations on Write-Back (WB) Memory"). `--qos background` runs every
guest thread at background QoS, which kept them on the efficiency cores (CPUs 0 to 5 on the
M4; the tool prints the CPU numbers each test's threads ran on and a calibration
frequency); the main thread waits for guest threads by polling, because a thread blocked
in `pthread_join` lends its priority to the thread it waits for, which then ran on the
performance cores.

**Cheaper vector ordering (round 2, task E2; options, all off by default).** Two options
change how vector ordering (`VECTORTSOENABLED`) is emitted; both are in the code-cache key
(marked `AffectsCodeGen`; mismatch cases in `Scripts/macos_code_cache_tests.py`) and accepted
by `fexmac`. Neither is the default, and nothing changes without them.

- `VECTORTSOSPLIT` (bit mask, needs FEAT_LRCPC2; `UseVectorTSOSplit` in
  `FEXCore/Source/Interface/Core/JIT/MemoryOps.cpp`). Bits 1 and 2: vector-register loads
  and stores of 4 or 8 bytes (`movsd`, `movq`, `movss`, `movd`, MMX `movq`, x87 `fld`/`fst`
  m32/m64, scalar arithmetic with a memory operand) become one acquire load (`ldapur`) into
  a general register and an `fmov`, or an `fmov` and one release store (`stlur`), with no
  barrier: the same instructions, offsets (signed 9-bit; otherwise the address is
  materialised, a constant offset unscaled as in the barrier form) and `nop` slots as the
  scalar path, so the misaligned-access handler rewrites a form that crosses 16 bytes
  exactly as a scalar one (`ldur` + `dmb ishld`, `dmb ish` + `stur`). Each access stays one
  access of the same size, so it is as atomic as the plain `ldr d`/`str d` it replaces (Arm
  ARM B2.2.1: aligned accesses of 64 bits or less are single-copy atomic). 1- and 2-byte
  accesses keep the barrier form (no x86 instruction was found that reaches them; the
  element inserts and extracts use `VLoadVectorElement`/`VStoreVectorElement`, which keep
  their barriers; `MP-pextrd`, `MP-pinsrd`). `VECTORTSOSPLIT=3` is the form proposed for
  use; the production library accepts 0 to 3. Bits 4 and 8 (16-byte loads and stores as
  two 8-byte halves) and 16 (with them, keep the barrier form for instructions that
  require alignment) are accepted only by the `fexmac_testing` build, and refused by
  `fexmac` with "bits 4, 8 and 16 (16-byte accesses as two halves, not atomic) exist only in
  the testing build": **they break x86's 16-byte atomicity**. Intel SDM vol. 3A 11.1.1
  ("Guaranteed Atomic Operations", 253668-093US) guarantees that "the 16-byte memory
  operations performed by" `MOVAPD`, `MOVAPS`, `MOVDQA` (and their VEX.128 and EVEX.128
  forms) "will always be carried out atomically" on processors that report AVX, and AMD APM
  vol. 2 7.3.2 (rev. 3.46) extends atomicity "for cacheable, naturally-aligned single loads
  or stores from a quadword to a double quadword" on such processors; the guest CPUID
  reports AVX. With `VECTORTSOSPLIT=15`, `TEAR-sse` saw 11,098 to 25,638 torn reads in 3.2
  million and `TEAR-sse-st`/`TEAR-sse-ld` failed too (`--tso on`, M4); without it, none. (A
  split 16-byte store across a 4K boundary kept the barrier form, so that a fault never left
  one half written.)
- `TSOBARRIERMERGE` (`EmitVectorTSOBarrier`, `IsBarrierTransparentOp`). A vector load's
  trailing `dmb ishld` is dropped (turned into a `nop`, or replaced in place when adjacent)
  when the next vector store's leading `dmb ish` follows in the same block with only
  register-only IR ops between: a fixed list (ops that emit no code, such as
  `KeepFlagsLive`, and ALU, flag-setting, bitfield, guest-address-constant and vector
  arithmetic ops), none of which accesses memory, branches, calls or can fault; anything
  else, and every block start, ends the chance. (Without `KeepFlagsLive`, which the port
  puts before every instruction that can fault, a diagnostic build showed the merge almost
  never firing.) The single `dmb ish` then sits between the load and the store
  with no memory access between it and either, so it orders the load (and everything
  earlier) before the store (and everything later), which is both barriers' obligation.
  Two loads still need a barrier each; a store's `dmb ish` is never merged with anything
  after it (a store is a memory access). `MP-sse-merge2` (vector data store, vector load,
  vector flag store, read by scalar loads) fails when the merged barrier is removed
  altogether; a deliberately too weak merged barrier (`dmb ishld` instead of `dmb ish`)
  was not caught in 16 million tries: on the M4 that barrier also kept the two stores in
  order, which the architecture does not promise (DMB LD orders reads before later
  accesses only). The choice of `dmb ish` rests on the Arm ARM text, not on a test: the
  review's native probe (`Source/Tools/OrderingCostProbe/MpBarrier.c`: two plain stores
  with a barrier between, read by acquire loads) saw no reordering in 6 million tries with
  `dmb ishld` on performance cores and 2 million on efficiency cores, against about 10%
  with no barrier. `MP-merge-rload` (from the same review) fails for a merge that also
  treated a scalar TSO load as transparent, which every other test passed.

The ordering argument, what was measured and the commands are in the round 2 report (task
E2) and `docs/macOS-benchmarks.md` ("Candidates"). Tests: `fexmac_c_test vector-tso-forms`
(every emitted form, offsets at both edges of the unscaled range and beyond, index
registers, and a second program from the independent review with 61 more instruction
classes, misalignment 0 to 15 for input and output, run twice so the second pass runs
back-patched code, aligned forms, results compared with the run without ordering, in
eleven option combinations) and `vector-tso-page-faults` (stores and loads across a 16K page
whose lower or upper half faults: the fault is at the instruction and nothing is written
before it, as with the barrier form; the only write is the known 32-byte case), litmus
tests `MP-sd`, `MP-sse-merge`, `MP-sse-split16`, `MP-sse-split8`, `MP-sse-split16K`, and
`--option NAME=VALUE` in `FEXCoreOrderingTest`, `--option` in `Scripts/macos_fault_diff.py`,
modes `jit_500_tso_split` (`VECTORTSOSPLIT=3`), `jit_500_tso_merge` and `jit_500_tso_split_merge`
in `Scripts/macos_asm_tests.py` (not in the default four), and
configurations `--configs e2` in `Scripts/macos_bench.py` (with `--qos background`).

**Why ordered vector copies are slow on the fast cores, and the store prefetch (round 3,
task A, corrected after its independent review; measured on an M6 Mac mini, macOS 27.2.1;
options off by default).** What was observed, with `Source/Tools/StorePatternProbe` and
`Source/Tools/CopyKernelProbe` (the benchmark's `copy_loop` inner loop exactly as the JIT
emits it):
- On the M6's Super and Performance cores, ordered vector stores (`dmb ish; str q`) that
  write *every byte* of consecutive 128-byte lines, from a loop that advances *less than a
  line per iteration* (the JIT's copy loops advance 32 or 64 bytes), cost 40 to 50 ns per
  16-byte store once the data is not in L1, against about 1.3 ns otherwise. The JIT's
  `copy_loop` code costs about 8 cycles per 16 bytes at 4K and up to 170 to 190 at larger
  sizes.
- The same barriers do not stall in any of these cases: partial lines (7 of 8 slots); a
  loop that advances a whole line or more per iteration, even with a taken or conditional
  branch, or a base-register change, in the middle of the line; random lines.
- 32-byte `stp q` stores stall partly (7 to 20 ns).
- Any load, load prefetch or store prefetch of the line before or at the stores avoids
  it, including a prefetch of each store's *own* address.
- **The cause is not established.** One untested guess: the hardware recognises
  full-line writes from a short loop, writes those lines without allocating them in L1,
  and each barrier then waits for those writes.
- Loads are not the cost: a load stream with `dmb ishld` after every load stays at about
  1.5 cycles per 16 bytes from 4K to 512M. The efficiency cores show no stall.

- `VECTORTSOPREFETCH` (`EmitVectorTSOStorePrefetch` in `MemoryOps.cpp`). Before each
  vector TSO store's barrier it emits `prfm pstl1keep`:
  - **1: of the store's own address.** This is the form to use. It touches only the line
    the store itself is about to take, so it cannot take another thread's cache line. In
    the probe it keeps the JIT's `copy_loop` code at 7.8 to 10 cycles per 16 bytes at every
    size on Super and Performance cores.
  - **A multiple of 8 from 8 to 4096: that many bytes ahead.** For measurement only: the
    review measured per-thread data laid out D bytes apart running up to 3.2 times slower,
    because each thread's prefetch takes the next thread's line.
  - A prefetch is a hint: not a memory access for ordering, it never faults, and it
    changes no result, so ordering, atomicity and fault behaviour are the barrier form's.
  - Benchmark results, its worst cases, and the ordering proof (litmus and `TEAR-*`
    tests, soaks, a build that drops the barrier when the option is on and fails 10 tests,
    fault-differential cases `pft-*` whose ldr mutant fails) are in the round 3 report
    (task A).
- `VECTORTSOLRCPC3` (0/1, default 0; `UseVectorTSOLRCPC3`): FEAT_LRCPC3's `ldapur`/`stlur`
  for SIMD&FP registers, for naturally aligned vector accesses of 1 to 16 bytes, only on a
  host that implements FEAT_LRCPC3.
  - Neither the M4 nor the M6 does, so the option changes nothing on them and **the code
    has never executed**.
  - The emitter forms (`ldapur`/`stlur` B/H/S/D/Q, `ldap1`/`stl1`, `ldiapp`/`stilp`) are
    checked against reference encodings by `FEXCoreEmitterEncodingTest` (Arm's A64 ISA
    XML release 2025-09 and Apple clang's assembler).
  - `fexmac_hook_test vector-lrcpc3-code` forces the feature for one context (testing
    build only), translates an aligned `movdqa` load and store that never run, and finds
    `ldapur q`/`stlur q` in the code buffer. It finds none with the option off, or with
    the host's own features.
  - `SupportsLRCPC3` is in the code cache's machine hash (bit 37 of the hashed word), so a
    cache made on a host with the feature is not used on one without. A host without it
    hashes as before.
- Tests: `FEXCoreOrderingTest --option VECTORTSOPREFETCH=1`, modes `jit_500_tso_pfown`,
  `jit_500_tso_split_merge_pfown`, `jit_500_tso_pf256` and `jit_500_tso_split_merge_pf256` in `Scripts/macos_asm_tests.py`, fault-differential cases
  `pft-*`, configurations `tso_on_pfown`, `tso_on_r2_pfown`, `tso_on_pf256` and
  `tso_on_r2_pf256` in `Scripts/macos_bench.py`, and `--copy-bytes N` there to run
  `copy_loop` at another working-set size.

**Stack-relative accesses and `movntdqa` (round 4, task A1; measured on the M6).** Until
round 4 these were emitted plain whatever the settings said (upstream FEX's rule,
`IsNonTSOReg`, and the JIT's `Push`/`Pop`). Now, macOS only (`__APPLE__`):

- With `TSOENABLED` (the effective state: not before the `TSODEFERRED` switch, and with
  force-TSO metadata where it applies), every memory operand with RSP as base is ordered like
  any other (`IsNonTSOReg` in `OpcodeDispatcher.h` returns false), and the stack accesses of
  `push`, `pop`, `call`, `ret`, `enter`, `leave`, `pushf`, `popf`, `pop [m]` and the segment
  and `iret`/`retf` forms are acquire loads and release stores (`PushOrdered`/`PopOrdered`
  in `OpcodeDispatcher.h`): a pop is `ldapur` and its `nop` slot, then the stack-pointer
  update; a push is the `nop` slot and `stlur` at the old stack pointer minus the size, then
  the update. These are the ordinary `LoadMemTSO`/`StoreMemTSO` forms, so the
  misaligned-access handler back-patches them like any scalar access (a misaligned stack is
  legal x86), and a fault leaves rsp as before the instruction. The register allocator's
  `stp`/`ldp` fusion of neighbouring pushes and pops no longer applies to them (a pair is
  not ordered within itself).
- With `VECTORTSOENABLED`, vector and x87 accesses through RSP follow the vector forms (and
  `VECTORTSOSPLIT`, `TSOBARRIERMERGE`, `VECTORTSOPREFETCH` apply to them as to any vector
  access), and `movntdqa`/`vmovntdqa` loads are ordinary ordered vector loads instead of
  `ldnp`.
- Non-temporal stores stay plain ("Known limits"). RSP cannot be an index register in
  x86-64 (SIB index 100 without REX.X means none), so only the base case exists.
- Why these forms: a store needs every earlier load and store visible before it (release),
  a load must come before every later access (acquire); that is all TSO asks of either, and
  `stlur`/`ldapur` is the cheapest pair that gives it (a release store followed by an RCpc
  acquire load of another address may pass, which is TSO's one relaxation). A `ret` reads
  its return address with the same acquire load: the architecture does not order loads
  after a branch on a loaded value, although on this chip `MP-ret` never broke with that
  load plain and the data load an acquire (0 in 100 million) and broke only 49 times in
  100 million with both plain. Measured natively (`OrderingCostProbe --only callret`, Super
  cores): a call/return pair as the JIT emits it costs the same with the ordered forms
  (about 23 to 25 cycles either way; return prediction is the host's `bl`/`ret`, unaffected),
  but a value pushed and popped back at once costs 1.75 cycles instead of 0.65 (the plain
  pair is forwarded at almost no latency; `stlur`→`ldr` 1.0, `str`→`ldapur` 1.5); the
  barrier forms (`ldr; dmb ishld` 6.3, back-patched forms 7.6) are far worse, so there is no
  cheaper sound form.
- Tests (`FEXCoreOrderingTest`, all hard): `MP-rsp-ld`, `MP-rsp-st` (round 3's
  `GAP-MP-rsp-*`), `MP-rsp-sib-ld`, `MP-rsp-sse-ld`, `MP-rsp-sse-st`, `MP-push`, `MP-pop`,
  `MP-call` (return addresses as data), `MP-ret` (the flag is the return address),
  `MP-enter`, `MP-leave`, `MP-movntdqa`, `MP-vmovntdqa`, and `MP-push-split16`,
  `MP-pop-split16`, `MP-call-split16`, `MP-ret-split16` (rsp misaligned: the back-patch,
  concurrently). On `macos/v1` with `--tso on`, in 3.2 million tries each, all but `MP-ret`
  failed (552 to 24,177 forbidden outcomes); after the change all show 0 and all break with
  `--tso off` (`MP-ret` and `MP-ret-split16` rarely: 2 to 5 per 3.2 million; `MP-ret-split16`
  only reports there); the vector and `movntdqa` shapes also break with `--tso scalar`.
  Instruction tests `Test_macOS/stack_misaligned` (push, pop, call, ret, enter, leave across
  16 bytes, a 4K page and the 16K page, twice) and `stack_guard_{push,call,pop,ret}` (a page
  fault at the instruction, `Known_Failures_macOS`), and fault-differential cases `stk-*`.
  Code-cache port revision 8 on the branch (10 after the round 4 integration).
- Cost (M6, shared machine, load average 7 to 10 on the fast cores and 20 to 29 on the
  Efficiency cores; the umbrella's round 4 report, task A1, has the tables and commands):
  on the 15-kernel headline about +1% with scalar ordering, +1.4% with everything on, +0.5%
  with the round 2 set plus `VECTORTSOPREFETCH=1` (fast cores, 12 interleaved launches per
  build). The kernels whose hot code changed: `calls` +4 to +5%, `deep_recursion` +3 to +4%,
  `interp` +3 to +4% (fast cores; on Efficiency cores +1 to +11%, noisy). `threads_lock`'s
  loop has no stack access, so its translation is unchanged; its spread between launches of
  one build is larger than any difference measured (a copy of the same binary read -2% to
  -6% against itself).

**A failing `lock cmpxchg` is a full fence (round 4, task A9; found by the review of round
4's task D0).** On x86 a `lock cmpxchg`, `cmpxchg8b` or `cmpxchg16b` whose comparison fails
still makes a locked read and write ("the destination operand is written back if the
comparison fails"; "the processor never produces a locked read without also producing a
locked write", Intel SDM vol. 2A, CMPXCHG) and so orders every earlier access before every
later one. The JIT emitted a lone `casal`/`caspal` (`JIT/AtomicOps.cpp`), which writes nothing
when the comparison fails: what remains is an acquire load, which orders later accesses
after it but not earlier stores before it, so an earlier store that is not itself a release
(any store with ordering off, vector stores, string stores without string ordering, and
until round 4 stack stores) could be passed by a later load (the Arm text on a failing CAS
was not re-read this round: the official pages need a browser; the reasoning follows the
formal model, where release ordering belongs to the write event, which a failing CAS does not
have). This rested on the chip: the D0 review's native probe saw no store pass a failing
`casal` in about 500 million tries on this M6, and the new litmus tests (`SB+cmpxchg-fail`,
`SB+cmpxchg-fail-line`, `SB+cmpxchg8b-fail`, `SB+cmpxchg16b-fail`, `SB+lock-or0`,
`SB+lock-add0`, `SB-sse+cmpxchg-fail`, `SB-sse+cmpxchg16b-fail`, `SB-sse+lock-or0`) hold with
and without a fence in every mode, so they show nothing about the fence on this machine. A
barrier placed only after the failing `casal` would still not order an earlier non-release
store before the compare-exchange's own read (the review of round 4; `SB+cmpxchg-fail-read`,
`SB-sse+cmpxchg-fail-read`, `SB-stos+cmpxchg-fail-read` observe that read: 0 in 100 million
on this M6 either way). Now, macOS only, the JIT compares the old value with the expected one
(scratch registers for `cmpxchg`, the result registers themselves for `cmpxchg8b`/`16b`; the
flags are untouched) and when they differ executes `dmb ish` and the compare-and-swap once
more, whose result (value, flags, and the store if it succeeds now, an outcome x86 allows as
the instruction is atomic at that moment) is the instruction's. `fexmac_hook_test
cas-fail-fence-code` checks that exact failure path in the translation (it fails on
`macos/v1`, on the earlier fence-after-only form and on a mutant that fences on success).
Cost in a native contended lock (`caslock.c`, user-interactive QoS, 20 rounds, medians): pure
compare-and-swap spinning 0.97 of no fence, test-and-test-and-set 0.71 (the review measured
the fence-after form at 1.02 and 1.04, both intervals including 1). Code-cache port revision 10 on the branch (11 after the round 4 integration). The other locked forms (`xadd`, `xchg`, `lock
add/adc/sub/sbb/or/and/xor/inc/dec/not`, `lock bts/btr/btc`, and the fence idioms `lock or
[m], 0` and `lock add [m], 0`) are LSE atomic memory operations (`ldaddal`, `swpal`,
`ldsetal`, `ldclral`, `ldeoral`), which always write, also when the value does not change, so
they carry both acquire and release and need nothing; `lock neg` is a `casal` loop that ends
only on success. The misaligned and split-lock paths emulate in the fault handler and return
to the instruction after the `casal`, so the new barrier follows them too. The cost is in the
umbrella's round 4 report (task A9).

**x87 stores were not ordered (found in round 2, fixed).** `fst`/`fstp` to memory (32,
64 and 80 bits) went through the x87 stack pass (`x87StackOptimizationPass.cpp`:
`StoreStackMem` became a plain `_StoreMemFPR`, the 80-bit form a plain 8-byte `_StoreMemFPR`
and a 2-byte `_StoreMemGPR`), and `fbstp` and 80-bit stores outside the pass through a
plain split store (`OpcodeDispatcher.cpp`, the `f80Bit` branch), whatever the ordering
settings said. `MP-x87-st` (two `fstp qword`, read by scalar loads) and `MP-x87-st80`
(`fstp tword` data, `fstp qword` flag) showed 4,342 and 139 forbidden outcomes in 3.2
million with `--tso on` on the M4, and the independent review's `MP-x87` (`fld`, `fst`
data, `fstp` flag) 15,900 to 17,255 in about 8 million; the first shape tried, with an x87 load (and its
barrier) between the two stores, showed none. x87 stores now follow `VECTORTSOENABLED`,
as x87 loads already did (x87 values live in vector registers): 4- and 8-byte stores are
vector TSO stores (with `VECTORTSOSPLIT=3` one release store), the 80-bit store an ordered
8-byte store followed by a release store of its upper 2 bytes (x86 promises no atomicity
for it beyond 8 bytes; only its order against other accesses), in both precision modes;
code-cache port revision 5. After the fix the five x87 tests hold with `--tso on` (also
with `X87REDUCEDPRECISION=1` and with `VECTORTSOSPLIT=3`) and still break with `--tso
off` and `--tso scalar` (MP-x87 is reported there). `fist`/`fistp`/`fisttp` (general-register stores) and `fnstcw`/
`fnstsw` were already ordered stores; `fld`/`fild`/`fbld` and `fldcw` ordered loads (the
80-bit load's first part is plain, the barrier after its second part orders both).
The state save and restore instructions `fnstenv`, `fnsave`, `fxsave`, `xsave` (and
`fldenv`, `frstor`, `fxrstor`, `xrstor`) write or read their 14 to 512 bytes with plain
accesses (`OpcodeDispatcher/X87.cpp`, `Vector.cpp`). Since the round 2 review, with vector
ordering (effective state), a barrier comes before a save's stores (`dmb sy`: earlier
stores stay before the area's) and after a restore's loads (`dmb ishld`: the area's loads
stay before later accesses); their own accesses are still not ordered against each other
(x86 does not define that order either). `FEXCoreOrderingSwitchTest litmus --mode on
--stores fxrstor` (Y read by `fxrstor`) showed 37,363 forbidden outcomes in 50 million
reads before, 0 in 200 million after (and 47,057 in 50 million with
`VECTORTSOENABLED=0`, which drops the barrier); `--stores fxsave` showed 0 before and
after on the M4, so that half rests on the architecture (a plain store may pass an earlier
release store).

**String instructions in wider ordered units (`MEMCPYSETTSOWIDE`, round 2 task E2; off by
default).** What one `rep movs`/`rep stos` must guarantee with string ordering on is what
both vendors' manuals guarantee together, because the intended guest runs on AMD hardware
while the port reports GenuineIntel:

- Intel lets the stores of one fast string operation be seen out of order (SDM vol. 3A,
  253668-093US, September 2026, 11.2.4.1: "Stores within a single string operation may be
  executed out of order or be repeated in the case of a fast string operation"; vol. 1,
  253665-093US, 7.3.9.3), but not relative to other stores ("Stores from separate string
  operations ... do not execute out of order", "String operations are not reordered with
  other store operations"; an interrupted operation's completed iterations are visible
  before the handler's stores). It gives loads no such exception ("Reads are not
  reordered with other reads", 11.2.2).
- AMD documents no exception for string stores: "Successive stores from a single
  processor are committed to system memory and visible to other processors in program
  order", with exceptions only for write-combining memory and non-temporal stores
  (APM vol. 2, 24593 rev. 3.38, November 2021, 7.1.2 and 7.2; the newest revision could
  not be fetched: amd.com returns 404 for 24593.pdf as of 27 November 2026). It relaxes
  string loads instead: "Load A cannot read 0 when Load B reads 1. (This rule may be
  violated in the case of loads as part of a string operation, in which one iteration of
  the string reads 0 for Load A while another iteration reads 1 for Load B.)" (7.2).

So neither the stores nor the loads of one string operation may be reordered for a guest
that may rely on either vendor, and the plain-copy-between-barriers relaxation (Intel only)
was not implemented. The option instead keeps every load an acquire (`ldapur`) and every
store a release (`stlur`), as the element loop does, and makes each access cover up to
eight elements: aligned 8-byte units, single-copy atomic, so an observer sees all of a
unit's bytes or none, which is one of the outcomes of the element-by-element sequence.
In Arm's formal model (herdtools7 `aarch64hwreqs.cat`, commit fd0d0aa75e39, the
executable form of Arm ARM B2.3) `[(Exp & R & A) | (Exp & R & Q)]; po; [Exp & M]` orders
each acquire (also RCpc) load before every later access and `[Exp & M]; po; [Exp & W & L]`
orders every earlier access before each release store, which is TSO's load-load,
load-store and store-store order; a release store followed by an RCpc load is not ordered
(only `[Exp & W & L]; po; [Exp & R & A]` is), which is TSO's one relaxation. Details
(`EmitRepStringInPlace` in `MemoryOps.cpp`):

- Taken forward and backward when the elements are aligned to their size (an element is
  never split between two units) and the copy does not read what it wrote (destination
  1 to 64 bytes ahead of the source in the copy's direction: element by element, as
  before). The destination is brought to 8-byte alignment element by element. A source
  at another offset within 8 bytes is read as aligned 8-byte acquire loads in the copy's
  order, each destination word assembled with `extr` from two of them (one loop per
  offset). Within a run each word is read once; at the start of the next run the word
  holding its first byte is read again (the previous read supplied the bytes before it,
  this one the bytes after: each byte is still read once, in order). Loads run at most two
  words (16 bytes) ahead of the stores, a load passing an earlier store to another
  address, which TSO allows.
- Runs of 32-byte chunks within one 4K page of the destination and of the source, as the
  plain chunk path: a fault can only be the run's first access to a page, before any of
  its stores, and rcx/rsi/rdi count whole chunks, so progress at faults and stops is
  exact; the interrupt check follows every run. Fewer than 32 bytes, misaligned elements
  and overlapping copies use the element loop unchanged. With `fs:`/`gs:` the source
  address that counts is base + rsi: its alignment decides between the aligned loop and
  the `extr` loops, and an element misaligned there goes element by element. No barrier is added; nothing changes with string ordering off.
  The option acts only on macOS (the in-place loops exist only there; elsewhere it is
  accepted and does nothing), only with `TSOENABLED` and `MEMCPYSETTSOENABLED`, and only
  on hosts with FEAT_LRCPC2 (`ldapur`/`stlur`); it is in the code-cache key (the
  configuration hash) and on `fexmac`'s option list.

Tests: `fexmac_c_test stop-rep-movs-string-tso` and `stop-rep-movs-string-tso-wide`
(25 runs of 32MB each, stopped part-way thousands of times, every stop exact, memory
x86's result); the fault differential with `--option MEMCPYSETTSOENABLED=1 --option
MEMCPYSETTSOWIDE=1` and new skewed-source and backward-memmove rep cases (1,608 cases,
the same 2 known differences); `FEXCoreOrderingTest --option MEMCPYSETTSOWIDE=1` with
the round 2 string tests: `REP-order-*` (stores of one string seen in order: across a
128-byte line inside one 4K run, across the 16K page, first and last of 20K, forward,
backward, skewed source, `stos` and `movs`), `REP-order-read-*` (loads of one `rep
movsb` in order), `MP-movsb-long-skew`, `MP-std-movsb-long`, `MP-std-stosb-long`,
`MP-stosq-huge` (64K + 8 bytes), `MP-movsb-1`, `MP-flag-movsb-1`, and `--stop-storm`,
which stops every guest thread every 20 to 200 microseconds and resumes it, so string
operations are also ended part-way. `REP-order-within` now has to hold with emulation
on. The `-line` and `-page` tests are required to break with `--tso off` and `--tso
scalar`; with plain loads and stores in the wide loops (a scratch build, not committed)
eight of them break, and with a `dmb ish` before and after every page-bounded run (the
Intel-only relaxation) the six `-line` tests break: the tests tell that relaxation from
what the port promises. Numbers, the scratch-build logs and the measurement commands
are in the round 2 report; the effect on the benchmark is in `docs/macOS-benchmarks.md`
("Candidates").

After review (round 2): `fexmac_c_test rep-string-diff-{off,on,wide}` and the same with
`GUESTMEMORYALIASED` compare about 250,000 `rep movs`/`stos` per translation with an
element-by-element reference on position-dependent data (overlap -80 to +80 bytes both
ways, every element size and skew, counts 0 to 300 and some across pages, `fs:`/`gs:`
bases at every offset), memory and rcx/rsi/rdi. It found a 1.0 defect, now fixed: with
string ordering on, `rep stos{w,d,q}` had no placeholder before its release store, so the
misaligned-access handler, patching an element across 16 bytes, overwrote the loop's
count-zero test, and a later `rep stos` with rcx = 0 there stored until it faulted.
`RV-mono-*` are continuous order tests: one thread writes two words again and again in a
fixed order with rising values, the other looks again and again (or copies them with one
`rep movs`), so two accesses emitted in the wrong order are seen without any reordering
by the hardware (about 150,000 overlapping looks per default run); `RV-order-*-chunk`
(the review's) look at units 0 and 1 of one chunk. `stop-rep-movs*` count only stops that
end a copy part-way. Deliberately wrong translations (`e2-logs/mutants.txt`, scratch
builds, the review's mutation driver), and what catches each: plain loads and stores
(15 ordering tests); word 1 loaded before word 0 (`RV-mono-read-*`); unit 1 stored
before unit 0 (`RV-order-movsb0-chunk`, `RV-mono-movsq-chunk`); `stos` units 1, 0, 2, 3
(`RV-order-stosb-chunk`, `RV-mono-stosq-chunk`, `RV-mono-std-stosq-chunk`); `stos` units 1
to 3 plain stores (`RV-mono-stosq-line`, units either side of a line); plain loads in the
`extr` loop (`RV-mono-read-movsb-skew-line`); no interrupt check after a run
(`stop-rep-movs-string-tso-wide`); the element loop only up to 4 bytes of overlap, the
source alignment ignoring the `fs:` base, no source alignment test (`rep-string-diff-wide`);
runs one chunk past the page backward, runs not bounded by the source page (fault
differential). Not caught, and equivalent on this machine: runs bounded by 8K instead of
4K (faults are 16K-grained here), the element loop only up to 16 bytes of overlap (the
loads run at most 16 bytes ahead), the word holding a chunk's first byte re-read at every
chunk (each byte is still read once, in order). The instruction tests (`unittests/ASM`)
never reach the wide path: their strings are at most 8 elements, below one chunk.

**Round 2, experiment 5: ordering deferred while single-threaded** (`fexmac` option
`TSODEFERRED`, default off; interface 2.1 adds `fexmac_context_mark_memory_shared` and
`fexmac_context_ordering_deferred`). A context translates without ordering emulation
while it has one live guest thread and switches it on for good at the second thread or
when the embedder declares memory shared: every translation is discarded, and no guest
thread runs until each thread that was in code made without ordering has re-entered the
dispatcher (resync, system call or end of run) and cleared its own call/return stack. The
handshake and the argument that no unordered access can follow the second thread's first
instruction are in `macOS-embedding-interface.md` ("Ordering deferred while
single-threaded"). Upstream had a "TSO auto migration" for its Linux layer (2022, removed
upstream in September 2025, `fee9e91c4`); it cleared only the calling thread's lookup
cache and let already compiled unordered code keep running, which this port does not do.
Measured on the M4 under load (other workers' builds, load average 11 to 18), as built
and hardened: `FEXCoreOrderingSwitchTest litmus` (message passing across the switch,
writer in a loop that stays inside one translation) 0 forbidden outcomes in 500 million
reads (5,000 trials) per pattern (`loop`, `call`) at user-interactive and at background
QoS; the same with ordering off 13.8 million of 50 million (`loop`) and 2.0 million
(`call`); deliberately broken switches (`FEXCoreOrderingSwitchTest_hooks`, 1,000 trials):
`no-wait` 2.6 million forbidden (`loop`), `no-discard` 3.2 million (`loop`) and 0.86
million (`call`); `keep-callret` (call/return stacks not cleared) 25 in 1 trial of 6,000
(`call`), so the stale-return hazard is real but this test rarely reaches it. A review by
a second worker found two hangs in the first version (a run marked while entering waited
for itself; a thread marked between its system-call acknowledgement and its callback was
counted while the callback waited) and a lock a fork could inherit; all three fixed,
`deferred-switch-races` hung in 4 of 16 runs before the fix and 0 of 20 after. The
benchmark's `tso_on_deferred` configuration, provisional under load (7.7 of 10 cores busy
with other work, 3 launches): headline 0.89 of Rosetta 2's time against `tso_on` 2.11
and `tso_off` 0.94; `copy_loop` 2.38 (`tso_on` 31.4), `rep_movs` 0.19 (4.95),
`matmul_f32x4` 1.24 (6.38), `fft` 1.01 (4.01), `nbody` 1.37 (3.44); thread kernels right.
The switch costs 0.04 to 0.08 ms with 100 translated blocks, 1.7 to 2.3 ms with 10,000,
37 to 51 ms with 100,000, then each block is translated again on first use. It helps
single-threaded programs and phases (tools, tests, loaders, start-up); a game, which is
multi-threaded from the start, gains nothing. Known limit: an embedder whose own host
threads (or another process) touch guest memory while a guest thread runs must call
`fexmac_context_mark_memory_shared` first; the library cannot detect it. Experiment 6
(memory declared private to one thread) is recorded, not implemented, in the same
section of the embedding document.

The default run (`FEXCoreOrderingTest`, emulation on, 3.2 million tries per litmus test)
takes about 15 seconds, of which the counting tests are about 10: every locked operation
on a misaligned operand is a fault. `--tso off` and `--tso scalar` take the same. All three run
in the Mac job. The hosted Mac is a virtual machine on Apple silicon with three
processors: the checks that must hold are meaningful there (one pair at a time), but
whether the weak outcomes appear depends on the host, so there a test that should break
and does not only warns; a test that must hold and breaks, a stall, a crash, BROKEN or NOT
RACING fail the job. Only a physical Mac has shown the table above.

Found by it and fixed:

- **Lost wake-up in the core's reader-writer lock** (`WritePriorityMutex`, used for the
  code invalidation lock). On macOS readers and writers wait on the same word with
  `os_sync_wait_on_address`, which, unlike Linux futex bitsets, cannot wake only writers.
  A writer hand-off woke one waiter, which could be a reader; the reader went back to
  sleep and the writer never woke. Threads that started translating together hung about
  once in 300 to 1,500 runs of eight threads. A writer hand-off now wakes all waiters.
  `FEXCoreMutexWakeTest` checks six queueing orders, each step waiting until the thread
  is blocked in the kernel (its Mach run state), not for a fixed time. With the old
  header two of them hang every time: a writer owns while a reader then a writer queue
  (write-to-write hand-off), and a reader owns while a writer then a reader queue and a
  spurious wake moves the writer behind the reader (read-to-write hand-off); the other
  four pass with either header. 20,000 eight-thread starts ran clean after the fix.
- **Lost updates from locked operations on an operand that crosses 16 bytes.** ARM64
  atomics fault there and the core emulates them with two compare-and-swaps. With
  `StrictInProcessSplitLocks` off (upstream's default) concurrent emulations interleave
  and tear, and the update is lost: before the next fix, LOCK-xadd-split* lost between 1
  in 4,000 and 1 in 900 increments in every run. On macOS the setting now defaults to on
  (`FEXCore/Source/CMakeLists.txt`) and `fexmac` always sets it (it is not an option an
  embedder can change; see "Fault handler locks" in `docs/macOS-embedding-interface.md`
  for why taking that lock in the fault handler is safe). It serialises the emulated
  operations within the process; they already cost a fault each and the counting tests
  show no measurable slowdown. With the lock switched off in a scratch build,
  `fexmac_c_test split-locks-concurrent` (operands that change both halves) came out short
  in 3 of 3 runs; with it on it is exact.
- **A locked operation could report an old value it never wrote, or apply itself twice.**
  The emulation wrote the upper half first. If anything changed the lower half before the
  second compare-and-swap (another thread's plain store, such as a spin lock's release or
  a neighbouring field's update), the operation gave up as "torn"; for a read-modify-write
  it then either returned a stale result without completing or, if the bytes next to the
  operand had changed, started again on the half-written value and applied itself to the
  upper half twice; `cmpxchg8b` reported failure while memory held its new value. Fixed on
  macOS in `SplitCAS` (`FEXCore/Source/Utils/ArchHelpers/Arm64.cpp`), which every split
  path now uses (`DoCAS16`, `DoCAS32`, `DoCAS64` and `RunCASPAL`, the last for
  `cmpxchg8b`): the half the operation does not change is compared first, so that a
  failure of the second has written nothing and is retried; when both halves change and
  the second compare-and-swap fails only because the operand's neighbouring bytes
  changed, the lower half is written again with the new neighbouring bytes, completing the
  operation (at most 16 times); and after a real tear the operation is never started
  again on the torn value. The split-lock lock is released and taken again between
  attempts, so that plain stores that keep changing the word make the emulation retry,
  not hold the lock. Evidence: LOCK-xchg-split16 lost an increment in 3 of 10 long runs
  before the first part; `fexmac_c_test split-locks-every-form` (13 forms, with plain
  stores to the neighbouring bytes) gives a wrong result for 7 of the 13 forms in each of
  2 runs with the code before this round and none after; the ordering test's 17 counting
  tests (which add the same neighbour stores from guest code) are exact in every soak.
- **Asynchronous signals while the core held a lock.** A host that owns the fault
  signals runs `fexmac_handle_fault` with its own mask; an asynchronous handler could
  then interrupt the core while it held the split-lock lock or the patch lock (and the
  thread was switched to writing code), and a handler that left by a jump or stopped the
  thread would have left them so. `fexmac_handle_fault` now blocks asynchronous signals
  itself around the core's handling of misaligned accesses. `fexmac_hook_test
  misaligned-blocks-async-signals` checks it deterministically: a test hook sends the
  thread a signal where the core is about to take its locks, and the signal's handler must
  not run before the handling ends; without the blocking it runs inside in 1000 of 1000
  accesses, in 10 of 10 runs. `fexmac_c_test split-locks-signal-storm` is the stress
  version (a real signal storm until 3,000 signals have landed inside fault handling,
  exact totals, no stall), but it rarely catches the missing blocking (the reviewer saw 1
  failure in 7 runs; I saw none in 6): a signal sent to a thread that is running is
  delivered when it next enters the kernel, which for a thread taking faults is mostly at
  the fault, before the core's handling starts, and forcing interrupts (protection
  changes on a spare page, which make the kernel interrupt the process's other running
  threads) did not change that.

Remaining limits of split locked operations, none of them seen in the tests:

1. When an operation changes both halves, there is a moment between its two
   compare-and-swaps when the upper half is new and the lower half old. Any reader can
   see that value: a plain load, or a native atomic on part of the same bytes. x86 makes a
   locked operation atomic for every observer.
2. A natively executed aligned locked operation on part of the same bytes (an atomic
   that lies within one half, so it does not fault) bypasses the split-lock lock, so it
   is not ordered with the emulation: it can land between the two compare-and-swaps.
3. When both halves change and another thread changes the operand's own bytes in the
   lower half (not just neighbouring bytes) between the two compare-and-swaps, the
   operation is torn: the upper half has its new value, the lower half the other
   thread's, and the guest is told the operation failed (`cmpxchg`) or given the old value
   it read. It is not applied again.
4. The lock is per process (one context per process). Memory shared with another process
   is not covered.
5. When both halves change and neighbouring bytes of the lower word keep changing, the
   completion (rewriting the lower half with the new neighbouring bytes) gives up after
   16 attempts: the operation is then torn as in 3, upper half new, lower half old.

Inaccuracies in the previous write-up, corrected: the tests' spin-lock release is a plain
store of a whole qword, across both halves (it changes only the lower one, since the
upper is zero throughout); `--expect weak` does not require LOCK-xchg-split16 to hold (it
is report-only with emulation off, like LOCK-cmpxchg8b-lock); and the 16-bit
dual-compare-and-swap path is the one across a 16-byte boundary (a 16-bit operand that
crosses only an 8-byte boundary uses a single 128-bit compare-and-swap).

**The misaligned back-patch (fixed in round 5, 1a, branch `macos/wp-r5-backpatch`).** An
ordered (TSO) access of 2 to 8 bytes that crosses 16 bytes takes an alignment fault, and
the handler (`HandleUnalignedAccess` in `FEXCore/Source/Utils/ArchHelpers/Arm64.cpp`,
"The misaligned back-patch through a stub") makes it work. Until round 5 it rewrote the
two-instruction pair in place (`nop; stlur` into `dmb ish; stur`, `ldapur; nop` into
`ldur; dmb ld`) while other threads could be running it: cross-modifying code the
architecture does not allow for such pairs, and a thread could run the new plain access
with the old `nop`, one access without its barrier. The Arm ARM limits concurrent
modification and execution to B, BL, NOP, BRK (BKPT in Issue A.a), SVC, HVC and SMC (ISB
in later issues), both before and after the change (quoted from Issue A.a, B2.6.5, by
Linux v4.4 `arch/arm64/kernel/insn.c`; Arm's own pages could not be fetched as text).

Now the only modification is one NOP becoming a B:

- Code generation (macOS): every ordered load has its NOP slot *before* it, as stores
  already had (`TSOSlotBeforeLoad` in `MemoryOps.cpp`): scalar loads and stores of 2, 4
  and 8 bytes (also the stack forms of round 4: push, pop, call, ret, enter, leave), the
  `VECTORTSOSPLIT` forms, and the `rep movs`/`rep stos` element loops (`nop; ldapr; nop;
  stlr`). Same code size as before.
- At the first fault the handler takes the block's lock, allocates 16 bytes in the code
  buffer that holds the site (the lock-free allocator; a buffer is at most 128 MB, so a B
  reaches), writes the stub (load: `ldur; dmb ld; b site+4; udf`; store: `dmb ish; stur;
  b site+4; udf`), synchronises the stub's instruction cache (`sys_icache_invalidate`),
  stores the B into the slot (one 32-bit store), synchronises the slot, and runs the slot
  again. The access instruction itself is never changed: a thread that still fetches the
  NOP runs it, it faults, and the handler sends it to the stub (`return -4` to the B).
  Every state another thread can observe performs the access once and ordered.
- No stub possible (the buffer is full or out of range, or the slot is not a NOP or the
  B to this site's stub): the access is emulated, ordered, in the handler and stepped
  over, every time; the code is never rewritten in place.
- A fault on a stub's access (a protection fault on its later executions) is handled as
  the fault of the site: `fexmac_handle_fault` maps the pc back (verified through the
  site's slot branching to that stub) before its checks, so guest state, rip and the
  fault report are those of the guest instruction (`Source/Embedding/Faults.cpp`).
- Stubs live and die with their code buffer; invalidation, self-modifying code and
  `fexmac_invalidate` leave them as dead code with their blocks. The code cache stores a
  block when it is compiled, before anything runs it (`Core.cpp`, the store comes before
  the lookup mapping), so cached code is never patched; a loaded copy is patched again
  at its first fault. Code-cache port revision 13.

- The copy form (`nop; ldapr Rt; nop; stlr Rt`: the `rep movs` element loop and MemCpy,
  and equally two separate guest instructions that load a register and then store it, such
  as `mov rax, [rsi]; mov [rdi], rax`) gets one fused stub when its load faults: `ldur; dmb
  ish; stur; b site+12` (first review of round 5, D1: half the taken branches of two separate
  stubs). Joining two guest instructions is intended: falling through from the load always
  reaches the store, so the stub does what they do, in order. A fault on its store is
  reported at the store's site, the second guest instruction, with the register loaded, as
  on x86 (`fexmac_review1b_test pair`, fault differential `rvw1b-pair*`). The store's slot
  must be its NOP or the B to that store's own stub (second review, B5).

Tests: `fexmac_backpatch_test` (10 subtests: every patchable form leaves the stub shape and
the ordering-off result; a full code buffer emulates without rewriting; the order of the
steps; eight threads on fresh translations; stop requests and signals in a stub; the
sent-signal decoder at a stub; code-cache copies; a fault on the fused stub's store; which
slots may be fused; eight threads copying through store and fused stubs with nothing
emulated; 6 of the first 7 fail with the patch path of `macos/v1`), `fexmac_review1b_test`
(the second review's probes: a fused stub across two guest instructions, its double store,
mixed and overlapping copies), `macos_fault_diff.py` `stub-*`, `rvw1a-*` and `rvw1b-*` (44
programs that fault inside a stub, including the fused stub's load and store and two-
instruction pairs; 140 cases fail when the pc mapping is removed, 6 when a fused store
fault is reported at the load), and `fexmac_backpatch_test gap`, the
translator-level form of `XModProbe`'s straddle layout: a patcher thread makes the core
patch a loop that a writer and three readers are running, in every round a fresh
translation, with the pair across a 128-byte line (a test-only placement hook), for every
stub family (`--form scalar|movq|split16|split32|stack|rep|copyw|repw`, `--best`; `copyw` and `repw`
make the writer's flag store a fused stub's store); exit status 4
(INCONCLUSIVE) when its threads are starved instead of a failure.

On `macos/v1`'s patch path (the same test with the patch path disabled), 15 minutes per
run, the pair across the line on both sides (the first review found that the store side
of round 5's first runs never straddled: the pair was taken from the slot after the
handler had patched it): store side at user-interactive QoS **68,688 forbidden outcomes in
6,938,623** patch events, on Efficiency cores **15 in 419,096**; load side
user-interactive 0 in 2,872,418, Efficiency cores **9 in 2,545,740**. With the stub, 0 in each:
store 1,052,814 and 704,799, load 2,532,508 and 4,057,883 (and 0 in four earlier
30-minute runs of 1.5 to 34 million). Earlier, 30-minute runs: the load side on Efficiency
cores 32 in 1,516,474; with the pair at its natural offset (not across a line) 0 in
5,412,932. Every stub family's form shows 0 on the branch and breaks with a deliberately
barrier-less stub (`round1-work/r5-logs/1a/forms-summary.txt`: from 15 to 338 million
forbidden per 20 s; the split loads weakly, 26 and 33), and the first review's mutant that
drops the barrier only for the vector-split and string temporaries is now caught by the
`movq`, split and `rep` forms. Other deliberately broken builds: the old rewrite as
fallback, a stub that returns to the access, no pc mapping: each fails a stub test or the
fault differential; patching the slot before the stub's cache is synchronised is caught
only by the step trace (no run can show it).

**Cost (it is not nothing for misaligned-heavy code).** Code with no misaligned ordered
access is unchanged (the same instructions; one NOP moves). One patch event is 3 to 5
microseconds either way. A patched access runs two taken branches more than the old
in-place form; in a tight loop (per access, `fexmac_backpatch_test cost`, 3 alternating rounds with the
`macos/v1` patch path, load average 8 to 10; the second review found that the first table's
`rep` rows came from copies that ran off their mapping and stopped halfway):

| Form (ns per access, patched: `macos/v1` → branch) | fast cores | Efficiency cores |
|---|---|---|
| one patch event | 3.0 → 2.8 µs | 14.7 → 15.1 µs |
| 8-byte load loop | 1.58 → 1.57 | 3.12 → 3.13 |
| 8-byte store loop | 1.57 → 1.57 | 4.25 → 4.22 |
| push + pop (both patched) | 2.73 → 2.69 | 4.18 → 5.21 (1.24x) |
| `movq` load (`VECTORTSOSPLIT=3`) | 1.35 → 1.42 (1.05x) | 2.09 → 3.14 (1.50x) |
| `movq` store | 1.57 → 1.57 | 3.14 → 3.10 |
| `rep movsd`, source and destination misaligned (fused stub) | 1.69 → 1.40 (0.83x) | 3.21 → 4.36 (1.36x) |
| `rep movsd`, only the destination misaligned (store stub) | 1.35 → 1.36 | 2.32 → 4.32 (1.86x) |
| `rep movsd`, only the source misaligned (fused stub, store aligned) | 1.34 → 1.39 | 2.32 → 4.32 (1.86x) |
| `rep stosd` (store stub) | 1.35 → 1.35 | 2.33 → 4.32 (1.86x) |
| `rep movsd`, best full, both misaligned | 1.69 → 1.46 (0.86x) | 3.21 → 4.36 (1.36x) |

On the fast cores a patched access costs what the old in-place form cost, and the fused
copy stub is faster than the old pair of in-place barriers. On the Efficiency cores the two
extra taken branches cost about 1 ns per patched access in these loops: a tight loop of
misaligned accesses there runs up to 1.86 times as slowly as on `macos/v1`; the fused stub
helps only a copy whose source and destination are both misaligned (1.36 instead of about
2 times), not one whose source alone is (it pays the same branches). Misaligned accesses are
common in real x86 code (packed structures, unaligned string operations), so this matters
beyond the benchmark.
The benchmark: see the umbrella's round 5 report, 1a (headline and `rep_movs`, scalar,
everything on and best full, fast and Efficiency cores, with an A/A control).

## Guest program and benchmark (criteria 7 and 8)

**Note for anyone validating against Rosetta 2** (final review of round 4, reproducers
`round1-work/review-r4-final/cx/t2.s` and `t3.s` in the umbrella's working directory):
Rosetta 2 computes a failing `cmpxchg`'s flags as memory minus the accumulator and
zero-extends RAX after a successful 32-bit `cmpxchg`. This port follows the Intel SDM
(accumulator minus memory, as Bochs and QEMU do; the accumulator is not written on
success). Not verified on real x86 hardware. Rosetta 2 is therefore not a reference for
`cmpxchg` flags or for that RAX.

`unittests/macOS/Bench/` holds a benchmark written for the port: 18 kernels (CRC and
hashing, sorting, an interpreter with indirect jumps and calls, a state machine, the
string instructions including overlapping and direction-flag copies, a vector copy,
pointer chasing, scalar and vector matrix multiply, n-body, FFT, x87 `long double`,
64-bit multiply and divide, call/return and deep recursion, and two four-thread kernels
with a spin lock, atomics and message passing). The same C file is built as a
freestanding x86-64 image (static Mach-O at 2TB, no libc), as an x86-64 macOS program for
Rosetta 2 and as an arm64 program. `FEXCoreBench` (`Source/Tools/CoreBench/`,
`fexmac.h` only) loads and runs the image. Method, tables and analysis:
`docs/macOS-benchmarks.md`.

- **Criterion 7, literally: the literal mode.** The guest runs the 16 single-threaded
  kernels and makes exactly one system call, exit, carrying the number of wrong
  checksums and of kernels run; `FEXCoreBench --literal` refuses any other call and
  requires 0 wrong and all 16 run. It passes as built and hardened (quick size, in the
  Mac workflow) and in full size, with the ordering emulation on and off. The **timed
  mode** used for criterion 8 needs a wider private ABI (write, clock, start and join
  threads); it uses no Linux or macOS system call either.
- **Correct results.** Every checksum is bit-exact against Rosetta 2 and native arm64
  (x87 against Rosetta 2: `long double` is 64-bit on arm64), in every launch of every
  configuration measured, quick and full size. The checksums cover every byte the
  kernels write: 58 mutations of the kernels (shorter string instructions, skipped
  elements, lost updates, ...) each change their checksum
  (`Scripts/macos_bench_mutations.py`, in the Mac workflow). Stated exceptions: with the
  ordering emulation off the two thread kernels may be wrong (and the message-passing
  one is); with `X87REDUCEDPRECISION=1` the x87 checksum is a different recorded value.
  No translator bug was found.
- **Criterion 8.** The figures below are generated by `Scripts/macos_bench.py
  --write-docs` from `docs/macOS-benchmarks-results.json`, the same results as the
  tables in `docs/macOS-benchmarks.md`, and say whether they are provisional or final;
  `--check-docs` fails if they, or any figure outside them, do not match that file. The
  like-for-like comparison with Rosetta 2's hardware TSO is all ordering on (`tso_on`);
  ordering off is an upper bound only, not correct for multi-threaded guests. Nearly all
  of the gap to Rosetta 2 is the software emulation of x86 memory ordering, most of it
  the barriers on vector accesses (`docs/macOS-benchmarks.md` explains the mechanisms).
  Blocks compiled and loaded come from `fexmac`'s translation counters; two code-cache
  configurations (cold: a fresh private directory per launch; warm: a filled one) show
  the cache at work on this program (criterion 6).

<!-- bench-summary:begin -->
<!-- Generated by Scripts/macos_bench.py from docs/macOS-benchmarks-results.json; do not edit by hand. -->

**PROVISIONAL** measurement of `FEX-2611-598-g7710938f9`, 2026-11-30T11:08:52-05:00: other processes kept 0.85 cores busy on average (at most 3.99) of the machine's 12; load average 2.23. Provisional numbers show the shape, not final values.

- **Headline** (15 single-threaded integer, memory and floating-point kernels; SMCCHECKS none / the library's default SMCCHECKS (mtrack); guest segments 16K-aligned (no 16K host page holds both code and writable data)), geometric mean of the time relative to Rosetta 2: all ordering on (`tso_on`), like for like with Rosetta 2's hardware TSO **2.14**; scalar ordering only (`tso_scalar`, FEX's defaults) **0.95**; scalar and vector ordering (`tso_vector`) **1.81**; scalar and string-instruction ordering (`tso_memcpy`) **1.13**; all on, multiblock off **2.32**; all on, reduced x87 precision **2.17**; all on, code cache cold **2.15**; all on, code cache warm **2.19**; all on, deferred while single-threaded (`tso_on_deferred`, exact only because these kernels run before the program's second thread) **0.87**; scalar ordering, self-modifying-code detection off (`tso_scalar_smcnone`) **0.95**; scalar ordering, code registered RWX (`tso_scalar_rwx`) **0.95**; scalar ordering, code RWX and an idle second guest thread (`tso_scalar_rwx2`) **0.95**; native arm64 0.73; ordering off 0.87 (an upper bound only: not correct for multi-threaded guests).
- **Slowest against Rosetta 2 with all ordering on** (ratio; in brackets the same kernel with scalar ordering only and with ordering off): `copy_loop` 23.98 (tso_scalar 1.30, tso_off 1.23); `matmul_f32x4` 7.94 (tso_scalar 1.06, tso_off 1.07); `fft` 7.89 (tso_scalar 1.46, tso_off 1.12); `nbody` 4.95 (tso_scalar 1.01, tso_off 1.00); `matmul_f64` 3.31 (tso_scalar 0.90, tso_off 0.91); `rep_movs` 2.39 (tso_scalar 0.18, tso_off 0.18).
- **Vector ordering** (`tso_vector` against `tso_scalar`, ratios to Rosetta 2), kernels it slows by half or more: `copy_loop` 23.31 against 1.30; `matmul_f64` 3.29 against 0.90; `matmul_f32x4` 7.93 against 1.06; `nbody` 4.96 against 1.01; `fft` 7.87 against 1.46.
- **String-instruction ordering** (`tso_memcpy` against `tso_scalar`), kernels it slows by half or more: `rep_movs` 2.30 against 0.18.
- **Multiblock off** (`tso_on_nomb` against `tso_on`), kernels it slows by half or more: `calls` 7.60 against 1.87.
- **x87** (x86-64 builds only): Rosetta 2 436 ms; `tso_on` 0.83 of Rosetta 2's time; `tso_on_x87rp` 0.07 of Rosetta 2's time.
- **Thread kernels**, all ordering on against Rosetta 2 (in no mean): `threads_lock` 0.73 (launch medians 34.7 to 58.4 ms; Rosetta 2 54.6 to 69.0 ms); `threads_mp` 4.14 (launch medians 34.7 to 37.0 ms; Rosetta 2 8.0 to 9.6 ms).
- **Translation and the code cache**: `tso_on` compiles 85 blocks per launch; 591 with multiblock off; a cold-cache launch compiles 83 and loads 2; a warm-cache launch compiles 0 and loads 81. Launch to first kernel result: `tso_on` 0.060 s, `tso_on_cache_cold` 0.060 s, `tso_on_cache_warm` 0.060 s; whole launch: `tso_on` 6.14 s, `tso_on_cache_cold` 6.41 s, `tso_on_cache_warm` 6.41 s.
- **Clock read** (calibrated by the program, subtracted from the times): native-arm64 6 ns, rosetta 15 ns, tso_on 137 ns.
<!-- bench-summary:end -->

- **Rosetta 2 on this Mac** hangs, unkillably, at the launch of an unsigned x86-64
  program; the scripts sign the x86-64 builds, and every launch has a deadline.

The quick mode (checksums, the literal mode and the loader's contract cases), as built and
hardened, and the mutation test run in the Mac workflow; they assert no timing. The
hosted Mac may not have Rosetta 2, in which case the script compares with native arm64
only.

## On-disk code cache

Implemented by copying cached code into the live `MAP_JIT` buffer, using upstream's
per-block `DiskCache`; details in `docs/macOS-code-cache-design.md`. Switched on with
`FEX_DISKCACHE=1` and `FEX_DISKCACHEPATH=<dir>` (default `~/Library/Caches/fex-emu/DiskCache/`); an
embedder calls `Context::FlushDiskCache()` before exiting and can read
`Context::GetTranslationCounters()`.

Added by this port to upstream's cache: keying on the core's Mach-O UUID, CPU model,
enumerated options and the effective TSO emulation state; no caching of blocks with a
custom IR handler or forced-TSO instructions; a checked description per database; an
integrity hash (covering the index's extents too) and full bounds checks on every entry,
including entry points against the block's guest extents and code before the block tail,
before anything reaches executable memory; refusal (never narrowing) of directories and
files not private to the user, including ACL entries that grant write, opened without
following links; the size limit enforced; the index read once and parsed lazily; repair
of a partly written index record before every append; fork support; pruning only of
buckets unused for a week; a default thread implementation for the core's writer thread.
Fixed in the frontend: a RIP-relative displacement followed by another field (3DNow!) was
patched one byte off on load. Fixed in the store path: guest code that changed between
decoding and storing was filed under its new bytes. Details and the trust model:
`docs/macOS-code-cache-design.md`.

Physical Mac (M4), all four modes, 2,296 tests, through the fexmac-based runner, cold
pass then warm pass in one directory with six processes at a time, as built and
hardened: in the warm pass no test that passes compiled a block; the only blocks
compiled (6 per mode) belong to expected failures that stop at code the translator cannot
translate, which is never cached. Loaded 181,174 / 4,743 / 2,630 / 2,630 blocks (jit_1,
jit_500, jit_500_m, jit_500_tso); every result identical to the cold pass and to the run
without the cache; no entry rejected. 59 MB on disk. Also a jit_1 two-pass over `3DNow`,
`TwoByte`, `SelfModifyingCode` and `FEX_bugs` (regression run for the 3DNow! fix).

The runner registers the memory it maps as guest code (`fexmac_memory_map`, read/write/execute), with or
without the cache. Three expected failures (`PrimaryGroup/5_FF_05`, `_03_o64`,
`_03_o64_imm`, which jump to an address cut to 32 bits) therefore now stop with a guest
page fault at that address instead of dying of a host fault while the translator read
unmapped memory; `Known_Failures_macOS` says so. (Since package D's guest fault delivery
the other eight are page-fault stops too; see "Tests".)

Speed: little gained on these tiny tests. Pass times (as built): cold 59 s, warm 19 s;
hardened 53 s and 17 s. Per process, start-up dominates. In jit_1, whose database has
85,000 entries (10.7MB index): before the index was made lazy a warm run cost 8.5 ms
against 3.4 ms uncached (reading the index twice and parsing every entry took about
9 ms); after, 5.8 ms against 2.9 ms; with the fexmac runner on a quieter machine, 2.7 ms
warm and 2.7 ms uncached. The largest test (`FEX_bugs/XeSS_quadratic`, 65,538 blocks in
jit_1) took 72 ms compiling and 79 ms loading. A benefit has to be shown with real
programs (package G).

`Scripts/macos_code_cache_tests.py` (107 checks, as built and hardened): 37 kinds of
damage to the files, 300 randomly damaged caches, re-sealed entries with bad entry
points or tails, bad index records, a record torn by a dying process followed by
appends, seven configuration changes, a database under another configuration's name or
with a different format version or build, custom IR handlers, hardware and forced TSO,
guest code changed between decoding and storing, changed guest bytes at the same
address, the same code at three addresses, eight threads at once, fork with a cold and a
warm cache, the size limit, and the directory, file, ACL and link rules.

Found on the way: on APFS, processes creating the same new file at once can get ENOENT
from `openat(O_CREAT)`; the cache retries such a create briefly.

## Not implemented, by decision or for lack of a macOS method

- **Upstream's whole-section code cache (`FXCC`, `EnableCodeCachingWIP`).** It publishes
  code with `mremap`, which macOS lacks, so its macOS path still stops with an error. It
  is not needed: the per-block disk cache above does the job by copying.
- **Hardware memory ordering.** macOS gives ordinary processes no way to switch on the
  x86-style ordering mode, so FEX's software emulation is used. `prctl` is stubbed to
  report "not supported".
- **Huge-page and core-dump hints.** No macOS equivalent. Both are hints only.
- **CPU index (`getcpu`).** macOS does not expose it. It reports 0, as the Windows build
  does for the node.

## Not brought over from the earlier port

The earlier macOS port this work draws on (`alamshafil/fexcore-darwin`, itself built on
Bachata-S4 and AetherPS4) also carried iOS and Android handling: a double-mapped code
buffer, a buffer-reuse generation counter, and related diagnostics. Those files were left
at upstream and the macOS parts were written by hand.

## Test jobs (exit criterion 10)

Three jobs run the tests automatically. Each shows something the others cannot.

| Job | Where | Trigger | What it can show | What it cannot |
|---|---|---|---|---|
| `macos_core.yml` (this repository) | GitHub's hosted Mac (a virtual machine, Apple silicon) | push to `main` or `macos/**`, manual | the build with the default toolchain, linkage, every test tool, the instruction tests in four modes, the code cache, the benchmark checksums, the sync script | write protection (the VM does not enforce it), the forbidden memory-ordering outcomes with emulation off (warn only), the Metal tiers; tests needing CPU features the VM lacks are skipped (14 instead of 6) |
| `physical_mac.yml` (the private umbrella repository, `jt226ub/Apple-Silicon-Translation-Runtime`) | the physical Mac mini (M4), self-hosted runner `m4-mini` registered to that private repository only, started by hand for supervised runs | push to `physical-mac/**`, manual (FEX ref `main`, `macos/<branch>` or a commit on one of them; quick/full/soak); no schedule until a dedicated runner user exists | everything above as built **and** hardened, with write protection enforced (`JITWriteProbe --expect-enforced`), the ordering test's off/scalar modes as hard requirements, the 1,000-start stress, all four modes of the two-pass cache run, the Xcode 26.5 toolchain, and the umbrella's MetalFX tests (all six, under Metal validation) | Linux; another Mac model |
| `linux_core_arm64.yml` (this repository) | GitHub's hosted `ubuntu-24.04-arm` (Azure Cobalt 100, 4K pages) | push to `main` or `macos/**`, manual | that the port's changes do not break Linux: the `BUILD_FEXCORE_ONLY` build, the whole Linux build, upstream's 64-bit instruction tests through `TestHarnessRunner` and CTest (modes jit_1, jit_500, jit_500_m), upstream's FEXCore, API and emitter unit tests; all also on the upstream base commit, compared test by test | the port's own tools and `fexmac` (Apple-only by design), the TSO mode the Mac runs, anything Mac-specific |

No runner is registered on this public repository, and none may be: a self-hosted runner
on a public repository can be made to run a stranger's code. The physical-Mac workflow
lives in the private repository for that reason and checks this repository out read-only.

**Latest physical-Mac run: full level, `macos/v1` at `3b12faa03`, both toolchains**
(umbrella run 46083556911): every step that ran passed on both legs (corrected in round 2:
this said "every step PASS on both legs"; the Xcode leg's set is below). Soak level: run once in the job, supervised, on 28 November 2026 (run 46154068943, FEX `macos/v1` `7d859d8b3`): every step that ran passed, including the three soaks (on, off, scalar; default-toolchain leg, hardened copy only; the Xcode leg does not soak).
Default toolchain: machine
record, probe enforced, low-memory probe, build, linkage (including the non-Apple compile
check), coverage, smoke, thread, `fexmac_c_test` 80 subtests, `fexmac_hook_test` 24, mutex
wake, ordering on/off/scalar, 1,000 starts, instruction tests 2,265 pass / 15 expected
failures / 6 skips in all four modes both ways, the write-protection SMC run (3 of 3 per
mode, both ways), the fault differential (1,472 cases x 4 modes x 4 ways, 2 known
differences, 0 failures), code cache tests (107), the two-pass cache run in all four
modes, benchmark `--check-docs` and quick run both ways, 58 benchmark mutations caught,
sync script tests, MetalFX 6 of 6 in all three runs, home check; the memory-ordering
soaks were skipped (soak level only). The Xcode 26.5 leg passes the steps it runs (machine
record, build, linkage, smoke, thread, the two library tests, mutex, ordering
on/off/scalar, instruction tests in four modes, home check) with the same counts; it skips
the probe, the low-memory rule, the coverage check, the 1,000 starts, the SMC run, the
fault differential, the code cache tests, the two-pass cache run, the benchmark and its
mutations, the sync script tests, MetalFX and the soaks. Every run and its details:
the umbrella's `docs/testing/physical-mac-job-report.md`.

**The first full-level run** (on `e513ada49`; the Xcode leg passed every step it ran) found two
code cache faults in the default leg, both reproduced by hand outside the job, fixed in
package F:

1. `macos_code_cache_tests.py`, "six processes rotating one database, 72 runs": every
   answer right, but four generations left on disk where at most three may be (for
   example `-1`, `-2`, `-45`, `-46`), 2 of 8 runs by hand on `e513ada49`. Cause: the
   bucket was listed through a duplicate of its descriptor, which shares the read
   position, so every listing after a process's first saw nothing; a process retrying
   its open started again from generation 0, and rotations never saw what others had
   started. Fixed (each listing rewinds), and the cleanup now converges whatever the
   gaps: every open and rotation removes stale generations (older than N - 1), at most 16
   per call, each only under both of its locks; the test now checks that one more open
   after the storm leaves exactly N - 1 and N, and a new test plants 31 stale generations
   with gaps and one held locked. 16 of 16 script runs pass (8 as built, 8 hardened).
2. `--cache-passes 2` in all four modes: `FEX_bugs/XeSS_quadratic` in jit_1 (65,538
   one-instruction blocks) timed out (60 s) in the cold pass. Cause: the writer stored
   entry by entry (two `flock`s, five `fstat`s, seven `pwrite`s each, about 15 µs alone),
   so processes writing one database handed the lock to each other 65,538 times, the
   low-priority writer was starved on a busy machine, and the exit flush waited for all
   of it: six copies of the test into one database next to ten CPU-bound processes took
   139 s each (0.1 s without the cache). Now the writer appends in batches (one lock and
   one write per file per batch) and runs at the waiting thread's priority while a flush
   waits: the same six copies take 0.4 to 0.6 s (0.15 s without the cache), the test
   alone 0.33 s cold instead of 1.1 s. The four-mode two-pass run at the script's default
   parallelism passes cold and warm, 5 of 5 runs (cold pass 40 to 58 s). A new cache-script check runs six processes each
   cold-compiling 60,000 different blocks into one database on a busy machine and
   requires at most twice the time without the cache plus 2 s: 2.2 to 6.3 s against 1.6
   to 5.1 s (per-entry stores: 71 s against 2.4 s).

**Hosted Mac job changes (package I).** The instruction-test steps now also fail on
an expected failure that now passes (the script itself exits 0 for that); the old
diagnosis step, which ran `lldb` and `sample` on three tests that pass since the
scratch-buffer restart, is replaced by printing the unexpected rows of `results.tsv` when
a step failed. No step uses `continue-on-error`; the memory-ordering off/scalar runs still
only warn on the virtual machine when a forbidden outcome is not seen (documented in the
step), and fail on anything else. Run time about 12 minutes.

**Linux arm64.** On the port (with the fix below) and on its upstream base
(`a92baf073`): instruction tests 2,285 raw passes, 1 known failure
(`FEX_bugs/32bit_syscall`), 6 disabled by upstream's lists, in each of the three modes,
CTest 6,876 of 6,876 as upstream's lists expect; unit tests 355 of 355 (the four
`FutexSpin-Timed` tests, 8, 16, 32 and 64 bit, are left out: they time wall-clock waits
and failed at random on the upstream base too on these shared machines). An empty
comparison cannot pass: CTest runs with `--no-tests=error`, and the compare script fails
on an empty table, a missing mode or different row counts on the two sides. Port against base: 0 tests differ. The
core-only build and the full build have no warnings.

Linux against the Mac (`Scripts/macos_linux_asm_compare.py`, modes jit_1, jit_500,
jit_500_m): no test passes on one and fails on the other, apart from the 11 tests in
`Known_Failures_macOS` (fixed low addresses) and tests the Mac runner skips: 4 that need
memory below 4GB, `SecondaryModRM/Reg_7_1` (Linux system calls), and 5 for CPU features
the guest CPUID does not report (`VEX/sha512`, `avx_vnni_int8`, `avx_vnni_int16`,
`vpmadd52huq`, `vpmadd52luq`). Those 5 pass on Linux, where upstream's runner does not
check CPUID; the Mac runner could run them too (not changed here).

**Linux regression found and fixed.** `FEX_bugs/CodeBufferOverflow` failed in the
multiblock mode on Linux and passed on the upstream base. The macOS change to
`PooledAllocatorVirtualWithGuard` (`ThreadPoolAllocator.h`: a host-page guard placed
after the requested size, because 16K pages could swallow the whole buffer) was not
guarded, so on Linux the guard page moved one page past `JITGuardPage`, the address the
JIT and Linux's signal handler use to recognise a full scratch buffer; a full buffer then
crashed instead of restarting the translation. Upstream's layout is now kept on Linux,
macOS's unchanged.

**Second Linux break, found the same way.** After package D landed (`9c9ea7ecc`), FEXCore
no longer compiled on Linux: `DEF_OP(MemCpySrcBase)` in `JIT/MemoryOps.cpp` called
`EmitRepStringInPlace`, which is declared and defined for macOS only (the Linux job on
`macos/v1` went red, run 46076606725). The op is emitted on macOS only; on other hosts its
handler body is now a stop with a message. Linux green again with the fix.

Upstream's own workflows (`ccpp.yml`, `glibc_fault.yml`, `hostrunner.yml`,
`instcountci.yml`, `mingw_build.yml`, `steamrt4.yml`, `vixl_simulator.yml`,
`wine_dll_artifacts.yml`, `pr-code-format.yml`) trigger on pushes and pull requests to
`main` and target upstream's self-hosted runners. With the port on this fork's `main`
they would start on every push, wait for runners that do not exist here and fail, and a
self-hosted label must never be matchable from this public fork. Every job in them
therefore carries `if: github.repository == 'FEX-Emu/FEX'` (upstream's
`pr-code-format.yml` already did), so on this fork they are skipped. This is a port
change in upstream's files; expect it in merge conflicts on a sync
(`docs/macOS-upstream-sync.md` says how to check it). None of them has run on this fork
so far (only the two port workflows are registered).

**Instruction-test floor.** `Scripts/macos_asm_floor.txt` holds the minimum counts (2,296
tests found; 2,265 passes per mode on a physical Mac, 2,257 on the hosted VM) and
`Scripts/macos_asm_check.py` checks a `macos_asm_tests.py` log against it, also failing on
unprepared tests, a mode that ran nothing and expected failures that now pass. The hosted
Mac job and the physical-Mac job both use it; raise the floor when tests are added or
fixed. All actions in this repository's workflows are pinned to full commits.

**Repository settings the owner should apply** (not changed by any package):

- Settings, Actions, General: require approval for workflow runs from all outside
  contributors (not only first-time ones), so a fork's pull request cannot start a job
  unasked.
- Allow only actions created by GitHub (and require them pinned to a full commit), since
  the workflows use nothing else.
- Never register a self-hosted runner on this public repository; the physical-Mac job
  lives in the private umbrella repository and only reads this one.
- Optionally also disable upstream's own workflows on this fork (Actions, select the
  workflow, Disable workflow). Their jobs are already skipped by the repository guard
  above; disabling them as well keeps them out of the Actions list.

## Tests

Where each test runs and its result on the last full check (all on `macos/v1` at
`3b12faa03`): **hosted Mac** is this repository's `macos_core.yml` on GitHub's virtual Mac
(run 46083525991; it ran on every push to `main` or `macos/**` until the fork's Actions were turned off); **physical Mac** is the
umbrella repository's `physical_mac.yml` on the M4 at full level (run 46083556911, started
by push or by hand, not on every push; every step that ran passed; Soak level: run once in the job, supervised, on 28 November 2026 (run 46154068943, FEX `macos/v1` `7d859d8b3`): every step that ran passed, including the three soaks (on, off, scalar; default-toolchain leg, hardened copy only; the Xcode leg does not soak).), "both" meaning as built and as signed for the
hardened runtime, on the default toolchain and, only where marked "also Xcode leg", the Xcode 26.5 leg;
**Linux** is this repository's `linux_core_arm64.yml` (run 46083526078; it ran on every push
to `main` or `macos/**` until the fork's Actions were turned off). The port's own tools and `fexmac` are Apple-only by design and are
not built on Linux.

| Test | What it does | Hosted Mac | Physical Mac (M4) |
|---|---|---|---|
| `FEXCoreSmokeTest` | Translates and runs a 23-byte loop, as built and under the hardened runtime | pass, both | pass, both; also Xcode leg |
| `FEXCoreThreadTest` | Eight host threads share a context, each summing a different count in a long guest loop | pass | pass, both; also Xcode leg |
| `FEXCoreCacheTest` | Eight threads run a chain of 200 blocks at once, with the code cache on; checks results that depend on every constant and on the code's address, and the cache counters | pass, cold then warm | pass, both, cold then warm; 150 of 150 hand runs after the mutex fix (hung about one run in 30 before it) |
| `Scripts/macos_code_cache_tests.py` | Damaged, mismatched and moved caches, fuzzing, threads, fork (with and without the fexmac calls), stalled lock holders, superseded entries, generations and size limits, six processes rotating at once (then exactly N - 1 and N after one open), stale generations with gaps and a locked one, six processes each storing 60,000 blocks into one database on a busy machine within twice the time without the cache, a planted generation name, cache states, directory rules (see above) | 107 of 107 | 107 of 107, both; 126 of 126 at the round 5 integration (cache port revision 18) |
| `Scripts/macos_asm_tests.py --cache-dir DIR --cache-passes 2` | The instruction tests cold then warm; fails if a warm result differs, a finished warm run compiled anything, or an entry was rejected | pass (two modes and the jit_1 subset) | pass, all four modes and the jit_1 subset, both |
| `FEXCoreASMTestRunner` with `Scripts/macos_asm_tests.py`, checked by `Scripts/macos_asm_check.py` against `Scripts/macos_asm_floor.txt` | Upstream's 2,292 assembly instruction tests plus the port's four in `unittests/macOS/ASM`, in four modes | 2,257 pass, 15 expected failures, 14 skips in each mode (the VM lacks CPU features), 0 unexpected | 2,265 pass, 15 expected failures, 6 skips in each mode, 0 unexpected, both; also Xcode leg |
| `Scripts/macos_asm_tests.py --smc mtrack` on `SelfModifyingCode/` | The self-modifying-code tests with detection by write protection (package D) | pass, 3 of 3 per mode | pass, 3 of 3 per mode, both |
| `Scripts/macos_fault_diff.py` with `fexmac_fault_diff` | Differential test of guest-fault delivery: 368 programs at 1.0, 709 since the round 4 integration, 789 since the round 5 integration (36 with a fault right after an instruction that saves an undo record; 44 that fault inside a back-patch stub), each also with three flag preludes (1,472, then 2,836, now 3,156 cases), in 4 modes and 4 ways including a get/set-state round trip; the known differences are in `fault_diff_known.txt` (8 since the final review of round 4) | pass | pass, both, 0 failures (3,156 x 4 x 4 at the round 5 integration; with string ordering the 248 `rv` cases, with best full the 136 `stub` cases, 0 failures) |
| `FEXCoreOrderingTest` | Multi-thread x86 memory-ordering litmus tests and misaligned locked-operation counts, in three emulation modes; see "x86 memory ordering between threads" | pass; with emulation off or scalar, a forbidden outcome that does not appear only warns | pass, both, in each mode, the forbidden outcomes required with emulation off and scalar; 1,000 starts; also Xcode leg. The `--soak` figures in that section were measured by hand. Soak level: run once in the job, supervised, on 28 November 2026 (run 46154068943, FEX `macos/v1` `7d859d8b3`): every step that ran passed, including the three soaks (on, off, scalar; default-toolchain leg, hardened copy only; the Xcode leg does not soak). |
| `FEXCoreMutexWakeTest` | The core's reader-writer lock never loses a wake-up, in six queueing orders | pass | pass, both; also Xcode leg; with the bug restored, two orders hang (by hand) |
| `fexmac_c_test` | A C program using only `fexmac.h`, linked as an outside project would be: 80 subtests (listed in `docs/macOS-embedding-interface.md`) covering large blocks (every size across the first scratch-buffer overflow, 8 threads translating large blocks at once), system calls (prefixed, restarted), stops (also inside long `rep` loops), state, guest memory registration, guest faults, self-modifying-code detection, invalidation (also from 8 threads at once), misaligned atomics with each signal-handler arrangement, call/return stack overflow and underflow, guest accesses to protected pages, chained handlers (one that leaves with siglongjmp, over 306 stack layouts; one that faults itself, which must end the process quickly; one that returns without fixing the fault) and sent signals, garbage struct sizes, lifetime races, cached translations and code ranges, split locked operations from 8 threads in every emulated form, also with plain stores to neighbouring bytes and under a signal storm (exact results), and error paths. Round 2 adds the `deferred-*` subtests (`TSODEFERRED`), `vector-tso-forms` and `vector-tso-page-faults` (`VECTORTSOSPLIT`, `TSOBARRIERMERGE`) and the `rep-*` string differential (`MEMCPYSETTSOWIDE`, `GUESTMEMORYALIASED`): 99 in all after the round 2 integration, 99 of 99 in 5 runs as built and 5 hardened on the M4 (the columns are the 1.0 runs) | 80 of 80, both | 80 of 80, both; also Xcode leg |
| `fexmac_hook_test` | The same library built with test hooks (the separate `fexmac_testing` build, never in production artefacts), 24 subtests: asynchronous signals held off while the core handles a misaligned access, translations overflowing the scratch buffer 0 to 5 times run correctly, translations moving through three code buffers (also from the code cache), a block ending exactly on a code buffer's last byte, 5,014 random-size blocks across six buffers, a first code buffer that cannot be made fails thread creation cleanly and a later one ends the process with an accurate message, a guest store into a code buffer's guard page is a guest fault, a block that never fits stops cleanly at its start and the thread stays usable, each code buffer ends in an inaccessible page, a write past the end of a code buffer dies with a message (also with a host handler chained), guest and callback accesses to guard pages are not claimed, the scratch-buffer guard is disarmed after each translation, a log callback cannot re-enter the library, a fault inside the handler crashes with a message instead of hanging, the log callback is never called from a signal handler, a failed create leaves no log hook, invalidation leaves fault signals unblocked. Round 2 adds `host-features-rcpc`, `vector-split16-testing-only` and 10 `deferred-*` subtests (the core's effective ordering flags, acknowledgement counts, a deliberately broken switch; 36 in all after the integration: 36 of 36 in 5 runs as built and 5 hardened on the M4) | 24 of 24, both | 24 of 24, both; also Xcode leg |
| `fexmac_hostcall_test`, `fexmac_hostcall_hook_test`, `fexmac_review_test` | Round 4, task B (fexmac 2.3): host-call points, guest calls, nesting, unwinding detection, and the G0 subtests recording what host `mprotect`/`mmap`/`munmap` on registered memory does today (listed in `docs/macOS-embedding-interface.md`, "Host calls and guest calls"); 40 mutants each caught (`r4-logs/B/mutants` in the round 4 working directory); `fexmac_review_test`, the independent reviewer's 21 subtests | not run | M6 (round 4): 42 of 42, 46 of 46 and 21 of 21, both; at the round 4 integration (`hc-misaligned-stack` added) 41, 45 and 21, both; round 5 integration (`00593d0b7`): 50, 62 and 21, both; also both Xcode legs |
| `fexmac_registry_test`, `fexmac_registry_hook_test`, `fexmac_registry_tables_test` (round 5) | The host-call registry's lock-free read path: `rs-churn` (guest threads calling cells while points and ranges are registered and removed), `rs-memory-churn` (the same beside every kind of guest memory change on the same pages, round 5 integration), `rs-wide`, `rs-cache-2page`; with the hooks, readers paused inside the lock-free search; the page filter and site table against a model | not run there | round 5 integration (`00593d0b7`): 4, 7 and pass, both; also both Xcode legs |
| `fexmac_allocator_test` (round 5 gate) | The core allocator (rpmalloc) as the build compiles it (the patched copy, see "Found by the round 5 gate"), white box: its source is part of the test. `released-heap-owner` (a heap given back at thread exit through the library's `thread_local` path must not keep the dead thread's id), `recycled-id-not-owner` (a new thread that receives the dead thread's id, retried up to 256 creations and a failure if it never comes, must not pass the owner test for the dead thread's pages and must free through the deferred path), `free-after-own-finalize` (a thread freeing its own block after its heap was given back must take the deferred path), `release-racing-adoption` (a thread taking a heap over the moment it is queued keeps its id as the owner; `ALLOC_ADOPT_ROUNDS`, default 200), `recycled-id-stress` (a thread with the recycled id frees the dead thread's blocks while another thread takes its heap over; `ALLOC_STRESS_ROUNDS`, default 300) | not run there | round 5 gate (`macos/wp-r5-tsan`): 5 of 5, built and hardened; before the patch `released-heap-owner`, `recycled-id-not-owner` and `free-after-own-finalize` failed in 10 of 10 runs and the stress crashed in 1 of 20; `release-racing-adoption` fails on a clear moved after the queueing (10 of 10) |
| `fexmac_memory_test`, `fexmac_memory_hook_test` (round 5, 1b: fexmac 2.4) | Guest memory changed outside the library: announced changes (`fexmac_memory_changed`, `_wait`) from the same thread, another thread and a signal handler, with and without MULTIBLOCK and with `TSODEFERRED`; an embedder's write-watch (`fexmac_memory_limit`) seeing every kind of guest write once, with both handler arrangements and three handlers chained; the limit honoured by every protection change of the library; the code cache, host-call points and a mixed page under a change; a stress of guest threads rewriting code while host threads and signal handlers announce and limit; the cases without an announcement; the protection-ownership race made deterministic with the test hooks (listed in `docs/macOS-embedding-interface.md`, "Guest memory changed outside the library"). 22 mutants: 21 caught (two of them only in some stress runs: 1 and 5 of 10), one not by design (the cache's lookup key alone ignoring the bytes; its full-bytes hash still rejects the entry) (round 5 working directory, `r5-logs/1b/mutants/final`) | not run | round 5 integration (`00593d0b7`), both, also both Xcode legs: `fexmac_memory_test` 46 (with the integration's `mc-host-call-*` and `mc-undo-*`), `_hook_test` 24, `_review_test` 23, `_review2_test` 26, `_review3_test` 17, `_review4_test` 28, `_review4_hook_test` 2, `_review5_test` 23, `_review5_hook_test` 7, `_ownership_test` 2, `_ownership_churn_test` 1. Before: each review finding's test failed before its fix (`r5-logs/1b/before`, the mutants in `r5-logs/1b/mutants/` and `pass5/mutants/`); under ThreadSanitizer 0 reports for `mc-stress` and the hook test |
| `fexmac_library_test` (round 4) | The round 4 library tests, linked like `fexmac_c_test`: floating-point mode at the boundary (`fp-*`), logical CPU count (`cpu-count-*`), protections after destroy and unmap, the code cache across binaries (`cache-identity-*`, with four helper embedders), code on mixed host pages (`mixed-page-*`), sent signals and chained handlers (`sent-*`; the round 5 gate adds the `sent-segv-*` storms: 2,000 signals sent during faults the kernel resolves, during the library's own fault handling, and during real faults, with exact accounting); listed in `docs/macOS-embedding-interface.md`, "Round 4 tests" | not run there | 30 of 30, both, on the M6 (the dylib subtest as built only) (`macos/wp-r4-library`); 32 of 32 at the round 4 integration (`mixed-page-stack-*` added); not yet in the physical-Mac job |
| `fexmac_sent_review_test` (round 5 gate) | Signals sent to threads running guest code, with the test hooks. From the two reviews of the sent-signal change: nested arrivals inside the library's handling, one answer however often a signal is looked at, repeated first touches of one address (counting, ignored, way 2), embedder limits, thread start and exit, safe points, a SIGBUS storm over the handler's own work, a real SIGSEGV racing another thread's mmap/munmap with accessible and inaccessible mappings (`rv-toggle`, `rv-toggle-none`), the main thread's stack guard (with and without a handler). From the two re-reviews: a guest write into the shared region's unused space (`rr-shared-region-*`), a way-2 handler that keeps and refills its siginfo (`rr-way2-*`, `way2-kept-identical-repeat`), more than 16 merged signals inside one handling (`rv-nested-cap`, `nested-sigbus-many-pages`), a persistent SIGBUS inside the handling (`nested-sigbus-persistent`: not deferred once, the process ends). From the third reviews: a thread with nothing readable above its stack and registers that look like a handler call (`frame-unreadable-above-stack`, `-way2`), a real fault under a lookalike frame in both ways (`frame-lookalike-fault-way1`, `-way2`), sparse and dense SIGBUS over one re-touched page with SIGBUS ignored (`rr-gone-row-ignored`, `gone-row-dense-ignored`), a MAP_JIT write under write protection (`host-jit-write-sigbus-ignored`), the translator's read of guest code that works again by the time its fault is handled (`guarded-read-of-guest-code`). Signals that coincide with real faults (`co-*`, 14 subtests: SIGBUS, SIGSEGV and SIGINT sent during unmapped, null, PROT_NONE, stack-tagged, shared-region and stack-guard faults, counted per signal number, and with both signals ignored). A SIGBUS nobody claims with SIGBUS ignored (`host-*`: merges with first touches in host code, a read past the end of a file, an inaccessible page). The rule on fabricated signal frames (`shape-rule`, `shape-rule-trampoline`; `sent-rule-access-forms`: every access form the translator emits) and one decision per delivery (`sent-decision-once-way1`, `-way2`, `decision-once-handling-way1`) | not run there | round 5 gate (`macos/wp-r5-tsan`): 59 of 59, built and hardened |
| `fexmac_library_hook_test` (round 4) | With the test hooks: a code buffer whose guard mapping the kernel refuses (first buffer: clean error, buffer freed; later: the process stops with the reason), thread creation racing code buffer replacement (shows the race only under ThreadSanitizer) | not run there | 4 of 4, both, on the M6 (one feeds MOPS and DC ZVA encodings to the decoder: never executed); not yet in the job |
| `fexmac_backpatch_test` (round 5, 1a) | With the test hooks: the misaligned back-patch through a stub. Subtests (each in a child): every patchable form (scalar 2/4/8-byte loads and stores, sign-extending loads, push/pop/call/ret, `VECTORTSOSPLIT`, `rep movs`/`stos` elements, `MEMCPYSETTSOWIDE`, best full) leaves the stub shape with the ordering-off result; a full code buffer emulates without rewriting; the order of the steps of making a stub; eight threads on fresh translations; stop requests and signals in a stub; the sent-signal decoder at a stub; code-cache copies patched anew; a fault on the fused copy stub's store. `gap --side load\|store [--form ...] [--best] [--qos background]`: the translator-level straddle test (a writer, three readers and a patcher; must show 0 forbidden with ordering on; exit 4 when starved). `cost`: one patch event and each form's loop through the stub | not run there | round 5 integration (`00593d0b7`): 14 of 14 (with the integration's `ix-stub-*`); 18 of 18 at `44d10594f` with the merged review's `rv-stub-*`, both, `fexmac_review1b_test pair`, `dblstore-mis`, `overlap`, and the gap test 30 s per side, both; every gap form 5 s, built; also both Xcode legs (in the job patch's `backpatch` step) |
| `Scripts/macos_cache_nospace_tests.py` (round 4) | The code cache on a small disk image filled before each write path (new database, append, rotation, a several-megabyte batch): right answers, drops counted, nothing damaged, recovery once there is space | not run there | 22 of 22 on the M6; not yet in the job |
| `FEXCoreBench` with `Scripts/macos_bench.py --quick` | The freestanding x86-64 benchmark, as built and hardened: the literal mode (no system call but exit) natively and under FEX; the loader's contract (9 cases of a guest breaking it); the timed mode (18 kernels, 4 guest threads) in four translator configurations, every checksum matching the recorded value and the native arm64 build (and Rosetta 2's where present), with the stated exceptions for ordering off and reduced x87 precision. Asserts no timing | pass, both | pass, both, after `--check-docs` |
| `Scripts/macos_bench_mutations.py` | 58 mutations of the benchmark kernels, each of which must change its kernel's checksum (native arm64; x86-64-only ones under Rosetta 2) | 58 of 58 caught | 58 of 58 caught |
| `JITWriteProbe` | Reports how the machine treats executable memory, including writes and switches from a fault handler, instruction-cache flushing and the ways of placing a guard page after `MAP_JIT` memory | report only | see the facts above |
| `JITWriteProbe --expect-enforced` | The same, but exits 1 unless every asserted case gives the result the port relies on with write protection enforced, or if a fault-handler case's handler never ran | not run: the hosted Mac does not enforce, so it would fail | pass, both |
| `Scripts/macos_check_linkage.sh` | Fails if the core or a test tool links anything but `libSystem` and `libc++`, if one of them is missing, or if the bundled `fmt` was not compiled. Homebrew's `fmt` is installed first. `otool` shows only that no fmt dylib is linked; the `build.ninja` check covers a static one | pass | pass; also Xcode leg |
| `Scripts/macos_check_nonapple.sh` | Compiles the non-Apple side of the core files the port changes (their `__APPLE__` blocks removed) with `-fsyntax-only`, on the Mac; a quick check, not a Linux build | pass | pass (in the linkage step) |
| `Scripts/macos_sync_upstream_test.sh` | 32 offline tests of the upstream sync script (never-push hardening, refusals, dry run, merge, conflict, a local `main` that differs from upstream) | pass (31 tests at `3b12faa03`; the 32nd was added for the merge into `main` and passes locally) | pass (31 tests at `3b12faa03`) |
| Low-memory probe | Shows that a program with a small page-zero reservation is killed | report only | same as hosted (page zero shrunk: exit 137) |

On Linux (`linux_core_arm64.yml`): the `BUILD_FEXCORE_ONLY` build and the whole ordinary
Linux build, with no warnings; upstream's 64-bit instruction tests through CTest (6,876
of 6,876 as upstream's lists expect, modes jit_1, jit_500, jit_500_m); upstream's unit
tests (355 of 355, the four timed `FutexSpin` tests left out); all of it also on the
upstream base commit, and port against base: 0 tests differ. Details under "Test jobs"
above. `Scripts/macos_linux_asm_compare.py` makes the port-against-base comparison in the
job; the Linux-against-Mac comparison under "Test jobs" was made with it by hand.

The instruction tests, per mode, on the most recent physical-Mac run (as built and
hardened, the same in all four modes). There are 2,296: upstream's 2,292 and the port's
four in `unittests/macOS/ASM` (named `Test_macOS/...`): `syscall_time`, `ud2`, `mov_fs`
and `tf_int80`. They live outside `unittests/ASM` because upstream's CMake collects
every `.asm` under that directory into its Linux tests; nothing of the port's runs there.
`asm-out/results.tsv` lists every test in every mode, including those not run, with the
reason; the script also prints each skip with its reason.

| Outcome | Count |
|---|---|
| Pass | 2,265 |
| Skipped by the runner | 6 |
| Skipped by upstream's own lists | 6 |
| Skipped because the test reaches low memory through a 32-bit operand | 4 |
| Expected failures: 11 guest page-fault stops and 1 unsupported-instruction stop (`32bit_syscall`) | 12 |
| Port tests whose correct result is a stop (`ud2`, `mov_fs`, `tf_int80`) | 3 |

The script counts the last two rows together as 15 expected failures, all of kind "fail"
(each a checked stop; since package D none is a crash).

Before package B, on the merged base (the fexmac runner), the counts were pass 2,255,
runner skips 8, low-memory skips 5 and 18 expected failures (12 crash, 6 fail). Nine
tests now pass: `FEX_bugs/cmpxchg8b`, `FEX_bugs/cmpxchg16b`, `TwoByte/0F_8B_16`,
`FEX_bugs/o16_leave`, `FEX_bugs/SIBScaleTranspose` (the move of the tests' memory had
broken their expected values, now moved too), `TwoByte/0F_02` (the runner now answers the
system call through the fexmac callback and resumes), `Secondary/09_XX_06` and `09_XX_07`
(RDRAND and RDSEED, through FEX's software generator) and `Primary/Primary_CF` (a
`mov esp, <address>` is now written as `mov rsp`). None of the remaining failures is a
translator or port fault.

**Expected failures are checked by outcome, not only by name.** Each entry in
`Known_Failures_macOS` states how the test must fail: `crash fault=<address>
signal=SIGSEGV|SIGBUS where=host|translated` (`fault=` is required), or a stop,
`guest-fault` or `unsupported-instruction`, with `signal=`, `trap=`, `si_code=` and
`at=<rip>`. A listed test that fails any other way (a wrong value, a timeout, a crash at
another address, in other code or with another signal, a different stop) is reported as
unexpected and fails the run; this was checked by changing one entry's address and
another's trap number, which both became unexpected failures. The evidence is in the
runner's output, kept in results.tsv. The runner owns SIGSEGV and SIGBUS (way 2 in
`fexmac.h`): each fault goes to `fexmac_handle_fault` first, and one the library does not
claim is printed as `runner: unclaimed SIGSEGV at address <a>, pc <p> in host|translated
code (ESR class <c>, fault status <s>)` before the process dies of the original signal.
"Host code" means the pc is in the `__TEXT` of an image loaded at startup (the runner,
with the core and the library linked in, or a system library); anything else is
translated code. A run that stops prints `Stopped: ... reason <n> signal <n> trap <n>
si_code <n> at <rip> ...`. (The runner used to chain its handler behind the library's;
that relied on changing the process-wide action from inside the library's chain, and the
library's contract does not say what happens when a previous handler returns without
resolving a fault: its handler returns too and the instruction faults again forever.)

**What `TwoByte/0F_02` and `macOS/syscall_time` prove.** The runner answers Linux `time`
(201) with the host's time (also stored through rdi when it is non-null and writable,
-EFAULT otherwise, also for a range that would wrap past the top of the address space) and every other system call with -ENOSYS. Upstream's `0F_02` does
`mov rax, 201; syscall` and passes if rax is then non-zero, which is also true if the call
never happens (rax stays 201) or returns an error, so its pass shows only that `syscall`
neither hangs nor faults and that execution continues after it. The port's
`macOS/syscall_time` checks the result: rax is a plausible current time (after November
2023, below 2^32), the value stored through rdi equals rax, rcx is the address of the
instruction after `syscall` and r11 holds the flags from before it. With `syscall` replaced
by two `nop`s it fails.

**Every test that does not pass, and why** (each run on the M4 in all four modes, with
the addresses from the runner's lines above):

- *Expected failures, 12, in every mode.* Eleven stop with a guest page fault
  (`FEXMAC_STOP_GUEST_FAULT`, trap 14, si_code 1) at an address cut to 32 bits, which
  lands below 4GB where macOS maps nothing (before package D they were host crashes at
  the same addresses):
  `FEX_bugs/a32_lods` and `a32_rep_lods` (fault at 0x80000), `Primary/Primary_A6_addrmod`,
  `Primary_A6_REP_addrmod` (0x10000200) and `Primary_AE_addrmod` (0x10000100) use the
  0x67 address-size prefix; `VEX/vmovq_vmovd_reg` reads `[edx]` (0xe0000000; the earlier
  description, a 32-bit vector move cutting the address, was wrong); all are data page
  faults in translated code. `PrimaryGroup/5_FF_05` and the four `5_FF_05_03_*`
  far-call tests jump through an m16:32 pointer built with `lea edi, [rel .success]`: the
  jump and o64 forms stop with a fetch page fault at 0x10028, the code's original
  address, where the runner has registered nothing, the o32 forms first with a data page
  fault at 0xe0000ff0 through `[esp]`. The twelfth is `FEX_bugs/32bit_syscall`, also on upstream's
  `Known_Failures_jit`: FEX refuses `int 0x80` in a 64-bit process, so no block can be
  compiled there. Upstream (and this port before) then jumped to host address 0; on macOS
  the run now stops with `FEXMAC_STOP_UNSUPPORTED_INSTRUCTION` at the instruction
  (rip = code + 0x1d), so the test fails cleanly.
- *Low memory, 4, not assembled.* The moved address does not fit the operand:
  `Displacement_Encoding` and `MemoryData` use a sign-extended 32-bit absolute
  displacement (reaches only the low 2GB), `Primary/Primary_A0` and `Primary_A2` use a
  32-bit `moffs` with the 0x67 prefix. No relocation can fix these: guest addresses are
  host addresses, and macOS maps nothing below 4GB.
- *Skipped by the runner, 6.* `SecondaryModRM/Reg_7_1` (RDTSCP) declares that it needs
  Linux system calls. `VEX/sha512`, `avx_vnni_int8`, `avx_vnni_int16`, `vpmadd52huq` and
  `vpmadd52luq` need SHA512, AVX-VNNI-INT8, AVX-VNNI-INT16 and AVX-IFMA, which FEX's
  CPUID never advertises (hard-coded 0 on every host) and its decoder does not implement:
  forced to run on the M4 they stop at "Invalid instruction". Still justified; the M4's
  own features are not the reason. The runner names the missing feature.
- *Upstream's lists, 6.* `Primary/Primary_E8`, `Primary_E9` (cannot be tested in a real
  environment), `X87/D9_F2`, `D9_F9` (rely on undefined behaviour), `X87/D9_F8` (rounding)
  and `Secondary/06_XX_00_2` (UMIP value FEX does not emulate). Upstream's entry
  `FEX_bugs/XeSS_quadratic.asm` lacks the `Test_` prefix, so it disables nothing, here or
  upstream; the test runs and passes.

**Untranslatable code (macOS core change).** When the frontend can translate no
instruction at an address (a valid x86 instruction FEX does not implement, about 15 cases:
`int 0x80` in 64-bit mode, `mov fs/gs, r` in 64-bit mode, `o16 iret`, some
address-size-override string forms, a missing LOCK handler; or bytes it cannot decode),
upstream's `CompileBlock` and `CompileSingleStep` return 0, and the three places that
branch to the result jump to host address 0: the dispatcher's compile path, its
single-step path (taken with the trap flag set, and also when `ExitFunctionLink` finds TF
set and returns to the loop top), and `ExitFunctionLink` when linking a block exit. No
fourth exists on macOS (the other dispatcher calls, to the system call, CPUID and
invalidation handlers, return into the loop). On macOS, `CompileBlockOrFault` and
`CompileSingleStepOrFault` instead enter the dispatcher's synchronous-fault entry with an
invalid-opcode fault at the instruction marked `Untranslatable` and with si_code 0, and
fexmac turns that into `FEXMAC_STOP_UNSUPPORTED_INSTRUCTION` (signal SIGILL, trap 6, so a
host that only knows guest faults can still deliver it as #UD). A real #UD such as `ud2`
stays `FEXMAC_STOP_GUEST_FAULT` with si_code 2 (ILL_ILLOPN). `ExitFunctionLink` does not
link a block to the fault entry, since the code there may become valid. Port tests:
`macOS/ud2` (guest fault), `macOS/mov_fs` (unsupported), `macOS/tf_int80` (unsupported,
through the single-step path; with that path's fallback removed, it crashes at pc 0 as the
reviewer's probe did), and upstream's `FEX_bugs/32bit_syscall` (the dispatcher path in
`jit_1`, the linking path in the others). The route from `ExitFunctionLink` does not reset
the host stack as `DEF_OP(Break)` does on its way to the same entry; harmless while the
handler never returns (see `docs/macOS-embedding-interface.md`, package D).
`ExitFunctionLink` also cleaned the data-cache line at the target block's address (`dc
cvau` given `Record->HostCode`, the value) where the location written is the record's
`HostCode` field; on macOS it now cleans the field's own line. Linux keeps upstream's code
for all of this.

**Known upstream behaviour, not macOS failures.** FEX's CPUID reports an Intel CPU
(`GenuineIntel`, `CPUID_AMD` is not defined), but far jumps and calls through memory
(`FF /5`, `FF /3`) always read a 32-bit offset, also with REX.W, which is AMD's behaviour
(Intel reads m16:64 with REX.W); a far call with REX.W still pushes 64-bit values. The
intended guest, a console with an AMD CPU, expects the AMD behaviour. And `iret` without
REX.W (`o32 iret`) pops 64-bit values in 64-bit mode, where x86 pops 32-bit ones:
`IRETOp` pops at the GPR size and refuses only the 16-bit form.

**Host features.** The runner's feature check reads the host's `hw.optional.arm.FEAT_*`
sysctls and the CPUID the translator gives the guest. On the M4 it is right: no SVE (so
AVX is translated as two 128-bit halves; the AVX tests run), FEAT_AFP, BF16, SHA3 and
SHA512 present, and no FEAT_RNG (the M4 has no such sysctl and `mrs RNDR` raises SIGILL),
so RDRAND and RDSEED are offered to the guest only with `FEX_SOFTWARERNG=1`, which the test
script sets on macOS (fexmac accepts `SOFTWARERNG` as a 0/1 option). x87 80-bit arithmetic is emulated in software and needs no host
feature; the x87 tests run and pass.

**How the script moves addresses.** Besides moving every constant that names a mapped
low region, it: writes `mov r32, <low address>` as the 64-bit move (identical for an
address below 4GB); moves an expected register value lying within 64KB above a region
(an address whose low 16 bits an instruction replaced); and, for a register the test
loads with a RIP-relative `lea`, moves an expected value that is an address in the test's
code, mapping a label's address through nasm's symbol map of the test before and after
the move, since moved immediates lengthen instructions. `EXTRA_LOW_ADDRESSES` in the
script names the one address that is built by arithmetic (the base register of
`SIBScaleTranspose`); with only the base moved, a transposed base and index lands on an
unmapped address, so the test still catches the bug it exists for (checked with the
operands swapped: it faults at 0x800a0000000). The base is now loaded with a 10-byte
`mov` of a 41-bit constant; that does not reduce what the test covers. The bug it was
written for (upstream `920fe6049`, "ConstProp: Fix bug with transposed elements from
AddShift op") swapped the two register sources of an `AddShift` when folding it into a
scaled-register load, a choice that does not look at the registers' values; the test
breaks the block (`jmp .test`) before each load, so base and index reach the address
computation as registers, not constants, whatever their size. That pass is gone
upstream; today the same folding is `SelectAddressMode`'s scaled-register case, which
also takes registers only, and the index register (`0x2000_0000`) is unchanged.

**Regression test for the fault-time patching fix.** The 24 instruction tests that hung
in `jit_500_tso` (listed in the round 1 report; for example `Test_TwoByte/0F_B0_3.asm`
and `Test_FEX_bugs/UnalignedLoadStoreSIGBUS.asm`), run on a physical Mac, together with
`JITWriteProbe --expect-enforced` there, which checks that an atomic operation on
protected code memory faults, that a fault inside a fault handler hangs, and that
switching inside a handler works. **GitHub's hosted Mac cannot detect a regression
here:** it does not enforce write protection, so those tests passed there even before
the fix. Only the physical-Mac run counts.

The fourth mode, `jit_500_tso`, is this port's addition. Upstream runs these tests with
x86 memory-ordering emulation off; this mode turns it on.

32-bit guest tests (`unittests/32Bit_ASM`) are not run: they need memory below 4GB.

Older branches, kept as history and not worked on: `macos/core-port-smoke` is
`macos/core-port` plus the smoke test, without the runtime fixes; it was compared with
`macos/runtime-fixes` on the M4 in round 1 (it dies at its first write to code memory,
which showed the fixes are needed). `macos/runtime-fixes` (`2f7579f`) is where `macos/v1`
started.

## Known defects found after 1.0 (round 2)

Added 28 November 2026. Found by round 2's tests on the M4; fixed (or given an opt-in) on
the round 2 integration branch, which was merged into `macos/v1` and `main` at the owner's
request on 28 November 2026 (the 1.0 code before that merge, `7d859d8b3`, has them).
Details: the umbrella repository's round 2 report (task E). The round 2 speed options
are all off by default.

- **x87 stores to memory bypassed the ordering emulation.** `fst`/`fstp` (32, 64 and 80
  bits) and `fbstp` were emitted as plain stores whatever the ordering settings said. The 1.0 litmus tests had no x87 store test; round 2's x87
  message-passing tests show thousands of forbidden outcomes with `--tso on` on the 1.0
  code (for example 4,342 in 3.2 million for two `fstp qword`) and none after the fix
  (`e57afd2a0`). Criterion 5's "0 forbidden outcomes with everything on" did not cover
  these stores, nor stack-relative accesses (found in round 3, ordered in round 4).
- **`rep stos{w,d,q}` with string ordering on could lose its count-zero test.** The loop
  had no placeholder before its release store, so the misaligned-access handler, patching
  an element across 16 bytes, could overwrite the loop's count-zero test; a later `rep
  stos` with rcx = 0 at that place then stored until it faulted. Found by round 2's `rep`
  string differential; fixed in `f2412cd93`.
- **`rep movs` between two mappings of the same memory.** The 1.0 copy path (string
  ordering off: 32-byte chunks) judges overlap from the addresses, so a destination that
  reaches the source's memory through a second mapping 1 to 31 bytes ahead of it in the
  copy's direction gives a result x86 does not. It cannot be detected from the addresses;
  round 2 adds an opt-in (`GUESTMEMORYALIASED=1`, every `rep movs` then copies element by
  element), not a fix of the chunk path.

Found by the independent review of the integrated round 2 branch, fixed on
`macos/wp-r2-review-fixes` (28 November 2026):

- **A guest jump, call or return to address 0 killed the host process (since 1.0).**
  The inline lookups compare only the guest address, and an empty lookup entry or
  call/return stack entry is all zeros, so rip 0 "hit" and translated code branched to
  host address 0 (`xor eax, eax; jmp rax`, a null function-pointer call, `push 0; ret`).
  An invalidated lookup entry kept its host code with guest address 0, so a jump to 0
  after invalidating a block in lookup slot 0 ran the old translation (with
  `TSODEFERRED`, possibly one made without ordering). And with no guest memory
  registered every address counted as executable, so a transfer to any unmapped address
  died in the translator. Now each is a guest fetch fault at the target with x86's state
  (`fexmac_c_test transfer-to-zero`, `transfer-to-zero-registered`: 13 transfer kinds in
  18 combinations each; fault differential `xfer-*`). How, and its cost: the
  embedding document, "Guest memory faults".
- **`fexmac_context_mark_memory_shared` from a signal handler on a running guest thread
  hung** (the thread waited for itself); it returns `FEXMAC_ERROR_BUSY` now. A
  `fexmac_memory_write_begin` window opened by another host thread while ordering is
  deferred now ends the deferral when a guest thread runs during it.
- **The state save and restore instructions were unordered** (above).
- **Instruction tests depended on the output directory.** From an absolute directory
  whose path has a space, nasm wrote no symbol map (its `[map]` directive stops at the
  space) and two tests (`FEX_bugs/cmpxchg8b`, `cmpxchg16b`) failed in every mode;
  `Scripts/macos_asm_tests.py` now runs nasm in the map's directory and fails if no map
  is written.

## Known defects found in round 3 (all fixed in round 4)

Added 28 November 2026, from round 3 on a Mac mini `Mac18,5` (Apple M6, macOS 27.2.1);
each was fixed in round 4, with a test that failed before. Details and evidence: the
umbrella repository's `docs/testing/round-3-report.md` ("Things noticed") and the files it
names.

- **Fixed in round 4 (`macos/wp-r4-ordering`): stack-relative accesses were not ordered,
  even with every ordering setting on.** Now ordered under the existing settings: "Stack-relative
  accesses and `movntdqa` (round 4)" in the ordering section; round 3's report-only
  `GAP-MP-rsp-*` tests are hard tests (`MP-rsp-ld`, `MP-rsp-st` and eleven more shapes, all
  but `MP-ret` failing before).
- **Fixed in round 4 (`macos/wp-r4-library`): a guest is told it has one CPU core.** The
  core count came from a Linux `/sys` path that does not exist on macOS
  (`Source/Common/CPUInfo.cpp`), so CPUID reported one logical processor (leaf 1 EBX
  `0x00010800`; leaf 4 one core per package; leaves 0xB and 0x1F zero; leaf 0x80000008
  ECX 0). Now `sysctl hw.activecpu`, or `fexmac_config.guest_cpu_count` (2.2), reported
  alike in leaves 1, 4, 0xB, 0x1F and 0x80000008, with a stable per-thread CPU number
  (APIC and x2APIC ids, `rdtscp` TSC_AUX, `rdpid`). Test: `fexmac_library_test
  cpu-count-*` (failed before; `docs/macOS-embedding-interface.md`, "Logical CPU count").
- **Fixed in round 4: MXCSR given through `fexmac_thread_set_state` was not applied**
  before the first block ran, and a guest `ldmxcsr`'s rounding and flush-to-zero mode
  stayed in FPCR inside the system call callback and after `fexmac_thread_run` returned.
  Now the guest's mode is in FPCR only while guest code runs; the system call callback,
  the log callback and chained signal handlers run in the host's mode as it was when the
  run started, which is back after the run. Test: `fexmac_library_test fp-*` (each
  rounding mode, FTZ and DAZ separately; failed before). Cost: a system call round trip
  36 ns when the guest's mode is the host's, 56 ns when it differs (was 36 ns; fast
  cores, load about 2.5).
- **Fixed in round 4: `fexmac_context_destroy` left the embedder's memory
  write-protected** where the library had protected pages holding translated code. Now
  destroy puts back the protection each page's registration gives it (also after an open
  `FEXMAC_WRITE_FORCE` window). Test: `fexmac_library_test destroy-protections` (native
  writes after destroy; failed before).
- **Fixed in round 4: a code cache made by another host binary was ignored** when the
  core is linked statically, and nothing reported the bucket. Now
  `fexmac_context_cache_identity` reports it, and `fexmac_config.cache_build_identity`
  replaces the program's LC_UUID so programs built with the same library share a cache
  deliberately; the library's own build identity (a hash of the prelinked archive) stays
  in the key. Test: `fexmac_library_test cache-identity-*` (compiled 0 across binaries
  with one identity, everything without one or with another library build; failed
  before).
## Found in round 4 (all fixed in round 4)

- **Fixed: code on a host page with mixed protections could run
  stale** after a guest store to a guest page the guest may not write (the store
  succeeds there: the enforcement limit below), whether the old translation was compiled
  in the run or loaded from the cache. Blocks from such pages now check their bytes before
  every instruction. Test: `fexmac_library_test mixed-page-*` (failed before).
- **Fixed:** a code cache write that ran out of space left a torn
  tail that wasted the generation (entries lost to early rotations), now cut back
  (`Scripts/macos_cache_nospace_tests.py`); the shared current code buffer pointer was
  read at thread creation without a lock (a data race ThreadSanitizer reports), now
  locked (`fexmac_library_hook_test code-buffer-creation-race`); a fork child sometimes
  started with its thread's JIT memory not executable and died with SIGBUS at the first
  jump into translated code (the intermittent `cache-fork` failure: 5 of 1,000 runs),
  now set executable in every child (see "Open items"); a SIGSEGV sent from another
  thread while guest code ran was taken for a guest page fault at address 0 in 2 to 5 of
  100 signals (macOS's context for it has a stale page-fault syndrome and address 0), now
  told apart by the instruction at `pc` (`fexmac_library_test
  sent-segv-during-guest-code`).
- **Fixed: a failing `lock cmpxchg`, `cmpxchg8b` or `cmpxchg16b` was not a full fence**
  (since 1.0, upstream's code): it rested on this chip never letting a store pass a failing
  `casal`; now a barrier and a second compare-and-swap ("A failing `lock cmpxchg` is a full
  fence (round 4, task A9)"; `fexmac_hook_test cas-fail-fence-code`, which failed before).
- **Fixed: masked vector loads and stores, gathers and `rep cmps`'s rsi load were plain with
  every ordering setting on** (since 1.0, upstream's code; the review of round 4): ordered
  now ("Known limits"; `MP-vmaskmov-*`, `MP-vpgather`, `MP-repcmps-rsi` failed before).
- **Fixed, from the final review of round 4** (each with fault-differential cases that
  failed before; all but the last two also on 1.0): a failing `lock cmpxchg8b` across into a
  read-only page did not fault and a succeeding one ended the process (the misaligned-atomic
  check sized CASP wrongly: `x1-8b-cross4-*`); a misaligned `cmpxchg16b` ended the process
  instead of a guest #GP(0) (`x1-16b-mis-gp*`); `enter` with nesting, a far call and the
  80-bit x87 store wrote part of their data before a fault (`x2-*`, `rvw-fstp-tbyte-*`);
  `maskmovq`/`maskmovdqu` loaded and stored all their bytes (a masked-off byte on an
  inaccessible page faulted, and unselected bytes were rewritten under other threads:
  `msk-maskmov*-off-none`) and their flags at a fault were not canonical; a fault after
  `emms` gave the x87 tags from before it with `SMCCHECKS none` (`mmx-emms-*`); a strong
  definition of the translator build identity linked with the plain static core was taken
  for it (`fexmac_library_test` `static_forged`). Documented, not fixed: masked moves and
  gathers at a fault ("Known limits"); destroy after an `munmap` the library was not told
  about may change whatever is mapped there (`fexmac.h`).
- **Fixed: `iretq` whose SS pop faulted reported the popped rsp** (a regression of the
  ordered stack forms, found by the review of round 4), **`enter` with nesting whose second
  push faulted left rbp at the new frame** (since 1.0; the resumed run went wrong), and a
  64-bit far call whose second push faulted left rsp 8 lower: the undo record covers them
  (`rv-iretq-pop5-none`, `rv-enter-*`, `rv-callfar64-push2-ro` in the fault differential).
  What remains: memory already pushed by `enter` or a far call is written at the fault
  (`fault_diff_known.txt`, as for other multi-part stores).

## Found in round 5: the undo record, the assertion build, the host-call registry (fixed in round 5, branch `macos/wp-r5-checks`)

- **Fixed: the state at a fault after a successful `iretq` or far call was wrong** (since
  round 4's undo records): the record's clear was emitted after the instruction's block
  exit and never ran, so the next fault in an instruction without a record of its own took
  rsp and the flags from the stale record. Every block exit now clears a set record first
  (`fexmac_hostcall_test fault-after-iretq`, which failed before; code-cache port revision
  13 on that branch, 17 after the round 5 integration). Found from the second registry review's assertion build, whose IR validation
  rejected the block. Its reach was wider than "the next fault" (the undo-fix review): on
  `macos/v1`, after an `iretq` (and after a far call), a store to a page holding translated
  code, handled by the write-protection path, silently resumed with the wrong rsp and
  flags, with no fault reported to the embedder (fault differential `u-iretq-then-store-ro`,
  smc way). Since round 5 the record is also cleared by `fexmac_thread_set_state` and at
  the entry of a run (`hc-undo-record-cleared-on-entry`), and an assertion build checks
  that no record is set at a `Break` or `Thunk` exit.
- **Fixed: an assertions-enabled build (`-DENABLE_ASSERTIONS=ON`) died in the suite** (also
  on `macos/v1`; release builds were not affected): `and` on memory in byte and word form
  passed an 8- or 16-bit size to `_And`; the masked store of `maskmovq` (64 bits) hit a
  128-bit-only assertion; a block that translates no instruction (an unsupported one, a clean
  stop on macOS) left the decoder's buffer owned. With these, and the undo-record fix, the
  whole suite passes under assertions (round 5 report, 1c-1d, "Follow-up 3").
- **Fixed: host-call registry** (the round 5 follow-ups to 1c): translation looks points up
  without a lock; registrations that run out of memory are refused with
  `FEXMAC_ERROR_OUT_OF_MEMORY`; changes from a signal handler interrupting guest code are
  refused with `FEXMAC_ERROR_BUSY`; the core's checks that the invalidation lock is held no
  longer take it in a release build.

## Found in round 5 (fixed in round 5, branch `macos/wp-r5-memory`)

- **Self-modifying code by several threads on one 16K host page** (also on `macos/v1`):
  two guest threads each rewriting their own code on the same host page ran stale code
  in up to 19,900 of 20,000 iterations with `SMCCHECKS mtrack` (correct with `full`): the
  write-protection window made the page writable for every thread. Now a guest-writable
  page that is written while it holds code is byte-checked instead of write-protected, for
  any number of threads (the fifth pass's one rule; `docs/macOS-embedding-interface.md`,
  "Self-modifying code"). Tests `fexmac_memory_test
  mc-smc-*`, `mc-stress`; all shared-page forms failed on `macos/v1`.
- **Two core races** reaching a translation another thread had just discarded: a block
  link made after an invalidation that ran between `ExitFunctionLink`'s two lock sections,
  and the dynamic L1 cache's growth after the map's lock was released.
- **A request lost when the interrupt page was made writable again** after a code write
  (`FexmacFinishCodeWriteResume` read the flags first, then set the protection): a stop
  request or a resync made in between went unanswered. (That path, the one-thread
  code-write window, and its test `mc-hook-request-during-code-write-finish` were removed
  in the fifth pass of round 5; the same order is kept wherever the interrupt page is made
  writable again, `UnprotectInterruptPageUnlessRequested`.)

## Found by the first review of round 5, item 1b (fixed in round 5)

All with a test that failed first (`docs/macOS-embedding-interface.md`, "Guest memory
changed outside the library"): an allowed guest store reported as a guest fault once a
per-thread retry budget ran out (D0); `fexmac_memory_limit(NONE)` on code a thread was
translating ended the process (D1: the translator's reads are guarded now); three kernel
region queries per translation (D2); a read past the end of a mapped file retried 100,000
times (D3); a limit over a hole left the mapped pages writable (D4); a limit lost when the
embedder remapped the page, announced (D5); a lane store counted as 64 bytes reported a
fault on an untouched page (D6); the signal-safe calls documented as taking no lock
(D7: they wait, briefly; fork child reset; `thread_suspend` stated); lifting a limit on
unregistered memory made it writable (D8: refused); a misaligned-atomic emulation blocked
signals after its access check (D9). Also found while fixing: converting code pages to
byte checks made them writable before discarding their translations (a stale window for
a thread running translated code), and translating a byte-checked block was quadratic in
its length (0.6 s for 6,000 instructions).

## Found by the second review of round 5, item 1b (fixed in round 5)

E1: memory unregistered and reused for a foreign mapping was made inaccessible by an
announcement (released pages are now left alone); E2: the stale-fault classification
livelocked under unrelated changes (page-local now, through a safe point); E3: every
multi-threaded guest's writable code was byte-checked (then only pages written while
several threads exist; since the fifth pass, pages written while they hold code, one thread too); E4: a fetch from byte-checked code made inaccessible was a data
read (now a fetch fault, never the embedder's); E5: the full rule for suspended threads is
in `fexmac.h`; E6: `fexmac_fault_access` for `clflush` fixed, its other limits stated and
pinned by tests; E7/E8: test fixes and coverage. The `ExitFunctionLink` fix also closes a
`macos/v1` defect without any self-modifying code (after `fexmac_invalidate` a thread ran
the old translation for ever: 300 of 300 rounds; `fexmac_memory_review2_test linkrace`).

## Found by the third review of round 5, item 1b (fixed in round 5)

F1: with several threads a guest-writable page was write-protected only after its first
translation had read it (a store in between unseen for good; also on `macos/v1`); F6: an
allowed store under an embedder's write-watch reported as a guest fault (a store refused by
code protection set during its classification); F2: a data read just after an instruction
taken for a byte check; F7: the one-thread window decided and opened under two holds of the
thread lock; F4: an embedder write window hid a guest thread's own code writes (one thread
too); F3: a byte-check fetch fault mid-block was not exact; F5 documented. The invariant
the mechanism keeps and every path checked against it: `docs/macOS-foreign-memory-design.md`.
Each fix has a deterministic hook test that fails without it (`fexmac_memory_hook_test
mc-hook-f*`, `mc-hook-*-waits-for-safe-points`), and every stress-type subtest ran 200
consecutive times under induced load, built and hardened (`r5-logs/1b/stress-*`).

## Found by the fourth and fifth reviews of round 5, item 1b, and by the fifth pass (fixed in round 5)

R4-1: `fexmac_memory_map`, `_protect`, `_unmap` and `_write_begin` waited for every guest
thread's safe point and deadlocked against a thread in the embedder's fault handler that
needed a lock the caller held (now: registration changes never wait and keep the page
write-protected instead; a thread whose fault goes to the embedder is put at a safe point
first and nothing waits for it); R4-3: a write window decided and opened in two holds of
the locks; R4-2: an allowed misaligned atomic store reported as a guest fault; R4-5: the
library's own write to the guest stack raced a first translation from that page. Found by
the fifth pass, in the core and on `macos/v1` too: a block SPLIT at a branch into its
middle (backward: a loop with a prologue; forward: a later block jumping into an earlier
one) lost its byte checks, so on every byte-checked page a store into such a block's own
later instructions was not seen (3,000 of 3,000 iterations stale; cache port revision 16 on
that branch, 17 after the round 5 integration).
The one-thread code-write window is gone: one rule for any number of threads. Fifth
review: an unmatched `fexmac_memory_write_end` returned an error and still discarded
translations (now it changes nothing); an instruction fetch fault could report the address
of a byte in the MIDDLE of the instruction when the page became inaccessible between two
of the translator's reads (about one run in 200 of `mc-smc-checked-fetch-protnone`; now
x86's address: the first byte of the instruction in the page that could not be fetched
from). The model, the invariant, every path and what waits for what:
`docs/macOS-foreign-memory-design.md`. Tests: `fexmac_memory_review4_test`,
`fexmac_memory_review4_hook_test`, `fexmac_memory_review5_test` (split shapes 0 to 4 on
mixed and RWX pages, 884 crossing stores into a watched page, registration changes under
a running thread), `fexmac_memory_review5_hook_test`, `fexmac_memory_ownership_churn_test`,
and the `mc-hook-*` tests named in the design document.

## Found in round 5: thread lifetimes (fixed in round 5, branch `macos/wp-r5-backpatch`)

- **Fixed: every host thread that used the library leaked its allocator heap** (about 1 GB
  of reserved address space per host thread, measured 1,073,758,208 bytes per thread
  lifetime), and after some 128,000 host threads the next `fexmac_thread_create` crashed
  writing address 0x18 in the lookup cache's constructor, whose allocation was never
  checked (first review of round 5, D4; on `macos/v1` too). The core allocator's own
  per-thread destructor runs after macOS has torn down the thread's thread-local
  variables and releases nothing; the library now releases the heap from a C++
  thread_local destructor, and a lookup cache that cannot be allocated makes thread
  creation return `FEXMAC_ERROR_OUT_OF_MEMORY`. Tests: `fexmac_hook_test
  thread-lifetimes-flat` (200,000 lifetimes, each on its own host thread: 0.54 GB growth
  in all) and `thread-create-lookup-cache-fails` (both failed before). The other
  allocations a thread creation makes in the core were not audited for the same omission.

## Found by the round 5 gate (fixed)

- **Fixed: a heap given back at thread exit kept the dead thread's id** (branch
  `macos/wp-r5-tsan`; found while classifying the ThreadSanitizer warnings above). Since the
  round 5 thread-lifetime fix the library gives a host thread's allocator heap back when the
  thread exits (`rpmalloc_thread_finalize` from a `thread_local` destructor); the heap goes on
  rpmalloc's queue for the next thread that starts. `heap_release` left the heap's
  `owner_thread` set, and the allocator's thread id is `tpidrro_el0`, which macOS gives to the
  next thread it creates (every time in the test). A new thread with the dead thread's id
  then freed into the queued heap through the owner's unsynchronised path while another
  starting thread took the heap over and allocated from the same pages: allocator lists
  corrupted (`fexmac_allocator_test recycled-id-stress` crashed in 1 of 20 runs and on its
  first run; under ThreadSanitizer, 11 warnings of the recycled-id kind). Not reachable on `macos/v1`, where heaps were
  never given back on macOS. A second form needs no recycled id: a thread that frees one
  of its own blocks after its heap was given back (from a later `thread_local` or
  pthread-key destructor) still matched the dead heap's owner and freed into the queued
  heap the same way (independent review; `fexmac_allocator_test free-after-own-finalize`
  fails every time on the unpatched file). The fix is in rpmalloc (`heap_release` clears `owner_thread`,
  which becomes a relaxed atomic since other threads read it while a thread taking the heap
  over writes it), carried as `External/patches/rpmalloc-heap-release-owner.patch`: the build
  compiles a patched copy of `rpmalloc.c` made at configure time (`CMakeLists.txt`, after
  `add_subdirectory(External/rpmalloc/)`); the submodule is unchanged, and a patch that does
  not apply exactly stops the configuration. Not gated to macOS: the hazard is rpmalloc's
  wherever heaps are given back (rpmalloc's own thread destructor does so on Linux; by
  reading, not shown). The patch can go when rpmalloc upstream clears `owner_thread` in
  `heap_release`. No generated code and no cache contents change, so the cache port
  revision is not bumped. The patched file refuses `RPMALLOC_FIRST_CLASS_HEAPS=1`
  (`#error`), where an owner of 0 means "any thread owns this heap". Test:
  `fexmac_allocator_test`, built with the `rpmalloc` target's own compile definitions
  (before: `released-heap-owner`, `recycled-id-not-owner` and `free-after-own-finalize`
  failed in 10 of 10 runs; `release-racing-adoption` catches a clear made after the heap is
  queued, the review's mutant, in 10 of 10 runs; after: 5 of 5, 20 stress runs without a
  crash, 0 ThreadSanitizer warnings).
  Reaching it through the library (thread churn with cross-thread frees): see the report.

- **Fixed: a signal sent to a thread running guest code was taken for a fault** (branch
  `macos/wp-r5-tsan`; present on `macos/v1`; found as one misread in the hardened
  `fexmac_library_test sent-segv-during-guest-code`, 2 runs in 400; reworked after two
  independent reviews and again after two re-reviews; reports
  `round1-work/r5-reports/sent-signal-fable.md` (current), `sent-signal.md`,
  `sent-signal-v1-a946f5c5b.md`). The defects of the sent-signal check
  (`Source/Embedding/Faults.cpp`, "Sent signal or fault"):
  - macOS gives a SIGSEGV or SIGBUS sent from another thread the syndrome and address of a
    fault the thread is taking at that moment: `si_addr` equals FAR, as for a real fault.
    Such a SIGSEGV was taken for the guest's page fault at a mapped address (1,770 to 1,873
    of 2,000 signals during first touches), handled silently as one of the library's own
    faults (lost), or turned into a fetch fault and a hang with file-mapped guest code.
  - A signal sent while the thread was inside the library's own fault handling ended the
    process ("fexmac: fault inside the fault handler").
  - Signals pending together are delivered lowest number first, each on top of the handler
    call of the one before. A real fault that coincided with a signal of a lower number (a
    sent SIGBUS under a real SIGSEGV, a SIGINT under either) therefore arrived with a pc
    that was not the faulting instruction and was taken for a fault of host code: handed to
    the embedder's handler as a fault, or the default action was installed and the process
    died at the next fault (`co-bus-on-unmapped-ignored`, `co-int-on-unmapped-ignored`:
    death on `8d90fcef8`). Found while the rule was reworked; present on `macos/v1`.
  What decides now, once per delivery (recorded in the siginfo's reserved padding with the
  delivery's identity, read by every later look):
  - where the signal was delivered: on top of a handler call for the same or a higher
    signal number it was sent; the fault's own signal on top of other handler calls is
    left alone, the instruction runs again and the fault is handled at its instruction;
  - for a SIGSEGV at the faulting instruction, what the kernel says of the mapping now:
    allowed, sent (merged with a fault the kernel resolved); no mapping, a fault; refused
    where a refused access is a real SIGSEGV (the mapping's maximum protection
    refuses it too, so it can never have been allowed: the shared region's unused space;
    or the main thread's stack range, 64 MB of addresses below `kern.usrstack64`), a fault;
    refused anywhere else, sent (merged
    with a resolved fault whose access another thread took away), at most three times in a
    row at one pc and address;
  - a signal that arrives inside the library's handling is counted and raised again when
    the thread leaves the library's code, any number of them; a SIGBUS there is taken for
    resolved only if its access works now (the mapping allows it and the kernel, asked to
    read the byte, can: a read past the end of a file does not);
  - a SIGBUS that nothing claims, with no previous handler, whose access works now is
    dropped (a sent SIGBUS merged with a first touch in host code used to restore the
    default action, and the process died at the next SIGBUS although SIGBUS was ignored:
    `host-touches-sigbus-ignored`). One that does not work (past the end of a file; MAP_JIT
    memory under the thread's write protection) ends the process at the first look, as
    ever. Nothing is counted: two counting forms fired on sent signals, because a fault the
    kernel gives up for a pending signal is taken again at the same place (third review,
    G1: `rr-gone-row-ignored`);
  - a SIGBUS in the translator's own read of guest code whose access works now is no failed
    read: the read is run again. It used to give the guest a fetch fault at code that was
    there, and the translation made from the failed read kept giving it until
    `fexmac_invalidate` (`guarded-read-of-guest-code`);
  - a SIGBUS on the thread's own interrupt page while nothing is asked of the thread and
    that page is writable is a sent one
    (only the thread itself makes it writable). The library took it for a stop request
    answered meanwhile and the sent SIGBUS was lost: the one loss the co-bus tests had seen,
    named by their delivery hook (`interrupt-page-sigbus-while-writable`);
  - a handler call that has not started must have its pc at the kernel's signal
    trampoline, which `fexmac_install_fault_handlers` learns, and nothing is read at the
    registers that point to its frame before the kernel says the memory is readable (third
    review: a thread on a fiber-style stack was killed by a sent SIGSEGV, and code that
    only looked like a handler call hung on a real fault: `frame-unreadable-above-stack`,
    `frame-lookalike-fault-way1`, `-way2`).
  The first rework (`8d90fcef8`) took every refused SIGSEGV at a mapped address outside a
  region tagged as stack for sent, on the premise that a refused access at a mapped address
  is always a SIGBUS. It is not: a write into the shared region's unused space (about 51 GB
  from 0x180000000) raises SIGSEGV, and a guest store there ran again for ever (re-review
  1; `rr-shared-region-write-*`). It also counted 16 nested arrivals of either signal per
  handling and then installed the default action (re-review 2; `rv-nested-cap`), and read
  another delivery's decision from a siginfo a way-2 host keeps and refills
  (`rr-way2-kept-siginfo`). A first version (`a946f5c5b`) had a 64-repeat backstop and
  looked at each signal up to three times.
  Limits (fexmac.h, interface document): a signal sent during a real fault of the same
  signal number is merged with it by the kernel; a sent SIGBUS that coincides with a fault
  the kernel resolves is still taken for a fault; a real SIGSEGV whose address another
  thread mapped before the look is taken for sent (re-run; never the default action); a
  sent SIGSEGV whose resolved fault's address another thread unmapped before the look is
  lost; with way 2 the pc of a handler call cannot be checked (a lookalike is believed 63
  times in a row). Tests: `fexmac_library_test sent-segv-*`
  (13 storms), `fexmac_sent_review_test` (59 subtests: the reviews' and re-reviews' tests,
  signals coinciding with every kind of real fault, the rule row by row, the nested limits,
  one decision per delivery). The fault path of the library's own faults (SIGBUS) is
  unchanged; no generated code changes: no cache revision bump; `fexmac.h` stays 2.4.

## Found by the round 5 integration (fixed in the integration, `macos/wp-r5-integration`)

- **A fault handed to the embedder lost its resume context once the back-patch was merged**
  (a defect of the merge only, on no branch): the back-patch branch puts the pc back when no
  handler claimed a fault (it had moved it from a stub to the stub's site); the memory
  branch's `DeliverToEmbedder` also returns "not claimed" but has made the context return
  into the library's resume trampoline. Merged as they were, every embedder limit fault
  returned into the middle of its block and left the thread marked as in the embedder's
  handler (`fexmac_memory_test mc-write-watch-installed` and others failed). The pc is put
  back only if the context still holds the pc the handler set (`Faults.cpp`).
- **The linkage check did not cover the memory and back-patch branches' programs**
  (`Scripts/macos_check_linkage.sh`): added; a memory program re-stamped for macOS 27.0 fails it.
- **`fexmac_memory_review4_hook_test window-race` was killed by its own 60 s limit** in an
  assertions-enabled build (65 s; 42 to 45 s as built, the same on the memory branch): 300 s.
- Interaction tests added (each listed with the program it is in, `docs/macOS-embedding-
  interface.md`): host-call points on pages that move to byte checks, are limited, announced
  or unregistered (`fexmac_memory_test mc-host-call-*`), the registry churned beside every
  kind of guest memory change (`fexmac_registry_test rs-memory-churn`), undo-record
  instructions whose stack access hits an embedder limit (`fexmac_memory_test mc-undo-*`),
  back-patch stubs in byte-checked blocks, under the embedder's limits (both handler
  arrangements) and after discards (`fexmac_backpatch_test ix-stub-*`), and thread
  lifetimes beside limit, announcement and registry churners (`fexmac_review1b_test
  lifetimes`, `R1B_CHURN=7`). The library's lock order, the host-call registry's included:
  `docs/macOS-foreign-memory-design.md`, "What waits for what".

## Known limits

- **What gives a guest full speed, and what self-modifying guests pay (round 5).** Full
  speed needs three things of the guest's layout and behaviour: (1) segments aligned to 16K
  host pages, so that no host page holds both code and memory the guest writes; (2) code
  registered read-execute wherever the guest does not write it; (3) no store to a host page
  while it holds translated code. Check it with `fexmac_context_get_counters`
  (`blocks_byte_checked`) and `fexmac_memory_code_write_count`: both zero means nothing is
  paid. Otherwise: code on a host page shared with guest-writable memory, and code on a
  page that was written while it held code, is checked byte by byte before every
  instruction, 1.4 to 6 times slower (tight loops most; measured 2.2 to 2.5 times on hot
  loops), for as long as the guest may write the page; the store that moves a page there
  costs one fault and, with other guest threads running, a wait for their next safe point.
  A guest that makes code read-write WITHOUT execute, rewrites it and makes it read-execute
  again pays nothing; one that makes it read-write-execute pays about 60 µs per change
  while other threads run. See "Open items" for the remedy not yet built.

- **Guest memory changed behind the library's back (round 4, G0; round 5, fexmac 2.4):**
  an embedder that changes registered memory itself announces it
  (`fexmac_memory_changed`, `fexmac_memory_limit`; "Guest memory changed outside the
  library" in `docs/macOS-embedding-interface.md`). What stays a limit: a change that is
  NOT announced is not seen (stale translations run; a raw `mprotect` can undo the code
  write protection, hiding later guest writes; a guest access the host refuses is a
  guest fault flagged `FEXMAC_FAULT_HOST_REFUSED`, every time); a page made inaccessible
  while a thread is translating code from it is a guest fetch fault (round 5); a limit is
  per 16K host page; a guest thread suspended by the embedder inside a protection change
  makes limit calls on that page wait until it is resumed.
  A guest-writable page that is written while it holds translated code runs as
  byte-checked code from then on, with any number of guest threads (1.4 to 6 times on
  those pages, tight loops most; one thread wrote through a 35 us window per store before
  round 5's fifth pass, and until that pass a loop entered through a split block ran
  without its checks, so this round's earlier figures for byte-checked code are too low:
  `docs/macOS-foreign-memory-design.md`, "The model"). A guest thread's first store to such a page, `fexmac_memory_write_begin` on one
  and `fexmac_memory_changed_wait` wait for the other threads that are executing
  translated code; nothing else waits for a safe point, and a thread in the embedder's
  callbacks or limit-fault handler is never waited for (`fexmac.h`, "WHAT CAN WAIT FOR
  WHAT"). Tests
  `fexmac_memory_test mc-*`, `fexmac_memory_hook_test`, `g0-*`; design
  `docs/macOS-foreign-memory-design.md`.

Every limit of the port at 1.0, in one place, with where it is explained. None of them is
an unexplained test failure.

Of the platform (macOS on Apple silicon):

- **No guest memory below 4GB** ("Found out about macOS on Apple silicon"), so 32-bit
  guest code is out of scope (`unittests/32Bit_ASM` is not run), 4 instruction tests
  cannot be assembled and 11 are expected failures ("Every test that does not pass").
  64GB to 448GB and about 12GB near 32GB are reserved too.
- **16K host pages.** 4K guest protections that differ within one 16K host page are
  refused unless the embedder passes `FEXMAC_PROT_ALLOW_UNENFORCED`, and are then not
  enforced ("Fault handling for an embedder", last row; `fexmac.h`). Code on such a page
  that the guest may not write is translated with a byte check before every instruction
  (round 4), so it never runs stale, at about 1.7 to 2.1 times the cost there.
- **No hardware x86 memory ordering for ordinary processes.** The ordering is emulated in
  software, which is most of the gap to Rosetta 2 ("Guest program and benchmark").
- **`mprotect` inside a `MAP_JIT` mapping is refused**, so self-modifying code inside
  the code buffer cannot be detected by page protection there, and the guard page is a
  separate mapping (runtime fix 4).
- **The hosted (virtual) GitHub Mac does not enforce write protection** and cannot show
  the faults that matter most; only the physical-Mac job can.
- **Tools that hang on this Mac:** `lldb` and `sample` (Developer mode is off), and any
  unsigned x86-64 program under Rosetta 2 (it hangs unkillably; the scripts sign theirs).

Of memory ordering (criterion 5):

- **Misaligned ordered accesses run through a stub** (round 5, 1a; the cross-modification
  gap of 1.0 is closed: an ordered access that crosses 16 bytes is patched only by turning
  its NOP slot into a branch to a stub, which the architecture allows while other threads
  run the code; "x86 memory ordering between threads", "The misaligned back-patch"). The
  limit that remains: a thread that observes the
  new branch and fetches the stub without a context synchronisation event of its own
  relies on the stub's bytes having been made visible first (written, then
  `sys_icache_invalidate`, then the branch); that is the same assumption the translator
  makes for every block it publishes and links while other threads run, not one the Arm
  ARM states for this case. When no stub can be made (the code buffer is full) the access
  is emulated in the handler on each execution until the code is translated again. And
  the cost: a patched access runs through two more taken branches than the old in-place
  form; on the fast cores of the M6 that costs nothing measurable, on the Efficiency cores
  about 1 ns per access, so a tight loop of misaligned accesses there can run up to 1.86
  times as slowly as on `macos/v1` (1.36 times for a copy with both sides misaligned,
  through one fused stub); see "The misaligned back-patch" for the table and the benchmark.
- **`rep movs` through aliased mappings.** The copy paths judge overlap from the addresses;
  a destination that reaches the source's memory through a second mapping 1 to 64 bytes
  ahead of it in the copy's direction gives a result x86 does not: with string ordering
  off (the 1.0 default: 32-byte chunks, the one-byte fill) at distances of 1 to 31 bytes,
  with `MEMCPYSETTSOWIDE` at 1 to 8 bytes (measured: `fexmac_c_test rep-movs-alias`). Undetectable from
  the addresses; the embedder declares aliased guest memory with `GUESTMEMORYALIASED=1`,
  and every `rep movs` then copies element by element, exact (`fexmac_c_test
  rep-movs-alias`; "Aliases and `rep movs`" in `docs/macOS-embedding-interface.md`).
- `rep movs`/`rep stos` with string ordering on stay ordered element by element (also with
  `MEMCPYSETTSOWIDE`, which only widens the ordered accesses): the Intel-only relaxation
  of a fast string's stores is not used, since AMD documents none ("String instructions in
  wider ordered units"). Misaligned elements (a `rep movsd` at an address not a multiple of
  4, for one) keep one acquire load and release store per element, and an element across
  16 bytes takes the alignment fault and is patched to branch to a stub (a barrier and a
  plain access), after which every element of that loop runs through the stub: two taken
  branches and a `dmb` per load and per store.
- Split locked operations (operands across 16 bytes) have five stated limits, none seen
  in the tests ("Remaining limits of split locked operations"), among them that the
  split-lock lock is per process.
- **16-byte atomicity rests on the M4, not on the architecture.** x86 with AVX guarantees
  aligned 16-byte `movdqa`-class accesses to be atomic (Intel SDM vol. 3A 11.1.1, AMD APM
  vol. 2 7.3.2). The port emits them as one `ldr q`/`str q`, which the Arm ARM (B2.2.1,
  "Reads to SIMD and floating-point registers of a 128-bit value that is 64-bit aligned in
  memory are treated as a pair of single-copy atomic 64-bit reads"; FEAT_LSE2 extends
  16-byte atomicity only to `LDP`/`STP` of two 64-bit registers) does not promise to be
  atomic. The M4 has not torn one (`TEAR-sse`). A host that did would tear them; `LDP`/`STP`
  of two general registers would be architecturally atomic when aligned (not done).
  `VECTORTSOSPLIT` bits 4 and 8 tear them by design (experiment only, testing build).
  Evidence for the M4: `TEAR-sse`, `TEAR-sse-st` and `TEAR-sse-ld` with every default
  setting showed 0 torn in the 100-million-try soaks on performance cores (hardened) and
  at `--qos background` on the efficiency cores (CPUs 0 to 5; the independent review's
  run saw 3.1 million changed values, none torn). Candidate, not done: aligned 16-byte
  accesses as `ldp`/`stp` of two X registers (single-copy atomic under FEAT_LSE2 when 16-byte
  aligned) with the barriers kept. Cost from `OrderingCostProbe` (cycles per access,
  performance / efficiency core): `ldp x` + `fmov` + `ins` 1.00 / 1.42 without a barrier,
  against 1.38 / 1.00 for today's `ldr q` + `dmb ishld`, so with its `dmb ishld` roughly one
  cycle more per load; `stp x` costs what `str q` costs (0.50 / 1.12), so `dmb ish` + `stp`
  would be today's 2.00 / 2.36 plus the two register moves.
- **Non-temporal stores are not ordered** (`movnti`, `movntdq`, `movntps`, `movntpd`,
  `movntq`, `movntss`, `movntsd`, `vmovntdq`, `vmovntps`, `vmovntpd`; `MemoryAccessType::STREAM`,
  `VStoreNonTemporal`): they stay plain stores with every ordering setting on, because x86
  orders them only weakly. Intel's write ordering ("Writes to memory are not reordered with
  other writes") lists as an exception the "streaming stores (writes) executed with the
  non-temporal move instructions (MOVNTI, MOVNTQ, MOVNTDQ, MOVNTPS, and MOVNTPD)" (SDM vol.
  3A, 253668-093US, 11.2.2), and AMD excepts non-temporal stores from its store order (APM
  vol. 2, 24593 rev. 3.38, 7.1.2 and 7.2); `sfence`, `mfence` and locked instructions
  order them. What x86 does keep, and the plain store keeps here too: a non-temporal store
  is not performed before an earlier load ("Writes are not reordered with older reads",
  without that exception), and every load is an acquire (or a load followed by `dmb ishld`)
  with ordering on, which orders every later access after it; `sfence` is `dmb st`, `mfence`
  `dmb sy`, and a locked instruction is a release, each of which orders the plain store
  before later stores. (Round 4 found no litmus test that tells this from x86, which allows
  the reorderings the plain store permits.) `movntdqa`/`vmovntdqa` loads, which x86 orders
  like any load on ordinary memory, are ordered since round 4.
- `maskmovdqu`/`maskmovq` (byte-masked non-temporal stores) are plain too, as the other
  non-temporal stores.
- **Plain with every ordering setting on, still:** loads and stores of the x87 and SSE state
  instructions among themselves (`fxsave`, `xsave`, `fnstenv`, `fldenv`, `fxrstor`,
  `xrstor`: only bracketed by barriers under vector ordering; x86 defines no order inside
  them); segment-descriptor loads (a host table, not guest memory); `rep movs`/`rep stos`
  without string ordering, and `rep movs` element by element with `GUESTMEMORYALIASED`
  likewise follows string ordering (the string class). Ordered since the review of round 4:
  masked vector loads and stores (`vmaskmovps/pd`, `vpmaskmovd/q`) and the AVX2 gathers under
  vector ordering (`MP-vmaskmov-ld`, `MP-vmaskmov-st`, `MP-vpgather` failed before), and the
  rsi-side load of `rep cmps` under scalar ordering (`MP-repcmps-rsi` failed before);
  `rep scas`, `lods`, `xlat` and non-rep `cmps` were already ordered.
- Inside a range that has force-TSO metadata, every instruction not listed in it is
  translated without ordering (only the testing hook `fexmac_testing_force_tso` adds such
  ranges on macOS).

Of fault handling (criterion 4, met with documented limits):

- At a guest fault, the state differs from x86 in these cases (`fault_diff_known.txt`,
  8 entries): a 32-byte store whose lower page faults has already written its upper half;
  `fxsave` across a page; a 256-bit masked load whose upper half faults has written its
  lower half into the destination, a masked store the lanes below the faulting one, and a
  gather its completed elements without clearing their mask bits (final review of round 4;
  also on 1.0). Running again gives x86's result in each. (The 80-bit x87 store, `enter`
  with nesting and a far call wrote part of their data before a fault until the final
  review of round 4.)
- Self-modifying code is not detected for writes through aliased mappings, or at all when
  no guest memory is registered (the embedder then calls `fexmac_invalidate`). (A write to
  a non-writable guest page that shares a host page with a writable one is detected since
  round 4, by the byte checks above.)
- **Floating-point mode in signal handlers the library does not own.** A handler for an
  asynchronous signal (SIGALRM, SIGUSR1, a profiler's SIGPROF) that interrupts guest code
  runs in the guest's FPCR mode (AH and NEP included), because the kernel delivers it
  straight to the embedder's handler; it must call `fexmac_host_fp_mode_enter` / `_leave`
  (2.2) if it does floating-point work.
- **The guest never sees exception flags:** MXCSR's status bits always read as 0 (upstream
  FEX). The host's FPSR is kept apart from the guest's since the round 4 review. Handlers the
  library calls (chained SIGSEGV/SIGBUS handlers) run in the host's mode
  (`docs/macOS-embedding-interface.md`, "Floating-point mode at the boundary").
- **A sent SIGSEGV or SIGBUS re-enters a chained handler** that is running, even one
  installed without `SA_NODEFER` (the library never blocks the fault signals around it;
  `fexmac_library_test sent-*`).
- The exactness costs speed on some loops: the block-entry stop check, `rep` string loops
  and the undo record for rotates and similar forms (the performance table in "Fault
  handling for an embedder").

Of the code cache: a cache directory is trusted only if it is private to the user (same
user only, by design); upstream's whole-section cache (`FXCC`) is not implemented on
macOS ("Not implemented, by decision or for lack of a macOS method"). An embedder's cache
build identity (2.2) is a name, not a signature: programs that share one share code. The
guest's CPU numbers are assigned per thread by the library, not the host CPU a thread
runs on (macOS has no public interface for it).

Of the embedding library: a separately signed `libfexmac.dylib` under the hardened
runtime needs the embedder and the dylib signed with one real Team ID (library validation
refuses an ad hoc signature); the static library and the prelinked archive have no such
need (`docs/macOS-embedding-interface.md`).

Of the speed figures (criterion 8): the figures now in the generated blocks were measured
on the M6 Mac mini in round 4 (29 November 2026) and are labelled FINAL by the script's
strict load gate (other processes 0.2 cores on average). The 1.0 figures from the M4 were
PROVISIONAL and are superseded ("Guest program and benchmark" states the load).

Of the test jobs (criterion 10): the physical-Mac job runs on one machine (an M4 Mac mini,
macOS 27.0.1); its runner runs job code as the owner's account and is started by hand for
supervised runs only (the umbrella's `docs/testing/physical-mac-runner.md`). Soak level: run once in the job, supervised, on 28 November 2026 (run 46154068943, FEX `macos/v1` `7d859d8b3`): every step that ran passed, including the three soaks (on, off, scalar; default-toolchain leg, hardened copy only; the Xcode leg does not soak).

Upstream behaviour kept, not changed by the port: far jumps and calls through memory read
a 32-bit offset also with REX.W (AMD's behaviour under an Intel CPUID), and `o32 iret`
pops 64-bit values ("Known upstream behaviour, not macOS failures"). On macOS the first
means that **a far jump or call through memory cannot reach guest code at all**, with or
without REX.W: guest code is always above 4 GB (macOS reserves the low 4 GB), so the 32-bit
offset truncates the address; a guest that relies on m16:64 far transfers jumps to a
truncated address (round 5, the undo-fix review).

## Open items

Round 5, item 1b (figures from the fifth review, M6 at load 11 to 20, and the fifth pass at
load 2 to 4; none of these is a correctness defect):

- **A code page written once stays byte-checked while the guest can still write it.** A
  guest store to a page that holds translated code moves that 16K host page to byte checks
  (the only sound answer with several threads, and since the fifth pass the rule for one
  thread too), and nothing moves it back short of the guest making the page non-writable.
  Hot loops on such a page run 2.2 to 2.5 times slower than on `macos/v1`: a loop on a page
  patched once (a relocation) 1.35 ns per iteration → 3.2 to 3.4 ns (`fexmac_memory_review5_test
  patchonce 20000000 1`); long-running generated code 177 to 197 ms → 424 to 442 ms with one
  thread or two (`fexmac_memory_review4_test jitsim 1 2000 100 1000`). The earlier tip of
  this round looked cheaper only because of the split-block defect (112 to 118 ms: unsound).
  Who pays: packed or self-relocating images, managed-code JITs that keep code read-write-
  execute, hot-patching. PROPOSED REMEDY (not built): move a checked page BACK to write
  protection after a quiet period.
  - *Why it is sound at any time:* it only narrows the page's protection. Setting the
    protection mark and applying it (as the translator does before it reads a page) is
    allowed in any state; translations that check their bytes stay valid under write
    protection; the next store to the page faults and moves it to byte checks again by the
    existing path. `ReleaseCodeProtection`'s rule is not involved (that rule is for taking
    protection OFF).
  - *What "quiet" is measured by:* per host page, a count of translations made from the
    page (and of safe points the translating thread passes) since the page's last byte-check
    MISMATCH (the core reports one through `InvalidateGuestCodeRange`, the only sign of a
    write to a checked page that actually changed code) and since its last move to byte
    checks; a store to DATA on the page is invisible while it is checked, so the first
    return to write protection is also the test of whether the page is still written: if a
    store faults soon after, the page's threshold doubles (bounded), so a page that is
    written all the time stays checked and one written once gets its speed back.
  - *What happens to its checked translations:* they keep running (correct, slow). To give
    the speed back they must be discarded, which needs the invalidation lock exclusively:
    do it at the same moment as the return to protection, from a safe point of the thread
    that noticed the page is quiet (as announced changes are processed), not from inside a
    translation, which holds the lock shared. A hot loop that never leaves its block still
    passes the back-edge check, so a request to resync reaches it.
  - *What must be decided:* the thresholds (N translations, the doubling bound), and whether
    a page with an open write window or a limit is ever returned (no).
- **A real guest fault can be reported late under unrelated announcements.** With 8 host
  threads announcing changes (`fexmac_memory_changed`) to an UNRELATED page, a guest fault
  that must be reported (a raw `PROT_NONE`, a read past the end of a mapped file) was
  reported up to about 2.7 s late (3.2 s on the earlier tip; often under 1 s; the review's
  `livelock <0|1> 2` with `REV_CHURNERS=8`): each announcement allows the faulting
  instruction two more runs. Unrelated LIMIT churn delays it by at most 21 ms. Churn of the
  faulting page's own limit delays the report for as long as it lasts, by design
  (documented in the interface document).
- **Translation is 2 to 3% slower than `macos/v1` with one thread** (one block per
  translation, guest-writable code registered: 0.903 → 0.933 µs per block at load 2 to 4;
  2% with eight threads; within noise with nothing registered), and nobody has located it.
  The fifth pass removed the lock from the range query without effect on a quiet machine.
- **Cost figures for byte-checked configurations** in this document and the benchmark
  document predate the split-block fix and are too low (a short set: the 4K-aligned guest
  at the library default 1.44 to 1.51 → 1.55 to 1.61 against detection off). To be measured
  again by the gate; the 16K-aligned guest is not affected.

Round 5 integration (none of these is a correctness defect):

- **Host-call registration changes made back to back can starve other threads for
  seconds.** Each change holds the context's thread lock and the core's invalidation lock
  exclusively, and neither lock is fair: a host thread adding and removing a point with no
  pause between changes held up thread creation and translation on other threads for up
  to tens of seconds (`R1B_CHURN=4 fexmac_review1b_test lifetimes 100`: 2 of 4 runs did
  not finish 100 lifetimes in 30 s, `r5-logs/integration/merge3/`); with 20 µs between
  changes, 2,000 lifetimes in under a second. The locking is round 4's. Not changed.
- **Every `fexmac_memory_changed` walks every thread handle the context ever had** (the
  merged review of round 5): handles are kept until the context is destroyed, so an
  embedder that creates and destroys many guest threads pays more per announcement as the
  context ages. Not measured.
- **ThreadSanitizer warnings inside the allocator are a stated limit of the tool** (round 5
  gate, `round1-work/r5-reports/tsan-allocator.md`). In `fexmac_registry_test rs-churn` and
  `rs-memory-churn` ThreadSanitizer reports races inside rpmalloc with two signatures, both
  from rpmalloc's own cross-thread free design and present on `macos/v1`:
  (A) `span_deallocate_block` (`rpmalloc.c` 1366, `has_aligned_block`) reading the page's
  flag byte that the owner writes in `page_full_to_available` / `page_available_to_full`
  (`is_full`, `generic_free`): one C11 memory location, but the remote thread only reads, the
  bit it reads is never the one changing (it is set by the owner before the block is handed
  out and cleared only on a page with no live blocks), and a stale neighbouring `is_full`
  (read at 1199) only chooses which of two atomically pushed lists gets the block;
  (B) `heap_get_page_generic` (1625) reading a deferred-freed block's `next` written by
  `page_put_thread_free_block` (1204): the compare-and-swap that takes the list has release,
  not acquire, as its success order, and arm64's ordering of address-dependent loads covers
  it. Neither can give a wrong result on arm64. They are not suppressed (a suppression names
  a function in either stack and would also hide real races through the same functions); a
  warning with any other signature is a finding.
- **A thread that allocates core memory after giving its heap back leaks a heap** (found by
  the independent review of the round 5 gate; a leak, not a race, and older than that fix:
  the allocator behaves so wherever heaps are given back). If a later `thread_local` or
  pthread-key destructor of a host thread allocates through the core allocator after the
  library's destructor gave the heap back, the allocator gives the thread a new heap that is
  never given back: about 1 GB of reserved address space per such thread (the review's probe,
  `round1-work/review-r5-alloc/probe/p.cpp`: 200 of 200). No fexmac or FEXCore code was found
  that does so. An embedder could, by calling the library (for example
  `fexmac_thread_destroy`) from a destructor that runs after the library's.

From the umbrella repository's progress log (`docs/testing/v1-progress.md`), the
"Open" column, after the 1.0 work:

- **Benchmark figures:** the default set is FINAL since round 4 (M6). Still provisional:
  the option-set figures ("best full" and its parts), which have not been run under the
  strict gate from a clean tree (`python3 Scripts/macos_bench.py --loader
  build/Bin/FEXCoreBench --out bench-out --configs e2,tso_on_pfown,tso_on_r2_pfown
  --launches 9`), and anything on a second chip generation.
- **Physical-Mac runner:** a dedicated non-admin macOS user for the runner (the owner's
  to set up); until then no nightly schedule. Soak level: run once in the job, supervised, on 28 November 2026 (run 46154068943, FEX `macos/v1` `7d859d8b3`): every step that ran passed, including the three soaks (on, off, scalar; default-toolchain leg, hardened copy only; the Xcode leg does not soak).
- **Translation with several threads in one process** (round 4 review; measured for a
  caller in round 5, 1c, M6, fast cores, load 8 to 20, provisional). A guest whose 8
  threads each enter 10 MiB of new compiled x86-64 code at once waited 3.7 to 4.1 s with
  a host-call point registered, as long as one thread translating all 80 MiB: the
  host-call registry took a `std::shared_mutex` for every decoded instruction. **Fixed in
  round 5** (the registry answers translations without a lock): 0.62 to 0.96 s, the same as
  with no point registered, against 0.43 s for one thread and 10 MiB and 0.6 to 0.9 s for 8
  processes; an empty host call still costs about 50 ns. Still open, all in the core:
  threads entering the SAME code translate it up to 5 times over (blocks are claimed only
  after translating; with the fix, 8 threads on one 10 MiB take 0.46 s, as long as one
  thread alone); the code buffer discards every translation when it grows (16, 32, 64,
  128 MB) and whenever 128 MB is full, and host code is about 2.3 bytes per byte of guest
  code run, so a guest that runs 100 MiB of code twice translates all of it twice (451,428
  translations, 6.1 s and 6.4 s; with the code cache the second pass loads 225,712 blocks
  from it in 1.1 s); for tiny blocks (round 4's probe, 1.4 us each) the guest-to-host map's
  lock is the limit (waits for it are 80% of compile time at 8 threads); the copy into the
  code buffer is 1% of the time with real code and about 8% with tiny blocks (round 4's
  samples overstated it: on macOS an ITIMER_PROF sample lands after a kernel entry, not
  where the time is spent). Proposals with costs (one translation per block under races, a
  buffer that keeps translations, a lock-free map reader, per-thread code-buffer chunks):
  the round 5 report (1c). Tools: `Scripts/macos_startup_bench.py`, `fexmac_startup_bench`.
- **Package F:** the cache's Linux build is unverified (Linux is advisory). Its macOS
  out-of-space paths are tested since round 4 (`Scripts/macos_cache_nospace_tests.py`:
  new database, append, rotation, a several-megabyte batch; one defect found and fixed).

- **Instruction tests:** the five tests the Mac runner skips for CPU features
  (`VEX/sha512`, `VEX/vpmadd52luq`, `VEX/vpmadd52huq`, `VEX/avx_vnni_int8`,
  `VEX/avx_vnni_int16`) cannot run anywhere: the translator implements none of SHA512,
  AVX-IFMA, AVX-VNNI-INT8 or AVX-VNNI-INT16 (no decoder entries; their CPUID bits are 0 in
  `CPUID.cpp`), and run without the feature check each stops at its first such
  instruction with #UD in all four modes (round 5). On Linux they are not run either:
  upstream's `TestHarnessRunner` returns success for a test whose features are missing
  (`TestHarnessRunner.cpp` 273). Not a Mac limit: the M6 has FEAT_SHA512, I8MM and
  DotProd an implementation could use. The sixth skip, `SecondaryModRM/Reg_7_1`, needs
  Linux system calls.
- **Repository settings** for the owner ("Repository settings the owner should apply").

Closed in round 4 (`macos/wp-r4-library`): package C's sentence (a sent SIGSEGV or SIGBUS
can re-enter a chained handler) is in `docs/macOS-embedding-interface.md` with its test
(`fexmac_library_test sent-*`); package D's intermittent `cache-fork` failure was
reproduced (5 of 1,000 hardened runs: the fork child died with SIGBUS, an
instruction-abort permission fault at the dispatcher's first instruction), traced to the
child's thread starting with MAP_JIT memory not executable (a ten-line program without
the library loses about 1 child in 1,600 the same way, none when the child first calls
`pthread_jit_write_protect_np(1)`), and fixed by doing that in every fork child; package
J's guard-mapping failure is tested with the kernel refusing the real mapping
(`fexmac_library_hook_test code-buffer-guard-*`, behaviour was right), and its
unlocked read of the current code buffer is fixed (a lock; ThreadSanitizer: 113 races
before, 0 after).

## Document review (exit criterion 11)

Reviewed end to end for the 1.0 merge into `main` (27 November 2026), against the code on
`macos/v1` at `0d7359b7e`, the job runs named under "Where it stands" and the umbrella's
progress log. Checked: every test count in "Tests" and "Test jobs" against the logs of
those runs (hosted Mac 46083525991, physical Mac 46083556911, Linux 46083526078); every
entry in `unittests/ASM/Known_Failures_macOS` states the exact outcome it must have
(15 entries, none "believed"; a listed test failing any other way fails the run) and each
is explained under "Every test that does not pass"; the descriptions of the expected
failures match the list (all are checked stops since package D, none a crash); branch
names (`main`, `macos/v1`; older branches marked as history); the workflow triggers; and
the generated benchmark blocks (`python3 Scripts/macos_bench.py --check-docs` passes).
Corrected in this review: stale branch names, an "unproven: speed" item, the expected
failures described as crashes, test counts from earlier packages (`fexmac_c_test` 48,
`fexmac_hook_test` 22), the physical-Mac trigger (no nightly schedule), the hosted-Mac
column ("not yet run" for tests that now run there), and the note that upstream's
workflows are unchanged (they now carry a repository guard).
