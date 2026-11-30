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


/* ---- Round 5, third review of 1b: the invariant's paths, each driven by a hook ---- */

static uint64_t U(const void* P) {
  return (uint64_t)(uintptr_t)P;
}
static void PutMovImm64(uint8_t** P, int Reg, uint64_t V) {
  *(*P)++ = 0x48;
  *(*P)++ = (uint8_t)(0xB8 + Reg);
  memcpy(*P, &V, 8);
  *P += 8;
}
static void PutBytes(uint8_t** P, const uint8_t* B, size_t N) {
  memcpy(*P, B, N);
  *P += N;
}
struct HookRunner {
  fexmac_thread* Thread;
  fexmac_stop Stop;
  pthread_t Host;
};
static void* HookRun(void* Arg) {
  struct HookRunner* R = Arg;
  R->Stop = Run(R->Thread);
  return NULL;
}

/* F1: a guest-writable code page translated for the first time with two guest threads.
 * The mark hook runs while the translator holds the core's invalidation lock, after it
 * has read the page; it lets another guest thread store into the function being
 * translated and gives the store 50 ms. With the page protected only after the read (the
 * fault), the store landed at once and the translation kept the old bytes for good; with
 * protection before the read it faults and is resolved after the translation, which it
 * discards. Required: the function's second call, after the store is published, runs the
 * new bytes. */
