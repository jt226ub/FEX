/* SPDX-License-Identifier: MIT */
/* fexmac 2.4: the fourth independent review's hook-driven probes of round 5, item 1b
 * (written by the reviewer, adopted with its hook fexmac_testing_set_misaligned_early_hook).
 *
 * atomic-f6: the F6 interleaving in the MISALIGNED-ATOMIC path. Thread A's locked add
 * crosses a 16-byte boundary on RWX page P (no code translated from P yet): an alignment
 * fault. The fault hook (after the entry look at the limit) arms a write-watch on P (an
 * embedder re-arming); the early hook (in HandleMisalignedAtomic, after the
 * code-protection look) lets thread B translate a function on P for the first time (its
 * protection waits for A's emulation) and a host thread C lift the watch (waits too).
 * Then the host refuses the store (the watch), the handler drops its emulation count,
 * finds no limit any more, waits for B's and C's changes, and asks the host again: the
 * refusal is now B's code protection. x86: the store completes. */
#include "TestSupport.h"
#include "fexmac_testing.h"

#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define P16K 0x4000ull
static uint64_t A(const void* P) { return (uint64_t)(uintptr_t)P; }
static void MovImm(uint8_t** P, int Reg, uint64_t V) {
  *(*P)++ = 0x48;
  *(*P)++ = (uint8_t)(0xB8 + Reg);
  memcpy(*P, &V, 8);
  *P += 8;
}
static void Put(uint8_t** P, const uint8_t* B, size_t N) {
  memcpy(*P, B, N);
  *P += N;
}

