/* SPDX-License-Identifier: MIT */
/*
 * fexmac: the C interface for programs that embed the FEX x86-64 translator core on
 * macOS (Apple silicon).
 *
 * The core translates and runs x86-64 code. The embedder loads the guest program, maps
 * its memory (guest addresses are host addresses), answers its system calls and decides
 * what to do when it stops. This interface hides the core's C++ types behind opaque
 * handles; it uses only C types and <signal.h>, and works from C and C++.
 *
 * See docs/macOS-embedding-interface.md for the duties the library takes over from the
 * embedder, the signal-handling contract and what is not covered yet.
 *
 * Threading: a context is shared by all threads. A fexmac_thread is one guest thread. It
 * may be run on any host thread, but by one host thread at a time. All functions may be
 * called from any host thread at the same time; each one checks its handles against
 * tables of live handles under a lock before using them, so a handle that was destroyed
 * gives FEXMAC_ERROR_INVALID_HANDLE (as long as its memory has not been reused for a new
 * handle of the same kind) and a destroy that races with a use is either refused
 * (FEXMAC_ERROR_BUSY) or happens wholly before it.
 *
 * Memory ordering: with the options TSOENABLED, VECTORTSOENABLED and MEMCPYSETTSOENABLED
 * the core emulates x86 ordering between guest threads, stack accesses included (memory
 * operands with RSP as base, and push, pop, call, ret, enter and leave: under TSOENABLED,
 * vector ones under VECTORTSOENABLED; since round 4, unlike upstream FEX). Non-temporal
 * stores (movnti, movntdq, ...) stay plain, as x86 orders them only weakly.
 * docs/macOS-port-status.md, "Known limits".
 *
 * Process-wide state: the core's configuration, its log hooks and the fault handlers are
 * process-wide, so at most one context exists at a time.
 *
 * Structures the caller allocates (fexmac_config, fexmac_x86_state, fexmac_stop) start
 * with struct_size, which the caller sets with the *_init functions (or to sizeof of the
 * structure as this header declares it). A library accepts only sizes of layouts it
 * knows and reads or writes nothing otherwise (FEXMAC_ERROR_INVALID_ARGUMENT), so an
 * uninitialised structure is refused, not written past. A later minor version that grows
 * a structure keeps accepting the older sizes; a program built against a newer header
 * than the library it runs with gets FEXMAC_ERROR_INVALID_ARGUMENT for a structure that
 * grew, so check fexmac_version() first.
 *
 * Versions: a program must refuse to run if fexmac_version() >> 16 differs from
 * FEXMAC_VERSION_MAJOR, and should check that the minor part is at least the one it was
 * built with. 2.0 is the first version with struct_size fields; nothing built against the
 * 1.x headers of the development branch is compatible with it. 2.1 adds
 * fexmac_context_mark_memory_shared and fexmac_context_ordering_deferred (option
 * TSODEFERRED); no structure changed. 2.2 grows fexmac_config (guest_cpu_count,
 * cache_build_identity) and adds fexmac_context_cache_identity; a 2.1 fexmac_config (72
 * bytes) is still accepted and means the defaults for the new fields. 2.3 adds host-call
 * points, guest calls and nesting ("Host calls and guest calls"): new functions and
 * structures, a field of fexmac_config (return_page_address; a 2.2 config is still
 * accepted), the result FEXMAC_ERROR_TOO_DEEP and stop reasons 6 to 9, which can only
 * happen once the embedder registers host-call points or makes guest calls (then also
 * from fexmac_thread_run). 2.4 adds fexmac_memory_changed, fexmac_memory_changed_wait and
 * fexmac_memory_limit ("Guest memory changed outside the library") and the flag
 * FEXMAC_FAULT_HOST_REFUSED in fexmac_stop.reserved of a guest fault; no structure
 * changed.
 */
#ifndef FEXMAC_H
#define FEXMAC_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__)
#define FEXMAC_EXPORT __attribute__((visibility("default")))
#else
#define FEXMAC_EXPORT
#endif

/* Version of this header. fexmac_version() returns the version the library was built
 * with; see "Versions" above. */
#define FEXMAC_VERSION_MAJOR 2
#define FEXMAC_VERSION_MINOR 4
#define FEXMAC_VERSION ((FEXMAC_VERSION_MAJOR << 16) | FEXMAC_VERSION_MINOR)

typedef struct fexmac_context fexmac_context;
typedef struct fexmac_thread fexmac_thread;

typedef enum fexmac_result {
  FEXMAC_OK = 0,
  /* A required pointer was NULL, or a struct_size is not a size this library knows. */
  FEXMAC_ERROR_INVALID_ARGUMENT = 1,
  /* The handle is not a live context or thread (never created, or already destroyed). */
  FEXMAC_ERROR_INVALID_HANDLE = 2,
  /* An option is not one the library supports, or its value is not valid for it. */
  FEXMAC_ERROR_BAD_CONFIG = 3,
  /* The object is in use: a context already exists, a context still has threads or a
   * call in progress, or a thread is running. */
  FEXMAC_ERROR_BUSY = 4,
  /* The core could not be initialised. */
  FEXMAC_ERROR_INIT_FAILED = 5,
  FEXMAC_ERROR_OUT_OF_MEMORY = 6,
  /* The request needs something this library version or this context does not provide
   * (for example flushing the code cache of a context that has none). */
  FEXMAC_ERROR_UNSUPPORTED = 7,
  /* The core returned without a recorded stop reason. Indicates a bug in the library. */
  FEXMAC_ERROR_INTERNAL = 8,
  /* Not an error: fexmac_memory_unmap did what was asked, but the unmapped 4K guest pages
   * share a 16K host page with guest pages still mapped and accessible, so the guest can
   * still read (and maybe write) them without a fault (see "Granularity"). */
  FEXMAC_DONE_UNENFORCED = 9,
  /* 2.3: fexmac_thread_call would nest guest calls deeper than FEXMAC_CALL_DEPTH_LIMIT. */
  FEXMAC_ERROR_TOO_DEEP = 10,
} fexmac_result;

/* A short English description of a result, never NULL. */
FEXMAC_EXPORT const char* fexmac_result_string(fexmac_result result);

FEXMAC_EXPORT uint32_t fexmac_version(void);

/* ---------------------------------------------------------------------------------
 * Configuration
 * --------------------------------------------------------------------------------- */

/* One core option. The library accepts a fixed list of options whose effect on macOS it
 * has checked (see docs/macOS-embedding-interface.md, "Options"); any other name is
 * refused. A name is the core's environment-variable name without "FEX_" (MULTIBLOCK)
 * or its configuration-file name (Multiblock). Values: booleans are 0 or 1; numbers are
 * decimal, or hexadecimal with 0x (a leading 0 is not octal: it is refused); named values
 * as listed for each option. Later entries override earlier ones. */
typedef struct fexmac_option {
  const char* name;
  const char* value;
} fexmac_option;

/* What the system call callback wants to happen next. */
typedef enum fexmac_syscall_action {
  /* Continue after the system call instruction, with any guest state the callback set
   * (typically rax, the return value). */
  FEXMAC_SYSCALL_RESUME = 0,
  /* Leave fexmac_thread_run, which returns FEXMAC_STOP_SYSCALL. rip points after the
   * system call instruction, so running again continues the program. */
  FEXMAC_SYSCALL_STOP = 1,
  /* Execute the system call instruction again, at once, with the guest state the
   * callback set: rip is moved back to the instruction (as a kernel does to restart an
   * interrupted call). */
  FEXMAC_SYSCALL_RESTART = 2,
} fexmac_syscall_action;

/* Called on the guest thread's host thread when guest code executes `syscall`. The
 * guest registers are in the thread's state: read them with fexmac_thread_get_state and
 * set the result with fexmac_thread_set_state. rip is already past the instruction.
 *
 * The callback may: read and write this thread's state; create threads (for a guest
 * `clone`) and set their state; destroy other threads that are not running; invalidate;
 * call fexmac_cpuid. It may not run any thread (that would nest a second dispatcher on
 * this host stack) and may not destroy its own thread; both return FEXMAC_ERROR_BUSY.
 * It runs in the host's floating-point mode (see fexmac_thread_run); a set_state that
 * changes MXCSR applies when the guest resumes. */
typedef fexmac_syscall_action (*fexmac_syscall_fn)(fexmac_thread* thread, void* user_data);

typedef enum fexmac_log_level {
  FEXMAC_LOG_ASSERT = 1,
  FEXMAC_LOG_ERROR = 2,
  FEXMAC_LOG_DEBUG = 3,
  FEXMAC_LOG_INFO = 4,
} fexmac_log_level;

/* Receives the core's log messages. May be called on any host thread, never from inside
 * a signal handler: a message the core produces while the library handles a fault is
 * written to standard error with write(2) instead. It must not call fexmac: the core can
 * log while the library holds its locks, so such calls are refused (FEXMAC_ERROR_BUSY;
 * NULL or no effect for the functions without a result). It runs in the host's
 * floating-point mode, also when the core logs while translating for a running guest
 * thread (see fexmac_thread_run). */
typedef void (*fexmac_log_fn)(fexmac_log_level level, const char* message, void* user_data);

typedef struct fexmac_config {
  /* sizeof(fexmac_config). Set by fexmac_config_init. */
  uint32_t struct_size;
  uint32_t reserved;

  const fexmac_option* options;
  size_t option_count;

  /* NULL: every system call stops fexmac_thread_run with FEXMAC_STOP_SYSCALL. */
  fexmac_syscall_fn syscall;
  void* syscall_user_data;

  /* NULL: messages go to standard error. */
  fexmac_log_fn log;
  void* log_user_data;

  /* Cached translations (the on-disk code cache; docs/macOS-code-cache-design.md).
   * code_cache_enabled 1: translations are looked up in, and saved to, the directory
   * code_cache_directory (NULL: ~/Library/Caches/fex-emu/DiskCache). 0: no cache, and
   * code_cache_directory must be NULL. Other values are refused (FEXMAC_ERROR_BAD_CONFIG).
   *
   * The directory must be owned by this user and writable by nobody else (no group or
   * other write bit, no ACL entry granting write); the library creates it 0700 if it is
   * missing and never changes an existing one. Whatever goes wrong with the cache, the
   * context is still created and runs: fexmac_context_get_counters says what the cache is
   * doing (see fexmac_cache_state). A cache file that may not be trusted is removed and
   * started again (counted in untrusted_files_replaced). A cache file is code that will
   * run: anything running as this user can write it, and the library's integrity checks
   * do not stop that.
   *
   * Size: each cache file is limited to DISKCACHEMAXFILESIZE bytes (default 256MB, set by
   * the library). When the current file is full a new generation starts; the previous one
   * is still read and older ones are deleted. Every process reads the whole index of the
   * generations it uses when it starts (about 40% of the cache file for small blocks),
   * which is what the default bounds.
   *
   * With the cache on, register the guest's memory with fexmac_memory_map: cached code
   * is matched against the guest bytes of executable registered pages only.
   *
   * The core's own options for this (DISKCACHE, DISKCACHEPATH) are refused; these fields
   * are the interface. DISKCACHEMAXFILESIZE and DISKCACHEVALIDATION are accepted options. */
  const char* code_cache_directory;
  uint32_t code_cache_enabled;
  uint32_t reserved2;

  /* 2.2. The number of logical CPUs the guest is told it has (CPUID leaves 1, 4, 0xB,
   * 0x1F and 0x80000008: one package, one thread per core). 0: the host's active logical
   * CPU count (sysctl hw.activecpu, at most 64). Otherwise 1 to 64 (FEXMAC_ERROR_BAD_CONFIG
   * outside that). Each guest thread is given a logical CPU number in [0, count) when it is
   * created: the lowest one no other live thread of the context has, or, when every number
   * is taken, the next one in turn (so threads share numbers only when there are more
   * threads than CPUs). It stays the thread's for its life and is what the guest reads as
   * the APIC id (leaf 1 EBX[31:24]), the x2APIC id (leaves 0xB and 0x1F EDX), TSC_AUX
   * (rdtscp) and rdpid. It is not the host CPU the thread runs on. */
  uint32_t guest_cpu_count;
  uint32_t reserved3;

  /* 2.2. The code cache's bucket (which cache files a context uses) is keyed by the
   * translator's own build and by the program. The translator's build: with the
   * standalone archive (libfexmac_bundle.a), a hash of the archive made when it is built
   * (it differs between checkouts and build paths: two programs share only when they
   * link the very same archive file); otherwise the LC_UUID of the image the core is in
   * (the dylib, or an embedder's own dylib the core is linked into). The program: the
   * LC_UUID of the image the core is in. So by default a cache made by one program is
   * not used by another, even with the same library.
   *
   * cache_build_identity (cache_build_identity_size bytes, 1 to 256, any content) takes
   * the place of the program's identity only (never of the translator's): programs linked with the same library build that
   * give the same identity share one cache, deliberately (a pre-translation helper and
   * the program it prepares). The translator's build stays in the key whatever is given:
   * another build of the library never uses the cache. NULL with size 0: the default.
   * Only with the cache on (FEXMAC_ERROR_BAD_CONFIG otherwise, or for a size out of
   * range); FEXMAC_ERROR_UNSUPPORTED if nothing identifies the translator's build apart
   * from the program (the core linked into it without the standalone archive's build
   * step, as in-tree tools are).
   *
   * TRUST. The identity is a name, not a secret or a signature. A cache file is code that
   * will run in this process: any program running as this user that gives the same
   * identity with the same library build writes cache files this program will run, as
   * any program running as this user can write the cache files in any case (see
   * code_cache_directory). Share an identity only between programs that are equally
   * trusted. fexmac_context_cache_identity reports the bucket a context uses. */
  const void* cache_build_identity;
  size_t cache_build_identity_size;

  /* 2.3. Where the library reserves the 16K page whose first address is the return
   * address of guest calls (fexmac_thread_call): an address the guest never uses as
   * memory. It is mapped inaccessible and is not guest memory: fexmac_memory_map, _protect
   * and _unmap over it are refused (FEXMAC_ERROR_BUSY), and so is a host-call point in it.
   * 0: the library chooses, near the top of the 47-bit range (0x7ff000000000 if free,
   * else wherever the kernel puts it). Otherwise a 16K-aligned address from 4GB to the
   * last 16K page macOS lets a process map (MACH_VM_MAX_ADDRESS - 16K: 0x7ffffdffc000 on
   * Apple silicon; FEXMAC_ERROR_BAD_CONFIG outside that) where nothing is mapped
   * (FEXMAC_ERROR_BUSY if something is: it is never mapped over). The embedder must not
   * map anything there itself while the context exists (the library cannot stop a
   * MAP_FIXED). fexmac_context_return_address reports it. A 2.2 config (96 bytes) or 2.1
   * (72) is accepted and means 0. */
  uint64_t return_page_address;
} fexmac_config;

