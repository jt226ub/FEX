/* SPDX-License-Identifier: MIT */
/*
 * fexmac_sent_review_test: signals sent to threads running guest code, from the two
 * independent reviews of the round 5 gate's sent-signal change (r5-reports/
 * sent-signal-review-1.md, -2.md), adopted, plus the rule's unit tests. Linked against the
 * fexmac_testing build (the fault hook, fexmac_testing_is_sent_signal[_nested]).
 *
 *  rv-*        review 2: nested arrivals (rv-nested-hook), one answer per look
 *              (rv-decision-sequence), repeated first touches of one address (rv-same-page-
 *              ignored, -counting, -way2), embedder limits (rv-limit-segv, rv-limit-bus),
 *              thread start and exit (rv-thread-churn), safe points (rv-safe-points), a
 *              SIGBUS storm over the handler's own work (rv-sigbus-misaligned), a real
 *              SIGSEGV racing another thread's mmap/munmap (rv-toggle);
 *  review-*    review 1: the main thread's stack guard (review-stack-guard-handler,
 *              -nohandler), repeated first touches with SIGSEGV ignored (review-backstop-
 *              ignored) and with a handler (review-same-address), the classification of a
 *              real stack-guard SIGSEGV, twice per signal (review-classify-stack-guard);
 *  sent-rule-* the rule on fabricated signal contexts: every access form the translator
 *              emits, regions above the address, instruction aborts, nested SIGBUS;
 *  sent-decision-once-way1, -way2: a mapping change between two looks at one real fault
 *              does not change the decision.
 */
#include "TestSupport.h"
#include "fexmac_testing.h"

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

/* ======== review 2 ======== */

static atomic_int DeliveredSegv, DeliveredBus, Merged, Way2Handled;
static atomic_int LastCode;
static atomic_ullong LastPC;
static int Way2;
static void Counting(int Signal, siginfo_t* Info, void* Context) {
  ucontext_t* U = Context;
  if (Way2 && fexmac_handle_fault(Signal, Info, Context)) {
    atomic_fetch_add(&Way2Handled, 1);
    return;
  }
  if (Info->si_addr && (uint64_t)(uintptr_t)Info->si_addr == U->uc_mcontext->__es.__far) {
    atomic_fetch_add(&Merged, 1);
  }
  atomic_store(&LastCode, Info->si_code);
  atomic_store(&LastPC, U->uc_mcontext->__ss.__pc);
  atomic_fetch_add(Signal == SIGBUS ? &DeliveredBus : &DeliveredSegv, 1);
}
static void Install(int Mode /* 0 counting, 1 SIG_IGN, 2 way 2 */) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  if (Mode == 1) {
    A.sa_handler = SIG_IGN;
  } else {
    A.sa_sigaction = Counting;
    A.sa_flags = SA_SIGINFO | SA_NODEFER;
  }
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  Way2 = Mode == 2;
  if (Mode != 2) {
    fexmac_install_fault_handlers();
  }
}
static int Delivered(void) {
  return atomic_load(&DeliveredSegv) + atomic_load(&DeliveredBus);
}
static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

/* ---- 1. nested arrivals, deterministic: signals raised from inside fexmac_handle_fault ---- */
static int HookSegv = 2, HookBus = 1;
static void RaiseHook(void* Address) {
  (void)Address;
  for (int i = 0; i < HookSegv; ++i) {
    pthread_kill(pthread_self(), SIGSEGV);
  }
  for (int i = 0; i < HookBus; ++i) {
    pthread_kill(pthread_self(), SIGBUS);
  }
}
static void TestNestedHook(void) {
  if (getenv("RV_HOOK_SEGV")) HookSegv = atoi(getenv("RV_HOOK_SEGV"));
  if (getenv("RV_HOOK_BUS")) HookBus = atoi(getenv("RV_HOOK_BUS"));
  Install(0);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Load[] = {0x8B, 0x02, 0xF4}; /* mov eax, [rdx]; hlt */
  memcpy(Code, Load, sizeof Load);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  uint8_t* Hole = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  munmap(Hole, (size_t)1 << 30);
  Hole += (size_t)1 << 29;
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RDX] = (uint64_t)(uintptr_t)Hole + 8;
  SetState(Thread, &S);
  if (!getenv("RV_NOHOOK")) fexmac_testing_set_fault_hook(RaiseHook);
  fexmac_stop Stop = Run(Thread);
  fexmac_testing_set_fault_hook(NULL);
  printf("  hook raised %d SIGSEGV + %d SIGBUS inside the handling of a real SIGSEGV\n", HookSegv, HookBus);
  printf("  delivered to the embedder: SIGSEGV %d, SIGBUS %d; last si_code %d, last pc 0x%llx (fexmac_handle_fault at %p)\n",
         atomic_load(&DeliveredSegv), atomic_load(&DeliveredBus), atomic_load(&LastCode), (unsigned long long)atomic_load(&LastPC),
         (void*)fexmac_handle_fault);
  printf("  run: reason %d trap %u address 0x%llx (expected 0x%llx)\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address,
         (unsigned long long)S.gpr[RDX]);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.fault_address == S.gpr[RDX], "the real fault still reported");
  Check(atomic_load(&DeliveredSegv) >= 1 && atomic_load(&DeliveredBus) == HookBus, "each signal number delivered");
  Check(atomic_load(&DeliveredSegv) == HookSegv, "every SIGSEGV delivered (a plain process would deliver %d)", HookSegv);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- 2. one answer, however often a signal is looked at (successor of rv-backstop-sequence:
 * the removed 64-repeat backstop answered 'fault' at look 65 and 'sent' at look 66) ---- */
static void Sequence(uint64_t Far, int Expected, const char* What) {
  static uint32_t CodeWord[4] = {0xB9000020u}; /* str w0, [x1] */
  _STRUCT_MCONTEXT64 M;
  memset(&M, 0, sizeof M);
  M.__es.__esr = 0x92000047; /* data abort, write, translation fault level 3 */
  M.__es.__far = Far;
  M.__ss.__pc = (uint64_t)(uintptr_t)CodeWord;
  M.__ss.__x[1] = Far;
  ucontext_t U;
  memset(&U, 0, sizeof U);
  U.uc_mcontext = &M;
  siginfo_t Info;
  memset(&Info, 0, sizeof Info);
  Info.si_signo = SIGSEGV;
  Info.si_code = SEGV_ACCERR;
  Info.si_addr = (void*)(uintptr_t)Far;
  int Same = 0;
  for (int i = 0; i < 199; ++i) {
    Same += fexmac_testing_is_sent_signal(&Info, &U) == Expected;
  }
  printf("  %s: %d of 199 looks answered %s\n", What, Same, Expected ? "sent" : "fault");
  Check(Same == 199, "%s: every look gives the same answer", What);
}
static uint64_t StackGuardAddress(void);
static void TestDecisionSequence(void) {
  uint8_t* Page = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Sequence((uint64_t)(uintptr_t)Page + 0x10, 1, "a store's first touch on a writable page (merged)");
  Sequence(StackGuardAddress(), 0, "a store into the main thread's stack guard (a real SIGSEGV at a mapped address)");
}

