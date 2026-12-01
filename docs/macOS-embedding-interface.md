# macOS: embedding the core through fexmac

The translator core (`FEXCore`) does not run programs on its own. Something has to load
the guest program, give it memory, answer its system calls and catch its faults. On Linux
that is FEX's process emulation layer, which this port does not build. On macOS the
embedder is whatever wants x86-64 code translated: the test tools today, a console
compatibility layer such as AnyPS5 later.

`fexmac` is the C interface for that embedder. It lives in `Source/Embedding/`:

| File | What it is |
|---|---|
| `include/fexmac.h` | The public header. C and C++, opaque handles, only C types and `<signal.h>`. |
| `Library.cpp` | Contexts, threads, guest state, running guest code, system calls, invalidation, locking. |
| `Options.cpp` | The supported options and their value rules. |
| `Faults.cpp` | Host fault classification and handling, and the signal-handler contract. |
| `Memory.cpp` | The guest memory map, executable ranges for the translator, write protection of translated code, page-fault details. |
| `fexmac_testing.h` | Test-only hooks, compiled only into the `fexmac_testing` build. |
| `tests/` | `CApiTest.c` and `FaultHandlingTest.c` (`fexmac_c_test`), `HookTest.c` (`fexmac_hook_test`), `TestSupport.c`. |

## What the library does for the embedder

| Duty | Why | Where |
|---|---|---|
| Set up the core's configuration from the embedder's options, checking every option against a supported list | The core's own loaders turn a bad number into 0, and some options stop the process without FEX's Linux front end | `fexmac_context_create`, `Options.cpp` |
| Detect host features, create the context, give it a system call handler and a signal delegator, call `InitCore` | Required by the core | `fexmac_context_create` |
| Provide descriptor tables (GDT and LDT, 8192 null entries) and a 64-bit code segment | Segment loads read them | one table per context |
| Create a thread state per guest thread, allocate its call and return stack with guard pages | Guest `call` and `ret` crash without the stack | `fexmac_thread_create` |
| Reset the call/return stack pointer when it runs into a guard page | Deep recursion and unmatched `call`/`ret` otherwise crash | `fexmac_handle_fault` |
| Call the allocator's per-thread initialisation on each host thread that creates or runs guest threads | Required before a thread allocates | `fexmac_thread_create`, `fexmac_thread_run` |
| Set `SynchronousExceptionHandler` and turn what it reports into a stop reason | The core calls it for `hlt`, `ud2`, `int3` and the like | `fexmac_thread_run` |
| Move `rip` past `syscall`, prefixes included | The core leaves `rip` on the instruction | system call handler |
| Discard stale translations, holding the core's invalidation lock, for every thread | Self-modifying code loops forever otherwise; the core asks through `InvalidateGuestCodeRange` | `fexmac_invalidate` and the core's callback |
| Catch alignment faults in translated code and pass them to the core | Misaligned atomic operations fault on ARM64 and the core rewrites them | `fexmac_handle_fault` |
| Resume the translator at its restart point when it runs into the end of its scratch buffer | Large blocks crash otherwise | `fexmac_handle_fault` |
| Turn a guest memory access fault in translated code into a `GUEST_FAULT` stop, with the guest state written back from the host context and x86 page-fault details | The process died otherwise | `fexmac_handle_fault`, `Memory.cpp` |
| Keep the guest's view of its memory (protections per 4K guest page) and answer the core's executable-range queries from it | Fetch faults, #PF details, write protection of code | `fexmac_memory_*` |
| Write-protect translated pages and discard their code when the guest writes them (`SMCCHECKS mtrack`) | Self-modifying code without a check in every block | `fexmac_handle_fault`, `Memory.cpp` |
| Stop a running thread at a safe point when another thread asks | Embedders suspend threads (signals, garbage collection, debugging) | `fexmac_thread_request_stop` |

Still the embedder's job: mapping guest memory at the addresses the guest expects (guest
addresses are host addresses; the library does not allocate guest memory), loading the
program, and answering system calls.

## The interface

```c
fexmac_result fexmac_context_create(const fexmac_config*, fexmac_context**);
fexmac_result fexmac_context_destroy(fexmac_context*);
fexmac_result fexmac_cpuid(fexmac_context*, uint32_t function, uint32_t leaf, uint32_t out[4]);
fexmac_result fexmac_invalidate(fexmac_context*, uint64_t address, uint64_t size);

fexmac_result fexmac_thread_create(fexmac_context*, fexmac_thread**);
fexmac_result fexmac_thread_destroy(fexmac_thread*);
fexmac_result fexmac_thread_get_state(fexmac_thread*, fexmac_x86_state*);
fexmac_result fexmac_thread_set_state(fexmac_thread*, const fexmac_x86_state*);
fexmac_result fexmac_thread_run(fexmac_thread*, fexmac_stop*);
fexmac_result fexmac_thread_request_stop(fexmac_thread*);          /* async-signal-safe */

fexmac_result fexmac_memory_map(fexmac_context*, uint64_t address, uint64_t size, uint32_t prot);
fexmac_result fexmac_memory_protect(fexmac_context*, uint64_t address, uint64_t size, uint32_t prot);
fexmac_result fexmac_memory_unmap(fexmac_context*, uint64_t address, uint64_t size);
fexmac_result fexmac_memory_query(fexmac_context*, uint64_t address, uint32_t* prot, int* mapped);
fexmac_result fexmac_memory_write_begin(fexmac_context*, uint64_t address, uint64_t size);
fexmac_result fexmac_memory_write_end(fexmac_context*, uint64_t address, uint64_t size);
uint64_t      fexmac_memory_code_write_count(fexmac_context*);

fexmac_result fexmac_install_fault_handlers(void);
int           fexmac_handle_fault(int signal, siginfo_t*, void* ucontext);

fexmac_result fexmac_context_get_counters(fexmac_context*, fexmac_translation_counters*);
fexmac_result fexmac_context_cache_identity(fexmac_context*, char* buffer, size_t size);  /* 2.2 */
fexmac_result fexmac_context_flush_cache(fexmac_context*);
fexmac_result fexmac_before_fork(fexmac_context*);
fexmac_result fexmac_after_fork(fexmac_context*, int child);

/* 2.3: host calls and guest calls (see "Host calls and guest calls") */
fexmac_result fexmac_host_call_add(fexmac_context*, uint64_t address, fexmac_host_fn, void* user_data);
fexmac_result fexmac_host_call_add_range(fexmac_context*, uint64_t first, uint64_t stride, uint64_t count,
                                         fexmac_host_fn, void* user_data);
fexmac_result fexmac_host_call_remove(fexmac_context*, uint64_t address);
fexmac_result fexmac_thread_call(fexmac_thread*, fexmac_guest_call*, fexmac_stop*);
fexmac_result fexmac_thread_call_abandon(fexmac_thread*);
uint32_t      fexmac_thread_call_depth(fexmac_thread*);
```

The header documents every function. The design decisions:

- **Every call returns a result code.** A C caller has no other way to learn about a bad
  option, a busy thread or a dead handle.
- **Structures the caller allocates carry `struct_size`** (`fexmac_config`,
  `fexmac_x86_state`, `fexmac_stop`, each with an `_init` function). The library accepts
  only sizes of layouts it knows and otherwise returns `FEXMAC_ERROR_INVALID_ARGUMENT`
  having read and written nothing, so an uninitialised structure is refused rather than
  written past. A later minor version that grows a structure keeps accepting the older
  sizes; a program built against a newer header than its library gets
  `INVALID_ARGUMENT` for a structure that grew.
- **Versions.** A program must refuse to run if `fexmac_version() >> 16` differs from
  `FEXMAC_VERSION_MAJOR`, and should check that the minor part is at least the one it
  was built with. 2.0 is the first version with `struct_size` fields; the 1.x headers of
  the development branch had different layouts and nothing built against them is
  compatible. 2.1 added `fexmac_context_mark_memory_shared` and
  `fexmac_context_ordering_deferred`. 2.2 (round 4) grows `fexmac_config` from 72 to 96
  bytes (`guest_cpu_count`, `reserved3`, `cache_build_identity`,
  `cache_build_identity_size`) and adds `fexmac_context_cache_identity`; a 72-byte
  config is still accepted and gets the defaults for the new fields (`abi` of
  `fexmac_library_test`, `cpu-count-old-config`). 2.3 (round 4) adds host calls and guest calls ("Host
  calls and guest calls" below) and grows `fexmac_config` by `return_page_address`.
- **Floating-point mode at the boundary (2.2 behaviour, round 4 A3).** While guest code
  runs, FPCR holds the guest's mode: rounding and flush-to-zero from MXCSR (also the x87
  rounding with `X87REDUCEDPRECISION`, which shares FPCR's rounding field with MXCSR's),
  denormals-are-zero as FPCR.FIZ, plus the translator's own AH and NEP bits. Embedder code
  never runs in it:
  - an MXCSR given with `fexmac_thread_set_state` is in force from the first block (the
    run sets FPCR from it before entering translated code);
  - the system call callback, the log callback (also when the core logs while
    translating for a running thread) and an embedder signal handler the library chains
    to run with the FPCR the host thread had when it entered `fexmac_thread_run`, not a
    fixed default; after `fexmac_thread_run` returns, however the run ended (system call,
    fault, stop request, `hlt`), that FPCR is back;
  - when guest code runs again (after the callback, or in the next run) the guest's mode
    is back, as the guest left it: a get_state/set_state of the unchanged state keeps
    it, a set_state that changes MXCSR (or, with `X87REDUCEDPRECISION`, the x87 rounding
    bits) sets it, also from inside the callback.
  Cost: a system call round trip is 36 ns on the Super/Performance cores at
  user-interactive QoS when the guest's mode equals the host's (the FPCR writes are
  skipped), 56 ns when it differs (two FPCR writes), against 36 ns before (load about
  2.5; `fexmac_syscall_bench --qos user-interactive [--mxcsr 0x1f80]`). **Signals the
  library does not handle** (SIGALRM, SIGUSR1, a profiler's SIGPROF, ...) are delivered
  by the kernel straight to the embedder's handler, which then runs in the mode of the
  code it interrupted: the guest's, translator bits included (measured: FPCR 0x1c00006
  for a guest in round-toward-zero with FTZ). Such a handler that does floating-point
  work must set FPCR itself (save it, set the host's mode, restore it before returning);
  the kernel restores the interrupted FPCR from the signal context on return either way.
  Since the round 4 review, `fexmac_host_fp_mode_enter` / `fexmac_host_fp_mode_leave`
  (2.2, with a `fexmac_fp_mode_save` the handler keeps on its stack;
  async-signal-safe) do exactly that: between them FPCR and FPSR are the host's, after
  leave the interrupted code's (`fp-signals`, with a real SIGUSR2 during guest code).
  **Exception flags (FPSR)** are separated at the same points (review): the callbacks
  and the code after the run see only the host's own sticky flags, not the IXC, UFC and
  IDC the guest raised (`fp-status-flags`; before, the host saw 0x90 in the callback and
  0x92 after). Cost: about +7 to +10 ns per system call round trip when the guest's mode
  is the host's (40 to 47 to 50 ns), +4 ns when it differs (61 to 65 ns), Performance
  cores, user-interactive, load about 11; Efficiency cores too noisy (minima +11 ns).
  The guest never sees exception flags: MXCSR's status bits always read as 0 (an
  upstream FEX limit; Rosetta 2 reports them).
  Tests: `fexmac_library_test fp-*` (each rounding mode, FTZ and DAZ separately, with a
  computation whose result differs in each; from two host modes).
- **Logical CPU count (2.2, round 4 A2).** The guest is told the host's active logical
  CPU count (`sysctl hw.activecpu`; the core counted through Linux's `/sys` before and
  reported one), or `fexmac_config.guest_cpu_count` (1 to 64): one package, one thread
  per core, the same count in CPUID leaves 1 (EBX[23:16], HTT above one), 4
  (EAX[31:26] + 1), 0xB and 0x1F (an SMT level of one thread and a core level of the
  count, `ceil(log2(count))` id bits) and 0x80000008 (ECX); leaf 0 reports up to 0x1F.
  Each `fexmac_thread` gets a logical CPU number when it is created: the lowest one no
  live thread of the context has, or, with more threads than CPUs, the next one in
  turn. It stays the thread's and is what the guest reads as the APIC id (leaf 1
  EBX[31:24]), the x2APIC id (0xB/0x1F EDX), `rdtscp`'s TSC_AUX and `rdpid` (both were
  a compiled-in 0; the code cache port revision is 8 for that). It is not the host CPU
  the thread runs on: macOS has no public way to ask, and a guest wants stable numbers
  below the count. `fexmac_cpuid` from a system call callback reports that thread's
  numbers, elsewhere CPU 0's. Tests: `fexmac_library_test cpu-count-*` (through
  `fexmac_cpuid` and guest `cpuid`/`rdtscp`/`rdpid`).
- **Guest state** (`fexmac_x86_state`): general registers, `rip`, `rflags` as `pushf`
  would see it, FS and GS bases, the six segment selectors (setting `cs`, `ds`, `es` or
  `ss` reloads that segment's base from the descriptor table), MXCSR and `mxcsr_mask`
  (0xFFFF), x87 control, status and abridged tag words, `fip`, MM0 to MM7 in physical
  order, XMM and the upper halves of YMM. `fop` and `fdp` are not tracked by the core:
  always 0, ignored on set. Get, set, get gives identical state (tested).
- **System calls: a callback, with stopping and restarting.** Without a callback every
  `syscall` stops the run with `FEXMAC_STOP_SYSCALL`. A callback answers the call in
  place and returns `RESUME`, `STOP` (leave the run; running again continues), or
  `RESTART` (run the same `syscall` again with the state the callback set, as a kernel
  restarts an interrupted call). The callback sees `rip` after the instruction. The core
  leaves `rip` at the start of the instruction and has just stored the next instruction's
  address in `rcx`, as `syscall` does; the library takes the length from there, so a
  prefixed `syscall` (`48 0F 05`) resumes correctly. `fexmac_stop.instruction_address`
  names the instruction that stopped the run.
- **What a callback may do.** Read and write its own thread's state; create threads (the
  intended embedder handles `clone` there) and set their state; destroy other threads
  that are not running; invalidate; call `fexmac_cpuid`. It may not run any thread (that
  would nest a second dispatcher on the same host stack) or destroy its own thread
  (it is running); both return `FEXMAC_ERROR_BUSY`.
- **Leaving the dispatcher uses the core's own exit**, not `longjmp`. The dispatcher
  saves its stack pointer on entry (`ReturningStackLocation`) and has a stop handler that
  restores the host's registers and returns from `ExecuteThread`; Linux FEX uses it to
  stop threads. The library resets the stack to the saved location and jumps there, only
  from the system call and synchronous exception handlers, where the core has already
  written the guest registers back.
- **Stop reasons:** `SYSCALL`, `HALT` (a user-mode `hlt`, which the core reports as a
  general protection fault at the instruction) and `GUEST_FAULT` (an exception the core
  detects itself, with vector, signal, `si_code`, error code and address) and
  `UNSUPPORTED_INSTRUCTION`: the translator cannot translate the instruction at
  `instruction_address` although x86 may define it (`int 0x80` in 64-bit mode, `mov` to
  fs or gs, `o16 iret`, ...), as opposed to a guest #UD such as `ud2`, which is a
  `GUEST_FAULT` with si_code 2. It is filled like #UD (SIGILL, vector 6, si_code 0) so a
  host can still deliver it as one. Before this the host crashed at address 0.
  `GUEST_FAULT` with trap 14 is a guest page fault (see "Guest memory faults" below) and
  `REQUESTED` answers `fexmac_thread_request_stop`. The stop record (`fexmac_stop`, 48
  bytes) has `access` (`FEXMAC_ACCESS_READ`, `_WRITE`, `_EXECUTE` for a page fault, 0
  otherwise) after `fault_address`; it was added to the 2.0 layout before 2.0 shipped,
  and the 40-byte draft size is refused (`abi`).
- **Every stop leaves the dispatcher the same way**, through its stop handler with the
  stack pointer reset to where the dispatcher saved it on entry, and every run enters it
  afresh. So after any stop the host stack and the call/return stack are consistent and
  the embedder may run again from `rip`, or set any state first (a signal frame it
  built). This is also why the core's untranslatable-code route, which reaches the
  synchronous-fault entry without resetting the host stack (`UntranslatableFault` in
  `Core.cpp`), needs nothing more: the library never resumes in place from that entry.
- **One context per process.** The core's configuration, its log hooks and the fault
  handlers are process-wide, so a second `fexmac_context_create` returns `BUSY` until the
  first context is destroyed. A context can be destroyed and created again. A failed
  create leaves nothing process-wide changed, log hooks included. **Destroy gives the
  memory back** (round 4 A4): every host page the library changed for itself (write
  protection of translated code, a `FEXMAC_WRITE_FORCE` window left open) gets the
  protection its registration gives it again, so the embedder can write its memory
  natively or register it with a new context. Before, translated pages stayed read-only
  after destroy (round 3 `destroy_prot.log`). Tests: `fexmac_library_test
  destroy-protections` (native writes after destroy, caught by the test's own handler)
  and `unmap-protections`. **The rule is: report an unmap with `fexmac_memory_unmap`
  before `munmap`.** After an `munmap` the library was not told about, destroy may change
  the protection of whatever is mapped there by then, and can make it writable. As a best
  effort it changes a page back only if its memory object id (`mach_vm_region_recurse`,
  recorded when the library changed it) is still the one it protected
  (`destroy-foreign-mapping`), but the kernel reuses object ids: the final review of round 4
  mapped the same file again (3 of 20 made writable) or a new anonymous mapping after one
  read (5 of 20) at the address, so this is not a guarantee. Nothing the library can read
  identifies "still my mapping" reliably on memory the embedder owns.
- **Code buffers.** Translated code goes into the context's code buffers (16MB first,
  each next one twice the last, up to 128MB, each ending in an inaccessible 16K page).
  The first is made with the context's first `fexmac_thread_create`; if it cannot be
  made (`mmap` of `MAP_JIT` memory fails, or the guard page cannot be placed), that call
  returns `FEXMAC_ERROR_OUT_OF_MEMORY` with the reason logged (`Couldn't make a 16 MiB
  code buffer: couldn't ... (errno ...)`) and a later call can try again (both causes
  tested, the guard with the kernel refusing the real mapping:
  `fexmac_library_hook_test code-buffer-guard-*`; the failed buffer is freed). Later buffers
  are made while translating, where there is no way back to the embedder: a failure then
  ends the process with that message at assert level. One block may have at most 64MB
  of host code (half the largest buffer, so it always fits a fresh one): the translator
  gives up on larger blocks, a code-cache entry claiming more is rejected (and the
  block compiled instead), and the core never retries buffers for a size that cannot
  fit. The pointer to the current shared buffer is read (at every thread creation and
  translation) and replaced under one lock since round 4; before, thread creation read
  it unlocked while a translating thread could replace it, a data race
  ThreadSanitizer reports (`code-buffer-creation-race`).
- **Locking.** One registry lock guards the tables of live handles, every thread's
  running and in-callback flags and every context's count of calls in progress, so a
  handle check and the state change that follows it are one step: a destroy that races
  with a run either waits for the run to end (`BUSY`) or happens wholly before it (the
  run then gets `INVALID_HANDLE`), and a context is never destroyed while
  `fexmac_thread_create`, `fexmac_cpuid` or `fexmac_invalidate` uses it. A context's
  thread-list lock is taken after the registry lock, never before. A handle is
  recognised as dead until its memory is reused for a new handle of the same kind.
- **Logging.** The log callback is called on any host thread but never from a signal
  handler: a core message produced while the library handles a fault is written to
  standard error with `write(2)` instead. The callback must not call the library: the
  core can log while the library holds its registry lock, so calls from inside the
  callback are refused (`BUSY`, or NULL and no effect for the functions without a
  result) instead of deadlocking.

## Options

Only these 18 options are accepted; any other name, and any value that does not fit the
option's rule, gives `FEXMAC_ERROR_BAD_CONFIG`. Names are the core's environment-variable
name without `FEX_`, or its configuration-file name. Numbers are decimal or `0x`
hexadecimal; a leading 0 is refused rather than read as octal.