/* Fills a config with defaults: no options, no callbacks. */
FEXMAC_EXPORT void fexmac_config_init(fexmac_config* config);

/* 1 if `name` is an option fexmac_context_create accepts, 0 otherwise. */
FEXMAC_EXPORT int fexmac_option_known(const char* name);

/* ---------------------------------------------------------------------------------
 * Context
 * --------------------------------------------------------------------------------- */

/* Creates the translator context: applies the options, detects host features, emits
 * the dispatcher and prepares the shared descriptor table. 64-bit guests only. On
 * failure nothing process-wide is left changed (log hooks included). */
FEXMAC_EXPORT fexmac_result fexmac_context_create(const fexmac_config* config, fexmac_context** out_context);

/* Destroys a context with no threads left and no call in progress on another host
 * thread (FEXMAC_ERROR_BUSY otherwise). Registered guest memory is left with the host
 * protection its registration gives it (see "Granularity"): the library's own changes
 * (write protection of translated code, an open FEXMAC_WRITE_FORCE window) are undone,
 * on pages that are still the memory the library changed. The rule is: report an unmap
 * with fexmac_memory_unmap BEFORE munmap. After an munmap the library was not told about,
 * destroy may change the protection of whatever is mapped there now (it can make it
 * writable): it compares the mapping's VM object with the one it protected, as a best
 * effort only, since the kernel reuses object ids (the final review of round 4 saw a new
 * mapping made writable 3 to 5 times in 20). */
FEXMAC_EXPORT fexmac_result fexmac_context_destroy(fexmac_context* context);

/* Runs the guest CPUID instruction as the guest would see it. out: eax, ebx, ecx, edx.
 * Called from a system call callback, the per-thread values (the APIC ids) are those of
 * the thread whose callback it is; elsewhere those of logical CPU 0. */
FEXMAC_EXPORT fexmac_result fexmac_cpuid(fexmac_context* context, uint32_t function, uint32_t leaf, uint32_t out[4]);

/* Discards translations of guest code in [address, address + size). Call it after
 * guest code is changed or unmapped from outside guest execution (for example by a
 * loader). Safe from any host thread, including from a system call callback. Takes the
 * core's code invalidation lock and applies to every thread of the context. On a host
 * thread that is not running guest code, asynchronous signals are blocked while the lock
 * is held; SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP and SIGSYS are never blocked. */
FEXMAC_EXPORT fexmac_result fexmac_invalidate(fexmac_context* context, uint64_t address, uint64_t size);

/* ---------------------------------------------------------------------------------
 * The code cache
 *
 * Which guest memory is code comes from the guest memory map (fexmac_memory_map with
 * FEXMAC_PROT_EXEC, below): with the cache on, cached code is matched against the guest
 * bytes of executable registered pages only. (The 2.x development branch had
 * fexmac_add_code_range / fexmac_remove_code_range for this; they are replaced by the
 * memory map, which is the one registry of guest memory.)
 * --------------------------------------------------------------------------------- */

typedef enum fexmac_cache_state {
  /* code_cache_enabled was 0. */
  FEXMAC_CACHE_OFF = 0,
  /* Translations are loaded from and saved to the directory. Saving can still stop for
   * the rest of the run (another process kept the database locked past the wait, or it
   * could not grow): cache_entries_dropped counts what was not saved. */
  FEXMAC_CACHE_ACTIVE = 1,
  /* Loaded but not saved: the child of a fork, or a database that another process with a
   * larger size limit filled past this process's limit (it is used, never emptied). */
  FEXMAC_CACHE_READ_ONLY = 2,
  /* Not used because it may not be trusted: the directory (or the bucket directory in
   * it) is not owned by this user, can be written by others (mode or ACL), or is a
   * symbolic link. The reason is logged. */
  FEXMAC_CACHE_UNTRUSTED = 3,
  /* Not used for another reason: the database stayed locked by another process when it
   * was opened, the directory cannot be created or written (read-only, no space, I/O
   * error), or the core's build cannot be identified. The reason is logged. */
  FEXMAC_CACHE_UNAVAILABLE = 4,
} fexmac_cache_state;

typedef struct fexmac_translation_counters {
  /* sizeof(fexmac_translation_counters). Set by fexmac_translation_counters_init. */
  uint32_t struct_size;
  fexmac_cache_state cache_state;
  /* Since the context was created: */
  uint64_t blocks_compiled;        /* blocks the translator compiled */
  uint64_t blocks_loaded;          /* blocks copied from the code cache instead */
  uint64_t cache_entries_rejected; /* cache entries that failed a check and were ignored */
  uint64_t cache_entries_queued;   /* compiled blocks handed to the cache writer */
  uint64_t cache_entries_dropped;  /* queued entries that were not saved */
  uint32_t untrusted_files_replaced; /* untrusted cache files removed and started again */
  uint32_t damaged_databases_reset;  /* damaged databases emptied and started again */
  /* 2.4: compiled translations that check their guest bytes before instructions (self-
   * modifying-code detection by bytes: SMCCHECKS full, code on a 16K host page it shares
   * with guest-writable memory, or a guest-writable page that was written while it held
   * translated code). Each costs 1.4 to 6 times as much to run (what SMCCHECKS full
   * costs: a check per instruction). Zero here AND zero from
   * fexmac_memory_code_write_count mean the guest's layout costs nothing for
   * self-modifying-code detection. A caller built against an older fexmac.h passes the
   * older size and does not get it. */
  uint64_t blocks_byte_checked;
} fexmac_translation_counters;

/* Sets struct_size and zeroes the rest. */
FEXMAC_EXPORT void fexmac_translation_counters_init(fexmac_translation_counters* counters);

FEXMAC_EXPORT fexmac_result fexmac_context_get_counters(fexmac_context* context, fexmac_translation_counters* counters);

/* 2.2. The identity of the code cache bucket the context uses, as text (letters, digits
 * and '-', NUL-terminated, shorter than FEXMAC_CACHE_IDENTITY_SIZE): two contexts with the
 * same identity read and write the same cache files (same library build, same program or
 * same cache_build_identity, same host CPU model and features, same code-affecting
 * options). It names the bucket only: it does not say whether the cache is trusted or
 * active (see fexmac_context_get_counters). FEXMAC_ERROR_UNSUPPORTED if the cache is off
 * or the build could not be identified; FEXMAC_ERROR_INVALID_ARGUMENT for a NULL buffer
 * or one shorter than FEXMAC_CACHE_IDENTITY_SIZE. */
#define FEXMAC_CACHE_IDENTITY_SIZE 64
FEXMAC_EXPORT fexmac_result fexmac_context_cache_identity(fexmac_context* context, char* buffer, size_t size);

/* Waits until every translation queued for the code cache is written (or dropped), then
 * flushes the cache files to stable storage. Call it before the process exits:
 * translations still queued then are lost (never half-written). Waits for another
 * process's lock at most once per process (about 5 s); after that, entries are dropped.
 * FEXMAC_ERROR_UNSUPPORTED if the context does not save translations (cache off,
 * untrusted, unavailable or read-only, including in a child after fork()). */
FEXMAC_EXPORT fexmac_result fexmac_context_flush_cache(fexmac_context* context);

/* fork() with a context: call fexmac_before_fork just before fork() and
 * fexmac_after_fork in both processes just after it (child = 1 in the child). No other
 * fexmac call may run meanwhile on another host thread, and no guest thread may be
 * running. In the child only the forking host thread exists: threads created before the
 * fork must not be run there (destroy them or leave them), new ones may be created and
 * run. The child keeps loading from the code cache but saves nothing (it shares the
 * parent's open cache files); its cache state is FEXMAC_CACHE_READ_ONLY. The cache also
 * notices a fork made without these calls and turns read-only in the child, but the
 * library's own locks are only safe with them. A fork child's thread sometimes starts
 * with JIT memory not executable (macOS; round 4): the library sets it executable in
 * every child from a pthread_atfork handler and in fexmac_after_fork. A child made with
 * the raw fork system call (syscall(SYS_fork)), which skips pthread_atfork, must call
 * fexmac_after_fork (or pthread_jit_write_protect_np(1)) before running guest code. */
FEXMAC_EXPORT fexmac_result fexmac_before_fork(fexmac_context* context);
FEXMAC_EXPORT fexmac_result fexmac_after_fork(fexmac_context* context, int child);

/* Memory-ordering emulation deferred while single-threaded (option TSODEFERRED=1;
 * default 0, ordering always as configured). x86 ordering can only be observed by a
 * second agent touching the same memory at the same time. With the option, a context
 * translates WITHOUT ordering emulation while it has at most one live guest thread, and
 * switches ordering on for good, discarding every translation, when a second
 * fexmac_thread is created in it or fexmac_context_mark_memory_shared is called. A guest
 * thread still running code made without ordering at the switch is brought to a point
 * where it looks its code up anew (its next block entry, loop back-edge, system call or
 * the end of its run) before any guest thread starts running guest code
 * (fexmac_thread_run waits for that), so no access made without ordering can follow the
 * first instruction of another guest thread. It never switches back, even when threads
 * are destroyed. One fexmac_thread run on several host threads in turn is one guest
 * thread.
 *
 * THE EMBEDDER'S DUTY: the library sees only fexmac threads. Any other agent that reads
 * or writes guest memory while a guest thread runs breaks the single-thread assumption
 * silently: the embedder's own host threads (an audio, GPU or I/O thread reading or
 * writing guest buffers natively), a device, or another process sharing the memory
 * (MAP_SHARED, shared memory objects). Call fexmac_context_mark_memory_shared before such
 * an agent can touch the memory. It returns once ordering is on and no guest thread can
 * run code made without it; it may be called from a system call callback. From the log
 * callback, and from a signal handler on a host thread that is running a guest thread
 * (outside its callback), it returns FEXMAC_ERROR_BUSY; a signal handler on any other
 * host thread must not call it (it takes locks; not detected). fexmac_memory_write_begin
 * and _begin_ex called by a host thread that is not running a guest thread of the
 * context count as declaring memory shared when a guest thread runs while the window is
 * open: the switch is made (with the wait) before the begin returns if one is running,
 * or when a run starts inside the window. A no-op (FEXMAC_OK) if
 * ordering is already on or was never deferred. While a running guest thread is waited
 * for it must reach its next check: within one translated block, one loop iteration or
 * 64 elements of a `rep` instruction (as for fexmac_thread_request_stop). A thread whose
 * host thread the embedder has suspended is waited for until it is resumed.
 *
 * What it helps: single-threaded programs, tools, tests, loaders and the single-threaded
 * start of a program, at ordering-off speed until the second thread. What it does not:
 * a program that is multi-threaded from the start (most games) gains nothing. The switch
 * discards every translation (about 2 ms for 10,000 translated blocks, 40 to 50 ms for
 * 100,000, measured under load) and each block is translated again on first use.
 * Details and the argument: docs/macOS-embedding-interface.md, "Ordering deferred while
 * single-threaded". */
FEXMAC_EXPORT fexmac_result fexmac_context_mark_memory_shared(fexmac_context* context);

/* 1 while the context translates without ordering emulation because of TSODEFERRED,
 * 0 otherwise (also for a handle that is not a live context). */
FEXMAC_EXPORT int fexmac_context_ordering_deferred(fexmac_context* context);

/* ---------------------------------------------------------------------------------
 * Threads
 * --------------------------------------------------------------------------------- */

/* Creates a guest thread with the default x86-64 user state (64-bit code segment, all
 * registers zero, rip and rsp zero: set them before running). Allocates its call and
 * return stack and points it at the context's descriptor tables. The context's first
 * code buffer (where translated code goes) is made with its first thread: if that or the
 * call and return stack cannot be allocated, FEXMAC_ERROR_OUT_OF_MEMORY, with the reason
 * logged. Later code buffers are made while translating; failing to make one then stops
 * the process with a core message. */
FEXMAC_EXPORT fexmac_result fexmac_thread_create(fexmac_context* context, fexmac_thread** out_thread);

/* Destroys a thread that is not running. Its translator state, stacks and code are freed;
 * the small handle itself is kept until fexmac_context_destroy, so that a late
 * fexmac_thread_request_stop on it is refused (FEXMAC_ERROR_INVALID_HANDLE) instead of
 * touching freed memory. A context that creates and destroys threads without end grows
 * by one small handle per destroyed thread. */
