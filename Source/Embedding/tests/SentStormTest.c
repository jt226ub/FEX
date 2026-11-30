/* SPDX-License-Identifier: MIT */
/*
 * Signals sent to a thread running guest code while that thread takes faults (round 5
 * gate, round1-work/r5-reports/sent-signal.md).
 *
 * macOS delivers a SIGSEGV or SIGBUS sent from another thread with the syndrome and the
 * address of a fault the thread is taking at that moment, when the kernel resolves that
 * fault itself (a first touch of a page, a page-in of a file page): si_addr equals the
 * context's FAR and the syndrome is a data or instruction abort, exactly as for a real
 * fault. The library took such a SIGSEGV for the guest's page fault at a mapped address
 * (sent-segv-during-guest-code: about 2 runs in 400), or handled it silently as one of its
 * own faults (the signal was lost).
 *
 * Each storm sends one signal at a time from another thread (the next once the last was
 * handled or after a second without either outcome: that one counts as lost) while the
 * guest does something that makes the thread take faults; afterwards the accounting must
 * be exact: every sent signal reached the embedder's handler, none stopped the run, none
 * was lost, and the guest's work is right.
 *
 *  sent-segv-fresh-pages             guest stores to a fresh page per iteration (first
 *                                    touches), memory not registered;
 *  sent-segv-fresh-pages-registered  the same with the memory registered (the library
 *                                    re-ran such faults silently: signals lost);
 *  sent-segv-file-code               guest code in a file mapping, one block per 16K page:
 *                                    the translator's guarded reads take the page-ins;
 *  sent-segv-code-writes             registered code pages written by the guest (real
 *                                    code-write faults, SIGBUS, handled by the library);
 *  sent-segv-misaligned-atomics      locked adds across a 16-byte boundary, a new
 *                                    translation every pass (alignment faults, SIGBUS,
 *                                    that the library handles by rewriting the access);
 *  sent-segv-real-faults             the converse: real faults (an unmapped address,
 *                                    SIGSEGV; a PROT_NONE page, SIGBUS) between first
 *                                    touches, each reported exactly once with its address
 *                                    and access kind;
 *  sent-sigbus-fresh-pages           a SIGBUS storm over first touches: MEASURED, not
 *                                    asserted beyond the guest's result and no loss of a
 *                                    real fault (a sent SIGBUS that coincides with a
 *                                    resolved fault is a stated limit, see fexmac.h).
 */
#include "TestSupport.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static atomic_int Delivered;
static void CountingHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal;
  (void)Info;
  (void)Context;
  atomic_fetch_add(&Delivered, 1);
}

struct Storm {
  pthread_t Target;
  fexmac_thread* Thread;
  int Signal;
  int Count;
  atomic_int Sent;
  atomic_int Stopped; /* runs stopped by something other than the stop request */
  atomic_int Lost;
  atomic_int Done;
};

static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

static void* StormMain(void* Arg) {
  struct Storm* S = Arg;
  struct timespec T = {0, 20000};
  nanosleep(&T, NULL);
  for (int i = 0; i < S->Count; ++i) {
    const int Before = atomic_load(&Delivered) + atomic_load(&S->Stopped);
    pthread_kill(S->Target, S->Signal);
    atomic_fetch_add(&S->Sent, 1);
    const uint64_t Start = NowNs();
    while (atomic_load(&Delivered) + atomic_load(&S->Stopped) == Before) {
      if (NowNs() - Start > 1000000000ull) {
        atomic_fetch_add(&S->Lost, 1);
        break;
      }
      nanosleep(&T, NULL);
    }
  }
  atomic_store(&S->Done, 1);
  fexmac_thread_request_stop(S->Thread);
  return NULL;
}

static void InstallCounting(void) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = CountingHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  fexmac_install_fault_handlers();
}

