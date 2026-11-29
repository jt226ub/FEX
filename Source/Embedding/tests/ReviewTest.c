/* SPDX-License-Identifier: MIT */
/* Reviewer's tests of the host-call interface (round 4 task B review). Not part of the
 * author's branch. Each subtest prints "FINDING:" lines for behaviour that departs from
 * the header or the System V AMD64 ABI, and fails (Check) on what the header promises. */
#include "ReviewAsm.h"

#include <fenv.h>
#include <pthread.h>
#include <signal.h>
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
static uint64_t ReadFPCRHost(void) {
  uint64_t V;
  __asm__ volatile("mrs %0, fpcr" : "=r"(V));
  return V;
}
static void WriteFPCRHost(uint64_t V) {
  __asm__ volatile("msr fpcr, %0" ::"r"(V));
}

/* ======================================================================== */
/* rv-abi-full: every register class across a host call whose host function clobbers
 * every host register it may (x0-x18, all of v0-v31 in full, FPCR left changed). */

struct FullRecord {
  int Calls;
  uint64_t HostFPCRSeen;
  fexmac_x86_state AtPoint;
  fexmac_result StateResult;
  uint64_t Rsp;
};
static uint64_t HostFPCRAtRun;

static __attribute__((noinline)) void ClobberEverything(void) {
  __asm__ volatile(
    "movi v0.16b, #0x5a\n movi v1.16b, #0x5a\n movi v2.16b, #0x5a\n movi v3.16b, #0x5a\n"
    "movi v4.16b, #0x5a\n movi v5.16b, #0x5a\n movi v6.16b, #0x5a\n movi v7.16b, #0x5a\n"
    "movi v8.16b, #0x5a\n movi v9.16b, #0x5a\n movi v10.16b, #0x5a\n movi v11.16b, #0x5a\n"
    "movi v12.16b, #0x5a\n movi v13.16b, #0x5a\n movi v14.16b, #0x5a\n movi v15.16b, #0x5a\n"
    "movi v16.16b, #0x5a\n movi v17.16b, #0x5a\n movi v18.16b, #0x5a\n movi v19.16b, #0x5a\n"
    "movi v20.16b, #0x5a\n movi v21.16b, #0x5a\n movi v22.16b, #0x5a\n movi v23.16b, #0x5a\n"
    "movi v24.16b, #0x5a\n movi v25.16b, #0x5a\n movi v26.16b, #0x5a\n movi v27.16b, #0x5a\n"
    "movi v28.16b, #0x5a\n movi v29.16b, #0x5a\n movi v30.16b, #0x5a\n movi v31.16b, #0x5a\n"
    "mov x0, #0x5a\n mov x1, #0x5a\n mov x2, #0x5a\n mov x3, #0x5a\n mov x4, #0x5a\n mov x5, #0x5a\n"
    "mov x6, #0x5a\n mov x7, #0x5a\n mov x8, #0x5a\n mov x9, #0x5a\n mov x10, #0x5a\n mov x11, #0x5a\n"
    "mov x12, #0x5a\n mov x13, #0x5a\n mov x14, #0x5a\n mov x15, #0x5a\n mov x16, #0x5a\n mov x17, #0x5a\n"
    "mov x19, #0x5a\n mov x20, #0x5a\n mov x21, #0x5a\n mov x22, #0x5a\n mov x23, #0x5a\n mov x24, #0x5a\n"
    "mov x25, #0x5a\n mov x26, #0x5a\n mov x27, #0x5a\n mov x28, #0x5a\n"
    "msr nzcv, xzr\n" ::
      : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x19", "x20",
        "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12",
        "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
        "cc", "memory");
}

