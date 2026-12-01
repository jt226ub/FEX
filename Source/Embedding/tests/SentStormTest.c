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
 *  sent-segv-fused-stub              a long loop through a back-patch stub (TSO);
 *  sent-segv-byte-checks             a store into the running block's page (a code
 *                                    write, then byte-checked translations), every pass;
 *  sent-segv-host-calls              host calls whose functions make nested guest calls;
 *  sent-segv-cache-load              translations loaded from the code cache;
 *  sent-segv-real-faults             the converse: real faults (a PROT_NONE page, SIGBUS)
 *                                    between first touches, each reported exactly once
 *                                    with its address and access kind;
 *  sent-segv-real-segv-faults        the same with an unmapped address (a real SIGSEGV,
 *                                    the address checked unmapped before every use): a
 *                                    sent SIGSEGV arriving with a real one is coalesced
 *                                    with it by the kernel, so only "delivered or
 *                                    coalesced, never a stop" is asserted for those;
 *  sent-sigbus-fresh-pages           a SIGBUS storm over first touches: MEASURED, not
 *                                    asserted beyond the guest's result and no loss of a
 *                                    real fault (a sent SIGBUS that coincides with a
 *                                    resolved fault is a stated limit, see fexmac.h).
 */
#include "TestSupport.h"

#include <fcntl.h>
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

