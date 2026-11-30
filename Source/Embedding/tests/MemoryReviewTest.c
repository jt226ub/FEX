/* SPDX-License-Identifier: MIT */
/*
 * fexmac 2.4: the first independent review's probes of round 5, item 1b (written by the
 * reviewer, adopted here; r1-* names kept so that the review's logs match). Built against
 * libfexmac_bundle.a. Each subtest runs in its own child (RunSubtests).
 */
#include "TestSupport.h"

#include <inttypes.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define P16K 0x4000ull

static void Put(uint8_t** P, const char* Hex) {
  while (*Hex) {
    while (*Hex == ' ') ++Hex;
    if (!*Hex) break;
    *(*P)++ = (uint8_t)strtoul(Hex, (char**)&Hex, 16);
  }
}
static void Put32(uint8_t** P, uint32_t V) { memcpy(*P, &V, 4); *P += 4; }
static void Put64(uint8_t** P, uint64_t V) { memcpy(*P, &V, 8); *P += 8; }
static void MovImm(uint8_t** P, int Reg, uint64_t V) {
  *(*P)++ = 0x48;
  *(*P)++ = (uint8_t)(0xB8 + Reg);
  Put64(P, V);
}
static uint64_t A(const void* P) { return (uint64_t)(uintptr_t)P; }
static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}
static int HostProt(const void* Address) {
  mach_vm_address_t Region = A(Address);
  mach_vm_size_t Size = 0;
  vm_region_basic_info_data_64_t Info;
  mach_msg_type_number_t Count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t Object = MACH_PORT_NULL;
  if (mach_vm_region(mach_task_self(), &Region, &Size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Info, &Count, &Object) != KERN_SUCCESS ||
      Region > A(Address)) {
    return -1;
  }
  return Info.protection & (VM_PROT_READ | VM_PROT_WRITE);
}
static void PrintStop(const char* What, const fexmac_stop* S) {
  printf("  %s: stop %d at %#" PRIx64 ", signal %d, si_code %d, trap %u, error %#x, fault %#" PRIx64 ", access %u, reserved %u\n", What, S->reason,
         S->instruction_address, S->signal, S->si_code, S->trap_number, S->error_code, S->fault_address, S->access, S->reserved);
}

struct Guest {
  uint8_t* Code; /* 16K */
  uint8_t* Data; /* 16K */
  uint8_t* Stack; /* 64K */
  uint64_t StackTop;
  fexmac_context* Context;
  fexmac_thread* Thread;
};
static void Setup(struct Guest* G, fexmac_syscall_fn Sys, const fexmac_option* Opt, size_t N) {
  memset(G, 0, sizeof(*G));
  G->Code = MapGuestMemory(P16K);
  G->Data = MapGuestMemory(P16K);
  G->Stack = MapGuestMemory(0x10000);
  G->StackTop = A(G->Stack) + 0x10000 - 64;
  fexmac_install_fault_handlers();
  G->Context = CreateContextWithOptions(Opt, N, Sys, NULL);
}
static void Register(struct Guest* G) {
  CheckResult(fexmac_memory_map(G->Context, A(G->Code), P16K, 7), FEXMAC_OK, "map code");
  CheckResult(fexmac_memory_map(G->Context, A(G->Data), P16K, 3), FEXMAC_OK, "map data");
  CheckResult(fexmac_memory_map(G->Context, A(G->Stack), 0x10000, 3), FEXMAC_OK, "map stack");
  fexmac_thread_create(G->Context, &G->Thread);
}
static fexmac_stop RunFrom(fexmac_thread* T, uint64_t Rip, uint64_t Rsp) {
  fexmac_x86_state S = GetState(T);
  S.rip = Rip;
  S.gpr[RSP] = Rsp;
  SetState(T, &S);
  return Run(T);
}

/* ======================================================================
 * S1: a syscall callback that changes the code after the syscall (same block).
 * Doc: "A thread in its system call callback ... passes a safe point before its next
 * guest instruction". Mode 0: change+announce on the same thread inside the callback.
 * Mode 1: + changed_wait in the callback. Mode 2: another host thread changes, announces
 * and waits while the guest thread is blocked in its callback.
 * ====================================================================== */
static struct Guest* SysG;
static uint8_t* SysImm;
static _Atomic int SysMode, SysArm, SysInCallback, SysRelease;
static void Rewrite(uint8_t* Imm, uint32_t V, uint8_t* Page) {
  mprotect(Page, P16K, PROT_READ | PROT_WRITE);
  memcpy(Imm, &V, 4);
}
static fexmac_syscall_action SysCallback(fexmac_thread* T, void* U) {
  (void)T; (void)U;
  if (!atomic_load(&SysArm)) return FEXMAC_SYSCALL_RESUME;
  static int Calls;
  if (++Calls < 5 || Calls % 100000 == 0) { fexmac_x86_state St = GetState(T); fprintf(stderr, "  callback %d rip %#llx\n", Calls, (unsigned long long)St.rip); }
  const int Mode = atomic_load(&SysMode);
  if (Mode == 2) {
    atomic_store(&SysInCallback, 1);
    while (!atomic_load(&SysRelease)) sched_yield();
    return FEXMAC_SYSCALL_RESUME;
  }
  Rewrite(SysImm, 222, SysG->Code);
  if (Mode == 3) return FEXMAC_SYSCALL_RESUME; /* control: no announcement */
  fexmac_memory_changed(SysG->Context, A(SysG->Code), P16K);
  if (Mode == 1) fexmac_memory_changed_wait(SysG->Context);
  return FEXMAC_SYSCALL_RESUME;
}
static void* SysRunner(void* Arg) {
  struct Guest* G = Arg;
  fexmac_stop* S = malloc(sizeof(*S));
  *S = RunFrom(G->Thread, A(G->Code), G->StackTop);
  return S;
}
static void SyscallStale(int Mode) {
  struct Guest G;
  SysG = &G;
  Setup(&G, SysCallback, NULL, 0);
  uint8_t* P = G.Code;
  Put(&P, "b8 3c 00 00 00 0f 05 bb"); /* mov eax,60; syscall; mov ebx, imm */
  SysImm = P;
  Put32(&P, 111);
  Put(&P, "f4");
  Register(&G);
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 111, "first run 111");
  atomic_store(&SysMode, Mode);
  atomic_store(&SysArm, 1);
  if (Mode != 2) {
    S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  } else {
    pthread_t R;
    pthread_create(&R, NULL, SysRunner, &G);
    while (!atomic_load(&SysInCallback)) sched_yield();
    Rewrite(SysImm, 222, G.Code);
    fexmac_memory_changed(G.Context, A(G.Code), P16K);
    CheckResult(fexmac_memory_changed_wait(G.Context), FEXMAC_OK, "wait (guest thread in its callback)");
    atomic_store(&SysRelease, 1);
    void* Ret;
    pthread_join(R, &Ret);
    S = *(fexmac_stop*)Ret;
  }
  const uint64_t Rbx = GetState(G.Thread).gpr[RBX];
  if (Mode == 3) {
    /* The control: without an announcement the old code may run, and here does (the
     * check above can fail). */
    Check(S.reason == FEXMAC_STOP_HALT && Rbx == 111, "control, no announcement: the old instruction ran (ebx %" PRIu64 ")", Rbx);
    return;
  }
  Check(S.reason == FEXMAC_STOP_HALT && Rbx == 222,
        "mode %d: after the callback returns, the instruction after the syscall is the new one (ebx %" PRIu64 ", 111 = stale code ran after the guarantee)",
        Mode, Rbx);
}
static void TestSys0(void) { SyscallStale(0); }
static void TestSys1(void) { SyscallStale(1); }
static void TestSys2(void) { SyscallStale(2); }
static void TestSys3(void) { SyscallStale(3); }

