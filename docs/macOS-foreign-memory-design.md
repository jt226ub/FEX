# macOS: guest memory changed behind `fexmac`'s back (G0 design, round 5)

Round 4, task B. Design only: nothing here is built yet. The behaviour today is recorded
by the `g0-*` subtests of `fexmac_hostcall_test` (`Source/Embedding/tests/ForeignMemoryTest.c`).

## The problem

An embedder's native code touches guest memory's mappings and protections directly:

- its emulation of the guest's kernel calls `mmap`, `munmap` and `mprotect` (guest
  addresses are host addresses);
- it watches writes with its own fault handler: it makes pages read-only and catches the
  first write (dirty tracking of textures and buffers, copy-on-write);
- it shares memory with the GPU (a Metal buffer made over guest memory with no copy) or
  another process;
- it installs fault handlers of its own, before or after `fexmac`'s.

`fexmac` keeps three things per page that such changes bypass: the guest's protection
(4K, from `fexmac_memory_map`/`_protect`/`_unmap`), whether it removed host write access
from a 16K host page because code on it was translated (self-modifying-code detection),
and which host pages hold translated code. Translations themselves are keyed by guest
address and discarded only when the library is told.

## What happens today (measured on the M6, `g0-*`)

| Change made by host code | Observed | Subtest |
|---|---|---|
| `mprotect(RW)` on translated code, then a direct rewrite (no write window) | the stale translation runs; `fexmac_memory_query` still says RWX | `g0-mprotect-code-between-runs` |
| the same, then the guest rewrites its own code | not detected either (the page no longer faults): stale code runs, no code write counted | same |
| `mprotect(NONE)` on registered data | every run stops with `SIGBUS`/`BUS_ADRERR`, present bit set ("the guest may, the host refused"), the same each time: a loop for an embedder that delivers it to the guest | `g0-mprotect-data-between-runs` |
| `mprotect(NONE)` on translated code | the translation still runs (x86 would fault on the fetch) | `g0-code-gone-between-runs` |
| `munmap` of translated code | code that no longer exists runs | same |
| `munmap` + `mmap` of new code at the same address | the old translation runs; telling the library (`fexmac_memory_map`) fixes it | same |
| `mprotect(NONE)` on translated code ending in `hlt` | the process dies: the library reads the instruction byte to tell `hlt` from other #GP, and its message calls that read a host write | `g0-code-protnone-hlt-dies` |
| `mmap(MAP_FIXED)` over registered data from a host function, mid-run | the guest sees the new (zeroed) memory; nothing in the library depended on the old | `g0-during-run-from-host-function` |
| `mprotect(R)` of registered data from a host function, then a guest write | a guest fault stop (`BUS_ADRERR`), exact at the store; the embedder's handler is not asked | same |
| write-watch, embedder's handler installed before `fexmac`'s | the library claims the guest's write as the guest's fault; the embedder's handler never sees it | `g0-write-watch-chained` |
| write-watch, the host owns the signals and calls `fexmac_handle_fault` first | the same | `g0-write-watch-host-owns` |
| write-watch on a page that also holds translated code | the library takes the write for a code write, discards, makes the page writable (the watch is gone) and lets the write happen; the embedder never sees it | `g0-write-watch-code-page` |
| handlers chained three deep: embedder handler, then `fexmac_install_fault_handlers`, then a newer embedder handler chaining to what it replaced | host faults on each embedder's page reach that embedder, outside guest code and inside a host function; the guest's fault is the library's, exact | `g0-handlers-chained-three-installed` |
| the same with the host owning the signals (`fexmac_handle_fault` first) over an older handler | the same | `g0-handlers-chained-three-host-owns` |

So: changes the library is not told about are not seen at all (stale code), guest
faults the host caused are claimed by the library as the guest's (an embedder's
write-watch cannot work through translated code), and the library's own
self-modifying-code protection silently overrides an embedder's protection on code pages.
Handler chaining itself works in both arrangements.

## Options

### A. The embedder routes every change through `fexmac`

The embedder calls `fexmac_memory_map`, `_protect`, `_unmap` (which exist) for its
kernel emulation, and a new watch interface for write-watches, instead of `mprotect`.

Requires of `fexmac`: a watch interface (`fexmac_memory_watch(context, range, flags)` and
a way to hand the embedder each watched write: a callback on the faulting thread, or a
stop) that composes with self-modifying-code protection: the host protection of a page
becomes the guest's need minus code protection minus the watch.

Limits: every caller of `mprotect` must be the embedder's own code. Libraries it does not
control (a graphics driver mapping memory it shares with the GPU, a system framework)
cannot be routed. Watch delivery through a callback on the faulting thread is a signal
handler context unless the library defers it (stop the guest, call back in ordinary
context, resume), which costs a run exit per first write.

### B. `fexmac` offers "I changed this range" notifications, cheap enough for a write-watch

The embedder keeps calling `mprotect` itself and tells the library what it did, with
calls that are async-signal-safe so a write-watch handler can make them:

- `fexmac_memory_foreign_protect(context, address, size, host_prot)`: the embedder has
  set (or is about to set) this host protection on its own account. The library records
  an embedder limit per 16K host page (one byte, lock-free, like its existing tables),
  computes the host protection as the guest's need, minus code protection, intersected
  with the embedder's limit, and from then on: a fault on such a page whose access the
  embedder's limit forbids is NOT claimed, even from translated code: it is passed to the
  chained handler (way 1) or `fexmac_handle_fault` returns 0 (way 2). If the embedder's
  handler lifts its limit (by calling this again, then `mprotect`) and returns, the
  faulting host instruction runs again and the guest instruction carries on from where it
  was (the host state is untouched, so nothing is rolled back or repeated; this is how a
  chained handler that returns is treated today, `chained-retry`). When the library itself needs to change the protection
  (code protection on or off), it applies the embedder's limit too, so it never removes
  a watch.
