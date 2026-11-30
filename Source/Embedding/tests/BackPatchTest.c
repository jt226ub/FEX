/* SPDX-License-Identifier: MIT */
/*
 * The misaligned back-patch (round 5, 1a): how the core makes an ordered (TSO) access
 * that crosses 16 bytes work, when the first execution takes an alignment fault, while
 * other threads may be executing the same translated code.
 *
 *   fexmac_backpatch_test gap --side load|store [--seconds N] [--qos interactive|background]
 *                             [--tso on|off] [--readers N] [--no-placement] [--no-patch]
 *                             [--form scalar|movq|split16|split32|stack|rep] [--best]
 *
 * "gap" is the translator-level equivalent of XModProbe's straddle layout
 * (Source/Tools/OrderingCostProbe/XModProbe.c): message passing between a writer and
 * reader threads that run a loop of translated code, while a further thread (the
 * patcher) runs the same translated loop with a misaligned address and so makes the core
 * patch it, many times: every round copies the loop to a fresh slot (and discards the
 * slot's old translation), the patcher translates it first, the others follow it into
 * the same translation, and only then is the patcher's address made misaligned. With the
 * test's block placement (fexmac_testing_set_block_placement), the patched instruction
 * pair straddles a 128-byte line in every round. Load side: the reader's flag load is the
 * patched access; store side: the writer's flag store. A reader counts each time it saw
 * the flag newer than the data (forbidden under TSO). --no-patch (a control) runs the same
 * rounds without ever making the patcher's address misaligned (after calibration).
 * --form picks the stub family whose flag access is patched (round 5 review, D2): a
 * general-register mov (default), movq (VECTORTSOSPLIT=3), movdqu and vmovdqu ymm (the
 * 16-byte split, test-only VECTORTSOSPLIT=15), push/pop, rep stosq / rep movsq (string
 * ordering; the reader's copy uses the fused copy stub); --best adds best full. Exit
 * status: 0 pass, 1 forbidden outcomes (or the harness failed), 4 inconclusive (the
 * threads stopped making progress, e.g. starved Efficiency cores).
 *
 * The other subtests are run as usual (each in a child process).
 */
#define _DARWIN_C_SOURCE
#include "TestSupport.h"
#include "fexmac_testing.h"

#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

/* ---- A few x86-64 encodings (memory operands [base + disp32]) ---- */

typedef struct {
  uint8_t* P;
  size_t N;
} Code;

static void E8(Code* C, uint8_t V) {
  C->P[C->N++] = V;
}
static void E32(Code* C, uint32_t V) {
  for (int i = 0; i < 4; ++i) {
    E8(C, (uint8_t)(V >> (8 * i)));
  }
}
static void Rex(Code* C, int R, int B) {
  E8(C, (uint8_t)(0x48 | ((R >> 3) & 1) << 2 | ((B >> 3) & 1)));
}
static void ModMem(Code* C, int R, int B, int32_t Disp) {
  E8(C, (uint8_t)(0x80 | (R & 7) << 3 | (B & 7)));
  if ((B & 7) == 4) {
    E8(C, 0x24);
  }
  E32(C, (uint32_t)Disp);
}
/* mov R, [B + Disp] */
static void Load(Code* C, int R, int B, int32_t Disp) {
  Rex(C, R, B);
  E8(C, 0x8B);
  ModMem(C, R, B, Disp);
}
/* mov [B + Disp], R */
static void Store(Code* C, int B, int32_t Disp, int R) {
  Rex(C, R, B);
  E8(C, 0x89);
  ModMem(C, R, B, Disp);
}
/* mov Dst, Src */
static void Mov(Code* C, int Dst, int Src) {
  Rex(C, Src, Dst);
  E8(C, 0x89);
  E8(C, (uint8_t)(0xC0 | (Src & 7) << 3 | (Dst & 7)));
}
/* cmp A, B (flags of A - B) */
static void Cmp(Code* C, int A, int B) {
  Rex(C, B, A);
  E8(C, 0x39);
  E8(C, (uint8_t)(0xC0 | (B & 7) << 3 | (A & 7)));
}
/* lea R, [R + 1]: one host instruction, used as padding */
static void LeaInc(Code* C, int R) {
  Rex(C, R, R);
  E8(C, 0x8D);
  E8(C, (uint8_t)(0x40 | (R & 7) << 3 | (R & 7)));
  E8(C, 1);
}
/* add qword [B + Disp], 1 */
static void AddMem1(Code* C, int B, int32_t Disp) {
  Rex(C, 0, B);
  E8(C, 0x83);
  ModMem(C, 0, B, Disp);
  E8(C, 1);
}
/* inc R */
static void Inc(Code* C, int R) {
  Rex(C, 0, R);
  E8(C, 0xFF);
  E8(C, (uint8_t)(0xC0 | (R & 7)));
}
/* and R, imm32 ; shl R, imm8 ; add R, imm32 ; add Dst, Src */
static void AndImm(Code* C, int R, int32_t Imm) {
  Rex(C, 0, R);
  E8(C, 0x81);
  E8(C, (uint8_t)(0xE0 | (R & 7)));
  E32(C, (uint32_t)Imm);
}
static void ShlImm(Code* C, int R, uint8_t N) {
  Rex(C, 0, R);
  E8(C, 0xC1);
  E8(C, (uint8_t)(0xE0 | (R & 7)));
  E8(C, N);
}
static void AddImm(Code* C, int R, int32_t Imm) {
  Rex(C, 0, R);
  E8(C, 0x81);
  E8(C, (uint8_t)(0xC0 | (R & 7)));
  E32(C, (uint32_t)Imm);
}
static void Add(Code* C, int Dst, int Src) {
  Rex(C, Src, Dst);
  E8(C, 0x01);
  E8(C, (uint8_t)(0xC0 | (Src & 7) << 3 | (Dst & 7)));
}
static void Test(Code* C, int A, int B) {
  Rex(C, B, A);
  E8(C, 0x85);
  E8(C, (uint8_t)(0xC0 | (B & 7) << 3 | (A & 7)));
}
/* jmp R */
static void JmpReg(Code* C, int R) {
  if (R >= 8) {
    E8(C, 0x41);
  }
  E8(C, 0xFF);
  E8(C, (uint8_t)(0xE0 | (R & 7)));
}
/* jcc rel32 to Target (an offset in C); returns nothing */
static void JccTo(Code* C, uint8_t Cond, size_t Target) {
  E8(C, 0x0F);
  E8(C, (uint8_t)(0x80 | Cond));
  E32(C, (uint32_t)((int64_t)Target - (int64_t)(C->N + 4)));
}
/* jcc rel8 forward: returns the offset of the displacement byte */
static size_t JccShort(Code* C, uint8_t Cond) {
  E8(C, (uint8_t)(0x70 | Cond));
  E8(C, 0);
  return C->N - 1;
}
static void BindShort(Code* C, size_t At) {
  C->P[At] = (uint8_t)(C->N - (At + 1));
}

enum { R8 = 8, R9 = 9, R10 = 10, R12 = 12, R13 = 13 };
enum { CC_AE = 0x3, CC_Z = 0x4, CC_NZ = 0x5 };

/* Per guest thread, at r9. */
enum { CELL_FLAG = 0, CELL_DATA = 8, CELL_FORBIDDEN = 16, CELL_ITER = 24, CELL_ROUND = 32, CELL_ACK = 40, CELL_SIZE = 128 };
/* The copies of the loop: slot s at CodeBase + s * SLOT; reader at +0, writer at +WRITER. */
enum { SLOTS = 64, SLOT_SHIFT = 10, SLOT = 1 << SLOT_SHIFT, WRITER = 512 };

/* The round switch at the end of each loop iteration: back to Top while the round has not
 * changed; else (r10 = the stop flag) hlt or jump to the new round's copy. */
static void RoundSwitch(Code* C, size_t Top, int32_t RoleOffset) {
  Load(C, RCX, R9, CELL_ROUND);
  Cmp(C, RCX, R12);
  JccTo(C, CC_Z, Top);
  Mov(C, R12, RCX);
  Load(C, RAX, R10, 0);
  Test(C, RAX, RAX);
  const size_t ToHalt = JccShort(C, CC_NZ);
  Mov(C, RAX, R12);
  AndImm(C, RAX, SLOTS - 1);
  ShlImm(C, RAX, SLOT_SHIFT);
  Add(C, RAX, R13);
  if (RoleOffset) {
    AddImm(C, RAX, RoleOffset);
  }
  JmpReg(C, RAX);
  BindShort(C, ToHalt);
  E8(C, 0xF4); /* hlt */
}

/* The flag access of each stub family (round 5 review, D2): the reader loads the flag
 * from [rsi] into rax, the writer stores r8 (also in xmm0's low qword) to [rsi]. The
 * reader's other registers: rdi the data, r9 its cell (r9+64 a scratch qword), r11 and
 * rcx free; the writer's likewise. */
enum GapForm { FORM_SCALAR, FORM_MOVQ, FORM_SPLIT16, FORM_SPLIT32, FORM_STACK, FORM_REP, FORM_COPYW, FORM_REPW, FORM_COUNT };
static const char* const FormNames[FORM_COUNT] = {"scalar", "movq", "split16", "split32", "stack", "rep", "copyw", "repw"};
typedef struct {
  const uint8_t* Bytes;
  size_t Length;
} Snippet;
static const uint8_t RScalar[] = {0x48, 0x8B, 0x06};                                           /* mov rax, [rsi] */
static const uint8_t RMovq[] = {0xF3, 0x0F, 0x7E, 0x0E, 0x66, 0x48, 0x0F, 0x7E, 0xC8};        /* movq xmm1, [rsi]; movq rax, xmm1 */
static const uint8_t RSplit16[] = {0xF3, 0x0F, 0x6F, 0x0E, 0x66, 0x48, 0x0F, 0x7E, 0xC8};     /* movdqu xmm1, [rsi]; movq rax, xmm1 */
static const uint8_t RSplit32[] = {0xC5, 0xFE, 0x6F, 0x0E, 0xC4, 0xE1, 0xF9, 0x7E, 0xC8};     /* vmovdqu ymm1, [rsi]; vmovq rax, xmm1 */
static const uint8_t RPop[] = {0x48, 0x89, 0xF4, 0x58};                                         /* mov rsp, rsi; pop rax */
/* mov r11, rdi; lea rdi, [r9+64]; mov ecx, 1; rep movsq; mov rdi, r11; mov rbx, [rdi]; mov rax, [r9+64]:
 * the data is loaded before the copied flag is read back, or the copy's own dependency
 * (load, store, reload) would order it (a barrier-less copy stub then showed nothing). */
static const uint8_t RRep[] = {0x49, 0x89, 0xFB, 0x49, 0x8D, 0x79, 0x40, 0xB9, 0x01, 0x00, 0x00, 0x00, 0xF3, 0x48, 0xA5,
                               0x4C, 0x89, 0xDF, 0x48, 0x8B, 0x1F, 0x49, 0x8B, 0x41, 0x40};
static const uint8_t WScalar[] = {0x4C, 0x89, 0x06};             /* mov [rsi], r8 */
static const uint8_t WMovq[] = {0x66, 0x0F, 0xD6, 0x06};         /* movq [rsi], xmm0 */
/* The split stores write their halves highest first, and only one 8-byte half of a 16-byte
 * store can cross 16 bytes: the flag is the half stored first after the data (qword 1 of
 * the 16 bytes, qword 3 of the 32), so that no release store stands between the data and
 * the flag (a barrier-less stub was not seen otherwise). rsi is the flag minus 8 (24). */
static const uint8_t WSplit16[] = {0x66, 0x0F, 0x73, 0xF8, 0x08, 0xF3, 0x0F, 0x7F, 0x06}; /* pslldq xmm0, 8; movdqu [rsi], xmm0 */
/* pslldq xmm0, 8; vinserti128 ymm0, ymm0, xmm0, 1; vmovdqu [rsi], ymm0 */
static const uint8_t WSplit32[] = {0x66, 0x0F, 0x73, 0xF8, 0x08, 0xC4, 0xE3, 0x7D, 0x38, 0xC0, 0x01, 0xC5, 0xFE, 0x7F, 0x06};
/* Where the writer's flag pointer is, below the flag. */
static const int WriterFlagOffset[FORM_COUNT] = {0, 0, 8, 24, 0, 0, 0, 0};
static const uint8_t WPush[] = {0x48, 0x8D, 0x66, 0x08, 0x41, 0x50}; /* lea rsp, [rsi+8]; push r8 */
/* mov r11, rdi; mov rdi, rsi; mov rax, r8; mov ecx, 1; rep stosq; mov rdi, r11 */
static const uint8_t WRep[] = {0x49, 0x89, 0xFB, 0x48, 0x89, 0xF7, 0x4C, 0x89, 0xC0, 0xB9, 0x01, 0x00, 0x00, 0x00, 0xF3, 0x48, 0xAB, 0x4C, 0x89, 0xDF};
/* Reviewer B: the writer's flag store is the STORE of a fused copy (load then store of the
 * same register): the source is a scratch qword at r9+64 with the flag's misalignment,
 * written with movnti first. copyw: mov rcx,[src]; mov [rsi],rcx. repw: rep movsq of one. */
static const uint8_t WCopyW[] = {0x48, 0x89, 0xF0, 0x83, 0xE0, 0x0F, 0x49, 0x8D, 0x44, 0x01, 0x40, 0x4C, 0x0F, 0xC3, 0x00,
                                 0x48, 0x8B, 0x08, 0x48, 0x89, 0x0E};
static const uint8_t WRepW[] = {0x48, 0x89, 0xF0, 0x83, 0xE0, 0x0F, 0x49, 0x8D, 0x44, 0x01, 0x40, 0x4C, 0x0F, 0xC3, 0x00,
                                0x49, 0x89, 0xFB, 0x48, 0x89, 0xF7, 0x48, 0x89, 0xC6, 0xB9, 0x01, 0x00, 0x00, 0x00, 0xF3, 0x48, 0xA5,
                                0x4C, 0x89, 0xDF};
#define SNIP(X) {X, sizeof(X)}
static const Snippet ReaderFlag[FORM_COUNT] = {SNIP(RScalar), SNIP(RMovq), SNIP(RSplit16), SNIP(RSplit32), SNIP(RPop), SNIP(RRep), SNIP(RScalar), SNIP(RScalar)};
static const Snippet WriterFlag[FORM_COUNT] = {SNIP(WScalar), SNIP(WMovq), SNIP(WSplit16), SNIP(WSplit32), SNIP(WPush), SNIP(WRep), SNIP(WCopyW), SNIP(WRepW)};
static int GapFormIndex = FORM_SCALAR;

static void Put(Code* C, Snippet S) {
  memcpy(C->P + C->N, S.Bytes, S.Length);
  C->N += S.Length;
}

/* Writes one copy of the reader and writer loops (Pad padding instructions before the
 * flag access). */
