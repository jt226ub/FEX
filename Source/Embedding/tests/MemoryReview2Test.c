/* SPDX-License-Identifier: MIT */
/* fexmac 2.4: the second independent review's probes of round 5, item 1b (written by the
 * reviewer, adopted; the names and arguments are the review's, so that its logs match).
 * Without arguments the standing set runs, each case in its own process, and the binary
 * prints PASS or FAIL like the other test binaries.
 * Review 2 of round 5 item 1b: probes. Each test is `review2 <name> [args]`; prints facts
 * and "RESULT: PASS|FAIL <what>". Options for every context from REV_OPT
 * ("NAME=VALUE,NAME=VALUE"); REV_EXTRA=n creates n idle guest thread handles first. */
#include "TestSupport.h"

#include <errno.h>
#include <fcntl.h>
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
enum { R8 = 8, R9 = 9 };

static void Put(uint8_t** P, const char* Hex) {
  while (*Hex) {
    while (*Hex == ' ') ++Hex;
    if (!*Hex) break;
    *(*P)++ = (uint8_t)strtoul(Hex, (char**)&Hex, 16);
  }
}
static void Put32(uint8_t** P, uint32_t V) { memcpy(*P, &V, 4); *P += 4; }
static uint64_t A(const void* P) { return (uint64_t)(uintptr_t)P; }
static void Rel8To(uint8_t** P, const uint8_t* Target) { /* after the opcode byte */
  long D = (long)(Target - (*P + 1));
  if (D < -128 || D > 127) { fprintf(stderr, "rel8 out of range\n"); exit(3); }
  *(*P)++ = (uint8_t)(int8_t)D;
}
static void Rel32To(uint8_t** P, const uint8_t* Target) {
  int32_t D = (int32_t)(Target - (*P + 4));
  Put32(P, (uint32_t)D);
}
static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

static fexmac_option Opts[16];
static char OptBuf[512];
static size_t OptCount;
static fexmac_context* NewContext(void) {
  const char* E = getenv("REV_OPT");
  OptCount = 0;
  if (E && *E) {
    snprintf(OptBuf, sizeof(OptBuf), "%s", E);
    char* Save = NULL;
    for (char* Tok = strtok_r(OptBuf, ",", &Save); Tok && OptCount < 16; Tok = strtok_r(NULL, ",", &Save)) {
      char* Eq = strchr(Tok, '=');
      if (!Eq) continue;
      *Eq = 0;
      Opts[OptCount].name = Tok;
      Opts[OptCount].value = Eq + 1;
      ++OptCount;
    }
  }
  fexmac_install_fault_handlers();
  fexmac_context* C = CreateContextWithOptions(Opts, OptCount, NULL, NULL);
  int Extra = getenv("REV_EXTRA") ? atoi(getenv("REV_EXTRA")) : 0;
  for (int I = 0; I < Extra; ++I) {
    fexmac_thread* T;
    fexmac_thread_create(C, &T);
  }
  return C;
}
static void Map(fexmac_context* C, void* P, size_t S, uint32_t Prot) {
  fexmac_result R = fexmac_memory_map(C, A(P), S, Prot);
  if (R != FEXMAC_OK) { fprintf(stderr, "map: %s\n", fexmac_result_string(R)); exit(3); }
}
static void SetRegs(fexmac_thread* T, uint64_t Rip, uint64_t Rsp, const uint64_t* G /* 16 or NULL */) {
  fexmac_x86_state S = GetState(T);
  if (G) memcpy(S.gpr, G, sizeof(S.gpr));
  S.rip = Rip;
  S.gpr[RSP] = Rsp;
  SetState(T, &S);
}
static int Verdict(int Ok, const char* What) {
  printf("RESULT: %s %s\n", Ok ? "PASS" : "FAIL", What);
  fflush(stdout);
  return Ok ? 0 : 1;
}
static const char* StopName(int R) {
  static const char* N[] = {"none", "syscall", "halt", "guest-fault", "unsupported", "requested", "host-call", "returned", "guest-unwound", "host-unwound"};
  return R >= 0 && R < 10 ? N[R] : "?";
}

struct Runner {
  fexmac_thread* T;
  fexmac_stop Stop;
  pthread_t P;
};
static void* RunThread(void* Arg) {
  struct Runner* R = Arg;
  R->Stop = Run(R->T);
  return NULL;
}

/* ---------------------------------------------------------------------------------
 * 1. jit <threads> <layout> <iters>: each thread rewrites `mov eax, imm32; ret` with
 * its counter and calls it. Layout 0: loops on page 0, slots on page 1 on 4K pages
 * i%4; 1: all slots on one 4K page; 2: loops and slots on page 1 (one 16K page);
 * 3: loops and slots on one 4K page.
 * Loop (rdi slot, rsi data, rcx count): mov [rdi+1],ecx; call rdi; cmp eax,ecx; je +4;
 * inc qword [rsi+8]; inc qword [rsi]; dec rcx; jnz loop; hlt */