static uint8_t *F1Code, *F1Data;
static _Atomic int F1Fired;
static void F1MarkHook(uint64_t Start, uint64_t Length, void* User) {
  (void)Length;
  (void)User;
  if (Start >= U(F1Code) + P16K && Start < U(F1Code) + 2 * P16K && !atomic_exchange(&F1Fired, 1)) {
    ((volatile uint64_t*)F1Data)[0] = 1; /* go */
    const uint64_t T0 = NowNs();
    while (!((volatile uint64_t*)F1Data)[1] && NowNs() - T0 < 50000000ull) {
      usleep(100);
    }
  }
}
static void TestF1ProtectBeforeRead(void) {
  F1Code = MapGuestMemory(2 * P16K);
  F1Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  uint8_t* F = F1Code + P16K; /* mov eax, 0; ret: on a page nothing translated yet */
  F[0] = 0xB8;
  memset(F + 1, 0, 4);
  F[5] = 0xC3;
  /* E: mov rsi, data; mov rdi, F; call rdi; mov [rsi+16], eax;
   *    spin: cmp qword [rsi+8], 0; je spin; cpuid; call rdi; mov [rsi+24], eax; hlt */
  uint8_t* P = F1Code;
  uint8_t* E = P;
  PutMovImm64(&P, RSI, U(F1Data));
  PutMovImm64(&P, RDI, U(F));
  const uint8_t E1[] = {0xFF, 0xD7, 0x89, 0x46, 0x10, 0x48, 0x83, 0x7E, 0x08, 0x00, 0x74, 0xF9, 0x31, 0xC0, 0x0F, 0xA2, 0xFF, 0xD7, 0x89, 0x46, 0x18, 0xF4};
  PutBytes(&P, E1, sizeof(E1));
  /* S: mov rsi, data; mov rdi, F; spin: cmp qword [rsi], 0; je spin; mov dword [rdi+1], 1;
   *    mov qword [rsi+8], 1; hlt */
  P = F1Code + 0x200;
  uint8_t* SEntry = P;
  PutMovImm64(&P, RSI, U(F1Data));
  PutMovImm64(&P, RDI, U(F));
  const uint8_t S1[] = {0x48, 0x83, 0x3E, 0x00, 0x74, 0xFA, 0xC7, 0x47, 0x01, 0x01, 0x00, 0x00, 0x00, 0x48, 0xC7, 0x46, 0x08, 0x01, 0x00, 0x00, 0x00, 0xF4};
  PutBytes(&P, S1, sizeof(S1));
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, U(F1Code), 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(F1Data), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, U(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  struct HookRunner RE = {.Thread = CreateThreadAt(HookContext, U(E), U(Stack) + 0x8000)};
  struct HookRunner RS = {.Thread = CreateThreadAt(HookContext, U(SEntry), U(Stack) + 0x18000)};
  fexmac_testing_set_mark_executable_hook(F1MarkHook, NULL);
  pthread_create(&RS.Host, NULL, HookRun, &RS);
  pthread_create(&RE.Host, NULL, HookRun, &RE);
  pthread_join(RE.Host, NULL);
  pthread_join(RS.Host, NULL);
  fexmac_testing_set_mark_executable_hook(NULL, NULL);
  const uint32_t First = ((volatile uint32_t*)F1Data)[4], Second = ((volatile uint32_t*)F1Data)[6];
  printf("  hook fired %d; first call %u, call after the published store %u (x86 1); stops %d, %d\n", atomic_load(&F1Fired), First, Second,
         RE.Stop.reason, RS.Stop.reason);
  Check(atomic_load(&F1Fired), "the store was made while the function was being translated");
  Check(RE.Stop.reason == FEXMAC_STOP_HALT && RS.Stop.reason == FEXMAC_STOP_HALT && Second == 1,
        "the store made during the first translation is seen (protection before the read)");
  fexmac_thread_destroy(RE.Thread);
  fexmac_thread_destroy(RS.Thread);
  fexmac_context_destroy(HookContext);
}

/* F6: an allowed store whose fault the handler is about to report while another thread's
 * lift of the page's limit has cleared its bits but not yet applied its mprotect. The fault
 * hook arms the limit (the reason the host refuses), the classify hook starts the lift on
 * another thread, held in its Apply for 50 ms by the apply hook. Before the fix the store was
 * reported as the guest's fault (GUEST_FAULT, WRITE); required: it completes. */
static uint8_t* F6Data;
static fexmac_context* F6Context;
static _Atomic int F6FaultFired, F6ClassifyFired, F6Holding, F6Release;
static pthread_t F6Lifter;
static void F6ApplyHook(uint64_t Page, void* User) {
  (void)User;
  if (Page == U(F6Data) && pthread_equal(pthread_self(), F6Lifter) && atomic_load(&F6ClassifyFired)) {
    atomic_store(&F6Holding, 1);
    const uint64_t T0 = NowNs();
    while (NowNs() - T0 < 50000000ull) {
      usleep(100);
    }
  }
}
static void* F6Lift(void* Arg) {
  (void)Arg;
  while (!atomic_load(&F6Release)) {
    usleep(50);
  }
  fexmac_memory_limit(F6Context, U(F6Data), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  return NULL;
}
static void F6FaultHook(void* Address) {
  if ((uint8_t*)Address >= F6Data && (uint8_t*)Address < F6Data + P16K && !atomic_exchange(&F6FaultFired, 1)) {
    fexmac_memory_limit(F6Context, U(F6Data), P16K, FEXMAC_PROT_READ);
  }
}
static void F6ClassifyHook(void* Address) {
  if ((uint8_t*)Address >= F6Data && (uint8_t*)Address < F6Data + P16K && !atomic_exchange(&F6ClassifyFired, 1)) {
    atomic_store(&F6Release, 1);
    while (!atomic_load(&F6Holding)) {
      sched_yield();
    }
  }
}
static void TestF6LiftDuringReport(void) {
  uint8_t* Code = MapGuestMemory(P16K);
  F6Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* P = Code;
  PutMovImm64(&P, RCX, U(F6Data));
  const uint8_t Store[] = {0x48, 0xC7, 0x01, 0x2A, 0x00, 0x00, 0x00, 0xF4}; /* mov qword [rcx], 42; hlt */
  PutBytes(&P, Store, sizeof(Store));
  fexmac_install_fault_handlers();
  F6Context = HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, U(Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(F6Data), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, U(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(HookContext, U(Code), U(Stack) + 0x8000);
  /* The embedder's own change, not announced: the first refusal, not a limit. */
  mprotect(F6Data, P16K, PROT_READ);
  pthread_create(&F6Lifter, NULL, F6Lift, NULL);
  fexmac_testing_set_apply_hook(F6ApplyHook, NULL);
  fexmac_testing_set_fault_hook(F6FaultHook);
  fexmac_testing_set_classify_hook(F6ClassifyHook);
  const fexmac_stop S = Run(T);
  fexmac_testing_set_classify_hook(NULL);
  fexmac_testing_set_fault_hook(NULL);
  fexmac_testing_set_apply_hook(NULL, NULL);
  pthread_join(F6Lifter, NULL);
  uint64_t V;
  memcpy(&V, F6Data, 8);
  printf("  stop %d (access %u, reserved %u), value %llu; hooks: fault %d, classify %d, lift held %d\n", S.reason, S.access, S.reserved,
         (unsigned long long)V, atomic_load(&F6FaultFired), atomic_load(&F6ClassifyFired), atomic_load(&F6Holding));
  Check(atomic_load(&F6ClassifyFired) && atomic_load(&F6Holding), "the lift was in progress when the handler decided");
  Check(S.reason == FEXMAC_STOP_HALT && V == 42, "the allowed store completed (not reported as a guest fault)");
  fexmac_thread_destroy(T);
  fexmac_context_destroy(HookContext);
}

/* Fifth pass. What takes the library's code write protection off a page, and when
 * (Memory.cpp, ReleaseCodeProtection). Thread B runs ONE block translated without checks from
 * page P: a misaligned locked add on a data page (an alignment fault that the library emulates
 * and returns from into the same block), then a store into its own next instruction. The fault
 * hook holds B inside the library's handler, in the middle of that block, for up to 100 ms or
 * until P is writable. Meanwhile:
 *  mode 0: thread A writes P as code: P moves to byte checks, and A must WAIT for B's safe
 *          point before P becomes writable;
 *  mode 1: the embedder changes P's registration (fexmac_memory_protect, as for a guest
 *          mprotect): the call must NOT wait (it returns while B is held) and P must STAY
 *          write-protected;
 *  mode 2: the embedder opens a write window on P: fexmac_memory_write_begin must wait.
 * In every mode B's store into its own code must then fault and be seen (x86: 7). A build
 * that takes the protection off without waiting (PASS5_MUTANT=release-no-wait) gives 0. */
static uint8_t *SPCode, *SPData, *SPWatch;
static fexmac_context* SPContext;
static _Atomic int SPInHandler, SPHandled, SPSawWritable;
static struct sigaction SPPrevious[2];
static _Atomic int SPHoldFull; /* hold for the whole 100 ms, whatever the page's protection */
static void SPFaultHook(void* Address) {
  if ((uint8_t*)Address >= SPData && (uint8_t*)Address < SPData + P16K && !atomic_exchange(&SPInHandler, 1)) {
    const uint64_t T0 = NowNs();
    while ((atomic_load(&SPHoldFull) || HostProt(U(SPCode)) != 3) && NowNs() - T0 < 100000000ull) {
      usleep(100);
    }
    atomic_store(&SPSawWritable, HostProt(U(SPCode)) == 3);
    atomic_store(&SPHandled, 1);
  }
}
static void ApplyMutant(void) {
  const char* M = getenv("PASS5_MUTANT");
  if (!M) {
    return;
  }
  if (!strcmp(M, "release-no-wait")) fexmac_testing_break_release(1);
  if (!strcmp(M, "embedder-fault-waited-for")) fexmac_testing_no_safe_point_for_embedder_faults(1);
  if (!strcmp(M, "embedder-fault-mid-block")) fexmac_testing_no_safe_point_for_embedder_faults(2);
  if (!strcmp(M, "no-code-write-recheck")) fexmac_testing_no_code_write_recheck(1);
  if (!strcmp(M, "no-refusal-reclassification")) fexmac_testing_no_code_write_recheck(2);
}
static void SafePointCase(int Mode) {
  ApplyMutant();
  /* Mode 5: the page is writable (and not executable) between the two changes, by design;
   * what counts is its protection when the thread is let go, after both. */
  atomic_store(&SPHoldFull, Mode == 5);
  SPCode = MapGuestMemory(P16K);
  SPData = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  /* B (one block): mov rsi, data; mov rcx, data + 0x80c; mov eax, 1; lock add [rcx], rax
   *    (crosses 16 bytes: held in the fault hook); mov byte [rip+1], 7 -> imm8 of the next
   *    instruction;  next: mov al, 0; mov [rsi], al; hlt */
  uint8_t* P = SPCode;
  uint8_t* B = P;
  PutMovImm64(&P, RSI, U(SPData));
  PutMovImm64(&P, RCX, U(SPData) + 0x80C);
  const uint8_t B1[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xF0, 0x48, 0x01, 0x01, 0xC6, 0x05, 0x01, 0x00, 0x00, 0x00, 0x07, 0xB0, 0x00, 0x88, 0x06, 0xF4};
  PutBytes(&P, B1, sizeof(B1));
  /* A: mov rsi, data; mov rdi, code + 0x800; spin: cmp qword [rsi+8], 0; je spin;
   *    mov byte [rdi], 0x90; hlt. Mode 4: A's code is on a page of its own (R+X), so its
   *    store comes from outside P. */
  uint8_t* ACode = Mode == 4 ? MapGuestMemory(P16K) : NULL;
  P = Mode == 4 ? ACode : SPCode + 0x400;
  uint8_t* AEntry = P;
  PutMovImm64(&P, RSI, U(SPData));
  PutMovImm64(&P, RDI, U(SPCode) + 0x800);
  const uint8_t A1[] = {0x48, 0x83, 0x7E, 0x08, 0x00, 0x74, 0xF9, 0xC6, 0x07, 0x90, 0xF4};
  PutBytes(&P, A1, sizeof(A1));
  fexmac_install_fault_handlers();
  SPContext = HookContext = CreateContext(NULL, NULL);
  if (Mode == 4) {
    fexmac_memory_map(HookContext, U(ACode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  }
  /* Mode 3: P is R+X while B's block is translated (no write protection of the library's:
   * the registration protects it); the embedder then makes it RWX. */
  /* Mode 5: as 3, but the embedder first makes P read-write WITHOUT execute (no protection
   * is needed for a page nobody may execute) and then read-write-execute: the protection
   * must be there after the second change, because B never passed a safe point. */
  fexmac_memory_map(HookContext, U(SPCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | (Mode >= 3 ? 0 : FEXMAC_PROT_WRITE));
  fexmac_memory_map(HookContext, U(SPData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, U(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  struct HookRunner RB = {.Thread = CreateThreadAt(HookContext, U(B), U(Stack) + 0x8000)};
  struct HookRunner RA = {.Thread = CreateThreadAt(HookContext, U(AEntry), U(Stack) + 0x18000)};
  if (Mode == 0 || Mode == 4) {
    pthread_create(&RA.Host, NULL, HookRun, &RA);
    usleep(20000);
  }
  fexmac_testing_set_fault_hook(SPFaultHook);
  pthread_create(&RB.Host, NULL, HookRun, &RB);
  while (!atomic_load(&SPInHandler)) {
    usleep(100);
  }
  const uint64_t T0 = NowNs();
  int HeldAtReturn = 1;
  if (Mode == 0) {
    ((volatile uint64_t*)SPData)[1] = 1; /* A writes P as code now */
  } else if (Mode == 1 || Mode == 3 || Mode == 4 || Mode == 5) {
    if (Mode == 5) {
      fexmac_memory_protect(HookContext, U(SPCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    }
    fexmac_memory_protect(HookContext, U(SPCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
    HeldAtReturn = !atomic_load(&SPHandled);
    if (Mode == 4) {
      /* A, from its own page, stores into P now: P holds no translation any more (the
       * change discarded B's), but B is still inside one. */
      ((volatile uint64_t*)SPData)[1] = 1;
    }
  } else {
    fexmac_memory_write_begin(HookContext, U(SPCode) + 0x3000, 16);
    HeldAtReturn = !atomic_load(&SPHandled);
  }
  const uint64_t CallNs = NowNs() - T0;
  pthread_join(RB.Host, NULL);
  fexmac_testing_set_fault_hook(NULL);
  if (Mode == 0 || Mode == 4) {
    pthread_join(RA.Host, NULL);
  } else {
    RA.Stop.reason = FEXMAC_STOP_HALT;
  }
  const uint8_t Got = ((volatile uint8_t*)SPData)[0];
  if (Mode == 4) {
    printf("  A's store into P: 0x%02x (0x90); P byte-checked afterwards: %d\n", SPCode[0x800], fexmac_testing_code_checked(HookContext, U(SPCode)));
    Check(SPCode[0x800] == 0x90, "the other thread's store into the page was made");
  }
  printf("  B's next instruction gave %u (x86 7); stops %d, %d; code writes %llu; the call took %.3f ms, B still held at its return: %d; "
         "P writable while B was held: %d\n",
         Got, RB.Stop.reason, RA.Stop.reason, (unsigned long long)fexmac_memory_code_write_count(HookContext), CallNs / 1e6, HeldAtReturn,
         atomic_load(&SPSawWritable));
  Check(RB.Stop.reason == FEXMAC_STOP_HALT && RA.Stop.reason == FEXMAC_STOP_HALT && Got == 7 && !atomic_load(&SPSawWritable),
        "%s: the page stays write-protected while a thread is inside a translation of it, and that thread's store to its own code is seen",
        Mode == 0 ? "a code write moving P to byte checks" :
        Mode == 1 ? "a registration change of P" :
        Mode == 3 ? "P made guest-writable (R+X to RWX)" :
        Mode == 4 ? "P made guest-writable, then written by another thread from another page" :
        Mode == 5 ? "P made read-write, then read-write-execute" :
                    "an embedder write window on P");
  if (Mode == 1 || Mode == 3 || Mode == 4 || Mode == 5) {
    Check(HeldAtReturn, "the registration change returned while the other thread was still inside its block (it does not wait)");
  }
  if (Mode == 2) {
    Check(!HeldAtReturn, "the write window opened only after the other thread left its block (it waits)");
    fexmac_memory_write_end(HookContext, U(SPCode) + 0x3000, 16);
  }
  fexmac_thread_destroy(RA.Thread);
  fexmac_thread_destroy(RB.Thread);
  fexmac_context_destroy(HookContext);
}
static void TestSMCMoveWaitsForSafePoints(void) {
  SafePointCase(0);
}
static void TestProtectKeepsProtection(void) {
  SafePointCase(1);
}
static void TestWriteWindowWaitsForSafePoints(void) {
  SafePointCase(2);
}
static void TestProtectMakesWritableGetsProtection(void) {
  SafePointCase(3);
}
static void TestStoreToPageWithoutTranslationsWaits(void) {
  SafePointCase(4);
}
static void TestProtectThroughNonExecutable(void) {
  SafePointCase(5);
}

/* Fifth pass. A guest thread whose fault is in the EMBEDDER's handler (a write-watch) is at a
 * safe point: nothing waits for it, and it looks its code up again when the handler returns.
 * Thread B runs one block from page P: a store to a watched data page, then a store into its
 * own next instruction. The embedder's handler holds B for up to 100 ms or until P is
 * writable. Thread A writes P as code meanwhile (mode 0), or the embedder opens a write
 * window on P (mode 1). Required: the handler sees P writable (nobody waited for B), and B's
 * store into its own code is still seen (7): B re-entered through the dispatcher and runs a
 * translation that checks its bytes. PASS5_MUTANT=embedder-fault-waited-for: B counts as
 * inside translated code (the handler times out: not seen writable).
 * PASS5_MUTANT=embedder-fault-mid-block: B is not waited for but returns into its old block
 * (0). */
static void SPHandler(int Signal, siginfo_t* Info, void* Context) {
  if ((uint8_t*)Info->si_addr >= SPWatch && (uint8_t*)Info->si_addr < SPWatch + P16K) {
    atomic_store(&SPInHandler, 1);
    Shared[1] = (uint32_t)fexmac_fault_access(Signal, Info, Context);
    const uint64_t T0 = NowNs();
    while (HostProt(U(SPCode)) != 3 && NowNs() - T0 < 100000000ull) {
      usleep(100);
    }
    atomic_store(&SPSawWritable, HostProt(U(SPCode)) == 3);
    atomic_store(&SPHandled, 1);
    fexmac_memory_limit(SPContext, U(SPWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  struct sigaction* Previous = &SPPrevious[Signal == SIGBUS];
  if (Previous->sa_flags & SA_SIGINFO) {
    Previous->sa_sigaction(Signal, Info, Context);
  } else {
    signal(Signal, SIG_DFL);
  }
}
static void EmbedderFaultCase(int Mode) {
  ApplyMutant();
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = SPHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &SPPrevious[0]);
  sigaction(SIGBUS, &Action, &SPPrevious[1]);
  SPCode = MapGuestMemory(P16K);
  SPData = MapGuestMemory(P16K);
  SPWatch = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  /* B (one block): mov rsi, data; mov rdx, watch; mov qword [rdx], 1 (held in the handler);
   *    mov byte [rip+1], 7; next: mov al, 0; mov [rsi], al; hlt */
  uint8_t* P = SPCode;
  uint8_t* B = P;
  PutMovImm64(&P, RSI, U(SPData));
  PutMovImm64(&P, RDX, U(SPWatch));
  const uint8_t B1[] = {0x48, 0xC7, 0x02, 0x01, 0x00, 0x00, 0x00, 0xC6, 0x05, 0x01, 0x00, 0x00, 0x00, 0x07, 0xB0, 0x00, 0x88, 0x06, 0xF4};
  PutBytes(&P, B1, sizeof(B1));
  P = SPCode + 0x400;
  uint8_t* AEntry = P;
  PutMovImm64(&P, RSI, U(SPData));
  PutMovImm64(&P, RDI, U(SPCode) + 0x800);
  const uint8_t A1[] = {0x48, 0x83, 0x7E, 0x08, 0x00, 0x74, 0xF9, 0xC6, 0x07, 0x90, 0xF4};
  PutBytes(&P, A1, sizeof(A1));
  fexmac_install_fault_handlers();
  SPContext = HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, U(SPCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(SPData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, U(SPWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, U(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  struct HookRunner RB = {.Thread = CreateThreadAt(HookContext, U(B), U(Stack) + 0x8000)};
  struct HookRunner RA = {.Thread = CreateThreadAt(HookContext, U(AEntry), U(Stack) + 0x18000)};
  if (Mode == 0) {
    pthread_create(&RA.Host, NULL, HookRun, &RA);
    usleep(20000);
  }
  fexmac_memory_limit(HookContext, U(SPWatch), P16K, FEXMAC_PROT_READ);
  pthread_create(&RB.Host, NULL, HookRun, &RB);
  while (!atomic_load(&SPInHandler)) {
    usleep(100);
  }
  if (Mode == 0) {
    ((volatile uint64_t*)SPData)[1] = 1;
  } else {
    fexmac_memory_write_begin(HookContext, U(SPCode) + 0x3000, 16);
  }
  pthread_join(RB.Host, NULL);
  if (Mode == 0) {
    pthread_join(RA.Host, NULL);
  } else {
    RA.Stop.reason = FEXMAC_STOP_HALT;
    fexmac_memory_write_end(HookContext, U(SPCode) + 0x3000, 16);
  }
  const uint8_t Got = ((volatile uint8_t*)SPData)[0];
  uint64_t Watched;
  memcpy(&Watched, SPWatch, 8);
  printf("  B's next instruction gave %u (x86 7); stops %d, %d; the handler saw P writable: %d; fexmac_fault_access in the handler: %u; "
         "the watched store: %llu\n",
         Got, RB.Stop.reason, RA.Stop.reason, atomic_load(&SPSawWritable), Shared[1], (unsigned long long)Watched);
  Check(atomic_load(&SPSawWritable), "nobody waited for the thread inside the embedder's fault handler");
  Check(RB.Stop.reason == FEXMAC_STOP_HALT && RA.Stop.reason == FEXMAC_STOP_HALT && Got == 7 && Watched == 1,
        "that thread completed its watched store and then saw its own store into its code (it looked its code up again)");
  Check(Shared[1] == FEXMAC_ACCESS_WRITE, "fexmac_fault_access names the write in the embedder's handler (got %u)", Shared[1]);
  fexmac_thread_destroy(RA.Thread);
  fexmac_thread_destroy(RB.Thread);
  fexmac_context_destroy(HookContext);
}
static void TestEmbedderFaultSafePointCodeWrite(void) {
  EmbedderFaultCase(0);
}
static void TestEmbedderFaultSafePointWindow(void) {
  EmbedderFaultCase(1);
}


/* F6 as measured (the third review's reproducer, pinned with a debug build): a store faults
 * on a page that is not write-protected for code when the handler looks (here the embedder's
 * own unannounced protection stands for the write-watch that was lifted meanwhile); then
 * another thread's first translation from that page write-protects it for code; the handler
 * finds the host refusing the store, the embedder's limit absent, the page's protection
 * unchanged since it looked again, and reported the store as the guest's fault. It is a
 * code write. The hook (on the faulting thread, in the handler) lets thread T2 translate a
 * function on the page and waits for the protection. */
static uint8_t *G6Code, *G6Page, *G6Data;
static _Atomic int G6Fired;
static void G6Hook(void* Address) {
  if ((uint8_t*)Address >= G6Page && (uint8_t*)Address < G6Page + P16K && !atomic_exchange(&G6Fired, 1)) {
    ((volatile uint64_t*)G6Data)[0] = 1; /* T2 calls its function on the page */
    const uint64_t T0 = NowNs();
    while (!((volatile uint64_t*)G6Data)[1] && NowNs() - T0 < 100000000ull) {
      sched_yield();
    }
  }
}
static void TestF6CodeProtectionDuringClassification(void) {
  ApplyMutant();
  G6Code = MapGuestMemory(P16K);
  G6Page = MapGuestMemory(P16K);
  G6Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  G6Page[0x100] = 0xC3; /* ret: T2's function on the page */
  /* T1: mov rcx, page; mov qword [rcx + 0x800], 42; hlt */
  uint8_t* P = G6Code;
  uint8_t* T1Entry = P;
  PutMovImm64(&P, RCX, U(G6Page));
  const uint8_t T1[] = {0x48, 0xC7, 0x81, 0x00, 0x08, 0x00, 0x00, 0x2A, 0x00, 0x00, 0x00, 0xF4};
  PutBytes(&P, T1, sizeof(T1));
  /* T2: mov rsi, data; mov rdi, page + 0x100; spin: cmp qword [rsi], 0; je spin; call rdi;
   *     mov qword [rsi+8], 1; hlt */
  P = G6Code + 0x200;
  uint8_t* T2Entry = P;
  PutMovImm64(&P, RSI, U(G6Data));
  PutMovImm64(&P, RDI, U(G6Page) + 0x100);
  const uint8_t T2[] = {0x48, 0x83, 0x3E, 0x00, 0x74, 0xFA, 0xFF, 0xD7, 0x48, 0xC7, 0x46, 0x08, 0x01, 0x00, 0x00, 0x00, 0xF4};
  PutBytes(&P, T2, sizeof(T2));
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, U(G6Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(G6Page), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(G6Data), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, U(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  struct HookRunner R1 = {.Thread = CreateThreadAt(HookContext, U(T1Entry), U(Stack) + 0x8000)};
  struct HookRunner R2 = {.Thread = CreateThreadAt(HookContext, U(T2Entry), U(Stack) + 0x18000)};
  pthread_create(&R2.Host, NULL, HookRun, &R2);
  usleep(20000);
  mprotect(G6Page, P16K, PROT_READ); /* the refusal at the fault: not a limit, not code protection */
  fexmac_testing_set_not_code_protected_hook(G6Hook);
  pthread_create(&R1.Host, NULL, HookRun, &R1);
  pthread_join(R1.Host, NULL);
  pthread_join(R2.Host, NULL);
  fexmac_testing_set_not_code_protected_hook(NULL);
  uint64_t V;
  memcpy(&V, G6Page + 0x800, 8);
  printf("  hook %d; T1 stop %d (access %u, reserved %u), value %llu; T2 stop %d; code writes %llu\n", atomic_load(&G6Fired), R1.Stop.reason,
         R1.Stop.access, R1.Stop.reserved, (unsigned long long)V, R2.Stop.reason, (unsigned long long)fexmac_memory_code_write_count(HookContext));
  Check(atomic_load(&G6Fired), "the page was write-protected for code while the handler classified the store");
  Check(R1.Stop.reason == FEXMAC_STOP_HALT && V == 42, "the store was handled as a code write and completed (not a guest fault)");
  fexmac_thread_destroy(R1.Thread);
  fexmac_thread_destroy(R2.Thread);
  fexmac_context_destroy(HookContext);
}

/* Fifth pass (the fourth review, R4-5): the library's own write to the guest stack for a guest
 * call (the return address), on a host page that another guest thread translates code from
 * for the first time between the library's look at the page and its copy (the hook runs that
 * thread there): the page is write-protected for code when the copy runs. Before, the copy
 * was a plain memcpy after an unlocked look at the protection: it faulted in library code and
 * the process ended. Required: the call is made and returns. */
static uint8_t* GSPage;
static struct HookRunner GSB;
static _Atomic int GSFired;
static void GSHook(uint64_t Address) {
  if (Address >= U(GSPage) && Address < U(GSPage) + P16K && !atomic_exchange(&GSFired, 1)) {
    pthread_create(&GSB.Host, NULL, HookRun, &GSB);
    pthread_join(GSB.Host, NULL);
    Shared[2] = (uint32_t)HostProt(U(GSPage));
  }
}
static void TestGuestStackWriteRacesProtection(void) {
  uint8_t* Code = MapGuestMemory(P16K);
  GSPage = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  const uint8_t F[] = {0xB8, 0x4D, 0x00, 0x00, 0x00, 0xC3}; /* mov eax, 77; ret */
  memcpy(Code, F, sizeof(F));
  GSPage[0x100] = 0xF4; /* hlt: the other thread's code on the stack's host page */
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, U(Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(GSPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* A = CreateThreadAt(HookContext, U(Code), U(Stack) + 0x8000);
  GSB.Thread = CreateThreadAt(HookContext, U(GSPage) + 0x100, U(Stack) + 0x18000);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = U(Code);
  C.stack = U(GSPage) + 0x3000;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_testing_set_write_guest_stack_hook(GSHook);
  const fexmac_result R = fexmac_thread_call(A, &C, &Stop);
  fexmac_testing_set_write_guest_stack_hook(NULL);
  printf("  hook fired %d, the stack's host page protection at the copy %u (1 = read only); call result %d, stop %d, rax %llu\n",
         atomic_load(&GSFired), Shared[2], (int)R, Stop.reason, (unsigned long long)C.rax);
  Check(atomic_load(&GSFired) && Shared[2] == 1, "the stack's host page was write-protected for code between the look and the copy");
  Check(R == FEXMAC_OK && Stop.reason == FEXMAC_STOP_RETURNED && C.rax == 77, "the guest call was made and returned 77");
  fexmac_thread_destroy(A);
  fexmac_thread_destroy(GSB.Thread);
  fexmac_context_destroy(HookContext);
}

/* Fifth pass: the protection comes off only if no translation was discarded since the
 * threads were compared with the target. Page P (R+X, code translated from it before) is made
 * RWX by the embedder with no guest thread running: the registration change keeps P
 * write-protected, finds every thread past the target, and is about to take the protection
 * off (release hook, 2). There, thread B starts and runs a block from P (translated without
 * checks: P is protected) that the fault hook holds in its middle; the embedder announces P
 * changed and a helper processes the announcement, which discards B's block. The change must
 * now leave P protected (B is inside a discarded translation of it): B's store into its own
 * next instruction must fault and be seen (7). A build whose announcement processing does
 * not raise the target took the protection off (0). */
static _Atomic int RLFired;
static struct HookRunner RLB;
static pthread_t RLHelper;
static void* RLWait(void* Arg) {
  (void)Arg;
  fexmac_memory_changed_wait(SPContext);
  return NULL;
}
static void RLReleaseHook(int Waiting) {
  if (Waiting != 2 || atomic_exchange(&RLFired, 1)) {
    return;
  }
  fexmac_testing_set_fault_hook(SPFaultHook);
  pthread_create(&RLB.Host, NULL, HookRun, &RLB);
  while (!atomic_load(&SPInHandler)) {
    usleep(100);
  }
  fexmac_memory_changed(SPContext, U(SPCode), P16K);
  pthread_create(&RLHelper, NULL, RLWait, NULL); /* processes the announcement, then waits for B */
  usleep(30000);
}
static void TestReleaseAfterLaterDiscard(void) {
  ApplyMutant();
  SPCode = MapGuestMemory(P16K);
  SPData = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  uint8_t* P = SPCode;
  uint8_t* B = P;
  PutMovImm64(&P, RSI, U(SPData));
  PutMovImm64(&P, RCX, U(SPData) + 0x80C);
  const uint8_t B1[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xF0, 0x48, 0x01, 0x01, 0xC6, 0x05, 0x01, 0x00, 0x00, 0x00, 0x07, 0xB0, 0x00, 0x88, 0x06, 0xF4};
  PutBytes(&P, B1, sizeof(B1));
  SPCode[0x800] = 0xF4; /* hlt: code translated from P while it is R+X */
  fexmac_install_fault_handlers();
  SPContext = HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, U(SPCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(SPData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, U(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* First = CreateThreadAt(HookContext, U(SPCode) + 0x800, U(Stack) + 0x18000);
  const fexmac_stop S0 = Run(First);
  RLB.Thread = CreateThreadAt(HookContext, U(B), U(Stack) + 0x8000);
  fexmac_testing_set_release_hook(RLReleaseHook);
  fexmac_memory_protect(HookContext, U(SPCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_testing_set_release_hook(NULL);
  const int ProtAfter = HostProt(U(SPCode));
  if (atomic_load(&RLFired)) {
    pthread_join(RLB.Host, NULL);
    pthread_join(RLHelper, NULL);
  }
  fexmac_testing_set_fault_hook(NULL);
  const uint8_t Got = ((volatile uint8_t*)SPData)[0];
  printf("  first run stop %d; hook fired %d; P's host protection after the change %d (1 = still protected); B stop %d, its next instruction gave %u "
         "(x86 7); P writable while B was held: %d\n",
         S0.reason, atomic_load(&RLFired), ProtAfter, RLB.Stop.reason, Got, atomic_load(&SPSawWritable));
  Check(atomic_load(&RLFired), "the change was about to take the protection off (no thread was running)");
  Check(ProtAfter == 1 && !atomic_load(&SPSawWritable), "the page stayed write-protected: a translation of it was discarded meanwhile");
  Check(RLB.Stop.reason == FEXMAC_STOP_HALT && Got == 7, "the thread inside the discarded translation saw its own store");
  fexmac_thread_destroy(First);
  fexmac_thread_destroy(RLB.Thread);
  fexmac_context_destroy(HookContext);
}

/* Fifth pass: the executable-range query takes no lock for a page whose write protection is
 * APPLIED; a mark whose mprotect has not landed must not count. Thread X translates from RWX
 * page H for the first time; the apply hook holds its protection of H between the mark and
 * the mprotect. There, thread Y calls a function on H for the first time (its query finds the
 * mark set), and thread S stores into that function (the page is still writable: no fault)
 * and publishes it. Y's query must wait for the protection to be applied before anything is
 * read, so its translation has the new bytes: the call after the published store returns 1.
 * A build that trusts the mark alone translated the old bytes and never saw the store (0). */
static uint8_t *QWCode, *QWPage, *QWData;
static _Atomic int QWFired;
static struct HookRunner QWY;
static void QWApplyHook(uint64_t Page, void* User) {
  (void)User;
  if (Page != U(QWPage) || atomic_exchange(&QWFired, 1)) {
    return;
  }
  pthread_create(&QWY.Host, NULL, HookRun, &QWY);
  usleep(30000);
  ((volatile uint64_t*)QWData)[0] = 1; /* S: store into the function now */
  const uint64_t T0 = NowNs();
  while (!((volatile uint64_t*)QWData)[1] && NowNs() - T0 < 50000000ull) {
    usleep(100);
  }
  usleep(10000);
}
static void TestQueryWaitsForAppliedProtection(void) {
  QWCode = MapGuestMemory(P16K);
  QWPage = MapGuestMemory(P16K);
  QWData = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x30000);
  uint8_t* F = QWPage + 0x100; /* mov eax, 0; ret */
  F[0] = 0xB8;
  memset(F + 1, 0, 4);
  F[5] = 0xC3;
  QWPage[0x800] = 0xF4; /* X: hlt */
  /* Y: mov rsi, data; mov rdi, F; call rdi; mov [rsi+16], eax;
   *    spin: cmp qword [rsi+8], 0; je spin; cpuid; call rdi; mov [rsi+24], eax; hlt */
  uint8_t* P = QWCode;
  uint8_t* YEntry = P;
  PutMovImm64(&P, RSI, U(QWData));
  PutMovImm64(&P, RDI, U(F));
  const uint8_t E1[] = {0xFF, 0xD7, 0x89, 0x46, 0x10, 0x48, 0x83, 0x7E, 0x08, 0x00, 0x74, 0xF9, 0x31, 0xC0, 0x0F, 0xA2, 0xFF, 0xD7, 0x89, 0x46, 0x18, 0xF4};
  PutBytes(&P, E1, sizeof(E1));
  /* S: mov rsi, data; mov rdi, F; spin: cmp qword [rsi], 0; je spin; mov dword [rdi+1], 1;
   *    mov qword [rsi+8], 1; hlt */
  P = QWCode + 0x200;
  uint8_t* SEntry = P;
  PutMovImm64(&P, RSI, U(QWData));
  PutMovImm64(&P, RDI, U(F));
  const uint8_t S1[] = {0x48, 0x83, 0x3E, 0x00, 0x74, 0xFA, 0xC7, 0x47, 0x01, 0x01, 0x00, 0x00, 0x00, 0x48, 0xC7, 0x46, 0x08, 0x01, 0x00, 0x00, 0x00, 0xF4};
  PutBytes(&P, S1, sizeof(S1));
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, U(QWCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(QWPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(QWData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(HookContext, U(Stack), 0x30000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  struct HookRunner RX = {.Thread = CreateThreadAt(HookContext, U(QWPage) + 0x800, U(Stack) + 0x8000)};
  struct HookRunner RS = {.Thread = CreateThreadAt(HookContext, U(SEntry), U(Stack) + 0x18000)};
  QWY.Thread = CreateThreadAt(HookContext, U(YEntry), U(Stack) + 0x28000);
  pthread_create(&RS.Host, NULL, HookRun, &RS);
  usleep(20000); /* S spins in its translation */
  fexmac_testing_set_apply_hook(QWApplyHook, NULL);
  pthread_create(&RX.Host, NULL, HookRun, &RX);
  pthread_join(RX.Host, NULL);
  fexmac_testing_set_apply_hook(NULL, NULL);
  pthread_join(RS.Host, NULL);
  if (atomic_load(&QWFired)) {
    pthread_join(QWY.Host, NULL);
  }
  const uint32_t First = ((volatile uint32_t*)QWData)[4], Second = ((volatile uint32_t*)QWData)[6];
  printf("  hook fired %d; Y's first call %u, its call after the published store %u (x86 1); stops %d, %d, %d; code writes %llu\n",
         atomic_load(&QWFired), First, Second, RX.Stop.reason, RS.Stop.reason, QWY.Stop.reason,
         (unsigned long long)fexmac_memory_code_write_count(HookContext));
  Check(atomic_load(&QWFired), "another thread's first translation from the page was held between its mark and its mprotect");
  Check(QWY.Stop.reason == FEXMAC_STOP_HALT && RS.Stop.reason == FEXMAC_STOP_HALT && Second == 1,
        "a store made before the protection was applied is seen by a translation that found the mark set");
  fexmac_thread_destroy(RX.Thread);
  fexmac_thread_destroy(RS.Thread);
  fexmac_thread_destroy(QWY.Thread);
  fexmac_context_destroy(HookContext);
}

/* Fifth review: the address of an instruction fetch fault. The translator reads guest code
 * byte by byte; when a byte in the MIDDLE of an instruction cannot be fetched (the page was
 * made inaccessible between two reads: here the test's fetch end), the fault address must be
 * x86's, the first byte of the instruction in the page that could not be fetched from: the
 * instruction's address (case 0: it reported rip+1), or the start of the next page for an
 * instruction that straddles into it (case 1, unchanged). */
static void TestFetchFaultAddress(void) {
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  const uint8_t Mov[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xF4}; /* mov eax, 1; hlt */
  memcpy(Code + 0x100, Mov, sizeof(Mov));
  memcpy(Code + 0x1000 - 2, Mov, sizeof(Mov)); /* straddles the 4K boundary after 2 bytes */
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, U(Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, U(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  const uint64_t Rip[2] = {U(Code) + 0x100, U(Code) + 0x1000 - 2};
  const uint64_t End[2] = {Rip[0] + 1, U(Code) + 0x1000 + 1};
  const uint64_t Want[2] = {Rip[0], U(Code) + 0x1000};
  for (int Case = 0; Case < 2; ++Case) {
    fexmac_thread* T = CreateThreadAt(HookContext, Rip[Case], U(Stack) + 0x8000);
    fexmac_testing_set_fetch_end(HookContext, End[Case]);
    const fexmac_stop S = Run(T);
    fexmac_testing_set_fetch_end(HookContext, 0);
    printf("  case %d: stop %d at %#llx, fault %#llx (x86 %#llx), access %u\n", Case, S.reason, (unsigned long long)S.instruction_address,
           (unsigned long long)S.fault_address, (unsigned long long)Want[Case], S.access);
    Check(S.reason == FEXMAC_STOP_GUEST_FAULT && S.access == FEXMAC_ACCESS_EXECUTE && S.instruction_address == Rip[Case] && S.fault_address == Want[Case],
          "case %d: a fetch fault at the instruction, its address the first byte in the page that could not be fetched from", Case);
    fexmac_thread_destroy(T);
  }
  fexmac_context_destroy(HookContext);
}

static const struct Subtest Subtests[] = {
  {"mc-hook-stale-fault-during-lift", TestStaleFaultDuringLift, 0, NULL, NULL, 0},
  {"mc-hook-range-before-count", TestRangeBeforeCount, 0, NULL, NULL, 0},
  {"mc-hook-late-limit-handed-on", TestLateLimitHandedOn, 0, NULL, NULL, 0},
  {"mc-hook-fork-during-apply", TestForkDuringApply, 0, NULL, NULL, 0},
  {"mc-hook-smc-only-written-pages", TestSMCOnlyWrittenPages, 0, NULL, NULL, 0},
  {"mc-hook-f1-protect-before-read", TestF1ProtectBeforeRead, 0, NULL, NULL, 0},
  {"mc-hook-f6-lift-during-report", TestF6LiftDuringReport, 0, NULL, NULL, 0},
  {"mc-hook-f6-code-protection-during-classification", TestF6CodeProtectionDuringClassification, 0, NULL, NULL, 0},
  {"mc-hook-smc-move-waits-for-safe-points", TestSMCMoveWaitsForSafePoints, 0, NULL, NULL, 0},
  {"mc-hook-protect-keeps-protection-no-wait", TestProtectKeepsProtection, 0, NULL, NULL, 0},
  {"mc-hook-protect-rx-to-rwx-gets-protection", TestProtectMakesWritableGetsProtection, 0, NULL, NULL, 0},
  {"mc-hook-store-to-page-without-translations-waits", TestStoreToPageWithoutTranslationsWaits, 0, NULL, NULL, 0},
  {"mc-hook-protect-rx-rw-rwx-gets-protection", TestProtectThroughNonExecutable, 0, NULL, NULL, 0},
  {"mc-hook-query-waits-for-applied-protection", TestQueryWaitsForAppliedProtection, 0, NULL, NULL, 0},
  {"mc-hook-embedder-fault-safe-point-code-write", TestEmbedderFaultSafePointCodeWrite, 0, NULL, NULL, 0},
  {"mc-hook-embedder-fault-safe-point-window", TestEmbedderFaultSafePointWindow, 0, NULL, NULL, 0},
  {"mc-hook-write-window-waits-for-safe-points", TestWriteWindowWaitsForSafePoints, 0, NULL, NULL, 0},
  {"mc-hook-guest-stack-write-races-protection", TestGuestStackWriteRacesProtection, 0, NULL, NULL, 0},
  {"mc-hook-release-after-later-discard", TestReleaseAfterLaterDiscard, 0, NULL, NULL, 0},
  {"mc-hook-fetch-fault-address", TestFetchFaultAddress, 0, NULL, NULL, 0},
  {"mc-hook-limit-during-unprotect", TestLimitDuringUnprotect, 0, NULL, NULL, 0},
  {"mc-hook-range-limit-during-unprotect", TestRangeLimitDuringUnprotect, 0, NULL, NULL, 0},
  {"mc-hook-limit-during-protect", TestLimitDuringProtect, 0, NULL, NULL, 0},
  {"mc-hook-lift-during-guest-protect", TestLiftDuringGuestProtect, 0, NULL, NULL, 0},
};

int main(int argc, char** argv) {
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), 60);
}