static void StartStorm(struct Storm* S, fexmac_thread* Thread, int Signal, int Count, pthread_t* T) {
  memset(S, 0, sizeof(*S));
  S->Target = pthread_self();
  S->Thread = Thread;
  S->Signal = Signal;
  /* FEXMAC_STORM_SIGNALS overrides the count (0: no storm, for looking at the guest alone). */
  S->Count = getenv("FEXMAC_STORM_SIGNALS") ? atoi(getenv("FEXMAC_STORM_SIGNALS")) : Count;
  pthread_create(T, NULL, StormMain, S);
}

static void Report(const char* Name, struct Storm* S, int Asserted) {
  printf("  %s: %d sent, %d reached the handler, %d stopped the run, %d lost\n", Name, atomic_load(&S->Sent), atomic_load(&Delivered),
         atomic_load(&S->Stopped), atomic_load(&S->Lost));
  if (Asserted) {
    Check(atomic_load(&Delivered) == S->Count && atomic_load(&S->Stopped) == 0 && atomic_load(&S->Lost) == 0,
          "%s: every sent signal reached the embedder's handler (none stopped the run, none lost)", Name);
  }
}

/* ---- fresh pages ---- */

#define FRESH_SIZE ((size_t)8 << 30)
static const uint8_t FreshLoop[] = {
  0x89, 0x03,                               /* .l: mov [rbx], eax */
  0x48, 0x81, 0xC3, 0x00, 0x40, 0x00, 0x00, /* add rbx, 0x4000 */
  0x48, 0xFF, 0xC9,                         /* dec rcx */
  0x75, 0xF2,                               /* jnz .l */
  0xF4};                                    /* hlt */

static void FreshPages(int Signal, int Register, const char* Name, int Asserted) {
  InstallCounting();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  memcpy(Code, FreshLoop, sizeof FreshLoop);
  uint8_t* Data = mmap(NULL, FRESH_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (Data == MAP_FAILED) {
    Check(0, "could not reserve the data region");
    return;
  }
  if (Register) {
    CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Code, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
                "register code");
    CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Data, FRESH_SIZE, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "register data");
  }
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  const uint32_t Value = 0x5A5A1234u;
  S.gpr[RAX] = Value;
  S.gpr[RBX] = (uint64_t)(uintptr_t)Data;
  S.gpr[RCX] = FRESH_SIZE / 0x4000;
  SetState(Thread, &S);
  struct Storm Storm;
  pthread_t T;
  StartStorm(&Storm, Thread, Signal, 2000, &T);
  int Halted = 0, Printed = 0;
  for (;;) {
    fexmac_stop Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      break;
    }
    if (Stop.reason == FEXMAC_STOP_HALT) {
      Halted = 1; /* every page touched before the storm ended: wait for it */
      while (!atomic_load(&Storm.Done)) {
        usleep(1000);
      }
      continue;
    }
    atomic_fetch_add(&Storm.Stopped, 1);
    if (++Printed <= 3) {
      printf("  run stopped: reason %d (trap %u, address 0x%llx, access %u)\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address,
             Stop.access);
    }
  }
  pthread_join(T, NULL);
  Report(Name, &Storm, Asserted);
  S = GetState(Thread);
  const uint64_t End = S.gpr[RBX];
  uint64_t Wrong = 0, Pages = 0;
  for (uint64_t P = (uint64_t)(uintptr_t)Data; P < End; P += 0x4000, ++Pages) {
    Wrong += *(uint32_t*)(uintptr_t)P != Value;
  }
  printf("  guest stored to %llu fresh pages%s, %llu wrong\n", (unsigned long long)Pages, Halted ? " (all of them)" : "", (unsigned long long)Wrong);
  Check(Pages > 0 && Wrong == 0 && S.gpr[RCX] == FRESH_SIZE / 0x4000 - Pages, "%s: the guest's stores are right", Name);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
  munmap(Data, FRESH_SIZE);
}