static uint8_t *Page, *Data;
static fexmac_context* Ctx;
static _Atomic int FaultFired, EarlyFired, Lifting;
static pthread_t Lifter;
static void* Lift(void* Arg) {
  (void)Arg;
  atomic_store(&Lifting, 1);
  fexmac_memory_limit(Ctx, A(Page), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  return NULL;
}
static void FaultHook(void* Address) {
  if ((uint8_t*)Address >= Page && (uint8_t*)Address < Page + P16K && !atomic_exchange(&FaultFired, 1)) {
    fexmac_memory_limit(Ctx, A(Page), P16K, FEXMAC_PROT_READ);
  }
}
static void EarlyHook(void) {
  if (!atomic_load(&FaultFired) || atomic_exchange(&EarlyFired, 1)) {
    return;
  }
  ((volatile uint64_t*)Data)[0] = 1; /* B translates its function on P now */
  usleep(30000);
  pthread_create(&Lifter, NULL, Lift, NULL);
  usleep(30000);
}
struct Runner {
  fexmac_thread* Thread;
  fexmac_stop Stop;
  pthread_t Host;
};
static void* RunIt(void* Arg) {
  struct Runner* R = Arg;
  R->Stop = Run(R->Thread);
  return NULL;
}

static void ApplyMutant(void) {
  const char* M = getenv("PASS5_MUTANT");
  if (M && !strcmp(M, "no-code-write-recheck")) fexmac_testing_no_code_write_recheck(1);
  if (M && !strcmp(M, "no-refusal-reclassification")) fexmac_testing_no_code_write_recheck(2);
  if (M && !strcmp(M, "release-no-wait")) fexmac_testing_break_release(1);
}
static void TestAtomicF6(void) {
  ApplyMutant();
  uint8_t* Code = MapGuestMemory(P16K);
  Page = MapGuestMemory(P16K);
  Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  Page[0x100] = 0xC3;
  /* A: mov rcx, P+0x80c; mov eax, 1; lock add [rcx], rax (crosses 16 bytes); hlt */
  uint8_t* P = Code;
  uint8_t* AEntry = P;
  MovImm(&P, RCX, A(Page) + 0x80C);
  const uint8_t A1[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xF0, 0x48, 0x01, 0x01, 0xF4};
  Put(&P, A1, sizeof(A1));
  /* B: mov rsi, data; mov rdi, P+0x100; spin: cmp qword [rsi],0; je spin; call rdi; mov qword [rsi+8],1; hlt */
  P = Code + 0x200;
  uint8_t* BEntry = P;
  MovImm(&P, RSI, A(Data));
  MovImm(&P, RDI, A(Page) + 0x100);
  const uint8_t B1[] = {0x48, 0x83, 0x3E, 0x00, 0x74, 0xFA, 0xFF, 0xD7, 0x48, 0xC7, 0x46, 0x08, 0x01, 0x00, 0x00, 0x00, 0xF4};
  Put(&P, B1, sizeof(B1));
  fexmac_install_fault_handlers();
  Ctx = CreateContext(NULL, NULL);
  fexmac_memory_map(Ctx, A(Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(Ctx, A(Page), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(Ctx, A(Data), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(Ctx, A(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  struct Runner RA = {.Thread = CreateThreadAt(Ctx, A(AEntry), A(Stack) + 0x8000)};
  struct Runner RB = {.Thread = CreateThreadAt(Ctx, A(BEntry), A(Stack) + 0x18000)};
  pthread_create(&RB.Host, NULL, RunIt, &RB);
  usleep(20000);
  fexmac_testing_set_fault_hook(FaultHook);
  fexmac_testing_set_misaligned_early_hook(EarlyHook);
  pthread_create(&RA.Host, NULL, RunIt, &RA);
  pthread_join(RA.Host, NULL);
  fexmac_testing_set_misaligned_early_hook(NULL);
  fexmac_testing_set_fault_hook(NULL);
  ((volatile uint64_t*)Data)[0] = 1;
  pthread_join(RB.Host, NULL);
  if (atomic_load(&EarlyFired)) {
    pthread_join(Lifter, NULL);
  }
  uint64_t V;
  memcpy(&V, Page + 0x80C, 8);
  printf("  hooks: fault %d early %d; A stop %d (access %u, reserved %u, fault 0x%llx), value %llu; B stop %d; code writes %llu\n",
         atomic_load(&FaultFired), atomic_load(&EarlyFired), RA.Stop.reason, RA.Stop.access, RA.Stop.reserved,
         (unsigned long long)RA.Stop.fault_address, (unsigned long long)V, RB.Stop.reason,
         (unsigned long long)fexmac_memory_code_write_count(Ctx));
  Check(atomic_load(&EarlyFired), "the interleaving was produced");
  Check(RA.Stop.reason == FEXMAC_STOP_HALT && V == 1, "the allowed misaligned atomic store completed (not reported as a guest fault)");
  fexmac_thread_destroy(RA.Thread);
  fexmac_thread_destroy(RB.Thread);
  fexmac_context_destroy(Ctx);
}

/* window-race: fexmac_memory_write_begin decides which pages to move to byte checks in one
 * hold of the locks and opens the window in another. A page first translated between the
 * two (here: the only guest thread X reaches it right after its safe point) is not moved:
 * the window makes it writable with X's fresh translation unchecked and no resync asked
 * (the begin's discard does not resync), so X's stores to its own next instruction during
 * the window are not seen. Hooks: the post-change hook (inside the begin's first section)
 * releases X's spin; the mark hook holds X's translation of P 50 ms, so the begin's second
 * section runs after it. Required (fexmac.h, write_begin): X's own code writes are seen. */
static uint8_t *WQ, *WP, *WData, *WWatch;
static fexmac_context* WCtx;
static struct sigaction WPrevious[2];
static _Atomic int WArmed, WPosted, WMarked;
static void WHandler(int Signal, siginfo_t* Info, void* Uc) {
  if ((uint8_t*)Info->si_addr >= WWatch && (uint8_t*)Info->si_addr < WWatch + P16K) {
    /* Thread Y in the embedder's write-watch handler: the begin's safe-point wait waits
     * for it; it returns once X's translation of P is being held. */
    for (int i = 0; i < 400 && !atomic_load(&WMarked); ++i) {
      usleep(1000);
    }
    usleep(10000);
    fexmac_memory_limit(WCtx, A(WWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  struct sigaction* Previous = &WPrevious[Signal == SIGBUS];
  if (Previous->sa_flags & SA_SIGINFO) {
    Previous->sa_sigaction(Signal, Info, Uc);
  } else {
    signal(Signal, SIG_DFL);
  }
}

static void WPostHook(fexmac_context* C) {
  (void)C;
  if (atomic_load(&WArmed) && !atomic_exchange(&WPosted, 1)) {
    ((volatile uint64_t*)WData)[0] = 1;
  }
}
static void WMarkHook(uint64_t Start, uint64_t Length, void* User) {
  (void)Length;
  (void)User;
  if (atomic_load(&WPosted) && Start >= A(WP) && Start < A(WP) + P16K && !atomic_exchange(&WMarked, 1)) {
    usleep(50000);
  }
}
static void TestWindowRace(void) {
  ApplyMutant();
  uint8_t* Both = MapGuestMemory(2 * P16K);
  WQ = Both;
  WP = Both + P16K;
  WData = MapGuestMemory(P16K);
  WWatch = MapGuestMemory(P16K);
  uint8_t* YCode = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = WHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &WPrevious[0]);
  sigaction(SIGBUS, &Action, &WPrevious[1]);
  /* Y (R+X): mov rsi, data; spin: cmp qword [rsi+16],0; je spin; mov rdx, watch; mov qword [rdx], 1; hlt */
  uint8_t* PY = YCode;
  MovImm(&PY, RSI, A(WData));
  const uint8_t Y1[] = {0x48, 0x83, 0x7E, 0x10, 0x00, 0x74, 0xF9};
  Put(&PY, Y1, sizeof(Y1));
  MovImm(&PY, RDX, A(WWatch));
  const uint8_t Y2[] = {0x48, 0xC7, 0x02, 0x01, 0x00, 0x00, 0x00, 0xF4};
  Put(&PY, Y2, sizeof(Y2));
  /* Q: mov rsi, data; spin: cmp qword [rsi],0; je spin; mov rdi, P; jmp rdi */
  uint8_t* P = WQ;
  MovImm(&P, RSI, A(WData));
  const uint8_t Q1[] = {0x48, 0x83, 0x3E, 0x00, 0x74, 0xFA};
  Put(&P, Q1, sizeof(Q1));
  MovImm(&P, RDI, A(WP));
  const uint8_t Q2[] = {0xFF, 0xE7};
  Put(&P, Q2, sizeof(Q2));
  /* P: mov ecx, 3000000; xor ebx, ebx; xor edx, edx;
   * loop: inc dl; mov [rip+1], dl; mov al, 0; cmp al, dl; je ok; inc ebx; ok: dec ecx; jnz loop;
   *       mov [rsi+8], rbx; hlt */
  P = WP;
  /* spin2: cmp qword [rsi+24], 0; je spin2 (released after write_begin returned; the same translation) */
  const uint8_t P0[] = {0x48, 0x83, 0x7E, 0x18, 0x00, 0x74, 0xF9};
  Put(&P, P0, sizeof(P0));
  const uint8_t P1[] = {0xB9, 0xC0, 0xC6, 0x2D, 0x00, 0x31, 0xDB, 0x31, 0xD2};
  Put(&P, P1, sizeof(P1));
  uint8_t* Loop = P;
  const uint8_t P2[] = {0xFE, 0xC2, 0x88, 0x15, 0x01, 0x00, 0x00, 0x00, 0xB0, 0x00, 0x38, 0xD0, 0x74, 0x02, 0xFF, 0xC3, 0xFF, 0xC9, 0x75};
  Put(&P, P2, sizeof(P2));
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  const uint8_t P3[] = {0x48, 0x89, 0x5E, 0x08, 0xF4};
  Put(&P, P3, sizeof(P3));
  fexmac_install_fault_handlers();
  WCtx = CreateContext(NULL, NULL);
  fexmac_memory_map(WCtx, A(Both), 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(WCtx, A(WData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(WCtx, A(WWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(WCtx, A(YCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(WCtx, A(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_limit(WCtx, A(WWatch), P16K, FEXMAC_PROT_READ);
  struct Runner RX = {.Thread = CreateThreadAt(WCtx, A(WQ), A(Stack) + 0x8000)};
  struct Runner RY = {.Thread = CreateThreadAt(WCtx, A(YCode), A(Stack) + 0x18000)};
  const int WithY = getenv("R4_NO_Y") == NULL;
  fexmac_testing_set_post_change_hook(WPostHook);
  fexmac_testing_set_mark_executable_hook(WMarkHook, NULL);
  pthread_create(&RX.Host, NULL, RunIt, &RX);
  if (WithY) {
    pthread_create(&RY.Host, NULL, RunIt, &RY);
  }
  usleep(30000); /* X spins in Q's translation (Q holds translated code) */
  ((volatile uint64_t*)WData)[2] = 1; /* Y: into the write-watch handler (held until X's translation of P) */
  usleep(10000);
  atomic_store(&WArmed, 1);
  const fexmac_result R = fexmac_memory_write_begin(WCtx, A(WQ) + 0x3000, P16K); /* the last 4K of Q and the first 12K of P */
  ((volatile uint64_t*)WData)[3] = 1; /* X: start storing into its own code */
  WP[0x2000] = 0x90; /* fifth pass: the embedder's own write, inside the window's range on P */
  usleep(20000); /* the window: the embedder's write would be here */
  fexmac_memory_write_end(WCtx, A(WQ) + 0x3000, P16K);
  pthread_join(RX.Host, NULL);
  if (WithY) {
    pthread_join(RY.Host, NULL);
  }
  fexmac_testing_set_mark_executable_hook(NULL, NULL);
  fexmac_testing_set_post_change_hook(NULL);
  const uint64_t Stale = ((volatile uint64_t*)WData)[1];
  fexmac_translation_counters Cn;
  memset(&Cn, 0, sizeof(Cn));
  Cn.struct_size = sizeof(Cn);
  fexmac_context_get_counters(WCtx, &Cn);
  printf("  blocks compiled %llu, byte-checked %llu\n", (unsigned long long)Cn.blocks_compiled, (unsigned long long)Cn.blocks_byte_checked);
  printf("  begin %d; posted %d, mark held %d; X stop %d; stale iterations %llu of 3000000; code writes %llu\n", (int)R, atomic_load(&WPosted),
         atomic_load(&WMarked), RX.Stop.reason, (unsigned long long)Stale, (unsigned long long)fexmac_memory_code_write_count(WCtx));
  Check(atomic_load(&WPosted) && atomic_load(&WMarked), "P was first translated between the begin's move and its window");
  Check(RX.Stop.reason == FEXMAC_STOP_HALT && Stale == 0, "the guest thread's own code writes during the window are seen");
  fexmac_thread_destroy(RX.Thread);
  fexmac_context_destroy(WCtx);
}

static const struct Subtest Subtests[] = {
  {"atomic-f6", TestAtomicF6, 0, NULL, NULL, 0},
  {"window-race", TestWindowRace, 0, NULL, NULL, 0},
};
int main(int argc, char** argv) {
  /* 300 s: window-race runs 3,000,000 byte-checked iterations, 45 s as built at load 9 and 65 s in an
   * assertions-enabled build (round 5 integration: 60 s killed it there). */
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), 300);
}
