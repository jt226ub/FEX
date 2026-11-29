/* SPDX-License-Identifier: MIT */
/*
 * The statement in docs/macOS-embedding-interface.md ("Signals sent from outside"): with
 * fexmac_install_fault_handlers, a SIGSEGV or SIGBUS sent to the process (kill,
 * pthread_kill) while the embedder's chained handler for it is running re-enters that
 * handler, even if the handler was installed without SA_NODEFER (which without the
 * library would hold the second signal until the first handler returns). The library
 * never blocks SIGSEGV and SIGBUS around the chained handler, because on macOS a fault
 * while its signal is blocked hangs the thread.
 *
 * The embedder's handler is installed without SA_NODEFER and sends the same signal to
 * its own thread once, from inside itself. Recorded: the deepest nesting seen and how
 * many times it ran.
 */
#include "TestSupport.h"

#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static volatile int Depth, MaxDepth, Calls;

static void EmbedderHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Info;
  (void)Context;
  ++Calls;
  if (++Depth > MaxDepth) {
    MaxDepth = Depth;
  }
  if (Calls == 1) {
    pthread_kill(pthread_self(), Signal);
  }
  --Depth;
}

static void Install(int Signal) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = EmbedderHandler;
  A.sa_flags = SA_SIGINFO; /* no SA_NODEFER */
  sigemptyset(&A.sa_mask);
  sigaction(Signal, &A, NULL);
}

static void SendTwice(int Signal, int WithLibrary) {
  Install(Signal);
  if (WithLibrary) {
    fexmac_install_fault_handlers();
  }
  Depth = MaxDepth = Calls = 0;
  pthread_kill(pthread_self(), Signal);
  const char* Name = Signal == SIGSEGV ? "SIGSEGV" : "SIGBUS";
  printf("  %s sent, %s the library: handler ran %d times, deepest nesting %d\n", Name, WithLibrary ? "with" : "without", Calls, MaxDepth);
  Check(Calls == 2, "%s: the handler ran for both signals", Name);
  if (WithLibrary) {
    Check(MaxDepth == 2, "%s with the library: the second sent signal re-entered the running handler (nesting %d)", Name, MaxDepth);
  } else {
    Check(MaxDepth == 1, "%s without the library: the second signal waited for the handler to return (nesting %d)", Name, MaxDepth);
  }
}

static void TestSegvWithout(void) {
  SendTwice(SIGSEGV, 0);
}
static void TestSegvWith(void) {
  SendTwice(SIGSEGV, 1);
}
static void TestBusWithout(void) {
  SendTwice(SIGBUS, 0);
}
static void TestBusWith(void) {
  SendTwice(SIGBUS, 1);
}

/* Signals sent from another thread while guest code runs (a loop that loads and stores
 * memory): every one must reach the embedder's handler, none may be taken for a guest
 * page fault. On macOS the signal context of a signal sent from another thread carries
 * the syndrome of whatever exception this thread took last (often a page fault) and a
 * fault address of 0, so a sent SIGSEGV can look like a guest access to address 0. */
