# macOS: guest memory changed behind `fexmac`'s back (G0)

Round 4, task B wrote the design (option B below) and the `g0-*` subtests that recorded the
behaviour then. Round 5, item 1b built it: `fexmac.h` 2.4, "Guest memory changed outside
the library". This document is the design as built; the interface itself is in
`fexmac.h` and `docs/macOS-embedding-interface.md` ("Guest memory changed outside the
library"). Tests: `fexmac_memory_test` (`Source/Embedding/tests/MemoryChangeTest.c`),
`fexmac_memory_hook_test` (`MemoryHookTest.c`), and the `g0-*` subtests of
`fexmac_hostcall_test` (`ForeignMemoryTest.c`), which now record the behaviour without an
announcement.

## The problem

An embedder's native code touches guest memory's mappings and protections directly:

- its emulation of the guest's kernel calls `mmap`, `munmap` and `mprotect` (guest
  addresses are host addresses);
- it watches writes with its own fault handler: it makes pages read-only and catches the
  first write (dirty tracking of textures and buffers, copy-on-write);
- it shares memory with the GPU or another process, or a library it does not control
  changes it;
- it installs fault handlers of its own, before or after `fexmac`'s.

`fexmac` keeps per page: the guest's protection (4K, from `fexmac_memory_map`/`_protect`/
`_unmap`), whether it removed host write access from a 16K host page because code on it
was translated (self-modifying-code detection), and which host pages hold translated code.
Translations are keyed by guest address and discarded only when the library is told.

## What happened in round 4, and what happens now

| Change made by host code | Round 4 (`macos/v1`) | Without an announcement (2.4) | With one (2.4) |
|---|---|---|---|
| `mprotect(RW)` on translated code, then a rewrite | the stale translation runs; a later guest rewrite is not detected | the same (documented consequence) | `fexmac_memory_changed`: the new code runs; the guest's own rewrites are detected again (`mc-mprotect-same-thread`) |
| `mprotect(NONE)` on registered data | `SIGBUS`/`BUS_ADRERR` stop every time | the same, flagged `FEXMAC_FAULT_HOST_REFUSED` (`mc-forgot-data-protnone`) | `fexmac_memory_limit(NONE)`: the guest's access goes to the embedder's handler (`mc-limit-no-access-data`) |
| `mprotect(NONE)` on translated code | the translation runs | the same; a `hlt` there is a fetch fault (below) | a fetch fault at the first instruction, flagged (`mc-protnone-same-thread`) |
| `munmap` of translated code | code that no longer exists runs | the same | a fetch fault, flagged (`mc-munmap-same-thread`) |
| `munmap` + `mmap` of new code | the old translation runs | the same | the new code runs (`mc-mmap-same-thread`) |
| `mprotect(NONE)` on translated code ending in `hlt` | the process died (the library read the instruction byte; its message called that read a host write) | a fetch fault at the `hlt`, state exact, flagged (`g0-code-protnone-hlt`, `mc-forgot-hlt-protnone`) | the same as any fetch |
| a jump into registered code the host made `PROT_NONE` before it was translated, or next to code just translated | the process died (the translator read it) | a fetch fault, flagged (`mc-forgot-untranslated-protnone`, `mc-forgot-protnone-near-translated`) | the same |
| a stale `rep stos` on a code page made `PROT_NONE`, faulting on data | the process died (the handler read the instruction bytes) | the guest's fault, exact (`mc-forgot-stale-rep-protnone`) | |
| host code reading a code page the host made inaccessible | died, message "host code wrote" | dies, message "host code read ... its protection was changed outside the library" (`mc-forgot-host-read-message`) | |
| write-watch, embedder's handler before `fexmac`'s / host owning the signals | the library claimed the write as the guest's fault | the same (it cannot know) | `fexmac_memory_limit(R)`: every guest write reaches the embedder, once per page and arming (`mc-write-watch-installed`, `-host-owns`) |
| write-watch on a page that also holds translated code | the library took the write as a code write and made the page writable (watch gone) | the same while the library still write-protects the page; once the page has moved to byte checks (its first code write) the raw watch is refused as the guest's fault, flagged (`g0-write-watch-code-page`) | the embedder sees it first; once it lifts, the library's own code-write handling runs underneath (`mc-write-watch-*`, the code page) |
| handlers chained three deep | host faults reached their owners; guest faults were the library's | unchanged (`g0-handlers-chained-three-*`) | plus guest writes to each embedder's watched page reach that embedder (`mc-handlers-chained-three-*`) |