static void WriteSlot(uint8_t* Slot, int Pad) {
  Code C = {Slot, 0};
  /* Reader: f = [flag]; d = [data]; d < f is forbidden. */
  Store(&C, R9, CELL_ACK, R12);
  size_t Top = C.N;
  Load(&C, RSI, R9, CELL_FLAG);
  Load(&C, RDI, R9, CELL_DATA);
  for (int i = 0; i < Pad; ++i) {
    LeaInc(&C, RDX);
  }
  Put(&C, ReaderFlag[GapFormIndex]); /* the flag: the access patched on the load side */
  if (GapFormIndex != FORM_REP) {
    Load(&C, RBX, RDI, 0);
  }
  Cmp(&C, RBX, RAX);
  const size_t Ok = JccShort(&C, CC_AE);
  AddMem1(&C, R9, CELL_FORBIDDEN);
  BindShort(&C, Ok);
  Inc(&C, R8);
  Store(&C, R9, CELL_ITER, R8);
  RoundSwitch(&C, Top, 0);
  if (C.N > WRITER) {
    abort();
  }

  /* Writer: data = n, then flag = n. The data store is movnti, which stays a plain STR in
   * every ordering mode (non-temporal stores are not ordered: "Known limits"), so nothing
   * but the flag store's own ordering keeps the two stores in order; an STLR data store
   * holds them in order on this chip whatever the flag store is (measured: a barrier-less
   * patched flag store showed nothing then). */
  C.N = WRITER;
  Store(&C, R9, CELL_ACK, R12);
  Top = C.N;
  Load(&C, RSI, R9, CELL_FLAG);
  Load(&C, RDI, R9, CELL_DATA);
  for (int i = 0; i < Pad; ++i) {
    LeaInc(&C, RDX);
  }
  Inc(&C, R8);
  static const uint8_t Data[] = {0x4C, 0x0F, 0xC3, 0x07, 0x66, 0x49, 0x0F, 0x6E, 0xC0}; /* movnti [rdi], r8; movq xmm0, r8 */
  Put(&C, (Snippet)SNIP(Data));
  Put(&C, WriterFlag[GapFormIndex]); /* the flag: the access patched on the store side */
  Store(&C, R9, CELL_ITER, R8);
  RoundSwitch(&C, Top, WRITER);
  if (C.N > SLOT) {
    abort();
  }
}

/* ---- Alignment faults: the tool owns SIGBUS/SIGSEGV and hands them to the library ---- */

static _Atomic uint64_t AlignmentFaults;
static _Atomic uint64_t LastAlignmentPC;
/* The word before the faulting access as it was before the handler ran (the handler
 * patches it: the first review of round 5 found the pair computed from the patched word,
 * which put the store side's pair at 120..127 instead of across the line). */
static _Atomic uint32_t LastWordBefore;

static void FaultHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* Context = (ucontext_t*)RawContext;
  const uint32_t ESR = Context->uc_mcontext->__es.__esr;
  const uint64_t PC = Context->uc_mcontext->__ss.__pc;
  const uint32_t Before = (ESR & 0x3F) == 0x21 ? *(const uint32_t*)(uintptr_t)(PC - 4) : 0;
  if (fexmac_handle_fault(Signal, Info, RawContext)) {
    if ((ESR & 0x3F) == 0x21) {
      atomic_store(&LastWordBefore, Before);
      atomic_store(&LastAlignmentPC, PC);
      atomic_fetch_add(&AlignmentFaults, 1);
    }
    return;
  }
  signal(Signal, SIG_DFL);
}

static void InstallOwnHandler(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = FaultHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&Action.sa_mask);
  sigaction(SIGBUS, &Action, NULL);
  sigaction(SIGSEGV, &Action, NULL);
}

/* The instruction pair the core patches for a faulting ordered access at PC: the NOP
 * slot comes before the access (stores; loads after this change) or after it (loads
 * before). Decided from the word before the access as it was before the handler ran.
 * Returns the address of the pair's first instruction. */
static uint64_t PairStart(uint64_t PC, uint32_t Before) {
  return Before == 0xD503201Fu ? PC - 4 : PC;
}

/* ---- gap ---- */

typedef struct {
  fexmac_context* Context;
  uint64_t RIP;
  uint64_t Regs[16];
  volatile uint64_t* Cell;
  qos_class_t Qos;
  _Atomic int Done;
  _Atomic uint64_t Cpus;
} GapThread;

static void NoteCpu(GapThread* T) {
  size_t Cpu = 0;
  if (pthread_cpu_number_np(&Cpu) == 0 && Cpu < 64) {
    atomic_fetch_or(&T->Cpus, 1ULL << Cpu);
  }
}

static void* GapRun(void* Arg) {
  GapThread* T = Arg;
  pthread_set_qos_class_self_np(T->Qos, 0);
  NoteCpu(T);
  fexmac_thread* Thread = CreateThreadAt(T->Context, T->RIP, 0);
  fexmac_x86_state State = GetState(Thread);
  for (int i = 0; i < 16; ++i) {
    State.gpr[i] = T->Regs[i];
  }
  SetState(Thread, &State);
  fexmac_stop Stop;
  for (;;) {
    Stop = Run(Thread);
    NoteCpu(T);
    if (Stop.reason != FEXMAC_STOP_REQUESTED) {
      break;
    }
  }
  if (Stop.reason != FEXMAC_STOP_HALT) {
    fprintf(stderr, "gap: guest thread stopped with reason %d at 0x%llx\n", Stop.reason, (unsigned long long)Stop.instruction_address);
    exit(2);
  }
  fexmac_thread_destroy(Thread);
  atomic_store(&T->Done, 1);
  return NULL;
}

static double Now(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (double)T.tv_sec + (double)T.tv_nsec * 1e-9;
}

/* Waits until each listed thread's iteration count has advanced by Steps. */
static int WaitAdvance(GapThread** Threads, int Count, uint64_t Steps, double Timeout) {
  uint64_t From[16];
  for (int i = 0; i < Count; ++i) {
    From[i] = Threads[i]->Cell[CELL_ITER / 8];
  }
  const double End = Now() + Timeout;
  for (;;) {
    int Ready = 1;
    for (int i = 0; i < Count; ++i) {
      Ready &= Threads[i]->Cell[CELL_ITER / 8] >= From[i] + Steps;
    }
    if (Ready) {
      return 1;
    }
    if (Now() > End) {
      return 0;
    }
  }
}

/* Waits (polling, so that background threads keep their QoS) until Cell[Index] of each
 * listed thread reaches Value; returns 0 on a timeout. */
static int WaitCells(GapThread** Threads, int Count, int Index, uint64_t Value, double Timeout) {
  const double End = Now() + Timeout;
  for (;;) {
    int Ready = 1;
    for (int i = 0; i < Count; ++i) {
      Ready &= Threads[i]->Cell[Index / 8] >= Value;
    }
    if (Ready) {
      return 1;
    }
    if (Now() > End) {
      return 0;
    }
  }
}

static int RunGap(int argc, char** argv) {
  int StoreSide = 0, Seconds = 60, Readers = 3, Placement = 1, TsoOn = 1, NoPatch = 0, Best = 0, Inconclusive = 0;
  qos_class_t Qos = QOS_CLASS_USER_INTERACTIVE;
  for (int i = 2; i < argc; ++i) {
    if (!strcmp(argv[i], "--side") && i + 1 < argc) {
      StoreSide = !strcmp(argv[++i], "store");
    } else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
      Seconds = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--readers") && i + 1 < argc) {
      Readers = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--qos") && i + 1 < argc) {
      Qos = !strcmp(argv[++i], "background") ? QOS_CLASS_BACKGROUND : QOS_CLASS_USER_INTERACTIVE;
    } else if (!strcmp(argv[i], "--tso") && i + 1 < argc) {
      TsoOn = !strcmp(argv[++i], "on");
    } else if (!strcmp(argv[i], "--no-placement")) {
      Placement = 0;
    } else if (!strcmp(argv[i], "--form") && i + 1 < argc) {
      ++i;
      GapFormIndex = -1;
      for (int f = 0; f < FORM_COUNT; ++f) {
        if (!strcmp(argv[i], FormNames[f])) {
          GapFormIndex = f;
        }
      }
      if (GapFormIndex < 0) {
        fprintf(stderr, "gap: unknown form %s\n", argv[i]);
        return 2;
      }
    } else if (!strcmp(argv[i], "--best")) {
      Best = 1;
    } else if (!strcmp(argv[i], "--no-patch")) {
      NoPatch = 1;
    } else {
      fprintf(stderr, "gap: unknown argument %s\n", argv[i]);
      return 2;
    }
  }
  if (!TsoOn) {
    /* Plain accesses never fault: no patch to steer; the run shows that the harness sees
     * the reordering the hardware does (the positive control). */
    Placement = 0;
  }
  if (Readers < 1 || Readers > 8) {
    return 2;
  }
  pthread_set_qos_class_self_np(Qos, 0);
  setvbuf(stdout, NULL, _IOLBF, 0);
  InstallOwnHandler();

  /* Each form's ordering options (the split forms need the 16-byte split bits, which only
   * the testing build accepts); --best adds the rest of best full. */
  const int Split16 = GapFormIndex == FORM_SPLIT16 || GapFormIndex == FORM_SPLIT32;
  const int Vector = GapFormIndex == FORM_MOVQ || Split16 || Best;
  const int String = GapFormIndex == FORM_REP || GapFormIndex == FORM_REPW || Best;
  fexmac_option Options[8];
  size_t OptionCount = 0;
  Options[OptionCount++] = (fexmac_option) {"TSOENABLED", TsoOn ? "1" : "0"};
  if (TsoOn && Vector) {
    Options[OptionCount++] = (fexmac_option) {"VECTORTSOENABLED", "1"};
    Options[OptionCount++] = (fexmac_option) {"VECTORTSOSPLIT", Split16 ? "15" : "3"};
  }
  if (TsoOn && String) {
    Options[OptionCount++] = (fexmac_option) {"MEMCPYSETTSOENABLED", "1"};
  }
  if (TsoOn && Best) {
    Options[OptionCount++] = (fexmac_option) {"TSOBARRIERMERGE", "1"};
    Options[OptionCount++] = (fexmac_option) {"MEMCPYSETTSOWIDE", "1"};
    Options[OptionCount++] = (fexmac_option) {"VECTORTSOPREFETCH", "1"};
  }
  fexmac_context* Context = CreateContextWithOptions(Options, OptionCount, NULL, NULL);
  uint8_t* CodeBase = MapGuestMemory(SLOTS * SLOT);
  uint8_t* Data = MapGuestMemory(0x10000);
  volatile uint64_t* Global = (volatile uint64_t*)(Data + 0x8000);
  /* The shared flag and data, in different 128-byte lines; the patcher's dummy word in a
   * third line: aligned at +0, misaligned (crossing 16 bytes) at +12. */
  const uint64_t Flag = (uint64_t)(uintptr_t)(Data + 0x100);
  const uint64_t DataWord = (uint64_t)(uintptr_t)(Data + 0x200);
  const uint64_t Dummy = (uint64_t)(uintptr_t)(Data + 0x300);
  const uint64_t DummyData = (uint64_t)(uintptr_t)(Data + 0x400);

  const int Count = 2 + Readers; /* writer, readers, patcher */
  GapThread* T = calloc((size_t)Count, sizeof(GapThread));
  pthread_t* Handles = calloc((size_t)Count, sizeof(pthread_t));
  GapThread* Patcher = &T[Count - 1];
  for (int i = 0; i < Count; ++i) {
    T[i].Context = Context;
    T[i].Qos = Qos;
    T[i].Cell = (volatile uint64_t*)(Data + 0x1000 + (size_t)i * CELL_SIZE);
    const int Writer = i == 0 || (i == Count - 1 && StoreSide);
    T[i].Cell[CELL_FLAG / 8] = (i == Count - 1 ? Dummy : Flag) - (Writer ? (uint64_t)WriterFlagOffset[GapFormIndex] : 0);
    T[i].Cell[CELL_DATA / 8] = i == Count - 1 ? DummyData : DataWord;
    T[i].RIP = (uint64_t)(uintptr_t)CodeBase + (Writer ? WRITER : 0);
    T[i].Regs[R9] = (uint64_t)(uintptr_t)T[i].Cell;
    T[i].Regs[R10] = (uint64_t)(uintptr_t)Global;
    T[i].Regs[R13] = (uint64_t)(uintptr_t)CodeBase;
  }

  int Pad = 0;
  WriteSlot(CodeBase, Pad);
  for (int i = 0; i < Count; ++i) {
    pthread_create(&Handles[i], NULL, GapRun, &T[i]);
  }

  /* Calibration (with placement): rounds with each padding at placement 0, to find a
   * padding and a placement that put the patched pair at offset 124 of a 128-byte line. */
  int ChosenPad = -1, ChosenPlacement = -1;
  uint64_t Rounds = 0, Patches = 0, Straddled = 0, Missed = 0;
  int Calibrating = Placement ? 8 : 0;
  const double Start = Now();
  int Failed = 0;
  while (Now() - Start < Seconds || Calibrating > 0) {
    const uint64_t Round = ++Rounds;
    const int Slot = (int)(Round & (SLOTS - 1));
    uint8_t* SlotCode = CodeBase + (size_t)Slot * SLOT;
    if (Calibrating > 0) {
      Pad = 8 - Calibrating;
      fexmac_testing_set_block_placement(0);
    } else if (Placement) {
      Pad = ChosenPad;
      fexmac_testing_set_block_placement(ChosenPlacement);
    }
    memset(SlotCode, 0xCC, SLOT);
    WriteSlot(SlotCode, Pad);
    fexmac_invalidate(Context, (uint64_t)(uintptr_t)SlotCode, SLOT);
    /* The patcher first: it translates the round's copy with its access aligned. */
    const uint64_t PatcherOffset = StoreSide ? (uint64_t)WriterFlagOffset[GapFormIndex] : 0;
    Patcher->Cell[CELL_FLAG / 8] = Dummy - PatcherOffset;
    Patcher->Cell[CELL_ROUND / 8] = Round;
    if (!WaitCells(&Patcher, 1, CELL_ACK, Round, 60) || !WaitAdvance(&Patcher, 1, 64, 60)) {
      fprintf(stderr, "gap: patcher did not enter round %llu (starved?)\n", (unsigned long long)Round);
      Inconclusive = 1;
      break;
    }
    GapThread* Others[16];
    for (int i = 0; i < Count - 1; ++i) {
      Others[i] = &T[i];
      T[i].Cell[CELL_ROUND / 8] = Round;
    }
    if (!WaitCells(Others, Count - 1, CELL_ACK, Round, 60)) {
      fprintf(stderr, "gap: threads did not enter round %llu (starved?)\n", (unsigned long long)Round);
      Inconclusive = 1;
      break;
    }
    (void)WaitAdvance(Others, Count - 1, 64, 1);
    /* Now make the patcher's access misaligned: its next iteration faults and the core
     * patches the loop the others are running. */
    const uint64_t Faults = atomic_load(&AlignmentFaults);
    if (NoPatch && Calibrating == 0) {
      (void)WaitAdvance(Others, Count - 1, 256, 1);
      continue;
    }
    Patcher->Cell[CELL_FLAG / 8] = Dummy + 12 - PatcherOffset;
    const double FaultDeadline = Now() + (TsoOn ? 2 : 0.001);
    while (atomic_load(&AlignmentFaults) == Faults && Now() < FaultDeadline) {
    }
    if (atomic_load(&AlignmentFaults) == Faults) {
      ++Missed;
      if (TsoOn) {
        fprintf(stderr, "gap: no alignment fault in round %llu\n", (unsigned long long)Round);
      }
    } else {
      ++Patches;
      const uint64_t Pair = PairStart(atomic_load(&LastAlignmentPC), atomic_load(&LastWordBefore));
      if (Calibrating > 0) {
        const int Off = (int)(Pair & 127);
        printf("calibration: padding %d puts the pair at offset %d of a 128-byte line\n", Pad, Off);
        if (ChosenPad < 0 && (Off & 15) == 12) {
          ChosenPad = Pad;
          ChosenPlacement = (124 - Off) & 127;
        }
      } else {
        Straddled += (Pair & 127) == 124;
      }
    }
    /* Let the others run the patched code for a while. */
    (void)WaitAdvance(Others, Count - 1, 256, 1);
    if (Calibrating > 0 && --Calibrating == 0 && ChosenPad < 0) {
      fprintf(stderr, "gap: no padding puts the pair at offset 12 modulo 16\n");
      Failed = 1;
      break;
    }
  }

  /* Stop every thread: the stop flag, then a new round that sends each one to hlt. */
  Global[0] = 1;
  for (int i = 0; i < Count; ++i) {
    T[i].Cell[CELL_ROUND / 8] = Rounds + 1;
  }
  const double StopDeadline = Now() + 30;
  for (int i = 0; i < Count; ++i) {
    while (!atomic_load(&T[i].Done) && Now() < StopDeadline) {
    }
  }
  uint64_t Forbidden = 0, Iterations = 0, Cpus = 0;
  for (int i = 0; i < Count; ++i) {
    Cpus |= atomic_load(&T[i].Cpus);
  }
  /* The writer (0) and the readers (1 .. Count - 2); only readers count forbidden
   * outcomes. */
  for (int i = 0; i < Count - 1; ++i) {
    Iterations += T[i].Cell[CELL_ITER / 8];
    if (i > 0) {
      Forbidden += T[i].Cell[CELL_FORBIDDEN / 8];
    }
  }
  char CpuText[256] = "";
  for (int c = 0; c < 64; ++c) {
    if (Cpus & (1ULL << c)) {
      char Item[8];
      snprintf(Item, sizeof(Item), "%s%d", CpuText[0] ? "," : "", c);
      strncat(CpuText, Item, sizeof(CpuText) - strlen(CpuText) - 1);
    }
  }
  printf("gap %s side, form %s%s, tso %s, %s, %d readers,%s placement %s (padding %d, block offset %d): %.0f s, rounds %llu, patch events %llu "
         "(straddling a 128-byte line %llu, no fault seen %llu), iterations %llu, forbidden %llu, cpus %s\n",
         StoreSide ? "store" : "load", FormNames[GapFormIndex], Best ? " (best full)" : "", TsoOn ? "on" : "off", Qos == QOS_CLASS_BACKGROUND ? "background" : "user-interactive", Readers,
         NoPatch ? " NO PATCH (control)," : "", Placement ? "on" : "off", ChosenPad, ChosenPlacement, Now() - Start, (unsigned long long)Rounds, (unsigned long long)Patches,
         (unsigned long long)Straddled, (unsigned long long)Missed, (unsigned long long)Iterations, (unsigned long long)Forbidden, CpuText);
  if (Failed) {
    printf("FAIL: the harness did not complete\n");
    return 1;
  }
  if (TsoOn && Forbidden) {
    printf("FAIL: %llu forbidden outcomes with ordering on\n", (unsigned long long)Forbidden);
    return 1;
  }
  if (Inconclusive) {
    /* The threads did not get CPU time (the Efficiency cores starved by other work): not a
     * translator result either way. Exit status 4. */
    printf("INCONCLUSIVE: the threads stopped making progress after %llu rounds (no forbidden outcome until then)\n",
           (unsigned long long)Rounds);
    return 4;
  }
  printf("%s\n", TsoOn ? "PASS: no forbidden outcome" : "(ordering off: counts only)");
  return 0;
}


