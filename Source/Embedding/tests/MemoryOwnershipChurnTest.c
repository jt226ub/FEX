/* SPDX-License-Identifier: MIT */
/* fexmac 2.4: protection-ownership stress with protect/release churn: the fifth review's
 * variant (Own5.c) of the first review's stress, adopted. The text below is the original's;
 * what the variant adds is in the fifth review, C, and at main().
 * fexmac 2.4: protection-ownership stress, written by the first review of round 5, item 1b,
 * and adopted. Without arguments it runs two phases of 5 s, each in its own process: ONE
 * guest thread (every guest store to X is a code write through the write-protection
 * window: the library's own protection changes race the limiter; with several guest
 * threads a page leaves write protection at its first code write, so the window path would
 * not be exercised: second review, E8) and TWO guest threads (OWN_GUESTS=2).
 * Reviewer 1: protection-ownership stress for fexmac 2.4.
 * One 16K host page X holds guest code and two guest counters (so every guest store is a
 * code write: ResolveCodeWrite/FinishCodeWrite churn). Concurrently:
 *  - 2 guest threads loop storing to X (inc counters);
 *  - a thread opening and closing write windows on X (write_begin/_end, forced and not);
 *  - a thread toggling the guest protection of X's last 4K page (RWX <-> RW);
 *  - SIGUSR1 at a high rate to the guest threads; the handler narrows X to R while armed;
 *  - the limiter: arm (limit R) ... check ... disarm (limit RW), in a loop.
 * Checks while armed (after limit(R) returned, before limit(RW) is called):
 *  - the host protection of X (mach_vm_region) never includes write;
 *  - no guest store to X lands (counters unchanged).
 * Usage: own <seconds> [nolock]  (nolock: fexmac_testing_apply_without_page_lock(1),
 * only with the testing library: the control that the check can fail). */
#include "fexmac.h"
#ifdef OWN_TESTING
#include "fexmac_testing.h"
#endif
#include <inttypes.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define P16K 0x4000ull
static uint64_t A(const void* P) { return (uint64_t)(uintptr_t)P; }
static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}
static int HostProt(const void* Address) {
  mach_vm_address_t Region = A(Address);
  mach_vm_size_t Size = 0;
  vm_region_basic_info_data_64_t Info;
  mach_msg_type_number_t Count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t Object = MACH_PORT_NULL;
  if (mach_vm_region(mach_task_self(), &Region, &Size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Info, &Count, &Object) != KERN_SUCCESS ||
      Region > A(Address)) {
    return -1;
  }
  return Info.protection & (VM_PROT_READ | VM_PROT_WRITE);
}
static void Put(uint8_t** P, const char* Hex) {
  while (*Hex) {
    while (*Hex == ' ') ++Hex;
    if (!*Hex) break;
    *(*P)++ = (uint8_t)strtoul(Hex, (char**)&Hex, 16);
  }
}
static void MovImm(uint8_t** P, int Reg, uint64_t V) {
  *(*P)++ = 0x48;
  *(*P)++ = (uint8_t)(0xB8 + Reg);
  memcpy(*P, &V, 8);
  *P += 8;
}

static fexmac_context* Ctx;
static uint8_t *X, *Data, *Stack;
static _Atomic int Stop, Armed;
static uint8_t* Y;
static _Atomic uint64_t ArmedFaults, OtherFaults, SigLimits, Windows, Toggles, GuestRuns;
static pthread_t GuestHost[2];
static fexmac_thread* Guest[2];
static struct sigaction Prev[2];

