/* SPDX-License-Identifier: MIT */
/* The second review of round 5, 1a (reviewer B): probes of the fused copy stub, adopted.
 *
 *   review1b pair
 *       Two SEPARATE guest instructions, a load into a register then a store of that
 *       register (mov rax,[rsi]; mov [rdi],rax and variants). Run 1: source misaligned
 *       (crossing 16 bytes), destination fine: does the load's fault make a FUSED stub?
 *       Run 2 (same translation): source misaligned, destination in a read-only page: the
 *       fault must be reported at the SECOND instruction with rax already loaded.
 *       Run 3: source in a PROT_NONE page: the fault at the FIRST instruction, rax untouched.
 */
#define _DARWIN_C_SOURCE
#include "TestSupport.h"
#include "fexmac_testing.h"

#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <time.h>
#include <pthread/qos.h>

static _Atomic uint64_t AlignPCs[64];
static _Atomic uint32_t AlignCount;
static void FaultHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* Context = (ucontext_t*)RawContext;
  const uint32_t ESR = Context->uc_mcontext->__es.__esr;
  const uint64_t PC = Context->uc_mcontext->__ss.__pc;
  if (fexmac_handle_fault(Signal, Info, RawContext)) {
    if ((ESR & 0x3F) == 0x21) {
      uint32_t I = atomic_fetch_add(&AlignCount, 1);
      if (I < 64) atomic_store(&AlignPCs[I], PC);
    }
    return;
  }
  fprintf(stderr, "UNCLAIMED signal %d pc 0x%llx addr %p esr 0x%x\n", Signal, (unsigned long long)PC, Info->si_addr, ESR);
  signal(Signal, SIG_DFL);
}
static void InstallHandler(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = FaultHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&Action.sa_mask);
  sigaction(SIGBUS, &Action, NULL);
  sigaction(SIGSEGV, &Action, NULL);
}

static int64_t BTargetOf(uint64_t At, uint32_t W) {
  if ((W & 0xFC000000u) != 0x14000000u) return -1;
  return (int64_t)At + (int64_t)((int32_t)(W << 6) >> 6) * 4;
}

typedef struct {
  const char* Name;
  uint8_t Code[16];
  size_t Len;
  size_t SecondAt; /* offset of the store instruction */
  int Reg;         /* the register loaded and stored */
  uint64_t Mask;   /* bytes moved */
} Pair;

static const Pair Pairs[] = {
  {"mov rax,[rsi]; mov [rdi],rax", {0x48, 0x8B, 0x06, 0x48, 0x89, 0x07, 0xF4}, 7, 3, RAX, ~0ull},
  {"mov rcx,[rsi]; mov [rdi],rcx", {0x48, 0x8B, 0x0E, 0x48, 0x89, 0x0F, 0xF4}, 7, 3, RCX, ~0ull},
  {"mov eax,[rsi]; mov [rdi],eax", {0x8B, 0x06, 0x89, 0x07, 0xF4}, 5, 2, RAX, 0xFFFFFFFFull},
  {"mov rax,[rsi+8]; mov [rdi+16],rax", {0x48, 0x8B, 0x46, 0x08, 0x48, 0x89, 0x47, 0x10, 0xF4}, 9, 4, RAX, ~0ull},
  {"mov ax,[rsi]; mov [rdi],ax", {0x66, 0x8B, 0x06, 0x66, 0x89, 0x07, 0xF4}, 7, 3, RAX, 0xFFFFull},
  {"movzx eax,word [rsi]; mov [rdi],ax", {0x0F, 0xB7, 0x06, 0x66, 0x89, 0x07, 0xF4}, 7, 3, RAX, 0xFFFFull},
};

static const fexmac_option ScalarOptions[] = {{"TSOENABLED", "1"}};

