/* SPDX-License-Identifier: MIT */
/*
 * Host-call points, guest calls and nesting (fexmac.h, "Host calls and guest calls"),
 * tested with small hand-assembled x86-64 guest programs. Built twice: fexmac_hostcall_test
 * links the standalone archive like an outside program; with HOSTCALL_HOOKS it also links
 * the test-only build for the subtests that read the call/return stack.
 */
#include "TestSupport.h"
#include "ForeignMemoryTest.h"

#include <inttypes.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef HOSTCALL_HOOKS
#include "fexmac_testing.h"
#endif

/* Throws a C++ exception (HostCallThrow.cpp). */
void HostCallTestThrow(void);

enum { R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };

/* ---- A small x86-64 assembler ---- */

struct Asm {
  uint8_t* Base;
  size_t At;
};

static uint64_t Here(const struct Asm* A) {
  return (uint64_t)(uintptr_t)(A->Base + A->At);
}
static void B(struct Asm* A, uint8_t Byte) {
  A->Base[A->At++] = Byte;
}
static void Bytes(struct Asm* A, const char* Hex) {
  /* "48 89 c3" */
  while (*Hex) {
    while (*Hex == ' ') {
      ++Hex;
    }
    if (!*Hex) {
      break;
    }
    B(A, (uint8_t)strtoul(Hex, (char**)&Hex, 16));
  }
}
static void D32(struct Asm* A, uint32_t V) {
  memcpy(A->Base + A->At, &V, 4);
  A->At += 4;
}
static void D64(struct Asm* A, uint64_t V) {
  memcpy(A->Base + A->At, &V, 8);
  A->At += 8;
}
/* mov r64, imm64 */
static void MovImm(struct Asm* A, int Reg, uint64_t Value) {
  B(A, (uint8_t)(0x48 | (Reg >= 8 ? 1 : 0)));
  B(A, (uint8_t)(0xB8 + (Reg & 7)));
  D64(A, Value);
}
/* mov dst, src (64-bit registers) */
static void MovReg(struct Asm* A, int Dst, int Src) {
  B(A, (uint8_t)(0x48 | (Src >= 8 ? 4 : 0) | (Dst >= 8 ? 1 : 0)));
  B(A, 0x89);
  B(A, (uint8_t)(0xC0 | ((Src & 7) << 3) | (Dst & 7)));
}
/* movq xmmN, r64 */
static void MovqToXmm(struct Asm* A, int Xmm, int Reg) {
  B(A, 0x66);
  B(A, (uint8_t)(0x48 | (Xmm >= 8 ? 4 : 0) | (Reg >= 8 ? 1 : 0)));
  B(A, 0x0F);
  B(A, 0x6E);
  B(A, (uint8_t)(0xC0 | ((Xmm & 7) << 3) | (Reg & 7)));
}
/* movq r64, xmmN */
static void MovqFromXmm(struct Asm* A, int Reg, int Xmm) {
  B(A, 0x66);
  B(A, (uint8_t)(0x48 | (Xmm >= 8 ? 4 : 0) | (Reg >= 8 ? 1 : 0)));
  B(A, 0x0F);
  B(A, 0x7E);
  B(A, (uint8_t)(0xC0 | ((Xmm & 7) << 3) | (Reg & 7)));
}
static void Push(struct Asm* A, int Reg) {
  if (Reg >= 8) {
    B(A, 0x41);
  }
  B(A, (uint8_t)(0x50 + (Reg & 7)));
}
static void Pop(struct Asm* A, int Reg) {
  if (Reg >= 8) {
    B(A, 0x41);
  }
  B(A, (uint8_t)(0x58 + (Reg & 7)));
}
/* call/jmp rel32 to an absolute target */
static void CallTo(struct Asm* A, uint64_t Target) {
  B(A, 0xE8);
  D32(A, (uint32_t)(Target - (Here(A) + 4)));
}
static void JmpTo(struct Asm* A, uint64_t Target) {
  B(A, 0xE9);
  D32(A, (uint32_t)(Target - (Here(A) + 4)));
}
/* call/jmp r64 */
static void CallReg(struct Asm* A, int Reg) {
  if (Reg >= 8) {
    B(A, 0x41);
  }
  B(A, 0xFF);
  B(A, (uint8_t)(0xD0 | (Reg & 7)));
}
static void JmpReg(struct Asm* A, int Reg) {
  if (Reg >= 8) {
    B(A, 0x41);
  }
  B(A, 0xFF);
  B(A, (uint8_t)(0xE0 | (Reg & 7)));
}
/* call [rip + disp32] at an absolute slot address */
static void CallSlot(struct Asm* A, uint64_t Slot) {
  B(A, 0xFF);
  B(A, 0x15);
  D32(A, (uint32_t)(Slot - (Here(A) + 4)));
}
static void Ret(struct Asm* A) {
  B(A, 0xC3);
}
static void Hlt(struct Asm* A) {
  B(A, 0xF4);
}
static void Syscall(struct Asm* A) {
  B(A, 0x0F);
  B(A, 0x05);
}
/* add dst, src */
static void AddReg(struct Asm* A, int Dst, int Src) {
  B(A, (uint8_t)(0x48 | (Src >= 8 ? 4 : 0) | (Dst >= 8 ? 1 : 0)));
  B(A, 0x01);
  B(A, (uint8_t)(0xC0 | ((Src & 7) << 3) | (Dst & 7)));
}
/* sub rsp, imm8 / add rsp, imm8 */
static void SubRsp(struct Asm* A, uint8_t V) {
  Bytes(A, "48 83 ec");
  B(A, V);
}
static void AddRsp(struct Asm* A, uint8_t V) {
  Bytes(A, "48 83 c4");
  B(A, V);
}
/* dec rcx; jnz back to Target (rel32) */
static void LoopRcx(struct Asm* A, uint64_t Target) {
  Bytes(A, "48 ff c9 0f 85");
  D32(A, (uint32_t)(Target - (Here(A) + 4)));
}

/* ---- Memory for a test ---- */

struct Mem {
  uint8_t* Code;  /* 64K executable */
  uint8_t* Data;  /* 64K data */
  uint8_t* Stack; /* 256K */
  uint64_t StackTop;
  uint8_t* Hole;  /* 64K reserved, inaccessible: host-call points nobody maps */
};

static struct Mem MapMem(void) {
  struct Mem M;
  M.Code = MapGuestMemory(0x10000);
  M.Data = MapGuestMemory(0x10000);
  M.Stack = MapGuestMemory(0x40000);
  M.StackTop = (uint64_t)(uintptr_t)M.Stack + 0x40000 - 0x100;
  M.Hole = mmap(NULL, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(M.Code, 0xCC, 0x10000); /* int3 everywhere not written */
  return M;
}

/* The test writes its programs with host stores, so code is registered writable too
 * (self-modifying-code detection then write-protects what is translated). A destroyed
 * context may leave pages write-protected (round 3 defect A4, fixed on another branch):
 * the test makes its memory writable again before writing a new program. */
static void Writable(const struct Mem* M) {
  mprotect(M->Code, 0x10000, PROT_READ | PROT_WRITE);
  mprotect(M->Data, 0x10000, PROT_READ | PROT_WRITE);
  mprotect(M->Stack, 0x40000, PROT_READ | PROT_WRITE);
}

static void RegisterMem(fexmac_context* Context, const struct Mem* M) {
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)M->Code, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
              "map code");
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)M->Data, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "map data");
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)M->Stack, 0x40000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "map stack");
}

static fexmac_stop RunFrom(fexmac_thread* Thread, uint64_t Rip, uint64_t Rsp) {
  fexmac_x86_state S = GetState(Thread);
  S.rip = Rip;
  S.gpr[RSP] = Rsp;
  SetState(Thread, &S);
  return Run(Thread);
}

static const char* StopName(fexmac_stop_reason R) {
  switch (R) {
  case FEXMAC_STOP_NONE: return "none";
  case FEXMAC_STOP_SYSCALL: return "syscall";
  case FEXMAC_STOP_HALT: return "halt";
  case FEXMAC_STOP_GUEST_FAULT: return "guest fault";
  case FEXMAC_STOP_UNSUPPORTED_INSTRUCTION: return "unsupported";
  case FEXMAC_STOP_REQUESTED: return "requested";
  case FEXMAC_STOP_HOST_CALL: return "host call";
  case FEXMAC_STOP_RETURNED: return "returned";
  case FEXMAC_STOP_GUEST_UNWOUND: return "guest unwound";
  case FEXMAC_STOP_HOST_UNWOUND: return "host unwound";
  }
  return "?";
}

/* ---- The ABI at a host-call point ---- */

struct AbiRecord {
  int Calls;
  int Problems;
  uint64_t ReturnAddress;
  uint64_t Point;
  uint64_t Rsp;
  uint64_t Args[6];
  uint64_t Rax;
  uint64_t Xmm[8][2];
  uint64_t Stack7, Stack8;
  uint32_t Index;
  uint32_t StructSize;
  uint64_t StateRip, StateRsp, StateRbx;
  fexmac_result StateResult;
};

static fexmac_host_call_action AbiHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct AbiRecord* R = UserData;
  ++R->Calls;
  R->StructSize = Call->struct_size;
  R->Point = Call->address;
  R->Rsp = Call->rsp;
  memcpy(&R->ReturnAddress, (void*)(uintptr_t)Call->rsp, 8);
  memcpy(&R->Stack7, (void*)(uintptr_t)(Call->rsp + 8), 8);
  memcpy(&R->Stack8, (void*)(uintptr_t)(Call->rsp + 16), 8);
  memcpy(R->Args, Call->args, sizeof(R->Args));
  R->Rax = Call->rax;
  memcpy(R->Xmm, Call->xmm, sizeof(R->Xmm));
  R->Index = Call->index;
  fexmac_x86_state S;
  fexmac_x86_state_init(&S);
  R->StateResult = fexmac_thread_get_state(Thread, &S);
  R->StateRip = S.rip;
  R->StateRsp = S.gpr[RSP];
  R->StateRbx = S.gpr[RBX];
  Call->rax = 0x1111222233334444ull + Call->args[0];
  Call->rdx = 0x5555666677778888ull;
  Call->xmm[0][0] = 0xAAAA;
  Call->xmm[0][1] = 0xBBBB;
  Call->xmm[1][0] = 0xCCCC;
  Call->xmm[1][1] = 0xDDDD;
  return FEXMAC_HOST_CALL_RETURN;
}

enum Transfer { ViaCall, ViaJump, ViaSlot, ViaCallReg, ViaJumpReg, ViaFallThrough, ViaReturn, TransferCount };
static const char* TransferNames[] = {"call rel32", "jmp rel32 (tail call)", "call [rip+slot]", "call r11", "jmp r11", "running on into it", "ret to it"};

enum Placement { InHole, InCodeBytes, InData, PlacementCount };
static const char* PlacementNames[] = {"unmapped", "executable memory holding int3", "non-executable data"};

/* Sets every argument register, al, xmm0-7 and two stack arguments, reaches the point by
 * the given transfer, then moves the results to callee-saved registers and halts. */
static uint64_t WriteAbiProgram(struct Asm* A, uint64_t Point, enum Transfer T, uint64_t Slot, uint64_t* AfterCall, uint64_t* FallStart) {
  const uint64_t Start = Here(A);
  MovImm(A, RBX, 0xB0B0B0B0B0B0B0B0ull);
  MovImm(A, RBP, 0xB1B1B1B1B1B1B1B1ull);
  MovImm(A, R12, 0xC2C2C2C2C2C2C2C2ull);
  MovImm(A, R13, 0xC3C3C3C3C3C3C3C3ull);
  MovImm(A, R14, 0xC4C4C4C4C4C4C4C4ull);
  MovImm(A, R15, 0xC5C5C5C5C5C5C5C5ull);
  for (int i = 0; i < 8; ++i) {
    MovImm(A, RAX, 0x100ull + (uint64_t)i);
    MovqToXmm(A, i, RAX);
  }
  /* Two stack arguments (seventh and eighth), keeping rsp 16-aligned before the call. */
  MovImm(A, RAX, 0x88);
  Push(A, RAX);
  MovImm(A, RAX, 0x77);
  Push(A, RAX);
  MovImm(A, RDI, 0x11);
  MovImm(A, RSI, 0x22);
  MovImm(A, RDX, 0x33);
  MovImm(A, RCX, 0x44);
  MovImm(A, R8, 0x55);
  MovImm(A, R9, 0x66);
  MovImm(A, R11, Point);
  MovImm(A, RAX, 5); /* al: vector registers used */
  switch (T) {
  case ViaCall: CallTo(A, Point); break;
  case ViaSlot: CallSlot(A, Slot); break;
  case ViaCallReg: CallReg(A, R11); break;
  case ViaJump:
  case ViaJumpReg:
  case ViaFallThrough:
  case ViaReturn: {
    /* Push the return address by hand: lea r10, [rip + after]; push r10. */
    const size_t At = A->At;
    Bytes(A, "4c 8d 15");
    D32(A, 0);
    Push(A, R10);
    if (T == ViaJump) {
      JmpTo(A, Point);
    } else if (T == ViaJumpReg) {
      JmpReg(A, R11);
    } else if (T == ViaReturn) {
      Push(A, R11);
      Ret(A);
    } else {
      JmpTo(A, *FallStart);
    }
    const uint32_t Disp = (uint32_t)(Here(A) - (uint64_t)(uintptr_t)(A->Base + At + 7));
    memcpy(A->Base + At + 3, &Disp, 4);
    break;
  }
  default: break;
  }
  *AfterCall = Here(A);
  AddRsp(A, 16);
  MovReg(A, RBX, RAX);
  MovReg(A, RBP, RDX);
  MovqFromXmm(A, R12, 0);
  MovqFromXmm(A, R13, 1);
  Hlt(A);
  return Start;
}

static void TestAbi(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  for (int Registered = 0; Registered < 2; ++Registered) {
    for (int P = 0; P < PlacementCount; ++P) {
      for (int T = 0; T < TransferCount; ++T) {
        if (T == ViaFallThrough && P != InCodeBytes) {
          continue; /* running on into it needs executable bytes before it */
        }
        Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
        if (Registered) {
          RegisterMem(Context, &M);
        }
        memset(M.Code, 0xCC, 0x10000);
        struct Asm A = {M.Code, 0};
        uint64_t Point;
        uint64_t FallStart = 0;
        if (P == InHole) {
          Point = (uint64_t)(uintptr_t)M.Hole + 0x40;
        } else if (P == InData) {
          Point = (uint64_t)(uintptr_t)M.Data + 0x400;
          memset(M.Data + 0x400, 0xCC, 16);
        } else {
          /* nop; nop; then the point: int3 bytes that must never run. */
          Point = (uint64_t)(uintptr_t)M.Code + 0x8002;
          FallStart = Point - 2;
          M.Code[0x8000] = 0x90;
          M.Code[0x8001] = 0x90;
        }
        const uint64_t Slot = (uint64_t)(uintptr_t)M.Code + 0x9000;
        memcpy(M.Code + 0x9000, &Point, 8);
        uint64_t After = 0;
        const uint64_t Start = WriteAbiProgram(&A, Point, (enum Transfer)T, Slot, &After, &FallStart);

        struct AbiRecord R;
        memset(&R, 0, sizeof(R));
        CheckResult(fexmac_host_call_add(Context, Point, AbiHost, &R), FEXMAC_OK, "register the point");
        fexmac_thread* Thread = NULL;
        fexmac_thread_create(Context, &Thread);
        const fexmac_stop Stop = RunFrom(Thread, Start, M.StackTop);
        const fexmac_x86_state S = GetState(Thread);
        printf("  -- %s, %s, memory %s\n", TransferNames[T], PlacementNames[P], Registered ? "registered" : "not registered");
        Check(Stop.reason == FEXMAC_STOP_HALT && S.rip == After + 4 + 3 + 3 + 5 + 5, "ran to the hlt (stop %s at %#" PRIx64 ")", StopName(Stop.reason),
              Stop.instruction_address);
        Check(R.Calls == 1, "host function called once (%d)", R.Calls);
        Check(R.StructSize == sizeof(fexmac_host_call) && R.Point == Point && R.Index == 0, "record size, point and index");
        Check(R.Args[0] == 0x11 && R.Args[1] == 0x22 && R.Args[2] == 0x33 && R.Args[3] == 0x44 && R.Args[4] == 0x55 && R.Args[5] == 0x66,
              "six integer arguments");
        Check((R.Rax & 0xFF) == 5, "al = 5 (vector registers of a variadic call)");
        int XmmOk = 1;
        for (int i = 0; i < 8; ++i) {
          XmmOk &= R.Xmm[i][0] == 0x100ull + (uint64_t)i && R.Xmm[i][1] == 0;
        }
        Check(XmmOk, "xmm0 to xmm7");
        Check(R.ReturnAddress == After && R.Rsp == M.StackTop - 24, "return address at rsp (%#" PRIx64 ", expected %#" PRIx64 ")", R.ReturnAddress, After);
        Check(R.Stack7 == 0x77 && R.Stack8 == 0x88, "stack arguments at rsp + 8 and + 16");
        Check(R.StateResult == FEXMAC_OK && R.StateRip == Point && R.StateRsp == R.Rsp && R.StateRbx == 0xB0B0B0B0B0B0B0B0ull,
              "get_state from the host function: rip is the point, rsp and rbx as at the point");
        Check(S.gpr[RBX] == 0x1111222233334444ull + 0x11 && S.gpr[RBP] == 0x5555666677778888ull && S.gpr[R12] == 0xAAAA && S.gpr[R13] == 0xCCCC,
              "results in rax, rdx, xmm0, xmm1 (%#" PRIx64 " %#" PRIx64 " %#" PRIx64 " %#" PRIx64 ")", S.gpr[RBX], S.gpr[RBP], S.gpr[R12],
              S.gpr[R13]);
        Check(S.xmm[0][1] == 0xBBBB && S.xmm[1][1] == 0xDDDD, "upper halves of xmm0 and xmm1");
        Check(S.gpr[R14] == 0xC4C4C4C4C4C4C4C4ull && S.gpr[R15] == 0xC5C5C5C5C5C5C5C5ull && S.gpr[RSP] == M.StackTop,
              "callee-saved registers and rsp after the return");
        Check((S.rflags & 0x400) == 0, "direction flag clear");
        fexmac_thread_destroy(Thread);
        fexmac_context_destroy(Context);
      }
    }
  }
}

/* ---- Many calls, ranges, options ---- */

static fexmac_host_call_action AddHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  Call->rax = Call->args[0] + Call->args[1] + Call->index;
  return FEXMAC_HOST_CALL_RETURN;
}

/* rbx = sum over rcx iterations of point(rbx, 1) through a table of points. */
static uint64_t WriteLoop(struct Asm* A, uint64_t Slot) {
  const uint64_t Start = Here(A);
  const uint64_t Top = Here(A);
  MovReg(A, RDI, RBX);
  MovImm(A, RSI, 1);
  Push(A, RCX);
  SubRsp(A, 8);
  CallSlot(A, Slot);
  AddRsp(A, 8);
  Pop(A, RCX);
  MovReg(A, RBX, RAX);
  LoopRcx(A, Top);
  Hlt(A);
  return Start;
}

static void RunLoopWithOptions(const fexmac_option* Options, size_t Count, const char* Name) {
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContextWithOptions(Options, Count, NULL, NULL);
  RegisterMem(Context, &M);
  /* 1000 points 16 bytes apart in executable memory, as an import stub table. */
  const uint64_t Table = (uint64_t)(uintptr_t)M.Code + 0x4000;
  CheckResult(fexmac_host_call_add_range(Context, Table, 16, 1000, AddHost, NULL), FEXMAC_OK, "register 1000 points");
  const uint64_t Slot = (uint64_t)(uintptr_t)M.Code + 0x9000;
  const uint64_t Target = Table + 16 * 7;
  memcpy(M.Code + 0x9000, &Target, 8);
  struct Asm A = {M.Code, 0};
  const uint64_t Start = WriteLoop(&A, Slot);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = 0;
  S.gpr[RCX] = 100000;
  SetState(Thread, &S);
  const fexmac_stop Stop = RunFrom(Thread, Start, M.StackTop);
  S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RBX] == 100000ull * 8, "%s: 100000 calls through a table, index 7 (rbx %" PRIu64 ")", Name,
        S.gpr[RBX]);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

static void TestLoops(void) {
  fexmac_install_fault_handlers();
  RunLoopWithOptions(NULL, 0, "defaults");
  const fexmac_option Multi[] = {{"MULTIBLOCK", "1"}};
  RunLoopWithOptions(Multi, 1, "multiblock");
  const fexmac_option NoMulti[] = {{"MULTIBLOCK", "0"}};
  RunLoopWithOptions(NoMulti, 1, "no multiblock");
  const fexmac_option Deferred[] = {{"TSOENABLED", "1"}, {"TSODEFERRED", "1"}};
  RunLoopWithOptions(Deferred, 2, "TSODEFERRED");
  const fexmac_option Best[] = {{"TSOENABLED", "1"},      {"VECTORTSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"}, {"VECTORTSOSPLIT", "3"},
                                {"TSOBARRIERMERGE", "1"}, {"MEMCPYSETTSOWIDE", "1"}, {"VECTORTSOPREFETCH", "1"}};
  RunLoopWithOptions(Best, 7, "best full ordering");
  const fexmac_option Smc[] = {{"SMCCHECKS", "full"}};
  RunLoopWithOptions(Smc, 1, "SMCCHECKS full");
}