/* ---- The stub subtests ---- */

static const uint8_t PLd64[] = {0x48, 0x8B, 0x07, 0xF4};                   /* mov rax, [rdi]; hlt */
static const uint8_t PLd32[] = {0x8B, 0x07, 0xF4};                         /* mov eax, [rdi]; hlt */
static const uint8_t PLd16[] = {0x66, 0x8B, 0x07, 0xF4};                   /* mov ax, [rdi]; hlt */
static const uint8_t PLdSx32[] = {0x48, 0x63, 0x07, 0xF4};                 /* movsxd rax, dword ptr [rdi]; hlt */
static const uint8_t PLdSx16[] = {0x48, 0x0F, 0xBF, 0x07, 0xF4};           /* movsx rax, word ptr [rdi]; hlt */
static const uint8_t PSt64[] = {0x48, 0x89, 0x07, 0xF4};                   /* mov [rdi], rax; hlt */
static const uint8_t PSt32[] = {0x89, 0x07, 0xF4};                         /* mov [rdi], eax; hlt */
static const uint8_t PSt16[] = {0x66, 0x89, 0x07, 0xF4};                   /* mov [rdi], ax; hlt */
static const uint8_t PPush[] = {0x48, 0x89, 0xFC, 0x50, 0xF4};             /* mov rsp, rdi; push rax; hlt */
static const uint8_t PPop[] = {0x48, 0x89, 0xFC, 0x58, 0xF4};              /* mov rsp, rdi; pop rax; hlt */
static const uint8_t PCall[] = {0x48, 0x89, 0xFC, 0xE8, 0x00, 0x00, 0x00, 0x00, 0xF4}; /* mov rsp, rdi; call 1f; 1: hlt */
static const uint8_t PRet[] = {0x48, 0x89, 0xFC, 0xC3};                    /* mov rsp, rdi; ret (to rbx, a hlt) */
static const uint8_t PVLd64[] = {0xF3, 0x0F, 0x7E, 0x07, 0x66, 0x48, 0x0F, 0x7E, 0xC0, 0xF4}; /* movq xmm0, [rdi]; movq rax, xmm0; hlt */
static const uint8_t PVSt64[] = {0x66, 0x48, 0x0F, 0x6E, 0xC0, 0x66, 0x0F, 0xD6, 0x07, 0xF4}; /* movq xmm0, rax; movq [rdi], xmm0; hlt */
static const uint8_t PVLd32[] = {0x66, 0x0F, 0x6E, 0x07, 0x66, 0x0F, 0x7E, 0xC0, 0xF4};       /* movd xmm0, [rdi]; movd eax, xmm0; hlt */
static const uint8_t PVSt32[] = {0x66, 0x48, 0x0F, 0x6E, 0xC0, 0x66, 0x0F, 0x7E, 0x07, 0xF4}; /* movq xmm0, rax; movd [rdi], xmm0; hlt */
static const uint8_t PVLd128[] = {0xF3, 0x0F, 0x6F, 0x07, 0x66, 0x48, 0x0F, 0x7E, 0xC0, 0x66, 0x0F, 0x73, 0xD8, 0x08,
                                  0x66, 0x48, 0x0F, 0x7E, 0xC3, 0xF4}; /* movdqu xmm0, [rdi]; movq rax, xmm0; psrldq xmm0, 8; movq rbx, xmm0; hlt */
static const uint8_t PVSt128[] = {0x66, 0x48, 0x0F, 0x6E, 0xC0, 0x66, 0x48, 0x0F, 0x6E, 0xCB, 0x66, 0x0F, 0x6C, 0xC1,
                                  0xF3, 0x0F, 0x7F, 0x07, 0xF4}; /* movq xmm0, rax; movq xmm1, rbx; punpcklqdq xmm0, xmm1; movdqu [rdi], xmm0; hlt */
static const uint8_t PMovsq[] = {0xF3, 0x48, 0xA5, 0xF4}; /* rep movsq; hlt */
static const uint8_t PMovsd[] = {0xF3, 0xA5, 0xF4};       /* rep movsd; hlt */
static const uint8_t PMovsw[] = {0xF3, 0x66, 0xA5, 0xF4}; /* rep movsw; hlt */
static const uint8_t PStosq[] = {0xF3, 0x48, 0xAB, 0xF4}; /* rep stosq; hlt */
static const uint8_t PStosd[] = {0xF3, 0xAB, 0xF4};       /* rep stosd; hlt */
static const uint8_t PStosw[] = {0xF3, 0x66, 0xAB, 0xF4}; /* rep stosw; hlt */
/* 1: mov rax, [rdi]; add rbx, rax; mov [rsi], rbx; dec rcx; jnz 1b; hlt */
static const uint8_t PLoop[] = {0x48, 0x8B, 0x07, 0x48, 0x01, 0xC3, 0x48, 0x89, 0x1E, 0x48, 0xFF, 0xC9, 0x75, 0xF2, 0xF4};

enum OptionSet { OPT_SCALAR, OPT_VECTOR, OPT_STRING, OPT_WIDE, OPT_BEST };
static const fexmac_option ScalarOptions[] = {{"TSOENABLED", "1"}};
static const fexmac_option VectorOptions[] = {{"TSOENABLED", "1"}, {"VECTORTSOENABLED", "1"}, {"VECTORTSOSPLIT", "3"}};
static const fexmac_option StringOptions[] = {{"TSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"}};
static const fexmac_option WideOptions[] = {{"TSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"}, {"MEMCPYSETTSOWIDE", "1"}};
static const fexmac_option BestOptions[] = {{"TSOENABLED", "1"},       {"VECTORTSOENABLED", "1"},  {"MEMCPYSETTSOENABLED", "1"},
                                            {"VECTORTSOSPLIT", "3"},   {"TSOBARRIERMERGE", "1"},   {"MEMCPYSETTSOWIDE", "1"},
                                            {"VECTORTSOPREFETCH", "1"}};
static const fexmac_option OffOptions[] = {{"TSOENABLED", "0"}};

static fexmac_context* MakeContext(int Set, int Off) {
  if (Off) {
    return CreateContextWithOptions(OffOptions, 1, NULL, NULL);
  }
  switch (Set) {
  case OPT_VECTOR: return CreateContextWithOptions(VectorOptions, 3, NULL, NULL);
  case OPT_STRING: return CreateContextWithOptions(StringOptions, 2, NULL, NULL);
  case OPT_WIDE: return CreateContextWithOptions(WideOptions, 3, NULL, NULL);
  case OPT_BEST: return CreateContextWithOptions(BestOptions, 7, NULL, NULL);
  default: return CreateContextWithOptions(ScalarOptions, 1, NULL, NULL);
  }
}

typedef struct {
  const char* Name;
  const uint8_t* Code;
  size_t Length;
  int Options;
  /* Where rdi (and rsi for movs) point: data + 0x100 + Misalign (destination of movs/stos
   * at data + 0x800 + Misalign). */
  int Misalign;
  /* 0: no ordered access with a slot can fault here (expect no stub). */
  int Patchable;
} Form;

#define FORM(N, P, O, M, S) {N, P, sizeof(P), O, M, S}
static const Form Forms[] = {
  FORM("load64", PLd64, OPT_SCALAR, 12, 1),
  FORM("load32", PLd32, OPT_SCALAR, 14, 1),
  FORM("load16", PLd16, OPT_SCALAR, 15, 1),
  FORM("load32-signextend", PLdSx32, OPT_SCALAR, 14, 1),
  FORM("load16-signextend", PLdSx16, OPT_SCALAR, 15, 1),
  FORM("store64", PSt64, OPT_SCALAR, 12, 1),
  FORM("store32", PSt32, OPT_SCALAR, 14, 1),
  FORM("store16", PSt16, OPT_SCALAR, 15, 1),
  FORM("push", PPush, OPT_SCALAR, 20, 1),
  FORM("pop", PPop, OPT_SCALAR, 12, 1),
  FORM("call", PCall, OPT_SCALAR, 20, 1),
  FORM("ret", PRet, OPT_SCALAR, 12, 1),
  FORM("vector-load64-split", PVLd64, OPT_VECTOR, 12, 1),
  FORM("vector-store64-split", PVSt64, OPT_VECTOR, 12, 1),
  FORM("vector-load32-split", PVLd32, OPT_VECTOR, 14, 1),
  /* movd to memory takes no alignment fault with VECTORTSOSPLIT=3 here (measured): not a
   * slot form. */
  FORM("vector-store32-split", PVSt32, OPT_VECTOR, 14, 0),
  FORM("vector-load128-barrier", PVLd128, OPT_VECTOR, 12, 0),
  FORM("vector-store128-barrier", PVSt128, OPT_VECTOR, 12, 0),
  FORM("rep-movsq", PMovsq, OPT_STRING, 12, 1),
  FORM("rep-movsd", PMovsd, OPT_STRING, 14, 1),
  FORM("rep-movsw", PMovsw, OPT_STRING, 15, 1),
  FORM("rep-stosq", PStosq, OPT_STRING, 12, 1),
  FORM("rep-stosd", PStosd, OPT_STRING, 14, 1),
  FORM("rep-stosw", PStosw, OPT_STRING, 15, 1),
  FORM("rep-movsq-wide", PMovsq, OPT_WIDE, 12, 1),
  FORM("rep-movsd-wide-aligned", PMovsd, OPT_WIDE, 0, 0),
  FORM("rep-stosw-wide", PStosw, OPT_WIDE, 15, 1),
  FORM("load64-best", PLd64, OPT_BEST, 12, 1),
  FORM("store64-best", PSt64, OPT_BEST, 12, 1),
  FORM("rep-movsq-best", PMovsq, OPT_BEST, 12, 1),
};

/* Up to 64 faulting pcs per run, recorded by the tool's handler (alignment faults only). */
static _Atomic uint64_t FaultPCs[64];
static _Atomic uint32_t FaultPCCount;
static void ResetFaultPCs(void) {
  atomic_store(&FaultPCCount, 0);
}
static void AlignmentHook(uint64_t PC) {
  const uint32_t I = atomic_fetch_add(&FaultPCCount, 1);
  if (I < 64) {
    atomic_store(&FaultPCs[I], PC);
  }
}

static void StubHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* Context = (ucontext_t*)RawContext;
  const uint32_t ESR = Context->uc_mcontext->__es.__esr;
  const uint64_t PC = Context->uc_mcontext->__ss.__pc;
  if (fexmac_handle_fault(Signal, Info, RawContext)) {
    if ((ESR & 0x3F) == 0x21) {
      AlignmentHook(PC);
      atomic_fetch_add(&AlignmentFaults, 1);
    }
    return;
  }
  signal(Signal, SIG_DFL);
}

static void InstallStubHandler(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = StubHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&Action.sa_mask);
  sigaction(SIGBUS, &Action, NULL);
  sigaction(SIGSEGV, &Action, NULL);
}

static int IsOrdered(uint32_t W, int* Store) {
  if ((W & 0x3FE00C00u) == 0x19400000u) { /* LDAPUR */
    *Store = 0;
    return 1;
  }
  if ((W & 0x3FE00C00u) == 0x19000000u) { /* STLUR */
    *Store = 1;
    return 1;
  }
  if ((W & 0x3FFFFC00u) == 0x08DFFC00u || (W & 0x3FFFFC00u) == 0x38BFC000u) { /* LDAR, LDAPR */
    *Store = 0;
    return 1;
  }
  if ((W & 0x3FFFFC00u) == 0x089FFC00u) { /* STLR */
    *Store = 1;
    return 1;
  }
  return 0;
}

/* The plain (unscaled) load or store with the operands of the ordered access W. */
static uint32_t PlainOf(uint32_t W, int Store) {
  return (Store ? 0x38000000u : 0x38400000u) | (W & 0xC0000000u) |
         (((W & 0x3FE00C00u) == 0x19400000u || (W & 0x3FE00C00u) == 0x19000000u) ? (W & 0x001FF000u) : 0) | (W & 0x3FFu);
}

static int64_t BTargetOf(uint64_t At, uint32_t W) {
  if ((W & 0xFC000000u) != 0x14000000u) {
    return -1;
  }
  return (int64_t)At + (int64_t)((int32_t)(W << 6) >> 6) * 4;
}

