/* SPDX-License-Identifier: MIT */
/*
 * Code on a host page with mixed guest protections (FEXMAC_PROT_ALLOW_UNENFORCED), the
 * self-modifying-code handling and the code cache.
 *
 * Layout: one 16K host page H holding guest page P0 (R+X, code: mov eax, imm32; hlt)
 * and P1..P3 (R+W, data). The host page is read/write for all four (the union), so a
 * guest store to P0 succeeds without a fault although P0 is read-only for the guest (the
 * documented limit of mixed pages; x86 would fault). The store is made by guest code on
 * another, enforced host page (mov [rdi], sil; hlt).
 *
 * Asked: after such a store changes P0's code, does the next run of P0 execute the new
 * bytes, or a translation of the old ones (compiled earlier in the run, or loaded from
 * the code cache)? And across runs, does a cache entry for P0 ever stand in for other
 * bytes at the same address (the cache keys code by its writability for the guest)?
 * Expected and required: never stale with SMCCHECKS mtrack (the default) or full; with
 * SMCCHECKS none nothing is detected anywhere (documented), recorded here.
 */
#include "TestSupport.h"

#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { BASE = 0, WRITER = 0x4000, REGION = 0x8000 };
static const uint64_t Address = 0x520000000000ull;

static void QuietLog(fexmac_log_level Level, const char* Message, void* User) {
  (void)Level;
  (void)Message;
  (void)User;
}

static uint8_t* MapRegion(void) {
  uint8_t* P = mmap((void*)Address, REGION, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (P == MAP_FAILED) {
    fprintf(stderr, "mmap failed\n");
    _exit(2);
  }
  memset(P, 0xCC, REGION);
  return P;
}

static void WriteCode(uint8_t* P, uint32_t Imm) {
  P[0] = 0xB8; /* mov eax, imm32 */
  memcpy(P + 1, &Imm, 4);
  P[5] = 0xF4; /* hlt */
}

static fexmac_context* Create(const char* SMC, const char* CacheDir) {
  fexmac_config Config;
  fexmac_config_init(&Config);
  static fexmac_option Options[1];
  Options[0].name = "SMCCHECKS";
  Options[0].value = SMC;
  Config.options = Options;
  Config.option_count = 1;
  Config.log = QuietLog;
  if (CacheDir) {
    Config.code_cache_enabled = 1;
    Config.code_cache_directory = CacheDir;
  }
  fexmac_context* Context = NULL;
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    fprintf(stderr, "context\n");
    _exit(2);
  }
  return Context;
}

static void Register(fexmac_context* Context, uint8_t* P, int CodeWritable) {
  const uint32_t Allow = FEXMAC_PROT_ALLOW_UNENFORCED;
  CheckResult(fexmac_memory_map(Context, (uint64_t)P, 0x1000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | (CodeWritable ? FEXMAC_PROT_WRITE : 0) | Allow),
              FEXMAC_OK, "register P0 (code)");
  CheckResult(fexmac_memory_map(Context, (uint64_t)P + 0x1000, 0x3000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | Allow), FEXMAC_OK,
              "register P1..P3 (data)");
  CheckResult(fexmac_memory_map(Context, (uint64_t)P + WRITER, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC), FEXMAC_OK, "register the writer's page");
}

/* Runs P0's code; returns eax. */
static uint32_t RunCode(fexmac_context* Context, uint8_t* P) {
  fexmac_thread* T = CreateThreadAt(Context, (uint64_t)P, 0);
  const fexmac_stop Stop = Run(T);
  const fexmac_x86_state S = GetState(T);
  fexmac_thread_destroy(T);
  return Stop.reason == FEXMAC_STOP_HALT ? (uint32_t)S.gpr[RAX] : 0xFFFFFFFFu;
}

/* A guest byte store of Value to Target, from the writer page. Returns the stop reason. */
static int GuestStore(fexmac_context* Context, uint8_t* P, uint8_t* Target, uint8_t Value) {
  fexmac_thread* T = CreateThreadAt(Context, (uint64_t)P + WRITER, 0);
  fexmac_x86_state S = GetState(T);
  S.gpr[RDI] = (uint64_t)Target;
  S.gpr[RSI] = Value;
  SetState(T, &S);
  const fexmac_stop Stop = Run(T);
  fexmac_thread_destroy(T);
  return Stop.reason;
}

static uint8_t* SetUp(void) {
  uint8_t* P = MapRegion();
  WriteCode(P, 1);
  /* mov [rdi], sil; hlt */
  const uint8_t Writer[] = {0x40, 0x88, 0x37, 0xF4};
  memcpy(P + WRITER, Writer, sizeof Writer);
  return P;
}

