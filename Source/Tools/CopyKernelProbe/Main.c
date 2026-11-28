// SPDX-License-Identifier: MIT
//
// CopyKernelProbe: why is an ordered 16-byte copy so expensive, by working-set size and
// core type? Round 3, task A1. Native arm64, standalone, not linked against FEX.
//
// Each variant copies SIZE bytes from one buffer to another, 16 bytes at a time, and the
// copy is repeated until a sample takes about --ms milliseconds. Every variant is
// hand-written inline assembly (check with `otool -tv`); the loop overhead is the same
// in every variant (64 bytes per inner iteration). The figure is cycles per 16 bytes
// copied: wall time x the clock frequency measured by a calibration loop just before that
// sample (64 dependent adds per iteration, one cycle each).
//
//   CopyKernelProbe [--type super|perf|eff] [--sizes 4K,32K,...] [--only v1,v2] [--pf D1,D2]
//                   [--reps N] [--ms T] [--spinners N --spin-type fast|eff|super|perf]
//                   [--spin-mem] [--ns] [--list]
//
// --ns prints nanoseconds per 16 bytes instead of cycles (to compare core types, whose
// clocks differ); --type any keeps every sample and lists the CPUs they started on.
//
// Core type. macOS has no affinity interface (see round1-work/r3-reports/M6-core-map.md).
// --type super: user-interactive QoS. --type perf: two user-interactive "blocker" threads
// spin first (they take the two Super cores) and the measuring thread runs at utility QoS.
// --type eff: background QoS, with the creating thread polling (a thread blocked in
// pthread_join lends its priority). Every sample records the CPU number it started and
// ended on; only samples that started and ended on a CPU of the requested type count, and
// the report says how many were dropped (a migration between two cores of the requested
// type is allowed). The CPU-number-to-type map is the M6's
// (Efficiency 0-5, Super 6-7, Performance 8-11), overridable with --cpus E,S,P (first CPU
// number of each type, in that order; counts from hw.perflevelN.logicalcpu).
//
// --spinners N starts N extra busy threads (pure ALU loops, or with --spin-mem a streaming
// copy over a private 8 MB buffer) of the given type before measuring, to see how the
// load on other cores changes the kernel's cost.
//
// Build: clang -O2 -mcpu=apple-m1 -o CopyKernelProbe Source/Tools/CopyKernelProbe/Main.c
#include <errno.h>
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

// A copy kernel: Passes passes over Size bytes (a multiple of 4096) from Src to Dst. Dummy
// is a 128-byte-aligned scratch line that stays in L1 (the dependency variants read it);
// Pf is the prefetch distance in bytes (only the _pf variants use it).
typedef void (*CopyFn)(uint64_t Passes, uint64_t Size, uint8_t* Src, uint8_t* Dst, uint8_t* Dummy, uint64_t Pf);

#define CLOBBERS                                                                                                                   \
  "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "memory", "cc"

// x11 = source cursor, x12 = destination cursor, x13 = inner count (64-byte steps per run),
// x14 = runs left in this pass, x16 = dummy line, x17 = prefetch distance.
// A pass is Size/4096 runs of 64 inner iterations (4096 bytes): RUN_PRE/RUN_POST bracket
// each run (used only by the "barrier every 4K" variant).
#define COPY_KERNEL(Name, RunPre, Body, RunPost)                                                                              \
  __attribute__((noinline)) static void Name(uint64_t Passes, uint64_t Size, uint8_t* Src, uint8_t* Dst, uint8_t* Dummy,     \
                                             uint64_t Pf) {                                                                   \
    __asm__ volatile("mov x16, %[dm]\n"                                                                                       \
                     "mov x17, %[pf]\n"                                                                                       \
                     "1:\n"                                                                                                   \
                     "mov x11, %[s]\n"                                                                                        \
                     "mov x12, %[d]\n"                                                                                        \
                     "lsr x14, %[sz], #12\n"                                                                                  \
                     "2:\n" RunPre "mov x13, #64\n"                                                                           \
                     ".p2align 6\n"                                                                                           \
                     "3:\n" Body "add x11, x11, #64\n"                                                                        \
                     "add x12, x12, #64\n"                                                                                    \
                     "subs x13, x13, #1\n"                                                                                    \
                     "b.ne 3b\n" RunPost "subs x14, x14, #1\n"                                                                \
                     "b.ne 2b\n"                                                                                              \
                     "subs %[n], %[n], #1\n"                                                                                  \
                     "b.ne 1b\n"                                                                                              \
                     : [n] "+r"(Passes)                                                                                       \
                     : [s] "r"(Src), [d] "r"(Dst), [sz] "r"(Size), [dm] "r"(Dummy), [pf] "r"(Pf)                              \
                     : CLOBBERS);                                                                                             \
  }

