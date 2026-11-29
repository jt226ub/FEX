/* SPDX-License-Identifier: MIT */
/* Example (round 4 final review): an embedder written from the documents alone. Run:
 *   fexmac_example_first_embedder <guest.bin> [cache directory]
 * Built from Source/Embedding/examples/first-embedder (guest.asm by nasm). */
/* A first embedder written from docs/macOS-using-the-runtime.md,
 * docs/macOS-embedding-interface.md and fexmac.h only. */
#include "fexmac.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define G 0x600000000000ull
#define CODE (G + 0x0000)
#define DATA (G + 0x4000)
#define RO1 (G + 0x8000)
#define RO2 (G + 0xC000)
#define STK1 (G + 0x10000)
#define STK2 (G + 0x30000)
#define SIZE 0x50000
#define IMPORTS (G + 0x100000)

static fexmac_context* Ctx;
static int Failures;
#define CHECK(c, ...) do { if (!(c)) { Failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define OK(r) do { fexmac_result r_ = (r); CHECK(r_ == FEXMAC_OK, "%s -> %s", #r, fexmac_result_string(r_)); } while (0)

static uint64_t GetCalls[2];

static fexmac_host_call_action Host(fexmac_thread* T, fexmac_host_call* C, void* U) {
  (void)U;
  switch (C->index) {
  case 0: { /* host_get(id) */
    unsigned id = (unsigned)C->args[0];
    CHECK((C->rsp & 15) == 8, "rsp at the point %" PRIx64, C->rsp);
    C->rax = id * 1000 + (GetCalls[id]++ & 1);
    return FEXMAC_HOST_CALL_RETURN;
  }
  case 1: { double a, b, r; memcpy(&a, C->xmm[0], 8); memcpy(&b, C->xmm[1], 8); r = a * b; memcpy(C->xmm[0], &r, 8); return FEXMAC_HOST_CALL_RETURN; }
  case 2: printf("guest says: %s\n", (const char*)(uintptr_t)C->args[0]); return FEXMAC_HOST_CALL_RETURN;
  case 3: {
    fexmac_guest_call Call; fexmac_stop Stop;
    fexmac_guest_call_init(&Call); fexmac_stop_init(&Stop);
    Call.function = C->args[0]; Call.args[0] = C->args[1];
    fexmac_result r = fexmac_thread_call(T, &Call, &Stop);
    CHECK(r == FEXMAC_OK && Stop.reason == FEXMAC_STOP_RETURNED, "nested call %d reason %d", r, Stop.reason);
    C->rax = Call.rax + 1;
    return FEXMAC_HOST_CALL_RETURN;
  }
  }
  return FEXMAC_HOST_CALL_RETURN;
}

struct Arg { unsigned id; uint64_t stack, ro; uint64_t rax, rdx; int faults; };

