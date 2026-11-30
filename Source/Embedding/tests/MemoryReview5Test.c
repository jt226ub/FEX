/* SPDX-License-Identifier: MIT */
/* fexmac 2.4: the fifth independent review's probes of round 5, item 1b (written by the
 * reviewer, adopted; names and arguments are the review's). Without arguments a standing set
 * runs, each case in its own process. Built twice: fexmac_memory_review5_test, and with
 * FEXMAC_TESTING (the hook probes lj and wenobegin too) fexmac_memory_review5_hook_test.
 * usage: <probe> [args]; prints facts and "RESULT: PASS|FAIL <probe>".
 * Options for every context from REV_OPT ("NAME=VALUE,...").
 *
 *  split <shape> <iterations> <layout>
 *     A loop that stores into an immediate of an instruction LATER in its own body every
 *     iteration and counts iterations that ran the old byte (ebx).
 *     shape 0: prologue then loop (the loop head is NOT the block's first instruction: the
 *              decoder splits the entry block at the back-edge target);
 *     shape 1: control: entered at the loop head (head = block start: no split);
 *     shape 2: FORWARD split: entry block E = prologue + body + jmp X (X below E); X:
 *              dec ecx; jnz L (L inside E, already decoded: E split at L by a forward branch);
 *     shape 3: shape 0 with a call to a ret at the top of the body (return-target block);
 *     shape 4: shape 0 with the target instruction in a SECOND split: the body has an inner
 *              forward jcc over nothing and the store target lies after an inner back-edge
 *              target (two splits of one block).
 *     layout 0: mixed 16K host page: P0 R+X (ALLOW_UNENFORCED), P1..P3 R+W (round 4 A6:
 *               blocks from P0 check their bytes; the guest's store to P0 is let through);
 *     layout 1: the 16K page RWX (one thread: tip moves the page to byte checks at the
 *               first store; macos/v1 a code-write window per store);
 *  lj <mode>   (hook build) a limit fault whose embedder handler leaves with siglongjmp
 *     (allowed by fexmac.h), then the same guest thread is run again into the author's
 *     SafePointCase mode 2 (held in the fault hook inside an unchecked block; an embedder
 *     write window on its code page must wait; its store into its own next instruction must
 *     be seen: 7). mode 0 control: the handler returns normally; mode 1: siglongjmp.
 *  unmapexec <mode>  a thread loops (unchecked) on page C; the main thread changes C's
 *     registration: 0 unmap; 1 protect R+W (no exec); 2 RWX->RW->RWX with new code written
 *     between (a W^X-less JIT); 3 protect NONE. Reports how long until the thread stopped,
 *     its stop and rip, and whether stale code ran after the change returned.
 *  hostfn <mode>   a guest thread in a long HOST FUNCTION (blocked on a lock the main thread
 *     holds) while the main thread opens a write window on the thread's code page (protected,
 *     holds the code it returns into), rewrites the instruction after the call and closes it;
 *     the thread must run the new code.
 *  patchonce <iterations> <patch>  cost of a page written ONCE as code (a relocation) and run
 *     long afterwards: patch 0 never written, 1 one guest store to the code page after it ran.
 */
#include "TestSupport.h"

#include <inttypes.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#ifdef FEXMAC_TESTING
#include "fexmac_testing.h"
#endif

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
static int HostProt(uint64_t Address) {
  mach_vm_address_t R = Address & ~(P16K - 1);
  mach_vm_size_t Size = 0;
  vm_region_basic_info_data_64_t Info;
  mach_msg_type_number_t Count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t Obj = MACH_PORT_NULL;
  if (mach_vm_region(mach_task_self(), &R, &Size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Info, &Count, &Obj) != KERN_SUCCESS) return -1;
  return Info.protection & 7;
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
  if (getenv("REV_CACHE")) {
    fexmac_config Config;
    fexmac_config_init(&Config);
    Config.options = OptCount ? Opts : NULL;
    Config.option_count = OptCount;
    Config.code_cache_enabled = 1;
    Config.code_cache_directory = getenv("REV_CACHE");
    Config.syscall = Fn;
    Config.syscall_user_data = User;
    fexmac_context* C = NULL;
    if (fexmac_context_create(&Config, &C) != FEXMAC_OK) _exit(3);
    return C;
  }
  return CreateContextWithOptions(OptCount ? Opts : NULL, OptCount, Fn, User);
}
static void PrintStop(const char* What, const fexmac_stop* S) {
  printf("  %s: reason %d rip 0x%llx fault 0x%llx access %u sig %d reserved %u\n", What, S->reason, (unsigned long long)S->instruction_address,
         (unsigned long long)S->fault_address, S->access, S->signal, S->reserved);
}
static void Counters(fexmac_context* C, uint64_t* Compiled, uint64_t* Checked) {
  fexmac_translation_counters Cn;
  memset(&Cn, 0, sizeof(Cn));
  Cn.struct_size = sizeof(Cn);
  fexmac_context_get_counters(C, &Cn);
  *Compiled = Cn.blocks_compiled;
#if FEXMAC_VERSION_MINOR >= 4
  *Checked = Cn.blocks_byte_checked;
#else
  *Checked = 0;
#endif
}

/* The loop body: add edx,1; mov [rdi],edx; T: mov eax,imm32; cmp eax,edx; setne r8b;
 * movzx r8d,r8b; add ebx,r8d.  Returns the address of T's imm32. */
static uint8_t* Body(uint8_t** P, int Shape, uint8_t* RetAt) {
  if (Shape == 3) {
    /* call RetAt */
    *(*P)++ = 0xE8;
    int32_t Rel = (int32_t)(RetAt - (*P + 4));
    Put32(P, (uint32_t)Rel);
  }
  Put(P, "83 c2 01 89 17");
  if (Shape == 4) {
    /* test edx, edx; jz +0 (a forward conditional branch to the next instruction: ends the
     * block; its target is a new block, not a split) ... keep straight-line instead: an
     * inner loop that runs once: mov r9d,1; I: dec r9d; jnz I  -> back-edge target I inside
     * the already decoded block: a second split */
    Put(P, "41 b9 01 00 00 00");
    uint8_t* I = *P;
    Put(P, "41 ff c9 75");
    **P = (uint8_t)(int8_t)(I - (*P + 1));
    ++*P;
  }
  uint8_t* T = *P;
  Put(P, "b8 00 00 00 00 39 d0 41 0f 95 c0 45 0f b6 c0 44 01 c3");
  return T + 1;
}

