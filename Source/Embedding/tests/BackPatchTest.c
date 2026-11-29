/* SPDX-License-Identifier: MIT */
/*
 * The misaligned back-patch (round 5, 1a): how the core makes an ordered (TSO) access
 * that crosses 16 bytes work, when the first execution takes an alignment fault, while
 * other threads may be executing the same translated code.
 *
 *   fexmac_backpatch_test gap --side load|store [--seconds N] [--qos interactive|background]
 *                             [--tso on|off] [--readers N] [--no-placement] [--no-patch]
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
  Load(&C, RAX, RSI, 0); /* the flag: the access patched on the load side */
  Load(&C, RBX, RDI, 0);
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

  /* Writer: data = n, then flag = n. The data goes through xmm0 (movq): with scalar
   * ordering only (the default), a vector store is a plain STR, so nothing but the flag
   * store's own ordering keeps the two stores in order; an STLR data store would hold
   * them in order on this chip whatever the flag store is (measured: a barrier-less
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
  /* movq xmm0, r8 */
  E8(&C, 0x66);
  E8(&C, 0x49);
  E8(&C, 0x0F);
  E8(&C, 0x6E);
  E8(&C, 0xC0);
  /* movq [rdi], xmm0 */
  E8(&C, 0x66);
  E8(&C, 0x0F);
  E8(&C, 0xD6);
  E8(&C, 0x07);
  Store(&C, RSI, 0, R8); /* the flag: the access patched on the store side */
  Store(&C, R9, CELL_ITER, R8);
  RoundSwitch(&C, Top, WRITER);
  if (C.N > SLOT) {
    abort();
  }
}

/* ---- Alignment faults: the tool owns SIGBUS/SIGSEGV and hands them to the library ---- */

static _Atomic uint64_t AlignmentFaults;
static _Atomic uint64_t LastAlignmentPC;