static int RunPair(int Verbose) {
  InstallHandler();
  const size_t Page = (size_t)getpagesize();
  int Bad = 0;
  for (size_t p = 0; p < sizeof(Pairs) / sizeof(Pairs[0]); ++p) {
    const Pair* P = &Pairs[p];
    fexmac_context* Context = CreateContextWithOptions(ScalarOptions, 1, NULL, NULL);
    uint8_t* Code = MapGuestMemory(0x4000);
    memcpy(Code, P->Code, P->Len);
    uint8_t* Data = MapGuestMemory(4 * Page);
    uint8_t* ReadOnly = Data + 2 * Page;
    uint8_t* None = Data + 3 * Page;
    for (size_t i = 0; i < 2 * Page; ++i) Data[i] = (uint8_t)(i * 7 + 1);
    mprotect(ReadOnly, Page, PROT_READ);
    mprotect(None, Page, PROT_NONE);
    const int SrcDisp = (P->Code[2] == 0x46) ? 8 : 0;
    const int DstDisp = (P->Code[2] == 0x46) ? 16 : 0;
    /* run 1: source misaligned (12 mod 16 minus displacement), destination fine */
    atomic_store(&AlignCount, 0);
    fexmac_thread* T = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, 0);
    fexmac_x86_state S = GetState(T);
    const int Bytes = P->Mask == ~0ull ? 8 : P->Mask == 0xFFFFFFFFull ? 4 : 2;
    uint8_t* Src = Data + 0x100 + 16 - Bytes / 2;
    uint8_t* Dst = Data + 0x800;
    S.gpr[RSI] = (uint64_t)(uintptr_t)(Src - SrcDisp);
    S.gpr[RDI] = (uint64_t)(uintptr_t)(Dst - DstDisp);
    S.gpr[RAX] = S.gpr[RCX] = 0x1111111111111111ull;
    SetState(T, &S);
    fexmac_stop Stop = Run(T);
    uint64_t Made = 0, Reused = 0, Emul = 0;
    fexmac_testing_backpatch_counts(&Made, &Reused, &Emul);
    uint64_t SrcVal, DstVal;
    memcpy(&SrcVal, Src, 8);
    memcpy(&DstVal, Dst, 8);
    const int Run1Ok = Stop.reason == FEXMAC_STOP_HALT && ((SrcVal ^ DstVal) & P->Mask) == 0;
    /* inspect the site */
    int Fused = 0;
    const uint32_t N = atomic_load(&AlignCount);
    uint64_t SitePC = N ? atomic_load(&AlignPCs[0]) : 0;
    if (SitePC) {
      const uint32_t* W = (const uint32_t*)(uintptr_t)SitePC;
      const int64_t Stub = BTargetOf(SitePC - 4, W[-1]);
      if (Stub > 0) {
        const uint32_t* St = (const uint32_t*)(uintptr_t)Stub;
        Fused = St[4] == 0x0000FE59u;
        printf("  site 0x%llx: %08x [%08x] %08x %08x; stub %08x %08x %08x %08x %08x\n", (unsigned long long)SitePC, W[-1], W[0], W[1], W[2], St[0], St[1],
               St[2], St[3], St[4]);
      } else {
        printf("  site 0x%llx: slot %08x (no B)\n", (unsigned long long)SitePC, W[-1]);
      }
    }
    fexmac_thread_destroy(T);
    /* run 2: source misaligned, destination read-only (through the stub, if fused) */
    T = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, 0);
    S = GetState(T);
    S.gpr[RSI] = (uint64_t)(uintptr_t)(Src - SrcDisp);
    S.gpr[RDI] = (uint64_t)(uintptr_t)(ReadOnly + 0x40 - DstDisp);
    S.gpr[RAX] = S.gpr[RCX] = 0x1111111111111111ull;
    SetState(T, &S);
    Stop = Run(T);
    fexmac_x86_state S2 = GetState(T);
    const uint64_t RegVal = S2.gpr[P->Reg];
    const int Run2Ok = Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.access == FEXMAC_ACCESS_WRITE &&
                       Stop.fault_address == (uint64_t)(uintptr_t)(ReadOnly + 0x40) && S2.rip == (uint64_t)(uintptr_t)(Code + P->SecondAt) &&
                       ((RegVal ^ SrcVal) & P->Mask) == 0;
    printf("  run2: reason %d access %u addr 0x%llx (want 0x%llx) rip +%lld (want +%zu) reg 0x%llx (src 0x%llx)\n", Stop.reason, Stop.access,
           (unsigned long long)Stop.fault_address, (unsigned long long)(uintptr_t)(ReadOnly + 0x40),
           (long long)(S2.rip - (uint64_t)(uintptr_t)Code), P->SecondAt, (unsigned long long)RegVal, (unsigned long long)SrcVal);
    fexmac_thread_destroy(T);
    /* run 3: source crossing into PROT_NONE (misaligned), destination fine: fault at the first */
    T = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, 0);
    S = GetState(T);
    S.gpr[RSI] = (uint64_t)(uintptr_t)(None - Bytes / 2 - SrcDisp);
    S.gpr[RDI] = (uint64_t)(uintptr_t)(Dst - DstDisp);
    S.gpr[RAX] = S.gpr[RCX] = 0x1111111111111111ull;
    SetState(T, &S);
    Stop = Run(T);
    S2 = GetState(T);
    const int Run3Ok = Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.access == FEXMAC_ACCESS_READ && S2.rip == (uint64_t)(uintptr_t)Code &&
                       S2.gpr[P->Reg] == 0x1111111111111111ull;
    if (Stop.reason == FEXMAC_STOP_GUEST_FAULT) memcpy(&DstVal, Dst, 8);
    printf("  run3: reason %d access %u addr 0x%llx rip +%lld reg 0x%llx\n", Stop.reason, Stop.access, (unsigned long long)Stop.fault_address,
           (long long)(S2.rip - (uint64_t)(uintptr_t)Code), (unsigned long long)S2.gpr[P->Reg]);
    fexmac_thread_destroy(T);
    uint64_t Made2 = 0, Reused2 = 0, Emul2 = 0;
    fexmac_testing_backpatch_counts(&Made2, &Reused2, &Emul2);
    printf("%s: %s: run1 %s, fused stub %s, run2 (store fault through stub) %s, run3 %s; stubs made %llu reused %llu emulated %llu\n",
           (Run1Ok && Run2Ok && Run3Ok) ? "PASS" : "FAIL", P->Name, Run1Ok ? "ok" : "WRONG", Fused ? "YES" : "no", Run2Ok ? "ok" : "WRONG",
           Run3Ok ? "ok" : "WRONG", (unsigned long long)Made2, (unsigned long long)Reused2, (unsigned long long)Emul2);
    Bad += !(Run1Ok && Run2Ok && Run3Ok);
    (void)Verbose;
    fexmac_context_destroy(Context);
  }
  return Bad ? 1 : 0;
}


static _Atomic uint64_t FusedMade, PlainMade;
static void TraceHook(int Step, uintptr_t Address) {
  if (Step == 2) {
    const uint32_t* S = (const uint32_t*)Address;
    if (S[4] == 0x0000FE59u && (S[3] & 0xFC000000u) == 0x14000000u) atomic_fetch_add(&FusedMade, 1);
    else atomic_fetch_add(&PlainMade, 1);
  }
}
/* ---- copymix ----
 * Each thread loops: [src] = r8; copy [src] -> [dst] (two movs, or rep movs of one
 * element, DF 0 or 1); read [dst] back; it and the copied register must equal r8, else
 * rbx = 1 and halt. src alternates aligned/misaligned every iteration, dst every second
 * iteration; threads start in different phases, so while one thread patches a site the
 * others are executing the same site in every other combination. A fresh translation
 * every round. */
typedef struct {
  fexmac_context* Context;
  uint64_t RIP, RSI, RDI, R10, R11, R8;
  _Atomic int* Arrived;
  int Count;
  int Reason;
  uint64_t RBX, R8Out;
} CRacer;

static double NowS(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (double)T.tv_sec + (double)T.tv_nsec * 1e-9;
}