- `fexmac_memory_changed(context, address, size)`: the bytes or the mapping of this range
  changed behind the library (new code mapped, code rewritten, memory replaced). The
  library cannot discard translations in a signal handler (that takes the invalidation
  lock), so this marks the range stale (an atomic per-host-page bit) and asks every
  running guest thread to resync (the interrupt fault page, as `fexmac_thread_request_stop`
  does; async-signal-safe). Each thread discards the stale ranges under the lock at its
  next block entry, back-edge, system call or run start, before it looks code up again.
  From ordinary code the call can discard at once (as `fexmac_invalidate`).
- The guest-memory-fault description stays as now for faults the library does claim.

Requires of `fexmac`: the embedder-limit table and its use in every protection change and
in the fault classification; the stale-range bits and their handling at resync points;
two async-signal-safe entry points; a test of a write-watch over translated code
(dirty-bit set, write completed exactly, watch kept across self-modifying-code
protection), of a code replacement announced from a signal handler while another thread
loops in the old code, and of a GPU-shared buffer.

Cost: the notification itself is a few atomic stores; the embedder's `mprotect` (about
1 µs) dominates, as it does today. Translated code is unchanged.

### C. `fexmac` tolerates foreign changes by re-deriving state at fault time

At each fault in translated code on registered memory, the library asks the kernel for
the page's real protection (`mach_vm_region`) and compares it with what it set. A
protection lower than its own is foreign: pass the fault on.

Requires of `fexmac`: a kernel query per fault (system calls in a signal handler; several
µs each, paid on every guest page fault and every code write), and a rule for what the
library's own later protection changes do to a foreign one (it cannot tell a foreign
change it overwrote from one it never saw).

Limits: it only fixes fault claiming. Stale code does not fault: code rewritten, unmapped
or replaced behind the library keeps running (the first five rows of the table above), so
C still needs A or B for code. A foreign change made while the library is changing the
same page races with it.

### Two gaps in B (found by the independent review), and how B closes them

1. **Two owners of one page's protection.** Under B both the library (code protection on
   or off, in ordinary context under its locks) and the embedder (its limit and its own
   `mprotect`, from a signal handler) set a host page's protection, and the last
   `mprotect` wins: the watch or the code protection can be lost. B therefore needs one
   owner of the actual `mprotect`, with a retry protocol: each host page gets a sequence
   count (in the same lock-free table); the embedder's notification stores its limit and
   bumps the count; whoever applies a protection (the library, or the notification on the
   embedder's behalf: `fexmac_memory_foreign_protect` does the `mprotect` itself instead
   of the embedder) reads the count, computes guest need minus code protection
   intersected with the limit, calls `mprotect`, and reads the count again; if it moved,
   it computes and applies again. Both sides then converge on the intersection, whatever
   the interleaving, and a signal handler never waits for a lock.
2. **"Next safe point" defined.** `fexmac_memory_changed` guarantees that no translation
   made before it is ENTERED by a thread after that thread's next check, not that a
   thread already inside a stale block leaves it at once: it finishes the block. The
   check must be at block entry (as the interrupt fault page is), not only at the
   dispatcher's lookup, because predicted returns (the call/return stack) and linked exits
   go from block to block without the dispatcher. A thread in a host function or a
   blocked system call resyncs when it re-enters guest code. The contract says exactly
   this; the test announces a code change from a signal handler while another thread
   loops through linked blocks and a predicted return.

## Recommendation

**B, with A for what the embedder controls anyway.** Concretely, for round 5:

1. Mapping changes the embedder makes for the guest (its kernel emulation) go through
   `fexmac_memory_map`/`_protect`/`_unmap`, as the header already requires; nothing new.
2. Build `fexmac_memory_foreign_protect` and `fexmac_memory_changed` (async-signal-safe),
   the embedder-limit table with its per-page sequence count (gap 1), the stale-range
   resync at block entry (gap 2) and the unclaimed-fault rule above.
   That makes write-watches work through translated code, keeps them across
   self-modifying-code protection, and lets code replaced by anything (a driver, another
   process) be announced from wherever the embedder learns of it.
3. Fix the `hlt` read regardless: read the byte only if the library's table says the page
   is readable, and word the message by access kind.
4. Do not build C: it costs a kernel query per fault and cannot see stale code.

Why not A alone: it cannot cover memory the embedder does not manage (GPU-shared
buffers, driver mappings), and its write-watch delivery needs a run exit per first
write. Why B is cheap enough: the only new work on any hot path is one table byte read
in the fault classification, which already reads two; translated code is unchanged.

What stays the embedder's duty under B: announce every change it makes or learns of
(the library cannot see an unannounced one), call `fexmac_memory_changed` for aliases of
code (as today for `fexmac_invalidate`), and keep its watch handler from faulting.

## Fault handlers chained three deep

Tested today in both arrangements (`g0-handlers-chained-three-*`): an embedder handler
installed before the library and one installed after (chaining to what it replaced), and
the host owning the signals with `fexmac_handle_fault` first over an older handler. Host
faults reach their owners outside guest code and inside host functions, and guest faults
are the library's. Under B the same tests gain a third kind of fault: a guest write to a
watched page, which must reach the embedder's handler in both arrangements.
