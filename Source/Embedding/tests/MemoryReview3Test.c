/* SPDX-License-Identifier: MIT */
/* fexmac 2.4: the third independent review's probes of round 5, item 1b (written by the
 * reviewer, adopted; names and arguments are the review's). Without arguments a standing set
 * runs, each case in its own process.
 * Review 3 of round 5 item 1b: probes (helpers copied from review 2). Each test is `review2 <name> [args]`; prints facts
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

static uint8_t* WriteJitLoop(uint8_t* P) {
  uint8_t* Loop = P;
  Put(&P, "89 4f 01 ff d7 39 c8 74 04 48 ff 46 08 48 ff 06 48 ff c9 75");
  Rel8To(&P, Loop);
  Put(&P, "f4");
  return P;
}
/* ---------------------------------------------------------------------------------
 * xrace <pages> <mask> [tail]: a store by one guest thread into a guest-writable code page
 * WHILE another guest thread translates it for the first time. Page i (fresh 16K RWX):
 * `mov eax, 0` + tail lea's + ret. E: [d+0x20]=i; call page; spin until [d+0x28]==i;
 * cpuid (serialising); call page again: eax must be 1. P: spin until [d+0x20]==i; delay
 * (r9 += 37; ecx = (r9 & mask) | 1 iterations); mov dword [page+1], 1; [d+0x28]=i.
 * A stale result after the serialising instruction = a store never seen. */