/* A branch to a nearby point inside a multiblock unit leaves the unit (the frontend does
 * not decode the point's bytes, int3 here). */
static void TestMultiblockBranch(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  const fexmac_option Options[] = {{"MULTIBLOCK", "1"}};
  fexmac_context* Context = CreateContextWithOptions(Options, 1, NULL, NULL);
  RegisterMem(Context, &M);
  struct Asm A = {M.Code, 0};
  const uint64_t X = (uint64_t)(uintptr_t)M.Code + 0x200;
  /* f(rdi): if rdi == 0 jump to X (a tail call), else rax = 5; loop back over it. */
  MovImm(&A, RCX, 3);
  const uint64_t Top = Here(&A);
  Push(&A, RCX);
  MovReg(&A, RDI, RCX);
  Bytes(&A, "48 83 ef 01"); /* sub rdi, 1: 2, 1, 0 */
  CallTo(&A, (uint64_t)(uintptr_t)M.Code + 0x100);
  Pop(&A, RCX);
  AddReg(&A, RBX, RAX);
  LoopRcx(&A, Top);
  Hlt(&A);
  A.At = 0x100;
  Bytes(&A, "48 85 ff"); /* test rdi, rdi */
  B(&A, 0x0F);
  B(&A, 0x84);
  D32(&A, (uint32_t)(X - (Here(&A) + 4))); /* je X */
  Bytes(&A, "b8 05 00 00 00");             /* mov eax, 5 */
  Ret(&A);
  CheckResult(fexmac_host_call_add(Context, X, AddHost, NULL), FEXMAC_OK, "a point 0x100 bytes after the function");
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = 0;
  S.gpr[RSI] = 100;
  SetState(Thread, &S);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RBX] == 5 + 5 + 100, "the conditional tail call reached the host function (%s, rbx %" PRIu64 ")",
        StopName(Stop.reason), S.gpr[RBX]);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- Registration and removal while code is translated ---- */

static void TestRegisterTranslated(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  for (int Multiblock = 0; Multiblock < 2; ++Multiblock) {
    const fexmac_option Options[] = {{"MULTIBLOCK", Multiblock ? "1" : "0"}};
    Writable(&M);
  fexmac_context* Context = CreateContextWithOptions(Options, 1, NULL, NULL);
    RegisterMem(Context, &M);
    memset(M.Code, 0xCC, 0x10000);
    /* main: call f; hlt.   f: mov eax, 1; X: mov eax, 2 (wait: X is reached by running
     * on); ret. With X a point, f returns what the host function gives. */
    struct Asm A = {M.Code, 0};
    MovImm(&A, RAX, 0);
    const uint64_t CallSite = Here(&A);
    CallTo(&A, (uint64_t)(uintptr_t)M.Code + 0x100);
    Hlt(&A);
    A.At = 0x100;
    Bytes(&A, "b8 01 00 00 00"); /* mov eax, 1 */
    const uint64_t X = Here(&A);
    Bytes(&A, "83 c0 10"); /* add eax, 16 */
    Ret(&A);
    /* g: reached by a direct call, guest code `mov eax, 77; ret` until registered. */
    A.At = 0x200;
    const uint64_t G = Here(&A);
    Bytes(&A, "b8 4d 00 00 00");
    Ret(&A);
    A.At = 0x300;
    const uint64_t CallG = Here(&A);
    CallTo(&A, G);
    Hlt(&A);
    (void)CallSite;
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 17, "%s: guest code at the address runs before registration (rax %" PRIu64 ")",
          Multiblock ? "multiblock" : "single blocks", GetState(Thread).gpr[RAX]);
    CheckResult(fexmac_host_call_add(Context, X, AddHost, NULL), FEXMAC_OK, "register the address inside the translated block");
    fexmac_x86_state S = GetState(Thread);
    S.gpr[RDI] = 40;
    S.gpr[RSI] = 2;
    SetState(Thread, &S);
    Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 42, "after registration running on into it calls the host (rax %" PRIu64 ")",
          GetState(Thread).gpr[RAX]);
    Stop = RunFrom(Thread, CallG, M.StackTop);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 77, "a directly called function runs its guest code (rax %" PRIu64 ")",
          GetState(Thread).gpr[RAX]);
    CheckResult(fexmac_host_call_add(Context, G, AddHost, NULL), FEXMAC_OK, "register the called function's address");
    Stop = RunFrom(Thread, CallG, M.StackTop);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 42, "the direct call now reaches the host (rax %" PRIu64 ")", GetState(Thread).gpr[RAX]);
    CheckResult(fexmac_host_call_remove(Context, G), FEXMAC_OK, "remove it");
    Stop = RunFrom(Thread, CallG, M.StackTop);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 77, "and after removal the direct call runs the guest code again (rax %" PRIu64 ")",
          GetState(Thread).gpr[RAX]);
    S.gpr[RDI] = 40;
    S.gpr[RSI] = 2;
    SetState(Thread, &S);
    CheckResult(fexmac_host_call_remove(Context, X), FEXMAC_OK, "remove the point");
    CheckResult(fexmac_host_call_remove(Context, X), FEXMAC_ERROR_INVALID_ARGUMENT, "remove it again");
    Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 17, "after removal the guest code runs again (rax %" PRIu64 ")",
          GetState(Thread).gpr[RAX]);
    CheckResult(fexmac_host_call_add(Context, X, AddHost, NULL), FEXMAC_OK, "register it again");
    S = GetState(Thread);
    S.gpr[RDI] = 40;
    S.gpr[RSI] = 3;
    SetState(Thread, &S);
    Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 43, "registered again: the host again (rax %" PRIu64 ")", GetState(Thread).gpr[RAX]);
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}

static void TestRegistrationRules(void) {
  fexmac_context* Context = CreateContext(NULL, NULL);
  CheckResult(fexmac_host_call_add(Context, 0, AddHost, NULL), FEXMAC_ERROR_INVALID_ARGUMENT, "address 0");
  CheckResult(fexmac_host_call_add(Context, 1ull << 47, AddHost, NULL), FEXMAC_ERROR_INVALID_ARGUMENT, "address 2^47");
  CheckResult(fexmac_host_call_add(Context, 0x200000000ull, NULL, NULL), FEXMAC_ERROR_INVALID_ARGUMENT, "no function");
  CheckResult(fexmac_host_call_add_range(Context, 0x200000000ull, 16, 100, AddHost, NULL), FEXMAC_OK, "range");
  CheckResult(fexmac_host_call_add(Context, 0x200000000ull + 16 * 50, AddHost, NULL), FEXMAC_ERROR_BUSY, "a point of the range");
  CheckResult(fexmac_host_call_add(Context, 0x200000000ull + 8, AddHost, NULL), FEXMAC_ERROR_BUSY, "between points of the range");
  CheckResult(fexmac_host_call_add_range(Context, 0x200000000ull - 0x100, 16, 100, AddHost, NULL), FEXMAC_ERROR_BUSY, "overlapping range");
  CheckResult(fexmac_host_call_add(Context, 0x200000000ull + 16 * 100, AddHost, NULL), FEXMAC_OK, "just after the range");
  CheckResult(fexmac_host_call_remove(Context, 0x200000000ull + 16), FEXMAC_ERROR_INVALID_ARGUMENT, "remove by a point that is not the first");
  CheckResult(fexmac_host_call_remove(Context, 0x200000000ull), FEXMAC_OK, "remove the range");
  CheckResult(fexmac_host_call_add(Context, 0x200000000ull + 16 * 50, AddHost, NULL), FEXMAC_OK, "a point where the range was");
  CheckResult(fexmac_host_call_add_range(Context, 0x300000000ull, 0, 2, AddHost, NULL), FEXMAC_ERROR_INVALID_ARGUMENT, "stride 0");
  CheckResult(fexmac_host_call_add_range(Context, (1ull << 47) - 16, 16, 2, AddHost, NULL), FEXMAC_ERROR_INVALID_ARGUMENT, "range past 2^47");
  fexmac_context_destroy(Context);
}

/* ---- Actions: stop, jump; exact faults around the call ---- */

static fexmac_host_call_action StopHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  Call->rax = 99;
  return FEXMAC_HOST_CALL_STOP;
}

static uint64_t JumpTarget;
static fexmac_host_call_action JumpHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Call;
  (void)UserData;
  fexmac_x86_state S = GetState(Thread);
  S.rip = JumpTarget;
  S.gpr[RAX] = 7;
  S.gpr[RSP] += 8;
  SetState(Thread, &S);
  return FEXMAC_HOST_CALL_JUMP;
}

static void TestActions(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P1 = (uint64_t)(uintptr_t)M.Hole + 0x10, P2 = P1 + 0x10, P3 = P1 + 0x20;
  fexmac_host_call_add(Context, P1, StopHost, NULL);
  fexmac_host_call_add(Context, P2, JumpHost, NULL);
  fexmac_host_call_add(Context, P3, AddHost, NULL);
  struct Asm A = {M.Code, 0};
  CallTo(&A, P1);
  const uint64_t AfterStop = Here(&A);
  MovReg(&A, RBX, RAX);
  CallTo(&A, P2);
  Hlt(&A); /* skipped by the jump */
  JumpTarget = Here(&A);
  MovReg(&A, R12, RAX);
  /* A load from unmapped memory right after a host call: exact fault. */
  MovImm(&A, RDI, 1);
  MovImm(&A, RSI, 2);
  CallTo(&A, P3);
  const uint64_t Faulting = Here(&A);
  MovImm(&A, RCX, (uint64_t)(uintptr_t)M.Hole);
  const uint64_t Load = Here(&A);
  Bytes(&A, "48 8b 01"); /* mov rax, [rcx] */
  Hlt(&A);
  (void)Faulting;
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  fexmac_x86_state S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HOST_CALL && Stop.instruction_address == P1, "STOP: run returns FEXMAC_STOP_HOST_CALL naming the point (%s)",
        StopName(Stop.reason));
  Check(S.rip == AfterStop && S.gpr[RAX] == 99 && S.gpr[RSP] == M.StackTop, "the return was made and the result is in rax");
  Stop = Run(Thread);
  S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == Load && Stop.fault_address == (uint64_t)(uintptr_t)M.Hole,
        "JUMP continued at the state set, and a fault after a host call is exact (%s at %#" PRIx64 ")", StopName(Stop.reason),
        Stop.instruction_address);
  Check(S.gpr[RBX] == 99 && S.gpr[R12] == 7 && S.gpr[RAX] == 3 && S.rip == Load, "state at the fault: results of all three calls, rip at the load");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* A fault before the call (the push of the return address into unmapped stack). */
static void TestFaultAtCall(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  struct AbiRecord R;
  memset(&R, 0, sizeof(R));
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x10;
  fexmac_host_call_add(Context, P, AbiHost, &R);
  struct Asm A = {M.Code, 0};
  CallTo(&A, P);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  const uint64_t BadStack = (uint64_t)(uintptr_t)M.Hole + 0x8000;
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, BadStack);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == (uint64_t)(uintptr_t)M.Code && Stop.fault_address == BadStack - 8 &&
          R.Calls == 0,
        "a call whose push faults stops at the call with the fault address, the host function is not called (%s, %#" PRIx64 ")",
        StopName(Stop.reason), Stop.fault_address);
  Check(GetState(Thread).gpr[RSP] == BadStack, "rsp as before the call");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}


/* Candidate (b), for the record: what the stop on reaching non-executable memory reports
 * for a call and for a jump to it. */
static void TestNoExecStopState(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t X = (uint64_t)(uintptr_t)M.Data + 0x100; /* registered RW, not executable */
  for (int Jump = 0; Jump < 2; ++Jump) {
    fexmac_memory_write_begin(Context, (uint64_t)(uintptr_t)M.Code, 0x1000);
    memset(M.Code, 0xCC, 0x1000);
    struct Asm A = {M.Code, 0};
    MovImm(&A, RBX, 0x55);
    MovImm(&A, RDI, 0x11);
    if (Jump) {
      JmpTo(&A, X);
    } else {
      CallTo(&A, X);
    }
    const uint64_t After = Here(&A);
    Hlt(&A);
    fexmac_memory_write_end(Context, (uint64_t)(uintptr_t)M.Code, 0x1000);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
    const fexmac_x86_state S = GetState(Thread);
    uint64_t Top;
    memcpy(&Top, (void*)(uintptr_t)S.gpr[RSP], 8);
    printf("  %s: stop %s, signal %d, si_code %d, trap %u, error %#x, access %u, instruction %#" PRIx64 ", fault %#" PRIx64 ", rip %#" PRIx64
           ", rsp %s, [rsp] %s\n",
           Jump ? "jmp" : "call", StopName(Stop.reason), Stop.signal, Stop.si_code, Stop.trap_number, Stop.error_code, Stop.access,
           Stop.instruction_address, Stop.fault_address, S.rip, S.gpr[RSP] == M.StackTop ? "unchanged" : "one push below",
           Top == After ? "the return address" : "something else");
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14 && Stop.access == FEXMAC_ACCESS_EXECUTE && Stop.instruction_address == X &&
            Stop.fault_address == X && S.rip == X && S.gpr[RDI] == 0x11 && S.gpr[RBX] == 0x55,
          "a fetch fault at the target with the state at its first instruction");
    Check(Jump ? S.gpr[RSP] == M.StackTop : (S.gpr[RSP] == M.StackTop - 8 && Top == After), "%s", Jump ? "jmp: rsp unchanged" : "call: the return address pushed");
    fexmac_thread_destroy(Thread);
  }
  fexmac_context_destroy(Context);
}


/* ---- Ordering at the boundary (message passing through a host function) ----
 *
 * A guest writer stores data = i then flag = i (release stores with TSOENABLED); a guest
 * reader loads flag, then data, and counts data < flag, which x86 forbids. One of the
 * accesses is moved into host code:
 *   load:    the reader's flag load is a plain load in a host function, data is loaded by
 *            the guest after the return;
 *   store:   the writer's flag store is a plain store in a host function, after the
 *            guest's data store;
 *   nested:  the reader's host function loads flag, then calls a guest function that
 *            loads data;
 *   syscall: the reader's flag load is in the system call callback.
 * HCL_TRIES (reader iterations, default 2,000,000) and HCL_QOS (user-interactive or
 * background) are read from the environment; HCL_MODES limits the modes. */
#include <pthread/qos.h>
static uint64_t* LitmusData;
static uint64_t* LitmusFlag;
static uint64_t LitmusNestedFn;
static fexmac_host_call_action LitmusLoadHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  Call->rax = *(volatile uint64_t*)LitmusFlag;
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action LitmusStoreHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  *(volatile uint64_t*)LitmusFlag = Call->args[0];
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action LitmusNestedHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)UserData;
  const uint64_t F = *(volatile uint64_t*)LitmusFlag;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = LitmusNestedFn;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  Call->rax = C.rax < F ? 1 : 0; /* 1: a violation */
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_syscall_action LitmusSyscall(fexmac_thread* Thread, void* UserData) {
  (void)UserData;
  fexmac_x86_state S = GetState(Thread);
  if (S.gpr[RAX] == 0x7777) {
    S.gpr[RAX] = *(volatile uint64_t*)LitmusFlag;
    SetState(Thread, &S);
  }
  return FEXMAC_SYSCALL_RESUME;
}

struct LitmusRun {
  fexmac_thread* Thread;
  uint64_t Rip, Rsp;
  qos_class_t Qos;
  fexmac_stop Stop;
};
static void* LitmusThread(void* Arg) {
  struct LitmusRun* R = Arg;
  pthread_set_qos_class_self_np(R->Qos, 0);
  fexmac_x86_state S = GetState(R->Thread);
  S.rip = R->Rip;
  S.gpr[RSP] = R->Rsp;
  SetState(R->Thread, &S);
  fexmac_stop_init(&R->Stop);
  fexmac_thread_run(R->Thread, &R->Stop);
  return NULL;
}

/* Returns the violations seen in `Tries` reader iterations. */
static uint64_t LitmusOnce(const char* Mode, uint64_t Tries, qos_class_t Qos) {
  struct Mem M = MapMem();
  Writable(&M);
  const fexmac_option Options[] = {{"TSOENABLED", "1"}};
  const int IsSyscall = !strcmp(Mode, "syscall");
  fexmac_context* Context = CreateContextWithOptions(Options, 1, IsSyscall ? LitmusSyscall : NULL, NULL);
  RegisterMem(Context, &M);
  LitmusData = (uint64_t*)(M.Data + 0x1000);
  LitmusFlag = (uint64_t*)(M.Data + 0x1080);
  uint64_t* StopFlag = (uint64_t*)(M.Data + 0x2000);
  *LitmusData = *LitmusFlag = *StopFlag = 0;
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
  const int Store = !strcmp(Mode, "store"), Nested = !strcmp(Mode, "nested");
  fexmac_host_call_add(Context, P, Store ? LitmusStoreHost : Nested ? LitmusNestedHost : LitmusLoadHost, NULL);
  const uint64_t D = (uint64_t)(uintptr_t)LitmusData, F = (uint64_t)(uintptr_t)LitmusFlag, Sf = (uint64_t)(uintptr_t)StopFlag;

  /* Writer: rdi = 1; loop { [D] = rdi; [F] = rdi (or host call P(rdi)); rdi++; if [Sf] break } hlt */
  struct Asm A = {M.Code, 0};
  const uint64_t Writer = Here(&A);
  MovImm(&A, R8, D);
  MovImm(&A, R9, F);
  MovImm(&A, R10, Sf);
  MovImm(&A, RDI, 1);
  const uint64_t WTop = Here(&A);
  Bytes(&A, "49 89 38"); /* mov [r8], rdi */
  if (Store) {
    CallTo(&A, P);
  } else {
    Bytes(&A, "49 89 39"); /* mov [r9], rdi */
  }
  Bytes(&A, "48 ff c7");    /* inc rdi */
  Bytes(&A, "49 83 3a 00"); /* cmp qword [r10], 0 */
  B(&A, 0x0F);
  B(&A, 0x84); /* je WTop */
  D32(&A, (uint32_t)(WTop - (Here(&A) + 4)));
  Hlt(&A);

  /* Nested guest function: rax = [D]; ret */
  A.At = 0x800;
  LitmusNestedFn = Here(&A);
  MovImm(&A, RAX, D);
  Bytes(&A, "48 8b 00"); /* mov rax, [rax] */
  Ret(&A);

  /* Reader: r12 = tries, r13 = violations. */
  A.At = 0x1000;
  const uint64_t Reader = Here(&A);
  MovImm(&A, R8, D);
  MovImm(&A, R9, F);
  MovImm(&A, R10, Sf);
  Bytes(&A, "4d 31 ed"); /* xor r13, r13 */
  /* Wait for the writer to start: while ([F] == 0) {} */
  const uint64_t Spin = Here(&A);
  Bytes(&A, "49 83 39 00"); /* cmp qword [r9], 0 */
  B(&A, 0x0F);
  B(&A, 0x84); /* je Spin */
  D32(&A, (uint32_t)(Spin - (Here(&A) + 4)));
  const uint64_t RTop = Here(&A);
  if (Nested) {
    CallTo(&A, P);
    Bytes(&A, "49 01 c5"); /* add r13, rax */
  } else {
    if (Store) {
      Bytes(&A, "49 8b 01"); /* mov rax, [r9] */
    } else if (IsSyscall) {
      Push(&A, RCX); /* syscall overwrites rcx (the loop counter) */
      MovImm(&A, RAX, 0x7777);
      Syscall(&A);
      Pop(&A, RCX);
    } else {
      CallTo(&A, P);
    }
    Bytes(&A, "49 8b 18");    /* mov rbx, [r8] */
    Bytes(&A, "48 39 c3");    /* cmp rbx, rax */
    Bytes(&A, "73 03");       /* jae +3 */
    Bytes(&A, "49 ff c5");    /* inc r13 */
  }
  LoopRcx(&A, RTop);
  Bytes(&A, "49 c7 02 01 00 00 00"); /* mov qword [r10], 1 */
  Hlt(&A);

  fexmac_thread *Wt = NULL, *Rt = NULL;
  fexmac_thread_create(Context, &Wt);
  fexmac_thread_create(Context, &Rt);
  fexmac_x86_state S = GetState(Rt);
  S.gpr[RCX] = Tries;
  SetState(Rt, &S);
  struct LitmusRun WR = {Wt, Writer, M.StackTop - 0x20000, Qos, {0}}, RR = {Rt, Reader, M.StackTop, Qos, {0}};
  pthread_t T1, T2;
  pthread_create(&T1, NULL, LitmusThread, &WR);
  pthread_create(&T2, NULL, LitmusThread, &RR);
  pthread_join(T2, NULL);
  pthread_join(T1, NULL);
  const uint64_t Bad = GetState(Rt).gpr[R13];
  Check(WR.Stop.reason == FEXMAC_STOP_HALT && RR.Stop.reason == FEXMAC_STOP_HALT && *LitmusFlag > 1000, "%s: both threads ran (writer reached %" PRIu64 ")",
        Mode, *LitmusFlag);
  fexmac_thread_destroy(Wt);
  fexmac_thread_destroy(Rt);
  fexmac_context_destroy(Context);
  return Bad;
}

