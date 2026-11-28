# macOS: pre-translation from a list of entry points (design)

Status: design and measurements only (round 3, task F, 28 November 2026). Nothing here is
built into the library. The measurements used test-only hooks in the `fexmac_testing` build
(`Source/Embedding/PretranslateExperiment.inl`) and three experimental tools, kept in the two
commits marked EXPERIMENTAL after this document's commit on `macos/wp-r3-pretranslation`;
they are not for merging. No translator (FEXCore) file was changed.

Machine: Mac mini `Mac18,5`, Apple M6, macOS 27.2.1, 16K pages. Core types by CPU number
(`round1-work/r3-reports/M6-core-map.md`): 0 to 5 Efficiency (E), 6 and 7 Super (S), 8 to 11
Performance (P). Every figure below names the core type and the machine's load. The machine
was shared with other workers all session; load averages are quoted from the logs.

References: `file:line` is on `macos/v1` (`ad23aebf8`) unless it names the experimental
files. Logs are in `/Volumes/External Data/Coding Projects/round1-work/r3-logs/F/` (written
`logs/<name>` below), the scripts that produced them in `logs/scripts/`.

## Summary

- **It works through the 1.0 cache unchanged.** The core already has a call that translates
  a block without running it (`Context::CompileRIP`, `FEXCore/Source/Interface/Context/Context.cpp:23`,
  which is the dispatcher's own `CompileBlock`), and that path stores to the on-disk cache
  exactly as a run does (`Core.cpp:1246`-`1262`). Pre-translating the 578 to 586 blocks a
  benchmark run used, in a process that ran no guest code, then running the benchmark with that cache:
  **compiled 0 (loaded 78 to 582), every checksum right**, in all six combinations of three
  option sets and multiblock off/on (`logs/bench-lists.log`). Over the 2,286 instruction
  tests in four modes: no result changed; the only blocks still compiled are ones the cache
  never stores (self-modified code, untranslatable instructions, single-step)
  (`logs/asm-pretrans.log`). What is missing is only an interface: `fexmac` exposes no
  translate-without-running call, and nothing that reports what a run had to compile.
- **The list should be function entries, translated in multiblock mode** (the library's
  default). On a 1.6 MB x86-64 C++ corpus, 4,685 function entries translated in multiblock
  mode cover 76% of the code (84% with the default `MAXINST`) in 0.13 to 0.17 s on one
  Super/Performance core, 0.03 to 0.04 s on 8 threads, with a 10.5 to 14 MB cache (`logs/cost-corpus-funcs.log`). A
  list of every block start in multiblock mode is a mistake: 14 times the compile work and
  a 160 MB cache for the same code (`logs/cost-corpus.log`).
- **Direct branches reach most, not all, executed code.** In the benchmark, 93.7% of the
  block entries a run executes are reachable from the function symbols by direct branches;
  the other 6.1% are switch jump-table targets (`logs/bench-lists.log`, first lines; the
  analysis is `logs/scripts/cfg.py`). The same kernel defeats AnyPS5's own discovery
  (`r3-reports/D-converter-facts.md`, section 6). Run-time translation stays the fallback.
- **The cache key forces pre-translation on the playing machine with the playing build.**
  An M4 cache made by the very same binary is not used on this M6: the CPU brand string
  differs and the M6 adds one host feature (CSSC) (`logs/key-M4-vs-M6.log`). Relocating
  the game changes nothing in the key (100% hits at a new base); relinking it with every
  function moved still hit 96% (`logs/relink-relocate.log`).
- **Cost:** 0.08 to 0.2 s of one Super/Performance core per MB of guest code in multiblock
  mode, about 4.5 times less on 8 threads; cache 6 to 10 bytes per byte of guest code. A
  200 MB program: roughly 20 to 40 s on one core, 5 to 10 s on 8, and 1 to 2 GB of cache,
  which the 1.0 cache cannot hold as built (its 256 MB file limit and two-generation
  rotation would delete pre-translated entries; question 6).
- **Exactness holds by construction if three rules are kept:** pre-translate in a context
  that does not then run the game (one per process: translations it makes are registered
  in its lookup cache and write-protect pages); never preload entries into a playing
  context's lookup cache (keep loading lazy, on a miss at exactly that address); and
  pre-translate with exactly the configuration, memory protections and effective ordering
  state of the run. Every other risk listed under "Exactness" (after question 8) is
  already excluded by the key or by the core's existing fallbacks.

## 1. Interface

### What the caller passes

- **The guest as it will be when it runs.** A `fexmac_context` created with the same
  `fexmac_config` (options and code cache directory) the game will use, the same build of
  the library, and the guest's code mapped with `fexmac_memory_map`/`fexmac_memory_protect`
  exactly as at run time: same bytes (relocations applied as the loader will apply them),
  same protections. Two of these are in the key and are easy to get wrong:
  - the writability of the code pages: the lookup key has a "writable" bit from
    `QueryGuestExecutableRange` (`DiskCache.cpp:573`, `Memory.cpp:454`). Pre-translating
    the corpus with its pages mapped writable and then reading the same cache with them
    read-only hit nothing: 3,078 compiled both times (`logs/exactness-corpus.log`,
    "writable mapping");
  - the bytes: the key and the guest hash are of the bytes (`DiskCache.cpp:651`-`670`),
    so imports or pointers the loader patches into code must be patched first.
- **A list of entries**, each an address (or an image offset plus one image base, which is
  what AnyPS5's converter has; question 8) and optional flags: `FUNCTION` (a function entry;
  the default), `BLOCK` (a block start the caller knows, for multiblock off), `INDIRECT`
  (a known indirect target: jump-table target, address-taken function), and an optional
  size the runtime ignores except as a range check. Function sizes are not needed: the
  translator decides how far a unit reaches (question 2).
- **The target ordering state**, only if `TSODEFERRED=1`: `DEFERRED`, `ORDERED` or `BOTH`
  (question 5; without this the state is whatever the pre-translating context happens to
  be in, which is how my first deferred experiment went wrong: `logs/exactness-deferred.log`
  is the corrected run).
- **Threads and QoS**: number of host threads (default: Super plus Performance core count)
  and a QoS class.

### One call or a job

A job, run to completion on a context that is used for nothing else:

```c
typedef struct fexmac_pretranslate_entry { uint64_t address; uint32_t flags; uint32_t size; } fexmac_pretranslate_entry;
typedef struct fexmac_pretranslate_request {
  uint32_t struct_size, reserved;
  const fexmac_pretranslate_entry* entries; size_t entry_count;
  uint32_t threads; uint32_t qos;               /* 0: library default */
  uint32_t ordering_state;                      /* only with TSODEFERRED */
  /* Called from the calling thread every N entries; non-zero stops the job early. */
  int (*progress)(size_t done, size_t total, void* user_data); void* user_data;
} fexmac_pretranslate_request;
fexmac_result fexmac_pretranslate(fexmac_context* context, const fexmac_pretranslate_request* request,
                                  fexmac_pretranslate_report* report);
```

The call blocks (the caller runs it on a background thread of its own if it wants);
cancellation is by the progress callback returning non-zero, or by
`fexmac_pretranslate_cancel(context)` from another thread, honoured between entries; entries already stored stay stored and are valid (each
entry is stored whole or not at all: `docs/macOS-code-cache-design.md`, "Writing files:
atomicity"). The call ends with `fexmac_context_flush_cache`.

Why not in the background of a playing context: there is at most one context per process
(`fexmac.h:22`-`23`, `Library.cpp:853`), and the core's translate path registers every block it
makes in the shared lookup cache (`Core.cpp:1269`-`1271`) and reports its pages for
self-modifying-code protection (`Core.cpp:1240`, `Memory.cpp:473`). A pre-translation job
in the playing context would therefore (a) make blocks reachable that the run would
otherwise have made at a different entry (block identity changes; question 2), and (b)
write-protect pages the game has not executed yet, so its data writes to them would take
code-write faults. Both are behaviour-preserving in principle but are changes the 1.0
tests never covered. The safe shape for round 4: the caller creates a context, maps the
guest, pre-translates, destroys the context, and creates the playing context (in the same
process, one after the other, or in a helper process). A background job inside a playing
context needs a core path that compiles and stores **without** publishing (no lookup-cache
registration, no page marking): a translator change, left for later.

### What it reports

```c
typedef struct fexmac_pretranslate_report {
  uint32_t struct_size, reserved;
  uint64_t translated;          /* compiled and queued to the cache */
  uint64_t already_cached;      /* found in the cache (this or an earlier job, or identical bytes elsewhere) */
  uint64_t covered;             /* already an entry point of a unit made by this job */
  uint64_t refused_unmapped;    /* address not in registered executable memory */
  uint64_t refused_not_code;    /* the decoder found no valid instruction at the address, or an instruction the translator cannot translate */
  uint64_t refused_uncacheable; /* translated, but the cache never stores it (custom IR handler, force-TSO range, decode not clean) */
  uint64_t dropped;             /* the cache could not take it (full, locked, I/O) */
  uint64_t guest_bytes;         /* guest bytes covered by what was translated */
  uint64_t cache_bytes_written;
  uint32_t cache_state;         /* as fexmac_cache_state */
} fexmac_pretranslate_report;
```

Each refusal reason is one the experiment met: an unmapped entry makes the core log "NoExec
instruction in entry block" and produce a fault block that is not stored; zeros at the end
of the mapped range decode until the mapping ends and are not stored; 30 of 60,259 static
block starts in the corpus were non-code that decoded badly and were compiled every time,
never stored (`logs/exactness-corpus.log`; `logs/cost-corpus.log`, "warm pass ... compiled
30"). An optional per-entry status array lets the caller learn which of its entries were
not code.

## 2. What gets translated

### Measured: what direct branches reach

`logs/scripts/cfg.py` disassembles the image's `__text` (Apple's `objdump`), seeds with
every function symbol and follows fall-through, direct `jmp`/`jcc`/`loop` targets and direct
call targets (a call continues at its return address). It then classifies each block entry
a real run executed (recorded by the experiment at every lookup-cache miss, which is where
`CompileBlock` asks `LookupExecutableFileSection`, `Core.cpp:1131`).

| Input | Executed block entries (multiblock off) | Reachable by direct branches from the symbols | Needing an indirect target |
|---|---|---|---|
| benchmark guest (23.5 KB `__text`, 50 symbols) | 574 | 538 static block starts (93.7%) + 1 reachable instruction that is not a static start | 35 (6.1%): every one in `run_dfa` and `vm_run`, the two switch jump tables (`jmpq *%r12`, `jmpq *%rax`) |

Source: `logs/bench-lists.log`, first line, and the run with `--record` in the commands
below. The static walk of the corpus (no run possible: it is a library) reaches 88.6% of
its instructions, and the rest includes alignment padding and jump-table targets
(`logs/corpus-cfg.log`). AnyPS5's converter adds Clang jump-table recognition, but D
observed the same `dfa` kernel defeating it (a table target spilled to the stack).

The decisive measurement is the run after pre-translation, which counts what was still
missing (`logs/bench-lists.log`; tso_scalar shown, tso_on and tso_on_r2 give the same
pattern):

| List pre-translated | Multiblock off: run compiled / loaded | Cache | Multiblock on: run compiled / loaded | Cache |
|---|---|---|---|---|
| function symbols (50) | 458 / 118 | 348 KB | 30 / 48 | 164 KB |
| static block starts (681) | 35 / 548 | 416 KB | 24 / 57 | 2,004 KB |
| the run's own blocks (recorded) | **0** / 579 | 344 KB | **0** / 78 | 160 KB |

With multiblock **on**, function entries alone leave 30 of 78 units to run time. The 31
addresses the run looked up that are not function symbols (`logs/bench-mb1-misses.log`):
24 jump-table targets, 4 instructions after a `syscall` (the core ends a unit at a system
call, so the next instruction is a new entry), and 3 in `bench_main` where a unit stopped. The translator's own closure (each unit's direct
targets outside its range, which the decoder already collects for upstream's dead AOT
generator: `Frontend.cpp:1277`, `Context.h` `ConfigureAOTGen`) added nothing on the
benchmark and 38 entries on the corpus (`logs/bench-closure.log`).

### Decision

- **Multiblock on (the library default, `Config.json.in` `Multiblock` default true):
  translate each listed function entry as one unit, plus the translator-found closure**:
  the direct targets the decoder saw outside each unit, and the address after each
  instruction that ends a unit without a branch (`syscall`; the `MAXINST` cut). Do **not**
  translate every block start: in multiblock mode each one becomes its own overlapping
  unit (corpus: 23.6 MB of guest bytes translated for 1.38 MB of code, 1.8 s instead of
  0.13 s, a 160 MB cache instead of 10.5 MB, `logs/cost-corpus.log` against
  `logs/cost-corpus-funcs.log`), and the benchmark still compiled 24 at run time.
- **Multiblock off:** a function-entry list is nearly useless (458 of 576 blocks still
  compiled); the list must be block starts. The runtime should derive them from function
  entries by following direct branches itself (the walk above, done with the core's own
  decoder rather than objdump), so the caller need not.
- **Direct calls:** follow them. A call target is a function entry the caller's list may
  lack (a static function in a stripped image); the multiblock decoder does not collect
  call targets (`Frontend.cpp:1213`-`1223` adds only the return address), so the walk must.
- **An address that is not code** is translated like any other (the result is exactly what
  the run would make there) and reported; it is stored only if it decodes cleanly and the
  key accepts it (anonymous keys need every sub-block decoded successfully,
  `DiskCache.cpp:658`). See "Exactness".

### What multiblock changes about block identity in the cache

- Multiblock is in the process-bucket key (`Multiblock=` in the description record,
  `logs/key-M6-same-binary.txt`; option hashing `DiskCache.cpp:477`), so multiblock-off
  entries and multiblock-on entries live in different database files and never meet.
- Within multiblock mode, a cache entry is keyed by the address it was translated from
  (the bytes from there: `DiskCache.cpp:651`-`670`), not by the blocks it covers. A unit
  made from function entry F that covers block B is found only by a miss at F; loading it
  registers all its entry points, B included (`Core.cpp:1149`-`1155`). A separate unit
  translated from B (pre-translated, or compiled at run time because the run reached B
  before F, through an indirect jump) is a different entry under B's key. Both can exist.
- **Which one is used:** the one under the key of the address the run misses at. In the
  lookup cache the latest registration of an address wins (`insert_or_assign`,
  `LookupCache.h:104`). Both are correct translations of the same bytes: they differ only
  in where their unit boundaries are, so in where stop requests, the ordering switch's
  acknowledgements and self-modifying-code single-stepping take effect, never in
  instruction results or in the state a fault reports (faults are reported per instruction
  from the host context: `docs/macOS-embedding-interface.md`).
- **Can they conflict:** not through the cache: two different units never share a key
  (different start bytes or different start address bytes), and a lookup never returns a
  unit for an address it was not made at. They can coexist in the lookup cache exactly as
  they do in 1.0 without pre-translation. Pre-translation changes nothing here as long as
  loading stays lazy: the playing process loads the unit for a miss at X, which is the unit
  the run would have compiled at X (same bytes, same options, same `MAXINST`, because
  `CompileRIP` passes `MaxInst` 0 like the dispatcher, `Context.cpp:23`, `Core.cpp:1102`).
  Measured: entries pre-translated from the recorded list and entries written by an
  ordinary cold run have the same keys (505 of 505 multiblock off, 77 of 77 on) and the
  same bytes except one run of host-code bytes near the end of each block, which differs
  identically between two ordinary cold runs (`logs/exactness-bench.log`, "host code").

## 3. Fit with the cache as built

### Translating without running stores, and a later run compiles nothing

Reading: `CompileRIP` is `CompileBlock` (`Context.cpp:22`-`24`). `CompileBlock` looks the
lookup cache (`Core.cpp:1125`), then the disk cache (`Core.cpp:1136`), compiles, and, unless
upstream's section-cache generator is on (`IsGeneratingCache`, never on in fexmac), stores
the result (`Core.cpp:1246`-`1262`). Nothing in it needs guest code to have run: the guest
state it reads is the thread's code segment mode (`Frontend.cpp:1853`-`1855`) and trap flag (key,
`DiskCache.cpp:579`). So the present code does **not** only store what ran. Missing for a
product: a `fexmac` call (question 1), a report (question 7), and storage that can hold a
whole program (question 6).

