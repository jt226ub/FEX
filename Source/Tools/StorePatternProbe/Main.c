// SPDX-License-Identifier: MIT
//
// StorePatternProbe: which store streams behind a barrier stall on Apple's fast cores, and
// what avoids it. Round 3, task A (after the independent review of CopyKernelProbe's
// explanation). Native arm64, standalone, not linked against FEX.
//
// Every kernel writes a pre-touched buffer of SIZE bytes in 128-byte cache lines
// (hw.cachelinesize is 128 on the M6) with 16-byte vector stores, most of them as the
// JIT emits an ordered vector store (dmb ish; str q). The figure is nanoseconds per 16
// bytes written (wall time; core types run at different clocks), median of --reps
// samples taken on the requested core type (a sample counts only if it started and ended
// on a CPU of that type). Kernels:
//   plain          8 x str q per line, no barrier
//   full           8 x (dmb ish; str q) per line, ascending: the dense ordered stream
//   full-desc      lines descending, slots 7..0
//   full-shuffle   all 8 slots of each line, in the order 0,4,1,5,2,6,3,7
//   seven          slots 0-6 of each line (the last 16 bytes never written)
//   half           slots 0-3 (the lower 64 bytes)
//   one            slot 0 only
//   stp            4 x (dmb ish; stp q, q) per line (32-byte stores)
//   alt-lines      full lines, every other line
//   bar-per-line   dmb ish once per line, then 8 plain str q (unsound; the shape only)
//   ld-first       ldr x of the line, then full
//   pld-first      prfm pldl1keep of the line, then full
//   zva-first      dc zva of the line's two 64-byte blocks, then full
//   pld0 / pst0    before each store's dmb: prfm pldl1keep / pstl1keep of the store's own address
//   pldD / pstD    the same D bytes ahead (D = 64, 128, 256)
//   slot0-pass     slot 0 of every line, then (a second loop) slots 1-7 of every line
//   rest-pass      slots 1-7 of every line only (slot 0 left as the previous kernel wrote it)
//   stlur          the full line as 16 x stlur x (release stores, no barrier; tears 16 bytes)
//   full64         full, but 64 bytes per loop iteration (a line's stores in two iterations)
//   full64-ld      full64 with an unrelated load (one word that stays in L1) after each 4 stores
//   full-ld        full (128 bytes per iteration) with that load after each 4 stores
//   f64-pstD/pldD  full64 with a prefetch of the store's own address (D = 0) or D bytes
//                  ahead before each store's barrier; -once: one prefetch per 64 bytes
//   half64/three64/one64  64 bytes per iteration, slots 0-1 / 0-2 / 0 of every 64 bytes
//   full64-padN    full64 with N nops in the loop body (instruction-side size)
//   mid-add        full, with the base register advanced by 64 between the line's halves (and back)
//   mid-branch     full, with a taken branch between the line's halves
//   cond-mid       full, with an always-taken conditional branch (cbnz) between the halves;
//                  cond-mid-nt the same never taken (cbz)
//   full32         full at 32 bytes per iteration; full256: two lines per iteration
//   jit-addr       full, each store's address computed into a register first (as the JIT does)
//
//   StorePatternProbe [--type super|perf|eff|any] [--sizes 32K,1M,64M] [--reps N] [--ms T] [--only k,k] [--zero]
//
// By default every call stores a new value (so no store ever writes the value already in
// memory); --zero stores 0 every time (after the first pass, every store is "silent").
//
// Build: clang -O2 -mcpu=apple-m1 -o StorePatternProbe Source/Tools/StorePatternProbe/Main.c
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include <pthread/qos.h>

typedef uint64_t (*Fn)(uint64_t Lines, uint8_t* B); // returns 16-byte units written

// The value every store writes. --zero keeps it 0 (so after the first pass every store
// rewrites the value already in memory); otherwise it changes on every call, so no store
// ever writes the value already there.
static uint64_t Val = 1;
static int ZeroData;
static uint64_t NextVal(void) {
  return ZeroData ? 0 : ++Val;
}