static void TestOrderingLitmus(void) {
  fexmac_install_fault_handlers();
  const char* T = getenv("HCL_TRIES");
  const uint64_t Tries = T ? strtoull(T, NULL, 0) : 2000000;
  const char* Q = getenv("HCL_QOS");
  const qos_class_t Qos = Q && !strcmp(Q, "background") ? QOS_CLASS_BACKGROUND : QOS_CLASS_USER_INTERACTIVE;
  const char* Modes = getenv("HCL_MODES");
  static const char* All[] = {"load", "store", "nested", "syscall"};
  for (int i = 0; i < 4; ++i) {
    if (Modes && !strstr(Modes, All[i])) {
      continue;
    }
    const uint64_t N = (i == 2 || i == 3) ? Tries / 4 : Tries;
    const uint64_t Bad = LitmusOnce(All[i], N, Qos);
    printf("  LITMUS %s: %" PRIu64 " tries, %" PRIu64 " forbidden outcomes (qos %s)\n", All[i], N, Bad, Q ? Q : "user-interactive");
    Check(Bad == 0, "%s: no forbidden outcome across the boundary (%" PRIu64 " in %" PRIu64 ")", All[i], Bad, N);
  }
}

/* ---- Guest calls ---- */

/* f(a..h) = a + 2b + 3c + 4d + 5e + 6f + 7g + 8h (g and h on the stack); rdx = rdi;
 * xmm0 = xmm0 + xmm1 as integers; clobbers rcx, rsi, r8-r11 and xmm2. */
static uint64_t WriteSum8(struct Asm* A) {
  const uint64_t F = Here(A);
  MovReg(A, RAX, RDI);
  Bytes(A, "48 8d 04 70"); /* lea rax, [rax + rsi*2] */
  Bytes(A, "48 6b d2 03"); /* imul rdx, rdx, 3 */
  AddReg(A, RAX, RDX);
  Bytes(A, "48 c1 e1 02"); /* shl rcx, 2 */
  AddReg(A, RAX, RCX);
  Bytes(A, "4d 6b c0 05"); /* imul r8, r8, 5 */
  AddReg(A, RAX, R8);
  Bytes(A, "4d 6b c9 06"); /* imul r9, r9, 6 */
  AddReg(A, RAX, R9);
  Bytes(A, "4c 8b 54 24 08"); /* mov r10, [rsp+8] */
  Bytes(A, "4d 6b d2 07");    /* imul r10, r10, 7 */
  AddReg(A, RAX, R10);
  Bytes(A, "4c 8b 5c 24 10"); /* mov r11, [rsp+16] */
  Bytes(A, "49 c1 e3 03");    /* shl r11, 3 */
  AddReg(A, RAX, R11);
  MovReg(A, RDX, RDI);
  Bytes(A, "66 0f d4 c1"); /* paddq xmm0, xmm1 */
  Bytes(A, "66 0f ef d2"); /* pxor xmm2, xmm2 */
  /* the stack must be 16-aligned + 8 here: report rsp & 15 in xmm1 */
  MovReg(A, R10, RSP);
  Bytes(A, "49 83 e2 0f"); /* and r10, 15 */
  MovqToXmm(A, 1, R10);
  Ret(A);
  return F;
}

static void FillSumCall(fexmac_guest_call* C, uint64_t F, const uint64_t* StackArgs) {
  fexmac_guest_call_init(C);
  C->function = F;
  for (int i = 0; i < 6; ++i) {
    C->args[i] = (uint64_t)(i + 1);
  }
  C->xmm[0][0] = 1000;
  C->xmm[1][0] = 234;
  C->stack_args = StackArgs;
  C->stack_arg_count = 2;
}
static const uint64_t SumStack[2] = {7, 8};
static const uint64_t SumExpected = 1 + 4 + 9 + 16 + 25 + 36 + 49 + 64;

/* Round 4 integration: host-call points reached with rsp misaligned (legal x86) while
 * the stack accesses are ordered (TSOENABLED, the default, and the best full set): the
 * guest's `call` pushes its return address with a release store that crosses 16 bytes
 * (rsp = 4 mod 16) and so takes the alignment fault and is back-patched; the host reads
 * that return address and returns there. Reached by `call X`, by a tail `jmp X` from a
 * called function, and by `push X; ret` (the pushed address of the continuation below it
 * is the return address). Also with rsp = 12 mod 16 (misaligned, not across 16) and 3
 * mod 16, and with TSODEFERRED. A guest function run by fexmac_thread_call on a
 * misaligned given stack must still start with rsp + 8 16-aligned. */
static void MisalignedStackCase(const fexmac_option* Options, int Count, const char* What, int Skew) {
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContextWithOptions(Options, Count, NULL, NULL);
  RegisterMem(Context, &M);
  struct Asm A = {M.Code, 0};
  const uint64_t X = (uint64_t)(uintptr_t)M.Code + 0x300;
  const uint64_t T = (uint64_t)(uintptr_t)M.Code + 0x200;
  MovImm(&A, RBX, 0);
  MovImm(&A, RDI, 1);
  MovImm(&A, RSI, 2);
  CallTo(&A, X); /* by call: rax 3 */
  AddReg(&A, RBX, RAX);
  MovImm(&A, RDI, 10);
  MovImm(&A, RSI, 20);
  CallTo(&A, T); /* T: jmp X, a tail call: rax 30 */
  AddReg(&A, RBX, RAX);
  MovImm(&A, RDI, 100);
  MovImm(&A, RSI, 200);
  Bytes(&A, "48 8d 05 0d 00 00 00"); /* lea rax, [rip + 13]: the add below */
  Push(&A, RAX);                    /* 1 byte */
  MovImm(&A, RCX, X);               /* 10 bytes */
  Push(&A, RCX);                    /* 1 byte */
  Ret(&A);                          /* 1 byte: to X, which returns to the add */
  AddReg(&A, RBX, RAX);             /* rax 300 */
  Hlt(&A);
  A.At = 0x200;
  JmpTo(&A, X);
  A.At = 0x400;
  const uint64_t F = WriteSum8(&A); /* written before anything is translated */
  CheckResult(fexmac_host_call_add(Context, X, AddHost, NULL), FEXMAC_OK, "a host-call point");
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  for (int Pass = 0; Pass < 2; ++Pass) { /* the second pass runs back-patched code */
    const uint64_t Rsp = M.StackTop - 0x1000 + (uint64_t)Skew;
    const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, Rsp);
    const fexmac_x86_state S = GetState(Thread);
    Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RBX] == 333 && S.gpr[RSP] == Rsp,
          "%s, rsp %% 16 = %d, pass %d: call, tail jmp and ret reached the host function (%s, rbx %" PRIu64 ", rsp back %d)", What, Skew, Pass,
          StopName(Stop.reason), S.gpr[RBX], S.gpr[RSP] == Rsp);
  }
  /* fexmac_thread_call on a misaligned given stack. */
  fexmac_guest_call C;
  FillSumCall(&C, F, SumStack);
  C.stack = M.StackTop - 0x2000 + (uint64_t)Skew;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  CheckResult(fexmac_thread_call(Thread, &C, &Stop), FEXMAC_OK, "call on a misaligned stack");
  Check(Stop.reason == FEXMAC_STOP_RETURNED && C.rax == SumExpected && C.xmm_result[1][0] == 8,
        "%s, stack %% 16 = %d: the guest function returned its sum and started with rsp + 8 16-aligned (%" PRIu64 ")", What, Skew, C.xmm_result[1][0]);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

static void TestMisalignedStack(void) {
  fexmac_install_fault_handlers();
  const int Skews[] = {4, 12, 3};
  for (int i = 0; i < 3; ++i) {
    MisalignedStackCase(NULL, 0, "defaults (scalar ordering)", Skews[i]);
    const fexmac_option Best[] = {{"TSOENABLED", "1"},      {"VECTORTSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"}, {"VECTORTSOSPLIT", "3"},
                                  {"TSOBARRIERMERGE", "1"}, {"MEMCPYSETTSOWIDE", "1"}, {"VECTORTSOPREFETCH", "1"}};
    MisalignedStackCase(Best, 7, "best full ordering", Skews[i]);
    const fexmac_option Deferred[] = {{"TSOENABLED", "1"}, {"TSODEFERRED", "1"}};
    MisalignedStackCase(Deferred, 2, "TSODEFERRED", Skews[i]);
  }
}

static void TestCallTop(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  for (int Registered = 0; Registered < 2; ++Registered) {
    Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
    if (Registered) {
      RegisterMem(Context, &M);
    }
    struct Asm A = {M.Code, 0};
    const uint64_t F = WriteSum8(&A);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    fexmac_x86_state Before = GetState(Thread);
    Before.gpr[RSP] = M.StackTop - 0x1000 + 8; /* misaligned on purpose */
    Before.gpr[RBX] = 0xBB;
    Before.gpr[RCX] = 0xCC;
    Before.rip = 0x1234;
    Before.mxcsr = 0x1F80;
    SetState(Thread, &Before);
    Before = GetState(Thread);
    fexmac_guest_call C;
    FillSumCall(&C, F, SumStack);
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    CheckResult(fexmac_thread_call(Thread, &C, &Stop), FEXMAC_OK, "call a guest function");
    Check(Stop.reason == FEXMAC_STOP_RETURNED && Stop.instruction_address == F, "%s: stop reason RETURNED (%s)", Registered ? "registered" : "unregistered",
          StopName(Stop.reason));
    Check(C.rax == SumExpected && C.rdx == 1 && C.xmm_result[0][0] == 1234, "results rax %" PRIu64 ", rdx %" PRIu64 ", xmm0 %" PRIu64, C.rax, C.rdx,
          C.xmm_result[0][0]);
    Check(C.xmm_result[1][0] == 8, "rsp + 8 was 16-aligned at the function's entry (rsp & 15 = %" PRIu64 ")", C.xmm_result[1][0]);
    const fexmac_x86_state After = GetState(Thread);
    Check(memcmp(&Before, &After, sizeof(Before)) == 0, "the whole state is as before the call");
    Check(fexmac_thread_call_depth(Thread) == 0, "no call in progress afterwards");
    /* call->stack */
    FillSumCall(&C, F, SumStack);
    C.stack = M.StackTop - 0x2000;
    CheckResult(fexmac_thread_call(Thread, &C, &Stop), FEXMAC_OK, "call on a given stack");
    Check(Stop.reason == FEXMAC_STOP_RETURNED && C.rax == SumExpected, "and it returned");
    if (Registered) {
      FillSumCall(&C, F, SumStack);
      C.stack = (uint64_t)(uintptr_t)M.Hole + 0x8000;
      CheckResult(fexmac_thread_call(Thread, &C, &Stop), FEXMAC_ERROR_INVALID_ARGUMENT, "a stack in memory not registered as writable is refused");
      Check(fexmac_thread_call_depth(Thread) == 0, "nothing pending after the refusal");
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}

struct ForeignCall {
  fexmac_context* Context;
  uint64_t F;
  uint64_t Stack;
  int Ok;
};

static void* ForeignThreadMain(void* Arg) {
  struct ForeignCall* FC = Arg;
  fexmac_thread* Thread = NULL;
  if (fexmac_thread_create(FC->Context, &Thread) != FEXMAC_OK) {
    return NULL;
  }
  fexmac_guest_call C;
  FillSumCall(&C, FC->F, SumStack);
  C.stack = FC->Stack;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  FC->Ok = fexmac_thread_call(Thread, &C, &Stop) == FEXMAC_OK && Stop.reason == FEXMAC_STOP_RETURNED && C.rax == SumExpected;
  fexmac_thread_destroy(Thread);
  return NULL;
}

/* G3: a host thread that never ran guest code. */
static void TestCallForeignThread(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  struct Asm A = {M.Code, 0};
  struct ForeignCall FC = {Context, WriteSum8(&A), M.StackTop - 0x1000, 0};
  pthread_t T;
  pthread_create(&T, NULL, ForeignThreadMain, &FC);
  pthread_join(T, NULL);
  Check(FC.Ok, "a new host thread creates a guest thread and calls a guest function");
  fexmac_context_destroy(Context);
}

static int PendingSyscalls;
static fexmac_syscall_action PendingSyscall(fexmac_thread* Thread, void* UserData) {
  (void)Thread;
  (void)UserData;
  ++PendingSyscalls;
  return FEXMAC_SYSCALL_STOP;
}

/* A guest call that stops before it returns: continue it, or abandon it. */
static void TestCallPending(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(PendingSyscall, NULL);
  RegisterMem(Context, &M);
  struct Asm A = {M.Code, 0};
  const uint64_t F = Here(&A);
  MovImm(&A, RAX, 60);
  Syscall(&A);
  MovImm(&A, RAX, 5);
  Ret(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state Before = GetState(Thread);
  Before.gpr[RSP] = M.StackTop;
  Before.gpr[RBX] = 77;
  SetState(Thread, &Before);
  Before = GetState(Thread);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = F;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  CheckResult(fexmac_thread_call(Thread, &C, &Stop), FEXMAC_OK, "call");
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && fexmac_thread_call_depth(Thread) == 1, "stopped at the system call, call pending (%s)", StopName(Stop.reason));
  Check(GetState(Thread).gpr[RAX] == 60, "state is the guest's at the stop");
  Stop = Run(Thread);
  Check(Stop.reason == FEXMAC_STOP_RETURNED && C.rax == 5 && fexmac_thread_call_depth(Thread) == 0, "run continues the call to its return (%s, rax %" PRIu64 ")",
        StopName(Stop.reason), C.rax);
  fexmac_x86_state After = GetState(Thread);
  Check(memcmp(&Before, &After, sizeof(Before)) == 0, "state as before the call");
  CheckResult(fexmac_thread_call(Thread, &C, &Stop), FEXMAC_OK, "call again");
  Check(Stop.reason == FEXMAC_STOP_SYSCALL, "stopped again");
  CheckResult(fexmac_thread_call_abandon(Thread), FEXMAC_OK, "abandon it");
  After = GetState(Thread);
  Check(memcmp(&Before, &After, sizeof(Before)) == 0 && fexmac_thread_call_depth(Thread) == 0, "abandoned: state as before the call");
  CheckResult(fexmac_thread_call_abandon(Thread), FEXMAC_ERROR_INVALID_ARGUMENT, "nothing left to abandon");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- Nesting ---- */

struct Nest {
  fexmac_context* Context;
  uint64_t Comparator; /* guest: rax = rdi - rsi */
  uint64_t Recurse;    /* guest: calls the recursion point with rdi - 1 and returns its rax + 1 */
  uint64_t Faulting;   /* guest: loads from Hole */
  uint64_t Spin;       /* guest: loops for ever */
  uint64_t Unwind;     /* guest: longjmp-like: rsp = rdi, jmp rsi */
  uint64_t BadReturn;  /* guest: returns with rsp off by 8 */
  uint64_t DoSyscall;  /* guest: syscall then ret */
  uint64_t Hole;
  int Calls;
  int Problems;
  uint64_t DepthReached;
  uintptr_t HostStackAt[FEXMAC_CALL_DEPTH_LIMIT + 2];
  fexmac_result DeepResult;
  fexmac_stop LastStop;
  int Mode;
};

static fexmac_host_call_action CompareTwiceHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  ++N->Calls;
  uint64_t Sum = 0;
  for (int i = 0; i < 2; ++i) {
    fexmac_guest_call C;
    fexmac_guest_call_init(&C);
    C.function = N->Comparator;
    C.args[0] = Call->args[0] * 10;
    C.args[1] = (uint64_t)i;
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    if (fexmac_thread_call(Thread, &C, &Stop) != FEXMAC_OK || Stop.reason != FEXMAC_STOP_RETURNED) {
      ++N->Problems;
    }
    Sum += C.rax;
  }
  Call->rax = Sum;
  return FEXMAC_HOST_CALL_RETURN;
}

static fexmac_host_call_action LeafHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  (void)Thread;
  ++N->Calls;
  Call->rax = Call->args[0] + 1000;
  return FEXMAC_HOST_CALL_RETURN;
}

/* depth k: call Recurse(k) which reaches this again with k - 1 */
static fexmac_host_call_action RecurseHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  volatile char Marker;
  const uint32_t Depth = fexmac_thread_call_depth(Thread);
  if (Depth <= FEXMAC_CALL_DEPTH_LIMIT) {
    N->HostStackAt[Depth] = (uintptr_t)&Marker;
  }
  if (Depth > N->DepthReached) {
    N->DepthReached = Depth;
  }
  if (Call->args[0] == 0) {
    Call->rax = 0;
    return FEXMAC_HOST_CALL_RETURN;
  }
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = N->Recurse;
  C.args[0] = Call->args[0] - 1;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  const fexmac_result Result = fexmac_thread_call(Thread, &C, &Stop);
  if (Result == FEXMAC_ERROR_TOO_DEEP) {
    N->DeepResult = Result;
    Call->rax = 0;
    return FEXMAC_HOST_CALL_RETURN;
  }
  if (Result != FEXMAC_OK || Stop.reason != FEXMAC_STOP_RETURNED) {
    ++N->Problems;
  }
  Call->rax = C.rax + 1;
  return FEXMAC_HOST_CALL_RETURN;
}

static void WriteNestGuests(struct Asm* A, struct Nest* N, uint64_t RecursePoint, uint64_t LeafPoint) {
  N->Comparator = Here(A);
  MovReg(A, RAX, RDI);
  Bytes(A, "48 29 f0"); /* sub rax, rsi */
  /* and a leaf host call: rax += leaf(0) - 1000 */
  Push(A, RAX);
  MovImm(A, RDI, 0);
  CallTo(A, LeafPoint);
  Bytes(A, "48 2d e8 03 00 00"); /* sub rax, 1000 */
  Pop(A, RCX);
  AddReg(A, RAX, RCX);
  Ret(A);

  N->Recurse = Here(A);
  SubRsp(A, 8);
  CallTo(A, RecursePoint);
  AddRsp(A, 8);
  Ret(A);

  N->Faulting = Here(A);
  MovImm(A, RCX, N->Hole);
  Bytes(A, "48 8b 01"); /* mov rax, [rcx] */
  Ret(A);

  N->Spin = Here(A);
  JmpTo(A, N->Spin);

  N->Unwind = Here(A);
  MovReg(A, RSP, RDI);
  JmpReg(A, RSI);

  N->BadReturn = Here(A);
  Pop(A, RCX);
  Push(A, RCX);
  Push(A, RCX);
  Ret(A);

  N->DoSyscall = Here(A);
  MovImm(A, RAX, 39);
  Syscall(A);
  Ret(A);
}

static void TestNestBasic(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  struct Nest N;
  memset(&N, 0, sizeof(N));
  N.Hole = (uint64_t)(uintptr_t)M.Hole;
  Writable(&M);
  N.Context = CreateContext(NULL, NULL);
  RegisterMem(N.Context, &M);
  const uint64_t Compare = N.Hole + 0x100, Leaf = N.Hole + 0x110, RecursePoint = N.Hole + 0x120;
  fexmac_host_call_add(N.Context, Compare, CompareTwiceHost, &N);
  fexmac_host_call_add(N.Context, Leaf, LeafHost, &N);
  fexmac_host_call_add(N.Context, RecursePoint, RecurseHost, &N);
  struct Asm A = {M.Code, 0x1000};
  WriteNestGuests(&A, &N, RecursePoint, Leaf);
  A.At = 0;
  MovImm(&A, RBX, 0x5151);
  MovImm(&A, RDI, 3);
  CallTo(&A, Compare);
  MovReg(&A, R12, RAX);
  MovImm(&A, RDI, 4);
  CallTo(&A, Compare);
  MovReg(&A, R13, RAX);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(N.Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  const fexmac_x86_state S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT, "nested calls: ran to hlt (%s)", StopName(Stop.reason));
  /* compare(3) = (30-0) + (30-1) = 59; compare(4) = 79 */
  Check(S.gpr[R12] == 59 && S.gpr[R13] == 79 && S.gpr[RBX] == 0x5151 && N.Problems == 0,
        "host function called the guest comparator twice, which made host calls itself (%" PRIu64 ", %" PRIu64 ")", S.gpr[R12], S.gpr[R13]);
  Check(N.Calls == 2 + 4, "2 outer and 4 leaf host calls (%d)", N.Calls);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(N.Context);
}