static int TestSplit(int Shape, uint32_t Iterations, int Layout) {
  uint8_t* Region = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* Code = Region;
  uint8_t* P = Code + 0x100;
  uint8_t* Entry = P;
  uint8_t* L = NULL;
  uint8_t* Imm = NULL;
  uint8_t* RetAt = Code + 0x40;
  RetAt[0] = 0xC3;
  if (Shape == 0 || Shape == 3 || Shape == 4) {
    Put(&P, "b9");
    Put32(&P, Iterations);
    Put(&P, "31 db 31 d2");
    uint8_t* MovRdi = P;
    MovImm(&P, 7, 0);
    L = P;
    Imm = Body(&P, Shape, RetAt);
    memcpy(MovRdi + 2, &(uint64_t){A(Imm)}, 8);
    Put(&P, "ff c9 75");
    *P = (uint8_t)(int8_t)(L - (P + 1));
    ++P;
    Put(&P, "f4");
  } else if (Shape == 1) {
    L = P;
    Imm = Body(&P, Shape, RetAt);
    Put(&P, "ff c9 75");
    *P = (uint8_t)(int8_t)(L - (P + 1));
    ++P;
    Put(&P, "f4");
  } else {
    /* E at 0x100: prologue; jmp H(0x200).  H: nop; L: body; jmp M(0x150).  M: dec ecx;
     * jnz L; hlt.  Decode order: E, H (decoded whole), then M (lower, found from H), whose
     * jnz L enters H after its first instruction: H is split at L by a FORWARD branch. */
    Put(&P, "b9");
    Put32(&P, Iterations);
    Put(&P, "31 db 31 d2");
    uint8_t* MovRdi = P;
    MovImm(&P, 7, 0);
    uint8_t* H = Code + 0x200;
    uint8_t* M = Code + 0x150;
    *P++ = 0xE9;
    Put32(&P, (uint32_t)(int32_t)(H - (P + 4)));
    P = H;
    Put(&P, "90");
    L = P;
    Imm = Body(&P, Shape, RetAt);
    memcpy(MovRdi + 2, &(uint64_t){A(Imm)}, 8);
    *P++ = 0xE9;
    Put32(&P, (uint32_t)(int32_t)(M - (P + 4)));
    uint8_t* Q = M;
    Put(&Q, "ff c9 0f 85");
    Put32(&Q, (uint32_t)(int32_t)(L - (Q + 4)));
    Put(&Q, "f4");
  }
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  if (Layout == 0) {
    CheckResult(fexmac_memory_map(C, A(Region), 0x1000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_ALLOW_UNENFORCED), FEXMAC_OK, "P0 R+X");
    CheckResult(fexmac_memory_map(C, A(Region) + 0x1000, 0x3000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_ALLOW_UNENFORCED), FEXMAC_OK, "P1..3 RW");
  } else {
    CheckResult(fexmac_memory_map(C, A(Region), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK, "RWX");
  }
  fexmac_memory_map(C, A(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* T = CreateThreadAt(C, A(Shape == 1 ? L : Entry), A(Stack) + 0x8000);
  if (Shape == 1) {
    fexmac_x86_state S = GetState(T);
    S.gpr[RCX] = Iterations;
    S.gpr[RBX] = 0;
    S.gpr[RDX] = 0;
    S.gpr[RDI] = A(Imm);
    SetState(T, &S);
  }
  const uint64_t T0 = NowNs();
  const fexmac_stop S = Run(T);
  const uint64_t Ns = NowNs() - T0;
  const uint64_t Stale = GetState(T).gpr[RBX];
  uint64_t Compiled, Checked;
  Counters(C, &Compiled, &Checked);
  printf("  shape %d layout %d: %u iterations, %llu stale, %.1f ns/iteration, stop %d; code writes %llu; blocks compiled %llu, byte-checked %llu\n",
         Shape, Layout, Iterations, (unsigned long long)Stale, (double)Ns / Iterations, S.reason,
#if FEXMAC_VERSION_MINOR >= 4
         (unsigned long long)fexmac_memory_code_write_count(C),
#else
         0ull,
#endif
         (unsigned long long)Compiled, (unsigned long long)Checked);
  const int Ok = S.reason == FEXMAC_STOP_HALT && Stale == 0;
  if (getenv("REV_CACHE")) fexmac_context_flush_cache(C);
  printf("RESULT: %s split %d %d\n", Ok ? "PASS" : "FAIL", Shape, Layout);
  return Ok ? 0 : 1;
}

/* ---- lj ---- */
#ifdef FEXMAC_TESTING
static uint8_t *SPCode, *SPData, *SPWatch;
static fexmac_context* SPContext;
static _Atomic int SPInHandler, SPHandled, SPSawWritable, LJMode, LJFaults;
static sigjmp_buf LJBuf;
static void LJHandler(int Signal, siginfo_t* Info, void* Uc) {
  if ((uint8_t*)Info->si_addr >= SPWatch && (uint8_t*)Info->si_addr < SPWatch + P16K) {
    atomic_fetch_add(&LJFaults, 1);
    fexmac_memory_limit(SPContext, A(SPWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    if (atomic_load(&LJMode) == 1) {
      siglongjmp(LJBuf, 1);
    }
    return;
  }
  signal(Signal, SIG_DFL);
}
static void SPFaultHook(void* Address) {
  if ((uint8_t*)Address >= SPData && (uint8_t*)Address < SPData + P16K && !atomic_exchange(&SPInHandler, 1)) {
    const uint64_t T0 = NowNs();
    while (HostProt(A(SPCode)) != 3 && NowNs() - T0 < 100000000ull) {
      usleep(100);
    }
    atomic_store(&SPSawWritable, HostProt(A(SPCode)) == 3);
    atomic_store(&SPHandled, 1);
  }
}
static fexmac_thread* LJThread;
static fexmac_stop LJStop1, LJStop2;
static uint8_t *LJFirst, *LJB;
static _Atomic int LJReady;
static fexmac_result LJGetState, LJDestroy;
static void* LJRun(void* Arg) {
  (void)Arg;
  if (sigsetjmp(LJBuf, 1) == 0) {
    LJStop1 = Run(LJThread);
  } else {
    LJStop1.reason = -1; /* left with siglongjmp */
    /* Since the adoption this is what fexmac.h says: the thread is lost (busy for good). */
    fexmac_x86_state Lost;
    fexmac_x86_state_init(&Lost);
    LJGetState = fexmac_thread_get_state(LJThread, &Lost);
    LJDestroy = fexmac_thread_destroy(LJThread);
    atomic_store(&LJReady, 1);
    return NULL;
  }
  fexmac_x86_state S = GetState(LJThread);
  S.rip = A(LJB);
  SetState(LJThread, &S);
  atomic_store(&LJReady, 1);
  LJStop2 = Run(LJThread);
  return NULL;
}
static int TestLongJump(int Mode) {
  atomic_store(&LJMode, Mode);
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = LJHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, NULL);
  sigaction(SIGBUS, &Act, NULL);
  SPCode = MapGuestMemory(P16K);
  SPData = MapGuestMemory(P16K);
  SPWatch = MapGuestMemory(P16K);
  uint8_t* Other = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  /* first (another page, R+X): mov rdx, watch; mov qword [rdx], 1; hlt */
  uint8_t* P = Other;
  LJFirst = P;
  MovImm(&P, 2, A(SPWatch));
  Put(&P, "48 c7 02 01 00 00 00 f4");
  /* B on SPCode (the author's SafePointCase block) */
  P = SPCode;
  LJB = P;
  MovImm(&P, 6, A(SPData));
  MovImm(&P, 1, A(SPData) + 0x80C);
  Put(&P, "b8 01 00 00 00 f0 48 01 01 c6 05 01 00 00 00 07 b0 00 88 06 f4");
  fexmac_install_fault_handlers();
  SPContext = NewContext(NULL, NULL);
  fexmac_memory_map(SPContext, A(SPCode), P16K, 7);
  fexmac_memory_map(SPContext, A(SPData), P16K, 3);
  fexmac_memory_map(SPContext, A(SPWatch), P16K, 3);
  fexmac_memory_map(SPContext, A(Other), P16K, 5);
  fexmac_memory_map(SPContext, A(Stack), 0x20000, 3);
  fexmac_memory_limit(SPContext, A(SPWatch), P16K, FEXMAC_PROT_READ);
  LJThread = CreateThreadAt(SPContext, A(LJFirst), A(Stack) + 0x8000);
  fexmac_testing_set_fault_hook(SPFaultHook);
  pthread_t H;
  pthread_create(&H, NULL, LJRun, NULL);
  if (Mode == 1) {
    pthread_join(H, NULL);
    fexmac_testing_set_fault_hook(NULL);
    /* Nothing waits for the lost thread: a call that waits for safe points returns. */
    fexmac_memory_changed(SPContext, A(SPCode), P16K);
    const uint64_t T0 = NowNs();
    const fexmac_result Wait = fexmac_memory_changed_wait(SPContext);
    const uint64_t WaitNs = NowNs() - T0;
    printf("  mode 1: embedder faults %d; after siglongjmp out of the run: get_state %d, destroy %d (4 = busy); changed_wait %d in %.3f ms\n",
           atomic_load(&LJFaults), (int)LJGetState, (int)LJDestroy, (int)Wait, WaitNs / 1e6);
    const int Lost = LJGetState == FEXMAC_ERROR_BUSY && LJDestroy == FEXMAC_ERROR_BUSY && Wait == FEXMAC_OK && WaitNs < 1000000000ull;
    printf("RESULT: %s lj 1\n", Lost ? "PASS" : "FAIL");
    return Lost ? 0 : 1;
  }
  const uint64_t W0 = NowNs();
  while (!atomic_load(&SPInHandler) && NowNs() - W0 < 3000000000ull) {
    usleep(100);
  }
  if (!atomic_load(&SPInHandler)) {
    printf("  the second run never reached the held point (first stop %d)\n", LJStop1.reason);
  }
  const uint64_t T0 = NowNs();
  fexmac_result R = fexmac_memory_write_begin(SPContext, A(SPCode) + 0x3000, 16);
  const int HeldAtReturn = !atomic_load(&SPHandled);
  const uint64_t CallNs = NowNs() - T0;
  if (R == FEXMAC_OK) fexmac_memory_write_end(SPContext, A(SPCode) + 0x3000, 16);
  pthread_join(H, NULL);
  fexmac_testing_set_fault_hook(NULL);
  const uint8_t Got = ((volatile uint8_t*)SPData)[0];
  printf("  mode %d: embedder faults %d; first run stop %d; second run stop %d; write_begin %d took %.3f ms, B held at its return %d; "
         "P writable while B was held %d; B's next instruction gave %u (x86 7)\n",
         Mode, atomic_load(&LJFaults), LJStop1.reason, LJStop2.reason, (int)R, CallNs / 1e6, HeldAtReturn, atomic_load(&SPSawWritable), Got);
  const int Ok = LJStop2.reason == FEXMAC_STOP_HALT && Got == 7 && !atomic_load(&SPSawWritable);
  printf("RESULT: %s lj %d\n", Ok ? "PASS" : "FAIL", Mode);
  return Ok ? 0 : 1;
}
#endif

/* ---- unmapexec ---- */
struct Runner {
  fexmac_thread* Thread;
  fexmac_stop Stop;
  pthread_t Host;
  _Atomic int Done;
  uint64_t DoneNs;
};
static void* RunThread(void* Arg) {
  struct Runner* R = Arg;
  R->Stop = Run(R->Thread);
  R->DoneNs = NowNs();
  atomic_store(&R->Done, 1);
  return NULL;
}
static int TestUnmapExec(int Mode) {
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  /* L: inc qword [rsi]; mov rax, imm (old: 1); mov [rsi+8], rax; jmp L
   * new code written in mode 2 makes the imm 2 */
  uint8_t* P = Code + 0x200;
  uint8_t* Entry = P;
  MovImm(&P, 6, A(Data));
  uint8_t* L = P;
  Put(&P, "48 ff 06");
  uint8_t* Imm = P + 2;
  MovImm(&P, 0, 1);
  Put(&P, "48 89 46 08 eb");
  *P = (uint8_t)(int8_t)(L - (P + 1));
  ++P;
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(Code), P16K, Mode == 2 ? 7 : 5);
  fexmac_memory_map(C, A(Data), P16K, 3);
  fexmac_memory_map(C, A(Stack), 0x10000, 3);
  struct Runner R = {.Thread = CreateThreadAt(C, A(Entry), A(Stack) + 0x8000)};
  pthread_create(&R.Host, NULL, RunThread, &R);
  while (((volatile uint64_t*)Data)[0] < 1000000) usleep(100);
  uint64_t T0 = NowNs(), Count0 = 0, CountAfter = 0, OldAfter = 0;
  fexmac_result Res;
  switch (Mode) {
  case 0: Res = fexmac_memory_unmap(C, A(Code), P16K); break;
  case 1: Res = fexmac_memory_protect(C, A(Code), P16K, 3); break;
  case 3: Res = fexmac_memory_protect(C, A(Code), P16K, 0); break;
  default:
    Res = fexmac_memory_protect(C, A(Code), P16K, 3);
    memcpy(Imm, &(uint64_t){2}, 8);
    Res |= fexmac_memory_protect(C, A(Code), P16K, 7);
    break;
  }
  const uint64_t CallNs = NowNs() - T0;
  Count0 = ((volatile uint64_t*)Data)[0];
  ((volatile uint64_t*)Data)[1] = 0;
  /* after the change returned: did the loop go on, and with which code */
  usleep(50000);
  CountAfter = ((volatile uint64_t*)Data)[0];
  OldAfter = ((volatile uint64_t*)Data)[1];
  if (!atomic_load(&R.Done)) {
    fexmac_thread_request_stop(R.Thread);
  }
  pthread_join(R.Host, NULL);
  printf("  mode %d: change result %d took %.3f ms; thread done %.3f ms after the change returned; iterations after return: %llu; last value stored %llu\n",
         Mode, (int)Res, CallNs / 1e6, (R.DoneNs > T0 + CallNs) ? (R.DoneNs - T0 - CallNs) / 1e6 : 0.0, (unsigned long long)(CountAfter - Count0),
         (unsigned long long)OldAfter);
  PrintStop("loop thread", &R.Stop);
  int Ok;
  if (Mode == 2) {
    Ok = OldAfter != 1; /* after the RWX change returned, never the old immediate (x86: the
                           loop would have faulted at the RW step, or run the new code) */
  } else {
    Ok = R.Stop.reason == FEXMAC_STOP_GUEST_FAULT && R.Stop.access == FEXMAC_ACCESS_EXECUTE && R.Stop.instruction_address >= A(Code) &&
         R.Stop.instruction_address < A(Code) + P16K;
  }
  printf("RESULT: %s unmapexec %d\n", Ok ? "PASS" : "FAIL", Mode);
  return Ok ? 0 : 1;
}

/* ---- hostfn ---- */
static pthread_mutex_t HLock __attribute__((unused)) = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int HIn, HSelf, HGo;
static fexmac_context* HCtx;
static uint8_t* HT;
static fexmac_host_call_action HostFn(fexmac_thread* Thread, fexmac_host_call* Call, void* User) {
  if (atomic_load(&HSelf) && ((volatile uint64_t*)User)[2] == 1) {
    /* mode 1: the host function itself patches the instruction after the call (an HLE stub
     * that rewrites its call site), on the guest thread, inside a proper write window */
    fexmac_memory_write_begin(HCtx, A(HT), 2);
    HT[1] = 2;
    fexmac_memory_write_end(HCtx, A(HT), 2);
    return FEXMAC_HOST_CALL_RETURN;
  }
  if (((volatile uint64_t*)User)[2] == 1) {
    /* second call: held until the main thread has rewritten the code after the call */
    atomic_store(&HIn, 1);
    while (!atomic_load(&HGo)) usleep(100);
  }
  return FEXMAC_HOST_CALL_RETURN;
}
static int TestHostFn(int Mode) {
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* HostPoint = Code + 0x2000; /* host-call point (its own address) */
  /* loop twice: first pass translates (and protects) the code page; second pass calls the host
   * function, which blocks. rsi=data. L: mov rax, imm(1); mov [rsi+8], rax; call hostpoint;
   * T: mov al, 1 ; mov [rsi], al; inc qword [rsi+16]; cmp qword [rsi+16], 2; jne L; hlt */
  uint8_t* P = Code + 0x100;
  uint8_t* Entry = P;
  MovImm(&P, 6, A(Data));
  uint8_t* L = P;
  *P++ = 0xE8;
  Put32(&P, (uint32_t)(int32_t)(HostPoint - (P + 4)));
  uint8_t* T = P;
  Put(&P, "b0 01 88 06 48 ff 46 10 48 83 7e 10 02 75");
  *P = (uint8_t)(int8_t)(L - (P + 1));
  ++P;
  Put(&P, "f4");
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(Code), P16K, Mode ? 7 : 7);
  fexmac_memory_map(C, A(Data), P16K, 3);
  fexmac_memory_map(C, A(Stack), 0x10000, 3);
  HCtx = C;
  HT = T;
  atomic_store(&HSelf, Mode == 1);
  fexmac_result RR = fexmac_host_call_add(C, A(HostPoint), HostFn, Data);
  if (RR != FEXMAC_OK) {
    printf("  host call register: %d\n", RR);
  }
  struct Runner R = {.Thread = CreateThreadAt(C, A(Entry), A(Stack) + 0x8000)};
  if (Mode == 1) {
    const fexmac_stop St = Run(R.Thread);
    printf("  the host function patched its own call site; after it the thread stored %u (new code 2); stop %d\n", Data[0], St.reason);
    const int Ok1 = St.reason == FEXMAC_STOP_HALT && Data[0] == 2;
    printf("RESULT: %s hostfn 1\n", Ok1 ? "PASS" : "FAIL");
    return Ok1 ? 0 : 1;
  }
  pthread_create(&R.Host, NULL, RunThread, &R);
  while (!atomic_load(&HIn)) usleep(100);
  const int ProtBefore = HostProt(A(Code));
  const uint64_t T0 = NowNs();
  fexmac_result W = fexmac_memory_write_begin(C, A(T), 2);
  const uint64_t BeginNs = NowNs() - T0;
  T[1] = 2; /* mov al, 2 */
  fexmac_memory_write_end(C, A(T), 2);
  atomic_store(&HGo, 1);
  pthread_join(R.Host, NULL);
  const uint8_t Got = Data[0];
  printf("  code page protection before the window %d; write_begin %d took %.3f ms; after the host function the thread stored %u (new code 2); stop %d\n",
         ProtBefore, (int)W, BeginNs / 1e6, Got, R.Stop.reason);
  const int Ok = R.Stop.reason == FEXMAC_STOP_HALT && Got == 2;
  printf("RESULT: %s hostfn %d\n", Ok ? "PASS" : "FAIL", Mode);
  return Ok ? 0 : 1;
}

/* ---- patchonce ---- */
static int TestPatchOnce(uint64_t Iterations, int Patch) {
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  /* entry: rsi=data; rdi=&imm; if [rsi+8]==0 { first run: run the kernel once (rcx=1) }
   * kernel: K: mov rcx, [rsi+16]; xor eax,eax; xor edx,edx;
   *   I: add rax, rcx; imul rdx, rax, 3; xor rax, rdx; add rax, imm32(T); dec rcx; jnz I; mov [rsi+24], rax; hlt
   * The patch is one guest store of a new imm32 from a separate page (R+X) "loader". */
  uint8_t* P = Code + 0x100;
  uint8_t* K = P;
  MovImm(&P, 6, A(Data));
  Put(&P, "48 8b 4e 10 31 c0 31 d2");
  uint8_t* I = P;
  Put(&P, "48 01 c8 48 6b d0 03 48 31 d0 48 05");
  uint8_t* Imm = P;
  Put32(&P, 7);
  Put(&P, "48 ff c9 75");
  *P = (uint8_t)(int8_t)(I - (P + 1));
  ++P;
  Put(&P, "48 89 46 18 f4");
  /* loader on the same 16K host page but in the kernel page itself: mov dword [rdi], 9; hlt */
  uint8_t* Loader = Code + 0x800;
  P = Loader;
  Put(&P, "c7 07 09 00 00 00 f4");
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(Code), P16K, 7);
  fexmac_memory_map(C, A(Data), P16K, 3);
  fexmac_memory_map(C, A(Stack), 0x10000, 3);
  fexmac_thread* T = CreateThreadAt(C, A(K), A(Stack) + 0x8000);
  fexmac_thread* Idle = NULL;
  if (getenv("R5_IDLE")) {
    fexmac_thread_create(C, &Idle); /* a second guest thread handle (multi-threaded guest) */
  }
  ((volatile uint64_t*)Data)[2] = 1000;
  Run(T); /* the kernel runs (translated, the page protected) */
  if (Patch) {
    fexmac_x86_state S = GetState(T);
    S.rip = A(Loader);
    S.gpr[RDI] = A(Imm);
    SetState(T, &S);
    Run(T);
  }
  ((volatile uint64_t*)Data)[2] = Iterations;
  double Best = 1e30;
  for (int Rep = 0; Rep < 5; ++Rep) {
    fexmac_x86_state S = GetState(T);
    S.rip = A(K);
    SetState(T, &S);
    const uint64_t T0 = NowNs();
    const fexmac_stop St = Run(T);
    const double Ns = (double)(NowNs() - T0) / Iterations;
    if (St.reason != FEXMAC_STOP_HALT) printf("  stop %d\n", St.reason);
    Best = Ns < Best ? Ns : Best;
  }
  uint64_t Compiled, Checked;
  Counters(C, &Compiled, &Checked);
  printf("  patch %d: %.3f ns per iteration (best of 5, %llu iterations); code writes %llu; blocks compiled %llu, byte-checked %llu; imm now %u\n", Patch,
         Best, (unsigned long long)Iterations,
#if FEXMAC_VERSION_MINOR >= 4
         (unsigned long long)fexmac_memory_code_write_count(C),
#else
         0ull,
#endif
         (unsigned long long)Compiled, (unsigned long long)Checked, *(uint32_t*)Imm);
  printf("RESULT: PASS patchonce\n");
  return 0;
}

#if FEXMAC_VERSION_MINOR >= 4
/* ---- cachesplit <mode> <layout>: a translation unit that spans two host pages A (entry) and
 * B (its loop), stored in the code cache in run 1 with both pages write-protected (no
 * checks). Run 2 (a new context, same cache): mode 1 first moves B to byte checks (a function
 * on B is translated, then the guest stores to B away from the unit's bytes); mode 0 does not
 * (control). Then the unit runs from A: its loop stores into its own next instruction on B
 * every iteration. Required: 0 stale. The cache key carries only the ENTRY page's CheckCode.
 * layout 0: both pages RWX; layout 1: B is a mixed page (B's first 4K R+X, the rest RW). */
static fexmac_context* CacheContext(const char* Dir) {
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.code_cache_enabled = 1;
  Config.code_cache_directory = Dir;
  fexmac_context* C = NULL;
  if (fexmac_context_create(&Config, &C) != FEXMAC_OK) {
    fprintf(stderr, "context\n");
    _exit(2);
  }
  return C;
}
static int TestCacheSplit(int Mode, int Layout) {
  char Dir[256];
  snprintf(Dir, sizeof Dir, "/private/tmp/claude-501/review5-cachesplit-%d", (int)getpid());
  mkdir(Dir, 0700);
  uint8_t* Region = mmap((void*)0x530000000000ull, 4 * P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* PA = Region + P16K;      /* page A */
  uint8_t* PB = Region + 2 * P16K;  /* page B */
  uint8_t* Writer = Region + 3 * P16K;
  /* A, near its end: mov ecx, N; xor ebx,ebx; xor edx,edx; mov rdi, &imm; jmp L (on B) */
  uint8_t* E = PA + P16K - 0x40;
  uint8_t* P = E;
  Put(&P, "b9");
  Put32(&P, 2000);
  Put(&P, "31 db 31 d2");
  uint8_t* L = PB + 0x100;
  *P++ = 0xE9;
  Put32(&P, (uint32_t)(int32_t)(L - (P + 4)));
  P = L;
  uint8_t* Imm = Body(&P, 0, NULL);
  Put(&P, "ff c9 75");
  *P = (uint8_t)(int8_t)(L - (P + 1));
  ++P;
  Put(&P, "f4");
  /* a function on B (ret) and the writer (mov byte [rdi], 0x90; hlt) */
  PB[0x80] = 0xC3;
  P = Writer;
  Put(&P, "c6 07 90 f4");
  fexmac_install_fault_handlers();
  uint64_t Stale[2] = {0, 0}, Loaded[2] = {0, 0}, Checked[2] = {0, 0};
  for (int Rn = 0; Rn < 2; ++Rn) {
    memcpy(Imm, &(uint32_t){0}, 4);
    fexmac_context* C = CacheContext(Dir);
    fexmac_memory_map(C, A(PA), P16K, 7);
    if (Layout == 0) {
      fexmac_memory_map(C, A(PB), P16K, 7);
    } else {
      fexmac_memory_map(C, A(PB), 0x1000, 5 | FEXMAC_PROT_ALLOW_UNENFORCED);
      fexmac_memory_map(C, A(PB) + 0x1000, 0x3000, 3 | FEXMAC_PROT_ALLOW_UNENFORCED);
    }
    fexmac_memory_map(C, A(Writer), P16K, 5);
    fexmac_memory_map(C, A(Stack), 0x10000, 3);
    fexmac_thread* T = CreateThreadAt(C, A(E), A(Stack) + 0x8000);
    if (Rn == 1 && Mode == 1 && Layout == 0) {
      fexmac_x86_state S = GetState(T);
      S.rip = A(PB + 0x80);
      S.gpr[RSP] = A(Stack) + 0x8000 - 8;
      *(uint64_t*)(Stack + 0x8000 - 8) = A(Writer + 3); /* ret into the writer's hlt */
      SetState(T, &S);
      Run(T); /* the function on B runs (B translated and protected) */
      S = GetState(T);
      S.rip = A(Writer);
      S.gpr[RDI] = A(PB + 0x3000);
      SetState(T, &S);
      Run(T); /* a guest store to B: B moves to byte checks */
    }
    {
      /* run 1 stores to data (nothing written as code: the unit is cached without checks);
       * run 2 into the unit's own next instruction on B */
      fexmac_x86_state S = GetState(T);
      S.rip = A(E);
      S.gpr[RDI] = Rn == 0 ? A(Stack) + 0x100 : A(Imm);
      SetState(T, &S);
    }
    const fexmac_stop St = Run(T);
    Stale[Rn] = GetState(T).gpr[RBX];
    fexmac_translation_counters Cn;
    memset(&Cn, 0, sizeof(Cn));
    Cn.struct_size = sizeof(Cn);
    fexmac_context_get_counters(C, &Cn);
    Loaded[Rn] = Cn.blocks_loaded;
    Checked[Rn] = Cn.blocks_byte_checked;
    printf("  run %d: stop %d, %llu of 2000 stale; compiled %llu, loaded %llu, byte-checked %llu, queued %llu, rejected %llu; B checked now %d\n", Rn + 1, St.reason,
           (unsigned long long)Stale[Rn], (unsigned long long)Cn.blocks_compiled, (unsigned long long)Cn.blocks_loaded,
           (unsigned long long)Cn.blocks_byte_checked, (unsigned long long)Cn.cache_entries_queued, (unsigned long long)Cn.cache_entries_rejected,
#ifdef FEXMAC_TESTING
           fexmac_testing_code_checked(C, A(PB))
#else
           -1
#endif
    );
    fexmac_context_flush_cache(C);
    fexmac_thread_destroy(T);
    fexmac_context_destroy(C);
  }
  (void)Loaded;
  (void)Checked;
  const int Ok = Stale[1] == 0;
  printf("RESULT: %s cachesplit %d %d\n", Ok ? "PASS" : "FAIL", Mode, Layout);
  return Ok ? 0 : 1;
}

#endif
#if FEXMAC_VERSION_MINOR >= 4

/* ---- crossrmw2 <dir>: as the author's crossrmw (a guest instruction whose access crosses a
 * page boundary into or out of a write-watched page; the embedder's handler lifts the limit and
 * returns; the instruction runs again FROM ITS START), with more kinds and both directions.
 * dir 0: the UPPER page watched (the author's direction); dir 1: the LOWER page watched (the
 * store's first bytes fault; whether the host wrote the upper bytes before faulting decides a
 * read-modify-write's result on restart). Required: x86's result, one embedder fault. */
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
static int TestCrossRmw2(int Dir) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = XHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, &XPrev[0]);
  sigaction(SIGBUS, &Act, &XPrev[1]);
  fexmac_install_fault_handlers();
  int Bad = 0, Cases = 0;
  /* 0 add qword [rcx], rax; 1 inc qword [rcx]; 2 xadd [rcx], rax; 3 mov [rcx], rax; 4 neg qword [rcx];
   * 5 lock add [rcx], rax; 6 movups [rcx], xmm0 (xmm0 = rax:0); 7 vmovdqu [rcx], ymm0 (all ones);
   * 8 xchg [rcx], rax; 9 shl qword [rcx], 1; 10 add word [rcx], ax; 11 add dword [rcx], eax;
   * 12 rep movsb 32 bytes (from a source page); 13 rep stosb 32 bytes of al;
   * 14 or qword [rcx], rax then add [rcx+8], rax (two instructions, second crosses);
   * 15 movdqu [rcx], xmm0 then paddq: vmovdqu [rcx], ymm0 with ymm0 = rax pattern
   * 16 fild qword [rcx]; fistp qword [rcx]? (x87 load+store) */
  static const char* Code[] = {"48 01 01", "48 ff 01", "48 0f c1 01", "48 89 01", "48 f7 19", "f0 48 01 01",
                               "66 48 0f 6e c0 0f 11 01", "c5 fd 74 c0 c5 fe 7f 01", "48 87 01", "48 d1 21", "66 01 01", "01 01",
                               "f3 a4", "f3 aa", "48 09 01 48 01 41 08", "c4 e2 7d 59 c0 c5 fe 7f 01", "df 29 df 39"};
  const int Kinds = 17;
  const uint64_t Rax = 0x0000000100000001ull;
  for (int Kind = 0; Kind < Kinds; ++Kind) {
    const int MaxOff = (Kind == 6 || Kind == 7 || Kind == 12 || Kind == 13 || Kind == 15) ? 31 : (Kind == 14 ? 15 : 7);
    for (int Off = 1; Off <= MaxOff; ++Off) {
      if ((Kind == 6) && Off > 15) continue;
      if ((Kind == 10) && Off > 1) continue;
      if ((Kind == 11) && Off > 3) continue;
      uint8_t* C = MapGuestMemory(P16K);
      uint8_t* D = MapGuestMemory(2 * P16K);
      uint8_t* St = MapGuestMemory(2 * P16K);
      uint8_t* Src = MapGuestMemory(P16K);
      XWatch = Dir == 0 ? D + P16K : D;
      uint8_t* Target = D + P16K - Off;
      uint8_t Init[48];
      for (int i = 0; i < 48; ++i) Init[i] = (uint8_t)(0x11 * (i % 15 + 1));
      memcpy(Target - 8, Init, 48);
      for (int i = 0; i < 64; ++i) Src[i] = (uint8_t)(0xA0 + i);
      uint8_t* P = C;
      Put(&P, Code[Kind]);
      Put(&P, "f4");
      XCtx = NewContext(NULL, NULL);
      fexmac_memory_map(XCtx, A(C), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
      fexmac_memory_map(XCtx, A(D), 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      fexmac_memory_map(XCtx, A(St), 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      fexmac_memory_map(XCtx, A(Src), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      fexmac_thread* T = CreateThreadAt(XCtx, A(C), A(St) + 0x2000);
      fexmac_x86_state S = GetState(T);
      S.gpr[RCX] = A(Target);
      S.gpr[RAX] = Rax;
      if (Kind == 12 || Kind == 13) {
        S.gpr[RDI] = A(Target);
        S.gpr[RSI] = A(Src);
        S.gpr[RCX] = 32;
        S.gpr[RAX] = 0x5C;
      }
      if (Kind == 15) {
        /* vpbroadcastq ymm0, xmm0 with xmm0 = rax pattern via state */
        memset(&S.xmm, 0, sizeof(S.xmm));
        memcpy(&S.xmm[0], &Rax, 8);
      }
      SetState(T, &S);
      atomic_store(&XHits, 0);
      fexmac_memory_limit(XCtx, A(XWatch), P16K, FEXMAC_PROT_READ);
      const fexmac_stop Stop = Run(T);
      uint8_t Want[48], Got[48];
      memcpy(Want, Init, 48);
      memcpy(Got, Target - 8, 48);
      uint64_t Q;
      uint8_t* W = Want + 8;
      switch (Kind) {
      case 0: case 2: case 5: memcpy(&Q, W, 8); Q += Rax; memcpy(W, &Q, 8); break;
      case 1: memcpy(&Q, W, 8); Q += 1; memcpy(W, &Q, 8); break;
      case 3: case 8: memcpy(W, &Rax, 8); break;
      case 4: memcpy(&Q, W, 8); Q = 0 - Q; memcpy(W, &Q, 8); break;
      case 6: memcpy(W, &Rax, 8); memset(W + 8, 0, 8); break;
      case 7: memset(W, 0xFF, 32); break;
      case 9: memcpy(&Q, W, 8); Q <<= 1; memcpy(W, &Q, 8); break;
      case 10: { uint16_t H; memcpy(&H, W, 2); H += 1; memcpy(W, &H, 2); } break;
      case 11: { uint32_t H; memcpy(&H, W, 4); H += 1; memcpy(W, &H, 4); } break;
      case 12: memcpy(W, Src, 32); break;
      case 13: memset(W, 0x5C, 32); break;
      case 14: memcpy(&Q, W, 8); Q |= Rax; memcpy(W, &Q, 8); memcpy(&Q, W + 8, 8); Q += Rax; memcpy(W + 8, &Q, 8); break;
      case 15: for (int i = 0; i < 4; ++i) memcpy(W + 8 * i, &Rax, 8); break;
      case 16: break; /* fild then fistp of the same qword: unchanged */
      }
      ++Cases;
      const int Hits = atomic_load(&XHits);
      if (!(Stop.reason == FEXMAC_STOP_HALT && !memcmp(Got, Want, 48) && Hits == 1)) {
        ++Bad;
        printf("  kind %d offset %d: stop %d, embedder faults %d, first differing byte %ld\n", Kind, Off, Stop.reason, Hits,
               (long)({ int i = 0; while (i < 48 && Got[i] == Want[i]) ++i; i - 8; }));
      }
      fexmac_thread_destroy(T);
      fexmac_context_destroy(XCtx);
      munmap(C, P16K); munmap(D, 2 * P16K); munmap(St, 2 * P16K); munmap(Src, P16K);
    }
  }
  printf("  dir %d: %d cases, %d wrong\nRESULT: %s crossrmw2 %d\n", Dir, Cases, Bad, Bad ? "FAIL" : "PASS", Dir);
  return Bad ? 1 : 0;
}
#endif
#if FEXMAC_VERSION_MINOR >= 4

/* ---- embsync: thread B's fault is in the embedder's handler (a write-watch). Meanwhile the
 * embedder rewrites B's next instruction raw (mprotect, write, mprotect back) and ANNOUNCES it
 * with fexmac_memory_changed (no wait). The handler then lifts the limit and returns. Required
 * (I3): B runs the new instruction (2), not a translation of the old one (1). The block at L
 * was translated and cached by a first run. */
static uint8_t *ESCode, *ESWatch, *ESData;
static fexmac_context* ESCtx;
static _Atomic int ESIn, ESGo;
static struct sigaction ESPrev[2];
static void ESHandler(int S, siginfo_t* I, void* U) {
  if ((uint8_t*)I->si_addr >= ESWatch && (uint8_t*)I->si_addr < ESWatch + P16K) {
    atomic_store(&ESIn, 1);
    while (!atomic_load(&ESGo)) usleep(100);
    fexmac_memory_limit(ESCtx, A(ESWatch), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  struct sigaction* Pv = &ESPrev[S == SIGBUS];
  if (Pv->sa_flags & SA_SIGINFO) Pv->sa_sigaction(S, I, U); else signal(S, SIG_DFL);
}
static int TestEmbSync(int Mode) {
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = ESHandler;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, &ESPrev[0]);
  sigaction(SIGBUS, &Act, &ESPrev[1]);
  ESCode = MapGuestMemory(P16K);
  ESWatch = MapGuestMemory(P16K);
  ESData = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  /* L: mov qword [rdx], 1; mov al, 1; mov [rsi], al; hlt */
  uint8_t* P = ESCode + 0x100;
  uint8_t* L = P;
  Put(&P, "48 c7 02 01 00 00 00");
  uint8_t* Imm = P + 1;
  Put(&P, "b0 01 88 06 f4");
  fexmac_install_fault_handlers();
  ESCtx = NewContext(NULL, NULL);
  fexmac_memory_map(ESCtx, A(ESCode), P16K, 5);
  fexmac_memory_map(ESCtx, A(ESWatch), P16K, 3);
  fexmac_memory_map(ESCtx, A(ESData), P16K, 3);
  fexmac_memory_map(ESCtx, A(Stack), 0x10000, 3);
  struct Runner R = {.Thread = CreateThreadAt(ESCtx, A(L), A(Stack) + 0x8000)};
  fexmac_x86_state S = GetState(R.Thread);
  S.gpr[RDX] = A(ESWatch);
  S.gpr[RSI] = A(ESData);
  SetState(R.Thread, &S);
  Run(R.Thread); /* translated and cached; stores 1 */
  S = GetState(R.Thread);
  S.rip = A(L);
  SetState(R.Thread, &S);
  fexmac_memory_limit(ESCtx, A(ESWatch), P16K, FEXMAC_PROT_READ);
  ESData[0] = 0;
  pthread_create(&R.Host, NULL, RunThread, &R);
  while (!atomic_load(&ESIn)) usleep(100);
  mprotect(ESCode, P16K, PROT_READ | PROT_WRITE);
  *Imm = 2;
  mprotect(ESCode, P16K, PROT_READ);
  fexmac_memory_changed(ESCtx, A(ESCode), P16K);
  if (Mode == 1) fexmac_memory_changed_wait(ESCtx);
  atomic_store(&ESGo, 1);
  pthread_join(R.Host, NULL);
  printf("  mode %d: B stored %u after the handler returned (new code 2, old 1); stop %d\n", Mode, ESData[0], R.Stop.reason);
  const int Ok = R.Stop.reason == FEXMAC_STOP_HALT && ESData[0] == 2;
  printf("RESULT: %s embsync %d\n", Ok ? "PASS" : "FAIL", Mode);
  return Ok ? 0 : 1;
}
#endif
#ifdef FEXMAC_TESTING

/* ---- wenobegin (hook build): the "unannounced discard" request of WithCodeLocked is reachable.
 * As the author's SafePointCase mode 4, but the discard of P's translations comes from
 * fexmac_memory_write_end WITHOUT a matching write_begin (an embedder error; the call returns
 * invalid argument but still discards P's translations, P staying write-protected). Thread B
 * is held (fault hook) inside its unchecked block of P; thread A, from its own R+X page, then
 * stores into P: P holds no translation, so A's store does not move P and only waits for the
 * target that the discard raised. Required: P stays protected while B is held and B's store
 * into its own next instruction is seen (7). Without the request: P writable at once, 0.
 * Mode 0: the control (fexmac_invalidate). Mode 1: the unmatched write_end, which since the
 * adoption is refused without changing anything. Mode 2: the discard through
 * fexmac_testing_discard_translations (the request is still what makes it sound). */
static uint8_t *WNCode, *WNData;
static _Atomic int WNIn, WNHandled, WNSawWritable;
static void WNHook(void* Address) {
  if ((uint8_t*)Address >= WNData && (uint8_t*)Address < WNData + P16K && !atomic_exchange(&WNIn, 1)) {
    const uint64_t T0 = NowNs();
    while (HostProt(A(WNCode)) != 3 && NowNs() - T0 < 100000000ull) usleep(100);
    atomic_store(&WNSawWritable, HostProt(A(WNCode)) == 3);
    atomic_store(&WNHandled, 1);
  }
}
struct HR { fexmac_thread* Thread; fexmac_stop Stop; pthread_t Host; };
static void* HRRun(void* Arg) { struct HR* R = Arg; R->Stop = Run(R->Thread); return NULL; }
static int TestWriteEndNoBegin(int Mode) {
  WNCode = MapGuestMemory(P16K);
  WNData = MapGuestMemory(P16K);
  uint8_t* ACode = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x20000);
  uint8_t* P = WNCode;
  uint8_t* B = P;
  MovImm(&P, 6, A(WNData));
  MovImm(&P, 1, A(WNData) + 0x80C);
  Put(&P, "b8 01 00 00 00 f0 48 01 01 c6 05 01 00 00 00 07 b0 00 88 06 f4");
  P = ACode;
  uint8_t* AEntry = P;
  MovImm(&P, 6, A(WNData));
  MovImm(&P, 7, A(WNCode) + 0x800);
  Put(&P, "48 83 7e 08 00 74 f9 c6 07 90 f4");
  fexmac_install_fault_handlers();
  fexmac_context* C = NewContext(NULL, NULL);
  fexmac_memory_map(C, A(ACode), P16K, 5);
  fexmac_memory_map(C, A(WNCode), P16K, 7);
  fexmac_memory_map(C, A(WNData), P16K, 3);
  fexmac_memory_map(C, A(Stack), 0x20000, 3);
  struct HR RB = {.Thread = CreateThreadAt(C, A(B), A(Stack) + 0x8000)};
  struct HR RA = {.Thread = CreateThreadAt(C, A(AEntry), A(Stack) + 0x18000)};
  pthread_create(&RA.Host, NULL, HRRun, &RA);
  usleep(20000);
  fexmac_testing_set_fault_hook(WNHook);
  pthread_create(&RB.Host, NULL, HRRun, &RB);
  while (!atomic_load(&WNIn)) usleep(100);
  const int ProtBefore = HostProt(A(WNCode));
  fexmac_result R = FEXMAC_OK;
  if (Mode == 1) {
    /* No matching begin. Since the adoption: refused and NOTHING is changed (before, the
     * call returned the error and still discarded P's translations). */
    R = fexmac_memory_write_end(C, A(WNCode) + 0x3000, 16);
  } else if (Mode == 2) {
    /* A discard of P's translations that its caller does not announce, through the library's
     * one locked-discard routine (test entry): the routine itself must ask every thread for
     * a safe point, because P stays write-protected with B inside one of the translations. */
    fexmac_testing_discard_translations(C, A(WNCode), P16K);
  } else {
    fexmac_invalidate(C, A(WNCode), P16K); /* control: a plain invalidate (HasCode stays) */
  }
  ((volatile uint64_t*)WNData)[1] = 1; /* A stores into P now */
  pthread_join(RB.Host, NULL);
  fexmac_testing_set_fault_hook(NULL);
  pthread_join(RA.Host, NULL);
  const uint8_t Got = ((volatile uint8_t*)WNData)[0];
  printf("  mode %d: P host protection before %d; discard call result %d; A's store 0x%02x; B's next instruction gave %u (x86 7); P writable while B held %d; code writes %llu\n",
         Mode, ProtBefore, (int)R, WNCode[0x800], Got, atomic_load(&WNSawWritable), (unsigned long long)fexmac_memory_code_write_count(C));
  int Ok = RB.Stop.reason == FEXMAC_STOP_HALT && RA.Stop.reason == FEXMAC_STOP_HALT && Got == 7 && !atomic_load(&WNSawWritable);
  if (Mode == 1) {
    Ok = Ok && R == FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  printf("RESULT: %s wenobegin %d\n", Ok ? "PASS" : "FAIL", Mode);
  return Ok ? 0 : 1;
}
#endif

static const struct {
  const char* Args;
  const char* Env;
  unsigned Seconds;
} Standing5[] = {
#ifdef FEXMAC_TESTING
  {"wenobegin 0", NULL, 60}, {"wenobegin 1", NULL, 60}, {"wenobegin 2", NULL, 60}, {"lj 0", NULL, 60}, {"lj 1", NULL, 60},
  {"cachesplit 0 0", NULL, 60}, {"cachesplit 1 0", NULL, 60},
#else
  /* Byte checks in blocks split by a backward branch (0, 3), not split (1), split by a FORWARD
   * branch (2) and split twice (4), on a mixed host page (layout 0) and an RWX one (1). */
  {"split 0 3000 0", NULL, 120}, {"split 1 3000 0", NULL, 120}, {"split 2 3000 0", NULL, 120}, {"split 3 3000 0", NULL, 120}, {"split 4 3000 0", NULL, 120},
  {"split 0 3000 1", NULL, 120}, {"split 1 3000 1", NULL, 120}, {"split 2 3000 1", NULL, 120}, {"split 3 3000 1", NULL, 120}, {"split 4 3000 1", NULL, 120},
  {"split 2 3000 0", "REV_OPT=MULTIBLOCK=0", 120},
  {"crossrmw2 0", NULL, 120}, {"crossrmw2 1", NULL, 120}, {"crossrmw2 0", "REV_OPT=TSOENABLED=0", 120}, {"crossrmw2 1", "REV_OPT=TSOENABLED=0", 120},
  {"unmapexec 0", NULL, 60}, {"unmapexec 1", NULL, 60}, {"unmapexec 2", NULL, 60}, {"unmapexec 3", NULL, 60},
  {"hostfn 0", NULL, 60}, {"hostfn 1", NULL, 60}, {"embsync 0", NULL, 60}, {"embsync 1", NULL, 60},
#endif
};

static int RunStanding5(const char* Self) {
  int Failed = 0;
  const int Count = (int)(sizeof(Standing5) / sizeof(Standing5[0]));
  for (int I = 0; I < Count; ++I) {
    char Command[1024];
    snprintf(Command, sizeof(Command), "%s %s perl -e 'alarm %u; exec {$ARGV[0]} @ARGV' '%s' %s 2>&1", Standing5[I].Env ? "env" : "",
             Standing5[I].Env ? Standing5[I].Env : "", Standing5[I].Seconds, Self, Standing5[I].Args);
    printf("%s%s%s\n", Standing5[I].Env ? Standing5[I].Env : "", Standing5[I].Env ? " " : "", Standing5[I].Args);
    FILE* Out = popen(Command, "r");
    char Line[2048];
    int Passed = 0;
    while (Out && fgets(Line, sizeof(Line), Out)) {
      printf("  %s", Line);
      if (!strncmp(Line, "RESULT: PASS", 12)) Passed = 1;
    }
    const int Status = Out ? pclose(Out) : -1;
    if (!Passed || Status != 0) {
      printf("  FAIL: %s (status %d)\n", Standing5[I].Args, Status);
      ++Failed;
    } else {
      printf("  ok  : %s\n", Standing5[I].Args);
    }
  }
  printf("%s: %d subtests, %d failed\n", Failed ? "FAIL" : "PASS", Count, Failed);
  return Failed ? 1 : 0;
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc < 2) return RunStanding5(argv[0]);
  const char* T = argv[1];
  if (!strcmp(T, "split")) return TestSplit(atoi(argv[2]), (uint32_t)strtoul(argv[3], 0, 0), atoi(argv[4]));
#ifdef FEXMAC_TESTING
  if (!strcmp(T, "lj")) return TestLongJump(atoi(argv[2]));
  if (!strcmp(T, "wenobegin")) return TestWriteEndNoBegin(atoi(argv[2]));
#endif
  if (!strcmp(T, "unmapexec")) return TestUnmapExec(atoi(argv[2]));
  if (!strcmp(T, "hostfn")) return TestHostFn(atoi(argv[2]));
#if FEXMAC_VERSION_MINOR >= 4
  if (!strcmp(T, "cachesplit")) return TestCacheSplit(atoi(argv[2]), atoi(argv[3]));
#endif
#if FEXMAC_VERSION_MINOR >= 4
  if (!strcmp(T, "crossrmw2")) return TestCrossRmw2(atoi(argv[2]));
#endif
#if FEXMAC_VERSION_MINOR >= 4
  if (!strcmp(T, "embsync")) return TestEmbSync(atoi(argv[2]));
#endif
  if (!strcmp(T, "patchonce")) return TestPatchOnce(strtoull(argv[2], 0, 0), atoi(argv[3]));
  fprintf(stderr, "unknown probe\n");
  return 2;
}