static void TestFreshPages(void) {
  FreshPages(SIGSEGV, 0, "sent-segv-fresh-pages", 1);
}
static void TestFreshPagesRegistered(void) {
  FreshPages(SIGSEGV, 1, "sent-segv-fresh-pages-registered", 1);
}
static void TestSigbusFreshPages(void) {
  /* Measured only: a sent SIGBUS that coincides with a resolved fault cannot be told from
   * a real protection fault whose protection another thread lifted (see fexmac.h). */
  FreshPages(SIGBUS, 0, "sent-sigbus-fresh-pages", 0);
}

/* ---- guest code in a file mapping ---- */

static void TestFileCode(void) {
  InstallCounting();
  enum { Pages = 4096, Page = 0x4000 };
  char Dir[256], Path[320];
  MakeTestTempDir(Dir, sizeof Dir, "filecode");
  snprintf(Path, sizeof Path, "%s/code.bin", Dir);
  int Fd = open(Path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  uint8_t* Image = calloc(Pages, Page);
  for (int p = 0; p < Pages; ++p) {
    uint8_t* B = Image + (size_t)p * Page;
    if (p == Pages - 1) {
      B[0] = 0xF4; /* hlt */
      continue;
    }
    B[0] = 0x83; /* add eax, 1 */
    B[1] = 0xC0;
    B[2] = 0x01;
    B[3] = 0xE9; /* jmp rel32 to the next page */
    const int32_t Rel = Page - 8;
    memcpy(B + 4, &Rel, 4);
  }
  Check(write(Fd, Image, (size_t)Pages * Page) == (ssize_t)Pages * Page, "write the code file");
  free(Image);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Stack = MapGuestMemory(0x10000);
  fexmac_thread* Thread = CreateThreadAt(Context, 0, (uint64_t)(uintptr_t)(Stack + 0x10000 - 64));
  struct Storm Storm;
  pthread_t T;
  int Passes = 0, PassesRight = 0, Printed = 0;
  StartStorm(&Storm, Thread, SIGSEGV, 2000, &T);
  int Requested = 0;
  while (!Requested) {
    /* A new mapping for every pass: its pages are page-ins again. */
    uint8_t* Code = mmap(NULL, (size_t)Pages * Page, PROT_READ, MAP_PRIVATE, Fd, 0);
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RAX] = 0;
    SetState(Thread, &S);
    for (;;) {
      fexmac_stop Stop = Run(Thread);
      if (Stop.reason == FEXMAC_STOP_REQUESTED) {
        Requested = 1;
        break;
      }
      if (Stop.reason == FEXMAC_STOP_HALT) {
        ++Passes;
        PassesRight += GetState(Thread).gpr[RAX] == Pages - 1;
        break;
      }
      atomic_fetch_add(&Storm.Stopped, 1);
      if (++Printed <= 3) {
        printf("  run stopped: reason %d (trap %u, address 0x%llx)\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address);
      }
      if (Stop.reason == FEXMAC_STOP_GUEST_FAULT) {
        break; /* a fetch fault taken for a sent signal: the guest cannot go on; a new pass */
      }
    }
    /* Translations of the old mapping must not be reused for the next one. */
    fexmac_invalidate(Context, (uint64_t)(uintptr_t)Code, (uint64_t)Pages * Page);
    munmap(Code, (size_t)Pages * Page);
    if (atomic_load(&Storm.Done)) {
      break; /* the stop request may be left pending: the thread is destroyed below */
    }
  }
  pthread_join(T, NULL);
  Report("sent-segv-file-code", &Storm, 1);
  printf("  %d passes over %d pages of file-mapped code, %d with the right result\n", Passes, Pages, PassesRight);
  Check(PassesRight == Passes, "sent-segv-file-code: every pass that ended computed the right result");
  close(Fd);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- guest writes to its own (registered, translated) code pages ---- */

static void TestCodeWrites(void) {
  InstallCounting();
  static const fexmac_option Options[] = {{"SMCCHECKS", "mtrack"}};
  fexmac_context* Context = CreateContextWithOptions(Options, 1, NULL, NULL);
  enum { Size = 0x40000 };
  /* .l: mov [rbx], ecx; add rbx, 0x4000; cmp rbx, rdx; jb .s; mov rbx, rsi; .s: dec rcx; jnz .l; hlt
   * rbx walks a region whose pages each hold a translated block: the first store to each
   * page is a write to translated code (a real SIGBUS the library handles). A new region
   * for every pass, so every pass takes such faults. */
  const uint8_t Loop[] = {0x89, 0x0B, 0x48, 0x81, 0xC3, 0x00, 0x40, 0x00, 0x00, 0x48, 0x39, 0xD3, 0x72, 0x03, 0x48, 0x89, 0xF3, 0x48, 0xFF, 0xC9, 0x75, 0xEA, 0xF4};
  uint8_t* Code = MapGuestMemory(0x4000);
  memcpy(Code, Loop, sizeof Loop);
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Code, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC), FEXMAC_OK, "register code");
  uint8_t* Stack = MapGuestMemory(0x10000);
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "register stack");
  fexmac_thread* Thread = CreateThreadAt(Context, 0, (uint64_t)(uintptr_t)(Stack + 0x10000 - 64));
  struct Storm Storm;
  memset(&Storm, 0, sizeof Storm);
  pthread_t T;
  int Started = 0, Passes = 0, Printed = 0;
  uint64_t Stores = 0;
  for (;;) {
    uint8_t* Region = MapGuestMemory(Size);
    for (int p = 0; p < Size / 0x4000; ++p) {
      Region[p * 0x4000 + 0x100] = 0xC3; /* ret */
    }
    CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Region, Size, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
                "register the region");
    /* Translate every page's block (a call to each, returning to the hlt). */
    for (int p = 0; p < Size / 0x4000; ++p) {
      fexmac_x86_state S = GetState(Thread);
      S.rip = (uint64_t)(uintptr_t)(Region + p * 0x4000 + 0x100);
      S.gpr[RSP] = (uint64_t)(uintptr_t)(Stack + 0x10000 - 64);
      *(uint64_t*)(uintptr_t)S.gpr[RSP] = (uint64_t)(uintptr_t)(Code + sizeof Loop - 1);
      SetState(Thread, &S);
      fexmac_stop Stop = Run(Thread);
      if (Stop.reason != FEXMAC_STOP_HALT && Stop.reason != FEXMAC_STOP_REQUESTED) {
        atomic_fetch_add(&Storm.Stopped, 1);
      }
    }
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RBX] = (uint64_t)(uintptr_t)(Region + 0x200);
    S.gpr[RSI] = S.gpr[RBX];
    S.gpr[RDX] = (uint64_t)(uintptr_t)(Region + Size);
    S.gpr[RCX] = 64;
    SetState(Thread, &S);
    if (!Started) {
      StartStorm(&Storm, Thread, SIGSEGV, 2000, &T);
      Started = 1;
    }
    fexmac_stop Stop;
    for (;;) {
      Stop = Run(Thread);
      if (Stop.reason == FEXMAC_STOP_HALT || Stop.reason == FEXMAC_STOP_REQUESTED) {
        break;
      }
      atomic_fetch_add(&Storm.Stopped, 1);
      if (++Printed <= 3) {
        printf("  run stopped: reason %d (trap %u, address 0x%llx)\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address);
      }
    }
    if (Stop.reason == FEXMAC_STOP_HALT) {
      ++Passes;
      Stores += 64;
      uint64_t Wrong = 0;
      for (int p = 0; p < Size / 0x4000; ++p) {
        Wrong += *(uint32_t*)(uintptr_t)(Region + p * 0x4000 + 0x200) == 0;
      }
      Check(GetState(Thread).gpr[RCX] == 0 && Wrong == 0, "sent-segv-code-writes: the store loop finished and stored to every page");
    }
    CheckResult(fexmac_memory_unmap(Context, (uint64_t)(uintptr_t)Region, Size), FEXMAC_OK, "unregister the region");
    munmap(Region, Size);
    if (Stop.reason == FEXMAC_STOP_REQUESTED || atomic_load(&Storm.Done)) {
      break;
    }
  }
  pthread_join(T, NULL);
  Report("sent-segv-code-writes", &Storm, 1);
  const uint64_t CodeWrites = fexmac_memory_code_write_count(Context);
  printf("  %d passes, %llu guest stores to code pages, %llu handled as writes to translated code\n", Passes, (unsigned long long)Stores,
         (unsigned long long)CodeWrites);
  Check(Passes > 0 && CodeWrites >= (uint64_t)Passes * (Size / 0x4000), "sent-segv-code-writes: every pass took a code-write fault on every page");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- misaligned locked operations (alignment faults the library handles) ---- */