static int TestXRace(uint64_t Pages, uint32_t Mask, int Tail) {
  fexmac_context* C = NewContext();
  uint8_t* Loops = MapGuestMemory(P16K);
  uint8_t* Region = MapGuestMemory(Pages * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  Map(C, Region, Pages * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 2 * 0x10000, 3);
  for (uint64_t I = 0; I < Pages; ++I) {
    uint8_t* P = Region + I * P16K;
    Put(&P, "b8 00 00 00 00");
    for (int K = 0; K < Tail; ++K) Put(&P, "8d 40 00");
    Put(&P, "c3");
  }
  uint8_t* P = Loops;
  uint8_t* EOuter = P;
  Put(&P, "44 89 46 20 ff d7");
  uint8_t* ESpin = P;
  Put(&P, "44 39 46 28 75"); Rel8To(&P, ESpin);
  Put(&P, "0f a2 ff d7 83 f8 01 74 04 48 ff 46 08 48 ff 06 48 81 c7 00 40 00 00 49 ff c8 0f 85"); Rel32To(&P, EOuter);
  Put(&P, "f4");
  uint8_t* POuter = P;
  Put(&P, "44 39 46 20 75"); Rel8To(&P, POuter);
  Put(&P, "41 83 c1 25 44 89 c9 44 21 d1 83 c9 01");
  uint8_t* D = P;
  Put(&P, "ff c9 75"); Rel8To(&P, D);
  Put(&P, "c7 47 01 01 00 00 00 44 89 46 28 48 81 c7 00 40 00 00 49 ff c8 0f 85"); Rel32To(&P, POuter);
  Put(&P, "f4");
  Map(C, Loops, P16K, 5);
  memset(Data, 0xff, 0x40); memset(Data, 0, 0x10);
  struct Runner RE, RP;
  fexmac_thread_create(C, &RE.T);
  fexmac_thread_create(C, &RP.T);
  uint64_t G[16] = {0};
  G[RDI] = A(Region); G[RSI] = A(Data); G[R8] = Pages;
  SetRegs(RE.T, A(EOuter), A(Stacks) + 0x10000 - 64, G);
  memset(G, 0, sizeof(G));
  G[RDI] = A(Region); G[RSI] = A(Data); G[R8] = Pages; G[10] = Mask;
  SetRegs(RP.T, A(POuter), A(Stacks) + 0x20000 - 64, G);
  pthread_create(&RP.P, NULL, RunThread, &RP);
  pthread_create(&RE.P, NULL, RunThread, &RE);
  pthread_join(RE.P, NULL);
  pthread_join(RP.P, NULL);
  uint64_t Done, Bad;
  memcpy(&Done, Data, 8);
  memcpy(&Bad, Data + 8, 8);
  /* the pages whose code is stale now: call each again from the host's view is not possible;
     report the count of rounds the executor saw the old value after the flag */
  printf("E stop %s, P stop %s; rounds %" PRIu64 ", stale after flag+cpuid %" PRIu64 "; code writes %" PRIu64 "\n", StopName(RE.Stop.reason),
         StopName(RP.Stop.reason), Done, Bad, fexmac_memory_code_write_count(C));
  char W[160];
  snprintf(W, sizeof(W), "xrace pages=%" PRIu64 " mask=%#x tail=%d: %" PRIu64 " stale", Pages, Mask, Tail, Bad);
  return Verdict(RE.Stop.reason == FEXMAC_STOP_HALT && RP.Stop.reason == FEXMAC_STOP_HALT && Done == Pages && Bad == 0, W);
}


/* ---------------------------------------------------------------------------------
 * fetchmid <mode>: E4 exactness. With SMCCHECKS=full (every block checks its bytes), a
 * block on host page A runs `inc rbx; add rcx,7; push rax; [movabs r8 if mode 1]; N`,
 * where N = `mov edx, imm32` straddles into host page B (mode 0/1) or starts B (mode 2,
 * block falls through), then `hlt` on B. First run translates and halts; then raw
 * mprotect(B, NONE) (unannounced), state reset, run again: x86 gives #PF fetch at N,
 * fault address = first byte of N on B, rbx=1, rcx=7, rsp-8, rdx untouched, r8 = movabs. */
static int TestFetchMid(int Mode) {
  fexmac_context* C = NewContext();
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  uint8_t* B = Code + P16K;
  uint8_t* Start;
  uint8_t* N;
  int Pre = Mode == 3 ? 3 + 4 + 15 : 3 + 4 + 1 + (Mode == 1 ? 10 : 0);
  if (Mode == 2) { Start = B - Pre; } else { Start = B - Pre - 2; }
  uint8_t* P = Start;
  if (Mode == 3) Put(&P, "48 ff c3 48 83 c1 07 48 ff c6 48 ff c6 48 ff c6 48 ff c6 48 ff c6");
  else Put(&P, "48 ff c3 48 83 c1 07 50");
  if (Mode == 1) Put(&P, "49 b8 88 77 66 55 44 33 22 11");
  N = P;
  Put(&P, "ba 44 33 22 11 f4");
  Map(C, Code, 2 * P16K, 5);
  Map(C, Stacks, 0x10000, 3);
  fexmac_thread* T;
  fexmac_thread_create(C, &T);
  uint64_t G[16] = {0};
  SetRegs(T, A(Start), A(Stacks) + 0x10000 - 64, G);
  fexmac_stop S1 = Run(T);
  fexmac_x86_state X1 = GetState(T);
  printf("first run: stop %s rdx %#llx\n", StopName(S1.reason), (unsigned long long)X1.gpr[RDX]);
  mprotect(B, P16K, PROT_NONE);
  memset(G, 0, sizeof(G));
  SetRegs(T, A(Start), A(Stacks) + 0x10000 - 64, G);
  fexmac_x86_state X0 = GetState(T);
  fexmac_stop S = Run(T);
  fexmac_x86_state X = GetState(T);
  uint64_t WantFault = A(N) >= A(B) ? A(N) : A(B);
  printf("stop %s at %#llx (N %#llx), trap %u, access %u, fault_address %#llx (want %#llx), reserved %u\n", StopName(S.reason),
         (unsigned long long)S.instruction_address, (unsigned long long)A(N), S.trap_number, S.access, (unsigned long long)S.fault_address,
         (unsigned long long)WantFault, S.reserved);
  printf("rsi %llu\n", (unsigned long long)X.gpr[RSI]);
  printf("state: rip %#llx rbx %llu rcx %llu rdx %#llx r8 %#llx rsp delta %lld rflags %#llx (before %#llx)\n", (unsigned long long)X.rip,
         (unsigned long long)X.gpr[RBX], (unsigned long long)X.gpr[RCX], (unsigned long long)X.gpr[RDX], (unsigned long long)X.gpr[8],
         (long long)(X.gpr[RSP] - X0.gpr[RSP]), (unsigned long long)X.rflags, (unsigned long long)X0.rflags);
  int Ok = S1.reason == FEXMAC_STOP_HALT && S.reason == FEXMAC_STOP_GUEST_FAULT && S.trap_number == 14 && S.access == FEXMAC_ACCESS_EXECUTE &&
           S.instruction_address == A(N) && X.rip == A(N) && S.fault_address == WantFault && X.gpr[RBX] == 1 && X.gpr[RCX] == 7 &&
           X.gpr[RDX] == 0 && (int64_t)(X.gpr[RSP] - X0.gpr[RSP]) == (Mode == 3 ? 0 : -8) && (Mode != 3 || X.gpr[RSI] == 5) && (Mode != 1 || X.gpr[8] == 0x1122334455667788ull);
  char W[96];
  snprintf(W, sizeof(W), "fetchmid mode=%d: exact fetch fault at N", Mode);
  return Verdict(Ok, W);
}

/* ---------------------------------------------------------------------------------
 * ripdata <limit>: a guest DATA read of the first bytes of host page B by an instruction
 * that starts less than 15 bytes before it, at the end of code page A:
 * `mov rax, [rip+2]; hlt; pad` with B = A_end. limit 0: fexmac_memory_limit(B, NONE) and an
 * embedder handler that lifts it (must see one READ fault, guest halts with rax = B's
 * qword); limit 1: raw mprotect(B, NONE): x86 gives #PF READ at B (not a fetch). */
static uint8_t* RDPage;
static fexmac_context* RDContext;
static _Atomic int RDFaults, RDAccess;
static void RDHandler(int Signal, siginfo_t* Info, void* Uc) {
  if (A(Info->si_addr) >= A(RDPage) && A(Info->si_addr) < A(RDPage) + P16K) {
    atomic_fetch_add(&RDFaults, 1);
    atomic_store(&RDAccess, fexmac_fault_access(Signal, Info, Uc));
    fexmac_memory_limit(RDContext, A(RDPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static int TestRipData(int Mode) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = RDHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, NULL);
  sigaction(SIGBUS, &Act, NULL);
  fexmac_context* C = NewContext();
  RDContext = C;
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  RDPage = Code + P16K;
  memset(RDPage, 0x5a, 16);
  uint8_t* Start = RDPage - 9;
  uint8_t* P = Start;
  Put(&P, "48 8b 05 02 00 00 00 f4 90");
  Map(C, Code, P16K, 5);
  Map(C, RDPage, P16K, 3);
  Map(C, Stacks, 0x10000, 3);
  fexmac_thread* T;
  fexmac_thread_create(C, &T);
  uint64_t G[16] = {0};
  SetRegs(T, A(Start), A(Stacks) + 0x10000 - 64, G);
  if (Mode == 0) fexmac_memory_limit(C, A(RDPage), P16K, FEXMAC_PROT_NONE);
  else mprotect(RDPage, P16K, PROT_NONE);
  fexmac_stop S = Run(T);
  fexmac_x86_state X = GetState(T);
  printf("stop %s at %#llx (start %#llx), trap %u, access %u, fault_address %#llx (B %#llx), reserved %u; rax %#llx; embedder faults %d access %d\n",
         StopName(S.reason), (unsigned long long)S.instruction_address, (unsigned long long)A(Start), S.trap_number, S.access,
         (unsigned long long)S.fault_address, (unsigned long long)A(RDPage), S.reserved, (unsigned long long)X.gpr[RAX], RDFaults, RDAccess);
  int Ok;
  if (Mode == 0) Ok = S.reason == FEXMAC_STOP_HALT && RDFaults == 1 && RDAccess == FEXMAC_ACCESS_READ && X.gpr[RAX] == 0x5a5a5a5a5a5a5a5aull;
  else Ok = S.reason == FEXMAC_STOP_GUEST_FAULT && S.access == FEXMAC_ACCESS_READ && S.fault_address == A(RDPage) && S.instruction_address == A(Start);
  char W[96];
  snprintf(W, sizeof(W), "ripdata mode=%d: a data read near rip is a data read", Mode);
  return Verdict(Ok, W);
}


/* ---------------------------------------------------------------------------------
 * llsame <mode> <churners> <churn>: review 2's livelock with the churn on the FAULTING page
 * itself (mode 0 load past the end of a mapped file; 1 raw mprotect NONE, which the
 * library's own Apply then overwrites). churn 1: limit READ then READ|WRITE (reads allowed
 * throughout); 2: announcements of the page. A watchdog requests a stop after 10 s.
 * Measured: time to the stop and its reason. */
static _Atomic int LLStop;
static fexmac_context* LLContext;
static uint8_t* LLPage;
static int LLChurn;
static _Atomic uint64_t LLChanges;
static void* LLChurner(void* Arg) {
  (void)Arg;
  while (!atomic_load(&LLStop)) {
    if (LLChurn == 1) {
      fexmac_memory_limit(LLContext, A(LLPage), P16K, FEXMAC_PROT_READ);
      fexmac_memory_limit(LLContext, A(LLPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    } else {
      fexmac_memory_changed(LLContext, A(LLPage), P16K);
    }
    atomic_fetch_add(&LLChanges, 1);
  }
  return NULL;
}
static void* LLWatchdog(void* Arg) {
  for (int I = 0; I < 1000 && !atomic_load(&LLStop); ++I) usleep(10000);
  if (!atomic_load(&LLStop)) { printf("watchdog: requesting a stop at %llu ms\n", (unsigned long long)(NowNs() / 1000000)); fflush(stdout); fexmac_thread_request_stop(Arg); }
  return NULL;
}
static int TestLLSame(int Mode, int Churners, int Churn) {
  fexmac_context* C = NewContext();
  LLContext = C;
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  { uint8_t* Q = Code; Put(&Q, "48 8b 07 f4"); }
  Map(C, Code, P16K, 5);
  Map(C, Stacks, 0x10000, 3);
  uint8_t* Target;
  if (Mode == 0) {
    char Path[] = "/tmp/review3-eof-XXXXXX";
    int Fd = mkstemp(Path);
    unlink(Path);
    if (write(Fd, "x", 1) != 1) exit(3);
    Target = mmap(NULL, 2 * P16K, PROT_READ | PROT_WRITE, MAP_SHARED, Fd, 0);
    Map(C, Target, 2 * P16K, 3);
    Target += P16K;
  } else {
    Target = MapGuestMemory(P16K);
    Map(C, Target, P16K, 3);
    mprotect(Target, P16K, PROT_NONE);
  }
  LLPage = Target;
  LLChurn = Churn;
  fexmac_thread* T;
  fexmac_thread_create(C, &T);
  uint64_t G[16] = {0};
  G[RDI] = A(Target);
  SetRegs(T, A(Code), A(Stacks) + 0x10000 - 64, G);
  pthread_t Ch[16], Wd;
  for (int I = 0; I < Churners; ++I) pthread_create(&Ch[I], NULL, LLChurner, NULL);
  usleep(2000);
  pthread_create(&Wd, NULL, LLWatchdog, T);
  uint64_t T0 = NowNs();
  fexmac_stop S = Run(T);
  uint64_t Took = NowNs() - T0;
  printf("run returned at %llu ms\n", (unsigned long long)(NowNs() / 1000000));
  atomic_store(&LLStop, 1);
  for (int I = 0; I < Churners; ++I) pthread_join(Ch[I], NULL);
  pthread_join(Wd, NULL);
  int Prot = -1;
  { mach_vm_address_t Ad = A(Target); mach_vm_size_t Sz = 0; vm_region_basic_info_data_64_t Inf; mach_msg_type_number_t Cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t Obj;
    if (mach_vm_region(mach_task_self(), &Ad, &Sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Inf, &Cnt, &Obj) == KERN_SUCCESS && Ad <= A(Target)) Prot = Inf.protection; }
  printf("stop %s, trap %u, signal %d, access %u, reserved %u after %.3f ms; %llu changes made; page protection now %d\n", StopName(S.reason), S.trap_number, S.signal,
         S.access, S.reserved, Took / 1e6, (unsigned long long)atomic_load(&LLChanges), Prot);
  char W[128];
  snprintf(W, sizeof(W), "llsame mode=%d churners=%d churn=%d: reported after %.1f ms", Mode, Churners, Churn, Took / 1e6);
  _exit(Verdict(S.reason == FEXMAC_STOP_GUEST_FAULT && Took < 1000000000ull, W));
}


/* ---------------------------------------------------------------------------------
 * released <mode>: E1's released host pages. mode 0: partial unregistration of a 16K host
 * page under a write-watch, then full, then re-registration (checks each step). mode 1:
 * ABA stress: a host thread arms/lifts a limit on H in a loop while the main thread
 * unmaps H, makes it RW itself and writes it (a "foreign" user), and maps it again, 20000
 * times: a host write that faults means the library protected memory that was not its. */
static uint8_t* RLPage;
static fexmac_context* RLContext;
static _Atomic int RLGuestFaults, RLGuestAccess, RLHostFaults, RLStopX;
static int RLProt(void* P) {
  mach_vm_address_t Ad = A(P); mach_vm_size_t Sz = 0; vm_region_basic_info_data_64_t Inf; mach_msg_type_number_t Cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t Obj;
  if (mach_vm_region(mach_task_self(), &Ad, &Sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Inf, &Cnt, &Obj) == KERN_SUCCESS && Ad <= A(P)) return Inf.protection;
  return -1;
}
static void RLHandler(int Signal, siginfo_t* Info, void* Uc) {
  if (A(Info->si_addr) >= A(RLPage) && A(Info->si_addr) < A(RLPage) + P16K) {
    if (fexmac_fault_access(Signal, Info, Uc) == 0) {
      atomic_fetch_add(&RLHostFaults, 1);
      mprotect(RLPage, P16K, PROT_READ | PROT_WRITE);
      return;
    }
    atomic_fetch_add(&RLGuestFaults, 1);
    atomic_store(&RLGuestAccess, fexmac_fault_access(Signal, Info, Uc));
    fexmac_memory_limit(RLContext, A(RLPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static void* RLChurn(void* Arg) {
  (void)Arg;
  while (!atomic_load(&RLStopX)) {
    fexmac_memory_limit(RLContext, A(RLPage), P16K, FEXMAC_PROT_READ);
    fexmac_memory_limit(RLContext, A(RLPage), P16K, FEXMAC_PROT_NONE);
    fexmac_memory_limit(RLContext, A(RLPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  }
  return NULL;
}
static int TestReleased(int Mode) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = RLHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, NULL);
  sigaction(SIGBUS, &Act, NULL);
  fexmac_context* C = NewContext();
  RLContext = C;
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(0x10000);
  RLPage = MapGuestMemory(P16K);
  { uint8_t* Q = Code; Put(&Q, "48 89 07 f4"); } /* mov [rdi], rax; hlt */
  Map(C, Code, P16K, 5);
  Map(C, Stacks, 0x10000, 3);
  Map(C, RLPage, P16K, 3);
  fexmac_thread* T;
  fexmac_thread_create(C, &T);
#define RLRUN(Off) do { uint64_t G_[16] = {0}; G_[RDI] = A(RLPage) + (Off); G_[RAX] = 0x77; SetRegs(T, A(Code), A(Stacks) + 0x10000 - 64, G_); Last = Run(T); } while (0)
  fexmac_stop Last;
  int Ok = 1;
  if (Mode == 0) {
    fexmac_result R1 = fexmac_memory_limit(C, A(RLPage), P16K, FEXMAC_PROT_READ);
    fexmac_result R2 = fexmac_memory_unmap(C, A(RLPage), 0x2000);
    int P1 = RLProt(RLPage);
    RLRUN(0x3000);
    printf("partial: limit %d unmap %s, prot %d; guest store to 4K page 3: stop %s, embedder faults %d access %d\n", R1, fexmac_result_string(R2), P1,
           StopName(Last.reason), RLGuestFaults, RLGuestAccess);
    Ok &= P1 == 1 && Last.reason == FEXMAC_STOP_HALT && RLGuestFaults == 1 && RLGuestAccess == FEXMAC_ACCESS_WRITE;
    RLRUN(0x0000);
    printf("store to an unmapped 4K page of the same host page: stop %s trap %u fault %#llx (page %#llx)\n", StopName(Last.reason), Last.trap_number,
           (unsigned long long)Last.fault_address, (unsigned long long)A(RLPage));
    fexmac_memory_limit(C, A(RLPage), P16K, FEXMAC_PROT_READ);
    fexmac_result R3 = fexmac_memory_unmap(C, A(RLPage) + 0x2000, 0x2000);
    int P2 = RLProt(RLPage);
    fexmac_result R4 = fexmac_memory_limit(C, A(RLPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    mprotect(RLPage, P16K, PROT_READ | PROT_WRITE);
    fexmac_memory_changed(C, A(RLPage), P16K);
    fexmac_memory_changed_wait(C);
    int P3 = RLProt(RLPage);
    RLPage[5] = 1; /* host write: must not fault */
    printf("full unmap %s: prot %d; limit after: %s; embedder RW + announce: prot %d; host faults %d\n", fexmac_result_string(R3), P2,
           fexmac_result_string(R4), P3, RLHostFaults);
    Ok &= P2 == 0 && R4 == FEXMAC_ERROR_INVALID_ARGUMENT && P3 == 3 && RLHostFaults == 0;
    atomic_store(&RLGuestFaults, 0);
    Map(C, RLPage, P16K, 3);
    int P4 = RLProt(RLPage);
    RLRUN(0x100);
    printf("re-registered: prot %d; guest store: stop %s, embedder faults %d\n", P4, StopName(Last.reason), RLGuestFaults);
    Ok &= P4 == 3 && Last.reason == FEXMAC_STOP_HALT && RLGuestFaults == 0;
    return Verdict(Ok, "released mode=0");
  }
  pthread_t X;
  pthread_create(&X, NULL, RLChurn, NULL);
  int Rounds = 20000, BadRe = 0;
  for (int I = 0; I < Rounds; ++I) {
    fexmac_memory_unmap(C, A(RLPage), P16K);
    mprotect(RLPage, P16K, PROT_READ | PROT_WRITE);
    for (int K = 0; K < 4; ++K) { RLPage[K * 4096] = (uint8_t)I; sched_yield(); RLPage[K * 4096 + 1] = (uint8_t)I; }
    if (Map(C, RLPage, P16K, 3), 0) {}
  }
  atomic_store(&RLStopX, 1);
  pthread_join(X, NULL);
  (void)BadRe;
  printf("ABA: %d rounds, host writes to released page that faulted: %d\n", Rounds, RLHostFaults);
  return Verdict(RLHostFaults == 0, "released mode=1: the library never protected memory it had released");
}


/* ---------------------------------------------------------------------------------
 * createrace <rounds> <biters>: A (the only guest thread at first) rewrites and calls a
 * slot on code page P in a loop: every store is a single-thread code write (a window).
 * The main thread meanwhile creates B, runs it on a same-block self-modifying loop on P
 * (another offset) for <biters> iterations, destroys it; <rounds> times. Stale = B ran an
 * instruction after its own store to it with the old bytes, or A saw an old slot. */
static uint8_t* CRData; static fexmac_context* CRCtx;
static void* CRMonitor(void* Arg) {
  (void)Arg;
  for (;;) { sleep(2); printf("monitor: A %llu iterations, B %llu iterations %llu stale, code writes %llu\n", (unsigned long long)((volatile uint64_t*)CRData)[0], (unsigned long long)((volatile uint64_t*)(CRData + 0x100))[0], (unsigned long long)((volatile uint64_t*)(CRData + 0x100))[1], (unsigned long long)fexmac_memory_code_write_count(CRCtx)); fflush(stdout); }
  return NULL;
}
static int TestCreateRace(int Rounds, uint64_t BIters) {
  fexmac_context* C = NewContext();
  uint8_t* L = MapGuestMemory(P16K);
  uint8_t* Pg = MapGuestMemory(P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  uint8_t* Slot = Pg + 0x40;
  Slot[0] = 0xB8; memset(Slot + 1, 0, 4); Slot[5] = 0xC3;
  uint8_t* P = L;
  uint8_t* ALoop = P;
  Put(&P, "89 4f 01 ff d7 39 c8 74 04 48 ff 46 08 48 ff 06 48 ff c9 75"); Rel8To(&P, ALoop);
  Put(&P, "f4");
  /* B on P at 0x800: loop: mov [rip+1],cl; mov al,imm8; cmp al,cl; je +4; inc [rsi+8]; inc [rsi]; dec rcx; jnz loop; hlt */
  P = Pg + 0x800;
  uint8_t* BLoop = P;
  Put(&P, "88 0d 01 00 00 00 b0 00 38 c8 74 04 48 ff 46 08 48 ff 06 48 ff c9 75"); Rel8To(&P, BLoop);
  Put(&P, "f4");
  /* B's entry on L: delay loop of REV3_BDELAY iterations (default 0), then jmp BLoop */
  uint8_t* BEntry = L + 0x400;
  { uint8_t* Q = BEntry; Put(&Q, "41 ba"); Put32(&Q, (uint32_t)(getenv("REV3_BDELAY") ? atoi(getenv("REV3_BDELAY")) : 1)); uint8_t* D = Q; Put(&Q, "41 ff ca 75"); Rel8To(&Q, D); Put(&Q, "e9"); Rel32To(&Q, BLoop); }
  Map(C, L, P16K, 5);
  Map(C, Pg, P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 2 * 0x10000, 3);
  struct Runner RA;
  fexmac_thread_create(C, &RA.T);
  uint64_t G[16] = {0};
  G[RDI] = A(Slot); G[RSI] = A(Data); G[RCX] = 2000000000ull;
  SetRegs(RA.T, A(ALoop), A(Stacks) + 0x10000 - 64, G);
  pthread_create(&RA.P, NULL, RunThread, &RA);
  CRData = Data; CRCtx = C;
  if (getenv("REV3_VERBOSE")) { pthread_t Mon; pthread_create(&Mon, NULL, CRMonitor, NULL); }
  usleep(20000);
  uint64_t BBad = 0, BDone = 0;
  for (int I = 0; I < Rounds; ++I) {
    fexmac_thread* B;
    fexmac_thread_create(C, &B);
    memset(G, 0, sizeof(G));
    G[RSI] = A(Data) + 0x100; G[RCX] = BIters;
    uint64_t D0 = ((volatile uint64_t*)(Data + 0x100))[0], B0 = ((volatile uint64_t*)(Data + 0x100))[1];
    SetRegs(B, A(BEntry), A(Stacks) + 0x20000 - 64, G);
    if (getenv("REV3_VERBOSE")) { printf("round %d: B created, A at %llu iterations, code writes %llu\n", I, (unsigned long long)((volatile uint64_t*)Data)[0], (unsigned long long)fexmac_memory_code_write_count(C)); fflush(stdout); }
    fexmac_stop S = Run(B);
    if (getenv("REV3_VERBOSE")) { printf("round %d: B done %llu stale so far\n", I, (unsigned long long)((volatile uint64_t*)(Data + 0x100))[1]); fflush(stdout); }
    if (S.reason != FEXMAC_STOP_HALT) printf("B stop %s\n", StopName(S.reason));
    BDone += ((volatile uint64_t*)(Data + 0x100))[0] - D0;
    BBad += ((volatile uint64_t*)(Data + 0x100))[1] - B0;
    fexmac_thread_destroy(B);
    usleep((unsigned)(rand() % 500));
  }
  fexmac_thread_request_stop(RA.T);
  pthread_join(RA.P, NULL);
  uint64_t ADone, ABad;
  memcpy(&ADone, Data, 8);
  memcpy(&ABad, Data + 8, 8);
  printf("A: %llu iterations, %llu stale; B: %d rounds, %llu iterations, %llu stale; code writes %llu\n", (unsigned long long)ADone, (unsigned long long)ABad,
         Rounds, (unsigned long long)BDone, (unsigned long long)BBad, (unsigned long long)fexmac_memory_code_write_count(C));
  char W[128];
  snprintf(W, sizeof(W), "createrace: A stale %llu, B stale %llu", (unsigned long long)ABad, (unsigned long long)BBad);
  return Verdict(ABad == 0 && BBad == 0, W);
}


/* ---------------------------------------------------------------------------------
 * ewindow <rounds> <us>: two guest threads exist; B runs a loop on RWX code page P that,
 * while a flag is set, stores cl into the imm8 of its very next instruction (same block)
 * and checks it ran with it. The host opens fexmac_memory_write_begin(P) (a write on the
 * guest's behalf), sets the flag for <us> microseconds, clears it, write_end; <rounds>
 * times. Stale = B ran its own just-stored instruction with the old byte. */
static int TestEWindow(int Rounds, int Us) {
  fexmac_context* C = NewContext();
  uint8_t* Pg = MapGuestMemory(P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  uint8_t* P = Pg + 0x800;
  uint8_t* Loop = P;
  Put(&P, "0f b6 56 20 85 d2 74 06 88 0d 01 00 00 00 b0 00 85 d2 74 08 38 c8 74 04 48 ff 46 08 48 ff 06 48 ff c9 75"); Rel8To(&P, Loop);
  Put(&P, "f4");
  Map(C, Pg, P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 2 * 0x10000, 3);
  fexmac_thread* Idle;
  if (!getenv("REV3_NOIDLE")) fexmac_thread_create(C, &Idle);
  struct Runner RB;
  fexmac_thread_create(C, &RB.T);
  uint64_t G[16] = {0};
  G[RSI] = A(Data); G[RCX] = 4000000000ull;
  SetRegs(RB.T, A(Loop), A(Stacks) + 0x10000 - 64, G);
  pthread_create(&RB.P, NULL, RunThread, &RB);
  usleep(20000);
  volatile uint8_t* Flag = Data + 0x20;
  uint64_t Windows = 0;
  for (int I = 0; I < Rounds; ++I) {
    if (fexmac_memory_write_begin(C, A(Pg), 16) != FEXMAC_OK) { printf("write_begin failed\n"); break; }
    Pg[0] = (uint8_t)I;
    *Flag = 1;
    usleep((unsigned)Us);
    *Flag = 0;
    usleep(50);
    fexmac_memory_write_end(C, A(Pg), 16);
    ++Windows;
    usleep(200);
  }
  fexmac_thread_request_stop(RB.T);
  pthread_join(RB.P, NULL);
  uint64_t Done, Bad;
  memcpy(&Done, Data, 8);
  memcpy(&Bad, Data + 8, 8);
  printf("B: stop %s, %llu iterations, %llu stale; %llu windows; code writes %llu\n", StopName(RB.Stop.reason), (unsigned long long)Done, (unsigned long long)Bad,
         (unsigned long long)Windows, (unsigned long long)fexmac_memory_code_write_count(C));
  char W[128];
  snprintf(W, sizeof(W), "ewindow: %llu stale", (unsigned long long)Bad);
  return Verdict(Bad == 0, W);
}


/* ---------------------------------------------------------------------------------
 * multiwalk <threads> <pages> <M> <shared>: every thread walks fresh 16K RWX pages (its
 * own region; shared 1: all threads walk the SAME region, each its own slot), on each
 * writing `mov eax, imm32; ret`, calling it, and rewriting it M times (the first rewrite
 * of a page is a first code write with several threads: a conversion that waits for every
 * other thread's safe point while the others convert their own pages). Deadlock = the
 * watchdog (alarm) fires; stale = a call returned an old value. */
static uint8_t* WriteWalk3(uint8_t* P) {
  uint8_t* Outer = P;
  Put(&P, "c6 07 b8 c6 47 05 c3 44 89 c9");
  uint8_t* Inner = P;
  if (getenv("REV3_WHERE")) Put(&P, "89 4f 01 ff d7 39 c8 74 08 48 ff 46 08 48 89 7e 10 48 ff 06 ff c9 75");
  else Put(&P, "89 4f 01 ff d7 39 c8 74 04 48 ff 46 08 48 ff 06 ff c9 75");
  Rel8To(&P, Inner);
  Put(&P, "48 81 c7 00 40 00 00 49 ff c8 75");
  Rel8To(&P, Outer);
  Put(&P, "f4");
  return P;
}
static int TestMultiWalk(int Threads, uint64_t Pages, uint32_t M, int Shared) {
  fexmac_context* C = NewContext();
  uint8_t* Loops = MapGuestMemory(P16K);
  uint8_t* Region = MapGuestMemory((Shared ? 1 : Threads) * Pages * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(16 * 0x10000);
  WriteWalk3(Loops);
  Map(C, Loops, P16K, 5);
  Map(C, Region, (Shared ? 1 : Threads) * Pages * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 16 * 0x10000, 3);
  struct Runner R[16];
  for (int I = 0; I < Threads; ++I) {
    fexmac_thread_create(C, &R[I].T);
    uint64_t G[16] = {0};
    G[RDI] = Shared ? A(Region) + 0x80 * (uint64_t)I : A(Region) + (uint64_t)I * Pages * P16K;
    G[RSI] = A(Data) + 0x40 * I; G[R8] = Pages; G[R9] = M;
    SetRegs(R[I].T, A(Loops), A(Stacks) + (I + 1) * 0x10000 - 64, G);
  }
  uint64_t T0 = NowNs();
  for (int I = 0; I < Threads; ++I) pthread_create(&R[I].P, NULL, RunThread, &R[I]);
  int Ok = 1;
  uint64_t Bad = 0, Done = 0;
  for (int I = 0; I < Threads; ++I) {
    pthread_join(R[I].P, NULL);
    uint64_t D, B;
    memcpy(&D, Data + 0x40 * I, 8);
    memcpy(&B, Data + 0x40 * I + 8, 8);
    Done += D; Bad += B;
    if (B) { uint64_t Where; memcpy(&Where, Data + 0x40 * I + 16, 8); printf("thread %d: %llu stale, last at %#llx = region page %llu offset %#llx (region %#llx)\n", I, (unsigned long long)B, (unsigned long long)Where, (unsigned long long)((Where - A(Region)) / P16K), (unsigned long long)((Where - A(Region)) % P16K), (unsigned long long)A(Region)); }
    Ok &= R[I].Stop.reason == FEXMAC_STOP_HALT && D == Pages * M;
  }
  printf("%d threads x %llu pages x %u: %llu iterations, %llu stale, %.1f ms, code writes %llu\n", Threads, (unsigned long long)Pages, M, (unsigned long long)Done,
         (unsigned long long)Bad, (NowNs() - T0) / 1e6, (unsigned long long)fexmac_memory_code_write_count(C));
  char W[128];
  snprintf(W, sizeof(W), "multiwalk threads=%d shared=%d: %llu stale", Threads, Shared, (unsigned long long)Bad);
  return Verdict(Ok && Bad == 0, W);
}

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
  int Expect; /* 0 no fault, 1 read, 2 write; for limit READ, reads never fault */
};
static int TestAccess3(int Limit) {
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
    {"vmaskmovps [rdi] mask all ones", "c5 f5 76 c9 c4 e2 75 2e 07", 2},
    {"vpmaskmovd [rdi] mask all ones", "c5 f5 76 c9 c4 e2 75 8e 07", 2},
    {"maskmovdqu mask all ones", "66 0f 76 c9 66 0f f7 c1", 2},
    {"fxsave [rdi]", "0f ae 07", 2},
    {"fst qword [rdi]", "dd 17", 2},
    {"movnti [rdi],rax", "48 0f c3 07", 2},
    {"bts [rdi],rax (non-atomic rmw)", "48 0f ab 07", 2},
    {"lock bts [rdi],rax", "f0 48 0f ab 07", 2},
    {"setz [rdi]", "0f 94 07", 2},
    {"stosb", "aa", 2},
    {"vmovntdq [rdi],ymm0", "c5 fd e7 07", 2},
    {"inc qword [rdi] (rmw)", "48 ff 07", 2},
    {"lock inc qword [rdi]", "f0 48 ff 07", 2},
    {"cmpxchg8b [rdi] failing (non-lock)", "0f c7 0f", 2},
    {"movsb (rsi=page)", "48 87 f7 a4 48 87 f7", 1},
    {"lodsb (rsi=page)", "48 87 f7 ac 48 87 f7", 1},
    {"cmpsb (rsi=page,rdi=other)", "48 87 f7 a6 48 87 f7", 1},
    {"pop qword [rdi]", "8f 07", 2},
    {"add rax,[rdi] (load operand)", "48 03 07", 1},
    {"vpgatherdd ymm2,[rdi+ymm3*1],ymm1", "c5 e5 ef db c5 f5 76 c9 c4 e2 75 90 14 1f", 1},
    {"vpbroadcastd ymm0,[rdi]", "c4 e2 7d 58 07", 1},
    {"xsave [rdi] (edx:eax=1)", "48 31 d2 b8 01 00 00 00 0f ae 27", 2},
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
    int Got = atomic_load(&AccFaults) == 0 ? 0 : atomic_load(&AccLast) == FEXMAC_ACCESS_READ ? 1 : atomic_load(&AccLast) == FEXMAC_ACCESS_WRITE ? 2 : 9;
    int Ok = S.reason == FEXMAC_STOP_HALT && Got == Want;
    Bad += !Ok;
    printf("%-58s stop %-11s faults %d access %d (want %s) %s\n", Cases[I].Name, StopName(S.reason), atomic_load(&AccFaults), atomic_load(&AccLast),
           Want == 0 ? "none" : Want == 1 ? "read" : "write", Ok ? "ok" : "MISMATCH");
    fexmac_thread_destroy(T);
  }
  char W[64];
  snprintf(W, sizeof(W), "access limit=%s: %d mismatches", Limit ? "READ" : "NONE", Bad);
  return Verdict(Bad == 0, W);
}


/* ---------------------------------------------------------------------------------
 * watchsmc <threads> <iters> <us>: the author's mc-smc-shared-page-watched with the stop
 * printed: threads rewrite and call their slot on code host page 1 (separate 4K pages);
 * a host thread re-arms a write-watch (limit READ) on page 1 every <us> microseconds; the
 * embedder's handler lifts it. Every store is allowed: a guest fault is a misreport. */
static uint8_t* WSPage;
static fexmac_context* WSContext;
static _Atomic int WSStop;
static _Atomic uint64_t WSFaults;
static int WSUs;
static void WSHandler(int Signal, siginfo_t* Info, void* Uc) {
  if (A(Info->si_addr) >= A(WSPage) && A(Info->si_addr) < A(WSPage) + P16K) {
    atomic_fetch_add(&WSFaults, 1);
    fexmac_memory_limit(WSContext, A(WSPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static void* WSWatcher(void* Arg) {
  (void)Arg;
  while (!atomic_load(&WSStop)) { fexmac_memory_limit(WSContext, A(WSPage), P16K, FEXMAC_PROT_READ); usleep((unsigned)WSUs); }
  return NULL;
}
static int TestWatchSMC(int Threads, uint64_t Iters, int Us) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = WSHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, NULL);
  sigaction(SIGBUS, &Act, NULL);
  WSUs = Us;
  fexmac_context* C = NewContext();
  WSContext = C;
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(16 * 0x10000);
  WSPage = Code + P16K;
  struct Runner R[16];
  uint8_t* Entry[16];
  uint8_t* Slot[16];
  for (int I = 0; I < Threads; ++I) {
    Entry[I] = Code + I * 0x100; Slot[I] = WSPage + (I % 4) * 0x1000 + (I / 4) * 0x40;
    Slot[I][0] = 0xB8; memset(Slot[I] + 1, 0, 4); Slot[I][5] = 0xC3;
    WriteJitLoop(Entry[I]);
  }
  Map(C, Code, 2 * P16K, 7);
  Map(C, Data, P16K, 3);
  Map(C, Stacks, 16 * 0x10000, 3);
  for (int I = 0; I < Threads; ++I) {
    fexmac_thread_create(C, &R[I].T);
    uint64_t G[16] = {0};
    G[RDI] = A(Slot[I]); G[RSI] = A(Data + I * 0x40); G[RCX] = Iters;
    SetRegs(R[I].T, A(Entry[I]), A(Stacks) + (I + 1) * 0x10000 - 64, G);
  }
  pthread_t W;
  pthread_create(&W, NULL, WSWatcher, NULL);
  for (int I = 0; I < Threads; ++I) pthread_create(&R[I].P, NULL, RunThread, &R[I]);
  int Ok = 1;
  for (int I = 0; I < Threads; ++I) {
    pthread_join(R[I].P, NULL);
    uint64_t Done, Bad;
    memcpy(&Done, Data + I * 0x40, 8);
    memcpy(&Bad, Data + I * 0x40 + 8, 8);
    fexmac_stop* S = &R[I].Stop;
    fexmac_x86_state X = GetState(R[I].T);
    printf("thread %d: stop %s at %#llx (slot %#llx entry %#llx) trap %u access %u fault %#llx signal %d reserved %u; %llu iterations, %llu stale; rcx %llu\n", I,
           StopName(S->reason), (unsigned long long)S->instruction_address, (unsigned long long)A(Slot[I]), (unsigned long long)A(Entry[I]), S->trap_number, S->access,
           (unsigned long long)S->fault_address, S->signal, S->reserved, (unsigned long long)Done, (unsigned long long)Bad, (unsigned long long)X.gpr[RCX]);
    Ok &= S->reason == FEXMAC_STOP_HALT && Bad == 0 && Done == Iters;
  }
  atomic_store(&WSStop, 1);
  pthread_join(W, NULL);
  printf("watch faults %llu, code writes %llu\n", (unsigned long long)atomic_load(&WSFaults), (unsigned long long)fexmac_memory_code_write_count(C));
  return Verdict(Ok, "watchsmc: every allowed store completed, no stale code");
}

static const struct {
  const char* Args;
  const char* Env;
  unsigned Seconds;
} Standing3[] = {
  {"xrace 1000 0xfff 100", NULL, 120},   {"xrace 1000 0xff 0", NULL, 120},   {"ripdata 0", NULL, 60},
  {"ripdata 1", NULL, 60},               {"ewindow 200 1000", NULL, 120},    {"ewindow 200 1000", "REV3_NOIDLE=1", 120},
  {"multiwalk 2 200 20 1", NULL, 120},   {"multiwalk 8 200 20 1", NULL, 180}, {"multiwalk 4 200 20 0", NULL, 180},
  {"watchsmc 2 20000 50", NULL, 120},    {"watchsmc 4 20000 50", NULL, 120}, {"fetchmid 0", "REV_OPT=SMCCHECKS=full", 60},
  {"fetchmid 1", "REV_OPT=SMCCHECKS=full", 60}, {"fetchmid 2", "REV_OPT=SMCCHECKS=full", 60}, {"fetchmid 3", "REV_OPT=SMCCHECKS=full", 60},
  {"released 0", NULL, 60},              {"released 1", NULL, 120},
};

static int RunStanding3(const char* Self) {
  int Failed = 0;
  const int Count = (int)(sizeof(Standing3) / sizeof(Standing3[0]));
  for (int I = 0; I < Count; ++I) {
    char Command[1024];
    snprintf(Command, sizeof(Command), "%s %s perl -e 'alarm %u; exec {$ARGV[0]} @ARGV' '%s' %s 2>&1", Standing3[I].Env ? "env" : "",
             Standing3[I].Env ? Standing3[I].Env : "", Standing3[I].Seconds, Self, Standing3[I].Args);
    printf("%s%s%s\n", Standing3[I].Env ? Standing3[I].Env : "", Standing3[I].Env ? " " : "", Standing3[I].Args);
    FILE* Out = popen(Command, "r");
    char Line[2048];
    int Passed = 0;
    while (Out && fgets(Line, sizeof(Line), Out)) {
      printf("  %s", Line);
      if (!strncmp(Line, "RESULT: PASS", 12)) Passed = 1;
    }
    const int Status = Out ? pclose(Out) : -1;
    if (!Passed || Status != 0) {
      printf("  FAIL: %s (status %d)\n", Standing3[I].Args, Status);
      ++Failed;
    } else {
      printf("  ok  : %s\n", Standing3[I].Args);
    }
  }
  printf("%s: %d subtests, %d failed\n", Failed ? "FAIL" : "PASS", Count, Failed);
  return Failed ? 1 : 0;
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc < 2) return RunStanding3(argv[0]);
  const char* T = argv[1];
  if (!strcmp(T, "xrace")) return TestXRace(strtoull(argv[2], 0, 0), (uint32_t)strtoul(argv[3], 0, 0), argc > 4 ? atoi(argv[4]) : 100);
  if (!strcmp(T, "fetchmid")) return TestFetchMid(atoi(argv[2]));
  if (!strcmp(T, "ripdata")) return TestRipData(atoi(argv[2]));
  if (!strcmp(T, "llsame")) return TestLLSame(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
  if (!strcmp(T, "released")) return TestReleased(atoi(argv[2]));
  if (!strcmp(T, "createrace")) return TestCreateRace(atoi(argv[2]), strtoull(argv[3], 0, 0));
  if (!strcmp(T, "ewindow")) return TestEWindow(atoi(argv[2]), atoi(argv[3]));
  if (!strcmp(T, "multiwalk")) return TestMultiWalk(atoi(argv[2]), strtoull(argv[3], 0, 0), (uint32_t)atoi(argv[4]), atoi(argv[5]));
  if (!strcmp(T, "access3")) return TestAccess3(atoi(argv[2]));
  if (!strcmp(T, "watchsmc")) return TestWatchSMC(atoi(argv[2]), strtoull(argv[3], 0, 0), atoi(argv[4]));
  fprintf(stderr, "unknown test\n");
  return 2;
}