Experiment: the `fexmac_testing` build calls `CompileRIP` for every listed address on the
thread entering `fexmac_thread_run`, before the first guest instruction, then flushes the
cache and exits without running guest code (`Source/Embedding/PretranslateExperiment.inl`
in the experimental commit). Results:

- benchmark, three option sets times multiblock off/on: pre-translation from the recorded
  list, then a normal run: compiled 0 in all six, checksums right (`logs/bench-lists.log`);
- instruction tests, 2,286 tests, modes `jit_500`, `jit_500_m`, `jit_500_tso`, `jit_1`: 0
  result differences; 8 or 9 tests per mode still compiled 1 or 2 blocks, all of the kinds
  the cache never stores (`queued 0`: `mov_fs`, `tf_int80`, `32bit_syscall`, `5_FF_05*`)
  or self-modified code (`SelfModifyingCode/*`) (`logs/asm-pretrans.log`);
- the corpus (never run): a second pass over the same list loads everything
  (`logs/cost-corpus-funcs.log`, "warm pass ... compiled 0").

### Keys: what changes when the caller relinks or relocates

The key, from the description record (parsed by `logs/scripts/describe_bucket.py`):

| Part | Content | Source |
|---|---|---|
| machine bucket | format version 49; host-feature bits; "FEXMACOS", port cache revision 7, git hash, Mach-O UUID of the image holding the core, CPU brand string, one MIDR word per CPU | `DiskCache.cpp:479`-`484`, `DiskCacheMacOS.inl:176`-`195`, `:46` |
| process bucket | process features (64-bit, SVE); every option marked as affecting code (Multiblock, MaxInst, SMCChecks, TSOEnabled, VectorTSOEnabled, VectorTSOSplit, TSOBarrierMerge, MemcpySetTSOEnabled, MemcpySetTSOWide, GuestMemoryAliased, X87ReducedPrecision, SoftwareRNG, HostFeatures, ...) | `DiskCache.cpp:477`, `logs/key-M6-same-binary.txt` |
| entry lookup key | hash of the bytes from the entry (patchable fields left out), writable bit, Mono flags, trap flag, effective ordering flags | `DiskCache.cpp:566`-`591`, `DiskCacheMacOS.inl:824` |
| entry check | full hash of the exact bytes translated from | `docs/macOS-code-cache-design.md`, "Keys" |

