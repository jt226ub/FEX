/* SPDX-License-Identifier: MIT */
/*
 * G0: guest memory changed behind the library's back. Each subtest records what happens
 * TODAY when host code calls mprotect, mmap or munmap directly on registered guest
 * memory, between runs or during one (from a host function), and how fault handlers
 * chained three deep behave. These tests document behaviour, good or bad: each check
 * states the observed behaviour, so a change to it shows up here. Since fexmac 2.4
 * (round 5) they are the behaviour WITHOUT an announcement (the embedder forgot); the
 * announcements themselves are tested in MemoryChangeTest.c. See
 * docs/macOS-foreign-memory-design.md.
 */
#include "TestSupport.h"

#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ForeignMemoryTest.h"

#define PAGE16K 0x4000ull

struct G0 {
  uint8_t* Code;  /* 16K: guest code */
  uint8_t* Data;  /* 16K: guest data */
  uint8_t* Stack; /* 64K */
  uint64_t StackTop;
  fexmac_context* Context;
  fexmac_thread* Thread;
};

static void Put(uint8_t** P, const char* Hex) {
  while (*Hex) {
    while (*Hex == ' ') {
      ++Hex;
    }
    if (!*Hex) {
      break;
    }
    *(*P)++ = (uint8_t)strtoul(Hex, (char**)&Hex, 16);
  }
}
static void Put64(uint8_t** P, uint64_t V) {
  memcpy(*P, &V, 8);
  *P += 8;
}

static struct G0 Setup(fexmac_syscall_fn Syscall) {
  struct G0 G;
  G.Code = MapGuestMemory(PAGE16K);
  G.Data = MapGuestMemory(PAGE16K);
  G.Stack = MapGuestMemory(0x10000);
  G.StackTop = (uint64_t)(uintptr_t)G.Stack + 0x10000 - 64;
  fexmac_install_fault_handlers();
  G.Context = CreateContext(Syscall, NULL);
  return G;
}

