// SPDX-License-Identifier: MIT
// Round 4, task A8: does the misaligned back-patch's cross-modification ever let an access
// run without its barrier on this chip? A native reproduction of the handler's protocol
// (FEXCore/Source/Utils/ArchHelpers/Arm64.cpp, HandleUnalignedAccess), made far harsher
// than the translator's one-time patch: a patcher thread rewrites the pair again and
// again while other threads execute it.
//
// Store side (mode st-*): the writer runs, from a MAP_JIT page,
//     dmb ish ; stur data            (the data store, already back-patched)
//     P0 ; P1  flag                  (the pair under test)
//     ret
// with P0;P1 = "nop; stlur" (as emitted) or "dmb ish; stur" (as patched). The reader
// (plain C, acquire loads: ldar flag, then ldar data) counts flag seen without data.
// Any order of the two words gives a correct pair except "nop; stur": the gap.
// Load side (mode ld-*): the writer stores data, dmb ish, flag (always ordered); the
// reader runs from the JIT page
//     P0 flag ; P1 ; ldur data       P0;P1 = "ldapur; nop" or "ldur; dmb ishld"
// and the gap is "ldur; nop".
//
// Modes: *-orig (never patched, must show 0), *-patched (never unpatched, 0), *-gap (the
// gap form fixed in place: the positive control, must show reordering), *-cycle (the
// patcher writes the patched pair, flushes, writes the original pair back, flushes, in a
// loop: every cycle passes through the mixed states twice; the handler's own write order
// is used for the patch, the reverse for the unpatch).
//
// Layout: by default the pair sits in the middle of a 128-byte line. With `straddle` it
// spans two lines (the first word is the last of one line), as about 1 in 32 translated
// pairs do: the independent review of round 4 saw the barrier-less mix there (cycle mode,
// Efficiency cores: 4 in 300M on the load side, 1 in 200M on the store side) and none in
// the middle of a line.
//
// Build: clang -O2 -mcpu=apple-m1 -o XModProbe Source/Tools/OrderingCostProbe/XModProbe.c
//        codesign -s - -f --entitlements Data/macOS/jit.entitlements XModProbe
// Run:   XModProbe <mode> <iterations> [bg 0/1] [straddle]
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>

#define NOP 0xd503201fu
#define DMB_ISH 0xd5033bbfu
#define DMB_ISHLD 0xd50339bfu
#define RET 0xd65f03c0u

static uint32_t stur_x(int rt, int rn, int imm) { return 0xf8000000u | ((imm & 0x1ff) << 12) | (rn << 5) | rt; }
static uint32_t stlur_x(int rt, int rn, int imm) { return 0xd9000000u | ((imm & 0x1ff) << 12) | (rn << 5) | rt; }
static uint32_t ldur_x(int rt, int rn, int imm) { return 0xf8400000u | ((imm & 0x1ff) << 12) | (rn << 5) | rt; }
static uint32_t ldapur_x(int rt, int rn, int imm) { return 0xd9400000u | ((imm & 0x1ff) << 12) | (rn << 5) | rt; }

static uint32_t* Code;
static volatile uint32_t* Pair; // the two words under test
static uint32_t Orig[2], Patched[2], Gap[2];
static int LoadSide, Mode, Bg; // Mode 0 orig, 1 patched, 2 gap, 3 cycle
static int Offset; // words from Code + 64 to the function (straddle: the pair's first word at word 95)
static long Iters;
static volatile uint64_t *X, *Y;
static volatile long GoW, GoR, DoneW, DoneR, Stop;
static uint64_t Forbidden, SeenY, Cycles;

typedef void (*WriterFn)(volatile uint64_t* data, volatile uint64_t* flag, uint64_t v);
typedef uint64_t (*ReaderFn)(volatile uint64_t* flag, volatile uint64_t* data, uint64_t* dataout);

static void SetQos(void) { pthread_set_qos_class_self_np(Bg ? QOS_CLASS_BACKGROUND : QOS_CLASS_USER_INTERACTIVE, 0); }

static void Build(void) {
  uint32_t* p = Code + 64 + Offset; // not at the page start; the pair in mid line unless straddling
  if (!LoadSide) {
    // x0 data, x1 flag, x2 value
    p[0] = DMB_ISH;
    p[1] = stur_x(2, 0, 0);
    Pair = &p[2];
    Orig[0] = NOP; Orig[1] = stlur_x(2, 1, 0);
    Patched[0] = DMB_ISH; Patched[1] = stur_x(2, 1, 0);
    Gap[0] = NOP; Gap[1] = stur_x(2, 1, 0);
    p[4] = RET;
  } else {
    // x0 flag, x1 data, x2 out pointer; returns flag in x0, data stored to [x2]
    Pair = &p[0];
    Orig[0] = ldapur_x(3, 0, 0); Orig[1] = NOP;
    Patched[0] = ldur_x(3, 0, 0); Patched[1] = DMB_ISHLD;
    Gap[0] = ldur_x(3, 0, 0); Gap[1] = NOP;
    p[2] = ldur_x(4, 1, 0);
    p[3] = 0xf9000044u; // str x4, [x2]
    p[4] = 0xaa0303e0u; // mov x0, x3
    p[5] = RET;
  }
  const uint32_t* Init = Mode == 1 ? Patched : Mode == 2 ? Gap : Orig;
  Pair[0] = Init[0];
  Pair[1] = Init[1];
}