/* Whether the kernel has a region holding Address (a region starting above it does not). */
static int AddressMapped(uint64_t Address) {
  mach_vm_address_t Region = Address;
  mach_vm_size_t Size = 0;
  vm_region_basic_info_data_64_t Info;
  mach_msg_type_number_t Count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t Object = MACH_PORT_NULL;
  return mach_vm_region(mach_task_self(), &Region, &Size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Info, &Count, &Object) == KERN_SUCCESS &&
         Region <= Address;
}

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
  if (S->Thread) { /* NULL: the test ends its passes itself */
    fexmac_thread_request_stop(S->Thread);
  }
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
    int TranslateStopped = 0;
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
      if (Stop.reason == FEXMAC_STOP_REQUESTED) {
        /* The storm's final stop request ended this translation: the page holds no
         * translated block, so this pass cannot count (review 1, D4). */
        TranslateStopped = 1;
      } else if (Stop.reason != FEXMAC_STOP_HALT) {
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
    if (Stop.reason == FEXMAC_STOP_HALT && !TranslateStopped) {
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

/* ---- a long loop through a fused back-patch stub (TSO, an ordered access across 16 bytes) ---- */

static void TestFusedStub(void) {
  InstallCounting();
  static const fexmac_option Options[] = {{"TSOENABLED", "1"}};
  fexmac_context* Context = CreateContextWithOptions(Options, 1, NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  /* .l: mov rax, [rbx]; add r8, rax; dec rcx; jnz .l; hlt (rbx crosses 16 bytes: the first
   * run takes the alignment fault and the core puts the access in a stub; every later
   * iteration runs through the stub) */
  const uint8_t Loop[] = {0x48, 0x8B, 0x03, 0x49, 0x01, 0xC0, 0x48, 0xFF, 0xC9, 0x75, 0xF5, 0xF4};
  memcpy(Code, Loop, sizeof Loop);
  uint64_t* Value = (uint64_t*)(uintptr_t)(Code + 0x8000 + 0x3C);
  *Value = 3;
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  const uint64_t Count = (uint64_t)1 << 40;
  S.gpr[RBX] = (uint64_t)(uintptr_t)Value;
  S.gpr[RCX] = Count;
  S.gpr[8] = 0;
  SetState(Thread, &S);
  struct Storm Storm;
  pthread_t T;
  StartStorm(&Storm, Thread, SIGSEGV, 2000, &T);
  int Printed = 0;
  for (;;) {
    fexmac_stop Stop = Run(Thread);
    if (Stop.reason == FEXMAC_STOP_REQUESTED || Stop.reason == FEXMAC_STOP_HALT) {
      break;
    }
    atomic_fetch_add(&Storm.Stopped, 1);
    if (++Printed <= 3) {
      printf("  run stopped: reason %d (trap %u, address 0x%llx)\n", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address);
    }
  }
  pthread_join(T, NULL);
  Report("sent-segv-fused-stub", &Storm, 1);
  S = GetState(Thread);
  const uint64_t Iterations = Count - S.gpr[RCX];
  printf("  %llu iterations through the stub, sum %llu\n", (unsigned long long)Iterations, (unsigned long long)S.gpr[8]);
  Check(Iterations > 0 && S.gpr[8] == 3 * Iterations, "sent-segv-fused-stub: every load through the stub counted once");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- a page's move to byte checks: a store into the page of the running block ---- */

static void TestByteChecks(void) {
  InstallCounting();
  static const fexmac_option Options[] = {{"SMCCHECKS", "mtrack"}};
  fexmac_context* Context = CreateContextWithOptions(Options, 1, NULL, NULL);
  uint8_t* Stack = MapGuestMemory(0x10000);
  CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "register stack");
  fexmac_thread* Thread = CreateThreadAt(Context, 0, (uint64_t)(uintptr_t)(Stack + 0x10000 - 64));
  /* .l: mov [rbx], eax; dec rcx; jnz .l; hlt, with rbx in the block's own page: the first
   * store is a write to translated code; the page then holds byte-checked translations. */
  const uint8_t Loop[] = {0x89, 0x03, 0x48, 0xFF, 0xC9, 0x75, 0xF9, 0xF4};
  struct Storm Storm;
  memset(&Storm, 0, sizeof Storm);
  pthread_t T;
  int Started = 0, Passes = 0, Printed = 0;
  fexmac_translation_counters Before;
  fexmac_translation_counters_init(&Before);
  fexmac_context_get_counters(Context, &Before);
  const uint64_t WritesBefore = fexmac_memory_code_write_count(Context);
  for (;;) {
    uint8_t* Page = MapGuestMemory(0x4000);
    memcpy(Page, Loop, sizeof Loop);
    CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Page, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
                "register the page");
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Page;
    S.gpr[RBX] = (uint64_t)(uintptr_t)Page + 0x800;
    S.gpr[RAX] = 0x1234;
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
      Check(GetState(Thread).gpr[RCX] == 0 && *(uint32_t*)(uintptr_t)(Page + 0x800) == 0x1234, "sent-segv-byte-checks: the loop finished and stored");
    }
    CheckResult(fexmac_memory_unmap(Context, (uint64_t)(uintptr_t)Page, 0x4000), FEXMAC_OK, "unregister the page");
    munmap(Page, 0x4000);
    if (Stop.reason == FEXMAC_STOP_REQUESTED || atomic_load(&Storm.Done)) {
      break;
    }
  }
  pthread_join(T, NULL);
  Report("sent-segv-byte-checks", &Storm, 1);
  fexmac_translation_counters After;
  fexmac_translation_counters_init(&After);
  fexmac_context_get_counters(Context, &After);
  const uint64_t Writes = fexmac_memory_code_write_count(Context) - WritesBefore;
  printf("  %d passes, %llu writes to translated code, %llu byte-checked blocks compiled\n", Passes, (unsigned long long)Writes,
         (unsigned long long)(After.blocks_byte_checked - Before.blocks_byte_checked));
  Check(Passes > 0 && Writes >= (uint64_t)Passes && After.blocks_byte_checked - Before.blocks_byte_checked >= (uint64_t)Passes,
        "sent-segv-byte-checks: every pass moved its page to byte checks");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- host calls and nested guest calls ---- */

static uint64_t NestedFunction;
static fexmac_host_call_action NestingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)UserData;
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = NestedFunction;
  C.args[0] = Call->args[0];
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  if (fexmac_thread_call(Thread, &C, &Stop) != FEXMAC_OK || Stop.reason != FEXMAC_STOP_RETURNED) {
    Call->rax = 0; /* counted wrong by the guest's sum */
    return FEXMAC_HOST_CALL_RETURN;
  }
  Call->rax = C.rax;
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestHostCalls(void) {
  InstallCounting();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  /* 0: mov edi, ecx; call X (0x300); add r8, rax; dec rcx; jnz 0; hlt
   * F (0x200): lea eax, [rdi + 1]; ret. X calls F through fexmac_thread_call. */
  const uint8_t Loop[] = {0x89, 0xCF, 0xE8, 0xF9, 0x02, 0x00, 0x00, 0x49, 0x01, 0xC0, 0x48, 0xFF, 0xC9, 0x75, 0xF1, 0xF4};
  memcpy(Code, Loop, sizeof Loop);
  const uint8_t F[] = {0x8D, 0x47, 0x01, 0xC3};
  memcpy(Code + 0x200, F, sizeof F);
  NestedFunction = (uint64_t)(uintptr_t)Code + 0x200;
  CheckResult(fexmac_host_call_add(Context, (uint64_t)(uintptr_t)Code + 0x300, NestingHost, NULL), FEXMAC_OK, "register the host-call point");
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  struct Storm Storm;
  memset(&Storm, 0, sizeof Storm);
  pthread_t T;
  int Started = 0, Passes = 0, PassesRight = 0, Printed = 0;
  while (!atomic_load(&Storm.Done)) {
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RSP] = (uint64_t)(uintptr_t)(Code + 0x10000 - 64);
    S.gpr[RCX] = 200;
    S.gpr[8] = 0;
    SetState(Thread, &S);
    if (!Started) {
      StartStorm(&Storm, NULL, SIGSEGV, 2000, &T); /* no stop request: it could stop a nested call */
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
      /* sum over c = 200..1 of (c + 1) */
      PassesRight += GetState(Thread).gpr[8] == 200 * 201 / 2 + 200;
    }
  }
  pthread_join(T, NULL);
  Report("sent-segv-host-calls", &Storm, 1);
  printf("  %d passes of 200 host calls each making a nested guest call, %d with the right sum\n", Passes, PassesRight);
  Check(Passes > 0 && PassesRight == Passes, "sent-segv-host-calls: every host call and nested guest call returned the right value");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ---- translations loaded from the code cache ---- */

static void QuietLog(fexmac_log_level Level, const char* Message, void* UserData) {
  (void)UserData;
  (void)Level;
  (void)Message;
}

static fexmac_context* CacheContext(const char* Dir) {
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.log = QuietLog;
  Config.code_cache_enabled = 1;
  Config.code_cache_directory = Dir;
  fexmac_context* Context = NULL;
  CheckResult(fexmac_context_create(&Config, &Context), FEXMAC_OK, "create a context with the code cache");
  return Context;
}

static void TestCacheLoad(void) {
  InstallCounting();
  char Dir[256];
  MakeTestTempDir(Dir, sizeof Dir, "storm-cache");
  enum { Blocks = 2048, Page = 0x4000 };
  uint8_t* Code = MapGuestMemory((size_t)Blocks * Page);
  for (int p = 0; p < Blocks; ++p) {
    uint8_t* B = Code + (size_t)p * Page;
    if (p == Blocks - 1) {
      B[0] = 0xF4;
      continue;
    }
    /* add eax, 1; mov rcx, next page; jmp rcx (an indirect jump ends the block, so every
     * page is a block of its own) */
    B[0] = 0x83;
    B[1] = 0xC0;
    B[2] = 0x01;
    B[3] = 0x48;
    B[4] = 0xB9;
    const uint64_t Next = (uint64_t)(uintptr_t)(B + Page);
    memcpy(B + 5, &Next, 8);
    B[13] = 0xFF;
    B[14] = 0xE1;
  }
  uint8_t* Stack = MapGuestMemory(0x10000);
  /* First context: compile every block and save them. */
  fexmac_context* First = CacheContext(Dir);
  CheckResult(fexmac_memory_map(First, (uint64_t)(uintptr_t)Code, (uint64_t)Blocks * Page, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC), FEXMAC_OK, "register code");
  fexmac_thread* T1 = CreateThreadAt(First, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Stack + 0x10000 - 64));
  const fexmac_stop S1 = Run(T1);
  Check(S1.reason == FEXMAC_STOP_HALT && GetState(T1).gpr[RAX] == Blocks - 1, "the first context computed the result");
  fexmac_thread_destroy(T1);
  CheckResult(fexmac_context_flush_cache(First), FEXMAC_OK, "flush the cache");
  {
    fexmac_translation_counters C;
    fexmac_translation_counters_init(&C);
    fexmac_context_get_counters(First, &C);
    printf("  first context: cache state %d, %llu compiled, %llu queued, %llu dropped\n", C.cache_state, (unsigned long long)C.blocks_compiled,
           (unsigned long long)C.cache_entries_queued, (unsigned long long)C.cache_entries_dropped);
  }
  fexmac_context_destroy(First);
  /* Then contexts that load them, during the storm. */
  struct Storm Storm;
  memset(&Storm, 0, sizeof Storm);
  pthread_t T;
  int Started = 0, Passes = 0, PassesRight = 0, Printed = 0;
  uint64_t Loaded = 0;
  while (!atomic_load(&Storm.Done)) {
    fexmac_context* Context = CacheContext(Dir);
    CheckResult(fexmac_memory_map(Context, (uint64_t)(uintptr_t)Code, (uint64_t)Blocks * Page, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC), FEXMAC_OK,
                "register code");
    fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Stack + 0x10000 - 64));
    if (!Started) {
      StartStorm(&Storm, NULL, SIGSEGV, 2000, &T); /* no stop request: each pass is short */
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
      PassesRight += GetState(Thread).gpr[RAX] == Blocks - 1;
    }
    fexmac_translation_counters C;
    fexmac_translation_counters_init(&C);
    fexmac_context_get_counters(Context, &C);
    Loaded += C.blocks_loaded;
    if (Passes == 1 && Stop.reason == FEXMAC_STOP_HALT) {
      printf("  a loading context: cache state %d, %llu compiled, %llu loaded, %llu rejected\n", C.cache_state, (unsigned long long)C.blocks_compiled,
             (unsigned long long)C.blocks_loaded, (unsigned long long)C.cache_entries_rejected);
    }
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
  pthread_join(T, NULL);
  Report("sent-segv-cache-load", &Storm, 1);
  printf("  %d passes over %d cached blocks, %d right; %llu blocks loaded from the cache\n", Passes, Blocks, PassesRight, (unsigned long long)Loaded);
  Check(Passes > 0 && PassesRight == Passes && Loaded >= (uint64_t)Passes * (Blocks / 2), "sent-segv-cache-load: translations were loaded and ran right");
}

