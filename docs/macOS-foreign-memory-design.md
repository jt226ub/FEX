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
| write-watch on a page that also holds translated code | the library took the write as a code write and made the page writable (watch gone) | the same | the embedder sees it first; once it lifts, the library's own code-write handling runs underneath (`mc-write-watch-*`, the code page) |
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
embedder lifts the limit and returns; the host instruction runs again; if the page also
holds translated code the library's code-write handling then runs as usual. An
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

## Found and fixed

Two guest threads that each rewrote their OWN code on the SAME 16K host page computed
wrong results with `SMCCHECKS mtrack` (the default), on `macos/v1` as well, without any
announcement or limit (up to 19,900 of 20,000 iterations stale). The interleaving, from a
timestamped trace of library events and the guest's stale iterations: thread B translates
its function while the page is write-protected (no byte checks); thread A's store to its
own code faults and opens the write window (the page writable for every thread, B's
translation discarded); B's own store, made in the window, does not fault, and B runs a
translation older than its store. A partial remedy (blocks translated during a window
check their bytes) still failed because B kept reaching translations made before the
window although they had been discarded: two core races let a thread reach a discarded
block (a link made after the invalidation that discarded its target, and the L1 cache's
growth re-adding a block after the lock) and, at the moment the page changed mode with
both threads running, a translation without checks from the first iterations survived.
The fix: with more than one guest thread, guest-writable code is byte-checked from its
first translation and never write-protected (no window exists); the second thread's
creation converts pages already protected; both core races are closed. See
"Self-modifying code" in `docs/macOS-embedding-interface.md`.

## Self-modifying code: the invariant, and every path checked against it

(Round 5, after the third review of 1b. Three reviews each found a regression introduced by
the previous fixes in this path; this section is the check that replaces patching
reproducers.)

**The invariant.** For every translated block that any thread can reach (in a lookup
cache, a block link, a call/return stack, or being executed), and for every host page its
bytes came from, either (a) that host page has been write-protected against every thread
continuously since BEFORE the bytes were read, or (b) the block checks those bytes before
each instruction. A page changes regime (loses its write protection, or becomes writable
for everyone) only at a point where no thread can be executing, or creating, a block that
relies on (a) for it: its blocks are discarded, every thread running translated code has
passed a safe point since, and no translation from it is in progress (the core's
invalidation lock, which translation holds shared, is held exclusively).

The single exception is the one-thread code-write window: with exactly one guest thread,
that thread is the only one that could store, and it is in the library's trampoline while
the page is writable; anything translated from the page meanwhile checks its bytes or is
discarded when the window closes.

| path | where | how the invariant holds |
|---|---|---|
| translation starts reading a page | `Memory.cpp` `QueryGuestExecutableRange` (asked before the decoder reads any byte of a page, under the invalidation lock shared) | a guest-writable page not yet protected is write-protected here, under `Memory.Mutex` and through `Apply`, BEFORE the read (F1: before, after the block was decoded); if it cannot be (an open window, a failed `mprotect`, unreadable memory) the block checks its bytes; the range returned stops at the next writable host page not yet protected |
| translation ends | `MarkGuestExecutableRange` (`Core.cpp` after `CompileCode`) | records the page as holding code; protects only what the query has not (no-op normally) |
| a code-cache entry is loaded | `DiskCache.cpp` `Lookup` | its prefix is decoded through the decoder (so the query protects first); an entry must fit the queried range, which stops at unprotected writable pages; loaded blocks are marked as translated ones |
| first code write, one thread | `ResolveCodeWrite` (window), `FinishCodeWrite` | the exception above; the decision and the window under ONE hold of the thread lock (F7); the page is in `Writers`, so translations from it meanwhile check their bytes, and those are discarded at the close |
| first code write, several threads | `ReleaseSMCChecked` | the page is marked (`HostSMCChecked`: new translations check), its blocks discarded, every thread asked to resync, the target raised under the locks; then the writer waits for every thread running translated code to pass a safe point; only then is the page writable, for good (test `mc-hook-smc-move-waits-for-safe-points`) |
| a thread is created | `EnterMultiThreadedSMC` | pages writable for everyone at that moment (open windows) are moved as above; write-protected pages stay (a) |
| a thread is destroyed | `fexmac_thread_destroy` | moved pages stay moved; new pages get (a) again |
| the embedder opens a write window | `WriteBegin` | translated guest-writable code pages of the range are moved to byte checks first and the window opens only after every thread passed a safe point (F4; one thread too); during the window translations check (`Writers`); the close discards (test `mc-hook-write-window-waits-for-safe-points`) |
| the registration changes (map, protect, unmap) | `SetGuestMemory` | write-protected code pages of the range: blocks discarded, threads resynced, safe points waited for, THEN the protection changes (test `mc-hook-protect-waits-for-safe-points`) |
| an embedder limit is set or lifted | `SetLimit`, `Apply` | the protection is computed from the state under the page lock; a limit only narrows; a lift gives back the code protection; a no-read limit makes the page non-executable for the translator |
| a change is announced | `ProcessChanges` | the library's protection is forgotten only where the mapping or protection is no longer its own (the embedder changed it: outside the contract until announced), and then the range is invalidated in the same exclusive section |
| unmap | `SetGuestMemory` (released pages) | nothing mapped, nothing translatable; the page is the embedder's |
| `fexmac_invalidate` | `Invalidate` | discards; protection unchanged |
| mixed host pages, `SMCCHECKS full` | `QueryGuestExecutableRange`, `Core.cpp` | (b) always; `none` detects nothing, by definition |

Checked by deterministic hook tests (each fails with the property removed: mutants in
`round1-work/r5-logs/1b/mutants/final9`): protection before the read
(`mc-hook-f1-protect-before-read`), the safe-point wait of a move, of a registration change
and of a write window (`mc-hook-*-waits-for-safe-points`), the one-hold window
(`mc-hook-f7-window-and-thread-creation`), the lift racing a report
(`mc-hook-f6-lift-during-report`).