#define BAR "dmb ish\n"
#define S(o) "str q0, [x11, #" #o "]\n"
#define BS(o) BAR S(o)
#define FULL8 BS(0) BS(16) BS(32) BS(48) BS(64) BS(80) BS(96) BS(112)
#define LOOP_ASC(Name, Pre, Body, Units)                                                                                    \
  __attribute__((noinline)) static uint64_t Name(uint64_t Lines, uint8_t* B) {                                              \
    const uint64_t V = NextVal();                                                                                            \
    __asm__ volatile("dup v0.2d, %[v]\nmov x9, %[v]\nmov x11, %[b]\nmov x13, %[n]\n.p2align 6\n1:\n" Pre Body                \
                     "add x11, x11, #128\nsubs x13, x13, #1\nb.ne 1b\n"                                                       \
                     :                                                                                                      \
                     : [b] "r"(B), [n] "r"(Lines), [v] "r"(V)                                                               \
                     : "x9", "x10", "x11", "x13", "v0", "memory", "cc");                                                    \
    return Lines * (Units);                                                                                                 \
  }
LOOP_ASC(KPlain, "", S(0) S(16) S(32) S(48) S(64) S(80) S(96) S(112), 8)
LOOP_ASC(KFull, "", FULL8, 8)
LOOP_ASC(KShuffle, "", BS(0) BS(64) BS(16) BS(80) BS(32) BS(96) BS(48) BS(112), 8)
LOOP_ASC(KSeven, "", BS(0) BS(16) BS(32) BS(48) BS(64) BS(80) BS(96), 7)
LOOP_ASC(KHalf, "", BS(0) BS(16) BS(32) BS(48), 4)
LOOP_ASC(KOne, "", BS(0), 1)
LOOP_ASC(KStp, "", BAR "stp q0, q0, [x11]\n" BAR "stp q0, q0, [x11, #32]\n" BAR "stp q0, q0, [x11, #64]\n" BAR "stp q0, q0, [x11, #96]\n", 8)
LOOP_ASC(KBarPerLine, BAR, S(0) S(16) S(32) S(48) S(64) S(80) S(96) S(112), 8)
LOOP_ASC(KLdFirst, "ldr x10, [x11]\n", FULL8, 8)
LOOP_ASC(KPldFirst, "prfm pldl1keep, [x11]\n", FULL8, 8)
LOOP_ASC(KZvaFirst, "dc zva, x11\nadd x9, x11, #64\ndc zva, x9\n", FULL8, 8)
#define PS(Kind, D, o) "prfm " Kind ", [x11, #(" #o "+" #D ")]\n" BS(o)
#define PF8(Kind, D) PS(Kind, D, 0) PS(Kind, D, 16) PS(Kind, D, 32) PS(Kind, D, 48) PS(Kind, D, 64) PS(Kind, D, 80) PS(Kind, D, 96) PS(Kind, D, 112)
LOOP_ASC(KPld0, "", PF8("pldl1keep", 0), 8)
LOOP_ASC(KPst0, "", PF8("pstl1keep", 0), 8)
LOOP_ASC(KPld64, "", PF8("pldl1keep", 64), 8)
LOOP_ASC(KPst64, "", PF8("pstl1keep", 64), 8)
LOOP_ASC(KPld128, "", PF8("pldl1keep", 128), 8)
LOOP_ASC(KPst128, "", PF8("pstl1keep", 128), 8)
LOOP_ASC(KPld256, "", PF8("pldl1keep", 256), 8)
LOOP_ASC(KPst256, "", PF8("pstl1keep", 256), 8)
LOOP_ASC(KRest, "", BS(16) BS(32) BS(48) BS(64) BS(80) BS(96) BS(112), 7)
#define SL(o) "stlur x9, [x11, #" #o "]\n"
LOOP_ASC(KStlur, "", SL(0) SL(8) SL(16) SL(24) SL(32) SL(40) SL(48) SL(56) SL(64) SL(72) SL(80) SL(88) SL(96) SL(104) SL(112) SL(120), 8)

