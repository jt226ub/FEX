# Using the runtime

A short guide for a project that wants x86-64 code translated on an Apple silicon Mac
without Rosetta 2. The full reference is `docs/macOS-embedding-interface.md`, and the
header `Source/Embedding/include/fexmac.h` is the authority where the two differ.

## What it is

A library, `fexmac`, with a plain C interface. Your program (the *host*) owns everything
about the guest program: loading it, giving it memory, answering its system calls. The
library does one job: it runs x86-64 code at an address you give it, on ARM64, keeping x86
behaviour (flags, floating point, memory ordering if asked, exact state at faults,
self-modifying code), and tells you when it stops and why.

It is not an emulator, a loader or an operating-system layer. It knows nothing about any
console or any game.

## What you need

- An Apple silicon Mac with Xcode command line tools, CMake and Ninja. **Built for macOS
  26.0 and later; run by the project only on macOS 27 (no machine with macOS 26).** The
  build sets `CMAKE_OSX_DEPLOYMENT_TARGET` to 26.0 unless you give another value, rejects
  any use of a newer interface without an availability check
  (`-Werror=unguarded-availability(-new)`), and `Scripts/macos_check_linkage.sh` fails if a
  binary's minimum is above 26.0. Nothing the port uses today is newer than macOS 26.0.
  `docs/macOS-port-status.md` says on which machines it was tested.
- If your program uses the hardened runtime (anything distributed outside the App Store
  does), the entitlement `com.apple.security.cs.allow-jit`
  (`Data/macOS/jit.entitlements`). No other entitlement is needed.

## Build and link

```
git submodule update --init --depth 1 Source/Common/cpp-optparse External/fmt External/xxhash External/rpmalloc External/range-v3 External/unordered_dense
cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DENABLE_LTO=OFF -DENABLE_CCACHE=OFF
ninja -C build fexmac_bundle
```

That produces `build/Lib/libfexmac_bundle.a`, one self-contained archive. Link it with
`-lc++`; it depends on nothing else beyond the system. A shared library form exists for
programs signed with a Team ID. See "The library and how to link it" in the reference.

## The shape of a host program

1. **Configure and create a context.** `fexmac_config_init`, set options, a system call
   callback and (optionally) a cache directory, then `fexmac_context_create`. One context
   per process.
2. **Install the fault handlers,** once: `fexmac_install_fault_handlers`. Translated code
   takes host faults by design and the library must see them. If your program has its own
   signal handlers, chain to `fexmac_handle_fault` as the reference describes.