static void Register(struct G0* G) {
  CheckResult(fexmac_memory_map(G->Context, (uint64_t)(uintptr_t)G->Code, PAGE16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
              "register code (RWX: the test and the guest write it)");
  CheckResult(fexmac_memory_map(G->Context, (uint64_t)(uintptr_t)G->Data, PAGE16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "register data");
  CheckResult(fexmac_memory_map(G->Context, (uint64_t)(uintptr_t)G->Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "register stack");
  fexmac_thread_create(G->Context, &G->Thread);
}

static fexmac_stop RunAt(struct G0* G, uint64_t Rip) {
  fexmac_x86_state S = GetState(G->Thread);
  S.rip = Rip;
  S.gpr[RSP] = G->StackTop;
  SetState(G->Thread, &S);
  return Run(G->Thread);
}

static void Teardown(struct G0* G) {
  fexmac_thread_destroy(G->Thread);
  fexmac_context_destroy(G->Context);
}

/* mov eax, imm32; hlt */
static void WriteReturnValue(uint8_t* At, uint32_t Value) {
  At[0] = 0xB8;
  memcpy(At + 1, &Value, 4);
  At[5] = 0xF4;
}

/* 1. Between runs: the host makes translated code writable with mprotect and rewrites
 *    it directly (no fexmac_memory_write_begin, no fexmac_invalidate). */
static void TestMprotectCodeBetweenRuns(void) {
  struct G0 G = Setup(NULL);
  WriteReturnValue(G.Code, 1);
  Register(&G);
  fexmac_stop Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 1, "first run: 1");
  /* The library write-protected the page for self-modifying-code detection. */
  Check(mprotect(G.Code, PAGE16K, PROT_READ | PROT_WRITE) == 0, "host mprotect(RW) on the translated code page succeeds");
  WriteReturnValue(G.Code, 2);
  Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  const uint64_t Got = GetState(G.Thread).gpr[RAX];
  printf("  TODAY: after a raw mprotect and a direct rewrite, the run returned %" PRIu64 " (%s)\n", Got, Got == 1 ? "STALE translation" : "new code");
  Check(Stop.reason == FEXMAC_STOP_HALT && Got == 1, "TODAY: the stale translation runs (the library never learnt of the change)");
  uint32_t Prot = 0;
  int Mapped = 0;
  fexmac_memory_query(G.Context, (uint64_t)(uintptr_t)G.Code, &Prot, &Mapped);
  Check(Prot == 7 && Mapped, "TODAY: fexmac_memory_query still reports RWX (its table is unchanged)");
  /* The guest now writes its own code: the page is writable on the host, so no fault,
   * so no detection either. */
  uint8_t* P = G.Code + 0x100;
  Put(&P, "c6 05"); /* mov byte [rip + d32], imm8: the imm32 of the mov at Code */
  const int32_t Disp = (int32_t)((int64_t)(uintptr_t)(G.Code + 1) - (int64_t)(uintptr_t)(P + 5));
  memcpy(P, &Disp, 4);
  P += 4;
  Put(&P, "03");
  const uint64_t Jump = (uint64_t)(uintptr_t)G.Code;
  Put(&P, "48 b8");
  Put64(&P, Jump);
  Put(&P, "ff e0"); /* jmp rax */
  Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code + 0x100);
  const uint64_t Got2 = GetState(G.Thread).gpr[RAX];
  printf("  TODAY: the guest rewrote its code after the raw mprotect; the run returned %#" PRIx64 " (expected 3 on x86)\n", Got2);
  Check(Stop.reason == FEXMAC_STOP_HALT && Got2 != 3, "TODAY: the guest's own write is not detected either (stale code runs)");
  Check(fexmac_memory_code_write_count(G.Context) == 0, "TODAY: no code write was handled");
  Teardown(&G);
}

/* 2. Between runs: the host makes registered data inaccessible with mprotect. */
static void TestMprotectDataBetweenRuns(void) {
  struct G0 G = Setup(NULL);
  uint8_t* P = G.Code;
  Put(&P, "48 b9");
  Put64(&P, (uint64_t)(uintptr_t)G.Data);
  Put(&P, "48 8b 01 f4"); /* mov rax, [rcx]; hlt */
  Register(&G);
  memset(G.Data, 0x11, 8);
  fexmac_stop Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  Check(Stop.reason == FEXMAC_STOP_HALT, "first run reads the data");
  Check(mprotect(G.Data, PAGE16K, PROT_NONE) == 0, "host mprotect(NONE) on registered data");
  for (int i = 0; i < 3; ++i) {
    Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
    printf("  TODAY: run %d: stop %d, signal %d, si_code %d, error code %#x, fault %#" PRIx64 "\n", i, Stop.reason, Stop.signal, Stop.si_code,
           Stop.error_code, Stop.fault_address);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.signal == SIGBUS && Stop.si_code == BUS_ADRERR && (Stop.error_code & FEXMAC_PF_PRESENT),
          "TODAY: reported as SIGBUS BUS_ADRERR (the guest's view allows it, the host refused), every time");
    Check(Stop.reserved == FEXMAC_FAULT_HOST_REFUSED, "since 2.4: flagged FEXMAC_FAULT_HOST_REFUSED");
  }
  Teardown(&G);
}

/* 3. Between runs: translated code made PROT_NONE, then unmapped, then replaced. The
 *    program ends with `syscall` (no callback: a stop) so that nothing reads its bytes. */
static void WriteReturnValueSyscall(uint8_t* At, uint32_t Value) {
  At[0] = 0xB8;
  memcpy(At + 1, &Value, 4);
  At[5] = 0x0F;
  At[6] = 0x05;
}