/* ---- 3. repeated first touches of the SAME address during a SIGSEGV storm ---- */
static atomic_int RemapDone;
static uint8_t* SamePage;
static void* Remapper(void* Arg) {
  (void)Arg;
  while (!atomic_load(&RemapDone)) {
    mmap(SamePage, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  }
  return NULL;
}
struct Sender {
  pthread_t Target;
  fexmac_thread* Thread;
  int Signal, Count, WaitDelivery;
  atomic_int Sent, Lost, Done;
  atomic_int* Stopped;
};
static void* SenderMain(void* Arg) {
  struct Sender* S = Arg;
  struct timespec T = {0, 20000};
  nanosleep(&T, NULL);
  for (int i = 0; i < S->Count; ++i) {
    const int Before = Delivered() + (S->Stopped ? atomic_load(S->Stopped) : 0);
    pthread_kill(S->Target, S->Signal);
    atomic_fetch_add(&S->Sent, 1);
    if (!S->WaitDelivery) {
      nanosleep(&T, NULL);
      continue;
    }
    const uint64_t Start = NowNs();
    while (Delivered() + (S->Stopped ? atomic_load(S->Stopped) : 0) == Before) {
      if (NowNs() - Start > 1000000000ull) {
        atomic_fetch_add(&S->Lost, 1);
        break;
      }
      nanosleep(&T, NULL);
    }
  }
  atomic_store(&S->Done, 1);
  if (S->Thread) {
    fexmac_thread_request_stop(S->Thread);
  }
  return NULL;
}
static int StormCount(int Default) {
  return getenv("FEXMAC_STORM_SIGNALS") ? atoi(getenv("FEXMAC_STORM_SIGNALS")) : Default;
}
static void SamePageStorm(int Mode) {
  Install(Mode);
  struct sigaction Mine;
  sigaction(SIGSEGV, NULL, &Mine);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Loop[] = {0x89, 0x03, 0xEB, 0xFC}; /* .l: mov [rbx], eax; jmp .l */
  memcpy(Code, Loop, sizeof Loop);
  SamePage = MapGuestMemory(0x4000);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = (uint64_t)(uintptr_t)SamePage + 0x40;
  S.gpr[RAX] = 7;
  SetState(Thread, &S);
  atomic_int Stopped = 0;
  struct Sender Snd;
  memset(&Snd, 0, sizeof Snd);
  Snd.Target = pthread_self();
  Snd.Thread = Thread;
  Snd.Signal = SIGSEGV;
  Snd.Count = StormCount(3000);
  Snd.WaitDelivery = Mode != 1;
  Snd.Stopped = &Stopped;
  pthread_t R, T;
  atomic_store(&RemapDone, 0);
  pthread_create(&R, NULL, Remapper, NULL);
  pthread_create(&T, NULL, SenderMain, &Snd);
  int Printed = 0;
  for (;;) {
    fexmac_stop Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      break;
    }
    atomic_fetch_add(&Stopped, 1);
    if (++Printed <= 3) {
      printf("  run stopped: reason %d trap %u address 0x%llx\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address);
    }
    S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    SetState(Thread, &S);
  }
  pthread_join(T, NULL);
  atomic_store(&RemapDone, 1);
  pthread_join(R, NULL);
  struct sigaction Now;
  sigaction(SIGSEGV, NULL, &Now);
  const int StillInstalled = Now.sa_sigaction == Mine.sa_sigaction;
  printf("  mode %d: %d sent, %d delivered (%d merged), %d handled by fexmac_handle_fault, %d stopped the run, %d lost; library's SIGSEGV "
         "handler still installed: %s\n",
         Mode, atomic_load(&Snd.Sent), Delivered(), atomic_load(&Merged), atomic_load(&Way2Handled), atomic_load(&Stopped), atomic_load(&Snd.Lost),
         StillInstalled ? "yes" : "NO");
  if (Mode == 1) {
    Check(StillInstalled, "SIG_IGN embedder: the library's SIGSEGV handler is still installed after the storm");
  } else {
    Check(atomic_load(&Stopped) == 0 && atomic_load(&Snd.Lost) == 0 && Delivered() == Snd.Count, "every sent SIGSEGV delivered, none stopped the run");
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestSamePageIgnored(void) {
  SamePageStorm(1);
}
static void TestSamePageCounting(void) {
  SamePageStorm(0);
}
static void TestSamePageWay2(void) {
  SamePageStorm(2);
}

/* ---- 4. embedder limits during a SIGSEGV storm ---- */
static fexmac_context* LimitContext;
static atomic_int LimitFaults, LimitDone;
static uint8_t* LimitRegion;
static void LimitHandler(int Signal, siginfo_t* Info, void* Context) {
  const int Access = fexmac_fault_access(Signal, Info, Context);
  if (Access) {
    const uint64_t Page = (uint64_t)(uintptr_t)Info->si_addr & ~(uint64_t)0x3FFF;
    fexmac_memory_limit(LimitContext, Page, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    atomic_fetch_add(&LimitFaults, 1);
    return;
  }
  atomic_fetch_add(Signal == SIGBUS ? &DeliveredBus : &DeliveredSegv, 1);
}
static void* Limiter(void* Arg) {
  (void)Arg;
  unsigned i = 0;
  struct timespec T = {0, 30000};
  while (!atomic_load(&LimitDone)) {
    fexmac_memory_limit(LimitContext, (uint64_t)(uintptr_t)LimitRegion + (i++ % 16) * 0x4000, 0x4000, FEXMAC_PROT_READ);
    nanosleep(&T, NULL);
  }
  return NULL;
}
static void LimitStorm(int Signal) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = LimitHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  fexmac_install_fault_handlers();
  LimitContext = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  /* .l: mov [rbx+rsi], eax; add rsi, 0x4000; and rsi, 0x3ffff; jmp .l */
  const uint8_t Loop[] = {0x89, 0x04, 0x33, 0x48, 0x81, 0xC6, 0x00, 0x40, 0x00, 0x00, 0x48, 0x81, 0xE6, 0xFF, 0xFF, 0x03, 0x00, 0xEB, 0xED};
  memcpy(Code, Loop, sizeof Loop);
  LimitRegion = MapGuestMemory(0x40000);
  CheckResult(fexmac_memory_map(LimitContext, (uint64_t)(uintptr_t)Code, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
              "register code");
  CheckResult(fexmac_memory_map(LimitContext, (uint64_t)(uintptr_t)LimitRegion, 0x40000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK,
              "register region");
  fexmac_thread* Thread = CreateThreadAt(LimitContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = (uint64_t)(uintptr_t)LimitRegion;
  S.gpr[RSI] = 0;
  SetState(Thread, &S);
  atomic_int Stopped = 0;
  struct Sender Snd;
  memset(&Snd, 0, sizeof Snd);
  Snd.Target = pthread_self();
  Snd.Thread = Thread;
  Snd.Signal = Signal;
  Snd.Count = StormCount(Signal == SIGBUS ? 100 : 2000); /* each lost SIGBUS costs the 1 s timeout */
  Snd.WaitDelivery = 1;
  Snd.Stopped = &Stopped;
  pthread_t L, T;
  atomic_store(&LimitDone, 0);
  pthread_create(&L, NULL, Limiter, NULL);
  pthread_create(&T, NULL, SenderMain, &Snd);
  int Printed = 0;
  for (;;) {
    fexmac_stop Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      break;
    }
    atomic_fetch_add(&Stopped, 1);
    if (++Printed <= 3) {
      printf("  run stopped: reason %d trap %u address 0x%llx\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address);
    }
  }
  pthread_join(T, NULL);
  atomic_store(&LimitDone, 1);
  pthread_join(L, NULL);
  printf("  %s storm: %d sent, %d delivered, %d stopped, %d lost; %d limit faults handled by the embedder\n", Signal == SIGBUS ? "SIGBUS" : "SIGSEGV",
         atomic_load(&Snd.Sent), Delivered(), atomic_load(&Stopped), atomic_load(&Snd.Lost), atomic_load(&LimitFaults));
  Check(atomic_load(&LimitFaults) > 0, "limit faults happened");
  if (Signal == SIGSEGV) {
    Check(atomic_load(&Stopped) == 0 && atomic_load(&Snd.Lost) == 0 && Delivered() == Snd.Count, "every sent signal delivered exactly once");
  } else {
    /* A sent SIGBUS that coincides with a fault is the stated limit (fexmac.h): measured. */
    Check(atomic_load(&Stopped) == 0, "no sent SIGBUS stopped the run");
  }
  fexmac_memory_limit(LimitContext, (uint64_t)(uintptr_t)LimitRegion, 0x40000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(LimitContext);
}
static void TestLimitSegv(void) {
  LimitStorm(SIGSEGV);
}
static void TestLimitBus(void) {
  LimitStorm(SIGBUS);
}

/* ---- 5. thread start and exit churn: signals into running, exiting and destructing threads ---- */
static fexmac_context* ChurnContext;
static uint8_t* ChurnCode;
static uint8_t* ChurnData;
static atomic_ullong ChurnCursor;
static pthread_key_t ChurnKey;
static atomic_int ChurnAlive;     /* 1 while the current worker may be signalled */
static atomic_int ChurnSending;   /* the sender is inside pthread_kill */
static atomic_int ChurnInDtor, ChurnDtorSignals;
static pthread_t ChurnTarget;
static atomic_int ChurnSent;
static void ChurnDestructor(void* Value) {
  (void)Value;
  /* Late in thread exit (after the C++ thread_local destructors, whose key is older):
   * stay a moment so that signals arrive here, then close the window. */
  const int Before = Delivered();
  atomic_store(&ChurnInDtor, 1);
  const uint64_t Start = NowNs();
  while (NowNs() - Start < 300000) {
  }
  atomic_fetch_add(&ChurnDtorSignals, Delivered() - Before);
  atomic_store(&ChurnAlive, 0);
  while (atomic_load(&ChurnSending)) {
  }
}
/* The worker starts once the main thread has published it (ChurnTarget, ChurnAlive). Without
 * this a worker that ran to its end before the main thread got that far (the main thread
 * descheduled for half a millisecond: 1 run in 20 to 300 with other tests loading the
 * machine) left the main thread waiting for ever for a worker that was gone. */
static atomic_int ChurnGo;
static void* ChurnWorker(void* Arg) {
  (void)Arg;
  while (!atomic_load(&ChurnGo)) {
  }
  pthread_setspecific(ChurnKey, (void*)1);
  fexmac_thread* Thread = NULL;
  if (fexmac_thread_create(ChurnContext, &Thread) != FEXMAC_OK) {
    return (void*)1;
  }
  fexmac_x86_state S = GetState(Thread);
  S.rip = (uint64_t)(uintptr_t)ChurnCode;
  S.gpr[RSP] = (uint64_t)(uintptr_t)(ChurnCode + 0x10000 - 64);
  S.gpr[RBX] = atomic_fetch_add(&ChurnCursor, 4 * 0x4000) % ((uint64_t)1 << 32) + (uint64_t)(uintptr_t)ChurnData;
  S.gpr[RCX] = 4;
  SetState(Thread, &S);
  fexmac_stop Stop = Run(Thread);
  fexmac_thread_destroy(Thread);
  return (void*)(uintptr_t)(Stop.reason == FEXMAC_STOP_HALT ? 0 : 2);
}
static atomic_int ChurnDone;
static void* ChurnSender(void* Arg) {
  (void)Arg;
  struct timespec T = {0, 15000};
  while (!atomic_load(&ChurnDone)) {
    atomic_store(&ChurnSending, 1);
    if (atomic_load(&ChurnAlive)) {
      const int Before = Delivered();
      if (pthread_kill(ChurnTarget, SIGSEGV) == 0) {
        atomic_fetch_add(&ChurnSent, 1);
        /* Wait for this one (the target cannot exit meanwhile: its destructor waits). */
        const uint64_t Start = NowNs();
        while (Delivered() == Before && NowNs() - Start < 1000000000ull) {
        }
      }
    }
    atomic_store(&ChurnSending, 0);
    nanosleep(&T, NULL);
  }
  return NULL;
}
/* Says where the test stands when no worker has finished for 5 seconds (a hang, or signals
 * that each cost the sender its 1 s wait), so that a timeout names its cause. */
static atomic_int ChurnFinished;
static void* ChurnWatch(void* Arg) {
  (void)Arg;
  int Last = -1, Quiet = 0;
  while (!atomic_load(&ChurnDone)) {
    usleep(1000000);
    const int Now = atomic_load(&ChurnFinished);
    Quiet = Now == Last ? Quiet + 1 : 0;
    Last = Now;
    if (Quiet >= 5 && Quiet % 5 == 0) {
      fprintf(stderr, "  no worker finished for %d s: %d finished, worker alive %d, in its destructor %d, sender in pthread_kill %d, sent %d, delivered %d\n", Quiet,
              Now, atomic_load(&ChurnAlive), atomic_load(&ChurnInDtor), atomic_load(&ChurnSending), atomic_load(&ChurnSent), Delivered());
      /* Where the worker is: its run state and registers (it is this process's own thread). */
      const mach_port_t Port = pthread_mach_thread_np(ChurnTarget);
      arm_thread_state64_t State;
      mach_msg_type_number_t Count = ARM_THREAD_STATE64_COUNT;
      thread_basic_info_data_t Basic;
      mach_msg_type_number_t BasicCount = THREAD_BASIC_INFO_COUNT;
      const kern_return_t K1 = thread_info(Port, THREAD_BASIC_INFO, (thread_info_t)&Basic, &BasicCount);
      const kern_return_t K2 = thread_get_state(Port, ARM_THREAD_STATE64, (thread_state_t)&State, &Count);
      Dl_info Where;
      memset(&Where, 0, sizeof Where);
      if (K2 == KERN_SUCCESS) {
        dladdr((void*)(uintptr_t)arm_thread_state64_get_pc(State), &Where);
      }
      fprintf(stderr, "  worker: pthread_kill(0) %d, thread_info %d (run state %d, flags %#x, suspend count %d), thread_get_state %d: pc %#llx (%s + %#llx) lr %#llx sp %#llx\n",
              pthread_kill(ChurnTarget, 0), K1, K1 == KERN_SUCCESS ? Basic.run_state : -1, K1 == KERN_SUCCESS ? (unsigned)Basic.flags : 0,
              K1 == KERN_SUCCESS ? Basic.suspend_count : -1, K2,
              K2 == KERN_SUCCESS ? (unsigned long long)arm_thread_state64_get_pc(State) : 0, Where.dli_sname ? Where.dli_sname : "?",
              K2 == KERN_SUCCESS && Where.dli_saddr ? (unsigned long long)(arm_thread_state64_get_pc(State) - (uint64_t)(uintptr_t)Where.dli_saddr) : 0,
              K2 == KERN_SUCCESS ? (unsigned long long)arm_thread_state64_get_lr(State) : 0, K2 == KERN_SUCCESS ? (unsigned long long)arm_thread_state64_get_sp(State) : 0);
    }
  }
  return NULL;
}
static void TestThreadChurn(void) {
  Install(0);
  pthread_key_create(&ChurnKey, ChurnDestructor);
  ChurnContext = CreateContext(NULL, NULL);
  ChurnCode = MapGuestMemory(0x10000);
  /* .l: mov [rbx], eax; add rbx, 0x4000; dec rcx; jnz .l; hlt (first touches) */
  const uint8_t Loop[] = {0x89, 0x03, 0x48, 0x81, 0xC3, 0x00, 0x40, 0x00, 0x00, 0x48, 0xFF, 0xC9, 0x75, 0xF2, 0xF4};
  memcpy(ChurnCode, Loop, sizeof Loop);
  ChurnData = mmap(NULL, (size_t)1 << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  pthread_t Sender, Watch;
  pthread_create(&Sender, NULL, ChurnSender, NULL);
  pthread_create(&Watch, NULL, ChurnWatch, NULL);
  const int Threads = getenv("FEXMAC_CHURN_THREADS") ? atoi(getenv("FEXMAC_CHURN_THREADS")) : 1500;
  int Bad = 0;
  for (int i = 0; i < Threads; ++i) {
    pthread_t W;
    atomic_store(&ChurnInDtor, 0);
    atomic_store(&ChurnGo, 0);
    pthread_create(&W, NULL, ChurnWorker, NULL);
    ChurnTarget = W;
    atomic_store(&ChurnAlive, 1);
    atomic_store(&ChurnGo, 1);
    void* Result = NULL;
    /* The destructor closes the window (ChurnAlive = 0) and waits for the sender to be
     * outside pthread_kill: the join cannot free the thread under the sender. */
    while (atomic_load(&ChurnAlive)) {
    }
    pthread_join(W, &Result);
    Bad += Result != NULL;
    atomic_fetch_add(&ChurnFinished, 1);
  }
  atomic_store(&ChurnDone, 1);
  pthread_join(Sender, NULL);
  pthread_join(Watch, NULL);
  /* Let the last signals land. */
  usleep(100000);
  printf("  %d threads, %d bad runs; %d signals sent while a worker lived, %d delivered (%d inside the late key destructor)\n", Threads, Bad,
         atomic_load(&ChurnSent), Delivered(), atomic_load(&ChurnDtorSignals));
  Check(Bad == 0, "every worker's run halted normally");
  Check(Delivered() == atomic_load(&ChurnSent), "every signal sent to a live worker was delivered once");
  fexmac_context_destroy(ChurnContext);
}

/* ---- 6. safe points: fexmac_memory_changed_wait from another thread during a storm ---- */
static fexmac_context* SPContext;
static atomic_int SPDone, SPWaits;
static atomic_ullong SPMaxWaitNs;
static uint8_t* SPCode;
static void* SPAnnouncer(void* Arg) {
  (void)Arg;
  while (!atomic_load(&SPDone)) {
    fexmac_memory_changed(SPContext, (uint64_t)(uintptr_t)SPCode + 0x8000, 0x4000);
    const uint64_t Start = NowNs();
    fexmac_memory_changed_wait(SPContext);
    const uint64_t D = NowNs() - Start;
    if (D > atomic_load(&SPMaxWaitNs)) {
      atomic_store(&SPMaxWaitNs, D);
    }
    atomic_fetch_add(&SPWaits, 1);
  }
  return NULL;
}
static void TestSafePoints(void) {
  Install(0);
  SPContext = CreateContext(NULL, NULL);
  SPCode = MapGuestMemory(0x10000);
  /* fresh pages, endless: .l: mov [rbx], eax; add rbx, 0x4000; and rbx, rdx; or rbx, rsi; jmp .l */
  const uint8_t Loop[] = {0x89, 0x03, 0x48, 0x81, 0xC3, 0x00, 0x40, 0x00, 0x00, 0x48, 0x21, 0xD3, 0x48, 0x09, 0xF3, 0xEB, 0xEF};
  memcpy(SPCode, Loop, sizeof Loop);
  const size_t Size = (size_t)1 << 33;
  uint8_t* Data = mmap(NULL, Size * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  uint8_t* Aligned = (uint8_t*)(((uintptr_t)Data + Size - 1) & ~(uintptr_t)(Size - 1));
  fexmac_thread* Thread = CreateThreadAt(SPContext, (uint64_t)(uintptr_t)SPCode, (uint64_t)(uintptr_t)(SPCode + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = (uint64_t)(uintptr_t)Aligned;
  S.gpr[RDX] = Size - 1;
  S.gpr[RSI] = (uint64_t)(uintptr_t)Aligned;
  SetState(Thread, &S);
  atomic_int Stopped = 0;
  struct Sender Snd;
  memset(&Snd, 0, sizeof Snd);
  Snd.Target = pthread_self();
  Snd.Thread = Thread;
  Snd.Signal = SIGSEGV;
  Snd.Count = StormCount(2000);
  Snd.WaitDelivery = 1;
  Snd.Stopped = &Stopped;
  pthread_t A, T;
  pthread_create(&A, NULL, SPAnnouncer, NULL);
  pthread_create(&T, NULL, SenderMain, &Snd);
  for (;;) {
    fexmac_stop Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      break;
    }
    atomic_fetch_add(&Stopped, 1);
    printf("  run stopped: reason %d trap %u address 0x%llx\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address);
  }
  pthread_join(T, NULL);
  atomic_store(&SPDone, 1);
  pthread_join(A, NULL);
  printf("  %d sent, %d delivered (%d merged), %d stopped, %d lost; %d changed_wait calls returned, longest %.1f ms\n", atomic_load(&Snd.Sent), Delivered(),
         atomic_load(&Merged), atomic_load(&Stopped), atomic_load(&Snd.Lost), atomic_load(&SPWaits), atomic_load(&SPMaxWaitNs) / 1e6);
  Check(atomic_load(&Stopped) == 0 && atomic_load(&Snd.Lost) == 0 && Delivered() == Snd.Count, "every sent signal delivered exactly once");
  Check(atomic_load(&SPWaits) > 0, "the announcer's waits returned");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(SPContext);
}

/* ---- 7. SIGBUS storm over handler-heavy work (misaligned atomics, new translation each pass) ---- */
static void TestSigbusMisaligned(void) {
  Install(0);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Loop[] = {0xF0, 0x83, 0x03, 0x01, 0x48, 0xFF, 0xC9, 0x75, 0xF7, 0xF4};
  memcpy(Code, Loop, sizeof Loop);
  uint32_t* Counter = (uint32_t*)(uintptr_t)(Code + 0x8000 + 0x3E);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  atomic_int Stopped = 0;
  struct Sender Snd;
  memset(&Snd, 0, sizeof Snd);
  Snd.Target = pthread_self();
  Snd.Thread = Thread;
  Snd.Signal = SIGBUS;
  Snd.Count = StormCount(100); /* each lost SIGBUS costs the 1 s timeout */
  Snd.WaitDelivery = 1;
  Snd.Stopped = &Stopped;
  pthread_t T;
  pthread_create(&T, NULL, SenderMain, &Snd);
  int Passes = 0;
  while (!atomic_load(&Snd.Done)) {
    fexmac_invalidate(Context, (uint64_t)(uintptr_t)Code, 0x4000);
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RBX] = (uint64_t)(uintptr_t)Counter;
    S.gpr[RCX] = 8;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      break;
    }
    if (Stop.reason != FEXMAC_STOP_HALT) {
      atomic_fetch_add(&Stopped, 1);
    } else {
      Passes++;
    }
  }
  pthread_join(T, NULL);
  printf("  SIGBUS storm over misaligned atomics: %d sent, %d delivered, %d stopped, %d lost, %d passes\n", atomic_load(&Snd.Sent), Delivered(),
         atomic_load(&Stopped), atomic_load(&Snd.Lost), Passes);
  /* Before: the process ended (a sent SIGBUS merged with a fault the kernel resolved inside
   * the library's handling was taken for a fault in the handler). Top-level SIGBUS that
   * coincide with a fault are the stated limit (lost); measured. */
  struct sigaction Now;
  sigaction(SIGBUS, NULL, &Now);
  Check(Now.sa_sigaction != NULL && Now.sa_handler != SIG_DFL, "the library's SIGBUS handler is still installed");
  Check(atomic_load(&Stopped) == 0, "no sent SIGBUS stopped the run");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}


/* ---- 8. the residual: a REAL SIGSEGV whose address another thread maps and unmaps ---- */
static atomic_int ToggleDone, ToggleTaken;
static uint8_t* ToggleAddr;
static int ToggleNone; /* the other thread maps the address inaccessible (re-review 2) */
static void* Toggler(void* Arg) {
  (void)Arg;
  while (!atomic_load(&ToggleDone)) {
    /* A hint, never MAP_FIXED: if anything else took the address, stop (and say so). */
    uint8_t* P = mmap(ToggleAddr, 0x4000, ToggleNone ? PROT_NONE : (PROT_READ | PROT_WRITE), MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (P != MAP_FAILED) {
      munmap(P, 0x4000);
    }
    if (P != ToggleAddr) {
      atomic_store(&ToggleTaken, 1);
      break;
    }
  }
  return NULL;
}
static void TestToggle(void) {
  fexmac_install_fault_handlers(); /* no previous handler: SIG_DFL */
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Load[] = {0x8B, 0x02, 0xF4}; /* mov eax, [rdx]; hlt */
  memcpy(Code, Load, sizeof Load);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  /* A reservation far above everything else; only its middle page is toggled, the rest
   * stays reserved, so nothing else can be placed at the toggled address. */
  uint8_t* Hole = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ToggleAddr = Hole + ((size_t)1 << 29);
  munmap(ToggleAddr, 0x4000);
  struct sigaction Mine;
  sigaction(SIGSEGV, NULL, &Mine);
  pthread_t T;
  if (getenv("RV_NO_TOGGLER")) atomic_store(&ToggleDone, 1);
  pthread_create(&T, NULL, Toggler, NULL);
  const int Runs = getenv("RV_TOGGLE_RUNS") ? atoi(getenv("RV_TOGGLE_RUNS")) : 20000;
  int Faults = 0, Halts = 0, Other = 0;
  for (int i = 0; i < Runs; ++i) {
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RDX] = (uint64_t)(uintptr_t)ToggleAddr + 8;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_GUEST_FAULT) {
      Faults++;
    } else if (Stop.reason == FEXMAC_STOP_HALT) {
      Halts++;
    } else {
      Other++;
    }
  }
  atomic_store(&ToggleDone, 1);
  pthread_join(T, NULL);
  struct sigaction Now;
  sigaction(SIGSEGV, NULL, &Now);
  printf("  %d runs: %d guest faults reported, %d loads succeeded, %d other; library's SIGSEGV handler still installed: %s\n", Runs, Faults, Halts,
         Other, Now.sa_sigaction == Mine.sa_sigaction ? "yes" : "NO");
  Check(!atomic_load(&ToggleTaken), "the toggled address stayed free for the toggler");
  Check(Now.sa_sigaction == Mine.sa_sigaction && Other == 0, "the residual neither ends the process nor uninstalls the handler");
  if (ToggleNone) {
    /* The address is never accessible: every run is a fault (SIGSEGV unmapped, or SIGBUS on
     * the inaccessible mapping), none may be dropped or run for ever. */
    Check(Faults == Runs, "every load from the address, unmapped or inaccessible, is the guest's fault");
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestToggleNone(void) {
  ToggleNone = 1;
  TestToggle();
}


/* ======== review 1 ======== */
static atomic_int RDelivered, RMerged;
static _Atomic(uint64_t) RWatch;
static void RCount(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal; (void)Context;
  if (RWatch && (uint64_t)(uintptr_t)Info->si_addr == RWatch) atomic_fetch_add(&RMerged, 1);
  atomic_fetch_add(&RDelivered, 1);
}
static void RInstall(int WithHandler) {
  if (WithHandler) {
    struct sigaction A;
    memset(&A, 0, sizeof A);
    A.sa_sigaction = RCount;
    A.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &A, NULL);
    sigaction(SIGBUS, &A, NULL);
  }
  fexmac_install_fault_handlers();
}

/* The main thread's "Stack Guard" region: VM_MEMORY_STACK (30), protection NONE, just
 * below the stack that holds this frame. A real access there is a SIGSEGV at an address
 * mach_vm_region reports as mapped (reviewer probe guardregion.c). */
static uint64_t FindStackGuard(void) {
  volatile int Local = 0;
  const uint64_t Here = (uint64_t)(uintptr_t)&Local;
  mach_vm_address_t Addr = 0;
  uint64_t Best = 0;
  for (int i = 0; i < 4000; ++i) {
    mach_vm_size_t Size;
    vm_region_submap_short_info_data_64_t Info;
    mach_msg_type_number_t Count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    natural_t Depth = 0;
    if (mach_vm_region_recurse(mach_task_self(), &Addr, &Size, &Depth, (vm_region_recurse_info_t)&Info, &Count) != KERN_SUCCESS) {
      break;
    }
    if (Info.user_tag == 30 && Info.protection == 0 && Addr + Size <= Here) {
      Best = Addr + Size / 2;
    }
    Addr += Size;
  }
  return Best;
}

static void StackGuardLoad(int WithHandler) {
  RInstall(WithHandler);
  const uint64_t Guard = FindStackGuard();
  printf("  main-thread stack guard address 0x%llx\n", (unsigned long long)Guard);
  Check(Guard != 0, "found the stack guard region");
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Prog[] = {0x8B, 0x02, 0xF4}; /* mov eax, [rdx]; hlt */
  memcpy(Code, Prog, sizeof Prog);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RDX] = Guard;
  SetState(Thread, &S);
  fexmac_stop Stop = Run(Thread);
  printf("  stop reason %d trap %u address 0x%llx access %u; embedder handler called %d times\n", Stop.reason, Stop.trap_number,
         (unsigned long long)Stop.fault_address, Stop.access, atomic_load(&RDelivered));
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14 && Stop.fault_address == Guard,
        "a guest load from the host stack guard is reported as the guest's page fault");
  Check(atomic_load(&RDelivered) == 0, "and the embedder's handler is not called for it");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestStackGuardHandler(void) { StackGuardLoad(1); }
static void TestStackGuardNoHandler(void) { StackGuardLoad(0); }

/* A guest store that takes a first-touch fault at the SAME pc and SAME address again and
 * again (the embedder gives the page back between runs), while SIGSEGV is sent one at a
 * time. Every merged signal is classified at the same pc and address, with no different
 * one in between: the "64th in a row" counter does not reset on progress. */
struct RStorm { pthread_t Target; int Count; atomic_int Sent, Lost, Done; };
static atomic_int RStopped;
static uint64_t RNow(void) { struct timespec T; clock_gettime(CLOCK_MONOTONIC, &T); return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec; }
static void* RStormMain(void* Arg) {
  struct RStorm* S = Arg;
  struct timespec T = {0, 20000};
  for (int i = 0; i < S->Count; ++i) {
    const int Before = atomic_load(&RDelivered) + atomic_load(&RStopped);
    pthread_kill(S->Target, SIGSEGV);
    atomic_fetch_add(&S->Sent, 1);
    const uint64_t Start = RNow();
    while (atomic_load(&RDelivered) + atomic_load(&RStopped) == Before) {
      if (RNow() - Start > 1000000000ull) { atomic_fetch_add(&S->Lost, 1); break; }
      nanosleep(&T, NULL);
    }
  }
  atomic_store(&S->Done, 1);
  return NULL;
}
static void TestBackstopSameAddress(void) {
  RInstall(1);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Prog[] = {0x89, 0x03, 0xF4}; /* mov [rbx], eax; hlt */
  memcpy(Code, Prog, sizeof Prog);
  uint8_t* Page = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  RWatch = (uint64_t)(uintptr_t)Page + 64;
  struct RStorm Storm;
  memset(&Storm, 0, sizeof Storm);
  Storm.Target = pthread_self();
  Storm.Count = getenv("FEXMAC_STORM_SIGNALS") ? atoi(getenv("FEXMAC_STORM_SIGNALS")) : 2000;
  pthread_t T;
  pthread_create(&T, NULL, RStormMain, &Storm);
  uint64_t Runs = 0;
  int Printed = 0;
  while (!atomic_load(&Storm.Done)) {
    /* A fresh page at the same address: the next store is a first touch again. */
    mmap(Page, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RAX] = 7;
    S.gpr[RBX] = (uint64_t)(uintptr_t)Page + 64;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    ++Runs;
    if (Stop.reason != FEXMAC_STOP_HALT) {
      atomic_fetch_add(&RStopped, 1);
      if (++Printed <= 3) {
        printf("  run %llu stopped: reason %d trap %u address 0x%llx (page 0x%llx, mapped)\n", (unsigned long long)Runs, Stop.reason, Stop.trap_number,
               (unsigned long long)Stop.fault_address, (unsigned long long)(uintptr_t)Page);
      }
    }
  }
  pthread_join(T, NULL);
  printf("  %d of the delivered signals carried the store's address (merged with its first touch)\n", atomic_load(&RMerged));
  printf("  %d sent, %d reached the handler, %d stopped the run, %d lost, %llu runs\n", atomic_load(&Storm.Sent), atomic_load(&RDelivered),
         atomic_load(&RStopped), atomic_load(&Storm.Lost), (unsigned long long)Runs);
  Check(atomic_load(&RStopped) == 0 && atomic_load(&Storm.Lost) == 0 && atomic_load(&RDelivered) == Storm.Count,
        "review-backstop-same-address: every sent signal reached the handler, none stopped the run");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}


/* The process ignored SIGSEGV before the library was installed (SIG_IGN). SIGSEGV is sent
 * to the guest thread while its store takes first touches at the same pc and address
 * again and again; then the guest loads from an unmapped address, which must still be
 * reported as the guest's page fault. */
static atomic_int RIgnStop;
static void* RIgnSender(void* Arg) {
  pthread_t Target = *(pthread_t*)Arg;
  struct timespec T = {0, 30000};
  const int N = getenv("FEXMAC_STORM_SIGNALS") ? atoi(getenv("FEXMAC_STORM_SIGNALS")) : 20000;
  for (int i = 0; i < N; ++i) { pthread_kill(Target, SIGSEGV); nanosleep(&T, NULL); }
  atomic_store(&RIgnStop, 1);
  return NULL;
}
static void TestBackstopIgnored(void) {
  signal(SIGSEGV, SIG_IGN);
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Prog[] = {0x89, 0x03, 0xF4, 0x8B, 0x02, 0xF4}; /* mov [rbx], eax; hlt; mov eax, [rdx]; hlt */
  memcpy(Code, Prog, sizeof Prog);
  uint8_t* Page = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* Hole = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  munmap(Hole, 0x4000);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  pthread_t Self = pthread_self(), T;
  pthread_create(&T, NULL, RIgnSender, &Self);
  uint64_t Runs = 0, Stopped = 0;
  while (!atomic_load(&RIgnStop)) {
    mmap(Page, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RBX] = (uint64_t)(uintptr_t)Page + 64;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    ++Runs;
    Stopped += Stop.reason != FEXMAC_STOP_HALT;
  }
  pthread_join(T, NULL);
  struct sigaction Now;
  sigaction(SIGSEGV, NULL, &Now);
  printf("  %llu runs, %llu stopped; SIGSEGV action now %s\n", (unsigned long long)Runs, (unsigned long long)Stopped,
         Now.sa_handler == SIG_DFL ? "SIG_DFL (the library's handler is gone)" : Now.sa_handler == SIG_IGN ? "SIG_IGN" : "a handler");
  fflush(stdout);
  Hole = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  munmap(Hole, 0x4000);
  fexmac_x86_state S = GetState(Thread);
  S.rip = (uint64_t)(uintptr_t)Code + 3;
  S.gpr[RDX] = (uint64_t)(uintptr_t)Hole + 8;
  SetState(Thread, &S);
  fexmac_stop Stop = Run(Thread);
  printf("  final load: stop reason %d trap %u address 0x%llx\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.fault_address == (uint64_t)(uintptr_t)Hole + 8,
        "review-backstop-ignored: a guest load from an unmapped address after the storm is still the guest's page fault");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

static uint64_t StackGuardAddress(void) {
  return FindStackGuard();
}

/* review 1's ReviewClassify: a real SIGSEGV in the main thread's stack guard (no library
 * handler: this test's own), looked at twice per signal as the library's handler and
 * fexmac_handle_fault do: always "fault", however often it repeats. */
static sigjmp_buf ClassifyJump;
static int ClassifyA1, ClassifyA2;
static void ClassifyHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal;
  ClassifyA1 = fexmac_testing_is_sent_signal(Info, Context);
  ClassifyA2 = fexmac_testing_is_sent_signal(Info, Context);
  siglongjmp(ClassifyJump, 1);
}
static void TestClassifyStackGuard(void) {
  static char Alt[65536];
  stack_t SS = {.ss_sp = Alt, .ss_size = sizeof Alt};
  sigaltstack(&SS, NULL);
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = ClassifyHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
  sigaction(SIGSEGV, &A, NULL);
  volatile char* P = (volatile char*)(uintptr_t)FindStackGuard();
  int Wrong = 0;
  for (int k = 0; k < 140; ++k) {
    ClassifyA1 = ClassifyA2 = -1;
    if (!sigsetjmp(ClassifyJump, 1)) {
      (void)*P;
    }
    Wrong += ClassifyA1 != 0 || ClassifyA2 != 0;
  }
  printf("  140 real SIGSEGV in the stack guard, looked at twice each: %d not 'fault'\n", Wrong);
  Check(Wrong == 0, "review-classify-stack-guard: every look says 'fault'");
}

/* ======== the rule on fabricated contexts ======== */

/* A region with the stack tag (VM_MEMORY_STACK) and the given protection: refused accesses
 * there are real SIGSEGV (as in the main thread's stack guard), so the access kind decides. */
/* A touched region tagged as stack. Maximum: Protection becomes its MAXIMUM protection (and
 * its current one): an access that maximum refuses can never have been allowed. */
static uint8_t* StackTaggedRegion(vm_prot_t Protection, int Maximum) {
  mach_vm_address_t A = 0;
  if (mach_vm_allocate(mach_task_self(), &A, 0x4000, VM_FLAGS_ANYWHERE | VM_MAKE_TAG(VM_MEMORY_STACK)) != KERN_SUCCESS) {
    return NULL;
  }
  ((volatile uint8_t*)(uintptr_t)A)[0] = 0;
  mach_vm_protect(mach_task_self(), A, 0x4000, Maximum, Protection);
  if (Maximum) {
    mach_vm_protect(mach_task_self(), A, 0x4000, 0, Protection);
  }
  return (uint8_t*)(uintptr_t)A;
}

static int Look(int Signal, uint32_t Esr, uint64_t Far, const uint32_t* Inst, int Nested) {
  _STRUCT_MCONTEXT64 M;
  memset(&M, 0, sizeof M);
  M.__es.__esr = Esr;
  M.__es.__far = Far;
  M.__ss.__pc = (uint64_t)(uintptr_t)Inst;
  for (int r = 0; r < 29; ++r) {
    M.__ss.__x[r] = Far;
  }
  ucontext_t U;
  memset(&U, 0, sizeof U);
  U.uc_mcontext = &M;
  siginfo_t Info;
  memset(&Info, 0, sizeof Info);
  Info.si_signo = Signal;
  Info.si_code = Signal == SIGSEGV ? SEGV_ACCERR : BUS_ADRALN;
  Info.si_addr = (void*)(uintptr_t)Far;
  return Nested ? fexmac_testing_is_sent_signal_nested(&Info, &U) : fexmac_testing_is_sent_signal(&Info, &U);
}

static void Expect(int Got, int Want, const char* What) {
  Check(Got == Want, "%s: %s (got %s)", What, Want ? "sent" : "fault", Got ? "sent" : "fault");
}

static void TestRuleAccessForms(void) {
  /* Instruction words; the rule reads the one at pc for data aborts. */
  static uint32_t Ldr[1] = {0xB9400020u};       /* ldr w0, [x1] */
  static uint32_t Str[1] = {0xB9000020u};       /* str w0, [x1] */
  static uint32_t Ldp[1] = {0x29400420u};       /* ldp w0, w1, [x1] */
  static uint32_t Stp[1] = {0x29000420u};       /* stp w0, w1, [x1] */
  static uint32_t Ldxr[1] = {0x885F7C20u};      /* ldxr w0, [x1] */
  static uint32_t Stxr[1] = {0x88027C20u};      /* stxr w2, w0, [x1] */
  static uint32_t Ldadd[1] = {0xB8200020u};     /* ldadd w0, w0, [x1] */
  static uint32_t Casal[1] = {0x88E0FC20u};     /* casal w0, w0, [x1] */
  static uint32_t DcZva[1] = {0xD50B7421u};     /* dc zva, x1 */
  static uint32_t DcCivac[1] = {0xD50B7E21u};   /* dc civac, x1 */
  static uint32_t St1[1] = {0x4C007020u};       /* st1 {v0.16b}, [x1] */
  static uint32_t Ld1[1] = {0x4C407020u};       /* ld1 {v0.16b}, [x1] */
  const uint32_t ReadTranslation = 0x92000007;  /* data abort, read, translation L3 */
  const uint32_t WriteTranslation = 0x92000047; /* WnR */
  const uint32_t CacheMaintenance = 0x92000147; /* WnR and CM */
  const uint32_t ExecTranslation = 0x82000007;  /* instruction abort, translation L3 */

  uint8_t* Rw = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* StackRo = StackTaggedRegion(VM_PROT_READ, 1);
  uint8_t* StackNone = StackTaggedRegion(VM_PROT_NONE, 0);
  uint8_t* MaxNone = StackTaggedRegion(VM_PROT_NONE, 1);
  Check(StackRo && StackNone && MaxNone, "stack-tagged regions made");
  const uint64_t Guard = FindStackGuard();
  uint8_t* Reservation = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* Hole = Reservation + ((size_t)1 << 29);
  munmap(Hole, 0x4000);
  const uint64_t Text = (uint64_t)(uintptr_t)&TestRuleAccessForms;

  /* Kernel-resolved faults (the merge): the access is allowed now. */
  Expect(Look(SIGSEGV, ReadTranslation, (uint64_t)(uintptr_t)Rw, Ldr, 0), 1, "ldr, first touch of a writable page");
  Expect(Look(SIGSEGV, WriteTranslation, (uint64_t)(uintptr_t)Rw, Str, 0), 1, "str, first touch of a writable page");
  Expect(Look(SIGSEGV, ExecTranslation, Text, Ldr, 0), 1, "instruction abort on executable code (a page-in)");
  /* Real SIGSEGV: no mapping (the hole; a region above the address is not its region), the
   * main thread's stack range, or an access the region's MAXIMUM protection refuses (it can
   * never have been allowed, so no fault there was resolved). A region that refuses the
   * access now but not at its maximum raises SIGBUS for it, tagged as stack or not: a SIGSEGV
   * there merged with a resolved fault whose access was taken away since. */
  Expect(Look(SIGSEGV, ReadTranslation, (uint64_t)(uintptr_t)Hole + 8, Ldr, 0), 0, "ldr, unmapped (a region above it)");
  Expect(Look(SIGSEGV, ExecTranslation, (uint64_t)(uintptr_t)Hole, Ldr, 0), 0, "instruction abort, unmapped");
  Expect(Look(SIGSEGV, ReadTranslation, Guard, Ldr, 0), 0, "ldr, the main thread's stack guard (mapped, protection none)");
  Expect(Look(SIGSEGV, ReadTranslation, (uint64_t)(uintptr_t)StackNone, Ldr, 0), 1, "ldr, a region tagged as stack with protection none (the tag does not matter)");
  Expect(Look(SIGSEGV, ReadTranslation, (uint64_t)(uintptr_t)MaxNone, Ldr, 0), 0, "ldr, a region with no access at its maximum");
  Expect(Look(SIGSEGV, ExecTranslation, (uint64_t)(uintptr_t)StackRo, Ldr, 0), 0, "instruction abort, a region read-only at its maximum (no execute)");
  /* The access kind in a region read-only at its maximum: reads allowed, writes refused. */
  const uint64_t Ro = (uint64_t)(uintptr_t)StackRo;
  Expect(Look(SIGSEGV, ReadTranslation, Ro, Ldr, 0), 1, "ldr, region read-only at its maximum");
  Expect(Look(SIGSEGV, ReadTranslation, Ro, Ldp, 0), 1, "ldp");
  Expect(Look(SIGSEGV, ReadTranslation, Ro, Ldxr, 0), 1, "ldxr");
  Expect(Look(SIGSEGV, ReadTranslation, Ro, Ld1, 0), 1, "ld1");
  Expect(Look(SIGSEGV, WriteTranslation, Ro, Str, 0), 0, "str");
  Expect(Look(SIGSEGV, WriteTranslation, Ro, Stp, 0), 0, "stp");
  Expect(Look(SIGSEGV, WriteTranslation, Ro, Stxr, 0), 0, "stxr");
  Expect(Look(SIGSEGV, WriteTranslation, Ro, St1, 0), 0, "st1");
  Expect(Look(SIGSEGV, ReadTranslation, Ro, Ldadd, 0), 0, "ldadd reported as a read (an atomic writes)");
  Expect(Look(SIGSEGV, ReadTranslation, Ro, Casal, 0), 0, "casal reported as a read");
  Expect(Look(SIGSEGV, WriteTranslation, Ro, DcZva, 0), 0, "dc zva (writes zeros)");
  Expect(Look(SIGSEGV, CacheMaintenance, Ro, DcCivac, 0), 1, "dc civac (cache maintenance needs read only)");
  /* Statuses outside translation, access flag and permission keep their classification. */
  Expect(Look(SIGSEGV, 0x92000061, (uint64_t)(uintptr_t)Rw, Str, 0), 0, "alignment status");
  Expect(Look(SIGSEGV, 0x92000051, (uint64_t)(uintptr_t)Rw, Str, 0), 0, "tag-check status");
  /* SIGBUS: never re-examined at top level; inside the library's handling only a translation
   * or access-flag status whose access the protection allows now. */
  Expect(Look(SIGBUS, ReadTranslation, (uint64_t)(uintptr_t)Rw, Ldr, 0), 0, "SIGBUS at top level, first touch");
  Expect(Look(SIGBUS, ReadTranslation, (uint64_t)(uintptr_t)Rw, Ldr, 1), 1, "SIGBUS nested, first touch");
  Expect(Look(SIGBUS, ExecTranslation, Text, Ldr, 1), 1, "SIGBUS nested, page-in of the handler's code");
  Expect(Look(SIGBUS, 0x9200004F, (uint64_t)(uintptr_t)Rw, Str, 1), 0, "SIGBUS nested, permission status (MAP_JIT write protection looks rwx)");
  Expect(Look(SIGBUS, ReadTranslation, (uint64_t)(uintptr_t)StackNone, Ldr, 1), 0, "SIGBUS nested, protection none");
  munmap(Rw, 0x4000);
  munmap(Reservation, (size_t)1 << 30);
  mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)StackRo, 0x4000);
  mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)StackNone, 0x4000);
  mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)MaxNone, 0x4000);
}

/* ======== one decision per signal ======== */

/* A real fault in host code (this test's own load from an unmapped address); the handler
 * maps the address and only then looks: the decision made at the first look (a fault)
 * stands. Way 1: the library's handler decided before calling this one. Way 2: this handler
 * calls fexmac_handle_fault first, which decides. The load then succeeds on return. */
static volatile uint8_t* OnceAddress;
static atomic_int OnceLook, OnceCalls;
static int OnceWay2;
static void OnceHandler(int Signal, siginfo_t* Info, void* Context) {
  atomic_fetch_add(&OnceCalls, 1);
  if (OnceWay2 && fexmac_handle_fault(Signal, Info, Context)) {
    return;
  }
  if ((uintptr_t)Info->si_addr == (uintptr_t)OnceAddress) {
    void* P = mmap((void*)(uintptr_t)OnceAddress, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    (void)P;
    atomic_store(&OnceLook, fexmac_testing_is_sent_signal(Info, Context));
  }
}
static void DecisionOnce(int Way2) {
  OnceWay2 = Way2;
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = OnceHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  if (!Way2) {
    fexmac_install_fault_handlers();
  }
  uint8_t* Reservation = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  OnceAddress = Reservation + ((size_t)1 << 29);
  munmap((void*)(uintptr_t)OnceAddress, 0x4000);
  atomic_store(&OnceLook, -1);
  const uint8_t Value = *OnceAddress; /* faults: unmapped */
  printf("  way %d: handler called %d times; its look after mapping the address said %s; the load read %u\n", Way2 ? 2 : 1, atomic_load(&OnceCalls),
         atomic_load(&OnceLook) == 0 ? "fault (the first decision)" : atomic_load(&OnceLook) == 1 ? "sent (decided again)" : "nothing", Value);
  Check(atomic_load(&OnceLook) == 0, "the decision made at the first look stands after the address was mapped");
  Check(atomic_load(&OnceCalls) == 1 && Value == 0, "one delivery, and the load then succeeded");
  munmap(Reservation, (size_t)1 << 30);
}
static void TestDecisionOnceWay1(void) {
  DecisionOnce(0);
}
static void TestDecisionOnceWay2(void) {
  DecisionOnce(1);
}

static const struct Subtest Subtests[] = {
  {"rv-nested-hook", TestNestedHook, 0, NULL, NULL, 0},
  {"rv-decision-sequence", TestDecisionSequence, 0, NULL, NULL, 0},
  {"rv-same-page-ignored", TestSamePageIgnored, 0, NULL, NULL, 0},
  {"rv-same-page-counting", TestSamePageCounting, 0, NULL, NULL, 0},
  {"rv-same-page-way2", TestSamePageWay2, 0, NULL, NULL, 0},
  {"rv-limit-segv", TestLimitSegv, 0, NULL, NULL, 0},
  {"rv-limit-bus", TestLimitBus, 0, NULL, NULL, 0},
  {"rv-thread-churn", TestThreadChurn, 0, NULL, NULL, 0},
  {"rv-safe-points", TestSafePoints, 0, NULL, NULL, 0},
  {"rv-sigbus-misaligned", TestSigbusMisaligned, 0, NULL, NULL, 0},
  {"rv-toggle", TestToggle, 0, NULL, NULL, 0},
  {"rv-toggle-none", TestToggleNone, 0, NULL, NULL, 0},
  {"review-backstop-ignored", TestBackstopIgnored, 0, NULL, NULL, 0},
  {"review-stack-guard-handler", TestStackGuardHandler, 0, NULL, NULL, 0},
  {"review-stack-guard-nohandler", TestStackGuardNoHandler, 0, NULL, NULL, 0},
  {"review-same-address", TestBackstopSameAddress, 0, NULL, NULL, 0},
  {"review-classify-stack-guard", TestClassifyStackGuard, 0, NULL, NULL, 0},
  {"sent-rule-access-forms", TestRuleAccessForms, 0, NULL, NULL, 0},
  {"sent-decision-once-way1", TestDecisionOnceWay1, 0, NULL, NULL, 0},
  {"sent-decision-once-way2", TestDecisionOnceWay2, 0, NULL, NULL, 0},
};

/* SentShapeTest.c: signals that coincide with real faults, the re-reviews' tests. */
extern const struct Subtest SentShapeSubtests[];
extern const size_t SentShapeSubtestCount;

int main(int argc, char** argv) {
  const size_t Own = sizeof(Subtests) / sizeof(Subtests[0]);
  struct Subtest* All = malloc(sizeof(struct Subtest) * (Own + SentShapeSubtestCount));
  memcpy(All, Subtests, sizeof(Subtests));
  memcpy(All + Own, SentShapeSubtests, sizeof(struct Subtest) * SentShapeSubtestCount);
  return RunSubtests(argc, argv, All, Own + SentShapeSubtestCount, 300);
}