/* Within a run. */
static void RunWithin(const char* SMC, int RequireFresh) {
  fexmac_install_fault_handlers();
  uint8_t* P = SetUp();
  fexmac_context* Context = Create(SMC, NULL);
  Register(Context, P, 0);
  Check(RunCode(Context, P) == 1, "SMCCHECKS %s: P0 runs (eax 1)", SMC);
  const int Reason = GuestStore(Context, P, P + 1, 2);
  printf("  SMCCHECKS %s: guest store to read-only P0 on the mixed host page: stop reason %d (%s)\n", SMC, Reason,
         Reason == FEXMAC_STOP_HALT ? "the store happened, no fault" : "faulted");
  const uint32_t After = RunCode(Context, P);
  printf("  SMCCHECKS %s: P0 after the store: eax %u (%s)\n", SMC, After, After == 2 ? "new code" : "the old translation");
  if (RequireFresh) {
    Check(Reason != FEXMAC_STOP_HALT || After == 2, "SMCCHECKS %s: no stale translation after the store (eax %u)", SMC, After);
  } else {
    Check(Reason == FEXMAC_STOP_HALT && After == 1, "SMCCHECKS %s: nothing is detected, as documented (eax %u)", SMC, After);
  }
  /* A data store to P1 (legal) and P0 again. */
  Check(GuestStore(Context, P, P + 0x1010, 7) == FEXMAC_STOP_HALT && P[0x1010] == 7, "SMCCHECKS %s: a data store to P1 works", SMC);
  if (RequireFresh) {
    Check(RunCode(Context, P) == 2, "SMCCHECKS %s: P0 still right after the data store", SMC);
  }
  fexmac_context_destroy(Context);
}
static void TestWithinMtrack(void) {
  RunWithin("mtrack", 1);
}
static void TestWithinFull(void) {
  RunWithin("full", 1);
}
static void TestWithinNone(void) {
  RunWithin("none", 0);
}

/* Round 4 integration: the same with the stack instructions, which are release stores
 * and acquire loads with ordering on (the default). P0's code is mov eax, imm32; push rax;
 * pop rax; hlt (8 bytes); the writer replaces all 8 bytes with one `push` whose rsp points
 * just past them (lea rsp, [rdi + 8]; push rsi; hlt), a guest store to read-only P0 that
 * the mixed host page lets through. The next run must execute the new bytes. */
static uint32_t RunCodeWithStack(fexmac_context* Context, uint8_t* P) {
  fexmac_thread* T = CreateThreadAt(Context, (uint64_t)P, 0);
  fexmac_x86_state S = GetState(T);
  S.gpr[RSP] = (uint64_t)P + 0x3800; /* in P3, data */
  SetState(T, &S);
  const fexmac_stop Stop = Run(T);
  S = GetState(T);
  fexmac_thread_destroy(T);
  return Stop.reason == FEXMAC_STOP_HALT ? (uint32_t)S.gpr[RAX] : 0xFFFFFFFFu;
}

static void RunWithinStack(const char* SMC) {
  fexmac_install_fault_handlers();
  uint8_t* P = MapRegion();
  const uint8_t Old[8] = {0xB8, 1, 0, 0, 0, 0x50, 0x58, 0xF4};
  const uint8_t New[8] = {0xB8, 3, 0, 0, 0, 0x50, 0x58, 0xF4};
  memcpy(P, Old, 8);
  const uint8_t Writer[] = {0x48, 0x8D, 0x67, 0x08, 0x56, 0xF4};
  memcpy(P + WRITER, Writer, sizeof Writer);
  fexmac_context* Context = Create(SMC, NULL);
  Register(Context, P, 0);
  Check(RunCodeWithStack(Context, P) == 1, "SMCCHECKS %s: P0 (push, pop) runs (eax 1)", SMC);
  uint64_t Value;
  memcpy(&Value, New, 8);
  fexmac_thread* T = CreateThreadAt(Context, (uint64_t)P + WRITER, 0);
  fexmac_x86_state S = GetState(T);
  S.gpr[RDI] = (uint64_t)P;
  S.gpr[RSI] = Value;
  SetState(T, &S);
  const fexmac_stop Stop = Run(T);
  fexmac_thread_destroy(T);
  printf("  SMCCHECKS %s: push into read-only P0 on the mixed host page: stop reason %d\n", SMC, Stop.reason);
  const uint32_t After = RunCodeWithStack(Context, P);
  Check(Stop.reason != FEXMAC_STOP_HALT || After == 3, "SMCCHECKS %s: no stale translation after the push (eax %u)", SMC, After);
  fexmac_context_destroy(Context);
}
static void TestStackMtrack(void) {
  RunWithinStack("mtrack");
}
static void TestStackFull(void) {
  RunWithinStack("full");
}