/* Whether the fault at PC left the shape the stub remedy makes: the ordered access
 * unchanged, the NOP slot before it a B to a 16-byte stub in the code buffer holding the
 * barrier, the plain access with the same operands, a B back to PC + 4 and the marker.
 * The load barrier is DMB LD (0xD5033DBF), the one the core's in-place patch has always
 * written (its constant DMB_LD); the store barrier DMB ISH.
 * Prints what it found otherwise. */
static int StubShapeAt(fexmac_thread* Thread, uint64_t PC, uint64_t* StubOut) {
  uint64_t Used = 0, Usable = 0;
  fexmac_testing_code_buffer_use(Thread, &Used, &Usable);
  const uint64_t Guard = fexmac_testing_code_buffer_guard(Thread);
  const uint64_t Base = Guard - Usable;
  const uint32_t* W = (const uint32_t*)(uintptr_t)PC;
  int Store = 0;
  if (!IsOrdered(W[0], &Store)) {
    printf("    at 0x%llx: the access is now %08x (not an ordered access): rewritten in place\n", (unsigned long long)PC, W[0]);
    return 0;
  }
  const int64_t Stub = BTargetOf(PC - 4, W[-1]);
  if (Stub < 0) {
    printf("    at 0x%llx: the slot before the access is %08x, not a branch\n", (unsigned long long)PC, W[-1]);
    return 0;
  }
  if ((uint64_t)Stub < Base || (uint64_t)Stub + 16 > Base + Used || (Stub & 15)) {
    printf("    at 0x%llx: the branch goes to 0x%llx, not a 16-byte stub in the code buffer\n", (unsigned long long)PC,
           (unsigned long long)Stub);
    return 0;
  }
  const uint32_t* S = (const uint32_t*)(uintptr_t)Stub;
  const uint32_t Plain = PlainOf(W[0], Store);
  if (!Store && S[4] == 0x0000FE59u) {
    /* The fused copy stub: LDUR; DMB ISH; STUR; B site+12; marker (the store is at PC+8). */
    int Store2 = 0;
    const int Ok = IsOrdered(W[2], &Store2) && Store2 && S[0] == Plain && S[1] == 0xD5033BBFu && S[2] == PlainOf(W[2], 1) &&
                   BTargetOf(Stub + 12, S[3]) == (int64_t)PC + 12;
    if (!Ok) {
      printf("    fused stub at 0x%llx: %08x %08x %08x %08x %08x (expected LDUR; DMB ISH; STUR; B site+12; marker)\n", (unsigned long long)Stub, S[0],
             S[1], S[2], S[3], S[4]);
      return 0;
    }
    if (StubOut) {
      *StubOut = (uint64_t)Stub;
    }
    return 1;
  }
  const int Ok = Store ? (S[0] == 0xD5033BBFu && S[1] == Plain && S[3] == 0x0000FE58u) : (S[0] == Plain && S[1] == 0xD5033DBFu && S[3] == 0x0000FE57u);
  if (!Ok || BTargetOf(Stub + 8, S[2]) != (int64_t)PC + 4) {
    printf("    stub at 0x%llx: %08x %08x %08x %08x (expected %s)\n", (unsigned long long)Stub, S[0], S[1], S[2], S[3],
           Store ? "DMB ISH; STUR; B back; marker" : "LDUR; DMB LD; B back; marker");
    return 0;
  }
  if (StubOut) {
    *StubOut = (uint64_t)Stub;
  }
  return 1;
}

typedef struct {
  uint64_t Gpr[16];
  uint8_t Memory[0x1000];
  int Reason;
} Outcome;

static uint8_t* FormCode;
static uint8_t* FormData;

static void SetupForm(const Form* F, fexmac_x86_state* State) {
  for (int i = 0; i < 0x1000; ++i) {
    FormData[i] = (uint8_t)(i * 37 + 11);
  }
  for (int i = 0; i < 16; ++i) {
    State->gpr[i] = 0x0102030405060708ull * (uint64_t)(i + 1);
  }
  State->rip = (uint64_t)(uintptr_t)FormCode;
  State->gpr[RDI] = (uint64_t)(uintptr_t)FormData + 0x100 + (uint64_t)F->Misalign;
  State->gpr[RSI] = State->gpr[RDI];
  State->gpr[RCX] = 4;
  if (F->Code == PMovsq || F->Code == PMovsd || F->Code == PMovsw || F->Code == PStosq || F->Code == PStosd || F->Code == PStosw) {
    State->gpr[RDI] = (uint64_t)(uintptr_t)FormData + 0x800 + (uint64_t)F->Misalign;
    State->gpr[RCX] = 6;
  }
  if (F->Code == PRet) {
    /* The return address: a hlt at code + 0x100. */
    const uint64_t Target = (uint64_t)(uintptr_t)FormCode + 0x100;
    memcpy(FormData + 0x100 + F->Misalign, &Target, 8);
  }
  State->rflags = 0x202;
}

static Outcome RunForm(fexmac_thread* Thread, const Form* F) {
  fexmac_x86_state State = GetState(Thread);
  SetupForm(F, &State);
  SetState(Thread, &State);
  const fexmac_stop Stop = Run(Thread);
  Outcome O;
  memset(&O, 0, sizeof(O));
  O.Reason = Stop.reason;
  State = GetState(Thread);
  memcpy(O.Gpr, State.gpr, sizeof(O.Gpr));
  memcpy(O.Memory, FormData, sizeof(O.Memory));
  return O;
}

static int SameOutcome(const Outcome* A, const Outcome* B) {
  return A->Reason == B->Reason && !memcmp(A->Gpr, B->Gpr, sizeof(A->Gpr)) && !memcmp(A->Memory, B->Memory, sizeof(A->Memory));
}

static void PrepareFormMemory(void) {
  if (!FormCode) {
    FormCode = MapGuestMemory(0x4000);
    FormData = MapGuestMemory(0x4000);
  }
}

static void LoadForm(const Form* F) {
  memset(FormCode, 0xF4, 0x4000);
  memcpy(FormCode, F->Code, F->Length);
}

/* Every patchable form: the result is that of the same program with ordering off; the
 * first run takes the alignment fault and leaves, at each faulting access, the stub
 * shape (StubShapeAt); a second run takes no alignment fault and gives the same result. */