/* ======================================================================
 * S2: a host function that changes the code after the call (same block).
 * ====================================================================== */
static struct Guest* HostG;
static uint8_t* HostImm;
static _Atomic int HostArm;
static fexmac_host_call_action HostFn(fexmac_thread* T, fexmac_host_call* C, void* U) {
  (void)T; (void)U;
  C->rax = 0;
  if (atomic_load(&HostArm)) {
    Rewrite(HostImm, 222, HostG->Code);
    fexmac_memory_changed(HostG->Context, A(HostG->Code), P16K);
    fexmac_memory_changed_wait(HostG->Context);
  }
  return FEXMAC_HOST_CALL_RETURN;
}
static void TestHostCallStale(void) {
  struct Guest G;
  HostG = &G;
  Setup(&G, NULL, NULL, 0);
  uint8_t* Point = MapGuestMemory(P16K);
  uint8_t* P = G.Code;
  MovImm(&P, RAX, A(Point));
  Put(&P, "ff d0 bb"); /* call rax; mov ebx, imm */
  HostImm = P;
  Put32(&P, 111);
  Put(&P, "f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(Point), P16K, 7), FEXMAC_OK, "map point page");
  CheckResult(fexmac_host_call_add(G.Context, A(Point), HostFn, NULL), FEXMAC_OK, "host call add");
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 111, "first run 111 (stop %d)", S.reason);
  atomic_store(&HostArm, 1);
  S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  const uint64_t Rbx = GetState(G.Thread).gpr[RBX];
  Check(S.reason == FEXMAC_STOP_HALT && Rbx == 222, "after the host function returns, new code runs (ebx %" PRIu64 ")", Rbx);
}

/* ======================================================================
 * S3: more announcements than the 16 slots, no processing between them (no thread runs);
 * then every page's new code must run. Pages announced in a scrambled order.
 * ====================================================================== */
enum { ManyPages = 40 };
static void TestSlotsOverflow(void) {
  struct Guest G;
  Setup(&G, NULL, NULL, 0);
  uint8_t* Pages = MapGuestMemory(ManyPages * 2 * P16K); /* every other page */
  for (int i = 0; i < ManyPages; ++i) {
    uint8_t* P = Pages + 2 * i * P16K;
    Put(&P, "b8");
    Put32(&P, (uint32_t)i);
    Put(&P, "f4");
  }
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(Pages), ManyPages * 2 * P16K, 7), FEXMAC_OK, "map pages");
  for (int i = 0; i < ManyPages; ++i) {
    fexmac_stop S = RunFrom(G.Thread, A(Pages + 2 * i * P16K), G.StackTop);
    Check(S.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == (uint64_t)i, "page %d first run", i);
  }
  for (int k = 0; k < ManyPages; ++k) {
    const int i = (k * 17) % ManyPages;
    uint8_t* Page = Pages + 2 * i * P16K;
    Rewrite(Page + 1, 1000 + (uint32_t)i, Page);
    CheckResult(fexmac_memory_changed(G.Context, A(Page), 1), FEXMAC_OK, "announce");
  }
  int Bad = 0;
  for (int i = 0; i < ManyPages; ++i) {
    fexmac_stop S = RunFrom(G.Thread, A(Pages + 2 * i * P16K), G.StackTop);
    if (!(S.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 1000 + (uint64_t)i)) {
      printf("  page %d: stop %d rax %" PRIu64 "\n", i, S.reason, GetState(G.Thread).gpr[RAX]);
      ++Bad;
    }
  }
  Check(Bad == 0, "40 announcements into 16 slots: every page's new code runs (%d stale)", Bad);
  /* A range larger than everything. */
  uint8_t* Page = Pages;
  Rewrite(Page + 1, 7777, Page);
  CheckResult(fexmac_memory_changed(G.Context, 0x1000, (1ull << 47) - 0x1000), FEXMAC_OK, "announce [4K, 2^47)");
  fexmac_stop S = RunFrom(G.Thread, A(Page), G.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 7777, "huge range: new code (%" PRIu64 ")", GetState(G.Thread).gpr[RAX]);
  CheckResult(fexmac_memory_changed(G.Context, 0, 1ull << 47), FEXMAC_OK, "announce [0, 2^47)");
  CheckResult(fexmac_memory_changed(G.Context, 0, (1ull << 47) + 1), FEXMAC_ERROR_INVALID_ARGUMENT, "announce [0, 2^47+1)");
}

/* ======================================================================
 * Write-watch probes (way 1: our handler is the one before the library's).
 * ====================================================================== */