static fexmac_host_call_action FullHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct FullRecord* R = UserData;
  ++R->Calls;
  R->HostFPCRSeen = ReadFPCRHost();
  R->Rsp = Call->rsp;
  fexmac_x86_state_init(&R->AtPoint);
  R->StateResult = fexmac_thread_get_state(Thread, &R->AtPoint);
  ClobberEverything();
  /* Leave the host FPCR changed: round towards +inf, FZ. The guest must not see it. */
  WriteFPCRHost((ReadFPCRHost() & ~(3ull << 22)) | (1ull << 22) | (1ull << 24));
  Call->rax = 0x1234;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestAbiFull(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x40;
  struct FullRecord R;
  memset(&R, 0, sizeof(R));
  CheckResult(fexmac_host_call_add(Context, P, FullHost, &R), FEXMAC_OK, "add");
  /* Guest: ldmxcsr (RZ, no FZ), fldcw, pre-fill red zone pattern is done by host;
   * call P; then divsd xmm14 = 1/3 under the guest's mode; hlt. */
  uint32_t* MxcsrSlot = (uint32_t*)(M.Data + 0x100);
  *MxcsrSlot = 0x7F80; /* all masked, RC = toward zero */
  uint16_t* FcwSlot = (uint16_t*)(M.Data + 0x110);
  *FcwSlot = 0x0E7F; /* RC up (10), PC 64-bit */
  struct Asm A = {M.Code, 0};
  MovImm(&A, RCX, (uint64_t)(uintptr_t)MxcsrSlot);
  Bytes(&A, "0f ae 11"); /* ldmxcsr [rcx] */
  MovImm(&A, RCX, (uint64_t)(uintptr_t)FcwSlot);
  Bytes(&A, "d9 29"); /* fldcw [rcx] */
  MovImm(&A, RCX, 0xC1C1C1C1C1C1C1C1ull);
  CallTo(&A, P);
  MovImm(&A, RAX, 0x3FF0000000000000ull); /* 1.0 */
  MovqToXmm(&A, 14, RAX);
  MovImm(&A, RAX, 0x4024000000000000ull); /* 10.0 */
  MovqToXmm(&A, 13, RAX);
  Bytes(&A, "f2 45 0f 5e f5"); /* divsd xmm14, xmm13 */
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  for (int i = 0; i < 16; ++i) {
    S.xmm[i][0] = 0x1000ull + (uint64_t)i;
    S.xmm[i][1] = 0x2000ull + (uint64_t)i;
    S.ymm_high[i][0] = 0x3000ull + (uint64_t)i;
    S.ymm_high[i][1] = 0x4000ull + (uint64_t)i;
  }
  for (int i = 0; i < 16; ++i) {
    if (i != RSP && i != RCX) {
      S.gpr[i] = 0xA000ull + (uint64_t)i;
    }
  }
  S.rflags |= 0x400; /* DF set at the point (the guest broke the ABI; header: kept) */
  S.rip = (uint64_t)(uintptr_t)M.Code;
  S.gpr[RSP] = M.StackTop;
  SetState(Thread, &S);
  const fexmac_x86_state Before = GetState(Thread);
  const int AvxOn = Before.ymm_high[3][0] == 0x3003;
  printf("  guest AVX state %s\n", AvxOn ? "kept by set_state (AVX on)" : "zero (AVX off)");
  /* Red zone and stack arguments pattern around the point's rsp (StackTop - 8). */
  memset((uint8_t*)(uintptr_t)(M.StackTop - 0x200), 0x5A, 0x1F8);
  HostFPCRAtRun = ReadFPCRHost();
  fexmac_stop Stop = Run(Thread);
  const uint64_t FPCRAfter = ReadFPCRHost();
  S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT && R.Calls == 1, "ran to hlt with one host call (%d)", R.Calls);
  Check(R.HostFPCRSeen == HostFPCRAtRun, "host function runs with the host's FPCR (%#" PRIx64 " vs %#" PRIx64 ")", R.HostFPCRSeen, HostFPCRAtRun);
  Check(R.StateResult == FEXMAC_OK && R.AtPoint.mxcsr == 0x7F80 && R.AtPoint.fcw == 0x0E7F && (R.AtPoint.rflags & 0x400),
        "get_state at the point: MXCSR %#x, FCW %#x, DF %d", R.AtPoint.mxcsr, R.AtPoint.fcw, (int)((R.AtPoint.rflags >> 10) & 1));
  int Gpr = 1;
  for (int i = 0; i < 16; ++i) {
    if (i == RAX || i == RSP || i == RCX) {
      continue;
    }
    if (S.gpr[i] != 0xA000ull + (uint64_t)i) {
      printf("    gpr %d = %#" PRIx64 "\n", i, S.gpr[i]);
      Gpr = 0;
    }
  }
  Check(Gpr && S.gpr[RCX] == 0xC1C1C1C1C1C1C1C1ull, "all general registers but rax unchanged across the host call, rax result");
  int Xmm = 1, Ymm = 1;
  for (int i = 0; i < 16; ++i) {
    if (i == 13 || i == 14) {
      continue;
    }
    if (S.xmm[i][0] != 0x1000ull + (uint64_t)i || S.xmm[i][1] != 0x2000ull + (uint64_t)i) {
      if (i >= 2) {
        printf("    xmm%d = %#" PRIx64 ":%#" PRIx64 "\n", i, S.xmm[i][1], S.xmm[i][0]);
        Xmm = 0;
      }
    }
    if (AvxOn && (S.ymm_high[i][0] != 0x3000ull + (uint64_t)i || S.ymm_high[i][1] != 0x4000ull + (uint64_t)i)) {
      printf("    ymm%d high = %#" PRIx64 ":%#" PRIx64 "\n", i, S.ymm_high[i][1], S.ymm_high[i][0]);
      Ymm = 0;
    }
  }
  Check(Xmm, "xmm2-xmm15 (full 128 bits) unchanged though the host clobbered v0-v31");
  Check(Ymm, "ymm upper halves unchanged");
  /* xmm0/xmm1 results: host left call->xmm[0..1] as given (= the guest's values) */
  Check(S.xmm[0][0] == 0x1000 && S.xmm[1][0] == 0x1001, "xmm0/xmm1 = the record's (unchanged) values");
  Check(S.mxcsr == 0x7F80 && S.fcw == 0x0E7F, "MXCSR and FCW as at the point after the host left FPCR changed (%#x %#x)", S.mxcsr, S.fcw);
  /* 1/3 rounded toward zero */
  volatile double One = 1.0, Three = 10.0;
  fesetround(FE_TOWARDZERO);
  volatile double Rz = One / Three;
  fesetround(FE_TONEAREST);
  volatile double Rn = One / Three;
  uint64_t RzBits, RnBits;
  memcpy(&RzBits, (const void*)&Rz, 8);
  memcpy(&RnBits, (const void*)&Rn, 8);
  Check(S.xmm[14][0] == RzBits, "the guest's divide 1/10 after the return used the guest's rounding (got %#" PRIx64 ", RZ %#" PRIx64 ", RN %#" PRIx64 ")",
        S.xmm[14][0], RzBits, RnBits);
  Check((S.rflags & 0x400) != 0, "direction flag as at the point (set)");
  Check(FPCRAfter == HostFPCRAtRun, "host FPCR after fexmac_thread_run is the run's (%#" PRIx64 ")", FPCRAfter);
  WriteFPCRHost(HostFPCRAtRun);
  /* Red zone and above untouched by the call itself. */
  int Untouched = 1;
  const uint8_t* Z = (const uint8_t*)(uintptr_t)(M.StackTop - 0x200);
  for (size_t i = 0; i < 0x1F8; ++i) {
    if (Z[i] != 0x5A && (M.StackTop - 0x200 + i) < M.StackTop - 8 - 0) {
      Untouched = 0;
    }
  }
  Check(Untouched, "nothing below the return address was written by the host call");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-nested-redzone: a nested guest call leaves [point rsp - 128, point rsp) and the
 * caller's stack arguments alone, and is entered 16-aligned whatever the point's rsp. */

