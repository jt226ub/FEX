/* SPDX-License-Identifier: MIT */
/* fexmac 2.4: the fourth independent review's probes of round 5, item 1b (written by the
 * reviewer, adopted; names and arguments are the review's). Without arguments a standing set
 * runs, each case in its own process.
 * `<name> [args]`; prints facts and "RESULT: PASS|FAIL <what>". Options for every context
 * from REV_OPT ("NAME=VALUE,..."). */
#include "TestSupport.h"

#include <inttypes.h>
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
#if FEXMAC_VERSION_MINOR < 4
#define fexmac_memory_limit(...) ((void)0)
#endif

static void Put(uint8_t** P, const char* Hex) {
  while (*Hex) {
    while (*Hex == ' ') ++Hex;
    if (!*Hex) break;
    *(*P)++ = (uint8_t)strtoul(Hex, (char**)&Hex, 16);
  }
}
static void Put32(uint8_t** P, uint32_t V) { memcpy(*P, &V, 4); *P += 4; }
static uint64_t A(const void* P) { return (uint64_t)(uintptr_t)P; }
static void MovImm(uint8_t** P, int Reg, uint64_t V) {
  *(*P)++ = (uint8_t)(Reg >= 8 ? 0x49 : 0x48);
  *(*P)++ = (uint8_t)(0xB8 + (Reg & 7));
  memcpy(*P, &V, 8);
  *P += 8;
}
static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

static fexmac_option Opts[16];
static char OptBuf[512];
static size_t OptCount;
static fexmac_context* NewContext(fexmac_syscall_fn Fn, void* User) {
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
  return CreateContextWithOptions(OptCount ? Opts : NULL, OptCount, Fn, User);
}
static const char* Reason(int R) {
  switch (R) {
  case FEXMAC_STOP_HALT: return "HALT";
  case FEXMAC_STOP_GUEST_FAULT: return "GUEST_FAULT";
  case FEXMAC_STOP_SYSCALL: return "SYSCALL";
  case FEXMAC_STOP_REQUESTED: return "REQUESTED";
  default: return "other";
  }
}
static void PrintStop(const char* What, const fexmac_stop* S) {
  printf("  %s: %s rip 0x%llx fault 0x%llx access %u sig %d reserved %u\n", What, Reason(S->reason), (unsigned long long)S->instruction_address,
         (unsigned long long)S->fault_address, S->access, S->signal, S->reserved);
}

struct Runner {
  fexmac_thread* Thread;
  fexmac_stop Stop;
  pthread_t Host;
  _Atomic int Done;
};
static void* RunThread(void* Arg) {
  struct Runner* R = Arg;
  R->Stop = Run(R->Thread);
  atomic_store(&R->Done, 1);
  return NULL;
}

/* ---- dead <mode>: a registration change from a guest thread's system call callback that
 * holds an embedder lock, while another guest thread is inside the embedder's fault
 * handler for a write-watch and needs that lock. mode 0 fexmac_memory_protect of the
 * caller's own (translated, guest-writable) code page; 1 fexmac_memory_map of it; 2
 * fexmac_memory_write_begin/_end on it; 3 protect of a data page (no code: control).
 * Added in the fifth pass: 4 and 5 are 0 and 2 with the blocked thread's own code on the SAME
 * host page as the caller's (so it is parked inside a translation of the page being changed);
 * 6: no embedder lock at all: thread A STORES INTO ITS OWN CODE (a guest code write) while
 * thread B is in the embedder's handler, which waits for A's next system call;
 * 7 (run with REV_OPT=TSODEFERRED=1): ONE guest thread, in the embedder's handler waiting
 * for the lock, while a host thread that holds the lock calls
 * fexmac_context_mark_memory_shared (the ordering switch, which waits for every thread
 * inside translated code). */
