/* SPDX-License-Identifier: MIT */
/* Reviewer's concurrency, stop, leak and registration-cost tests (round 4 task B review). */
#include "ReviewAsm.h"

#include <pthread.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach.h>

static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}
static uint64_t Rss(void) {
  struct mach_task_basic_info Info;
  mach_msg_type_number_t Count = MACH_TASK_BASIC_INFO_COUNT;
  task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&Info, &Count);
  return Info.resident_size;
}
static uint64_t Phys(void) {
  task_vm_info_data_t Info;
  mach_msg_type_number_t Count = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&Info, &Count);
  return Info.phys_footprint;
}

/* ======================================================================== */
/* rv-mt-churn: 8 guest threads call one address 200,000 times each while another host
 * thread registers and removes it (and other points on the same page) as fast as it can.
 * The address holds guest code doing what the host function does, so every call must be
 * counted exactly once either way. 4 more threads call a permanent point. */

enum { Workers = 8, Permanent = 4, Iterations = 200000 };
static fexmac_host_call_action ChurnHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  __atomic_fetch_add((uint64_t*)(uintptr_t)(Call->args[0] + 8), 1, __ATOMIC_RELAXED);
  return FEXMAC_HOST_CALL_RETURN;
}
struct Worker {
  fexmac_thread* Thread;
  uint64_t Start, Rsp;
  fexmac_stop Stop;
  uint64_t Counters; /* guest address: [0] guest code, [8] host function */
};
static void* WorkerMain(void* Arg) {
  struct Worker* W = Arg;
  fexmac_x86_state S = GetState(W->Thread);
  S.rip = W->Start;
  S.gpr[RSP] = W->Rsp;
  S.gpr[R12] = W->Counters;
  SetState(W->Thread, &S);
  W->Stop = Run(W->Thread);
  return NULL;
}
static int ChurnDone;
struct Churner {
  fexmac_context* Context;
  uint64_t Point, Other;
  uint64_t Cycles;
  int Errors;
};
static void* ChurnMain(void* Arg) {
  struct Churner* C = Arg;
  while (!__atomic_load_n(&ChurnDone, __ATOMIC_ACQUIRE)) {
    if (fexmac_host_call_add(C->Context, C->Point, ChurnHost, NULL) != FEXMAC_OK) {
      ++C->Errors;
    }
    if (fexmac_host_call_add_range(C->Context, C->Other, 16, 8, ChurnHost, NULL) != FEXMAC_OK) {
      ++C->Errors;
    }
    if (fexmac_host_call_remove(C->Context, C->Point) != FEXMAC_OK) {
      ++C->Errors;
    }
    if (fexmac_host_call_remove(C->Context, C->Other) != FEXMAC_OK) {
      ++C->Errors;
    }
    ++C->Cycles;
  }
  return NULL;
}