static void TestStubShapes(void) {
  InstallStubHandler();
  PrepareFormMemory();
  int Shapes = 0, Wanted = 0;
  for (size_t f = 0; f < sizeof(Forms) / sizeof(Forms[0]); ++f) {
    const Form* F = &Forms[f];
    LoadForm(F);
    fexmac_context* Ref = MakeContext(F->Options, 1);
    fexmac_thread* RT = CreateThreadAt(Ref, 0, 0);
    const Outcome Expected = RunForm(RT, F);
    fexmac_thread_destroy(RT);
    fexmac_context_destroy(Ref);

    fexmac_context* Context = MakeContext(F->Options, 0);
    fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
    uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
    fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
    ResetFaultPCs();
    const uint64_t Faults0 = atomic_load(&AlignmentFaults);
    const Outcome First = RunForm(Thread, F);
    const uint64_t Faults1 = atomic_load(&AlignmentFaults);
    fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
    const uint32_t Sites = atomic_load(&FaultPCCount);
    int Good = 0;
    for (uint32_t i = 0; i < Sites && i < 64; ++i) {
      Good += StubShapeAt(Thread, atomic_load(&FaultPCs[i]), NULL);
    }
    const Outcome Second = RunForm(Thread, F);
    const uint64_t Faults2 = atomic_load(&AlignmentFaults);
    const int Right = SameOutcome(&First, &Expected) && SameOutcome(&Second, &Expected) && Expected.Reason == FEXMAC_STOP_HALT;
    if (F->Patchable) {
      ++Wanted;
      const int Ok = Right && Sites >= 1 && Good == (int)Sites && Faults2 == Faults1 && Made1 - Made0 == Sites && Emulated1 == Emulated0;
      Shapes += Ok;
      Check(Ok, "%s: result as with ordering off (%s), %u alignment faults, %d with the stub shape, %llu stubs made, %llu emulated, second run "
                "%llu faults",
            F->Name, Right ? "yes" : "NO", Sites, Good, (unsigned long long)(Made1 - Made0), (unsigned long long)(Emulated1 - Emulated0),
            (unsigned long long)(Faults2 - Faults1));
    } else {
      Check(Right && Faults1 == Faults0 && Faults2 == Faults1, "%s: no slot form here; result as with ordering off (%s), no alignment fault (%llu)",
            F->Name, Right ? "yes" : "NO", (unsigned long long)(Faults2 - Faults0));
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
  Check(Shapes == Wanted, "%d of %d patchable forms were patched through a stub", Shapes, Wanted);
}

/* No stub can be made (the code buffer is full): the access is emulated every time, the
 * code is not changed (the slot stays a NOP, the access ordered), results are right. */
static void TestStubExhausted(void) {
  InstallStubHandler();
  PrepareFormMemory();
  static const int Pick[] = {0, 5, 8, 9, 13, 18, 21};
  int AllOk = 1;
  for (size_t k = 0; k < sizeof(Pick) / sizeof(Pick[0]); ++k) {
    const Form* F = &Forms[Pick[k]];
    LoadForm(F);
    fexmac_context* Ref = MakeContext(F->Options, 1);
    fexmac_thread* RT = CreateThreadAt(Ref, 0, 0);
    const Outcome Expected = RunForm(RT, F);
    fexmac_thread_destroy(RT);
    fexmac_context_destroy(Ref);

    fexmac_context* Context = MakeContext(F->Options, 0);
    fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
    /* Translate it with an aligned address first (no fault), then fill the buffer. */
    Form Aligned = *F;
    Aligned.Misalign = 0;
    (void)RunForm(Thread, &Aligned);
    uint64_t Used = 0, Usable = 0;
    fexmac_testing_code_buffer_use(Thread, &Used, &Usable);
    fexmac_testing_set_code_buffer_used(Thread, Usable);
    uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
    fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
    ResetFaultPCs();
    const uint64_t Faults0 = atomic_load(&AlignmentFaults);
    int Right = 1;
    for (int r = 0; r < 3; ++r) {
      const Outcome O = RunForm(Thread, F);
      Right &= SameOutcome(&O, &Expected);
    }
    const uint64_t Faults1 = atomic_load(&AlignmentFaults);
    fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
    int Unchanged = 1;
    for (uint32_t i = 0; i < atomic_load(&FaultPCCount) && i < 64; ++i) {
      const uint32_t* W = (const uint32_t*)(uintptr_t)atomic_load(&FaultPCs[i]);
      int Store = 0;
      Unchanged &= IsOrdered(W[0], &Store) && W[-1] == 0xD503201Fu;
    }
    const int Ok = Right && Unchanged && Made1 == Made0 && Emulated1 - Emulated0 == Faults1 - Faults0 && Faults1 - Faults0 >= 3;
    AllOk &= Ok;
    Check(Ok, "%s with the code buffer full: results right (%s), code unchanged (%s), %llu alignment faults, %llu emulated, %llu stubs",
          F->Name, Right ? "yes" : "NO", Unchanged ? "yes" : "NO", (unsigned long long)(Faults1 - Faults0),
          (unsigned long long)(Emulated1 - Emulated0), (unsigned long long)(Made1 - Made0));
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
  Check(AllOk, "no stub, no rewrite: every access emulated");
}

/* The order of the steps of making a stub, from the trace hook. */
static _Atomic uint64_t TraceLog[4096];
static _Atomic uint32_t TraceCount;
static void TraceStep(int Step, uintptr_t Address) {
  const uint32_t I = atomic_fetch_add(&TraceCount, 1);
  if (I < 4096) {
    atomic_store(&TraceLog[I], (uint64_t)Address << 4 | (uint64_t)Step);
  }
}

static void TestStubOrder(void) {
  InstallStubHandler();
  PrepareFormMemory();
  fexmac_testing_set_backpatch_trace(TraceStep);
  int Events = 0, InOrder = 0;
  for (size_t f = 0; f < sizeof(Forms) / sizeof(Forms[0]); ++f) {
    const Form* F = &Forms[f];
    if (!F->Patchable) {
      continue;
    }
    LoadForm(F);
    fexmac_context* Context = MakeContext(F->Options, 0);
    fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
    atomic_store(&TraceCount, 0);
    (void)RunForm(Thread, F);
    const uint32_t N = atomic_load(&TraceCount);
    for (uint32_t i = 0; i + 3 < N && i + 3 < 4096; i += 4) {
      ++Events;
      const uint64_t S1 = atomic_load(&TraceLog[i]), S2 = atomic_load(&TraceLog[i + 1]), S3 = atomic_load(&TraceLog[i + 2]),
                     S4 = atomic_load(&TraceLog[i + 3]);
      const uint64_t Stub = S1 >> 4, Slot = S3 >> 4;
      const int Ok = (S1 & 15) == 1 && (S2 & 15) == 2 && (S3 & 15) == 3 && (S4 & 15) == 4 && S2 >> 4 == Stub && S4 >> 4 == Slot &&
                     BTargetOf(Slot, *(const uint32_t*)(uintptr_t)Slot) == (int64_t)Stub;
      InOrder += Ok;
      if (!Ok) {
        printf("    %s: steps %llu %llu %llu %llu\n", F->Name, (unsigned long long)(S1 & 15), (unsigned long long)(S2 & 15),
               (unsigned long long)(S3 & 15), (unsigned long long)(S4 & 15));
      }
    }
    if (N % 4) {
      printf("    %s: %u trace steps (not whole stubs)\n", F->Name, N);
      ++Events;
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
  fexmac_testing_set_backpatch_trace(NULL);
  Check(Events > 0 && InOrder == Events,
        "every stub (%d of %d): written, its instruction cache synchronised, then the slot patched to it, then the slot's cache", InOrder,
        Events);
}

/* Many threads reach the same fresh translation's misaligned load and store at once
 * (start barrier), over many rounds with new code each time: one stub per access, the
 * others find it (reused), and every thread's sum is right. */
typedef struct {
  fexmac_context* Context;
  uint64_t RIP, RDI, RSI, RCXv;
  uint64_t RBX;
  _Atomic int* Arrived;
  int Total;
  int Reason;
} RacerArgs;

static void* Racer(void* Arg) {
  RacerArgs* A = Arg;
  fexmac_thread* Thread = CreateThreadAt(A->Context, A->RIP, 0);
  fexmac_x86_state State = GetState(Thread);
  State.gpr[RDI] = A->RDI;
  State.gpr[RSI] = A->RSI;
  State.gpr[RCX] = A->RCXv;
  State.gpr[RBX] = 0;
  SetState(Thread, &State);
  atomic_fetch_add(A->Arrived, 1);
  while (atomic_load(A->Arrived) < A->Total) {
  }
  const fexmac_stop Stop = Run(Thread);
  A->Reason = Stop.reason;
  A->RBX = GetState(Thread).gpr[RBX];
  fexmac_thread_destroy(Thread);
  return NULL;
}

static void TestStubConcurrent(void) {
  InstallStubHandler();
  enum { Threads = 8, Rounds = 200, Iterations = 2000 };
  fexmac_context* Context = MakeContext(OPT_SCALAR, 0);
  uint8_t* Code = MapGuestMemory((size_t)Rounds * 0x100);
  uint8_t* Data = MapGuestMemory(0x10000);
  const uint64_t Value = 0x1122334455667788ull;
  memcpy(Data + 12, &Value, 8);
  uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
  fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
  int Wrong = 0, Mismatch = 0, BadShape = 0;
  uint64_t Sites = 0;
  fexmac_thread* Probe = CreateThreadAt(Context, 0, 0);
  for (int r = 0; r < Rounds; ++r) {
    uint8_t* C = Code + (size_t)r * 0x100;
    memcpy(C, PLoop, sizeof(PLoop));
    _Atomic int Arrived = 0;
    RacerArgs Args[Threads];
    pthread_t H[Threads];
    uint64_t MadeBefore, R0, E0, MadeAfter, R1, E1;
    fexmac_testing_backpatch_counts(&MadeBefore, &R0, &E0);
    ResetFaultPCs();
    for (int t = 0; t < Threads; ++t) {
      Args[t] = (RacerArgs) {Context, (uint64_t)(uintptr_t)C, (uint64_t)(uintptr_t)Data + 12,
                             (uint64_t)(uintptr_t)Data + 0x1000 + (uint64_t)t * 0x100 + 4 + 8 * (uint64_t)(t & 1), Iterations, 0, &Arrived,
                             Threads, 0};
      pthread_create(&H[t], NULL, Racer, &Args[t]);
    }
    for (int t = 0; t < Threads; ++t) {
      pthread_join(H[t], NULL);
      Wrong += Args[t].Reason != FEXMAC_STOP_HALT || Args[t].RBX != Value * Iterations;
    }
    fexmac_testing_backpatch_counts(&MadeAfter, &R1, &E1);
    /* Distinct faulting accesses this round (threads that translated the copy at the same
     * moment may each have their own translation): each has exactly one stub. */
    uint64_t Distinct[64];
    uint32_t N = 0;
    for (uint32_t i = 0; i < atomic_load(&FaultPCCount) && i < 64; ++i) {
      const uint64_t PC = atomic_load(&FaultPCs[i]);
      int Seen = 0;
      for (uint32_t j = 0; j < N; ++j) {
        Seen |= Distinct[j] == PC;
      }
      if (!Seen) {
        Distinct[N++] = PC;
        BadShape += !StubShapeAt(Probe, PC, NULL);
      }
    }
    Sites += N;
    Mismatch += MadeAfter - MadeBefore != N;
  }
  fexmac_thread_destroy(Probe);
  fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
  /* Per round: the load (misaligned for all) and the store of half the threads
   * (rsi + 12: crossing 16 bytes, for odd t; the other half at +4, not crossing). */
  Check(Wrong == 0, "%d threads x %d rounds of a fresh translation, sums right (%d wrong)", Threads, Rounds, Wrong);
  Check(Mismatch == 0 && BadShape == 0 && Made1 - Made0 == Sites && Sites >= 2 * Rounds,
        "one stub per faulting access: %llu stubs for %llu distinct faulting accesses in %d rounds (%d rounds differ, %d bad shapes)",
        (unsigned long long)(Made1 - Made0), (unsigned long long)Sites, Rounds, Mismatch, BadShape);
  Check(Emulated1 == Emulated0, "nothing emulated (%llu)", (unsigned long long)(Emulated1 - Emulated0));
  printf("    faults that found the stub made by another thread: %llu\n", (unsigned long long)(Reused1 - Reused0));
  fexmac_context_destroy(Context);
}

/* A thread looping through a stub (misaligned load) is asked to stop again and again:
 * each stop leaves the state exact (rbx = iterations done x value), and running on
 * finishes with the right total. Signals (SIGUSR1) are sent to it meanwhile too. */
typedef struct {
  fexmac_thread* Thread;
  _Atomic int Stop;
  pthread_t Host;
} StopperArgs;

static _Atomic uint64_t Usr1Seen;
static void Usr1(int Signal) {
  (void)Signal;
  atomic_fetch_add(&Usr1Seen, 1);
}

static void* Stopper(void* Arg) {
  StopperArgs* A = Arg;
  while (!atomic_load(&A->Stop)) {
    fexmac_thread_request_stop(A->Thread);
    pthread_kill(A->Host, SIGUSR1);
    usleep(50 + arc4random_uniform(200));
  }
  return NULL;
}

static void TestStubStopAndSignals(void) {
  InstallStubHandler();
  signal(SIGUSR1, Usr1);
  fexmac_context* Context = MakeContext(OPT_SCALAR, 0);
  uint8_t* Code = MapGuestMemory(0x4000);
  uint8_t* Data = MapGuestMemory(0x10000);
  memcpy(Code, PLoop, sizeof(PLoop));
  const uint64_t Value = 3;
  memcpy(Data + 12, &Value, 8);
  const uint64_t Total = 30000000;
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, 0);
  fexmac_x86_state State = GetState(Thread);
  State.gpr[RDI] = (uint64_t)(uintptr_t)Data + 12;
  State.gpr[RSI] = (uint64_t)(uintptr_t)Data + 0x1000 + 12;
  State.gpr[RCX] = Total;
  State.gpr[RBX] = 0;
  SetState(Thread, &State);
  StopperArgs A = {Thread, 0, pthread_self()};
  pthread_t H;
  pthread_create(&H, NULL, Stopper, &A);
  int Stops = 0, Inexact = 0;
  fexmac_stop Stop;
  for (;;) {
    Stop = Run(Thread);
    if (Stop.reason != FEXMAC_STOP_REQUESTED) {
      break;
    }
    ++Stops;
    State = GetState(Thread);
    uint64_t Stored = 0;
    memcpy(&Stored, Data + 0x1000 + 12, 8);
    const uint64_t Done = Total - State.gpr[RCX];
    /* At an instruction boundary: rbx is Done x Value, or one more add ahead of rcx. */
    const int Exact = (State.gpr[RBX] == Done * Value || State.gpr[RBX] == (Done + 1) * Value) &&
                      (Stored == State.gpr[RBX] || Stored + Value == State.gpr[RBX]);
    Inexact += !Exact;
  }
  atomic_store(&A.Stop, 1);
  pthread_join(H, NULL);
  State = GetState(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT && State.gpr[RBX] == Total * Value,
        "the loop through a stub finished right (rbx %llu, want %llu) after %d stops and %llu signals", (unsigned long long)State.gpr[RBX],
        (unsigned long long)(Total * Value), Stops, (unsigned long long)atomic_load(&Usr1Seen));
  Check(Stops >= 20 && Inexact == 0, "every stop at an instruction boundary (%d of %d inexact)", Inexact, Stops);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* The sent-signal decoder reads the instruction at the interrupted pc; in a stub that is
 * the plain form of the site's access, with the same base register and offset: a signal
 * sent while the thread runs the stub's access is told apart as at the site. */
static void TestStubSentSignalDecode(void) {
  InstallStubHandler();
  PrepareFormMemory();
  int Checked = 0, Right = 0;
  for (int f = 0; f < 2; ++f) {
    const Form* F = &Forms[f == 0 ? 0 : 5]; /* load64, store64 */
    LoadForm(F);
    fexmac_context* Context = MakeContext(F->Options, 0);
    fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
    ResetFaultPCs();
    (void)RunForm(Thread, F);
    uint64_t Stub = 0;
    if (atomic_load(&FaultPCCount) >= 1 && StubShapeAt(Thread, atomic_load(&FaultPCs[0]), &Stub)) {
      const uint64_t Access = Stub + (f == 0 ? 0 : 4);
      const uint32_t W = *(const uint32_t*)(uintptr_t)Access;
      const int Rn = (int)((W >> 5) & 31);
      for (int Near = 0; Near < 2; ++Near) {
        struct __darwin_mcontext64 M;
        memset(&M, 0, sizeof(M));
        ucontext_t U;
        memset(&U, 0, sizeof(U));
        U.uc_mcontext = &M;
        M.__ss.__pc = Access;
        M.__es.__esr = 0x92000007u; /* a stale data abort, translation fault */
        M.__es.__far = 0;
        if (Rn < 29) {
          M.__ss.__x[Rn] = Near ? 8 : 0x7000000000ull;
        }
        siginfo_t Info;
        memset(&Info, 0, sizeof(Info));
        Info.si_signo = SIGSEGV;
        Info.si_code = SEGV_MAPERR;
        Info.si_addr = NULL;
        const int Sent = fexmac_testing_is_sent_signal(&Info, &U);
        ++Checked;
        Right += Sent == !Near;
      }
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
  Check(Checked == 4 && Right == 4, "at a stub's access, a sent signal is told from a fault at address 0 by its base register (%d of %d)", Right,
        Checked);
}

/* The code cache stores blocks as compiled, before any patch: a block loaded from it has
 * its NOP slot and its ordered access, and the first misaligned execution patches it
 * again (a new stub). */
static void TestStubCodeCache(void) {
  InstallStubHandler();
  PrepareFormMemory();
  char Dir[128];
  MakeTestTempDir(Dir, sizeof(Dir), "backpatch-cache");
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.options = ScalarOptions;
  Config.option_count = 1;
  Config.code_cache_enabled = 1;
  Config.code_cache_directory = Dir;
  fexmac_context* Context = NULL;
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    exit(2);
  }
  const Form* F = &Forms[0];
  LoadForm(F);
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)FormCode, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC), FEXMAC_OK,
              "registering the guest code");
  fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
  int Patched = 0, Fresh = 0, Rounds = 0;
  for (; Rounds < 20; ++Rounds) {
    ResetFaultPCs();
    (void)RunForm(Thread, F);
    if (atomic_load(&FaultPCCount) >= 1) {
      Fresh += 1;
      Patched += StubShapeAt(Thread, atomic_load(&FaultPCs[0]), NULL);
    }
    fexmac_invalidate(Context, (uint64_t)(uintptr_t)FormCode, 0x100);
  }
  fexmac_translation_counters C;
  fexmac_translation_counters_init(&C);
  fexmac_context_get_counters(Context, &C);
  Check(C.blocks_loaded >= (uint64_t)Rounds - 1, "translations after the first loaded from the code cache (%llu loaded, %llu compiled)",
        (unsigned long long)C.blocks_loaded, (unsigned long long)C.blocks_compiled);
  Check(Fresh == Rounds && Patched == Rounds, "every loaded copy faulted again and was patched through a new stub (%d, %d of %d)", Fresh,
        Patched, Rounds);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- cost: what one patch event costs, and running through a stub against the old
 * in-place form ----
 *
 *   fexmac_backpatch_test cost [--qos interactive|background]
 *
 * Patch event: a fresh translation of `mov rax, [rdi]` run once aligned (translated, no
 * fault), then misaligned twice: the first misaligned run takes the fault and patches,
 * the second runs the patched code; the difference of the two is the patch event (median
 * of 400). Steady state: PLoop (a misaligned 8-byte load per iteration, 20 million
 * iterations) through the patched code, against the same loop aligned (no patch), ns per
 * iteration, median of 7; and rep movsd with string ordering and misaligned elements (1
 * million elements per run), ns per element. */
static double Seconds(void) {
  return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9;
}
static int CompareDouble(const void* A, const void* B) {
  const double X = *(const double*)A, Y = *(const double*)B;
  return X < Y ? -1 : X > Y;
}
static double Median(double* V, int N) {
  qsort(V, (size_t)N, sizeof(double), CompareDouble);
  return V[N / 2];
}

/* The cost per access of each patched form against the same loop aligned (never patched),
 * one row per form: ns per access (per element for rep). */
static const uint8_t CStore[] = {0x48, 0x89, 0x1F, 0x48, 0xFF, 0xC3, 0x48, 0xFF, 0xC9, 0x75, 0xF5, 0xF4}; /* 1: mov [rdi], rbx; inc rbx; dec rcx; jnz 1b; hlt */
static const uint8_t CMovqLoad[] = {0xF3, 0x0F, 0x7E, 0x07, 0x66, 0x0F, 0xD4, 0xC8, 0x48, 0xFF, 0xC9, 0x75, 0xF3, 0xF4}; /* 1: movq xmm0, [rdi]; paddq xmm1, xmm0; dec rcx; jnz 1b */
static const uint8_t CMovqStore[] = {0x66, 0x0F, 0xD6, 0x0F, 0x66, 0x0F, 0xD4, 0xCA, 0x48, 0xFF, 0xC9, 0x75, 0xF3, 0xF4}; /* 1: movq [rdi], xmm1; paddq xmm1, xmm2; dec rcx; jnz 1b */
static const uint8_t CPushPop[] = {0x48, 0x8D, 0x67, 0x08, 0x53, 0x58, 0x48, 0xFF, 0xC9, 0x75, 0xF5, 0xF4}; /* 1: lea rsp, [rdi+8]; push rbx; pop rax; dec rcx; jnz 1b */
static const uint8_t CRepStosd[] = {0xF3, 0xAB, 0xF4}; /* rep stosd */
typedef struct {
  const char* Name;
  const uint8_t* Code;
  size_t Length;
  int Options;
  int Rep;         /* 1: rcx elements of a rep instruction, rsi/rdi set */
  int SrcMis, DstMis; /* offsets that make the access cross 16 bytes (0: aligned only) */
} CostForm;
static const CostForm CostForms[] = {
  {"8-byte load loop", PLoop, sizeof(PLoop), OPT_SCALAR, 0, 0, 12},
  {"8-byte store loop", CStore, sizeof(CStore), OPT_SCALAR, 0, 0, 12},
  {"push+pop loop (both patched)", CPushPop, sizeof(CPushPop), OPT_SCALAR, 0, 0, 12},
  {"movq load loop, VECTORTSOSPLIT=3", CMovqLoad, sizeof(CMovqLoad), OPT_VECTOR, 0, 0, 12},
  {"movq store loop, VECTORTSOSPLIT=3", CMovqStore, sizeof(CMovqStore), OPT_VECTOR, 0, 0, 12},
  {"rep movsd, source and destination misaligned (fused copy stub)", PMovsd, sizeof(PMovsd), OPT_STRING, 1, 2, 2},
  {"rep movsd, destination misaligned (store stub)", PMovsd, sizeof(PMovsd), OPT_STRING, 1, 0, 2},
  {"rep movsd, source misaligned (fused copy stub, store aligned)", PMovsd, sizeof(PMovsd), OPT_STRING, 1, 2, 0},
  {"rep stosd, destination misaligned (store stub)", CRepStosd, sizeof(CRepStosd), OPT_STRING, 1, 0, 2},
  {"rep movsd best full, both misaligned", PMovsd, sizeof(PMovsd), OPT_BEST, 1, 2, 2},
};

static int RunCost(int argc, char** argv) {
  qos_class_t Qos = QOS_CLASS_USER_INTERACTIVE;
  for (int i = 2; i < argc; ++i) {
    if (!strcmp(argv[i], "--qos") && i + 1 < argc) {
      Qos = !strcmp(argv[++i], "background") ? QOS_CLASS_BACKGROUND : QOS_CLASS_USER_INTERACTIVE;
    }
  }
  pthread_set_qos_class_self_np(Qos, 0);
  setvbuf(stdout, NULL, _IOLBF, 0);
  InstallStubHandler();
  enum { Events = 400 };
  fexmac_context* Context = MakeContext(OPT_SCALAR, 0);
  uint8_t* Code = MapGuestMemory((size_t)Events * 0x100 + 0x4000);
  uint8_t* Data = MapGuestMemory(0x400000);
  fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
  double Patch[Events];
  const uint64_t Faults0 = atomic_load(&AlignmentFaults);
  for (int e = 0; e < Events; ++e) {
    uint8_t* C = Code + (size_t)e * 0x100;
    memcpy(C, PLd64, sizeof(PLd64));
    double T[3];
    for (int r = 0; r < 3; ++r) {
      fexmac_x86_state State = GetState(Thread);
      State.rip = (uint64_t)(uintptr_t)C;
      State.gpr[RDI] = (uint64_t)(uintptr_t)Data + (r == 0 ? 16 : 12);
      SetState(Thread, &State);
      const double Start = Seconds();
      (void)Run(Thread);
      T[r] = Seconds() - Start;
    }
    Patch[e] = (T[1] - T[2]) * 1e6;
  }
  printf("patch event (first misaligned run minus the next): median %.2f us over %d fresh translations (%llu alignment faults)\n",
         Median(Patch, Events), Events, (unsigned long long)(atomic_load(&AlignmentFaults) - Faults0));
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);

  uint8_t* L = Code + (size_t)Events * 0x100;
  for (size_t f = 0; f < sizeof(CostForms) / sizeof(CostForms[0]); ++f) {
    const CostForm* F = &CostForms[f];
    double Result[2];
    for (int Mis = 0; Mis < 2; ++Mis) {
      /* A fresh context each time: the aligned run is never patched. */
      fexmac_context* C = MakeContext(F->Options, 0);
      fexmac_thread* T = CreateThreadAt(C, 0, 0);
      memset(L, 0xF4, 0x100);
      memcpy(L, F->Code, F->Length);
      /* rep: 400,000 dwords fit the 2 MB after the destination (second review, B7: a million ran
       * off the mapping halfway and the copy stopped with a fault). */
      const uint64_t N = F->Rep ? 400000 : 20000000;
      double V[7];
      for (int r = 0; r < 8; ++r) {
        fexmac_x86_state State = GetState(T);
        State.rip = (uint64_t)(uintptr_t)L;
        if (F->Rep) {
          State.gpr[RSI] = (uint64_t)(uintptr_t)Data + 0x1000 + (Mis ? (uint64_t)F->SrcMis : 0);
          State.gpr[RDI] = (uint64_t)(uintptr_t)Data + 0x200000 + (Mis ? (uint64_t)F->DstMis : 0);
        } else {
          State.gpr[RDI] = (uint64_t)(uintptr_t)Data + 0x100 + (Mis ? (uint64_t)F->DstMis : 16);
          State.gpr[RSI] = (uint64_t)(uintptr_t)Data + 0x1000; /* PLoop's store */
        }
        State.gpr[RCX] = N;
        State.rflags = 0x202;
        SetState(T, &State);
        const double Start = Seconds();
        const fexmac_stop Stop = Run(T);
        if (Stop.reason != FEXMAC_STOP_HALT) {
          fprintf(stderr, "cost: %s stopped with reason %d\n", F->Name, Stop.reason);
          return 1;
        }
        if (r > 0) {
          V[r - 1] = (Seconds() - Start) * 1e9 / (double)N;
        }
      }
      Result[Mis] = Median(V, 7);
      fexmac_thread_destroy(T);
      fexmac_context_destroy(C);
    }
    printf("cost: %-64s aligned %.3f ns, misaligned (patched) %.3f ns per %s (median of 7)\n", F->Name, Result[0], Result[1],
           F->Rep ? "element" : "iteration");
  }
  size_t Cpu = 0;
  pthread_cpu_number_np(&Cpu);
  printf("ran on CPU %zu at the end (%s)\n", Cpu, Qos == QOS_CLASS_BACKGROUND ? "background" : "user-interactive");
  return 0;
}

/* ---- threads-vm: what one thread lifetime leaves behind in the address space ---- */
#include <mach/mach.h>
#include <mach/mach_vm.h>
typedef struct {
  uint64_t Address, Size;
  uint32_t Tag, Protection;
} Region;
static size_t ListRegions(Region* Out, size_t Max) {
  size_t N = 0;
  mach_vm_address_t Address = 0;
  for (;;) {
    mach_vm_size_t Size = 0;
    natural_t Depth = 0;
    vm_region_submap_info_data_64_t Info;
    mach_msg_type_number_t Count = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(mach_task_self(), &Address, &Size, &Depth, (vm_region_recurse_info_t)&Info, &Count) != KERN_SUCCESS) {
      break;
    }
    if (N < Max) {
      Out[N++] = (Region) {Address, Size, Info.user_tag, (uint32_t)Info.protection};
    }
    Address += Size;
  }
  return N;
}
typedef struct {
  fexmac_context* Context;
  uint64_t RIP;
} LifetimeArgs;
static void* OneLifetime(void* Arg) {
  LifetimeArgs* A = Arg;
  fexmac_thread* T = CreateThreadAt(A->Context, A->RIP, 0);
  (void)Run(T);
  fexmac_thread_destroy(T);
  return NULL;
}
static int RunThreadsVM(int argc, char** argv) {
  int Cycles = 2000, OwnHostThread = 0;
  for (int i = 2; i < argc; ++i) {
    if (!strcmp(argv[i], "--cycles") && i + 1 < argc) {
      Cycles = atoi(argv[i + 1]);
    } else if (!strcmp(argv[i], "--pthread")) {
      OwnHostThread = 1; /* each lifetime on a new host thread, as an embedder's threads */
    }
  }
  setvbuf(stdout, NULL, _IOLBF, 0);
  fexmac_install_fault_handlers();
  fexmac_context* Context = MakeContext(OPT_SCALAR, 0);
  uint8_t* Code = MapGuestMemory(0x4000);
  Code[0] = 0xF4;
  /* Warm up: the first thread makes the code buffer. */
  for (int i = 0; i < 10; ++i) {
    fexmac_thread* T = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, 0);
    (void)Run(T);
    fexmac_thread_destroy(T);
  }
  enum { Max = 200000 };
  Region* Before = calloc(Max, sizeof(Region));
  Region* After = calloc(Max, sizeof(Region));
  const size_t NB = ListRegions(Before, Max);
  for (int i = 0; i < Cycles; ++i) {
    LifetimeArgs A = {Context, (uint64_t)(uintptr_t)Code};
    if (OwnHostThread) {
      pthread_t H;
      pthread_create(&H, NULL, OneLifetime, &A);
      pthread_join(H, NULL);
    } else {
      OneLifetime(&A);
    }
  }
  const size_t NA = ListRegions(After, Max);
  uint64_t SB = 0, SA = 0;
  for (size_t i = 0; i < NB; ++i) {
    SB += Before[i].Size;
  }
  for (size_t i = 0; i < NA; ++i) {
    SA += After[i].Size;
  }
  printf("%d thread lifetimes: regions %zu -> %zu, mapped %.1f MB -> %.1f MB (%.1f KB per lifetime)\n", Cycles, NB, NA, (double)SB / 1048576,
         (double)SA / 1048576, ((double)SA - (double)SB) / 1024 / Cycles);
  /* Per tag and size: what grew. */
  for (uint32_t Tag = 0; Tag < 256; ++Tag) {
    uint64_t B = 0, A = 0;
    size_t CB = 0, CA = 0;
    for (size_t i = 0; i < NB; ++i) {
      if (Before[i].Tag == Tag) {
        B += Before[i].Size;
        ++CB;
      }
    }
    for (size_t i = 0; i < NA; ++i) {
      if (After[i].Tag == Tag) {
        A += After[i].Size;
        ++CA;
      }
    }
    if (A != B || CA != CB) {
      printf("  tag %u: %zu regions %.1f MB -> %zu regions %.1f MB\n", Tag, CB, (double)B / 1048576, CA, (double)A / 1048576);
    }
  }
  /* New regions by size. */
  int Shown = 0;
  for (size_t i = 0; i < NA && Shown < 12; ++i) {
    int Old = 0;
    for (size_t j = 0; j < NB && !Old; ++j) {
      Old = Before[j].Address == After[i].Address && Before[j].Size == After[i].Size;
    }
    if (!Old) {
      printf("  new: 0x%llx size %llu tag %u prot %u\n", (unsigned long long)After[i].Address, (unsigned long long)After[i].Size, After[i].Tag,
             After[i].Protection);
      ++Shown;
    }
  }
  fexmac_context_destroy(Context);
  return 0;
}

/* A fault on the fused copy stub's store is the store's: rep movsq with string ordering,
 * source and destination both misaligned (the first element patches the fused stub), the
 * third element's destination across into a read-only page: the stop reports a write, at
 * the first byte of that page, with the registers of x86 (two elements done). The fault
 * differential does not compare the access kind; this does. */
static void TestStubFusedStoreFault(void) {
  InstallStubHandler();
  fexmac_context* Context = MakeContext(OPT_STRING, 0);
  uint8_t* Code = MapGuestMemory(0x4000);
  memcpy(Code, PMovsq, sizeof(PMovsq));
  const size_t Page = (size_t)getpagesize();
  uint8_t* Data = MapGuestMemory(4 * Page);
  uint8_t* ReadOnly = Data + 2 * Page;
  mprotect(ReadOnly, Page, PROT_READ);
  int Right = 0, Runs = 0;
  for (int Twice = 0; Twice < 2; ++Twice) {
    fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, 0);
    fexmac_x86_state State = GetState(Thread);
    State.gpr[RDI] = (uint64_t)(uintptr_t)ReadOnly - 20;          /* 12 mod 16: elements 1 and 2 cross 16 bytes, 3 crosses the page */
    State.gpr[RSI] = (uint64_t)(uintptr_t)Data + Page - 20;       /* the same misalignment */
    State.gpr[RCX] = 3;
    State.rflags = 0x202;
    SetState(Thread, &State);
    const fexmac_stop Stop = Run(Thread);
    State = GetState(Thread);
    const int Ok = Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.access == FEXMAC_ACCESS_WRITE &&
                   Stop.fault_address == (uint64_t)(uintptr_t)ReadOnly && State.gpr[RCX] == 1 &&
                   State.gpr[RDI] == (uint64_t)(uintptr_t)ReadOnly - 4 && State.rip == (uint64_t)(uintptr_t)Code;
    printf("    run %d: reason %d access %u address 0x%llx (page 0x%llx) rcx %llu rdi 0x%llx\n", Twice, Stop.reason, Stop.access,
           (unsigned long long)Stop.fault_address, (unsigned long long)(uintptr_t)ReadOnly, (unsigned long long)State.gpr[RCX],
           (unsigned long long)State.gpr[RDI]);
    Right += Ok;
    ++Runs;
    fexmac_thread_destroy(Thread);
  }
  Check(Right == Runs, "the fused stub's store fault reported as x86's write fault at the page, two elements done (%d of %d)", Right, Runs);
  fexmac_context_destroy(Context);
}