static pthread_mutex_t EmbedderLock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *DCode, *DWatch, *DData;
static fexmac_context* DContext;
static _Atomic int DInHandler, DHandlerDone, DMode, DASyscall, DSawProgress;
static struct sigaction DPrevious[2];
static void DHandler(int Signal, siginfo_t* Info, void* Uc) {
  if ((uint8_t*)Info->si_addr >= DWatch && (uint8_t*)Info->si_addr < DWatch + P16K) {
    atomic_store(&DInHandler, 1);
    if (atomic_load(&DMode) == 6) {
      ((volatile uint64_t*)DData)[1] = 1; /* A: store into your code now, then make a system call */
      const uint64_t T0 = NowNs();
      while (!atomic_load(&DASyscall) && NowNs() - T0 < 3000000000ull) {
        usleep(100);
      }
      atomic_store(&DSawProgress, atomic_load(&DASyscall));
    }
    pthread_mutex_lock(&EmbedderLock); /* the embedder's own bookkeeping (dirty-page set) */
    fexmac_memory_limit(DContext, A(DWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    pthread_mutex_unlock(&EmbedderLock);
    atomic_store(&DHandlerDone, 1);
    return;
  }
  struct sigaction* Previous = &DPrevious[Signal == SIGBUS];
  if (Previous->sa_flags & SA_SIGINFO) {
    Previous->sa_sigaction(Signal, Info, Uc);
  } else {
    signal(Signal, SIG_DFL);
  }
}
static fexmac_result DResult = -100;
static uint64_t DCallNs;
static fexmac_syscall_action DSyscall(fexmac_thread* Thread, void* User) {
  (void)Thread;
  (void)User;
  if (atomic_load(&DMode) == 6) {
    atomic_store(&DASyscall, 1);
    DResult = FEXMAC_OK;
    return FEXMAC_SYSCALL_RESUME;
  }
  pthread_mutex_lock(&EmbedderLock); /* a guest mprotect/read emulated under the embedder's VM lock */
  ((volatile uint64_t*)DData)[0] = 1; /* B: store to the watched page now */
  const uint64_t T0 = NowNs();
  while (!atomic_load(&DInHandler) && NowNs() - T0 < 2000000000ull) {
    usleep(100);
  }
  usleep(20000); /* B is blocked on the lock inside its handler */
  const uint64_t T1 = NowNs();
  switch (atomic_load(&DMode)) {
  case 4:
  case 0: DResult = fexmac_memory_protect(DContext, A(DCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC); break;
  case 1: DResult = fexmac_memory_map(DContext, A(DCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC); break;
  case 5:
  case 2:
    DResult = fexmac_memory_write_begin(DContext, A(DCode) + 0x3000, 16);
    if (DResult == FEXMAC_OK) {
      memset(DCode + 0x3000, 0x90, 16);
      fexmac_memory_write_end(DContext, A(DCode) + 0x3000, 16);
    }
    break;
  default: DResult = fexmac_memory_protect(DContext, A(DData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE); break;
  }
  DCallNs = NowNs() - T1;
  pthread_mutex_unlock(&EmbedderLock);
  return FEXMAC_SYSCALL_RESUME;
}
static int TestDead(int Mode) {
  atomic_store(&DMode, Mode);
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = DHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &DPrevious[0]);
  sigaction(SIGBUS, &Action, &DPrevious[1]);
  DCode = MapGuestMemory(P16K);
  const int SamePage = Mode == 4 || Mode == 5;
  uint8_t* BCode = SamePage ? DCode + 0x1000 : MapGuestMemory(P16K);
  DWatch = MapGuestMemory(P16K);
  DData = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  /* A (on the RWX page): syscall; hlt */
  uint8_t* P = DCode;
  if (Mode == 6) {
    /* mov rsi, data; spin: cmp qword [rsi+8],0; je spin; mov byte [rip+0x100], 0x90 */
    MovImm(&P, RSI, A(DData));
    Put(&P, "48 83 7e 08 00 74 f9 c6 05 00 01 00 00 90");
  }
  Put(&P, "b8 01 00 00 00 0f 05 f4");
  /* B (R+X): mov rsi, data; mov rdx, watch; spin: cmp qword [rsi],0; je spin; mov qword [rdx],1; hlt */
  P = BCode;
  MovImm(&P, RSI, A(DData));
  MovImm(&P, RDX, A(DWatch));
  Put(&P, "48 83 3e 00 74 fa 48 c7 02 01 00 00 00 f4");
  fexmac_install_fault_handlers();
  DContext = NewContext(DSyscall, NULL);
  fexmac_memory_map(DContext, A(DCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  if (!SamePage) {
    fexmac_memory_map(DContext, A(BCode), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  }
  fexmac_memory_map(DContext, A(DWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(DContext, A(DData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(DContext, A(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_limit(DContext, A(DWatch), P16K, FEXMAC_PROT_READ);
  static struct Runner RA, RB;
  if (Mode != 7) {
    RA.Thread = CreateThreadAt(DContext, A(DCode), A(Stack) + 0x8000);
  }
  RB.Thread = CreateThreadAt(DContext, A(BCode), A(Stack) + 0x18000);
  pthread_create(&RB.Host, NULL, RunThread, &RB);
  usleep(20000);
  if (Mode == 7) {
    pthread_mutex_lock(&EmbedderLock);
    ((volatile uint64_t*)DData)[0] = 1;
    const uint64_t T0 = NowNs();
    while (!atomic_load(&DInHandler) && NowNs() - T0 < 2000000000ull) {
      usleep(100);
    }
    usleep(20000);
    const uint64_t T1 = NowNs();
    alarm(5); /* a deadlock here is in this thread: ended by the alarm */
    DResult = fexmac_context_mark_memory_shared(DContext);
    alarm(0);
    DCallNs = NowNs() - T1;
    pthread_mutex_unlock(&EmbedderLock);
    atomic_store(&RA.Done, 1);
    RA.Stop.reason = FEXMAC_STOP_HALT;
  } else {
  if (Mode == 6) {
    ((volatile uint64_t*)DData)[0] = 1; /* B: store to the watched page now */
  }
  pthread_create(&RA.Host, NULL, RunThread, &RA);
  }
  const uint64_t T0 = NowNs();
  while (!(atomic_load(&RA.Done) && atomic_load(&RB.Done)) && NowNs() - T0 < 5000000000ull) {
    usleep(1000);
  }
  const int Finished = atomic_load(&RA.Done) && atomic_load(&RB.Done);
  printf("  mode %d: in handler %d, handler done %d, A done %d, B done %d; call result %d, call took %.3f ms\n", Mode, atomic_load(&DInHandler),
         atomic_load(&DHandlerDone), atomic_load(&RA.Done), atomic_load(&RB.Done), (int)DResult, DCallNs / 1e6);
  if (!Finished) {
    printf("RESULT: FAIL dead %d: deadlock (a call or a guest code write waits for a thread blocked in the embedder's fault handler on a lock the caller holds)\n", Mode);
    fflush(stdout);
    _exit(1);
  }
  PrintStop("A", &RA.Stop);
  PrintStop("B", &RB.Stop);
  int Ok = RA.Stop.reason == FEXMAC_STOP_HALT && RB.Stop.reason == FEXMAC_STOP_HALT && DResult == FEXMAC_OK;
  if (Mode == 6) {
    printf("  the handler saw A's system call: %d; code writes %llu\n", atomic_load(&DSawProgress), (unsigned long long)fexmac_memory_code_write_count(DContext));
    Ok = Ok && atomic_load(&DSawProgress) && fexmac_memory_code_write_count(DContext) >= 1;
  }
  printf("RESULT: %s dead %d\n", Ok ? "PASS" : "FAIL", Mode);
  return Ok ? 0 : 1;
}

/* ---- farentry <kind> <count>: library DEFAULT options (unless REV_OPT): a long block,
 * then a call whose return is an entry far into the block, then a fault. kind 0: mov rax,
 * rbx; mov edx,1; div rcx (3 instructions); 1: rep movsq with rcx 0 (1); 2: pcmpestri
 * xmm0, xmm1, 0 (1); 3: cvtsd2si + sqrtsd (2); 4: movdqu xmm0,[rsp]; aesenc xmm0,xmm1 (2). */
static int TestFarEntry(int Kind, int Count) {
  uint8_t* Code = MapGuestMemory(64 * P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  uint8_t* P = Code;
  const uint64_t Start = A(P);
  MovImm(&P, RCX, Kind == 1 ? 0 : 7);
  MovImm(&P, RBX, 12345);
  Put(&P, "31 c0 ba 01 00 00 00");
  MovImm(&P, RSI, A(Stack) + 0x100);
  MovImm(&P, RDI, A(Stack) + 0x200);
  uint8_t* Loop = P;
  for (int i = 0; i < Count; ++i) {
    switch (Kind) {
    case 0: Put(&P, "48 89 d8 ba 01 00 00 00 48 f7 f1"); break;
    case 1: Put(&P, "f3 48 a5"); break;
    case 2: Put(&P, "66 0f 3a 61 c1 00"); break;
    case 3: Put(&P, "f2 48 0f 2d c0 f2 0f 51 c8"); break;
    default: Put(&P, "f3 0f 6f 04 24 66 0f 38 dc c1"); break;
    }
  }
  uint8_t* Func = Code + 60 * P16K;
  Func[0] = 0xC3;
  const int32_t Rel = (int32_t)((int64_t)A(Func) - (int64_t)A(P + 5));
  Put(&P, "e8");
  Put32(&P, (uint32_t)Rel);
  Put(&P, "48 85 db 0f 84");
  Put32(&P, (uint32_t)(int32_t)((int64_t)A(Loop) - (int64_t)A(P + 4)));
  MovImm(&P, RSI, 0x10);
  const uint64_t FaultRip = A(P);
  Put(&P, "48 8b 06 f4");
  printf("  guest bytes %llu, instructions about %d\n", (unsigned long long)(A(P) - Start), Count * (Kind == 0 ? 3 : Kind >= 3 ? 2 : 1) + 12);
  /* small blocks first, so the big one starts at an odd offset in its 4K page */
  uint8_t* Small = Code + 61 * P16K;
  for (int i = 0; i < 3; ++i) {
    uint8_t* S = Small + i * 0x100;
    Put(&S, "b8 01 00 00 00 f4");
  }
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(Code), 64 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(C, A(Stack), 0x20000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(C, A(Small), A(Stack) + 0x10000);
  int Bad = 0;
  for (int Shift = 0; Shift < 3; ++Shift) {
    fexmac_x86_state St = GetState(T);
    St.rip = A(Small) + Shift * 0x100;
    SetState(T, &St);
    (void)Run(T);
    St = GetState(T);
    St.rip = Start;
    St.gpr[RSP] = A(Stack) + 0x10000;
    SetState(T, &St);
    fexmac_invalidate(C, A(Code), 64 * P16K);
    const fexmac_stop S = Run(T);
    PrintStop("stop", &S);
    if (!(S.reason == FEXMAC_STOP_GUEST_FAULT && S.instruction_address == FaultRip && S.fault_address == 0x10)) {
      ++Bad;
    }
  }
  printf("  expected rip 0x%llx\nRESULT: %s farentry %d %d\n", (unsigned long long)FaultRip, Bad ? "FAIL" : "PASS", Kind, Count);
  return Bad ? 1 : 0;
}

/* ---- storm <threads> <iterations>: code and stack on the same RWX host page; the loop
 * pushes and pops (a store to the code page every iteration). Reports time. */
static int TestStorm(int Threads, uint64_t Iterations) {
  uint8_t* Page = MapGuestMemory(P16K);
  uint8_t* P = Page;
  /* mov rcx, N; loop: push rax; pop rax; dec rcx; jnz loop; hlt   (stack top = page + 16K) */
  MovImm(&P, RCX, Iterations);
  uint8_t* Loop = P;
  Put(&P, "50 58 48 ff c9 75");
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "f4");
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(Page), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_thread* T = CreateThreadAt(C, A(Page), A(Page) + P16K - 0x100);
  fexmac_thread* Extra[8] = {0};
  for (int i = 1; i < Threads && i < 8; ++i) {
    fexmac_thread_create(C, &Extra[i]);
  }
  const uint64_t T0 = NowNs();
  const fexmac_stop S = Run(T);
  const uint64_t Ns = NowNs() - T0;
  PrintStop("stop", &S);
  fexmac_translation_counters Cn;
  memset(&Cn, 0, sizeof(Cn));
  Cn.struct_size = sizeof(Cn);
  fexmac_context_get_counters(C, &Cn);
  printf("  threads %d: %llu iterations in %.3f ms = %.1f ns/iteration; code writes %llu; blocks compiled %llu\n", Threads,
         (unsigned long long)Iterations, Ns / 1e6, (double)Ns / (double)Iterations, (unsigned long long)fexmac_memory_code_write_count(C),
         (unsigned long long)Cn.blocks_compiled);
  printf("RESULT: %s storm\n", S.reason == FEXMAC_STOP_HALT ? "PASS" : "FAIL");
  return 0;
}

/* ---- crc <mode>: a guest crc32 reading data just after itself on the next host page under
 * a no-access limit (mode 0; the embedder's handler lifts it) or a raw PROT_NONE (mode 1).
 * x86: a data read; the embedder must see it (mode 0) / the guest a READ fault (mode 1). */
static uint8_t* CData;
static fexmac_context* CContext;
static _Atomic int CEmbedderFaults;
static struct sigaction CPrevious[2];
static void CHandler(int Signal, siginfo_t* Info, void* Uc) {
  if ((uint8_t*)Info->si_addr >= CData && (uint8_t*)Info->si_addr < CData + P16K) {
    atomic_fetch_add(&CEmbedderFaults, 1);
    fexmac_memory_limit(CContext, A(CData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  struct sigaction* Previous = &CPrevious[Signal == SIGBUS];
  if (Previous->sa_flags & SA_SIGINFO) {
    Previous->sa_sigaction(Signal, Info, Uc);
  } else {
    signal(Signal, SIG_DFL);
  }
}
static int TestCrc(int Mode) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = CHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &CPrevious[0]);
  sigaction(SIGBUS, &Action, &CPrevious[1]);
  uint8_t* Both = MapGuestMemory(2 * P16K);
  uint8_t* Code = Both;
  CData = Both + P16K;
  uint8_t* Stack = MapGuestMemory(0x10000);
  memset(CData, 0x5A, 64);
  /* at code end - 12: xor eax,eax (2); crc32 eax, dword [rip+1] (f2 0f 38 f1 05 01 00 00 00: 9); hlt */
  uint8_t* P = Code + P16K - 12;
  const uint64_t Entry = A(P);
  Put(&P, "31 c0 f2 0f 38 f1 05 01 00 00 00 f4");
  fexmac_install_fault_handlers();
  CContext = NewContext(NULL, NULL);
  fexmac_memory_map(CContext, A(Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(CContext, A(CData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(CContext, A(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(CContext, Entry, A(Stack) + 0x8000);
  if (Mode == 0) {
    fexmac_memory_limit(CContext, A(CData), P16K, FEXMAC_PROT_NONE);
  } else {
    mprotect(CData, P16K, PROT_NONE);
  }
  const fexmac_stop S = Run(T);
  PrintStop("stop", &S);
  const uint32_t Eax = (uint32_t)GetState(T).gpr[RAX];
  printf("  embedder faults %d, eax 0x%x\n", atomic_load(&CEmbedderFaults), Eax);
  int Ok;
  if (Mode == 0) {
    Ok = S.reason == FEXMAC_STOP_HALT && atomic_load(&CEmbedderFaults) == 1 && Eax != 0;
  } else {
    Ok = S.reason == FEXMAC_STOP_GUEST_FAULT && S.access == FEXMAC_ACCESS_READ && S.fault_address == A(CData);
  }
  printf("RESULT: %s crc %d\n", Ok ? "PASS" : "FAIL", Mode);
  return Ok ? 0 : 1;
}

/* ---- wb <pages> <rounds> <code>: a loader's write windows, one per 16K page, over a
 * registered RW (code 0) or RWX range whose pages hold translated code (code 1); one guest
 * thread that ran once (idle). Reports ns per begin/end pair. */
static int TestWriteBeginCost(int Pages, int Rounds, int Code) {
  uint8_t* Mem = MapGuestMemory((size_t)Pages * P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  for (int i = 0; i < Pages; ++i) {
    Mem[(size_t)i * P16K] = 0xF4; /* hlt */
  }
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(Mem), (uint64_t)Pages * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | (Code ? FEXMAC_PROT_EXEC : 0));
  fexmac_memory_map(C, A(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(C, A(Mem), A(Stack) + 0x8000);
  if (Code) {
    for (int i = 0; i < Pages; ++i) {
      fexmac_x86_state St = GetState(T);
      St.rip = A(Mem) + (uint64_t)i * P16K;
      SetState(T, &St);
      (void)Run(T);
    }
  }
  const uint64_t T0 = NowNs();
  for (int r = 0; r < Rounds; ++r) {
    for (int i = 0; i < Pages; ++i) {
      fexmac_memory_write_begin(C, A(Mem) + (uint64_t)i * P16K + 0x100, 64);
      Mem[(size_t)i * P16K + 0x100] = (uint8_t)r;
      fexmac_memory_write_end(C, A(Mem) + (uint64_t)i * P16K + 0x100, 64);
    }
  }
  const uint64_t Ns = NowNs() - T0;
  printf("  pages %d rounds %d code %d: %.0f ns per begin/end pair\nRESULT: PASS wb\n", Pages, Rounds, Code, (double)Ns / ((double)Pages * Rounds));
  return 0;
}

/* ---- loop <iterations>: a flags-heavy arithmetic loop on R+X code (ns per iteration);
 * with REV_OPT=SMCCHECKS=full every instruction is byte-checked. */
static int TestLoop(uint64_t Iterations) {
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* P = Code;
  MovImm(&P, RCX, Iterations);
  Put(&P, "31 c0 31 db ba 07 00 00 00");
  uint8_t* Loop = P;
  /* add eax, edx; xor ebx, eax; imul eax, eax, 3; shl ebx, 1; adc eax, ebx; cmp eax, edx; sbb ebx, 0; push rax; pop rdx; inc edx; dec rcx; jnz */
  Put(&P, "01 d0 31 c3 6b c0 03 d1 e3 11 d8 39 d0 83 db 00 50 5a ff c2 48 ff c9 75");
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "f4");
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(C, A(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(C, A(Code), A(Stack) + 0x8000);
  (void)Run(T);
  fexmac_x86_state St = GetState(T);
  St.rip = A(Code);
  St.gpr[RSP] = A(Stack) + 0x8000;
  SetState(T, &St);
  const uint64_t T0 = NowNs();
  const fexmac_stop S = Run(T);
  const uint64_t Ns = NowNs() - T0;
  printf("  %.3f ns/iteration (stop %d, eax 0x%llx)\nRESULT: PASS loop\n", (double)Ns / (double)Iterations, S.reason,
         (unsigned long long)GetState(T).gpr[RAX]);
  return 0;
}

/* ---- jitsim <threads> <functions> <calls> <iterations> [toggle]: a guest that generates code
 * as a JIT does (fifth pass): one thread writes <functions> small functions one after another
 * into an RWX heap (64 bytes apart, so 256 share a host page with code that already ran) and
 * calls each <calls> times; each call loops <iterations> times. With toggle 1 the heap is
 * R+X and the guest makes it RW before each function and R+X after (a system call each: the
 * W^X discipline); with toggle 2 it makes it RWX and then R+X. Reports time, code writes and byte-checked translations. */
static uint8_t* JHeap;
static uint64_t JHeapSize;
static fexmac_context* JContext;
static int JToggle;
static fexmac_syscall_action JSyscall(fexmac_thread* Thread, void* User) {
  (void)User;
  fexmac_x86_state St = GetState(Thread);
  fexmac_memory_protect(JContext, A(JHeap), JHeapSize,
                        St.gpr[RAX] == 1 ? (FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | (JToggle == 2 ? FEXMAC_PROT_EXEC : 0)) : (FEXMAC_PROT_READ | FEXMAC_PROT_EXEC));
  return FEXMAC_SYSCALL_RESUME;
}
static int TestJitSim(int Threads, uint64_t Functions, uint64_t Calls, uint32_t Iterations, int Toggle) {
  JToggle = Toggle; /* 2: the heap stays executable while it is writable (RWX, then R+X again) */
  JHeapSize = (Functions * 64 + P16K - 1) & ~(P16K - 1);
  JHeap = MapGuestMemory(JHeapSize);
  uint8_t* Driver = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  /* the function: mov ecx, N; l: add eax, ecx; xor eax, 0x55; dec ecx; jnz l; ret (17 bytes) */
  uint8_t F[24];
  memset(F, 0x90, sizeof(F));
  uint8_t* Q = F;
  Put(&Q, "b9");
  Put32(&Q, Iterations);
  Put(&Q, "01 c8 35 55 00 00 00 ff c9 75 f5 c3");
  uint64_t W[3];
  memcpy(W, F, sizeof(W));
  uint8_t* P = Driver;
  MovImm(&P, RDI, A(JHeap));
  MovImm(&P, 12, Functions);
  uint8_t* Gen = P;
  if (Toggle) Put(&P, "b8 01 00 00 00 0f 05");
  MovImm(&P, RAX, W[0]);
  Put(&P, "48 89 07");
  MovImm(&P, RAX, W[1]);
  Put(&P, "48 89 47 08");
  MovImm(&P, RAX, W[2]);
  Put(&P, "48 89 47 10");
  if (Toggle) Put(&P, "b8 02 00 00 00 0f 05");
  MovImm(&P, 13, Calls);
  uint8_t* Call = P;
  Put(&P, "ff d7 49 ff cd 75");
  *P = (uint8_t)(int8_t)(Call - (P + 1));
  ++P;
  Put(&P, "48 83 c7 40 49 ff cc 0f 85");
  Put32(&P, (uint32_t)(int32_t)(Gen - (P + 4)));
  Put(&P, "f4");
  uint8_t* SpinAt = P;
  Put(&P, "eb fe");
  fexmac_install_fault_handlers();
  JContext = NewContext(JSyscall, NULL);
  fexmac_memory_map(JContext, A(JHeap), JHeapSize, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | (Toggle ? 0 : FEXMAC_PROT_WRITE));
  fexmac_memory_map(JContext, A(Driver), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(JContext, A(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(JContext, A(Driver), A(Stack) + 0x8000);
  /* REV4_SPIN=1: the extra threads RUN (a loop on the driver's page, with a back-edge), so
   * they are inside translated code while the first thread generates code. */
  static struct Runner Extra[8];
  const int Spin = getenv("REV4_SPIN") != NULL;
  for (int i = 1; i < Threads && i < 8; ++i) {
    if (Spin) {
      uint8_t* SpinStack = MapGuestMemory(0x10000);
      fexmac_memory_map(JContext, A(SpinStack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      Extra[i].Thread = CreateThreadAt(JContext, A(SpinAt), A(SpinStack) + 0x8000);
      pthread_create(&Extra[i].Host, NULL, RunThread, &Extra[i]);
    } else {
      fexmac_thread_create(JContext, &Extra[i].Thread);
    }
  }
  if (Spin) {
    usleep(20000);
  }
  const uint64_t T0 = NowNs();
  const fexmac_stop S = Run(T);
  const uint64_t Ns = NowNs() - T0;
  for (int i = 1; Spin && i < Threads && i < 8; ++i) {
    fexmac_thread_request_stop(Extra[i].Thread);
    pthread_join(Extra[i].Host, NULL);
  }
  fexmac_translation_counters Cn;
  memset(&Cn, 0, sizeof(Cn));
  Cn.struct_size = sizeof(Cn);
  fexmac_context_get_counters(JContext, &Cn);
  printf("  threads %d%s, %llu functions x %llu calls x %u iterations, toggle %d: %.3f ms (%.2f ns per loop iteration, all included); code writes %llu; "
         "blocks compiled %llu, byte-checked %llu\n",
         Threads, Spin ? " (running)" : "", (unsigned long long)Functions, (unsigned long long)Calls, Iterations, Toggle, Ns / 1e6,
         (double)Ns / ((double)Functions * (double)Calls * Iterations), (unsigned long long)fexmac_memory_code_write_count(JContext),
         (unsigned long long)Cn.blocks_compiled, (unsigned long long)Cn.blocks_byte_checked);
  printf("RESULT: %s jitsim\n", S.reason == FEXMAC_STOP_HALT ? "PASS" : "FAIL");
  return S.reason == FEXMAC_STOP_HALT ? 0 : 1;
}

/* ---- selfmod <iterations> <shape>: one thread stores into the immediate of its NEXT
 * instruction every iteration and counts the iterations that ran the old byte (fifth pass).
 * shape 0: inc dl; mov [rip+1], dl; mov al, imm (straight line, the fourth review's loop);
 * shape 1: the same with a taken jump between the store and the instruction. */
static int TestSelfMod(uint32_t Iterations, int Shape) {
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* P = Code;
  if (Shape == 2) {
    /* as the fourth review's window-race: a spin on [rsi+24] first (rsi = the stack page, set) */
    Put(&P, "48 83 7e 18 00 74 f9");
    ((volatile uint64_t*)Stack)[3] = 1;
  }
  Put(&P, "b9");
  Put32(&P, Iterations);
  Put(&P, "31 db 31 d2");
  uint8_t* Loop = P;
  if (Shape != 1) {
    Put(&P, "fe c2 88 15 01 00 00 00 b0 00 38 d0 74 02 ff c3 ff c9 75");
  } else {
    Put(&P, "fe c2 88 15 03 00 00 00 eb 00 b0 00 38 d0 74 02 ff c3 ff c9 75");
  }
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "f4");
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(C, A(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(C, A(Code), A(Stack) + 0x8000);
  fexmac_x86_state St0 = GetState(T);
  St0.gpr[RSI] = A(Stack);
  SetState(T, &St0);
  if (getenv("REV4_WINDOW")) {
    fexmac_memory_write_begin(C, A(Code) + 0x3000, 16);
  }
  const uint64_t T0 = NowNs();
  const fexmac_stop S = Run(T);
  const uint64_t Ns = NowNs() - T0;
  const uint64_t Stale = GetState(T).gpr[RBX];
  fexmac_translation_counters Cn;
  memset(&Cn, 0, sizeof(Cn));
  Cn.struct_size = sizeof(Cn);
  fexmac_context_get_counters(C, &Cn);
  printf("  shape %d: %u iterations, %llu stale, %.1f ns/iteration; code writes %llu; blocks compiled %llu, byte-checked %llu\n", Shape, Iterations,
         (unsigned long long)Stale, (double)Ns / Iterations, (unsigned long long)fexmac_memory_code_write_count(C),
         (unsigned long long)Cn.blocks_compiled, (unsigned long long)Cn.blocks_byte_checked);
  const int Ok = S.reason == FEXMAC_STOP_HALT && Stale == 0;
  printf("RESULT: %s selfmod\n", Ok ? "PASS" : "FAIL");
  return Ok ? 0 : 1;
}

/* ---- crossrmw: read-modify-write, plain, stack, locked and vector stores that cross from an
 * unwatched page into a write-watched one, at every offset (fifth pass). A guest instruction
 * whose fault is handed to the embedder runs again FROM ITS START (the thread is at a safe
 * point while the handler runs): right only if the faulting host store wrote nothing and the
 * instruction's state was put back exactly. Required: the x86 result, one fault per case. */
static uint8_t* XWatch;
static fexmac_context* XCtx;
static _Atomic int XHits;
static struct sigaction XPrev[2];
static void XHandler(int S, siginfo_t* I, void* U) {
  if ((uint8_t*)I->si_addr >= XWatch && (uint8_t*)I->si_addr < XWatch + P16K) {
    atomic_fetch_add(&XHits, 1);
    fexmac_memory_limit(XCtx, A(XWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  struct sigaction* Pv = &XPrev[S == SIGBUS];
  if (Pv->sa_flags & SA_SIGINFO) {
    Pv->sa_sigaction(S, I, U);
  } else {
    signal(S, SIG_DFL);
  }
}
static int TestCrossRmw(void) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = XHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, &XPrev[0]);
  sigaction(SIGBUS, &Act, &XPrev[1]);
  fexmac_install_fault_handlers();
  int Bad = 0, Cases = 0;
  /* 0 add qword [rcx], rax; 1 inc qword [rcx]; 2 xadd [rcx], rax; 3 mov [rcx], rax; 4 push rax
   * (rsp crossing); 5 neg qword [rcx]; 6 lock add [rcx], rax; 7 movq xmm0, rax; movups [rcx], xmm0 */
  static const char* Code[] = {"48 01 01", "48 ff 01", "48 0f c1 01", "48 89 01", "50", "48 f7 19", "f0 48 01 01", "66 48 0f 6e c0 0f 11 01"};
  const uint64_t Rax = 0x0000000100000001ull;
  for (int Kind = 0; Kind < 8; ++Kind) {
    for (int Off = 1; Off <= (Kind == 7 ? 15 : 7); ++Off) {
      uint8_t* C = MapGuestMemory(P16K);
      uint8_t* D = MapGuestMemory(2 * P16K);
      uint8_t* St = MapGuestMemory(2 * P16K);
      XWatch = Kind == 4 ? St + P16K : D + P16K;
      uint8_t* Target = XWatch - Off;
      const uint64_t Init[2] = {0x1111111122222222ull, 0x3333333344444444ull};
      memcpy(Target, Init, 16);
      uint8_t* P = C;
      Put(&P, Code[Kind]);
      Put(&P, "f4");
      XCtx = NewContext(NULL, NULL);
      fexmac_memory_map(XCtx, A(C), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
      fexmac_memory_map(XCtx, A(D), 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      fexmac_memory_map(XCtx, A(St), 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      fexmac_thread* T = CreateThreadAt(XCtx, A(C), Kind == 4 ? A(Target) + 8 : A(St) + 0x2000);
      fexmac_x86_state S = GetState(T);
      S.gpr[RCX] = A(Target);
      S.gpr[RAX] = Rax;
      SetState(T, &S);
      atomic_store(&XHits, 0);
      fexmac_memory_limit(XCtx, A(XWatch), P16K, FEXMAC_PROT_READ);
      const fexmac_stop Stop = Run(T);
      uint64_t Got[2], Want[2] = {Init[0], Init[1]};
      memcpy(Got, Target, 16);
      switch (Kind) {
      case 0:
      case 2:
      case 6: Want[0] += Rax; break;
      case 1: Want[0] += 1; break;
      case 3:
      case 4: Want[0] = Rax; break;
      case 5: Want[0] = 0 - Want[0]; break;
      default:
        Want[0] = Rax;
        Want[1] = 0;
        break;
      }
      ++Cases;
      if (!(Stop.reason == FEXMAC_STOP_HALT && Got[0] == Want[0] && Got[1] == Want[1] && atomic_load(&XHits) == 1)) {
        ++Bad;
        printf("  kind %d offset %d: stop %d, embedder faults %d, got %016llx %016llx, x86 %016llx %016llx\n", Kind, Off, Stop.reason, atomic_load(&XHits),
               (unsigned long long)Got[0], (unsigned long long)Got[1], (unsigned long long)Want[0], (unsigned long long)Want[1]);
      }
      fexmac_thread_destroy(T);
      fexmac_context_destroy(XCtx);
    }
  }
  printf("  %d cases, %d wrong\nRESULT: %s crossrmw\n", Cases, Bad, Bad ? "FAIL" : "PASS");
  return Bad ? 1 : 0;
}

static const struct {
  const char* Args;
  const char* Env;
  unsigned Seconds;
} Standing4[] = {
  {"dead 0", NULL, 30}, {"dead 1", NULL, 30}, {"dead 2", NULL, 30}, {"dead 3", NULL, 30}, {"dead 4", NULL, 30}, {"dead 5", NULL, 30}, {"dead 6", NULL, 30}, {"dead 7", "REV_OPT=TSODEFERRED=1", 30},
  {"crc 0", NULL, 30},  {"crc 1", NULL, 30},  {"farentry 1 3000", NULL, 120}, {"farentry 2 4000", NULL, 120},
  {"storm 1 20000", NULL, 60}, {"storm 2 20000", NULL, 60},
  {"selfmod 3000 0", NULL, 60}, {"selfmod 3000 1", NULL, 60}, {"selfmod 3000 2", NULL, 60},
  {"selfmod 3000 0", "REV4_WINDOW=1", 60}, {"selfmod 3000 2", "REV4_WINDOW=1", 60}, {"selfmod 3000 0", "REV_OPT=SMCCHECKS=full", 60},
  {"crossrmw", NULL, 60}, {"crossrmw", "REV_OPT=TSOENABLED=0", 60}, {"jitsim 3 500 10 100", "REV4_SPIN=1", 60}, {"jitsim 3 500 10 100 1", "REV4_SPIN=1", 60}, {"jitsim 3 500 10 100 2", "REV4_SPIN=1", 60},
  {"jitsim 1 500 10 100", NULL, 60}, {"jitsim 2 500 10 100", NULL, 60}, {"jitsim 1 500 10 100 1", NULL, 60},
};

static int RunStanding4(const char* Self) {
  int Failed = 0;
  const int Count = (int)(sizeof(Standing4) / sizeof(Standing4[0]));
  for (int I = 0; I < Count; ++I) {
    char Command[1024];
    snprintf(Command, sizeof(Command), "%s %s perl -e 'alarm %u; exec {$ARGV[0]} @ARGV' '%s' %s 2>&1", Standing4[I].Env ? "env" : "",
             Standing4[I].Env ? Standing4[I].Env : "", Standing4[I].Seconds, Self, Standing4[I].Args);
    printf("%s%s%s\n", Standing4[I].Env ? Standing4[I].Env : "", Standing4[I].Env ? " " : "", Standing4[I].Args);
    FILE* Out = popen(Command, "r");
    char Line[2048];
    int Passed = 0;
    while (Out && fgets(Line, sizeof(Line), Out)) {
      printf("  %s", Line);
      if (!strncmp(Line, "RESULT: PASS", 12)) Passed = 1;
    }
    const int Status = Out ? pclose(Out) : -1;
    if (!Passed || Status != 0) {
      printf("  FAIL: %s (status %d)\n", Standing4[I].Args, Status);
      ++Failed;
    } else {
      printf("  ok  : %s\n", Standing4[I].Args);
    }
  }
  printf("%s: %d subtests, %d failed\n", Failed ? "FAIL" : "PASS", Count, Failed);
  return Failed ? 1 : 0;
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc < 2) return RunStanding4(argv[0]);
  const char* T = argv[1];
  if (!strcmp(T, "dead")) return TestDead(atoi(argv[2]));
  if (!strcmp(T, "farentry")) return TestFarEntry(atoi(argv[2]), atoi(argv[3]));
  if (!strcmp(T, "storm")) return TestStorm(atoi(argv[2]), strtoull(argv[3], 0, 0));
  if (!strcmp(T, "crc")) return TestCrc(atoi(argv[2]));
  if (!strcmp(T, "loop")) return TestLoop(strtoull(argv[2], 0, 0));
  if (!strcmp(T, "jitsim")) return TestJitSim(atoi(argv[2]), strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), (uint32_t)strtoul(argv[5], 0, 0), argc > 6 ? atoi(argv[6]) : 0);
  if (!strcmp(T, "crossrmw")) return TestCrossRmw();
  if (!strcmp(T, "selfmod")) return TestSelfMod((uint32_t)strtoul(argv[2], 0, 0), argc > 3 ? atoi(argv[3]) : 0);
  if (!strcmp(T, "wb"))return TestWriteBeginCost(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
  fprintf(stderr, "unknown test\n");
  return 2;
}