static void TestCodeGoneBetweenRuns(void) {
  struct G0 G = Setup(NULL);
  WriteReturnValueSyscall(G.Code, 1);
  Register(&G);
  fexmac_stop Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && GetState(G.Thread).gpr[RAX] == 1, "first run: 1");
  mprotect(G.Code, PAGE16K, PROT_NONE);
  Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  printf("  TODAY: code page PROT_NONE: stop %d, rax %" PRIu64 "\n", Stop.reason, GetState(G.Thread).gpr[RAX]);
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && GetState(G.Thread).gpr[RAX] == 1, "TODAY: the translation still runs (x86 would fault on the fetch)");
  munmap(G.Code, PAGE16K);
  Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  printf("  TODAY: code unmapped: stop %d, rax %" PRIu64 "\n", Stop.reason, GetState(G.Thread).gpr[RAX]);
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && GetState(G.Thread).gpr[RAX] == 1, "TODAY: code that no longer exists runs");
  uint8_t* New = mmap(G.Code, PAGE16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  Check(New == G.Code, "a new mapping at the same address");
  WriteReturnValueSyscall(G.Code, 9);
  Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  printf("  TODAY: new code mapped there: rax %" PRIu64 " (x86: 9)\n", GetState(G.Thread).gpr[RAX]);
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && GetState(G.Thread).gpr[RAX] == 1, "TODAY: the old translation runs instead of the new code");
  /* After the library is told (fexmac_memory_map, which discards), the new code runs. */
  fexmac_memory_map(G.Context, (uint64_t)(uintptr_t)G.Code, PAGE16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && GetState(G.Thread).gpr[RAX] == 9, "telling the library (fexmac_memory_map, which discards) fixes it: 9");
  Teardown(&G);
}

/* 3b. The same with `hlt`: the library reads the instruction byte at a stop to tell hlt
 *     from other #GP faults, and that read faulted on the PROT_NONE page: in round 4 this
 *     killed the process, with a message that misnamed the read as a host write. Since
 *     fexmac 2.4 (round 5) the library reads the byte only if it is readable; otherwise
 *     x86 would have faulted fetching the instruction, and so does the guest: a fetch
 *     fault at the hlt, flagged host-refused, state exact. */
static void TestCodeProtNoneHlt(void) {
  struct G0 G = Setup(NULL);
  WriteReturnValue(G.Code, 1);
  Register(&G);
  RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  mprotect(G.Code, PAGE16K, PROT_NONE);
  const fexmac_stop Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  printf("  NOW: stale hlt on a PROT_NONE page: stop %d, trap %u, signal %d, si_code %d, access %u, reserved %u, at %#" PRIx64 "\n", Stop.reason,
         Stop.trap_number, Stop.signal, Stop.si_code, Stop.access, Stop.reserved, Stop.instruction_address);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14 && Stop.access == FEXMAC_ACCESS_EXECUTE &&
          Stop.instruction_address == (uint64_t)(uintptr_t)G.Code + 5 && Stop.reserved == FEXMAC_FAULT_HOST_REFUSED &&
          GetState(G.Thread).gpr[RAX] == 1,
        "NOW: an instruction fetch fault at the hlt (the process lives), flagged host-refused, rax 1");
  Teardown(&G);
}

/* 4. During a run, from a host function: mmap over registered data, and mprotect it
 *    read-only (an embedder's write-watch). */
static struct G0* Current;
static int Phase;
static fexmac_host_call_action ForeignHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  if (Phase == 0) {
    void* R = mmap(Current->Data, PAGE16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    Call->rax = R == Current->Data;
  } else {
    Call->rax = mprotect(Current->Data, PAGE16K, PROT_READ) == 0;
  }
  return FEXMAC_HOST_CALL_RETURN;
}