static void TestNestDepth(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  struct Nest N;
  memset(&N, 0, sizeof(N));
  N.Hole = (uint64_t)(uintptr_t)M.Hole;
  Writable(&M);
  N.Context = CreateContext(NULL, NULL);
  RegisterMem(N.Context, &M);
  const uint64_t Leaf = N.Hole + 0x110, RecursePoint = N.Hole + 0x120;
  fexmac_host_call_add(N.Context, Leaf, LeafHost, &N);
  fexmac_host_call_add(N.Context, RecursePoint, RecurseHost, &N);
  struct Asm A = {M.Code, 0x1000};
  WriteNestGuests(&A, &N, RecursePoint, Leaf);
  A.At = 0;
  CallTo(&A, RecursePoint);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(N.Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RDI] = FEXMAC_CALL_DEPTH_LIMIT;
  SetState(Thread, &S);
  fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RAX] == FEXMAC_CALL_DEPTH_LIMIT && N.DepthReached == FEXMAC_CALL_DEPTH_LIMIT && N.Problems == 0 &&
          N.DeepResult == FEXMAC_OK,
        "%d nested guest calls (the limit) work: rax %" PRIu64 ", depth %" PRIu64, FEXMAC_CALL_DEPTH_LIMIT, S.gpr[RAX], N.DepthReached);
  const uintptr_t PerLevel = (N.HostStackAt[1] - N.HostStackAt[FEXMAC_CALL_DEPTH_LIMIT]) / (FEXMAC_CALL_DEPTH_LIMIT - 1);
  printf("  host stack per nesting level: %zu bytes (this test's host function included)\n", (size_t)PerLevel);
  Shared[1] = (uint32_t)PerLevel;
  Check(PerLevel > 0 && PerLevel < 16384, "host stack per level measured: %zu bytes", (size_t)PerLevel);
  memset(&N.HostStackAt, 0, sizeof(N.HostStackAt));
  N.DepthReached = 0;
  S.gpr[RDI] = FEXMAC_CALL_DEPTH_LIMIT + 1;
  SetState(Thread, &S);
  Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT && N.DeepResult == FEXMAC_ERROR_TOO_DEEP && N.DepthReached == FEXMAC_CALL_DEPTH_LIMIT && N.Problems == 0,
        "one more is refused with FEXMAC_ERROR_TOO_DEEP and everything else still works (depth %" PRIu64 ", %s)", N.DepthReached,
        fexmac_result_string(N.DeepResult));
  Check(fexmac_thread_call_depth(Thread) == 0, "no call left in progress");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(N.Context);
}

/* A fault inside a nested call: abandon it, or fix it and continue. */
static fexmac_host_call_action FaultingCallHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = N->Faulting;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  N->LastStop = Stop;
  if (Stop.reason != FEXMAC_STOP_GUEST_FAULT || fexmac_thread_call_depth(Thread) != 1) {
    ++N->Problems;
  }
  if (Call->args[0] == 0) {
    if (fexmac_thread_call_abandon(Thread) != FEXMAC_OK) {
      ++N->Problems;
    }
    Call->rax = 0xDEAD;
  } else if (Call->args[0] == 1) {
    /* Skip the load (3 bytes), as a guest signal handler might, and continue. */
    fexmac_x86_state S = GetState(Thread);
    S.rip += 3;
    S.gpr[RAX] = 0xF1;
    SetState(Thread, &S);
    if (fexmac_thread_run(Thread, &Stop) != FEXMAC_OK || Stop.reason != FEXMAC_STOP_RETURNED || C.rax != 0xF1) {
      ++N->Problems;
    }
    Call->rax = C.rax;
  } else {
    /* Leave it pending: abandoned when this returns. */
    Call->rax = 0xAB;
  }
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestNestFault(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  struct Nest N;
  memset(&N, 0, sizeof(N));
  N.Hole = (uint64_t)(uintptr_t)M.Hole;
  Writable(&M);
  N.Context = CreateContext(NULL, NULL);
  RegisterMem(N.Context, &M);
  const uint64_t P = N.Hole + 0x100;
  fexmac_host_call_add(N.Context, P, FaultingCallHost, &N);
  struct Asm A = {M.Code, 0x1000};
  WriteNestGuests(&A, &N, P, P);
  A.At = 0;
  MovImm(&A, RBX, 0x77);
  MovImm(&A, RDI, 0);
  CallTo(&A, P);
  MovReg(&A, R12, RAX);
  MovImm(&A, RDI, 1);
  CallTo(&A, P);
  MovReg(&A, R13, RAX);
  MovImm(&A, RDI, 2);
  CallTo(&A, P);
  MovReg(&A, R14, RAX);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(N.Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  const fexmac_x86_state S = GetState(Thread);
  Check(N.LastStop.fault_address == N.Hole && N.LastStop.instruction_address == N.Faulting + 10, "the nested call's stop record names the fault");
  Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[R12] == 0xDEAD && S.gpr[R13] == 0xF1 && S.gpr[R14] == 0xAB && S.gpr[RBX] == 0x77 && N.Problems == 0,
        "abandoned, continued after a fix, and left pending (abandoned on return): the outer level never saw the fault (%s, problems %d)",
        StopName(Stop.reason), N.Problems);
  Check(S.gpr[RSP] == M.StackTop, "rsp right after all three");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(N.Context);
}

/* Stop requests during the host function and during the nested call. */
struct Requester {
  fexmac_thread* Thread;
  volatile int Go;
};
static void* RequestLater(void* Arg) {
  struct Requester* R = Arg;
  while (!R->Go) {
    usleep(1000);
  }
  usleep(20000);
  fexmac_thread_request_stop(R->Thread);
  return NULL;
}
static struct Requester Req;

static fexmac_host_call_action StopRequestHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  if (Call->args[0] == 0) {
    /* During the host function: answered after it returns. */
    fexmac_thread_request_stop(Thread);
    Call->rax = 1;
    return FEXMAC_HOST_CALL_RETURN;
  }
  /* During a nested call that never returns: answered by that call. */
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = N->Spin;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  Req.Go = 1;
  fexmac_thread_call(Thread, &C, &Stop);
  N->LastStop = Stop;
  if (Stop.reason != FEXMAC_STOP_REQUESTED) {
    ++N->Problems;
  }
  fexmac_thread_call_abandon(Thread);
  Call->rax = 2;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestNestStopRequest(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  struct Nest N;
  memset(&N, 0, sizeof(N));
  N.Hole = (uint64_t)(uintptr_t)M.Hole;
  Writable(&M);
  N.Context = CreateContext(NULL, NULL);
  RegisterMem(N.Context, &M);
  const uint64_t P = N.Hole + 0x100;
  fexmac_host_call_add(N.Context, P, StopRequestHost, &N);
  struct Asm A = {M.Code, 0x1000};
  WriteNestGuests(&A, &N, P, P);
  A.At = 0;
  MovImm(&A, RDI, 0);
  CallTo(&A, P);
  MovReg(&A, R12, RAX);
  const uint64_t Second = Here(&A);
  MovImm(&A, RDI, 1);
  CallTo(&A, P);
  MovReg(&A, R13, RAX);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(N.Context, &Thread);
  Req.Thread = Thread;
  Req.Go = 0;
  pthread_t T;
  pthread_create(&T, NULL, RequestLater, &Req);
  fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  fexmac_x86_state S = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_REQUESTED && S.gpr[RAX] == 1 && S.gpr[RSP] == M.StackTop,
        "a request made during the host function is answered after its return (%s at %#" PRIx64 ", rax %" PRIu64 ")", StopName(Stop.reason),
        Stop.instruction_address, S.gpr[RAX]);
  Check(Stop.instruction_address > (uint64_t)(uintptr_t)M.Code && Stop.instruction_address <= Second, "at or before the next call (%#" PRIx64 ")",
        Stop.instruction_address - (uint64_t)(uintptr_t)M.Code);
  Stop = Run(Thread);
  S = GetState(Thread);
  pthread_join(T, NULL);
  Check(Stop.reason == FEXMAC_STOP_HALT && N.LastStop.reason == FEXMAC_STOP_REQUESTED && S.gpr[R13] == 2 && N.Problems == 0,
        "a request during a nested call is answered by that call; the outer run continues (%s, nested %s)", StopName(Stop.reason),
        StopName(N.LastStop.reason));
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(N.Context);
}

/* The system call callback from nested guest code. */
static uint32_t SyscallDepth;
static fexmac_syscall_action NestedSyscall(fexmac_thread* Thread, void* UserData) {
  (void)UserData;
  SyscallDepth = fexmac_thread_call_depth(Thread);
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RAX] = 4242;
  SetState(Thread, &S);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = S.rip;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  if (fexmac_thread_call(Thread, &C, &Stop) != FEXMAC_ERROR_BUSY) {
    SyscallDepth = 999;
  }
  return FEXMAC_SYSCALL_RESUME;
}
static fexmac_host_call_action SyscallingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = N->DoSyscall;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  Call->rax = Stop.reason == FEXMAC_STOP_RETURNED ? C.rax : 0;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestNestSyscall(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  struct Nest N;
  memset(&N, 0, sizeof(N));
  N.Hole = (uint64_t)(uintptr_t)M.Hole;
  Writable(&M);
  N.Context = CreateContext(NestedSyscall, NULL);
  RegisterMem(N.Context, &M);
  const uint64_t P = N.Hole + 0x100;
  fexmac_host_call_add(N.Context, P, SyscallingHost, &N);
  struct Asm A = {M.Code, 0x1000};
  WriteNestGuests(&A, &N, P, P);
  A.At = 0;
  CallTo(&A, P);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(N.Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 4242 && SyscallDepth == 1,
        "the system call callback runs for nested guest code (depth %u), and may not make guest calls itself", SyscallDepth);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(N.Context);
}

/* ---- Unwinding ---- */

static fexmac_host_call_action UnwindingCallHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  if (Call->args[0] == 0) {
    /* The nested guest function "longjmps" to the outer guest frame (rsp above the call's
     * frame) at a label that makes another host call. */
    C.function = N->Unwind;
    C.args[0] = Call->rsp + 16; /* above the outer return address, which stays intact */
    C.args[1] = Call->args[1];
  } else {
    C.function = N->BadReturn;
  }
  const fexmac_result Result = fexmac_thread_call(Thread, &C, &Stop);
  N->LastStop = Stop;
  printf("  nested call: %s, stop %s at %#llx\n", fexmac_result_string(Result), StopName(Stop.reason), (unsigned long long)Stop.instruction_address);
  fexmac_thread_call_abandon(Thread);
  Call->rax = Stop.reason;
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action NeverHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  (void)Thread;
  (void)Call;
  ++N->Problems;
  return FEXMAC_HOST_CALL_RETURN;
}

static int UnwindViaSyscall;
static int UnwindSyscalls;
static fexmac_syscall_action CountingSyscall(fexmac_thread* Thread, void* UserData) {
  (void)Thread;
  (void)UserData;
  ++UnwindSyscalls;
  return FEXMAC_SYSCALL_RESUME;
}
static void TestUnwindGuest(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  struct Nest N;
  memset(&N, 0, sizeof(N));
  N.Hole = (uint64_t)(uintptr_t)M.Hole;
  Writable(&M);
  N.Context = CreateContext(UnwindViaSyscall ? CountingSyscall : NULL, NULL);
  RegisterMem(N.Context, &M);
  const uint64_t P = N.Hole + 0x100, Q = N.Hole + 0x200;
  fexmac_host_call_add(N.Context, P, UnwindingCallHost, &N);
  fexmac_host_call_add(N.Context, Q, NeverHost, &N);
  struct Asm A = {M.Code, 0x1000};
  WriteNestGuests(&A, &N, P, P);
  A.At = 0;
  const size_t LeaAt = A.At;
  Bytes(&A, "48 8d 35"); /* lea rsi, [rip + landing] */
  D32(&A, 0);
  MovImm(&A, RDI, 0);
  CallTo(&A, P);
  MovReg(&A, R12, RAX);
  MovImm(&A, RDI, 1);
  CallTo(&A, P);
  MovReg(&A, R13, RAX);
  Hlt(&A);
  const uint64_t Landing = Here(&A);
  const uint32_t Disp = (uint32_t)(Landing - ((uint64_t)(uintptr_t)M.Code + LeaAt + 7));
  memcpy(M.Code + LeaAt + 3, &Disp, 4);
  if (UnwindViaSyscall) {
    MovImm(&A, RAX, 39);
    Syscall(&A); /* the next system call, made after the unwinding */
  } else {
    CallTo(&A, Q); /* the next host call, made after the unwinding */
  }
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(N.Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  const fexmac_x86_state S = GetState(Thread);
  Check(S.gpr[R12] == FEXMAC_STOP_GUEST_UNWOUND && N.Problems == 0,
        "a guest longjmp out of a nested call is stopped at its next %s, before it is made (%s)", UnwindViaSyscall ? "system call" : "host call", StopName((fexmac_stop_reason)S.gpr[R12]));
  Check(S.gpr[R13] == FEXMAC_STOP_GUEST_UNWOUND, "a return to the library's address from the wrong frame too (%s)", StopName((fexmac_stop_reason)S.gpr[R13]));
  Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RSP] == M.StackTop, "the outer level is intact after abandoning both");
  if (UnwindViaSyscall) {
    Check(UnwindSyscalls == 0, "the system call callback was not called for the unwound guest (%d calls)", UnwindSyscalls);
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(N.Context);
}

/* The supported way out of FEXMAC_STOP_GUEST_UNWOUND when the guest really meant to
 * leave: take the unwound state, abandon the call, set that state and return JUMP. The
 * longjmp then completes at the outer level, and the outer code after the call runs once. */
struct Adopt {
  uint64_t Jumper, AfterCall, Counter;
  fexmac_stop NestedStop;
  int Calls;
};
static fexmac_host_call_action AdoptingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Adopt* U = UserData;
  if (++U->Calls > 1) {
    Call->rax = 7;
    return FEXMAC_HOST_CALL_RETURN;
  }
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = U->Jumper;
  C.args[0] = Call->rsp + 8; /* the outer frame's rsp after the call */
  C.args[1] = U->AfterCall;
  C.args[3] = U->Counter;
  fexmac_stop_init(&U->NestedStop);
  fexmac_thread_call(Thread, &C, &U->NestedStop);
  if (U->NestedStop.reason == FEXMAC_STOP_GUEST_UNWOUND) {
    fexmac_x86_state Unwound = GetState(Thread);
    fexmac_thread_call_abandon(Thread);
    SetState(Thread, &Unwound);
    return FEXMAC_HOST_CALL_JUMP;
  }
  Call->rax = 9;
  return FEXMAC_HOST_CALL_RETURN;
}

/* ---- A longjmp out of a nested call, then calls from deeper frames (final review F4) ----
 *
 * After the final review's reproducer (review-r4-final/hc/g.asm): the guest "setjmp"s
 * (saves rsp and a resume address), calls a host "qsort" that calls a guest comparator
 * as a nested call; the comparator "longjmp"s back; the resumed code calls the same
 * routine again from a deeper frame, 70 times; then a side-effect host call and exit.
 * Variants of what the resumed code does before its next host call:
 *   0 the reviewer's pattern (calls again at once);
 *   1 pushes 40 words first (frames written over the call's slot);
 *   2 moves rsp 4K down with one `sub` and nothing written (a LIMIT: not detectable);
 *   3 the comparator jumps onto another, lower stack (a LIMIT: not detectable);
 * and 4, the error-callback pattern: the setjmp is in a function that returns normally
 * after the longjmp; its caller then makes a host call from a shallower frame. */
struct Deeper {
  uint64_t Data, Jumper, Side;
  int Entries, Unwound, MaxDepth, SideCalls, SideDepth, Problems, TooDeep, OtherStops;
  int OtherStop;
  uint64_t OtherFault;
};
static struct Deeper DP;
static fexmac_host_call_action DeeperQsort(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)UserData;
  ++DP.Entries;
  const int Depth = (int)fexmac_thread_call_depth(Thread);
  if (Depth > DP.MaxDepth) {
    DP.MaxDepth = Depth;
  }
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = Call->args[0];
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  const fexmac_result R = fexmac_thread_call(Thread, &C, &Stop);
  if (R == FEXMAC_OK && Stop.reason == FEXMAC_STOP_GUEST_UNWOUND) {
    ++DP.Unwound;
    /* Let the longjmp complete: abandon, set the unwound state, JUMP. */
    fexmac_x86_state U = GetState(Thread);
    fexmac_thread_call_abandon(Thread);
    SetState(Thread, &U);
    return FEXMAC_HOST_CALL_JUMP;
  }
  if (R == FEXMAC_ERROR_TOO_DEEP) {
    ++DP.TooDeep;
  } else if (R != FEXMAC_OK) {
    ++DP.Problems;
  } else if (Stop.reason != FEXMAC_STOP_RETURNED) {
    /* Any other stop of the nested call (for the record: a guest fault, ...). */
    ++DP.OtherStops;
    DP.OtherStop = Stop.reason;
    DP.OtherFault = Stop.fault_address;
  }
  Call->rax = (uint64_t)-1;
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action DeeperSide(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Call;
  (void)UserData;
  ++DP.SideCalls;
  DP.SideDepth = (int)fexmac_thread_call_depth(Thread);
  return FEXMAC_HOST_CALL_RETURN;
}