static fexmac_translation_counters Counters(fexmac_context* Context) {
  fexmac_translation_counters C;
  fexmac_translation_counters_init(&C);
  fexmac_context_get_counters(Context, &C);
  return C;
}

/* Across runs, through the code cache. */
static void TestAcrossRuns(void) {
  fexmac_install_fault_handlers();
  char Dir[256];
  MakeTestTempDir(Dir, sizeof Dir, "mixed-page-cache");
  uint8_t* P = SetUp();

  /* Run 1: P0 = imm 1, translated and saved. */
  fexmac_context* Context = Create("mtrack", Dir);
  Register(Context, P, 0);
  Check(RunCode(Context, P) == 1, "run 1: eax 1");
  fexmac_context_flush_cache(Context);
  const fexmac_translation_counters C1 = Counters(Context);
  Check(C1.cache_state == FEXMAC_CACHE_ACTIVE && C1.cache_entries_queued > 0, "run 1: saved to the cache (queued %llu)",
        (unsigned long long)C1.cache_entries_queued);
  fexmac_context_destroy(Context);

  /* Run 2: other bytes at the same address. */
  WriteCode(P, 3);
  Context = Create("mtrack", Dir);
  Register(Context, P, 0);
  Check(RunCode(Context, P) == 3, "run 2: other bytes at the same address run as themselves (cache entries are matched against the bytes)");
  fexmac_context_flush_cache(Context);
  fexmac_context_destroy(Context);

  /* Run 3: the original bytes again (loaded from the cache), then the guest store. */
  WriteCode(P, 1);
  Context = Create("mtrack", Dir);
  Register(Context, P, 0);
  Check(RunCode(Context, P) == 1, "run 3: eax 1");
  const fexmac_translation_counters C3 = Counters(Context);
  printf("  run 3: compiled %llu loaded %llu\n", (unsigned long long)C3.blocks_compiled, (unsigned long long)C3.blocks_loaded);
  Check(C3.blocks_loaded > 0, "run 3: P0's code came from the cache (loaded %llu)", (unsigned long long)C3.blocks_loaded);
  const int Reason = GuestStore(Context, P, P + 1, 4);
  const uint32_t After = RunCode(Context, P);
  printf("  run 3: store reason %d, P0 after it: eax %u\n", Reason, After);
  Check(Reason != FEXMAC_STOP_HALT || After == 4, "run 3: a cached translation does not outlive the store (eax %u)", After);
  fexmac_context_flush_cache(Context);
  fexmac_context_destroy(Context);

  /* Run 4: P0 registered writable (RWX next to RW is enforced): another key, and the
   * store is detected by write protection. */
  WriteCode(P, 1);
  Context = Create("mtrack", Dir);
  Register(Context, P, 1);
  Check(RunCode(Context, P) == 1, "run 4 (P0 writable): eax 1");
  Check(GuestStore(Context, P, P + 1, 5) == FEXMAC_STOP_HALT && RunCode(Context, P) == 5, "run 4: a store to writable code is seen");
  fexmac_context_destroy(Context);
}

/* What the checks cost: a loop (add, xor, imul, dec, jnz) run from P0 on the mixed host
 * page and from the same bytes on an enforced read-only executable host page. Reported,
 * not checked (timings depend on the core type and the load). */