static void TestDuringRun(void) {
  struct G0 G = Setup(NULL);
  Current = &G;
  uint8_t* Hole = mmap(NULL, PAGE16K, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const uint64_t Point = (uint64_t)(uintptr_t)Hole;
  uint8_t* P = G.Code;
  Put(&P, "48 b9");
  Put64(&P, (uint64_t)(uintptr_t)G.Data);
  Put(&P, "48 8b 19"); /* mov rbx, [rcx] */
  Put(&P, "48 b8");
  Put64(&P, Point);
  Put(&P, "ff d0");          /* call rax */
  Put(&P, "48 8b 11");       /* mov rdx, [rcx] */
  Put(&P, "48 89 01 f4");    /* mov [rcx], rax; hlt */
  Register(&G);
  fexmac_host_call_add(G.Context, Point, ForeignHost, NULL);
  memset(G.Data, 0x22, 8);
  Phase = 0;
  fexmac_stop Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  fexmac_x86_state S = GetState(G.Thread);
  printf("  TODAY: mmap over registered data from a host function: stop %d, before %#" PRIx64 ", after %#" PRIx64 "\n", Stop.reason, S.gpr[RBX], S.gpr[RDX]);
  Check(Stop.reason == FEXMAC_STOP_HALT && S.gpr[RBX] == 0x2222222222222222ull && S.gpr[RDX] == 0,
        "TODAY: the guest sees the new (zero) memory; nothing in the library depended on the old one");
  Phase = 1;
  Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  S = GetState(G.Thread);
  printf("  TODAY: mprotect(R) from a host function, then a guest write: stop %d, signal %d, si_code %d at %#" PRIx64 "\n", Stop.reason, Stop.signal,
         Stop.si_code, Stop.instruction_address);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.signal == SIGBUS && Stop.si_code == BUS_ADRERR,
        "TODAY: the guest's write is reported as a guest fault (BUS_ADRERR), exactly at the store; the embedder's handler is not asked");
  Teardown(&G);
}

/* 5. A write-watch with the embedder's own handler: installed before fexmac's (chained)
 *    and as a host that calls fexmac_handle_fault first. Does the embedder see guest
 *    writes to the watched page? And on a page that also holds translated code? */
static volatile int WatchHits;
static uint8_t* WatchPage;
static struct sigaction WatchPrevious[2];
static void WatchHandler(int Signal, siginfo_t* Info, void* Context) {
  uint8_t* A = (uint8_t*)Info->si_addr;
  if (A >= WatchPage && A < WatchPage + PAGE16K) {
    ++WatchHits;
    mprotect(WatchPage, PAGE16K, PROT_READ | PROT_WRITE);
    return;
  }
  struct sigaction* Prev = &WatchPrevious[Signal == SIGBUS];
  if (Prev->sa_flags & SA_SIGINFO) {
    Prev->sa_sigaction(Signal, Info, Context);
  } else {
    signal(Signal, SIG_DFL);
  }
}
/* Way 2: the host owns the signals and asks the library first. */
static void Way2Handler(int Signal, siginfo_t* Info, void* Context) {
  if (fexmac_handle_fault(Signal, Info, Context)) {
    return;
  }
  WatchHandler(Signal, Info, Context);
}