static void LongjmpCase(int Variant) {
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  memset(&DP, 0, sizeof(DP));
  const uint64_t Q = (uint64_t)(uintptr_t)M.Hole + 0x100, Side = Q + 0x10;
  fexmac_host_call_add(Context, Q, DeeperQsort, NULL);
  fexmac_host_call_add(Context, Side, DeeperSide, NULL);
  const uint64_t Data = (uint64_t)(uintptr_t)M.Data + 0x100;
  const uint64_t OtherStack = (uint64_t)(uintptr_t)M.Stack + 0x8000; /* far below the thread's stack top */
  memset(M.Data + 0x100, 0, 64);
  const int Rounds = Variant == 4 ? 1 : 70;
  struct Asm A = {M.Code, 0x800};
  /* jumper: rsp = [Data] (or the other stack), jmp [Data+8] */
  const uint64_t Jumper = Here(&A);
  MovImm(&A, RAX, Data);
  if (Variant == 3) {
    MovImm(&A, RSP, OtherStack);
  } else {
    Bytes(&A, "48 8b 20"); /* mov rsp, [rax] */
  }
  Bytes(&A, "ff 60 08"); /* jmp [rax+8] */
  /* work: sub rsp,8; [Data] = rsp; [Data+8] = after; qsort(jumper); exit */
  A.At = 0x100;
  const uint64_t Work = Here(&A);
  SubRsp(&A, 8);
  MovImm(&A, RAX, Data);
  Bytes(&A, "48 89 20"); /* mov [rax], rsp */
  const size_t LeaAt = A.At;
  Bytes(&A, "48 8d 0d");
  D32(&A, 0); /* lea rcx, [rip + after] */
  Bytes(&A, "48 89 48 08"); /* mov [rax+8], rcx */
  MovImm(&A, RDI, Jumper);
  CallTo(&A, Q);
  if (Variant == 4) {
    /* qsort returned normally: return from work, rax = 0 */
    AddRsp(&A, 8);
    Ret(&A);
  } else {
    MovImm(&A, RAX, 60);
    Syscall(&A);
    Hlt(&A);
  }
  const uint64_t After = Here(&A);
  const uint32_t Disp = (uint32_t)(After - ((uint64_t)(uintptr_t)M.Code + LeaAt + 7));
  memcpy(M.Code + LeaAt + 3, &Disp, 4);
  if (Variant == 4) {
    /* the setjmp returned "1": work returns normally to its caller */
    AddRsp(&A, 8);
    Ret(&A);
  } else {
    if (Variant == 1) {
      for (int i = 0; i < 40; ++i) {
        Push(&A, RAX);
      }
    } else if (Variant == 2) {
      /* sub rsp, 0x400: below the slot, nothing written. Small enough that 64 rounds
       * (0x410 bytes each) stay inside the 256K test stack: with 0x1000 they needed
       * 0x40400 bytes, so the deepest frames ran off the stack into whatever the kernel
       * had mapped below it, and where that was unmapped the guest faulted one level
       * early (max depth 63, 1 in 4 hardened runs). */
      Bytes(&A, "48 81 ec 00 04 00 00");
    }
    MovImm(&A, RAX, Data);
    Bytes(&A, "48 ff 40 10");    /* inc qword [rax+16] */
    Bytes(&A, "48 83 78 10");    /* cmp qword [rax+16], Rounds */
    B(&A, (uint8_t)Rounds);
    B(&A, 0x0F);
    B(&A, 0x83);
    const size_t JaeAt = A.At;
    D32(&A, 0); /* jae done */
    CallTo(&A, Work);
    const uint64_t Done = Here(&A);
    const uint32_t JDisp = (uint32_t)(Done - ((uint64_t)(uintptr_t)M.Code + JaeAt + 4));
    memcpy(M.Code + JaeAt, &JDisp, 4);
    CallTo(&A, Side);
    MovImm(&A, RAX, 60);
    Syscall(&A);
    Hlt(&A);
  }
  /* main: call work; (variant 4: then the side call from the shallower frame) ; hlt */
  A.At = 0;
  CallTo(&A, Work);
  if (Variant == 4) {
    CallTo(&A, Side);
  }
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  const uint64_t Longjmps = *(uint64_t*)(M.Data + 0x110);
  printf("  variant %d: qsort entries %d, unwound %d, max depth %d, too deep %d, other nested stops %d (last %s at %#" PRIx64 "), side calls %d (depth %d),"
         " longjmps %" PRIu64 ", stop %s, depth after %u\n",
         Variant, DP.Entries, DP.Unwound, DP.MaxDepth, DP.TooDeep, DP.OtherStops, StopName((fexmac_stop_reason)DP.OtherStop), DP.OtherFault, DP.SideCalls,
         DP.SideDepth, Longjmps, StopName(Stop.reason), fexmac_thread_call_depth(Thread));
  if (Variant <= 1) {
    Check(DP.Unwound == DP.Entries && DP.Entries == Rounds && DP.MaxDepth == 0 && DP.SideCalls == 1 && DP.SideDepth == 0 &&
            Stop.reason == FEXMAC_STOP_SYSCALL && fexmac_thread_call_depth(Thread) == 0 && DP.Problems == 0,
          "%s: every longjmp out of the comparator is reported and completed; the side effect runs once at the top level",
          Variant == 0 ? "the reviewer's pattern" : "frames pushed over the slot");
  } else if (Variant == 4) {
    Check(DP.Unwound == 1 && DP.SideCalls == 1 && DP.SideDepth == 0 && Stop.reason == FEXMAC_STOP_HALT && fexmac_thread_call_depth(Thread) == 0,
          "error-callback pattern: reported at the caller's next host call, completed, the side effect once");
  } else if (Variant == 3) {
    /* The first jump onto the other stack shows neither sign (a LIMIT); each later one
     * lands above the slot of the call made from that stack and is reported. */
    Check(DP.Unwound == DP.Entries - 1 && DP.MaxDepth == 1 && DP.SideCalls == 1 && Stop.reason == FEXMAC_STOP_SYSCALL,
          "another, lower stack: the first jump onto it is missed (as documented), every later one reported (unwound %d of %d, max depth %d)",
          DP.Unwound, DP.Entries, DP.MaxDepth);
    while (fexmac_thread_call_depth(Thread)) {
      fexmac_thread_call_abandon(Thread);
    }
  } else {
    /* The documented limit: neither sign is there, so the calls pile up to the depth
     * limit. Recorded, so a change shows up here. */
    Check(DP.Unwound == 0 && DP.MaxDepth == FEXMAC_CALL_DEPTH_LIMIT && DP.TooDeep == 1 && DP.Problems == 0,
          "LIMIT (rsp moved below the slot without writing it): not detected, as documented: the calls pile up to the limit and the next one is"
          " TOO_DEEP (unwound %d, max depth %d, too deep %d)",
          DP.Unwound, DP.MaxDepth, DP.TooDeep);
    Check(DP.OtherStops == FEXMAC_CALL_DEPTH_LIMIT && DP.OtherStop == FEXMAC_STOP_SYSCALL && Stop.reason == FEXMAC_STOP_SYSCALL &&
            fexmac_thread_call_depth(Thread) == 0,
          "and the consequence is consistent: the guest's one exit system call stops each pending level in turn, then the top level; none left (%d, depth %u)",
          DP.OtherStops, fexmac_thread_call_depth(Thread));
    while (fexmac_thread_call_depth(Thread)) {
      fexmac_thread_call_abandon(Thread);
    }
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestUnwindLongjmpDeeper(void) {
  fexmac_install_fault_handlers();
  for (int V = 0; V < 5; ++V) {
    LongjmpCase(V);
  }
}

static void TestUnwindGuestAdopt(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  struct Adopt U;
  memset(&U, 0, sizeof(U));
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x300;
  fexmac_host_call_add(Context, P, AdoptingHost, &U);
  volatile uint64_t* Counter = (volatile uint64_t*)(M.Data + 0x40);
  *Counter = 0;
  U.Counter = (uint64_t)(uintptr_t)Counter;
  struct Asm A = {M.Code, 0x400};
  U.Jumper = Here(&A);
  MovReg(&A, RSP, RDI);
  MovImm(&A, RAX, 5);
  JmpReg(&A, RSI);
  A.At = 0;
  MovImm(&A, RCX, (uint64_t)(uintptr_t)Counter);
  CallTo(&A, P);
  U.AfterCall = Here(&A);
  Bytes(&A, "48 ff 01"); /* inc qword [rcx] */
  MovReg(&A, RBX, RAX);
  MovImm(&A, RDX, (uint64_t)(uintptr_t)M.Hole);
  const uint64_t Load = Here(&A);
  Bytes(&A, "48 8b 12"); /* a guest fault: any stop other than a host or system call */
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(U.NestedStop.reason == FEXMAC_STOP_GUEST_UNWOUND && U.NestedStop.reserved == FEXMAC_STOP_GUEST_FAULT && U.NestedStop.instruction_address == Load,
        "the nested call reports the unwinding at the fault it reached (%s, revealed by %u)", StopName(U.NestedStop.reason), U.NestedStop.reserved);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == Load && *Counter == 1 && GetState(Thread).gpr[RBX] == 5,
        "adopted with abandon + set_state + JUMP: the outer code ran once and then faulted (%s, counter %" PRIu64 ")", StopName(Stop.reason),
        *Counter);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* A guest that switches to a stack just above its own inside a nested call (a fiber) is
 * reported; continuing disarms the check, and the flag switches it off from the start. */
static int FiberMode;
static uint64_t FiberFn;
static int FiberResult, FiberLeafCalls;
static fexmac_host_call_action FiberLeaf(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  ++FiberLeafCalls;
  Call->rax = 42;
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action FiberOuter(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)UserData;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = FiberFn;
  C.args[0] = Call->rsp + 0x1000; /* the fiber stack: above the point's rsp */
  C.flags = FiberMode == 1 ? FEXMAC_CALL_NO_UNWIND_CHECK : 0;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  int Unwound = 0;
  while (Stop.reason == FEXMAC_STOP_GUEST_UNWOUND && Unwound < 3) {
    ++Unwound;
    fexmac_thread_run(Thread, &Stop);
  }
  FiberResult = Stop.reason == FEXMAC_STOP_RETURNED && C.rax == 42 ? Unwound + 1 : -1;
  Call->rax = 1;
  return FEXMAC_HOST_CALL_RETURN;
}
static void TestUnwindFiber(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100, Leaf = P + 0x10;
  fexmac_host_call_add(Context, P, FiberOuter, NULL);
  fexmac_host_call_add(Context, Leaf, FiberLeaf, NULL);
  struct Asm A = {M.Code, 0x400};
  FiberFn = Here(&A);
  MovReg(&A, R12, RSP);
  MovReg(&A, RSP, RDI);
  CallTo(&A, Leaf);
  MovReg(&A, RSP, R12);
  Ret(&A);
  A.At = 0;
  SubRsp(&A, 0x40);
  CallTo(&A, P);
  AddRsp(&A, 0x40);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  for (FiberMode = 0; FiberMode < 2; ++FiberMode) {
    FiberResult = 0;
    FiberLeafCalls = 0;
    const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop - 0x8000);
    Check(Stop.reason == FEXMAC_STOP_HALT, "ran (%s)", StopName(Stop.reason));
    if (FiberMode == 0) {
      Check(FiberResult == 2 && FiberLeafCalls == 1, "reported once as unwinding, then continued to its return (%d)", FiberResult);
    } else {
      Check(FiberResult == 1 && FiberLeafCalls == 1, "with FEXMAC_CALL_NO_UNWIND_CHECK: not reported at all (%d)", FiberResult);
    }
  }
  /* At the top level there is no host frame to cross: a fiber stack above the thread's
   * own is never reported. */
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RSP] = M.StackTop - 0x10000;
  SetState(Thread, &S);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = FiberFn;
  C.args[0] = M.StackTop - 0x100;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  FiberLeafCalls = 0;
  fexmac_thread_call(Thread, &C, &Stop);
  Check(Stop.reason == FEXMAC_STOP_RETURNED && C.rax == 42 && FiberLeafCalls == 1,
        "a top-level call on a fiber stack above its own returns with no unwinding stop (%s)", StopName(Stop.reason));
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

static void TestUnwindGuestSyscall(void) {
  UnwindViaSyscall = 1;
  TestUnwindGuest();
}

/* Host code leaving a host function without returning. */
static sigjmp_buf OuterJump, InnerJump;
static int UnwindMode;
static fexmac_host_call_action JumpingLeafHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)Call;
  (void)UserData;
  if (UnwindMode == 0) {
    siglongjmp(InnerJump, 1); /* to the outer host function, skipping the nested call */
  } else if (UnwindMode == 1) {
    siglongjmp(OuterJump, 1); /* out of fexmac_thread_run altogether */
  } else {
    HostCallTestThrow();
  }
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action CatchingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  if (sigsetjmp(InnerJump, 0) == 0) {
    fexmac_guest_call C;
    fexmac_guest_call_init(&C);
    C.function = N->Comparator; /* makes a leaf host call, which jumps */
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    fexmac_thread_call(Thread, &C, &Stop);
    ++N->Problems; /* not reached */
  }
  if (N->Mode == 1) {
    /* A new call after the jump: reported, nothing run. */
    fexmac_guest_call C;
    fexmac_guest_call_init(&C);
    C.function = N->Comparator;
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    const fexmac_result R = fexmac_thread_call(Thread, &C, &Stop);
    N->LastStop = Stop;
    if (R != FEXMAC_OK || Stop.reason != FEXMAC_STOP_HOST_UNWOUND) {
      ++N->Problems;
    }
  }
  Call->rax = 1;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestUnwindHost(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  for (int Case = 0; Case < 4; ++Case) {
    struct Nest N;
    memset(&N, 0, sizeof(N));
    N.Hole = (uint64_t)(uintptr_t)M.Hole;
    Writable(&M);
  N.Context = CreateContext(NULL, NULL);
    RegisterMem(N.Context, &M);
    const uint64_t Outer = N.Hole + 0x100, Leaf = N.Hole + 0x110;
    fexmac_host_call_add(N.Context, Outer, CatchingHost, &N);
    fexmac_host_call_add(N.Context, Leaf, JumpingLeafHost, &N);
    struct Asm A = {M.Code, 0x1000};
    WriteNestGuests(&A, &N, Leaf, Leaf);
    A.At = 0;
    MovImm(&A, RBX, 0x99);
    CallTo(&A, Case == 2 || Case == 3 ? Leaf : Outer);
    Hlt(&A);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(N.Context, &Thread);
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)M.Code;
    S.gpr[RSP] = M.StackTop;
    SetState(Thread, &S);
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    if (Case == 0 || Case == 1) {
      UnwindMode = 0;
      N.Mode = Case;
      fexmac_thread_run(Thread, &Stop);
      S = GetState(Thread);
      Check(Stop.reason == FEXMAC_STOP_HOST_UNWOUND && Stop.instruction_address == Outer && S.rip == Outer && S.gpr[RBX] == 0x99 && N.Problems == 0,
            "%s: a longjmp from a nested host function to the outer one is reported when the outer returns (%s, rip at the point %d)",
            Case == 0 ? "return after the jump" : "a call after the jump", StopName(Stop.reason), S.rip == Outer);
      Check(fexmac_thread_call_depth(Thread) == 0, "the skipped nested call is gone");
    } else if (Case == 2) {
      UnwindMode = 1;
      if (sigsetjmp(OuterJump, 0) == 0) {
        fexmac_thread_run(Thread, &Stop);
        Check(0, "a jump out of the run returned instead");
      }
      fexmac_stop_init(&Stop);
      CheckResult(fexmac_thread_run(Thread, &Stop), FEXMAC_OK, "the next run after a jump out of a host function");
      Check(Stop.reason == FEXMAC_STOP_HOST_UNWOUND, "is reported with nothing run (%s)", StopName(Stop.reason));
      S = GetState(Thread);
      Check(S.rip == Leaf && S.gpr[RSP] == M.StackTop - 8, "state at the point whose function was left");
      fexmac_host_call_remove(N.Context, Leaf);
      fexmac_host_call_add(N.Context, Leaf, LeafHost, &N);
      Stop = Run(Thread);
      Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 1000, "and the thread runs normally afterwards (%s)", StopName(Stop.reason));
    } else {
      UnwindMode = 2;
      fexmac_thread_run(Thread, &Stop);
      S = GetState(Thread);
      Check(Stop.reason == FEXMAC_STOP_HOST_UNWOUND && S.rip == Leaf, "a C++ exception out of a host function is caught and reported (%s)",
            StopName(Stop.reason));
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(N.Context);
  }
}

/* A fault in a host function: the embedder's handler, chained, leaves it by siglongjmp
 * back into the host function; fexmac's state is intact. */
static sigjmp_buf HostFaultJump;
static struct sigaction PreviousSegv, PreviousBus;
static void HostFaultHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Info;
  (void)Context;
  (void)Signal;
  siglongjmp(HostFaultJump, 1);
}
static fexmac_host_call_action FaultingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  if (sigsetjmp(HostFaultJump, 1) == 0) {
    volatile uint64_t* Bad = (volatile uint64_t*)(uintptr_t)Call->args[0];
    Call->rax = *Bad;
  } else {
    Call->rax = 0xFA;
  }
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestHostFault(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = HostFaultHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &PreviousSegv);
  sigaction(SIGBUS, &Action, &PreviousBus);
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
  fexmac_host_call_add(Context, P, FaultingHost, NULL);
  struct Asm A = {M.Code, 0};
  MovImm(&A, RDI, (uint64_t)(uintptr_t)M.Hole); /* the host function reads this */
  CallTo(&A, P);
  MovReg(&A, RBX, RAX);
  MovImm(&A, RCX, (uint64_t)(uintptr_t)M.Hole);
  const uint64_t Load = Here(&A);
  Bytes(&A, "48 8b 01"); /* and then the guest faults: still the library's */
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(GetState(Thread).gpr[RBX] == 0xFA, "the host function's own fault went to the embedder's handler, which recovered");
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == Load, "a guest fault after it is still reported exactly (%s)",
        StopName(Stop.reason));
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* No handler of the embedder's: a host function's fault kills the process as without the
 * library, with no fexmac claim. */
static void TestHostFaultUnhandled(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
  fexmac_host_call_add(Context, P, FaultingHost, NULL);
  struct Asm A = {M.Code, 0};
  MovImm(&A, RDI, 8); /* a null-page read in the host function */
  CallTo(&A, P);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  /* FaultingHost's sigsetjmp is not reached by a handler: the default action kills. */
  RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
}

/* ---- The floating-point mode ---- */

static volatile double FPA = 1.0, FPB = 3.0, FPTiny = 2.2250738585072014e-308, FPHalf = 0.5;
static double HostDivide(void) {
  return FPA / FPB;
}
static double HostDenormal(void) {
  return FPTiny * FPHalf; /* a denormal result: 0 with flush-to-zero */
}
static uint64_t Bits(double D) {
  uint64_t U;
  memcpy(&U, &D, 8);
  return U;
}
static uint64_t HostFPCR(void) {
  uint64_t V;
  __asm__ volatile("mrs %0, fpcr" : "=r"(V));
  return V;
}
static void SetHostFPCR(uint64_t V) {
  __asm__ volatile("msr fpcr, %0" ::"r"(V));
}

static uint64_t HostFPSR(void) {
  uint64_t V;
  __asm__ volatile("mrs %0, fpsr" : "=r"(V));
  return V;
}
static void SetHostFPSR(uint64_t V) {
  __asm__ volatile("msr fpsr, %0" ::"r"(V));
}
static volatile double FPZero = 0.0, FPOne = 1.0;
enum { FPSR_IOC = 1, FPSR_DZC = 2 };