// Prefetch for the 64 bytes Pf ahead in both streams.
#define PF "prfm pldl1keep, [x11, x17]\nprfm pstl1keep, [x12, x17]\n"

// Four 16-byte slots per 64-byte step: X4(M) expands M(vector register, offset).
#define X4(M) M(0, 0) M(1, 16) M(2, 32) M(3, 48)

// --- The variants, per 16 bytes (load then store, as a guest movdqa load then store). ---
// plain: no ordering.
#define V_PLAIN(i, o) "ldr q" #i ", [x11, #" #o "]\nstr q" #i ", [x12, #" #o "]\n"
// today: what the port emits with vector ordering on (load; dmb ishld; dmb ish; store).
#define V_TODAY(i, o) "ldr q" #i ", [x11, #" #o "]\ndmb ishld\ndmb ish\nstr q" #i ", [x12, #" #o "]\n"
// merged: one dmb ish per 16 bytes (TSOBARRIERMERGE's shape for a load then a store).
#define V_MERGED(i, o) "ldr q" #i ", [x11, #" #o "]\ndmb ish\nstr q" #i ", [x12, #" #o "]\n"
// two 8-byte acquire loads and release stores (experiment 1: tears 16-byte accesses).
#define V_SPLIT(i, o)                                                                                                   \
  "ldapur x9, [x11, #" #o "]\nldapur x10, [x11, #" #o "+8]\nfmov d" #i ", x9\nins v" #i ".d[1], x10\nfmov x9, d" #i \
  "\numov x10, v" #i ".d[1]\nstlur x9, [x12, #" #o "]\nstlur x10, [x12, #" #o "+8]\n"
// Barrier only on the load side (load; dmb ishld; store) and only on the store side.
#define V_LDBAR(i, o) "ldr q" #i ", [x11, #" #o "]\ndmb ishld\nstr q" #i ", [x12, #" #o "]\n"
#define V_STBAR(i, o) "ldr q" #i ", [x11, #" #o "]\ndmb ish\nstr q" #i ", [x12, #" #o "]\n"
// Store side with dmb ishst instead of dmb ish (load side unchanged): load; ishld; ishst; store.
#define V_ISHST(i, o) "ldr q" #i ", [x11, #" #o "]\ndmb ishld\ndmb ishst\nstr q" #i ", [x12, #" #o "]\n"
// Load ordered by an address dependency into an RCpc acquire load of a dummy line instead of
// dmb ishld (both halves of the vector feed the dependency); store side dmb ishst.
#define V_DEP(i, o)                                                                                                        \
  "ldr q" #i ", [x11, #" #o "]\nfmov x9, d" #i "\numov x10, v" #i ".d[1]\neor x9, x9, x10\neor x9, x9, x9\nadd x9, x16, x9\n" \
  "ldapur x15, [x9]\ndmb ishst\nstr q" #i ", [x12, #" #o "]\n"
// The same with a 16-byte ldp of two X registers (single-copy atomic with FEAT_LSE2 when
// 16-byte aligned) and stp, and the moves a vector destination needs.
#define V_LDPDEP(i, o)                                                                                                           \
  "ldp x9, x10, [x11, #" #o "]\neor x15, x9, x10\neor x15, x15, x15\nadd x15, x16, x15\nldapur x15, [x15]\nfmov d" #i ", x9\n" \
  "ins v" #i ".d[1], x10\nfmov x9, d" #i "\numov x10, v" #i ".d[1]\ndmb ishst\nstp x9, x10, [x12, #" #o "]\n"
// ldp/stp of X registers with today's barriers.
#define V_LDPTODAY(i, o)                                                                                                     \
  "ldp x9, x10, [x11, #" #o "]\ndmb ishld\nfmov d" #i ", x9\nins v" #i ".d[1], x10\nfmov x9, d" #i "\numov x10, v" #i \
  ".d[1]\ndmb ish\nstp x9, x10, [x12, #" #o "]\n"
// Load-only and store-only streams (the copy's two halves on their own).
#define V_LOADONLY(i, o) "ldr q" #i ", [x11, #" #o "]\n"
#define V_LOADONLY_BAR(i, o) "ldr q" #i ", [x11, #" #o "]\ndmb ishld\n"
#define V_LOADONLY_DEP(i, o) \
  "ldr q" #i ", [x11, #" #o "]\nfmov x9, d" #i "\numov x10, v" #i ".d[1]\neor x9, x9, x10\neor x9, x9, x9\nadd x9, x16, x9\nldapur x15, [x9]\n"