struct RedZone {
  uint64_t Pusher;
  int Problems;
  uint64_t EntryRspSeen;
  uint64_t PointRsp;
};
static fexmac_host_call_action RedZoneHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct RedZone* Z = UserData;
  Z->PointRsp = Call->rsp;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = Z->Pusher;
  uint64_t Extra[3] = {0x71, 0x72, 0x73};
  C.stack_args = Extra;
  C.stack_arg_count = 3;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  if (fexmac_thread_call(Thread, &C, &Stop) != FEXMAC_OK || Stop.reason != FEXMAC_STOP_RETURNED) {
    ++Z->Problems;
  }
  Z->EntryRspSeen = C.rdx;
  Call->rax = C.rax;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestNestedRedZone(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x40;
  struct RedZone Z;
  memset(&Z, 0, sizeof(Z));
  fexmac_host_call_add(Context, P, RedZoneHost, &Z);
  struct Asm A = {M.Code, 0x800};
  /* Pusher: rdx = rsp at entry; rax = [rsp+8] + [rsp+16] + [rsp+24]; pushes 32 values; ret */
  Z.Pusher = Here(&A);
  MovReg(&A, RDX, RSP);
  Bytes(&A, "48 8b 44 24 08 48 03 44 24 10 48 03 44 24 18");
  for (int i = 0; i < 32; ++i) {
    Push(&A, RBX);
  }
  AddRsp(&A, 0x7F);
  AddRsp(&A, 0x7F);
  AddRsp(&A, 0x02);
  Ret(&A);
  for (int Misalign = 0; Misalign < 2; ++Misalign) {
    A.At = (size_t)Misalign * 0x8000;
    const uint64_t Entry = Here(&A);
    MovImm(&A, RBX, 0xEEEEEEEEEEEEEEEEull);
    if (Misalign) {
      Push(&A, RBX);
    }
    CallTo(&A, P);
    Hlt(&A);
    const uint64_t Top = M.StackTop;
    memset((uint8_t*)(uintptr_t)(Top - 0x1000), 0x5A, 0x1000);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    Z.Problems = 0;
    const fexmac_stop Stop = RunFrom(Thread, Entry, Top);
    const fexmac_x86_state S = GetState(Thread);
    int Clean = 1;
    for (uint64_t a = Z.PointRsp - 128; a < Z.PointRsp; ++a) {
      if (*(uint8_t*)(uintptr_t)a != 0x5A) {
        Clean = 0;
      }
    }
    Check(Stop.reason == FEXMAC_STOP_HALT && Z.Problems == 0 && S.gpr[RAX] == 0x71 + 0x72 + 0x73, "nested call with 3 stack arguments ran (%" PRIx64 ")",
          S.gpr[RAX]);
    Check(Clean, "point rsp %s: the 128 bytes below the point's rsp untouched", Misalign ? "misaligned" : "aligned");
    Check(((Z.EntryRspSeen + 8) & 15) == 0, "nested function entered with rsp + 8 16-aligned (rsp %#" PRIx64 ")", Z.EntryRspSeen);
    fexmac_thread_destroy(Thread);
  }
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-transfers: a jump table, call [reg], a point at a 4K guest page boundary and at a
 * 16K host page boundary reached by running on, the first/last/between/past points of
 * a range. */

static fexmac_host_call_action CountHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  int* N = UserData;
  ++*N;
  Call->rax = 0x100 + Call->index;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestTransfers(void) {
  fexmac_install_fault_handlers();
  const fexmac_option Multi[] = {{"MULTIBLOCK", "1"}};
  for (int Mb = 0; Mb < 2; ++Mb) {
    struct Mem M = MapMem();
    Writable(&M);
    fexmac_context* Context = CreateContextWithOptions(Multi, Mb ? 1 : 0, NULL, NULL);
    RegisterMem(Context, &M);
    int Calls = 0;
    /* Real code (mov eax, 0x77; ret) at all candidate addresses so that a miss shows. */
    const uint64_t Range = (uint64_t)(uintptr_t)M.Code + 0x2000;
    for (int i = 0; i < 7; ++i) {
      memcpy(M.Code + 0x2000 + 8 * i, "\xb8\x77\x00\x00\x00\xc3", 6);
    }
    CheckResult(fexmac_host_call_add_range(Context, Range, 16, 3, CountHost, &Calls), FEXMAC_OK, "range of 3, stride 16");
    const uint64_t PageEdge = (uint64_t)(uintptr_t)M.Code + 0x1000;   /* 4K guest page boundary */
    const uint64_t HostEdge = (uint64_t)(uintptr_t)M.Code + 0x4000;   /* 16K host page boundary */
    memcpy(M.Code + 0x1000, "\xb8\x77\x00\x00\x00\xc3", 6);
    memcpy(M.Code + 0x4000, "\xb8\x77\x00\x00\x00\xc3", 6);
    CheckResult(fexmac_host_call_add(Context, PageEdge, CountHost, &Calls), FEXMAC_OK, "page edge point");
    CheckResult(fexmac_host_call_add(Context, HostEdge, CountHost, &Calls), FEXMAC_OK, "host page edge point");
    /* Functions that run on into the edges: nops up to the boundary. */
    const uint64_t RunOn1 = PageEdge - 7, RunOn2 = HostEdge - 7;
    memset(M.Code + 0x1000 - 7, 0x90, 7);
    memset(M.Code + 0x4000 - 7, 0x90, 7);
    /* Jump table at Data: 3 entries */
    uint64_t* Table = (uint64_t*)(M.Data + 0x200);
    Table[0] = Range;
    Table[1] = Range + 32;
    Table[2] = Range + 8; /* between points: real code */
    struct Asm A = {M.Code, 0};
    MovImm(&A, RBX, 0);
    /* 1: jmp [r11 + rcx*8] for rcx = 0, 1, 2 with a hand-pushed return address */
    for (int i = 0; i < 3; ++i) {
      MovImm(&A, R11, (uint64_t)(uintptr_t)Table);
      MovImm(&A, RCX, (uint64_t)i);
      const size_t At = A.At;
      Bytes(&A, "4c 8d 15");
      D32(&A, 0);
      Push(&A, R10);
      Bytes(&A, "41 ff 24 cb"); /* jmp [r11 + rcx*8] */
      const uint32_t Disp = (uint32_t)(Here(&A) - (uint64_t)(uintptr_t)(A.Base + At + 7));
      memcpy(A.Base + At + 3, &Disp, 4);
      Bytes(&A, "48 c1 e3 0c"); /* shl rbx, 12 */
      AddReg(&A, RBX, RAX);
    }
    /* 2: call [r11] at the last point */
    memcpy(M.Data + 0x300, &(uint64_t){Range + 32}, 8);
    MovImm(&A, R11, (uint64_t)(uintptr_t)(M.Data + 0x300));
    Bytes(&A, "41 ff 13");
    MovReg(&A, R12, RAX);
    /* 3: one past the last point (real code) */
    CallTo(&A, Range + 48);
    MovReg(&A, R13, RAX);
    /* 4,5: run on into the edges */
    CallTo(&A, RunOn1);
    MovReg(&A, R14, RAX);
    CallTo(&A, RunOn2);
    MovReg(&A, R15, RAX);
    Hlt(&A);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    for (int Round = 0; Round < 3; ++Round) {
      Calls = 0;
      const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
      const fexmac_x86_state S = GetState(Thread);
      Check(Stop.reason == FEXMAC_STOP_HALT, "%s round %d ran (%d)", Mb ? "multiblock" : "single", Round, Stop.reason);
      const uint64_t ExpRbx = (((0x100ull << 12) + 0x102) << 12) + 0x77;
      Check(S.gpr[RBX] == ExpRbx, "jump table: first point, last point, between points = guest code (%#" PRIx64 ")", S.gpr[RBX]);
      Check(S.gpr[R12] == 0x102 && S.gpr[R13] == 0x77, "call [r11] to the last point; one past it is guest code (%#" PRIx64 " %#" PRIx64 ")",
            S.gpr[R12], S.gpr[R13]);
      Check(S.gpr[R14] == 0x100 && S.gpr[R15] == 0x100, "running on into a point at a 4K page edge and at a 16K page edge (%#" PRIx64 " %#" PRIx64 ")",
            S.gpr[R14], S.gpr[R15]);
      Check(Calls == 5, "5 host calls (%d)", Calls);
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}

/* ======================================================================== */
/* rv-late-multiblock: code translated (multiblock, block-linked, return-predicted)
 * THROUGH an address, then the address registered; then removed. Also via a second
 * guest thread (other thread's lookup cache) and invalidate over a point. */

static void WriteThroughProgram(struct Mem* M, uint64_t* Start, uint64_t* PointOut) {
  /* f at Code+0xFF0: mov eax, 1; nops past the 4K boundary; at Code+0x1008: add eax, 2;
   * jz never; add eax, 4; ret. Main: loop 500: call f; add rbx, rax; hlt. */
  struct Asm A = {M->Code, 0xFF0};
  Bytes(&A, "b8 01 00 00 00");
  while (Here(&A) < (uint64_t)(uintptr_t)M->Code + 0x1008) {
    B(&A, 0x90);
  }
  *PointOut = Here(&A);
  Bytes(&A, "83 c0 02");      /* add eax, 2 (the point) */
  Bytes(&A, "0f 84 10 00 00 00"); /* jz +16 (multiblock target) */
  Bytes(&A, "83 c0 04");
  Ret(&A);
  A.At = 0;
  *Start = Here(&A);
  MovImm(&A, RBX, 0);
  MovImm(&A, RCX, 500);
  const uint64_t Top = Here(&A);
  Push(&A, RCX);
  CallTo(&A, (uint64_t)(uintptr_t)M->Code + 0xFF0);
  Pop(&A, RCX);
  AddReg(&A, RBX, RAX);
  LoopRcx(&A, Top);
  Hlt(&A);
}

static void TestLateMultiblock(void) {
  fexmac_install_fault_handlers();
  const fexmac_option Multi[] = {{"MULTIBLOCK", "1"}};
  for (int Mb = 0; Mb < 2; ++Mb) {
    struct Mem M = MapMem();
    Writable(&M);
    fexmac_context* Context = CreateContextWithOptions(Multi, Mb ? 1 : 0, NULL, NULL);
    RegisterMem(Context, &M);
    uint64_t Start, P;
    WriteThroughProgram(&M, &Start, &P);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    int Calls = 0;
    for (int Round = 0; Round < 6; ++Round) {
      /* 0: plain; 1: registered; 2: removed; 3: registered; 4: invalidate the point; 5: removed */
      if (Round == 1 || Round == 3) {
        CheckResult(fexmac_host_call_add(Context, P, CountHost, &Calls), FEXMAC_OK, "add");
      } else if (Round == 2 || Round == 5) {
        CheckResult(fexmac_host_call_remove(Context, P), FEXMAC_OK, "remove");
      } else if (Round == 4) {
        CheckResult(fexmac_invalidate(Context, P - 0x100, 0x200), FEXMAC_OK, "invalidate around the point");
      }
      Calls = 0;
      const fexmac_stop Stop = RunFrom(Thread, Start, M.StackTop);
      const fexmac_x86_state S = GetState(Thread);
      const int Reg = Round == 1 || Round == 3 || Round == 4;
      const uint64_t Exp = Reg ? 500ull * 0x100 : 500ull * 7;
      Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RBX] == Exp && Calls == (Reg ? 500 : 0) && S.gpr[RSP] == M.StackTop,
            "%s round %d (%s): rbx %#" PRIx64 " (expected %#" PRIx64 "), host calls %d", Mb ? "multiblock" : "single", Round,
            Reg ? "registered" : "not registered", S.gpr[RBX], Exp, Calls);
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}

/* rv-late-other-thread: another guest thread loops calling an address with real code
 * while this thread registers it and later removes it. After the add returns, at most
 * one more run of the guest code; after the remove returns, at most one more host call. */
struct LateLoop {
  fexmac_thread* Thread;
  uint64_t Start;
  uint64_t Rsp;
  volatile uint64_t* RealCount;
  uint64_t HostCount;
  fexmac_stop Stop;
};
static fexmac_host_call_action AtomicCountHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)Call;
  struct LateLoop* L = UserData;
  __atomic_fetch_add(&L->HostCount, 1, __ATOMIC_SEQ_CST);
  return FEXMAC_HOST_CALL_RETURN;
}
static void* LateLoopMain(void* Arg) {
  struct LateLoop* L = Arg;
  L->Stop = RunFrom(L->Thread, L->Start, L->Rsp);
  return NULL;
}
static int WaitFor(volatile uint64_t* V, uint64_t Target, uint64_t TimeoutNs) {
  const uint64_t End = NowNs() + TimeoutNs;
  while (__atomic_load_n(V, __ATOMIC_SEQ_CST) < Target) {
    if (NowNs() > End) {
      return 0;
    }
    sched_yield();
  }
  return 1;
}

static void TestLateOtherThread(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  volatile uint64_t* Real = (volatile uint64_t*)(M.Data + 0x100);
  volatile uint64_t* Flag = (volatile uint64_t*)(M.Data + 0x200);
  *Real = 0;
  *Flag = 0;
  /* P: inc qword [rdi]; ret.  Loop: call P; cmp qword [rsi], 0; je loop; hlt */
  const uint64_t P = (uint64_t)(uintptr_t)M.Code + 0x3000;
  memcpy(M.Code + 0x3000, "\x48\xff\x07\xc3", 4);
  struct Asm A = {M.Code, 0};
  MovImm(&A, RDI, (uint64_t)(uintptr_t)Real);
  MovImm(&A, RSI, (uint64_t)(uintptr_t)Flag);
  const uint64_t Top = Here(&A);
  CallTo(&A, P);
  Bytes(&A, "48 83 3e 00 0f 84");
  D32(&A, (uint32_t)(Top - (Here(&A) + 4)));
  Hlt(&A);
  struct LateLoop L;
  memset(&L, 0, sizeof(L));
  fexmac_thread_create(Context, &L.Thread);
  L.Start = (uint64_t)(uintptr_t)M.Code;
  L.Rsp = M.StackTop;
  pthread_t T;
  pthread_create(&T, NULL, LateLoopMain, &L);
  int AddLate = 0, RemoveLate = 0, Timeouts = 0;
  uint64_t WorstAdd = 0, WorstRemove = 0;
  for (int Cycle = 0; Cycle < 200; ++Cycle) {
    if (!WaitFor(Real, *Real + 1000, 5000000000ull)) {
      ++Timeouts;
      break;
    }
    CheckResult(fexmac_host_call_add(Context, P, AtomicCountHost, &L), FEXMAC_OK, "add while running");
    const uint64_t R0 = *Real;
    if (!WaitFor((volatile uint64_t*)&L.HostCount, L.HostCount + 1000, 5000000000ull)) {
      ++Timeouts;
      break;
    }
    const uint64_t R1 = *Real;
    if (R1 - R0 > 1) {
      ++AddLate;
      WorstAdd = R1 - R0 > WorstAdd ? R1 - R0 : WorstAdd;
    }
    CheckResult(fexmac_host_call_remove(Context, P), FEXMAC_OK, "remove while running");
    const uint64_t H0 = __atomic_load_n(&L.HostCount, __ATOMIC_SEQ_CST);
    if (!WaitFor(Real, *Real + 1000, 5000000000ull)) {
      ++Timeouts;
      break;
    }
    const uint64_t H1 = __atomic_load_n(&L.HostCount, __ATOMIC_SEQ_CST);
    if (H1 - H0 > 1) {
      ++RemoveLate;
      WorstRemove = H1 - H0 > WorstRemove ? H1 - H0 : WorstRemove;
    }
  }
  *Flag = 1;
  pthread_join(T, NULL);
  Check(Timeouts == 0, "no cycle stalled (timeouts %d)", Timeouts);
  Check(L.Stop.reason == FEXMAC_STOP_HALT, "the looping thread ended at its hlt (%d)", L.Stop.reason);
  Check(AddLate == 0, "after add returned, the other thread ran the old guest code at most once (late cycles %d, worst %" PRIu64 ")", AddLate, WorstAdd);
  Check(RemoveLate == 0, "after remove returned, at most one more host call (late cycles %d, worst %" PRIu64 ")", RemoveLate, WorstRemove);
  fexmac_thread_destroy(L.Thread);
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-exact: faults in the instruction just before and just after a host call. */

static void TestExact(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  int Calls = 0;
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x80;
  fexmac_host_call_add(Context, P, CountHost, &Calls);
  for (int After = 0; After < 2; ++After) {
    struct Asm A = {M.Code, (size_t)After * 0x8000};
    const uint64_t Entry = Here(&A);
    MovImm(&A, RCX, (uint64_t)(uintptr_t)M.Hole);
    MovImm(&A, RBX, 0x55);
    uint64_t Fault = 0;
    if (!After) {
      Fault = Here(&A);
      Bytes(&A, "48 8b 01"); /* mov rax, [rcx] */
    }
    CallTo(&A, P);
    if (After) {
      Fault = Here(&A);
      Bytes(&A, "48 89 01"); /* mov [rcx], rax */
    }
    Hlt(&A);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    Calls = 0;
    const fexmac_stop Stop = RunFrom(Thread, Entry, M.StackTop);
    const fexmac_x86_state S = GetState(Thread);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == Fault && S.rip == Fault && Calls == After &&
            S.gpr[RSP] == M.StackTop && (!After || S.gpr[RAX] == 0x100),
          "fault %s the call: exact (rip %#" PRIx64 " expected %#" PRIx64 ", calls %d, rax %#" PRIx64 ")", After ? "after" : "before", S.rip, Fault, Calls,
          S.gpr[RAX]);
    fexmac_thread_destroy(Thread);
  }
  fexmac_context_destroy(Context);
}

/* rv-trap-flag: TF set when the guest calls a point. */
static void TestTrapFlag(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  int Calls = 0;
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x80;
  fexmac_host_call_add(Context, P, CountHost, &Calls);
  struct Asm A = {M.Code, 0};
  CallTo(&A, P);
  const uint64_t After = Here(&A);
  Bytes(&A, "90 90");
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.rip = (uint64_t)(uintptr_t)M.Code;
  S.gpr[RSP] = M.StackTop;
  S.rflags |= 0x100;
  SetState(Thread, &S);
  for (int i = 0; i < 6; ++i) {
    const fexmac_stop Stop = Run(Thread);
    S = GetState(Thread);
    printf("  step %d: stop %s (%d) at %#" PRIx64 ", rip %#" PRIx64 ", calls %d, TF %d%s\n", i, StopName(Stop.reason), Stop.reason, Stop.instruction_address,
           S.rip, Calls, (int)((S.rflags >> 8) & 1), S.rip == P ? "  <- at the point" : (S.rip == After ? "  <- after the call" : ""));
    if (Stop.reason == FEXMAC_STOP_HALT) {
      break;
    }
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-unwind-continue: the header says "Continuing the call disarms the check for it". */

static uint64_t SwitchFn, LeafPoint2;
static int LeafCalls2;
static fexmac_host_call_action Leaf2(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  ++LeafCalls2;
  Call->rax = 42;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestUnwindContinue(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  LeafPoint2 = (uint64_t)(uintptr_t)M.Hole + 0x200;
  fexmac_host_call_add(Context, LeafPoint2, Leaf2, NULL);
  /* A guest function that switches to a stack ABOVE the one it was called on (a fiber
   * or a coroutine whose stack was allocated higher), makes a host call there, switches
   * back and returns: legitimate code that unwinds nothing. */
  struct Asm A = {M.Code, 0x100};
  SwitchFn = Here(&A);
  MovReg(&A, R12, RSP);
  MovImm(&A, RSP, M.StackTop + 0x80); /* the fiber stack (higher) */
  CallTo(&A, LeafPoint2);
  MovReg(&A, RSP, R12);
  Ret(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RSP] = M.StackTop - 0x10000; /* the thread's own stack, lower */
  SetState(Thread, &S);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = SwitchFn;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  LeafCalls2 = 0;
  CheckResult(fexmac_thread_call(Thread, &C, &Stop), FEXMAC_OK, "top-level call");
  printf("  top-level guest call on a fiber stack above its own: stop %s, leaf calls %d\n", StopName(Stop.reason), LeafCalls2);
  if (Stop.reason == FEXMAC_STOP_GUEST_UNWOUND) {
    printf("  FINDING: false positive at top level (no host frame was crossed)\n");
    int Again = 0;
    for (int i = 0; i < 3 && Stop.reason == FEXMAC_STOP_GUEST_UNWOUND; ++i) {
      fexmac_thread_run(Thread, &Stop);
      ++Again;
      printf("  continued (%d): stop %s, leaf calls %d\n", Again, StopName(Stop.reason), LeafCalls2);
    }
    Check(Stop.reason == FEXMAC_STOP_RETURNED && C.rax == 42,
          "header: 'Continuing the call disarms the check for it' -- the continued call returns (stop %s)", StopName(Stop.reason));
  } else {
    Check(Stop.reason == FEXMAC_STOP_RETURNED && C.rax == 42, "returned");
  }
  if (fexmac_thread_call_depth(Thread)) {
    fexmac_thread_call_abandon(Thread);
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* rv-unwind-undetected: a nested guest call longjmps to the outer guest frame and then
 * reaches a stop that is neither a host call nor a system call. */
struct Undetected {
  uint64_t Jumper;
  uint64_t AfterCall;
  uint64_t OuterRsp;
  fexmac_stop NestedStop;
  int HostCalls;
  uint64_t CounterAddr;
};
static fexmac_host_call_action UndetectedHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Undetected* U = UserData;
  ++U->HostCalls;
  if (U->HostCalls > 1) {
    Call->rax = 7;
    return FEXMAC_HOST_CALL_RETURN;
  }
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = U->Jumper;
  C.args[0] = Call->rsp + 8;  /* the outer frame's rsp after the return */
  C.args[1] = U->AfterCall;   /* longjmp target: just after the outer `call P` */
  C.args[3] = U->CounterAddr; /* rcx as the outer code had it */
  fexmac_stop_init(&U->NestedStop);
  fexmac_thread_call(Thread, &C, &U->NestedStop);
  /* An embedder would handle the stop it got here as belonging to the nested call. */
  Call->rax = 9;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestUnwindUndetected(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  struct Undetected U;
  memset(&U, 0, sizeof(U));
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x300;
  fexmac_host_call_add(Context, P, UndetectedHost, &U);
  volatile uint64_t* Counter = (volatile uint64_t*)(M.Data + 0x40);
  *Counter = 0;
  U.CounterAddr = (uint64_t)(uintptr_t)Counter;
  struct Asm A = {M.Code, 0x400};
  U.Jumper = Here(&A);
  MovReg(&A, RSP, RDI);
  MovImm(&A, RAX, 5);
  JmpReg(&A, RSI);
  A.At = 0;
  MovImm(&A, RCX, (uint64_t)(uintptr_t)Counter);
  CallTo(&A, P);
  U.AfterCall = Here(&A);
  Bytes(&A, "48 ff 01"); /* inc qword [rcx]: the outer code's effect */
  MovReg(&A, RBX, RAX);
  MovImm(&A, RDX, (uint64_t)(uintptr_t)M.Hole);
  Bytes(&A, "48 8b 12"); /* mov rdx, [rdx]: a guest fault (stands for any non-host-call stop) */
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  printf("  nested call's stop: %s at %#" PRIx64 "; outer stop: %s at %#" PRIx64 "; outer code's increment ran %" PRIu64 " times\n",
         StopName(U.NestedStop.reason), U.NestedStop.instruction_address, StopName(Stop.reason), Stop.instruction_address, *Counter);
  if (U.NestedStop.reason != FEXMAC_STOP_GUEST_UNWOUND) {
    printf("  FINDING: guest left the nested call's frame and the stop was reported as %s to the nested level, not as unwinding;"
           " the outer guest code's effect ran %" PRIu64 " times\n",
           StopName(U.NestedStop.reason), *Counter);
  }
  Check(U.NestedStop.reason == FEXMAC_STOP_GUEST_UNWOUND || U.NestedStop.reason == FEXMAC_STOP_RETURNED,
        "a guest leaving a nested call's frame is reported as unwinding at the stop it reaches");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-refusals: calls from another host thread while the thread runs (in guest code and
 * in a host function); destroying the thread and the context from inside a host
 * function; set_state of rip/rsp from a host function. */

struct Busy {
  fexmac_context* Context;
  fexmac_thread* Thread;
  volatile int InHost;
  volatile int Release;
  fexmac_result DestroyThread, DestroyContext, OtherRun, OtherCall, OtherAbandon, OtherGet;
  int Mode;
  uint64_t AltReturn;
};
static fexmac_host_call_action BusyHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Busy* Bz = UserData;
  if (Bz->Mode == 0) {
    Bz->InHost = 1;
    while (!Bz->Release) {
      sched_yield();
    }
    Bz->InHost = 0;
    return FEXMAC_HOST_CALL_RETURN;
  }
  if (Bz->Mode == 1) {
    Bz->DestroyThread = fexmac_thread_destroy(Thread);
    Bz->DestroyContext = fexmac_context_destroy(Bz->Context);
    return FEXMAC_HOST_CALL_RETURN;
  }
  /* Mode 2: set_state moves rsp past the return address to an alternative one and sets
   * rip elsewhere, then RETURN. */
  fexmac_x86_state S;
  fexmac_x86_state_init(&S);
  fexmac_thread_get_state(Thread, &S);
  S.gpr[RSP] = Call->rsp + 8;
  S.rip = 0x1234;
  S.gpr[RBX] = 0xBB;
  fexmac_thread_set_state(Thread, &S);
  Call->rax = 0xAA;
  return FEXMAC_HOST_CALL_RETURN;
}
static void* BusyRunner(void* Arg) {
  struct Busy* Bz = Arg;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_run(Bz->Thread, &Stop);
  return NULL;
}

static void TestRefusalsReview(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  struct Busy Bz;
  memset(&Bz, 0, sizeof(Bz));
  Bz.Context = CreateContext(NULL, NULL);
  RegisterMem(Bz.Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x40;
  fexmac_host_call_add(Bz.Context, P, BusyHost, &Bz);
  struct Asm A = {M.Code, 0};
  /* spin until [Data] != 0, then call P, then hlt */
  MovImm(&A, RCX, (uint64_t)(uintptr_t)M.Data);
  const uint64_t Top = Here(&A);
  Bytes(&A, "48 83 39 00 0f 84");
  D32(&A, (uint32_t)(Top - (Here(&A) + 4)));
  CallTo(&A, P);
  Hlt(&A);
  *(volatile uint64_t*)M.Data = 0;
  fexmac_thread_create(Bz.Context, &Bz.Thread);
  fexmac_x86_state S = GetState(Bz.Thread);
  S.rip = (uint64_t)(uintptr_t)M.Code;
  S.gpr[RSP] = M.StackTop;
  SetState(Bz.Thread, &S);
  pthread_t T;
  pthread_create(&T, NULL, BusyRunner, &Bz);
  usleep(100000);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = (uint64_t)(uintptr_t)M.Code;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_x86_state St;
  fexmac_x86_state_init(&St);
  Check(fexmac_thread_call(Bz.Thread, &C, &Stop) == FEXMAC_ERROR_BUSY, "thread_call from another host thread while it runs guest code: BUSY");
  Check(fexmac_thread_run(Bz.Thread, &Stop) == FEXMAC_ERROR_BUSY, "thread_run from another host thread: BUSY");
  Check(fexmac_thread_call_abandon(Bz.Thread) == FEXMAC_ERROR_BUSY, "abandon from another host thread: BUSY");
  *(volatile uint64_t*)M.Data = 1;
  while (!Bz.InHost) {
    sched_yield();
  }
  Check(fexmac_thread_call(Bz.Thread, &C, &Stop) == FEXMAC_ERROR_BUSY, "thread_call from another host thread while it is in a host function: BUSY");
  Check(fexmac_thread_get_state(Bz.Thread, &St) == FEXMAC_ERROR_BUSY, "get_state from another host thread while in a host function: BUSY (%d)",
        fexmac_thread_get_state(Bz.Thread, &St));
  Check(fexmac_host_call_remove(Bz.Context, P) == FEXMAC_OK, "removing the point whose host function runs on another thread");
  Bz.Release = 1;
  pthread_join(T, NULL);
  fexmac_thread_destroy(Bz.Thread);

  /* Destroy from inside */
  fexmac_host_call_add(Bz.Context, P, BusyHost, &Bz);
  Bz.Mode = 1;
  fexmac_thread_create(Bz.Context, &Bz.Thread);
  Stop = RunFrom(Bz.Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(Bz.DestroyThread == FEXMAC_ERROR_BUSY && Bz.DestroyContext == FEXMAC_ERROR_BUSY && Stop.reason == FEXMAC_STOP_HALT,
        "thread_destroy (%d) and context_destroy (%d) from the thread's own host function are refused; run went on to hlt (%s)", Bz.DestroyThread,
        Bz.DestroyContext, StopName(Stop.reason));

  /* set_state of rsp and rip, then RETURN */
  Bz.Mode = 2;
  A.At = 0x8000;
  const uint64_t Mode2 = Here(&A);
  MovImm(&A, RAX, 0);
  const size_t At = A.At;
  Bytes(&A, "4c 8d 15"); /* lea r10, [rip + alt] */
  D32(&A, 0);
  Push(&A, R10);
  CallTo(&A, P);
  MovImm(&A, R13, 1); /* the normal return path */
  Hlt(&A);
  const uint64_t Alt = Here(&A);
  memcpy(A.Base + At + 3, &(uint32_t){(uint32_t)(Alt - (uint64_t)(uintptr_t)(A.Base + At + 7))}, 4);
  MovImm(&A, R13, 2); /* the alternative */
  Hlt(&A);
  Stop = RunFrom(Bz.Thread, Mode2, M.StackTop);
  S = GetState(Bz.Thread);
  printf("  set_state(rsp + 8, rip = 0x1234, rbx) in a host function, then RETURN: stop %s, path %" PRIu64 ", rax %#" PRIx64 ", rbx %#" PRIx64
         ", rsp %s\n",
         StopName(Stop.reason), S.gpr[R13], S.gpr[RAX], S.gpr[RBX], S.gpr[RSP] == M.StackTop ? "= top" : "moved");
  fexmac_thread_destroy(Bz.Thread);
  fexmac_context_destroy(Bz.Context);
}

/* ======================================================================== */
/* rv-host-write-shared-page: a host function writes guest DATA that shares a 16K host
 * page with translated guest code (4K guest pages), without write_begin. */
static uint8_t* SharedDataTarget;
static fexmac_host_call_action WritingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  SharedDataTarget[0] = 0x42; /* a plain native store, as memcpy/memset imports do */
  Call->rax = 1;
  return FEXMAC_HOST_CALL_RETURN;
}
static void TestHostWriteSharedPage(void) {
  fexmac_install_fault_handlers();
  uint8_t* Region = MapGuestMemory(0x8000); /* 16K-aligned by mmap; first 16K is one host page */
  uint8_t* Stack = MapGuestMemory(0x10000);
  fexmac_context* Context = CreateContext(NULL, NULL);
  memset(Region, 0xCC, 0x4000);
  /* guest code in the first 4K, guest data in the third 4K of the same 16K host page */
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Region, 0x1000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_ALLOW_UNENFORCED), FEXMAC_OK, "map code 4K");
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Region + 0x1000, 0x3000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_ALLOW_UNENFORCED), FEXMAC_OK, "map data 12K");
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "map stack");
  SharedDataTarget = Region + 0x2000;
  const uint64_t P = (uint64_t)(uintptr_t)Region + 0x800; /* the point inside the code page */
  fexmac_host_call_add(Context, P, WritingHost, NULL);
  struct Asm A = {Region, 0};
  CallTo(&A, P);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  printf("  running; if the next line is missing the process died in the host function's store\n");
  fflush(stdout);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)Region, (uint64_t)(uintptr_t)Stack + 0x8000);
  printf("  survived: stop %s at %#" PRIx64 " fault %#" PRIx64 " access %u, region %p, data %#x\n", StopName(Stop.reason), Stop.instruction_address,
         Stop.fault_address, (unsigned)Stop.access, (void*)Region, SharedDataTarget[0]);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ======================================================================== */
/* rv-signal-in-host: an embedder's asynchronous signal arriving during a host function. */
static volatile sig_atomic_t Usr1Seen;
static void Usr1Handler(int Sig) {
  (void)Sig;
  Usr1Seen = 1;
}
static pthread_t HostThreadId;
static volatile int SignalReady;
static fexmac_host_call_action SignalHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  SignalReady = 1;
  const uint64_t End = NowNs() + 3000000000ull;
  while (!Usr1Seen && NowNs() < End) {
  }
  Call->rax = Usr1Seen ? 1 : 0;
  return FEXMAC_HOST_CALL_RETURN;
}
static void* Signaller(void* Arg) {
  (void)Arg;
  while (!SignalReady) {
    sched_yield();
  }
  pthread_kill(HostThreadId, SIGUSR1);
  return NULL;
}
static void TestSignalInHost(void) {
  fexmac_install_fault_handlers();
  signal(SIGUSR1, Usr1Handler);
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x40;
  fexmac_host_call_add(Context, P, SignalHost, NULL);
  struct Asm A = {M.Code, 0};
  CallTo(&A, P);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  HostThreadId = pthread_self();
  pthread_t T;
  pthread_create(&T, NULL, Signaller, NULL);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  pthread_join(T, NULL);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 1, "the embedder's SIGUSR1 handler ran during the host function, which returned");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}