static void Fault(int Sig, siginfo_t* Info, void* Uc) {
  const uint64_t Ad = A(Info->si_addr);
  if ((Ad >= A(X) && Ad < A(X) + P16K) || (Ad >= A(Y) && Ad < A(Y) + P16K)) {
    if (atomic_load(&Armed)) {
      atomic_fetch_add(&ArmedFaults, 1);
      sched_yield();
    } else {
      atomic_fetch_add(&OtherFaults, 1);
      if (atomic_load(&Stop)) {
        /* The limiter has finished, but a SIGUSR1 handler that saw Armed before the last
         * disarm may have narrowed X again after it: nothing would lift that, and the
         * guest threads would fault for ever with the main thread waiting for them (seen
         * once in about 350 runs under induced load). */
        fexmac_memory_limit(Ctx, A(X), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
        fexmac_memory_limit(Ctx, A(Y), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
      }
    }
    return; /* never lifts while running: the limiter does */
  }
  struct sigaction* P = &Prev[Sig == SIGBUS];
  if (P->sa_flags & SA_SIGINFO) P->sa_sigaction(Sig, Info, Uc);
  else signal(Sig, SIG_DFL);
}
static void Usr1(int Sig) {
  (void)Sig;
  if (atomic_load(&Armed)) {
    fexmac_memory_limit(Ctx, A(X), P16K, FEXMAC_PROT_READ);
    fexmac_memory_limit(Ctx, A(Y), P16K, FEXMAC_PROT_READ);
    atomic_fetch_add(&SigLimits, 1);
  }
}
static void* GuestRun(void* Arg) {
  const int I = (int)(intptr_t)Arg;
  fexmac_x86_state S;
  fexmac_x86_state_init(&S);
  fexmac_thread_get_state(Guest[I], &S);
  S.rip = A(X);
  S.gpr[4] = A(Stack) + (uint64_t)(I + 1) * 0x8000 - 64;
  S.gpr[7] = A(X) + 0x2000 + 8 * (uint64_t)I; /* rdi: counter on X */
  S.gpr[6] = A(Data);                          /* rsi: stop flag */
  S.gpr[8] = A(Y);                             /* r8: the function on Y */
  fexmac_thread_set_state(Guest[I], &S);
  fexmac_stop St;
  fexmac_stop_init(&St);
  while (!atomic_load(&Stop)) {
    if (fexmac_thread_run(Guest[I], &St) != FEXMAC_OK) break;
    if (St.reason != FEXMAC_STOP_REQUESTED && St.reason != FEXMAC_STOP_HALT) {
      printf("guest %d stop %d at %#" PRIx64 " fault %#" PRIx64 "\n", I, St.reason, St.instruction_address, St.fault_address);
      break;
    }
    atomic_fetch_add(&GuestRuns, 1);
    fexmac_thread_get_state(Guest[I], &S);
    S.rip = A(X);
    fexmac_thread_set_state(Guest[I], &S);
  }
  return NULL;
}
static void* Windower(void* Arg) {
  (void)Arg;
  uint64_t N = 0;
  while (!atomic_load(&Stop)) {
    if (N++ & 1) {
      if (fexmac_memory_write_begin_ex(Ctx, A(X) + 0x3800, 16, FEXMAC_WRITE_FORCE, NULL) == FEXMAC_OK) fexmac_memory_write_end(Ctx, A(X) + 0x3800, 16);
    } else {
      if (fexmac_memory_write_begin(Ctx, A(Y) + 0x2000, 16) == FEXMAC_OK) fexmac_memory_write_end(Ctx, A(Y) + 0x2000, 16);
    }
    atomic_fetch_add(&Windows, 1);
  }
  return NULL;
}
static void* Toggler(void* Arg) {
  (void)Arg;
  uint64_t N = 0;
  while (!atomic_load(&Stop)) {
    fexmac_memory_protect(Ctx, A(Y), P16K, (N++ & 1) ? 7 : 5);
    atomic_fetch_add(&Toggles, 1);
  }
  return NULL;
}
static void* Kicker(void* Arg) {
  (void)Arg;
  while (!atomic_load(&Stop)) {
    pthread_kill(GuestHost[0], SIGUSR1);
    pthread_kill(GuestHost[1], SIGUSR1);
    usleep(30);
  }
  return NULL;
}

int main(int argc, char** argv) {
  if (argc == 1) {
    /* One phase of 5 s in its own process: two guest threads, with the churn the fifth
     * review added (page Y toggled R+X <-> RWX, so the library's code write protection is
     * kept, taken off and put on again all the time, beside windows and limits on X and Y). */
    char Command[1024];
    snprintf(Command, sizeof(Command), "OWN_GUESTS=2 perl -e 'alarm 120; exec {$ARGV[0]} @ARGV' '%s' 5", argv[0]);
    const int Status = system(Command);
    printf("%s: 1 subtests, %d failed\n", Status ? "FAIL" : "PASS", Status != 0);
    return Status != 0;
  }
  const int Seconds = argc > 1 ? atoi(argv[1]) : 10;
  const int NoLock = argc > 2 && !strcmp(argv[2], "nolock");
  const int NoWin = getenv("OWN_NOWIN") != NULL;
  struct sigaction Act;
  memset(&Act, 0, sizeof(Act));
  Act.sa_sigaction = Fault;
  Act.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Act, &Prev[0]);
  sigaction(SIGBUS, &Act, &Prev[1]);
  memset(&Act, 0, sizeof(Act));
  Act.sa_handler = Usr1;
  Act.sa_flags = SA_NODEFER | SA_RESTART;
  sigaction(SIGUSR1, &Act, NULL);
  fexmac_install_fault_handlers();
  fexmac_config Config;
  fexmac_config_init(&Config);
  if (fexmac_context_create(&Config, &Ctx) != FEXMAC_OK) return 2;
  X = mmap(NULL, P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  Data = mmap(NULL, P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  Stack = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  Y = mmap(NULL, P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  /* Y: add rax, 1 ; ret */
  Y[0] = 0x48; Y[1] = 0x83; Y[2] = 0xC0; Y[3] = 0x01; Y[4] = 0xC3;
  uint8_t* P = X;
  /* L: inc qword [rdi]; (64 nops) ; cmp qword [rsi], 0; je L; hlt */
  uint8_t* L = P;
  Put(&P, "48 ff 07 41 ff d0");
  for (int i = 0; i < 16; ++i) Put(&P, "90");
  Put(&P, "48 83 3e 00 0f 84");
  const int32_t Back = (int32_t)(A(L) - (A(P) + 4));
  memcpy(P, &Back, 4);
  P += 4;
  Put(&P, "f4");
  (void)MovImm;
  if (fexmac_memory_map(Ctx, A(X), P16K, 7) || fexmac_memory_map(Ctx, A(Data), P16K, 3) || fexmac_memory_map(Ctx, A(Stack), 0x10000, 3) || fexmac_memory_map(Ctx, A(Y), P16K, 7)) return 3;
#ifdef OWN_TESTING
  if (NoLock) fexmac_testing_apply_without_page_lock(1);
#else
  if (NoLock) {
    printf("nolock needs the testing build\n");
    return 2;
  }
#endif
  const int Guests = getenv("OWN_GUESTS") && atoi(getenv("OWN_GUESTS")) == 1 ? 1 : 2;
  for (int i = 0; i < Guests; ++i) {
    fexmac_thread_create(Ctx, &Guest[i]);
    pthread_create(&GuestHost[i], NULL, GuestRun, (void*)(intptr_t)i);
  }
  pthread_t W, T, K;
  if (NoWin) atomic_store(&Stop, 0);
  pthread_create(&W, NULL, NoWin ? (void* (*)(void*))Kicker : Windower, NULL);
  pthread_create(&T, NULL, Toggler, NULL);
  pthread_create(&K, NULL, Kicker, NULL);
  volatile uint64_t* C = (volatile uint64_t*)(X + 0x2000);
  uint64_t Cycles = 0, WideSeen = 0, Slipped = 0, Polls = 0, Unsupported = 0;
  const uint64_t Start = NowNs();
  while (NowNs() - Start < (uint64_t)Seconds * 1000000000ull) {
    fexmac_result R = fexmac_memory_limit(Ctx, A(X), P16K, FEXMAC_PROT_READ);
    if (R != FEXMAC_OK) ++Unsupported;
    if (fexmac_memory_limit(Ctx, A(Y), P16K, FEXMAC_PROT_READ) != FEXMAC_OK) ++Unsupported;
    atomic_store(&Armed, 1);
    const uint64_t C0 = C[0], C1 = C[1];
    const uint64_t T0 = NowNs();
    while (NowNs() - T0 < 200000) {
      const int Prot = HostProt(X), ProtY = HostProt(Y);
      ++Polls;
      if (Prot < 0 || (Prot & VM_PROT_WRITE) || ProtY < 0 || (ProtY & VM_PROT_WRITE)) {
        if (WideSeen++ < 5) printf("  cycle %" PRIu64 ": host protection %d while armed\n", Cycles, Prot);
      }
    }
    if (C[0] != C0 || C[1] != C1) {
      if (Slipped++ < 5) printf("  cycle %" PRIu64 ": guest store landed while armed (%" PRIu64 "->%" PRIu64 ", %" PRIu64 "->%" PRIu64 ")\n", Cycles, C0, C[0], C1, C[1]);
    }
    atomic_store(&Armed, 0);
    fexmac_memory_limit(Ctx, A(X), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    fexmac_memory_limit(Ctx, A(Y), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    const uint64_t T1 = NowNs();
    while (NowNs() - T1 < 100000) {
    }
    ++Cycles;
  }
  atomic_store(&Stop, 1);
  *(volatile uint64_t*)Data = 1;
  for (int i = 0; i < Guests; ++i) fexmac_thread_request_stop(Guest[i]);
  for (int i = 0; i < Guests; ++i) pthread_join(GuestHost[i], NULL);
  pthread_join(W, NULL);
  pthread_join(T, NULL);
  pthread_join(K, NULL);
  printf("cycles %" PRIu64 ", polls %" PRIu64 ", WIDE while armed %" PRIu64 ", SLIPPED stores %" PRIu64 ", limit errors %" PRIu64 "\n", Cycles, Polls,
         WideSeen, Slipped, Unsupported);
  printf("guest runs %" PRIu64 ", counters %" PRIu64 " %" PRIu64 ", armed faults %" PRIu64 ", unarmed faults %" PRIu64 ", signal limits %" PRIu64
         ", windows %" PRIu64 ", toggles %" PRIu64 ", code writes %" PRIu64 "\n",
         atomic_load(&GuestRuns), C[0], C[1], atomic_load(&ArmedFaults), atomic_load(&OtherFaults), atomic_load(&SigLimits), atomic_load(&Windows),
         atomic_load(&Toggles), fexmac_memory_code_write_count(Ctx));
  const uint64_t CodeWrites = fexmac_memory_code_write_count(Ctx);
  for (int i = 0; i < Guests; ++i) fexmac_thread_destroy(Guest[i]);
  fexmac_context_destroy(Ctx);
  /* With one guest thread every guest store is a code write: the window path must have
   * been exercised. */
  /* Fifth pass: with one guest thread and no host windows the first store to X is a code
   * write (X moves to byte checks; before, every store was one). With the host's windows
   * (the two-thread phase) a window may move X before any guest store faults: no count is
   * required there. */
  const int Fail = WideSeen || Slipped || (Guests == 1 && CodeWrites < 1);
  printf("%s\n", Fail ? "FAIL" : "PASS");
  return Fail;
}