static atomic_int Delivered;
static void CountingHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal;
  (void)Info;
  (void)Context;
  atomic_fetch_add(&Delivered, 1);
}
struct Sender {
  pthread_t Target;
  fexmac_thread* Thread;
  int Count;
  atomic_int Sent;
  atomic_int Misread;
};
static void* SendMany(void* Arg) {
  struct Sender* S = Arg;
  struct timespec T = {0, 200000};
  nanosleep(&T, NULL);
  /* One at a time (a signal sent while the same one is pending is merged into it): the
   * next after the handler ran or the run stopped for this one. */
  for (int i = 0; i < S->Count; ++i) {
    const int Before = atomic_load(&Delivered) + atomic_load(&S->Misread);
    pthread_kill(S->Target, SIGSEGV);
    atomic_fetch_add(&S->Sent, 1);
    for (int w = 0; w < 20000 && atomic_load(&Delivered) + atomic_load(&S->Misread) == Before; ++w) {
      nanosleep(&T, NULL);
    }
  }
  /* Wait for the last one to be handled, then stop the run. */
  fexmac_thread_request_stop(S->Thread);
  return NULL;
}
static void TestSentDuringGuestCode(void) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = CountingHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Mem = MapGuestMemory(0x10000);
  /* .l: mov eax, [rbx]; add eax, 1; mov [rbx], eax; dec rcx; jnz .l; hlt */
  const uint8_t Loop[] = {0x8B, 0x03, 0x83, 0xC0, 0x01, 0x89, 0x03, 0x48, 0xFF, 0xC9, 0x75, 0xF4, 0xF4};
  memcpy(Mem, Loop, sizeof Loop);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)Mem, (uint64_t)(Mem + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = (uint64_t)(Mem + 0x8000);
  S.gpr[RCX] = 1ull << 40;
  SetState(Thread, &S);
  struct Sender Send = {pthread_self(), Thread, 2000, 0, 0};
  pthread_t T;
  pthread_create(&T, NULL, SendMany, &Send);
  int Stops = 0, Wrong = 0;
  fexmac_stop Stop;
  for (;;) {
    Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      break;
    }
    ++Wrong;
    atomic_fetch_add(&Send.Misread, 1);
    if (Wrong <= 3) {
      printf("  run %d ended with reason %d (trap %u, address 0x%llx) instead of the signal reaching the handler\n", Stops, Stop.reason,
             Stop.trap_number, (unsigned long long)Stop.fault_address);
    }
    ++Stops;
    /* Continue where it stopped (a page-fault stop leaves rip on the instruction). */
  }
  pthread_join(T, NULL);
  printf("  %d signals sent, %d reached the handler, %d runs ended by a misread signal\n", atomic_load(&Send.Sent), atomic_load(&Delivered), Wrong);
  Check(Wrong == 0 && atomic_load(&Delivered) == Send.Count, "every sent SIGSEGV reached the embedder's handler, none stopped the run");
  /* And a real guest access to address 0 is still the guest's page fault there, with a
   * load (base register 0) and a store (base 0 plus an offset). */
  const uint8_t LoadZero[] = {0x8B, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0xF4};            /* mov eax, [0] */
  const uint8_t StoreSmall[] = {0x31, 0xDB, 0x89, 0x43, 0x10, 0xF4};                        /* xor ebx, ebx; mov [rbx+16], eax */
  const struct {
    const uint8_t* Code;
    size_t Size;
    uint64_t Address;
  } Real[] = {{LoadZero, sizeof LoadZero, 0}, {StoreSmall, sizeof StoreSmall, 16}};
  for (unsigned i = 0; i < 2; ++i) {
    /* Each at its own address (no memory is registered, so nothing would discard a
     * translation of other bytes at the same address). */
    memcpy(Mem + 0x1000 * (i + 1), Real[i].Code, Real[i].Size);
    S = GetState(Thread);
    S.rip = (uint64_t)(Mem + 0x1000 * (i + 1));
    SetState(Thread, &S);
    Stop = Run(Thread);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14 && Stop.fault_address == Real[i].Address && atomic_load(&Delivered) == Send.Count,
          "a real guest access to 0x%llx is the guest's page fault there (reason %d, address 0x%llx), not passed on", (unsigned long long)Real[i].Address,
          Stop.reason, (unsigned long long)Stop.fault_address);
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

const struct Subtest SentSignalSubtests[] = {
  {"sent-segv-during-guest-code", TestSentDuringGuestCode, 0, NULL, NULL, 0},
  {"sent-segv-without-library", TestSegvWithout, 0, NULL, NULL, 0},
  {"sent-segv-reenters-chained", TestSegvWith, 0, NULL, NULL, 0},
  {"sent-bus-without-library", TestBusWithout, 0, NULL, NULL, 0},
  {"sent-bus-reenters-chained", TestBusWith, 0, NULL, NULL, 0},
};
const size_t SentSignalSubtestCount = sizeof(SentSignalSubtests) / sizeof(SentSignalSubtests[0]);