## The interface (2.4)

- `fexmac_memory_changed(context, address, size)`: async-signal-safe, any thread. "The
  contents, mapping or protection of this range changed." No alignment needed; widened to
  16K host pages.
- `fexmac_memory_changed_wait(context)`: ordinary context only. Processes every change
  announced before it and waits until every guest thread executing translated code has
  passed a safe point.
- `fexmac_memory_limit(context, address, size, max_prot)`: async-signal-safe, any thread,
  16K-aligned. `READ|WRITE` lifts, `READ` is a write-watch, `NONE` no access. The library
  does the `mprotect`.
- `FEXMAC_FAULT_HOST_REFUSED` in `fexmac_stop.reserved` of a guest fault: the guest's
  registration allows the access and the host refused it.

## The safe point

1. `fexmac_memory_changed` records the range in one of 16 lock-free slots of the context
   (first host page and count packed in 64 bits; when all are busy it merges into one by
   compare-and-swap), then raises `ChangeRequests`, then for every thread handle of the
   context (a list linked at creation; handles live as long as the context) sets
   `ResyncRequested` and makes its interrupt fault page read-only, as
   `fexmac_thread_request_stop` does (`Memory.cpp`, `PostChange`, `RequestResync`).
2. Translated code stores to the interrupt fault page at the entry of every translated
   block and at every loop back-edge (`EmitSuspendInterruptCheck`). A block reached by a
   linked branch enters at its entry point, and a predicted return lands at the
   return-target label bound immediately before the entry check of the return block
   (`Arm64JITCore`, `CallReturnTargets`), so neither passes a guest instruction without the
   check. No code is generated for this: the check exists for stop requests.
3. The store faults; `HandleInterruptPage` (resync branch) sees `ChangesPending` and
   returns from the signal into `ChangesTrampoline` on the dispatcher's stack, which runs
   `SyncChanges` in ordinary context: if not yet done by another thread, `ProcessChanges`
   (thread list lock and the core's invalidation lock exclusively: discard every pending
   range for every thread, forget the library's own code write protection where the host
   protection or mapping is no longer the one it set, clear every thread's call/return
   stack), then clear this thread's call/return stack again (it may have pushed return
   addresses into discarded code since), then record `ChangesSeen`. It re-enters the
   dispatcher at the same guest instruction.
4. `fexmac_thread_run` and `fexmac_thread_call` call `SyncChanges` before any guest
   instruction (a thread created after the announcement, or stopped).
5. Bound: after `fexmac_memory_changed` returns, a guest thread runs at most the rest of
   the translated block it is in (forward to its next block entry or back-edge). A thread
   in its system call callback or a host function runs no translated code; it resumes
   through the dispatcher or a `ret`, which reach an entry check before any guest
   instruction. `fexmac_memory_changed_wait` turns this into "none is executing stale code
   when I return". Measured (`mc-other-thread-*`, 100 to 200 changes each, M6 under
   load): with a loop of a few instructions the new code was first seen on average 2 to
   20 µs after the call (worst 115 µs); with the test's present loop (an 18,000-instruction
   block, about 23 µs a pass, beside a second thread spinning) 0.55 to 2.9 ms on average
   (worst 13 ms), which includes translating that block again. Never a stale store after
   the wait or after the first new store. The long block is what lets the tests catch a
   build whose wait does not wait or that keeps the call/return stack at a thread's own
   safe point (with the short loop both went unseen: the thread itself always processed
   first).
6. Cost when unused: nothing in generated code; at a run's start two atomic loads; in the
   fault handler one load (`AnyLimit`) before the limit check.

## Protection ownership

All host protections the library gives guest pages are computed from the page's state
alone (`GuestMemory::HostProtection`: the guest pages' needs, the library's code write
protection, a forced write window, and the embedder's limit bits) and applied only by
`GuestMemory::Apply`. Every state change (the library under its locks, the embedder
lock-free) raises `Appliers`, changes the host page's byte atomically, and calls `Apply`.
`Apply` blocks asynchronous signals, takes the host page's own lock word (in the same
lock-free table), computes, `mprotect`s, releases. So:

- the last `mprotect` on a page is computed from its latest state, whoever changed it;
- once a call that narrowed a page returned, nothing wider than the state allows lands on
  it later;
- no signal handler can wait for its own thread (asynchronous signals are blocked while
  the lock is held, and nothing in between can fault), so a limit call from a signal
  handler that interrupted the library is safe;
- the library never widens a protection beyond the embedder's limit for its own reasons
  (write windows, self-modifying-code unprotect, guest `mprotect`, destroy).

**The round 4 review's protocol was implemented first and failed.** A sequence count per
page with retry converges, but a stale, wider protection can land after a newer, narrower
one and stand until the retry re-applies; measured with `mc-stress` and notifiers that
only lift limits, a guest write slipped past the library's own write protection in that
window in 8 of 8 runs (and past a limit in the debug check); every `mprotect` on those
pages came from `Apply` (checked by interposing `mprotect`). The per-page lock replaced it
(0 of 24 runs since; `fexmac_memory_hook_test` makes the race deterministic and catches a
build without the lock). Logs: round 5 working directory, `r5-logs/1b/stress-findings.txt`.

A guest fault taken while a change is being applied (`Appliers` non-zero), or that the
host allows by the time the handler looks, or that a limit set meanwhile now explains, is
run again (bounded) rather than reported.

## Faults the limit refuses

`LeftToEmbedder` (`Faults.cpp`) runs after the library's own interrupt, call/return-stack
and scratch-buffer checks and before the misaligned-atomic and code-write handling. For an
access or alignment fault in translated code it decodes the access size and walks the
access in address order: a 4K piece the guest's registration forbids is the guest's fault
first (claimed as usual); a piece in a host page whose limit forbids it makes the fault
the embedder's: `si_addr` is set to that piece's first byte and the fault is not claimed
(way 1: the previous handler is called; way 2: `fexmac_handle_fault` returns 0). The
embedder lifts the limit and returns; the guest instruction runs again; if the page also
holds translated code the library's code-write handling then runs as usual. Before the
fault is handed over, the thread is put at a safe point (fifth pass: its guest state is
written back at the faulting instruction and the signal context returns into the library's
resume point, `DeliverToEmbedder`), so the embedder's handler may block for any time on any
lock of its own and nothing in the library waits for that thread. An
instruction fetch cannot fault in the host (the translator reads code): a no-read limit
makes the range non-executable for the translator, discards translations made from it,
and the guest stops with a fetch fault flagged `FEXMAC_FAULT_HOST_REFUSED`.

## Reading guest code bytes

The library and the core read guest code through one guarded routine,
`FEXCore::Utils::GuardedCopy` (round 5, after the first review: D1): plain loads between
two labels, which the library's fault handler resumes at a fixup that returns false. The
translator's every read (decoder, recorded bytes, shift-opcode probe, disassembly, code
cache key, hash and validation) and the library's `hlt` test and code-page probe use it;
the signal handler's `rep` prefix scan has the kernel copy the bytes
(`mach_vm_read_overwrite`). A byte that cannot be read is not executable, so a page made
inaccessible WHILE a thread translates from it is a guest fetch fault, and the process
lives. `QueryGuestExecutableRange` no longer asks the kernel's region map (three queries
per translation, 2 to 4 times the translation time with one block per translation: D2).

## Not built, by decision

- Option C (re-deriving state at fault time from the kernel on every fault): its cost is a
  kernel query per guest fault and it cannot see stale code.