| Option | Values | Notes |
|---|---|---|
| `MULTIBLOCK` | 0, 1 | |
| `MAXINST` | 1 to 2^31-1 | instructions per block |
| `TSOENABLED`, `VECTORTSOENABLED`, `MEMCPYSETTSOENABLED`, `HALFBARRIERTSOENABLED` | 0, 1 | x86 memory-ordering emulation (software; macOS has no hardware mode for ordinary processes). Stack accesses are ordered too (RSP as base, `push`/`pop`/`call`/`ret`/`enter`/`leave` under `TSOENABLED`, vector ones and `movntdqa` loads under `VECTORTSOENABLED`; since round 4). Non-temporal stores stay plain, as x86 orders them only weakly (`docs/macOS-port-status.md`, "Known limits") |
| `VECTORTSOSPLIT` | 0 to 3 (bit mask) | default 0. With `VECTORTSOENABLED`: vector-register loads (1) and stores (2) of 4 or 8 bytes as one acquire load or release store through a general register, no barrier; every access stays one access. Bits 4, 8 and 16 (16-byte accesses as two halves, not atomic) are accepted only by the testing build (`docs/macOS-port-status.md`, "Cheaper vector ordering") |
| `TSOBARRIERMERGE` | 0, 1 | default 0: one `dmb ish` instead of a vector load's `dmb ishld` and the next vector store's `dmb ish` when only register-only operations lie between |
| `VECTORTSOPREFETCH` | 0, 1, or a multiple of 8 from 8 to 4096 | default 0. With `VECTORTSOENABLED`, before each vector store's barrier, a prefetch-for-store (`prfm pstl1keep`): 1 of the store's own address (the form to use), 8 to 4096 of the address that many bytes beyond it (measurement only: it can take another thread's cache line and slowed per-thread data laid out D bytes apart up to 3.2 times). A hint: ordering, atomicity and results are those of the barrier form (round 3; `docs/macOS-port-status.md`, "Why ordered vector copies are slow on the fast cores") |
| `VECTORTSOLRCPC3` | 0, 1 | default 0. With `VECTORTSOENABLED`, on a host that implements FEAT_LRCPC3 only: naturally aligned vector loads and stores of 1 to 16 bytes as `ldapur`/`stlur` (SIMD&FP) instead of a plain access and a barrier. No Apple chip so far reports FEAT_LRCPC3 (M4, M6): on them it changes nothing, and the code has **never executed** (encoding tests only) |
| `MEMCPYSETTSOWIDE` | 0, 1 | default 0. With `TSOENABLED` and `MEMCPYSETTSOENABLED`: `rep movs`/`stos` in 8-byte acquire loads and release stores instead of one pair per element; every access ordered as before (`docs/macOS-port-status.md`, "String instructions in wider ordered units") |
| `GUESTMEMORYALIASED` | 0, 1 | default 0. Declares that guest memory is reachable through more than one virtual address; every `rep movs` then copies element by element (see "Aliases" under "Self-modifying code") |
| `TSODEFERRED` | 0, 1 | default 0. 1: no ordering emulation while the context has one guest thread; switched on for good at the second thread or `fexmac_context_mark_memory_shared` (see "Ordering deferred while single-threaded"). Nothing is deferred when `TSOENABLED` is 0 |
| `SMCCHECKS` | `none`, `mtrack`, `full` (or 0, 1, 2) | default `mtrack`: with no guest memory registered nothing is detected (the embedder calls `fexmac_invalidate`, as before package D); with memory registered, translated pages are write-protected (see "Self-modifying code"). `full`: a check of the guest bytes before every instruction, everywhere. `none`: nothing |
| `X87REDUCEDPRECISION`, `HIDEHYPERVISORBIT` | 0, 1 | |
| `HOSTFEATURES` | `off`, or comma-separated `disable*` names the core knows | `enable*` names are refused: they force a feature on whether the host has it or not (`enablesve` dies with SIGILL on an M4) |
| `SOFTWARERNG` | 0, 1 | RDRAND and RDSEED from `arc4random_buf`; no Apple chip so far has FEAT_RNG, so without it the guest CPUID offers neither |
| `DISKCACHEMAXFILESIZE` | 1 to 2^63-1 | size limit of each code cache file (default 256MB, set by the library); only with the cache on |
| `DISKCACHEVALIDATION` | 0, 1 | compiles each cached block as well and logs differences; diagnosis only |
| `SILENTLOG`, `DUMPGPRS`, `DISABLETELEMETRY` | 0, 1 | `DISABLETELEMETRY` defaults to 1 |
| `IS64BIT_MODE` | 1 | 32-bit guests cannot have the memory they need on macOS |

Everything else is refused on purpose, for example `DISKCACHE` and `DISKCACHEPATH` (the
code cache is switched on with the `code_cache_*` config fields, below),
`STRICTINPROCESSSPLITLOCKS` (always on: see "Fault handler locks"), `GDBSERVER`,
`SINGLESTEP`, `JITFEATURES`. To add one, give it
the narrowest rule in `Options.cpp` and list it here.

## Host faults and signal handlers

### Telling faults apart

macOS reports a misaligned atomic access and an access to a protected page alike as
SIGBUS with `si_code` 1 (`BUS_ADRALN`), so `si_code` cannot tell them apart (measured on
the M4). The kernel passes the data abort's syndrome (`ESR_EL1`) in the signal context
(`uc_mcontext->__es.__esr`); its fault status code (DFSC, bits 5:0) can. Measured on the
M4 (JITWriteProbe's "Fault status" cases record it, as built and hardened):

| Access | Signal, si_code | DFSC | Kind |
|---|---|---|---|
| load from a PROT_NONE page | SIGBUS, 1 | 0x07 | translation fault, level 3 |
| store to a read-only page (already read) | SIGBUS, 1 | 0x0F | permission fault, level 3 |
| store to a read-only page never touched | SIGBUS, 1 | 0x07 | translation fault |
| atomic add on a PROT_NONE page | SIGBUS, 1 | 0x07 | translation fault |
| load from an unmapped address | SIGSEGV, 2 | 0x05 | translation fault, level 1 |
| misaligned atomic across 16 bytes | SIGBUS, 1 | 0x21 | alignment fault |
| misaligned atomic on a PROT_NONE page | SIGBUS, 1 | 0x21 | alignment fault (checked before permissions) |

So only DFSC 0x21 is a misaligned access. Translation and permission faults both mean
"the guest touched memory it may not"; which page state caused it must come from the
embedder's own records, not from the fault kind. Bit 6 (WnR) says whether the access was
a write, but an atomic read-modify-write on a PROT_NONE page reports a read.

A signal sent with `kill` or `pthread_kill` also arrives with `si_code` 2 (SIGSEGV) or 1
(SIGBUS) and `si_addr` 0. It is told from a fault by the syndrome: a real fault was a
synchronous abort (exception class 0x20 to 0x26 with the fault address equal to
`si_addr`), while a signal the thread sent itself arrives after its `kill` system call
(class 0x15). A signal sent by another thread leaves this thread's last syndrome in
place, so the address is compared too. But macOS gives such a signal a fault address of 0
in the context (measured on the M6: ESR 0x92000007, a stale page fault, FAR 0), so before
round 4 a sent SIGSEGV was often taken for a guest access to address 0 (38 to 103 of
2,000 signals sent to a thread running loads and stores stopped the run as a page fault
at 0). Now, for an abort syndrome at address 0, the instruction at `pc` decides: an
instruction abort or alignment fault needs `pc` (or `sp`) to be at fault; a data abort
needs a load or store that can address 0 (a literal load cannot; a register-offset form
is computed; any other form needs its base register within 64K of 0). The case still
misread: a signal sent while the thread executes a load or store whose base is within
64K of 0. FEAT_MOPS copies and sets (`CPY*`/`SET*`, which the core emits for `rep movs`
/ `rep stos` on hosts with MOPS) are decoded by their own registers (destination, source,
size), and `DC ZVA` (clzero on hosts with CLZERO) by its address register; before the
round 4 review the size register was read as the base. NEVER EXECUTED on hardware (the
M6 has neither): tested by feeding the encodings to the decoder
(`fexmac_library_hook_test sent-decode-mops-not-executed`). Tests: `fexmac_library_test sent-segv-during-guest-code` (2,000 of 2,000
reach the handler; real guest accesses to 0 and 0x10 stay page faults).

**A sent signal that coincides with a fault** (round 5 gate; reworked after two reviews,
then again after two re-reviews: report `round1-work/r5-reports/sent-signal-fable.md`,
probes `round1-work/r5-sent-fable/probes`). Everything here was measured on the M6, macOS
27.2, as built and hardened.

What the kernel delivers:

1. A SIGSEGV or SIGBUS sent from another thread that is pending when the thread returns to
   user space from a fault carries that fault's syndrome and address: `si_addr` equals FAR,
   the syndrome is an abort, `si_code` is 2 or 1; no other field of the siginfo or of the
   exception state differs (17,920 of 20,000 signals sent to a thread touching fresh pages).
   The kernel has resolved that fault, or has **given it up because of the pending signal**:
   the instruction then takes the same fault again. Under a storm of SIGBUS, with other
   programs keeping the machine's memory busy, the same pc and address arrived, merged, at
   least 2, 4, 8 and 16 times in a row in 1,416, 248, 34 and 1 cases of 30 runs
   (`interrupted-faults-diag.txt`); alone on the machine, in none of 80 runs.
2. Every signal pending at one return to user space is delivered before the thread runs
   again, lowest number first, each on top of the last. The first one's context is the
   interrupted code. Every later one's context is the handler call of the one before, which
   has not started: `pc` at the signal trampoline, `x2` the signal number, `x3` its siginfo
   and `x4` its context, both just above `sp`, and that context carries the same FAR and
   ESR. A signal that becomes pending while these are being delivered goes on top, whatever
   its number.
3. The fault's own signal is pending before any of them is delivered. So a real SIGBUS (10)
   arrives at the faulting instruction, or on top of handler calls for lower numbers only;
   a real SIGSEGV (11) likewise, and the calls under it may include a sent SIGBUS. A
   SIGSEGV or SIGBUS on top of a handler call for the same signal or a higher number was
   sent. Counts, 20,000 real faults per row (`shape.c`, `stacked.c`):

   | The thread takes | while another sends | What arrives |
   |---|---|---|
   | a protection fault (SIGBUS) | SIGSEGV | 1,115 and 1,375 SIGSEGV with the fault's address, every one on top of the fault's SIGBUS, none at the faulting instruction |
   | an unmapped access (SIGSEGV) | SIGBUS | 1,250 and 1,426 real SIGSEGV on top of the sent SIGBUS, which sits at the faulting instruction with the fault's address |
   | either | SIGINT | 268 real SIGSEGV and 315 real SIGBUS on top of the SIGINT's handler call |
   | an unmapped access | SIGSEGV | one delivery (the kernel keeps one pending bit); 1 in 20,000 arrived late, on top of the real one |

4. Which signal a real fault raises (`scan2.c`: every entry of the address space, submaps
   descended, read, write and execute, 4,585 attempts from the main thread and a pthread;
   `mainstack.c`): SIGSEGV for an address with no entry; SIGBUS for an access an entry
   refuses, except SIGSEGV for
   - a refused access in the main thread's stack range: 64 MB of **addresses** below
     `kern.usrstack64`, whatever is mapped there and whichever thread faults (a program's
     own untagged PROT_NONE page placed inside the range raises SIGSEGV, also from a
     pthread; a page just below the range or above the stack's top raises SIGBUS). The
     `VM_MEMORY_STACK` tag has nothing to do with it: a pthread's stack guard and memory an
     embedder tags as stack raise SIGBUS;
   - a write into the shared region's unused entries (about 51 GB from 0x180000000,
     protection none, maximum none; a read there is SIGBUS).

   So "a refused access at a mapped address is a SIGBUS" is false as a premise. The first
   rework relied on it, with an exception for regions tagged as stack, and a guest write
   into the shared region ran again for ever (re-review 1, R1). What holds without
   exception: **no SIGSEGV is raised for an access the entry's protection allows** (0 of
   4,585). The kernel goes by the deepest entry (shared-cache text is r-x under a top-level
   entry that says r--).

The rule (`ClassifySignal`). "Allowed now" is what `mach_vm_region_recurse` says of the
deepest entry at the moment of the look, for the access the interrupted instruction makes
(execute for an instruction abort; otherwise read, plus write when the syndrome or the
instruction writes, never write for cache maintenance):

| Delivered | Signal and state | Decision |
|---|---|---|
| on top of a handler call for the same signal or a higher number | any | sent |
| at the faulting instruction | SIGSEGV, allowed now | sent: merged with a fault the kernel resolved, or a real fault whose cause another thread removed |
| | SIGSEGV, no mapping | fault |
| | SIGSEGV, refused, and the entry's maximum protection refuses the access too | fault: the access can never have been allowed, so no fault there was resolved (the shared region's unused space) |
| | SIGSEGV, refused, in the main thread's stack range | fault: the kernel raises SIGSEGV for a refused access there |
| | SIGSEGV, refused anywhere else | sent: merged with a resolved fault whose access another thread took away before the look (repeat limit below) |
| | SIGBUS | fault, not examined (limit below); inside the library's own handling a translation or access-flag fault allowed now is taken for resolved |
| on top of handler calls for lower numbers only | SIGSEGV, allowed now | sent |
| | SIGSEGV, no mapping | the fault's own |
| | SIGSEGV, refused, where the kernel never raises SIGBUS for the access (the main thread's stack range; a write into the shared region's unused space) | the fault's own; a SIGBUS's handler call under it is marked sent |
| | SIGSEGV, refused elsewhere | sent if a SIGBUS's handler call is under it or no SIGSEGV is raised for a refused access there; else the fault's own |
| | SIGBUS, a page fault allowed now | sent |
| | SIGBUS, anything else | the fault's own |

A sent SIGSEGV that coincides with a real protection fault is never "at the faulting
instruction" (fact 3), which is why the rows for a refused access can call it a fault or a
resolved-then-refused merge without asking whether a SIGBUS is also on its way. The last
of them is not a rare race in this library: it protects and unprotects pages that
guest code is touching (the interrupt page for a stop or a safe point, code pages for
write detection). With that row a fault, 82 to 105 of 2,000 sent SIGSEGV were lost in
`rv-safe-points`.

**The fault's own signal on top of another handler call** cannot be handled where it was
delivered: the context there is the handler call's, not the faulting instruction's. The
library does nothing with it (the handler returns; with way 2 `fexmac_handle_fault`
returns 1 and leaves the context alone). The handler calls under it run, the instruction
runs again and faults again, and that delivery, at the instruction, is handled. Before,
such a signal was taken for a fault of host code: handed to the embedder's handler as a
fault, or the default action was installed and the process died at the next fault (a
guest fault that coincided with a SIGINT ended the process: `co-int-on-unmapped-ignored`).
When a real SIGSEGV has a SIGBUS's handler call under it, that SIGBUS was sent (one fault
raises one signal): the decision is written into that SIGBUS's own siginfo at once, so it
is handed on rather than consumed as the fault, which the re-run reports.

Every "sent" in the table is an inference from a merged delivery. Such a signal goes to
the previous handler if there is one; with none (default action or ignored) it is dropped,
never re-sent with the default action, and the library's handlers stay installed.

**A SIGBUS nobody claims.** A SIGBUS at the faulting instruction is not examined, so one
that was sent and merged with a resolved fault in host code (a first touch, a page-in)
goes through the library's handling as a fault and is claimed by nothing. With a previous
handler it is passed on, as any unclaimed fault. With none, the library used to restore
the default action at once, and the process died at the next SIGBUS sent to it although
the embedder had SIGBUS ignored (`host-touches-sigbus-ignored`: every run on `8d90fcef8`).
Now, if the access **works** at that point, the signal is dropped: the instruction runs
again and succeeds, whether the signal was sent or a real fault's cause went away.

"Works now" (`AccessWorksNow`) is asked of the kernel, not counted:
- the entry allows the access, and
- the kernel can read the byte (`mach_vm_read_overwrite` of one byte, which raises no
  signal). Where an entry allows reading, the kernel's read and the processor's agree for
  every kind of memory tried (`kread2.c`); the one readable kind that never reads is a
  shared file mapping past the end of its file, and there the kernel's read fails too;
- and it is not a permission fault in an entry that allows both writing and executing.
  That is MAP_JIT memory, whose entry says rwx whatever the thread's write protection, so
  a write under that protection looks allowed and never works. A fault the kernel resolves
  in such memory has an access-flag status, not a permission status (2,372 of 2,372 writes
  after a first read; in plain rw- memory some are permission faults).

So a fault that does not go away is not dropped even once: the default action is restored
at the first look and the process ends by SIGBUS, as it always did
(`host-past-end-sigbus-ignored`, `host-jit-write-sigbus-ignored`,
`host-none-sigbus-ignored`: one look each).

Two earlier forms counted arrivals at one pc and address instead ("the 4th in a row", then
"more than 16 and for more than a second"). Both fired on sent signals, because a fault the
kernel gave up for a pending signal arrives again at the same place (fact 1), and so does
a page that is touched afresh between two signals: with SIGBUS sent every 5 ms to a thread
re-touching one page, the second form restored the default action in 13 of 14 runs (third
review, G1; `rr-gone-row-ignored`, and `gone-row-dense-ignored` with no pause between the
signals: 35,676 merges at one address in 2 s, the handler stays). It also made an
embedder's own JIT bug spin for a second before the crash (D-C).

**A SIGBUS in the translator's read of guest code.** The translator reads guest code with a
guarded copy: a fault in it is undone by the handler, and the translator takes the bytes
for not executable (a guest fetch fault). A sent SIGBUS that merged with a page-in of that
code was taken for such a failure: the run stopped with a fetch fault at code that was
there, and the translation made from the failed read gave the same fetch fault on every
later run until `fexmac_invalidate` (1 run of 30 to 60 of `nested-sigbus-many-pages` under
memory load). Now the handler asks the same question first: if the access works, nothing
failed, and the copy's instruction is run again. Code that really cannot be read is a fetch
fault at once, each time, as before (`guarded-read-of-guest-code`: 2 faults looked at,
0.12 ms; the SIGBUS-storm tests now require that no run stops with such a fetch fault).

**Why no real fault runs again for ever.** A signal is left unhandled as a fault, and its
instruction runs again, in four cases:
- sent at the instruction because the access is allowed now. For this to repeat without
  end the kernel would have to raise SIGSEGV for an allowed access each time (fact 4: none
  does), or another thread would have to unmap and map the address between every fault and
  every look, which is that thread's progress each time (`rv-toggle`);
- sent at the instruction although the access is refused (the last SIGSEGV row at the
  instruction). If the kernel
  raised SIGSEGV for a refused access somewhere this rule does not know of, that fault
  would arrive again at once, with the same pc and address and nothing else decided on the
  thread in between. The fourth such delivery in a row is taken for the fault it then must
  be (`RefusedRepeatLimit`). A genuine merge does not look like that: after it the
  instruction runs again on a page that refuses the access and takes that fault's own
  SIGBUS, another decision, which ends the row. With the two SIGSEGV rules taken out, the
  limit alone ends a real fault on the main stack guard after three deliveries (mutant
  `no-segv-places`);
- sent on top of other handler calls, and
- the fault's own signal on top of other handler calls: each needs another signal pending
  at that very return to user space, so their number is bounded by the signals other code
  sends. That holds for a real handler call; what makes it one is in the limits below (the
  pc check, and the 64-in-a-row limit where the pc cannot be checked).

There is **no repeat counter for the first case**, on purpose: a loop that maps, touches
and unmaps one page while signals are sent merges 9 of 10 touches at one pc and address
with identical registers (`rv-same-page-*`, `review-backstop-ignored`), so any such counter
fires on ordinary traffic. That was the first version's 64-repeat backstop.

**One decision per delivery.** The first look decides and records the decision in the
siginfo's reserved padding (which the kernel zeroes for every delivery: 0 non-zero words in
6,000 and 4,500 deliveries, each after the previous one had written it), with what
identifies the delivery: the siginfo's address, the context's address, the signal,
`si_code`, ESR and FAR. (Not `si_addr`, `pc` or `sp`: the library rewrites them when it
hands a fault to the embedder, and the embedder's `fexmac_fault_access` must still find
the record.)
- Way 1: the library's handler decides, records, and gives the decision to its handling,
  which does not decide again (`decision-once-handling-way1`).
- Way 2: `fexmac_handle_fault` decides afresh on **every** call. It is the host handler's
  first look by contract, and deciding afresh makes it immune to a siginfo the host keeps
  and refills field by field, whose padding still holds another delivery's record, while
  the context's address repeats from delivery to delivery (re-review 1, R2:
  `rr-way2-kept-siginfo` returned 0 for a real guest fault). It honours only a record the
  library itself wrote into the kernel's own siginfo at that address (way 1's, and the
  SIGBUS marked under a real SIGSEGV).
- `fexmac_fault_access` reads the record. It must be given the same siginfo (the same
  address) and the same context as `fexmac_handle_fault`; given anything else it decides
  again from what it is given. `fexmac_handle_fault` writes into `*info` (the record, and
  `si_addr` for a fault left to the embedder).

Limits:
- a SIGSEGV sent while the thread takes a real SIGSEGV, or a SIGBUS sent while it takes a
  real SIGBUS, is merged with it by the kernel (one delivery, the fault's: without the
  library, 705 of 1,000 such signals were never delivered separately);