static void TestMisalignedAtomics(void) {
  InstallCounting();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  /* .l: lock add dword [rbx], 1; dec rcx; jnz .l; hlt (rbx crosses a 16-byte boundary: an
   * alignment fault the first time each translation runs it) */
  const uint8_t Loop[] = {0xF0, 0x83, 0x03, 0x01, 0x48, 0xFF, 0xC9, 0x75, 0xF7, 0xF4};
  memcpy(Code, Loop, sizeof Loop);
  uint32_t* Counter = (uint32_t*)(uintptr_t)(Code + 0x8000 + 0x3E);
  *Counter = 0;
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  struct Storm Storm;
  pthread_t T;
  StartStorm(&Storm, Thread, SIGSEGV, 2000, &T);
  uint64_t Expected = 0;
  int Passes = 0, Printed = 0;
  while (!atomic_load(&Storm.Done)) {
    /* A new translation every pass, so every pass takes the alignment fault. */
    fexmac_invalidate(Context, (uint64_t)(uintptr_t)Code, 0x4000);
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RBX] = (uint64_t)(uintptr_t)Counter;
    S.gpr[RCX] = 8;
    SetState(Thread, &S);
    fexmac_stop Stop;
    for (;;) {
      Stop = Run(Thread);
      if (Stop.reason == FEXMAC_STOP_HALT || Stop.reason == FEXMAC_STOP_REQUESTED) {
        break;
      }
      atomic_fetch_add(&Storm.Stopped, 1);
      if (++Printed <= 3) {
        printf("  run stopped: reason %d (trap %u, address 0x%llx)\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address);
      }
    }
    Expected += 8 - GetState(Thread).gpr[RCX];
    Passes += Stop.reason == FEXMAC_STOP_HALT;
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      break;
    }
  }
  pthread_join(T, NULL);
  Report("sent-segv-misaligned-atomics", &Storm, 1);
  printf("  %d passes, counter %u, expected %llu\n", Passes, *Counter, (unsigned long long)Expected);
  Check(Passes > 0 && *Counter == Expected, "sent-segv-misaligned-atomics: every locked add counted once");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- real faults during a storm ---- */