#define V_LOADONLY_LDAPUR2(i, o) "ldapur x9, [x11, #" #o "]\nldapur x10, [x11, #" #o "+8]\n"
#define V_STOREONLY(i, o) "str q" #i ", [x12, #" #o "]\n"
#define V_STOREONLY_ISH(i, o) "dmb ish\nstr q" #i ", [x12, #" #o "]\n"
#define V_STOREONLY_ISHST(i, o) "dmb ishst\nstr q" #i ", [x12, #" #o "]\n"
#define V_STOREONLY_STLUR2(i, o) "stlur x9, [x12, #" #o "]\nstlur x10, [x12, #" #o "+8]\n"
// A store followed by a load barrier: does DMB ISHLD wait for an earlier store here?
#define V_STOREONLY_THEN_ISHLD(i, o) "str q" #i ", [x12, #" #o "]\ndmb ishld\n"
#define V_STOREONLY_STLRQ_EMUL(i, o) "dmb ishst\nstp x9, x10, [x12, #" #o "]\n"

// A 16-byte store as a release compare-and-swap pair (FEAT_LSE CASPL; single-copy atomic
// for 16 bytes, release ordering): read the old value, CASPL old -> new, retry if another
// thread changed it in between. x2/x3 old, x4/x5 compare (CASP's Rs pair, even first),
// x6/x7 new, x8 the address.
#define CASPL_STORE(o)              \
  "add x8, x12, #" #o "\n"         \
  "5:\n"                           \
  "ldp x2, x3, [x8]\n"             \
  "mov x4, x2\n"                   \
  "mov x5, x3\n"                   \
  "caspl x4, x5, x6, x7, [x8]\n"   \
  "cmp x4, x2\n"                   \
  "ccmp x5, x3, #0, eq\n"          \
  "b.ne 5b\n"
#define CASPL_KERNEL(Name, Body)                                                                                           \
  __attribute__((noinline)) static void Name(uint64_t Passes, uint64_t Size, uint8_t* Src, uint8_t* Dst, uint8_t* Dummy,  \
                                             uint64_t Pf) {                                                                \
    __asm__ volatile("mov x16, %[dm]\n"                                                                                    \
                     "mov x17, %[pf]\n"                                                                                    \
                     "mov x6, #1\n"                                                                                        \
                     "mov x7, #2\n"                                                                                        \
                     "1:\n"                                                                                                \
                     "mov x11, %[s]\n"                                                                                     \
                     "mov x12, %[d]\n"                                                                                     \
                     "lsr x14, %[sz], #12\n"                                                                               \
                     "2:\n"                                                                                                \
                     "mov x13, #64\n"                                                                                      \
                     ".p2align 6\n"                                                                                        \
                     "3:\n" Body "add x11, x11, #64\n"                                                                     \
                     "add x12, x12, #64\n"                                                                                 \
                     "subs x13, x13, #1\n"                                                                                 \
                     "b.ne 3b\n"                                                                                           \
                     "subs x14, x14, #1\n"                                                                                 \
                     "b.ne 2b\n"                                                                                           \
                     "subs %[n], %[n], #1\n"                                                                               \
                     "b.ne 1b\n"                                                                                           \
                     : [n] "+r"(Passes)                                                                                     \
                     : [s] "r"(Src), [d] "r"(Dst), [sz] "r"(Size), [dm] "r"(Dummy), [pf] "r"(Pf)                            \
                     : CLOBBERS, "x2", "x3", "x4", "x5", "x6", "x7", "x8");                                                 \
  }
// Store stream only, CASPL per 16 bytes.
CASPL_KERNEL(KStoreOnlyCaspl, CASPL_STORE(0) CASPL_STORE(16) CASPL_STORE(32) CASPL_STORE(48))
// A copy: vector load with today's DMB ISHLD, then the CASPL store (values from the loaded
// vector via fmov/umov).
#define CASPL_COPY16(i, o) "ldr q" #i ", [x11, #" #o "]\ndmb ishld\nfmov x6, d" #i "\numov x7, v" #i ".d[1]\n" CASPL_STORE(o)
CASPL_KERNEL(KCopyCaspl, X4(CASPL_COPY16))