FEXMAC_EXPORT fexmac_result fexmac_thread_destroy(fexmac_thread* thread);

FEXMAC_EXPORT fexmac_context* fexmac_thread_context(fexmac_thread* thread);
FEXMAC_EXPORT void fexmac_thread_set_user_data(fexmac_thread* thread, void* user_data);
FEXMAC_EXPORT void* fexmac_thread_get_user_data(fexmac_thread* thread);

/* Guest register state. */
typedef struct fexmac_x86_state {
  uint32_t struct_size;
  uint32_t reserved0;
  /* In x86 encoding order: rax rcx rdx rbx rsp rbp rsi rdi r8 ... r15. */
  uint64_t gpr[16];
  uint64_t rip;
  /* RFLAGS as the guest's pushf would see it: the user-mode flags CF PF AF ZF SF TF DF
   * OF NT AC ID, with bit 1 and IF set. On fexmac_thread_set_state only those user-mode
   * flags are taken (what a sigreturn may set); IOPL, RF, VM, VIF, VIP and reserved bits
   * are ignored. */
  uint64_t rflags;
  uint64_t fs_base;
  uint64_t gs_base;
  /* Segment selectors. Setting cs, ds, es or ss also reloads that segment's base from
   * the context's descriptor table (always 0 in 64-bit code); fs and gs bases are set
   * through fs_base and gs_base only. */
  uint16_t cs, ds, es, fs, gs, ss;
  uint16_t reserved1[2];
  uint32_t mxcsr;
  /* The MXCSR bits the guest may set. Reported as 0xFFFF; ignored when set. */
  uint32_t mxcsr_mask;
  uint16_t fcw;
  /* x87 status word: exception flags, condition codes and TOP. */
  uint16_t fsw;
  /* x87 tag word in the abridged (FXSAVE) form: bit i set means register i is valid. */
  uint8_t ftw;
  uint8_t reserved2;
  /* x87 last opcode and data pointer: the core does not track them. Always 0; ignored
   * when set. fip is the last x87 instruction pointer as the core keeps it. */
  uint16_t fop;
  uint64_t fip;
  uint64_t fdp;
  /* x87/MMX registers in physical order (MM0..MM7, not ST(i)); the 80-bit value is in
   * the low 10 bytes of each 16-byte entry. */
  uint64_t mm[8][2];
  /* Low 128 bits of xmm0..xmm15. */
  uint64_t xmm[16][2];
  /* High 128 bits of ymm0..ymm15. Zero, and ignored when set, if guest AVX is off. */
  uint64_t ymm_high[16][2];
} fexmac_x86_state;

/* Sets struct_size and zeroes the rest. */
FEXMAC_EXPORT void fexmac_x86_state_init(fexmac_x86_state* state);

/* Reads the state of a thread that is stopped, or of the thread whose system call
 * callback is running (from that callback). */
FEXMAC_EXPORT fexmac_result fexmac_thread_get_state(fexmac_thread* thread, fexmac_x86_state* state);
FEXMAC_EXPORT fexmac_result fexmac_thread_set_state(fexmac_thread* thread, const fexmac_x86_state* state);

typedef enum fexmac_stop_reason {
  FEXMAC_STOP_NONE = 0,
  /* The system call callback returned FEXMAC_SYSCALL_STOP, or there is no callback.
   * rip points after the `syscall` instruction; instruction_address at it. */
  FEXMAC_STOP_SYSCALL = 1,
  /* The guest executed `hlt`. rip and instruction_address point at the `hlt`. */
  FEXMAC_STOP_HALT = 2,
  /* The guest raised an exception: an invalid instruction (ud2), int3, int n, a
   * privileged instruction and so on, which the core detects itself, or a page fault: a
   * load, store or instruction fetch the guest's memory does not allow (see
   * "Guest memory faults" below). The details are in the stop record. Signal numbers are
   * the host's (<signal.h> on macOS; SIGBUS is 10 here, 7 on Linux). */
  FEXMAC_STOP_GUEST_FAULT = 3,
  /* The translator cannot translate the instruction at instruction_address, although
   * x86 may define it: one FEX does not implement (`int 0x80` in 64-bit mode, `mov` to
   * fs or gs, `o16 iret`, ...) or bytes it cannot decode. A real CPU might run it; this
   * is not the guest's #UD. Filled like an invalid-opcode fault (signal SIGILL, trap 6,
   * si_code 0, fault_address = instruction_address) so a host that only knows
   * GUEST_FAULT can still deliver it as one. Also used, with instruction_address at the
   * block's start and a core message saying why, for a block the translator gives up
   * on because its code keeps overflowing the translator's buffer (an emitter bug). */
  FEXMAC_STOP_UNSUPPORTED_INSTRUCTION = 4,
  /* fexmac_thread_request_stop asked the thread to stop. The guest state is at an
   * instruction boundary (or part-way through a rep cmps/scas/lods, with rcx, rsi and rdi
   * showing the progress made, as x86 leaves them when it interrupts one); rip and
   * instruction_address are where running again continues. */
  FEXMAC_STOP_REQUESTED = 5,
  /* 2.3, "Host calls and guest calls" below. A host function returned
   * FEXMAC_HOST_CALL_STOP: its results are in place and the guest has returned from the
   * host-call point; rip is the return address, instruction_address the point. */
  FEXMAC_STOP_HOST_CALL = 6,
  /* The guest function of fexmac_thread_call returned. Its results are in the
   * fexmac_guest_call record and the thread's state is the one from before the call.
   * instruction_address is the function. */
  FEXMAC_STOP_RETURNED = 7,
  /* Guest code inside a guest call left the call's stack frame without returning (for
   * example a longjmp to a frame of the code that made the host call). Detected at the
   * next host call or system call, before it is made; the state is the guest's there. */
  FEXMAC_STOP_GUEST_UNWOUND = 8,
  /* Host code left a host function by a jump or an exception, skipping guest frames (see
   * "Unwinding"). Nothing ran; the state is the one at the host-call point. */
  FEXMAC_STOP_HOST_UNWOUND = 9,
} fexmac_stop_reason;

/* Access kinds of a guest page fault (fexmac_stop.access). */
#define FEXMAC_ACCESS_READ 1u
#define FEXMAC_ACCESS_WRITE 2u
#define FEXMAC_ACCESS_EXECUTE 4u

/* x86 page-fault error code bits (fexmac_stop.error_code for trap_number 14). */
#define FEXMAC_PF_PRESENT 1u /* the page is mapped with some access: a protection violation */
#define FEXMAC_PF_WRITE 2u
#define FEXMAC_PF_USER 4u
#define FEXMAC_PF_INSTRUCTION 16u

typedef struct fexmac_stop {
  uint32_t struct_size;
  fexmac_stop_reason reason;
  /* The guest address of the instruction that stopped the run (the `syscall`, the `hlt`
   * or the faulting instruction). */
  uint64_t instruction_address;
  /* For FEXMAC_STOP_GUEST_FAULT and FEXMAC_STOP_HALT: */
  int32_t signal;       /* host signal number to deliver (SIGILL, SIGTRAP, SIGSEGV, SIGBUS) */
  uint32_t trap_number; /* x86 exception vector, e.g. 6 for #UD, 3 for #BP, 13 for #GP, 14 for #PF */
  int32_t si_code;
  uint32_t error_code;
  uint64_t fault_address;
  /* For a page fault (trap_number 14): FEXMAC_ACCESS_READ, _WRITE or _EXECUTE. 0 for
   * other stops. */
  uint32_t access;
  /* 0, except for FEXMAC_STOP_GUEST_UNWOUND (2.3): the reason of the stop that revealed
   * the unwinding (0 when it was found at a host call, system call or return); and for
   * FEXMAC_STOP_GUEST_FAULT (2.4): FEXMAC_FAULT_HOST_REFUSED or 0. */
  uint32_t reserved;
} fexmac_stop;

/* Sets struct_size and zeroes the rest. */
FEXMAC_EXPORT void fexmac_stop_init(fexmac_stop* stop);

/* Runs guest code on the calling host thread, from the thread's rip, until it stops.
 * `stop` may be NULL. Returns FEXMAC_ERROR_BUSY if the thread is already running or the
 * call comes from a system call callback. Translated code relies on the fault handlers
 * (see below): install them or forward faults to fexmac_handle_fault before running.
 *
 * After any stop the thread's state is consistent and the host stack is back where
 * fexmac_thread_run started: run again to continue from rip, or set a new state first
 * (for example a signal frame the embedder built for a guest handler).
 *
 * Floating-point mode. Guest code runs with the guest's mode in FPCR (rounding and
 * flush-to-zero from MXCSR, MXCSR.DAZ as FPCR.FIZ; the x87 rounding too with
 * X87REDUCEDPRECISION), from the first block: an MXCSR set with fexmac_thread_set_state is
 * in force at once. Embedder code the library calls (the system call callback, the log
 * callback, a signal handler it chains to) runs with the FPCR this host thread had when it
 * called fexmac_thread_run, and that FPCR is back when fexmac_thread_run returns, however
 * the run ended. The guest's mode is kept for the next run as the guest left it (a
 * get_state / set_state of the unchanged state keeps it). The host's sticky exception
 * flags (FPSR) are kept apart the same way: the callbacks and the code after the run see
 * only the flags the host raised (as of the run's start, plus those raised in earlier
 * callbacks), never the guest's. The guest never sees exception flags at all: MXCSR's
 * status bits (0 to 5) always read as 0 (stmxcsr, fxsave, get_state; an upstream FEX
 * limit), whatever its arithmetic raised. A handler for a signal the library does not
 * handle (SIGPROF, SIGUSR1, ...) interrupting guest code runs in the guest's mode: see
 * fexmac_host_fp_mode_enter. */
FEXMAC_EXPORT fexmac_result fexmac_thread_run(fexmac_thread* thread, fexmac_stop* stop);

/* 2.2. Floating-point mode for an embedder's own signal handler. A handler for a signal
 * the library does not own (SIGPROF, a garbage collector's suspend signal, SIGALRM, ...)
 * that interrupts guest code runs with the guest's FPCR: its rounding and flush modes and
 * the translator's AH and NEP bits, which also change what scalar SIMD instructions do
 * with the other lanes and how FMIN/FMAX treat NaNs. Call fexmac_host_fp_mode_enter
 * first in such a handler and fexmac_host_fp_mode_leave before it returns (or jumps
 * out): in between, FPCR and FPSR are the host's as they were when the interrupted
 * fexmac_thread_run started (or its last callback returned); after leave they are the
 * interrupted code's again. When the signal did not interrupt guest code on this host
 * thread, both do nothing. Async-signal-safe; also usable outside a handler. They nest
 * if each enter has its own save. */
typedef struct fexmac_fp_mode_save {
  uint32_t struct_size; /* sizeof(fexmac_fp_mode_save), set by fexmac_fp_mode_save_init */
  uint32_t active;      /* set by enter: 1 if it changed the mode */
  uint64_t fpcr, fpsr;  /* the interrupted code's, for leave */
} fexmac_fp_mode_save;
FEXMAC_EXPORT void fexmac_fp_mode_save_init(fexmac_fp_mode_save* save);
/* FEXMAC_ERROR_INVALID_ARGUMENT for NULL or an unknown struct_size, else FEXMAC_OK. */
FEXMAC_EXPORT fexmac_result fexmac_host_fp_mode_enter(fexmac_fp_mode_save* save);
FEXMAC_EXPORT fexmac_result fexmac_host_fp_mode_leave(const fexmac_fp_mode_save* save);

/* Asks a thread to stop. May be called from any host thread, including from a signal
 * handler (it is async-signal-safe: an atomic store and an mprotect), and any number of
 * times. The thread must stay alive for the duration of the call (this function takes no
 * lock and cannot check the handle; it returns FEXMAC_ERROR_INVALID_ARGUMENT only for
 * NULL).
 *
 * Every request is answered by one FEXMAC_STOP_REQUESTED stop; requests made before it
 * is delivered are merged into it.
 *  - Running translated code: the thread stops at the next block entry or loop back-edge
 *    (translated code writes the thread's interrupt fault page there, which this call
 *    makes read-only). Within a block code runs straight through, so the wait is at
 *    most one block of up to MAXINST instructions, or one `rep movs`/`rep stos`, which is
 *    a single host loop over rcx elements. A system call callback in progress finishes
 *    first; if it returns RESUME the thread stops at the next block entry.
 *  - Not running, or the run ends for another reason first (a system call stop, a guest
 *    fault): the request stays pending and the next fexmac_thread_run returns
 *    FEXMAC_STOP_REQUESTED at once, before any guest instruction runs. */
FEXMAC_EXPORT fexmac_result fexmac_thread_request_stop(fexmac_thread* thread);