/* rv-guestcall-al: al = vector_count at a guest call's first instruction (top level and
 * nested); a host function adding and removing points from inside itself. */
static uint64_t AlFn;
static fexmac_context* AlContext;
static uint64_t AlOther;
static int AlOtherCalls;
static fexmac_host_call_action AlOtherHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  ++AlOtherCalls;
  Call->rax = 0x99;
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action AlHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)UserData;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = AlFn;
  C.vector_count = 5;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  Call->rax = C.rax;
  /* register another point and remove it again later, from inside a host function */
  Call->rdx = fexmac_host_call_add(AlContext, AlOther, AlOtherHost, NULL);
  return FEXMAC_HOST_CALL_RETURN;
}
static void TestGuestCallAl(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  AlContext = CreateContext(NULL, NULL);
  RegisterMem(AlContext, &M);
  struct Asm A = {M.Code, 0x800};
  AlFn = Here(&A);
  Bytes(&A, "48 c7 c0 ff ff ff ff"); /* mov rax, -1 would hide al; so instead: */
  A.At = 0x800;
  Bytes(&A, "0f b6 c0"); /* movzx eax, al */
  Ret(&A);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x40;
  AlOther = (uint64_t)(uintptr_t)M.Hole + 0x80;
  fexmac_host_call_add(AlContext, P, AlHost, NULL);
  A.At = 0;
  MovImm(&A, RAX, 0x1234);
  CallTo(&A, P);
  MovReg(&A, RBX, RAX);
  MovReg(&A, R12, RDX);
  CallTo(&A, AlOther);
  MovReg(&A, R13, RAX);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(AlContext, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RSP] = M.StackTop;
  SetState(Thread, &S);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = AlFn;
  C.vector_count = 3;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  Check(Stop.reason == FEXMAC_STOP_RETURNED && C.rax == 3, "top-level guest call: al = vector_count (%" PRIu64 ")", C.rax);
  Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RBX] == 5, "nested guest call: al = vector_count (%" PRIu64 ")", S.gpr[RBX]);
  Check(S.gpr[R12] == FEXMAC_OK && S.gpr[R13] == 0x99 && AlOtherCalls == 1, "a point added from inside a host function is live after it returns (%" PRIu64 ", %#" PRIx64 ")",
        S.gpr[R12], S.gpr[R13]);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(AlContext);
}