/* FusedStore's match (second review, B5): the load, then the store's slot, then the store
 * of the same register. The slot may be a NOP or the B to that store's own stub, never any
 * other B (a jump over the store). */
static void TestStubFusedMatch(void) {
  fexmac_context* Context = MakeContext(OPT_SCALAR, 0);
  fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
  static const uint32_t Nop[3] = {0xD9400043u, 0xD503201Fu, 0xD9000023u};      /* ldapur x3, [x2]; nop; stlur x3, [x1] */
  static const uint32_t OtherB[3] = {0xD9400043u, 0x14000040u, 0xD9000023u};   /* ldapur x3, [x2]; b +0x100; stlur x3, [x1] */
  static const uint32_t OtherReg[3] = {0xD9400043u, 0xD503201Fu, 0xD9000024u}; /* ... stlur x4, [x1] */
  static const uint32_t Size32[3] = {0xD9400043u, 0xD503201Fu, 0x99000023u};   /* ... stlur w3, [x1] */
  const int A = fexmac_testing_fused_store_matches(Thread, Nop), B = fexmac_testing_fused_store_matches(Thread, OtherB),
            C = fexmac_testing_fused_store_matches(Thread, OtherReg), D = fexmac_testing_fused_store_matches(Thread, Size32);
  Check(A == 1, "load; NOP; store of the same register: fused (%d)", A);
  Check(B == 0, "load; a B that is not the store's stub; store: not fused (%d)", B);
  Check(C == 0 && D == 0, "a store of another register or size: not fused (%d, %d)", C, D);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* Copies on fresh translations by eight threads at once (second review, B4): rep movsd with
 * the destination alone misaligned (a store stub), then with both misaligned (the fused
 * stub, which threads that fetched the old NOP must find again): every copy right, one
 * stub per faulting access, nothing emulated. A build that leaves the store site without a
 * stub, or does not recognise the fused stub on reuse, emulates. */
typedef struct {
  fexmac_context* Context;
  uint64_t RIP, RSI, RDI;
  _Atomic int* Arrived;
  int Total;
  int Halted;
} CopyRacer;
static void* RunCopyRacer(void* Arg) {
  CopyRacer* A = Arg;
  fexmac_thread* T = CreateThreadAt(A->Context, A->RIP, 0);
  fexmac_x86_state S = GetState(T);
  S.gpr[RSI] = A->RSI;
  S.gpr[RDI] = A->RDI;
  S.gpr[RCX] = 2000;
  S.rflags = 0x202;
  SetState(T, &S);
  atomic_fetch_add(A->Arrived, 1);
  while (atomic_load(A->Arrived) < A->Total) {
  }
  A->Halted = Run(T).reason == FEXMAC_STOP_HALT;
  fexmac_thread_destroy(T);
  return NULL;
}
static void TestStubCopyConcurrent(void) {
  InstallStubHandler();
  enum { Threads = 8, Rounds = 60 };
  fexmac_context* Context = MakeContext(OPT_STRING, 0);
  uint8_t* Code = MapGuestMemory((size_t)Rounds * 0x100);
  uint8_t* Data = MapGuestMemory((size_t)Threads * 0x10000);
  uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
  fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
  int Wrong = 0;
  for (int r = 0; r < Rounds; ++r) {
    uint8_t* C = Code + (size_t)r * 0x100;
    memcpy(C, PMovsd, sizeof(PMovsd));
    const int SrcMis = (r & 1) ? 2 : 0;
    _Atomic int Arrived = 0;
    CopyRacer A[Threads];
    pthread_t H[Threads];
    for (int t = 0; t < Threads; ++t) {
      uint8_t* Base = Data + (size_t)t * 0x10000;
      for (int i = 0; i < 0x4000; ++i) {
        Base[i] = (uint8_t)(i * 7 + t + r);
      }
      memset(Base + 0x8000, 0, 0x4000);
      A[t] = (CopyRacer) {Context, (uint64_t)(uintptr_t)C, (uint64_t)(uintptr_t)Base + (uint64_t)SrcMis,
                          (uint64_t)(uintptr_t)Base + 0x8000 + 2, &Arrived, Threads, 0};
      pthread_create(&H[t], NULL, RunCopyRacer, &A[t]);
    }
    for (int t = 0; t < Threads; ++t) {
      pthread_join(H[t], NULL);
      uint8_t* Base = Data + (size_t)t * 0x10000;
      Wrong += !A[t].Halted || memcmp(Base + 0x8000 + 2, Base + SrcMis, 2000 * 4) != 0;
    }
  }
  fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
  Check(Wrong == 0, "%d copies by %d threads on fresh translations right (%d wrong)", Threads * Rounds, Threads, Wrong);
  Check(Emulated1 == Emulated0 && Made1 > Made0, "nothing emulated (%llu), %llu stubs made, %llu faults found the stub made",
        (unsigned long long)(Emulated1 - Emulated0), (unsigned long long)(Made1 - Made0), (unsigned long long)(Reused1 - Reused0));
  fexmac_context_destroy(Context);
}

/* ======================================================================================
 * Round 5 integration: the stubs meet the guest-memory work (macos/wp-r5-memory).
 * ix-stub-byte-checked: a misaligned ordered access in a block that checks its guest bytes
 *   (a page moved to byte checks by a guest code write; a mixed 16K page): the stub is made,
 *   the results are those with ordering off, and a fault INSIDE the stub (the data moved to
 *   unregistered memory) reports the state the same program reports with ordering off (not
 *   taken for a byte check's fetch fault).
 * ix-stub-embedder-limit: the access goes through its stub and hits the embedder's limit
 *   (a write-watch for stores, no access for loads; and a misaligned atomic): handed to the
 *   embedder exactly once with the right access kind, the instruction runs again from its
 *   start, the stub is reused (no new alignment fault, no new stub), the result is right.
 * ix-stub-after-discard: after fexmac_memory_changed (+ _wait) and after a registration
 *   change of the code page, the next run takes the alignment fault again in a new
 *   translation and gets a new stub (the old patched block is not reached), results right,
 *   the stubs accounted in the code buffer.
 * ====================================================================================== */

static const int IxForms[] = {0, 5, 8, 9, 12, 18, 21}; /* load64 store64 push pop vector-load64-split rep-movsq rep-stosq */

static void IxRegister(fexmac_context* Context, int Mixed) {
  if (Mixed) {
    CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)FormCode, 0x1000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_ALLOW_UNENFORCED),
                FEXMAC_OK, "code: guest page 0 R+X");
    CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)FormCode + 0x1000, 0x3000,
                                  FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_ALLOW_UNENFORCED),
                FEXMAC_OK, "code: guest pages 1 to 3 R+W (a mixed host page)");
  } else {
    CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)FormCode, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC),
                FEXMAC_OK, "code RWX");
  }
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)FormData, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "data RW");
}