static void TestMtChurn(void) {
  fexmac_install_fault_handlers();
  uint8_t* Code = MapGuestMemory(0x10000);
  uint8_t* Data = MapGuestMemory(0x10000);
  uint8_t* Stacks = MapGuestMemory(0x10000 * (Workers + Permanent));
  uint8_t* Hole = mmap(NULL, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(Code, 0xCC, 0x10000);
  memset(Data, 0, 0x10000);
  fexmac_context* Context = CreateContext(NULL, NULL);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Code, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_WRITE);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Data, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Stacks, 0x10000 * (Workers + Permanent), FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  const uint64_t P = (uint64_t)(uintptr_t)Code + 0x2000;
  memcpy(Code + 0x2000, "\xf0\x48\xff\x07\xc3", 5); /* lock inc qword [rdi]; ret */
  const uint64_t Perm = (uint64_t)(uintptr_t)Hole + 0x100;
  CheckResult(fexmac_host_call_add(Context, Perm, ChurnHost, NULL), FEXMAC_OK, "permanent point");
  uint64_t* Slots = (uint64_t*)(Data + 0x8000);
  Slots[0] = P;
  Slots[1] = Perm;
  /* worker: rcx = N; top: mov rdi, r12; push rcx; call [slot]; pop rcx; loop; hlt */
  uint64_t Starts[2];
  for (int K = 0; K < 2; ++K) {
    struct Asm A = {Code, (size_t)K * 0x100};
    Starts[K] = Here(&A);
    MovImm(&A, RCX, Iterations);
    const uint64_t Top = Here(&A);
    MovReg(&A, RDI, R12);
    Push(&A, RCX);
    CallSlot(&A, (uint64_t)(uintptr_t)&Slots[K]);
    Pop(&A, RCX);
    LoopRcx(&A, Top);
    Hlt(&A);
  }
  struct Worker W[Workers + Permanent];
  pthread_t T[Workers + Permanent];
  for (int i = 0; i < Workers + Permanent; ++i) {
    fexmac_thread_create(Context, &W[i].Thread);
    W[i].Start = Starts[i < Workers ? 0 : 1];
    W[i].Rsp = (uint64_t)(uintptr_t)Stacks + 0x10000 * (uint64_t)(i + 1) - 0x100;
    W[i].Counters = (uint64_t)(uintptr_t)Data + 0x100 * (uint64_t)i;
  }
  /* Rounds of the same run until both paths have been taken, at most 50: since translation
   * stopped taking the registry's lock (round 5) a round can end in about 20 ms, before the
   * churner's registration has once been seen by a translation. Every round is checked. */
  struct Churner C = {Context, P, P + 0x100, 0, 0};
  int Bad = 0, Rounds = 0;
  uint64_t GuestSum = 0, HostSum = 0;
  const uint64_t T0 = NowNs();
  do {
    memset(Data, 0, 0x2000);
    __atomic_store_n(&ChurnDone, 0, __ATOMIC_RELEASE);
    pthread_t CT;
    pthread_create(&CT, NULL, ChurnMain, &C);
    for (int i = 0; i < Workers + Permanent; ++i) {
      pthread_create(&T[i], NULL, WorkerMain, &W[i]);
    }
    for (int i = 0; i < Workers + Permanent; ++i) {
      pthread_join(T[i], NULL);
    }
    __atomic_store_n(&ChurnDone, 1, __ATOMIC_RELEASE);
    pthread_join(CT, NULL);
    for (int i = 0; i < Workers + Permanent; ++i) {
      const uint64_t* Cnt = (const uint64_t*)(uintptr_t)W[i].Counters;
      if (W[i].Stop.reason != FEXMAC_STOP_HALT || Cnt[0] + Cnt[1] != Iterations) {
        printf("    round %d, worker %d: stop %d at %#" PRIx64 ", guest %" PRIu64 " + host %" PRIu64 "\n", Rounds, i, W[i].Stop.reason,
               W[i].Stop.instruction_address, Cnt[0], Cnt[1]);
        ++Bad;
      }
      if (i < Workers) {
        GuestSum += Cnt[0];
        HostSum += Cnt[1];
      }
    }
    ++Rounds;
  } while (Rounds < 50 && !(HostSum > 0 && GuestSum > 0 && C.Cycles > 10));
  const uint64_t T1 = NowNs();
  printf("  %d threads, %d round(s), %" PRIu64 " add/remove cycles meanwhile, %.1f ms; churned address: %" PRIu64 " guest-code runs, %" PRIu64
         " host calls\n",
         Workers + Permanent, Rounds, C.Cycles, (double)(T1 - T0) / 1e6, GuestSum, HostSum);
  Check(Bad == 0 && C.Errors == 0, "every call counted exactly once, every thread halted, no registration error (%d bad, %d errors)", Bad, C.Errors);
  Check(HostSum > 0 && GuestSum > 0 && C.Cycles > 10, "both paths were exercised");
  for (int i = 0; i < Workers + Permanent; ++i) {
    fexmac_thread_destroy(W[i].Thread);
  }
  fexmac_context_destroy(Context);
}