/* rv-return-page: the library's reserved return address is a host mmap the kernel placed;
 * an embedder with a fixed guest layout may map over it. */
static void TestReturnPage(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  struct Asm A = {M.Code, 0};
  Bytes(&A, "48 8b 04 24"); /* mov rax, [rsp]: the return address */
  Ret(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RSP] = M.StackTop;
  SetState(Thread, &S);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = (uint64_t)(uintptr_t)M.Code;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  const uint64_t Ret = C.rax;
  printf("  the library's return address: %#" PRIx64 " (code at %p, stack at %p)\n", Ret, (void*)M.Code, (void*)M.Stack);
  /* An embedder maps guest memory there (MAP_FIXED, as for a fixed-address image). */
  void* Got = mmap((void*)(uintptr_t)Ret, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  const fexmac_result Mr = fexmac_memory_map(Context, Ret, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  static int Dummy;
  const fexmac_result Hr = fexmac_host_call_add(Context, Ret, CountHost, &Dummy);
  printf("  mmap MAP_FIXED over it: %s; fexmac_memory_map: %s; host_call_add at that address: %s\n", Got == (void*)(uintptr_t)Ret ? "done" : "refused",
         fexmac_result_string(Mr), fexmac_result_string(Hr));
  if (Got == (void*)(uintptr_t)Ret && Mr == FEXMAC_OK) {
    uint8_t* G = (uint8_t*)Got;
    memcpy(G, "\xb8\x2a\x00\x00\x00\xf4", 6); /* mov eax, 42; hlt: ordinary guest code */
    S = GetState(Thread);
    Stop = RunFrom(Thread, Ret, M.StackTop);
    S = GetState(Thread);
    printf("  guest code at that address: stop %s at %#" PRIx64 ", rax %" PRIu64 "\n", StopName(Stop.reason), Stop.instruction_address, S.gpr[RAX]);
    if (!(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RAX] == 42)) {
      printf("  FINDING: ordinary guest code mapped at the library's reserved address does not run\n");
    }
    Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RAX] == 42, "guest code mapped at that address runs (or the mapping is refused)");
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}