static void* ThreadMain(void* p) {
  struct Arg* A = p;
  fexmac_thread* T;
  OK(fexmac_thread_create(Ctx, &T));
  fexmac_x86_state S; fexmac_x86_state_init(&S);
  OK(fexmac_thread_get_state(T, &S));
  S.gpr[4] = A->stack; /* rsp */
  OK(fexmac_thread_set_state(T, &S));
  fexmac_guest_call Call; fexmac_stop Stop;
  fexmac_guest_call_init(&Call); fexmac_stop_init(&Stop);
  Call.function = CODE; Call.args[0] = A->id; Call.args[1] = A->ro;
  fexmac_result r = fexmac_thread_call(T, &Call, &Stop);
  while (r == FEXMAC_OK && Stop.reason != FEXMAC_STOP_RETURNED) {
    if (Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14) {
      A->faults++;
      printf("thread %u: page fault at %" PRIx64 " (access %u, error %x, si_code %d)\n", A->id, Stop.fault_address, Stop.access, Stop.error_code, Stop.si_code);
      uint64_t page = Stop.fault_address & ~0xFFFull;
      fexmac_result pr = fexmac_memory_protect(Ctx, page, 0x1000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      if (pr == FEXMAC_ERROR_UNSUPPORTED) {
        printf("thread %u: 4K protect refused (%s); protecting the 16K host page\n", A->id, fexmac_result_string(pr));
        pr = fexmac_memory_protect(Ctx, page & ~0x3FFFull, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      }
      OK(pr);
      r = fexmac_thread_run(T, &Stop);
      continue;
    }
    printf("thread %u: unexpected stop %d at %" PRIx64 "\n", A->id, Stop.reason, Stop.instruction_address);
    Failures++;
    break;
  }
  CHECK(r == FEXMAC_OK, "call result %s", fexmac_result_string(r));
  A->rax = Call.rax; A->rdx = Call.rdx;
  OK(fexmac_thread_destroy(T));
  return NULL;
}

int main(int argc, char** argv) {
  if ((fexmac_version() >> 16) != FEXMAC_VERSION_MAJOR || (fexmac_version() & 0xFFFF) < FEXMAC_VERSION_MINOR) {
    printf("library version %x, header %x\n", fexmac_version(), FEXMAC_VERSION);
    return 2;
  }
  void* M = mmap((void*)G, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (M != (void*)G) { printf("mmap at %llx got %p\n", G, M); return 2; }
  FILE* f = fopen(argc > 1 ? argv[1] : "guest.bin", "rb");
  if (!f) { perror("guest.bin"); return 2; }
  size_t n = fread((void*)CODE, 1, 0x4000, f); fclose(f);
  printf("guest code %zu bytes\n", n);
  memset((void*)RO1, 0x11, 0x8000);

  fexmac_option Opts[] = {{"TSOENABLED", "1"}, {"MULTIBLOCK", "1"}};
  static const char Identity[] = "first-embedder-check";
  fexmac_config Cfg; fexmac_config_init(&Cfg);
  Cfg.options = Opts; Cfg.option_count = 2;
  Cfg.code_cache_enabled = 1;
  Cfg.code_cache_directory = argc > 2 ? argv[2] : NULL;
  Cfg.guest_cpu_count = 6;
  Cfg.cache_build_identity = Identity; Cfg.cache_build_identity_size = sizeof(Identity) - 1;
  fexmac_result r = fexmac_context_create(&Cfg, &Ctx);
  if (r != FEXMAC_OK) { printf("context_create: %s\n", fexmac_result_string(r)); return 1; }
  OK(fexmac_install_fault_handlers());
  char Id[FEXMAC_CACHE_IDENTITY_SIZE];
  r = fexmac_context_cache_identity(Ctx, Id, sizeof Id);
  printf("cache identity: %s (%s); return address %" PRIx64 "\n", r == FEXMAC_OK ? Id : "-", fexmac_result_string(r), fexmac_context_return_address(Ctx));

  OK(fexmac_memory_map(Ctx, CODE, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC));
  OK(fexmac_memory_map(Ctx, DATA, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE));
  OK(fexmac_memory_map(Ctx, RO1, 0x8000, FEXMAC_PROT_READ));
  OK(fexmac_memory_map(Ctx, STK1, 0x40000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE));
  OK(fexmac_host_call_add_range(Ctx, IMPORTS, 16, 4, Host, NULL));

  struct Arg A[2] = {{0, STK1 + 0x20000, RO1, 0, 0, 0}, {1, STK2 + 0x20000, RO2, 0, 0, 0}};
  pthread_t P[2];
  for (int i = 0; i < 2; i++) pthread_create(&P[i], NULL, ThreadMain, &A[i]);
  for (int i = 0; i < 2; i++) pthread_join(P[i], NULL);
  for (int i = 0; i < 2; i++) {
    uint64_t want = (uint64_t)A[i].id * 1000 * 1000 + 500 + 6 + 50 + 0x1234;
    printf("thread %u: rax %" PRIu64 " (want %" PRIu64 "), cpuid count %" PRIu64 ", faults %d\n", A[i].id, A[i].rax, want, A[i].rdx, A[i].faults);
    CHECK(A[i].rax == want, "result");
    CHECK(A[i].rdx == 6, "guest cpu count");
    CHECK(A[i].faults == 1, "one fault");
  }
  CHECK(*(uint64_t*)DATA == 2000, "counter %" PRIu64, *(uint64_t*)DATA);
  fexmac_translation_counters Cnt; fexmac_translation_counters_init(&Cnt);
  OK(fexmac_context_get_counters(Ctx, &Cnt));
  printf("cache state %d, compiled %" PRIu64 ", loaded %" PRIu64 "\n", Cnt.cache_state, Cnt.blocks_compiled, Cnt.blocks_loaded);
  r = fexmac_context_flush_cache(Ctx);
  printf("flush: %s\n", fexmac_result_string(r));
  OK(fexmac_context_destroy(Ctx));
  printf("%s (%d failures)\n", Failures ? "FAILED" : "PASSED", Failures);
  return Failures != 0;
}