// The full ordered stream at 64 bytes per loop iteration (a line's 8 stores in two
// iterations, as in CopyKernelProbe and in the review's probe), plain and with an unrelated
// load that hits L1 (a fixed word of the stack) after every 4 stores; and at 128 bytes per
// iteration with that load.
#define LOOP64(Name, Mid)                                                                                                    \
  __attribute__((noinline)) static uint64_t Name(uint64_t Lines, uint8_t* B) {                                              \
    const uint64_t V = NextVal();                                                                                            \
    uint64_t Word = 0;                                                                                                       \
    __asm__ volatile("dup v0.2d, %[v]\nmov x11, %[b]\nlsl x13, %[n], #1\n.p2align 6\n1:\n" BS(0) BS(16) BS(32) BS(48) Mid   \
                     "add x11, x11, #64\nsubs x13, x13, #1\nb.ne 1b\n"                                                         \
                     :                                                                                                      \
                     : [b] "r"(B), [n] "r"(Lines), [v] "r"(V), [w] "r"(&Word)                                               \
                     : "x10", "x11", "x13", "v0", "memory", "cc");                                                         \
    return Lines * 8;                                                                                                        \
  }
LOOP64(KFull64, "")
LOOP64(KFull64Ld, "ldr x10, [%[w]]\n")
#define NOP8 "nop\nnop\nnop\nnop\nnop\nnop\nnop\nnop\n"
LOOP64(KFull64Pad8, NOP8)
// 64 bytes per iteration, writing only part of each 64 bytes (each store instruction still
// advances by 64): slots 0-1 (half of every line written), and slot 0 only.
#define LOOP64P(Name, Body, Units)                                                                                           \
  __attribute__((noinline)) static uint64_t Name(uint64_t Lines, uint8_t* B) {                                              \
    const uint64_t V = NextVal();                                                                                            \
    __asm__ volatile("dup v0.2d, %[v]\nmov x11, %[b]\nlsl x13, %[n], #1\n.p2align 6\n1:\n" Body                               \
                     "add x11, x11, #64\nsubs x13, x13, #1\nb.ne 1b\n"                                                         \
                     :                                                                                                      \
                     : [b] "r"(B), [n] "r"(Lines), [v] "r"(V)                                                               \
                     : "x11", "x13", "v0", "memory", "cc");                                                                \
    return Lines * (Units);                                                                                                  \
  }
LOOP64P(KHalf64, BS(0) BS(16), 4)
LOOP64P(KOne64, BS(0), 2)
LOOP64P(KThree64, BS(0) BS(16) BS(32), 6)
// The stalling 64-byte loop with a prefetch before each store's barrier, of the store's own
// address (D = 0) or D bytes ahead, load or store intent.
#define P64(Kind, D, o) "prfm " Kind ", [x11, #(" #o "+" #D ")]\n" BS(o)
#define PF4(Kind, D) P64(Kind, D, 0) P64(Kind, D, 16) P64(Kind, D, 32) P64(Kind, D, 48)
LOOP64P(KF64Pst0, PF4("pstl1keep", 0), 8)
LOOP64P(KF64Pld0, PF4("pldl1keep", 0), 8)
LOOP64P(KF64Pst64, PF4("pstl1keep", 64), 8)
LOOP64P(KF64Pst128, PF4("pstl1keep", 128), 8)
LOOP64P(KF64Pst256, PF4("pstl1keep", 256), 8)
LOOP64P(KF64Pld256, PF4("pldl1keep", 256), 8)
// Only one prefetch per 64 bytes (before the first store), own address or 256 ahead.
LOOP64P(KF64Pst0Once, "prfm pstl1keep, [x11]\n" BS(0) BS(16) BS(32) BS(48), 8)
LOOP64P(KF64Pst256Once, "prfm pstl1keep, [x11, #256]\n" BS(0) BS(16) BS(32) BS(48), 8)
LOOP64(KFull64Pad32, NOP8 NOP8 NOP8 NOP8)
LOOP64(KFull64Pad64, NOP8 NOP8 NOP8 NOP8 NOP8 NOP8 NOP8 NOP8)
__attribute__((noinline)) static uint64_t KFullLd(uint64_t Lines, uint8_t* B) {
  const uint64_t V = NextVal();
  uint64_t Word = 0;
  __asm__ volatile("dup v0.2d, %[v]\nmov x11, %[b]\nmov x13, %[n]\n.p2align 6\n1:\n" BS(0) BS(16) BS(32) BS(48) "ldr x10, [%[w]]\n" BS(64)
                     BS(80) BS(96) BS(112) "ldr x10, [%[w]]\nadd x11, x11, #128\nsubs x13, x13, #1\nb.ne 1b\n"
                   :
                   : [b] "r"(B), [n] "r"(Lines), [v] "r"(V), [w] "r"(&Word)
                   : "x10", "x11", "x13", "v0", "memory", "cc");
  return Lines * 8;
}