No address appears in any of them (fexmac has no file-backed regions:
`Source/Embedding/Internal.h:56` returns no section, so the address-plus-file key of
`DiskCache.cpp:642`-`647` is never used). Hence:

- **Relocating** the game (the same bytes at another base, as ASLR does every launch in
  AnyPS5's native mode): nothing changes. Measured: the corpus pre-translated at
  0x300_0000_0000 and read at 0x500_0000_0000: compiled 0, loaded 4,663
  (`logs/relink-relocate.log`). Blocks with an absolute address in their bytes (a
  `movabs` of a relocated pointer) would miss each launch and be compiled: correct, just
  not pre-translated.
- **Relinking** (the converter run again, or a patched game): only blocks whose bytes
  changed miss. RIP-relative displacements and branch offsets that end their instruction
  are patchable (left out of the key and re-read from live memory,
  `docs/macOS-code-cache-design.md`, "Patchable fields"), so moving functions mostly keeps
  hits. Measured: the corpus linked again with its 180 objects in reverse order (every
  function at a new offset): 4,489 loaded, 175 compiled (96% hits)
  (`logs/relink-relocate.log`). One changed byte in one function: exactly that unit
  compiled, 4,662 loaded (`logs/exactness-corpus.log`, "stale guest bytes").

### Host features in the key: pre-translation must run on the playing machine

Measured with an old cache: `round1-work/r2-accept/ct/pristine`, written on the M4 on 28
November by build-r2's `FEXCoreASMTestRunner` (UUID `BD5FCC59-...`). The same binary on the
M6 against a copy of it: compiled 1, and a second bucket appeared next to the M4's
(`89c7690282767752` M4, `18d7193f37556e6a` M6). The two description records differ in
exactly two places (`logs/key-M4-vs-M6.log`):

- host features: the M6 has `CSSC` (FEAT_CSSC), the M4 does not;
- the brand string, "Apple M4" against "Apple M6".

Even if the features were made equal (`HOSTFEATURES` can disable features), the brand
string stays in the key. And any rebuild of the library changes the UUID. So: **a cache is
valid only on the chip model and library build that made it.** Pre-translation therefore
runs on the playing machine, after the game is installed or converted and whenever the
library is updated. A cache shipped from elsewhere is never used (it is not wrong; it is
ignored and pruned after seven days unused). Two smaller points found on the way: the MIDR
words are all zero on macOS and there is one of them (`Source/Common/CPUInfo.cpp:21` counts
CPUs through `/sys`, absent on macOS); and this is also what the guest's CPUID core count
comes from (`CPUID.cpp:1397`): noted under "Things noticed" in the report, not verified.

## 4. Upstream's offline pipeline

Three pieces exist in this tree; one is usable.

1. **Recording which code ran: the code map.** `CodeMapWriter::AppendBlock`
   (`CodeCache.cpp:192`) is called after each compile only for file-backed blocks
   (`Core.cpp:1264`-`1266`), and only the Linux loader and the Windows image tracker install
   a writer (`FEXInterpreter.cpp:572`, `Windows/Common/ImageTracker.cpp:172`). On macOS it
   compiles (it is in FEXCore) but can never write anything: fexmac installs no writer and
   has no file-backed sections (`Internal.h:56`).
2. **Generating caches offline: `FEXOfflineCompiler`.** It loads an ELF or PE with
   FEX's Linux/Windows loaders, calls `CompileRIP` for every block in the code map
   (`FEXOfflineCompiler/Main.cpp:524`) and writes **the section cache** (`FXCC` files,
   `SaveData`, `:533`), not the per-block `DiskCache` this port uses; with
   `IsGeneratingCache` on, `CompileBlock` skips the `DiskCache` store (`Core.cpp:1246`).
   Loading `FXCC` files dies on macOS by design (`CodeCache.cpp:967`). Tried: the macOS
   build forces `BUILD_FEXCORE_ONLY` (`CMakeLists.txt:100`-`106`); with that removed (in a
   copy outside the branch), configuring needs `-DBUILD_FEXCONFIG=OFF` (Qt), and
   `ninja FEXOfflineCompiler` then fails in 59 objects, all in the Linux emulation layer,
   the Linux ELF helpers and the tool itself: `linux/limits.h` (42 times), `sys/epoll.h`
   (10), `elf.h`, `linux/filter.h`, `linux/types.h`, Linux `mcontext_t` fields
   (`logs/offline-compiler-build-summary.log`, `logs/offline-compiler-configure.log`).
   Making it build would mean porting the Linux loader and syscall layer, for an output
   format macOS cannot load.
3. **An older AOT generator, dead code.** `Source/Tools/FEXInterpreter/AOT/AOTGenerator.cpp`
   seeds from ELF symbols, unwind entries, every `E8` call displacement and every `endbr64`,
   translates each with `CompileRIP` on one FEX thread per core, and follows the decoder's
   out-of-unit branches (`ConfigureAOTGen`, `:116`, `:134`). Nothing calls `AOTGenSection`.

**Recommendation: stand alone; reuse ideas, not code paths.** Reuse: `CompileRIP` (already
the experiment's engine), the decoder's external-branch set (`ConfigureAOTGen`; measured
above), the parallel shape (one FEX thread per host thread), and the AOT generator's
seeding heuristics as optional extras when the caller's list is thin (`E8` targets,
`endbr64`). Do not reuse the code map (file identity, and fexmac has no files), the `FXCC`
format, or `FEXOfflineCompiler`. This closes open question 1 of
`docs/macOS-code-cache-design.md`.

## 5. Ordering and options

Pre-translated code is valid only for the process bucket (every code-affecting option) and
the effective ordering flags it was made with. Measured: the corpus cache made with
`TSOENABLED=1` read with `TSOENABLED=0`: 3,079 compiled, nothing loaded
(`logs/exactness-corpus.log`, "options mismatch").

Sets a caller is likely to want, and what pre-translating each costs (time is nearly the
same for all: tso_on within 10% of tso_scalar, `logs/cost-corpus.log`):

| Set | Options | Who |
|---|---|---|
| defaults (scalar ordering) | none (TSOENABLED 1, vector and string 0, MULTIBLOCK 1, MAXINST 5000) | most games; upstream FEX's position |
| everything on | + VECTORTSOENABLED=1 MEMCPYSETTSOENABLED=1 | titles found to need vector or string ordering |
| round 2 recommended | + VECTORTSOSPLIT=3 TSOBARRIERMERGE=1 MEMCPYSETTSOWIDE=1 | if the owner makes them defaults |

Recommendation: pre-translate **one** set per game, the one the caller will run it with;
the caller's per-title setting decides. Pre-translating a second set doubles disk use for
an option the player may never select; if the caller lets players switch, pre-translate
the second set lazily (when the player first selects it, before launching).

**`TSODEFERRED`.** The effective flags are in the entry key (`DiskCacheMacOS.inl:824`) and
change for good at the second thread (`Library.cpp:450`). Measured on the benchmark with
`TSODEFERRED=1` and everything on (`logs/exactness-deferred.log`):

| Cache pre-translated | Then a normal run: compiled / loaded |
|---|---|
| on the main thread alone (state 0) | 20 / 73 |
| on a second `fexmac_thread` (its creation switches: state 7) | 71 / 18 |
| both, into one cache | 3 / 86 (next run 0 / 94) |

So with `TSODEFERRED` a complete pre-translation needs both states (the single-threaded
start-up phase and the rest), and the interface must let the caller say which (question 1).
At the switch the library discards every translation (`Library.cpp:452`); with both states
pre-translated, the code after the switch is loaded instead of compiled.

## 6. Cost

### Inputs

- **Corpus:** 180 of FEX's own C/C++ files (183 compiled; those defining `main` left out of the link) compiled for x86-64 (`-march=znver2`, the PS5's CPU
  family, `-O2`) and linked as one dylib: 1,635,793 bytes of `__text`, 4,685 function
  symbols, 393,139 instructions, 60,259 static block starts (`logs/corpus-build.log`,
  `logs/corpus-cfg.log`, `logs/scripts/build_corpus.py`). Never run: only translated.