- a SIGBUS sent from another thread that coincides with a fault the kernel resolves is
  taken for a fault (a page fault at a mapped address, or a fault the library handles, the
  signal then lost; `sent-sigbus-fresh-pages`, `rv-limit-bus`, `rv-sigbus-misaligned`
  measure it): at the faulting instruction it cannot be told from a real protection fault
  whose protection another thread lifted before the library looked, which the library must
  keep handling as a fault. The library's page state does not settle it for registered
  memory either: registration itself applies the protection, and the library's own lifts
  race the fault by design. One place is settled: the thread's own interrupt page (the
  library's page for stop requests) is made writable only by the thread itself, so a SIGBUS
  there while nothing is asked of the thread and it is writable is a sent one (`interrupt-page-sigbus-while-writable`; this was
  the one sent SIGBUS that the co-bus tests saw kept in 40 runs of each, traced with the
  tests' delivery hook to the store that ends a signal-deferring section, ESR 0x9200004b).
  A SIGBUS that coincides with a real SIGSEGV is recognised
  (`co-bus-on-unmapped`: 2,000 of 2,000);
- a real SIGSEGV whose cause another thread removed before the library looked (it mapped
  the address) is taken for sent: the instruction runs again; the previous handler, if any,
  sees one signal as if sent (`rv-toggle`);
- a sent SIGSEGV that merged with a resolved fault at an address another thread unmapped
  before the look, or left without access where the kernel raises SIGSEGV for a refused
  access, is taken for that fault and lost;
- the repeat limit above can take a sent SIGSEGV for a fault only if the protection is
  lifted and put back around four consecutive runs of one instruction, each with a new
  signal pending and nothing else decided on the thread in between;
- with no previous handler, a sent SIGBUS that merges with a kernel-resolved permission
  fault in MAP_JIT memory in host code would restore the default action for SIGBUS (as any
  merged SIGBUS in host code did before): such a fault is taken to be the thread's write
  protection. None was seen: resolved faults there carried an access-flag status;
- SIGSEGV or SIGBUS sent to one thread without any pause, about a million a second, arrive
  faster than a handler can return: the handler calls nest until the thread's stack is used
  up and the kernel ends the process with SIGILL. The library's handlers do not block the
  two signals while they run (a fault inside them must arrive). Any handler installed with
  SA_NODEFER behaves so with no library (measured, `flood.c`: a handler that works for 2 us
  or more died in all 6 runs, one that returns at once nested 136 and 358 KB deep, one that
  works for 0.5 us 437 and 913 KB); the library's
  nested 47 to 304 KB deep in passing runs of such a flood and died in 5 of 20 runs while
  three other test series ran. At 18,000 a second nothing nests (`gone-row-dense-ignored`);
- the main thread's stack range is taken to be 64 MB below `kern.usrstack64`, as measured.
  If a kernel used another size, a real fault in the difference would be ended by the
  repeat limit (three signals handed on as sent first) and `shape-rule` would fail at the
  range's ends;
- a handler call that has not started is recognised by its pc and by the registers the
  kernel calls a handler with, checked against the frame they point to.
  - The pc must be the entry of the kernel's signal trampoline: less than 256 bytes before
    the return address the library's own handler is called with (56 here). The library
    learns that address in `fexmac_install_fault_handlers`, by sending its own thread one
    SIGBUS that its handler swallows.
  - Nothing is read at x3, x4 or the machine context pointer before the kernel says the
    memory is readable. Without that, a thread near the top of a stack with nothing
    readable above it (a fiber's) was killed by a sent SIGSEGV (third review, D-A;
    `frame-unreadable-above-stack`: 200 of 200 delivered).
  - Without the pc check, host code whose registers and stack only looked like a handler
    call, with the current fault's address and syndrome just above its stack pointer, had
    its real fault taken for sent for ever (D-B; `frame-lookalike-fault-way1`: the process
    now ends by SIGSEGV as without the library).
  - With way 2 the library is never told where the trampoline is, and the same holds with
    way 1 if the installing thread had SIGBUS blocked (nothing reports that at run time;
    under lldb or Xcode, which stop on SIGBUS by default, the process stops once at the
    install-time SIGBUS: continue, or `process handle SIGBUS -s false`). Then the pc is not checked, and a
    lookalike is believed 63 times in a row: the 64th decision of that kind at one pc and
    address, with nothing else decided on the thread in between, is made as if nothing lay
    under the signal (`frame-lookalike-fault-way2`: the fault is seen at the 64th call). A
    real row of 64 needs another signal pending at each of 64 consecutive returns to user
    space from one fault; if that happened, a fault's own signal would be handled where it
    was delivered, as before this work.
  - With way 2, a SIGBUS marked as sent under a real SIGSEGV is recognised only through the
    siginfo the kernel passed, not through a copy; it is then taken for the fault, which is
    reported once all the same.

**A signal sent while the library handles a fault.** SIGSEGV and SIGBUS cannot be blocked
in the library's handler, so one that arrives while the thread is inside the library's own
fault handling (way 1) re-enters it. It was taken for a fault inside the handler, and the
process ended ("fexmac: fault inside the fault handler"; `sent-segv-real-faults`,
`sent-segv-code-writes`, `sent-segv-misaligned-atomics` ended so every run). Now a sent one
(or one merged with a fault the kernel resolved there) is counted and raised again when the
thread leaves the library's code: once per arrival, all SIGSEGV first, then all SIGBUS, and
before the previous handler is called for the fault being handled. What the previous handler
then sees is the raise: `si_code` 2 (SIGSEGV) or 1 (SIGBUS), `si_addr` 0, the context of
`pthread_kill` inside the library (pc in `__pthread_kill`) with the library handler's signal
mask; the sender's siginfo and the interrupted pc are gone. One that merged with a resolved
fault is raised again only if a previous handler would take it (with none, raising it would
end the process for a fault that went away).

Any number may arrive during one handling (`rv-nested-cap`, `nested-sigbus-many-pages`: 313
and 88 deferred in one handling). The first rework accepted 16 arrivals of either signal
per handling; the 17th was taken for a fault of the handler, the default action for SIGSEGV
was installed, and the process died at the next real guest SIGSEGV (re-review 2). What the
limit was for is a fault inside the handling that never goes away although the protection
allows the access: a read past the end of a file mapped as guest memory raises SIGBUS for
ever. That is now asked directly, as for a SIGBUS nobody claims: a SIGBUS inside the
handling is taken for resolved only if its access works now (the kernel can read the
byte). One that does not is a fault of the handler at its first arrival, and the process
ends as for any fault inside the handler (`nested-sigbus-persistent`: death by SIGBUS, not
one deferral). Nothing is counted, and no SIGSEGV is examined so: the kernel raises no
SIGSEGV for an allowed access.

Tests: `fexmac_library_test sent-segv-*` (2,000-signal storms during first touches with
memory registered and not, file-mapped guest code, writes to translated code, a page's move
to byte checks, misaligned locked operations, a fused back-patch stub, host calls with
nested guest calls, code-cache loads, and real faults: exact accounting),
`fexmac_sent_review_test` (the reviews' and re-reviews' tests; `co-*`: signals that coincide
with real faults of every kind above, with exact accounting per signal number;
`shape-rule`: the table above row by row on fabricated signal frames; the nested limits;
one decision per delivery in both ways).

### What the library claims

Only faults on a host thread that is inside `fexmac_thread_run`, and among those:

1. a fault inside that thread's translator scratch-buffer guard while the translator is
   emitting a block on the thread. On macOS the core arms the guard when it starts
   emitting a block and disarms it when the block is emitted (a macOS-only line in
   `Arm64JITCore::EmitJITCode`), so an armed guard is a real "translating now" marker;
   guest code and callbacks do not run on the thread then. The thread resumes at the
   translator's restart point, and the guard is disarmed until the core arms it again for
   the retry. Guest addresses are host addresses, so without the marker a guest access or
   a callback bug touching the page would jump to a stale restart point. The guard is
   one 16K host page and the address the core records is exactly its first byte; only
   that page is claimed. The core disarms it as soon as the emitter stops writing,
   before the block is copied into the code buffer. A block that keeps overflowing is
   given up at 64MB of scratch buffer: the run then stops with
   `FEXMAC_STOP_UNSUPPORTED_INSTRUCTION` at the block's first instruction, with the core
   message `Block at ... still overflows its translation buffer`, and the thread can be
   used again;
2. a fault inside its call/return stack allocation (guard pages) raised by a load/store
   pair whose base register is `x25` (`REG_CALLRET_SP`), in translated code or the
   dispatcher, at an address within the 16 bytes it moves: the call/return stack's own
   push or pop. The pointer is reset to its starting position and the instruction
   retried, as FEX's Linux front end does. A guest access to the guard page (a wild
   pointer, a memory scan) or a host bug reading it is not claimed: resetting `x25` then
   would corrupt a host register and retry the access forever;
3. a write to the thread's interrupt fault page, which another thread made read-only to
   stop this one (see "Stopping a thread from another thread") or to resynchronise it
   after announced changes (2.4, "Guest memory changed outside the library");

   (2.4) Then, before items 4 to 6: a guest access in translated code that the guest's
   registration allows but the embedder's limit (`fexmac_memory_limit`) refuses is NOT
   claimed, with `si_addr` moved into the limited page;
4. an alignment fault with the PC in translated code: the core rewrites the access. The
   memory is checked first: if the access touches a page holding write-protected code,
   that is item 5; if the host does not allow it, it is the guest's page fault (item 6),
   reported from this handler before anything is written (see "Fault handler locks");
5. a guest write, from translated code, to a page the library write-protected because
   code on it was translated (see "Self-modifying code");
6. any other memory access fault (translation or permission fault) with the PC in
   translated code: the guest's own page fault, delivered as a stop; run again instead
   when a protection change is being applied, or the host allows the access by the time
   it is looked at (2.4).

Everything else is not the library's: faults in host code (the embedder, its system call
callback, a bug in the core), including a host write to a write-protected code page,
for which the library first writes `fexmac: SIGBUS: host code wrote guest address ...
bracket such writes with fexmac_memory_write_begin and fexmac_memory_write_end` (and,
for a read of such a page the host made inaccessible, `host code read guest address ...
its protection was changed outside the library`; for an access the embedder's own limit
refuses with no handler to take it, `... was refused by the embedder's own limit`). With
the library's handlers and nothing installed before, the process dies with the signal;
with a host handler (installed before, or owning the signals) the host receives it.

A fault in the inaccessible page after one of the thread's code buffers, from the core's
own code (not translated code or the dispatcher), is a write (or read) running past the
end of the buffer: a core bug, since every write into a code buffer is bounds-checked
first. It is not claimed either. With the library's handlers installed, the library
writes `fexmac: SIGBUS: write past the end of a code buffer, at address ... (its guard
page) from host pc ...` to standard error first, also when a handler installed before
the library's receives it next. A host that owns the signals and calls
`fexmac_handle_fault` gets no such line. A guest access from translated code that
happens to hit the page (guest addresses are host addresses) is the guest's fault and
is reported as any other guest memory fault.

`fexmac_handle_fault` allocates nothing, takes no lock that code outside a fault handler
holds and never calls the log callback. If the core meets an atomic instruction it cannot
rewrite (a core bug), it formats an error message, which allocates; the library writes it
with `write(2)` and the fault is not claimed.

### Fault handler locks

The handler can take two spin locks, both the core's, and nothing else:

- **The per-block patch lock** (in the block's tail), around the rewrite of a misaligned
  acquire load or release store. Held for the few instructions of a patch; no guest
  memory is touched while it is held.
- **The split-lock lock** (`StrictInProcessSplitLocks`, one word per context, so per
  process since there is one context), around each attempt of the emulation of one
  locked operation (`lock xadd`, `lock add`, `cmpxchg`, `cmpxchg8b`, `xchg`, ...) on an
  operand that crosses 16 bytes. The core emulates those with two compare-and-swaps;
  without the lock two emulations interleave and lose updates (`fexmac_c_test
  split-locks-concurrent` fails 3 of 3 runs without it). On macOS the lock is released
  and taken again between attempts, so an attempt (bounded: two compare-and-swaps, plus
  at most 16 rewrites of the lower half when only neighbouring bytes changed) is all it
  covers; plain stores that keep changing the word make the emulating thread retry, not
  hold the lock. The library always sets it on; the option is not one an embedder can
  set, because switching it off only loses updates and buys nothing measurable.

Why holding them cannot deadlock or hang, from the code (`HandleUnalignedAccess`,
`HandleAtomicMemOp`, `HandleCASAL`, `HandleCASPAL` and the `DoCAS*` helpers in
`FEXCore/Source/Utils/ArchHelpers/Arm64.cpp`):

- Each lock is taken and released within one call of the handler (a scoped guard); no
  code path leaves the handler between the two. The library never leaves its handler by
  a jump from these paths, and the only other way out of the handler, the scratch-buffer
  restart, is a different branch that takes neither lock.
- Only the fault handler takes them. A guest stop (`hlt`, a guest exception, a system
  call) is reached from the dispatcher, never from inside the handler, so neither lock is
  held when `fexmac_thread_run` returns or a callback runs.
- No asynchronous signal can interrupt the holder, in either arrangement:
  `fexmac_handle_fault` blocks every asynchronous signal (all but SIGSEGV, SIGBUS,
  SIGILL, SIGFPE, SIGTRAP and SIGSYS) itself, with `pthread_sigmask`, around the core's
  handling of a misaligned access (the only path that takes either lock or switches the
  thread to writing code), and restores the previous mask afterwards. With the library's
  own handlers they were already blocked; with way 2 the host's handler runs with the
  host's mask, and an asynchronous handler that left by a jump, or stopped the thread,
  while a lock was held would have left it held (and the thread in write mode).
  `fexmac_hook_test misaligned-blocks-async-signals` checks it deterministically: a test
  hook sends the thread a signal at the point where the core is about to take its locks,
  and that signal's handler must not run before the handling ends (without the blocking
  it runs inside every time). `fexmac_c_test split-locks-signal-storm` is the stress
  version; it rarely catches the missing blocking, since a signal sent to a running thread
  is mostly delivered at its next fault, before the core's handling starts. A signal that
  arrives while blocked is delivered when the mask is restored, after the locks are
  released.
- The holder cannot need the same lock again: the emulation's own accesses are aligned
  atomics, which cannot take an alignment fault, and the patch path touches only code.
- No fault is taken while a lock is held, by construction. Before the core emulates a
  misaligned atomic, the library checks that the host allows the access to every byte
  it touches (the kernel's region query, `mach_vm_region`: user space has no
  non-faulting probe instruction). If not, it reports the guest's page fault from this,
  the outer, handler, with the guest state from the outer context (rip at the locked
  instruction, the fault address the first inaccessible byte) and nothing written; the
  embedder fixes the page and runs again, and the instruction is emulated then
  (`split-lock-faults`: `lock xadd`, `lock cmpxchg`, `xchg` with the second half on a
  PROT_NONE or read-only page, four threads, totals exact, a further round afterwards).
  The check stays true until the emulation ends because every protection reduction the
  library makes (write-protecting translated code, `fexmac_memory_map/protect/unmap`)
  first raises a counter of pending changes and waits until no emulation is in
  progress, and an emulation that starts while a change is pending backs off and lets
  the instruction fault again (`GuestMemory::ReduceProtection`; lock-free, sequentially
  consistent counters in both directions). An emulation on a page whose write
  protection is being taken away by another thread is the self-modifying-code path
  instead (`split-lock-on-code-page`: four threads, `lock xadd` across 16 bytes on their
  own code page, about 4,000 write-protection round trips, total exact; it lost a fifth
  of the increments before the library gave write access back before clearing its mark).
- Asynchronous signals are blocked by the library itself (`pthread_sigmask`) while the
  core emulates, also when the host owns the signals and installed its handler with a
  narrower mask, so an asynchronous handler cannot interrupt the lock holder (and leave
  with `siglongjmp` or suspend the thread). The library adds no thread-stop signal: stop
  requests use the interrupt fault page.