static uint8_t* WriteJitLoop(uint8_t* P) {
  uint8_t* Loop = P;
  Put(&P, "89 4f 01 ff d7 39 c8 74 04 48 ff 46 08 48 ff 06 48 ff c9 75");
  Rel8To(&P, Loop);
  Put(&P, "f4");
  return P;
}
static int TestJit(int Threads, int Layout, uint64_t Iters) {
  fexmac_context* C = NewContext();
  uint8_t* Code = MapGuestMemory(4 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(16 * 0x10000);
  Map(C, Code, 4 * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 16 * 0x10000, 3);
  struct Runner R[16];
  uint8_t* Entry[16];
  uint8_t* Slot[16];
  for (int I = 0; I < Threads; ++I) {
    switch (Layout) {
    case 0: Entry[I] = Code + I * 0x100; Slot[I] = Code + P16K + (I % 4) * 0x1000 + (I / 4) * 0x40; break;
    case 1: Entry[I] = Code + I * 0x100; Slot[I] = Code + P16K + 0x1000 + I * 0x40; break;
    case 2: Entry[I] = Code + P16K + 0x2000 + I * 0x100; Slot[I] = Code + P16K + I * 0x40; break;
    default: Entry[I] = Code + P16K + 0x800 + I * 0x80; Slot[I] = Code + P16K + I * 0x40; break;
    }
    Slot[I][0] = 0xB8; memset(Slot[I] + 1, 0, 4); Slot[I][5] = 0xC3;
    WriteJitLoop(Entry[I]);
  }
  for (int I = 0; I < Threads; ++I) {
    fexmac_thread_create(C, &R[I].T);
    uint64_t G[16] = {0};
    G[RDI] = A(Slot[I]); G[RSI] = A(Data + I * 0x40); G[RCX] = Iters;
    SetRegs(R[I].T, A(Entry[I]), A(Stacks) + (I + 1) * 0x10000 - 64, G);
  }
  for (int I = 0; I < Threads; ++I) pthread_create(&R[I].P, NULL, RunThread, &R[I]);
  int Ok = 1;
  uint64_t TotalBad = 0;
  for (int I = 0; I < Threads; ++I) {
    pthread_join(R[I].P, NULL);
    uint64_t Done, Bad;
    memcpy(&Done, Data + I * 0x40, 8);
    memcpy(&Bad, Data + I * 0x40 + 8, 8);
    TotalBad += Bad;
    printf("thread %d: stop %s, %" PRIu64 " iterations, %" PRIu64 " stale\n", I, StopName(R[I].Stop.reason), Done, Bad);
    Ok &= R[I].Stop.reason == FEXMAC_STOP_HALT && Done == Iters && Bad == 0;
  }
  printf("code writes handled %" PRIu64 "\n", fexmac_memory_code_write_count(C));
  char W[128];
  snprintf(W, sizeof(W), "jit threads=%d layout=%d: %" PRIu64 " stale", Threads, Layout, TotalBad);
  return Verdict(Ok, W);
}

/* ---------------------------------------------------------------------------------
 * 2. sameblock <threads> <iters>: each iteration stores cl into the imm8 of the very next
 * instruction of the same block and checks it ran with it.
 * loop: mov [rip+1],cl; mov al,imm8; cmp al,cl; je +4; inc qword [rsi+8]; inc qword [rsi];
 *       dec rcx; jnz loop; hlt   (rcx from iters down to 1: cl changes every iteration) */
static int TestSameBlock(int Threads, uint64_t Iters) {
  fexmac_context* C = NewContext();
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(16 * 0x10000);
  Map(C, Code, 2 * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 16 * 0x10000, 3);
  struct Runner R[16];
  for (int I = 0; I < Threads; ++I) {
    uint8_t* P = Code + P16K + I * 0x100;
    uint8_t* Loop = P;
    Put(&P, "88 0d 01 00 00 00 b0 00 38 c8 74 04 48 ff 46 08 48 ff 06 48 ff c9 75");
    Rel8To(&P, Loop);
    Put(&P, "f4");
    fexmac_thread_create(C, &R[I].T);
    uint64_t G[16] = {0};
    G[RSI] = A(Data + I * 0x40); G[RCX] = Iters;
    SetRegs(R[I].T, A(Loop), A(Stacks) + (I + 1) * 0x10000 - 64, G);
  }
  for (int I = 0; I < Threads; ++I) pthread_create(&R[I].P, NULL, RunThread, &R[I]);
  int Ok = 1;
  uint64_t TotalBad = 0;
  for (int I = 0; I < Threads; ++I) {
    pthread_join(R[I].P, NULL);
    uint64_t Done, Bad;
    memcpy(&Done, Data + I * 0x40, 8);
    memcpy(&Bad, Data + I * 0x40 + 8, 8);
    TotalBad += Bad;
    printf("thread %d: stop %s, %" PRIu64 " iterations, %" PRIu64 " stale\n", I, StopName(R[I].Stop.reason), Done, Bad);
    Ok &= R[I].Stop.reason == FEXMAC_STOP_HALT && Done == Iters && Bad == 0;
  }
  char W[128];
  snprintf(W, sizeof(W), "sameblock threads=%d: %" PRIu64 " stale", Threads, TotalBad);
  return Verdict(Ok, W);
}

/* ---------------------------------------------------------------------------------
 * 3. cross <K> <fence>: thread A stores k into the imm32 of B's `mov ecx, imm32`, then k
 * into a flag (both plain x86 stores, k = 1..K). B: loop { eax = flag; [fence]; ecx = imm;
 * if ecx < eax: stale++ ; iterations++ } until flag == K. fence: 0 none, 1 mfence,
 * 2 lfence. */
static int TestCross(uint32_t K, int Fence) {
  fexmac_context* C = NewContext();
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  Map(C, Code, 2 * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 2 * 0x10000, 3);
  /* B on page 1 */
  uint8_t* P = Code + P16K;
  uint8_t* BLoop = P;
  Put(&P, "8b 02");
  if (Fence == 1) Put(&P, "0f ae f0");
  if (Fence == 2) Put(&P, "0f ae e8");
  Put(&P, "b9");
  uint8_t* Imm = P;
  Put(&P, "00 00 00 00 39 c1 73 04 48 ff 46 08 48 ff 06 3d");
  Put32(&P, K);
  Put(&P, "75");
  Rel8To(&P, BLoop);
  Put(&P, "f4");
  /* A on page 0: ecx = 1; loop: mov [rdi],ecx; mov [rdx],ecx; inc ecx; cmp ecx,K; jbe loop; hlt */
  P = Code;
  uint8_t* ALoop = P;
  Put(&P, "89 0f 89 0a ff c1 81 f9");
  Put32(&P, K);
  Put(&P, "76");
  Rel8To(&P, ALoop);
  Put(&P, "f4");
  struct Runner RA, RB;
  fexmac_thread_create(C, &RA.T);
  fexmac_thread_create(C, &RB.T);
  uint64_t G[16] = {0};
  G[RSI] = A(Data); G[RDX] = A(Data + 0x100);
  SetRegs(RB.T, A(BLoop), A(Stacks) + 0x10000 - 64, G);
  memset(G, 0, sizeof(G));
  G[RDI] = A(Imm); G[RDX] = A(Data + 0x100); G[RCX] = 1;
  SetRegs(RA.T, A(ALoop), A(Stacks) + 0x20000 - 64, G);
  pthread_create(&RB.P, NULL, RunThread, &RB);
  usleep(20000);
  pthread_create(&RA.P, NULL, RunThread, &RA);
  pthread_join(RA.P, NULL);
  pthread_join(RB.P, NULL);
  uint64_t Iter, Bad;
  memcpy(&Iter, Data, 8);
  memcpy(&Bad, Data + 8, 8);
  printf("A stop %s, B stop %s; B iterations %" PRIu64 ", stale (flag seen, older code) %" PRIu64 "\n", StopName(RA.Stop.reason),
         StopName(RB.Stop.reason), Iter, Bad);
  char W[128];
  snprintf(W, sizeof(W), "cross K=%u fence=%d: %" PRIu64 " stale of %" PRIu64, K, Fence, Bad, Iter);
  return Verdict(RA.Stop.reason == FEXMAC_STOP_HALT && RB.Stop.reason == FEXMAC_STOP_HALT && Bad == 0, W);
}

/* ---------------------------------------------------------------------------------
 * 4. transition <pages> <M> <mode>: thread A walks a region of fresh 16K RWX pages, on
 * each writing `mov eax, imm32; ret` and running M rewrites of it. Meanwhile the main
 * thread creates a second guest thread and destroys it, again and again (mode 1: runs it
 * on a short JIT walk of its own fresh pages each time; mode 0: only creates and
 * destroys the handle; mode 2: runs it on A's CURRENT page region, other slot).
 * A loop (rdi page slot, rsi data, r8 pages, r9 = M):
 * outer: mov byte [rdi],0xb8; mov byte [rdi+5],0xc3; mov ecx,r9d
 * inner: mov [rdi+1],ecx; call rdi; cmp eax,ecx; je +4; inc qword [rsi+8]; inc qword [rsi];
 *        dec ecx; jnz inner; add rdi,0x4000; dec r8; jnz outer; hlt */
static uint8_t* WriteWalk(uint8_t* P) {
  uint8_t* Outer = P;
  Put(&P, "c6 07 b8 c6 47 05 c3 44 89 c9");
  uint8_t* Inner = P;
  Put(&P, "89 4f 01 ff d7 39 c8 74 04 48 ff 46 08 48 ff 06 ff c9 75");
  Rel8To(&P, Inner);
  Put(&P, "48 81 c7 00 40 00 00 49 ff c8 75");
  Rel8To(&P, Outer);
  Put(&P, "f4");
  return P;
}
static int TestTransition(uint64_t Pages, uint32_t M, int Mode) {
  fexmac_context* C = NewContext();
  uint8_t* Loops = MapGuestMemory(P16K);
  uint8_t* RegionA = MapGuestMemory(Pages * P16K);
  const uint64_t BPages = 4096;
  uint8_t* RegionB = MapGuestMemory(BPages * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  Map(C, Loops, P16K, 7);
  Map(C, RegionA, Pages * P16K, 7);
  Map(C, RegionB, BPages * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 2 * 0x10000, 3);
  WriteWalk(Loops);
  struct Runner RA;
  fexmac_thread_create(C, &RA.T);
  uint64_t G[16] = {0};
  G[RDI] = A(RegionA); G[RSI] = A(Data); G[R8] = Pages; G[R9] = M;
  SetRegs(RA.T, A(Loops), A(Stacks) + 0x10000 - 64, G);
  pthread_create(&RA.P, NULL, RunThread, &RA);
  uint64_t Rounds = 0, BBad = 0, BDone = 0, BCursor = 0, BStops = 0;
  volatile uint64_t* ADone = (volatile uint64_t*)Data;
  while (*ADone < Pages * M) {
    fexmac_thread* B;
    fexmac_thread_create(C, &B);
    if (Mode == 1 || Mode == 2) {
      memset(G, 0, sizeof(G));
      uint64_t Page;
      if (Mode == 1) {
        Page = BCursor; BCursor = (BCursor + 2) % (BPages - 2);
        G[RDI] = A(RegionB) + Page * P16K + 0x80;
      } else {
        uint64_t Now = *ADone / M;
        if (Now + 2 >= Pages) Now = Pages - 3;
        G[RDI] = A(RegionA) + (Now + 1) * P16K + 0x80; /* A's next page, other slot */
      }
      G[RSI] = A(Data) + 0x100; G[R8] = 2; G[R9] = 20;
      uint64_t Before = ((volatile uint64_t*)(Data + 0x100))[0];
      uint64_t BadBefore = ((volatile uint64_t*)(Data + 0x100))[1];
      SetRegs(B, A(Loops), A(Stacks) + 0x20000 - 64, G);
      fexmac_stop S = Run(B);
      if (S.reason != FEXMAC_STOP_HALT) ++BStops;
      BDone += ((volatile uint64_t*)(Data + 0x100))[0] - Before;
      BBad += ((volatile uint64_t*)(Data + 0x100))[1] - BadBefore;
    } else {
      usleep((unsigned)(rand() % 200));
    }
    fexmac_thread_destroy(B);
    ++Rounds;
    usleep((unsigned)(rand() % 300));
  }
  pthread_join(RA.P, NULL);
  uint64_t Done, Bad;
  memcpy(&Done, Data, 8);
  memcpy(&Bad, Data + 8, 8);
  printf("A: stop %s, %" PRIu64 " iterations, %" PRIu64 " stale; %" PRIu64 " rounds of a second thread; B: %" PRIu64 " iterations, %" PRIu64
         " stale, %" PRIu64 " bad stops; code writes %" PRIu64 "\n",
         StopName(RA.Stop.reason), Done, Bad, Rounds, BDone, BBad, BStops, fexmac_memory_code_write_count(C));
  char W[160];
  snprintf(W, sizeof(W), "transition mode=%d: A stale %" PRIu64 ", B stale %" PRIu64 " over %" PRIu64 " rounds", Mode, Bad, BBad, Rounds);
  return Verdict(RA.Stop.reason == FEXMAC_STOP_HALT && Done == Pages * M && Bad == 0 && BBad == 0 && BStops == 0, W);
}

#ifndef BASE
/* ---------------------------------------------------------------------------------
 * 5. stall <ms> <where>: thread S spins in translated code (inc qword [rsi]; jmp back).
 * The main thread suspends it with thread_suspend, resumes it after <ms> from a timer
 * thread, and meanwhile runs W: write a function to a fresh RWX page, call it, rewrite it
 * (a code write, which with two threads waits for every other thread's safe point).
 * where 0: W's page is a fresh page; 1: W runs fexmac_memory_changed_wait instead. */
static mach_port_t SuspendedPort;
static int SuspendMs;
static void* Resumer(void* Arg) {
  (void)Arg;
  usleep((useconds_t)SuspendMs * 1000);
  thread_resume(SuspendedPort);
  return NULL;
}
static int TestStall(int Ms, int Where) {
  fexmac_context* C = NewContext();
  uint8_t* Code = MapGuestMemory(4 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  Map(C, Code, 4 * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 2 * 0x10000, 3);
  uint8_t* P = Code;
  uint8_t* Spin = P;
  Put(&P, "48 ff 06 eb");
  Rel8To(&P, Spin);
  WriteWalk(Code + 0x100);
  struct Runner RS;
  fexmac_thread_create(C, &RS.T);
  uint64_t G[16] = {0};
  G[RSI] = A(Data);
  SetRegs(RS.T, A(Spin), A(Stacks) + 0x10000 - 64, G);
  pthread_create(&RS.P, NULL, RunThread, &RS);
  while (((volatile uint64_t*)Data)[0] < 100000) usleep(1000);
  fexmac_thread* W;
  fexmac_thread_create(C, &W);
  /* warm: W's walk once on page 2 with S running (no suspension) */
  memset(G, 0, sizeof(G));
  G[RDI] = A(Code + 2 * P16K); G[RSI] = A(Data + 0x100); G[R8] = 1; G[R9] = 5;
  SetRegs(W, A(Code + 0x100), A(Stacks) + 0x20000 - 64, G);
  uint64_t T0 = NowNs();
  fexmac_stop S0 = Run(W);
  uint64_t Warm = NowNs() - T0;
  SuspendedPort = pthread_mach_thread_np(RS.P);
  SuspendMs = Ms;
  thread_suspend(SuspendedPort);
  pthread_t Timer;
  pthread_create(&Timer, NULL, Resumer, NULL);
  T0 = NowNs();
  fexmac_stop S1 = {0};
  if (Where == 0) {
    memset(G, 0, sizeof(G));
    G[RDI] = A(Code + 3 * P16K); G[RSI] = A(Data + 0x100); G[R8] = 1; G[R9] = 5;
    SetRegs(W, A(Code + 0x100), A(Stacks) + 0x20000 - 64, G);
    S1 = Run(W);
  } else {
    fexmac_memory_changed(C, A(Code + 3 * P16K), P16K);
    fexmac_memory_changed_wait(C);
  }
  uint64_t Took = NowNs() - T0;
  pthread_join(Timer, NULL);
  fexmac_thread_request_stop(RS.T);
  pthread_join(RS.P, NULL);
  printf("warm walk %.3f ms (stop %s); with the spinner suspended %d ms: %s took %.3f ms (stop %s)\n", Warm / 1e6, StopName(S0.reason), Ms,
         Where ? "fexmac_memory_changed_wait" : "a code write", Took / 1e6, StopName(S1.reason));
  char Wt[160];
  snprintf(Wt, sizeof(Wt), "stall where=%d: blocked %.0f ms of a %d ms suspension", Where, Took / 1e6, Ms);
  /* PASS means "did not wait for the suspended thread" */
  return Verdict(Took < (uint64_t)Ms * 1000000ull / 2, Wt);
}

/* ---------------------------------------------------------------------------------
 * 6. checkedprot <mode>: with two guest threads, a guest loop on an RWX page (byte-checked
 * blocks) runs while the host makes the page inaccessible: mode 0 raw mprotect(NONE)
 * (unannounced), mode 1 fexmac_memory_limit(NONE) with an embedder handler that records
 * and lifts. x86: an instruction fetch fault (EXECUTE) at the loop's rip. */
static uint8_t* CPPage;
static fexmac_context* CPContext;
static _Atomic int CPFaults, CPRead, CPWrite, CPOther;
static void CPHandler(int Signal, siginfo_t* Info, void* Uc) {
  if (A(Info->si_addr) >= A(CPPage) && A(Info->si_addr) < A(CPPage) + P16K) {
    int Acc = fexmac_fault_access(Signal, Info, Uc);
    atomic_fetch_add(&CPFaults, 1);
    if (Acc == FEXMAC_ACCESS_READ) atomic_fetch_add(&CPRead, 1);
    else if (Acc == FEXMAC_ACCESS_WRITE) atomic_fetch_add(&CPWrite, 1);
    else atomic_fetch_add(&CPOther, 1);
    fexmac_memory_limit(CPContext, A(CPPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static int TestCheckedProt(int Mode) {
  if (Mode == 1) {
    struct sigaction Act;
    memset(&Act, 0, sizeof(Act));
    Act.sa_sigaction = CPHandler;
    Act.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &Act, NULL);
    sigaction(SIGBUS, &Act, NULL);
  }
  fexmac_context* C = NewContext();
  CPContext = C;
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  Map(C, Code, 2 * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 0x10000, 3);
  CPPage = Code + P16K;
  uint8_t* P = CPPage + 0x40;
  uint8_t* Loop = P;
  /* loop: inc qword [rsi]; nop x8; jmp loop */
  Put(&P, "48 ff 06 90 90 90 90 90 90 90 90 eb");
  Rel8To(&P, Loop);
  struct Runner R;
  fexmac_thread_create(C, &R.T);
  fexmac_thread* Second;
  fexmac_thread_create(C, &Second);
  uint64_t G[16] = {0};
  G[RSI] = A(Data);
  SetRegs(R.T, A(Loop), A(Stacks) + 0x10000 - 64, G);
  pthread_create(&R.P, NULL, RunThread, &R);
  while (((volatile uint64_t*)Data)[0] < 1000000) usleep(1000);
  if (Mode == 0) {
    mprotect(CPPage, P16K, PROT_NONE);
  } else {
    fexmac_memory_limit(C, A(CPPage), P16K, FEXMAC_PROT_NONE);
  }
  /* mode 1: the handler lifts; then stop the thread after a while */
  usleep(200000);
  if (Mode == 1) {
    fexmac_thread_request_stop(R.T);
  }
  pthread_join(R.P, NULL);
  fexmac_stop* S = &R.Stop;
  printf("stop %s at %#" PRIx64 " (loop %#" PRIx64 "), trap %u, access %u, fault_address %#" PRIx64 ", signal %d, reserved %u\n", StopName(S->reason),
         S->instruction_address, A(Loop), S->trap_number, S->access, S->fault_address, S->signal, S->reserved);
  printf("embedder handler: %d faults (read %d, write %d, other %d)\n", CPFaults, CPRead, CPWrite, CPOther);
  if (Mode == 0) {
    int Exact = S->reason == FEXMAC_STOP_GUEST_FAULT && S->trap_number == 14 && S->access == FEXMAC_ACCESS_EXECUTE;
    return Verdict(Exact, "checkedprot raw NONE: reported as an instruction fetch fault");
  }
  return Verdict(CPFaults == 0, "checkedprot limit NONE: the embedder saw no data access the guest did not make");
}

/* ---------------------------------------------------------------------------------
 * 7. livelock <mode> <churn>: the guest loads from registered RW memory the host refuses:
 * mode 0 a file mapping past its end (SIGBUS), mode 1 raw mprotect(NONE). churn 0 none,
 * 1 a host thread arms and lifts a limit on an UNRELATED page in a loop, 2 announces
 * changes (fexmac_memory_changed) of an unrelated page in a loop. The fault must be
 * reported (x86: the access faults); measured: time to the stop. */
static _Atomic int ChurnStop;
static fexmac_context* ChurnContext;
static uint8_t* ChurnPage;
static int ChurnMode;
static void* Churner(void* Arg) {
  (void)Arg;
  uint64_t N = 0;
  while (!atomic_load(&ChurnStop)) {
    if (ChurnMode == 3) {
      fexmac_memory_limit(ChurnContext, A(ChurnPage), 64 * P16K, FEXMAC_PROT_READ);
      fexmac_memory_limit(ChurnContext, A(ChurnPage), 64 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    } else if (ChurnMode == 1) {
      fexmac_memory_limit(ChurnContext, A(ChurnPage), P16K, FEXMAC_PROT_READ);
      fexmac_memory_limit(ChurnContext, A(ChurnPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    } else {
      fexmac_memory_changed(ChurnContext, A(ChurnPage), P16K);
      if ((++N & 1023) == 0) usleep(1);
    }
  }
  return NULL;
}
static void* Watchdog(void* Arg) {
  fexmac_thread* T = Arg;
  sleep(10);
  printf("watchdog: no stop after 10 s, requesting one\n");
  fflush(stdout);
  fexmac_thread_request_stop(T);
  return NULL;
}
static int TestLivelock(int Mode, int Churn) {
  fexmac_context* C = NewContext();
  ChurnContext = C;
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  ChurnPage = MapGuestMemory(P16K);
  { uint8_t* Q = Code; Put(&Q, "48 8b 07 f4"); }
  Map(C, Code, P16K, 5);
  Map(C, Stacks, 0x10000, 3);
  Map(C, ChurnPage, P16K, 3);
  uint8_t* Target;
  if (Mode == 0) {
    char Path[] = "/tmp/review2-eof-XXXXXX";
    int Fd = mkstemp(Path);
    unlink(Path);
    if (write(Fd, "x", 1) != 1) exit(3);
    Target = mmap(NULL, 2 * P16K, PROT_READ | PROT_WRITE, MAP_SHARED, Fd, 0);
    Map(C, Target, 2 * P16K, 3);
    Target += P16K; /* beyond the end of the file */
  } else {
    Target = MapGuestMemory(P16K);
    Map(C, Target, P16K, 3);
    mprotect(Target, P16K, PROT_NONE);
  }
  fexmac_thread* T;
  fexmac_thread_create(C, &T);
  uint64_t G[16] = {0};
  G[RDI] = A(Target);
  SetRegs(T, A(Code), A(Stacks) + 0x10000 - 64, G);
  ChurnMode = Churn;
  pthread_t Ch[8], Wd;
  int NCh = getenv("REV_CHURNERS") ? atoi(getenv("REV_CHURNERS")) : 1;
  for (int I = 0; Churn && I < NCh; ++I) pthread_create(&Ch[I], NULL, Churner, NULL);
  usleep(1000);
  pthread_create(&Wd, NULL, Watchdog, T);
  uint64_t T0 = NowNs();
  fexmac_stop S = Run(T);
  uint64_t Took = NowNs() - T0;
  atomic_store(&ChurnStop, 1);
  for (int I = 0; Churn && I < NCh; ++I) pthread_join(Ch[I], NULL);
  printf("stop %s, trap %u, signal %d, access %u, reserved %u after %.3f ms\n", StopName(S.reason), S.trap_number, S.signal, S.access, S.reserved,
         Took / 1e6);
  char W[128];
  snprintf(W, sizeof(W), "livelock mode=%d churn=%d: guest fault reported after %.1f ms", Mode, Churn, Took / 1e6);
  _exit(Verdict(S.reason == FEXMAC_STOP_GUEST_FAULT && Took < 1000000000ull, W));
}

/* ---------------------------------------------------------------------------------
 * 8. access <limit>: the embedder's handler records fexmac_fault_access for each
 * instruction class on a page limited to NONE (limit 0) or READ (limit 1). */
static uint8_t* AccPage;
static fexmac_context* AccContext;
static _Atomic int AccFaults, AccLast;
static _Atomic uint64_t AccAddr;
static void AccHandler(int Signal, siginfo_t* Info, void* Uc) {
  if (A(Info->si_addr) >= A(AccPage) && A(Info->si_addr) < A(AccPage) + P16K) {
    atomic_fetch_add(&AccFaults, 1);
    atomic_store(&AccLast, fexmac_fault_access(Signal, Info, Uc));
    atomic_store(&AccAddr, A(Info->si_addr));
    fexmac_memory_limit(AccContext, A(AccPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
struct AccCase {
  const char* Name;
  const char* Bytes;
  int Expect; /* 0 no fault, 1 read, 2 write; for limit READ, reads never fault.
                * Adopted with the documented limits of fexmac_fault_access (fexmac.h):
                * 3 read under NONE, write under READ (a non-atomic read-modify-write: its
                * load faults first); 4 a crossing access the library emulates that
                * writes, 5 one that reads (under READ only if it writes). Until the
                * round 5 gate these answered 0 (fexmac.h's limit (b)): the library hands
                * the fault on with si_addr set to the inaccessible page, which differs from
                * the alignment fault's FAR, and fexmac_fault_access took the signal for a
                * sent one; it now reads the decision made when the fault arrived. */
};
static int TestAccess(int Limit) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = AccHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, NULL);
  sigaction(SIGBUS, &Act, NULL);
  fexmac_context* C = NewContext();
  AccContext = C;
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Other = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  uint8_t* Before = MapGuestMemory(2 * P16K);
  AccPage = Before + P16K;
  Map(C, Other, P16K, 3);
  Map(C, Stacks, 0x10000, 3);
  Map(C, Before, 2 * P16K, 3);
  static const struct AccCase Cases[] = {
    {"load mov rax,[rdi]", "48 8b 07", 1},
    {"store mov [rdi],rax", "48 89 07", 2},
    {"rmw add [rdi],rax", "48 01 07", 3},
    {"cmpxchg [rdi],rcx failing", "48 0f b1 0f", 2},
    {"lock cmpxchg [rdi],rcx failing", "f0 48 0f b1 0f", 2},
    {"lock xadd [rdi],rax", "f0 48 0f c1 07", 2},
    {"xchg [rdi],rax", "48 87 07", 2},
    {"lock cmpxchg16b [rdi] failing", "f0 48 0f c7 0f", 2},
    {"rep movsb from page (rsi=page)", "48 87 f7 f3 a4 48 87 f7", 1},
    {"rep stosb to page", "f3 aa", 2},
    {"push rax (rsp in page)", "48 89 e3 48 89 fc 48 83 c4 40 50 48 89 dc", 2},
    {"movdqu [rdi],xmm0", "f3 0f 7f 07", 2},
    {"movhps [rdi],xmm0", "0f 17 07", 2},
    {"pextrb [rdi],xmm0,0", "66 0f 3a 14 07 00", 2},
    {"vmovdqu [rdi],ymm0", "c5 fe 7f 07", 2},
    {"maskmovdqu mask 0 (xmm1=0)", "66 0f ef c9 66 0f f7 c1", 0},
    {"vmaskmovps [rdi] mask 0", "c5 f4 57 c9 c4 e2 75 2e 07", 0},
    {"prefetcht0 [rdi]", "0f 18 0f", 0},
    {"clflush [rdi]", "0f ae 3f", 1},
    {"lock add [rdi+0x3ffc],rax crossing out of page (rdi=page)", "f0 48 01 87 fc 3f 00 00", 4},
    {"lock add [rdi+1],rax misaligned inside the page", "f0 48 01 47 01", 2},
    {"lock xadd [rdi+1],rax misaligned inside the page", "f0 48 0f c1 47 01", 2},
    {"mov rax,[rdi+0x3ffc] plain load crossing into page (rdi=before)", "48 8b 87 fc 3f 00 00", 5},
  };
  int Bad = 0;
  const size_t NCases = sizeof(Cases) / sizeof(Cases[0]);
  for (size_t I = 0; I < NCases; ++I) {
    uint8_t* P = Code + I * 0x100;
    Put(&P, Cases[I].Bytes);
    Put(&P, "f4");
  }
  Map(C, Code, P16K, 5);
  for (size_t I = 0; I < NCases; ++I) {
    memset(AccPage, 0x55, P16K);
    fexmac_thread* T;
    fexmac_thread_create(C, &T);
    uint64_t G[16] = {0};
    G[RDI] = A(AccPage) + 0x100; G[RSI] = A(Other); G[RCX] = 16; G[RAX] = 1;
    if (strstr(Cases[I].Name, "crossing")) G[RDI] = A(Before);
    if (strstr(Cases[I].Name, "into page")) G[RDI] = A(Before); /* access at page-4..page+4 */
    SetRegs(T, A(Code) + I * 0x100, A(Stacks) + 0x10000 - 64, G);
    atomic_store(&AccFaults, 0);
    atomic_store(&AccLast, -1);
    fexmac_memory_limit(C, A(AccPage), P16K, Limit == 0 ? FEXMAC_PROT_NONE : FEXMAC_PROT_READ);
    fexmac_stop S = Run(T);
    fexmac_memory_limit(C, A(AccPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    int Want = Cases[I].Expect;
    if (Limit == 1 && Want == 1) Want = 0;
    if (Want == 3) Want = Limit == 0 ? 1 : 2;
    if (Want == 4) Want = 2;               /* a write: faults under both limits */
    if (Want == 5) Want = Limit == 0 ? 1 : 0; /* a read: faults only under NONE */
    int Got = atomic_load(&AccFaults) == 0 ? 0 : atomic_load(&AccLast) == FEXMAC_ACCESS_READ ? 1 : atomic_load(&AccLast) == FEXMAC_ACCESS_WRITE ? 2 : 9;
    int Ok = S.reason == FEXMAC_STOP_HALT && Got == Want;
    Bad += !Ok;
    printf("%-58s stop %-11s faults %d access %d (want %s) %s\n", Cases[I].Name, StopName(S.reason), atomic_load(&AccFaults), atomic_load(&AccLast),
           Want == 0 ? "none" : Want == 1 ? "read" : Want == 2 ? "write" : "kind 0", Ok ? "ok" : "MISMATCH");
    fexmac_thread_destroy(T);
  }
  char W[64];
  snprintf(W, sizeof(W), "access limit=%s: %d mismatches", Limit ? "READ" : "NONE", Bad);
  return Verdict(Bad == 0, W);
}

/* ---------------------------------------------------------------------------------
 * 9. repwatch <pages> <variant> <rearm>: write-watch (limit READ) on every page of the
 * destination; the handler counts faults per page, lifts the page and re-arms (rearm 0:
 * nothing, 1: the previous page, 2: every other page). variant 0 rep movsb forward,
 * 1 rep movsb backward (std), 2 rep movsq forward, 3 rep stosb forward, 4 rep movsb
 * forward with the destination misaligned by 1 (crossing). Exact: one fault per page,
 * memory exact. */
static uint8_t* RWDst;
static uint64_t RWPages;
static int RWRearm;
static _Atomic int RWCount[512];
static fexmac_context* RWContext;
static void RWHandler(int Signal, siginfo_t* Info, void* Uc) {
  (void)Uc;
  uint64_t Ad = A(Info->si_addr);
  if (Ad >= A(RWDst) && Ad < A(RWDst) + RWPages * P16K) {
    uint64_t Pg = (Ad - A(RWDst)) / P16K;
    atomic_fetch_add(&RWCount[Pg], 1);
    fexmac_memory_limit(RWContext, A(RWDst) + Pg * P16K, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    if (RWRearm == 1 && Pg > 0) fexmac_memory_limit(RWContext, A(RWDst) + (Pg - 1) * P16K, P16K, FEXMAC_PROT_READ);
    if (RWRearm == 1 && Pg + 1 < RWPages) fexmac_memory_limit(RWContext, A(RWDst) + (Pg + 1) * P16K, P16K, FEXMAC_PROT_READ);
    if (RWRearm == 2) {
      for (uint64_t Q = 0; Q < RWPages; ++Q) {
        if (Q != Pg) fexmac_memory_limit(RWContext, A(RWDst) + Q * P16K, P16K, FEXMAC_PROT_READ);
      }
    }
    return;
  }
  signal(Signal, SIG_DFL);
}
static int TestRepWatch(uint64_t Pages, int Variant, int Rearm) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = RWHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, NULL);
  sigaction(SIGBUS, &Act, NULL);
  fexmac_context* C = NewContext();
  RWContext = C;
  RWPages = Pages;
  RWRearm = Rearm;
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Src = MapGuestMemory(Pages * P16K + P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  RWDst = MapGuestMemory(Pages * P16K + P16K);
  Map(C, Src, Pages * P16K + P16K, 3);
  Map(C, Stacks, 0x10000, 3);
  Map(C, RWDst, Pages * P16K + P16K, 3);
  for (uint64_t I = 0; I < Pages * P16K; ++I) Src[I] = (uint8_t)(I * 7 + 3);
  memset(RWDst, 0, Pages * P16K + P16K);
  uint8_t* P = Code;
  uint64_t Len = Pages * P16K;
  uint64_t G[16] = {0};
  G[RSI] = A(Src); G[RDI] = A(RWDst); G[RCX] = Len; G[RAX] = 0x5A;
  switch (Variant) {
  case 0: Put(&P, "f3 a4 f4"); break;
  case 1: Put(&P, "fd f3 a4 fc f4"); G[RSI] = A(Src) + Len - 1; G[RDI] = A(RWDst) + Len - 1; break;
  case 2: Put(&P, "f3 48 a5 f4"); G[RCX] = Len / 8; break;
  case 3: Put(&P, "f3 aa f4"); break;
  default: Put(&P, "f3 a4 f4"); G[RDI] = A(RWDst) + 1; G[RCX] = Len - 1; break;
  }
  Map(C, Code, P16K, 5);
  fexmac_thread* T;
  fexmac_thread_create(C, &T);
  SetRegs(T, A(Code), A(Stacks) + 0x10000 - 64, G);
  fexmac_memory_limit(C, A(RWDst), Pages * P16K, FEXMAC_PROT_READ);
  fexmac_stop S = Run(T);
  fexmac_memory_limit(C, A(RWDst), Pages * P16K + P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  int Exact = 1, Missing = 0, Extra = 0;
  for (uint64_t Pg = 0; Pg < Pages; ++Pg) {
    if (RWCount[Pg] == 0) ++Missing;
    if (RWCount[Pg] > 1) Extra += RWCount[Pg] - 1;
  }
  Exact = Missing == 0 && Extra == 0;
  int MemOk = 1;
  for (uint64_t I = 0; I < Len; ++I) {
    uint8_t Want = Variant == 3 ? 0x5A : Src[I];
    uint64_t At = Variant == 4 ? I + 1 : I;
    if (Variant == 4 && I == Len - 1) break;
    if (RWDst[At] != Want) { MemOk = 0; printf("memory differs at %#" PRIx64 "\n", At); break; }
  }
  printf("stop %s; pages %" PRIu64 ", pages without a fault %d, extra faults %d, memory %s\n", StopName(S.reason), Pages, Missing, Extra,
         MemOk ? "exact" : "WRONG");
  char W[128];
  snprintf(W, sizeof(W), "repwatch pages=%" PRIu64 " variant=%d rearm=%d", Pages, Variant, Rearm);
  return Verdict(S.reason == FEXMAC_STOP_HALT && Exact && MemOk, W);
}

#endif
#ifndef BASE

/* ---------------------------------------------------------------------------------
 * 5b. stall2 <ms>: thread S alone translates and runs a function on RWX page X (write
 * protected for code, one thread), then spins. S is suspended (thread_suspend); a second
 * guest thread W is created (X moves to byte checks; S cannot pass its safe point) and
 * stores to X (the first code write after the move waits for S). */
static int TestStall2(int Ms) {
  fexmac_context* C = NewContext();
  uint8_t* Code = MapGuestMemory(4 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  Map(C, Code, 4 * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 2 * 0x10000, 3);
  uint8_t* X = Code + 2 * P16K;
  X[0] = 0xB8; memset(X + 1, 0, 4); X[5] = 0xC3;
  /* S: call X (translate X, protect page), then spin: call rdi; loop: inc qword [rsi]; jmp loop */
  uint8_t* P = Code;
  uint8_t* SEntry = P;
  Put(&P, "ff d7");
  uint8_t* Spin = P;
  Put(&P, "48 ff 06 eb");
  Rel8To(&P, Spin);
  /* W: mov dword [rdi+1], 7 ; hlt */
  uint8_t* WEntry = Code + 0x200;
  P = WEntry;
  Put(&P, "c7 47 01 07 00 00 00 f4");
  struct Runner RS;
  fexmac_thread_create(C, &RS.T);
  uint64_t G[16] = {0};
  G[RSI] = A(Data); G[RDI] = A(X);
  SetRegs(RS.T, A(SEntry), A(Stacks) + 0x10000 - 64, G);
  pthread_create(&RS.P, NULL, RunThread, &RS);
  while (((volatile uint64_t*)Data)[0] < 100000) usleep(1000);
  SuspendedPort = pthread_mach_thread_np(RS.P);
  SuspendMs = Ms;
  thread_suspend(SuspendedPort);
  pthread_t Timer;
  pthread_create(&Timer, NULL, Resumer, NULL);
  uint64_t T0 = NowNs();
  fexmac_thread* W;
  fexmac_thread_create(C, &W);
  uint64_t TCreate = NowNs() - T0;
  memset(G, 0, sizeof(G));
  G[RDI] = A(X);
  SetRegs(W, A(WEntry), A(Stacks) + 0x20000 - 64, G);
  fexmac_stop S1 = Run(W);
  uint64_t Took = NowNs() - T0;
  pthread_join(Timer, NULL);
  fexmac_thread_request_stop(RS.T);
  pthread_join(RS.P, NULL);
  printf("second thread created in %.3f ms; its store to X with the first thread suspended %d ms took %.3f ms (stop %s); code writes %" PRIu64 "\n",
         TCreate / 1e6, Ms, Took / 1e6, StopName(S1.reason), fexmac_memory_code_write_count(C));
  char W2[128];
  snprintf(W2, sizeof(W2), "stall2: a guest store waited %.0f ms of a %d ms suspension of another thread", Took / 1e6, Ms);
  return Verdict(Took < (uint64_t)Ms * 1000000ull / 2, W2);
}

/* ---------------------------------------------------------------------------------
 * 12. foreign: a limited page is unregistered (fexmac_memory_unmap) and unmapped; other
 * memory (not the embedder's guest memory: "another library") is mapped there RW; then a
 * change of a range covering it is announced and processed. Is the foreign memory still
 * writable? */
static int TestForeign(void) {
  fexmac_context* C = NewContext();
  uint8_t* Code = MapGuestMemory(P16K);
  { uint8_t* Q = Code; Put(&Q, "f4"); }
  uint8_t* Stacks = MapGuestMemory(0x10000);
  uint8_t* Page = MapGuestMemory(P16K);
  Map(C, Code, P16K, 5);
  Map(C, Stacks, 0x10000, 3);
  Map(C, Page, P16K, 3);
  fexmac_result L = fexmac_memory_limit(C, A(Page), P16K, FEXMAC_PROT_READ);
  fexmac_result U = fexmac_memory_unmap(C, A(Page), P16K);
  munmap(Page, P16K);
  void* Other = mmap(Page, P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  fexmac_thread* T;
  fexmac_thread_create(C, &T);
  fexmac_result N = fexmac_memory_changed(C, A(Code), 0x100000000ull); /* a broad announcement */
  N = fexmac_memory_changed(C, A(Page), P16K);
  fexmac_result Wt = fexmac_memory_changed_wait(C);
  mach_vm_address_t R = A(Page);
  mach_vm_size_t Sz = 0;
  vm_region_basic_info_data_64_t Info;
  mach_msg_type_number_t Count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t Obj = MACH_PORT_NULL;
  mach_vm_region(mach_task_self(), &R, &Sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Info, &Count, &Obj);
  printf("limit %s, unmap %s, foreign map %s, changed %s, wait %s; foreign page protection now %d (3 = RW)\n", fexmac_result_string(L),
         fexmac_result_string(U), Other == Page ? "at the address" : "elsewhere", fexmac_result_string(N), fexmac_result_string(Wt), Info.protection & 3);
  /* also: a new limit call on it now */
  fexmac_result L2 = fexmac_memory_limit(C, A(Page), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  printf("lift on the now-unregistered page: %s\n", fexmac_result_string(L2));
  return Verdict((Info.protection & 3) == 3, "foreign: memory the library no longer has registered keeps its own protection");
}

/* ---------------------------------------------------------------------------------
 * 13. forkstress <n>: a host thread arms and lifts a limit in a loop (async-signal-safe
 * calls, "any thread at any time") while the main thread forks n times with
 * fexmac_before_fork/_after_fork; each child sets a limit on the churned page and exits.
 * A child that does not exit within 2 s counts as hung (killed). */
#include <sys/wait.h>
static int TestForkStress(int Times) {
  fexmac_context* C = NewContext();
  ChurnContext = C;
  ChurnPage = MapGuestMemory(64 * P16K);
  Map(C, ChurnPage, 64 * P16K, 3);
  ChurnMode = 3;
  pthread_t Ch;
  atomic_store(&ChurnStop, 0);
  pthread_create(&Ch, NULL, Churner, NULL);
  int Hung = 0, Bad = 0;
  for (int I = 0; I < Times; ++I) {
    fexmac_before_fork(C);
    pid_t Pid = fork();
    if (Pid == 0) {
      fexmac_after_fork(C, 1);
      fexmac_result R = fexmac_memory_limit(C, A(ChurnPage), 64 * P16K, FEXMAC_PROT_READ);
      fexmac_result R2 = fexmac_memory_limit(C, A(ChurnPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      _exit(R == FEXMAC_OK && R2 == FEXMAC_OK ? 0 : 7);
    }
    fexmac_after_fork(C, 0);
    int Status = 0;
    uint64_t T0 = NowNs();
    pid_t Got = 0;
    while ((Got = waitpid(Pid, &Status, WNOHANG)) == 0 && NowNs() - T0 < 2000000000ull) usleep(1000);
    if (Got == 0) {
      ++Hung;
      kill(Pid, SIGKILL);
      waitpid(Pid, &Status, 0);
    } else if (!WIFEXITED(Status) || WEXITSTATUS(Status) != 0) {
      ++Bad;
    }
  }
  atomic_store(&ChurnStop, 1);
  pthread_join(Ch, NULL);
  printf("forks %d, children hung %d, children failed %d\n", Times, Hung, Bad);
  return Verdict(Hung == 0 && Bad == 0, "forkstress");
}

/* ---------------------------------------------------------------------------------
 * 14. nested <mode>: one guest thread; outer code `call H; X: mov eax, imm32; hlt` was
 * run once (imm 111 translated). On the second run the host function at H rewrites X's
 * imm to 222 (raw mprotect RW + write) and announces it, and makes a nested guest call
 * (a loop, ret). mode 0: announce, nested call, wait; 1: announce, wait, nested call;
 * 2: nested call, announce, wait; 3: announce only (no wait), nested call; 4: announce
 * from INSIDE the nested guest (its syscall callback), wait in the host function.
 * x86 after the return: eax 222. */
static uint8_t* NX;
static uint8_t* NPage;
static fexmac_context* NContext;
static int NMode, NArmed;
static uint64_t NNested;
static void NRewrite(void) {
  mprotect(NPage, P16K, PROT_READ | PROT_WRITE);
  uint32_t V = 222;
  memcpy(NX + 1, &V, 4);
  if (NMode != 5) fexmac_memory_changed(NContext, A(NPage), P16K);
}
static fexmac_syscall_action NSyscall(fexmac_thread* T, void* U) {
  (void)T; (void)U;
  if (NArmed && NMode == 4) NRewrite();
  return FEXMAC_SYSCALL_RESUME;
}
static fexmac_host_call_action NHost(fexmac_thread* T, fexmac_host_call* Call, void* U) {
  (void)Call; (void)U;
  if (!NArmed) return FEXMAC_HOST_CALL_RETURN;
  if (NMode == 0 || NMode == 1 || NMode == 3 || NMode == 5) NRewrite();
  if (NMode == 1) fexmac_memory_changed_wait(NContext);
  fexmac_guest_call GC;
  fexmac_guest_call_init(&GC);
  GC.function = NNested;
  fexmac_stop St;
  fexmac_stop_init(&St);
  fexmac_result R = fexmac_thread_call(T, &GC, &St);
  if (R != FEXMAC_OK || St.reason != FEXMAC_STOP_RETURNED) printf("nested call: %s, stop %s\n", fexmac_result_string(R), StopName(St.reason));
  if (NMode == 2) NRewrite();
  if (NMode == 0 || NMode == 2 || NMode == 4) fexmac_memory_changed_wait(NContext);
  return FEXMAC_HOST_CALL_RETURN;
}
static int TestNested(int Mode) {
  NMode = Mode;
  fexmac_install_fault_handlers();
  fexmac_context* C = CreateContextWithOptions(NULL, 0, NSyscall, NULL);
  NContext = C;
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  NPage = Code + P16K;
  uint8_t* H = Code + 0x100;
  uint8_t* P = NPage;
  uint8_t* Outer = P;
  Put(&P, "e8"); Rel32To(&P, H);
  NX = P;
  Put(&P, "b8 6f 00 00 00 f4"); /* mov eax, 111; hlt */
  P = NPage + 0x200;
  NNested = A(P);
  /* nested: mov ecx,1000; loop: dec ecx; jnz loop; [syscall]; ret */
  Put(&P, "b9 e8 03 00 00 ff c9 75 fc");
  if (Mode == 4) Put(&P, "0f 05");
  Put(&P, "c3");
  Map(C, Code, 2 * P16K, 7);
  Map(C, Stacks, 0x10000, 3);
  fexmac_host_call_add(C, A(H), NHost, NULL);
  fexmac_thread* T;
  fexmac_thread_create(C, &T);
  SetRegs(T, A(Outer), A(Stacks) + 0x10000 - 64, NULL);
  fexmac_stop S0 = Run(T);
  fexmac_x86_state St0 = GetState(T);
  NArmed = 1;
  SetRegs(T, A(Outer), A(Stacks) + 0x10000 - 64, NULL);
  fexmac_stop S1 = Run(T);
  fexmac_x86_state St1 = GetState(T);
  printf("first run: stop %s eax %" PRIu64 "; second run: stop %s eax %" PRIu64 " (x86: 222)\n", StopName(S0.reason), St0.gpr[RAX] & 0xffffffff,
         StopName(S1.reason), St1.gpr[RAX] & 0xffffffff);
  char W[96];
  snprintf(W, sizeof(W), "nested mode=%d: eax %" PRIu64, Mode, St1.gpr[RAX] & 0xffffffff);
  return Verdict(S1.reason == FEXMAC_STOP_HALT && (St1.gpr[RAX] & 0xffffffff) == 222, W);
}
#endif
/* ---------------------------------------------------------------------------------
 * 11. linkrace <rounds>: NOTHING registered (no write protection); thread A loops calling
 * Y (`mov eax, imm32; ret`, on its own page). The host rewrites Y's imm and calls
 * fexmac_invalidate on it in bursts; after each burst's final write + invalidate it
 * publishes the final value in a flag; A counts iterations, after it saw the flag, whose
 * eax is not the flag's value. A link to a block discarded between ExitFunctionLink's two
 * lock sections keeps A on old code until Y is invalidated again.
 * A: loop: call Y; mov ecx,[rdx]; test ecx,ecx; je loop; inc qword [rsi+16]; cmp eax,ecx;
 *    je loop; inc qword [rsi+8]; jmp loop */
static int TestLinkRace(int Rounds) {
  fexmac_context* C = NewContext();
  uint8_t* Code = MapGuestMemory(3 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  uint8_t* Y = Code + 2 * P16K;
  Y[0] = 0xB8; memset(Y + 1, 0, 4); Y[5] = 0xC3;
  uint8_t* P = Code;
  uint8_t* Loop = P;
  Put(&P, "e8"); Rel32To(&P, Y);
  Put(&P, "8b 0a 85 c9 74"); Rel8To(&P, Loop);
  Put(&P, "48 ff 46 10 39 c8 74"); Rel8To(&P, Loop);
  Put(&P, "48 ff 46 08 eb"); Rel8To(&P, Loop);
  struct Runner R;
  fexmac_thread_create(C, &R.T);
  uint64_t G[16] = {0};
  G[RSI] = A(Data); G[RDX] = A(Data + 0x100);
  SetRegs(R.T, A(Loop), A(Stacks) + 0x10000 - 64, G);
  pthread_create(&R.P, NULL, RunThread, &R);
  volatile uint32_t* Flag = (volatile uint32_t*)(Data + 0x100);
  volatile uint64_t* After = (volatile uint64_t*)(Data + 16);
  volatile uint64_t* Stale = (volatile uint64_t*)(Data + 8);
  uint32_t Value = 0;
  int StuckRounds = 0;
  for (int Round = 0; Round < Rounds; ++Round) {
    *Flag = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (int I = 0; I < 50; ++I) {
      ++Value;
      memcpy(Y + 1, &Value, 4);
      fexmac_invalidate(C, A(Y), 6);
      if (I & 1) usleep(1);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *Flag = Value;
    uint64_t A0 = *After, S0 = *Stale;
    usleep(3000);
    uint64_t A1 = *After, S1 = *Stale;
    /* stale for most of 3 ms after the final invalidation: stuck on a discarded block */
    if (A1 - A0 > 100 && (S1 - S0) * 2 > (A1 - A0)) {
      ++StuckRounds;
      printf("round %d: %" PRIu64 " of %" PRIu64 " iterations after the final invalidation ran old code\n", Round, S1 - S0, A1 - A0);
    }
  }
  fexmac_thread_request_stop(R.T);
  pthread_join(R.P, NULL);
  printf("rounds %d, stuck rounds %d, total after-flag iterations %" PRIu64 ", stale %" PRIu64 "\n", Rounds, StuckRounds, *After, *Stale);
  char W[96];
  snprintf(W, sizeof(W), "linkrace: %d of %d rounds stuck on old code", StuckRounds, Rounds);
  return Verdict(StuckRounds == 0, W);
}

/* The standing set: name, arguments, extra environment, seconds allowed. */
static const struct {
  const char* Args;
  const char* Env;
  unsigned Seconds;
} Standing[] = {
  {"jit 1 2 20000", NULL, 120},        {"jit 2 0 20000", NULL, 120},          {"jit 2 1 20000", NULL, 120},
  {"jit 8 3 5000", NULL, 300},         {"jit 2 2 20000", "REV_EXTRA=1", 120}, {"jit 4 2 5000", "REV_OPT=MULTIBLOCK=1", 300},
  {"jit 4 2 5000", "REV_OPT=SMCCHECKS=full", 300},
  {"sameblock 4 20000", NULL, 120},    {"cross 20000 0", NULL, 120},          {"transition 256 50 1", NULL, 300},
  {"transition 256 50 2", NULL, 300},  {"transition 256 50 0", NULL, 300},    {"linkrace 100", NULL, 300},
  {"foreign", NULL, 60},               {"livelock 0 1", "REV_CHURNERS=4", 60}, {"livelock 1 1", "REV_CHURNERS=4", 60},
  {"livelock 0 2", NULL, 60},          {"checkedprot 1", NULL, 60},           {"forkstress 50", NULL, 300},
  {"nested 0", NULL, 60},              {"nested 2", NULL, 60},                {"nested 4", NULL, 60},
  {"repwatch 32 0 1", NULL, 120},      {"repwatch 32 3 2", NULL, 120},      {"access 0", NULL, 120},
  {"access 1", NULL, 120},
};

static int RunStanding(const char* Self) {
  int Failed = 0;
  const int Count = (int)(sizeof(Standing) / sizeof(Standing[0]));
  for (int I = 0; I < Count; ++I) {
    char Command[1024];
    snprintf(Command, sizeof(Command), "%s %s perl -e 'alarm %u; exec {$ARGV[0]} @ARGV' '%s' %s 2>&1", Standing[I].Env ? "env" : "",
             Standing[I].Env ? Standing[I].Env : "", Standing[I].Seconds, Self, Standing[I].Args);
    printf("%s%s%s\n", Standing[I].Env ? Standing[I].Env : "", Standing[I].Env ? " " : "", Standing[I].Args);
    FILE* Out = popen(Command, "r");
    char Line[2048];
    int Passed = 0;
    while (Out && fgets(Line, sizeof(Line), Out)) {
      printf("  %s", Line);
      if (!strncmp(Line, "RESULT: PASS", 12)) Passed = 1;
    }
    const int Status = Out ? pclose(Out) : -1;
    if (!Passed || Status != 0) {
      printf("  FAIL: %s (status %d)\n", Standing[I].Args, Status);
      ++Failed;
    } else {
      printf("  ok  : %s\n", Standing[I].Args);
    }
  }
  printf("%s: %d subtests, %d failed\n", Failed ? "FAIL" : "PASS", Count, Failed);
  return Failed ? 1 : 0;
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc < 2) return RunStanding(argv[0]);
  const char* N = argv[1];
#define ARG(i, d) (argc > (i) ? strtoull(argv[i], NULL, 0) : (d))
  if (!strcmp(N, "jit")) return TestJit((int)ARG(2, 2), (int)ARG(3, 0), ARG(4, 20000));
  if (!strcmp(N, "sameblock")) return TestSameBlock((int)ARG(2, 1), ARG(3, 20000));
  if (!strcmp(N, "cross")) return TestCross((uint32_t)ARG(2, 20000), (int)ARG(3, 0));
  if (!strcmp(N, "transition")) return TestTransition(ARG(2, 512), (uint32_t)ARG(3, 100), (int)ARG(4, 1));
#ifndef BASE
  if (!strcmp(N, "stall")) return TestStall((int)ARG(2, 2000), (int)ARG(3, 0));
  if (!strcmp(N, "checkedprot")) return TestCheckedProt((int)ARG(2, 0));
  if (!strcmp(N, "stall2")) return TestStall2((int)ARG(2, 2000));
  if (!strcmp(N, "nested")) return TestNested((int)ARG(2, 0));
  if (!strcmp(N, "foreign")) return TestForeign();
  if (!strcmp(N, "forkstress")) return TestForkStress((int)ARG(2, 200));
  if (!strcmp(N, "livelock")) return TestLivelock((int)ARG(2, 0), (int)ARG(3, 1));
  if (!strcmp(N, "access")) return TestAccess((int)ARG(2, 0));
  if (!strcmp(N, "repwatch")) return TestRepWatch(ARG(2, 32), (int)ARG(3, 0), (int)ARG(4, 1));
#endif
  if (!strcmp(N, "linkrace")) return TestLinkRace((int)ARG(2, 200));
  fprintf(stderr, "unknown test %s\n", N);
  return 2;
}