- **Benchmark guest:** `unittests/macOS/Bench`, 23,523 bytes of `__text`, 50 functions.
- **Instruction tests:** 2,286 tests, small and dense in vector and unusual instructions.

### Translator time

Per block and per MB, one thread. "Unique" bytes count overlapping units once.

| Input, options, list | Core | Units | Mean per unit | Per MB of unique guest code | Load average (1 min) |
|---|---|---|---|---|---|
| corpus, defaults (MB on, MAXINST 5000), functions | S/P (user-interactive) | 3,078 | 54.5 us | 0.13 s | 9 |
| corpus, tso_scalar MB on MAXINST 500, functions | S/P | 3,079 | 41.3 us | 0.11 s | 11 |
| same | E (background QoS) | 3,079 | 73.1 us | 0.19 s | 11 |
| corpus, tso_on MB on, functions | S/P | 3,079 | 41.9 us | 0.11 s | 11 |
| corpus, tso_scalar MB off, static blocks | S 4.6 us, P 5.3 us, E 7.2 us | 37,181 | 5.3 us | 0.19 s | 20 |
| same, E only (background) | E | 37,181 | 8.8 us | 0.31 s | 18 |
| benchmark, defaults, recorded | S/P | 74 | 24.0 us | 0.08 s | 9 |
| instruction tests, `jit_500_m` (MB on) | mixed (4 processes) | 2,637 | 82.7 us | 0.18 s per MB translated | 8 to 25 |
| instruction tests, `jit_1` (one instruction per block) | mixed | 109,498 | 3.9 us | 0.59 s per MB translated | 8 to 25 |