static void* CRun(void* Arg) {
  CRacer* R = Arg;
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  fexmac_thread* T = CreateThreadAt(R->Context, R->RIP, 0);
  fexmac_x86_state S = GetState(T);
  S.gpr[RSI] = R->RSI;
  S.gpr[RDI] = R->RDI;
  S.gpr[10] = R->R10;
  S.gpr[11] = R->R11;
  S.gpr[8] = R->R8;
  S.gpr[RBX] = 0;
  S.rflags = 0x202;
  SetState(T, &S);
  atomic_fetch_add(R->Arrived, 1);
  while (atomic_load(R->Arrived) < R->Count) {
  }
  fexmac_stop Stop = Run(T);
  R->Reason = Stop.reason;
  S = GetState(T);
  R->RBX = S.gpr[RBX];
  R->R8Out = S.gpr[8];
  fexmac_thread_destroy(T);
  return NULL;
}

static size_t B(uint8_t* C, size_t N, const char* Hex) {
  while (*Hex) {
    while (*Hex == ' ') ++Hex;
    if (!*Hex) break;
    unsigned V;
    sscanf(Hex, "%2x", &V);
    C[N++] = (uint8_t)V;
    Hex += 2;
  }
  return N;
}

/* Form: 0 pair 8 bytes, 1 pair 4 bytes, 2 rep movsq, 3 rep movsd, 4 rep movsq DF=1, 5 rep movsd DF=1 */
static size_t WriteCopy(uint8_t* C, int Form) {
  size_t N = 0;
  const int Four = Form == 1 || Form == 3 || Form == 5;
  const int Down = Form == 4 || Form == 5;
  if (Down) N = B(C, N, "FD"); /* std */
  const size_t Top = N;
  N = B(C, N, Four ? "44 89 06" : "4C 89 06"); /* mov [rsi], r8(d) */
  if (Form <= 1) {
    N = B(C, N, Four ? "8B 06 89 07" : "48 8B 06 48 89 07"); /* mov rax,[rsi]; mov [rdi],rax */
  } else {
    N = B(C, N, "B9 01 00 00 00");          /* mov ecx, 1 */
    N = B(C, N, Four ? "F3 A5" : "F3 48 A5"); /* rep movs */
    if (Down) {
      N = B(C, N, Four ? "48 83 C6 04 48 83 C7 04" : "48 83 C6 08 48 83 C7 08");
    } else {
      N = B(C, N, Four ? "48 83 EE 04 48 83 EF 04" : "48 83 EE 08 48 83 EF 08");
    }
    N = B(C, N, Four ? "8B 06" : "48 8B 06"); /* mov rax, [rsi] (the source, for the second compare) */
  }
  N = B(C, N, Four ? "8B 17 44 39 C2" : "48 8B 17 4C 39 C2"); /* mov rdx,[rdi]; cmp rdx,r8 */
  N = B(C, N, "75 00");
  const size_t J1 = N - 1;
  N = B(C, N, Four ? "44 39 C0" : "4C 39 C0"); /* cmp rax, r8 */
  N = B(C, N, "75 00");
  const size_t J2 = N - 1;
  N = B(C, N, "4C 31 D6 41 F6 C0 01 75 03 4C 31 DF"); /* xor rsi,r10; test r8b,1; jnz +3; xor rdi,r11 */
  N = B(C, N, "49 FF C8 75 00");                     /* dec r8; jnz top */
  C[N - 1] = (uint8_t)(int8_t)((int)Top - (int)N);
  if (Down) N = B(C, N, "FC");
  N = B(C, N, "F4");
  const size_t Fail = N;
  N = B(C, N, "FC BB 01 00 00 00 F4"); /* cld; mov ebx,1; hlt */
  C[J1] = (uint8_t)(Fail - (J1 + 1));
  C[J2] = (uint8_t)(Fail - (J2 + 1));
  return N;
}

static const fexmac_option StrOptions[] = {{"TSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"}};
static const fexmac_option BestOpts[] = {{"TSOENABLED", "1"},     {"VECTORTSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"},
                                         {"VECTORTSOSPLIT", "3"}, {"TSOBARRIERMERGE", "1"},  {"MEMCPYSETTSOWIDE", "1"},
                                         {"VECTORTSOPREFETCH", "1"}};

