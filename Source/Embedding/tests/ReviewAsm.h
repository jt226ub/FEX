/* SPDX-License-Identifier: MIT */
/* Reviewer copy of HostCallTest.c helpers (lines 26-224). */
#pragma once
#include "TestSupport.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
enum { R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };

/* ---- A small x86-64 assembler ---- */

struct Asm {
  uint8_t* Base;
  size_t At;
};

static inline uint64_t Here(const struct Asm* A) {
  return (uint64_t)(uintptr_t)(A->Base + A->At);
}
static inline void B(struct Asm* A, uint8_t Byte) {
  A->Base[A->At++] = Byte;
}
static inline void Bytes(struct Asm* A, const char* Hex) {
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
static inline void D32(struct Asm* A, uint32_t V) {
  memcpy(A->Base + A->At, &V, 4);
  A->At += 4;
}
static inline void D64(struct Asm* A, uint64_t V) {
  memcpy(A->Base + A->At, &V, 8);
  A->At += 8;
}
/* mov r64, imm64 */
static inline void MovImm(struct Asm* A, int Reg, uint64_t Value) {
  B(A, (uint8_t)(0x48 | (Reg >= 8 ? 1 : 0)));
  B(A, (uint8_t)(0xB8 + (Reg & 7)));
  D64(A, Value);
}
/* mov dst, src (64-bit registers) */
static inline void MovReg(struct Asm* A, int Dst, int Src) {
  B(A, (uint8_t)(0x48 | (Src >= 8 ? 4 : 0) | (Dst >= 8 ? 1 : 0)));
  B(A, 0x89);
  B(A, (uint8_t)(0xC0 | ((Src & 7) << 3) | (Dst & 7)));
}
/* movq xmmN, r64 */
static inline void MovqToXmm(struct Asm* A, int Xmm, int Reg) {
  B(A, 0x66);
  B(A, (uint8_t)(0x48 | (Xmm >= 8 ? 4 : 0) | (Reg >= 8 ? 1 : 0)));
  B(A, 0x0F);
  B(A, 0x6E);
  B(A, (uint8_t)(0xC0 | ((Xmm & 7) << 3) | (Reg & 7)));
}
/* movq r64, xmmN */
static inline void MovqFromXmm(struct Asm* A, int Reg, int Xmm) {
  B(A, 0x66);
  B(A, (uint8_t)(0x48 | (Xmm >= 8 ? 4 : 0) | (Reg >= 8 ? 1 : 0)));
  B(A, 0x0F);
  B(A, 0x7E);
  B(A, (uint8_t)(0xC0 | ((Xmm & 7) << 3) | (Reg & 7)));
}
static inline void Push(struct Asm* A, int Reg) {
  if (Reg >= 8) {
    B(A, 0x41);
  }
  B(A, (uint8_t)(0x50 + (Reg & 7)));
}
static inline void Pop(struct Asm* A, int Reg) {
  if (Reg >= 8) {
    B(A, 0x41);
  }
  B(A, (uint8_t)(0x58 + (Reg & 7)));
}
/* call/jmp rel32 to an absolute target */
static inline void CallTo(struct Asm* A, uint64_t Target) {
  B(A, 0xE8);
  D32(A, (uint32_t)(Target - (Here(A) + 4)));
}
static inline void JmpTo(struct Asm* A, uint64_t Target) {
  B(A, 0xE9);
  D32(A, (uint32_t)(Target - (Here(A) + 4)));
}
/* call/jmp r64 */
static inline void CallReg(struct Asm* A, int Reg) {
  if (Reg >= 8) {
    B(A, 0x41);
  }
  B(A, 0xFF);
  B(A, (uint8_t)(0xD0 | (Reg & 7)));
}
static inline void JmpReg(struct Asm* A, int Reg) {
  if (Reg >= 8) {
    B(A, 0x41);
  }
  B(A, 0xFF);
  B(A, (uint8_t)(0xE0 | (Reg & 7)));
}
/* call [rip + disp32] at an absolute slot address */
static inline void CallSlot(struct Asm* A, uint64_t Slot) {
  B(A, 0xFF);
  B(A, 0x15);
  D32(A, (uint32_t)(Slot - (Here(A) + 4)));
}
static inline void Ret(struct Asm* A) {
  B(A, 0xC3);
}
static inline void Hlt(struct Asm* A) {
  B(A, 0xF4);
}
static inline void Syscall(struct Asm* A) {
  B(A, 0x0F);
  B(A, 0x05);
}
/* add dst, src */
static inline void AddReg(struct Asm* A, int Dst, int Src) {
  B(A, (uint8_t)(0x48 | (Src >= 8 ? 4 : 0) | (Dst >= 8 ? 1 : 0)));
  B(A, 0x01);
  B(A, (uint8_t)(0xC0 | ((Src & 7) << 3) | (Dst & 7)));
}
/* sub rsp, imm8 / add rsp, imm8 */
static inline void SubRsp(struct Asm* A, uint8_t V) {
  Bytes(A, "48 83 ec");
  B(A, V);
}
static inline void AddRsp(struct Asm* A, uint8_t V) {
  Bytes(A, "48 83 c4");
  B(A, V);
}
/* dec rcx; jnz back to Target (rel32) */
static inline void LoopRcx(struct Asm* A, uint64_t Target) {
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

static inline struct Mem MapMem(void) {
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
static inline void Writable(const struct Mem* M) {
  mprotect(M->Code, 0x10000, PROT_READ | PROT_WRITE);
  mprotect(M->Data, 0x10000, PROT_READ | PROT_WRITE);
  mprotect(M->Stack, 0x40000, PROT_READ | PROT_WRITE);
}

static inline void RegisterMem(fexmac_context* Context, const struct Mem* M) {
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)M->Code, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
              "map code");
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)M->Data, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "map data");
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)M->Stack, 0x40000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "map stack");
}

static inline fexmac_stop RunFrom(fexmac_thread* Thread, uint64_t Rip, uint64_t Rsp) {
  fexmac_x86_state S = GetState(Thread);
  S.rip = Rip;
  S.gpr[RSP] = Rsp;
  SetState(Thread, &S);
  return Run(Thread);
}

static inline const char* StopName(fexmac_stop_reason R) {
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