static fexmac_context* WContext;
static uint8_t* WRegion; /* WPages host pages */
enum { WPages = 12 };
static volatile int WHits[WPages];
static volatile uint64_t WAddr[64];
static volatile int WOrder[64];
static volatile int WWrite[64];
static volatile uint64_t WPC[64];
static volatile int WCount, WStray, WRearmPrevious;
static volatile int WLast = -1;
static struct sigaction WPrev[2];
static int WIndex(uint64_t A0) {
  if (A0 >= A(WRegion) && A0 < A(WRegion) + WPages * P16K) return (int)((A0 - A(WRegion)) / P16K);
  return -1;
}
static void WHandler(int Sig, siginfo_t* Info, void* Ctx) {
  const int K = WIndex(A(Info->si_addr));
  if (K >= 0) {
    ucontext_t* U = Ctx;
    const int N = WCount++;
    if (N < 64) {
      WAddr[N] = A(Info->si_addr);
      WOrder[N] = K;
      WWrite[N] = (int)((U->uc_mcontext->__es.__esr >> 6) & 1);
      WPC[N] = U->uc_mcontext->__ss.__pc;
    }
    WHits[K]++;
    fexmac_memory_limit(WContext, A(WRegion) + K * P16K, P16K, 3);
    if (WRearmPrevious && WLast >= 0 && WLast != K) fexmac_memory_limit(WContext, A(WRegion) + WLast * P16K, P16K, 1);
    WLast = K;
    return;
  }
  ++WStray;
  struct sigaction* Prev = &WPrev[Sig == SIGBUS];
  if (Prev->sa_flags & SA_SIGINFO) Prev->sa_sigaction(Sig, Info, Ctx);
  else signal(Sig, SIG_DFL);
}
static void WSetup(struct Guest* G) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = WHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, &WPrev[0]);
  sigaction(SIGBUS, &Act, &WPrev[1]);
  Setup(G, NULL, NULL, 0);
  WContext = G->Context;
  WRegion = MapGuestMemory(WPages * P16K);
}
static void WReset(void) {
  memset((void*)WHits, 0, sizeof(WHits));
  WCount = 0;
  WStray = 0;
  WLast = -1;
}
static void WArm(int K, uint32_t Prot) { CheckResult(fexmac_memory_limit(WContext, A(WRegion) + K * P16K, P16K, Prot), FEXMAC_OK, "limit"); }
static void WDump(void) {
  for (int i = 0; i < WCount && i < 64; ++i) printf("    fault %d: page %d addr %#" PRIx64 " WnR %d pc %#" PRIx64 "\n", i, WOrder[i], WAddr[i], WWrite[i], WPC[i]);
}

/* Read-modify-write instructions on a watched page. x86 writes in every one of these,
 * also a failing (locked) cmpxchg. */