Sources: `logs/cost-corpus-funcs.log`, `logs/cost-corpus.log`, `logs/cost-asm.log`.
Per-core rows come from classifying each sample by the CPU number at its start and end and
dropping the ones that moved (`logs/scripts/summarize.py`). Loading a cached unit instead
costs 1.6 to 3.4 us on average at user-interactive QoS (the "warm pass" lines): 12 times
cheaper than compiling a multiblock unit (41 against 3.3 us), only about 3 times for a
small multiblock-off block (5.3 against 1.7 us).

Parallel (corpus, functions, tso_scalar, MB on, MAXINST 500, user-interactive threads):
1 thread 130 ms, 4 threads 43 ms, 8 threads 29 ms (4.5x); with defaults 172 ms and 38 ms
(4.6x) (`logs/cost-corpus-funcs.log`). Multiblock off, static blocks: 262, 189, 145, 102,
97 ms for 1, 2, 4, 8, 12 threads (2.7x at 8; small units contend on the shared locks). Six
background-QoS threads were slower than one interactive thread (406 ms), on a loaded
machine. Whole process including the cache flush with `F_FULLFSYNC`: 157 ms (1 thread),
63 ms (8 threads) for the 10.5 MB corpus cache.

### Cache size on disk

`logs/cache-breakdown.log` (`logs/scripts/cache_breakdown.py`):