static int RunCopyMix(int Form, int Rounds, int Threads, int Best, uint64_t Iter) {
  InstallHandler();
  fexmac_context* Context = Best ? CreateContextWithOptions(BestOpts, 7, NULL, NULL) : CreateContextWithOptions(StrOptions, 2, NULL, NULL);
  uint8_t* Code = MapGuestMemory((size_t)Rounds * 0x100);
  uint8_t* Data = MapGuestMemory(0x10000);
  const int Width = (Form == 1 || Form == 3 || Form == 5) ? 4 : 8;
  const int Mis = 16 - Width / 2;
  int Wrong = 0;
  uint64_t M0, R0, E0, M1, R1, E1;
  fexmac_testing_backpatch_counts(&M0, &R0, &E0);
  fexmac_testing_set_backpatch_trace(TraceHook);
  for (int r = 0; r < Rounds; ++r) {
    uint8_t* C = Code + (size_t)r * 0x100;
    WriteCopy(C, Form);
    _Atomic int Arrived = 0;
    CRacer A[16];
    pthread_t H[16];
    for (int t = 0; t < Threads; ++t) {
      uint8_t* Cell = Data + 0x1000 + (size_t)t * 0x400;
      memset(Cell, 0, 0x400);
      const uint64_t SA = (uint64_t)(uintptr_t)(Cell + 0x100), SM = (uint64_t)(uintptr_t)(Cell + 0x140 + Mis);
      const uint64_t DA = (uint64_t)(uintptr_t)(Cell + 0x200), DM = (uint64_t)(uintptr_t)(Cell + 0x240 + Mis);
      const int Phase = (t + r) & 3;
      A[t] = (CRacer) {Context, (uint64_t)(uintptr_t)C, (Phase & 1) ? SM : SA, (Phase & 2) ? DM : DA, SA ^ SM, DA ^ DM, Iter + (uint64_t)(t & 1),
                       &Arrived, Threads, 0, 0, 0};
      pthread_create(&H[t], NULL, CRun, &A[t]);
    }
    for (int t = 0; t < Threads; ++t) {
      pthread_join(H[t], NULL);
      if (A[t].Reason != FEXMAC_STOP_HALT || A[t].RBX != 0 || A[t].R8Out != 0) {
        if (Wrong < 10) {
          fprintf(stderr, "round %d thread %d: reason %d rbx %llu r8 %llu\n", r, t, A[t].Reason, (unsigned long long)A[t].RBX,
                  (unsigned long long)A[t].R8Out);
        }
        ++Wrong;
      }
    }
  }
  fexmac_testing_backpatch_counts(&M1, &R1, &E1);
  printf("copymix form %d (%s), %s, %d threads x %d rounds x %llu iterations: wrong %d; stubs made %llu reused %llu emulated %llu\n", Form,
         Form == 0 ? "mov pair 8" : Form == 1 ? "mov pair 4" : Form == 2 ? "rep movsq" : Form == 3 ? "rep movsd" : Form == 4 ? "rep movsq DF=1" : "rep movsd DF=1",
         Best ? "best full" : "string ordering", Threads, Rounds, (unsigned long long)Iter, Wrong, (unsigned long long)(M1 - M0),
         (unsigned long long)(R1 - R0), (unsigned long long)(E1 - E0));
  printf("  fused stubs made %llu, 16-byte stubs made %llu\n", (unsigned long long)atomic_load(&FusedMade), (unsigned long long)atomic_load(&PlainMade));
  printf("%s\n", Wrong == 0 ? "PASS" : "FAIL");
  fexmac_context_destroy(Context);
  return Wrong ? 1 : 0;
}

/* ---- lifetimes ----
 * N guest-thread lifetimes, each on its own host thread: the guest copies a misaligned
 * qword (alignment fault, then through the fused stub), calls a host-call point, then
 * loads from an unmapped page (a guest fault ends it). Prints virtual size, resident size
 * and the total mapped by regions every 10,000. */
#include <mach/mach.h>
#include <mach/mach_vm.h>
static uint64_t MappedTotal(void) {
  uint64_t Total = 0;
  mach_vm_address_t Address = 0;
  for (;;) {
    mach_vm_size_t Size = 0;
    natural_t Depth = 0;
    vm_region_submap_info_data_64_t Info;
    mach_msg_type_number_t Count = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(mach_task_self(), &Address, &Size, &Depth, (vm_region_recurse_info_t)&Info, &Count) != KERN_SUCCESS) break;
    Total += Size;
    Address += Size;
  }
  return Total;
}
static void VmInfo(uint64_t* Virt, uint64_t* Resident, uint64_t* Footprint) {
  task_vm_info_data_t I;
  mach_msg_type_number_t C = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&I, &C);
  *Virt = I.virtual_size;
  *Resident = I.resident_size;
  *Footprint = I.phys_footprint;
}
static _Atomic uint64_t HostCalls;
static fexmac_host_call_action HostFn(fexmac_thread* T, fexmac_host_call* Call, void* U) {
  (void)T; (void)U;
  atomic_fetch_add(&HostCalls, 1);
  Call->rax = Call->args[0] + 1;
  return FEXMAC_HOST_CALL_RETURN;
}
typedef struct {
  fexmac_context* Context;
  uint64_t RIP, RSP, RSI, RDI, Hole;
  int Ok;
} LArgs;
static void* OneLife(void* Arg) {
  LArgs* A = Arg;
  fexmac_thread* T = CreateThreadAt(A->Context, A->RIP, A->RSP);
  if (!T) { A->Ok = 0; return NULL; }
  fexmac_x86_state S = GetState(T);
  S.gpr[RSI] = A->RSI;
  S.gpr[RDI] = A->RDI;
  S.gpr[RDX] = A->Hole;
  SetState(T, &S);
  fexmac_stop Stop = Run(T);
  S = GetState(T);
  A->Ok = Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.fault_address == A->Hole && S.gpr[RAX] == 8;
  fexmac_thread_destroy(T);
  return NULL;
}
/* Round 5 integration (R1B_CHURN=1): the lifetimes run beside three host threads that use
 * the paths the other round 5 branches added on the same context: the guest memory is
 * registered; one thread limits a page to no access and lifts it and announces changes of
 * it (fexmac_memory_limit, fexmac_memory_changed: both walk the context's threads from a
 * path that may run in a signal handler), one announces changes of the code page and waits
 * for them (every thread's safe point), one adds and removes a host-call point (the
 * registry's sites are kept until the context is destroyed). Thread creation and
 * destruction race all three; the virtual size must stay flat as without them. */
typedef struct {
  fexmac_context* Context;
  uint64_t Code, Extra, Point2;
  unsigned PauseUs; /* R1B_CHURN_PAUSE_US: the registry churner's pause between changes */
  _Atomic int Stop;
  _Atomic uint64_t Limits, Announcements, Waits, Registry, Errors;
} Churners;
static void* LimitChurn(void* Arg) {
  Churners* C = Arg;
  while (!atomic_load(&C->Stop)) {
    if (fexmac_memory_limit(C->Context, C->Extra, 0x4000, FEXMAC_PROT_NONE) != FEXMAC_OK ||
        fexmac_memory_limit(C->Context, C->Extra, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE) != FEXMAC_OK ||
        fexmac_memory_changed(C->Context, C->Extra, 0x4000) != FEXMAC_OK) {
      atomic_fetch_add(&C->Errors, 1);
    }
    atomic_fetch_add(&C->Limits, 1);
  }
  return NULL;
}
static void* AnnounceChurn(void* Arg) {
  Churners* C = Arg;
  while (!atomic_load(&C->Stop)) {
    if (fexmac_memory_changed(C->Context, C->Code, 0x4000) != FEXMAC_OK || fexmac_memory_changed_wait(C->Context) != FEXMAC_OK) {
      atomic_fetch_add(&C->Errors, 1);
    }
    atomic_fetch_add(&C->Waits, 1);
    usleep(200);
  }
  return NULL;
}
static void* RegistryChurn(void* Arg) {
  Churners* C = Arg;
  while (!atomic_load(&C->Stop)) {
    if (fexmac_host_call_add(C->Context, C->Point2, HostFn, NULL) != FEXMAC_OK || fexmac_host_call_remove(C->Context, C->Point2) != FEXMAC_OK) {
      atomic_fetch_add(&C->Errors, 1);
    }
    atomic_fetch_add(&C->Registry, 1);
    if (C->PauseUs) {
      usleep(C->PauseUs);
    }
  }
  return NULL;
}