/* ---------------------------------------------------------------------------------
 * Host calls and guest calls (2.3)
 *
 * GUEST CALLS HOST. The embedder registers guest addresses as host-call points. When
 * guest code reaches one by any transfer (a call, a jump, an indirect call or jump
 * through a register or a table, a return, or running on into it from the instruction
 * before), the host function registered for it runs on the same host thread, and then
 * the guest returns as a `ret` there would: rip = the 8 bytes at rsp, rsp + 8. The point
 * is identified by its address only, never by a register. Nothing is read from guest
 * memory at the point: it may be unmapped, non-executable, or hold any bytes (a stub, a
 * table entry), which are never translated while it is registered.
 *
 * What the host function sees (System V AMD64 calling convention, as at the first
 * instruction of a called function): call->args are rdi, rsi, rdx, rcx, r8, r9;
 * call->xmm are the low 128 bits of xmm0..xmm7; call->rax is rax, whose low byte al is
 * the number of vector registers a variadic call used; call->rsp is rsp, so the return
 * address is at call->rsp and the seventh and later integer (and memory-class) arguments
 * start at call->rsp + 8. Guest memory is host memory: read the stack and pointer
 * arguments directly. fexmac_thread_get_state (and set_state) may be called for the full
 * state; rip then reads as the point. The arithmetic flags read from it are unspecified.
 *
 * What the guest sees afterwards (FEXMAC_HOST_CALL_RETURN): rax = call->rax, rdx =
 * call->rdx, the low 128 bits of xmm0 and xmm1 = call->xmm[0] and call->xmm[1]; rip and
 * rsp as after `ret`. rbx, rbp, r12 to r15, the x87 control word, MXCSR and the
 * direction flag are as they were at the point (the host function must not change them
 * with set_state; nested guest calls restore them). rcx, rsi, rdi, r8 to r11, xmm2 to
 * xmm15, the upper halves of the ymm registers and the arithmetic flags are unspecified
 * (this implementation leaves them unchanged unless the host function made guest calls).
 * Values that do not fit these registers are the host function's to handle. A structure
 * returned in memory: the caller passed its address in rdi; the host function writes the
 * structure there and, as the ABI requires, returns that address in rax (call->rax =
 * call->args[0]). x87 (long double) and ymm results: through fexmac_thread_set_state
 * with FEXMAC_HOST_CALL_JUMP. The x87 register stack is left as it was at the point,
 * which the ABI requires to be empty; a host function that set a state with values on it
 * (other than a long double result in st0) leaves the guest whatever it set.
 *
 * fexmac_thread_set_state inside the host function, then RETURN: the state set is kept
 * (rsp included: the return pops from the rsp set) except rip, which the return replaces,
 * and except rax, rdx, xmm0 and xmm1, which come from the record. To continue anywhere
 * else use JUMP. Single-stepping (TF set by the guest): the call that reaches the point
 * traps with rip at the point; the next step makes the whole host call and traps after
 * the return.
 *
 * Order of effects: every guest instruction before the point has completed, and its
 * memory effects are visible to the host function (it is the same thread). What the host
 * function writes to memory is visible to the guest instructions after the return.
 * Towards OTHER threads, while memory-ordering emulation is in effect for the context
 * (TSOENABLED, also once a TSODEFERRED context has switched it on), the boundary is
 * ordered as x86 would order it: the guest's accesses before the point are seen by other
 * threads before the host function's, and the host function's before the guest's after
 * the return; the same holds into and out of a nested guest call, the system call
 * callback, and fexmac_thread_run itself (a barrier at each crossing: an empty host call
 * costs 3 to 7 ns more with them, measured on the M6). What the library cannot do is order the host function's accesses AMONG
 * THEMSELVES: that is the host code's own (ARM's ordering). A host function that shares
 * memory with other threads and needs x86's ordering between two of its own accesses
 * (a seqlock read, a flag then data) must use acquire loads and release stores (C11
 * atomics) itself. Without ordering emulation nothing is added.
 *
 * The host function runs with the host thread's floating-point mode (FPCR as it was when
 * fexmac_thread_run or the outermost fexmac_thread_call started), never the guest's
 * MXCSR. It may call any fexmac function a system call callback may, and also
 * fexmac_thread_call and fexmac_thread_run on its own thread (nested guest calls,
 * below), and fexmac_memory_write_begin/_end around its writes to guest memory that may
 * hold translated code ("Writes by the embedder"). A fault in the host function is not
 * the library's (see "Host fault handling"): it goes to the handlers as any host fault.
 * If such a handler leaves by siglongjmp past the host function, see "Unwinding".
 *
 * Translations that reach a host-call point are cached and pre-translated like any
 * other: the point's own translation is never stored, and a cached translation is not
 * used if any address registered as a point now lies within the guest code it was made
 * from. Registration and removal discard translations of the affected addresses (as
 * fexmac_invalidate does) and take effect for code that reaches them after the call
 * returns. Registering while threads run is allowed.
 *
 * HOST CALLS GUEST. fexmac_thread_call runs a guest function on a thread and returns
 * when it returns (or when the thread stops first). At the top level (the thread is not
 * running) it uses the thread's state as the caller's: the stack at its rsp (or at
 * call->stack when non-zero), every other register as set. Inside a host function of the
 * same thread it nests (below) and uses the guest stack below the host-call point's rsp,
 * leaving 128 bytes (the red zone) untouched. Either way it copies call->stack_args to
 * the stack (the first at the lowest address), aligns so that rsp + 8 is a multiple of
 * 16 at the function's first instruction, pushes a return address that belongs to the
 * library (an address in memory it reserved, inaccessible to the guest), sets rdi, rsi,
 * rdx, rcx, r8, r9, xmm0 to xmm7 (low 128 bits) and al = call->vector_count (the rest of
 * rax zero), and starts the guest at call->function. When the function returns to that
 * address the results are stored in call (rax, rdx, xmm0, xmm1) and the thread's whole
 * state is put back as it was before the call (callee-saved or not, MXCSR included).
 * The result is FEXMAC_OK with the stop record's reason FEXMAC_STOP_RETURNED.
 *
 * A stop before the return (a system call stop, a guest fault, hlt, a stop request,
 * FEXMAC_STOP_HOST_CALL, an unwinding stop) returns FEXMAC_OK with that stop and leaves
 * the call PENDING, with the guest's state at the stop. Then either continue it with
 * fexmac_thread_run (after handling the stop, for example by building a guest signal
 * frame with set_state): when the function returns, that fexmac_thread_run returns
 * FEXMAC_STOP_RETURNED and fills the same call record, which must stay valid meanwhile;
 * or abandon it with fexmac_thread_call_abandon, which puts the state back as before the
 * call. Several calls may be pending on a thread; only the innermost one is continued
 * or abandoned. A call record of a pending call must not be reused until then.
 *
 * NESTING. A host function may call fexmac_thread_call on its own thread, and that guest
 * function may reach host-call points again, to FEXMAC_CALL_DEPTH_LIMIT nested calls in
 * progress on a thread (pending ones included); one more returns FEXMAC_ERROR_TOO_DEEP
 * and changes nothing. A stop inside a nested call is returned by that nested
 * fexmac_thread_call, to the host function that made it (the outer levels see nothing):
 * the host function continues it (fexmac_thread_run on its own thread from inside the
 * host function continues the innermost pending call; nothing else may be run from
 * there) or abandons it. A nested call still pending when the host function returns is
 * abandoned then. A stop request (fexmac_thread_request_stop) is answered by the level
 * that is running guest code when it is seen: during a nested call by that call's
 * fexmac_thread_call; during the host function itself, after it returns, at the guest's
 * next block entry or loop back-edge. The system call callback is called as usual from
 * nested guest code; it cannot itself make guest calls (FEXMAC_ERROR_BUSY). Each nesting
 * level uses host stack (docs/macOS-embedding-interface.md gives the measured figure)
 * besides what the host functions use; on a secondary thread with the default 512K stack
 * the limit is not reachable with large host frames.
 *
 * G3: a host thread that has never run guest code makes a thread with
 * fexmac_thread_create, sets rsp (and anything else) with set_state, and calls.
 *
 * UNWINDING across the boundary is not supported. Two cases are detected:
 *  - Guest code in a NESTED guest call that has left the call (a longjmp to a frame of
 *    the code that made the host call, as from a qsort comparator or an error callback).
 *    Two signs, either enough: rsp is above the slot where the call pushed the library's
 *    return address and less than 8M above the host-call point's rsp (the call's own code
 *    never has rsp there: between the slot and the point lie only the stack arguments
 *    and the red zone, so this also catches code that jumped out and then called deeper
 *    again); or that slot no longer holds the library's return address (code that jumped
 *    out has pushed over it since). Checked at the next host call or system call of the
 *    call (before it is made) and at any other stop it reaches (a fault, hlt, a stop
 *    request, an untranslatable instruction; the stop record keeps that stop's details,
 *    and its reason is in `reserved`); reported as FEXMAC_STOP_GUEST_UNWOUND by that
 *    nested call. Also, at any level, a return to the library's return address with rsp
 *    not right above the slot it pushed. NOT detected (neither sign is there): a jump that
 *    lands more than 8M above the point; a jump onto another stack below the slot (the
 *    first one; once a nested call is made from that stack, later jumps back to it are
 *    seen); a jump after which the guest moves rsp below the slot without writing it
 *    (one `sub rsp` of a large frame) before its next check; and a guest that returns,
 *    exits or loops for ever without a host call, system call or stop. Undetected, such
 *    calls stay in progress and pile up to FEXMAC_CALL_DEPTH_LIMIT. A stack switch that
 *    shows a sign without being unwinding (a fiber stack allocated just above the
 *    thread's stack) is reported too: continuing the call (fexmac_thread_run, after
 *    which a fault or hlt that revealed it happens again, a stop request does not)
 *    disarms both checks for that call, and FEXMAC_CALL_NO_UNWIND_CHECK in call->flags
 *    switches them off from the start. A top-level call has no host frame to unwind
 *    across: only the wrong-frame return is checked there. To let a reported longjmp
 *    complete: in the host function that made the call, read the state, abandon the
 *    call, set that state and return FEXMAC_HOST_CALL_JUMP.
 *  - Host code that leaves a host function without returning: a C++ exception out of it
 *    is caught by the library; a longjmp (or a signal handler's siglongjmp) out of it is
 *    noticed at the next return of an outer host function, or at the next
 *    fexmac_thread_run or fexmac_thread_call on that thread from that host thread made
 *    from a stack depth above the skipped host function's (deeper calls cannot be told
 *    apart). Either way the skipped call levels are abandoned, the thread's state is the
 *    one at the host-call point whose function was left, and the stop reason is
 *    FEXMAC_STOP_HOST_UNWOUND with nothing else done.
 * --------------------------------------------------------------------------------- */

/* Most guest calls in progress on one thread. */
#define FEXMAC_CALL_DEPTH_LIMIT 64

typedef struct fexmac_host_call {
  uint32_t struct_size; /* set by the library: sizeof(fexmac_host_call) of its version */
  uint32_t index;       /* the point's position in its range (0 for a single point) */
  uint64_t address;     /* the host-call point */
  uint64_t rsp;         /* the guest's rsp at the point: the return address is at rsp */
  uint64_t args[6];     /* rdi, rsi, rdx, rcx, r8, r9 */
  uint64_t rax;         /* in: rax (al: vector registers of a variadic call); out: rax */
  uint64_t rdx;         /* in: rdx (args[2]); out: rdx */
  uint64_t xmm[8][2];   /* in: xmm0..xmm7; out: xmm[0] and xmm[1] */
} fexmac_host_call;

typedef enum fexmac_host_call_action {
  /* Return to the guest with the results in the record. */
  FEXMAC_HOST_CALL_RETURN = 0,
  /* As RETURN, then stop: the running fexmac_thread_run or fexmac_thread_call returns
   * FEXMAC_STOP_HOST_CALL (to leave a thread, for example). If the return address cannot
   * be read, the stop is the page fault a `ret` would take there. */
  FEXMAC_HOST_CALL_STOP = 1,
  /* Ignore the record and continue the guest from the thread's state as set by
   * fexmac_thread_set_state during the call (rip included). For setcontext, longjmp
   * and exception dispatch implemented by the embedder. */
  FEXMAC_HOST_CALL_JUMP = 2,
} fexmac_host_call_action;

typedef fexmac_host_call_action (*fexmac_host_fn)(fexmac_thread* thread, fexmac_host_call* call, void* user_data);

/* Registers `address` (below 2^47, not 0) as a host-call point. FEXMAC_ERROR_BUSY if it
 * is already a point, in the span of a range, or in the library's reserved return page.
 * FEXMAC_ERROR_OUT_OF_MEMORY if the registry cannot get the memory a registration needs
 * (nothing is registered then; new in round 5: before, the process ended).
 * Not async-signal-safe (add, add_range and remove take locks): from a signal handler on a
 * host thread that is running a guest thread (outside a host function or system call
 * callback) they return FEXMAC_ERROR_BUSY; a signal handler on any other host thread, or
 * one that interrupts a host function or callback on its way through one of these calls,
 * must not call them (not detected; it can hang). From a host function or a system call
 * callback they are allowed.
 * GUEST-DRIVEN MEMORY: every distinct point the guest reaches gets a site made at its first
 * translation (about 300 to 400 bytes, plus the point's translation), kept until the
 * context is destroyed. A guest that calls tens of millions of distinct points of a large
 * range can exhaust the process's memory, and the process then ends: there is no limit.
 * Register ranges no larger than the import tables they stand for.
 * Register tables of imports as ONE range where they are evenly spaced, on pages that
 * hold no code. A range costs nothing per point until a point is first reached, apart
 * from 32 to 64 bytes for each 4K guest page holding one of its points (the registry's page
 * filter, kept at most half full; for at most 65,536 pages, so up to 4 MiB; a range over
 * more pages is one entry); a single point about 120 bytes and 0.4 µs each (measured:
 * 40,000 single points 16-18 ms and 4.85 MB), plus its filter page. The filter never
 * shrinks: after 400,000 single points on separate pages are removed, about 16 MiB stay
 * until the context is destroyed. A point's site, once it is reached, costs up to about
 * 128 bytes more in the table translations search. Translation looks points up without
 * taking a lock, so registered points do not serialise translation on several threads,
 * and code on pages without points pays nothing measurable. Code on the SAME 4K pages as
 * points (or inside the span of a range over more than 65,536 pages) pays an exact search
 * for every decoded instruction: about +10 ns per instruction with 40,000 points
 * registered, +30 ns with 400,000 (about +60% on that code's translation; round 5
 * review). Memory: the record
 * of a point reached at least once, and the binding of each registration, are kept until
 * the context is destroyed (a thread may still be using them): about 92 bytes per add
 * and remove cycle of a point that was reached. Each point's own translation is made
 * once per process (it is never cached). */