// What about the 64-byte loop matters: the base register advanced in the middle of a line
// (no branch), a taken branch in the middle of a line (same base), 32 bytes per iteration,
// and two lines (256 bytes) per iteration.
LOOP_ASC(KMidAdd, "", BS(0) BS(16) BS(32) BS(48) "add x11, x11, #64\n" BS(0) BS(16) BS(32) BS(48) "sub x11, x11, #64\n", 8)
LOOP_ASC(KCondMid, "", BS(0) BS(16) BS(32) BS(48) "cbnz x13, 2f\nnop\n2:\n" BS(64) BS(80) BS(96) BS(112), 8)
LOOP_ASC(KCondMidNT, "", BS(0) BS(16) BS(32) BS(48) "cbz x13, 2f\nnop\n2:\n" BS(64) BS(80) BS(96) BS(112), 8)
LOOP_ASC(KMidBranch, "", BS(0) BS(16) BS(32) BS(48) "b 2f\n2:\n" BS(64) BS(80) BS(96) BS(112), 8)
__attribute__((noinline)) static uint64_t KFull32(uint64_t Lines, uint8_t* B) {
  const uint64_t V = NextVal();
  __asm__ volatile("dup v0.2d, %[v]\nmov x11, %[b]\nlsl x13, %[n], #2\n.p2align 6\n1:\n" BS(0) BS(16) "add x11, x11, #32\nsubs x13, x13, #1\nb.ne 1b\n"
                   :
                   : [b] "r"(B), [n] "r"(Lines), [v] "r"(V)
                   : "x11", "x13", "v0", "memory", "cc");
  return Lines * 8;
}
__attribute__((noinline)) static uint64_t KFull256(uint64_t Lines, uint8_t* B) {
  const uint64_t V = NextVal();
  __asm__ volatile("dup v0.2d, %[v]\nmov x11, %[b]\nlsr x13, %[n], #1\n.p2align 6\n1:\n" FULL8 BS(128) BS(144) BS(160) BS(176) BS(192) BS(208)
                     BS(224) BS(240) "add x11, x11, #256\nsubs x13, x13, #1\nb.ne 1b\n"
                   :
                   : [b] "r"(B), [n] "r"(Lines), [v] "r"(V)
                   : "x11", "x13", "v0", "memory", "cc");
  return (Lines / 2) * 16;
}
// The full line with each store's address computed into its own register first, as the
// JIT does (add x20, base, index, lsl #3; dmb ish; str q, [x20]): 128 bytes per iteration.
#define JS(o) "add x10, x11, #" #o "\n" BAR "str q0, [x10]\n"
LOOP_ASC(KJitAddr, "", JS(0) JS(16) JS(32) JS(48) JS(64) JS(80) JS(96) JS(112), 8)

// Every other line.
__attribute__((noinline)) static uint64_t KAlt(uint64_t Lines, uint8_t* B) {
  const uint64_t V = NextVal();
  __asm__ volatile("dup v0.2d, %[v]\nmov x11, %[b]\nlsr x13, %[n], #1\n.p2align 6\n1:\n" FULL8 "add x11, x11, #256\n"
                   "subs x13, x13, #1\nb.ne 1b\n"
                   :
                   : [b] "r"(B), [n] "r"(Lines), [v] "r"(V)
                   : "x11", "x13", "v0", "memory", "cc");
  return (Lines / 2) * 8;
}
// Lines descending, slots 7..0.
__attribute__((noinline)) static uint64_t KDesc(uint64_t Lines, uint8_t* B) {
  const uint64_t V = NextVal();
  __asm__ volatile("dup v0.2d, %[v]\nmov x11, %[b]\nadd x11, x11, %[n], lsl #7\nmov x13, %[n]\n.p2align 6\n1:\nsub x11, x11, #128\n" BS(112) BS(96)
                     BS(80) BS(64) BS(48) BS(32) BS(16) BS(0) "subs x13, x13, #1\nb.ne 1b\n"
                   :
                   : [b] "r"(B), [n] "r"(Lines), [v] "r"(V)
                   : "x11", "x13", "v0", "memory", "cc");
  return Lines * 8;
}
// Slot 0 of every line, then slots 1-7 of every line.
static uint64_t KTwoPass(uint64_t Lines, uint8_t* B) {
  return KOne(Lines, B) + KRest(Lines, B);
}