3. **Give the guest memory.** Map it yourself at the addresses the guest expects, then
   tell the library with `fexmac_memory_map` (and `fexmac_memory_protect` /
   `fexmac_memory_unmap` when it changes). Guest addresses are host addresses.

   **Where it can go.** Your own process already occupies parts of the address space
   (the program, dyld's shared cache, malloc's regions, thread stacks, the library's
   reserved return page at 0x7ff000000000 by default), and a plain process can already
   have something at a "round" address such as 0x200000000. Below 4GB is never
   available, and macOS keeps about 64GB to 448GB for the GPU. So never `MAP_FIXED` an
   address you have not reserved yourself. Either let the kernel choose
   (`mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0)` for one large guest
   arena, then carve it up), or, for a guest image that must sit at a fixed address, ask
   for it as a hint without `MAP_FIXED` and check that the result is the address asked
   for; if it is not, unmap and fail cleanly (or relocate). On the M6 (macOS 27.2) a walk
   of a plain process's regions (`mach_vm_region`) finds nothing mapped above about
   0x7e00000000 (the dyld shared cache sits from 0x180000000, so 0x200000000 is taken);
   reserving the whole guest layout once at start-up somewhere from 0x100000000000 to
   0x700000000000, checked as above, and mapping inside the reservation with `MAP_FIXED`
   afterwards, avoids the problem. `mach_vm_region` is also the way to find a free range
   at run time. `fexmac_context_return_address` tells you the one page the
   library keeps for itself (`fexmac_config.return_page_address` moves it).

   **Protections are per 16K host page.** Guest pages are 4K; the library refuses a
   protection change it cannot enforce on the 16K host page (`FEXMAC_ERROR_UNSUPPORTED`)
   unless you accept that with `FEXMAC_PROT_ALLOW_UNENFORCED`. For example, a fault
   handler that wants to make one 4K page of a read-only 16K page writable must widen
   the change to the whole host page:

   ```c
   uint64_t page = fault_address & ~0x3FFFull;           /* the 16K host page */
   fexmac_memory_protect(ctx, page, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
   /* or, keeping the other three 4K pages read-only in the library's view only: */
   fexmac_memory_protect(ctx, fault_address & ~0xFFFull, 0x1000,
                         FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_ALLOW_UNENFORCED);
   ```

   **Lay out guest code on 16K host pages of its own** (speed, not correctness). By
   default the library detects self-modifying code by write-protecting translated code
   (`SMCCHECKS mtrack`). Code on a 16K host page that also holds memory the guest may
   write (a 4K-aligned image whose code segment ends in the same host page where its data
   begins, or code registered read-write-execute next to data) cannot be protected
   without catching the data stores too: read-execute code there checks its bytes before
   every instruction, and read-write-execute code moves to byte checks at the first store
   to its host page (with one guest thread or many: one fault, then that page's code is
   checked for as long as the guest may write the page). Byte-checked code runs much
   slower (the port status document has the figures for the benchmark guest). So: load
   images with 16K-aligned segments (relink with `-Wl,-segalign,0x4000`, or place each
   segment on its own 16K pages), register code read-execute where the guest does not
   write it, and keep a guest's own JIT buffers on pages that hold nothing else.
   `fexmac_context_get_counters` reports `blocks_byte_checked` and
   `fexmac_memory_code_write_count` the stores that hit translated code: BOTH zero mean
   the layout costs nothing.
4. **Create a thread** on each host thread that will run guest code:
   `fexmac_thread_create`. Fill a `fexmac_x86_state` (instruction pointer, stack pointer,
   registers, `fs`/`gs` base) and apply it with `fexmac_thread_set_state`.
5. **Run.** `fexmac_thread_run(thread, &stop)` executes guest code until something needs
   you, then returns with `stop.reason`:

   | Reason | Meaning | Usual response |
   |---|---|---|
   | `FEXMAC_STOP_SYSCALL` | the guest executed `syscall` and your callback asked to stop | handle it, set the result, run again |
   | `FEXMAC_STOP_HALT` | the guest executed `hlt` | usually the end |
   | `FEXMAC_STOP_GUEST_FAULT` | the guest faulted; the stop record has the address, kind and x86 exception | deliver it to the guest's own handler, or end |
   | `FEXMAC_STOP_UNSUPPORTED_INSTRUCTION` | an instruction the translator does not handle | report it (see "Reporting problems") |
   | `FEXMAC_STOP_REQUESTED` | another thread called `fexmac_thread_request_stop` | whatever you stopped it for |

   Read and change guest registers between runs with `fexmac_thread_get_state` and
   `fexmac_thread_set_state`.