static void* Patcher(void* a) {
  SetQos();
  pthread_jit_write_protect_np(0);
  while (!__atomic_load_n(&Stop, __ATOMIC_RELAXED)) {
    // Patch in the handler's order: the barrier word first, then the access.
    if (!LoadSide) {
      __atomic_store_n(&Pair[0], Patched[0], __ATOMIC_RELEASE);
      __atomic_store_n(&Pair[1], Patched[1], __ATOMIC_RELEASE);
    } else {
      __atomic_store_n(&Pair[1], Patched[1], __ATOMIC_RELEASE);
      __atomic_store_n(&Pair[0], Patched[0], __ATOMIC_RELEASE);
    }
    sys_icache_invalidate((void*)Pair, 8);
    // Unpatch in the reverse order.
    if (!LoadSide) {
      __atomic_store_n(&Pair[1], Orig[1], __ATOMIC_RELEASE);
      __atomic_store_n(&Pair[0], Orig[0], __ATOMIC_RELEASE);
    } else {
      __atomic_store_n(&Pair[0], Orig[0], __ATOMIC_RELEASE);
      __atomic_store_n(&Pair[1], Orig[1], __ATOMIC_RELEASE);
    }
    sys_icache_invalidate((void*)Pair, 8);
    Cycles++;
  }
  return 0;
}

static void* Writer(void* a) {
  SetQos();
  WriterFn W = (WriterFn)(Code + 64 + Offset);
  for (long i = 1; i <= Iters; i++) {
    while (__atomic_load_n(&GoW, __ATOMIC_ACQUIRE) != i) {}
    if (!LoadSide) {
      W(X, Y, (uint64_t)i);
    } else {
      __asm__ volatile("str %2, [%0]\n dmb ish\n str %2, [%1]\n" ::"r"(X), "r"(Y), "r"((uint64_t)i) : "memory");
    }
    __atomic_store_n(&DoneW, i, __ATOMIC_RELEASE);
  }
  return 0;
}

static void* Reader(void* a) {
  SetQos();
  ReaderFn R = (ReaderFn)(Code + 64 + Offset);
  for (long i = 1; i <= Iters; i++) {
    while (__atomic_load_n(&GoR, __ATOMIC_ACQUIRE) != i) {}
    uint64_t y, x;
    long spin = 0;
    do {
      if (!LoadSide) {
        __asm__ volatile("ldar %0, [%2]\n ldar %1, [%3]\n" : "=&r"(y), "=&r"(x) : "r"(Y), "r"(X) : "memory");
      } else {
        y = R(Y, X, &x);
      }
    } while (y != (uint64_t)i && ++spin < 200);
    if (y == (uint64_t)i) {
      SeenY++;
      if (x != (uint64_t)i) {
        Forbidden++;
      }
    }
    __atomic_store_n(&DoneR, i, __ATOMIC_RELEASE);
  }
  return 0;
}

int main(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: XModProbe st-orig|st-patched|st-gap|st-cycle|ld-orig|ld-patched|ld-gap|ld-cycle iterations [bg 0/1] [straddle]\n");
    return 2;
  }
  LoadSide = argv[1][0] == 'l';
  const char* m = argv[1] + 3;
  Mode = !strcmp(m, "orig") ? 0 : !strcmp(m, "patched") ? 1 : !strcmp(m, "gap") ? 2 : 3;
  Iters = atol(argv[2]);
  Bg = argc > 3 ? atoi(argv[3]) : 0;
  if (argc > 4 && !strcmp(argv[4], "straddle")) {
    Offset = LoadSide ? 31 : 29; // the pair's first word is word 95 of the page: bytes 380 to 387
  }
  // (CTR_EL0 is not readable at EL0 on macOS: mrs traps with SIGILL.)
  Code = mmap(0, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  pthread_jit_write_protect_np(0);
  Build();
  pthread_jit_write_protect_np(1);
  sys_icache_invalidate(Code, 16384);
  char* mem = aligned_alloc(16384, 16384 * 4);
  memset(mem, 0, 16384 * 4);
  X = (uint64_t*)mem;
  Y = (uint64_t*)(mem + 16384);
  pthread_t w, r, p;
  pthread_create(&w, 0, Writer, 0);
  pthread_create(&r, 0, Reader, 0);
  if (Mode == 3) {
    pthread_create(&p, 0, Patcher, 0);
  }
  SetQos();
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  for (long i = 1; i <= Iters; i++) {
    __atomic_store_n(&GoR, i, __ATOMIC_RELEASE);
    __atomic_store_n(&GoW, i, __ATOMIC_RELEASE);
    // Poll (a creator blocked in a join lends its priority).
    while (__atomic_load_n(&DoneW, __ATOMIC_ACQUIRE) != i || __atomic_load_n(&DoneR, __ATOMIC_ACQUIRE) != i) {}
  }
  clock_gettime(CLOCK_MONOTONIC, &t1);
  Stop = 1;
  pthread_join(w, 0);
  pthread_join(r, 0);
  if (Mode == 3) {
    pthread_join(p, 0);
  }
  size_t n = 0;
  pthread_cpu_number_np(&n);
  printf("mode=%s straddle=%d bg=%d iters=%ld seenY=%llu forbidden=%llu patch_cycles=%llu seconds=%.1f main_cpu=%zu\n", argv[1], Offset != 0, Bg,
         Iters, (unsigned long long)SeenY, (unsigned long long)Forbidden, (unsigned long long)Cycles,
         (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9,
         n);
  return 0;
}