typedef struct {
  const char* Name;
  Fn F;
} Kernel;
static const Kernel Kernels[] = {
  {"plain", KPlain},       {"full", KFull},           {"full-desc", KDesc},     {"full-shuffle", KShuffle}, {"seven", KSeven},
  {"half", KHalf},         {"one", KOne},             {"stp", KStp},            {"alt-lines", KAlt},        {"bar-per-line", KBarPerLine},
  {"ld-first", KLdFirst},  {"pld-first", KPldFirst},  {"zva-first", KZvaFirst}, {"pld0", KPld0},            {"pst0", KPst0},
  {"pld64", KPld64},       {"pst64", KPst64},         {"pld128", KPld128},      {"pst128", KPst128},        {"pld256", KPld256},
  {"pst256", KPst256},     {"full64", KFull64},       {"full64-ld", KFull64Ld}, {"full-ld", KFullLd},
  {"f64-pst0", KF64Pst0}, {"f64-pld0", KF64Pld0}, {"f64-pst64", KF64Pst64}, {"f64-pst128", KF64Pst128},
  {"f64-pst256", KF64Pst256}, {"f64-pld256", KF64Pld256}, {"f64-pst0-once", KF64Pst0Once}, {"f64-pst256-once", KF64Pst256Once},
  {"half64", KHalf64}, {"one64", KOne64}, {"three64", KThree64}, {"full64-pad8", KFull64Pad8}, {"full64-pad32", KFull64Pad32}, {"full64-pad64", KFull64Pad64}, {"mid-add", KMidAdd},    {"mid-branch", KMidBranch}, {"cond-mid", KCondMid}, {"cond-mid-nt", KCondMidNT}, {"full32", KFull32},     {"full256", KFull256},      {"jit-addr", KJitAddr},     {"slot0-pass", KTwoPass},  {"rest-pass", KRest},     {"stlur", KStlur},
};
#define NK (sizeof(Kernels) / sizeof(Kernels[0]))