| Case | Bytes on disk per byte of guest code stored | of which host code | per entry |
|---|---|---|---|
| corpus, MB on, functions | 5.6 (8.7 per unique byte; 10.5 with defaults, `MAXINST` 5000) | 3.1 | 3.5 KB |
| corpus, MB off, static blocks | 16.1 | 6.4 | 614 B |
| benchmark, MB on, recorded | 5.2 | 2.7 | 2.1 KB |

Multiblock-off entries are small and carry a fixed overhead (header, Fossilize framing,
index record) that dominates. The cache also deduplicates: 1,584 of 4,685 corpus function
entries were served by an identical-bytes entry already made (`loaded` in the
pre-translation summary): identical template instantiations and small stubs.

### Estimates

Assumptions: multiblock on, a function-entry list covering 80% of the code, 0.1 to 0.2 s per
MB on one Super or Performance core (the corpus and the instruction tests bound it), 4.5x
on 8 threads, 6 to 10 bytes of cache per byte of code covered.

| Program code | One S/P core | 8 threads | E core only | Cache |
|---|---|---|---|---|
| 10 MB | 1 to 2 s | 0.25 to 0.5 s | 2 to 4 s | 50 to 100 MB |
| 50 MB | 5 to 10 s | 1.2 to 2.5 s | 10 to 20 s | 250 to 500 MB |
| 200 MB | 20 to 40 s | 5 to 10 s | 40 to 80 s | 1.0 to 2.0 GB |

How rough: a factor of 2 either way, probably more on the high side, because:

- every figure was taken on a shared machine (load averages 8 to 130 during the session;
  see each log), and a single corpus of one program's C++;
- game code differs: more vector code (the instruction tests, vector-dense, cost twice the
  corpus per MB), larger functions (more units cut at `MAXINST`), more indirect calls
  (vtables), and data mixed into code sections (wasted entries);
- "MB of code" here is code the list reaches; a 200 MB executable section is not 200 MB of
  reachable code;
- the dedupe rate (34% of entries in the corpus) may be lower in a game;
- compile time grows with unit size: defaults (`MAXINST` 5000) cost about 20% more per MB
  than `MAXINST` 500 on the corpus.

**The 1.0 cache cannot hold the large cases.** Each cache file is limited to 256 MB
(`Library.cpp:782`), and a process writes generation N and reads N - 1 only, deleting older
generations (`docs/macOS-code-cache-design.md`, "Size limit and generations"). A
pre-translated program above about 256 MB of cache would lose its earliest entries while
being written, and play sessions that add entries rotate pre-translated ones out. The index
of every generation in use is read at each start (about 9% of the cache for multiblock
units: 0.99 MB of 10.8 MB in the corpus cache, `logs/cache-breakdown.log`), so a 1.5 GB cache
means reading about 140 MB at start. Round 4 must give pre-translated entries their own
read-only database per game, written by the job and never rotated, read alongside the
read-write one (the core already reads several databases; `DiskCacheRODBNames` is the
upstream mechanism, refused today by the trust model, `docs/macOS-code-cache-design.md`,
open question 2: a database written by the same user in the verified bucket fits the
existing rules), with a size limit sized to the game.

### Commands (for re-measurement on an idle machine)

In the worktree, branch `macos/wp-r3-pretranslation` (experimental commit included):

```
cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DENABLE_LTO=OFF -DENABLE_CCACHE=OFF
ninja -j4 -C build FEXCoreBench_pretrans FEXCoreASMTestRunner_pretrans FEXPretransCorpus
S="/Volumes/External Data/Coding Projects/round1-work/r3-logs/F/scripts"
python3 "$S/build_corpus.py" "$PWD/build" "$PWD/build/pretrans-exp/corpus"     # x86-64 corpus
# the benchmark guest: clang -target x86_64-apple-macos11 (CFLAGS of Scripts/macos_bench.py) kernels.c platform_guest.c,
#   linked -nostdlib -static -e _bench_entry -Wl,-image_base,0x20000000000 -Wl,-no_pie -> build/pretrans-exp/bench-guest.macho
cd build/pretrans-exp
nm -n corpus/corpus-x86_64.dylib | python3 -c "import sys;[print(hex(int(p[0],16)+0x30000000000)) for p in (l.split() for l in sys.stdin) if len(p)>=3 and p[1] in 'tT']" | sort -u > corpus-funcs.txt
python3 "$S/cfg.py" corpus/corpus-x86_64.dylib --offset 30000000000 --blocks-out corpus-static-blocks.txt
"$S/bench_lists.sh" "$PWD/.." "$PWD" bench-lists.log                                  # question 2/3 tables
"$S/cost.sh" "$PWD/.." "$PWD" cost-corpus.log                                         # static blocks
ONLY_FUNCS=1 "$S/cost.sh" "$PWD/.." "$PWD" cost-corpus-funcs.log "$PWD/corpus-funcs.txt" funcs
python3 "$S/asm_pretrans.py" --root ../.. --runner "$PWD/../Bin/FEXCoreASMTestRunner_pretrans" --out asm-full --modes jit_500,jit_500_m,jit_500_tso,jit_1
```

One measurement by hand (defaults, 8 threads, corpus):

```
FEXMAC_EXPERIMENT_PRETRANSLATE=corpus-funcs.txt FEXMAC_EXPERIMENT_NORUN=1 FEXMAC_EXPERIMENT_OUT=o.txt \
FEXMAC_EXPERIMENT_THREADS=8 FEXMAC_EXPERIMENT_QOS=interactive ../Bin/FEXPretransCorpus --code-cache c corpus/corpus-x86_64.dylib
python3 "$S/summarize.py" o.txt
```

## 7. What it cannot cover, and the report after a session

Not covered, all falling back to run-time translation exactly as today:

- **Targets computed at run time** that the list and the closure miss: jump tables (the
  benchmark's 24 to 35), vtable and callback targets not in the list.
- **Code generated or modified while running.** The key is the bytes, so a pre-translated
  entry for bytes that the guest later changes is simply not found for the new bytes
  (measured on the self-modifying-code tests with page-protection detection, complete and
  half lists: no result changed, `logs/asm-pretrans-smc-mtrack.log`). Code the guest writes
  into fresh memory was never in any list.
- **Blocks the cache never stores:** untranslatable instructions, single-step translations
  with the trap flag set (the key has the flag; the pre-translating thread runs with it
  clear), custom IR handlers and force-TSO ranges (`DiskCacheMacOS.inl:838`).
- **Anything the caller's list misses**, and everything after a library update or on another
  chip model (question 3).

Measured that an incomplete list keeps results identical: every second recorded entry
only, 2,286 instruction tests, two modes: 0 result differences, 1,083 and 201 blocks
compiled at run time (`logs/asm-pretrans.log`, "incomplete"); the benchmark from function
symbols only: checksums right with 458 (multiblock off) or 30 (on) blocks compiled
(`logs/bench-lists.log`).

**Reporting after a play session.** The counters exist (`fexmac_context_get_counters`:
`blocks_compiled`, `blocks_loaded`). Round 4 adds the addresses: a bounded log, kept by
the library, of each address at which a playing context compiled instead of loading (the
lookup-cache miss in `CompileBlock` is the place, `Core.cpp:1131`; the experiment's
recorder sits exactly there), returned by `fexmac_context_get_missed_entries` as image
offsets for the caller's registered image ranges, with a count per address and a flag for
"not cacheable" (so the caller does not add those). The caller merges them into its list
and re-runs pre-translation for the new entries only. Ratio to show a user:
`blocks_loaded / (blocks_loaded + blocks_compiled)` for the session.

## 8. Where the list comes from

From task D's reading of AnyPS5-ARM's `native-arm64` converter
(`round1-work/r3-reports/D-converter-facts.md`, read for this design, re-read at the end):

- It knows **function entries**: the ELF entry point, init arrays, every defined function
  symbol, relocation targets in executable segments, direct call targets and RIP-relative
  `lea` targets in code; and per function the instruction addresses it reached, including
  jump-table targets it recognised. It knows **no sizes**.
- It **persists only the entries**: a sorted table `aps5_guest_functions` of image offsets
  (and the same offsets in local `g_<offset>` symbol names, which survive linking, checked
  on the M6). Block starts and jump-table targets are not written anywhere.
- Addresses are **offsets from the lowest PT_LOAD**; the image slides every launch.
- Its list is imperfect both ways: entries that are not code (DOOM: 630 "undecodable" and
  privileged instructions), and missing targets (the benchmark's `dfa` jump table).

How to pass it without its code entering this repository: a **neutral list format defined
here** (MIT) and read by the runtime; a small change in a fork of AnyPS5 (GPL, in that
fork) writes it from what its discovery already holds. Proposed format, text, one line per
entry:

```
# fexmac-entries 1
image <sha256 of the executable segments as loaded> <image size>
<hex image offset> [F|B|I] [<hex size>]
```

`F` function entry, `B` block start, `I` indirect target (jump-table target or
address-taken function). The image hash lets the runtime refuse a list made for another
build of the game before translating anything. Reading their `aps5_guest_functions` table
out of a linked app is possible as a stopgap for an experiment (option 1 in D's note), but
it carries only function entries and depends on their internal names. The session report
(question 7) writes the same format, so the list improves from play without their tool.
This is the shape D recommends (its section 5, options 2 and 4).

## Exactness: every way pre-translation could change behaviour

Pre-translation must not change what the guest computes, where a fault or stop is
reported, or the guest state reported with it. The invariant the design keeps: **for every
address X at which a run misses, the unit the run gets is the unit the run would have
compiled at X.** Each risk, and what the design does:

| Risk | Why it could change behaviour | What the design does | Evidence |
|---|---|---|---|
| Block boundaries differ from run-time discovery | A unit from F covering B, used where the run would have started a unit at B, moves where stop requests, ordering acknowledgements and self-modifying-code single-stepping act | Lookups stay lazy and by exact address: the playing context loads an entry only on a miss at the address it was made from; nothing is preloaded into the lookup cache; the job runs in its own context. Boundaries are then those of the run itself | Keys and bytes of pre-translated entries equal those of an ordinary cold run (505/505, 77/77; one per-process field differs as between two cold runs): `logs/exactness-bench.log` |
| A pre-translated unit translated with different state | The trap flag, Mono flags, code-segment mode, writability and effective ordering are in the key or decide decoding | The job's thread is a fresh `fexmac_thread` (64-bit, trap flag clear); the request names the ordering state; the caller maps the guest as at run time. Anything that differs only misses | Writable mismatch: 0 hits; options mismatch: 0 hits (`logs/exactness-corpus.log`); `DISKCACHEVALIDATION` gives the same 12 and 10 mismatch lines as for an ordinary cache (`logs/exactness-bench.log`) |
| Self-modifying-code detection for pages translated but never executed | In the translating process, every translated page is write-protected (`Core.cpp:1240`, `Memory.cpp:473`); a game writing data on such a page would take code-write faults it would not otherwise take | The job's context is destroyed before play; in the playing context pages are protected only when a block is loaded or compiled from them, as today (`Core.cpp:1142` marks pages on a cache hit too) | Self-modifying-code tests with `SMCCHECKS mtrack`, complete and half lists: 0 differences (`logs/asm-pretrans-smc-mtrack.log`) |
| Code changed between pre-translation and run (or during the run) | A stale translation would run old code | The entry key and the full guest hash are of the bytes (`DiskCache.cpp:651`-`670`); changed bytes miss and are compiled. In-run changes use the existing invalidation | One changed byte: that unit compiled, the rest loaded (`logs/exactness-corpus.log`) |
| `TSODEFERRED`'s switch discarding translations | Entries made in one ordering state must not be used in the other | The effective flags are in the key (`DiskCacheMacOS.inl:824`); the switch discards everything in memory (`Library.cpp:452`) and later lookups find only entries of the new state. The request names which state(s) to make | Table in question 5 (`logs/exactness-deferred.log`) |
| Entry not mapped, not executable | The translator could read unmapped memory | `QueryGuestExecutableRange` refuses it (`Memory.cpp:425`-`470`); the core makes a fault block (logs "NoExec instruction in entry block") and stores nothing. The job should check the memory map first and report `refused_unmapped` | `logs/exactness-corpus.log` (entry below the image) |
| Entry whose bytes are not code | Data decoded as instructions | Translated as the run would at that address; stored only if every sub-block decodes cleanly (`DiskCache.cpp:658`); used only if a run ever misses there, in which case it is exactly what the run would make. Reported, so the caller can drop it | Zero-filled tail of the mapping: compiled, not stored; 30 non-code static block starts in the corpus never stored (`logs/cost-corpus.log`) |
| Entry in the middle of an instruction | A wrong decode | Same as above: an entry for address X is only ever used for a miss at X with the same bytes. Costs disk space only | Function + 1 and + 2: stored as their own entries, found again by a second pass, never used by any run (`logs/exactness-corpus.log`) |
| Untranslatable instruction at an entry | The run reports an invalid-opcode fault there (`Core.cpp:1072`-`1100`) | `CompileBlock` returns 0 and stores nothing; the run makes the same fault | Instruction tests `mov_fs`, `tf_int80`, `32bit_syscall`: compiled at run time, `queued 0`, results unchanged (`logs/asm-pretrans.log`) |
| Entries never cached by design | A cached block would shadow a custom IR handler or a force-TSO list | Unchanged: `MayUseCache` refuses them on both store and load (`DiskCacheMacOS.inl:838`); the job reports them | Reading only (no test guest uses them) |
| Damaged or planted pre-translated database | Executing a bad entry | The same checks as every cache file (`docs/macOS-code-cache-design.md`, "Rejection"), and the same trust model; a pre-translated database is not trusted more | Not run on a pre-translated database (test 6 below) |

## 9. Tests for round 4

Each with how it can fail (each must be shown to fail once, by breaking the thing it
guards):

1. **Complete list, nothing compiled.** Benchmark: record a run, pre-translate the record in a
   fresh context, run: `blocks_compiled == 0`, checksums right; for defaults, everything on,
   and multiblock off. Fails if the job stores nothing (break: skip the flush), stores under
   another key (break: pre-translate with a different `MAXINST`), or loading is not reached.
2. **Function list, measured residue.** Benchmark from its 50 symbols with the closure: run
   compiles at most the known jump-table and post-`syscall` entries (today 30); fails if
   the closure is broken (more compile) or the residue silently grows.
3. **Incomplete list, identical results.** Instruction tests, every second entry, all modes:
   results equal to the plain run (today 0 differences). Fails if a pre-translated entry is
   served for the wrong address or bytes (break: drop the guest-hash check for pre-translated
   entries and patch one byte between job and run).
4. **Stale bytes.** Pre-translate, change one byte of one function, run: exactly that unit
   compiled, results right (today 1 of 4,663). Fails if the entry is loaded anyway.
5. **Mismatched cache rejected.** Pre-translate with one option set and run with another, with
   another `MULTIBLOCK`, with code pages writable, with a different library build (relink the
   test host), and with an M4 cache copied in (`round1-work/r2-accept/ct/pristine`): each
   compiles everything and loads nothing. Fails if any part of the key is dropped.
6. **Damage.** `Scripts/macos_code_cache_tests.py` (37 damage cases, 300 random) run on a
   pre-translated database, including the new read-only one: right results every time. Fails
   if the pre-translated database is trusted more than the read-write one.
7. **Byte identity.** Entries from pre-translation and from an ordinary cold run of the same
   code: same keys, bytes equal except the per-process field also seen between two cold runs
   (today 505/505 and 77/77); `DISKCACHEVALIDATION=1` warm run reports the same mismatches as
   on an ordinary cache (today 12 and 10). Fails if the job translates with different state
   (break: set the trap flag on the job's thread).
8. **Exact faults.** `Scripts/macos_fault_diff.py` and the fault-handling C tests with a
   pre-translated cache for their guests: the same four known differences, no new ones.
   Fails if a pre-translated unit has different boundaries from the one the run would make
   at that address.
9. **`TSODEFERRED`.** The table of question 5: both states pre-translated give 0 compiled
   on the second run; the deferred-switch tests (`deferred-*`, `FEXCoreOrderingSwitchTest`)
   pass with a pre-translated cache. Fails if the job's state is not the requested one.
10. **Non-code entries.** A list with unmapped, non-executable, mid-instruction, zero-filled
    and data addresses: the job reports each reason, never crashes, never stores an entry
    that a run at a real entry would load. Fails if an unmapped entry faults the job.
11. **Cancel and size.** Cancel half-way: the cache stays valid and the next run loads what was
    stored. Pre-translate more than one file's worth: nothing deleted, every entry loadable
    (fails today: rotation).
12. **Separate context.** Pre-translate, destroy the context, create the playing one: pages are
    not write-protected and the lookup cache is empty at start (a guest write to a
    pre-translated page takes no code-write fault, `CodeWriteFaults` 0). Fails if state leaks
    between contexts.

## What round 4 would build, in order

1. **The job call** `fexmac_pretranslate` on a dedicated context (question 1), with the
   refusal reasons and the report; multiblock-on translation of function entries plus the
   decoder's closure (external direct targets, post-`syscall` and `MAXINST` continuations,
   direct-call targets); block-start derivation for multiblock off. Tests 1, 2, 7, 10.
2. **Storage that holds a game:** a per-game read-only pre-translated database in the
   verified bucket, never rotated, read with the read-write one, its own size limit. Tests 5,
   6, 11.
3. **The session report:** the missed-entry log and its call, in image offsets. Test 3 and
   the feedback loop.
4. **The list format** and its reader, with the image hash check; the AnyPS5 fork side
   writes it (in their fork, not here). Test 4.
5. **`TSODEFERRED` states** in the request. Test 9.
6. **Parallel translation** (threads and QoS in the request), measured again on an idle
   machine. Then test 8 and 12 over everything.
7. Later, only if wanted: a background job inside a playing context, which needs a core path
   that compiles and stores without publishing.