#define DEFINE_VARIANT(Name, M)                     \
  COPY_KERNEL(Name, "", X4(M), "")                  \
  COPY_KERNEL(Name##_pf, "", PF X4(M), "")
DEFINE_VARIANT(KPlain, V_PLAIN)
DEFINE_VARIANT(KToday, V_TODAY)
DEFINE_VARIANT(KMerged, V_MERGED)
DEFINE_VARIANT(KSplit, V_SPLIT)
DEFINE_VARIANT(KLdBar, V_LDBAR)
DEFINE_VARIANT(KStBar, V_STBAR)
DEFINE_VARIANT(KIshst, V_ISHST)
DEFINE_VARIANT(KDep, V_DEP)
DEFINE_VARIANT(KLdpDep, V_LDPDEP)
DEFINE_VARIANT(KLdpToday, V_LDPTODAY)
DEFINE_VARIANT(KLoadOnly, V_LOADONLY)
DEFINE_VARIANT(KLoadOnlyBar, V_LOADONLY_BAR)
DEFINE_VARIANT(KLoadOnlyDep, V_LOADONLY_DEP)
DEFINE_VARIANT(KLoadOnlyLdapur2, V_LOADONLY_LDAPUR2)
DEFINE_VARIANT(KStoreOnly, V_STOREONLY)
DEFINE_VARIANT(KStoreOnlyIsh, V_STOREONLY_ISH)
DEFINE_VARIANT(KStoreOnlyIshst, V_STOREONLY_ISHST)
DEFINE_VARIANT(KStoreOnlyStlur2, V_STOREONLY_STLUR2)
DEFINE_VARIANT(KStoreOnlyThenIshld, V_STOREONLY_THEN_ISHLD)
DEFINE_VARIANT(KStoreOnlyIshstStp, V_STOREONLY_STLRQ_EMUL)
// Plain with one dmb ish per 64 bytes, and one per 4K (not sound; the shape only).
COPY_KERNEL(KBar64, "", X4(V_PLAIN) "dmb ish\n", "")
COPY_KERNEL(KBar64_pf, "", PF X4(V_PLAIN) "dmb ish\n", "")
COPY_KERNEL(KBar4k, "dmb ish\n", X4(V_PLAIN), "")
COPY_KERNEL(KBar4k_pf, "dmb ish\n", PF X4(V_PLAIN), "")

// --- copy_loop as the port's JIT translates it (filled in from the JIT's own output; see
// the README). The guest loop (clang -O2, x86-64) is, per 32 bytes:
//   movdqa (%r14,%r8,8),%xmm1; pxor %xmm0,%xmm1; movdqa 0x10(%r14,%r8,8),%xmm2;
//   pxor %xmm0,%xmm2; movdqa %xmm1,(%r12,%r8,8); movdqa %xmm2,0x10(%r12,%r8,8)
#include "JitCopyLoop.h"

typedef struct {
  const char* Name;
  CopyFn Fn, FnPf;
  double BytesPerStep; // bytes of the copy stream per 64-byte step (all variants: 64)
  const char* Note;
} Variant;

static const Variant Variants[] = {
  {"plain", KPlain, KPlain_pf, 64, "ldr q; str q"},
  {"today", KToday, KToday_pf, 64, "ldr q; dmb ishld; dmb ish; str q (vector ordering on)"},
  {"merged", KMerged, KMerged_pf, 64, "ldr q; dmb ish; str q (one barrier per 16 bytes)"},
  {"bar64", KBar64, KBar64_pf, 64, "plain + dmb ish every 64 bytes (unsound: shape only)"},
  {"bar4k", KBar4k, KBar4k_pf, 64, "plain + dmb ish every 4K (unsound: shape only)"},
  {"split", KSplit, KSplit_pf, 64, "2 ldapur x + moves; moves + 2 stlur x (experiment 1: tears)"},
  {"ldbar", KLdBar, KLdBar_pf, 64, "ldr q; dmb ishld; str q (load-side barrier only)"},
  {"stbar", KStBar, KStBar_pf, 64, "ldr q; dmb ish; str q (store-side barrier only; = merged)"},
  {"ishst", KIshst, KIshst_pf, 64, "ldr q; dmb ishld; dmb ishst; str q"},
  {"dep", KDep, KDep_pf, 64, "ldr q; moves; addr dep -> ldapur dummy; dmb ishst; str q"},
  {"ldpdep", KLdpDep, KLdpDep_pf, 64, "ldp x; addr dep -> ldapur dummy; moves; dmb ishst; stp x"},
  {"ldptoday", KLdpToday, KLdpToday_pf, 64, "ldp x; dmb ishld; moves; dmb ish; stp x"},
  {"ld", KLoadOnly, KLoadOnly_pf, 64, "load stream only: ldr q"},
  {"ld-ishld", KLoadOnlyBar, KLoadOnlyBar_pf, 64, "load stream only: ldr q; dmb ishld"},
  {"ld-dep", KLoadOnlyDep, KLoadOnlyDep_pf, 64, "load stream only: ldr q; moves; addr dep -> ldapur dummy"},
  {"ld-ldapur2", KLoadOnlyLdapur2, KLoadOnlyLdapur2_pf, 64, "load stream only: 2 ldapur x"},
  {"st", KStoreOnly, KStoreOnly_pf, 64, "store stream only: str q"},
  {"st-ish", KStoreOnlyIsh, KStoreOnlyIsh_pf, 64, "store stream only: dmb ish; str q"},
  {"st-ishst", KStoreOnlyIshst, KStoreOnlyIshst_pf, 64, "store stream only: dmb ishst; str q"},
  {"st-stlur2", KStoreOnlyStlur2, KStoreOnlyStlur2_pf, 64, "store stream only: 2 stlur x"},
  {"st-caspl", KStoreOnlyCaspl, NULL, 64, "store stream only: ldp old; caspl old->new (release, 16-byte atomic); retry check"},
  {"caspl", KCopyCaspl, NULL, 64, "ldr q; dmb ishld; fmov/umov; ldp old; caspl (16-byte atomic release store)"},
  {"st-then-ishld", KStoreOnlyThenIshld, KStoreOnlyThenIshld_pf, 64, "store stream only: str q; dmb ishld (load barrier after a store)"},
  {"st-ishst-stp", KStoreOnlyIshstStp, KStoreOnlyIshstStp_pf, 64, "store stream only: dmb ishst; stp x"},
  JIT_COPY_LOOP_VARIANTS};
#define NVARIANTS (sizeof(Variants) / sizeof(Variants[0]))

// --- Calibration and timing. -----------------------------------------------------------
#define REP4(S) S S S S
#define ADD1 "add x9, x9, #1\n"
#define ADD64 REP4(REP4(REP4(ADD1)))
__attribute__((noinline)) static void Calibrate(uint64_t N) {
  __asm__ volatile("1:\n" ADD64 "subs %[n], %[n], #1\nb.ne 1b\n" : [n] "+r"(N) : : "x9", "cc");
}

static uint64_t NowNs(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int CpuNumber(void) {
  size_t N = 0;
  return pthread_cpu_number_np(&N) == 0 ? (int)N : -1;
}

static uint64_t CalN;
static double CalibrateGHz(void) {
  const uint64_t T0 = NowNs();
  Calibrate(CalN);
  return 64.0 * (double)CalN / (double)(NowNs() - T0);
}

static int CompareDouble(const void* A, const void* B) {
  const double X = *(const double*)A, Y = *(const double*)B;
  return X < Y ? -1 : X > Y;
}

// --- Core types. -------------------------------------------------------------------------
enum { TYPE_E, TYPE_S, TYPE_P, TYPE_ANY };
static const char* TypeName[] = {"Efficiency", "Super", "Performance", "any"};
static int TypeFirst[3] = {0, 6, 8}, TypeCount[3] = {6, 2, 4};

static int TypeOfCpu(int C) {
  for (int t = 0; t < 3; ++t) {
    if (C >= TypeFirst[t] && C < TypeFirst[t] + TypeCount[t]) {
      return t;
    }
  }
  return -1;
}

static int ParseType(const char* S) {
  if (!strcmp(S, "eff") || !strcmp(S, "e")) {
    return TYPE_E;
  }
  if (!strcmp(S, "super") || !strcmp(S, "s")) {
    return TYPE_S;
  }
  if (!strcmp(S, "perf") || !strcmp(S, "p")) {
    return TYPE_P;
  }
  if (!strcmp(S, "any")) {
    return TYPE_ANY;
  }
  fprintf(stderr, "unknown core type '%s' (super, perf, eff, any)\n", S);
  exit(2);
}

// --- Spinners. -------------------------------------------------------------------------
static volatile int StopSpin;
static int SpinMem;

static void* SpinBody(void* Arg) {
  (void)Arg;
  uint8_t* M = NULL;
  if (SpinMem) {
    M = mmap(NULL, 16 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(M, 1, 16 << 20);
  }
  uint64_t X = 0;
  while (!__atomic_load_n(&StopSpin, __ATOMIC_RELAXED)) {
    if (M) {
      memcpy(M, M + (8 << 20), 8 << 20);
    } else {
      for (int i = 0; i < 100000; ++i) {
        X += i;
        __asm__ volatile("" : "+r"(X));
      }
    }
  }
  return NULL;
}

static qos_class_t QosForType(int T) {
  return T == TYPE_E ? QOS_CLASS_BACKGROUND : T == TYPE_P ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INTERACTIVE;
}

static pthread_t Spinners[64];
static int NSpinners;
static void StartThreads(int N, qos_class_t Qos) {
  for (int k = 0; k < N && NSpinners < 64; ++k) {
    pthread_attr_t A;
    pthread_attr_init(&A);
    pthread_attr_set_qos_class_np(&A, Qos, 0);
    pthread_create(&Spinners[NSpinners++], &A, SpinBody, NULL);
    pthread_attr_destroy(&A);
  }
}

// --- The measurement. --------------------------------------------------------------------
static int Reps = 9;
static double SampleMs = 20;
static int Target = TYPE_S;
static uint8_t *Src, *Dst, *Dummy;
static uint64_t Sizes[16];
static int NSizes;
static const char* Only;
static uint64_t PfList[8];
static int NPf;
static int DoPlainPf = 1; // also run each variant without prefetch
static int PrintNs = 0;   // --ns: nanoseconds per 16 bytes instead of cycles

typedef struct {
  double CycMed, CycMin, NsMed, GHzMed;
  int Kept, Dropped;
  uint32_t CpuMask;
  int PerType[3]; // kept samples that started on an Efficiency, Super, Performance CPU
} Result;

static Result MeasureOne(CopyFn Fn, uint64_t Size, uint64_t Pf) {
  Result R = {0};
  // Passes for about SampleMs.
  uint64_t Passes = 1;
  for (;;) {
    const uint64_t T0 = NowNs();
    Fn(Passes, Size, Src, Dst, Dummy, Pf);
    const uint64_t T = NowNs() - T0;
    if (T > SampleMs * 1e6 / 4 || Passes > (1ULL << 30)) {
      Passes = (uint64_t)((double)Passes * SampleMs * 1e6 / (double)(T ? T : 1));
      if (Passes < 1) {
        Passes = 1;
      }
      break;
    }
    Passes *= 2;
  }
  double Cyc[256], Ns[256], G[256];
  int Kept = 0, Dropped = 0;
  // Collect Reps samples on the target type; give up after 40x as many attempts.
  for (int Attempt = 0; Kept < Reps && Attempt < Reps * 40 + 2; ++Attempt) {
    const int C0 = CpuNumber();
    const double GHz = CalibrateGHz();
    const uint64_t T0 = NowNs();
    Fn(Passes, Size, Src, Dst, Dummy, Pf);
    const uint64_t T = NowNs() - T0;
    const int C1 = CpuNumber();
    if (Attempt == 0) {
      continue; // warm-up
    }
    // A sample counts if it started and ended on a CPU of the target type (a migration
    // between two cores of that type is allowed: the type is what is measured).
    if (Target != TYPE_ANY && (TypeOfCpu(C0) != Target || TypeOfCpu(C1) != Target)) {
      ++Dropped;
      continue;
    }
    if (C0 >= 0 && C0 < 32) {
      R.CpuMask |= 1U << C0;
    }
    if (TypeOfCpu(C0) >= 0) {
      R.PerType[TypeOfCpu(C0)]++;
    }
    const double Units = (double)Passes * (double)Size / 16.0;
    Ns[Kept] = (double)T / Units;
    Cyc[Kept] = Ns[Kept] * GHz;
    G[Kept] = GHz;
    ++Kept;
  }
  R.Kept = Kept;
  R.Dropped = Dropped;
  if (Kept) {
    qsort(Cyc, Kept, sizeof(double), CompareDouble);
    qsort(Ns, Kept, sizeof(double), CompareDouble);
    qsort(G, Kept, sizeof(double), CompareDouble);
    R.CycMed = Cyc[Kept / 2];
    R.CycMin = Cyc[0];
    R.NsMed = Ns[Kept / 2];
    R.GHzMed = G[Kept / 2];
  }
  return R;
}

static int Selected(const char* Name) {
  if (!Only) {
    return 1;
  }
  const char* P = Only;
  const size_t L = strlen(Name);
  while (*P) {
    const char* E = strchr(P, ',');
    const size_t N = E ? (size_t)(E - P) : strlen(P);
    if (N == L && !strncmp(P, Name, N)) {
      return 1;
    }
    P += N + (E ? 1 : 0);
  }
  return 0;
}

static void SizeName(uint64_t S, char* Out, size_t N) {
  if (S >= (1ULL << 20)) {
    snprintf(Out, N, "%lluM", (unsigned long long)(S >> 20));
  } else {
    snprintf(Out, N, "%lluK", (unsigned long long)(S >> 10));
  }
}

static volatile int Done;

static void PrintRow(const char* Label, Result* Rs) {
  printf("%-22s", Label);
  for (int s = 0; s < NSizes; ++s) {
    if (Rs[s].Kept) {
      printf(" %8.2f", PrintNs ? Rs[s].NsMed : Rs[s].CycMed);
    } else {
      printf(" %8s", "-");
    }
  }
  int Kept = 0, Dropped = 0;
  uint32_t Mask = 0;
  double GLo = 1e9, GHi = 0;
  for (int s = 0; s < NSizes; ++s) {
    Kept += Rs[s].Kept;
    Dropped += Rs[s].Dropped;
    Mask |= Rs[s].CpuMask;
    if (Rs[s].Kept && Rs[s].GHzMed < GLo) {
      GLo = Rs[s].GHzMed;
    }
    if (Rs[s].GHzMed > GHi) {
      GHi = Rs[s].GHzMed;
    }
  }
  int PT[3] = {0, 0, 0};
  for (int s = 0; s < NSizes; ++s) {
    for (int t = 0; t < 3; ++t) {
      PT[t] += Rs[s].PerType[t];
    }
  }
  printf("   kept %d dropped %d (E/S/P %d/%d/%d), GHz %.2f-%.2f, CPUs", Kept, Dropped, PT[0], PT[1], PT[2], GLo, GHi);
  for (int c = 0; c < 32; ++c) {
    if (Mask & (1U << c)) {
      printf(" %d", c);
    }
  }
  printf("\n");
}

static void* Run(void* Arg) {
  (void)Arg;
  pthread_set_qos_class_self_np(QosForType(Target == TYPE_ANY ? TYPE_S : Target), 0);
  CalN = 1024;
  const uint64_t W = NowNs() + 300000000ULL;
  while (NowNs() < W) {
    Calibrate(1 << 14);
  }
  // Calibration loop of about 0.25 ms.
  for (CalN = 1024;; CalN *= 2) {
    const uint64_t T0 = NowNs();
    Calibrate(CalN);
    if (NowNs() - T0 > 250000) {
      break;
    }
  }
  printf("%s per 16 bytes copied (median of %d samples on %s cores, about %.0f ms each)\n", PrintNs ? "nanoseconds" : "cycles", Reps,
         TypeName[Target], SampleMs);
  printf("%-22s", "variant");
  for (int s = 0; s < NSizes; ++s) {
    char N[16];
    SizeName(Sizes[s], N, sizeof(N));
    printf(" %8s", N);
  }
  printf("\n");
  for (size_t v = 0; v < NVARIANTS; ++v) {
    const Variant* V = &Variants[v];
    if (!Selected(V->Name)) {
      continue;
    }
    Result Rs[16];
    if (DoPlainPf) {
      for (int s = 0; s < NSizes; ++s) {
        Rs[s] = MeasureOne(V->Fn, Sizes[s], 0);
      }
      PrintRow(V->Name, Rs);
    }
    for (int p = 0; p < NPf && V->FnPf; ++p) {
      for (int s = 0; s < NSizes; ++s) {
        Rs[s] = MeasureOne(V->FnPf, Sizes[s], PfList[p]);
      }
      char L[64];
      snprintf(L, sizeof(L), "%s +pf%llu", V->Name, (unsigned long long)PfList[p]);
      PrintRow(L, Rs);
    }
  }
  __atomic_store_n(&Done, 1, __ATOMIC_RELEASE);
  return NULL;
}

static uint64_t ParseSize(const char* S) {
  char* E;
  uint64_t V = strtoull(S, &E, 10);
  if (*E == 'K' || *E == 'k') {
    V <<= 10;
  } else if (*E == 'M' || *E == 'm') {
    V <<= 20;
  } else if (*E == 'G' || *E == 'g') {
    V <<= 30;
  }
  return V;
}

static void PrintLoad(const char* When) {
  double L[3] = {0};
  getloadavg(L, 3);
  printf("load average %s: %.2f %.2f %.2f\n", When, L[0], L[1], L[2]);
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const char* SizeList = "4K,32K,128K,1M,8M,64M,512M";
  const char* PfText = NULL;
  int NSpin = 0, SpinType = TYPE_S, List = 0;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--type") && i + 1 < argc) {
      Target = ParseType(argv[++i]);
    } else if (!strcmp(argv[i], "--sizes") && i + 1 < argc) {
      SizeList = argv[++i];
    } else if (!strcmp(argv[i], "--only") && i + 1 < argc) {
      Only = argv[++i];
    } else if (!strcmp(argv[i], "--pf") && i + 1 < argc) {
      PfText = argv[++i];
    } else if (!strcmp(argv[i], "--ns")) {
      PrintNs = 1;
    } else if (!strcmp(argv[i], "--pf-only")) {
      DoPlainPf = 0;
    } else if (!strcmp(argv[i], "--reps") && i + 1 < argc) {
      Reps = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--ms") && i + 1 < argc) {
      SampleMs = atof(argv[++i]);
    } else if (!strcmp(argv[i], "--spinners") && i + 1 < argc) {
      NSpin = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--spin-type") && i + 1 < argc) {
      ++i;
      SpinType = !strcmp(argv[i], "fast") ? TYPE_S : ParseType(argv[i]);
    } else if (!strcmp(argv[i], "--spin-mem")) {
      SpinMem = 1;
    } else if (!strcmp(argv[i], "--cpus") && i + 1 < argc) {
      if (sscanf(argv[++i], "%d,%d,%d", &TypeFirst[0], &TypeFirst[1], &TypeFirst[2]) != 3) {
        fprintf(stderr, "--cpus E,S,P\n");
        return 2;
      }
    } else if (!strcmp(argv[i], "--list")) {
      List = 1;
    } else {
      fprintf(stderr,
              "usage: %s [--type super|perf|eff|any] [--sizes 4K,1M,...] [--only v,v] [--pf D,D [--pf-only]] [--reps N] [--ms T]\n"
              "          [--spinners N [--spin-type fast|super|perf|eff] [--spin-mem]] [--cpus E,S,P] [--ns] [--list]\n",
              argv[0]);
      return 2;
    }
  }
  if (List) {
    for (size_t v = 0; v < NVARIANTS; ++v) {
      printf("%-14s %s\n", Variants[v].Name, Variants[v].Note);
    }
    return 0;
  }
  if (Reps < 1 || Reps > 256) {
    Reps = 9;
  }
  for (const char* P = SizeList; *P && NSizes < 16;) {
    Sizes[NSizes] = ParseSize(P);
    if (Sizes[NSizes] < 4096 || Sizes[NSizes] % 4096) {
      fprintf(stderr, "sizes must be multiples of 4K\n");
      return 2;
    }
    ++NSizes;
    const char* E = strchr(P, ',');
    if (!E) {
      break;
    }
    P = E + 1;
  }
  for (const char* P = PfText; P && *P && NPf < 8;) {
    PfList[NPf++] = strtoull(P, NULL, 10);
    const char* E = strchr(P, ',');
    if (!E) {
      break;
    }
    P = E + 1;
  }
  // perflevel counts (the first CPU numbers are the M6's map unless --cpus says otherwise).
  for (int t = 0; t < 3; ++t) {
    static const char* Names[] = {"hw.perflevel2.logicalcpu", "hw.perflevel0.logicalcpu", "hw.perflevel1.logicalcpu"};
    int V = 0;
    size_t L = sizeof(V);
    if (sysctlbyname(Names[t], &V, &L, NULL, 0) == 0) {
      TypeCount[t] = V;
    }
  }
  uint64_t Max = 0;
  for (int s = 0; s < NSizes; ++s) {
    Max = Sizes[s] > Max ? Sizes[s] : Max;
  }
  // Source and destination in separate mappings; the destination is offset by 4K + 128 so
  // the two streams do not alias in the caches' set index.
  Src = mmap(NULL, Max, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* D = mmap(NULL, Max + 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Dummy = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Src == MAP_FAILED || D == MAP_FAILED || Dummy == MAP_FAILED) {
    perror("mmap");
    return 1;
  }
  Dst = D + 4096 + 128;
  memset(Src, 0x5A, Max);
  memset(D, 0xA5, Max + 16384);
  memset(Dummy, 0, 16384);

  char Brand[64] = "";
  size_t BL = sizeof(Brand);
  sysctlbyname("machdep.cpu.brand_string", Brand, &BL, NULL, 0);
  printf("CopyKernelProbe on %s; core map E %d-%d, S %d-%d, P %d-%d\n", Brand, TypeFirst[0], TypeFirst[0] + TypeCount[0] - 1, TypeFirst[1],
         TypeFirst[1] + TypeCount[1] - 1, TypeFirst[2], TypeFirst[2] + TypeCount[2] - 1);
  printf("target %s; spinners %d (%s%s)\n", TypeName[Target], NSpin, NSpin ? TypeName[SpinType] : "-", SpinMem ? ", memory" : "");
  PrintLoad("at start");
  if (Target == TYPE_P) {
    StartThreads(2, QOS_CLASS_USER_INTERACTIVE); // blockers for the two Super cores
    printf("(2 user-interactive blocker threads hold the Super cores)\n");
  }
  StartThreads(NSpin, QosForType(SpinType));
  usleep(100000);

  pthread_attr_t A;
  pthread_attr_init(&A);
  pthread_attr_set_qos_class_np(&A, QosForType(Target == TYPE_ANY ? TYPE_S : Target), 0);
  pthread_t T;
  pthread_create(&T, &A, Run, NULL);
  while (!__atomic_load_n(&Done, __ATOMIC_ACQUIRE)) {
    usleep(5000); // poll: pthread_join would lend this thread's priority
  }
  pthread_join(T, NULL);
  StopSpin = 1;
  for (int k = 0; k < NSpinners; ++k) {
    pthread_join(Spinners[k], NULL);
  }
  PrintLoad("at end");
  return 0;
}