static void TestWatchRMW(void) {
  struct Guest G;
  WSetup(&G);
  const char* Names[] = {"lock cmpxchg (fails)", "cmpxchg (fails)", "lock cmpxchg (succeeds)", "xchg", "add [m], r", "lock xadd", "cmpxchg16b (fails)",
                         "lock cmpxchg8b... (fails)"};
  const int N = 8;
  uint8_t* P = G.Code;
  for (int i = 0; i < N; ++i) {
    MovImm(&P, RCX, A(WRegion) + i * P16K + 0x100);
    MovImm(&P, RAX, i == 2 ? 0 : 5);
    MovImm(&P, RDX, 9);
    MovImm(&P, RBX, 7);
    switch (i) {
    case 0: case 2: Put(&P, "f0 48 0f b1 19"); break;
    case 1: Put(&P, "48 0f b1 19"); break;
    case 3: Put(&P, "48 87 19"); break;
    case 4: Put(&P, "48 01 19"); break;
    case 5: Put(&P, "f0 48 0f c1 19"); break;
    case 6: Put(&P, "f0 48 0f c7 09"); break; /* lock cmpxchg16b [rcx] (rdx:rax 9:5 vs 0:0) */
    case 7: Put(&P, "f0 0f c7 09"); break;    /* lock cmpxchg8b [rcx] */
    }
  }
  Put(&P, "f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(WRegion), WPages * P16K, 3), FEXMAC_OK, "map watched");
  for (int Round = 0; Round < 2; ++Round) {
    memset(WRegion, 0, WPages * P16K);
    WReset();
    for (int i = 0; i < N; ++i) WArm(i, 1);
    fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
    PrintStop("rmw run", &S);
    Check(S.reason == FEXMAC_STOP_HALT, "round %d ran to hlt", Round);
    for (int i = 0; i < N; ++i) {
      Check(WHits[i] == 1, "round %d: %s on a watched page: %d fault(s) seen by the embedder (x86 writes: expected 1)", Round, Names[i], WHits[i]);
    }
    WDump();
    Check(WStray == 0, "no stray");
  }
}

/* Stores crossing pages: both watched; watched + unwatched; rep stosb over many watched
 * pages with the handler re-arming the previous page. */
static void TestWatchCrossing(void) {
  struct Guest G;
  WSetup(&G);
  uint8_t* P = G.Code;
  /* 8-byte store across page 0 -> page 1, both watched */
  MovImm(&P, RCX, A(WRegion) + P16K - 4);
  MovImm(&P, RAX, 0x0807060504030201ull);
  Put(&P, "48 89 01");
  /* 16-byte movdqu across page 2 -> page 3, both watched */
  MovImm(&P, RCX, A(WRegion) + 3 * P16K - 8);
  Put(&P, "f3 0f 7f 01");
  /* 32-byte vmovdqu across page 4 -> 5 */
  MovImm(&P, RCX, A(WRegion) + 5 * P16K - 16);
  Put(&P, "c5 fe 7f 01");
  Put(&P, "f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(WRegion), WPages * P16K, 3), FEXMAC_OK, "map watched");
  memset(WRegion, 0, WPages * P16K);
  WReset();
  for (int i = 0; i < 6; ++i) WArm(i, 1);
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  PrintStop("crossing", &S);
  WDump();
  int Ok = 1;
  for (int i = 0; i < 6; ++i) Ok &= WHits[i] == 1;
  Check(S.reason == FEXMAC_STOP_HALT && Ok && WCount == 6, "three crossing stores, both pages watched: each page exactly one fault (%d faults)", WCount);
  uint64_t Q;
  memcpy(&Q, WRegion + P16K - 4, 8);
  Check(Q == 0x0807060504030201ull, "8-byte crossing store complete");

  /* rep stosb over pages 6..11 (6 watched pages), handler lifts the faulting page and
   * re-arms the one before: the instruction must still make progress. */
  uint8_t* Q2 = G.Code + 0x1000;
  /* The code page holds translated code (write-protected by the library): the embedder's
   * own change, then the announcement. (Writing first faulted on the protection.) */
  mprotect(G.Code, P16K, PROT_READ | PROT_WRITE);
  P = Q2;
  MovImm(&P, RDI, A(WRegion) + 6 * P16K + 0x10);
  MovImm(&P, RCX, 6 * P16K - 0x20);
  Put(&P, "b0 5a f3 aa f4");
  fexmac_memory_changed(G.Context, A(G.Code), P16K);
  WReset();
  WRearmPrevious = 1;
  for (int i = 6; i < 12; ++i) WArm(i, 1);
  S = RunFrom(G.Thread, A(Q2), G.StackTop);
  PrintStop("rep stosb re-arming", &S);
  WDump();
  int Filled = 1;
  for (uint64_t i = 0x10; i < 6 * P16K - 0x10; ++i) Filled &= WRegion[6 * P16K + i] == 0x5a;
  Check(S.reason == FEXMAC_STOP_HALT && Filled, "rep stosb across 6 watched pages with re-arming completes (%d faults)", WCount);
  WRearmPrevious = 0;
}

/* What the embedder can tell: a read of a no-access page vs a write to a read-only
 * limited page (WnR bit of the ARM syndrome in the handler's context). */
static void TestWatchReadVsWrite(void) {
  struct Guest G;
  WSetup(&G);
  uint8_t* P = G.Code;
  MovImm(&P, RCX, A(WRegion) + 0x100);
  Put(&P, "48 8b 01"); /* mov rax, [rcx]  (page 0, NONE) */
  MovImm(&P, RCX, A(WRegion) + P16K + 0x100);
  Put(&P, "48 89 01"); /* mov [rcx], rax (page 1, R) */
  MovImm(&P, RCX, A(WRegion) + 2 * P16K + 0x100);
  Put(&P, "48 01 01"); /* add [rcx], rax (page 2, NONE: load first) */
  Put(&P, "f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(WRegion), WPages * P16K, 3), FEXMAC_OK, "map watched");
  WReset();
  WArm(0, 0);
  WArm(1, 1);
  WArm(2, 0);
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  PrintStop("read vs write", &S);
  WDump();
  Check(S.reason == FEXMAC_STOP_HALT && WCount == 3, "three faults");
  Check(WCount >= 2 && WWrite[0] == 0 && WWrite[1] == 1, "read reported WnR=0, write WnR=1 (ARM ESR; the embedder must decode it itself)");
}

/* The library's own writes to watched guest memory: fexmac_thread_call pushes the return
 * address on the guest stack. Does the embedder see it, is it refused, or missed? */
static void TestWatchLibraryWrites(void) {
  struct Guest G;
  WSetup(&G);
  uint8_t* P = G.Code;
  Put(&P, "b8 07 00 00 00 c3"); /* mov eax,7; ret */
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(WRegion), WPages * P16K, 3), FEXMAC_OK, "map watched");
  /* the stack for the call: page 0 of the watched region */
  WReset();
  WArm(0, 1);
  fexmac_guest_call Call;
  fexmac_guest_call_init(&Call);
  Call.function = A(G.Code);
  Call.stack = A(WRegion) + P16K - 0x100;
  uint64_t Seven[3] = {1, 2, 3};
  Call.stack_args = Seven;
  Call.stack_arg_count = 3;
  fexmac_stop S;
  fexmac_stop_init(&S);
  const fexmac_result R = fexmac_thread_call(G.Thread, &Call, &S);
  PrintStop("call", &S);
  printf("  thread_call result %s, rax %" PRIu64 ", embedder faults %d (stray %d), host prot of page now %d\n", fexmac_result_string(R), Call.rax, WCount,
         WStray, HostProt(WRegion));
  WDump();
  uint64_t Slot[4];
  memcpy(Slot, WRegion + P16K - 0x100 - 8, sizeof(Slot));
  printf("  stack words at call.stack-8: %#" PRIx64 " %#" PRIx64 " %#" PRIx64 " %#" PRIx64 "\n", Slot[0], Slot[1], Slot[2], Slot[3]);
  const int Written = Slot[0] != 0 || Slot[1] != 0;
  Check(!Written || WCount >= 1, "every library write to the watched stack page reached the embedder (written %d, faults %d)", Written, WCount);
}

/* A partial-vector store (movhps: one 8-byte lane) at the end of a 4K guest page whose
 * next 4K guest page in the same watched 16K host page the guest may not write. */
static void TestWatchLaneStore(void) {
  struct Guest G;
  WSetup(&G);
  uint8_t* P = G.Code;
  MovImm(&P, RCX, A(WRegion) + 0x2FF8);
  Put(&P, "0f 17 01"); /* movhps [rcx], xmm0 */
  MovImm(&P, RCX, A(WRegion) + P16K + 0x2FFF);
  Put(&P, "66 0f 3a 14 01 03"); /* pextrb [rcx], xmm0, 3 */
  Put(&P, "f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(WRegion), WPages * P16K, 3), FEXMAC_OK, "map watched");
  /* Page 0 and page 1: last 4K read-only for the guest (unenforceable: allowed). */
  fexmac_result R = fexmac_memory_protect(G.Context, A(WRegion) + 0x3000, 0x1000, 1 | FEXMAC_PROT_ALLOW_UNENFORCED);
  printf("  protect last 4K R (with flag): %s\n", fexmac_result_string(R));
  if (R != FEXMAC_OK) {
    R = fexmac_memory_unmap(G.Context, A(WRegion) + 0x3000, 0x1000);
    printf("  instead unmap last 4K for the guest: %s\n", fexmac_result_string(R));
  }
  fexmac_memory_unmap(G.Context, A(WRegion) + P16K + 0x3000, 0x1000);
  WReset();
  WArm(0, 1);
  WArm(1, 1);
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  PrintStop("lane store", &S);
  WDump();
  Check(S.reason == FEXMAC_STOP_HALT && WHits[0] == 1 && WHits[1] == 1,
        "lane stores at the end of a writable 4K page in watched host pages reach the embedder, not reported as guest faults");
}

/* A lane store (unknown size to AccessSize: 64) to the last bytes of a code-protected
 * page, followed by a host page with a no-access limit (a guard page). The store faults
 * for the library's own reason; the embedder must not be handed a fault on its guard. */
static void TestWatchSpuriousGuard(void) {
  struct Guest G;
  WSetup(&G);
  uint8_t* Two = MapGuestMemory(2 * P16K);
  WRegion = Two + P16K; /* page 0 of the watched set = the guard after the code page */
  uint8_t* P = Two;
  MovImm(&P, RCX, A(Two) + P16K - 8);
  Put(&P, "0f 17 01"); /* movhps [rcx], xmm0: last 8 bytes of the code page */
  MovImm(&P, RCX, A(Two) + P16K - 1);
  Put(&P, "66 0f 3a 14 01 03"); /* pextrb [rcx], xmm0, 3: last byte */
  Put(&P, "f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(Two), 2 * P16K, 7), FEXMAC_OK, "map code + guard");
  WReset();
  /* First run translates and write-protects the code page (the stores then fault on it
   * as code writes). */
  fexmac_stop S = RunFrom(G.Thread, A(Two), G.StackTop);
  PrintStop("first", &S);
  WArm(0, 0);
  WReset();
  const uint64_t Writes = fexmac_memory_code_write_count(G.Context);
  S = RunFrom(G.Thread, A(Two), G.StackTop);
  PrintStop("second", &S);
  WDump();
  printf("  code writes handled %" PRIu64 "\n", fexmac_memory_code_write_count(G.Context) - Writes);
  Check(S.reason == FEXMAC_STOP_HALT && WCount == 0, "no fault on the untouched guard page reached the embedder (%d)", WCount);
}

/* A misaligned atomic crossing from an unwatched host page into a watched one. */
static void TestWatchMisalignedCrossing(void) {
  struct Guest G;
  WSetup(&G);
  uint8_t* P = G.Code;
  MovImm(&P, RCX, A(WRegion) + 2 * P16K - 4);
  Put(&P, "f0 48 83 01 01"); /* lock add qword [rcx], 1 across 1 -> 2 */
  MovImm(&P, RCX, A(WRegion) + 4 * P16K - 4);
  MovImm(&P, RAX, 0);
  MovImm(&P, RBX, 3);
  Put(&P, "f0 48 0f b1 19"); /* lock cmpxchg across 3 -> 4, succeeds */
  Put(&P, "f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(WRegion), WPages * P16K, 3), FEXMAC_OK, "map watched");
  memset(WRegion, 0, WPages * P16K);
  WReset();
  WArm(2, 1);
  WArm(4, 1);
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  PrintStop("misaligned crossing", &S);
  WDump();
  uint64_t Q1, Q2;
  memcpy(&Q1, WRegion + 2 * P16K - 4, 8);
  memcpy(&Q2, WRegion + 4 * P16K - 4, 8);
  Check(S.reason == FEXMAC_STOP_HALT && WHits[2] == 1 && WHits[4] == 1 && Q1 == 1 && Q2 == 3,
        "misaligned atomics crossing into watched pages: one fault each, results right (%" PRIu64 ", %" PRIu64 ")", Q1, Q2);
}

/* ======================================================================
 * Async-signal storm: guest threads translating constantly (code announced changed
 * from the handler), SIGUSR1 at a high rate to every guest host thread, handler calls
 * fexmac_memory_changed and fexmac_memory_limit on pages the guests write (lift/arm).
 * Looks for deadlock (timeout) and crashes. Mode 1: destroy the context during it.
 * ====================================================================== */
enum { StormThreads = 4, StormBlocks = 400 };
static fexmac_context* StormCtx;
static uint8_t* StormCode;
static uint8_t* StormData;
static _Atomic int StormStop;
static _Atomic uint64_t StormSignals, StormLimitOk, StormChangedOk, StormInvalid, StormRuns;
static _Atomic int StormSignallerStop;
static pthread_t StormMain;
static void* StormSignaller(void* Arg) {
  (void)Arg;
  while (!atomic_load(&StormSignallerStop)) {
    for (int i = 0; i < 4; ++i) pthread_kill(StormMain, SIGUSR1);
    usleep(5);
  }
  return NULL;
}
static pthread_t StormHost[StormThreads];
static fexmac_thread* StormGuest[StormThreads];
static void StormSegv(int Sig, siginfo_t* Info, void* Ctx);
static struct sigaction StormPrev[2];
static void StormSignal(int Sig) {
  (void)Sig;
  atomic_fetch_add(&StormSignals, 1);
  const uint64_t N = atomic_load(&StormSignals);
  const uint64_t Page = A(StormData) + (N % StormThreads) * P16K;
  fexmac_result R = fexmac_memory_limit(StormCtx, Page, P16K, (N & 1) ? 1 : 3);
  if (R == FEXMAC_OK) atomic_fetch_add(&StormLimitOk, 1);
  else if (R == FEXMAC_ERROR_INVALID_HANDLE) atomic_fetch_add(&StormInvalid, 1);
  /* A lift (no limit) on the code pages: takes the page lock the interrupted thread may
   * hold while it protects translated code (Apply's signal blocking is what avoids the
   * self-deadlock). */
  fexmac_memory_limit(StormCtx, A(StormCode) + (N % 4) * P16K, P16K, 3);
  R = fexmac_memory_changed(StormCtx, A(StormCode) + (N % 7) * 0x1000, 0x800);
  if (R == FEXMAC_OK) atomic_fetch_add(&StormChangedOk, 1);
}
static void StormSegv(int Sig, siginfo_t* Info, void* Ctx) {
  const uint64_t Ad = A(Info->si_addr);
  if (Ad >= A(StormData) && Ad < A(StormData) + StormThreads * P16K) {
    fexmac_memory_limit(StormCtx, Ad & ~(P16K - 1), P16K, 3);
    return;
  }
  struct sigaction* Prev = &StormPrev[Sig == SIGBUS];
  if (Prev->sa_flags & SA_SIGINFO) Prev->sa_sigaction(Sig, Info, Ctx);
  else signal(Sig, SIG_DFL);
}
static void* StormRun(void* Arg) {
  const int I = (int)(intptr_t)Arg;
  fexmac_x86_state S = GetState(StormGuest[I]);
  S.rip = A(StormCode);
  S.gpr[RSP] = A(StormData) + StormThreads * P16K + (uint64_t)(I + 1) * 0x4000 - 64;
  S.gpr[RDI] = A(StormData) + (uint64_t)I * P16K;
  SetState(StormGuest[I], &S);
  fexmac_stop St;
  fexmac_stop_init(&St);
  while (!atomic_load(&StormStop)) {
    fexmac_result R = fexmac_thread_run(StormGuest[I], &St);
    if (R != FEXMAC_OK || St.reason != FEXMAC_STOP_HALT) {
      if (R == FEXMAC_OK) PrintStop("storm guest", &St);
      break;
    }
    atomic_fetch_add(&StormRuns, 1);
    S = GetState(StormGuest[I]);
    S.rip = A(StormCode);
    SetState(StormGuest[I], &S);
  }
  return NULL;
}
static void Storm(int Destroy) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = StormSegv;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, &StormPrev[0]);
  sigaction(SIGBUS, &Act, &StormPrev[1]);
  memset(&Act, 0, sizeof(Act));
  Act.sa_handler = StormSignal;
  Act.sa_flags = SA_NODEFER;
  sigaction(SIGUSR1, &Act, NULL);
  fexmac_install_fault_handlers();
  StormCtx = CreateContext(NULL, NULL);
  StormCode = MapGuestMemory(4 * P16K);
  StormData = MapGuestMemory(2 * StormThreads * P16K);
  /* StormBlocks small blocks: inc qword [rdi + 8*k]; jmp next; ... ; hlt. A self-write
   * into the code page every 50 blocks keeps the SMC path busy too (data area at end
   * of code). */
  uint8_t* P = StormCode;
  for (int k = 0; k < StormBlocks; ++k) {
    Put(&P, "48 ff 87");
    Put32(&P, (uint32_t)(8 * (k % 64)));
    if (k % 50 == 25) {
      MovImm(&P, RAX, A(StormCode) + 3 * P16K + 0x100);
      Put(&P, "48 ff 00"); /* inc qword [rax]: code-protected page (same 16K as code? page 3) */
    }
    Put(&P, "eb 00"); /* jmp next (new block) */
  }
  Put(&P, "f4");
  CheckResult(fexmac_memory_map(StormCtx, A(StormCode), 4 * P16K, 7), FEXMAC_OK, "map storm code");
  CheckResult(fexmac_memory_map(StormCtx, A(StormData), 2 * StormThreads * P16K, 3), FEXMAC_OK, "map storm data");
  for (int i = 0; i < StormThreads; ++i) {
    fexmac_thread_create(StormCtx, &StormGuest[i]);
    pthread_create(&StormHost[i], NULL, StormRun, (void*)(intptr_t)i);
  }
  const uint64_t Start = NowNs();
  uint64_t Sent = 0;
  int Destroyed = 0;
  while (NowNs() - Start < 6000000000ull) {
    for (int i = 0; i < StormThreads; ++i) {
      pthread_kill(StormHost[i], SIGUSR1);
      ++Sent;
    }
    pthread_kill(pthread_self(), SIGUSR1);
    if (Destroy && !Destroyed && NowNs() - Start > 3000000000ull) {
      break;
    }
    usleep(20);
  }
  atomic_store(&StormStop, 1);
  for (int i = 0; i < StormThreads; ++i) fexmac_thread_request_stop(StormGuest[i]);
  if (Destroy) {
    /* keep signalling while threads end and the context is destroyed */
    for (int i = 0; i < StormThreads; ++i) pthread_join(StormHost[i], NULL);
    pthread_t Self = pthread_self();
    (void)Self;
    StormMain = pthread_self();
    pthread_t Sg;
    pthread_create(&Sg, NULL, StormSignaller, NULL);
    usleep(1000);
    for (int i = 0; i < StormThreads; ++i) fexmac_thread_destroy(StormGuest[i]);
    fexmac_result R = fexmac_context_destroy(StormCtx);
    atomic_store(&StormSignallerStop, 1);
    pthread_join(Sg, NULL);
    for (int i = 0; i < 2000; ++i) pthread_kill(pthread_self(), SIGUSR1);
    Destroyed = 1;
    Check(R == FEXMAC_OK, "destroy during storm ok");
  } else {
    for (int i = 0; i < StormThreads; ++i) pthread_join(StormHost[i], NULL);
  }
  printf("  guest runs completed %" PRIu64 "\n", atomic_load(&StormRuns));
  printf("  sent %" PRIu64 ", handled %" PRIu64 ", limit ok %" PRIu64 ", changed ok %" PRIu64 ", invalid-handle %" PRIu64 ", %.1f s\n", Sent,
         atomic_load(&StormSignals), atomic_load(&StormLimitOk), atomic_load(&StormChangedOk), atomic_load(&StormInvalid), (NowNs() - Start) / 1e9);
  Check(atomic_load(&StormSignals) > 1000, "the storm ran and ended without deadlock or crash");
}
static void TestStorm(void) { Storm(0); }
static void TestStormDestroy(void) { Storm(1); }

/* ======================================================================
 * fexmac_memory_limit(NONE) through the API while a guest thread translates from the page.
 * Mode 0: another host thread toggles the limit. Mode 1: a signal handler on the
 * translating thread itself sets NONE (a lifter thread lifts later).
 * Contract: fetch faults (flagged) or normal runs; the process must not die.
 * ====================================================================== */
static fexmac_context* TrCtx;
static uint8_t* TrCode;
static _Atomic int TrStop;
static _Atomic uint64_t TrRuns, TrFetchFaults, TrOther, TrToggles;
static void TrSignal(int Sig) {
  (void)Sig;
  fexmac_memory_limit(TrCtx, A(TrCode), P16K, FEXMAC_PROT_NONE);
}
static void* TrToggler(void* Arg) {
  const int Mode = (int)(intptr_t)Arg;
  pthread_t Target = *(pthread_t*)&TrStop; /* unused */
  (void)Target;
  while (!atomic_load(&TrStop)) {
    if (Mode == 0) fexmac_memory_limit(TrCtx, A(TrCode), P16K, FEXMAC_PROT_NONE);
    usleep((useconds_t)(rand() % 50));
    fexmac_memory_limit(TrCtx, A(TrCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    atomic_fetch_add(&TrToggles, 1);
    usleep((useconds_t)(rand() % 50));
  }
  return NULL;
}
static pthread_t TrMain;
static void* TrKicker(void* Arg) {
  (void)Arg;
  while (!atomic_load(&TrStop)) {
    pthread_kill(TrMain, SIGUSR1);
    usleep((useconds_t)(20 + rand() % 80));
  }
  return NULL;
}
#include <dlfcn.h>
static void TrPcDump(int Sig, siginfo_t* Info, void* Ctx) {
  ucontext_t* U = Ctx;
  Dl_info D;
  const uint64_t Pc = U->uc_mcontext->__ss.__pc, Lr = U->uc_mcontext->__ss.__lr;
  fprintf(stderr, "FAULT sig %d addr %#llx pc %#llx (%s) lr %#llx (%s)\n", Sig, (unsigned long long)A(Info->si_addr), (unsigned long long)Pc,
          dladdr((void*)Pc, &D) && D.dli_sname ? D.dli_sname : "?", (unsigned long long)Lr, dladdr((void*)Lr, &D) && D.dli_sname ? D.dli_sname : "?");
  signal(Sig, SIG_DFL);
}
static void LimitWhileTranslating(int Mode) {
  static const fexmac_option Opt[] = {{"MAXINST", "20000"}};
  struct Guest G;
  {
    struct sigaction Act;
    memset(&Act, 0, sizeof(Act));
    Act.sa_sigaction = TrPcDump;
    Act.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &Act, NULL);
    sigaction(SIGSEGV, &Act, NULL);
  }
  Setup(&G, NULL, Opt, 1);
  TrCtx = G.Context;
  TrCode = MapGuestMemory(P16K);
  uint8_t* P = TrCode;
  for (int i = 0; i < 3500; ++i) Put(&P, "48 83 c0 01");
  Put(&P, "f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(TrCode), P16K, 5), FEXMAC_OK, "map code R+X");
  if (Mode == 1) {
    struct sigaction Act;
    memset(&Act, 0, sizeof(Act));
    Act.sa_handler = TrSignal;
    sigaction(SIGUSR1, &Act, NULL);
  }
  TrMain = pthread_self();
  pthread_t T, K;
  pthread_create(&T, NULL, TrToggler, (void*)(intptr_t)Mode);
  if (Mode == 1) pthread_create(&K, NULL, TrKicker, NULL);
  const uint64_t Start = NowNs();
  while (NowNs() - Start < 8000000000ull) {
    fexmac_stop S = RunFrom(G.Thread, A(TrCode), G.StackTop);
    if (S.reason == FEXMAC_STOP_HALT) atomic_fetch_add(&TrRuns, 1);
    else if (S.reason == FEXMAC_STOP_GUEST_FAULT && S.access == FEXMAC_ACCESS_EXECUTE) atomic_fetch_add(&TrFetchFaults, 1);
    else {
      if (atomic_fetch_add(&TrOther, 1) < 3) PrintStop("other", &S);
    }
    fexmac_memory_changed(G.Context, A(TrCode), P16K); /* translate again next run */
  }
  atomic_store(&TrStop, 1);
  pthread_join(T, NULL);
  if (Mode == 1) pthread_join(K, NULL);
  printf("  runs %" PRIu64 ", fetch faults %" PRIu64 ", other stops %" PRIu64 ", toggles %" PRIu64 "\n", atomic_load(&TrRuns), atomic_load(&TrFetchFaults),
         atomic_load(&TrOther), atomic_load(&TrToggles));
  Check(atomic_load(&TrOther) == 0, "only halts and flagged fetch faults; the process lived");
}
static void TestLimitWhileTranslatingOther(void) { LimitWhileTranslating(0); }
static void TestLimitWhileTranslatingSelf(void) { LimitWhileTranslating(1); }

/* A no-access limit on code, a run (fetch fault), then the limit lifted: the code runs. */
static void TestLimitNoneLift(void) {
  struct Guest G;
  Setup(&G, NULL, NULL, 0);
  uint8_t* P = G.Code;
  Put(&P, "b8 05 00 00 00 f4");
  Register(&G);
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT, "runs");
  CheckResult(fexmac_memory_limit(G.Context, A(G.Code), P16K, 0), FEXMAC_OK, "limit NONE");
  S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  PrintStop("under NONE", &S);
  Check(S.reason == FEXMAC_STOP_GUEST_FAULT && S.access == FEXMAC_ACCESS_EXECUTE && S.reserved == FEXMAC_FAULT_HOST_REFUSED, "fetch fault, flagged");
  CheckResult(fexmac_memory_limit(G.Context, A(G.Code), P16K, 3), FEXMAC_OK, "lift");
  S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  PrintStop("lifted", &S);
  Check(S.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 5, "after the lift the code runs");
}

/* Fetch exactness: an untranslated instruction straddling into a host page made
 * inaccessible behind the library (raw mprotect, no announcement). */
static void TestStraddleFetch(void) {
  struct Guest G;
  Setup(&G, NULL, NULL, 0);
  uint8_t* Two = MapGuestMemory(2 * P16K);
  uint8_t* P = Two + P16K - 0x10;
  MovImm(&P, RBX, 0x1234);                 /* 10 bytes, ends at -6 */
  Put(&P, "90 90 90 90");                  /* up to -2 */
  Put(&P, "b8 01 00 00 00 f4");            /* mov eax,1 straddles; hlt */
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(Two), 2 * P16K, 7), FEXMAC_OK, "map");
  mprotect(Two + P16K, P16K, PROT_NONE);
  fexmac_x86_state St = GetState(G.Thread);
  St.gpr[RAX] = 0x77;
  St.gpr[RBX] = 0;
  SetState(G.Thread, &St);
  fexmac_stop S = RunFrom(G.Thread, A(Two) + P16K - 0x10, G.StackTop);
  PrintStop("straddle", &S);
  St = GetState(G.Thread);
  Check(S.reason == FEXMAC_STOP_GUEST_FAULT && S.access == FEXMAC_ACCESS_EXECUTE && S.instruction_address == A(Two) + P16K - 2 &&
            S.fault_address == A(Two) + P16K && St.gpr[RAX] == 0x77 && St.gpr[RBX] == 0x1234 && St.rip == A(Two) + P16K - 2 &&
            S.reserved == FEXMAC_FAULT_HOST_REFUSED,
        "fetch fault at the straddling instruction: rip %#llx, fault %#llx, rax %#llx, rbx %#llx", (unsigned long long)St.rip,
        (unsigned long long)S.fault_address, (unsigned long long)St.gpr[RAX], (unsigned long long)St.gpr[RBX]);
}

/* A limit on a page the embedder then remaps (munmap + mmap MAP_FIXED, announced): is
 * the recorded limit still in force on the new memory? Also an untracked context: what
 * does lifting a limit give memory the embedder had made read-only? */
static void TestLimitRemap(void) {
  struct Guest G;
  WSetup(&G);
  uint8_t* P = G.Code;
  MovImm(&P, RCX, A(WRegion) + 0x100);
  Put(&P, "48 c7 01 01 00 00 00 f4");
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(WRegion), WPages * P16K, 3), FEXMAC_OK, "map watched");
  WReset();
  WArm(0, 1);
  printf("  host prot after limit R: %d\n", HostProt(WRegion));
  void* M = mmap(WRegion, P16K, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
  Check(M == WRegion, "remapped");
  CheckResult(fexmac_memory_changed(G.Context, A(WRegion), P16K), FEXMAC_OK, "announce the remap");
  CheckResult(fexmac_memory_changed_wait(G.Context), FEXMAC_OK, "wait");
  printf("  host prot after remap + announce: %d\n", HostProt(WRegion));
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  PrintStop("store", &S);
  Check(WCount == 1, "the guest store to the remapped page under a read-only limit reached the embedder (%d faults)", WCount);
}
static void TestLimitUntracked(void) {
  struct Guest G;
  Setup(&G, NULL, NULL, 0);
  uint8_t* Page = MapGuestMemory(P16K);
  mprotect(Page, P16K, PROT_READ);
  /* Round 5 (review D8): a limit on memory that is not registered is refused, because the
   * library would not know what to give it back when the limit is lifted. */
  CheckResult(fexmac_memory_limit(G.Context, A(Page), P16K, 1), FEXMAC_ERROR_INVALID_ARGUMENT, "limit R on untracked R memory");
  CheckResult(fexmac_memory_limit(G.Context, A(Page), P16K, 3), FEXMAC_ERROR_INVALID_ARGUMENT, "lift");
  printf("  host prot after the calls: %d (was R before)\n", HostProt(Page));
  Check(HostProt(Page) == 1, "lifting a limit does not make untracked read-only memory writable");
}