static void WriteWatch(int Way2, int OnCodePage) {
  struct sigaction A;
  memset(&A, 0, sizeof(A));
  A.sa_sigaction = Way2 ? Way2Handler : WatchHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, &WatchPrevious[0]);
  sigaction(SIGBUS, &A, &WatchPrevious[1]);
  struct G0 G;
  G.Code = MapGuestMemory(PAGE16K);
  G.Data = MapGuestMemory(PAGE16K);
  G.Stack = MapGuestMemory(0x10000);
  G.StackTop = (uint64_t)(uintptr_t)G.Stack + 0x10000 - 64;
  if (!Way2) {
    fexmac_install_fault_handlers();
  }
  G.Context = CreateContext(NULL, NULL);
  /* The watched page: data, or the code page itself (code at its start, data at +0x2000). */
  WatchPage = OnCodePage ? G.Code : G.Data;
  uint8_t* Target = OnCodePage ? G.Code + 0x2000 : G.Data;
  uint8_t* P = G.Code;
  Put(&P, "48 b9");
  Put64(&P, (uint64_t)(uintptr_t)Target);
  Put(&P, "48 c7 01 05 00 00 00 f4"); /* mov qword [rcx], 5; hlt */
  Register(&G);
  WatchHits = 0;
  fexmac_stop Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code); /* translate first */
  Check(Stop.reason == FEXMAC_STOP_HALT, "first run (no watch)");
  mprotect(WatchPage, PAGE16K, PROT_READ);
  Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  printf("  TODAY (%s, watch on the %s page): stop %d (signal %d si_code %d), embedder's handler hits %d, code writes handled %" PRIu64 "\n",
         Way2 ? "host calls fexmac_handle_fault first" : "embedder's handler installed before fexmac's", OnCodePage ? "code" : "data", Stop.reason,
         Stop.signal, Stop.si_code, WatchHits, fexmac_memory_code_write_count(G.Context));
  if (OnCodePage) {
    /* Round 5, fifth pass: the guest's store in the first run was this page's first code
     * write and moved it to byte checks (no write protection of the library's on it any
     * more), so the embedder's unannounced read-only protection is now refused as on a data
     * page, and not taken for the library's own and removed. (A watch set raw on a page the
     * library still write-protects is still taken for a code write: use fexmac_memory_limit.) */
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.si_code == BUS_ADRERR && WatchHits == 0 && fexmac_memory_code_write_count(G.Context) >= 1,
          "TODAY: the page moved to byte checks at its first code write; the unannounced watch is refused as the guest's fault (BUS_ADRERR stop), "
          "the embedder's handler never sees it");
  } else {
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.si_code == BUS_ADRERR && WatchHits == 0,
          "TODAY: the library claims the fault as the guest's (BUS_ADRERR stop); the embedder's write-watch handler never sees it");
  }
  Teardown(&G);
}
static void TestWriteWatchChained(void) {
  WriteWatch(0, 0);
}
static void TestWriteWatchWay2(void) {
  WriteWatch(1, 0);
}
static void TestWriteWatchCodePage(void) {
  WriteWatch(0, 1);
}

/* 6. Fault handlers chained three deep, both ways round:
 *    (a) Old (installed first) <- fexmac_install_fault_handlers <- New (installed after,
 *        chaining to what it replaced);
 *    (b) Old <- Host (owns the signals, calls fexmac_handle_fault first, then its own
 *        handling, then Old).
 *    Faults of each owner: a guest page fault in translated code (the library's), a host
 *    fault on Old's page, a host fault on New's page, and a host fault in a host function. */