static int RunLifetimes(int Total) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  InstallHandler();
  fexmac_context* Context = CreateContextWithOptions(ScalarOptions, 1, NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x4000);
  uint8_t* Data = MapGuestMemory(0x10000);
  uint8_t* Hole = MapGuestMemory(0x4000);
  mprotect(Hole, 0x4000, PROT_NONE);
  const uint64_t Point = (uint64_t)(uintptr_t)Code + 0x2000;
  if (fexmac_host_call_add(Context, Point, HostFn, NULL) != FEXMAC_OK) { printf("host_call_add failed\n"); return 2; }
  const char* ChurnEnv = getenv("R1B_CHURN");
  const int Churn = ChurnEnv ? atoi(ChurnEnv) : 0; /* 1 (or any odd mask) the limit churner, 2 the announcer, 4 the registry churner; 7 all */
  Churners Ch;
  memset(&Ch, 0, sizeof(Ch));
  pthread_t ChurnThreads[3];
  if (Churn) {
    uint8_t* Extra = MapGuestMemory(0x4000);
    Ch.Context = Context;
    Ch.Code = (uint64_t)(uintptr_t)Code;
    Ch.Extra = (uint64_t)(uintptr_t)Extra;
    Ch.Point2 = (uint64_t)(uintptr_t)Code + 0x3000;
    Ch.PauseUs = getenv("R1B_CHURN_PAUSE_US") ? (unsigned)atoi(getenv("R1B_CHURN_PAUSE_US")) : 0;
    if (fexmac_memory_map(Context, Ch.Code, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC) != FEXMAC_OK ||
        fexmac_memory_map(Context, (uint64_t)(uintptr_t)Data, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE) != FEXMAC_OK ||
        fexmac_memory_map(Context, Ch.Extra, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE) != FEXMAC_OK) {
      printf("memory_map failed\n");
      return 2;
    }
    /* R1B_CHURN is a mask: 1 the limit churner, 2 the announcer, 4 the registry churner. */
    void* (*Mains[3])(void*) = {LimitChurn, AnnounceChurn, RegistryChurn};
    for (int i = 0; i < 3; ++i) {
      if (!(Churn & (1 << i)) || pthread_create(&ChurnThreads[i], NULL, Mains[i], &Ch) != 0) {
        ChurnThreads[i] = NULL;
      }
    }
    printf("churners: limits and announcements on a page, announcements of the code page with waits, a host-call point added and removed\n");
  }
  size_t N = 0;
  N = B(Code, N, "48 8B 06 48 89 07");          /* mov rax,[rsi]; mov [rdi],rax */
  N = B(Code, N, "BF 07 00 00 00");             /* mov edi, 7 */
  N = B(Code, N, "48 B8");                      /* mov rax, imm64 (Point) */
  memcpy(Code + N, &Point, 8); N += 8;
  N = B(Code, N, "FF D0");                      /* call rax */
  N = B(Code, N, "48 8B 0A");                   /* mov rcx, [rdx] (unmapped) */
  N = B(Code, N, "F4");
  int Ok = 0;
  uint64_t V0, R0, F0, M0 = MappedTotal();
  VmInfo(&V0, &R0, &F0);
  printf("start: virtual %.2f GB resident %.1f MB footprint %.1f MB mapped %.2f GB\n", V0 / 1e9, R0 / 1e6, F0 / 1e6, M0 / 1e9);
  for (int i = 1; i <= Total; ++i) {
    LArgs A = {Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Data + 0x8000), (uint64_t)(uintptr_t)(Data + 0x100 + 12),
               (uint64_t)(uintptr_t)(Data + 0x200 + (i & 1) * 12), (uint64_t)(uintptr_t)Hole, 0};
    pthread_t H;
    if (pthread_create(&H, NULL, OneLife, &A) != 0) { printf("pthread_create failed at %d\n", i); break; }
    pthread_join(H, NULL);
    Ok += A.Ok;
    if (i % 10000 == 0 || i == Total) {
      uint64_t V, R, F;
      VmInfo(&V, &R, &F);
      const uint64_t M = MappedTotal();
      uint64_t Made, Re, Em;
      fexmac_testing_backpatch_counts(&Made, &Re, &Em);
      printf("%d lifetimes (%d right): virtual %.2f GB resident %.1f MB footprint %.1f MB mapped %.2f GB; host calls %llu stubs %llu reused %llu\n", i, Ok,
             V / 1e9, R / 1e6, F / 1e6, M / 1e9, (unsigned long long)atomic_load(&HostCalls), (unsigned long long)Made, (unsigned long long)Re);
    }
  }
  if (Churn) {
    atomic_store(&Ch.Stop, 1);
    for (int i = 0; i < 3; ++i) {
      if (ChurnThreads[i]) {
        pthread_join(ChurnThreads[i], NULL);
      }
    }
    printf("churners: %llu limit rounds, %llu announce-and-wait rounds, %llu registry add/remove pairs, %llu errors\n",
           (unsigned long long)atomic_load(&Ch.Limits), (unsigned long long)atomic_load(&Ch.Waits), (unsigned long long)atomic_load(&Ch.Registry),
           (unsigned long long)atomic_load(&Ch.Errors));
    if (atomic_load(&Ch.Errors)) {
      Ok = -1;
    }
  }
  fexmac_context_destroy(Context);
  printf("%s\n", Ok == Total ? "PASS (check growth above)" : "FAIL");
  return Ok == Total ? 0 : 1;
}