FEXMAC_EXPORT fexmac_result fexmac_host_call_add(fexmac_context* context, uint64_t address, fexmac_host_fn fn, void* user_data);
/* Registers count points first, first + stride, ... (stride >= 1, 1 <= count < 2^32), all
 * with the same function, which tells them apart by call->index. Refused
 * (FEXMAC_ERROR_BUSY) if any registered point or range, or the reserved return page, lies
 * within [first, last point]. */
FEXMAC_EXPORT fexmac_result fexmac_host_call_add_range(fexmac_context* context, uint64_t first, uint64_t stride, uint64_t count,
                                                       fexmac_host_fn fn, void* user_data);
/* Removes a point, or a whole range given its first address. A thread that is inside the
 * point's host function finishes it. FEXMAC_ERROR_INVALID_ARGUMENT if nothing is
 * registered at `address` (as a point or as the first of a range). */
FEXMAC_EXPORT fexmac_result fexmac_host_call_remove(fexmac_context* context, uint64_t address);

/* fexmac_guest_call.flags: no unwinding checks for this call (see "UNWINDING"). */
#define FEXMAC_CALL_NO_UNWIND_CHECK 1u

typedef struct fexmac_guest_call {
  uint32_t struct_size; /* sizeof(fexmac_guest_call): set by fexmac_guest_call_init */
  uint32_t vector_count;    /* al at entry (variadic functions) */
  uint32_t flags;           /* 0 or FEXMAC_CALL_NO_UNWIND_CHECK; other bits refused */
  uint32_t reserved;
  uint64_t function;        /* guest address called */
  uint64_t args[6];         /* rdi, rsi, rdx, rcx, r8, r9 */
  uint64_t xmm[8][2];       /* xmm0..xmm7 (low 128 bits) */
  const uint64_t* stack_args; /* copied to the guest stack; may be NULL when the count is 0 */
  uint64_t stack_arg_count;   /* at most 2^20 (FEXMAC_ERROR_INVALID_ARGUMENT) */
  /* Top level only: the guest stack pointer to call on (0: the thread's rsp). */
  uint64_t stack;
  /* Results, written when the function returns: */
  uint64_t rax;
  uint64_t rdx;
  uint64_t xmm_result[2][2]; /* xmm0, xmm1 */
} fexmac_guest_call;

/* Sets struct_size and zeroes the rest. */
FEXMAC_EXPORT void fexmac_guest_call_init(fexmac_guest_call* call);

/* See "HOST CALLS GUEST" above. `stop` may be NULL only if the caller does not need to
 * tell a return from a stop (not recommended). FEXMAC_ERROR_BUSY: the thread runs on
 * another host thread, or the caller is a system call callback, or a host function of
 * another thread. FEXMAC_ERROR_INVALID_ARGUMENT: the stack the arguments go to is
 * registered memory the guest may not write. */
FEXMAC_EXPORT fexmac_result fexmac_thread_call(fexmac_thread* thread, fexmac_guest_call* call, fexmac_stop* stop);

/* Abandons the innermost pending guest call of the thread: its state is put back as it
 * was before that call. FEXMAC_ERROR_INVALID_ARGUMENT if there is none. From the host
 * function that made it, or (for a top-level call) while the thread is not running. */
FEXMAC_EXPORT fexmac_result fexmac_thread_call_abandon(fexmac_thread* thread);

/* The library's return address for guest calls (fexmac_config.return_page_address). */
FEXMAC_EXPORT uint64_t fexmac_context_return_address(fexmac_context* context);

/* Guest calls in progress or pending on the thread (0 when none). */
FEXMAC_EXPORT uint32_t fexmac_thread_call_depth(fexmac_thread* thread);

/* ---------------------------------------------------------------------------------
 * Guest memory
 *
 * Guest addresses are host addresses and the embedder maps guest memory itself. These
 * functions tell the library what the guest's view of that memory is, which it needs for
 * three things:
 *  - Guest page faults: whether an address is mapped (x86 #PF present bit, SEGV_MAPERR
 *    vs SEGV_ACCERR) and whether the guest was allowed the access.
 *  - Instruction fetch: the translator only reads code from pages registered as
 *    executable. A jump to anything else stops with a page fault (access EXECUTE) at
 *    that address, instead of the translator crashing on unmapped memory.
 *  - Self-modifying code. DEFAULTS (no SMCCHECKS option given; the core's default,
 *    mtrack): with no memory registered, nothing is detected and the embedder calls
 *    fexmac_invalidate after changing code (the behaviour before guest memory
 *    registration existed); with memory registered, write protection of translated
 *    pages: when code on a writable page of registered memory is translated, the library
 *    removes host write access from that 16K host page; the first guest write to it faults,
 *    and the library moves THAT HOST PAGE to byte checks: it discards the page's
 *    translations for every thread, translations made from it from then on check their
 *    guest bytes before every instruction (as SMCCHECKS full does everywhere), and once
 *    every guest thread that is executing translated code has passed a safe point the page
 *    gets its write access back and the write happens (exact at the faulting instruction,
 *    see "Guest memory faults"). The same with one guest thread or many. A page never
 *    written while it held translated code keeps translations without checks. A page
 *    stops being checked when the guest may no longer write any of it. A guest that
 *    makes its code read-write (without execute), rewrites it and makes it read-execute
 *    again pays nothing for this (no fault, no checks); one that makes it
 *    read-write-EXECUTE to rewrite it pays one fault per page and change while other
 *    guest threads run (about 60 us measured), and no checks. THE COST: code on a page
 *    that is written while it holds code is checked before every instruction from then
 *    on, 1.4 to 6 times slower (tight loops most), with one guest thread too (measured:
 *    generated code that runs long after it was written onto a page that had already run
 *    code, 2 times the whole run); keep code and written data on different 16K pages
 *    (fexmac_memory_code_write_count and fexmac_translation_counters.blocks_byte_checked
 *    show it). THE WAIT: the storing guest thread waits for the other guest threads that
 *    are executing translated code (see "WHAT CAN WAIT FOR WHAT" below). Host writes to
 *    write-protected pages must be bracketed (see "Writes by the embedder" below). NOT
 *    seen: writes through another mapping of the same memory (the
 *    embedder that made the alias calls fexmac_invalidate for it). Code on a host page
 *    with mixed protections is checked instead of protected (see "Granularity").
 *    SMCCHECKS full (an option): the core checks the guest bytes of the
 *    current block before every instruction, everywhere; correct for aliases too, 2 to 6
 *    times slower on tight loops. SMCCHECKS none: no detection anywhere.
 *
 * rep movs through aliases. rep movs decides from the addresses in rsi and rdi whether
 * the copy reads bytes it writes itself (a destination 1 to 64 bytes ahead of the source
 * in the copy's direction, where x86 copies each element after the one before and so
 * repeats data) and copies faster otherwise. If the destination reaches the source's
 * memory through another mapping, the addresses do not show the overlap and the result
 * differs from x86 (measured on the M4: with string ordering off at distances of 1 to
 * 31 bytes, with MEMCPYSETTSOWIDE at 1 to 8 bytes; with string ordering on and
 * without MEMCPYSETTSOWIDE every copy is element by element and right). An embedder whose
 * guest has such aliases sets the option GUESTMEMORYALIASED=1: every rep movs in the
 * context then copies element by element, exactly as x86, however the memory is mapped.
 *
 * Until the first fexmac_memory_map the library knows nothing about guest memory and
 * behaves as before: every address is executable, nothing is write-protected, and an
 * embedder that changes code must call fexmac_invalidate.
 *
 * Granularity. Guest pages are 4K; addresses and sizes must be multiples of 4K. Host
 * pages are 16K and carry one protection: the library sets each host page to the union
 * of what its four guest pages need from the host (minus write access while it holds
 * translated code). A guest page needs no access (unmapped or PROT_NONE), read (R, X or
 * R+X: x86 has no execute-only pages, and EXEC is checked by the library per 4K page from
 * its own table, not by the host), or read and write (any W). THE RULE: a change is
 * enforced exactly when, after it, the four guest pages of every host page it touches
 * need the same. So R next to R+X (.text next to .rodata), W next to RW, and PROT_NONE
 * next to unmapped are accepted and enforced, executable or not per 4K page. Any other
 * change (R next to RW, a mapped readable page next to unmapped ones, PROT_NONE next to
 * accessible) is refused by fexmac_memory_map and fexmac_memory_protect
 * (FEXMAC_ERROR_UNSUPPORTED, nothing changed) unless the protection carries
 * FEXMAC_PROT_ALLOW_UNENFORCED; this includes a 4K mapping into an otherwise unmapped
 * host page, which would make its unmapped neighbours accessible. fexmac_memory_unmap of
 * part of a host page whose other guest pages stay accessible is done (the library
 * records the pages as unmapped and reports them so) but returns FEXMAC_DONE_UNENFORCED.
 * Accepted and partial-unmap cases are counted by fexmac_memory_unenforced_count.
 *
 *   !!! LIMIT OF THIS VERSION. On a host page whose guest pages need different host
 *   protections (accepted with FEXMAC_PROT_ALLOW_UNENFORCED, or left by a partial unmap
 *   that returned FEXMAC_DONE_UNENFORCED), the guest gets the MOST PERMISSIVE of them
 *   for all four. NOT enforced on such a page: a PROT_NONE guard page or an unmapped
 *   4K page next to an accessible one is readable (and writable, next to a writable
 *   one) without a fault (stack guard pages, ASan-style red zones, end-of-buffer guards
 *   do not work there); a read-only page next to a writable one is writable.
 *   Self-modifying code there: a guest page that is not writable for the guest but
 *   shares a host page with a writable one cannot be write-protected, so with SMCCHECKS
 *   mtrack (the default) blocks translated from it check their guest bytes before every
 *   instruction (as SMCCHECKS full does everywhere; such code runs about 1.7 to 2.1 times
 *   slower), and a store the guest makes to it, which x86 would have refused, is seen at
 *   the next instruction. Still enforced everywhere:
 *   mapped/unmapped and protection reporting (fexmac_memory_query and the fault
 *   details), and instruction fetch only from guest-executable 4K pages. Lay guest
 *   memory out on 16K boundaries, or keep each host page's guest pages to one of the
 *   three needs, to keep every protection enforced.
 *
 * After registering, the embedder must change protections only with these functions,
 * not with mprotect (which would undo the write protection without discarding
 * translations). It maps and unmaps memory itself (mmap/munmap) and reports it here.
 * Changes it makes on its own account (not the guest's) are announced with
 * fexmac_memory_changed and fexmac_memory_limit (2.4, below).
 *
 * Writes by the embedder. A write by host code (the embedder, or a kernel call it makes
 * for the guest, such as read() into guest memory) to a write-protected page would fault
 * (or fail with EFAULT) and is not handled. Bracket such writes with
 * fexmac_memory_write_begin and fexmac_memory_write_end, from any host thread. THE
 * CONTRACT: fexmac_memory_write_begin covers memory the guest may write: if any 4K page
 * of the range is not registered as mapped and writable for the guest it changes nothing
 * and returns FEXMAC_ERROR_INVALID_ARGUMENT (a kernel-emulating embedder then fails the
 * guest's call with EFAULT, as Linux would; fexmac_memory_write_begin_ex reports the
 * first such page). Otherwise, until the matching fexmac_memory_write_end, the host
 * pages of the range are writable and are not write-protected again for translated
 * code, and _end discards translations made from the range meanwhile. Code translated
 * from the range while the window is open checks its guest bytes. A host page of the
 * range that the library write-protects for translated code moves to byte checks first
 * (as at a guest write to it, above), so that a guest thread's write to its own code
 * there is still seen; ONLY THEN fexmac_memory_write_begin waits until every guest thread
 * that is executing translated code has passed a safe point (see "WHAT CAN WAIT FOR
 * WHAT"); a range of plain data never waits. fexmac_thread_call writes the call's
 * arguments and return address to the guest stack the same way. For the
 * embedder's own writes into memory the guest may not write (loading an image into
 * read-only or executable pages), fexmac_memory_write_begin_ex with FEXMAC_WRITE_FORCE
 * makes the host pages writable whatever the guest protection, until the matching
 * _end puts the guest's protection back; the guest itself can write those host pages
 * meanwhile, so do it while no guest thread runs code that could. Without registered
 * memory all of these return FEXMAC_OK at once.
 * --------------------------------------------------------------------------------- */

#define FEXMAC_PROT_NONE 0u
#define FEXMAC_PROT_READ 1u
#define FEXMAC_PROT_WRITE 2u
#define FEXMAC_PROT_EXEC 4u
/* Accept a protection the host cannot enforce (see "Granularity"); without it such a
 * fexmac_memory_map or fexmac_memory_protect is refused. Not a protection: never
 * stored, never reported by fexmac_memory_query. */
#define FEXMAC_PROT_ALLOW_UNENFORCED 0x100u