struct FPRecord {
  uint64_t FPSRIn, FPSRAfterNested;
  uint64_t Divide, Denormal, FPCR;
  uint64_t AfterNestedFPCR;
  uint64_t NestedResult;
  struct Nest* N;
};
static fexmac_host_call_action FPHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct FPRecord* R = UserData;
  R->FPCR = HostFPCR();
  if (!Call->args[0]) {
    R->FPSRIn = HostFPSR();
  }
  /* A flag only host code raises (divide by zero). */
  volatile double Q = FPOne / FPZero;
  (void)Q;
  R->Divide = Bits(HostDivide());
  R->Denormal = Bits(HostDenormal());
  if (Call->args[0]) {
    /* A nested guest call: guest mode inside (the guest's MXCSR at the point), the host
     * function's own FPCR afterwards, even one it set itself. */
    const uint64_t Own = R->FPCR | (1ull << 22); /* round up */
    SetHostFPCR(Own);
    fexmac_guest_call C;
    fexmac_guest_call_init(&C);
    C.function = Call->args[0];
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    fexmac_thread_call(Thread, &C, &Stop);
    R->NestedResult = C.rax;
    R->AfterNestedFPCR = HostFPCR();
    R->FPSRAfterNested = HostFPSR();
    SetHostFPCR(R->FPCR);
  }
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestFPMode(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  const uint64_t Expected = Bits(HostDivide()), ExpectedDenormal = Bits(HostDenormal());
  const uint64_t HostMode = HostFPCR();
  /* Guest: rax = 1.0 / 3.0 under its MXCSR (divsd), as bits. */
  for (int Mode = 0; Mode < 6; ++Mode) {
    /* RC 0..3, then FZ, then DAZ */
    const uint32_t Mxcsr = Mode < 4 ? 0x1F80u | ((uint32_t)Mode << 13) : Mode == 4 ? 0x1F80u | 0x8000u : 0x1F80u | 0x40u;
    Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
    RegisterMem(Context, &M);
    struct FPRecord R;
    memset(&R, 0, sizeof(R));
    const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
    fexmac_host_call_add(Context, P, FPHost, &R);
    struct Asm A = {M.Code, 0x1000};
    const uint64_t GuestDivide = Here(&A);
    MovImm(&A, RAX, Bits(1.0));
    MovqToXmm(&A, 0, RAX);
    MovImm(&A, RAX, Bits(3.0));
    MovqToXmm(&A, 1, RAX);
    Bytes(&A, "f2 0f 5e c1"); /* divsd xmm0, xmm1 */
    Bytes(&A, "66 0f ef d2 f2 0f 5e d2"); /* pxor xmm2, xmm2; divsd xmm2, xmm2: 0/0, a flag only guest code raises (invalid) */
    MovqFromXmm(&A, RAX, 0);
    Ret(&A);
    A.At = 0;
    /* ldmxcsr from memory */
    MovImm(&A, RAX, Mxcsr);
    Push(&A, RAX);
    Bytes(&A, "0f ae 14 24"); /* ldmxcsr [rsp] */
    Pop(&A, RAX);
    SubRsp(&A, 8);
    CallTo(&A, GuestDivide); /* the guest raises invalid before the first host call */
    MovImm(&A, RDI, 0);
    CallTo(&A, P);
    MovImm(&A, RDI, GuestDivide);
    CallTo(&A, P);
    AddRsp(&A, 8);
    CallTo(&A, GuestDivide); /* the guest's own mode after the host calls */
    MovReg(&A, RBX, RAX);
    Bytes(&A, "48 83 ec 08 0f ae 1c 24 8b 0c 24 48 83 c4 08"); /* sub rsp,8; stmxcsr [rsp]; mov ecx,[rsp]; add rsp,8 */
    Hlt(&A);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    SetHostFPSR(0);
    const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
    const uint64_t FPSRAfter = HostFPSR();
    const fexmac_x86_state S = GetState(Thread);
    Check(!(R.FPSRIn & FPSR_IOC), "FPSR: the guest's invalid flag is not in the host function's FPSR (%#" PRIx64 ")", R.FPSRIn);
    Check((R.FPSRAfterNested & FPSR_DZC) && !(R.FPSRAfterNested & FPSR_IOC),
          "FPSR: after a nested guest call the host function has its own flags, not the guest's (%#" PRIx64 ")", R.FPSRAfterNested);
    Check((FPSRAfter & FPSR_DZC) && !(FPSRAfter & FPSR_IOC), "FPSR: after the run the host has the host function's flags, not the guest's (%#" PRIx64 ")",
          FPSRAfter);
    /* The guest's 1/3 under its rounding mode, computed natively for comparison. */
    uint64_t GuestExpected = Expected;
    if (Mode < 4) {
      static const uint64_t RMode[4] = {0, 2, 1, 3};
      SetHostFPCR(HostMode | (RMode[Mode] << 22));
      GuestExpected = Bits(HostDivide());
      SetHostFPCR(HostMode);
    }
    Check(Stop.reason == FEXMAC_STOP_HALT, "MXCSR %#x: ran (%s)", Mxcsr, StopName(Stop.reason));
    Check(R.FPCR == HostMode && R.Divide == Expected && R.Denormal == ExpectedDenormal,
          "host function runs in the host's mode (FPCR %#" PRIx64 ", host %#" PRIx64 "; 1/3 %s; denormal %s)", R.FPCR, HostMode,
          R.Divide == Expected ? "right" : "WRONG", R.Denormal == ExpectedDenormal ? "kept" : "FLUSHED");
    Check(R.NestedResult == GuestExpected, "a nested guest call runs in the guest's mode");
    Check(R.AfterNestedFPCR == (HostMode | (1ull << 22)), "after it the host function has its own FPCR back (%#" PRIx64 ")", R.AfterNestedFPCR);
    Check(S.gpr[RBX] == GuestExpected && (S.gpr[RCX] & 0xFFFF) == Mxcsr && S.mxcsr == Mxcsr, "the guest's mode is back after the host calls (MXCSR %#" PRIx64 ")",
          S.gpr[RCX]);
    Check(HostFPCR() == HostMode, "and the host's after the run");
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}

/* ---- The code cache ---- */

/* Memory at fixed addresses so that the cache's keys match across processes. */
#define CACHE_CODE 0x7000000000ull
#define CACHE_STACK 0x7000100000ull
#define CACHE_HOLE 0x7000200000ull

static void WriteCacheProgram(uint8_t* Code) {
  memset(Code, 0xCC, 0x10000);
  struct Asm A = {Code, 0};
  /* A loop calling f 1000 times; f runs on into a point at +0x141 when it is one. */
  MovImm(&A, RCX, 1000);
  MovImm(&A, RBX, 0);
  const uint64_t Top = Here(&A);
  Push(&A, RCX);
  MovImm(&A, RDI, 3);
  MovImm(&A, RSI, 4);
  CallTo(&A, CACHE_CODE + 0x100);
  Pop(&A, RCX);
  AddReg(&A, RBX, RAX);
  CallTo(&A, CACHE_HOLE + 0x10); /* a point in unmapped memory */
  AddReg(&A, RBX, RAX);
  LoopRcx(&A, Top);
  Hlt(&A);
  /* f: mov eax, 1; 20 x add eax, 1; then, 65 bytes in (past the 64 bytes the cache's
   * lookup key is computed from), the point's address: add eax, 16; ret. */
  A.At = 0x100;
  Bytes(&A, "b8 01 00 00 00");
  for (int i = 0; i < 20; ++i) {
    Bytes(&A, "83 c0 01");
  }
  Bytes(&A, "83 c0 10"); /* +0x141 */
  Ret(&A);
}

static int RunCachePhase(const char* Dir, int InsidePoint) {
  uint8_t* Code = mmap((void*)CACHE_CODE, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  uint8_t* Stack = mmap((void*)CACHE_STACK, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (Code == MAP_FAILED || Stack == MAP_FAILED) {
    return 100;
  }
  WriteCacheProgram(Code);
  fexmac_install_fault_handlers();
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.code_cache_enabled = 1;
  Config.code_cache_directory = Dir;
  fexmac_context* Context = NULL;
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    return 101;
  }
  fexmac_memory_map(Context, CACHE_CODE, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_memory_map(Context, CACHE_STACK, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_host_call_add(Context, CACHE_HOLE + 0x10, AddHost, NULL);
  if (InsidePoint) {
    fexmac_host_call_add(Context, CACHE_CODE + 0x141, AddHost, NULL);
  }
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S = GetState(Thread);
  S.rip = CACHE_CODE;
  S.gpr[RSP] = CACHE_STACK + 0x8000;
  SetState(Thread, &S);
  const fexmac_stop Stop = Run(Thread);
  S = GetState(Thread);
  fexmac_translation_counters C;
  fexmac_translation_counters_init(&C);
  fexmac_context_get_counters(Context, &C);
  fexmac_context_flush_cache(Context);
  printf("  phase (point inside f: %d): stop %s, rbx %" PRIu64 ", compiled %" PRIu64 ", loaded %" PRIu64 "\n", InsidePoint, StopName(Stop.reason),
         S.gpr[RBX], C.blocks_compiled, C.blocks_loaded);
  const uint64_t ExpectedRbx = InsidePoint ? 1000ull * (7 + 3 + 4) : 1000ull * (37 + 3 + 4);
  /* The host call at CACHE_HOLE gets rdi 3, rsi 4 too (left by the guest): +7 a round. */
  int Bad = Stop.reason != FEXMAC_STOP_HALT || S.gpr[RBX] != ExpectedRbx;
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
  /* exit code: bit 0 wrong result; the counters in the rest */
  return Bad | (C.blocks_loaded > 0 ? 2 : 0) | (C.blocks_compiled > 0 ? 4 : 0);
}

static int Phase(const char* Dir, int InsidePoint) {
  fflush(stdout);
  const pid_t Child = fork();
  if (Child == 0) {
    _exit(RunCachePhase(Dir, InsidePoint));
  }
  int Status = 0;
  waitpid(Child, &Status, 0);
  return WIFEXITED(Status) ? WEXITSTATUS(Status) : 200;
}

static void TestCache(void) {
  char Dir[160];
  MakeTestTempDir(Dir, sizeof(Dir), "hostcall-cache");
  int R = Phase(Dir, 0);
  Check((R & 1) == 0 && (R & 4), "first process: right result, translations compiled (%d)", R);
  R = Phase(Dir, 0);
  Check((R & 1) == 0 && (R & 2), "second process: right result with translations loaded from the cache, host calls still made (%d)", R);
  R = Phase(Dir, 1);
  Check((R & 1) == 0, "third process: a point registered inside cached code is honoured (the cached block is not used) (%d)", R);
  R = Phase(Dir, 1);
  Check((R & 1) == 0 && (R & 2), "fourth: with the point registered, translations made that way are cached and loaded (%d)", R);
  R = Phase(Dir, 0);
  Check((R & 1) == 0, "fifth: without it again, blocks that end at the address run its guest code (%d)", R);
}

/* ---- Self-modifying code around a host call ---- */

static uint8_t* SmcTarget;
static fexmac_context* SmcContext;
static fexmac_host_call_action PatchingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  /* Rewrite the instruction right after the call: mov eax, imm32 with a new value. */
  const uint64_t At = (uint64_t)(uintptr_t)SmcTarget;
  fexmac_memory_write_begin_ex(SmcContext, At & ~0xFFFull, 0x1000, FEXMAC_WRITE_FORCE, NULL);
  const uint32_t New = 0x2222;
  memcpy(SmcTarget + 1, &New, 4);
  fexmac_memory_write_end(SmcContext, At & ~0xFFFull, 0x1000);
  Call->rax = 0;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestSmc(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  SmcContext = CreateContext(NULL, NULL);
  RegisterMem(SmcContext, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
  fexmac_host_call_add(SmcContext, P, PatchingHost, NULL);
  struct Asm A = {M.Code, 0};
  /* f: call P; mov eax, 0x1111; ret.  main: call f twice. */
  const uint64_t F = Here(&A);
  SubRsp(&A, 8);
  CallTo(&A, P);
  SmcTarget = M.Code + A.At;
  Bytes(&A, "b8 11 11 00 00");
  AddRsp(&A, 8);
  Ret(&A);
  const uint64_t Main = Here(&A);
  CallTo(&A, F);
  MovReg(&A, RBX, RAX);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(SmcContext, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, Main, M.StackTop);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RBX] == 0x2222,
        "the host function rewrote the instruction after the call; the guest returns into the new code (rbx %#" PRIx64 ")", GetState(Thread).gpr[RBX]);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(SmcContext);
}

/* ---- Ordering deferred, and creating threads from a host function ---- */

static fexmac_host_call_action SpawningHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)UserData;
  fexmac_context* Context = fexmac_thread_context(Thread);
  fexmac_thread* Other = NULL;
  const fexmac_result A = fexmac_thread_create(Context, &Other);
  const fexmac_result B = fexmac_context_mark_memory_shared(Context);
  Call->rax = (A == FEXMAC_OK && B == FEXMAC_OK && !fexmac_context_ordering_deferred(Context)) ? 1 : 0;
  printf("  create %s, mark shared %s, deferred %d\n", fexmac_result_string(A), fexmac_result_string(B), fexmac_context_ordering_deferred(Context));
  fexmac_thread_destroy(Other);
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestOrderingDeferred(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  const fexmac_option Options[] = {{"TSOENABLED", "1"}, {"TSODEFERRED", "1"}};
  Writable(&M);
  fexmac_context* Context = CreateContextWithOptions(Options, 2, NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
  fexmac_host_call_add(Context, P, SpawningHost, NULL);
  struct Asm A = {M.Code, 0};
  CallTo(&A, P);
  MovReg(&A, RBX, RAX);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  Check(fexmac_context_ordering_deferred(Context) == 1, "ordering deferred at the start");
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RBX] == 1,
        "a host function creates a thread and declares memory shared without waiting for itself; ordering is on afterwards");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- 0F 3F (the core's private thunk opcode) is #UD ---- */

static void TestThunkOpcode(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  struct Asm A = {M.Code, 0};
  Bytes(&A, "0f 3f");
  for (int i = 0; i < 32; ++i) {
    B(&A, (uint8_t)i);
  }
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.signal == SIGILL && Stop.trap_number == 6 && Stop.instruction_address == (uint64_t)(uintptr_t)M.Code,
        "0F 3F raises #UD, as on x86 (%s, signal %d, trap %u)", StopName(Stop.reason), Stop.signal, Stop.trap_number);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- Refusals ---- */

static fexmac_thread* OtherThread;
static fexmac_result RefusalRun, RefusalCall, RefusalAbandon;
static fexmac_host_call_action RefusingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Call;
  (void)UserData;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  RefusalRun = fexmac_thread_run(Thread, &Stop);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = 0x1000;
  RefusalCall = fexmac_thread_call(OtherThread, &C, &Stop);
  RefusalAbandon = fexmac_thread_call_abandon(Thread);
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestRefusals(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
  fexmac_host_call_add(Context, P, RefusingHost, NULL);
  struct Asm A = {M.Code, 0};
  CallTo(&A, P);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_thread_create(Context, &OtherThread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(Stop.reason == FEXMAC_STOP_HALT, "ran");
  CheckResult(RefusalRun, FEXMAC_ERROR_BUSY, "a host function running its own thread with no pending call");
  CheckResult(RefusalCall, FEXMAC_ERROR_BUSY, "a host function calling into another thread");
  CheckResult(RefusalAbandon, FEXMAC_ERROR_INVALID_ARGUMENT, "abandoning when the host function made no call");
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.struct_size = 3;
  fexmac_stop S2;
  fexmac_stop_init(&S2);
  CheckResult(fexmac_thread_call(Thread, &C, &S2), FEXMAC_ERROR_INVALID_ARGUMENT, "a call record with a wrong size");
  fexmac_thread_destroy(OtherThread);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- The registry's read path (round 5) ---- */

static fexmac_host_call_action IndexCountHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  __atomic_fetch_add((uint32_t*)UserData + Call->index, 1, __ATOMIC_RELAXED);
  return FEXMAC_HOST_CALL_RETURN;
}

struct RunArgs {
  fexmac_thread* Thread;
  uint64_t Start, StackTop;
  fexmac_stop Stop;
};
static void* RunArgsMain(void* Arg) {
  struct RunArgs* R = Arg;
  R->Stop = RunFrom(R->Thread, R->Start, R->StackTop);
  return NULL;
}

/* fault-after-iretq: an iretq (which saves an undo record: rsp and flags from before it,
 * for a fault in its stack reads) that succeeds, then a page fault in a later block, in an
 * instruction with no undo record of its own: the state at that fault must be the real
 * one (rsp and flags as iretq left them). The record used to be cleared by code emitted
 * after iretq's block exit, which never runs (and which an assertion build rejects: "Didn't
 * have a block exit IR op as its last instruction"), so the stale record replaced rsp and
 * the flags at the next fault. Round 5 (the second review's assertion build). */
static void TestFaultAfterIretq(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  Bytes(&A, "48 cf"); /* iretq */
  A.At = 0x100;
  const uint64_t Next = Here(&A);
  Bytes(&A, "48 8b 03"); /* mov rax, [rbx]: rbx points to inaccessible memory */
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  CheckResult(fexmac_thread_create(Context, &Thread), FEXMAC_OK, "thread");
  fexmac_x86_state S = GetState(Thread);
  const uint64_t Frame = M.StackTop - 0x200;
  const uint64_t NewRsp = M.StackTop - 0x80;
  uint64_t* F = (uint64_t*)(uintptr_t)Frame;
  F[0] = Next;
  F[1] = S.cs;
  F[2] = 0x247; /* CF, PF, ZF, IF: different from the flags before the iretq */
  F[3] = NewRsp;
  F[4] = S.ss;
  S.rip = Start;
  S.gpr[RSP] = Frame;
  S.gpr[RBX] = (uint64_t)(uintptr_t)M.Hole;
  S.rflags = 0x202;
  SetState(Thread, &S);
  const fexmac_stop Stop = Run(Thread);
  const fexmac_x86_state After = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && After.rip == Next, "a fault at the load: stop %s, rip 0x%" PRIx64 " (0x%" PRIx64 " wanted)",
        StopName(Stop.reason), After.rip, Next);
  Check(After.gpr[RSP] == NewRsp, "rsp at the fault 0x%" PRIx64 ", iretq's 0x%" PRIx64 " wanted (0x%" PRIx64 ": from before the iretq)",
        After.gpr[RSP], NewRsp, Frame);
  Check((After.rflags & 0xC5) == 0x45, "flags at the fault 0x%" PRIx64 ": CF, PF, ZF as iretq set them wanted", After.rflags);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- The undo record across transfers (round 5; adopted from the undo-fix review, reviewer C,
 * review-r5-undo/notes/reviewer_tests.c.inc, unchanged apart from this line) ----
 * A record-setting instruction that leaves its block and whose next stop is a FETCH fault
 * (the target is not mapped), then the embedder sets a new state and runs code whose load
 * faults: rsp and the flags at each stop must be the real ones. Option sets: the four
 * instruction-test modes' (MAXINST/MULTIBLOCK/TSO). */
static const fexmac_option RvOpts[4][5] = {
  {{"MAXINST", "1"}, {"MULTIBLOCK", "0"}, {"TSOENABLED", "0"}, {"VECTORTSOENABLED", "0"}, {"MEMCPYSETTSOENABLED", "0"}},
  {{"MAXINST", "500"}, {"MULTIBLOCK", "0"}, {"TSOENABLED", "0"}, {"VECTORTSOENABLED", "0"}, {"MEMCPYSETTSOENABLED", "0"}},
  {{"MAXINST", "500"}, {"MULTIBLOCK", "1"}, {"TSOENABLED", "0"}, {"VECTORTSOENABLED", "0"}, {"MEMCPYSETTSOENABLED", "0"}},
  {{"MAXINST", "500"}, {"MULTIBLOCK", "1"}, {"TSOENABLED", "1"}, {"VECTORTSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"}},
};
/* Kind 0: 32-bit far call to 0x1000; 1: 64-bit far call (FEX reads m16:32 for it too);
 * 2: iretq to the unmapped hole. */
static void RvXferThenFault(int Kind) {
  fexmac_install_fault_handlers();
  for (int Mode = 0; Mode < 4; ++Mode) {
    struct Mem M = MapMem();
    Writable(&M);
    fexmac_context* Context = CreateContextWithOptions(RvOpts[Mode], 5, NULL, NULL);
    RegisterMem(Context, &M);
    struct Asm A = {M.Code, 0};
    const uint64_t Start = Here(&A);
    fexmac_thread* Thread = NULL;
    CheckResult(fexmac_thread_create(Context, &Thread), FEXMAC_OK, "thread");
    fexmac_x86_state S = GetState(Thread);
    const uint64_t Rsp0 = M.StackTop - 0x200;
    uint64_t WantRsp = 0, WantRip = 0;
    if (Kind == 0 || Kind == 1) {
      if (Kind == 1) Bytes(&A, "48");
      Bytes(&A, "ff 1f"); /* call far [rdi] */
      uint32_t Off = 0x1000;
      uint16_t Sel = (uint16_t)S.cs;
      memcpy(M.Data, &Off, 4);
      memcpy(M.Data + 4, &Sel, 2);
      WantRsp = Rsp0 - (Kind == 1 ? 16 : 8);
      WantRip = 0x1000;
      S.gpr[RDI] = (uint64_t)(uintptr_t)M.Data;
      S.gpr[RSP] = Rsp0;
    } else {
      Bytes(&A, "48 cf");
      uint64_t* F = (uint64_t*)(uintptr_t)Rsp0;
      F[0] = (uint64_t)(uintptr_t)M.Hole;
      F[1] = S.cs;
      F[2] = 0x247;
      F[3] = M.StackTop - 0x80;
      F[4] = S.ss;
      WantRsp = M.StackTop - 0x80;
      WantRip = (uint64_t)(uintptr_t)M.Hole;
      S.gpr[RSP] = Rsp0;
    }
    A.At = 0x200;
    const uint64_t Second = Here(&A);
    Bytes(&A, "48 8b 03"); /* mov rax, [rbx] (rbx: the hole) */
    Hlt(&A);
    S.rip = Start;
    S.rflags = 0x202;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    fexmac_x86_state After = GetState(Thread);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && After.rip == WantRip, "mode %d kind %d: first stop %s rip 0x%" PRIx64 " (0x%" PRIx64 " wanted)",
          Mode, Kind, StopName(Stop.reason), After.rip, WantRip);
    Check(After.gpr[RSP] == WantRsp, "mode %d kind %d: rsp at the fetch fault 0x%" PRIx64 " (0x%" PRIx64 " wanted; 0x%" PRIx64 " before)", Mode,
          Kind, After.gpr[RSP], WantRsp, Rsp0);
    if (Kind == 2) {
      Check((After.rflags & 0xC5) == 0x45, "mode %d kind %d: flags at the fetch fault 0x%" PRIx64, Mode, Kind, After.rflags);
    }
    /* The embedder now runs other code: a fault in an instruction without a record. */
    fexmac_x86_state T = After;
    T.rip = Second;
    T.gpr[RSP] = M.StackTop - 0x400;
    T.gpr[RBX] = (uint64_t)(uintptr_t)M.Hole;
    T.rflags = 0x2C3; /* CF ZF SF IF */
    SetState(Thread, &T);
    Stop = Run(Thread);
    After = GetState(Thread);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && After.rip == Second, "mode %d kind %d: second stop %s rip 0x%" PRIx64, Mode, Kind,
          StopName(Stop.reason), After.rip);
    Check(After.gpr[RSP] == M.StackTop - 0x400, "mode %d kind %d: rsp at the second fault 0x%" PRIx64 " (0x%" PRIx64 " wanted)", Mode, Kind,
          After.gpr[RSP], M.StackTop - 0x400);
    Check((After.rflags & 0xC5) == 0xC1, "mode %d kind %d: flags at the second fault 0x%" PRIx64 " (0x2c3 set)", Mode, Kind, After.rflags);
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}
static void TestRvCallf32Xfer(void) { RvXferThenFault(0); }
static void TestRvCallf64Xfer(void) { RvXferThenFault(1); }
static void TestRvIretqXfer(void) { RvXferThenFault(2); }

/* iretq, then (same option sets) a fault in the next block; and enter 16,1 followed in the
 * SAME block by a faulting plain store. */
static void TestRvSameBlockAndNext(void) {
  fexmac_install_fault_handlers();
  for (int Mode = 0; Mode < 4; ++Mode) {
    for (int Which = 0; Which < 2; ++Which) {
      struct Mem M = MapMem();
      Writable(&M);
      fexmac_context* Context = CreateContextWithOptions(RvOpts[Mode], 5, NULL, NULL);
      RegisterMem(Context, &M);
      struct Asm A = {M.Code, 0};
      const uint64_t Start = Here(&A);
      fexmac_thread* Thread = NULL;
      CheckResult(fexmac_thread_create(Context, &Thread), FEXMAC_OK, "thread");
      fexmac_x86_state S = GetState(Thread);
      const uint64_t Rsp0 = M.StackTop - 0x200;
      uint64_t WantRsp, WantRbp = 0, FaultRip;
      if (Which == 0) {
        Bytes(&A, "c8 10 00 01"); /* enter 16, 1 */
        FaultRip = Here(&A);
        Bytes(&A, "48 89 03");    /* mov [rbx], rax: rbx the hole */
        Hlt(&A);
        WantRsp = Rsp0 - 16 - 16;
        WantRbp = Rsp0 - 8;
        S.gpr[RBP] = (uint64_t)(uintptr_t)M.Data + 0x100;
      } else {
        Bytes(&A, "48 cf");
        A.At = 0x100;
        FaultRip = Here(&A);
        Bytes(&A, "48 89 03");
        Hlt(&A);
        uint64_t* F = (uint64_t*)(uintptr_t)Rsp0;
        F[0] = FaultRip;
        F[1] = S.cs;
        F[2] = 0x247;
        F[3] = M.StackTop - 0x80;
        F[4] = S.ss;
        WantRsp = M.StackTop - 0x80;
      }
      S.rip = Start;
      S.gpr[RSP] = Rsp0;
      S.gpr[RBX] = (uint64_t)(uintptr_t)M.Hole;
      S.rflags = 0x202;
      SetState(Thread, &S);
      const fexmac_stop Stop = Run(Thread);
      const fexmac_x86_state After = GetState(Thread);
      Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && After.rip == FaultRip, "mode %d %s: stop %s rip 0x%" PRIx64, Mode, Which ? "iretq" : "enter",
            StopName(Stop.reason), After.rip);
      Check(After.gpr[RSP] == WantRsp, "mode %d %s: rsp 0x%" PRIx64 " (0x%" PRIx64 " wanted, 0x%" PRIx64 " before)", Mode, Which ? "iretq" : "enter",
            After.gpr[RSP], WantRsp, Rsp0);
      if (Which == 0) {
        Check(After.gpr[RBP] == WantRbp, "mode %d enter: rbp 0x%" PRIx64 " (0x%" PRIx64 " wanted)", Mode, After.gpr[RBP], WantRbp);
      } else {
        Check((After.rflags & 0xC5) == 0x45, "mode %d iretq: flags 0x%" PRIx64, Mode, After.rflags);
      }
      fexmac_thread_destroy(Thread);
      fexmac_context_destroy(Context);
    }
  }
}

/* hc-add-from-signal-handler: a signal handler that interrupts a host thread while it runs
 * guest code (not in a host function or a system call callback) and calls
 * fexmac_host_call_add or _remove gets FEXMAC_ERROR_BUSY, without taking any lock: the
 * interrupted thread may hold the locks these calls take (the round 5 review, reviewer B's
 * ctx-signal probe, hung), as fexmac_context_mark_memory_shared already refuses. */
static fexmac_context* SigContext;
static uint64_t SigPoint;
static volatile fexmac_result SigAdd = (fexmac_result)-1, SigRemove = (fexmac_result)-1;
static volatile int SigHandled;
static void AddFromSignal(int Signal) {
  (void)Signal;
  uint32_t Dummy = 0;
  (void)Dummy;
  SigAdd = fexmac_host_call_add(SigContext, SigPoint, IndexCountHost, NULL);
  SigRemove = fexmac_host_call_remove(SigContext, SigPoint);
  __atomic_store_n(&SigHandled, 1, __ATOMIC_RELEASE);
}
static void TestAddFromSignalHandler(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  SigContext = CreateContext(NULL, NULL);
  RegisterMem(SigContext, &M);
  SigPoint = (uint64_t)(uintptr_t)M.Hole + 0x40;
  /* A loop that never ends by itself: inc rax; jmp back. */
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  Bytes(&A, "48 ff c0");
  JmpTo(&A, Start);
  struct RunArgs R = {NULL, Start, M.StackTop, {0}};
  CheckResult(fexmac_thread_create(SigContext, &R.Thread), FEXMAC_OK, "thread");
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_handler = AddFromSignal;
  sigaction(SIGUSR1, &Act, NULL);
  pthread_t T;
  pthread_create(&T, NULL, RunArgsMain, &R);
  usleep(100000);
  pthread_kill(T, SIGUSR1);
  for (int i = 0; i < 1000 && !__atomic_load_n(&SigHandled, __ATOMIC_ACQUIRE); ++i) {
    usleep(10000);
  }
  Check(SigHandled, "the handler returned (within 10 s)");
  if (!SigHandled) {
    fflush(stdout);
    _exit(1);
  }
  Check(SigAdd == FEXMAC_ERROR_BUSY && SigRemove == FEXMAC_ERROR_BUSY, "from the signal handler: add %d, remove %d (FEXMAC_ERROR_BUSY = %d wanted)",
        (int)SigAdd, (int)SigRemove, (int)FEXMAC_ERROR_BUSY);
  fexmac_thread_request_stop(R.Thread);
  pthread_join(T, NULL);
  Check(R.Stop.reason == FEXMAC_STOP_REQUESTED, "the thread stopped on request: %s", StopName(R.Stop.reason));
  signal(SIGUSR1, SIG_DFL);
  fexmac_thread_destroy(R.Thread);
  fexmac_context_destroy(SigContext);
}

/* hc-registry-shared-page: two points on one guest page; removing the first must leave the
 * second a point for translations made afterwards (the registry's page filter counts the
 * registrations of each page, it does not forget a page while one is left). The second
 * point is reached for the first time only after the removal, so its translation asks the
 * registry then. */
static void TestRegistrySharedPage(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P1 = (uint64_t)(uintptr_t)M.Hole + 0x100, P2 = (uint64_t)(uintptr_t)M.Hole + 0x200;
  uint32_t Counts[2] = {0, 0};
  CheckResult(fexmac_host_call_add(Context, P1, IndexCountHost, &Counts[0]), FEXMAC_OK, "add P1");
  CheckResult(fexmac_host_call_add(Context, P2, IndexCountHost, &Counts[1]), FEXMAC_OK, "add P2");
  struct Asm A = {M.Code, 0};
  const uint64_t First = Here(&A);
  CallTo(&A, P1);
  Hlt(&A);
  A.At = 0x800;
  const uint64_t Second = Here(&A);
  CallTo(&A, P2);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  CheckResult(fexmac_thread_create(Context, &Thread), FEXMAC_OK, "thread");
  fexmac_stop S = RunFrom(Thread, First, M.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT && Counts[0] == 1, "P1: stop %s, %u calls", StopName(S.reason), Counts[0]);
  CheckResult(fexmac_host_call_remove(Context, P1), FEXMAC_OK, "remove P1");
  S = RunFrom(Thread, Second, M.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT && Counts[1] == 1, "P2 after P1's removal: stop %s at 0x%" PRIx64 ", %u calls (1 wanted)",
        StopName(S.reason), S.instruction_address, Counts[1]);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* hc-registry-sites-threads: 8 guest threads, each on its own host thread, call every one of
 * 4,096 points of one range (stride 16) twice, all at once: every point's first
 * translation happens while other threads look points up (the registry's table of sites
 * grows many times meanwhile). Every call must reach the host function exactly once. */
enum { SitePoints = 4096, SiteThreads = 8, SitePasses = 2 };
struct SiteWorker {
  fexmac_context* Context;
  uint64_t Start, StackTop;
  volatile int* Go;
  fexmac_stop Stop;
};
static void* SiteWorkerMain(void* Arg) {
  struct SiteWorker* W = Arg;
  fexmac_thread* Thread = NULL;
  if (fexmac_thread_create(W->Context, &Thread) != FEXMAC_OK) {
    W->Stop.reason = FEXMAC_STOP_NONE;
    return NULL;
  }
  while (!__atomic_load_n(W->Go, __ATOMIC_ACQUIRE)) {
  }
  W->Stop = RunFrom(Thread, W->Start, W->StackTop);
  fexmac_thread_destroy(Thread);
  return NULL;
}
static void TestRegistrySitesThreads(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t Base = (uint64_t)(uintptr_t)M.Hole;
  static uint32_t Counts[SitePoints];
  memset(Counts, 0, sizeof(Counts));
  CheckResult(fexmac_host_call_add_range(Context, Base, 16, SitePoints, IndexCountHost, Counts), FEXMAC_OK, "add range");
  /* mov r12, passes; outer: mov r11, base; mov rcx, points; inner: push rcx; call r11;
   * pop rcx; add r11, 16; dec rcx; jnz inner; dec r12; jnz outer; hlt */
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  MovImm(&A, R12, SitePasses);
  const uint64_t Outer = Here(&A);
  MovImm(&A, R11, Base);
  MovImm(&A, RCX, SitePoints);
  const uint64_t Inner = Here(&A);
  Push(&A, RCX);
  Push(&A, R11);
  CallReg(&A, R11);
  Pop(&A, R11);
  Pop(&A, RCX);
  Bytes(&A, "49 83 c3 10"); /* add r11, 16 */
  LoopRcx(&A, Inner);
  Bytes(&A, "49 ff cc 0f 85"); /* dec r12; jnz outer */
  D32(&A, (uint32_t)(Outer - (Here(&A) + 4)));
  Hlt(&A);
  volatile int Go = 0;
  struct SiteWorker W[SiteThreads];
  pthread_t T[SiteThreads];
  for (int i = 0; i < SiteThreads; ++i) {
    W[i].Context = Context;
    W[i].Start = Start;
    W[i].StackTop = M.StackTop - (uint64_t)i * 0x4000;
    W[i].Go = &Go;
    fexmac_stop_init(&W[i].Stop);
    pthread_create(&T[i], NULL, SiteWorkerMain, &W[i]);
  }
  usleep(20000);
  __atomic_store_n(&Go, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < SiteThreads; ++i) {
    pthread_join(T[i], NULL);
    Check(W[i].Stop.reason == FEXMAC_STOP_HALT, "thread %d: stop %s at 0x%" PRIx64, i, StopName(W[i].Stop.reason),
          W[i].Stop.instruction_address);
  }
  int Wrong = 0;
  for (int i = 0; i < SitePoints; ++i) {
    if (Counts[i] != SiteThreads * SitePasses) {
      if (Wrong++ < 5) {
        Check(0, "point %d: %u calls, %d wanted", i, Counts[i], SiteThreads * SitePasses);
      }
    }
  }
  Check(Wrong == 0, "%d of %d points called a wrong number of times", Wrong, SitePoints);
  fexmac_context_destroy(Context);
}

#ifdef HOSTCALL_HOOKS
/* A pause, armed once, for fexmac_testing_set_registry_pause: the first thread to reach it
 * waits there until the test releases it. */
static volatile int PauseArmed, PauseReached, PauseRelease;
static void PauseOnce(void) {
  if (__atomic_exchange_n(&PauseArmed, 0, __ATOMIC_ACQ_REL)) {
    __atomic_store_n(&PauseReached, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&PauseRelease, __ATOMIC_ACQUIRE)) {
    }
  }
}
static int WaitPaused(void) {
  for (int i = 0; i < 10000 && !__atomic_load_n(&PauseReached, __ATOMIC_ACQUIRE); ++i) {
    usleep(1000);
  }
  return __atomic_load_n(&PauseReached, __ATOMIC_ACQUIRE);
}

/* hc-registry-binding-kept: a thread in a host call has read its point's binding when
 * another thread removes the point; the call must complete with that binding (it is kept
 * until the context is destroyed). The test build unmaps a freed binding, so a binding
 * freed at removal makes the call fault. */
static void TestRegistryBindingKept(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  uint32_t Calls[1] = {0};
  const uint64_t Point = (uint64_t)(uintptr_t)M.Hole + 0x40;
  CheckResult(fexmac_host_call_add(Context, Point, IndexCountHost, Calls), FEXMAC_OK, "add");
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  CallTo(&A, Point);
  Hlt(&A);
  struct RunArgs R = {NULL, Start, M.StackTop, {0}};
  CheckResult(fexmac_thread_create(Context, &R.Thread), FEXMAC_OK, "thread");
  PauseReached = PauseRelease = 0;
  PauseArmed = 1;
  fexmac_testing_set_registry_pause(0, PauseOnce);
  pthread_t T;
  pthread_create(&T, NULL, RunArgsMain, &R);
  Check(WaitPaused(), "the guest thread reached the host call");
  CheckResult(fexmac_host_call_remove(Context, Point), FEXMAC_OK, "remove while the call holds the binding");
  __atomic_store_n(&PauseRelease, 1, __ATOMIC_RELEASE);
  pthread_join(T, NULL);
  fexmac_testing_set_registry_pause(0, NULL);
  Check(R.Stop.reason == FEXMAC_STOP_HALT && Calls[0] == 1, "the call completed: stop %s, %u calls", StopName(R.Stop.reason), Calls[0]);
  fexmac_thread_destroy(R.Thread);
  fexmac_context_destroy(Context);
}

/* hc-registry-removed-while-entering: a thread has entered a point's translation, but not
 * yet read its binding, when another thread removes the point. Removal must take effect
 * for it: the host function is not called, and the thread runs what is at the address now
 * (inaccessible memory here: a fetch fault there). Round 4's mutant M17 (removal keeps the
 * binding) is caught here since round 5, when translation stopped consulting bindings. */
static void TestRegistryRemovedWhileEntering(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  uint32_t Calls[1] = {0};
  const uint64_t Point = (uint64_t)(uintptr_t)M.Hole + 0x40;
  CheckResult(fexmac_host_call_add(Context, Point, IndexCountHost, Calls), FEXMAC_OK, "add");
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  CallTo(&A, Point);
  Hlt(&A);
  struct RunArgs R = {NULL, Start, M.StackTop, {0}};
  CheckResult(fexmac_thread_create(Context, &R.Thread), FEXMAC_OK, "thread");
  PauseReached = PauseRelease = 0;
  PauseArmed = 1;
  fexmac_testing_set_registry_pause(2, PauseOnce);
  pthread_t T;
  pthread_create(&T, NULL, RunArgsMain, &R);
  Check(WaitPaused(), "the guest thread entered the point's translation");
  CheckResult(fexmac_host_call_remove(Context, Point), FEXMAC_OK, "remove");
  __atomic_store_n(&PauseRelease, 1, __ATOMIC_RELEASE);
  pthread_join(T, NULL);
  fexmac_testing_set_registry_pause(2, NULL);
  Check(Calls[0] == 0, "the removed point's host function was called %u times (0 wanted)", Calls[0]);
  Check(R.Stop.reason == FEXMAC_STOP_GUEST_FAULT && R.Stop.instruction_address == Point,
        "the thread ran what is at the address: stop %s at 0x%" PRIx64 " (a fault at 0x%" PRIx64 " wanted)", StopName(R.Stop.reason),
        R.Stop.instruction_address, Point);
  fexmac_thread_destroy(R.Thread);
  fexmac_context_destroy(Context);
}

/* hc-registry-add-out-of-memory: registrations that run out of memory in the registry (its
 * filter, a binding) are refused with FEXMAC_ERROR_OUT_OF_MEMORY and change nothing: the
 * address is not a point (reaching it runs what is there: a fetch fault), and the same
 * registration made again afterwards works. */
static void TestRegistryAddOutOfMemory(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  static uint32_t Counts[SitePoints];
  memset(Counts, 0, sizeof(Counts));
  const uint64_t Base = (uint64_t)(uintptr_t)M.Hole;
  fexmac_thread* Thread = NULL;
  CheckResult(fexmac_thread_create(Context, &Thread), FEXMAC_OK, "thread");
  struct Asm A = {M.Code, 0};
  const uint64_t CallRange = Here(&A);
  CallTo(&A, Base + 16 * 5);
  Hlt(&A);
  A.At = 0x800;
  const uint64_t CallSingle = Here(&A);
  CallTo(&A, Base + 0x8000);
  Hlt(&A);
  /* A range whose filter cannot be made (the first registration: the filter is empty). */
  fexmac_testing_fail_registry_allocations(1);
  CheckResult(fexmac_host_call_add_range(Context, Base, 16, 0x400, IndexCountHost, Counts), FEXMAC_ERROR_OUT_OF_MEMORY,
              "a range with no memory for the filter");
  fexmac_testing_fail_registry_allocations(0);
  fexmac_stop S = RunFrom(Thread, CallRange, M.StackTop);
  Check(S.reason == FEXMAC_STOP_GUEST_FAULT && S.instruction_address == Base + 16 * 5 && Counts[5] == 0,
        "the refused range is not there: stop %s at 0x%" PRIx64 ", %u calls", StopName(S.reason), S.instruction_address, Counts[5]);
  CheckResult(fexmac_host_call_add_range(Context, Base, 16, 0x400, IndexCountHost, Counts), FEXMAC_OK, "the same range again");
  S = RunFrom(Thread, CallRange, M.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT && Counts[5] == 1, "the range works: stop %s, %u calls", StopName(S.reason), Counts[5]);
  /* A single point whose binding cannot be made. */
  uint32_t One[1] = {0};
  fexmac_testing_fail_registry_allocations(1);
  CheckResult(fexmac_host_call_add(Context, Base + 0x8000, IndexCountHost, One), FEXMAC_ERROR_OUT_OF_MEMORY, "a point with no memory for its binding");
  fexmac_testing_fail_registry_allocations(0);
  S = RunFrom(Thread, CallSingle, M.StackTop);
  Check(S.reason == FEXMAC_STOP_GUEST_FAULT && One[0] == 0, "the refused point is not there: stop %s, %u calls", StopName(S.reason), One[0]);
  CheckResult(fexmac_host_call_add(Context, Base + 0x8000, IndexCountHost, One), FEXMAC_OK, "the same point again");
  S = RunFrom(Thread, CallSingle, M.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT && One[0] == 1, "the point works: stop %s, %u calls", StopName(S.reason), One[0]);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* hc-assertion-takes-no-lock: the core's checks that the code invalidation lock is held
 * (InvalidateCodeBuffersCodeRange, InvalidateThreadCachedCodeRange) evaluated try_lock() even
 * in a release build, where LOGMAN_THROW_A_FMT does nothing else: called without the lock,
 * they took it and kept it, and the next translation waited for ever (round 5 review). A
 * release build must not touch the lock in a check: after an invalidation made without the
 * lock (fexmac_testing_invalidate_without_lock), a new translation must still run. */
static void TestAssertionTakesNoLock(void) {
  if (fexmac_testing_assertions_enabled()) {
    /* There the check fires (and traps) by design: what is tested is the release build. */
    printf("  skip: an assertions-enabled build (the check fires there, as it should)\n");
    return;
  }
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  struct Asm A = {M.Code, 0};
  const uint64_t First = Here(&A);
  MovImm(&A, RAX, 1);
  Hlt(&A);
  A.At = 0x1000;
  const uint64_t Second = Here(&A);
  MovImm(&A, RAX, 2);
  Hlt(&A);
  struct RunArgs R = {NULL, First, M.StackTop, {0}};
  CheckResult(fexmac_thread_create(Context, &R.Thread), FEXMAC_OK, "thread");
  fexmac_stop S = RunFrom(R.Thread, First, M.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT, "first program: stop %s", StopName(S.reason));
  CheckResult(fexmac_testing_invalidate_without_lock(Context, (uint64_t)(uintptr_t)M.Code, 0x1000), FEXMAC_OK, "invalidate without the lock");
  R.Start = Second;
  R.Stop.reason = FEXMAC_STOP_NONE;
  pthread_t T;
  pthread_create(&T, NULL, RunArgsMain, &R);
  int Done = 0;
  for (int i = 0; i < 1000 && !Done; ++i) {
    usleep(10000);
    Done = __atomic_load_n((volatile int*)&R.Stop.reason, __ATOMIC_ACQUIRE) == FEXMAC_STOP_HALT;
  }
  Check(Done, "a new translation after the unlocked invalidation ran within 10 s (it waits for ever if a check kept the lock)");
  if (!Done) {
    fflush(stdout);
    _exit(1);
  }
  pthread_join(T, NULL);
  fexmac_thread_destroy(R.Thread);
  fexmac_context_destroy(Context);
}

/* hc-registry-removal-clears-filter: after the only point on a page is removed, the page
 * leaves the filter: translating a call to that address makes no exact registry search
 * (the review's mutant A8, removal that leaves a single point's page in the filter, is
 * harmless for correctness, since the filter only over-approximates, but makes every
 * instruction on that page pay an exact search for ever). */
static void TestRegistryRemovalClearsFilter(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  uint32_t Calls[1] = {0};
  const uint64_t Point = (uint64_t)(uintptr_t)M.Hole + 0x40;
  CheckResult(fexmac_host_call_add(Context, Point, IndexCountHost, Calls), FEXMAC_OK, "add");
  /* Another registration elsewhere keeps the registry non-empty (so the filter is asked). */
  CheckResult(fexmac_host_call_add(Context, (uint64_t)(uintptr_t)M.Hole + 0x8000, IndexCountHost, Calls), FEXMAC_OK, "add another");
  CheckResult(fexmac_host_call_remove(Context, Point), FEXMAC_OK, "remove");
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  CallTo(&A, Point);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  CheckResult(fexmac_thread_create(Context, &Thread), FEXMAC_OK, "thread");
  uint64_t Exact0, Exact1;
  fexmac_testing_host_call_registry_counts(NULL, &Exact0);
  fexmac_stop S = RunFrom(Thread, Start, M.StackTop);
  fexmac_testing_host_call_registry_counts(NULL, &Exact1);
  Check(S.reason == FEXMAC_STOP_GUEST_FAULT && Calls[0] == 0, "the removed point is ordinary memory: stop %s, %u calls", StopName(S.reason), Calls[0]);
  Check(Exact1 - Exact0 == 0, "translating a call to the removed point's page made %" PRIu64 " exact searches (0 wanted: the page is still in the filter)",
        Exact1 - Exact0);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* hc-registry-old-table-kept: a thread searching the table of sites without a lock has
 * read the table when another thread makes 200 sites (the table is replaced by larger
 * copies three times); its search must go on in valid memory and the point must still be
 * reached. The test build unmaps a freed table, so a replaced table freed at once makes the
 * search fault. */
static void TestRegistryOldTableKept(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t Base = (uint64_t)(uintptr_t)M.Hole;
  static uint32_t Counts[SitePoints];
  memset(Counts, 0, sizeof(Counts));
  CheckResult(fexmac_host_call_add_range(Context, Base, 16, SitePoints, IndexCountHost, Counts), FEXMAC_OK, "add range");
  /* Program at Code+0: call points [rcx_first, rcx_first + n) given in r11 (first) and rcx
   * (count): push rcx; push r11; call r11; pop r11; pop rcx; add r11, 16; loop; hlt. */
  struct Asm A = {M.Code, 0};
  const uint64_t Loop = Here(&A);
  const uint64_t Inner = Here(&A);
  Push(&A, RCX);
  Push(&A, R11);
  CallReg(&A, R11);
  Pop(&A, R11);
  Pop(&A, RCX);
  Bytes(&A, "49 83 c3 10");
  LoopRcx(&A, Inner);
  Hlt(&A);
  fexmac_thread *TA = NULL, *TB = NULL;
  CheckResult(fexmac_thread_create(Context, &TA), FEXMAC_OK, "thread A");
  CheckResult(fexmac_thread_create(Context, &TB), FEXMAC_OK, "thread B");
  /* A makes 10 sites (the first table exists). */
  fexmac_x86_state S = GetState(TA);
  S.gpr[R11] = Base;
  S.gpr[RCX] = 10;
  SetState(TA, &S);
  fexmac_stop St = RunFrom(TA, Loop, M.StackTop);
  Check(St.reason == FEXMAC_STOP_HALT, "A's first 10 points: stop %s", StopName(St.reason));
  /* A goes on to point 10 and pauses in its first lock-free search there. */
  S = GetState(TA);
  S.gpr[R11] = Base + 16 * 10;
  S.gpr[RCX] = 1;
  SetState(TA, &S);
  struct RunArgs RA = {TA, Loop, M.StackTop, {0}};
  PauseReached = PauseRelease = 0;
  PauseArmed = 1;
  fexmac_testing_set_registry_pause(1, PauseOnce);
  pthread_t T;
  pthread_create(&T, NULL, RunArgsMain, &RA);
  Check(WaitPaused(), "thread A paused in a site search");
  /* Meanwhile B makes 200 sites. */
  S = GetState(TB);
  S.gpr[R11] = Base + 16 * 100;
  S.gpr[RCX] = 200;
  SetState(TB, &S);
  St = RunFrom(TB, Loop, M.StackTop - 0x8000);
  Check(St.reason == FEXMAC_STOP_HALT, "B's 200 points: stop %s", StopName(St.reason));
  __atomic_store_n(&PauseRelease, 1, __ATOMIC_RELEASE);
  pthread_join(T, NULL);
  fexmac_testing_set_registry_pause(1, NULL);
  Check(RA.Stop.reason == FEXMAC_STOP_HALT && Counts[10] == 1, "A after the tables were replaced: stop %s, point 10 called %u times",
        StopName(RA.Stop.reason), Counts[10]);
  int Wrong = 0;
  for (int i = 0; i < 300; ++i) {
    Wrong += Counts[i] != ((i < 11 || (i >= 100 && i < 300)) ? 1u : 0u);
  }
  Check(Wrong == 0, "%d points called a wrong number of times", Wrong);
  fexmac_thread_destroy(TA);
  fexmac_thread_destroy(TB);
  fexmac_context_destroy(Context);
}
#endif

#ifdef HOSTCALL_HOOKS
/* hc-undo-record-cleared-on-entry: an undo record left set in the thread's state (as before
 * round 5's fix a far call or iretq left one) must not reach the next fault, whether the
 * embedder sets a new state first or just runs again: fexmac_thread_set_state and a run's
 * entry clear it (defence in depth; the undo-fix review, L1). */
static void UndoPlantedCase(int WithSetState) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  Bytes(&A, "48 8b 03"); /* mov rax, [rbx]: rbx inaccessible */
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  CheckResult(fexmac_thread_create(Context, &Thread), FEXMAC_OK, "thread");
  fexmac_x86_state S = GetState(Thread);
  S.rip = Start;
  S.gpr[RSP] = M.StackTop - 0x80;
  S.gpr[RBX] = (uint64_t)(uintptr_t)M.Hole;
  if (!WithSetState) {
    SetState(Thread, &S);
  }
  fexmac_testing_plant_undo_record(Thread, 0x1234560);
  if (WithSetState) {
    SetState(Thread, &S);
  }
  const fexmac_stop Stop = Run(Thread);
  const fexmac_x86_state After = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && After.gpr[RSP] == M.StackTop - 0x80,
        "%s: stop %s, rsp at the fault 0x%" PRIx64 " (0x%" PRIx64 " wanted; 0x1234560 is the planted record)",
        WithSetState ? "record planted, then set_state" : "record planted after set_state, then run", StopName(Stop.reason), After.gpr[RSP],
        M.StackTop - 0x80);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestUndoRecordClearedOnEntry(void) {
  UndoPlantedCase(1);
  UndoPlantedCase(0);
}
#endif

#ifdef HOSTCALL_HOOKS
/* hc-registry-no-read-lock: with a point registered (on a page of its own), translating
 * 600 blocks of ordinary code on other pages makes no registry lock acquisition and no
 * exact search: the decoder asks about every instruction, and each answer must come from
 * the registry's lock-free filter (round 5, 1c: the lock serialised translation across
 * threads). The point itself still works. */
static void TestRegistryNoReadLock(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  uint32_t Calls = 0;
  const uint64_t Point = (uint64_t)(uintptr_t)M.Hole + 0x40;
  CheckResult(fexmac_host_call_add(Context, Point, IndexCountHost, &Calls), FEXMAC_OK, "add");
  /* 600 blocks of four `add rax, 1` and a `jmp` to the next, then hlt. */
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  MovImm(&A, RAX, 0);
  for (int b = 0; b < 600; ++b) {
    for (int i = 0; i < 4; ++i) {
      Bytes(&A, "48 83 c0 01");
    }
    JmpTo(&A, Here(&A) + 5);
  }
  Hlt(&A);
  const uint64_t Calling = Here(&A);
  CallTo(&A, Point);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  CheckResult(fexmac_thread_create(Context, &Thread), FEXMAC_OK, "thread");
  uint64_t Locks0, Exact0, Locks1, Exact1;
  fexmac_testing_host_call_registry_counts(&Locks0, &Exact0);
  fexmac_stop S = RunFrom(Thread, Start, M.StackTop);
  fexmac_testing_host_call_registry_counts(&Locks1, &Exact1);
  const fexmac_x86_state St = GetState(Thread);
  Check(S.reason == FEXMAC_STOP_HALT && St.gpr[RAX] == 2400, "ordinary code: stop %s, rax %" PRIu64, StopName(S.reason), St.gpr[RAX]);
  Check(Locks1 - Locks0 == 0, "translating 600 blocks of ordinary code took the registry's lock %" PRIu64 " times (0 wanted)",
        Locks1 - Locks0);
  Check(Exact1 - Exact0 == 0, "translating 600 blocks of ordinary code made %" PRIu64 " exact registry searches (0 wanted)",
        Exact1 - Exact0);
  S = RunFrom(Thread, Calling, M.StackTop);
  Check(S.reason == FEXMAC_STOP_HALT && Calls == 1, "the point: stop %s, %u calls", StopName(S.reason), Calls);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
#endif

#ifdef HOSTCALL_HOOKS
/* ---- The call/return stack after nested calls (test-only build) ---- */

struct CallRetRecord {
  struct Nest* N;
  uint64_t Before, After;
  fexmac_thread* Thread;
};
static fexmac_host_call_action CallRetHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct CallRetRecord* R = UserData;
  R->Before = fexmac_testing_callret_sp(Thread);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = R->N->Recurse; /* a guest function making a leaf call */
  C.args[0] = 0;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  R->After = fexmac_testing_callret_sp(Thread);
  Call->rax = 5;
  return FEXMAC_HOST_CALL_RETURN;
}


/* A nested call that makes translation move to a new code buffer: the outer translated
 * code it returns to is in the old one, which must stay (and stay known to the fault
 * handler: the guest faults right after the return). */
static fexmac_host_call_action BufferFillingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  struct Nest* N = UserData;
  uint64_t Used = 0, Usable = 0;
  fexmac_testing_code_buffer_use(Thread, &Used, &Usable);
  fexmac_testing_set_code_buffer_used(Thread, (Usable - 16) & ~15ull);
  const uint64_t Guard = fexmac_testing_code_buffer_guard(Thread);
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = N->Comparator;
  C.args[0] = 50;
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_call(Thread, &C, &Stop);
  if (Stop.reason != FEXMAC_STOP_RETURNED || fexmac_testing_code_buffer_guard(Thread) == Guard) {
    ++N->Problems;
  }
  Call->rax = C.rax;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestNestCodeBufferSwitch(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  struct Nest N;
  memset(&N, 0, sizeof(N));
  N.Hole = (uint64_t)(uintptr_t)M.Hole;
  Writable(&M);
  N.Context = CreateContext(NULL, NULL);
  RegisterMem(N.Context, &M);
  const uint64_t P = N.Hole + 0x100, Leaf = N.Hole + 0x110;
  fexmac_host_call_add(N.Context, P, BufferFillingHost, &N);
  fexmac_host_call_add(N.Context, Leaf, LeafHost, &N);
  struct Asm A = {M.Code, 0x1000};
  WriteNestGuests(&A, &N, Leaf, Leaf);
  A.At = 0;
  CallTo(&A, P);
  MovReg(&A, RBX, RAX);
  MovImm(&A, RCX, N.Hole);
  const uint64_t Load = Here(&A);
  Bytes(&A, "48 8b 01"); /* mov rax, [rcx] */
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(N.Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(N.Problems == 0, "the nested call returned and translation moved to a new code buffer meanwhile");
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == Load && GetState(Thread).gpr[RBX] == 50,
        "back in the outer translated code (old buffer), a guest fault is still exact (%s at %#" PRIx64 ")", StopName(Stop.reason),
        Stop.instruction_address);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(N.Context);
}


/* STOP pops the call/return stack's entry only when it is this call's: after a `call`
 * the entry goes; after a hand-pushed return address and a `jmp`, the caller's entry stays. */
static uint64_t StopSp;
static fexmac_host_call_action StopRecordHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)UserData;
  StopSp = fexmac_testing_callret_sp(Thread);
  Call->rax = 1;
  return FEXMAC_HOST_CALL_STOP;
}
static void TestStopCallRet(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
  fexmac_host_call_add(Context, P, StopRecordHost, NULL);
  struct Asm A = {M.Code, 0};
  /* outer: call f; hlt.  f: call P (popped) ; then push ret; jmp P (kept); ret */
  CallTo(&A, (uint64_t)(uintptr_t)M.Code + 0x100);
  Hlt(&A);
  A.At = 0x100;
  CallTo(&A, P);
  const size_t LeaAt = A.At;
  Bytes(&A, "4c 8d 15");
  D32(&A, 0);
  Push(&A, R10);
  JmpTo(&A, P);
  const uint32_t Disp = (uint32_t)(Here(&A) - ((uint64_t)(uintptr_t)M.Code + LeaAt + 7));
  memcpy(M.Code + LeaAt + 3, &Disp, 4);
  Ret(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  const uint64_t AfterFirst = fexmac_testing_callret_sp(Thread);
  Check(Stop.reason == FEXMAC_STOP_HOST_CALL && AfterFirst == StopSp + 16, "after a call: the entry is popped (%#" PRIx64 " -> %#" PRIx64 ")", StopSp,
        AfterFirst);
  Stop = Run(Thread);
  const uint64_t AfterSecond = fexmac_testing_callret_sp(Thread);
  Check(Stop.reason == FEXMAC_STOP_HOST_CALL && AfterSecond == StopSp, "after a jmp with a hand-pushed return: the caller's entry stays (%#" PRIx64
        " -> %#" PRIx64 ")", StopSp, AfterSecond);
  Stop = Run(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT, "and f's own return still works (%s)", StopName(Stop.reason));
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}


/* The barriers at the boundary while ordering is emulated (fexmac.h, "Order of effects"):
 * none without TSO, two per host call with it, and once TSODEFERRED switches it on. */
static void BarrierCase(const fexmac_option* Options, size_t Count, int Expect, int Switch, const char* Name) {
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContextWithOptions(Options, Count, NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x100;
  fexmac_host_call_add(Context, P, AddHost, NULL);
  struct Asm A = {M.Code, 0};
  MovImm(&A, RCX, 1000);
  const uint64_t Top = Here(&A);
  Push(&A, RCX);
  CallTo(&A, P);
  Pop(&A, RCX);
  LoopRcx(&A, Top);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  if (Switch) {
    fexmac_context_mark_memory_shared(Context);
  }
  uint64_t H0, G0, H1, G1;
  fexmac_testing_boundary_barriers(&H0, &G0);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  fexmac_testing_boundary_barriers(&H1, &G1);
  const uint64_t DH = H1 - H0, DG = G1 - G0;
  /* 1000 host calls each way, plus the run's own entry and exit. */
  Check(Stop.reason == FEXMAC_STOP_HALT && (Expect ? DH == 1001 && DG == 1001 : DH == 0 && DG == 0),
        "%s: %" PRIu64 " barriers into host code, %" PRIu64 " into guest code for 1000 host calls", Name, DH, DG);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestBoundaryBarriers(void) {
  fexmac_install_fault_handlers();
  const fexmac_option Off[] = {{"TSOENABLED", "0"}};
  BarrierCase(Off, 1, 0, 0, "TSOENABLED=0");
  BarrierCase(NULL, 0, 1, 0, "the defaults (scalar ordering)");
  const fexmac_option Tso[] = {{"TSOENABLED", "1"}};
  BarrierCase(Tso, 1, 1, 0, "TSOENABLED");
  const fexmac_option Deferred[] = {{"TSOENABLED", "1"}, {"TSODEFERRED", "1"}};
  BarrierCase(Deferred, 2, 0, 0, "TSODEFERRED, single-threaded (ordering not yet on)");
  BarrierCase(Deferred, 2, 1, 1, "TSODEFERRED after the switch");
}


static void TestCallRetAfterNesting(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  struct Nest N;
  memset(&N, 0, sizeof(N));
  N.Hole = (uint64_t)(uintptr_t)M.Hole;
  Writable(&M);
  N.Context = CreateContext(NULL, NULL);
  RegisterMem(N.Context, &M);
  struct CallRetRecord R = {&N, 0, 0, NULL};
  const uint64_t P = N.Hole + 0x100, Leaf = N.Hole + 0x110;
  fexmac_host_call_add(N.Context, P, CallRetHost, &R);
  fexmac_host_call_add(N.Context, Leaf, RecurseHost, &N);
  struct Asm A = {M.Code, 0x1000};
  WriteNestGuests(&A, &N, Leaf, Leaf);
  A.At = 0;
  CallTo(&A, P);
  Hlt(&A);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(N.Context, &Thread);
  const fexmac_stop Stop = RunFrom(Thread, (uint64_t)(uintptr_t)M.Code, M.StackTop);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 5, "ran");
  Check(R.Before != 0 && R.Before == R.After, "the call/return stack pointer is the same after a nested call as before it (%#" PRIx64 " / %#" PRIx64 ")",
        R.Before, R.After);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(N.Context);
}
#endif

static const struct Subtest Subtests[] = {
  {"hc-abi", TestAbi, 0, NULL, NULL, 0},
  {"hc-loops-options", TestLoops, 0, NULL, NULL, 0},
  {"hc-register-translated", TestRegisterTranslated, 0, NULL, NULL, 0},
  {"hc-registry-shared-page", TestRegistrySharedPage, 0, NULL, NULL, 0},
  {"hc-add-from-signal-handler", TestAddFromSignalHandler, 0, NULL, NULL, 0},
  {"fault-after-iretq", TestFaultAfterIretq, 0, NULL, NULL, 0},
  {"rv-callf32-xfer-then-fault", TestRvCallf32Xfer, 0, NULL, NULL, 0},
  {"rv-callf64-xfer-then-fault", TestRvCallf64Xfer, 0, NULL, NULL, 0},
  {"rv-iretq-xfer-then-fault", TestRvIretqXfer, 0, NULL, NULL, 0},
  {"rv-same-block-and-next", TestRvSameBlockAndNext, 0, NULL, NULL, 0},
  {"hc-registry-sites-threads", TestRegistrySitesThreads, 0, NULL, NULL, 0},
  {"hc-multiblock-branch", TestMultiblockBranch, 0, NULL, NULL, 0},
  {"hc-registration-rules", TestRegistrationRules, 0, NULL, NULL, 0},
  {"hc-actions-exact-faults", TestActions, 0, NULL, NULL, 0},
  {"hc-fault-at-call", TestFaultAtCall, 0, NULL, NULL, 0},
  {"candidate-b-stop-state", TestNoExecStopState, 0, NULL, NULL, 0},
  {"hc-fp-mode", TestFPMode, 0, NULL, NULL, 0},
  {"hc-ordering-litmus", TestOrderingLitmus, 0, NULL, NULL, 0},
  {"hc-cache", TestCache, 0, NULL, NULL, 0},
  {"hc-smc", TestSmc, 0, NULL, NULL, 0},
  {"hc-ordering-deferred", TestOrderingDeferred, 0, NULL, NULL, 0},
  {"hc-thunk-opcode-ud", TestThunkOpcode, 0, NULL, NULL, 0},
  {"hc-host-fault-recovered", TestHostFault, 0, NULL, NULL, 0},
  {"hc-host-fault-unhandled", TestHostFaultUnhandled, -1, NULL, "fexmac:", 0},
  {"tc-top", TestCallTop, 0, NULL, NULL, 0},
  {"tc-foreign-host-thread", TestCallForeignThread, 0, NULL, NULL, 0},
  {"tc-pending", TestCallPending, 0, NULL, NULL, 0},
  {"tc-refusals", TestRefusals, 0, NULL, NULL, 0},
  {"nest-basic", TestNestBasic, 0, NULL, NULL, 0},
  {"nest-depth", TestNestDepth, 0, NULL, NULL, 0},
  {"nest-fault", TestNestFault, 0, NULL, NULL, 0},
  {"nest-stop-request", TestNestStopRequest, 0, NULL, NULL, 0},
  {"nest-syscall", TestNestSyscall, 0, NULL, NULL, 0},
  {"unwind-guest", TestUnwindGuest, 0, NULL, NULL, 0},
  {"unwind-guest-syscall", TestUnwindGuestSyscall, 0, NULL, NULL, 0},
  {"unwind-guest-adopt", TestUnwindGuestAdopt, 0, NULL, NULL, 0},
  {"unwind-fiber", TestUnwindFiber, 0, NULL, NULL, 0},
  {"unwind-longjmp-deeper", TestUnwindLongjmpDeeper, 0, NULL, NULL, 0},
  {"unwind-host", TestUnwindHost, 0, NULL, NULL, 0},
  {"hc-misaligned-stack", TestMisalignedStack, 0, NULL, NULL, 0},
#ifdef HOSTCALL_HOOKS
  {"nest-callret", TestCallRetAfterNesting, 0, NULL, NULL, 0},
  {"nest-code-buffer-switch", TestNestCodeBufferSwitch, 0, NULL, NULL, 0},
  {"hc-stop-callret", TestStopCallRet, 0, NULL, NULL, 0},
  {"hc-boundary-barriers", TestBoundaryBarriers, 0, NULL, NULL, 0},
  {"hc-registry-no-read-lock", TestRegistryNoReadLock, 0, NULL, NULL, 0},
  {"hc-undo-record-cleared-on-entry", TestUndoRecordClearedOnEntry, 0, NULL, NULL, 0},
  {"hc-registry-binding-kept", TestRegistryBindingKept, 0, NULL, NULL, 0},
  {"hc-registry-add-out-of-memory", TestRegistryAddOutOfMemory, 0, NULL, NULL, 0},
  {"hc-assertion-takes-no-lock", TestAssertionTakesNoLock, 0, NULL, NULL, 0},
  {"hc-registry-removal-clears-filter", TestRegistryRemovalClearsFilter, 0, NULL, NULL, 0},
  {"hc-registry-removed-while-entering", TestRegistryRemovedWhileEntering, 0, NULL, NULL, 0},
  {"hc-registry-old-table-kept", TestRegistryOldTableKept, 0, NULL, NULL, 0},
#endif
};

int main(int argc, char** argv) {
  enum { Own = sizeof(Subtests) / sizeof(Subtests[0]) };
  struct Subtest* All = malloc(sizeof(struct Subtest) * (Own + ForeignMemorySubtestCount));
  memcpy(All, Subtests, sizeof(Subtests));
  memcpy(All + Own, ForeignMemorySubtests, sizeof(struct Subtest) * ForeignMemorySubtestCount);
  return RunSubtests(argc, argv, All, Own + ForeignMemorySubtestCount, 120);
}