/* A guest read past the end of a mapped file (SIGBUS although the host protection allows
 * the read): how long until the guest fault is reported? (The stale-fault retry asks the
 * host map, which says readable.) */
#include <fcntl.h>
static void TestFilePastEOF(void) {
  struct Guest G;
  Setup(&G, NULL, NULL, 0);
  char Path[] = "/tmp/r1eofXXXXXX";
  int Fd = mkstemp(Path);
  char Buf[4096] = {1};
  write(Fd, Buf, sizeof Buf);
  uint8_t* File = mmap(NULL, 2 * P16K, PROT_READ, MAP_SHARED, Fd, 0);
  unlink(Path);
  Check(File != MAP_FAILED, "file mapped");
  uint8_t* P = G.Code;
  MovImm(&P, RCX, A(File) + P16K + 0x100);
  Put(&P, "48 8b 01 f4"); /* mov rax, [rcx]: past EOF */
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(File), 2 * P16K, 1), FEXMAC_OK, "register file pages R");
  const uint64_t T0 = NowNs();
  fexmac_stop S = RunFrom(G.Thread, A(G.Code), G.StackTop);
  const uint64_t T1 = NowNs();
  PrintStop("past EOF", &S);
  printf("  time to the stop: %.1f ms\n", (T1 - T0) / 1e6);
  Check(S.reason == FEXMAC_STOP_GUEST_FAULT, "reported as a guest fault");
  Check(T1 - T0 < 50000000ull, "within 50 ms (%.1f ms)", (T1 - T0) / 1e6);
}