/* Records that [address, address + size) is mapped with the guest protection `prot`
 * (FEXMAC_PROT_* bits) and sets the host protection of the host pages it covers (see
 * "Granularity"). Discards translations of those host pages. Also used for a guest
 * mprotect. fexmac_memory_map, _protect and _unmap NEVER wait for another guest thread to
 * reach a safe point (2.4, final form): they may be called while holding any lock, also
 * one the embedder's fault handler takes. Other guest threads see the change at their next
 * safe point (fexmac_memory_changed_wait afterwards gives "none is executing code from the
 * old registration when I go on"); until then a thread still inside a translation from a
 * page that the guest may write AND execute after the change cannot store into it unseen:
 * such a page stays write-protected by the library, and the first guest store to it
 * afterwards is handled as a write to translated code (above). A thread still inside a
 * translation from a page that is no longer executable (or mapped) stops with a fetch
 * fault at its next safe point; what it does until then is not x86's (x86 would have
 * refused its next fetch): do not change the protection of code a guest thread is
 * executing without stopping that thread, as on any system. FEXMAC_ERROR_INVALID_ARGUMENT for unaligned or out-of-range arguments
 * (addresses must be below 2^47), FEXMAC_ERROR_UNSUPPORTED if the host refuses the
 * protection. */
FEXMAC_EXPORT fexmac_result fexmac_memory_map(fexmac_context* context, uint64_t address, uint64_t size, uint32_t prot);
/* As fexmac_memory_map for a range that is already registered as mapped (a guest
 * mprotect); FEXMAC_ERROR_INVALID_ARGUMENT if any page of it is not. */
FEXMAC_EXPORT fexmac_result fexmac_memory_protect(fexmac_context* context, uint64_t address, uint64_t size, uint32_t prot);
/* Records that the range is no longer mapped and discards translations of its host pages.
 * Call it before mapping something else there; the library does not munmap. Returns
 * FEXMAC_DONE_UNENFORCED (done) when part of a host page stays mapped and accessible, so
 * the unmapped pages stay reachable by the guest (see "Granularity"). */
FEXMAC_EXPORT fexmac_result fexmac_memory_unmap(fexmac_context* context, uint64_t address, uint64_t size);
/* The registered guest protection of the page holding `address`, and whether it is
 * mapped (out values may be NULL). */
FEXMAC_EXPORT fexmac_result fexmac_memory_query(fexmac_context* context, uint64_t address, uint32_t* prot, int* mapped);
/* See "Writes by the embedder". Calls must pair up with the same range; they nest. An end
 * for a range with a host page on which no window is open returns
 * FEXMAC_ERROR_INVALID_ARGUMENT and changes nothing. */
FEXMAC_EXPORT fexmac_result fexmac_memory_write_begin(fexmac_context* context, uint64_t address, uint64_t size);
FEXMAC_EXPORT fexmac_result fexmac_memory_write_end(fexmac_context* context, uint64_t address, uint64_t size);
/* As fexmac_memory_write_begin; flags 0 or FEXMAC_WRITE_FORCE. When refused,
 * *first_unwritable (if not NULL) is the first address of the range in a page the guest
 * may not write. End with fexmac_memory_write_end. */
#define FEXMAC_WRITE_FORCE 1u
FEXMAC_EXPORT fexmac_result fexmac_memory_write_begin_ex(fexmac_context* context, uint64_t address, uint64_t size, uint32_t flags,
                                                         uint64_t* first_unwritable);
/* Number of changes so far that left a host page with guest pages of different
 * protections (accepted with FEXMAC_PROT_ALLOW_UNENFORCED, or a partial unmap): on those
 * host pages the guest's 4K protections are not enforced. */
FEXMAC_EXPORT uint64_t fexmac_memory_unenforced_count(fexmac_context* context);
/* Number of guest writes to write-protected code the library has handled (each moved a
 * 16K host page to byte checks, or found it being moved). */
FEXMAC_EXPORT uint64_t fexmac_memory_code_write_count(fexmac_context* context);

/* ---------------------------------------------------------------------------------
 * Guest memory changed outside the library (2.4)
 *
 * An embedder that changes guest memory itself (its own mmap, munmap or mprotect, a
 * write-watch, memory shared with the GPU or another process, a library it does not
 * control) tells the library with two calls. Both are ASYNC-SIGNAL-SAFE and may be made
 * from any thread at any time, also from a signal handler that interrupted guest code,
 * the library's own code or the other call: they allocate nothing (except an anonymous
 * mmap for the library's table of a 1GB region the first time a limit is set in it),
 * never log and take no lock that ordinary code holds. They CAN WAIT for another thread,
 * briefly: fexmac_memory_limit spins until another thread's protection change of the same
 * page is applied (one computation and one mprotect per page, in batches of at most 64
 * pages for a range) and, unless it interrupted this thread's own fault handling, until
 * misaligned-atomic emulations in progress on other threads end (one emulated access
 * each). Every holder runs with asynchronous signals blocked, so a signal handler never
 * waits for its own thread.
 *
 * WHAT CAN WAIT FOR WHAT (the complete list; every fexmac_* call not named here waits for
 * nothing but the library's own short critical sections).
 *  (A) Bounded waits, in every call that changes a page's protection or discards
 *      translations (fexmac_memory_map, _protect, _unmap, _write_begin, _write_end, _limit,
 *      fexmac_invalidate, host-call registration, fexmac_memory_changed_wait) and in the
 *      library's fault handling: for another thread's protection change of the same page
 *      (one mprotect), for a misaligned-atomic emulation in progress (one emulated
 *      access), and for translations in progress on other guest threads (each finishes
 *      without waiting for anything of the embedder's).
 *  (B) Waits for SAFE POINTS, that is for every OTHER guest thread that is executing
 *      translated code to reach its next block entry or loop back-edge. Exactly these:
 *       - a GUEST THREAD's own store to a page the library write-protects for translated
 *         code (inside fexmac_thread_run; no call of the embedder's is involved);
 *       - fexmac_memory_write_begin (and fexmac_thread_call's write to the guest stack)
 *         when a host page of the range is write-protected for translated code;
 *       - fexmac_memory_changed_wait;
 *       - fexmac_context_mark_memory_shared, and with the option TSODEFERRED the
 *         fexmac_thread_run or host write window that ends the deferral.
 *      NOT waited for, ever: a thread that is not in a run, a thread in its system call
 *      callback or in a host function, and a thread whose fault the library handed to the
 *      embedder's fault handler (an access a limit of fexmac_memory_limit refused): the
 *      library puts that thread at a safe point before it hands the fault over. So the
 *      embedder's callbacks, host functions and limit-fault handler may block on any lock
 *      for any time, also on a lock held by a thread that is inside one of the calls of
 *      (B); and fexmac_memory_map, _protect and _unmap may be called with any lock held.
 *      What the library cannot see, and what therefore must not happen to a guest thread
 *      while another thread is inside a wait of (B) and the first needs something only
 *      that thread can give (a lock it holds): the guest thread suspended (below); blocked
 *      in an ASYNCHRONOUS signal handler of the embedder's that interrupted translated
 *      code; with way 2 (the host owns the signals), blocked in the host's handler BEFORE
 *      the fault was offered to fexmac_handle_fault (offer every fault first, before
 *      taking any lock); blocked in the embedder's handling of a fault on a protection it
 *      set with a raw mprotect instead of fexmac_memory_limit.
 *
 * SUSPENDING GUEST THREADS (thread_suspend: a profiler, a garbage collector stopping the
 * world, a debugger). While any guest thread's host thread is suspended:
 *  (1) suspended at an arbitrary point (it may be inside a protection change or a
 *      misaligned-atomic emulation): no fexmac_memory_limit from any thread or signal
 *      handler (it may wait for the suspended thread's page lock or emulation), no call of
 *      (A), and guest faults on memory whose protection is being changed wait for the
 *      change;
 *  (2) suspended in translated code: none of the waits of (B): no
 *      fexmac_memory_changed_wait, no fexmac_memory_write_begin on a page that may hold
 *      translated code, and no other guest thread may store to a page that holds
 *      translated code for the first time (a store to data, or to a page already moved to
 *      byte checks, never waits);
 *  (3) suspended only inside the embedder's own code, outside every fexmac_* call and
 *      every signal handler the library is part of (also: inside its system call callback,
 *      a host function, or its handler for a limit fault): no restriction.
 * The safe way to hold a guest thread still is fexmac_thread_request_stop and waiting for
 * its run to return FEXMAC_STOP_REQUESTED: the thread is then outside translated code and
 * holds nothing of the library's. In a fork child, fexmac_after_fork(context, 1) clears whatever a thread
 * the child does not have was holding. Each call needs the context to exist: called
 * during or after fexmac_context_destroy they return FEXMAC_ERROR_INVALID_HANDLE (the
 * destroy waits for calls in progress).
 *
 * fexmac_memory_changed: "the contents, the mapping or the host protection of
 * [address, address + size) changed and the library was not told". Translated code from
 * those bytes must not run again. The call records the range and asks every guest
 * thread to resynchronise; it returns at once. THE GUARANTEE: after it returns, each
 * guest thread runs at most the rest of the translated block it is in (the instructions
 * up to its next block entry or loop back-edge) before its next SAFE POINT; at the safe
 * point it discards (or finds discarded) every translation of every range announced
 * before, empties its call/return stack, and looks its code up anew. Safe points are the
 * check at the entry of every translated block (also the blocks reached by a linked
 * branch or a predicted return, which do not pass through the dispatcher) and at every
 * loop back-edge, and the start of fexmac_thread_run and fexmac_thread_call. A thread in
 * its system call callback, in a host function or stopped runs no translated code: it
 * passes a safe point before its next guest instruction. The library also forgets its
 * own write protection of translated code on host pages of the range whose protection
 * or mapping is no longer the one it set, so self-modifying-code detection works there
 * again; it does not change the host protection of the range itself (the embedder's
 * change stands). The range need not be aligned; it is widened to whole 16K host pages.
 * Results: FEXMAC_OK, FEXMAC_ERROR_INVALID_ARGUMENT (size 0 or the range not below
 * 2^47), FEXMAC_ERROR_INVALID_HANDLE.
 *
 * fexmac_memory_changed_wait: for an embedder that needs "no guest thread is executing
 * stale translated code when I go on". NOT async-signal-safe (it takes the library's
 * locks and sleeps); from ordinary context on any host thread, also a guest thread's
 * system call callback or host function (that thread itself is not waited for: it is
 * not executing translated code). It processes every change announced before it, then
 * waits until every guest thread that is executing translated code has passed a safe
 * point (see "WHAT CAN WAIT FOR WHAT"). A thread inside the embedder's handler for a limit
 * fault is not executing translated code: the library put it at a safe point before it
 * handed the fault over, it is not waited for, and it runs no guest instruction before it
 * has discarded what was announced. Processing also applies
 * the embedder's limits again on host pages of the announced ranges (see
 * fexmac_memory_limit: remapped memory). FEXMAC_ERROR_BUSY from the log callback.
 *
 * fexmac_memory_limit: "I protect [address, address + size) on my own account": the
 * embedder's LIMIT on the host protection of those 16K host pages (address and size
 * multiples of 16K). max_prot is FEXMAC_PROT_READ | FEXMAC_PROT_WRITE (no limit: lifts
 * it), FEXMAC_PROT_READ (read only: a write-watch) or FEXMAC_PROT_NONE (no access);
 * FEXMAC_PROT_EXEC is ignored (guest execute permission is the library's, per 4K page).
 * The library does the mprotect itself (the embedder must NOT call mprotect on those
 * pages): it sets every host page to what it needs for its own reasons (the guest's
 * registered protection, its write protection of translated code, write windows)
 * intersected with the limit, and from then on it never sets a protection wider than the
 * limit for any reason, until the limit is lifted. On return the host protection of
 * every page of the range is within the limit. The library's own protection changes and
 * concurrent limit calls, including one from a signal handler that interrupted the
 * library while it was changing the same page, never overwrite one another: the last
 * protection applied to a page is always computed from all of them (see "Protection
 * ownership" in docs/macOS-embedding-interface.md). A no-access limit also discards
 * translated code from the range as fexmac_memory_changed does. Only registered guest
 * memory may be limited (every host page of the range holds a 4K page registered with
 * fexmac_memory_map at some time): the library computes a page's protection from its
 * registration, and for memory it knows nothing of it could not give back what was there
 * when the limit is lifted. A limit is the embedder's intent for the ADDRESS: memory the
 * embedder maps there later (munmap and mmap, MAP_FIXED) gets it when the change is
 * announced with fexmac_memory_changed and processed (by fexmac_memory_changed_wait, or
 * at any guest thread's next safe point); until then the new mapping has the protection
 * the embedder gave it. Results: FEXMAC_OK, FEXMAC_ERROR_INVALID_ARGUMENT (also: a page of
 * the range never registered; nothing changed), FEXMAC_ERROR_INVALID_HANDLE,
 * FEXMAC_ERROR_OUT_OF_MEMORY (no table; nothing changed), FEXMAC_ERROR_UNSUPPORTED (the
 * host refused an mprotect: part of the range is not mapped on the host; the limit is
 * recorded for every page of the range, every page that IS mapped has it applied, and a
 * page mapped there later gets it when announced, as above).
 *
 * Guest accesses the limit refuses. A guest load or store in translated code that the
 * guest's own registered protection allows but the limit refuses is NOT claimed by the
 * library, even on a page that also holds translated code: with
 * fexmac_install_fault_handlers it is passed to the handler that was installed before
 * the library's; with way 2, fexmac_handle_fault returns 0. Before that, the library
 * sets the signal's si_addr to the first byte of the access that lies in a host page
 * whose limit refuses it (the host may report an address below that page for an access
 * that crosses into it: an unaligned store, a rep movs/stos chunk, a 16- or 32-byte
 * vector store). THE SIGNAL CONTEXT IS THE LIBRARY'S AND MUST NOT BE CHANGED: before the
 * fault is handed over, the library writes the guest's state back at the faulting
 * instruction (the state fexmac_thread_get_state would report for a fault there) and
 * makes the context return into its own resume point, so that for as long as the handler
 * runs the guest thread is at a safe point (see "WHAT CAN WAIT FOR WHAT": the handler may
 * block on the embedder's own locks). The pc in the context is therefore not the faulting
 * host instruction; fexmac_fault_access still answers for it. The
 * embedder's handler records what it needs (for a write-watch: the page is dirty),
 * lifts or widens the limit with fexmac_memory_limit and returns: the guest instruction
 * runs again from its start and completes as if nothing had happened (one fault
 * per page and arming, whatever the instruction: a misaligned atomic, a rep string, a
 * push, a vector store). If it returns without lifting the limit, the instruction faults
 * again (as with any handler that returns without fixing the cause). It may instead
 * leave with siglongjmp, as from any fault, BUT THE GUEST THREAD IS THEN LOST: the
 * fexmac_thread_run (or _call) it jumped out of never returned, so the thread stays busy
 * for good: every later call on it (run, call, get_state, set_state, destroy) returns
 * FEXMAC_ERROR_BUSY, and its context cannot be destroyed. Nothing else is affected (the
 * library waits for no such thread). Leave that way only to abandon the thread; to stop
 * guest code from the handler and keep the thread, lift the limit, call
 * fexmac_thread_request_stop and return. Whether the access reads or writes:
 * fexmac_fault_access (the hardware's syndrome says "read" for some writes; see there for
 * what it can and cannot tell). An access
 * that crosses from one limited page into another may fault on the HIGHER page first
 * (the translator stores a 32-byte vector as two 16-byte halves, high half first; x86
 * leaves the order of a crossing store's pieces unspecified too). Faults on limited pages
 * also come from HOST code inside fexmac_* calls that access guest memory on the guest's
 * behalf (fexmac_thread_call writing the arguments and return address to the guest stack,
 * the library reading a stopped instruction's bytes): the embedder's handler sees them
 * like any fault in its process (fexmac_fault_access returns 0 for them) and lifts the
 * limit as for the guest's own. The translator's reads of guest code never reach it:
 * fexmac_handle_fault claims them (see below); nor does the check that code moved to byte
 * checks (self-modifying code) makes of its own bytes before each
 * instruction: on a page the limit makes unreadable that is an instruction fetch, and the
 * thread stops with a fetch fault as described next. (So an embedder that materialised
 * guest CODE lazily on a no-access page, from its own handler's fault, now gets a fetch
 * fault stop instead: it should make the code present, announce it with
 * fexmac_memory_changed, and run the thread again.) A guest access the
 * guest's own protection does not allow is the guest's fault first (FEXMAC_STOP_GUEST_
 * FAULT, as x86 orders it), whatever the limit. An instruction fetch from a host page
 * whose limit forbids reading cannot fault in the host (the translator reads code, it
 * does not execute it): the thread stops with FEXMAC_STOP_GUEST_FAULT, access
 * FEXMAC_ACCESS_EXECUTE, signal SIGBUS, si_code BUS_ADRERR and FEXMAC_FAULT_HOST_REFUSED
 * in `reserved`, before any byte of it runs.
 *
 * Without an announcement (the embedder forgot): the library cannot see the change.
 * Translated code from changed bytes keeps running (stale), and its write protection of
 * translated code may be undone by a raw mprotect, so later guest writes there are not
 * detected either. A guest access that the guest's registration allows but the host
 * refuses is reported as FEXMAC_STOP_GUEST_FAULT with SIGBUS, BUS_ADRERR and
 * FEXMAC_PF_PRESENT (what Linux reports for a mapped page it cannot back) and
 * FEXMAC_FAULT_HOST_REFUSED in `reserved`, every time it happens; an instruction fetch
 * from guest code the host made unreadable is that too, with FEXMAC_ACCESS_EXECUTE, and
 * so is a `hlt` (or any other stop that needs its instruction's bytes) on such code.
 * The process does not end. A page made inaccessible WHILE a thread is translating code
 * from it (a limit from another thread or from a signal handler on the translating thread,
 * or the embedder's own mprotect or munmap) is a guest instruction fetch fault at the
 * first byte that could not be read: the translator's reads of guest code are loads the
 * library's fault handler undoes (with way 2, fexmac_handle_fault must see the fault
 * first, as for every SIGBUS and SIGSEGV). Such a fetch fault, like every guest page
 * fault, prints nothing.
 * --------------------------------------------------------------------------------- */