static uint8_t* IxHole;

/* The form's program with its data pointers moved to unregistered, inaccessible memory. */
static fexmac_stop RunFormInHole(fexmac_thread* Thread, const Form* F, fexmac_x86_state* After) {
  fexmac_x86_state State = GetState(Thread);
  SetupForm(F, &State);
  const uint64_t Shift = (uint64_t)(uintptr_t)IxHole - (uint64_t)(uintptr_t)FormData;
  State.gpr[RDI] += Shift;
  State.gpr[RSI] += Shift;
  SetState(Thread, &State);
  const fexmac_stop Stop = Run(Thread);
  *After = GetState(Thread);
  return Stop;
}

static void TestIxStubByteChecked(void) {
  InstallStubHandler();
  PrepareFormMemory();
  if (!IxHole) {
    IxHole = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  for (int Mixed = 0; Mixed < 2; ++Mixed) {
    for (size_t k = 0; k < sizeof(IxForms) / sizeof(IxForms[0]); ++k) {
      const Form* F = &Forms[IxForms[k]];
      LoadForm(F);
      if (!Mixed) {
        /* FormCode + 0x200: a guest store into its own code page (an identical byte): the
         * page holds a translation then, so it moves to byte checks. */
        static const uint8_t Move[] = {0xC6, 0x05, 0xF9, 0x00, 0x00, 0x00, 0xF4, 0xF4}; /* mov byte [rip+0xF9], 0xF4; hlt -> code+0x300 */
        memcpy(FormCode + 0x200, Move, sizeof(Move));
      }
      fexmac_context* Ref = MakeContext(F->Options, 1);
      fexmac_thread* RT = CreateThreadAt(Ref, 0, 0);
      const Outcome Expected = RunForm(RT, F);
      fexmac_x86_state RefFaultState;
      const fexmac_stop RefFault = RunFormInHole(RT, F, &RefFaultState);
      fexmac_thread_destroy(RT);
      fexmac_context_destroy(Ref);

      fexmac_context* Context = MakeContext(F->Options, 0);
      IxRegister(Context, Mixed);
      fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
      if (!Mixed) {
        Form Aligned = *F;
        Aligned.Misalign = 0;
        (void)RunForm(Thread, &Aligned); /* translated, no fault */
        fexmac_x86_state S = GetState(Thread);
        S.rip = (uint64_t)(uintptr_t)FormCode + 0x200;
        SetState(Thread, &S);
        const fexmac_stop M = Run(Thread);
        Check(M.reason == FEXMAC_STOP_HALT && fexmac_memory_code_write_count(Context) >= 1, "%s: the code page took a guest code write", F->Name);
      }
      const int Checked = fexmac_testing_code_checked(Context, (uint64_t)(uintptr_t)FormCode);
      fexmac_translation_counters C0;
      fexmac_translation_counters_init(&C0);
      fexmac_context_get_counters(Context, &C0);
      uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
      fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
      ResetFaultPCs();
      const uint64_t Faults0 = atomic_load(&AlignmentFaults);
      const Outcome First = RunForm(Thread, F);
      const uint64_t Faults1 = atomic_load(&AlignmentFaults);
      fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
      const uint32_t Sites = atomic_load(&FaultPCCount);
      int Good = 0;
      for (uint32_t i = 0; i < Sites && i < 64; ++i) {
        Good += StubShapeAt(Thread, atomic_load(&FaultPCs[i]), NULL);
      }
      const Outcome Second = RunForm(Thread, F);
      const uint64_t Faults2 = atomic_load(&AlignmentFaults);
      fexmac_translation_counters C1;
      fexmac_translation_counters_init(&C1);
      fexmac_context_get_counters(Context, &C1);
      fexmac_x86_state FaultState;
      const fexmac_stop Fault = RunFormInHole(Thread, F, &FaultState);
      const uint64_t Faults3 = atomic_load(&AlignmentFaults);
      const int Right = SameOutcome(&First, &Expected) && SameOutcome(&Second, &Expected);
      const int Stubbed = Sites >= 1 && Good == (int)Sites && Made1 - Made0 == Sites && Emulated1 == Emulated0 && Faults2 == Faults1 && Faults1 > Faults0;
      const int SameFault = Fault.reason == RefFault.reason && Fault.reason == FEXMAC_STOP_GUEST_FAULT && Fault.access == RefFault.access &&
                            Fault.fault_address == RefFault.fault_address && FaultState.rip == RefFaultState.rip &&
                            !memcmp(FaultState.gpr, RefFaultState.gpr, sizeof(FaultState.gpr)) && Fault.access != FEXMAC_ACCESS_EXECUTE &&
                            Faults3 == Faults2;
      Check(Checked == 1 && C1.blocks_byte_checked > C0.blocks_byte_checked,
            "%s, %s: the block checks its guest bytes (query %d, %llu byte-checked blocks made)", F->Name, Mixed ? "mixed page" : "moved page",
            Checked, (unsigned long long)(C1.blocks_byte_checked - C0.blocks_byte_checked));
      Check(Right && Stubbed, "%s, %s: result as with ordering off (%s), %u sites, %d with the stub shape, %llu stubs, second run no fault", F->Name,
            Mixed ? "mixed page" : "moved page", Right ? "yes" : "NO", Sites, Good, (unsigned long long)(Made1 - Made0));
      Check(SameFault, "%s, %s: a fault inside the stub reports what ordering off reports (stop %d/%d, access %u/%u, address %#llx/%#llx, rip %#llx/%#llx)",
            F->Name, Mixed ? "mixed page" : "moved page", Fault.reason, RefFault.reason, Fault.access, RefFault.access,
            (unsigned long long)Fault.fault_address, (unsigned long long)RefFault.fault_address, (unsigned long long)FaultState.rip,
            (unsigned long long)RefFaultState.rip);
      fexmac_thread_destroy(Thread);
      fexmac_context_destroy(Context);
    }
  }
}

static fexmac_context* IxLimitContext;
static uint64_t IxLimitPage;
static _Atomic int IxLimitHits;
static _Atomic int IxLimitAccess;
static void IxLimitHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* Context = (ucontext_t*)RawContext;
  const uint32_t ESR = Context->uc_mcontext->__es.__esr;
  const uint64_t PC = Context->uc_mcontext->__ss.__pc;
  if (fexmac_handle_fault(Signal, Info, RawContext)) {
    if ((ESR & 0x3F) == 0x21) {
      AlignmentHook(PC);
      atomic_fetch_add(&AlignmentFaults, 1);
    }
    return;
  }
  const uint64_t Address = (uint64_t)(uintptr_t)Info->si_addr;
  if (IxLimitPage && Address >= IxLimitPage && Address < IxLimitPage + 0x4000) {
    atomic_store(&IxLimitAccess, fexmac_fault_access(Signal, Info, RawContext));
    atomic_fetch_add(&IxLimitHits, 1);
    fexmac_memory_limit(IxLimitContext, IxLimitPage, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}

static const uint8_t PLockAdd[] = {0xF0, 0x48, 0x01, 0x07, 0xF4}; /* lock add [rdi], rax; hlt */
static const Form IxAtomic = FORM("lock-add-misaligned", PLockAdd, OPT_SCALAR, 12, 0);

/* Way 1: the library's handlers are installed over this one and chain to it. */
static void IxLimitHandlerChained(int Signal, siginfo_t* Info, void* RawContext) {
  const uint64_t Address = (uint64_t)(uintptr_t)Info->si_addr;
  if (IxLimitPage && Address >= IxLimitPage && Address < IxLimitPage + 0x4000) {
    atomic_store(&IxLimitAccess, fexmac_fault_access(Signal, Info, RawContext));
    atomic_fetch_add(&IxLimitHits, 1);
    fexmac_memory_limit(IxLimitContext, IxLimitPage, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}

static void IxStubEmbedderLimit(int Way);
static void TestIxStubEmbedderLimit(void) {
  IxStubEmbedderLimit(2);
}
static void TestIxStubEmbedderLimitChained(void) {
  IxStubEmbedderLimit(1);
}
static void IxStubEmbedderLimit(int Way) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = Way == 2 ? IxLimitHandler : IxLimitHandlerChained;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&Action.sa_mask);
  sigaction(SIGBUS, &Action, NULL);
  sigaction(SIGSEGV, &Action, NULL);
  if (Way == 1) {
    fexmac_install_fault_handlers();
  }
  PrepareFormMemory();
  for (size_t k = 0; k <= sizeof(IxForms) / sizeof(IxForms[0]); ++k) {
    const Form* F = k < sizeof(IxForms) / sizeof(IxForms[0]) ? &Forms[IxForms[k]] : &IxAtomic;
    const int StoreForm = F->Code == PSt64 || F->Code == PPush || F->Code == PMovsq || F->Code == PStosq || F->Code == PLockAdd;
    LoadForm(F);
    fexmac_context* Ref = MakeContext(F->Options, 1);
    fexmac_thread* RT = CreateThreadAt(Ref, 0, 0);
    const Outcome Expected = RunForm(RT, F);
    fexmac_thread_destroy(RT);
    fexmac_context_destroy(Ref);

    fexmac_context* Context = MakeContext(F->Options, 0);
    IxRegister(Context, 0);
    IxLimitContext = Context;
    fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
    uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1, Made2, Reused2, Emulated2;
    fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
    const Outcome First = RunForm(Thread, F); /* the stub is made (or, the atomic, emulated) */
    fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
    /* Second and third runs: the data limited by the embedder (a write-watch for stores, no
     * access for loads), set after the host wrote the data. Twice on the same thread: a
     * thread left marked as in the embedder's handler after the first would show in the
     * second. */
    fexmac_x86_state State;
    fexmac_stop Stop;
    int Hits = 0, Access = -1, HitsFirst = 0;
    uint64_t Faults0 = 0, Faults1 = 0;
    for (int Round = 0; Round < 2; ++Round) {
      State = GetState(Thread);
      SetupForm(F, &State);
      SetState(Thread, &State);
      atomic_store(&IxLimitHits, 0);
      atomic_store(&IxLimitAccess, -1);
      IxLimitPage = (uint64_t)(uintptr_t)FormData;
      CheckResult(fexmac_memory_limit(Context, IxLimitPage, 0x4000, StoreForm ? FEXMAC_PROT_READ : FEXMAC_PROT_NONE), FEXMAC_OK, "limit the data");
      if (Round == 0) {
        Faults0 = atomic_load(&AlignmentFaults);
      }
      Stop = Run(Thread);
      if (Round == 0) {
        Faults1 = atomic_load(&AlignmentFaults);
        HitsFirst = atomic_load(&IxLimitHits);
      }
      Hits = atomic_load(&IxLimitHits);
      Access = atomic_load(&IxLimitAccess);
      IxLimitPage = 0;
      fexmac_memory_limit(Context, (uint64_t)(uintptr_t)FormData, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      if (Stop.reason != FEXMAC_STOP_HALT) {
        break;
      }
    }
    Hits = Hits == 1 && HitsFirst == 1 ? 1 : Hits + 100 * HitsFirst;
    (void)Access;
    fexmac_testing_backpatch_counts(&Made2, &Reused2, &Emulated2);
    Outcome Second;
    memset(&Second, 0, sizeof(Second));
    Second.Reason = Stop.reason;
    State = GetState(Thread);
    memcpy(Second.Gpr, State.gpr, sizeof(Second.Gpr));
    memcpy(Second.Memory, FormData, sizeof(Second.Memory));
    const int WantAccess = StoreForm ? FEXMAC_ACCESS_WRITE : FEXMAC_ACCESS_READ;
    const int Atomic = F == &IxAtomic;
    Check(SameOutcome(&First, &Expected) && SameOutcome(&Second, &Expected),
          "%s: results as with ordering off, without and with the embedder's limit (%s, %s)", F->Name, SameOutcome(&First, &Expected) ? "yes" : "NO",
          SameOutcome(&Second, &Expected) ? "yes" : "NO");
    Check(Hits == 1 && Access == WantAccess, "%s: the limited access reached the embedder exactly once in each of two runs (%d: 100 x first + second when not), as a %s (%d)", F->Name, Hits,
          StoreForm ? "write" : "read", Access);
    if (!Atomic) {
      /* The access is the block's first instruction in the load, store, vector and string
       * forms: the instruction runs again from there and reaches the stub it already has.
       * In push and pop it follows `mov rsp, rdi`: running it again from its own start is a
       * new block entry, translated anew (unpatched), so its first run there takes the
       * alignment fault once more and gets its own stub; nothing is emulated either way. */
      const int MidBlock = F->Code == PPush || F->Code == PPop;
      const int Ok = Made1 > Made0 && Emulated2 == Emulated0 &&
                     (MidBlock ? (Made2 - Made1 <= 1 && (Way == 1 || Made2 - Made1 == Faults1 - Faults0)) : (Made2 == Made1 && Faults1 == Faults0));
      /* (Way 1: alignment faults are not counted here; the library's handler claims them.) */
      Check(Ok, "%s: through its stub: %llu made first; after the embedder's fault %llu made, %llu alignment faults (%s)", F->Name,
            (unsigned long long)(Made1 - Made0), (unsigned long long)(Made2 - Made1), (unsigned long long)(Faults1 - Faults0),
            MidBlock ? "a new block entry: at most one more" : "the same stub");
    } else {
      (void)Reused2;
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
  signal(SIGSEGV, SIG_DFL);
  signal(SIGBUS, SIG_DFL);
}

static void TestIxStubAfterDiscard(void) {
  InstallStubHandler();
  PrepareFormMemory();
  for (size_t k = 0; k < sizeof(IxForms) / sizeof(IxForms[0]); ++k) {
    const Form* F = &Forms[IxForms[k]];
    LoadForm(F);
    fexmac_context* Ref = MakeContext(F->Options, 1);
    fexmac_thread* RT = CreateThreadAt(Ref, 0, 0);
    const Outcome Expected = RunForm(RT, F);
    fexmac_thread_destroy(RT);
    fexmac_context_destroy(Ref);

    fexmac_context* Context = MakeContext(F->Options, 0);
    IxRegister(Context, 0);
    fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
    int Right = 1, Again = 1;
    uint64_t Stubs = 0, Used0 = 0, Used1 = 0, Usable = 0;
    fexmac_testing_code_buffer_use(Thread, &Used0, &Usable);
    for (int Step = 0; Step < 3; ++Step) {
      if (Step == 1) {
        mprotect(FormCode, 0x4000, PROT_READ | PROT_WRITE); /* the embedder rewrote it (same bytes) */
        fexmac_memory_changed(Context, (uint64_t)(uintptr_t)FormCode, 0x4000);
        fexmac_memory_changed_wait(Context);
      } else if (Step == 2) {
        fexmac_memory_protect(Context, (uint64_t)(uintptr_t)FormCode, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
        fexmac_memory_protect(Context, (uint64_t)(uintptr_t)FormCode, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
      }
      uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
      fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
      const uint64_t Faults0 = atomic_load(&AlignmentFaults);
      const Outcome O = RunForm(Thread, F);
      const uint64_t Faults1 = atomic_load(&AlignmentFaults);
      fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
      Right &= SameOutcome(&O, &Expected);
      Again &= Faults1 > Faults0 && Made1 - Made0 == Faults1 - Faults0 && Emulated1 == Emulated0;
      Stubs += Made1 - Made0;
    }
    fexmac_testing_code_buffer_use(Thread, &Used1, &Usable);
    Check(Right, "%s: results as with ordering off after each discard", F->Name);
    Check(Again, "%s: after fexmac_memory_changed and after a registration change, a new translation took the alignment fault again and got a new "
                 "stub (%llu stubs in 3 runs)",
          F->Name, (unsigned long long)Stubs);
    Check(Used1 >= Used0 + 16 * Stubs, "%s: the stubs are in the code buffer (%llu bytes used since the start)", F->Name,
          (unsigned long long)(Used1 - Used0));
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}

/* ======================================================================================
 * Merged review (round 5): the resume after an embedder fault in a stub must re-enter the
 * dispatcher (FillSRA), not the stub: the translator's FPCR bits (NEP) are cleared in the
 * context by DeliverToEmbedder, so a scalar SSE op after the access in the same block
 * loses xmm0's upper half if the thread returns into the stub (the put-back defect that
 * 02278d4fc fixed). Also: the access kind for the LOAD half of a fused copy stub.
 * ====================================================================================== */
static const uint8_t PLdAddsd[] = {0x48, 0x8B, 0x07, 0xF2, 0x0F, 0x58, 0xC1, 0xF4}; /* mov rax,[rdi]; addsd xmm0,xmm1; hlt */
static const uint8_t PMovsqAddsd[] = {0xF3, 0x48, 0xA5, 0xF2, 0x0F, 0x58, 0xC1, 0xF4}; /* rep movsq; addsd xmm0,xmm1; hlt */
static void RvStubEmbedderResume(int Way) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = Way == 2 ? IxLimitHandler : IxLimitHandlerChained;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&Action.sa_mask);
  sigaction(SIGBUS, &Action, NULL);
  sigaction(SIGSEGV, &Action, NULL);
  if (Way == 1) {
    fexmac_install_fault_handlers();
  }
  PrepareFormMemory();
  const Form Cases[] = {FORM("load64+addsd", PLdAddsd, OPT_SCALAR, 12, 1), FORM("load64+addsd-aligned", PLdAddsd, OPT_SCALAR, 0, 0),
                        FORM("rep-movsq+addsd", PMovsqAddsd, OPT_STRING, 12, 1)};
  for (size_t k = 0; k < sizeof(Cases) / sizeof(Cases[0]); ++k) {
    const Form* F = &Cases[k];
    for (int Limit = 0; Limit < 2; ++Limit) {
      /* Limit 0: no access (a load half faults: read); 1: read only (the store faults: write). */
      if (F->Code == PLdAddsd && Limit == 1) {
        continue;
      }
      LoadForm(F);
      fexmac_context* Context = MakeContext(F->Options, 0);
      IxRegister(Context, 0);
      IxLimitContext = Context;
      fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
      uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
      fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
      (void)RunForm(Thread, F); /* the stub is made */
      fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
      fexmac_x86_state State = GetState(Thread);
      SetupForm(F, &State);
      const double A = 1.5, B = 2.25, Sum = 3.75;
      memcpy(&State.xmm[0][0], &A, 8);
      State.xmm[0][1] = 0x1122334455667788ull;
      memcpy(&State.xmm[1][0], &B, 8);
      State.xmm[1][1] = 0x99ull;
      SetState(Thread, &State);
      atomic_store(&IxLimitHits, 0);
      atomic_store(&IxLimitAccess, -1);
      IxLimitPage = (uint64_t)(uintptr_t)FormData;
      fexmac_memory_limit(Context, IxLimitPage, 0x4000, Limit ? FEXMAC_PROT_READ : FEXMAC_PROT_NONE);
      const fexmac_stop Stop = Run(Thread);
      IxLimitPage = 0;
      fexmac_memory_limit(Context, (uint64_t)(uintptr_t)FormData, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      State = GetState(Thread);
      uint64_t SumBits;
      memcpy(&SumBits, &Sum, 8);
      const int Hits = atomic_load(&IxLimitHits), Access = atomic_load(&IxLimitAccess);
      const int Want = Limit ? FEXMAC_ACCESS_WRITE : FEXMAC_ACCESS_READ;
      Check(Stop.reason == FEXMAC_STOP_HALT && Hits == 1 && Access == Want,
            "%s, way %d, limit %s: halted (%d), one embedder fault (%d), access %d (want %d); %llu stubs made", F->Name, Way, Limit ? "R" : "none",
            Stop.reason, Hits, Access, Want, (unsigned long long)(Made1 - Made0));
      Check(State.xmm[0][0] == SumBits && State.xmm[0][1] == 0x1122334455667788ull,
            "%s, way %d, limit %s: addsd after the resumed access keeps xmm0's upper half (%#llx %#llx)", F->Name, Way, Limit ? "R" : "none",
            (unsigned long long)State.xmm[0][0], (unsigned long long)State.xmm[0][1]);
      fexmac_thread_destroy(Thread);
      fexmac_context_destroy(Context);
    }
  }
  signal(SIGSEGV, SIG_DFL);
  signal(SIGBUS, SIG_DFL);
}
static void TestRvStubEmbedderResume(void) {
  RvStubEmbedderResume(2);
}
static void TestRvStubEmbedderResumeChained(void) {
  RvStubEmbedderResume(1);
}

/* Merged review: a byte-checked block (mixed 16K page) that is split at a backward branch
 * and whose loop body has a rep movsq with both pointers misaligned (the fused copy stub). */
static const uint8_t PCopyLoop[] = {0x90, 0x4C, 0x89, 0xC6, 0x4C, 0x89, 0xCF, 0xB9, 0x06, 0x00, 0x00, 0x00, 0xF3, 0x48, 0xA5,
                                    0x48, 0xFF, 0xCB, 0x75, 0xED, 0xF4}; /* L: mov rsi,r8; mov rdi,r9; mov ecx,6; rep movsq; dec rbx; jnz L; hlt */
static Outcome RunCopyLoop(fexmac_thread* Thread) {
  fexmac_x86_state State = GetState(Thread);
  for (int i = 0; i < 0x1000; ++i) {
    FormData[i] = (uint8_t)(i * 37 + 11);
  }
  for (int i = 0; i < 16; ++i) {
    State.gpr[i] = 0x0102030405060708ull * (uint64_t)(i + 1);
  }
  State.rip = (uint64_t)(uintptr_t)FormCode;
  State.gpr[8] = (uint64_t)(uintptr_t)FormData + 0x100 + 12;
  State.gpr[9] = (uint64_t)(uintptr_t)FormData + 0x800 + 12;
  State.gpr[RBX] = 5;
  State.rflags = 0x202;
  SetState(Thread, &State);
  const fexmac_stop Stop = Run(Thread);
  Outcome O;
  memset(&O, 0, sizeof(O));
  O.Reason = Stop.reason;
  State = GetState(Thread);
  memcpy(O.Gpr, State.gpr, sizeof(O.Gpr));
  memcpy(O.Memory, FormData, sizeof(O.Memory));
  return O;
}
static void TestRvStubByteCheckedLoop(void) {
  InstallStubHandler();
  PrepareFormMemory();
  const int Sets[] = {OPT_STRING, OPT_BEST};
  for (int k = 0; k < 2; ++k) {
    memset(FormCode, 0xF4, 0x4000);
    memcpy(FormCode, PCopyLoop, sizeof(PCopyLoop));
    fexmac_context* Ref = MakeContext(Sets[k], 1);
    fexmac_thread* RT = CreateThreadAt(Ref, 0, 0);
    const Outcome Expected = RunCopyLoop(RT);
    fexmac_thread_destroy(RT);
    fexmac_context_destroy(Ref);
    fexmac_context* Context = MakeContext(Sets[k], 0);
    IxRegister(Context, 1);
    fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
    uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
    fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
    ResetFaultPCs();
    const Outcome First = RunCopyLoop(Thread);
    const Outcome Second = RunCopyLoop(Thread);
    fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
    const uint32_t Sites = atomic_load(&FaultPCCount);
    int Fused = 0;
    for (uint32_t i = 0; i < Sites && i < 64; ++i) {
      uint64_t Stub = 0;
      if (StubShapeAt(Thread, atomic_load(&FaultPCs[i]), &Stub) && ((const uint32_t*)(uintptr_t)Stub)[4] == 0x0000FE59u) {
        ++Fused;
      }
    }
    fexmac_translation_counters C;
    fexmac_translation_counters_init(&C);
    fexmac_context_get_counters(Context, &C);
    Check(fexmac_testing_code_checked(Context, (uint64_t)(uintptr_t)FormCode) == 1 && C.blocks_byte_checked > 0,
          "copy loop, set %d: byte-checked (%llu blocks)", Sets[k], (unsigned long long)C.blocks_byte_checked);
    Check(SameOutcome(&First, &Expected) && SameOutcome(&Second, &Expected), "copy loop, set %d: results as with ordering off (%s, %s)", Sets[k],
          SameOutcome(&First, &Expected) ? "yes" : "NO", SameOutcome(&Second, &Expected) ? "yes" : "NO");
    Check(Made1 > Made0 && Emulated1 == Emulated0 && Fused >= 1, "copy loop, set %d: %llu stubs, %d fused, %u faulting sites, %llu emulated", Sets[k],
          (unsigned long long)(Made1 - Made0), Fused, Sites, (unsigned long long)(Emulated1 - Emulated0));
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}

/* Merged review: stub memory over many patch-discard cycles (RV_CYCLES, default 1,000,000). */
#include <sys/resource.h>
static void TestRvStubDiscardCycles(void) {
  InstallStubHandler();
  PrepareFormMemory();
  const char* E = getenv("RV_CYCLES");
  const long Cycles = E ? atol(E) : 2000;
  const Form* F = &Forms[0]; /* load64, misaligned */
  LoadForm(F);
  fexmac_context* Context = MakeContext(F->Options, 0);
  IxRegister(Context, 0);
  fexmac_thread* Thread = CreateThreadAt(Context, 0, 0);
  uint64_t Made0, Reused0, Emulated0, Made1, Reused1, Emulated1;
  fexmac_testing_backpatch_counts(&Made0, &Reused0, &Emulated0);
  uint64_t MaxUsed = 0, MaxUsable = 0;
  int Wrong = 0;
  struct rusage R0, R1;
  getrusage(RUSAGE_SELF, &R0);
  for (long i = 0; i < Cycles; ++i) {
    fexmac_memory_changed(Context, (uint64_t)(uintptr_t)FormCode, 0x4000);
    fexmac_memory_changed_wait(Context);
    fexmac_x86_state State = GetState(Thread);
    SetupForm(F, &State);
    SetState(Thread, &State);
    const fexmac_stop Stop = Run(Thread);
    uint64_t Want;
    memcpy(&Want, FormData + 0x100 + F->Misalign, 8);
    Wrong += Stop.reason != FEXMAC_STOP_HALT || GetState(Thread).gpr[RAX] != Want;
    uint64_t Used = 0, Usable = 0;
    fexmac_testing_code_buffer_use(Thread, &Used, &Usable);
    if (Used > MaxUsed) MaxUsed = Used;
    if (Usable > MaxUsable) MaxUsable = Usable;
    if (i % 200000 == 0 || i == Cycles - 1) {
      getrusage(RUSAGE_SELF, &R1);
      printf("  cycle %ld: code buffer used %llu of %llu, max rss %ld MB\n", i, (unsigned long long)Used, (unsigned long long)Usable,
             (long)(R1.ru_maxrss >> 20));
      fflush(stdout);
    }
  }
  fexmac_testing_backpatch_counts(&Made1, &Reused1, &Emulated1);
  getrusage(RUSAGE_SELF, &R1);
  Check(Wrong == 0 && Made1 - Made0 >= (uint64_t)Cycles && Emulated1 == Emulated0,
        "%ld cycles: %d wrong, %llu stubs made, %llu emulated; max code buffer use %llu of %llu; max rss %ld -> %ld MB", Cycles, Wrong,
        (unsigned long long)(Made1 - Made0), (unsigned long long)(Emulated1 - Emulated0), (unsigned long long)MaxUsed,
        (unsigned long long)MaxUsable, (long)(R0.ru_maxrss >> 20), (long)(R1.ru_maxrss >> 20));
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

static const struct Subtest Subtests[] = {
  {"stub-shapes", TestStubShapes, 0, NULL, NULL, 0},
  {"stub-exhausted", TestStubExhausted, 0, NULL, NULL, 0},
  {"stub-order", TestStubOrder, 0, NULL, NULL, 0},
  {"stub-concurrent", TestStubConcurrent, 0, NULL, NULL, 0},
  {"stub-stop-and-signals", TestStubStopAndSignals, 0, NULL, NULL, 0},
  {"stub-sent-signal-decode", TestStubSentSignalDecode, 0, NULL, NULL, 0},
  {"stub-code-cache", TestStubCodeCache, 0, NULL, NULL, 0},
  {"stub-fused-store-fault", TestStubFusedStoreFault, 0, NULL, NULL, 0},
  {"stub-fused-match", TestStubFusedMatch, 0, NULL, NULL, 0},
  {"stub-copy-concurrent", TestStubCopyConcurrent, 0, NULL, NULL, 0},
  {"ix-stub-byte-checked", TestIxStubByteChecked, 0, NULL, NULL, 0},
  {"ix-stub-embedder-limit", TestIxStubEmbedderLimit, 0, NULL, NULL, 0},
  {"ix-stub-embedder-limit-chained", TestIxStubEmbedderLimitChained, 0, NULL, NULL, 0},
  {"ix-stub-after-discard", TestIxStubAfterDiscard, 0, NULL, NULL, 0},
  {"rv-stub-embedder-resume", TestRvStubEmbedderResume, 0, NULL, NULL, 0},
  {"rv-stub-embedder-resume-chained", TestRvStubEmbedderResumeChained, 0, NULL, NULL, 0},
  {"rv-stub-byte-checked-loop", TestRvStubByteCheckedLoop, 0, NULL, NULL, 0},
  {"rv-stub-discard-cycles", TestRvStubDiscardCycles, 0, NULL, NULL, 0},
};

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "gap")) {
    return RunGap(argc, argv);
  }
  if (argc > 1 && !strcmp(argv[1], "threads-vm")) {
    return RunThreadsVM(argc, argv);
  }
  if (argc > 1 && !strcmp(argv[1], "cost")) {
    return RunCost(argc, argv);
  }
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), 600);
}