/* A multi-page limit over a hole: are the mapped pages limited? */
static void TestLimitHole(void) {
  struct Guest G;
  Setup(&G, NULL, NULL, 0);
  uint8_t* R3 = MapGuestMemory(3 * P16K);
  Register(&G);
  CheckResult(fexmac_memory_map(G.Context, A(R3), 3 * P16K, 3), FEXMAC_OK, "map 3 pages");
  munmap(R3 + P16K, P16K);
  fexmac_result Res = fexmac_memory_limit(G.Context, A(R3), 3 * P16K, 1);
  printf("  limit R over [mapped, hole, mapped]: %s; host prot %d / %d / %d\n", fexmac_result_string(Res), HostProt(R3), HostProt(R3 + P16K),
         HostProt(R3 + 2 * P16K));
  Check((HostProt(R3) & 2) == 0 && (HostProt(R3 + 2 * P16K) & 2) == 0, "the mapped pages are read-only after the call");
}

const struct Subtest Subtests[] = {
  {"r1-limit-hole", TestLimitHole, 0, NULL, NULL, 0},
  {"r1-file-past-eof", TestFilePastEOF, 0, NULL, NULL, 0},
  {"r1-limit-remap", TestLimitRemap, 0, NULL, NULL, 0},
  {"r1-limit-untracked", TestLimitUntracked, 0, NULL, NULL, 0},
  {"r1-straddle-fetch", TestStraddleFetch, 0, NULL, "instruction in entry block", 0},
  {"r1-limit-none-lift", TestLimitNoneLift, 0, NULL, NULL, 0},
  {"r1-limit-none-while-translating-other", TestLimitWhileTranslatingOther, 0, NULL, "instruction in entry block", 0},
  {"r1-limit-none-while-translating-self", TestLimitWhileTranslatingSelf, 0, NULL, NULL, 0},
  {"r1-syscall-same-thread", TestSys0, 0, NULL, NULL, 0},
  {"r1-syscall-same-thread-wait", TestSys1, 0, NULL, NULL, 0},
  {"r1-syscall-other-thread-wait", TestSys2, 0, NULL, NULL, 0},
  {"r1-syscall-control-no-announce", TestSys3, 0, NULL, NULL, 0},
  {"r1-hostcall-same-thread-wait", TestHostCallStale, 0, NULL, NULL, 0},
  {"r1-slots-overflow", TestSlotsOverflow, 0, NULL, NULL, 0},
  {"r1-watch-rmw", TestWatchRMW, 0, NULL, NULL, 0},
  {"r1-watch-crossing", TestWatchCrossing, 0, NULL, NULL, 0},
  {"r1-watch-read-vs-write", TestWatchReadVsWrite, 0, NULL, NULL, 0},
  {"r1-watch-library-writes", TestWatchLibraryWrites, 0, NULL, NULL, 0},
  {"r1-watch-lane-store", TestWatchLaneStore, 0, NULL, NULL, 0},
  {"r1-watch-spurious-guard", TestWatchSpuriousGuard, 0, NULL, NULL, 0},
  {"r1-watch-misaligned-crossing", TestWatchMisalignedCrossing, 0, NULL, NULL, 0},
  {"r1-storm", TestStorm, 0, NULL, NULL, 0},
  {"r1-storm-destroy", TestStormDestroy, 0, NULL, NULL, 0},
};