/* ---- real faults during a storm ---- */

static void RealFaults(int Unmapped) {
  InstallCounting();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  /* .l: mov [rbx], eax; add rbx, 0x4000; dec rcx; jnz .l; inc r8; mov eax, [rdx]; hlt */
  const uint8_t Loop[] = {0x89, 0x03, 0x48, 0x81, 0xC3, 0x00, 0x40, 0x00, 0x00, 0x48, 0xFF, 0xC9, 0x75, 0xF2, 0x49, 0xFF, 0xC0, 0x8B, 0x02, 0xF4};
  const size_t FaultingLoad = 17;
  memcpy(Code, Loop, sizeof Loop);
  uint8_t* Data = mmap(NULL, FRESH_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  /* The real faults: an address with no mapping (SIGSEGV) and a PROT_NONE page (SIGBUS). */
  /* The real faults: an address with no mapping (SIGSEGV) and a PROT_NONE page (SIGBUS).
   * The hole is a page unmapped in the middle of a reservation, checked to be unmapped
   * before every use (a later mmap may be placed in it: review 1, D3). */
  uint8_t* None = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* Reservation = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* Hole = Reservation + ((size_t)1 << 29);
  munmap(Hole, 0x4000);
  Check(!AddressMapped((uint64_t)(uintptr_t)Hole), "the hole is unmapped");
  uint64_t HoleTaken = 0, SegvFaults = 0, BusFaults = 0;
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = (uint64_t)(uintptr_t)Data;
  S.gpr[RCX] = 16;
  S.gpr[RDX] = Unmapped ? (uint64_t)(uintptr_t)Hole + 8 : (uint64_t)(uintptr_t)None + 16;
  S.gpr[8] = 0;
  SetState(Thread, &S);
  struct Storm Storm;
  pthread_t T;
  StartStorm(&Storm, Thread, SIGSEGV, Unmapped ? 400 : 2000, &T); /* each coalesced one costs the 1 s timeout */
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
      SegvFaults += Unmapped;
      BusFaults += !Unmapped;
      Right += Stop.trap_number == 14 && Stop.fault_address == Expected && Stop.access == FEXMAC_ACCESS_READ && S.gpr[8] == Faults;
      if (Stop.fault_address != Expected && ++Printed <= 3) {
        printf("  real fault reported at 0x%llx, expected 0x%llx\n", (unsigned long long)Stop.fault_address, (unsigned long long)Expected);
      }
      /* Next round: 16 more fresh pages, then the other kind of real fault. */
      S.rip = (uint64_t)(uintptr_t)Code;
      S.gpr[RCX] = 16;
      if (AddressMapped((uint64_t)(uintptr_t)Hole)) {
        ++HoleTaken; /* something was placed in the hole: use the next page of the reservation */
        Hole += 0x8000;
        munmap(Hole, 0x4000);
      }
      S.gpr[RDX] = Unmapped ? (uint64_t)(uintptr_t)Hole + 8 : (uint64_t)(uintptr_t)None + 16;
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
  /* A sent SIGSEGV that arrives while the thread takes a REAL SIGSEGV is coalesced with it
   * by the kernel (one delivery: the real fault's; without the library, 705 of 1,000 such
   * signals were never seen separately, sigprobe coalesce.c): it cannot reach the handler,
   * and the accounting for the unmapped kind allows such losses, none stopping the run. */
  Report(Unmapped ? "sent-segv-real-segv-faults" : "sent-segv-real-faults", &Storm, !Unmapped);
  if (Unmapped) {
    Check(atomic_load(&Storm.Stopped) == 0 && atomic_load(&Delivered) + atomic_load(&Storm.Lost) == Storm.Count,
          "sent-segv-real-segv-faults: every sent signal reached the handler or was coalesced with a real SIGSEGV (none stopped the run)");
  }
  printf("  %llu real faults reported (%llu SIGSEGV at the unmapped hole, %llu SIGBUS at the PROT_NONE page; the hole was taken %llu times), %llu with "
         "the right address, access, signal and count\n",
         (unsigned long long)Faults, (unsigned long long)SegvFaults, (unsigned long long)BusFaults, (unsigned long long)HoleTaken, (unsigned long long)Right);
  Check(Faults > 0 && Right == Faults && (Unmapped ? HoleTaken < Faults : 1),
        "every real fault reported exactly once, at its address, as a read");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
  munmap(Data, FRESH_SIZE);
  munmap(None, 0x4000);
  munmap(Reservation, (size_t)1 << 30);
}

static void TestRealFaults(void) {
  RealFaults(0);
}
static void TestRealSegvFaults(void) {
  RealFaults(1);
}

const struct Subtest SentStormSubtests[] = {
  {"sent-segv-fresh-pages", TestFreshPages, 0, NULL, NULL, 0},
  {"sent-segv-fresh-pages-registered", TestFreshPagesRegistered, 0, NULL, NULL, 0},
  {"sent-segv-file-code", TestFileCode, 0, NULL, NULL, 0},
  {"sent-segv-code-writes", TestCodeWrites, 0, NULL, NULL, 0},
  {"sent-segv-misaligned-atomics", TestMisalignedAtomics, 0, NULL, NULL, 0},
  {"sent-segv-fused-stub", TestFusedStub, 0, NULL, NULL, 0},
  {"sent-segv-byte-checks", TestByteChecks, 0, NULL, NULL, 0},
  {"sent-segv-host-calls", TestHostCalls, 0, NULL, NULL, 0},
  {"sent-segv-cache-load", TestCacheLoad, 0, NULL, NULL, 0},
  {"sent-segv-real-faults", TestRealFaults, 0, NULL, NULL, 0},
  {"sent-segv-real-segv-faults", TestRealSegvFaults, 0, NULL, NULL, 0},
  {"sent-sigbus-fresh-pages", TestSigbusFreshPages, 0, NULL, NULL, 0},
};
const size_t SentStormSubtestCount = sizeof(SentStormSubtests) / sizeof(SentStormSubtests[0]);