/* ---- vafill <leave bytes> ----
 * A context and a first thread are made; then the address space is filled with PROT_NONE
 * reservations until mmap fails, and Leave bytes are given back in one hole. A thread is
 * then created on this host thread: it must either work or fail with
 * FEXMAC_ERROR_OUT_OF_MEMORY; nothing else (no crash). */
static int RunVaFill(uint64_t Leave) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  InstallHandler();
  fexmac_context* Context = CreateContextWithOptions(ScalarOptions, 1, NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x4000);
  Code[0] = 0xF4;
  fexmac_thread* First = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, 0);
  if (Run(First).reason != FEXMAC_STOP_HALT) { printf("first thread did not halt\n"); return 2; }
  uint64_t Reserved = 0;
  void* Last = NULL;
  uint64_t LastSize = 0;
  for (uint64_t Size = 1ull << 46; Size >= 16384; Size >>= 1) {
    for (;;) {
      void* P = mmap(NULL, Size, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
      if (P == MAP_FAILED) break;
      Reserved += Size;
      if (Size >= Leave && (Last == NULL || Size <= LastSize)) { Last = P; LastSize = Size; }
    }
  }
  if (Leave) {
    if (!Last) { printf("no region of %llu bytes to give back\n", (unsigned long long)Leave); return 2; }
    munmap(Last, Leave);
  }
  printf("reserved %.2f TB, gave back %llu bytes\n", Reserved / 1e12, (unsigned long long)Leave);
  fexmac_thread* T = NULL;
  const fexmac_result R = fexmac_thread_create(Context, &T);
  printf("fexmac_thread_create: %d (%s)\n", R, R == FEXMAC_OK ? "ok" : R == FEXMAC_ERROR_OUT_OF_MEMORY ? "out of memory" : "OTHER");
  int Ok = R == FEXMAC_ERROR_OUT_OF_MEMORY && T == NULL;
  if (R == FEXMAC_OK) {
    fexmac_x86_state S = GetState(T);
    S.rip = (uint64_t)(uintptr_t)Code;
    SetState(T, &S);
    fexmac_stop Stop = Run(T);
    printf("run: reason %d\n", Stop.reason);
    Ok = Stop.reason == FEXMAC_STOP_HALT;
    fexmac_thread_destroy(T);
  }
  /* and the existing thread still works */
  fexmac_x86_state S = GetState(First);
  S.rip = (uint64_t)(uintptr_t)Code;
  SetState(First, &S);
  const int FirstOk = Run(First).reason == FEXMAC_STOP_HALT;
  printf("first thread again: %s\n", FirstOk ? "halt" : "WRONG");
  printf("%s\n", Ok && FirstOk ? "PASS" : "FAIL");
  return Ok && FirstOk ? 0 : 1;
}

/* lifetimes-cross N: each guest thread created on a short-lived host thread (which exits,
 * giving its allocator heap back), then run and destroyed on the main thread. */
typedef struct { fexmac_context* Context; uint64_t RIP, RSP; fexmac_thread* Out; } CArgs;
static void* CreateOnly(void* Arg) {
  CArgs* A = Arg;
  A->Out = CreateThreadAt(A->Context, A->RIP, A->RSP);
  return NULL;
}
static int RunLifetimesCross(int Total) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  InstallHandler();
  fexmac_context* Context = CreateContextWithOptions(ScalarOptions, 1, NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x4000);
  uint8_t* Data = MapGuestMemory(0x10000);
  size_t N = 0;
  N = B(Code, N, "48 8B 06 48 89 07 F4");
  int Ok = 0;
  for (int i = 1; i <= Total; ++i) {
    CArgs A = {Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Data + 0x8000), NULL};
    pthread_t H;
    pthread_create(&H, NULL, CreateOnly, &A);
    pthread_join(H, NULL);
    fexmac_x86_state S = GetState(A.Out);
    S.gpr[RSI] = (uint64_t)(uintptr_t)(Data + 0x100 + 12);
    S.gpr[RDI] = (uint64_t)(uintptr_t)(Data + 0x200 + 4);
    SetState(A.Out, &S);
    Ok += Run(A.Out).reason == FEXMAC_STOP_HALT;
    fexmac_thread_destroy(A.Out);
    if (i % 10000 == 0) {
      uint64_t V, R, F;
      VmInfo(&V, &R, &F);
      printf("%d (%d right): virtual %.2f GB resident %.1f MB\n", i, Ok, V / 1e9, R / 1e6);
    }
  }
  fexmac_context_destroy(Context);
  printf("%s\n", Ok == Total ? "PASS" : "FAIL");
  return Ok == Total ? 0 : 1;
}

/* ---- dblstore <seconds> ----
 * A guest thread copies an increasing counter n through a fused stub into an aligned
 * qword D (mov rax,[src misaligned]; mov [D],rax). A host thread reads D = x, writes -1,
 * reads D = y: y == x (A's store of x seen again after B overwrote it) is impossible when
 * every guest store is performed once (coherence); a stub that performs the store twice
 * shows it. */