FEXMAC_EXPORT fexmac_result fexmac_memory_changed(fexmac_context* context, uint64_t address, uint64_t size);
FEXMAC_EXPORT fexmac_result fexmac_memory_changed_wait(fexmac_context* context);
FEXMAC_EXPORT fexmac_result fexmac_memory_limit(fexmac_context* context, uint64_t address, uint64_t size, uint32_t max_prot);
/* In fexmac_stop.reserved for FEXMAC_STOP_GUEST_FAULT (2.4): the guest's registered
 * protection allows the access and the host refused it (an embedder limit on an
 * instruction fetch, or a protection the library was not told about). */
#define FEXMAC_FAULT_HOST_REFUSED 1u

/* ---------------------------------------------------------------------------------
 * Host fault handling
 *
 * Translated code takes some host faults on purpose, and the library handles them:
 *  - ARM64 atomic instructions raise an alignment fault on a misaligned address that
 *    crosses 16 bytes, where x86 allows it; the core rewrites them.
 *  - The translator learns that its scratch buffer was too small by running into the
 *    page after it, and must be resumed at its restart point.
 *  - The core's call/return stack overflows or underflows into its guard pages (deep
 *    recursion, unmatched call or ret); its pointer is reset to the middle.
 *  - A thread asked to stop (fexmac_thread_request_stop) writes its read-only interrupt
 *    fault page at the next block entry; the library leaves the dispatcher there.
 *  - A guest write to a page the library write-protected for self-modifying-code
 *    detection (see "Guest memory").
 *  - A guest memory access fault in translated code: the library reconstructs the guest
 *    state as it was before the faulting instruction (registers from the host context,
 *    rip from the block's instruction map, flags) and fexmac_thread_run returns
 *    FEXMAC_STOP_GUEST_FAULT with trap_number 14 (see "Guest memory faults").
 * Faults are told apart by the data abort's fault status code (ESR_EL1.DFSC, which macOS
 * passes in the signal context), not by si_code: macOS reports a protection fault and
 * an alignment fault alike as SIGBUS with si_code 1. The library claims only faults from
 * a host thread that is running guest code, and among those only the cases above. Every
 * other fault (a bug in host code, the embedder's callback touching bad memory, a host
 * write to a write-protected code page outside fexmac_memory_write_begin/_end) is not
 * the library's.
 *
 * Guest memory faults. signal, si_code and error_code are what an x86 kernel would
 * report: SIGSEGV with SEGV_MAPERR and no FEXMAC_PF_PRESENT for an unmapped page,
 * SEGV_ACCERR for a page whose protection forbids the access (FEXMAC_PF_PRESENT unless
 * the page is PROT_NONE, as Linux reports it), FEXMAC_PF_WRITE for a write (an atomic
 * read-modify-write counts as a write), FEXMAC_PF_INSTRUCTION for a fetch, and always
 * FEXMAC_PF_USER. SIGBUS with BUS_ADRERR when the registered protection allows the access
 * but the host refused it (a file mapping past its end, for example). Without registered
 * memory the library goes by the host fault: SIGSEGV from the host is an unmapped page,
 * SIGBUS a protected one. The guest state (registers, flags, x87, MMX, XMM/YMM, MXCSR) is
 * the state before the faulting instruction (except the masked moves and gathers named
 * below), and running it again after fixing the cause gives x86's result. That includes read-modify-write instructions on memory
 * (add/or/and/sub/xor/inc/dec/neg/adc/sbb and shl/shr by a constant store first and
 * compute the flags after; lock forms, xadd, cmpxchg and bit tests change state only
 * after their single faulting access; rotates, sar, shifts by cl and shld/shrd put the
 * flags back from an undo record saved before them), pop [m] and leave (reordered to
 * move rsp after the access; pop to an rsp-based address puts rsp back from the record),
 * x87 store-and-pop (the stack is popped after the store), push, call, far call, enter
 * (with nesting too: every slot is probed with a write that changes nothing before any
 * is written), iretq, the 80-bit x87 store (upper 2 bytes first) and 16- and 32-byte
 * stores across a page (nothing written when the higher page faults), and rep
 * movs / stos / lods / scas / cmps, also with fs:/gs: on the source, which stop part-way
 * with rcx, rsi and rdi counting exactly the elements done, as x86 does, with the fault
 * address of the faulting element. RFLAGS is the value before the faulting instruction,
 * every flag, also ones the instruction or the rest of the block would overwrite, so a
 * handler that reads EFLAGS, or writes the state back (a guest signal frame and its
 * sigreturn), sees x86's value. Not exact at the fault (running again is right in each):
 * a 32-byte store whose LOWER page faults has already written its upper half;
 * fxsave/xsave across a page may be partly written (as on x86); a 256-bit vmaskmov or
 * vpmaskmov load whose upper half faults has already written its lower half into the
 * destination; a masked store has already stored its lanes below the faulting one; a
 * gather has written its completed elements into the destination without clearing their
 * mask bits (x86 clears them). See docs/macOS-embedding-interface.md, "Guest memory
 * faults: what is exact".
 *
 * One fault outside these is always a core bug: an access past the end of a code buffer,
 * which ends in the inaccessible page after it; with the library's handlers installed it
 * writes a "fexmac:" line naming it before passing the fault on.
 *
 * Two ways to connect it, pick one per process:
 *
 *  1. fexmac_install_fault_handlers(): the library installs SIGBUS and SIGSEGV
 *     handlers (SA_SIGINFO | SA_ONSTACK | SA_NODEFER, asynchronous signals blocked while
 *     they run) and remembers whatever was installed before. A fault that is not the
 *     library's is passed to that previous handler, with its sa_mask and SA_RESETHAND
 *     honoured; SIGSEGV, SIGBUS and the other synchronous fault signals are never
 *     blocked around it (even without SA_NODEFER), because on macOS a fault while its
 *     signal is blocked hangs the thread. The previous handler may leave with
 *     siglongjmp. If it returns, the faulting instruction runs again, every time, as it
 *     would with only that handler installed: the library cannot know whether the
 *     handler fixed the cause (a handler that maps the page and returns is the common
 *     case), so a handler that returns without fixing it makes the instruction fault
 *     forever, exactly as it does without the library (macOS re-delivers a fault on
 *     return; checked on the M4). Resolving the fault or leaving is that handler's
 *     responsibility; the library adds no retry limit. If the previous action was the
 *     default: a fault is let
 *     happen again with the default action restored, so the process dies with the usual
 *     signal; a signal sent with kill() is re-sent with the default action, so it does
 *     the same. If the previous action was "ignore": a sent signal is ignored; a fault,
 *     which cannot be ignored, kills the process as with the default. A host that
 *     installs its own handlers later must call fexmac_handle_fault from them (or chain
 *     to the action it replaced).
 *
 *  2. The host owns SIGBUS/SIGSEGV: it does not call fexmac_install_fault_handlers and
 *     calls fexmac_handle_fault FIRST in its own handler for both signals, before it takes
 *     any lock (a guest thread that blocks in the host's handler before the library has
 *     seen its fault counts as executing translated code: see "WHAT CAN WAIT FOR WHAT").
 *     If that returns 1 the host must return from its handler at once without touching
 *     the context; the library has already edited it. If it returns 0 for a fault in
 *     translated code that a limit of fexmac_memory_limit refused, the library has edited
 *     the context too (see "Guest accesses the limit refuses"): the host handles its
 *     limit and returns, without changing the context.
 *
 * A fault inside the library's own handling code is reported on standard error and
 * turns into an ordinary crash rather than a hang: with SA_NODEFER the nested fault
 * re-enters the handler, which knows it is inside its own code (a per-thread depth that
 * code keeps; it never leaves by a jump), restores the default action and lets the
 * fault happen again.
 *
 * Signals sent to a thread (kill, pthread_kill) are told from faults, once per delivery:
 * the first look decides, every later one (the library's handling, fexmac_fault_access)
 * gets the same answer. The whole reasoning and the measurements are in
 * docs/macOS-embedding-interface.md, "Signals sent from outside". What macOS does (macOS
 * 27.2, Apple silicon):
 *  - a SIGSEGV or SIGBUS sent from another thread that is pending when the thread returns
 *    from a fault carries that fault's syndrome and address: exactly what a real fault
 *    carries. The kernel has resolved that fault (a first touch, a page-in), or has given
 *    it up because of the pending signal, in which case the instruction takes it again;
 *  - every signal pending at that moment is delivered at once, lowest number first, each
 *    on top of the handler call of the one before, which has not started; the fault's own
 *    signal is among them. So a sent SIGSEGV that coincides with a real protection fault
 *    arrives on top of that fault's SIGBUS, and a real fault that coincides with a signal
 *    of a lower number (a sent SIGBUS under a real SIGSEGV, a SIGINT) arrives on top of
 *    that signal's handler call, with a pc that is not the faulting instruction;
 *  - a real fault raises SIGSEGV for an address with no mapping, and SIGBUS for an access a
 *    mapping refuses, except that it raises SIGSEGV for a refused access in the main
 *    thread's stack range (64 MB of addresses below the top of the main thread's stack,
 *    whatever is mapped there) and for a write into the shared region's unused space (about
 *    51 GB from 0x180000000, no access even at the maximum). It never raises SIGSEGV for an
 *    access the mapping allows.
 * The rule:
 *  - a SIGSEGV or SIGBUS on top of a handler call for the same signal or a higher number:
 *    sent;
 *  - a SIGSEGV at the faulting instruction: sent if the mapping allows the access now (it
 *    merged with a fault the kernel resolved: a first touch, a page-in); a fault if there
 *    is no mapping, or the mapping's maximum protection refuses the access (it can never
 *    have been allowed, so no fault there was resolved), or the mapping refuses it in the
 *    main thread's stack range (where the kernel raises SIGSEGV for that); otherwise sent
 *    (it merged with a resolved fault and another thread took the access away before the
 *    look, as the library's own protection changes do);
 *  - a SIGSEGV on top of handler calls for lower numbers: the same, except that one whose
 *    access is refused is sent whenever a SIGBUS's handler call is under it (that SIGBUS is
 *    the fault's own signal). Not at the two places where the kernel never raises SIGBUS
 *    for the access (a refused access in the main thread's stack range, a write into the
 *    shared region's unused space): there the SIGSEGV is the fault's own and the SIGBUS
 *    under it was sent;
 *  - a SIGBUS on top of handler calls for lower numbers: sent if it is a page fault whose
 *    access the mapping allows now, else the fault's own;
 *  - a SIGBUS at the faulting instruction: a fault (not examined; see the limits), with two
 *    exceptions, both for an access that WORKS NOW: the mapping allows it and the kernel,
 *    asked to read the byte, can (a read past the end of a file is allowed by its mapping
 *    and never works; nor is a permission fault in memory mapped for both writing and
 *    executing taken to work: MAP_JIT memory under the thread's write protection).
 *    One: the library does not claim the SIGBUS and no previous handler exists. It is then
 *    dropped like a signal taken for sent (it was sent and merged with a fault in host
 *    code that the kernel resolved or was resolving, or its cause went away); the default
 *    action is not restored. A fault that does not go away gets the default action at once
 *    and the process ends, as ever.
 *    Two: it arrived in the translator's own read of guest code. The read is run again; it
 *    did not fail. (It used to be taken for failed, the guest got a fetch fault at code that
 *    was there, and the translation made from the failed read kept giving it.)
 * The fault's own signal on top of another handler call is not handled there, because the
 * context it was delivered with is not the faulting instruction's: the library does nothing
 * (with way 2 fexmac_handle_fault returns 1 and leaves the context alone), the handler
 * calls under it run, the instruction runs again and faults again, and that delivery is
 * handled. A SIGBUS found under a real SIGSEGV is marked as sent in its own siginfo.
 * A signal taken for sent by this rule goes to the previous handler if there is one. With
 * none (default action or ignored) it is DROPPED: never re-sent with the default action,
 * and the library's handlers stay installed, because it may be a real fault whose cause
 * went away. (Only a signal that shows no fault at all, such as one sent with kill() to a
 * thread taking no fault, is re-sent with the default action as described under way 1.)
 * Limits. The first four are limits of what the kernel delivers:
 *  - a SIGSEGV sent while the thread takes a REAL SIGSEGV, or a SIGBUS sent while it takes
 *    a real SIGBUS, is merged with it by the kernel: one delivery, the fault's;
 *  - a SIGBUS sent from another thread that coincides with a fault the kernel resolves is
 *    taken for a fault (the guest's page fault at a mapped address; or a fault the library
 *    handles, the signal then lost): at the faulting instruction it cannot be told from a
 *    real protection fault whose protection another thread lifted before the library
 *    looked, which the library must handle as a fault. (A SIGBUS that coincides with a
 *    real SIGSEGV is recognised, see above; one in the translator's read of guest code
 *    does no harm beyond being lost; and one on the library's own per-thread page for stop
 *    requests is recognised while nothing is asked of the thread and that page is
 *    writable, because only the thread itself makes it so.) Send SIGSEGV, or another signal, to a thread running guest code;
 *  - a REAL SIGSEGV whose cause another thread removed before the library looked (it mapped
 *    the address) is taken for sent: the instruction runs again; the previous handler, if
 *    any, receives one signal as if sent;
 *  - a sent SIGSEGV that merged with a resolved fault at an address another thread
 *    unmapped before the library looked, or left without access where the kernel raises
 *    SIGSEGV for a refused access (see above), is taken for that fault and lost;
 *  - a SIGSEGV taken for sent although its access is refused (the last case of the second
 *    rule) four times in a row on one thread, at one pc and address and with no other
 *    SIGSEGV or SIGBUS decided on that thread in between, is taken for a fault the fourth
 *    time: a real fault the rule does not know of cannot run for ever. A sent signal can
 *    only be lost to this if the protection is lifted and put back around four consecutive
 *    runs of one instruction, each with a new signal pending;
 *  - SIGSEGV or SIGBUS sent to one thread faster than a handler can return (about a
 *    million a second, without a pause) nest handler calls until the thread's stack is
 *    used up, and the kernel ends the process with SIGILL. The library's handlers do not
 *    block the two signals while they run (a fault inside them must arrive), as any handler
 *    installed with SA_NODEFER does not; with a pause of 50 microseconds between signals
 *    nothing nests;
 *  - a handler call that has not started is recognised by its pc (the entry of the kernel's
 *    signal trampoline, which fexmac_install_fault_handlers learns by sending its own
 *    thread one SIGBUS that nothing else sees) and by the registers the kernel calls a
 *    handler with (x2 the signal, x3 and x4 pointing just above the stack pointer at its
 *    siginfo and context, which carry the same fault address and syndrome; nothing is read
 *    there before the kernel says it is readable). With way 2 the trampoline is not known
 *    and the pc is not checked: code whose registers and stack only look like such a call
 *    (it must hold the current fault's address and syndrome just above its stack pointer)
 *    then has a real fault taken for sent, or left alone, 63 times in a row before the
 *    64th is decided as if nothing lay under it. The same holds with way 1 if the
 *    installing thread had SIGBUS blocked (nothing reports that at run time). Under a
 *    debugger that stops on SIGBUS (lldb and Xcode do by default) the process stops once
 *    at that install-time SIGBUS: continue, or tell the debugger to pass SIGBUS
 *    (`process handle SIGBUS -s false`). A SIGBUS marked as sent under a real SIGSEGV is
 *    recognised by fexmac_handle_fault only through the siginfo the kernel passed (way 2:
 *    not through a copy; it is then taken for the fault, which is reported once all the
 *    same);
 *  - a signal sent while the thread executes a load or store whose base register is
 *    within 64K of address 0 (see the interface document).
 * A SIGSEGV or SIGBUS that arrives while the thread is inside the library's own fault
 * handling (way 1), sent or merged with a fault the kernel resolved there, is raised again,
 * once for each arrival, when the thread leaves that code (all SIGSEGV, then all SIGBUS,
 * before any previous handler is called for the fault being handled). Its siginfo and
 * context are then those of that raise (si_code 2 or 1, si_addr 0, pc in pthread_kill,
 * the library handler's signal mask), not the sender's or the interrupted code's. One
 * that merged with a resolved fault is raised again only if a previous handler would take
 * it. Any number of them may arrive during one handling. A real fault inside the library's
 * handling ends the process as below; so does, at once, a SIGBUS there whose access the
 * mapping allows but which does not work (a read past the end of a file mapped as guest
 * memory: the kernel cannot read it either).
 *
 * The library does not police handlers it chains to. While a previous handler runs, the
 * library is not handling anything: a fault inside that handler re-enters, is not the
 * library's, and is passed to the previous handler again, as if the library were not
 * installed. If that repeats, the stack overflows and the process dies (macOS ends it
 * with SIGILL, SIGSEGV or SIGBUS); it does not hang.
 *
 * A host using way 2 should install its handlers with SA_NODEFER; without it a fault
 * while the signal is blocked hangs the thread on macOS. If such a host leaves a fault
 * inside fexmac_handle_fault itself with siglongjmp, the library's depth stays raised on
 * that thread and later log messages from it are written to standard error.
 * --------------------------------------------------------------------------------- */