static void FaultHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* Context = (ucontext_t*)RawContext;
  const uint32_t ESR = Context->uc_mcontext->__es.__esr;
  const uint64_t PC = Context->uc_mcontext->__ss.__pc;
  if (fexmac_handle_fault(Signal, Info, RawContext)) {
    if ((ESR & 0x3F) == 0x21) {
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
 * before). Returns the address of the pair's first instruction. */
static uint64_t PairStart(uint64_t PC) {
  const uint32_t Before = *(const uint32_t*)(uintptr_t)(PC - 4);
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
  int StoreSide = 0, Seconds = 60, Readers = 3, Placement = 1, TsoOn = 1, NoPatch = 0;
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

  const fexmac_option Options[] = {{"TSOENABLED", TsoOn ? "1" : "0"}};
  fexmac_context* Context = CreateContextWithOptions(Options, 1, NULL, NULL);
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
    T[i].Cell[CELL_FLAG / 8] = i == Count - 1 ? Dummy : Flag;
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
    Patcher->Cell[CELL_FLAG / 8] = Dummy;
    Patcher->Cell[CELL_ROUND / 8] = Round;
    if (!WaitCells(&Patcher, 1, CELL_ACK, Round, 10) || !WaitAdvance(&Patcher, 1, 64, 10)) {
      fprintf(stderr, "gap: patcher did not enter round %llu\n", (unsigned long long)Round);
      Failed = 1;
      break;
    }
    GapThread* Others[16];
    for (int i = 0; i < Count - 1; ++i) {
      Others[i] = &T[i];
      T[i].Cell[CELL_ROUND / 8] = Round;
    }
    if (!WaitCells(Others, Count - 1, CELL_ACK, Round, 10)) {
      fprintf(stderr, "gap: threads did not enter round %llu\n", (unsigned long long)Round);
      Failed = 1;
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
    Patcher->Cell[CELL_FLAG / 8] = Dummy + 12;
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
      const uint64_t Pair = PairStart(atomic_load(&LastAlignmentPC));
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
  printf("gap %s side, tso %s, %s, %d readers,%s placement %s (padding %d, block offset %d): %.0f s, rounds %llu, patch events %llu "
         "(straddling a 128-byte line %llu, no fault seen %llu), iterations %llu, forbidden %llu, cpus %s\n",
         StoreSide ? "store" : "load", TsoOn ? "on" : "off", Qos == QOS_CLASS_BACKGROUND ? "background" : "user-interactive", Readers,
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
  const uint32_t Plain = (Store ? 0x38000000u : 0x38400000u) | (W[0] & 0xC0000000u) |
                         (((W[0] & 0x3FE00C00u) == 0x19400000u || (W[0] & 0x3FE00C00u) == 0x19000000u) ? (W[0] & 0x001FF000u) : 0) |
                         (W[0] & 0x3FFu);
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
  uint8_t* Data = MapGuestMemory(0x100000);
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
  const uint64_t PatchFaults = atomic_load(&AlignmentFaults) - Faults0;
  printf("patch event (first misaligned run minus the next): median %.2f us over %d fresh translations (%llu alignment faults)\n",
         Median(Patch, Events), Events, (unsigned long long)PatchFaults);

  uint8_t* L = Code + (size_t)Events * 0x100;
  memcpy(L, PLoop, sizeof(PLoop));
  const uint64_t N = 20000000;
  for (int Mis = 0; Mis < 2; ++Mis) {
    double V[7];
    for (int r = 0; r < 8; ++r) {
      fexmac_x86_state State = GetState(Thread);
      State.rip = (uint64_t)(uintptr_t)L;
      State.gpr[RDI] = (uint64_t)(uintptr_t)Data + (Mis ? 12 : 16);
      State.gpr[RSI] = (uint64_t)(uintptr_t)Data + 0x1000;
      State.gpr[RCX] = N;
      SetState(Thread, &State);
      const double Start = Seconds();
      (void)Run(Thread);
      if (r > 0) {
        V[r - 1] = (Seconds() - Start) * 1e9 / (double)N;
      }
    }
    printf("load loop, %s: median %.3f ns per iteration (7 runs)\n", Mis ? "misaligned (patched)" : "aligned (not patched)", Median(V, 7));
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);

  fexmac_context* SContext = MakeContext(OPT_STRING, 0);
  fexmac_thread* SThread = CreateThreadAt(SContext, 0, 0);
  memcpy(L, PMovsd, sizeof(PMovsd));
  const uint64_t Elements = 1000000;
  uint8_t* Src = MapGuestMemory(Elements * 4 + 0x1000);
  uint8_t* Dst = MapGuestMemory(Elements * 4 + 0x1000);
  for (int Mis = 0; Mis < 2; ++Mis) {
    double V[7];
    for (int r = 0; r < 8; ++r) {
      fexmac_x86_state State = GetState(SThread);
      State.rip = (uint64_t)(uintptr_t)L;
      State.gpr[RSI] = (uint64_t)(uintptr_t)Src + (Mis ? 2 : 0);
      State.gpr[RDI] = (uint64_t)(uintptr_t)Dst + (Mis ? 2 : 0);
      State.gpr[RCX] = Elements;
      SetState(SThread, &State);
      const double Start = Seconds();
      (void)Run(SThread);
      if (r > 0) {
        V[r - 1] = (Seconds() - Start) * 1e9 / (double)Elements;
      }
    }
    printf("rep movsd, string ordering, %s: median %.3f ns per element (7 runs of %llu)\n",
           Mis ? "elements at 2 mod 4 (one in four crosses 16 bytes: patched)" : "aligned elements", Median(V, 7),
           (unsigned long long)Elements);
  }
  size_t Cpu = 0;
  pthread_cpu_number_np(&Cpu);
  printf("ran on CPU %zu at the end (%s)\n", Cpu, Qos == QOS_CLASS_BACKGROUND ? "background" : "user-interactive");
  fexmac_thread_destroy(SThread);
  fexmac_context_destroy(SContext);
  return 0;
}

static const struct Subtest Subtests[] = {
  {"stub-shapes", TestStubShapes, 0, NULL, NULL, 0},
  {"stub-exhausted", TestStubExhausted, 0, NULL, NULL, 0},
  {"stub-order", TestStubOrder, 0, NULL, NULL, 0},
  {"stub-concurrent", TestStubConcurrent, 0, NULL, NULL, 0},
  {"stub-stop-and-signals", TestStubStopAndSignals, 0, NULL, NULL, 0},
  {"stub-sent-signal-decode", TestStubSentSignalDecode, 0, NULL, NULL, 0},
  {"stub-code-cache", TestStubCodeCache, 0, NULL, NULL, 0},
};

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "gap")) {
    return RunGap(argc, argv);
  }
  if (argc > 1 && !strcmp(argv[1], "cost")) {
    return RunCost(argc, argv);
  }
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), 600);
}
