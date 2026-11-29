/* SPDX-License-Identifier: MIT */
/*
 * The misaligned back-patch (round 5, 1a): how the core makes an ordered (TSO) access
 * that crosses 16 bytes work, when the first execution takes an alignment fault, while
 * other threads may be executing the same translated code.
 *
 *   fexmac_backpatch_test gap --side load|store [--seconds N] [--qos interactive|background]
 *                             [--tso on|off] [--readers N] [--no-placement]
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
 * the flag newer than the data (forbidden under TSO).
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
  int StoreSide = 0, Seconds = 60, Readers = 3, Placement = 1, TsoOn = 1;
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
  printf("gap %s side, tso %s, %s, %d readers, placement %s (padding %d, block offset %d): %.0f s, rounds %llu, patch events %llu "
         "(straddling a 128-byte line %llu, no fault seen %llu), iterations %llu, forbidden %llu, cpus %s\n",
         StoreSide ? "store" : "load", TsoOn ? "on" : "off", Qos == QOS_CLASS_BACKGROUND ? "background" : "user-interactive", Readers,
         Placement ? "on" : "off", ChosenPad, ChosenPlacement, Now() - Start, (unsigned long long)Rounds, (unsigned long long)Patches,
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

static const struct Subtest Subtests[] = {
  {"placeholder", NULL, 0, NULL, NULL, 0},
};

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "gap")) {
    return RunGap(argc, argv);
  }
  return RunSubtests(argc, argv, Subtests, 0, 300);
}