/* rv-cache-branch-target: a cached multiblock unit whose conditional-branch target is
 * later registered as a point (and the reverse), across processes. */
#define RC_CODE 0x7200000000ull
#define RC_STACK 0x7200100000ull
static int RcCalls;
static int RunRcPhase(const char* Dir, int Registered) {
  uint8_t* Code = mmap((void*)RC_CODE, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  uint8_t* Stack = mmap((void*)RC_STACK, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (Code == MAP_FAILED || Stack == MAP_FAILED) {
    return 100;
  }
  memset(Code, 0xCC, 0x10000);
  struct Asm A = {Code, 0};
  MovImm(&A, RCX, 1000);
  MovImm(&A, RBX, 0);
  const uint64_t Top = Here(&A);
  Push(&A, RCX);
  CallTo(&A, RC_CODE + 0x100);
  Pop(&A, RCX);
  AddReg(&A, RBX, RAX);
  LoopRcx(&A, Top);
  Hlt(&A);
  A.At = 0x100;
  Bytes(&A, "b8 01 00 00 00");
  for (int i = 0; i < 20; ++i) {
    Bytes(&A, "83 c0 01");
  }
  Bytes(&A, "85 c0");       /* test eax, eax: ZF = 0 */
  Bytes(&A, "0f 85");       /* jnz T (rel32) */
  D32(&A, (uint32_t)((RC_CODE + 0x160) - (Here(&A) + 4)));
  A.At = 0x160;              /* T */
  Bytes(&A, "83 c0 10");
  Ret(&A);
  fexmac_install_fault_handlers();
  const fexmac_option Multi[] = {{"MULTIBLOCK", "1"}};
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.code_cache_enabled = 1;
  Config.code_cache_directory = Dir;
  Config.options = Multi;
  Config.option_count = 1;
  fexmac_context* Context = NULL;
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    return 101;
  }
  fexmac_memory_map(Context, RC_CODE, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(Context, RC_STACK, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  if (Registered) {
    fexmac_host_call_add(Context, RC_CODE + 0x160, CountHost, &RcCalls);
  }
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, RC_CODE, RC_STACK + 0x8000);
  const fexmac_x86_state S = GetState(Thread);
  fexmac_translation_counters C;
  fexmac_translation_counters_init(&C);
  fexmac_context_get_counters(Context, &C);
  fexmac_context_flush_cache(Context);
  const uint64_t Exp = Registered ? 1000ull * 0x100 : 1000ull * 37;
  printf("  phase (T registered: %d): stop %s, rbx %#" PRIx64 " (expected %#" PRIx64 "), compiled %" PRIu64 ", loaded %" PRIu64 "\n", Registered,
         StopName(Stop.reason), S.gpr[RBX], Exp, C.blocks_compiled, C.blocks_loaded);
  fflush(stdout);
  const int Bad = Stop.reason != FEXMAC_STOP_HALT || S.gpr[RBX] != Exp;
  return Bad | (C.blocks_loaded ? 2 : 0) | (C.blocks_compiled ? 4 : 0);
}
static int RcPhase(const char* Dir, int Registered) {
  fflush(stdout);
  const pid_t Child = fork();
  if (Child == 0) {
    _exit(RunRcPhase(Dir, Registered));
  }
  int Status = 0;
  waitpid(Child, &Status, 0);
  return WIFEXITED(Status) ? WEXITSTATUS(Status) : 200;
}
static void TestCacheBranchTarget(void) {
  char Dir[160];
  MakeTestTempDir(Dir, sizeof(Dir), "review-cache");
  int R = RcPhase(Dir, 0);
  Check(!(R & 1), "1: no point, compiled (%d)", R);
  R = RcPhase(Dir, 0);
  Check(!(R & 1) && (R & 2), "2: no point, loaded (%d)", R);
  R = RcPhase(Dir, 1);
  Check(!(R & 1), "3: branch target now a point: the cached unit is not used (%d)", R);
  R = RcPhase(Dir, 1);
  Check(!(R & 1) && (R & 2), "4: same registration again: loaded (%d)", R);
  R = RcPhase(Dir, 0);
  Check(!(R & 1), "5: point gone: right result (%d)", R);
}

/* ======================================================================== */
extern const struct Subtest StressSubtests[];
extern const size_t StressSubtestCount;

static const struct Subtest Own[] = {
  {"rv-abi-full", TestAbiFull, 0, NULL, NULL, 0},
  {"rv-nested-redzone", TestNestedRedZone, 0, NULL, NULL, 0},
  {"rv-transfers", TestTransfers, 0, NULL, NULL, 0},
  {"rv-late-multiblock", TestLateMultiblock, 0, NULL, NULL, 0},
  {"rv-late-other-thread", TestLateOtherThread, 0, NULL, NULL, 0},
  {"rv-exact", TestExact, 0, NULL, NULL, 0},
  {"rv-trap-flag", TestTrapFlag, 0, NULL, NULL, 0},
  {"rv-unwind-continue", TestUnwindContinue, 0, NULL, NULL, 0},
  {"rv-unwind-undetected", TestUnwindUndetected, 0, NULL, NULL, 0},
  {"rv-refusals", TestRefusalsReview, 0, NULL, NULL, 0},
  {"rv-host-write-shared-page", TestHostWriteSharedPage, 0, NULL, NULL, 0},
  {"rv-signal-in-host", TestSignalInHost, 0, NULL, NULL, 0},
  {"rv-guestcall-al", TestGuestCallAl, 0, NULL, NULL, 0},
  {"rv-return-page", TestReturnPage, 0, NULL, NULL, 0},
  {"rv-cache-branch-target", TestCacheBranchTarget, 0, NULL, NULL, 0},
};

int main(int argc, char** argv) {
  enum { N = sizeof(Own) / sizeof(Own[0]) };
  struct Subtest* All = malloc(sizeof(struct Subtest) * (N + StressSubtestCount));
  memcpy(All, Own, sizeof(Own));
  memcpy(All + N, StressSubtests, sizeof(struct Subtest) * StressSubtestCount);
  return RunSubtests(argc, argv, All, N + StressSubtestCount, 300);
}