6. **When guest code changes** outside the guest's own writes (you load or unload a
   module, or patch code), call `fexmac_invalidate` for the range.

   **When you change guest memory yourself** (fexmac 2.4): after your own `mmap`,
   `munmap` or `mprotect` of registered memory, or anything else that changed its bytes
   or mapping behind the library (another library, the GPU, another process), call
   `fexmac_memory_changed(ctx, address, size)`. It is safe from any thread and from a
   signal handler, and returns at once; each guest thread drops translations of the range
   before its next translated block. If you need "no thread runs the old code when I go
   on", follow it with `fexmac_memory_changed_wait(ctx)` (not from a signal handler).

   **Watching writes yourself** (dirty tracking, copy-on-write): do not `mprotect` the
   pages; set a limit and let the library do it, so its own write protection of
   translated code and your watch never undo each other:

   ```c
   fexmac_memory_limit(ctx, page, 0x4000, FEXMAC_PROT_READ);   /* arm: 16K pages */
   ...
   static void on_fault(int sig, siginfo_t* info, void* uc) {  /* installed before */
     uint64_t a = (uint64_t)(uintptr_t)info->si_addr;          /* fexmac's handlers */
     if (is_watched(a)) {
       mark_dirty(a);
       fexmac_memory_limit(ctx, a & ~0x3FFFull, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
       return;                                                 /* the write completes */
     }
     /* not yours: chain to what was installed before you */
   }
   ```

   Every guest write to a watched page reaches that handler once per arming, whatever the
   instruction (a vector store, `rep stos`, an atomic, a push), with `si_addr` inside the
   watched page; your own native writes fault the same way. If you own the signals,
   `fexmac_handle_fault` returns 0 for such a write (and if you own the signals, call
   `fexmac_handle_fault` first for EVERY SIGBUS and SIGSEGV: the translator's reads of
   guest code that a no-access limit catches are the library's to undo).
   `FEXMAC_PROT_NONE` watches reads too; `fexmac_fault_access(sig, info, uc)` says whether
   the guest instruction reads or writes. Writes the library makes for the guest
   (`fexmac_thread_call`'s arguments on a watched stack) reach the handler the same way.
   Limit only memory you registered (`INVALID_ARGUMENT` otherwise). If you replace the
   memory under a limit (munmap and mmap at the same address), announce it with
   `fexmac_memory_changed` and the limit is applied to the new mapping. If you suspend
   guest threads (a profiler, a stop-the-world collector), do not set limits until you
   resume them: a limit call waits for a protection change the suspended thread was in
   the middle of. If you forget to announce a change, the old translations may keep running, and a guest
   access the host now refuses stops the thread as a guest fault with
   `FEXMAC_FAULT_HOST_REFUSED` in `stop.reserved` (not the guest's own fault: fix the
   mapping and run again, or deliver it). Details: the reference, "Guest memory changed
   outside the library".
7. **Tear down:** destroy threads, then the context.

Calling a native function on the guest's behalf (a reimplemented system library, for
example): register the guest addresses the guest calls (an import stub, a table slot's
target, any address; one call registers a whole table of them,
`fexmac_host_call_add_range`) with your native function. When guest code reaches one, by
`call`, `jmp`, through a table or by running on into it, your function runs on the same
thread with the System V arguments in a record (`rdi`..`r9`, `al`, `xmm0`-`xmm7`, `rsp`
for the stack arguments), returns `rax`, `rdx`, `xmm0`, `xmm1` in it, and the guest
returns as from any call, without leaving `fexmac_thread_run` (about 35 ns on a fast
core). Your function runs in the host's floating-point mode. From it you may call a
guest function back on the same thread (`fexmac_thread_call`: a comparator, a callback),
which may itself call native functions, up to 64 levels deep. `fexmac_thread_call` is
also how you start a guest function from your own code, on any host thread, including
one that never ran guest code: create a `fexmac_thread`, set `rsp`, call. Do not
`longjmp` or throw across the boundary. The library catches a C++ exception and notices
a host `longjmp` out of a host function (`FEXMAC_STOP_HOST_UNWOUND`), and it detects most
guest `longjmp`s out of a nested call (`FEXMAC_STOP_GUEST_UNWOUND`, after which you can
let the jump complete); the header lists the guest cases it cannot see, which pile up
nested calls until `FEXMAC_ERROR_TOO_DEEP`.
Details: the reference, "Host calls and guest calls".

## Choices you have to make

- **Memory ordering.** x86 guarantees an ordering of memory operations between threads
  that ARM does not. The library emulates it in software. Scalar ordering is cheap; full
  ordering (vectors and string instructions too) costs real time. See the options
  section of the reference and `docs/macOS-benchmarks.md` for measured figures before
  choosing. If the guest is single-threaded until you start a second thread, the
  `TSODEFERRED` option skips the cost until then.
- **The code cache.** Set `code_cache_enabled` so translations are saved and the next
  launch does not repeat them. Read the trust rules in the header first: a cache file is
  code that will run. A cache is used by the program that made it; for a helper program
  that prepares the cache for another (pre-translation), give both the same
  `cache_build_identity` (2.2) and check with `fexmac_context_cache_identity` that they
  report the same bucket. Both must be linked with the same library build.
- **How many CPUs the guest sees.** The host's active count by default; a fixed count with
  `guest_cpu_count` (2.2) when the guest expects one (a console's core count). Each
  `fexmac_thread` gets its own CPU number for the APIC ids, `rdtscp` and `rdpid`.
- **Options.** Only options whose effect on macOS has been checked are accepted; any
  other name is refused. `fexmac_option_known` tells you.

## Limits you must design around

- **No guest memory below 4GB.** macOS reserves it in every 64-bit process. 32-bit guest
  code cannot run.
- **16K pages.** Guest software assumes 4K. Protection finer than 16K cannot always be
  enforced; the library tells you when it cannot (`FEXMAC_DONE_UNENFORCED`).
- **Self-modifying code and layout decide the speed.** Full speed: guest segments aligned
  to 16K, code registered read-execute where the guest does not write it, and no guest
  store to a 16K page while it holds translated code. A guest that writes a page that
  holds code (a JIT keeping its code read-write-execute, a self-relocating image, code and
  data sharing a page) gets that page's code checked byte by byte from then on, 1.4 to 6
  times slower, for as long as the guest may write the page; it gets full speed back when
  it makes the page non-writable. A guest that drops execute permission while it rewrites
  code (read-write, then read-execute) pays nothing. `fexmac_translation_counters.
  blocks_byte_checked` and `fexmac_memory_code_write_count` tell you which case you are in.
- **Your fault handler for a limit must not change the signal context,** and leaving it
  with `siglongjmp` loses the guest thread for good (`fexmac.h`, "Guest accesses the limit
  refuses"). With way 2, offer every fault to `fexmac_handle_fault` before taking a lock.
- **One context per process.**
- **Floating-point mode.** Your callbacks and host functions run in your own
  floating-point mode (FPCR and the sticky FPSR flags), never the guest's. A handler you
  install for an asynchronous signal (a timer, a profiler) can interrupt guest code and
  then runs in the guest's mode: if it does floating-point work, call
  `fexmac_host_fp_mode_enter` first and `fexmac_host_fp_mode_leave` before it returns
  (async-signal-safe; both do nothing when the signal did not interrupt guest code).
- **Messages.** Without a log callback (`fexmac_config.log`) the core's messages,
  informational ones included, go to standard error. To silence them, or to route them,
  give a callback and drop the levels you do not want (`FEXMAC_LOG_INFO`,
  `FEXMAC_LOG_DEBUG`).
- **Host-call points are translated at every launch.** A point's own small translation is
  never stored in the code cache, so a program whose guest reaches many imports makes
  those translations again in every process: measured, 40,000 points (one range) each
  reached once cost 38 to 47 ms and 40,001 translations on the M6 (about 1 µs a point,
  load average 3). Pre-translation, as designed, does not cover them either; making them
  cacheable (relocating the per-point record the translation refers to) is possible
  later. The code around the points is cached as usual.
- **fork.** Call `fexmac_before_fork` / `fexmac_after_fork` around it (the reference says
  why); threads created before the fork must not run in the child.
- **Apple silicon and macOS only.**

The current list, with what has and has not been shown on real hardware, is in
`docs/macOS-port-status.md` ("Known limits", "Open items"). Read it before relying on a
behaviour.

## Reporting problems

Say which machine, macOS version and library version (`fexmac_version`), the options in
use, the stop record if there is one, and the smallest guest code that shows it. Do not
attach game files, firmware or keys, or more guest code than the few instructions
involved. `CONTRIBUTING.md` says how a report becomes a test.

Crash reports from the runtime are planned to be sent automatically by default, with a
switch to turn them off. That is not built yet; `docs/macOS-maintenance-automation.md`
describes it.