#include <execinfo.h>
static void AlarmDump(int Sig, siginfo_t* Info, void* Ctx) {
  (void)Sig;
  (void)Info;
  ucontext_t* U = Ctx;
  fprintf(stderr, "ALARM: pc %#llx lr %#llx\n", (unsigned long long)U->uc_mcontext->__ss.__pc, (unsigned long long)U->uc_mcontext->__ss.__lr);
  void* Frames[64];
  int N = backtrace(Frames, 64);
  backtrace_symbols_fd(Frames, N, 2);
  _exit(99);
}
#include <dlfcn.h>
static mach_port_t MainMach;
static void DumpThread(mach_port_t T) {
  arm_thread_state64_t St;
  mach_msg_type_number_t C = ARM_THREAD_STATE64_COUNT;
  thread_suspend(T);
  if (thread_get_state(T, ARM_THREAD_STATE64, (thread_state_t)&St, &C) != KERN_SUCCESS) { fprintf(stderr, "no state\n"); return; }
  uint64_t Pc = __darwin_arm_thread_state64_get_pc(St), Lr = __darwin_arm_thread_state64_get_lr(St), Fp = __darwin_arm_thread_state64_get_fp(St);
  Dl_info D;
  fprintf(stderr, "WATCHDOG pc %#llx (%s) lr %#llx (%s)\n", (unsigned long long)Pc, dladdr((void*)Pc, &D) && D.dli_sname ? D.dli_sname : "?",
          (unsigned long long)Lr, dladdr((void*)Lr, &D) && D.dli_sname ? D.dli_sname : "?");
  for (int i = 0; i < 30 && Fp; ++i) {
    uint64_t* F = (uint64_t*)Fp;
    uint64_t Ret = F[1];
    fprintf(stderr, "  frame %#llx (%s)\n", (unsigned long long)Ret, dladdr((void*)Ret, &D) && D.dli_sname ? D.dli_sname : "?");
    Fp = F[0];
  }
  thread_resume(T);
}
static void* Watchdog(void* Arg) {
  sleep((unsigned)(uintptr_t)Arg);
  DumpThread(MainMach);
  _exit(98);
}
int main(int argc, char** argv) {
  MainMach = mach_thread_self();
  if (getenv("R1_WATCHDOG")) {
    pthread_t W;
    pthread_create(&W, NULL, Watchdog, (void*)(uintptr_t)atoi(getenv("R1_WATCHDOG")));
  }
  if (getenv("R1_ALARM")) {
    struct sigaction Act;
    memset(&Act, 0, sizeof(Act));
    Act.sa_sigaction = AlarmDump;
    Act.sa_flags = SA_SIGINFO;
    sigaction(SIGALRM, &Act, NULL);
    alarm((unsigned)atoi(getenv("R1_ALARM")));
  }
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), 120);
}