/* rv-mt-scaling: N threads each making host calls to a permanent point: ns per call. */
static void TestMtScaling(void) {
  fexmac_install_fault_handlers();
  enum { Max = 8, Calls = 2000000 };
  uint8_t* Code = MapGuestMemory(0x10000);
  uint8_t* Data = MapGuestMemory(0x10000);
  uint8_t* Stacks = MapGuestMemory(0x10000 * Max);
  uint8_t* Hole = mmap(NULL, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(Code, 0xCC, 0x10000);
  memset(Data, 0, 0x10000);
  fexmac_context* Context = CreateContext(NULL, NULL);
  const uint64_t Perm = (uint64_t)(uintptr_t)Hole + 0x100;
  fexmac_host_call_add(Context, Perm, ChurnHost, NULL);
  struct Asm A = {Code, 0};
  MovImm(&A, RCX, Calls);
  const uint64_t Top = Here(&A);
  MovReg(&A, RDI, R12);
  Push(&A, RCX);
  CallTo(&A, Perm);
  Pop(&A, RCX);
  LoopRcx(&A, Top);
  Hlt(&A);
  for (int N = 1; N <= Max; N *= 2) {
    struct Worker W[Max];
    pthread_t T[Max];
    for (int i = 0; i < N; ++i) {
      fexmac_thread_create(Context, &W[i].Thread);
      W[i].Start = (uint64_t)(uintptr_t)Code;
      W[i].Rsp = (uint64_t)(uintptr_t)Stacks + 0x10000 * (uint64_t)(i + 1) - 0x100;
      W[i].Counters = (uint64_t)(uintptr_t)Data + 0x100 * (uint64_t)i;
    }
    const uint64_t T0 = NowNs();
    for (int i = 0; i < N; ++i) {
      pthread_create(&T[i], NULL, WorkerMain, &W[i]);
    }
    for (int i = 0; i < N; ++i) {
      pthread_join(T[i], NULL);
    }
    const uint64_t T1 = NowNs();
    printf("  %d thread(s): %.1f ns per call per thread (wall %.1f ms for %d calls each)\n", N, (double)(T1 - T0) / Calls, (double)(T1 - T0) / 1e6,
           Calls);
    for (int i = 0; i < N; ++i) {
      fexmac_thread_destroy(W[i].Thread);
    }
  }
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-stop-stress: stop requests from another thread at random times while the thread
 * runs a loop of host calls that each make a nested guest call which makes another host
 * call. Every request must be answered (no lost stop), at some level, without deadlock. */

struct StopStress {
  fexmac_thread* Thread;
  uint64_t Nested;
  uint64_t TopStops, NestedStops, Problems;
  volatile int Finished;
  uint64_t Lost, Requests;
};
static struct StopStress SS;
static fexmac_host_call_action OuterHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)UserData;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = SS.Nested;
  C.args[0] = Call->args[0];
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_result R = fexmac_thread_call(Thread, &C, &Stop);
  while (R == FEXMAC_OK && Stop.reason == FEXMAC_STOP_REQUESTED) {
    __atomic_fetch_add(&SS.NestedStops, 1, __ATOMIC_SEQ_CST);
    R = fexmac_thread_run(Thread, &Stop);
  }
  if (R != FEXMAC_OK || Stop.reason != FEXMAC_STOP_RETURNED) {
    __atomic_fetch_add(&SS.Problems, 1, __ATOMIC_SEQ_CST);
  }
  Call->rax = C.rax + 1;
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action InnerHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  Call->rax = Call->args[0] + 1;
  return FEXMAC_HOST_CALL_RETURN;
}
static void* Requester(void* Arg) {
  (void)Arg;
  unsigned Seed = 12345;
  while (!SS.Finished) {
    const uint64_t Before = __atomic_load_n(&SS.TopStops, __ATOMIC_SEQ_CST) + __atomic_load_n(&SS.NestedStops, __ATOMIC_SEQ_CST);
    fexmac_thread_request_stop(SS.Thread);
    ++SS.Requests;
    const uint64_t End = NowNs() + 2000000000ull;
    while (__atomic_load_n(&SS.TopStops, __ATOMIC_SEQ_CST) + __atomic_load_n(&SS.NestedStops, __ATOMIC_SEQ_CST) == Before) {
      if (SS.Finished) {
        return NULL;
      }
      if (NowNs() > End) {
        ++SS.Lost;
        break;
      }
    }
    Seed = Seed * 1103515245u + 12345u;
    const unsigned Spin = (Seed >> 16) % 20000;
    for (volatile unsigned i = 0; i < Spin; ++i) {
    }
  }
  return NULL;
}
static void TestStopStress(void) {
  fexmac_install_fault_handlers();
  uint8_t* Code = MapGuestMemory(0x10000);
  uint8_t* Stack = MapGuestMemory(0x40000);
  uint8_t* Hole = mmap(NULL, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(Code, 0xCC, 0x10000);
  fexmac_context* Context = CreateContext(NULL, NULL);
  const uint64_t P1 = (uint64_t)(uintptr_t)Hole + 0x100, P2 = (uint64_t)(uintptr_t)Hole + 0x200;
  fexmac_host_call_add(Context, P1, OuterHost, NULL);
  fexmac_host_call_add(Context, P2, InnerHost, NULL);
  memset(&SS, 0, sizeof(SS));
  struct Asm A = {Code, 0x800};
  SS.Nested = Here(&A); /* call P2 (rdi + 1); a short loop to give requests a place; ret */
  CallTo(&A, P2);
  MovImm(&A, RCX, 20);
  const uint64_t L = Here(&A);
  LoopRcx(&A, L);
  Ret(&A);
  A.At = 0;
  enum { Rounds = 300000 };
  MovImm(&A, RBX, 0);
  MovImm(&A, R12, Rounds);
  const uint64_t Top = Here(&A);
  MovReg(&A, RDI, RBX);
  CallTo(&A, P1);
  MovReg(&A, RBX, RAX); /* rbx += 2 each round */
  Bytes(&A, "49 ff cc 0f 85"); /* dec r12; jnz top */
  D32(&A, (uint32_t)(Top - (Here(&A) + 4)));
  Hlt(&A);
  fexmac_thread_create(Context, &SS.Thread);
  fexmac_x86_state S = GetState(SS.Thread);
  S.rip = (uint64_t)(uintptr_t)Code;
  S.gpr[RSP] = (uint64_t)(uintptr_t)Stack + 0x40000 - 0x100;
  SetState(SS.Thread, &S);
  pthread_t T;
  pthread_create(&T, NULL, Requester, NULL);
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  const uint64_t T0 = NowNs();
  for (;;) {
    if (fexmac_thread_run(SS.Thread, &Stop) != FEXMAC_OK) {
      __atomic_fetch_add(&SS.Problems, 1, __ATOMIC_SEQ_CST);
      break;
    }
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      __atomic_fetch_add(&SS.TopStops, 1, __ATOMIC_SEQ_CST);
      continue;
    }
    break;
  }
  SS.Finished = 1;
  pthread_join(T, NULL);
  S = GetState(SS.Thread);
  printf("  %.0f ms; %" PRIu64 " requests: %" PRIu64 " answered at the top level, %" PRIu64 " in nested calls, %" PRIu64 " lost (2 s timeout); final stop %d\n",
         (double)(NowNs() - T0) / 1e6, SS.Requests, SS.TopStops, SS.NestedStops, SS.Lost, Stop.reason);
  Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RBX] == 2ull * Rounds && SS.Problems == 0,
        "the loop finished with the right result through every stop (rbx %" PRIu64 ", problems %" PRIu64 ")", S.gpr[RBX], SS.Problems);
  Check(SS.Lost == 0, "no stop request lost");
  Check(fexmac_thread_call_depth(SS.Thread) == 0, "no call left pending");
  fexmac_thread_destroy(SS.Thread);
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-leak-threads: 10,000 x (create, top-level call, destroy) in one context. */
static void TestLeakThreads(void) {
  fexmac_install_fault_handlers();
  uint8_t* Code = MapGuestMemory(0x10000);
  uint8_t* Stack = MapGuestMemory(0x10000);
  memset(Code, 0xCC, 0x10000);
  memcpy(Code, "\xb8\x01\x00\x00\x00\xc3", 6);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint64_t R[4] = {0}, F[4] = {0};
  int Bad = 0;
  const uint64_t T0 = NowNs();
  for (int i = 0; i < 10000; ++i) {
    if (i == 100) {
      R[0] = Rss();
      F[0] = Phys();
    } else if (i == 1000) {
      R[1] = Rss();
      F[1] = Phys();
    } else if (i == 5000) {
      R[2] = Rss();
      F[2] = Phys();
    }
    fexmac_thread* Thread = NULL;
    if (fexmac_thread_create(Context, &Thread) != FEXMAC_OK) {
      ++Bad;
      break;
    }
    fexmac_x86_state S = GetState(Thread);
    S.gpr[RSP] = (uint64_t)(uintptr_t)Stack + 0x8000;
    SetState(Thread, &S);
    fexmac_guest_call C;
    fexmac_guest_call_init(&C);
    C.function = (uint64_t)(uintptr_t)Code;
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    if (fexmac_thread_call(Thread, &C, &Stop) != FEXMAC_OK || Stop.reason != FEXMAC_STOP_RETURNED || C.rax != 1) {
      ++Bad;
    }
    fexmac_thread_destroy(Thread);
  }
  R[3] = Rss();
  F[3] = Phys();
  printf("  10,000 create/call/destroy: %.1f us each; RSS at 100/1000/5000/10000: %.1f / %.1f / %.1f / %.1f MB; footprint %.1f / %.1f / %.1f / %.1f MB\n",
         (double)(NowNs() - T0) / 1e3 / 10000, R[0] / 1e6, R[1] / 1e6, R[2] / 1e6, R[3] / 1e6, F[0] / 1e6, F[1] / 1e6, F[2] / 1e6, F[3] / 1e6);
  printf("  growth per thread between 1000 and 10000: %.0f bytes footprint\n", (double)(F[3] - F[1]) / 9000.0);
  Check(Bad == 0, "all calls returned");
  fexmac_context_destroy(Context);
}

