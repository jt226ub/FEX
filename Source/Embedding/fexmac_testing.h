/* SPDX-License-Identifier: MIT */
/*
 * Test-only hooks of the fexmac library. They exist only in the fexmac_testing build of
 * the library (compiled with FEXMAC_TESTING), never in the production static library,
 * standalone archive or dylib.
 */
#ifndef FEXMAC_TESTING_H
#define FEXMAC_TESTING_H

#include "fexmac.h"

#ifdef __cplusplus
extern "C" {
#endif

/* While enabled, the library's own SIGBUS/SIGSEGV handler adds 1 to *fired (if not
 * NULL) and then deliberately writes to an inaccessible page on entry, standing in for a
 * bug inside the handler. */
FEXMAC_EXPORT void fexmac_testing_fault_inside_handler(int enable, volatile uint32_t* fired);

/* While enabled, the library's handler logs a core message ("test message from the
 * fault handler") while it handles a fault, to show that such messages never reach the
 * log callback. */
FEXMAC_EXPORT void fexmac_testing_log_from_fault_handler(int enable);

/* Called (NULL to stop) in fexmac_handle_fault just before the core handles a
 * misaligned access (and may take its patch or split-lock lock), with the signal mask that
 * handling runs with. */
FEXMAC_EXPORT void fexmac_testing_set_misaligned_hook(void (*hook)(void));
/* Called (NULL to stop) in the misaligned-atomic path after its look at the library's code
 * write protection and before the host is asked whether it allows the access (in the signal
 * handler, the emulation count held). */
FEXMAC_EXPORT void fexmac_testing_set_misaligned_early_hook(void (*hook)(void));

/* Called inside fexmac_invalidate while the core's invalidation lock is held (NULL to
 * stop), to observe the signal mask there. */
FEXMAC_EXPORT void fexmac_testing_set_invalidation_hook(void (*hook)(void));

/* The inaccessible guard pages of a thread: the low and high guard of its call/return
 * stack, and the page after its translator scratch buffer while a translation is being
 * emitted (0 otherwise: the core disarms it when a block is emitted). */
FEXMAC_EXPORT void fexmac_testing_guard_pages(fexmac_thread* thread, uint64_t* callret_low, uint64_t* callret_high, uint64_t* scratch);

/* While page is not NULL, the library makes that host page inaccessible (mprotect
 * PROT_NONE) right after checking a misaligned atomic's memory and before the core
 * emulates it: the race with a raw mprotect by the embedder that the contract excludes. */
FEXMAC_EXPORT void fexmac_testing_protect_before_emulation(void* page);

/* The translator's scratch buffer on a thread: how many times a translation restarted
 * because the buffer was too small (in total since the thread was created), and the
 * largest buffer, in bytes, a translation may ask for before the core stops trying and
 * reports the block untranslatable (0: the core's default). */
FEXMAC_EXPORT uint64_t fexmac_testing_scratch_overflows(fexmac_thread* thread);
FEXMAC_EXPORT void fexmac_testing_set_scratch_limit(fexmac_thread* thread, uint64_t limit);
/* The scratch-buffer bytes per IR node the translator starts each translation with
 * (0: the core's default, 24). A small value makes translations overflow many times. */
FEXMAC_EXPORT void fexmac_testing_set_scratch_start(fexmac_thread* thread, uint32_t bytes_per_node);

/* The guard page after the code buffer the thread is writing to (0 if none), and a
 * deliberate overrun of that buffer: with the calling thread switched to writable, as
 * the translator is when it copies code in, a 64-byte copy starting 32 bytes before the
 * buffer's end. Call it on the thread's own host thread while it runs (from a system
 * call callback), as the core would; it does not return. */
FEXMAC_EXPORT uint64_t fexmac_testing_code_buffer_guard(fexmac_thread* thread);
/* Bytes used and usable in the code buffer the thread writes to; setting the bytes used
 * (a multiple of 16, at most the usable size), as if that much code were there. */
FEXMAC_EXPORT void fexmac_testing_code_buffer_use(fexmac_thread* thread, uint64_t* used, uint64_t* usable);
FEXMAC_EXPORT void fexmac_testing_set_code_buffer_used(fexmac_thread* thread, uint64_t used);
/* The next `count` code buffers the context tries to make fail, as if mmap had. */
FEXMAC_EXPORT fexmac_result fexmac_testing_fail_code_buffers(fexmac_context* context, int count);
/* The next `count` code buffers the context makes get their memory, but the mapping of
 * their guard page fails: the request is made at a misaligned address, so the kernel
 * refuses it and the library's real failure path (free the buffer, report) runs. */
FEXMAC_EXPORT fexmac_result fexmac_testing_fail_code_buffer_guards(fexmac_context* context, int count);
/* Whether the fault handler would take a SIGSEGV/SIGBUS with this siginfo and signal
 * context (whose pc points at readable memory holding an instruction) for a signal sent
 * from outside (1) rather than a fault (0). For decoding cases this host cannot execute. */
FEXMAC_EXPORT int fexmac_testing_is_sent_signal(const siginfo_t* info, const void* ucontext);
/* The same decision for a signal arriving inside the library's own fault handling (where a
 * SIGBUS whose translation or access-flag fault the protection now allows is taken for
 * resolved). Neither call records a decision; the first reads one recorded in `info`. */
FEXMAC_EXPORT int fexmac_testing_is_sent_signal_nested(const siginfo_t* info, const void* ucontext);
/* The whole decision for a signal: bit 0 sent, bit 1 resolved (taken for sent by inference:
 * dropped when nobody handles the signal), bit 2 run again (a real fault delivered on top of
 * another signal's handler call that has not started: nothing is done, the instruction
 * faults again when that handler returns). nested: as inside the library's own handling.
 * fexmac_testing_classify decides afresh and records nothing; fexmac_testing_decide decides
 * as the library's own handler does: it reads a decision recorded in `info`, records its
 * own, and marks a SIGBUS waiting under a real SIGSEGV as sent. */
FEXMAC_EXPORT int fexmac_testing_classify(const siginfo_t* info, const void* ucontext, int nested);
FEXMAC_EXPORT int fexmac_testing_decide(siginfo_t* info, void* ucontext, int nested);
/* Called (NULL to stop) by the library's own signal handler (fexmac_install_fault_handlers)
 * when it has decided what a signal is that arrived outside its handling, before it acts on
 * the decision: a test changes the mapping here to show that the decision is not made again. */
FEXMAC_EXPORT void fexmac_testing_set_decided_hook(void (*hook)(void* fault_address));
/* Called (NULL to stop) by the library's own signal handler for every signal that arrives
 * while the thread is inside the library's fault handling, with what it does with it:
 * deferred 1 (raised again when the handling is left, or dropped), 0 (taken for a fault of
 * the handling itself: the default action is restored). Runs inside the signal handler. */
FEXMAC_EXPORT void fexmac_testing_set_nested_hook(void (*hook)(int signal, int deferred));
/* What the library's own signal handler did with one SIGSEGV or SIGBUS: the interrupted pc,
 * the fault address and syndrome of its context when it arrived, the decision (as
 * fexmac_testing_classify), and the outcome. Reported through the hook (NULL to stop), which
 * runs inside the signal handler, just before the previous handler is called if it is. */
typedef struct fexmac_testing_delivery {
  int signal;
  int nested; /* arrived inside the library's own fault handling */
  int decision;
  int outcome;
  uint64_t pc;
  uint64_t far;
  uint32_t esr;
} fexmac_testing_delivery;
enum {
  FEXMAC_TESTING_DELIVERY_HANDED_ON = 1,      /* the previous handler is called with it */
  FEXMAC_TESTING_DELIVERY_HANDLED = 2,        /* the library took it for one of its faults */
  FEXMAC_TESTING_DELIVERY_RUN_AGAIN = 3,      /* nothing done: the fault's own signal on top of a handler call */
  FEXMAC_TESTING_DELIVERY_DROPPED = 4,        /* taken for sent, nobody to hand it to */
  FEXMAC_TESTING_DELIVERY_DEFERRED = 5,       /* raised again when the handling is left */
  FEXMAC_TESTING_DELIVERY_DEFAULT_ACTION = 6, /* the default action restored (and, for a sent one, the signal sent again) */
};
FEXMAC_EXPORT void fexmac_testing_set_delivery_hook(void (*hook)(const fexmac_testing_delivery* delivery));
/* The return address inside the kernel's signal trampoline that fexmac_install_fault_handlers
 * learned (a handler call that has not started has its pc less than 256 bytes before it), or
 * 0 if it has not. */
FEXMAC_EXPORT uint64_t fexmac_testing_signal_trampoline(void);
FEXMAC_EXPORT void fexmac_testing_overrun_code_buffer(fexmac_thread* thread);

/* Logs a core message at info level, outside any fault handler. */
FEXMAC_EXPORT void fexmac_testing_log(const char* message);

/* Code generation state that the configuration does not carry, for the code cache tests:
 * a thunk trampoline (a custom IR handler) at `entry` jumping to `target`; the host
 * claiming hardware x86 memory ordering; instructions forced to TSO. */
FEXMAC_EXPORT fexmac_result fexmac_testing_add_thunk_trampoline(fexmac_context* context, uint64_t entry, uint64_t target);
FEXMAC_EXPORT fexmac_result fexmac_testing_set_hardware_tso(fexmac_context* context, int supported);

/* The RCPC levels the context's host features record (FEAT_LRCPC, FEAT_LRCPC2,
 * FEAT_LRCPC3), each 0 or 1. LRCPC3 is used only by VECTORTSOLRCPC3 (never executed). */
FEXMAC_EXPORT fexmac_result fexmac_testing_rcpc_features(fexmac_context* context, int* rcpc, int* rcpc2, int* rcpc3);
/* The next context created records FEAT_LRCPC3 in its host features whatever the host
 * reports (only so that code using FEAT_LRCPC3 can be translated and inspected: running
 * it on a host without the feature raises SIGILL). */
FEXMAC_EXPORT void fexmac_testing_force_lrcpc3_next_context(void);
FEXMAC_EXPORT fexmac_result fexmac_testing_force_tso(fexmac_context* context, uint64_t begin, uint64_t end, uint64_t instruction);

/* Called (NULL to stop) where the core reports guest code it starts executing, which is
 * after a block is compiled and before it is stored in the code cache. */
FEXMAC_EXPORT void fexmac_testing_set_mark_executable_hook(void (*hook)(uint64_t start, uint64_t length, void* user_data), void* user_data);

/* The ordering switch (option TSODEFERRED): the TSO emulation the core translates with
 * now (bit 0 scalar, 1 vector, 2 string instructions), and counts since the context was
 * created: stats[0] switches, [1] threads that acknowledged at a resync, [2] at a system
 * call or the end of a run, [3] at the start of a run, [4] waits by
 * fexmac_thread_run or fexmac_context_mark_memory_shared for acknowledgements. */
FEXMAC_EXPORT fexmac_result fexmac_testing_ordering_state(fexmac_context* context, uint32_t* effective, uint64_t stats[5]);

/* Deliberately wrong ordering switches, to show the switch tests can fail (0: correct).
 * NO_WAIT: running threads are neither asked to resync nor waited for, so a new thread
 * may run while another keeps running code made without ordering. NO_DISCARD: the
 * translations are kept. KEEP_CALLRET: call/return stacks are not cleared. */
#define FEXMAC_TESTING_ORDERING_NO_WAIT 1u
#define FEXMAC_TESTING_ORDERING_NO_DISCARD 2u
#define FEXMAC_TESTING_ORDERING_KEEP_CALLRET 4u
FEXMAC_EXPORT void fexmac_testing_break_ordering_switch(uint32_t flags);

/* The thread's call/return stack pointer as the frame holds it (meaningful while the
 * thread is stopped or in a host function, where translated code has written it back). */
FEXMAC_EXPORT uint64_t fexmac_testing_callret_sp(fexmac_thread* thread);

/* Barriers executed at the guest/host boundary (into host code, into guest code) since
 * the process started: only while ordering emulation is in effect. */
FEXMAC_EXPORT void fexmac_testing_boundary_barriers(uint64_t* into_host, uint64_t* into_guest);

/* 2.4, protection ownership: called (NULL to stop) inside the library's one function
 * that applies a host page's protection, after it computed the protection and before its
 * mprotect, holding the page's lock with asynchronous signals blocked: the moment a
 * concurrent change would make the computed protection stale. The hook must not call
 * fexmac_memory_limit on the same page itself (that would wait for its own lock); it may
 * have another thread make the call. */
FEXMAC_EXPORT void fexmac_testing_set_apply_hook(void (*hook)(uint64_t host_page, void* user_data), void* user_data);
/* A deliberately broken protocol, to show the ownership test can fail: the page lock is
 * not taken (the computation and the mprotect of two appliers may interleave). */
FEXMAC_EXPORT void fexmac_testing_apply_without_page_lock(int enable);
/* Called inside fexmac_memory_changed's announcement (Memory.cpp, PostChange) before the
 * range is stored and the count that publishes it is raised; may call the library
 * (fexmac_memory_changed_wait, say). NULL removes it. */
FEXMAC_EXPORT void fexmac_testing_set_post_change_hook(void (*hook)(fexmac_context* context));

/* Called inside fexmac_handle_fault after its first look at the embedder's limit found
 * the fault not the embedder's, before the library's own handling (in the signal
 * handler: async-signal-safe calls only). NULL removes it. */
FEXMAC_EXPORT void fexmac_testing_set_fault_hook(void (*hook)(void* fault_address));

/* Called inside fexmac_handle_fault's guest-fault path after the classification found an
 * allowed access's fault not stale, before the final checks (in the signal handler:
 * async-signal-safe calls only). NULL removes it. */
FEXMAC_EXPORT void fexmac_testing_set_classify_hook(void (*hook)(void* fault_address));

/* Called inside fexmac_handle_fault when a guest store on a guest-writable page faulted
 * and the page was not write-protected for code when the library looked (in the signal
 * handler). NULL removes it. */
FEXMAC_EXPORT void fexmac_testing_set_not_code_protected_hook(void (*hook)(void* fault_address));

/* Whether code translated from address now would check its guest bytes before every
 * instruction (QueryGuestExecutableRange's answer): 1 yes, 0 no. */
FEXMAC_EXPORT int fexmac_testing_code_checked(fexmac_context* context, uint64_t address);

/* Fifth pass. Called (NULL to stop) by the one function that takes the library's code write
 * protection off a page (Memory.cpp, ReleaseCodeProtection) each time it is about to compare
 * the threads with the target, with no lock held; waiting is 1 when the caller waits for safe
 * points (a guest code write, a write window), 0 for the single look of a registration
 * change; and once more with 2 after the comparison found every thread past the target,
 * before the locks are taken to take the protection off. */
FEXMAC_EXPORT void fexmac_testing_set_release_hook(void (*hook)(int waiting));

/* Guest code at and above `address` reads as not executable to the translator (0: off): a
 * fetch then fails at a chosen byte, also in the middle of an instruction, as it does when a
 * page becomes inaccessible between two of the translator's reads. */
FEXMAC_EXPORT void fexmac_testing_set_fetch_end(fexmac_context* context, uint64_t address);

/* Discards the translations of the host pages of [address, address + size) through the
 * library's one locked-discard routine (Memory.cpp, WithCodeLocked) WITHOUT announcing it, as
 * a caller that forgot to would: the routine itself must then ask every thread for a safe
 * point when a page of the range is write-protected for code. */
FEXMAC_EXPORT void fexmac_testing_discard_translations(fexmac_context* context, uint64_t address, uint64_t size);

/* Called (NULL to stop) in the library's write to the guest stack for a guest call
 * (HostCall.inl, WriteGuestStack) between its look at the registration and its copy. */
FEXMAC_EXPORT void fexmac_testing_set_write_guest_stack_hook(void (*hook)(uint64_t address));

/* Deliberately wrong builds, to show the tests can fail. no_safe_point_for_embedder_faults:
 * mode 1, a thread whose fault is in the embedder's handler is left in the middle of its
 * block and counts as inside translated code (waited for, as before the fifth pass); mode 2,
 * it is left there and NOT waited for. no_code_write_recheck: the final classification of a
 * refused, allowed access does not ask whether the page was write-protected for code
 * meanwhile. break_release: the code write protection is taken off without waiting for, or
 * looking at, the other threads. */
FEXMAC_EXPORT void fexmac_testing_no_safe_point_for_embedder_faults(int mode);
FEXMAC_EXPORT void fexmac_testing_no_code_write_recheck(int mode); /* 2: nor whether the page's protection changed */
FEXMAC_EXPORT void fexmac_testing_break_release(int enable);
/* Every guest store to a write-protected page moves the page to byte checks, also a page
 * that holds no translation (not wrong: slower; for measuring). */
FEXMAC_EXPORT void fexmac_testing_always_move_to_checks(int enable);

/* The host-call registry's read path since the process started (round 5): lock
 * acquisitions made by a translation's lookups (HLE::SyscallHandler::HostCallAt and
 * HostCallInRange), and lookups that went past the registry's cheap filters to its exact
 * search. Either may be NULL. */
FEXMAC_EXPORT void fexmac_testing_host_call_registry_counts(uint64_t* reader_locks, uint64_t* exact_lookups);

/* Called (NULL to stop) on the thread concerned: where 0, in a host call right after the
 * point's binding is read; where 1, in the registry's lock-free site search right after it
 * has read the table; where 2, in a host call right before the binding is read. For tests that change the registry while a reader is there. */
FEXMAC_EXPORT void fexmac_testing_set_registry_pause(int where, void (*hook)(void));

/* The next `count` allocations of the host-call registry's own memory (its page filter,
 * table of sites and bindings) fail, as when the process is out of memory. */
FEXMAC_EXPORT void fexmac_testing_fail_registry_allocations(int count);

/* Discards translations of [address, address + size) WITHOUT the core's code invalidation
 * lock, which the core requires and checks: for the test that those checks change nothing
 * in a release build (they used to take the lock and keep it). */
FEXMAC_EXPORT fexmac_result fexmac_testing_invalidate_without_lock(fexmac_context* context, uint64_t address, uint64_t size);

/* Leaves an undo record (rsp only) set in the thread's state, as a stopped instruction
 * before round 5's fix could (for the tests that set_state and run entry clear it). */
FEXMAC_EXPORT void fexmac_testing_plant_undo_record(fexmac_thread* thread, uint64_t rsp);

/* 1 if the library and core were built with assertions (-DENABLE_ASSERTIONS=ON). */
FEXMAC_EXPORT int fexmac_testing_assertions_enabled(void);

/* Every block translated or loaded from the code cache from now on starts at an address
 * that is `remainder` modulo 128 (0 to 112, a multiple of 16; -1 to stop), so that a test
 * can place an instruction pair across a 128-byte line (fexmac_backpatch_test). */
FEXMAC_EXPORT void fexmac_testing_set_block_placement(int remainder);

/* The misaligned back-patch (core ArchHelpers/Arm64.cpp): counts since the process
 * started of stubs made, faults that found the stub already made by another thread, and
 * accesses emulated because no stub could be made. */
FEXMAC_EXPORT void fexmac_testing_backpatch_counts(uint64_t* made, uint64_t* reused, uint64_t* emulated);
/* Called (NULL to stop) from the fault handler at each step of making a stub: 1 the stub
 * written, 2 its instruction cache synchronised, 3 the slot patched to branch to it, 4
 * the slot's cache synchronised; address is the stub (1, 2) or the slot (3, 4). */
FEXMAC_EXPORT void fexmac_testing_set_backpatch_trace(void (*trace)(int step, uintptr_t address));

/* The next `count` thread creations fail to allocate their lookup cache, as if the address
 * space were exhausted (fexmac_thread_create must then return FEXMAC_ERROR_OUT_OF_MEMORY). */
FEXMAC_EXPORT void fexmac_testing_fail_lookup_caches(int count);

/* Whether the misaligned back-patch would give the ordered load at words[0] (words[1] the
 * store's slot, words[2] the store) a fused copy stub. */
FEXMAC_EXPORT int fexmac_testing_fused_store_matches(fexmac_thread* thread, const uint32_t* words);

#ifdef __cplusplus
}
#endif

#endif /* FEXMAC_TESTING_H */