static double LoopNs(fexmac_context* Context, uint8_t* Code, uint64_t Iterations) {
  fexmac_thread* T = CreateThreadAt(Context, (uint64_t)Code, 0);
  fexmac_x86_state S = GetState(T);
  S.gpr[RCX] = Iterations;
  SetState(T, &S);
  struct timespec A, B;
  clock_gettime(CLOCK_MONOTONIC, &A);
  const fexmac_stop Stop = Run(T);
  clock_gettime(CLOCK_MONOTONIC, &B);
  fexmac_thread_destroy(T);
  Check(Stop.reason == FEXMAC_STOP_HALT, "loop halted");
  return ((double)(B.tv_sec - A.tv_sec) * 1e9 + (double)(B.tv_nsec - A.tv_nsec)) / (double)Iterations;
}
static void TestCost(void) {
  /* FEXMAC_QOS=user-interactive (Super/Performance cores) or background (Efficiency). */
  const char* Qos = getenv("FEXMAC_QOS");
  if (Qos) {
    pthread_set_qos_class_self_np(!strcmp(Qos, "background") ? QOS_CLASS_BACKGROUND : !strcmp(Qos, "utility") ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INTERACTIVE,
                                  0);
  }
  fexmac_install_fault_handlers();
  uint8_t* P = SetUp();
  /* .l: add eax, ecx; xor edx, eax; imul eax, edx; dec rcx; jnz .l; hlt */
  const uint8_t Loop[] = {0x01, 0xC8, 0x31, 0xC2, 0x0F, 0xAF, 0xC2, 0x48, 0xFF, 0xC9, 0x75, 0xF4, 0xF4};
  memcpy(P, Loop, sizeof Loop);
  memcpy(P + WRITER, Loop, sizeof Loop); /* the writer's page: an enforced R+X host page */
  fexmac_context* Context = Create("mtrack", NULL);
  Register(Context, P, 0);
  const uint64_t N = 20000000;
  LoopNs(Context, P, 1000);
  LoopNs(Context, P + WRITER, 1000);
  double Mixed = 1e30, Plain = 1e30;
  for (int i = 0; i < 5; ++i) {
    const double M = LoopNs(Context, P, N), E = LoopNs(Context, P + WRITER, N);
    Mixed = M < Mixed ? M : Mixed;
    Plain = E < Plain ? E : Plain;
  }
  size_t Cpu = 0;
  pthread_cpu_number_np(&Cpu);
  printf("  loop iteration: %.2f ns on an enforced page, %.2f ns on the mixed page (with byte checks): %.1fx (best of 5, %llu iterations; qos %s, "
         "last on CPU %zu)\n",
         Plain, Mixed, Mixed / Plain, (unsigned long long)N, Qos ? Qos : "default", Cpu);
  fexmac_context_destroy(Context);
}

/* The cache-key bit for checked code (round 4 review): a cache filled while P0's host
 * page is NOT mixed holds an unchecked translation of P0; a later run in which the page
 * is mixed must not use it, or a guest store to P0 is never seen. */
static void TestCacheThenMixed(void) {
  fexmac_install_fault_handlers();
  char Dir[256];
  MakeTestTempDir(Dir, sizeof Dir, "mixed-page-cache-then-mixed");
  uint8_t* P = SetUp();
  /* Run 1: the whole host page read+execute (enforced, not mixed), translated and saved. */
  fexmac_context* Context = Create("mtrack", Dir);
  CheckResult(fexmac_memory_map(Context, (uint64_t)P, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC), FEXMAC_OK, "run 1: P0's host page R+X, not mixed");
  CheckResult(fexmac_memory_map(Context, (uint64_t)P + WRITER, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC), FEXMAC_OK, "run 1: the writer's page");
  Check(RunCode(Context, P) == 1, "run 1: eax 1");
  fexmac_context_flush_cache(Context);
  const fexmac_translation_counters C1 = Counters(Context);
  Check(C1.cache_entries_queued > 0, "run 1: saved (queued %llu)", (unsigned long long)C1.cache_entries_queued);
  fexmac_context_destroy(Context);
  /* Run 2: the same bytes, the host page now mixed; the guest stores to P0. */
  Context = Create("mtrack", Dir);
  Register(Context, P, 0);
  Check(RunCode(Context, P) == 1, "run 2 (mixed): eax 1");
  const fexmac_translation_counters C2 = Counters(Context);
  printf("  run 2: compiled %llu loaded %llu\n", (unsigned long long)C2.blocks_compiled, (unsigned long long)C2.blocks_loaded);
  const int Reason = GuestStore(Context, P, P + 1, 2);
  const uint32_t After = RunCode(Context, P);
  printf("  run 2: store reason %d, P0 after it: eax %u\n", Reason, After);
  Check(Reason != FEXMAC_STOP_HALT || After == 2, "run 2: the translation cached from the unmixed page did not stand in for checked code (eax %u)", After);
  fexmac_context_destroy(Context);
}

const struct Subtest MixedPageSubtests[] = {
  {"mixed-page-cache-then-mixed", TestCacheThenMixed, 0, NULL, NULL, 0},
  {"mixed-page-smc-mtrack", TestWithinMtrack, 0, NULL, NULL, 0},
  {"mixed-page-smc-full", TestWithinFull, 0, NULL, NULL, 0},
  {"mixed-page-smc-none", TestWithinNone, 0, NULL, NULL, 0},
  {"mixed-page-stack-mtrack", TestStackMtrack, 0, NULL, NULL, 0},
  {"mixed-page-stack-full", TestStackFull, 0, NULL, NULL, 0},
  {"mixed-page-cache", TestAcrossRuns, 0, NULL, NULL, 0},
  {"mixed-page-cost", TestCost, 0, NULL, NULL, 0},
};
const size_t MixedPageSubtestCount = sizeof(MixedPageSubtests) / sizeof(MixedPageSubtests[0]);