typedef struct { fexmac_context* Context; uint64_t RIP, RSI, RDI; uint64_t Count; int Reason; _Atomic int Done; } DArgs;
static void* DRun(void* Arg) {
  DArgs* A = Arg;
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  fexmac_thread* T = CreateThreadAt(A->Context, A->RIP, 0);
  fexmac_x86_state S = GetState(T);
  S.gpr[RSI] = A->RSI;
  S.gpr[RDI] = A->RDI;
  S.gpr[8] = 1;
  S.gpr[9] = A->RSI;
  S.gpr[RCX] = A->Count;
  SetState(T, &S);
  A->Reason = Run(T).reason;
  fexmac_thread_destroy(T);
  atomic_store(&A->Done, 1);
  return NULL;
}
static int RunDblStore(int Rounds) {
  InstallHandler();
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  fexmac_context* Context = CreateContextWithOptions(StrOptions, 2, NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x4000);
  uint8_t* Data = MapGuestMemory(0x10000);
  size_t N = 0;
  N = B(Code, N, "4D 89 01 48 8B 06 48 89 07 49 FF C0 48 FF C9 75 EF F4"); /* mov [r9],r8 (r9 = src) */
  uint64_t Seen = 0, Forbidden = 0;
  for (int r = 0; r < Rounds; ++r) {
    _Atomic uint64_t* D = (_Atomic uint64_t*)(Data + 0x200);
    atomic_store(D, 0);
    DArgs A = {Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Data + 0x100 + 12), (uint64_t)(uintptr_t)D, 20000000, 0, 0};
    pthread_t H;
    pthread_create(&H, NULL, DRun, &A);
    while (!atomic_load(&A.Done)) {
      const uint64_t X = atomic_load_explicit(D, memory_order_relaxed);
      if (X == 0 || X == ~0ull) continue;
      atomic_store_explicit(D, ~0ull, memory_order_relaxed);
      const uint64_t Y = atomic_load_explicit(D, memory_order_relaxed);
      ++Seen;
      Forbidden += Y == X;
    }
    pthread_join(H, NULL);
    if (A.Reason != FEXMAC_STOP_HALT) { printf("guest stopped with reason %d\n", A.Reason); Forbidden++; }
  }
  printf("dblstore: %d rounds, %llu observations, %llu times the overwritten value came back\n", Rounds, (unsigned long long)Seen, (unsigned long long)Forbidden);
  printf("%s\n", Forbidden ? "FAIL" : "PASS");
  return Forbidden ? 1 : 0;
}

/* dblstore-mis <rounds>: as dblstore, but D is misaligned (crossing 16 bytes, at 12 mod 16)
 * and A stores n * 0x100000001 (both 4-byte halves n); the host reads both halves, and when
 * both are x, overwrites both with 0xFFFFFFFF, waits about 2 us and reads again: x in either
 * half then is A's store of x performed a second time. */
static int RunDblStoreMis(int Rounds) {
  InstallHandler();
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  fexmac_context* Context = CreateContextWithOptions(StrOptions, 2, NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x4000);
  uint8_t* Data = MapGuestMemory(0x10000);
  size_t N = 0;
  /* top: mov rax, r8; shl rax, 32; or rax, r8; mov [rsi], rax; mov rax, [rsi]; mov [rdi], rax; inc r8; dec rcx; jnz top; hlt */
  N = B(Code, N, "4C 89 C0 48 C1 E0 20 4C 09 C0 49 89 01 48 8B 06 48 89 07 49 FF C0 48 FF C9 75 E5 F4"); /* mov [r9],rax: r9 = src, so the load is not forwarded */
  uint64_t Seen = 0, Forbidden = 0;
  for (int r = 0; r < Rounds; ++r) {
    uint8_t* D = Data + 0x200 + 12;
    _Atomic uint32_t* Lo = (_Atomic uint32_t*)D;
    _Atomic uint32_t* Hi = (_Atomic uint32_t*)(D + 4);
    atomic_store(Lo, 0);
    atomic_store(Hi, 0);
    DArgs A = {Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Data + 0x100 + 12), (uint64_t)(uintptr_t)D, 2000000, 0, 0};
    pthread_t H;
    pthread_create(&H, NULL, DRun, &A);
    while (!atomic_load(&A.Done)) {
      const uint32_t L = atomic_load_explicit(Lo, memory_order_relaxed);
      const uint32_t Hh = atomic_load_explicit(Hi, memory_order_relaxed);
      if (L == 0 || L == 0xFFFFFFFFu || L != Hh) continue;
      atomic_store_explicit(Lo, 0xFFFFFFFFu, memory_order_relaxed);
      atomic_store_explicit(Hi, 0xFFFFFFFFu, memory_order_relaxed);
      const double End = NowS() + 2e-6;
      while (NowS() < End) {
      }
      const uint32_t L2 = atomic_load_explicit(Lo, memory_order_relaxed);
      const uint32_t H2 = atomic_load_explicit(Hi, memory_order_relaxed);
      ++Seen;
      Forbidden += (L2 == L) || (H2 == L);
    }
    pthread_join(H, NULL);
    if (A.Reason != FEXMAC_STOP_HALT) { printf("guest stopped with reason %d\n", A.Reason); Forbidden++; }
  }
  uint64_t Made, Re, Em;
  fexmac_testing_backpatch_counts(&Made, &Re, &Em);
  printf("dblstore-mis: %d rounds, %llu observations, %llu times the overwritten value came back (stubs %llu reused %llu emulated %llu)\n", Rounds,
         (unsigned long long)Seen, (unsigned long long)Forbidden, (unsigned long long)Made, (unsigned long long)Re, (unsigned long long)Em);
  printf("%s\n", Forbidden ? "FAIL" : "PASS");
  return Forbidden ? 1 : 0;
}

/* overlap: rep movs{q,d,w} with the destination 1..17 bytes ahead of (DF=0) or behind
 * (DF=1) the source, every start misalignment 0..15, element counts 1..40, with string
 * ordering (and GUESTMEMORYALIASED=1 as a second context); each run twice (the second
 * through the stubs the first made). Compared with x86's element-by-element result
 * computed here. */