static uint8_t *OldPage, *NewPage;
static volatile int OldHits, NewHits;
static struct sigaction OldPrev[2], NewPrev[2];
static void OldHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Context;
  uint8_t* A = (uint8_t*)Info->si_addr;
  if (A >= OldPage && A < OldPage + PAGE16K) {
    ++OldHits;
    mprotect(OldPage, PAGE16K, PROT_READ | PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static void ChainTo(struct sigaction* Prev, int Signal, siginfo_t* Info, void* Context) {
  if (Prev->sa_flags & SA_SIGINFO) {
    Prev->sa_sigaction(Signal, Info, Context);
  } else {
    signal(Signal, SIG_DFL);
  }
}
static void NewHandler(int Signal, siginfo_t* Info, void* Context) {
  uint8_t* A = (uint8_t*)Info->si_addr;
  if (A >= NewPage && A < NewPage + PAGE16K) {
    ++NewHits;
    mprotect(NewPage, PAGE16K, PROT_READ | PROT_WRITE);
    return;
  }
  ChainTo(&NewPrev[Signal == SIGBUS], Signal, Info, Context);
}
static void HostOwnsHandler(int Signal, siginfo_t* Info, void* Context) {
  if (fexmac_handle_fault(Signal, Info, Context)) {
    return;
  }
  NewHandler(Signal, Info, Context);
}
static fexmac_host_call_action TouchingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  /* A host fault in a host function, on each embedder handler's page. */
  OldPage[8] = 1;
  NewPage[8] = 1;
  Call->rax = 1;
  return FEXMAC_HOST_CALL_RETURN;
}

static void Chain3(int HostOwns) {
  struct sigaction A;
  memset(&A, 0, sizeof(A));
  A.sa_sigaction = OldHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, &OldPrev[0]);
  sigaction(SIGBUS, &A, &OldPrev[1]);
  if (!HostOwns) {
    fexmac_install_fault_handlers();
  }
  A.sa_sigaction = HostOwns ? HostOwnsHandler : NewHandler;
  sigaction(SIGSEGV, &A, &NewPrev[0]);
  sigaction(SIGBUS, &A, &NewPrev[1]);
  OldPage = MapGuestMemory(PAGE16K);
  NewPage = MapGuestMemory(PAGE16K);
  struct G0 G;
  G.Code = MapGuestMemory(PAGE16K);
  G.Data = MapGuestMemory(PAGE16K);
  G.Stack = MapGuestMemory(0x10000);
  G.StackTop = (uint64_t)(uintptr_t)G.Stack + 0x10000 - 64;
  G.Context = CreateContext(NULL, NULL);
  uint8_t* Hole = mmap(NULL, PAGE16K, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* P = G.Code;
  Put(&P, "48 b8");
  Put64(&P, (uint64_t)(uintptr_t)Hole + 0x100);
  Put(&P, "ff d0"); /* call rax: a host function touching both embedder pages */
  Put(&P, "48 b9");
  Put64(&P, (uint64_t)(uintptr_t)Hole);
  const uint64_t Load = (uint64_t)(uintptr_t)P;
  Put(&P, "48 8b 01 f4"); /* mov rax, [rcx]: a guest fault, the library's */
  Register(&G);
  fexmac_host_call_add(G.Context, (uint64_t)(uintptr_t)Hole + 0x100, TouchingHost, NULL);
  /* Host faults outside guest code, on each page. */
  mprotect(OldPage, PAGE16K, PROT_READ);
  mprotect(NewPage, PAGE16K, PROT_READ);
  OldPage[0] = 1;
  NewPage[0] = 1;
  Check(OldHits == 1 && NewHits == 1, "host faults outside guest code reach their owners through the chain (old %d, new %d)", OldHits, NewHits);
  mprotect(OldPage, PAGE16K, PROT_READ);
  mprotect(NewPage, PAGE16K, PROT_READ);
  const fexmac_stop Stop = RunAt(&G, (uint64_t)(uintptr_t)G.Code);
  Check(OldHits == 2 && NewHits == 2, "host faults in a host function reach their owners too (old %d, new %d)", OldHits, NewHits);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == Load && Stop.fault_address == (uint64_t)(uintptr_t)Hole,
        "the guest's fault is the library's, reported exactly (%d at %#" PRIx64 ")", Stop.reason, Stop.instruction_address);
  Teardown(&G);
}
static void TestChain3Installed(void) {
  Chain3(0);
}
static void TestChain3HostOwns(void) {
  Chain3(1);
}

const struct Subtest ForeignMemorySubtests[] = {
  {"g0-mprotect-code-between-runs", TestMprotectCodeBetweenRuns, 0, NULL, NULL, 0},
  {"g0-mprotect-data-between-runs", TestMprotectDataBetweenRuns, 0, NULL, NULL, 0},
  {"g0-code-gone-between-runs", TestCodeGoneBetweenRuns, 0, NULL, NULL, 0},
  {"g0-code-protnone-hlt", TestCodeProtNoneHlt, 0, NULL, "host code wrote", 0},
  {"g0-during-run-from-host-function", TestDuringRun, 0, NULL, NULL, 0},
  {"g0-write-watch-chained", TestWriteWatchChained, 0, NULL, NULL, 0},
  {"g0-write-watch-host-owns", TestWriteWatchWay2, 0, NULL, NULL, 0},
  {"g0-write-watch-code-page", TestWriteWatchCodePage, 0, NULL, NULL, 0},
  {"g0-handlers-chained-three-installed", TestChain3Installed, 0, NULL, NULL, 0},
  {"g0-handlers-chained-three-host-owns", TestChain3HostOwns, 0, NULL, NULL, 0},
};
const size_t ForeignMemorySubtestCount = sizeof(ForeignMemorySubtests) / sizeof(ForeignMemorySubtests[0]);