- A limit with 4K granularity (the host's protection is per 16K page).
- Delivering limit faults as a stop instead of to the embedder's handler: the handler is
  where an embedder's own write-watch already works for its native code.

## Self-modifying code: the model, the invariant, and every path checked against it

(Round 5, fifth pass, after the fourth review of 1b. Four reviews each found a defect that
the fixes for the previous one had introduced. Their common causes were two: "wait until
every thread has passed a safe point" was used as a synchronisation primitive from calls
whose caller may hold a lock of the embedder that a waited-for thread needs, and decisions
were taken from looks at the state made at different moments. This section is the model as
rebuilt: what was removed, the invariant, and the table re-derived from the code.)

### The model

A guest-writable 16K host page P is in one of three states (`SMCCHECKS mtrack`, memory
registered):

- **plain**: writable. No translation without byte checks of P exists or is running.
- **protected** (`HostCodeProtected`): not writable on the host. Translations of P need no
  checks. Entered by the translator before it reads the page (`QueryRange`), and by a
  registration change that makes writable AND executable a page that was not both and that
  code was ever translated from.
- **checked** (`HostSMCChecked`): writable. Every translation of P checks its guest bytes
  before each instruction. Entered from protected by the page's first write: a guest store
  (`ResolveCodeWrite`) or an embedder's write window (`WriteBegin`). While both marks are
  set the move is in progress and the page is still not writable.

While a write window is open on P (`Writers`), translations of P check their bytes whatever
the state.

**One rule for a guest store to a protected page, with one guest thread or many: the page
moves to checked.** The one-thread "code-write window" (page writable for the length of one
single-stepped store, then protected again by the next translation) is gone, with the
decision by thread count, the conversion at thread creation and the per-thread bookkeeping
of the pending store that it needed. Measured on the M6 (load 3 to 5, `fexmac_memory_review4_test`):

| guest (one thread) | window (before) | one rule (now) |
|---|---|---|
| `storm 1 20000`: code and stack on one RWX page, a push per iteration | 35,360 ns per iteration, 20,000 code writes, 80,000 translations (`macos/v1`: the same) | 5.4 ns, 1 code write, 3 translations |
| `jitsim 1 2000 100 1000`: 2,000 functions written 64 bytes apart, each called 100 times x 1,000 iterations | 157.5 ms, 1,992 code writes | 94.6 ms (as with two threads before), 8 code writes |
| `jitsim 1 2000 10 100` (short-lived functions) | 62.4 ms | 8.5 ms |
| `selfmod 3000 0`: a loop that rewrites its next instruction every iteration | (one window per iteration, about 35 us) | 11.4 us per iteration (a translation per iteration) |

What the one rule costs: code on a page that was written while it held code runs
byte-checked for as long as the page stays guest-writable (measured by the earlier reviews
at 1.0 to 2.1 times on short loops, up to 3 to 4 times on the benchmark's interpreter-like
kernels), also with one guest thread, where the window gave unchecked code back after 35 us.
A single-threaded guest that writes a code page ONCE and then runs it for long is the case
that loses (a JIT that never appends to a page that already ran; not measured larger than
the per-kernel figures above). With two or more guest threads nothing changes: the rule was
already this.

A page stops being checked when no guest page of it is writable any more, or when it is
released. A store to a protected page that holds NO translation (they were discarded and
none was made since) and that does not come from the page itself does not move the page: it
waits for the same safe points and the page is then plain again.

A guest JIT that keeps its code R+X and makes it writable only to rewrite it
(`jitsim <threads> 500 10 100 <toggle>`, two more threads RUNNING, `REV4_SPIN=1`):

| per round of 500 | before (`7c650a159`) | now |
|---|---|---|
| RW (no execute), write, R+X (`toggle 1`) | 8.4 to 20.4 ms, 0 code writes | 16.4 to 19.9 ms, 0 code writes (a page nobody may execute needs no protection) |
| RWX, write, R+X (`toggle 2`) | (the same path: not write-protected, so a thread still inside a translation of the page could store into it unseen) | 29.1 ms, 498 code writes (58 us per round: the page stays protected until the running threads have passed a safe point; 134 us before the no-translation case above was added) |
| one thread, either | 9.5 ms | 9.5 ms, 0 code writes (one look shows nobody is inside translated code) |

### The invariant

**I1 (blocks).** For every translated block that a thread can reach (lookup caches, block
links, call/return stacks) or is executing, and every host page P its guest bytes came
from, at every moment:

- (a) P has been NOT WRITABLE on the host, for every thread, continuously since before
  those bytes were read: because no guest page of P is writable (the registration's
  protection) or because the library's mark is set and applied; or
- (b) the block, and every block split off it, checks those bytes before each instruction.

**I2 (leaving (a)).** A page that blocks rely on under (a) becomes writable in ONE place,
`ReleaseCodeProtection`, and only when (i) no block of it without checks is cached: the
page is marked checked (its unchecked blocks were discarded in the hold of the locks that
marked it) or nothing was translated from it since its translations were discarded; and
(ii) every thread that may be inside translated code has passed a safe point since the
LAST discard of translations of any page that stayed protected. So no thread keeps running
a block made under (a) after the page left it (the fourth reviewer's addition). A
registration change that makes a page writable sets the mark BEFORE the registration
changes whenever a block without checks of it may exist or be running, so (a) is
continuous across the change.

**I3 (safe points).** A thread is OUTSIDE translated code when it is not in a run, is in
its system call callback or a host function, or has a fault in the embedder's hands
(`InEmbedderFault`: its guest state was written back and the signal returns into a
trampoline). Such a thread executes no translated instruction until it has compared itself
with every announced change (`SyncChanges`) and looked its code up anew. Every other thread
passes a safe point at its next block entry or loop back-edge.

**I4 (waits).** Three operations wait for other threads' safe points and nothing else does:
a guest thread resolving its own store to a protected page, `fexmac_memory_changed_wait`,
and `fexmac_memory_write_begin` when a page of its range is protected. None holds a
library lock while it waits, and the only threads waited for are threads inside translated
code, which are never inside embedder code that the library called or handed a fault to.

**Stated exceptions** (outside the invariant, each documented in `fexmac.h`):
`FEXMAC_WRITE_FORCE` windows (the embedder makes a page writable that the guest may not
write: unsafe while guest code could write it); a page all of whose guest pages were
unmapped, or that the guest may no longer execute (a thread still inside a translation of
it runs to its next safe point and then takes a fetch fault; x86 would have refused its
next fetch, so nothing it does until then is promised, including a store into that page); raw `mprotect`/`mmap` by the
embedder (bounded by the announcement); `SMCCHECKS none`; writes through another mapping.

### Every path, from the code

Locks: T = `ThreadsMutex`, X = the core's invalidation lock held exclusively, S = the same
held shared (a translation), M = `GuestMemory::Mutex`, P = the page's lock word (inside
`Apply`). "One hold" = from the decision to its effect.

| path | where | clause | locks, decision to effect | the embedder may hold |
|---|---|---|---|---|
| the translator is about to read a page | `QueryRange` (the decoder's `PeekByte` outside its cached range; the cache is reset when `RangeEpoch` changed; the code cache's lookup decodes through the same) | enters (a): mark, then `mprotect`, then the read; cannot protect (window open, unreadable, `mprotect` failed) or page checked: (b) | S; M if the page is not yet protected or a change is in flight; a page already protected and applied takes no lock (the mark is set after `Appliers` is raised and `Appliers` falls after the `mprotect`: mark seen, then `Appliers` zero, means applied) | n/a (a guest thread in the translator) |
| a block is stored | `CompileBlock`, `MarkGuestExecutableRange`; a cache entry loaded (`DiskCache::Lookup`) | the block is reachable only after its page is recorded (`HostHasCode`, `EverCode`) under the same S | S from the query to the caches | n/a |
| a block is split at a backward branch | `Frontend.cpp`, the split | (b) is inherited (`ForceFullSMCDetection`); before the fifth pass the split-off part (a loop body) lost its checks, on `macos/v1` too | S | n/a |
| a single instruction is run on its own | `CompileSingleStep` | queried like any block; not cached, so it cannot be reached again | S | n/a |
| blocks are linked, cached per thread, returned to | the core (`ExitFunctionLink`, L1/L2, call/return stack) | every discard below removes them under X; a link is made only to a block the map still holds | S | n/a |
| a guest store to a protected page | `HandleCodeWrite` (handler) → trampoline → `ResolveCodeWrite` → `ReleaseCodeProtection(wait)` | I2: mark checked, discard, ask every thread, raise the target: one hold (no mark if the page holds no translation and the store comes from another page); wait (no lock); compare the target again, write access, clear the mark: one hold | T+X+M twice, nothing while waiting | nothing (the thread came from translated code) |
| the registration changes | `SetGuestMemory` (`fexmac_memory_map`, `_protect`, `_unmap`) → `ReleaseCodeProtection(no wait)` | (a) continuous: a page writable and executable afterwards that is protected, or was not both and ever held code, keeps or gets the mark (set before the guest pages change); a page not writable afterwards is protected by the registration and stops being checked; a page not executable or released afterwards: exception | T+X+M, ONE hold: decide, mark, registration, `Apply`, discard, ask; then one look at the threads and a second hold that takes the mark off only if I2 holds; NEVER waits | any lock, also one its fault handler takes |
| a write window opens | `WriteBegin(begin)` | (b) for everything translated from the range from now (`Writers`), I2 for pages protected now | T+X+M, ONE hold: validate, count in `Writers`, mark protected pages checked, discard, ask; without a protected page the window is open at the end of that hold; with one: wait (no lock), release, second hold | any lock, unless a page of the range may be protected: then not a lock that a guest thread running translated code needs to reach a safe point (none exists for threads the library knows to be in embedder code; see "What waits for what") |
| a write window closes | `WriteBegin(end)` | discards what was translated meanwhile; a discard of a protected page asks every thread and raises the target (`WithCodeLocked`) | T+X+M | any lock |
| a forced window | `WriteBegin(FEXMAC_WRITE_FORCE)` | exception | T+X+M | any lock |
| the library writes guest memory itself | `WriteGuestStack` (guest calls) | a guarded copy; if it faults, a write window | none, then as a window | as a window |
| a limit is set or lifted | `SetLimit` → `Apply`/`ApplyRange` | the protection is computed from the page's state under P: a limit only narrows, a lift gives back what the state says (the mark included) | P only (lock-free state) | any lock; async-signal-safe |
| a change is announced | `NotifyChanged` | no protection change; asks every thread | none | any lock; async-signal-safe |
| announced changes are processed | `ProcessChanges` (any thread's safe point, `fexmac_memory_changed_wait`) | discards the ranges and raises the target (I2 (ii)); forgets the mark only where the host protection or mapping is no longer the library's (the embedder changed it raw: exception) | T+X+M | n/a |
| `fexmac_invalidate`, a byte check's mismatch, host-call registration, the ordering switch | `Invalidate`, `InvalidateLocked` | discard only; `HostHasCode` stays set (so I2 (i) stays false for a page not marked checked) | T+X | any lock |
| a thread is created or destroyed | `fexmac_thread_create`, `_destroy` | nothing depends on the number of threads | T | any lock |
| a thread starts a run, returns from a callback or host function, or from the embedder's fault handler | `fexmac_thread_run`/`_call`, the dispatcher, `FexmacEmbedderFaultResume` | I3: `SyncChanges`, then lookups | none held | |
| a fault is handed to the embedder | `DeliverToEmbedder` (every place `LeftToEmbedder` says so) | I3: state written back, mark set, the context returns into the trampoline | none | the handler may block on any lock of the embedder |
| a refused access is reported | `ClassifyRefusal` (the ordinary and the misaligned-atomic path) | not the invariant: no allowed access is reported as the guest's fault while a limit, a change in flight or a new code protection explains it | none (waits for changes that began before it looked) | |
| mixed host pages, `SMCCHECKS full` | `QueryRange`, the core | (b) always | | |

### What waits for what

Lock order: the ordering-switch lock, the registry lock, T, X/S, M, the core's own cache
locks; P is taken last, for one computation and one `mprotect`, with asynchronous signals
blocked, and nothing is waited for while it is held.

| who | waits for | never waits for |
|---|---|---|
| every call that takes X (`fexmac_memory_map`, `_protect`, `_unmap`, `_write_begin`, `_write_end`, `fexmac_invalidate`, host-call registration, `fexmac_memory_changed_wait`, a thread's safe point with announcements pending) | translations in progress on other threads (S): each ends without waiting for anything but M, P and a guarded read | a safe point (except as below); a thread in embedder code |
| `Apply` (every protection change; `fexmac_memory_limit`) | P (one `mprotect`); misaligned-atomic emulations in progress (one emulated access each) | any lock |
| the fault handler, before it reports an allowed access | protection changes that began before it looked (each one `Apply`) | changes that begin later; a lock |
| a guest thread's store to a protected page | every OTHER thread inside translated code to pass a safe point (the waiter syncs itself each round, so two such waiters do not wait for each other) | a thread not in a run, in its callback, in a host function, or with a fault in the embedder's handler |
| `fexmac_memory_write_begin` (and `fexmac_thread_call`'s write to the guest stack) when a page of the range is protected | the same | the same |
| `fexmac_memory_changed_wait` | the same | the same |
| `fexmac_context_mark_memory_shared`, and with `TSODEFERRED` the run or write window that ends the deferral (round 4) | every thread that was inside translated code at the switch to look its code up anew | the same (a thread with a fault in the embedder's handler acknowledges there) |

Why the fourth review's deadlock cannot be built any more: its waiter was a registration
change (which no longer waits), and its waited-for thread was in the embedder's fault
handler (which nothing waits for). For the three operations that still wait, the threads
waited for are executing translated code or the library's own fault handling, where they
take no lock of the embedder. What an embedder can still do to block one of those threads
where the library cannot see it, and so must not do while it holds a lock around one of the
three waiting calls (the rule is in `fexmac.h`): suspend it (`thread_suspend`); block it in
an ASYNCHRONOUS signal handler; with way 2, block in its own handler BEFORE offering the
fault to `fexmac_handle_fault`; handle a fault on a protection it set raw (not with
`fexmac_memory_limit`) by blocking.

### Tests (each fails with the property removed)

Deterministic, hook-driven (`fexmac_memory_hook_test`, `fexmac_memory_review4_hook_test`,
`fexmac_memory_review4_test`); mutants and their results: the round 5 working directory,
`r5-logs/1b/pass5/mutants/summary.txt` and `mutants-runtime.log`.

| property | test | build without it |
|---|---|---|
| a registration change does not wait and keeps the protection | `mc-hook-protect-keeps-protection-no-wait`, `dead 0`, `1`, `4` | `s7`, `s11`, `release-no-wait` |
| a page made writable and executable that ever held code gets the protection, also through a state without execute | `mc-hook-protect-rx-to-rwx-gets-protection`, `mc-hook-protect-rx-rw-rwx-gets-protection` | `s6`, `s13` |
| a store to a protected page without translations waits too | `mc-hook-store-to-page-without-translations-waits` | `release-no-wait` |
| a guest code write waits for threads inside translated code | `mc-hook-smc-move-waits-for-safe-points` | `s10`, `release-no-wait` |
| a write window waits for them, and is open afterwards | `mc-hook-write-window-waits-for-safe-points`, `window-race` (with the embedder's own write) | `release-no-wait`, `s3` |
| a later discard stops the release | `mc-hook-release-after-later-discard` | `s2`, `s8` |
| a thread in the embedder's fault handler is at a safe point and not waited for | `mc-hook-embedder-fault-safe-point-code-write`, `-window`, `dead 2`, `5`, `6`, `7` | `embedder-fault-waited-for`, `embedder-fault-mid-block`, `s9` |
| protection applied before the read, without the lock | `mc-hook-query-waits-for-applied-protection`, `mc-hook-f1-protect-before-read` | `s5` |
| a split block keeps its checks | `selfmod 3000 0` and `2` with `REV4_WINDOW=1` | `s1` |
| one classification of a refused access | `atomic-f6`, `mc-hook-f6-*` | `no-refusal-reclassification`, `no-code-write-recheck` |
| the library's own write to the guest stack | `mc-hook-guest-stack-write-races-protection` | `s4` |

Not shown by a failing test, argued only: the request for safe points made by
`WithCodeLocked` for a discard that its caller did not announce (the end of a write window
on a page that is still protected).

## History (before the fifth pass)

Two guest threads that each rewrote their OWN code on the SAME 16K host page computed
wrong results with `SMCCHECKS mtrack` (the default), on `macos/v1` as well (up to 19,900 of
20,000 iterations stale): thread A's store opened the write window (the page writable for
every thread), and thread B's own store, made in that window, did not fault. Round 5's
first fix byte-checked all guest-writable code once a second thread existed (the second
review: 1.46 times on the headline); the second moved only pages written as code, kept the
window for one thread, and protected after the decode (the third review: a store in
between was never seen); the third added waits for safe points to registration changes and
write windows (the fourth review: a deadlock against the embedder's fault handler). The
core races found on the way stay fixed (a link made to a block discarded meanwhile; the
far block entry; exact state at a byte check's fault).