/* rv-leak-addremove: add, call, remove the same point 100,000 times. */
static int LeakCalls;
static fexmac_host_call_action PlainHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  ++LeakCalls;
  Call->rax = 3;
  return FEXMAC_HOST_CALL_RETURN;
}
static void TestLeakAddRemove(void) {
  fexmac_install_fault_handlers();
  uint8_t* Code = MapGuestMemory(0x10000);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* Hole = mmap(NULL, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(Code, 0xCC, 0x10000);
  const uint64_t P = (uint64_t)(uintptr_t)Hole + 0x10;
  struct Asm A = {Code, 0};
  CallTo(&A, P);
  Hlt(&A);
  fexmac_context* Context = CreateContext(NULL, NULL);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  uint64_t F0 = 0, F1 = 0;
  const uint64_t T0 = NowNs();
  enum { N = 100000 };
  for (int i = 0; i < N; ++i) {
    if (i == 1000) {
      F0 = Phys();
    }
    fexmac_host_call_add(Context, P, PlainHost, NULL);
    if (i % 10 == 0) {
      fexmac_x86_state S = GetState(Thread);
      S.rip = (uint64_t)(uintptr_t)Code;
      S.gpr[RSP] = (uint64_t)(uintptr_t)Stack + 0x8000;
      SetState(Thread, &S);
      Run(Thread);
    }
    fexmac_host_call_remove(Context, P);
  }
  F1 = Phys();
  printf("  %d add/remove cycles (a call every 10th): %.2f us per cycle; footprint growth %.2f MB (%.1f bytes per cycle)\n", N,
         (double)(NowNs() - T0) / 1e3 / N, (double)(F1 - F0) / 1e6, (double)(F1 - F0) / (N - 1000));
  Check(LeakCalls == N / 10, "host called each time (%d)", LeakCalls);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-registration-cost: 40,000 and 400,000 points, singly and as one range; memory; and
 * the cost they add to translating code elsewhere. */
static double TranslateMs(fexmac_context* Context, uint8_t* Code, uint8_t* Stack) {
  /* 3,000 distinct functions called once each: first run is translation-bound. */
  struct Asm A = {Code, 0};
  for (int i = 0; i < 3000; ++i) {
    CallTo(&A, (uint64_t)(uintptr_t)Code + 0x4000 + 16 * (uint64_t)i);
  }
  Hlt(&A);
  for (int i = 0; i < 3000; ++i) {
    memcpy(Code + 0x4000 + 16 * i, "\x83\xc0\x01\x83\xc0\x02\x83\xc0\x03\xc3", 10);
  }
  fexmac_invalidate(Context, (uint64_t)(uintptr_t)Code, 0x10000);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.rip = (uint64_t)(uintptr_t)Code;
  S.gpr[RSP] = (uint64_t)(uintptr_t)Stack + 0x8000;
  S.gpr[RAX] = 0;
  SetState(Thread, &S);
  const uint64_t T0 = NowNs();
  const fexmac_stop Stop = Run(Thread);
  const uint64_t T1 = NowNs();
  if (Stop.reason != FEXMAC_STOP_HALT || GetState(Thread).gpr[RAX] != 6 * 3000) {
    printf("    translate run went wrong (%d)\n", Stop.reason);
  }
  fexmac_thread_destroy(Thread);
  return (double)(T1 - T0) / 1e6;
}
static void TestRegistrationCost(void) {
  fexmac_install_fault_handlers();
  uint8_t* Code = MapGuestMemory(0x10000);
  uint8_t* Stack = MapGuestMemory(0x10000);
  const size_t HoleSize = 400000ull * 16 + 0x10000;
  uint8_t* Hole = mmap(NULL, HoleSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const uint64_t Base = (uint64_t)(uintptr_t)Hole + 0x1000;
  const int Counts[2] = {40000, 400000};
  {
    fexmac_context* Context = CreateContext(NULL, NULL);
    TranslateMs(Context, Code, Stack);
    printf("  translation of 3,000 functions, no points: %.1f ms\n", TranslateMs(Context, Code, Stack));
    fexmac_context_destroy(Context);
  }
  for (int c = 0; c < 2; ++c) {
    for (int AsRange = 0; AsRange < 2; ++AsRange) {
      fexmac_context* Context = CreateContext(NULL, NULL);
      /* a guest thread exists (registration invalidates per thread) */
      fexmac_thread* Idle = NULL;
      fexmac_thread_create(Context, &Idle);
      const uint64_t F0 = Phys();
      const uint64_t T0 = NowNs();
      int Bad = 0;
      if (AsRange) {
        Bad |= fexmac_host_call_add_range(Context, Base, 16, (uint64_t)Counts[c], PlainHost, NULL) != FEXMAC_OK;
      } else {
        for (int i = 0; i < Counts[c]; ++i) {
          Bad |= fexmac_host_call_add(Context, Base + 16 * (uint64_t)i, PlainHost, NULL) != FEXMAC_OK;
        }
      }
      const uint64_t T1 = NowNs();
      const uint64_t F1 = Phys();
      const double Tr = TranslateMs(Context, Code, Stack);
      /* remove all */
      const uint64_t T2 = NowNs();
      if (AsRange) {
        fexmac_host_call_remove(Context, Base);
      } else {
        for (int i = 0; i < Counts[c]; ++i) {
          fexmac_host_call_remove(Context, Base + 16 * (uint64_t)i);
        }
      }
      const uint64_t T3 = NowNs();
      printf("  %d points %s: add %.1f ms (%.2f us each), footprint +%.2f MB (%.0f B each); remove %.1f ms; translation of 3,000 functions "
             "with them registered: %.1f ms%s\n",
             Counts[c], AsRange ? "as one range" : "singly", (double)(T1 - T0) / 1e6, (double)(T1 - T0) / 1e3 / Counts[c], (double)(F1 - F0) / 1e6,
             (double)(F1 - F0) / Counts[c], (double)(T3 - T2) / 1e6, Tr, Bad ? " (ERRORS)" : "");
      fexmac_thread_destroy(Idle);
      fexmac_context_destroy(Context);
    }
  }
}

const struct Subtest StressSubtests[] = {
  {"rv-mt-churn", TestMtChurn, 0, NULL, NULL, 0},
  {"rv-mt-scaling", TestMtScaling, 0, NULL, NULL, 0},
  {"rv-stop-stress", TestStopStress, 0, NULL, NULL, 0},
  {"rv-leak-threads", TestLeakThreads, 0, NULL, NULL, 0},
  {"rv-leak-addremove", TestLeakAddRemove, 0, NULL, NULL, 0},
  {"rv-registration-cost", TestRegistrationCost, 0, NULL, NULL, 0},
};
const size_t StressSubtestCount = sizeof(StressSubtests) / sizeof(StressSubtests[0]);