/* Installs the library's handlers once per process. Returns FEXMAC_OK if they are
 * installed (also on a repeated call). The first call sends the calling thread one SIGBUS,
 * which the library's handler takes and nothing else sees (not the previous handler): that
 * is how the library learns where the kernel's signal trampoline is ("Signals sent to a
 * thread" above). It is not sent if the calling thread has SIGBUS blocked. */
FEXMAC_EXPORT fexmac_result fexmac_install_fault_handlers(void);

/* Handles a SIGBUS or SIGSEGV if it is one the library expects. `ucontext` is the third
 * argument of an SA_SIGINFO handler. Returns 1 if handled (return from the signal
 * handler immediately), 0 if the fault is not the library's.
 *
 * What way 2 must pass, and what this function does with it:
 *  - `info` and `ucontext` are the ones the kernel passed to the handler for THIS delivery.
 *    A copy of the siginfo is accepted if it was made for this delivery, by plain
 *    assignment or field by field; the context must be the kernel's.
 *  - Call it once per delivery, first. Every call decides afresh whether the signal was
 *    sent or is a fault; nothing a previous delivery left in a siginfo the host keeps and
 *    refills is believed.
 *  - It WRITES into *info: the decision, in the siginfo's reserved padding (__pad, which
 *    the kernel zeroes for every delivery), and si_addr for a fault left to the embedder
 *    ("Guest accesses the limit refuses"). `info` must be writable.
 *  - Every later call for the same delivery (fexmac_fault_access) must be given the SAME
 *    siginfo, at the same address, and the same context. Given anything else it decides
 *    again from what it is given, and may answer differently: another thread may have
 *    changed the mapping, and si_addr was rewritten only in the siginfo passed here.
 *  - A return of 1 can also mean "nothing to do yet": the signal is a real fault's own,
 *    delivered on top of another signal's handler call that has not started (see "Signals
 *    sent to a thread" above). The context is untouched; return from the handler as for
 *    any 1. The fault is delivered again at its instruction.
 *
 * Async-signal-safe: it allocates nothing, takes no lock that code outside a fault
 * handler holds, and never calls the log callback. It can take two spin locks, each held
 * only by another thread's fault handler and only for one bounded step: the core's
 * per-block patch lock (the few instructions of a patch) and the core's process-wide
 * split-lock lock (one attempt at one emulated locked operation on an operand that
 * crosses 16 bytes; it makes those operations atomic with each other and cannot be
 * switched off). While the core may hold either, this function blocks asynchronous
 * signals itself (everything but SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP and SIGSYS) and
 * restores the caller's mask afterwards, so a host's asynchronous handler cannot run
 * then. The split-lock lock is held while guest memory is accessed. The library checks
 * that memory first and reports an inaccessible page as the guest's page fault before
 * the emulation starts, and keeps its own protection changes out of the way of an
 * emulation in progress, so no fault is taken with the lock held. If one is anyway (the
 * embedder changed the page with a raw mprotect or munmap at that moment, which the
 * "Guest memory" contract excludes), this function claims it, writes a message and
 * restores the default action: the process ends, and the fault never reaches the host's
 * handler with the lock held. If the core meets an atomic instruction it cannot rewrite
 * (which would be a core bug), the core formats an error message, which allocates; the
 * library writes it with write(2) and the fault is not claimed. */
FEXMAC_EXPORT int fexmac_handle_fault(int signal, siginfo_t* info, void* ucontext);

/* For a SIGBUS or SIGSEGV that fexmac_handle_fault left to the embedder (an access its
 * limit refuses, 2.4), called from the handler it was handed to, on the faulting thread:
 * whether the guest instruction that faulted reads or writes,
 * FEXMAC_ACCESS_READ or FEXMAC_ACCESS_WRITE, from the host instruction that faulted
 * (stores, atomics including a failing compare-and-exchange, and vector and string stores
 * are writes; clflush is a read, as x86 checks it); 0 if the fault is not in translated
 * code. What it cannot tell: (a) a guest read-modify-write (add [m], r; inc [m]) that does
 * not use an atomic is a load and a store on the host, and on a page the limit makes
 * inaccessible the LOAD faults first: READ, although x86 counts the instruction as a
 * write (on a read-only limit the store faults: WRITE); (b) faults in host code inside a
 * fexmac_* call (fexmac_thread_call's stack writes, which are writes): 0. (Until the
 * round 5 gate an access crossing from an unlimited page into a limited one that the core
 * runs as an emulated misaligned access also gave 0: the fault is handed on with si_addr
 * set to the limited page, and this function took it for a sent signal; it now reads the
 * decision made when the fault arrived and answers its kind.) The hardware's own syndrome is
 * not enough either: Apple silicon reports an alignment fault of a misaligned atomic that
 * writes as a read, and an atomic on an inaccessible page as a read. Async-signal-safe;
 * the library recorded the faulting instruction's kind when it handed the fault over
 * (the context's pc is its resume point by then). It must be given the siginfo (the same
 * address) and the context that fexmac_handle_fault was given for this delivery: it reads the
 * decision recorded there. Since 2.4.
 * A fault the library does not claim may carry a pc inside a back-patch stub (a short piece
 * of translated code outside any block that a misaligned ordered access runs through once
 * it has faulted; round 5): an embedder that inspects the pc must not assume it lies in a
 * translated block. */
FEXMAC_EXPORT int fexmac_fault_access(int signal, const siginfo_t* info, const void* ucontext);

#ifdef __cplusplus
}
#endif

#endif /* FEXMAC_H */