static void TestRealFaults(void) {
  InstallCounting();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  /* .l: mov [rbx], eax; add rbx, 0x4000; dec rcx; jnz .l; inc r8; mov eax, [rdx]; hlt */
  const uint8_t Loop[] = {0x89, 0x03, 0x48, 0x81, 0xC3, 0x00, 0x40, 0x00, 0x00, 0x48, 0xFF, 0xC9, 0x75, 0xF2, 0x49, 0xFF, 0xC0, 0x8B, 0x02, 0xF4};
  const size_t FaultingLoad = 17;
  memcpy(Code, Loop, sizeof Loop);
  uint8_t* Data = mmap(NULL, FRESH_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  /* The real faults: an address with no mapping (SIGSEGV) and a PROT_NONE page (SIGBUS). */
  uint8_t* Hole = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  munmap(Hole, 0x4000);
  uint8_t* None = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = (uint64_t)(uintptr_t)Data;
  S.gpr[RCX] = 16;
  S.gpr[RDX] = (uint64_t)(uintptr_t)Hole + 8;
  S.gpr[8] = 0;
  SetState(Thread, &S);
  struct Storm Storm;
  pthread_t T;
  StartStorm(&Storm, Thread, SIGSEGV, 2000, &T);
  uint64_t Faults = 0, Right = 0;
  int Printed = 0;
  for (;;) {
    fexmac_stop Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_REQUESTED) {
      break;
    }
    S = GetState(Thread);
    const uint64_t Expected = S.gpr[RDX];
    if (Stop.reason == FEXMAC_STOP_GUEST_FAULT && S.rip == (uint64_t)(uintptr_t)Code + FaultingLoad && S.gpr[RCX] == 0) {
      /* The real fault, reported once per time the loop reached the load (r8 counts them). */
      ++Faults;
      Right += Stop.trap_number == 14 && Stop.fault_address == Expected && Stop.access == FEXMAC_ACCESS_READ && S.gpr[8] == Faults;
      if (Stop.fault_address != Expected && ++Printed <= 3) {
        printf("  real fault reported at 0x%llx, expected 0x%llx\n", (unsigned long long)Stop.fault_address, (unsigned long long)Expected);
      }
      /* Next round: 16 more fresh pages, then the other kind of real fault. */
      S.rip = (uint64_t)(uintptr_t)Code;
      S.gpr[RCX] = 16;
      S.gpr[RDX] = (Faults & 1) ? (uint64_t)(uintptr_t)None + 16 : (uint64_t)(uintptr_t)Hole + 8;
      if (S.gpr[RBX] + 16 * 0x4000 > (uint64_t)(uintptr_t)Data + FRESH_SIZE) {
        S.gpr[RBX] = (uint64_t)(uintptr_t)Data;
      }
      SetState(Thread, &S);
      if (atomic_load(&Storm.Done)) {
        break;
      }
      continue;
    }
    atomic_fetch_add(&Storm.Stopped, 1);
    if (++Printed <= 3) {
      printf("  run stopped elsewhere: reason %d (trap %u, address 0x%llx, rip 0x%llx)\n", Stop.reason, Stop.trap_number,
             (unsigned long long)Stop.fault_address, (unsigned long long)S.rip);
    }
  }
  pthread_join(T, NULL);
  Report("sent-segv-real-faults", &Storm, 1);
  printf("  %llu real faults reported, %llu with the right address, access and count\n", (unsigned long long)Faults, (unsigned long long)Right);
  Check(Faults > 0 && Right == Faults, "sent-segv-real-faults: every real fault reported exactly once, at its address, as a read");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
  munmap(Data, FRESH_SIZE);
  munmap(None, 0x4000);
}

const struct Subtest SentStormSubtests[] = {
  {"sent-segv-fresh-pages", TestFreshPages, 0, NULL, NULL, 0},
  {"sent-segv-fresh-pages-registered", TestFreshPagesRegistered, 0, NULL, NULL, 0},
  {"sent-segv-file-code", TestFileCode, 0, NULL, NULL, 0},
  {"sent-segv-code-writes", TestCodeWrites, 0, NULL, NULL, 0},
  {"sent-segv-misaligned-atomics", TestMisalignedAtomics, 0, NULL, NULL, 0},
  {"sent-segv-real-faults", TestRealFaults, 0, NULL, NULL, 0},
  {"sent-sigbus-fresh-pages", TestSigbusFreshPages, 0, NULL, NULL, 0},
};
const size_t SentStormSubtestCount = sizeof(SentStormSubtests) / sizeof(SentStormSubtests[0]);