- Left uncovered: the embedder changing the page with a raw `mprotect` or `munmap` at
  that moment (outside the contract, which asks it to use `fexmac_memory_*`). The nested
  fault is then claimed by `fexmac_handle_fault` in both arrangements (it never reaches
  a host handler, which might leave it with `siglongjmp` and the lock held), the library
  writes `fexmac: ... fault while emulating a misaligned atomic ... ending the process`
  and the process dies by the signal (`fexmac_hook_test split-emulation-fault-dies`,
  `split-emulation-fault-hosted-dies`, which remove access between the check and the
  emulation with a test hook). A fault-recoverable emulation (access primitives with a
  fixup address in the core's `Arm64.cpp`) would turn that into a guest fault too; it is
  a change to every access of the core's emulation and was not needed for anything the
  contract allows.

A thread spinning for either lock is in a fault handler with asynchronous signals
blocked; the holder is another thread doing one bounded step (a patch, or one attempt of
an emulation), so the wait ends unless the holder's process is dying.

### Connecting the library

One way per process:

1. **The library installs the handlers** (`fexmac_install_fault_handlers`), for SIGBUS
   and SIGSEGV, with `SA_SIGINFO | SA_ONSTACK | SA_NODEFER` and every signal blocked
   while they run except the synchronous fault signals (SIGSEGV, SIGBUS, SIGILL, SIGFPE,
   SIGTRAP, SIGSYS), and keeps whatever was installed before. A fault that is not the
   library's goes to that previous handler, with its `sa_mask` applied, its own signal
   blocked unless it had `SA_NODEFER`, and its action reset first if it had
   `SA_RESETHAND`. If the previous action was the default: a fault happens again with the
   default action restored, so the process dies with the usual signal; a sent signal is
   re-sent with the default action, which ends the process the same way. If it was
   "ignore": a sent signal is ignored and the library stays installed; a fault cannot be
   ignored and kills the process as with the default. A host that installs handlers after
   the library must call `fexmac_handle_fault` from them or chain to the action it
   replaced.
2. **The host owns the signals** (a console compatibility layer with its own handlers)
   and calls `fexmac_handle_fault(signal, info, ucontext)` first in its handlers for
   SIGBUS and SIGSEGV. A return of 1 means the library has edited the context and the
   host must return at once.

**Signals sent from outside.** With way 1, a SIGSEGV or SIGBUS sent to the process (with
`kill` or `pthread_kill`) while the embedder's chained handler for that signal is running
re-enters that handler, even if it was installed without `SA_NODEFER`: the library never
blocks the synchronous fault signals around the handler it chains to, because on macOS a
fault while its signal is blocked hangs the thread. Without the library such a second
signal would wait until the handler returned. A chained handler that must not be
re-entered has to guard itself (a flag it checks on entry). Tested:
`fexmac_library_test sent-*` (nesting 2 with the library, 1 without).

### A fault inside the library's handler crashes instead of hanging

On macOS a synchronous fault while its signal is blocked hangs the thread; by default a
signal is blocked while its handler runs, so a bug in a handler used to look like a hang
(found by package A; a reproducer on the M4 hangs without `SA_NODEFER` and dies with
SIGBUS at once with it). The library's handler is installed with `SA_NODEFER`, so a
nested fault re-enters it.

Nesting is tracked only for the library's own code: a per-thread depth (a pthread key)
is raised on entry to the library's claim-and-handle section and in
`fexmac_handle_fault`, and lowered before the library calls a previous handler or
returns. That code never leaves by a jump, so the depth cannot go stale. A fault while
it is raised is a fault inside the library's handler: the library writes `fexmac: fault
inside the fault handler` (or, if the core was rewriting a misaligned atomic on an
inaccessible page, the guest memory fault message), restores the default action and
returns; the fault repeats and kills the process. The same depth diverts log messages to
`write(2)`.

A previous handler that returns gets the faulting instruction run again, and if it did
not fix the cause, the same fault again, every time. That is what macOS does with only
that handler installed (a small program whose handler returns without fixing the page
faulted 893,300 times in 2 seconds on the M4), and the library cannot know whether a
handler fixed the cause; mapping the page and returning is the common, legitimate
pattern. So the library adds no retry limit; resolving the fault or leaving is the
previous handler's responsibility, as it is without the library (`chained-retry` checks
that every retry reaches the handler).

The library does not police handlers it chains to. While a previous handler runs the
depth is zero, so a fault inside it re-enters, is not the library's, and goes to the
previous handler again, exactly as if the library were not installed. A previous handler
may leave with `siglongjmp` (the usual memory-probe idiom): the library holds no state it
would skip. A previous handler that faults on every entry recurses until the stack is
exhausted and macOS ends the process (with SIGILL when it cannot deliver the next
signal, measured: under 0.1 s); it does not hang, because the library never blocks
SIGSEGV or SIGBUS around a previous handler, even one installed without `SA_NODEFER`.
That is the one place where the library does not reproduce the kernel's behaviour, on
purpose.

Earlier designs tried to also detect faults inside the previous handler, with a flag
cleared on return (stale after `siglongjmp`), then by stack depth, then by walking the
frame-pointer chain to a recorded frame with a marker; the last gave a false "nested"
verdict in 257 of 17,990 stack layouts, where later code had a live frame record at
exactly the abandoned frame's address. Tracking only the library's own code cannot be
wrong that way.

### Invalidation and signals

`fexmac_invalidate` on a guest thread defers signals while it holds the core's
invalidation lock (the core's own mechanism). On any other host thread it blocks the
asynchronous signals instead, never the synchronous fault signals, so a fault while
waiting for or holding the lock still reaches its handler (tested with a fault taken
inside the locked region).

### Leaving translated code from the fault handler

The check sequence is in `Faults.cpp`. Items 3 to 6 above leave the translated code they
interrupted. At a fault in translated code the guest registers the translator keeps in
host registers (its static register allocation: the 16 GPRs, the low halves of the 16
XMM registers, NZCV, the PF and AF registers, the call/return stack pointer `x25`) are in
the signal context. `SpillGuestState` writes them to the thread's frame as the core's own
spill would (the mapping comes from `SignalDelegatorConfig.SRAGPRMapping`), takes `rip`
from the block's table of guest instruction starts (`RestoreRIPFromHostPC`) and the flags
from PSTATE and the PF/AF registers (`ReconstructCompactedEFLAGS`), as FEX's Linux
`SignalDelegator::SpillSRA` does. Then the handler edits the context so that returning
from the signal goes to one of:

- the dispatcher's stop handler (`ThreadStopHandlerAddress`), with the stack pointer at
  `ReturningStackLocation`: `fexmac_thread_run` returns with the stop record the handler
  filled (guest faults, stop requests);
- a trampoline in the library that runs in ordinary context on the dispatcher's stack and
  then re-enters the dispatcher at its fill-state entry (`AbsoluteLoopTopAddressFillSRA`),
  optionally with the single-instruction flag (self-modifying code);
- the fill-state entry directly (a thread whose code was discarded by another thread).

In every case the translator's FPCR modes (NEP, AH, FIZ) are cleared from the context
when host code runs next. Nothing in the handler allocates, takes a lock or logs except
with `write(2)`; the work that needs locks runs in the trampoline, after the signal has
returned.

## Guest memory

The embedder maps guest memory itself (guest addresses are host addresses) and tells the
library the guest's view with `fexmac_memory_map` (a new mapping, or any range with a new
protection), `fexmac_memory_protect` (a guest `mprotect` of a registered range),
`fexmac_memory_unmap`. Protections are `FEXMAC_PROT_READ`, `_WRITE`, `_EXEC`; addresses
and sizes are multiples of 4K and below 2^47. The library keeps one byte per 4K guest
page (two-level table, 1GB chunks created on first use, freed with the context) and one
per 16K host page (whether it write-protected the page for code, holds translated code,
has a forced write window, and the embedder's limit) plus a lock word per host page
(2.4, "Protection ownership" in `docs/macOS-foreign-memory-design.md`), read lock-free by
the fault handler.

- **Before the first `fexmac_memory_map`** nothing changes: every address is executable
  code to the translator, nothing is write-protected, guest page faults are described
  from the host fault alone, and an embedder that changes code calls `fexmac_invalidate`.
- **Afterwards** the library sets each host page's protection itself, to the union of
  its four guest pages' protections (minus write while it holds translated code); x86
  has no write-only pages, so write or execute implies read, and guest memory is never
  executed by the host. The embedder must not `mprotect` registered memory itself (that
  would undo write protection without discarding code) and must report every guest
  `mmap`, `mprotect` and `munmap`. Changes it makes on its own account are announced with
  `fexmac_memory_changed` and `fexmac_memory_limit` (2.4, next section but one).

  **The rule.** A guest page needs from its host page: no access (unmapped or
  PROT_NONE), read (R, X or R+X), or read and write (any W). EXEC is checked by the
  library per 4K page from its table. A change is enforced exactly when, afterwards, the
  four guest pages of every host page it touches need the same; then it is accepted.
  Accepted and enforced: R next to R+X (.text next to .rodata), W next to RW, PROT_NONE
  next to unmapped. Refused (`FEXMAC_ERROR_UNSUPPORTED`, nothing changed) unless the
  protection carries `FEXMAC_PROT_ALLOW_UNENFORCED`: R next to RW, PROT_NONE next to
  anything accessible, and a 4K mapping into an otherwise unmapped host page (its
  unmapped neighbours would become accessible), so a guest `mmap` whose size or place is
  not a multiple of 16K needs the flag or a 16K-rounded layout. With the flag the host
  page gets the union and `fexmac_memory_unenforced_count` counts it. A
  `fexmac_memory_unmap` of part of a host page whose other guest pages stay accessible
  is done (the pages are unmapped for the library and reported so) and returns
  `FEXMAC_DONE_UNENFORCED`, also counted, so an embedder cannot miss that the guest can
  still reach them. Tests: `memory-host-page-rules`, `memory-arguments`.

  **This is the 1.0 behaviour and a real limit.** On a host page whose guest pages need
  different host protections the guest gets the most permissive for all four. Not
  enforced there: PROT_NONE guard pages and unmapped 4K pages next to accessible memory
  (a stack guard, a red zone, an end-of-buffer guard) are readable, and writable next to
  writable memory, without a fault; read-only pages next to writable ones are writable.
  Self-modifying-code write protection (`mtrack`) does not cover a guest page that is not
  guest-writable but shares a host page with a writable one: a write to it goes through
  the union unseen, so the embedder uses `SMCCHECKS full` or calls `fexmac_invalidate`.
  Still enforced everywhere: mapped/unmapped and protection reporting, and instruction
  fetch only from guest-executable 4K pages. An embedder that keeps each host page's
  guest pages to one need never meets the limit; `fexmac_memory_unenforced_count` says
  whether it did.

  Future work, the sound scheme: give the host page the *most restrictive* protection of
  its guest pages and have the library complete, in the fault handler, each access the
  guest's own 4K protection allows: decode the faulting instruction, check the access
  against the guest page, perform it (through a second, fully accessible mapping of the
  memory) and step over it, or retranslate that instruction to go through the alias.
  Cost: every allowed access to the more permissive pages of a mixed host page becomes a
  signal round trip (several microseconds on the M4, against about a nanosecond), so a
  hot data page next to a guard page runs thousands of times slower; and the handler
  needs an emulator for every memory-accessing x86 form (vector, x87, string, atomic) or
  a retranslation path per faulting instruction. Weeks of work and a test matrix of its
  own; not done for 1.0.
- **`fexmac_memory_unmap`** makes a host page with no mapped guest page left inaccessible
  itself, waiting for misaligned-atomic emulations in progress, so the embedder's `munmap`
  after it cannot land inside one (`split-lock-unmap-race`).
- **Instruction fetch.** The core asks the library which ranges are executable
  (`QueryGuestExecutableRange`); with registered memory only pages with
  `FEXMAC_PROT_EXEC` are, so a jump to an unmapped or non-executable address stops with
  a page fault at that address (access `EXECUTE`) instead of the translator reading it.
  Without registered memory such a jump makes the translator read the address in host
  code: a host fault, passed on.
- **Host writes to guest memory.** A write by host code (the embedder, or a kernel call
  it makes for the guest, such as `read()` into a guest buffer) to a page that holds
  translated code faults (or the call fails with `EFAULT`). Bracket it with
  `fexmac_memory_write_begin` and `_end` (any host thread, the same range; they nest).
  **The contract:** `begin` covers memory the guest may write. If a 4K page of the range
  is not registered mapped and writable for the guest, it changes nothing and returns
  `FEXMAC_ERROR_INVALID_ARGUMENT` (`fexmac_memory_write_begin_ex` also gives the first
  such address), and a kernel-emulating embedder fails the guest's call with `EFAULT`, as
  Linux would. Otherwise `begin` gives the host pages of the range write access and keeps
  them from being write-protected again until `end`; `end` discards whatever was
  translated from them meanwhile and makes other threads look their code up again. For
  the embedder's own writes to memory the guest may not write (loading an image into
  read-only or executable pages), `fexmac_memory_write_begin_ex(..., FEXMAC_WRITE_FORCE,
  ...)` makes the host pages writable whatever their guest protection until the matching
  `end`, which puts the guest's protection back (the guest can write them meanwhile, so
  no guest code should run that could). All return at once when no memory is registered.
  Test: `memory-write-begin-contract` (a `read()` into a read-only page fails with
  `EFAULT`; with the force flag `fread()` works; afterwards the page is read-only again).
  The instruction-test runner uses it around the one system call it answers with a write
  (`time`), returning `EFAULT` when it is refused.

## Guest memory changed outside the library (2.4)

For an embedder that manages guest memory itself: its own `mmap`, `munmap` or `mprotect`,
a write-watch with its own fault handler, memory shared with the GPU or another process,
or a library it does not control. The design and what each case did before is in
`docs/macOS-foreign-memory-design.md`.

| Call | Where it may be called | What it does | Results |
|---|---|---|---|
| `fexmac_memory_changed(context, address, size)` | any thread, any time, **async-signal-safe** (also from a handler that interrupted guest code or the library) | records "contents, mapping or protection of this range changed"; every guest thread resynchronises at its next safe point; returns at once | `OK`; `INVALID_ARGUMENT` (size 0, beyond 2^47); `INVALID_HANDLE` (not the live context, also during or after destroy) |
| `fexmac_memory_changed_wait(context)` | ordinary context only (not a signal handler, not the log callback: `BUSY`); a guest thread's callback or host function may call it (that thread is not waited for) | processes every change announced before it, then waits until every guest thread executing translated code has passed a safe point | `OK`, `INVALID_HANDLE`, `BUSY` |
| `fexmac_memory_limit(context, address, size, max_prot)` | any thread, **async-signal-safe** | the embedder's limit on the host protection of these 16K host pages of registered guest memory: `READ|WRITE` lifts it, `READ` (write-watch), `NONE`; `EXEC` ignored. The library does the `mprotect`; on return every mapped page is within the limit | `OK`; `INVALID_ARGUMENT` (not 16K-aligned, unknown bits, or a page never registered: nothing changed); `INVALID_HANDLE`; `OUT_OF_MEMORY` (no table, nothing changed); `UNSUPPORTED` (part of the range is not mapped on the host: the limit is recorded for every page and applied to every mapped one) |
| `fexmac_fault_access(signal, info, ucontext)` (2.4, round 5) | in a fault handler, **async-signal-safe** | for a fault `fexmac_handle_fault` left to the embedder: `FEXMAC_ACCESS_WRITE` or `_READ` from the host instruction that faulted (atomics and stores write, `clflush` reads; the hardware syndrome says "read" for a misaligned atomic's alignment fault and for an atomic on an inaccessible page). Limits (second review, E6): a non-atomic read-modify-write on a no-access page is `READ` (its load faults first); faults in host code inside fexmac calls return 0 (a crossing access the library emulates also returned 0 until the round 5 gate: the fault is handed on with `si_addr` set to the limited page, unlike the alignment fault's FAR, and was taken for a sent signal; it now answers its kind, `fexmac_memory_review2_test access`). It reads the decision `fexmac_handle_fault` recorded in the siginfo, so it must be given the same siginfo (the same address) and context | the access kind, or 0 |

A fault the library does not claim may carry a pc inside a back-patch stub: a short piece of
translated code outside any block, which a misaligned ordered access runs through once it has
faulted (round 5, 1a). An embedder that inspects the pc of a fault it is handed must not assume
it lies in a translated block.

`FEXMAC_FAULT_HOST_REFUSED` in `fexmac_stop.reserved` of a `FEXMAC_STOP_GUEST_FAULT`: the
guest's registration allows the access, the host refused it (signal `SIGBUS`,
`BUS_ADRERR`, `FEXMAC_PF_PRESENT`, as before; the flag is new).

**Async-signal-safety, function by function.** `fexmac_memory_changed` reaches
`EnterSignalSafeCall` (an atomic counter and a load of the live context), `PostChange`
(compare-and-swap on 16 slots, an atomic add), `RequestResync` (walks the context's
thread handles through an immutable list, each with the `StopCallers`/`Dead` protocol of
`fexmac_thread_request_stop`: atomics and one `mprotect` of the thread's interrupt page).
`fexmac_memory_limit` reaches the same entry check, `GuestMemory::SetHostBits` (an
anonymous `mmap` and a compare-and-swap the first time a 1GB table is needed, then a
compare-and-swap on one byte), `GuestMemory::Apply` (`pthread_sigmask`, atomics, a
`sched_yield` spin on a misaligned-atomic emulation of another thread and on the page's
lock word, `HostProtection` (table reads), one `mprotect`), and for a no-read limit the
two functions above. No allocation, no logging, no C++ runtime, and no lock that
ordinary code holds. They do WAIT for other threads (the review of 1b, D7): for a page lock
word held by another thread's `Apply` (one computation and one `mprotect`) or
`ApplyRange` (at most 64 pages' computations and the batch's `mprotect`s; before round 5
every page lock of a whole range across all its `mprotect`s, 0.65 ms for 1GB), and,
unless the call interrupted this thread's own fault handling, for misaligned-atomic
emulations in progress on other threads (one emulated access each). Every holder runs
with asynchronous signals blocked, so a signal handler never waits for its own thread
(the emulation blocks them before its access check, since round 5: D9, a handler that
interrupted the check could narrow the page and the emulation faulted inside the fault
handler). A guest fault on memory whose protection is being changed waits for the change
too (below). The complete list of what can wait for what is in `fexmac.h` ("WHAT CAN WAIT
FOR WHAT") and, with the lock order and the reasons, in
`docs/macOS-foreign-memory-design.md` ("What waits for what"): bounded waits (a page lock,
an emulation, a translation in progress) in every call that changes a protection, and
waits for other threads' safe points in exactly three operations of this interface (a
guest thread's own first store to a page holding translated code, `fexmac_memory_write_begin`
on such a page, `fexmac_memory_changed_wait`). `fexmac_memory_map`, `_protect` and `_unmap`
never wait for a safe point, and a thread in the embedder's callbacks, host functions or
limit-fault handler is never waited for (fifth pass, after the fourth review's deadlock).
Suspended guest threads (`thread_suspend` by a profiler, a garbage collector stopping the
world, a debugger): the rule is in `fexmac.h` ("SUSPENDING GUEST THREADS"): suspended at an
arbitrary point, no `fexmac_memory_limit` from any thread and guest faults on pages being
changed wait; suspended in translated code, none of the three waiting operations (measured
by the second review: a single such store waited the 2,006 ms of a suspension, `_wait`
2,000 ms); suspended in the embedder's own code outside fexmac, no restriction. The safe
way to hold a thread still is
`fexmac_thread_request_stop` and waiting for the stop. These waits cannot be designed out
without giving up the ordering (a waiter that timed out and applied its own protection
could land a wider protection after a narrower call returned, the very defect the lock
removes). A fork child inherits a lock word or
count held by a thread it does not have; `fexmac_after_fork(context, 1)` clears them
(`fexmac_memory_hook_test mc-hook-fork-during-apply`: the child's limit call returned;
without the reset it waits for ever). Context destroy waits for calls in progress
(`WaitForSignalSafeCalls`).

**Self-modifying code, after the fourth review of 1b (fifth pass).** The model, the
invariant every path keeps and the path-by-path check are in
`docs/macOS-foreign-memory-design.md` ("Self-modifying code: the model, the invariant").
In short: a guest-writable page is write-protected BEFORE the translator reads it (F1);
its first write, by a guest store or an embedder's write window, moves it to byte checks,
with one guest thread or many (no code-write window any more); the write protection comes
off in one place, only when no translation without checks of the page can exist or be
running; a registration change never waits and keeps the protection instead; a thread
whose fault goes to the embedder's handler is put at a safe point first; a refused,
allowed access is classified in one place for the ordinary and the misaligned-atomic path
(F6, R4-2); a byte check's fault is recognised by the host instruction (F2) and its state
is exact (F3) and its address is x86's (the first byte of the instruction in the page that
could not be fetched from, never a byte in its middle); a block split at a branch into its
middle keeps its checks; `fexmac_memory_write_end` without its begin changes nothing; after
a `siglongjmp` out of a limit-fault handler the guest thread is lost (busy for good). A fault on an allowed
access is not reported while other threads keep changing THAT page's protection (each
change runs it again; stop requests are still answered): an embedder that churns the limit
of a page the guest faults on delays the report for as long as it churns (F5).

**Guest faults on allowed accesses** (round 5, reviews of 1b: D0, D3, E2). A guest access
the registration allows that the host refused may be stale: a protection change was in
progress (the library's, or the embedder's limit from another thread). The fault handler
classifies it from the faulting page's own history (`RunAgainIfStale`), not from a budget
and not from unrelated activity: every change holds a ticket slot while in progress, and
the handler waits only for the changes that began before it looked
(`GuestMemory::WaitForChangesBefore`); then, if the host allows the access now, the
instruction runs again, once per change of that page's protection (a generation kept in
the page's lock word, raised at every unlock after its `mprotect`) and at most twice more
for announcements (which may stand for a remap anywhere): the same instruction faulting on
the same address with the page unchanged is a fault the host can never satisfy (a read past
the end of a mapped file, a hardware error, the embedder's own unannounced `mprotect`) and
is reported. A change of the page during the classification runs it again too. When the
thread has a stop, a resync or announced changes to answer, it runs again through the
dispatcher (a safe point), not by returning to the host instruction. History: a retry
budget of 100,000 per thread ran down and then reported an allowed store as a guest fault
(`mc-hook-stale-fault-during-lift`: rounds 3, 5, 7 failed); a read past the end of a file
was retried 100,000 times, 290 to 384 ms (`r1-file-past-eof`); and the first fix's global
change count livelocked under unrelated changes: with four threads arming and lifting a
limit on another page the fault was reported after 0.8 to 2 s (raw `mprotect`) and 8 s to
more than 40 s (past the end of a file) (`fexmac_memory_review2_test livelock`, four
churners: now 0.1 to 0.3 ms).

**Ordering of effects.** `fexmac_memory_changed`: the range is recorded before the
request is counted, and the threads are asked after; a thread that passes its safe point
after the call returns discards (or finds discarded) every range announced before.
`fexmac_memory_limit`: the limit applies to every protection the library computes from
the moment the bits are set; when the call returns, the host protection of each page
reflects it, and no protection wider than the state allows lands afterwards. Calls on
the same pages from several threads apply in some order; each page ends at the state of
the last call to set its bits. A range with pages not mapped on the host (a hole):
`UNSUPPORTED`, the limit is recorded for every page, and every mapped page has it applied
(a batch whose `mprotect` fails is applied page by page; before the review the mapped
pages were left writable: `r1-limit-hole`). A limit belongs to the address: memory the
embedder maps there later gets it when the change is announced and processed (by
`fexmac_memory_changed_wait` or at a thread's next safe point; before the review a remap
under a read-only limit left the page writable and the guest's stores unseen even with the
announcement and the wait: `r1-limit-remap`). Memory never registered cannot be limited
(`INVALID_ARGUMENT`): the library computes a page's protection from its registration and
had made read-only memory writable when a limit on it was lifted (`r1-limit-untracked`).
A host page all of whose guest pages were unregistered (`fexmac_memory_unmap`) is
RELEASED: the memory is the embedder's again (it may `munmap` it and another mapping may
land there), so the library never changes its protection again (no announcement, write
window, limit or destroy touches it), clears its limit, code and byte-check state, and
refuses a limit on it; mapping a guest page there again starts afresh. (The second review,
E1: an announcement re-applied an old limit and made a foreign mapping inaccessible, and a
new limit there was accepted: `mc-limit-after-unmap`, `fexmac_memory_review2_test
foreign`.)

**Safe points and the bound.** A safe point is the interrupt-page check at the entry of
every translated block and at every loop back-edge (blocks reached by linked branches and
by predicted returns included: the return lands right before the return block's entry
check), and the start of `fexmac_thread_run` and `fexmac_thread_call`. At its safe point
a thread discards the announced ranges if no other thread has yet (for every thread),
empties its call/return stack (it may hold return addresses into discarded code) and
looks its code up anew. After `fexmac_memory_changed` returns, a guest thread runs at most
the rest of the translated block it is in. The library also forgets its own write
protection of translated code on host pages whose protection or mapping is no longer the
one it set, so self-modifying-code detection works there again; it does not touch the
range's host protection (the embedder's change stands).

**Guest accesses the limit refuses** are the embedder's, also from translated code and
on a page that holds translated code: not claimed (way 1: passed to the handler installed
before the library's; way 2: `fexmac_handle_fault` returns 0), with `si_addr` set to the
first byte of the access in a limited host page (an unaligned store, a `rep movs/stos`
chunk or a 16- or 32-byte vector store that crosses into the page may be reported by the
host below it). The context is the library's and must not be changed: the guest state is written back
and the context returns into the library's resume point, so the thread is at a safe point
while the handler runs (fifth pass); the embedder records the access, lifts the limit
with `fexmac_memory_limit` and returns; the instruction runs again and completes as x86
would. One fault per page and arming, for every kind of write (`mc-write-watch-*`). The
pages an access touches come from its host instruction (`AccessSize`): every memory
instruction the translator emits is decoded (plain, unscaled, ordered, exclusive and
atomic loads and stores, pairs, AdvSIMD multiple and single structures including the lane
stores `movhps` and `pextrb` use, `DC ZVA`); an unknown one counts as one byte, so no page
the access cannot touch is reported (before the review lane stores counted as 64 bytes,
and a code-write fault at the end of a page handed the embedder a fault on the untouched
guard page after it: `r1-watch-spurious-guard`). A crossing store may fault on the HIGHER
page first (a 32-byte store is two 16-byte halves, high half first; x86 does not specify
the order either). Faults on limited pages also come from host code inside `fexmac_*`
calls that access guest memory for the guest (`fexmac_thread_call`'s stack writes): the
embedder's handler sees them as any fault in its process (`fexmac_fault_access` returns 0)
and lifts the limit as for the guest's own (`r1-watch-library-writes`). A guest access its
own protection forbids is the guest's fault first. An instruction fetch
from a no-read page stops the thread with a fetch fault flagged `FEXMAC_FAULT_HOST_REFUSED`
(translations made from the page before are discarded when the limit is set, and again
when it is lifted).

**Without an announcement** (the embedder forgot): stale code may run (the library cannot
see the change) and a raw `mprotect` may undo its code write protection. A guest access
the registration allows and the host refuses is a flagged guest fault, every time; a
fetch from guest code the host made unreadable, or a `hlt` or other #GP stop on it, is a
flagged fetch fault at the instruction, state exact. The process does not end, also for a
page made inaccessible while a thread is translating code from it (below).

**Guest code made inaccessible during translation** (round 5, review of 1b, D1). The
translator reads guest code only through `FEXCore::Utils::GuardedCopy`: plain loads
between two labels, and a fault handler that finds its pc there resumes at a fixup that
returns false (`fexmac_handle_fault` does, first, on any thread; with way 2 the embedder's
handler must pass the fault to it, as every SIGBUS and SIGSEGV). Every read goes through
it: the decoder's byte and field reads (a byte it cannot read is not executable: the guest
gets a fetch fault at the first such byte, rip at the instruction, state exact, as for a
non-executable page), the recorded-bytes gap fill, the shift-opcode probe, the
disassembly, the code cache's prefix key, full-bytes hash and validation diff (an
unreadable range is no match), the library's `hlt` check and its probe of a page before
write-protecting it. Byte-checked blocks take each instruction's checksum from the bytes
the decoder read (`DecodedInst::CodeCRC`), not from memory read again. The signal handler's
own read of a stopped instruction (`RepStringFaultAddress`) has the kernel copy the bytes
(`mach_vm_read_overwrite`), so there is no gap between a check and the read. So a limit to
no access from another thread or from a signal handler on the translating thread, or the
embedder's own `mprotect` or `munmap`, at any moment of a translation, ends as a guest
fetch fault, and the process lives (`fexmac_memory_review_test
r1-limit-none-while-translating-other`, `-self`: before, SIGBUS in `Decoder::ReadData`
within 14 to 28 ms, 6 of 6 runs; now 49,705 and 67,139 fetch faults in 6 s, no death). A
limit's fetch fault is not handed to the embedder's handler (the guest did not fetch yet:
the translator read ahead), and the guest's own fetch then stops as described above. The
core no longer prints `NoExec`/`PartialDecode instruction in entry block` for these
ordinary guest faults (it did on standard error). The same holds for code that checks its
bytes (moved to byte checks): its run-time check is a load of the instruction's own bytes,
and a fault there is an instruction fetch fault at the instruction (access EXECUTE, state
exact), never handed to the embedder's handler as a data read (second review, E4:
`mc-smc-checked-fetch-protnone`, `-limit`). Behaviour change for an embedder that
materialised guest CODE lazily on a no-access page from its own fault handler: it saw the
translator's read on `macos/v1`; now the guest stops with a fetch fault. Such an embedder
makes the code present, announces it (`fexmac_memory_changed`) and runs the thread
again.

**Cost.** Nothing in generated code for pages that are not byte-checked. At a run's start,
two atomic loads; in the fault handler, one load before the limit check; when
translating, a call per guest-code read (`GuardedCopy`) and no kernel query. The frontend
keeps its cached executable range across blocks while the library's epoch
(`SyscallHandler::ExecutableRangeEpoch`, raised by registrations, the no-read limit bit,
the byte-check mark with one thread, and the guest thread count) stays the same. Before the
review the library asked the kernel's region map three times per translation on registered
memory and once on unregistered memory: with one block per translation (`TR_INDIRECT=1` in
the review's `TrBench.c`: every indirect target, return target and called function in real
code), 1.3 to 1.6 µs per block became 3.1 to 3.8 µs on one thread and 5.2 to 5.4 µs became
21.8 to 26.3 µs wall on 8 (the review measured; the author's own benchmark put about 500
blocks in one translation and so measured nothing). Now, alternated with `macos/v1`, three
rounds each (`r5-logs/1b/trbench-review-tool-epoch.log` and the final eight-thread run):
one thread, registered memory, ratio of means 1.007 (wall) and 1.004 (CPU); unregistered
1.024 and 1.020; eight threads unregistered 0.999. After the second review's redesign
(RWX code is byte-checked only on pages written while several threads exist), RWX code on
eight threads 0.99 wall and 1.01 CPU of `macos/v1` (`trbench-rwx-redesign.log`; the first
redesign cost 1.35 to 1.40 CPU there). Headline figures at the library default, and what
an embedder should do about code sharing 16K host pages with data: the port status
document, "Headline figures and the self-modifying-code default".

**Tests.** `fexmac_memory_test` (linked like `fexmac_c_test`): `mc-mprotect-same-thread`,
`mc-mmap-same-thread`, `mc-munmap-same-thread`, `mc-protnone-same-thread`,
`mc-other-thread-wait`, `-no-wait`, `-no-multiblock`, `-tsodeferred`,
`mc-from-signal-handler`, `mc-write-watch-installed`, `-host-owns`, `mc-limit-honoured`,
`mc-limit-no-access-data`, `mc-handlers-chained-three-installed`, `-host-owns`,
`mc-code-cache` (a cached block for a changed range is not loaded: the cache compares the
hash of the live guest bytes; unchanged bytes are loaded again), `mc-host-call-in-range`
(the registration, not the bytes, decides), `mc-host-call-byte-checked-page`,
`-limited-page`, `-unmapped-page` (round 5 integration: a point on a page that moved to byte
checks, is limited to no access, is announced or unregistered still runs its host function
and reads nothing there; a point added inside a byte-checked translation is reached, which
only the registration's discard can do), `mc-undo-iretq-limit`, `-enter-limit`,
`-far-call-limit`, `-enter-then-store-limit` (round 5 integration: an instruction that saves
an undo record and whose stack access hits the embedder's limit runs again from the state
before it, in the four option sets, the access whole or only partly on the limited page;
the next fault reports its own state), `mc-mixed-page`, `mc-stress` (4 guest threads
translating and rewriting their code, 2 host threads and signal handlers announcing and
limiting; `MC_STRESS_OPS`, `MC_STRESS_GUESTS`, `MC_STRESS_NOTIFIERS`, `MC_STRESS_SMC`,
`MC_STRESS_SHARED_SMC` vary it), and `mc-forgot-*` (no announcement).
`fexmac_memory_hook_test` (`fexmac_testing`): a limit call by another thread between the
library's computing and applying a protection (`fexmac_testing_set_apply_hook`), three
ways; `MC_BREAK_PAGE_LOCK=1` runs it against a build without the page lock
(`fexmac_testing_apply_without_page_lock`), which it must catch. `fexmac_memory_bench`
measures the calls and a write-watch round trip. Round 5, second request:
`fexmac_memory_test mc-smc-*` (self-modifying code with several threads, above);
`fexmac_memory_hook_test` `mc-hook-stale-fault-during-lift`, `-range-before-count`
(`fexmac_testing_set_post_change_hook`: the range is stored before the count that
publishes it), `-late-limit-handed-on` (`fexmac_testing_set_fault_hook`: a limit set
inside the fault handling still hands the fault on), `-fork-during-apply`,
`-range-limit-during-unprotect` (a multi-page limit during the library's own change);
`fexmac_memory_review_test`, the first review's probes adopted (`r1-*`: limits over holes,
remaps, unregistered memory, reads past the end of a file, straddling fetches, limits
while translating, safe points of callbacks and host functions, 40 announcements into 16
slots, write-watch forms, two signal storms).

## Guest memory faults

A memory access fault in translated code (item 6) ends the run with
`FEXMAC_STOP_GUEST_FAULT`:

| Field | Value |
|---|---|
| `instruction_address`, state `rip` | the faulting guest instruction |
| `trap_number` | 14 (#PF) |
| `fault_address` | the address the host reported (the first byte of the access, or of its inaccessible part) |
| `access` | `FEXMAC_ACCESS_READ` or `_WRITE` (an atomic read-modify-write counts as a write: the instruction is decoded, because the syndrome's WnR bit reports the read half of an atomic on a PROT_NONE page); `_EXECUTE` for a fetch |
| `error_code` | x86 bits: `FEXMAC_PF_PRESENT` (1) if the page is mapped with some access, `_WRITE` (2), `_USER` (4, always), `_INSTRUCTION` (16) for a fetch |
| `signal`, `si_code` | what a Linux kernel would deliver: SIGSEGV with `SEGV_MAPERR` for an unmapped page, `SEGV_ACCERR` for a page whose protection forbids the access (a PROT_NONE page has no PRESENT bit, as Linux reports it); SIGBUS with `BUS_ADRERR` if the registered protection allows the access but the host refused it (a file mapping past its end, an embedder's own `mprotect`). Host signal numbers (SIGBUS is 10 on macOS, 7 on Linux) |

Without registered memory the library goes by the host fault: macOS raises SIGSEGV for an
unmapped address (reported as `SEGV_MAPERR`, not present) and SIGBUS for a protected page
(`SEGV_ACCERR`, present for a permission fault, not present for PROT_NONE).

**Control transfers to an address with no code** (round 2 review). A jump, call or return
(direct, through a register or memory, `ret imm16`, `iretq`, or rip set by the embedder
before a run or in a system call callback) to address 0, to unmapped memory or to a
non-executable registered page ends the run with `FEXMAC_STOP_GUEST_FAULT`, trap 14, a
fetch (`FEXMAC_ACCESS_EXECUTE`) at the target, rip the target and the stack as x86
leaves it (a call's return address pushed). Until round 2 a transfer to 0 killed the host
process, and one to unmapped memory with nothing registered did too. Three causes, each
fixed on macOS only (other platforms' tables and code are upstream's):

- The inline lookups (`ExitFunction`, the dispatcher's L1 probe) compare only the guest
  address, and an empty L1 entry is all zeros, so rip 0 matched slot 0. Slot 0 now holds
  guest address 1 after every clear (rip 1 indexes slot 1, so nothing can match it); an
  invalidated entry gets its old address with the lowest bit flipped instead of 0 (which
  also indexes another slot), so the stale host code it keeps (for concurrent readers) can
  never be reached, also not by a jump to 0 after invalidating a block in slot 0, the
  reviewer's stale variant. The C++ probe also requires host code. No instruction is
  added to the inline lookups.
- A return through the call/return stack popped an empty or cleared entry (0, 0), matched
  a return to rip 0 and returned to host address 0. A hit now needs non-zero host code:
  one `cbnz` more on the return path.
- With nothing registered every address counted as executable, and the translator read
  unmapped memory. It asked the host's map (`mach_vm_region`) for the region holding the
  address; since round 5 the translator's reads are guarded instead (`GuardedCopy`, "Guest
  code made inaccessible during translation"), and a byte it cannot read is a fetch fault,
  with no kernel query. Writable stays true (the code cache key uses it).

Tests: `transfer-to-zero` and `transfer-to-zero-registered` (13 transfers, each fresh,
after other code and after invalidating slot 0, multiblock on and off, ordering on,
deferred and after the switch: 234 each); each half of the lookup fix alone still
crashes or runs stale code (`rip 0 set before running` ran the old translation, the
others crashed); fault differential `xfer-*` (60 cases with their flag preludes: before
the fix the `ret`-to-0 forms died). Cost of the `cbnz`: not resolved yet. Measured on a
saturated machine (load average 64 to 69, two runs of 5 launches each way, `tso_on`),
`calls` 57.9 and 54.3 ms with it against 68.6 and 47.8 without, `interp` 412 and 464
against 398 and 380, `deep_recursion` 113 and 106 against 87 and 93: the spread between
runs of the same binary is as large as any difference. To be measured on an idle
machine (the round 2 report gives the command).

### Guest memory faults: what is exact

Checked by `Scripts/macos_fault_diff.py` (the package D review's differential harness,
kept as a permanent test; tool `fexmac_fault_diff`): 789 programs since the round 5
integration (709 at the round 4 integration, 368 at 1.0; round 5 added 36 with a fault right
after an instruction that saves an undo record, and 44 `stub-*`, `rvw1a-*` and `rvw1b-*`
programs that fault inside a misaligned back-patch stub), each also run with three flag
preludes inserted right before the marked instruction (CF PF AF SF OF set; ZF PF set; all
clear), so 3,156 in all, each with
one marked
instruction that faults on a test page, in all four multiblock/TSO combinations, each
translated with `SMCCHECKS` full and none, comparing the complete guest state (all GPRs,
rip, rflags, MXCSR, x87 control/status/tags and registers, MMX, XMM, YMM upper halves,
FS/GS bases, a hash of the data pages) at the fault against a reference run (the marked
instruction replaced by `hlt`; for `rep` forms, the same program with rcx set to the
elements x86 completes before the fault), the result after fixing the page and resuming
against a clean run, the result of the embedder's guest-signal round trip (the state
read at the stop written back unchanged with `fexmac_thread_set_state`, then the page
fixed and the program resumed) against a clean run, and, for writes, the result through the write-protection path
(`mtrack`) against `SMCCHECKS` full. The data area is mapped at a fixed address so that
stored addresses compare alike. Every difference fails the test unless
`Source/Embedding/tests/fault_diff_known.txt` lists it; a listed difference that
disappears fails it too. The programs cover every ALU, shift, rotate and bit-test form on
memory at every size with CF live afterwards (`rmw-*`), `xadd`, `cmpxchg`, `shld`/`shrd`,
`pop [m]`, `leave`, `enter`, `push`/`call` across a page, 16- and 32-byte stores and
`fxsave` across a page, x87 store-and-pop, and 121 `rep movs`/`rep stos` cases (every
element size, both directions, faults at offsets 1 to 65 into a 32-byte chunk, overlapping
copies ahead and behind by 1, 3, 8 and 31 bytes, a faulting source).

**Exact (the state before the instruction, and running again gives x86's result):**

- Loads, plain stores, register `push`/`pop`, `call`/`ret`, vector and x87 accesses,
  `lock` operations. On macOS the core flushes its whole register cache (DF, MMX, the AVX
  upper halves, cached context values) and puts the flags in their canonical form before
  every instruction with a memory operand, and writes a virtual x87 stack back to the
  frame first (`Core.cpp`, `__APPLE__`). Before this, a fault after `std` reported DF
  clear, after `movq mm0, rax` mm0 was 0, after `vpcmpeqb ymm0` the upper half was stale,
  and after `fld1; fldpi` the x87 stack was empty.
- **`pop [m]` and `leave`** changed rsp before their faulting access. Pure reorder
  (`OpcodeDispatcher.cpp`, `__APPLE__`): load, store, then move rsp; `leave` loads from
  rbp before setting rsp and rbp. `pop` to an address that uses rsp (which x86 computes
  from the incremented rsp) keeps the core's form and saves rsp in the undo record below.
  The reorder is also faster: `push; pop [m]` loops as before, a `leave` loop 25% faster
  than `macos/v1` before package D (no read-modify-write handle).
- **Read-modify-write instructions on memory** change the flags before their store in
  the core's handlers. Two designs, chosen per handler:
  - *Store first, flags after* (`OpcodeDispatcher.cpp`, `__APPLE__`): `add`, `or`, `and`,
    `sub`, `xor`, `inc`, `dec`, `neg`, `adc`, `sbb` (the result with the incoming carry
    by a non-flag-setting add), and `shl`/`shr` by an immediate or 1 on memory compute
    the result, store it, then compute the flags from the operands still in registers
    (the logical and shift forms recompute the result for the flags, since the register
    allocator would otherwise compute the stored value straight into the PF register).
  - *Already in order:* `lock` forms, `xadd` and `cmpxchg` on memory (always atomic) and
    `bts`/`btr`/`btc` on memory change state only after their single faulting access
    (checked, also misaligned through the split-lock emulation path).
  - *Undo record* for the rest: rotates, `sar`, shifts by `cl` (a zero count keeps every
    flag), `shld`/`shrd`. Before such an instruction (chosen in `Core.cpp` by opcode name,
    a memory destination and, for shifts, the opcode byte) the translated code stores
    NZCV, the raw PF and AF (not for rotates, which keep them: saving them makes them
    live, which was most of the cost), and for an rsp-based `pop` rsp, into
    `CPUState::UndoNZCV/UndoPF/UndoAF/UndoRSP`, sets `CPUState::UndoMask`, and clears it
    after the instruction. It is saved after the per-instruction self-modifying-code
    check, which can leave the block for retranslation (a record left set there would
    be applied to the next faulting instruction). The fault path (`Faults.cpp`,
    SpillGuestState) uses the saved values when the mask is set. The mask lives in the
    thread frame rather than in the RIP-entry metadata, so the fault path needs no
    lookup.
  - Cost against `macos/v1` before package D: loops of `add/sub/inc/or`, `adc/sbb/add`, `lock add; lock
    xadd` and `shl/ror/bts` on memory run at +0 to 4%; a loop of only record-carrying
    forms (`rol [m],cl; rcl [m],1; sar [m],3`) +15%, of rotates only +13%. With a record on every
    read-modify-write (the first version of this rework) such loops took +65 to 130%.
  - **Flags at the fault are the flags before the instruction**, also the ones it
    overwrites and ones the rest of the block overwrites unread: before every instruction
    that can fault the translator emits `KeepFlagsLive`, an IR op with no code that the
    flag passes treat as reading every flag, so the incoming flags are materialised (host
    NZCV, PF/AF registers) where the fault can happen; every such instruction changes the
    flags only after its last faulting access or saves them in the undo record. Measured
    free (the loops in `docs/macOS-port-status.md`). For the store-first forms the
    operands the flag calculation takes as they are go through a copy made after the
    store: otherwise the register allocator put the loaded value straight into the AF
    (or PF) register before the store (AF was lost at faults with AF set). Implicit stack
    accesses (`call`, `ret`, `pushf`, `popf`, `iret`) count as instructions that can fault
    too (CF was reported inverted at a fault in `call` after `add r, 0`). x87
    store-and-pop pops after the store (checked; no record needed). Before this, `stc; sbb qword [m], 1` on 0x100 resumed to 0xff (x86 0xfe).
- **`rep movs` / `rep stos`** (JIT `MemCpy`/`MemSet`/`MemCpySrcBase`,
  `EmitRepStringInPlace` in `MemoryOps.cpp`): the loop uses the guest's own rcx/rsi/rdi
  static registers as its induction variables (with fs:/gs: on the source, the segment
  base is added to every source access and rsi keeps counting x86's way). One element is
  loaded and stored before the registers move. 32-byte chunks (`ldp`/`stp` of two q
  registers) run in batches during which neither the source nor the destination chunk
  crosses a 4K page, so a chunk faults whole or not at all, where x86 stops. When the
  destination is 1 to 32 bytes ahead of the source in the direction of the copy (the copy
  reads what it wrote), elements go one at a time in x86's order, except a forward byte
  copy with rdi = rsi + 1, which is a fill with the first byte; a source ahead of the
  destination is never read after being written, so whole chunks (loads before stores)
  are used however close. Plain and TSO (`ldapr`/`stlr`, per element) forms; both
  directions. The interrupt page is written after every batch and every 64 elements, so
  a stop request lands inside a long `rep` with exact registers (`stop-rep-movs`). A
  fault reports the first inaccessible byte of the element at rdi (store) or rsi plus
  base (load), not the host's chunk address (the harness checks it on every rep case).
  `rep lods`/`scas`/`cmps` were already exact.
- **Multi-part stores:** a 32-byte store is emitted as two 16-byte stores, the upper half
  first, so a store running into an inaccessible page above writes nothing; `push`,
  `call`, 16-byte stores and `cmpxchg16b` across a page write nothing before the fault
  (checked). Since the final review of round 4: `enter` with nesting loads the nested frame
  pointers first and probes its highest and lowest slot with an atomic add of 0 (a write
  access that changes nothing) before storing, a far call probes its lower slot the same
  way, and the 80-bit x87 store writes its upper 2 bytes first, so none of them writes
  anything before a fault (`x2-enter-*`, `x2-callfar*`, `rvw-fstp-tbyte-*`); the registers
  of `iretq`, `enter` with nesting and a far call are restored by the undo record.
- **Compare-exchange:** a failing `lock cmpxchg`/`cmpxchg8b`/`cmpxchg16b` on a page that
  cannot be written faults (x86's locked write); a misaligned `cmpxchg16b` is a guest
  #GP(0) (trap 13, `x1-16b-mis-gp`). The final review's 382 compare-exchange cases (`x1-*`).

**Not exact, at the fault only (listed in `fault_diff_known.txt`; running again gives
x86's result in every case):**

- A 32-byte store whose *lower* page is the inaccessible one has already written its
  upper 16 bytes. (Order cannot fix it: one of the two pages faults either way; a write
  probe of the lower half costs an atomic per 32-byte store, or a page-crossing check and
  branch on every one. Not done.)
- `fxsave` across a page may be partly written (x86 may leave it partly written too).
- Masked moves and gathers (final review of round 4; also on 1.0): a 256-bit
  `vmaskmovps/pd` or `vpmaskmovd/q` load whose upper half faults has already written its
  lower half into the destination; a masked store has already stored the lanes below the
  faulting one (the SDM says only that masked-off lanes never fault; whether x86 leaves
  earlier lanes written is not stated there); a gather has written its completed elements
  into the destination but not cleared their mask bits, which x86 does (SDM: "those
  elements that have been gathered are placed into the destination register" and "have
  their mask bits set to zero"). Masked-off lanes never fault and are never written.
  `msk-*` cases; six entries in `fault_diff_known.txt`.
- (The 80-bit x87 store, `enter` with nesting and a far call wrote part of their data before
  a fault until the final review of round 4; fixed.)

The embedder may then fix the cause (map or unprotect the page) and run again, which runs
the same instruction (`fault-mid-block`, `fault-store-loop`, the `guest-*` subtests), or
set a new state, for example a guest signal frame it built, and run (`fault-fetch`).
Faults that are not the guest's are still passed on (`unclaimed-fault-dies`,
`callback-callret-guard-passed-on`, `guest-fault-hosted` for a host fault).

## Host calls and guest calls (2.3)

An embedder that implements a guest program's imported libraries natively needs guest
code to call host functions (G1), host functions to call guest functions on the same
thread (G2: comparators, callbacks), and "call this guest function and give me the
result" (G3: thread entries, initialisers, callbacks from host-created threads). The
header (`fexmac.h`, "Host calls and guest calls") is the contract; this section adds
how it is implemented, why, what it costs and how it is tested.

### What the embedder sees

- **Host-call points are guest addresses.** `fexmac_host_call_add(context, address, fn,
  user_data)` registers one; `fexmac_host_call_add_range(context, first, stride, count,
  ...)` registers a dense table of them (an import area of stubs 16 bytes apart, one
  registration for tens of thousands of entries; `call->index` tells them apart). Any
  transfer reaches a point: `call`, `jmp` (tail calls), through a register or a table,
  `ret`, or running on into it from the instruction before. The bytes at the point
  (if any) are never translated or read: it may be unmapped, a stub, or a table entry.
- **The host function sees the System V registers at a function's first instruction**
  in a `fexmac_host_call` record the library fills: `rdi rsi rdx rcx r8 r9`, `rax` (al is
  the vector-register count of a variadic call), `xmm0`-`xmm7` and `rsp` (return address
  at `rsp`, stack arguments from `rsp + 8`). It returns `rax`, `rdx`, `xmm0`, `xmm1` in the
  same record, and an action: `RETURN` (the guest returns as `ret` does), `STOP` (return,
  then `fexmac_thread_run` returns `FEXMAC_STOP_HOST_CALL`: for leaving a thread) or
  `JUMP` (continue from the state it set with `fexmac_thread_set_state`: setcontext,
  longjmp, exception dispatch). Callee-saved registers, MXCSR, the x87 control word and
  the direction flag are as at the point; the other caller-saved registers and the
  arithmetic flags are unspecified (this implementation leaves them unchanged unless the
  host function made guest calls).
- **The host's floating-point mode** is in force in the host function (the FPCR the host
  thread had when the run started), never the guest's MXCSR; a nested guest call runs in
  the guest's mode as it was at the point, and gives the host function its own FPCR back
  afterwards, even one it set itself.
- **Guest calls** (`fexmac_thread_call`): arguments in a `fexmac_guest_call` record (six
  integer, eight vector, al, words copied to the stack), the stack aligned as the ABI
  requires, a return address that belongs to the library: the first address of a 16K
  page it reserves inaccessible at context creation, at `fexmac_config.return_page_address`
  or by default at 0x7ff000000000 (else where the kernel puts it; never over an existing
  mapping), reported by `fexmac_context_return_address`. Registering it as guest memory
  or a host-call point is refused (`BUSY`); the embedder must not map it itself
  (`rv-return-page`: before, the kernel placed it next to the embedder's mappings and
  `fexmac_memory_map` over it succeeded, after which guest code there was taken for the
  return point). The whole state is put back after
  the return. A stop before the return leaves the call pending: `fexmac_thread_run`
  continues it (and returns `FEXMAC_STOP_RETURNED` when it returns),
  `fexmac_thread_call_abandon` drops it. A host thread that has never run guest code
  creates a thread, sets `rsp`, and calls.
- **Registration costs and limits.** Register import tables as ranges, on pages that hold
  no code. A range costs nothing per point until a point is first reached, apart from 32
  to 64 bytes for each 4K guest page holding one of its points (the registry's page
  filter, an open-addressed table kept at most half full; for at most 65,536 pages, so up
  to 4 MiB; a range over more pages is kept as one entry). The filter never shrinks: after
  400,000 single points on separate pages are removed, about 16 MiB stay until the context
  is destroyed. A point's site, once reached, costs up to about 128 bytes more in the
  lock-free table translations search (with its replaced copies). Translations look points
  up without a lock: code on pages without points pays nothing measurable, but code on the
  same 4K pages as points (or inside the span of a range over more than 65,536 pages) pays
  an exact search for every decoded instruction, about +10 ns per instruction with 40,000
  points registered and +30 ns with 400,000 (about +60% on that code's translation;
  measured by the round 5 review). A single point about 120 bytes and 0.4 µs (the reviewer: 40,000 single
  points in 16-18 ms and 4.85 MB, 400,000 in 184-351 ms and 44.8 MB; as one range under
  0.1 ms and nothing). Register evenly spaced import tables as ranges. A range has at
  most 2^32 - 1 points; a guest call at most 2^20 stack words. The per-point record of a
  point that was reached, and each registration's binding, are kept until the context is
  destroyed (a thread may still hold them): about 92 bytes per add-and-remove cycle of a
  reached point. A point's own translation is never cached, so each process translates
  each point it reaches once (the code around it is cached as usual): 40,000 points each
  reached once cost 38 to 47 ms and 40,001 translations on the M6 (`fexmac_hostcall_bench
  --case reach-points --calls 40000`, load average 3). Pre-translation does not cover
  them as designed.
- **Details of the return.** `set_state` inside a host function followed by `RETURN`:
  the state set is kept, `rsp` included (the return pops from it), except `rip` (replaced
  by the popped return address) and `rax`, `rdx`, `xmm0`, `xmm1` (from the record); to
  continue elsewhere, `JUMP`. A structure returned in memory: write it to the address the
  caller passed in `rdi` and return that address in `rax` (`call->rax = call->args[0]`),
  as the ABI requires. The x87 stack is left as at the point (empty, by the ABI); a
  `long double` result goes in through `set_state` and `JUMP`. With the trap flag set by
  the guest, the `call` reaching a point traps with `rip` at the point and the next step
  makes the whole host call (`rv-trap-flag`). Stop reasons 6 (`HOST_CALL`) and 9
  (`HOST_UNWOUND`) come from `fexmac_thread_run` too, once points are registered.
- **Nesting**, to `FEXMAC_CALL_DEPTH_LIMIT` (64) guest calls in progress on a thread;
  one more returns `FEXMAC_ERROR_TOO_DEEP`. A stop inside a nested call goes to the host
  function that made it, nowhere else. Measured host stack per level: 1,456 bytes,
  including a small host function of the test's own (`nest-depth`); 64 levels need
  about 93K, within a secondary thread's default 512K.

The interface is specified by what the embedder sees, so a different implementation (an
exit from a virtual machine at the point, for example) can provide it: nothing in it
depends on how the translator reaches the host.

### How it works (mechanism (d): a registered host-call table)

The core asks the library, through two new `HLE::SyscallHandler` methods, whether an
address is a point (`HostCallAt`, which returns a token: the library's per-point record)
and whether any point lies in a range (`HostCallInRange`).

- **At translate time** the frontend ends a block just before a point (an instruction
  that only overlaps a point runs normally), never follows a branch into one in a
  multiblock unit, and never makes a point an entry of a unit after a `call`. A branch to
  a point is an ordinary exit: it is linked, like any other, to whatever translation the
  point has.
- **At run time** a point is reached through the dispatcher's lookup like any address
  (so indirect branches, returns and tables work), and its translation, made by
  `OpDispatchBuilder::HostCallBlock`, is the core's `Thunk` IR op (which writes every
  guest register to the frame and calls a host function on the dispatcher's host stack)
  followed by a guest `ret`. The library resolves the thunk name `HostCallThunkName` to
  its entry, which fills the record, switches to the host's floating-point mode, calls
  the embedder's function and returns into the translation: no fault, no return from
  `fexmac_thread_run`, and the guest's return is predicted by the call/return stack.
  `STOP` and `JUMP` leave the translation through the dispatcher's stop handler or its
  fill-state entry instead.
- **A nested guest call** runs the dispatcher again on top of the host function's stack.
  Where stops leave to (`Frame->ReturningStackLocation`) is saved and restored around it,
  and the core's `SignalHandlerRefCounter` is raised meanwhile, so a code buffer that the
  nested call's translations replace is kept, and still recognised as translated code by
  the fault handler, while outer translated code that will be returned to lives in it
  (`nest-code-buffer-switch`). The call/return stack pointer is part of the saved state
  and is the same after a nested call as before it (`nest-callret`).
- **Registration** changes the table with the core's invalidation lock held exclusively
  and discards translations of the affected addresses in the same step, so one
  translation never sees two answers. A point's translation is listed under its guest
  page in the code buffer's shared lookup map (without reporting the page as holding
  code), so removal discards it; before that fix a direct call to a removed point found
  the old translation again and re-entered it for ever (found by mutant M04 not being
  caught; `hc-register-translated` now reaches a removed point by a direct call).
- **The code cache.** A point's own translation is never stored. A translation whose
  guest code (first to last byte) contains an address registered now as a point is not
  used (`DiskCache::MayUseCache`). The cache's lookup key is also computed by decoding
  the first 64 guest bytes with the current frontend, which stops at a point, so a point
  within those bytes changes the key; the explicit check covers points further in
  (`hc-cache` puts one at byte 65). A translation that ends at or branches to a point
  does not depend on whether it is still registered, so registration is not part of the
  key. Pre-translation (round 5) uses the same path. No change to cache contents or to
  code generation without points, so the cache port revision is unchanged.
- **`0F 3F`**, the core's private thunk opcode, is #UD on macOS (as on x86), so guest
  bytes cannot reach the thunk handler the library now installs (`hc-thunk-opcode-ud`;
  before, it crashed the translator on a null thunk handler).

### Why this mechanism

Measured per call (`fexmac_hostcall_bench`, 28 Nov 2026, load average 8.6: other
workers' processes used about 7 of 12 cores, Super cores among them, so "super" runs
also landed on Performance CPUs 8 to 11; CPUs recorded in `r4-logs/B/bench/`):

| Case | Super | Performance | Efficiency |
|---|---|---|---|
| native arm64 indirect call | 0.4 ns | 0.7 ns | 3.1 ns |
| (d) empty host call | 35.5 ns | 41.0 ns | 174 ns |
| (d) host call reading six arguments | 36.4 ns | 40.2 ns | 178 ns |
| (d) empty, guest MXCSR not the host's mode (FTZ/DAZ: common in games) | 54.4 ns | 61.1 ns | 245 ns |
| (d) host call doing a full `fexmac_thread_get_state` | 81.4 ns | 112 ns | 412 ns |
| (d) host call making a nested guest call of `ret` | 206 ns | 256 ns | 1,065 ns |
| `fexmac_thread_call` of `ret`, top level | 164 ns | 198 ns | 845 ns |
| (a) stub ending in `syscall`, callback with get/set state | 124 ns | 150 ns | 702 ns |
| (b) non-executable target: run returns a fetch fault, embedder emulates the call | 191 ns | 243 ns | 1,005 ns |
| virtual-machine exit (round 3) | 670 ns (3,000 cycles) | | |

(d) is 3.5 times cheaper than (a) and 5 times cheaper than (b), and it is the only one
that is exact by construction: (a) needs a stub in guest memory per import point and a
reserved system call number (a guest that uses that number, or code that executes the
stub's `syscall` some other way, is misdispatched), and its "host call" is visible to the
guest as a system call; (b) turns every call into a whole return from
`fexmac_thread_run` and needs the embedder to tell its points from real fetch faults (the
stop is identical: a #PF with the instruction-fetch bit at the target, `rsp` pointing at
the return address after a `call` and unchanged after a `jmp`, `candidate-b-stop-state`),
logs a translator error per point, and works only with registered memory. (c), the
core's existing thunk mechanism, puts a custom-IR trampoline at the address that jumps to
a guest-side stub containing FEX's `0F 3F` opcode and a 32-byte name, passes one pointer
argument (a guest-side packer per signature, not the System V registers), is never cached
and keeps code next to it out of the cache (`MayUseCache` refuses any unit with a custom-IR
entry), and its trampoline translations are listed under no code page, so they are never
discarded. (d) keeps its one good part, the inline `Thunk` op, and drops the rest;
(c) itself is rejected and was not measured separately (its call would cost (d)'s plus one
linked block).

G4 (narrow register access) is answered by the record: the full `fexmac_thread_get_state`
from a host function costs 46 ns more per call (about 2.3 times an empty host call), so
the record carries exactly the registers the ABI uses, and nothing else is added.

### Ordering, faults, threads

- **Memory ordering at the boundary.** With ordering emulation on (the defaults' scalar
  ordering, `TSOENABLED`, or `TSODEFERRED` after its switch), translated code makes guest
  loads acquire and stores release while host code's are plain. The library puts a
  barrier at every crossing: into host code (host call, system call callback, return from
  a nested guest call, end of a run) `dmb ishst`, so the guest's earlier stores are seen
  before the host's; into guest code (return from a host function, start of a nested
  guest call, start of a run, after the callback) `dmb ishld`, so the host's earlier loads
  come before the guest's. Store-then-load needs nothing (x86 allows it). Cost, measured
  in pairs (`--tso on|off`, 5 pairs each, load average 17): an empty host call 47.4 ns
  against 40.8 on a Super core, 155.8 against 152.6 on an Efficiency core; with a guest
  FP mode that differs from the host's 60.3 against 57.7 and 217 against 210. The reviewer
  measured the plain-load-then-acquire-load reordering natively on the M6 (50,873 to
  634,719 per 1e9 reads); the guest-level litmus (`hc-ordering-litmus`, message passing
  with the load or the store in a host function, a nested call, or the system call
  callback) shows no forbidden outcome on this M6 even without the barriers (the
  register fill and FPCR write between the two loads are long enough), so the test that
  fails without them is `hc-boundary-barriers` (a testing-only count: 1,001 each way for
  1,000 host calls with ordering on, 0 with `TSOENABLED=0` or before a `TSODEFERRED`
  switch). The embedder's remaining duty: ordering between two accesses INSIDE one host
  function is the host code's own (use C11 acquire/release where the guest's protocol
  needs x86 ordering, a seqlock reader for example).

- **TSODEFERRED.** A thread in a host function is in host code like one in its system call
  callback: the ordering switch does not count it and clears its call/return stack, and
  the host function may create threads and call `fexmac_context_mark_memory_shared`
  without waiting for itself (`hc-ordering-deferred`; it hung before). While ordering is
  deferred the host call takes the registry lock once in and once out; afterwards it
  takes none.
- **Exact faults** around a call are unchanged: a push that faults stops at the `call`
  with `rsp` unchanged and the host function not called (`hc-fault-at-call`); a fault
  after the return, also back in old-buffer code after a nested call, is reported at its
  instruction (`hc-actions-exact-faults`, `nest-code-buffer-switch`).
- **A fault in the host function** is not the library's: every claim the library makes
  is for a PC in translated code or the dispatcher. It reaches the handlers like any host
  fault (`hc-host-fault-recovered`: the embedder's chained handler recovers with
  siglongjmp inside the host function; `hc-host-fault-unhandled`: without one the process
  dies with no library message). If a handler jumps out past the host function, see
  "Unwinding" below. The library's state is consistent whenever the host function
  returns; a jump out of it is repaired at the next entry, as described there.
- **Self-modifying code**: a host function that rewrites the guest code it returns to
  (inside `fexmac_memory_write_begin`/`_end`) gets the new code after the return
  (`hc-smc`); the write window discards the translation and clears the call/return stack.
- **Stop requests** during a host function are answered after it returns, at the next
  block entry or back-edge; during a nested call, by that call (`nest-stop-request`).

### Unwinding

Unwinding across the boundary is out of scope. Two unsupported cases are detected:

- **Guest code leaving a nested guest call** (a guest `longjmp` to a frame of the code
  that made the host call: a qsort comparator, a libpng-style error callback). Two signs,
  either enough, checked at the call's next host call or system call (before it is made)
  and at every other stop it reaches: `rsp` above the slot where the call pushed the
  library's return address (and less than 8M above the host-call point's `rsp`), which
  the call's own code never has, since only the stack arguments and the red zone lie
  between; or that slot no longer holding the library's return address, because code
  that jumped out pushed over it. The first catches the final review's F4 pattern (jump
  out, then call the same routine again from a deeper frame, 70 times: before this fix
  nothing was reported, 64 nested calls piled up and the guest's one exit system call
  went to the wrong host functions; `unwind-longjmp-deeper`, case 0); the second catches
  a jump after which frames were pushed below the slot (case 1). Reported as
  `FEXMAC_STOP_GUEST_UNWOUND` by that nested call, with a stop's own details kept and its
  reason in `reserved` (`unwind-guest`, `unwind-guest-syscall`, `rv-unwind-undetected`).
  At every level a return to the library's address with `rsp` not right above its slot
  is reported too. A stop request that lands exactly at the library's return address
  after the call's own `ret` is not taken for unwinding (`rv-stop-stress` found that).
  **Not seen** (neither sign): a jump landing more than 8M above the point; the first
  jump onto another stack below the slot (case 3: later jumps back onto that stack are
  seen, 69 of 70); a jump after which the guest moves `rsp` below the slot with one
  `sub` and writes nothing over it before the next check (case 2: the calls pile up to
  the depth limit); and guest code that returns, exits or loops without a host call,
  system call or stop. A top-level call has no host frame to unwind across and is only
  checked for the wrong-frame return (`rv-unwind-continue`). Continuing a call after such
  a stop disarms both checks for it; `FEXMAC_CALL_NO_UNWIND_CHECK` switches them off
  from the start (`unwind-fiber`). **What to do with it:** abandoning the call rolls
  back to the host-call point; to let the longjmp complete, read the state, abandon, set
  that state and return `FEXMAC_HOST_CALL_JUMP` (`unwind-guest-adopt`; the F4 cases 0, 1
  and 4 do this for every jump and the side-effect host call then runs once, at the top
  level).
- **Host code leaving a host function without returning.** A C++ exception is caught by
  the library around the call (the library is compiled with exceptions; translated code
  has no unwind information, so it must never be crossed). A `longjmp` is noticed by
  comparing the host stack pointer with the one recorded when each host function and
  each nested dispatcher was entered: at the return of an outer host function (exact:
  any inner level still marked running was skipped), or at the next `fexmac_thread_run`
  or `fexmac_thread_call` on that thread from that host thread made from a stack position
  above the skipped host function (a call made from deeper cannot be told apart from a
  call inside the host function and is refused as `BUSY`). The skipped levels are
  abandoned and the stop is `FEXMAC_STOP_HOST_UNWOUND` with the state at the host-call
  point whose function was left; nothing else is done, and the thread runs normally
  afterwards (`unwind-host`: a jump from a nested host function to the outer one, with
  the outer one returning or calling again; a jump out of `fexmac_thread_run`; an
  exception).

### Tests

`fexmac_hostcall_test` (C, the standalone archive, like an outside program) and
`fexmac_hostcall_hook_test` (the same source with `HOSTCALL_HOOKS`, linked against
`fexmac_testing`, adding `nest-callret` and `nest-code-buffer-switch`). Every
requirement has a test that fails against a deliberately broken build: 40 mutants (24
of the author's, 6 of the independent reviewer's, 10 for the reviews' fixes), each
caught (`r4-logs/B/mutants/`, applied and reverted by `run_mutants.py`). The reviewer's
21 tests are in `fexmac_review_test` (`ReviewTest.c`, `ReviewStress.c`): the full
register file across a host function that clobbers every host register, the nested red
zone and alignment, `al` for guest calls, jump tables, late registration in multiblock
units and from another thread, the cache with a point as a branch target, stop-request
and registration-churn stress, refusals, leaks, the trap flag, signals in host
functions, the unwinding defects and the return page.

| Subtest | Checks |
|---|---|
| `hc-abi` | every transfer (call, tail-call jmp, call through a table slot, call and jmp through a register, running on into the point, `ret` to it) to a point that is unmapped, executable memory holding `int3`, or non-executable data, with and without registered memory: six integer arguments, al, xmm0-7, two stack arguments, the return address at rsp, `get_state` inside (rip is the point), the four results, callee-saved registers, rsp and DF afterwards |
| `hc-loops-options` | 100,000 calls through a table into a 1,000-point range, with the defaults, multiblock on and off, TSODEFERRED, best full ordering and SMCCHECKS full |
| `hc-register-translated` | an address inside a translated block, and a directly called function, become points, stop being points and become points again; each time the right code runs |
| `hc-multiblock-branch` | a conditional tail call to a point 0x100 bytes ahead inside a multiblock unit leaves the unit |
| `hc-registration-rules` | addresses 0 and 2^47, overlapping ranges, between a range's points, removal by the first address only, stride 0 |
| `hc-actions-exact-faults` | `STOP` (stop record, return made, result in rax), `JUMP` (continues at the state set), a guest fault right after a host call is exact |
| `hc-fault-at-call` | a call whose push faults: exact stop at the call, host function not called |
| `candidate-b-stop-state` | what candidate (b)'s stop reports for a call and a jmp |
| `hc-fp-mode` | the four rounding modes, FZ and DAZ set by the guest: the host function computes in the host's mode; a nested guest call in the guest's; the host function's own FPCR afterwards; the guest's mode after the host calls |
| `hc-cache` | five processes sharing a cache: compiled, loaded with host calls still made, a point registered inside cached code (past the 64-byte key prefix) honoured, translations made with the point cached and loaded, without it again the guest code runs |
| `hc-smc` | a host function rewrites the instruction after the call |
| `hc-ordering-deferred` | a host function creates a thread and marks memory shared under TSODEFERRED |
| `hc-thunk-opcode-ud` | `0F 3F` is #UD |
| `hc-host-fault-recovered`, `hc-host-fault-unhandled` | a fault in a host function goes to the embedder's handler, or kills the process without a library message |
| `tc-top`, `tc-foreign-host-thread`, `tc-pending`, `tc-refusals` | top-level calls (results, alignment, whole state put back, a given stack, a stack the guest may not write refused), from a host thread that never ran guest code, pending calls continued and abandoned, refusals |
| `nest-basic`, `nest-depth`, `nest-fault`, `nest-stop-request`, `nest-syscall` | a host function calling a guest comparator twice which makes host calls itself; 64 levels work, the 65th is `TOO_DEEP`, host stack per level; a fault in a nested call abandoned, fixed and continued, or left pending; stop requests during the host function and the nested call; the system call callback from nested code (which may not call itself) |
| `unwind-guest`, `unwind-guest-syscall`, `unwind-guest-adopt`, `unwind-fiber`, `unwind-longjmp-deeper`, `unwind-host` | see "Unwinding" |
| `hc-ordering-litmus`, `hc-boundary-barriers` (hook build), `hc-stop-callret` (hook build) | see "Ordering"; `STOP` pops the call/return stack's entry only when it is that call's |
| `nest-callret`, `nest-code-buffer-switch` (hook build) | the call/return stack pointer after a nested call; a nested call that moves translation to a new code buffer |
| `g0-*` | guest memory changed behind the library's back (`docs/macOS-foreign-memory-design.md`) |

## Stopping a thread from another thread

`fexmac_thread_request_stop(thread)` may be called from any host thread and from a
signal handler: it sets the thread's request flag and makes its interrupt fault page
read-only (an atomic store and an `mprotect`; no lock, no allocation). On macOS the core
always emits a store to that page at every block entry and every loop back-edge
(`NeedsPendingInterruptFaultCheck`, set in `Core.cpp`; a macOS-only addition also puts
the check on conditional back-edges, `DEF_OP(CondJump)`, where upstream had only
unconditional ones, so a loop closed by `jnz` inside one translation unit could not be
stopped). The store faults; the handler (item 3) writes the guest state back, at that
point an instruction boundary (rip the block's or loop target's first instruction), and
leaves the dispatcher; `fexmac_thread_run` returns `FEXMAC_STOP_REQUESTED`.

- **Where else the page is written.** The dispatcher writes it after its calls into the
  core and the core's C++ code at the end of every signal-deferring section (a lock
  guard). There the handler steps over the store (nothing reads the page) and leaves the
  page read-only, so the next block entry stops the thread; a system call callback that
  calls `fexmac_invalidate` passes through this.
- **Bounds.** A thread in translated code reaches a check within one block (at most
  `MAXINST` instructions without a loop) or one loop iteration. Linked blocks enter their
  target through its entry, so a chain of linked blocks is checked at every link. A
  `rep lods`/`scas`/`cmps` is checked on every iteration and stops part-way, with rcx,
  rsi and rdi showing its progress, as x86 interrupts one (`stop-rep`: a 256MB
  `repe cmpsb` stopped about 20 times). A `rep movs` or `rep stos` writes the page after
  every batch and every 64 elements (see "Guest memory faults: what is exact"; this
  sentence said until round 2 that it was not interrupted, which was no longer true
  since package D: the round 2 TSODEFERRED tests saw a switch land inside a 256MB
  `rep movsb`). A system call callback in
  progress finishes first. Measured on the M4 with eight busy host threads on the ten
  cores (`stop-latency`, 2,000 stops per case: a block linked to itself, a loop closed
  by `jmp`, by `jnz`, multiblock on and off): median 4 to 6 us; 99th percentile 30 to
  130 us on an otherwise quiet machine and 0.4 to 1.2 ms with other builds running (load
  average 12 to 17); maximum 1 to 10 ms (the scheduler).
- **Defined behaviour in every state.** Each request is answered by exactly one
  `STOP_REQUESTED`; requests before it are merged. A thread not running answers it at
  the start of its next run, before any guest instruction (`stop-not-running`). A run
  that ends otherwise first (a system call stop, a fault) leaves it pending for the next
  run (`stop-during-callback`). A request that arrives while a stop is being delivered
  may be answered by that stop or by the next run. Races with entering and leaving runs
  (`stop-many-threads`: 20,000 runs of a thread that stops at a system call every
  iteration, against a thread requesting in a loop), with callbacks and with
  invalidation are covered; destroying the thread during the call is not allowed (the
  function cannot check the handle without a lock).
- **With the host owning the signals**, these faults arrive as SIGBUS on the stopped
  thread and the host passes them to `fexmac_handle_fault` like any other; the host must
  not block SIGBUS/SIGSEGV on guest threads.

## Ordering deferred while single-threaded (`TSODEFERRED`)

An option, default off (then ordering is always as configured, as before). x86 memory
ordering can only be observed by a second agent touching the same memory at the same
time. With `TSODEFERRED=1` a context translates **without** ordering emulation while it
has at most one live guest thread, and switches it on for good when a second
`fexmac_thread` is created or the embedder calls `fexmac_context_mark_memory_shared`.
`fexmac_context_ordering_deferred` reports the state. Interface version 2.1.

**What it helps and what it does not.** It helps single-threaded programs and the
single-threaded phase of any program: tools, tests, loaders, installers, start-up before
the first thread. They run at ordering-off speed (benchmark configuration
`tso_on_deferred`, see `macOS-benchmarks.md`). It does nothing for a program that is
multi-threaded from the start, which is most games (and any program whose runtime starts
a thread before `main`). It never switches back: after a thread exists, memory may have
been shared with it, and nothing tells the library that it no longer is.

**The embedder's duty.** The library sees only `fexmac` threads. One `fexmac_thread` run
on several host threads in turn is one guest thread. But any other agent that reads or
writes guest memory while a guest thread runs breaks the assumption silently: the
embedder's own host threads touching guest buffers natively (an audio, GPU or I/O
thread), a device, another process sharing the memory (`MAP_SHARED`, shared memory
objects). The embedder must call `fexmac_context_mark_memory_shared` before such an agent
can touch the memory; it returns once ordering is on and no guest thread can still run
code made without it. A flag on `fexmac_memory_map` was considered and not chosen:
sharing is a property of who touches the memory, not of a range, and once anything is
shared the whole context must switch (the guest's own accesses to other memory are
ordered against accesses to the shared range). `fexmac_context_mark_memory_shared` may be
called from a system call callback. From the log callback, and from a signal handler on
a host thread that is running a guest thread outside its callback, it returns `BUSY`
(before the round 2 review's fix the second hung: the thread was counted and waited for
itself; `deferred-mark-shared-signal`). A signal handler on any other host thread must
not call it (it takes locks); that is not detected. A write window
(`fexmac_memory_write_begin`/`_begin_ex` to `_end`) opened by a host thread that is not
running a guest thread of the context is the embedder writing guest memory: if a guest
thread is running then, the full switch (with the wait) is made before the begin
returns, and a run that starts while such a window is open makes the switch first. A
window opened and closed while no guest code runs keeps the deferral
(`deferred-host-write-window`; before the fix a host reader saw 603,386 reordered stores
in 50 million reads inside such a window). `fexmac_before_fork` returns `BUSY` while a switch is in progress on another
host thread (the fork contract already excludes concurrent calls; the child would
otherwise inherit the switch's lock held).

**The switch** (`EnableOrderingLocked` in `Library.cpp`), serialised by a context mutex
that thread creation also holds while ordering is deferred:

1. With the context's thread lock and the core's invalidation lock held exclusively,
   the core's effective ordering flags are switched on
   (`SetTSOEmulationDeferred(false)`) and every translation of every thread and code
   buffer is discarded (the whole guest address range: links into discarded blocks are
   severed, every thread's lookup caches and call/return stack are cleared).
2. Under the registry lock: each thread that is running translated code (`Running` and
   not inside its system call callback) is counted in `OrderingAcksPending`, marked and
   asked to resync (the interrupt fault page made read-only, the stop-request
   mechanism). Every other thread is either not running or in host code that returns to
   the dispatcher's lookup; its call/return stack is cleared here, where nothing can
   push to it.
3. `OrderingDeferred` becomes false.

A marked thread **acknowledges on its own host thread** at its next resync (a block
entry or loop back-edge, inside a `rep` loop every 64 elements, `Faults.cpp`), its next
system call (under the registry lock, in the same step that marks it as in its callback,
so a switch either counted it before and sees the acknowledgement, or sees it in the
callback and does not count it), the end of its run, or, for a run it was entering at
the switch, in every round of that run's own wait (it has run nothing yet). Each is a
point after which the thread looks its code up anew.
It first clears its own call/return stack, then lowers the count with a sequentially
consistent (release) decrement. `fexmac_thread_run` does not start guest code while the
count is non-zero, and `fexmac_context_mark_memory_shared` does not return until it is.

**Why no access without ordering can follow another thread's first instruction.**

- A new guest thread's first instruction runs in `ExecuteThread`, after
  `fexmac_thread_run` saw the count at zero (acquire). Its handle exists only after
  `fexmac_thread_create` returned, which is after step 3; a thread created concurrently
  by another caller waits on the context mutex until the switch is complete.
- Every thread that could be in code made without ordering at step 2 was counted, and
  counts only drop at the acknowledgement points. Threads not counted: one not running
  starts its next run at the dispatcher with every cache emptied in step 1 and its
  call/return stack cleared in step 2 (its run cannot start in between: the registry lock
  is held); one inside its system call callback is in host code, and the core's
  `Syscall` operation ends the block (it spills, resets the stack and jumps to the
  dispatcher's system call handler, which goes to the loop top after the handler), so
  it returns to a lookup.
- After its acknowledgement a thread can reach only code made after step 1: the lookup
  caches are empty (it sees step 1's writes: its mark was stored after them and it read
  the mark); blocks made later link only to blocks found by later lookups; and its
  call/return stack, which can hold return addresses into old blocks pushed after step
  1's clear (a return lands inside a block, past any check), is cleared by the thread
  itself. Translation, the code cache lookup and the code cache store all run under the
  invalidation lock held shared, so a block is either entirely made before step 1 (and
  discarded) or entirely made with ordering on; the code cache key carries the effective
  flags (`CodeGenStateFlags`), so an entry stored without ordering cannot be loaded
  after the switch.
- Is it enough that thread 1 finishes its current block unordered? Accesses thread 1 made
  before the second thread existed cannot be observed out of order by it if they are all
  visible before its first instruction: the acknowledgement's release and the waiter's
  acquire give that. But accesses thread 1 makes *after* the second thread starts, in
  the rest of a block made without ordering, can be observed out of order; that is why
  the second thread waits for the acknowledgement and does not just start. A loop that
  stays inside one translation would otherwise run without ordering for ever
  (`FEXCoreOrderingSwitchTest --break no-wait` shows exactly that).
- A switch while thread 1 is inside a `rep movs` acknowledges at the rep loop's check and
  finishes the copy with a new, ordered translation from the exact progress, as for a
  stop. x86 does not order the individual stores of one fast string operation, so the
  second thread may see the copy incomplete (`deferred-switch-rep-movs` sees that); the
  ordering against the instructions before and after it holds.

**How long the second thread waits:** until each counted thread reaches a check, at most
one block, one loop iteration or one 64-element `rep` step, as for a stop request, plus
the discard. Measured on the M4 under load (other builds running, load average 11 to 18),
`FEXCoreOrderingSwitchTest cost`, one thread spinning while
`fexmac_context_mark_memory_shared` runs: with 100 translated blocks 0.04 to 0.08 ms,
10,000 blocks 1.7 to 2.3 ms, 100,000 blocks 37 to 51 ms (the discard dominates; it walks
every block). Afterwards every block is translated again on first use: as long as the
first translation (10,000 blocks 13 to 21 ms, 100,000 blocks 172 to 291 ms against 140 to
183 ms the first time).

**Other state keyed on ordering.** The code cache key (above). CPUID: the Enhanced REP
MOVSB bit follows the *configured* string ordering, not the effective one, so it does not
change at the switch (`deferred-cpuid`). The misaligned-access handler: code made
without ordering uses plain loads and stores, which do not take alignment faults; the
handler decodes the faulting instruction and back-patches only code made with ordering,
and the back-patches go with the discarded code. Locked instructions are atomic in both
modes, and split locks stay strict (`STRICTINPROCESSSPLITLOCKS`, always on). Code at a
custom IR handler (only `fexmac_testing_add_thunk_trampoline`) is not in the per-page
block lists and is not discarded; it makes no guest memory access of its own.

**Tests** (`fexmac_c_test` and `fexmac_hook_test`, which reads the core's effective flags
and breaks the switch on purpose; `FEXCoreOrderingSwitchTest`):

| Test | Checks |
|---|---|
| `deferred-option-off` | without the option: ordering on from the start (core flags 7), a second thread discards nothing, `mark_memory_shared` is a no-op; `TSODEFERRED` with `TSOENABLED=0` defers nothing |
| `deferred-lifecycle` | deferred at creation (core flags 0); a thread created after the first was destroyed keeps it deferred; the second live thread switches (flags 7, one switch); never back; `mark_memory_shared` with no thread; scalar-only configuration gives flag 1 |
| `deferred-cpuid` | CPUID leaf 7 the same deferred, after the switch and without the option |
| `deferred-switch-mid-loop` | thread 1 in a load/add/store loop when thread 2 is created: thread 1 continues its count exactly; at least two blocks compiled after the switch (thread 2's, and thread 1's loop again: the discard); thread 1 acknowledged once |
| `deferred-switch-rep-movs` | the switch during a 256MB `rep movsb`: the copy completes exactly; thread 1 acknowledged at a check inside the rep loop before thread 2 ran |
| `deferred-switch-from-callback` | thread 1's system call callback creates thread 2, runs it on another host thread and joins it before returning: no deadlock, thread 1 then reads its value |
| `deferred-mark-shared` | a host thread reads the guest's message-passing stores with acquire loads: deferred, it sees them out of order (the translation is observably unordered); after `fexmac_context_mark_memory_shared`, 0 of 50M reads; with the option off, 0 before and after |
| `deferred-cache` | cold deferred run stores unordered entries; a single-threaded warm start loads them; after the switch the same code is compiled, nothing loaded; ordering on loads the entries stored after the switch, and loads nothing where only unordered entries exist |
| `deferred-mark-shared-signal` | `fexmac_context_mark_memory_shared` from a SIGUSR1 handler on the running guest thread's host thread: `BUSY`, still deferred; then from the main thread it switches. Hung before the fix |
| `deferred-host-write-window` | a write window from the main thread with nothing running keeps the deferral; opened while the guest runs it ends it before `write_begin` returns, and a host reader sees 0 reordered stores in 50 million reads; a run started inside an open window switches. Before the fix: still deferred, 603,386 and 343,163 reordered |
| `deferred-switch-races` | 4,000 switches racing a run's start (thread 1 started on a host thread while thread 2 is created) and 4,000 racing a system call whose callback waits for thread 2's store; a hang is caught by the alarm. Both races hung the first version of the switch (found by review: a run marked between setting `Running` and its wait waited for itself; a thread marked between acknowledging at the system call and entering its callback was counted while its callback waited): 4 of 16 runs hung before the fix, 0 of 20 after |
| `deferred-broken-no-discard-mid-loop` (hooks) | with the discard skipped, only thread 2's block is compiled after the switch: the counter check above can fail |
| `FEXCoreOrderingSwitchTest litmus` | message passing across the switch: thread 1 writes X then Y in a loop that stays in one translation; thread 2 is created mid-loop and reads Y then X; X < Y is forbidden. `--pattern call` reads the loop's exit flag in a called function. Must be 0; `--mode off` and the `_hooks` build with `--break no-wait`, `no-discard` (and, rarely, `keep-callret`) show forbidden outcomes |
| `FEXCoreOrderingSwitchTest cost` | the switch cost and the recompilation burst for N = 100, 10,000, 100,000 blocks |

### Not done: memory the embedder declares private to one thread

Recorded for round 2 (experiment 6), not implemented. The stack (`rsp`-based accesses)
is already exempt from ordering. The idea: a `fexmac_memory_map` flag for regions the
embedder guarantees only one guest thread ever touches (thread-local heaps, a thread's
stack reached through other registers), whose accesses would then need no ordering.

- **What the translator would need.** Ordering is decided when an instruction is
  translated, but the address of an access is known only when it runs. A region flag
  cannot be consulted at translation time, so it needs either a check per access (range
  compare or table lookup, then the plain or the ordered form) or speculation per block
  (translate the block for "private", guard its entry with a check of the base registers,
  fall back otherwise), with the guard re-validated whenever a base register changes
  inside the block.
- **What it could save, against what it costs** (round 2 E1 probe, M4 performance core):
  a scalar `ldapur` costs about 1.1 cycles of throughput against 0.33 for `ldr`, a
  `stlur` 1.0 against 0.5; a 16-byte vector load with its `dmb ishld` 1.4 cycles against
  0.33, a vector store with `dmb ish` 2.0 against 0.5. A per-access range check is at
  least a compare and a branch (or a dependent table load, about a cycle more, plus a
  register), so for scalar accesses it costs about what it saves; only vector accesses
  and string copies could gain, and only with per-block speculation.
- **The risk.** A wrong declaration silently removes the ordering guarantee for that
  memory: no test of the embedder's can notice, and the failure is a rare reordering in
  another thread. The stack exemption is safe because x86 programs essentially never
  share their stack through `rsp`; a declared region has no such structural guarantee.
- **Who would use it.** No caller in this project has thread-private guest memory it can
  name: a game's allocator hands out thread-local memory from inside the guest, which the
  embedder does not see. Recommendation: do not implement unless a caller appears with
  such regions and a measurement shows vector or string accesses to them dominating.

## Self-modifying code

**Defaults (no `SMCCHECKS` option):** the core's default, `mtrack`.

- **No guest memory registered:** nothing is detected, exactly as on `macos/v1` before
  package D: `mtrack` without memory tracking has nothing to protect, and the embedder
  calls `fexmac_invalidate` after changing code.
- **Memory registered (`fexmac_memory_map`):** write protection of translated pages
  (below). A code write is re-run through the guest-fault path, which is exact for every
  form the differential harness covers on the write-protection path
  (`fault_diff_known.txt` has no write-protection entries left); before items 2 and 3 of
  the package D review were fixed the default for registered memory was `full`, as an
  interim. Host writes to such pages must be bracketed with
  `fexmac_memory_write_begin`/`_end`. Not seen: writes through another mapping of the
  memory (aliases, below). **Code on a host page with mixed protections** (round 4 A6):
  a guest page the guest may not write that shares a 16K host page with one it may
  (`FEXMAC_PROT_ALLOW_UNENFORCED`, or a partial unmap) is writable on the host, so a
  guest store to it succeeds without a fault (the enforcement limit in "Granularity")
  and write protection cannot see it. Measured before the fix: the next run executed the
  old translation, compiled in the run or loaded from the code cache. Now blocks from such
  pages check their guest bytes before every instruction (the core's
  `ForceFullSMCDetection`, what `SMCCHECKS full` does everywhere), and that is part of
  the code cache key, so the new bytes always run (a cache filled while the page was not
  mixed is not used for it: `mixed-page-cache-then-mixed`); code there costs 1.7 to 2.0
  times as much on Performance cores and 1.9 to 2.1 times on Efficiency cores (a short
  ALU loop, `FEXMAC_QOS=user-interactive|background fexmac_library_test
  mixed-page-cost`, load about 11), code on every other page nothing.
  Across runs the cache never stood in for other bytes (entries are matched against the
  guest bytes at lookup). With `SMCCHECKS none` nothing is detected anywhere, on these
  pages either. Tests: `fexmac_library_test mixed-page-*`.
- `SMCCHECKS full` (an option): the translator checks the guest bytes of each block
  before every instruction, everywhere, aliases included; on loops of 3 to 8 instructions
  with memory accesses it costs 2 to 6 times the time of `none` (the review's
  microbenchmarks, M4). `none` detects nothing.

**What a guest write to translated code does** (round 5; one rule since the fifth pass).
Protection is per process on macOS, so a page made writable for one thread's store is
writable for every thread, and another thread's write to its own code at that moment would
not be seen (on `macos/v1`, two threads rewriting their own code on one 16K page ran stale
code in up to 19,900 of 20,000 iterations). So no window is ever opened. Per host page,
and only where code is actually written:

1. A guest-writable code page is write-protected (before the translator reads it) with
   ordinary translations (no byte checks). Pages never written while they hold code keep
   full speed for ever.
2. The FIRST guest store to it, with any number of guest threads, moves THAT PAGE ALONE
   to byte checks (`GuestMemory::HostSMCChecked`): marked, so new translations from it
   check their guest bytes before every instruction (the mixed-page mechanism above); its
   translations discarded for every thread; every thread asked to look its code up again
   at its next safe point; all in one hold of the locks. The page stays write-protected: a
   thread may still be running a translation without checks.
3. The writer, in ordinary context and holding nothing, waits until every other thread
   that is executing translated code has passed a safe point since then
   (`ReleaseCodeProtection`; it catches up itself on every round, so two such writers
   cannot wait for each other; a thread in its callback, a host function or the embedder's
   limit-fault handler is not waited for), then makes the page writable and runs its store
   again. From then on no translation without checks exists for the page.

A translation in progress from the page on another thread holds the core's invalidation
lock shared, so step 2 (exclusive) waits for it and then discards its block; one that
starts after step 2 sees the mark. The page stays byte-checked for as long as the guest
may write it; when no guest page of it is writable any more (a guest `mprotect` to R+X)
its translations are discarded and new ones need no checks, and when it becomes writable
again it is write-protected at once (it held code), so step 2 happens again at the next
store. An embedder's write window on a write-protected page does steps 2 and 3 itself
before it opens (`fexmac_memory_write_begin` then waits; on plain data it never does). A
write-watch limit on the page: the write reaches the embedder first (it is the embedder's),
and once lifted it faults again as a code write and the page moves. `SMCCHECKS full` and
`none` are unchanged (no write protection). Before the fifth pass a context with ONE guest
thread opened a window per store instead (35 us each, code unchecked afterwards): the
figures for both, and what the one rule costs a single-threaded guest, are in the design
document ("The model").

History. The first round-5 fix byte-checked ALL guest-writable code once a second thread
handle existed, idle or not: the second review measured the headline 1.46 times slower at
the library default with code registered RWX (interp 3.07, dfa 3.25, fft 3.16, calls
3.98) and 8-thread translation of RWX code 1.35 to 1.40 times the CPU
(`fexmac_memory_hook_test mc-hook-smc-only-written-pages` fails that policy). And its
conversion at the second thread made pages writable before discarding their translations
(63 to 67 stale iterations of 1,500 with that order; that conversion no longer exists). Cost now: see "Cost" above and the port status document. Translating a
byte-checked block of N instructions was quadratic in N in the core
(`CreateNewCodeBlockAtEnd`; 0.6 s for 6,000 instructions); it now starts from the last
block appended.

A race in the core, found on the way and fixed: `ExitFunctionLink` linked an exit to a
block it had looked up before an invalidation that ran between its two lock sections, so
the link outlived the invalidation; it now links only to the block the map still holds.
The second review showed it reachable on `macos/v1` WITHOUT self-modifying code: after
`fexmac_invalidate` a thread ran the old translation for ever in 300 of 300 rounds
(`fexmac_memory_review2_test linkrace`; 0 now). A second change (the dynamic L1 cache's
growth moved under the map's lock) was reverted: every caller of the lookup holds the
core's invalidation lock across the whole call, so no invalidation can run there (a
deterministic hook test passed without it).

With registered memory under `mtrack` and one guest thread:

1. When the core translates code from a 4K guest page (`MarkGuestExecutableRange`, called
   with the core's invalidation lock held shared), the library removes write access from
   its 16K host page if the guest page is writable.
2. A guest store to that page faults (item 5). The handler writes the guest state back
   (rip at the store) and returns from the signal into a trampoline.
3. The trampoline runs in ordinary context. It takes the context's thread lock, the
   core's invalidation lock exclusively and the memory lock, gives the host page its
   write access back, marks it as being written (so no other thread write-protects it
   again until the store is done) and discards the translations of the whole host page
   for every thread. No lock is ever taken in the signal handler: the interrupted code was
   translated guest code, which holds none, and the trampoline is ordinary code on that
   thread.
4. It re-enters the dispatcher with the single-instruction flag, so the store is
   translated and run on its own. A block that writes into its own later instructions
   therefore never runs their stale translation, and since single-instruction
   translations do not report code pages, the page is not protected again before the
   store has run (otherwise it would fault for ever). This is how FEX's Linux layer
   handles the same case (`SyscallsSMCTracking.cpp`).
5. At the next block entry after the store, the thread finishes the write: it discards
   what other threads translated from the page meanwhile (they may have read the old
   bytes) and asks every other thread to look its current code up again at its next
   block entry or back-edge (the interrupt fault page with a "resync" flag), so a thread
   spinning in a loop of the old code leaves it. The next translation from the page
   protects it again.

**Aliases.** Write protection covers the host page the code was translated from. A guest
that runs code through one mapping and writes it through another of the same memory (a
JIT's dual mapping, shared memory) is not detected: the embedder, which created the alias,
must call `fexmac_invalidate` for the executable alias's range after such writes (or keep
`SMCCHECKS full`). `smc-alias-needs-invalidate` shows the stale result without the call
and the new code with it.

**Aliases and `rep movs`.** `rep movs` decides from rsi and rdi whether the copy reads
bytes it has itself just written (destination 1 to 64 bytes ahead of the source in the
copy's direction: x86 copies element after element, so the copy repeats data) and copies
in larger pieces otherwise. Through a second mapping of the same memory the addresses can
be far apart while the memory overlaps, and those pieces then read bytes before the copy
has written them. Measured on the M4 (`fexmac_c_test rep-movs-alias`, destination 1 to 80
bytes from the source through a `mach_vm_remap` alias, 3,840 cases per translation): with
string ordering off (the 32-byte chunks and the one-byte fill of the 1.0 port) 744 cases
are not x86's result; with string ordering on, element by element, none; with
`MEMCPYSETTSOWIDE` 90 (destination 1 to 8 bytes ahead); with string ordering off every
distance from 1 to 31 bytes. Nothing in the addresses tells,
so the embedder, which made the alias, declares it: `GUESTMEMORYALIASED=1` makes every
`rep movs` of the context copy element by element, in x86's order, in every translation
(the same test: 0 wrong in each). It costs the speed of the element loop for every copy;
`rep stos` is unaffected, and so is every other instruction (each accesses its memory
once).

Host pages are 16K and guest pages 4K, so data that shares a host page with code costs a
fault per write (counted by `fexmac_memory_code_write_count`). Measured on the M4
(`smc-data-on-code-page`, 20,000 `add qword [rdi], 1`, with other builds running on the
machine): data on another host page, no faults, 0.1 ms in all; on another 4K page of the
code's host page, or on the same 4K page, 20,000 faults, about 33 us per write (two
faults, two trampolines, two invalidations of the page and a retranslation each). A patch
of a function between calls (`smc-patch-loop`, 1,000 patch-and-call rounds) costs about
28 to 30 us. Before step 5 existed a write cost about 11 us, but threads could keep
running code translated from the old bytes (`smc-cross-thread` hung in most runs).
FEX's Linux layer does the same work per write on a 4K page without step 5; macOS
multiplies how much data lands on code pages by four. An adaptive fallback (a page that faults often stops being
write-protected and its blocks get the core's per-instruction check instead,
`Block.ForceFullSMCDetection`) would bound it; it needs a small core hook (the frontend
asking per range) and is not done. `SMCCHECKS full` remains available.

Tests: `smc-patch-loop` (execute, patch, execute, 1,000 times, multiblock on and off),
`smc-self-patch` (a block patching its own later instruction, `SameBlock.asm`'s pattern),
`smc-data-on-code-page`, `smc-cross-thread` (40 rounds of four spinning threads and a
fifth guest thread patching the immediate they test, with four busy host threads; every
spinner sees the patch, within a millisecond), `smc-misaligned-atomic`,
`split-lock-on-code-page`, `smc-embedder-write` (the callback writes code between
`write_begin` and `_end`; the guest runs the new code) and
`smc-embedder-write-unbracketed-dies` (without them: the host write is not the guest's,
the library says what to call, the process dies by SIGBUS). The instruction tests'
self-modifying-code tests run in this mode with
`Scripts/macos_asm_tests.py --smc mtrack`, which makes the runner register its memory
(`FEXMAC_RUNNER_REGISTER_MEMORY=1`); without registration all three fail, with it all
pass in all four modes.

## Cached translations and guest code ranges

The on-disk code cache (design, keys, checks and trust model:
`docs/macOS-code-cache-design.md`):

- **Switching it on:** `fexmac_config.code_cache_enabled = 1`, and
  `code_cache_directory` the directory (NULL: `~/Library/Caches/fex-emu/DiskCache`).
  `code_cache_enabled` other than 0 or 1, a directory with the cache off, or an empty
  name give `FEXMAC_ERROR_BAD_CONFIG`. The core's `DISKCACHE` and `DISKCACHEPATH`
  options stay refused: the fields are the interface.
- **Problems are not errors:** whatever goes wrong with the cache, the context is
  created and runs; `fexmac_context_get_counters` says what the cache is doing:
  `ACTIVE`, `READ_ONLY` (a fork child, or a database another process filled past this
  process's size limit), `UNTRUSTED` (the directory is not private to the user, has an ACL
  entry granting write, or is a link), `UNAVAILABLE` (the database stayed locked at open,
  the directory cannot be written, I/O error, no build identity). An untrusted cache file
  in a trusted directory is removed and started again: the state stays `ACTIVE` and
  `untrusted_files_replaced` counts it. The reason is always logged.
- **Counters:** `fexmac_context_get_counters` fills `fexmac_translation_counters`
  (versioned by `struct_size`): the cache state, blocks compiled, blocks loaded from the
  cache, entries rejected, entries queued, entries dropped (not saved: the database stayed
  locked past one wait, or could not grow), untrusted files replaced, damaged databases
  emptied.
- **Size:** each cache file is limited by `DISKCACHEMAXFILESIZE`, 256MB by default; a full
  file continues in a new generation, the previous one is still read, older ones are
  deleted. See the design document for why.
- **Out of space** (round 4, tested on a small disk image,
  `Scripts/macos_cache_nospace_tests.py`): with no room for the database's first records
  the cache is `UNAVAILABLE` for the run; an append, a rotation or a large batch that
  does not fit is dropped (counted in `cache_entries_dropped`), the part already written
  is cut back off the files, and nothing is reported damaged. Every run gives the right
  answer; once there is space again the next runs save what was dropped and reject
  nothing.
- **Bucket identity (2.2, round 4 A5).** The bucket (which cache files a context uses)
  is keyed by the core's build, the CPU model and features, the code-affecting options
  and the program. `fexmac_context_cache_identity` gives it as text
  (`<machine bucket>-<process bucket>`, the bucket directory's and the database's
  names): two contexts with the same identity share the files. The key always holds
  what identifies the translator's build, then what identifies the program;
  `fexmac_config.cache_build_identity` (1 to 256 bytes) replaces only the second, so
  programs linked with the same library build that give the same identity share one
  cache deliberately (a pre-translation helper and the program it prepares). By linking
  form:

  | Form | Translator's build | Program (replaced by an identity) |
  |---|---|---|
  | standalone archive in an executable | SHA-256 of the archive's first prelinked object (`MakeBuildID.cmake`) | the executable's LC_UUID |
  | standalone archive in an embedder's dylib | that SHA-256 | that dylib's LC_UUID |
  | `libfexmac.dylib` | the dylib's LC_UUID | (the same LC_UUID) |
  | plain static core (`fexmac`, `fexmac_testing`) in an embedder's dylib | that dylib's LC_UUID | (the same LC_UUID) |
  | plain static core in an executable (in-tree tools, `fexmac_testing` tests) | the executable's LC_UUID | (the same): an identity is refused, `FEXMAC_ERROR_UNSUPPORTED` |

  The archive's hash differs between checkouts and build paths (the reviewer: three
  builds of one source at three paths gave three hashes): it fails safe, a cache miss,
  and two programs share only when they link the very same archive file. Before the
  round 4 review, an identity also replaced the dylib's LC_UUID, so two dylib builds of
  one commit shared a bucket and one ran the other's translations (fixed; test
  `cache-identity-dylib`, as built only: a hardened copy cannot load an ad hoc dylib).
  The default (no identity): a cache made by one program is not used by another (round
  3: 83 blocks compiled against 0). **Trust:** the identity is a name, not a secret or a
  signature; a cache file is code that will run, and any program running as the user
  that gives the same identity with the same library build writes files this program
  runs (as any program running as the user can write the cache directory anyway). Share
  an identity only between equally trusted programs. Tests:
  `fexmac_library_test cache-identity-*` (two binaries of one library, a deliberately
  different build of it, `libfexmac_bundle_variant.a`, the plain static form, and two
  dylib builds).
- **Flush:** `fexmac_context_flush_cache` waits for the cache writer and syncs the files
  (`F_FULLFSYNC`). Call it before exiting; `FEXMAC_ERROR_UNSUPPORTED` if the context does
  not write a cache. It waits for another process's lock at most once per process.
- **Which memory is code** comes from the guest memory map (`fexmac_memory_map` with
  `FEXMAC_PROT_EXEC`; see "Guest memory"): the code cache hashes and patches guest bytes
  of executable registered pages only, and executing anything else stops with a fetch
  fault. Register the guest's memory when the cache is on. (`fexmac_add_code_range` /
  `fexmac_remove_code_range`, which package F added as a second registry, are replaced by
  it; there is one registry and "nothing registered" has one meaning: all memory is
  executable code.)
- **fork:** `fexmac_before_fork` / `fexmac_after_fork` around `fork()`. They hold the
  library's and the core's locks (the cache's included) across it; the child loads from
  the cache but does not write it (state `READ_ONLY`), and must not run threads created
  before the fork.
- **Not cached, by design:** code at or reaching an address with a custom IR handler
  (thunk trampolines), code overlapping instructions forced to TSO, and blocks the
  translator cannot translate (they stop with `FEXMAC_STOP_UNSUPPORTED_INSTRUCTION` every
  time). The test-only hooks (`fexmac_testing.h`) set these up for `FEXCoreCacheTest`.

## The library and how to link it

| Target | Form | For |
|---|---|---|
| `fexmac` | static library | targets in this build; CMake adds the core and its libraries |
| `fexmac_bundle` → `build/Lib/libfexmac_bundle.a` | one prelinked object in an archive | projects outside this build: `clang ... libfexmac_bundle.a -lc++` |
| `fexmac_shared` → `libfexmac.dylib` | dylib exporting only `fexmac_*` | an embedder that signs it and itself with one Team ID |
| `fexmac_testing` | static library with the test hooks | `fexmac_hook_test`, `fexmac_library_hook_test` and `FEXCoreCacheTest` only |
| `fexmac_variant` → `libfexmac_bundle_variant.a` | a deliberately different build (one string differs), as a standalone archive | the cache identity test only |

The standalone archive is made with `ld -r` (Apple's single-object prelink) from the
library and every archive the core needs, with an exported-symbols list, so only the
`fexmac_*` functions stay global. Since round 4 in two steps: the first `ld -r` keeps
every global symbol, `MakeBuildID.cmake` writes the SHA-256 of that object into a strong
definition of `FEXCoreTranslatorBuildID` (the build identity of the code cache key), and
the second `ld -r` adds it and applies the exported-symbols list. A program linked with it depends on `libSystem` and
`libc++` only. The build checks that none of the production forms exports a test hook
(`check_no_test_hooks.sh`).

Why static first: under the hardened runtime, a program signed ad hoc cannot load a
separately signed dylib. Library validation compares Team IDs and an ad hoc signature
has none; on this Mac dyld refuses it ("mapping process and mapped file (non-platform)
have different Team IDs").

## Tests

`fexmac_c_test` (C11, `-Wall -Wextra -Wshadow -Werror -pedantic`, only `fexmac.h`,
linked against the standalone archive). Each subtest runs in its own child process; the
driver checks how the child ended (exit 0, or death by one named signal), what it wrote
to standard error, and a value it recorded in shared memory, and reports a hang when an
alarm kills it.

| Subtest | Checks |
|---|---|
| `run` | two system calls, one answered by the callback, one stopping the run; running again continues to `hlt`; running or destroying the thread from its own callback is `BUSY` |
| `syscall-prefix` | `48 0F 05` resumes at the next instruction |
| `syscall-restart` | `RESTART` runs the call again with the state the callback set |
| `state` | defaults, lossless round trip, registers, flags, XMM and `ds` set from the host and read by the guest, `ud2` and `int3` as guest faults, CPUID |
| `abi` | sizes 0, smaller, larger and garbage are refused for state, stop records, config and translation counters, with nothing written inside or past the structure (the reviewer's `garb.c`); bad cache fields and a set reserved field; version 2.4 |
| `invalidate` | changed code runs after `fexmac_invalidate` |
| `faults-installed`, `faults-chained`, `faults-hosted` | misaligned `lock xadd` across 16 bytes in each handler arrangement; the host's own fault still reaches the host |
| `callret-recursion`, `callret-deep-recursion`, `callret-overflow`, `callret-underflow` | recursion 100,000 deep; 1,000,000 deep counting every return (`rec.c`); 200,000 calls never returned; 200,000 returns never called |
| `guest-load-prot-none`, `guest-lock-xadd-prot-none`, `guest-lock-cmpxchg-prot-none`, `guest-store-read-only` | a guest access to a protected page (nothing registered) stops the run as a page fault with the right rip, address, access, signal, si_code and error code; after `mprotect` the same instruction runs to the `hlt` |
| `guest-misaligned-atomic-prot-none` | a misaligned atomic on a PROT_NONE page: the same, reported before the core emulates anything |
| `guest-fault-hosted` | with the host owning the signals, the guest's fault is claimed (the run stops, the host handler never sees it) and a host fault still reaches the host handler |
| `fault-mid-block`, `fault-flags` | a load fault after several instructions of the block: rip, registers written before and not after, a vector register, flags read later; multiblock, TSO and registered memory in all eight combinations; fixed and run again |
| `fault-store-loop` | a store loop running into a read-only page stops with rcx = 2048 stores done; completes after the fix |
| `fault-kinds` | registered unmapped (`SEGV_MAPERR`), registered PROT_NONE (`SEGV_ACCERR`, no PRESENT), registered readable but host-inaccessible (`SIGBUS`, `BUS_ADRERR`), unregistered unmapped |
| `fault-rep` | `rep lodsb` into a PROT_NONE page shows its progress; `rep stosb` reports the state before it; both complete when run again; TSO on and off |
| `fault-vector`, `fault-stack`, `fault-fetch` | vector load fault; `push` to an inaccessible stack (rsp unchanged); a fault two calls deep, then both returns land right, three times (call/return stack consistent); fetch from unmapped and non-executable pages, delivered by setting a handler as the new state, and run again after the page is made executable |
| `memory-arguments` | argument checks of the memory functions |
| `stop-latency`, `stop-rep`, `stop-not-running`, `stop-during-callback`, `stop-many-threads` | see "Stopping a thread from another thread"; `stop-not-running` also requests from a signal handler |
| `smc-*`, `split-lock-faults`, `split-lock-on-code-page` | see "Self-modifying code" and "Fault handler locks" |
| `stop-resync-storm` | 3,000 stop requests (two at a time) to a spinning thread while four guest threads write code (each write resyncs it): none lost |
| `split-lock-unmap-race` | four threads run misaligned `lock xadd` on a page the main thread unmaps (`fexmac_memory_unmap`, `munmap`) and maps again for 3 seconds: page faults, no death (died within seconds before) |
| `stop-after-destroy` | a stop request for a destroyed thread returns `INVALID_HANDLE`; 2,000 destroys racing with requests from another thread |
| `smc-alias-needs-invalidate` | see "Self-modifying code", aliases |
| `code-ranges` | the memory map as the code registry: unregistered memory is a fetch fault with `SEGV_MAPERR`, a registered non-executable page `SEGV_ACCERR` with the present bit |
| `callbacks` | from a callback: create a thread, destroy another stopped thread, invalidate; running another thread is `BUSY` |
| `errors` | missing arguments; unsupported options (`DISKCACHE`, `DISKCACHEPATH`, `JITFEATURES`, `GDBSERVER`, `SINGLESTEP`, `ENABLECODECACHINGWIP`, `FORCESVEWIDTH`, `STRICTINPROCESSSPLITLOCKS`); bad values (`010`, `-5`, `0`, out of range, `true`, unknown names); a second context; destroy with threads; double destroy and use after destroy; a context created again |
| `chained-retry` | a previous handler that returns without fixing the fault sees every retry (1,000) until it fixes the page |
| `chained-mask`, `chained-resethand-dies` | the previous handler's mask (with SIGSEGV/SIGBUS not blocked) and `SA_RESETHAND` |
| `chained-handler-faults-dies`, `chained-handler-faults-deferring-dies`, `chained-handler-faults-no-frame-pointer-dies` | a previous handler that faults, with and without `SA_NODEFER` and with and without frame pointers: the process dies (stack exhausted) within the subtest's time limit, and is not reported as a fault inside the library's handler |
| `chained-siglongjmp` | a previous handler that leaves with `siglongjmp`, three times in a row (`ljmp.c`): no fault is taken for nested, a misaligned atomic is still handled, the log callback is still called |
| `chained-siglongjmp-layouts` | the reviewer's `ljmp4` sequence over 306 stack layouts (a reduced `ljmp2` grid): probe, abandoned handler frame, later probes above, below and at its depth; every layout survives |
| `sent-signal-ignored`, `sent-signal-default-dies` | `kill(SIGSEGV)` with the previous action "ignore" or the default |
| `unclaimed-fault-dies` | a host fault outside guest code dies silently with SIGBUS |
| `scratch-overflow-sizes` | blocks of 96 to 416 `rep movsq`, one instruction longer each time, each in a fresh context (a fresh, exactly sized scratch buffer), across the size where the first translation starts to overflow, then blocks of 2,048 to 8,192; every result exact |
| `scratch-overflow-threads` | 8 threads translating and running 12 large blocks each at the same time, sharing the code buffer |
| `invalidate-concurrent` | 8 guest threads invalidating in every one of 20,000 system calls each while the main thread invalidates in a loop, at least 12 runs; a progress watchdog fails it within 5 seconds of a hang. It hung in each of 3 runs before package E's reader-writer lock fix and passed 6 of 6 after it |
| `split-locks-concurrent` | 8 threads at once run 30,000 `lock xadd` each on one qword crossing 16 bytes, a 128-byte line and the 16K page, a `lock cmpxchg` increment loop across 16 bytes (each adding 0x100000001, which changes both halves), and a spin lock taken with `xchg` across 16 bytes and released by a plain store; every total must be exact. With the split-lock lock switched off in a scratch build, the three `lock xadd` totals came out short in 3 of 3 runs |
| `split-locks-every-form` | every form the core emulates across 16 bytes, from 8 threads at once, 10,000 operations each: `lock xadd` of 16, 32 and 64 bits, `lock add`, `sub`, `xor`, `inc`, `dec`, `not`, `neg`, `or` then `and`, a `cmpxchg8b` increment loop, a `cmpxchg8b` spin lock with a plain release and an `xchg` spin lock whose value spans both halves; operands change both halves where the operation allows it; a host thread meanwhile writes the neighbouring bytes that share the operand's compare-and-swap units with plain stores. Every result exact. Before the split-lock fixes of package E's third round, 7 of the 13 forms came out wrong in each of 2 runs |
| `split-locks-signal-storm` | the host owns the fault signals with an empty mask; 8 threads run split `lock xadd` until 3,000 signals sent to one of them have landed inside its fault handling, while a host thread writes the neighbouring bytes; at each landing the signal handler waits for another thread's progress, which cannot come if the interrupted thread holds the split-lock lock. No stall, exact total. A stress test: it rarely catches missing signal blocking (see `misaligned-blocks-async-signals`) |
| `lifetime-races` | runs racing with destroys of the same thread; context destroy racing with CPUID, invalidation and thread creation |
| `cache-off` | without the cache: state `OFF`, blocks compiled, nothing loaded or queued, flush `UNSUPPORTED` |
| `cache-cold-warm` | a cold run queues and flushes; a second context in the same process loads everything and compiles nothing (code at a different address) |
| `cache-cross-process` | a child process fills the cache; the parent then loads everything and compiles nothing |
| `cache-untrusted` | a directory writable by others: the context runs with state `UNTRUSTED`, nothing loaded or queued, flush `UNSUPPORTED`, the directory untouched |
| `cache-untrusted-file` | an index file opened up to others: removed and started again, `untrusted_files_replaced` 1, state `ACTIVE` |
| `cache-unavailable` | a directory that cannot be written, and a database another process keeps locked: state `UNAVAILABLE`, the context runs |
| `cache-options` | `DISKCACHE` and `DISKCACHEPATH` refused; `DISKCACHEMAXFILESIZE` and `DISKCACHEVALIDATION` accepted with their rules |
| `cache-fork` | `fexmac_before_fork` / `fexmac_after_fork`: a second `before` is `BUSY`; the child runs guest code with state `READ_ONLY` and flush refused; the parent carries on and flushes |
| `code-ranges` | empty and wrapping ranges refused; jumping to an unregistered page stops with a guest fault there; registering it lets the program finish; removing it again (with its translations) faults again |

`fexmac_hook_test` (linked against `fexmac_testing`, whose hooks also report a thread's
guard-page addresses and scratch-buffer overflows, set the scratch buffer's first size
and limit, overrun a code buffer on purpose, read and set how much of the current code
buffer is used, and make the next code buffer allocations fail):

| Subtest | Checks |
|---|---|
| `guest-load-callret-low-guard`, `guest-store-callret-high-guard` | a guest load or store on a call/return guard page is the guest's page fault at that address; no reset of `x25`, no loop (`guard2.c`) |
| `scratch-guard-disarmed-after-translation` | the scratch-buffer guard is disarmed once a block is emitted, so no later access to that page can be taken for the translator's overflow |
| `scratch-overflow-many` | with the default first size, 96 `rep movsq` fit and 416 overflow (the premise of `scratch-overflow-sizes`); starting at 1, 6 and 12 bytes per IR node, translations overflow 0, 1, 2 and up to 5 times and every block runs correctly with the guard disarmed afterwards |
| `scratch-limit-stops` | with a 64K limit a block that does not fit stops with `UNSUPPORTED_INSTRUCTION` at its start after several overflows, with the core's message; the guard is disarmed; with the limit lifted the same thread translates and runs it |
| `code-buffer-guard-pages` | three code buffers in turn (filled by one large block translated again and again) each end in an inaccessible page with executable code before it |
| `code-buffer-overrun-dies`, `code-buffer-overrun-chained` | a write running past the end of the code buffer with the thread switched to writable (from the system call callback) faults on the guard page; the process dies with the library's message, or, with a host handler installed before the library, the message is written and the host receives the fault at the guard address |
| `guest-store-code-buffer-guard` | a guest store from translated code into a code buffer's guard page is the guest's page fault stop at that address, not reported as an overrun of the code buffer |
| `code-buffer-switch`, `code-buffer-switch-cached` | one large block translated again and again (invalidated in between) until the thread has written to three code buffers (checked with the buffer-guard hook), every copy correct; the second with the code cache on and the same block options, every copy after the first loaded from the cache by copy |
| `code-buffer-fill-exact` | with the buffer's used size set by a hook, a block that fits exactly in what is left ends on the buffer's last usable byte, in the same buffer, and runs; with 16 bytes fewer left it moves to a new buffer and runs |
| `code-buffer-fill-random` | the reviewer's fill test: blocks of random sizes (5,014 of them) until six code buffers have been used, every result exact; at most 20,000 blocks |
| `code-buffer-first-fails` | the first code buffer forced to fail as if `mmap` had (ENOMEM): `fexmac_thread_create` returns `OUT_OF_MEMORY` and logs `couldn't allocate the executable (MAP_JIT) memory (errno 12)`, not a guard-page failure; the next create works and the thread runs |
| `code-buffer-later-fails-dies` | a later code buffer forced to fail while translating: the process ends (SIGILL) with the same accurate message for the 32 MiB buffer |
| `callback-callret-guard-passed-on` | the system call callback reading a call/return guard page: the host's handler receives the fault at that address |
| `log-callback-reentry` | fexmac calls from inside the log callback return `BUSY`; afterwards they work |
| `fault-inside-handler-dies` | the hook fired exactly once, the process died with SIGBUS, the message was written |
| `no-log-callback-in-handler`, `log-restored-after-failed-create`, `invalidation-mask` | as named |
| `split-emulation-fault-dies`, `split-emulation-fault-hosted-dies` | a page made inaccessible between the library's check and the core's emulation of a misaligned atomic: the nested fault ends the process with the library's message, in both arrangements, and never reaches the host's handler |
| `misaligned-blocks-async-signals` | a hook sends the thread a signal where the core is about to handle a misaligned access (and may take its locks), in the host-owns-signals arrangement with an empty mask, 1000 times: the signal must be handled only after the handling (0 of 1000 inside; without `fexmac_handle_fault`'s blocking, 1000 of 1000, in 10 of 10 runs) |

The tools: `FEXCoreSmokeTest` and `FEXCoreThreadTest` use only `fexmac.h` and link only
`fexmac`. `FEXCoreASMTestRunner` uses `fexmac.h` for the context, threads, state,
running, faults and invalidation; it still uses the core's C++ headers for harness work
only: `HarnessHelpers.h` (test files, register comparison on `CPUState`), the host
feature checks (`Common/HostFeatures.h`, `Common/X86Features.h`, the latter fed by
`fexmac_cpuid`), and `fextl::fmt` for its output. It forwards `FEX_*` environment
variables for supported options only. With `FEX_DISKCACHE=1` it switches the code cache on through the
`code_cache_*` fields (directory from `FEX_DISKCACHEPATH`), registers every page it
mapped as a code range, flushes before exiting and prints the translation counters.
`FEXCoreCacheTest` uses `fexmac.h` and the test hooks of `fexmac_testing.h` only.

### Round 4 tests

`fexmac_library_test` (linked like `fexmac_c_test`, every subtest in its own child):
`fp-*` (floating-point mode at the boundary), `cpu-count-*` (logical CPU count and
numbers), `destroy-protections`, `unmap-protections`, `cache-identity-*` (runs the
helper embedders `fexmac_cache_identity_helper_a`, `_b`, `_variant` and `_static`, found
next to the test or in `FEXMAC_HELPER_DIR`), `mixed-page-*` (code on mixed host pages;
`mixed-page-cost` reports what the byte checks cost) and `sent-*` (sent signals and
chained handlers). `fexmac_library_hook_test` (linked with `fexmac_testing`):
`code-buffer-guard-fails-first`, `code-buffer-guard-fails-later-dies`,
`code-buffer-creation-race` (`FEXMAC_RACE_SECONDS`, default 5; the race it covers shows
reliably only under ThreadSanitizer). `fexmac_syscall_bench` measures the system call
round trip. `Scripts/macos_cache_nospace_tests.py --cache-test build/Bin/FEXCoreCacheTest
--work DIR` runs the code cache out of space on a disk image.
## Constraints specific to macOS on Apple silicon

- **No guest memory below 4GB.** The system reserves the first 4GB of every 64-bit
  process and refuses to start a program that asks for less. The library refuses 32-bit
  mode.
- **A large range is reserved for the GPU**, seen from 64GB to 448GB on the hosted Mac.
- **Pages are 16K.** Guest programs assume 4K. Protections and mappings can only be set
  per 16K page.
- **Translated code needs the JIT entitlement** under the hardened runtime
  (`Data/macOS/jit.entitlements`).

## Not covered yet

- Host calls: x87 (`long double`) and ymm arguments and results are not in the host-call
  record (the host function uses the full state); unwinding across the boundary is
  detected, not supported (see "Unwinding"); a guest call from inside a system call
  callback is refused.
- Guest memory changed behind the library's back (2.4): a limit is per 16K host page.

- Exact state at the fault (running again is right) for the eight entries left in
  `fault_diff_known.txt` (see "Guest memory faults: what is exact"): a 32-byte store whose
  lower page faults, `fxsave` across a page, and six masked-move and gather cases.
- A cheaper stop check (future option, not done): today every block entry, back-edge and
  `rep` loop writes the interrupt fault page; on a loop of two linked blocks without
  multiblock that costs +50% (+18% with multiblock, where the loop's own back-edge check
  is what makes it stoppable). Checking only on direct exits to a guest address at or
  below the block start (every cycle of direct jumps has one) and on indirect exits,
  with the target's rip recovered at the stop, measured at the base time for that loop
  in a prototype. It would be an embedder setting, default the current check.
- An adaptive fallback for host pages where data and code share a page and every write
  faults (see "Self-modifying code").
- Enforcing 4K guest protections whose host needs differ within a 16K host page (refused
  unless `FEXMAC_PROT_ALLOW_UNENFORCED`; a partial unmap returns `FEXMAC_DONE_UNENFORCED`).
- A misaligned atomic whose page the embedder changes with a raw `mprotect` during the
  emulation ends the process instead of being a guest fault (see "Fault handler locks").
- The fault-handler contract does not say what happens when the library chains to a
  previously installed handler and that handler returns without resolving the fault: the
  library's handler returns too and the instruction faults again, forever. It should end
  in death by the original signal. The test runner avoids it by owning the signals (way 2).
- Several contexts in one process (the core's configuration is process-wide).
