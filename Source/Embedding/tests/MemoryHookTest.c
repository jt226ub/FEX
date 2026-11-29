/* SPDX-License-Identifier: MIT */
/*
 * fexmac 2.4, protection ownership (fexmac_testing build): an embedder's limit call made
 * by another thread at the worst moment of one of the library's own protection changes,
 * between its computing a protection and applying it (fexmac_testing_set_apply_hook).
 * Required: once the embedder's call has returned, the host protection is within its
 * limit at every moment (not only eventually), and the last protection is the one
 * computed from both. Deterministic. MC_BREAK_PAGE_LOCK=1 runs it against the
 * deliberately broken protocol (fexmac_testing_apply_without_page_lock), which it must
 * catch.
 */
#include "TestSupport.h"
#include "fexmac_testing.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define P16K 0x4000ull

static int HostProt(uint64_t Address) {
  mach_vm_address_t Region = Address;
  mach_vm_size_t Size = 0;
  vm_region_basic_info_data_64_t Info;
  mach_msg_type_number_t Count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t Object = MACH_PORT_NULL;
  if (mach_vm_region(mach_task_self(), &Region, &Size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Info, &Count, &Object) != KERN_SUCCESS ||
      Region > Address) {
    return -1;
  }
  return Info.protection & (VM_PROT_READ | VM_PROT_WRITE);
}
static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

/* The other thread: on request, makes the limit call, then watches the page for 100 ms
 * and records every protection it sees that the limit forbids. */
static fexmac_context* HookContext;
static uint64_t HookPage;
static uint32_t HookLimit;
/* Host pages the helper's limit covers from HookPage (more than one: ApplyRange). */
static uint64_t HookPages = 1;
static _Atomic int Request, Returned, Violations, Fired;
static int Forbids(int Prot) {
  if (Prot < 0) {
    return 0;
  }
  if (!(HookLimit & FEXMAC_PROT_READ)) {
    return Prot != 0;
  }
  if (!(HookLimit & FEXMAC_PROT_WRITE)) {
    return (Prot & 2) != 0;
  }
  return 0;
}
static void* Helper(void* Arg) {
  (void)Arg;
  while (!atomic_load(&Request)) {
    usleep(100);
  }
  fexmac_memory_limit(HookContext, HookPage, HookPages * P16K, HookLimit);
  atomic_store(&Returned, 1);
  const uint64_t Start = NowNs();
  while (NowNs() - Start < 100000000ull) {
    if (Forbids(HostProt(HookPage))) {
      atomic_fetch_add(&Violations, 1);
    }
  }
  return NULL;
}
static void ApplyHook(uint64_t Page, void* User) {
  (void)User;
  if (Page != HookPage || atomic_exchange(&Fired, 1)) {
    return;
  }
  /* Let the other thread make its call now; give it 50 ms to finish (with the page lock
   * it cannot before this Apply has applied what it computed). */
  atomic_store(&Request, 1);
  const uint64_t Start = NowNs();
  while (!atomic_load(&Returned) && NowNs() - Start < 50000000ull) {
    usleep(100);
  }
}