static void RefMovs(uint8_t* M, size_t Si, size_t Di, size_t Count, int Size, int Down) {
  for (size_t e = 0; e < Count; ++e) {
    uint8_t T[8];
    memcpy(T, M + Si, (size_t)Size);
    memcpy(M + Di, T, (size_t)Size);
    if (Down) { Si -= (size_t)Size; Di -= (size_t)Size; } else { Si += (size_t)Size; Di += (size_t)Size; }
  }
}
static int RunOverlap(void) {
  InstallHandler();
  static const fexmac_option Aliased[] = {{"TSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"}, {"GUESTMEMORYALIASED", "1"}};
  int Bad = 0, Runs = 0;
  for (int Ctx = 0; Ctx < 3; ++Ctx) {
    fexmac_context* Context = Ctx == 0 ? CreateContextWithOptions(StrOptions, 2, NULL, NULL)
                            : Ctx == 1 ? CreateContextWithOptions(Aliased, 3, NULL, NULL)
                                       : CreateContextWithOptions(BestOpts, 7, NULL, NULL);
    uint8_t* Code = MapGuestMemory(0x4000);
    uint8_t* Data = MapGuestMemory(0x10000);
    static uint8_t Ref[0x1000];
    const uint8_t Progs[3][4] = {{0xF3, 0x48, 0xA5, 0xF4}, {0xF3, 0xA5, 0xF4, 0}, {0xF3, 0x66, 0xA5, 0xF4}};
    const int Sizes[3] = {8, 4, 2};
    for (int z = 0; z < 3; ++z) {
      for (int Down = 0; Down < 2; ++Down) {
        uint8_t* C = Code + (size_t)(z * 2 + Down) * 0x100;
        size_t n = 0;
        if (Down) C[n++] = 0xFD;
        memcpy(C + n, Progs[z], 4);
        n += (z == 1) ? 2 : 3;
        if (Down) { C[n] = 0xFC; C[n + 1] = 0xF4; } else { C[n] = 0xF4; }
        for (int Mis = 0; Mis < 16; Mis += 3) {
          for (int Gap = -17; Gap <= 17; Gap += 2) {
            for (int Count = 1; Count <= 40; Count += 13) {
              for (int Twice = 0; Twice < 2; ++Twice) {
                for (int i = 0; i < 0x1000; ++i) Data[0x2000 + i] = (uint8_t)(i * 31 + 7);
                memcpy(Ref, Data + 0x2000, 0x1000);
                size_t Si = 0x800 + (size_t)Mis;
                size_t Di = (size_t)((long)Si + Gap);
                RefMovs(Ref, Si, Di, (size_t)Count, Sizes[z], Down);
                fexmac_thread* T = CreateThreadAt(Context, (uint64_t)(uintptr_t)C, 0);
                fexmac_x86_state S = GetState(T);
                S.gpr[RSI] = (uint64_t)(uintptr_t)(Data + 0x2000 + Si);
                S.gpr[RDI] = (uint64_t)(uintptr_t)(Data + 0x2000 + Di);
                S.gpr[RCX] = (uint64_t)Count;
                S.rflags = 0x202;
                SetState(T, &S);
                fexmac_stop Stop = Run(T);
                S = GetState(T);
                const long Step = Down ? -Sizes[z] : Sizes[z];
                const int Ok = Stop.reason == FEXMAC_STOP_HALT && !memcmp(Ref, Data + 0x2000, 0x1000) && S.gpr[RCX] == 0 &&
                               S.gpr[RSI] == (uint64_t)(uintptr_t)(Data + 0x2000 + Si) + (uint64_t)(Step * Count) &&
                               S.gpr[RDI] == (uint64_t)(uintptr_t)(Data + 0x2000 + Di) + (uint64_t)(Step * Count);
                if (!Ok && Bad < 10) printf("  WRONG ctx %d size %d down %d mis %d gap %d count %d twice %d reason %d\n", Ctx, Sizes[z], Down, Mis, Gap, Count, Twice, Stop.reason);
                Bad += !Ok;
                ++Runs;
                fexmac_thread_destroy(T);
              }
            }
          }
        }
      }
    }
    fexmac_context_destroy(Context);
  }
  uint64_t Made, Re, Em;
  fexmac_testing_backpatch_counts(&Made, &Re, &Em);
  printf("overlap: %d runs, %d wrong; stubs made %llu reused %llu emulated %llu\n", Runs, Bad, (unsigned long long)Made, (unsigned long long)Re, (unsigned long long)Em);
  printf("%s\n", Bad ? "FAIL" : "PASS");
  return Bad ? 1 : 0;
}

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "pair")) {
    return RunPair(1);
  }
  if (argc > 2 && !strcmp(argv[1], "vafill")) {
    return RunVaFill(strtoull(argv[2], NULL, 0));
  }
  if (argc > 1 && !strcmp(argv[1], "overlap")) {
    return RunOverlap();
  }
  if (argc > 1 && !strcmp(argv[1], "dblstore-mis")) {
    return RunDblStoreMis(argc > 2 ? atoi(argv[2]) : 5);
  }
  if (argc > 1 && !strcmp(argv[1], "dblstore")) {
    return RunDblStore(argc > 2 ? atoi(argv[2]) : 5);
  }
  if (argc > 1 && !strcmp(argv[1], "lifetimes-cross")) {
    return RunLifetimesCross(argc > 2 ? atoi(argv[2]) : 50000);
  }
  if (argc > 1 && !strcmp(argv[1], "lifetimes")) {
    return RunLifetimes(argc > 2 ? atoi(argv[2]) : 200000);
  }
  if (argc > 2 && !strcmp(argv[1], "copymix")) {
    const int Form = atoi(argv[2]);
    const int Rounds = argc > 3 ? atoi(argv[3]) : 200;
    const int Best = argc > 4 && !strcmp(argv[4], "best");
    const uint64_t Iter = argc > 5 ? strtoull(argv[5], NULL, 0) : 20000;
    return RunCopyMix(Form, Rounds, 8, Best, Iter);
  }
  fprintf(stderr, "usage: review1b pair\n");
  return 2;
}