static uint64_t Now(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
static int Cpu(void) {
  size_t N = 0;
  return pthread_cpu_number_np(&N) == 0 ? (int)N : -1;
}
static int TypeOf(int C) {
  return C < 0 ? -1 : C < 6 ? 0 : C < 8 ? 1 : 2; // M6: E 0-5, Super 6-7, Performance 8-11
}
static int CmpD(const void* A, const void* B) {
  const double X = *(const double*)A, Y = *(const double*)B;
  return X < Y ? -1 : X > Y;
}

static int Target = 1, Reps = 7;
static double Ms = 10;
static const char* Only;
static uint64_t Sizes[8];
static int NSizes;
static volatile int Done, StopBlock;

static int Selected(const char* N) {
  if (!Only) {
    return 1;
  }
  const size_t L = strlen(N);
  for (const char* P = Only; *P;) {
    const char* E = strchr(P, ',');
    const size_t K = E ? (size_t)(E - P) : strlen(P);
    if (K == L && !strncmp(P, N, K)) {
      return 1;
    }
    P += K + (E ? 1 : 0);
  }
  return 0;
}

static void* Blocker(void* A) {
  (void)A;
  uint64_t X = 0;
  while (!StopBlock) {
    X++;
    __asm__ volatile("" : "+r"(X));
  }
  return NULL;
}

static void* Run(void* A) {
  (void)A;
  uint64_t Max = 0;
  for (int s = 0; s < NSizes; ++s) {
    Max = Sizes[s] > Max ? Sizes[s] : Max;
  }
  uint8_t* B = mmap(NULL, Max, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(B, 1, Max);
  static const char* TN[] = {"Efficiency", "Super", "Performance", "any"};
  printf("ns per 16 bytes written, median of %d samples on %s cores\n%-14s", Reps, TN[Target], "kernel");
  for (int s = 0; s < NSizes; ++s) {
    printf(" %9lluK", (unsigned long long)(Sizes[s] >> 10));
  }
  printf("\n");
  for (size_t k = 0; k < NK; ++k) {
    if (!Selected(Kernels[k].Name)) {
      continue;
    }
    printf("%-14s", Kernels[k].Name);
    int Kept = 0, Dropped = 0;
    for (int s = 0; s < NSizes; ++s) {
      const uint64_t Lines = Sizes[s] / 128;
      // Passes per sample for about Ms milliseconds.
      uint64_t T0 = Now();
      Kernels[k].F(Lines, B);
      uint64_t T1 = Now() - T0;
      uint64_t Passes = (uint64_t)(Ms * 1e6 / (double)(T1 ? T1 : 1));
      Passes = Passes < 1 ? 1 : Passes;
      double V[64];
      int N = 0;
      for (int Att = 0; N < Reps && Att < Reps * 40; ++Att) {
        const int C0 = Cpu();
        uint64_t Units = 0;
        T0 = Now();
        for (uint64_t p = 0; p < Passes; ++p) {
          Units += Kernels[k].F(Lines, B);
        }
        T1 = Now() - T0;
        const int C1 = Cpu();
        if (Target != 3 && (TypeOf(C0) != Target || TypeOf(C1) != Target)) {
          ++Dropped;
          continue;
        }
        V[N++] = (double)T1 / (double)Units;
      }
      Kept += N;
      if (!N) {
        printf(" %10s", "-");
        continue;
      }
      qsort(V, N, sizeof(double), CmpD);
      printf(" %10.3f", V[N / 2]);
    }
    printf("   kept %d dropped %d\n", Kept, Dropped);
  }
  Done = 1;
  return NULL;
}

static uint64_t ParseSize(const char* S) {
  char* E;
  uint64_t V = strtoull(S, &E, 10);
  return *E == 'M' ? V << 20 : *E == 'K' ? V << 10 : V;
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char* SizeList = "32K,1M,64M";
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--type") && i + 1 < argc) {
      ++i;
      Target = !strcmp(argv[i], "eff") ? 0 : !strcmp(argv[i], "perf") ? 2 : !strcmp(argv[i], "any") ? 3 : 1;
    } else if (!strcmp(argv[i], "--sizes") && i + 1 < argc) {
      SizeList = argv[++i];
    } else if (!strcmp(argv[i], "--reps") && i + 1 < argc) {
      Reps = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--ms") && i + 1 < argc) {
      Ms = atof(argv[++i]);
    } else if (!strcmp(argv[i], "--only") && i + 1 < argc) {
      Only = argv[++i];
    } else if (!strcmp(argv[i], "--zero")) {
      ZeroData = 1;
    } else {
      fprintf(stderr, "usage: %s [--type super|perf|eff|any] [--sizes 32K,1M,64M] [--reps N] [--ms T] [--only k,k]\n", argv[0]);
      return 2;
    }
  }
  if (Reps < 1 || Reps > 64) {
    Reps = 7;
  }
  for (const char* P = SizeList; *P && NSizes < 8;) {
    Sizes[NSizes++] = ParseSize(P);
    const char* E = strchr(P, ',');
    if (!E) {
      break;
    }
    P = E + 1;
  }
  double L[3];
  getloadavg(L, 3);
  printf("StorePatternProbe; data %s; load average %.2f %.2f %.2f\n", ZeroData ? "always 0" : "new value every pass", L[0], L[1],
         L[2]);
  pthread_t Bl[2];
  if (Target == 2) {
    for (int i = 0; i < 2; ++i) {
      pthread_attr_t At;
      pthread_attr_init(&At);
      pthread_attr_set_qos_class_np(&At, QOS_CLASS_USER_INTERACTIVE, 0);
      pthread_create(&Bl[i], &At, Blocker, NULL);
    }
  }
  pthread_attr_t At;
  pthread_attr_init(&At);
  pthread_attr_set_qos_class_np(&At, Target == 0 ? QOS_CLASS_BACKGROUND : Target == 2 ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INTERACTIVE, 0);
  pthread_t T;
  pthread_create(&T, &At, Run, NULL);
  while (!Done) {
    usleep(5000); // poll: pthread_join would lend this thread's priority
  }
  pthread_join(T, NULL);
  StopBlock = 1;
  if (Target == 2) {
    pthread_join(Bl[0], NULL);
    pthread_join(Bl[1], NULL);
  }
  getloadavg(L, 3);
  printf("load average at end %.2f %.2f %.2f\n", L[0], L[1], L[2]);
  return 0;
}