static fexmac_thread* Setup(uint32_t Limit, int Translate) {
  uint8_t* Code = MapGuestMemory(HookPages * P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  Code[0] = 0xF4; /* hlt */
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  if (getenv("MC_BREAK_PAGE_LOCK")) {
    fexmac_testing_apply_without_page_lock(1);
    printf("  (deliberately broken: no page lock)\n");
  }
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Code, HookPages * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* Thread = CreateThreadAt(HookContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
  if (Translate) {
    Run(Thread);
  }
  HookPage = (uint64_t)(uintptr_t)Code;
  HookLimit = Limit;
  atomic_store(&Request, 0);
  atomic_store(&Returned, 0);
  atomic_store(&Violations, 0);
  atomic_store(&Fired, 0);
  return Thread;
}

/* The library takes its code write protection off (a write window: computes RW); the
 * other thread sets a read-only limit in between. */
static void TestLimitDuringUnprotect(void) {
  fexmac_thread* Thread = Setup(FEXMAC_PROT_READ, 1);
  Check(HostProt(HookPage) == 1, "translated code write-protected (R)");
  pthread_t T;
  pthread_create(&T, NULL, Helper, NULL);
  fexmac_testing_set_apply_hook(ApplyHook, NULL);
  CheckResult(fexmac_memory_write_begin(HookContext, HookPage, P16K), FEXMAC_OK, "a write window (the library computes RW)");
  fexmac_testing_set_apply_hook(NULL, NULL);
  pthread_join(T, NULL);
  Check(atomic_load(&Fired), "the limit call was made between the library's computing and applying");
  Check(atomic_load(&Violations) == 0, "after the limit call returned the page was never writable (%d samples writable)", atomic_load(&Violations));
  Check(HostProt(HookPage) == 1, "the page ends read-only, the limit's (got %d)", HostProt(HookPage));
  fexmac_memory_write_end(HookContext, HookPage, P16K);
  Check(HostProt(HookPage) == 1, "still within the limit after the window");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(HookContext);
}

/* The same with a limit over two host pages (applied in one batch, ApplyRange): the review
 * of 1b found nothing that caught a multi-page limit applied without the page locks. */
static void TestRangeLimitDuringUnprotect(void) {
  HookPages = 2;
  TestLimitDuringUnprotect();
}

/* The library protects translated code (computes R); the other thread sets a no-access
 * limit in between. */
static void TestLimitDuringProtect(void) {
  fexmac_thread* Thread = Setup(FEXMAC_PROT_NONE, 0);
  pthread_t T;
  pthread_create(&T, NULL, Helper, NULL);
  fexmac_testing_set_apply_hook(ApplyHook, NULL);
  const fexmac_stop Stop = Run(Thread); /* translating protects the page */
  fexmac_testing_set_apply_hook(NULL, NULL);
  pthread_join(T, NULL);
  Check(atomic_load(&Fired), "the limit call was made while the library was protecting the page");
  Check(Stop.reason == FEXMAC_STOP_HALT || Stop.reason == FEXMAC_STOP_GUEST_FAULT, "the run ended (stop %d)", Stop.reason);
  Check(atomic_load(&Violations) == 0, "after the limit call returned the page was never accessible (%d samples)", atomic_load(&Violations));
  Check(HostProt(HookPage) == 0, "the page ends inaccessible, the limit's (got %d)", HostProt(HookPage));
  fexmac_memory_limit(HookContext, HookPage, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(HookContext);
}

/* The other thread lifts a limit while the library applies a guest mprotect to the page:
 * the guest's protection ends in place. */
static void TestLiftDuringGuestProtect(void) {
  fexmac_thread* Thread = Setup(FEXMAC_PROT_READ | FEXMAC_PROT_WRITE, 1);
  fexmac_memory_limit(HookContext, HookPage, P16K, FEXMAC_PROT_NONE);
  Check(HostProt(HookPage) == 0, "limited to no access");
  pthread_t T;
  pthread_create(&T, NULL, Helper, NULL);
  fexmac_testing_set_apply_hook(ApplyHook, NULL);
  fexmac_memory_protect(HookContext, HookPage, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_testing_set_apply_hook(NULL, NULL);
  pthread_join(T, NULL);
  Check(atomic_load(&Fired), "the limit was lifted while the library applied the guest's mprotect");
  Check(HostProt(HookPage) == 3, "the page ends RW, the guest's (got %d; 0 is the stale limited value)", HostProt(HookPage));
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(HookContext);
}

/* A stop request made at the moment a thread finishes a store to write-protected code
 * (between the library's making the interrupt page writable again and its looking at the
 * requests) must not be lost: the run must stop with FEXMAC_STOP_REQUESTED, not run to its
 * end. Before round 5 the requests were read first and the page made writable after,
 * which lost a request made in between. */
static fexmac_thread* FinishThread;
static _Atomic int FinishFired;
static void FinishHook(fexmac_thread* Thread) {
  if (Thread == FinishThread && !atomic_exchange(&FinishFired, 1)) {
    fexmac_thread_request_stop(Thread);
  }
}
static void TestRequestDuringCodeWriteFinish(void) {
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* Slot = Code + 0x1000;
  Slot[0] = 0xB8;
  memset(Slot + 1, 0, 4);
  Slot[5] = 0xC3;
  /* mov rdi, slot; call rdi (translates the slot: the page is write-protected);
   * mov byte [rdi+1], 7 (one code write); mov ecx, 100000000; loop: dec rcx; jnz loop; hlt
   * After the one code write nothing else protects the interrupt page: a lost request is
   * never answered and the loop runs to its hlt. */
  uint8_t* P = Code;
  *P++ = 0x48;
  *P++ = 0xBF;
  const uint64_t S = (uint64_t)(uintptr_t)Slot;
  memcpy(P, &S, 8);
  P += 8;
  const uint8_t Body[] = {0xFF, 0xD7, 0xC6, 0x47, 0x01, 0x07, 0xB9, 0x00, 0xE1, 0xF5, 0x05, 0x48, 0xFF, 0xC9, 0x75, 0xFB, 0xF4};
  memcpy(P, Body, sizeof(Body));
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Code, 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  FinishThread = CreateThreadAt(HookContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
  fexmac_testing_set_finish_code_write_hook(FinishHook);
  const fexmac_stop Stop = Run(FinishThread);
  fexmac_testing_set_finish_code_write_hook(NULL);
  const fexmac_x86_state St = GetState(FinishThread);
  printf("  stop %d at code + %#llx (the instruction after the code write is at + 0x10), rcx %llu (100,000,000 if the loop ran)\n", Stop.reason,
         (unsigned long long)(Stop.instruction_address - (uint64_t)(uintptr_t)Code), (unsigned long long)St.gpr[RCX]);
  Check(atomic_load(&FinishFired), "the request was made while the code write finished");
  Check(Stop.reason == FEXMAC_STOP_REQUESTED, "the run stopped for the request (it was not lost)");
  fexmac_thread_destroy(FinishThread);
  fexmac_context_destroy(HookContext);
}


/* A context's second guest thread converts its write-protected code to byte checks
 * (EnterMultiThreadedSMC) while the first thread rewrites its own code in a loop. The
 * hook holds the conversion for 50 ms after the pages are marked and before their
 * translations are discarded: if the page were writable then (the order before the
 * fix), the first thread's stores would no longer fault and it would call the slot's old
 * translation, still in its lookup cache: stale iterations. Required: none. */
static volatile uint64_t* ConvertSum;
static uint64_t ConvertSumBefore, ConvertSumAfter;
static void ConvertHook(void) {
  ConvertSumBefore = *ConvertSum;
  usleep(50000);
  ConvertSumAfter = *ConvertSum;
}
static fexmac_thread* ConvertThread;
static fexmac_stop ConvertStop;
static void* ConvertRunner(void* Arg) {
  (void)Arg;
  ConvertStop = Run(ConvertThread);
  return NULL;
}
static void TestSMCConversionWhileWriting(void) {
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* Slot = Code + 0x1000;
  Slot[0] = 0xB8; /* mov eax, imm32; ret */
  memset(Slot + 1, 0, 4);
  Slot[5] = 0xC3;
  enum { Iterations = 1500 };
  /* mov rdi, slot; mov rsi, data; mov ecx, N
   * loop: (delay); mov [rdi+1], cl; call rdi; add [rsi], rax; cmp al, cl; je ok;
   * inc qword [rsi+8]; ok: dec rcx; jnz loop; hlt */
  uint8_t* P = Code;
  const uint64_t S = (uint64_t)(uintptr_t)Slot, D = (uint64_t)(uintptr_t)Data;
  *P++ = 0x48, *P++ = 0xBF, memcpy(P, &S, 8), P += 8;
  *P++ = 0x48, *P++ = 0xBE, memcpy(P, &D, 8), P += 8;
  const uint32_t N = Iterations;
  *P++ = 0xB9, memcpy(P, &N, 4), P += 4;
  /* Before each store a delay loop (mov edx, imm32; d: dec edx; jnz d), so that the
   * thread is mostly running translated code, not handling its code write, when the
   * conversion starts (mov edx, 2,000,000: about 1 ms). */
  const uint8_t Loop[] = {0xBA, 0x80, 0x84, 0x1E, 0x00, 0xFF, 0xCA, 0x75, 0xFC, 0x88, 0x4F, 0x01, 0xFF, 0xD7, 0x48, 0x01, 0x06,
                          0x38, 0xC8, 0x74, 0x04, 0x48, 0xFF, 0x46, 0x08, 0x48, 0xFF, 0xC9, 0x75, 0xE2, 0xF4};
  memcpy(P, Loop, sizeof(Loop));
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Code, 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Data, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  ConvertThread = CreateThreadAt(HookContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
  pthread_t T;
  pthread_create(&T, NULL, ConvertRunner, NULL);
  const uint64_t Start = NowNs();
  while (fexmac_memory_code_write_count(HookContext) < 100 && NowNs() - Start < 10000000000ull) {
    usleep(100);
  }
  ConvertSum = (volatile uint64_t*)Data;
  fexmac_testing_set_smc_convert_hook(ConvertHook);
  fexmac_thread* Second = NULL;
  fexmac_thread_create(HookContext, &Second);
  fexmac_testing_set_smc_convert_hook(NULL);
  pthread_join(T, NULL);
  uint64_t Sum, Bad;
  memcpy(&Sum, Data, 8);
  memcpy(&Bad, Data + 8, 8);
  uint64_t Expected = 0;
  for (uint64_t C = Iterations; C > 0; --C) {
    Expected += C & 0xFF;
  }
  printf("  the guest's sum moved by %llu while the conversion was held\n", (unsigned long long)(ConvertSumAfter - ConvertSumBefore));
  printf("  stop %d, %llu stale iterations, sum %llu (x86 %llu), code writes %llu\n", ConvertStop.reason, (unsigned long long)Bad,
         (unsigned long long)Sum, (unsigned long long)Expected, (unsigned long long)fexmac_memory_code_write_count(HookContext));
  Check(ConvertStop.reason == FEXMAC_STOP_HALT && Bad == 0 && Sum == Expected,
        "the writing thread saw each of its own writes while its pages moved to byte checks");
  fexmac_thread_destroy(Second);
  fexmac_thread_destroy(ConvertThread);
  fexmac_context_destroy(HookContext);
}


/* Adopted from the first review of round 5, item 1b (its StaleHook.c): a lift of a
 * write-watch is held (apply hook, 200 ms) after the limit bits are cleared and before its
 * mprotect, while the guest stores to the page; the guest's faults meanwhile are stale and
 * must run again, round after round. With the old retry budget (100,000 per thread, reset
 * only when a fault was reported) rounds 3, 5 and 7 stopped with a guest fault. */
static uint8_t *StaleCode, *StaleData;
static fexmac_context* StaleContext;
static _Atomic int StalePause, StaleInHook, StaleEmbedderFaults;
static pthread_t StaleLifter;
static void StaleApplyHook(uint64_t Page, void* User) {
  (void)User;
  if (Page == (uint64_t)(uintptr_t)StaleData && atomic_load(&StalePause) && pthread_equal(pthread_self(), StaleLifter)) {
    atomic_store(&StaleInHook, 1);
    usleep(200000);
  }
}
static struct sigaction StalePrevious[2];
static void StaleHandler(int Signal, siginfo_t* Info, void* Context) {
  if ((uint64_t)(uintptr_t)Info->si_addr >= (uint64_t)(uintptr_t)StaleData && (uint64_t)(uintptr_t)Info->si_addr < (uint64_t)(uintptr_t)StaleData + P16K) {
    atomic_fetch_add(&StaleEmbedderFaults, 1);
    return; /* the lifter lifts */
  }
  struct sigaction* Previous = &StalePrevious[Signal == SIGBUS];
  if (Previous->sa_flags & SA_SIGINFO) {
    Previous->sa_sigaction(Signal, Info, Context);
  } else {
    signal(Signal, SIG_DFL);
  }
}
static void* StaleLift(void* Arg) {
  (void)Arg;
  while (!atomic_load(&StalePause)) {
    sched_yield();
  }
  fexmac_memory_limit(StaleContext, (uint64_t)(uintptr_t)StaleData, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  return NULL;
}
static void TestStaleFaultDuringLift(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = StaleHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &StalePrevious[0]);
  sigaction(SIGBUS, &Action, &StalePrevious[1]);
  fexmac_install_fault_handlers();
  StaleContext = CreateContext(NULL, NULL);
  StaleCode = MapGuestMemory(P16K);
  StaleData = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  /* mov rcx, data; mov qword [rcx], 42; hlt */
  uint8_t* P = StaleCode;
  *P++ = 0x48;
  *P++ = 0xB9;
  const uint64_t D = (uint64_t)(uintptr_t)StaleData;
  memcpy(P, &D, 8);
  P += 8;
  memcpy(P, "\x48\xc7\x01\x2a\x00\x00\x00\xf4", 8);
  CheckResult(fexmac_memory_map(StaleContext, (uint64_t)(uintptr_t)StaleCode, P16K, 7), FEXMAC_OK, "map code");
  CheckResult(fexmac_memory_map(StaleContext, (uint64_t)(uintptr_t)StaleData, P16K, 3), FEXMAC_OK, "map data");
  CheckResult(fexmac_memory_map(StaleContext, (uint64_t)(uintptr_t)Stack, 0x10000, 3), FEXMAC_OK, "map stack");
  fexmac_thread* T = CreateThreadAt(StaleContext, (uint64_t)(uintptr_t)StaleCode, (uint64_t)(uintptr_t)Stack + 0x8000);
  fexmac_testing_set_apply_hook(StaleApplyHook, NULL);
  const int Rounds = getenv("STALE_ROUNDS") ? atoi(getenv("STALE_ROUNDS")) : 8;
  for (int Round = 0; Round < Rounds; ++Round) {
    memset(StaleData, 0, 8);
    atomic_store(&StalePause, 0);
    atomic_store(&StaleInHook, 0);
    CheckResult(fexmac_memory_limit(StaleContext, (uint64_t)(uintptr_t)StaleData, P16K, FEXMAC_PROT_READ), FEXMAC_OK, "arm");
    pthread_create(&StaleLifter, NULL, StaleLift, NULL);
    atomic_store(&StalePause, 1);
    while (!atomic_load(&StaleInHook)) {
      sched_yield();
    }
    /* The lift is between its bits and its mprotect: run the guest now. */
    fexmac_x86_state St = GetState(T);
    St.rip = (uint64_t)(uintptr_t)StaleCode;
    SetState(T, &St);
    const fexmac_stop S = Run(T);
    pthread_join(StaleLifter, NULL);
    uint64_t V;
    memcpy(&V, StaleData, 8);
    printf("  round %d: stop %d, value %llu, embedder faults %d\n", Round, S.reason, (unsigned long long)V, atomic_load(&StaleEmbedderFaults));
    Check(S.reason == FEXMAC_STOP_HALT && V == 42, "round %d: a guest store during a lift in progress completes (no misreported guest fault)", Round);
  }
  fexmac_testing_set_apply_hook(NULL, NULL);
}


/* fexmac_memory_changed must store the range before it raises the count that publishes it:
 * a processor that sees the count must see the range (review of 1b: the mutant that raised
 * the count first was caught by nothing). The hook processes changes (fexmac_memory_changed
 * _wait) inside the announcement, before the range is stored: with the count raised first
 * that marks the change done with its range not yet stored, and the old translation stays
 * reachable after fexmac_memory_changed_wait. */
static void PostChangeHook(fexmac_context* Context) {
  fexmac_memory_changed_wait(Context);
}
static void TestRangeBeforeCount(void) {
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  const uint8_t Body[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xF4}; /* mov eax, 1; hlt */
  memcpy(Code, Body, sizeof(Body));
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Code, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(HookContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
  fexmac_stop S = Run(T);
  const uint64_t First = GetState(T).gpr[0];
  /* The embedder's own change (the page is write-protected for its translated code). */
  mprotect(Code, P16K, PROT_READ | PROT_WRITE);
  Code[1] = 2;
  fexmac_testing_set_post_change_hook(PostChangeHook);
  CheckResult(fexmac_memory_changed(HookContext, (uint64_t)(uintptr_t)Code, P16K), FEXMAC_OK, "fexmac_memory_changed");
  fexmac_testing_set_post_change_hook(NULL);
  CheckResult(fexmac_memory_changed_wait(HookContext), FEXMAC_OK, "fexmac_memory_changed_wait");
  fexmac_x86_state St = GetState(T);
  St.rip = (uint64_t)(uintptr_t)Code;
  SetState(T, &St);
  S = Run(T);
  const uint64_t Second = GetState(T).gpr[0];
  printf("  first run eax %llu, after the change and the wait eax %llu (stop %d)\n", (unsigned long long)First, (unsigned long long)Second, S.reason);
  Check(First == 1 && Second == 2 && S.reason == FEXMAC_STOP_HALT, "the announced code ran after fexmac_memory_changed_wait");
  fexmac_thread_destroy(T);
  fexmac_context_destroy(HookContext);
}


/* A fault taken for another reason (here the embedder's own unannounced mprotect) on a
 * page whose limit is set after fexmac_handle_fault first looked at the limit must still
 * reach the embedder, as an access its limit refuses, not be reported to the guest (the
 * review of 1b: the mutant without the second look was caught by nothing). The fault hook
 * sets the limit at that moment; the embedder's handler lifts it and restores the page. */
static uint8_t* LateData;
static fexmac_context* LateContext;
static _Atomic int LateHookFired, LateEmbedderFaults;
static struct sigaction LatePrevious[2];
static void LateFaultHook(void* Address) {
  if ((uint8_t*)Address >= LateData && (uint8_t*)Address < LateData + P16K && !atomic_exchange(&LateHookFired, 1)) {
    fexmac_memory_limit(LateContext, (uint64_t)(uintptr_t)LateData, P16K, FEXMAC_PROT_READ);
  }
}
static void LateHandler(int Signal, siginfo_t* Info, void* Context) {
  if ((uint8_t*)Info->si_addr >= LateData && (uint8_t*)Info->si_addr < LateData + P16K) {
    atomic_fetch_add(&LateEmbedderFaults, 1);
    fexmac_memory_limit(LateContext, (uint64_t)(uintptr_t)LateData, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    mprotect(LateData, P16K, PROT_READ | PROT_WRITE);
    return;
  }
  struct sigaction* Previous = &LatePrevious[Signal == SIGBUS];
  if (Previous->sa_flags & SA_SIGINFO) {
    Previous->sa_sigaction(Signal, Info, Context);
  } else {
    signal(Signal, SIG_DFL);
  }
}
static void TestLateLimitHandedOn(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = LateHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &LatePrevious[0]);
  sigaction(SIGBUS, &Action, &LatePrevious[1]);
  fexmac_install_fault_handlers();
  LateContext = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(P16K);
  LateData = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  /* mov rcx, data; mov qword [rcx], 42; hlt */
  uint8_t* P = Code;
  *P++ = 0x48;
  *P++ = 0xB9;
  const uint64_t D = (uint64_t)(uintptr_t)LateData;
  memcpy(P, &D, 8);
  P += 8;
  memcpy(P, "\x48\xc7\x01\x2a\x00\x00\x00\xf4", 8);
  fexmac_memory_map(LateContext, (uint64_t)(uintptr_t)Code, P16K, 7);
  fexmac_memory_map(LateContext, (uint64_t)(uintptr_t)LateData, P16K, 3);
  fexmac_memory_map(LateContext, (uint64_t)(uintptr_t)Stack, 0x10000, 3);
  /* The embedder's own change, not announced: the guest may write, the host refuses. */
  mprotect(LateData, P16K, PROT_READ);
  fexmac_thread* T = CreateThreadAt(LateContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
  fexmac_testing_set_fault_hook(LateFaultHook);
  const fexmac_stop S = Run(T);
  fexmac_testing_set_fault_hook(NULL);
  uint64_t V;
  memcpy(&V, LateData, 8);
  printf("  stop %d, value %llu, hook fired %d, embedder faults %d\n", S.reason, (unsigned long long)V, atomic_load(&LateHookFired),
         atomic_load(&LateEmbedderFaults));
  Check(atomic_load(&LateHookFired), "the limit was set inside the fault handling");
  Check(S.reason == FEXMAC_STOP_HALT && V == 42 && atomic_load(&LateEmbedderFaults) == 1,
        "the fault reached the embedder as an access its limit refuses (not a guest fault)");
  fexmac_thread_destroy(T);
  fexmac_context_destroy(LateContext);
}


/* A fork while another thread is inside a protection change (fexmac_memory_limit holding
 * the page's lock word, held here by the apply hook): the child inherits the held lock
 * word, and without fexmac_after_fork resetting it every later change of that page in the
 * child waits for ever (review of 1b, D7). Required: the child's limit call returns. */
static _Atomic int ForkHold, ForkInHook;
static uint64_t ForkPage;
static void ForkApplyHook(uint64_t Page, void* User) {
  (void)User;
  if (Page == ForkPage && atomic_load(&ForkHold)) {
    atomic_store(&ForkInHook, 1);
    while (atomic_load(&ForkHold)) {
      usleep(100);
    }
  }
}
static void* ForkLimiter(void* Arg) {
  (void)Arg;
  fexmac_memory_limit(HookContext, ForkPage, P16K, FEXMAC_PROT_READ);
  return NULL;
}
static void TestForkDuringApply(void) {
  uint8_t* Data = MapGuestMemory(P16K);
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Data, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  ForkPage = (uint64_t)(uintptr_t)Data;
  atomic_store(&ForkHold, 1);
  fexmac_testing_set_apply_hook(ForkApplyHook, NULL);
  pthread_t T;
  pthread_create(&T, NULL, ForkLimiter, NULL);
  while (!atomic_load(&ForkInHook)) {
    usleep(100);
  }
  CheckResult(fexmac_before_fork(HookContext), FEXMAC_OK, "fexmac_before_fork");
  const pid_t Child = fork();
  if (Child == 0) {
    fexmac_after_fork(HookContext, 1);
    fexmac_testing_set_apply_hook(NULL, NULL);
    alarm(10);
    const fexmac_result R = fexmac_memory_limit(HookContext, ForkPage, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    _exit(R == FEXMAC_OK ? 0 : 1);
  }
  fexmac_after_fork(HookContext, 0);
  atomic_store(&ForkHold, 0);
  pthread_join(T, NULL);
  fexmac_testing_set_apply_hook(NULL, NULL);
  int Status = 0;
  waitpid(Child, &Status, 0);
  printf("  child: %s %d\n", WIFEXITED(Status) ? "exit" : "signal", WIFEXITED(Status) ? WEXITSTATUS(Status) : WTERMSIG(Status));
  Check(WIFEXITED(Status) && WEXITSTATUS(Status) == 0, "the child's limit call on the page returned (no lock word held from the parent's other thread)");
  fexmac_context_destroy(HookContext);
}



/* Round 5, second review of 1b, E3: with two guest threads, guest-writable code that is
 * never written as code is translated WITHOUT byte checks (full speed: write protection
 * detects a write); only a page written as code moves to byte checks, and only that page.
 * The first version byte-checked all guest-writable code once a second thread existed
 * (1.46 times the headline). */
static void TestSMCOnlyWrittenPages(void) {
  uint8_t* Code = MapGuestMemory(3 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  /* Page 0: a loop that never writes code (inc qword [rsi]; dec ecx; jnz; then a store to
   * page 1's slot; call it; hlt). Page 1: the slot. Page 2: other code, never written. */
  uint8_t* Slot = Code + P16K;
  Slot[0] = 0xB8;
  memset(Slot + 1, 0, 4);
  Slot[5] = 0xC3;
  Code[2 * P16K] = 0xC3;
  uint8_t* P = Code;
  const uint64_t S = (uint64_t)(uintptr_t)Slot, D = (uint64_t)(uintptr_t)Data, O = (uint64_t)(uintptr_t)(Code + 2 * P16K);
  *P++ = 0x48, *P++ = 0xBE, memcpy(P, &D, 8), P += 8;             /* mov rsi, data */
  *P++ = 0x48, *P++ = 0xBA, memcpy(P, &O, 8), P += 8;             /* mov rdx, other */
  *P++ = 0xFF, *P++ = 0xD2;                                       /* call rdx */
  *P++ = 0xB9, *P++ = 0x40, *P++ = 0x42, *P++ = 0x0F, *P++ = 0x00; /* mov ecx, 1000000 */
  uint8_t* Loop = P;
  *P++ = 0x48, *P++ = 0xFF, *P++ = 0x06;                          /* inc qword [rsi] */
  *P++ = 0xFF, *P++ = 0xC9;                                       /* dec ecx */
  *P++ = 0x75, *P = (uint8_t)(int8_t)(Loop - (P + 1)), ++P;        /* jnz loop */
  *P++ = 0xF4;                                                    /* hlt */
  uint8_t* Writer = P;
  *P++ = 0x48, *P++ = 0xBF, memcpy(P, &S, 8), P += 8;             /* mov rdi, slot */
  *P++ = 0xFF, *P++ = 0xD7;                                       /* call rdi */
  *P++ = 0xC6, *P++ = 0x47, *P++ = 0x01, *P++ = 0x07;             /* mov byte [rdi+1], 7 */
  *P++ = 0xFF, *P++ = 0xD7;                                       /* call rdi */
  *P++ = 0xF4;                                                    /* hlt */
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Code, 3 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Data, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(HookContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
  fexmac_thread* Idle = NULL;
  fexmac_thread_create(HookContext, &Idle);
  const fexmac_stop First = Run(T);
  const int Page0 = fexmac_testing_code_checked(HookContext, (uint64_t)(uintptr_t)Code);
  const int Page1Before = fexmac_testing_code_checked(HookContext, S);
  printf("  two threads, nothing written as code: run stop %d; page 0 checked %d, slot page checked %d\n", First.reason, Page0, Page1Before);
  Check(First.reason == FEXMAC_STOP_HALT && Page0 == 0 && Page1Before == 0, "guest-writable code never written as code is not byte-checked");
  fexmac_x86_state St = GetState(T);
  St.rip = (uint64_t)(uintptr_t)Writer;
  SetState(T, &St);
  const fexmac_stop Second = Run(T);
  const uint64_t Eax = GetState(T).gpr[RAX];
  const int Page1 = fexmac_testing_code_checked(HookContext, S);
  const int Page0After = fexmac_testing_code_checked(HookContext, (uint64_t)(uintptr_t)Code);
  const int Page2 = fexmac_testing_code_checked(HookContext, O);
  printf("  after a code write to the slot page: stop %d, eax %llu; slot page checked %d, page 0 %d, page 2 %d\n", Second.reason,
         (unsigned long long)Eax, Page1, Page0After, Page2);
  Check(Second.reason == FEXMAC_STOP_HALT && Eax == 7, "the write is seen (eax 7)");
  Check(Page1 == 1 && Page0After == 0 && Page2 == 0, "only the page written as code moved to byte checks");
  fexmac_thread_destroy(Idle);
  fexmac_thread_destroy(T);
  fexmac_context_destroy(HookContext);
}

static const struct Subtest Subtests[] = {
  {"mc-hook-request-during-code-write-finish", TestRequestDuringCodeWriteFinish, 0, NULL, NULL, 0},
  {"mc-hook-smc-conversion-while-writing", TestSMCConversionWhileWriting, 0, NULL, NULL, 0},
  {"mc-hook-stale-fault-during-lift", TestStaleFaultDuringLift, 0, NULL, NULL, 0},
  {"mc-hook-range-before-count", TestRangeBeforeCount, 0, NULL, NULL, 0},
  {"mc-hook-late-limit-handed-on", TestLateLimitHandedOn, 0, NULL, NULL, 0},
  {"mc-hook-fork-during-apply", TestForkDuringApply, 0, NULL, NULL, 0},
  {"mc-hook-smc-only-written-pages", TestSMCOnlyWrittenPages, 0, NULL, NULL, 0},
  {"mc-hook-limit-during-unprotect", TestLimitDuringUnprotect, 0, NULL, NULL, 0},
  {"mc-hook-range-limit-during-unprotect", TestRangeLimitDuringUnprotect, 0, NULL, NULL, 0},
  {"mc-hook-limit-during-protect", TestLimitDuringProtect, 0, NULL, NULL, 0},
  {"mc-hook-lift-during-guest-protect", TestLiftDuringGuestProtect, 0, NULL, NULL, 0},
};

int main(int argc, char** argv) {
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), 60);
}
