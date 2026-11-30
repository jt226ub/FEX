/* SPDX-License-Identifier: MIT */
/*
 * fexmac 2.4: guest memory changed behind the library's back (fexmac_memory_changed,
 * fexmac_memory_changed_wait, fexmac_memory_limit) and what happens without them. See
 * "Guest memory changed outside the library" in fexmac.h and
 * docs/macOS-foreign-memory-design.md. Every subtest is a host program the way an
 * embedder that manages guest memory itself would be one; nothing here assumes a
 * particular embedder.
 */
#include "TestSupport.h"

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

/* ---- Helpers ---- */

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
static void Put32(uint8_t** P, uint32_t V) {
  memcpy(*P, &V, 4);
  *P += 4;
}
static void Put64(uint8_t** P, uint64_t V) {
  memcpy(*P, &V, 8);
  *P += 8;
}
/* mov r64, imm64 (rax 0, rcx 1, rdx 2, rbx 3, rsp 4, rbp 5, rsi 6, rdi 7). */
static void MovImm(uint8_t** P, int Reg, uint64_t V) {
  *(*P)++ = 0x48;
  *(*P)++ = (uint8_t)(0xB8 + Reg);
  Put64(P, V);
}
static uint64_t A(const void* P) {
  return (uint64_t)(uintptr_t)P;
}

/* The host protection of the page holding Address (VM_PROT_* bits), -1 if unmapped. */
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
static const char* ProtName(int Prot) {
  return Prot < 0 ? "unmapped" : Prot == 3 ? "RW" : Prot == 1 ? "R" : Prot == 0 ? "NONE" : "?";
}

static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

struct Guest {
  uint8_t* Code;  /* CodeSize bytes */
  size_t CodeSize;
  uint8_t* Data;  /* 16K */
  uint8_t* Stack; /* 64K */
  uint64_t StackTop;
  fexmac_context* Context;
  fexmac_thread* Thread;
};

static void MapGuest(struct Guest* G, size_t CodeSize) {
  memset(G, 0, sizeof(*G));
  G->CodeSize = CodeSize;
  G->Code = MapGuestMemory(CodeSize);
  G->Data = MapGuestMemory(P16K);
  G->Stack = MapGuestMemory(0x10000);
  G->StackTop = A(G->Stack) + 0x10000 - 64;
}
static void RegisterGuest(struct Guest* G) {
  CheckResult(fexmac_memory_map(G->Context, A(G->Code), G->CodeSize, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
              "register code (RWX)");
  CheckResult(fexmac_memory_map(G->Context, A(G->Data), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "register data");
  CheckResult(fexmac_memory_map(G->Context, A(G->Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "register stack");
}
static void SetupGuest(struct Guest* G, size_t CodeSize, const fexmac_option* Options, size_t Count) {
  MapGuest(G, CodeSize);
  fexmac_install_fault_handlers();
  G->Context = CreateContextWithOptions(Options, Count, NULL, NULL);
}
static fexmac_stop RunFrom(fexmac_thread* Thread, uint64_t Rip, uint64_t Rsp) {
  fexmac_x86_state S = GetState(Thread);
  S.rip = Rip;
  S.gpr[RSP] = Rsp;
  SetState(Thread, &S);
  return Run(Thread);
}
static fexmac_stop RunAt(struct Guest* G, uint64_t Rip) {
  return RunFrom(G->Thread, Rip, G->StackTop);
}
static void Teardown(struct Guest* G) {
  if (G->Thread) {
    fexmac_thread_destroy(G->Thread);
  }
  fexmac_context_destroy(G->Context);
}

/* mov eax, imm32; hlt */
static void ReturnValue(uint8_t* At, uint32_t Value) {
  At[0] = 0xB8;
  memcpy(At + 1, &Value, 4);
  At[5] = 0xF4;
}
/* mov eax, imm32; syscall (a stop without reading the code bytes) */
static void ReturnValueSyscall(uint8_t* At, uint32_t Value) {
  At[0] = 0xB8;
  memcpy(At + 1, &Value, 4);
  At[5] = 0x0F;
  At[6] = 0x05;
}

static int IsHostRefusedFetch(const fexmac_stop* Stop, uint64_t Rip) {
  return Stop->reason == FEXMAC_STOP_GUEST_FAULT && Stop->trap_number == 14 && Stop->access == FEXMAC_ACCESS_EXECUTE &&
         Stop->instruction_address == Rip && Stop->fault_address == Rip && Stop->signal == SIGBUS && Stop->si_code == BUS_ADRERR &&
         (Stop->error_code & FEXMAC_PF_INSTRUCTION) && (Stop->error_code & FEXMAC_PF_PRESENT) && Stop->reserved == FEXMAC_FAULT_HOST_REFUSED;
}
static void PrintStop(const char* What, const fexmac_stop* S) {
  printf("  %s: stop %d at %#" PRIx64 ", signal %d, si_code %d, trap %u, error %#x, fault %#" PRIx64 ", access %u, reserved %u\n", What, S->reason,
         S->instruction_address, S->signal, S->si_code, S->trap_number, S->error_code, S->fault_address, S->access, S->reserved);
}

/* ======================================================================================
 * Same thread, between runs: raw mprotect, mmap over registered code, munmap, PROT_NONE.
 * ====================================================================================== */

static void TestMprotectSameThread(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  ReturnValue(G.Code, 1);
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 1, "first run: 1");
  Check(HostProt(G.Code) == 1, "the library write-protected the translated code page (host %s)", ProtName(HostProt(G.Code)));
  Check(mprotect(G.Code, P16K, PROT_READ | PROT_WRITE) == 0, "raw mprotect(RW) on it");
  ReturnValue(G.Code, 2);
  CheckResult(fexmac_memory_changed(G.Context, A(G.Code), 6), FEXMAC_OK, "fexmac_memory_changed (unaligned range)");
  Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 2, "after the announcement the new code runs (%" PRIu64 ")",
        GetState(G.Thread).gpr[RAX]);
  /* Self-modifying-code detection works there again: the guest rewrites its own code
   * (the embedder writes that program first, announcing it as before). */
  Check(mprotect(G.Code, P16K, PROT_READ | PROT_WRITE) == 0, "raw mprotect(RW) to write more code");
  uint8_t* P = G.Code + 0x100;
  Put(&P, "c6 05");
  const int32_t Disp = (int32_t)((int64_t)A(G.Code + 1) - (int64_t)A(P + 5));
  memcpy(P, &Disp, 4);
  P += 4;
  Put(&P, "03");
  MovImm(&P, RAX, A(G.Code));
  Put(&P, "ff e0");
  fexmac_memory_changed(G.Context, A(G.Code) + 0x100, 0x100);
  const uint64_t Writes = fexmac_memory_code_write_count(G.Context);
  Stop = RunAt(&G, A(G.Code) + 0x100);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 3, "the guest's own rewrite is seen: 3 (got %" PRIu64 ")",
        GetState(G.Thread).gpr[RAX]);
  Check(fexmac_memory_code_write_count(G.Context) > Writes, "and handled as a code write (self-modifying-code detection is back)");
  /* A thread created after an announcement never ran: its first run is a safe point. */
  Check(mprotect(G.Code, P16K, PROT_READ | PROT_WRITE) == 0, "raw mprotect(RW) again");
  ReturnValue(G.Code, 4);
  fexmac_memory_changed(G.Context, A(G.Code), P16K);
  fexmac_thread* Second = NULL;
  fexmac_thread_create(G.Context, &Second);
  Stop = RunFrom(Second, A(G.Code), G.StackTop);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Second).gpr[RAX] == 4, "a thread created after the announcement runs the new code (%" PRIu64 ")",
        GetState(Second).gpr[RAX]);
  fexmac_thread_destroy(Second);
  Teardown(&G);
}

static void TestMmapSameThread(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  ReturnValueSyscall(G.Code, 1);
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && GetState(G.Thread).gpr[RAX] == 1, "first run: 1");
  uint8_t* New = mmap(G.Code, P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  Check(New == G.Code, "raw mmap(MAP_FIXED) of new memory over the registered code");
  ReturnValueSyscall(G.Code, 9);
  CheckResult(fexmac_memory_changed(G.Context, A(G.Code), P16K), FEXMAC_OK, "fexmac_memory_changed");
  Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && GetState(G.Thread).gpr[RAX] == 9, "the new mapping's code runs: 9 (got %" PRIu64 ")",
        GetState(G.Thread).gpr[RAX]);
  Teardown(&G);
}

static void TestMunmapSameThread(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  ReturnValueSyscall(G.Code, 1);
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_SYSCALL && GetState(G.Thread).gpr[RAX] == 1, "first run: 1");
  Check(munmap(G.Code, P16K) == 0, "raw munmap of the translated code");
  CheckResult(fexmac_memory_changed(G.Context, A(G.Code), P16K), FEXMAC_OK, "fexmac_memory_changed");
  Stop = RunAt(&G, A(G.Code));
  PrintStop("after munmap and the announcement", &Stop);
  Check(IsHostRefusedFetch(&Stop, A(G.Code)), "an instruction fetch fault at the code, flagged host-refused (registered, gone in the host)");
  Check(GetState(G.Thread).rip == A(G.Code), "state at the faulting fetch");
  Teardown(&G);
}

static void TestProtNoneSameThread(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  ReturnValue(G.Code, 1);
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT, "first run");
  Check(mprotect(G.Code, P16K, PROT_NONE) == 0, "raw mprotect(NONE) on the translated code");
  CheckResult(fexmac_memory_changed(G.Context, A(G.Code), P16K), FEXMAC_OK, "fexmac_memory_changed");
  Stop = RunAt(&G, A(G.Code));
  PrintStop("after PROT_NONE and the announcement", &Stop);
  Check(IsHostRefusedFetch(&Stop, A(G.Code)), "an instruction fetch fault at the first instruction (x86 faults on the fetch)");
  Check(HostProt(G.Code) == 0, "the embedder's PROT_NONE stands (host %s)", ProtName(HostProt(G.Code)));
  Check(mprotect(G.Code, P16K, PROT_READ | PROT_WRITE) == 0, "made accessible again");
  ReturnValue(G.Code, 5);
  fexmac_memory_changed(G.Context, A(G.Code), P16K);
  Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 5, "then the new code runs: 5");
  Teardown(&G);
}

/* ======================================================================================
 * Without an announcement: no process death, no misreported fault.
 * ====================================================================================== */

/* hlt on a page the host made PROT_NONE after it was translated (the round 4 G0 case
 * that killed the process): the library needs the instruction's byte. */
static void TestHltProtNone(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  ReturnValue(G.Code, 1);
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  RunAt(&G, A(G.Code));
  mprotect(G.Code, P16K, PROT_NONE);
  const fexmac_stop Stop = RunAt(&G, A(G.Code));
  PrintStop("stale hlt on a PROT_NONE page", &Stop);
  const fexmac_x86_state S = GetState(G.Thread);
  Check(IsHostRefusedFetch(&Stop, A(G.Code) + 5), "a guest fetch fault at the hlt (x86 would fault fetching it), flagged host-refused");
  Check(S.rip == A(G.Code) + 5 && S.gpr[RAX] == 1, "state exact at the hlt (rip %#" PRIx64 ", rax %" PRIu64 ")", S.rip, S.gpr[RAX]);
  Teardown(&G);
}

/* Code the host made PROT_NONE before the library ever translated it. */
static void TestUntranslatedProtNone(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  ReturnValue(G.Code, 1);
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  mprotect(G.Code, P16K, PROT_NONE);
  const fexmac_stop Stop = RunAt(&G, A(G.Code));
  PrintStop("jump into registered code the host made PROT_NONE", &Stop);
  Check(IsHostRefusedFetch(&Stop, A(G.Code)), "a guest fetch fault, flagged host-refused (not a crash of the translator)");
  Teardown(&G);
}

/* Code next to code that was just translated (the translator remembers the executable
 * range it asked about) made PROT_NONE by the host, never translated, then jumped to. */
static void TestProtNoneNearTranslated(void) {
  struct Guest G;
  SetupGuest(&G, 2 * P16K, NULL, 0);
  ReturnValue(G.Code, 1);
  ReturnValue(G.Code + P16K, 2);
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT, "the first page's code ran");
  mprotect(G.Code + P16K, P16K, PROT_NONE);
  Stop = RunAt(&G, A(G.Code) + P16K);
  PrintStop("jump to the next page, made PROT_NONE after the first was translated", &Stop);
  Check(IsHostRefusedFetch(&Stop, A(G.Code) + P16K), "a guest fetch fault, flagged host-refused (not a crash of the translator)");
  Teardown(&G);
}

/* Data the host made PROT_NONE: reported as before, now flagged. */
static void TestDataProtNone(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  uint8_t* P = G.Code;
  MovImm(&P, RCX, A(G.Data));
  Put(&P, "48 8b 01 f4");
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  mprotect(G.Data, P16K, PROT_NONE);
  for (int i = 0; i < 2; ++i) {
    const fexmac_stop Stop = RunAt(&G, A(G.Code));
    PrintStop("load from data the host made PROT_NONE", &Stop);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.signal == SIGBUS && Stop.si_code == BUS_ADRERR && (Stop.error_code & FEXMAC_PF_PRESENT) &&
            Stop.reserved == FEXMAC_FAULT_HOST_REFUSED && Stop.fault_address == A(G.Data) && Stop.instruction_address == A(G.Code) + 10,
          "SIGBUS BUS_ADRERR at the load, flagged host-refused");
  }
  Teardown(&G);
}

/* A block of more than 1 MB of host code with an entry point more than 1 MB from its
 * start (a call's return, reached through the call/return stack): that entry records the
 * block's header address with a far address sequence. It was made with adrp in the
 * scratch buffer the block is emitted into and is wrong once the block is copied to an
 * address with another offset within its 4K page, so a fault after that entry was
 * reported at a stale rip, or the handler itself faulted (round 5: the stress loop of
 * mc-other-thread-no-wait under load). The fault must be reported at its instruction. */
static void TestFarEntryFaultState(void) {
  for (int Shift = 0; Shift < 4; ++Shift) {
    struct Guest G;
    static const fexmac_option Options[] = {{"MULTIBLOCK", "1"}, {"MAXINST", "20000"}}; /* blocks this large need both */
    SetupGuest(&G, 7 * P16K, Options, 2);
    uint8_t* P = G.Code;
    const uint64_t Start = A(P);
    MovImm(&P, RCX, 7);
    MovImm(&P, RBX, 12345);
    uint8_t* Loop = P;
    for (int i = 0; i < 6000; ++i) {
      Put(&P, "48 89 d8 ba 01 00 00 00 48 f7 f1"); /* mov rax, rbx; mov edx, 1; div rcx */
    }
    const int32_t Rel = (int32_t)((int64_t)A(G.Code + 5 * P16K) - (int64_t)A(P + 5));
    Put(&P, "e8");
    Put32(&P, (uint32_t)Rel); /* call f (ret), back to the far entry */
    Put(&P, "48 85 db 0f 84"); /* test rbx, rbx; je loop (never taken: it keeps the return in the block) */
    const int32_t Back = (int32_t)((int64_t)A(Loop) - (int64_t)A(P + 4));
    Put32(&P, (uint32_t)Back);
    MovImm(&P, RSI, 0x10);
    const uint64_t FaultRip = A(P);
    Put(&P, "48 8b 06 f4"); /* mov rax, [rsi]: unmapped */
    G.Code[5 * P16K] = 0xC3;
    for (int i = 0; i <= Shift; ++i) {
      ReturnValue(G.Code + 6 * P16K + i * 0x100, (uint32_t)i); /* small blocks first: the big one starts inside a 4K page */
    }
    RegisterGuest(&G);
    fexmac_thread_create(G.Context, &G.Thread);
    for (int i = 0; i <= Shift; ++i) {
      const fexmac_stop Small = RunAt(&G, A(G.Code + 6 * P16K + i * 0x100));
      Check(Small.reason == FEXMAC_STOP_HALT, "small block %d", i);
    }
    const fexmac_stop Stop = RunAt(&G, Start);
    if (Stop.reason != FEXMAC_STOP_GUEST_FAULT || Stop.instruction_address != FaultRip) {
      PrintStop("  the stop", &Stop);
    }
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == FaultRip && Stop.fault_address == 0x10,
          "after %d small blocks: the fault after the far entry is reported at its instruction", Shift + 1);
    Teardown(&G);
  }
}

/* A stale rep stos on a code page the host made PROT_NONE, faulting on its data: the
 * library reads the instruction's bytes to compute x86's fault address. */
static void TestStaleRepProtNone(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  uint8_t* P = G.Code;
  MovImm(&P, RDI, A(G.Data));
  MovImm(&P, RCX, 64);
  Put(&P, "b0 07 f3 aa f4"); /* mov al, 7; rep stosb; hlt */
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && G.Data[63] == 7, "first run stores");
  CheckResult(fexmac_memory_protect(G.Context, A(G.Data), P16K, FEXMAC_PROT_READ), FEXMAC_OK, "data made read-only for the guest");
  mprotect(G.Code, P16K, PROT_NONE);
  Stop = RunAt(&G, A(G.Code));
  PrintStop("stale rep stosb on a PROT_NONE code page", &Stop);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.signal == SIGSEGV && Stop.si_code == SEGV_ACCERR && Stop.fault_address == A(G.Data) &&
          Stop.instruction_address == A(G.Code) + 22,
        "the data fault is the guest's, at the rep stosb (the process lives)");
  Teardown(&G);
}

/* Host code reading a page that holds translated code and that the host made
 * inaccessible: the process dies, and the message says read, not write. */
static void TestHostReadMessage(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  ReturnValue(G.Code, 1);
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  RunAt(&G, A(G.Code));
  mprotect(G.Code, P16K, PROT_NONE);
  volatile uint8_t Byte = *(volatile uint8_t*)(G.Code + 5);
  printf("  not reached (%u)\n", Byte);
}

/* ======================================================================================
 * Another thread, while the guest runs: linked blocks, a loop back-edge and a predicted
 * return (MULTIBLOCK), with and without fexmac_memory_changed_wait, and from a signal
 * handler that interrupts the guest on that page.
 *
 * The guest loops:  loop: call f; mov dword [rdi], IMM; inc qword [rdi+8];
 *                         cmp qword [rdi+16], 0; je loop; hlt
 *                   f (another host page): ret
 * The host changes IMM (raw mprotect, write) and announces it. Fresh code stores the new
 * IMM; any other value seen after the guarantee is stale code running.
 * ====================================================================================== */

static const fexmac_option MultiblockOption[] = {{"MULTIBLOCK", "1"}, {"MAXINST", "20000"}};
static const fexmac_option NoMultiblockOption[] = {{"MAXINST", "20000"}};
static const fexmac_option TSODeferredOptions[] = {{"MULTIBLOCK", "1"}, {"MAXINST", "20000"}, {"TSODEFERRED", "1"}};

struct LoopGuest {
  struct Guest G;
  uint8_t* Imm[2];
  pthread_t Runner, SpinRunner;
  fexmac_thread* SpinThread;
  fexmac_stop SpinStop;
  volatile uint32_t* Value; /* data[0] */
  volatile uint64_t* Count; /* data[8] */
  volatile uint64_t* Done;  /* data[16] */
  fexmac_stop Stop;
};

/* The loop starts with a long straight run of slow instructions (div of a 128-bit
 * dividend, no branch, no block entry), so that a thread is usually inside one block for
 * tens of microseconds: long enough for another thread to process an announcement
 * before this one reaches its safe point, which is what the wait and the call/return
 * stack clearing are for. */
enum { LoopSlowOps = 6000, LoopCodeSize = 7 * 0x4000, LoopChanged = 5 * 0x4000, LoopCallee = 5 * 0x4000, LoopSpinner = 6 * 0x4000 };
static void WriteLoop(struct LoopGuest* L, uint32_t Value) {
  uint8_t* P = L->G.Code;
  MovImm(&P, RDI, A(L->G.Data));
  MovImm(&P, RCX, 7);
  MovImm(&P, RBX, 12345);
  uint8_t* Loop = P;
  for (int i = 0; i < LoopSlowOps; ++i) {
    Put(&P, "48 89 d8 ba 01 00 00 00 48 f7 f1"); /* mov rax, rbx; mov edx, 1; div rcx */
  }
  Put(&P, "c7 07");
  L->Imm[0] = P;
  Put32(&P, Value);
  /* call f */
  const int32_t Rel = (int32_t)((int64_t)A(L->G.Code + LoopCallee) - (int64_t)A(P + 5));
  Put(&P, "e8");
  Put32(&P, (uint32_t)Rel);
  Put(&P, "c7 07");
  L->Imm[1] = P;
  Put32(&P, Value);
  Put(&P, "48 ff 47 08 48 83 7f 10 00");
  Put(&P, "0f 84"); /* je loop (rel32) */
  const int32_t Back = (int32_t)((int64_t)A(Loop) - (int64_t)A(P + 4));
  Put32(&P, (uint32_t)Back);
  Put(&P, "f4");
  L->G.Code[LoopCallee] = 0xC3;
  /* The second thread: spin: inc qword [rsi]; cmp qword [rdi+16], 0; je spin; hlt */
  P = L->G.Code + LoopSpinner;
  MovImm(&P, RDI, A(L->G.Data));
  MovImm(&P, RSI, A(L->G.Data) + 0x100);
  uint8_t* Spin = P;
  Put(&P, "48 ff 06 48 83 7f 10 00 74");
  *P = (uint8_t)(int8_t)(Spin - (P + 1));
  ++P;
  Put(&P, "f4");
}

static void* LoopRunner(void* Arg) {
  struct LoopGuest* L = Arg;
  L->Stop = RunAt(&L->G, A(L->G.Code));
  return NULL;
}
static void* SpinRunner(void* Arg) {
  struct LoopGuest* L = Arg;
  L->SpinStop = RunFrom(L->SpinThread, A(L->G.Code) + LoopSpinner, A(L->G.Stack) + 0x4000);
  return NULL;
}

static void StartLoop(struct LoopGuest* L, const fexmac_option* Options, size_t Count) {
  SetupGuest(&L->G, LoopCodeSize, Options, Count);
  WriteLoop(L, 1);
  RegisterGuest(&L->G);
  fexmac_thread_create(L->G.Context, &L->G.Thread);
  fexmac_thread_create(L->G.Context, &L->SpinThread);
  pthread_create(&L->SpinRunner, NULL, SpinRunner, L);
  L->Value = (volatile uint32_t*)L->G.Data;
  L->Count = (volatile uint64_t*)(L->G.Data + 8);
  L->Done = (volatile uint64_t*)(L->G.Data + 16);
  pthread_create(&L->Runner, NULL, LoopRunner, L);
  const uint64_t Start = NowNs();
  while (*L->Count < 1000 && NowNs() - Start < 20000000000ull) {
    sched_yield();
  }
  const uint64_t Ran = *L->Count;
  Check(Ran >= 1000, "the guest loop runs (%" PRIu64 " iterations, %.1f us each)", Ran, (NowNs() - Start) / 1000.0 / (double)(Ran ? Ran : 1));
}

static void StopLoop(struct LoopGuest* L) {
  *L->Done = 1;
  pthread_join(L->Runner, NULL);
  pthread_join(L->SpinRunner, NULL);
  if (L->Stop.reason != FEXMAC_STOP_HALT) {
    PrintStop("  the loop's stop", &L->Stop);
  }
  if (L->SpinStop.reason != FEXMAC_STOP_HALT) {
    PrintStop("  the spinner's stop", &L->SpinStop);
  }
  Check(L->Stop.reason == FEXMAC_STOP_HALT && L->SpinStop.reason == FEXMAC_STOP_HALT, "both loops end at their hlt (stops %d, %d)", L->Stop.reason,
        L->SpinStop.reason);
  fexmac_thread_destroy(L->SpinThread);
  Teardown(&L->G);
}

/* Change IMM to Value from this thread: the page is write-protected by the library for
 * its translated code, so a raw mprotect first (the embedder's own change). */
static void ChangeImm(struct LoopGuest* L, uint32_t Value) {
  mprotect(L->G.Code, LoopChanged, PROT_READ | PROT_WRITE);
  memcpy(L->Imm[0], &Value, 4);
  memcpy(L->Imm[1], &Value, 4);
}

/* After the guarantee: the value must become Value and nothing else may be stored. */
static int WatchValue(struct LoopGuest* L, uint32_t Value, int ZeroFirst, uint64_t* StaleSeen, uint64_t* NsToNew) {
  if (ZeroFirst) {
    *L->Value = 0;
  }
  const uint64_t Start = NowNs();
  uint64_t SeenNew = 0;
  int Polls = 0;
  for (;;) {
    const uint32_t V = *L->Value;
    if (V == Value) {
      if (!SeenNew) {
        SeenNew = NowNs();
        *NsToNew = SeenNew - Start;
      }
    } else if (SeenNew || (ZeroFirst && V != 0)) {
      /* Zero is the host's own reset; with it any other value is stale code. After the
       * new value was seen once, nothing else may appear in either variant. */
      ++*StaleSeen;
    }
    if (SeenNew && ++Polls > 20000) {
      return 1;
    }
    if (NowNs() - Start > 3000000000ull) {
      return SeenNew != 0;
    }
  }
}

static void LoopFromOtherThread(const fexmac_option* Options, size_t Count, int Wait, int Cycles) {
  struct LoopGuest L;
  memset(&L, 0, sizeof(L));
  StartLoop(&L, Options, Count);
  uint64_t Stale = 0, Missing = 0, Worst = 0, Total = 0;
  for (int i = 0; i < Cycles; ++i) {
    const uint32_t Value = 1000 + (uint32_t)i;
    ChangeImm(&L, Value);
    fexmac_memory_changed(L.G.Context, A(L.G.Code), LoopChanged);
    if (Wait) {
      CheckResult(fexmac_memory_changed_wait(L.G.Context), FEXMAC_OK, i == 0 ? "fexmac_memory_changed_wait" : "(again)");
    }
    uint64_t Ns = 0;
    /* With the wait, no stale store may follow it, so the host's reset to 0 can only be
     * overwritten by the new value. Without, stale code may run for a short time, until
     * the thread's next safe point, but never after the new value was stored once. */
    if (!WatchValue(&L, Value, Wait, &Stale, &Ns)) {
      if (++Missing >= 3) {
        printf("  cycle %d: the new code never ran, three times; giving up\n", i);
        Cycles = i + 1;
        break;
      }
    }
    Total += Ns;
    if (Ns > Worst) {
      Worst = Ns;
    }
  }
  printf("  %d changes: new code seen after %.1f us on average (worst %.1f us), stale stores after the guarantee %" PRIu64 ", never new %" PRIu64 "\n",
         Cycles, Total / 1000.0 / Cycles, Worst / 1000.0, Stale, Missing);
  Check(Missing == 0, "every change reached the running thread");
  Check(Stale == 0, "no stale code ran after the guarantee (%s)", Wait ? "after fexmac_memory_changed_wait" : "after the first fresh store");
  StopLoop(&L);
}
static void TestOtherThreadWait(void) {
  LoopFromOtherThread(MultiblockOption, 2, 1, 200);
}
static void TestOtherThreadNoWait(void) {
  LoopFromOtherThread(MultiblockOption, 2, 0, 200);
}
static void TestOtherThreadNoMultiblock(void) {
  LoopFromOtherThread(NoMultiblockOption, 1, 1, 100);
}
static void TestOtherThreadTSODeferred(void) {
  LoopFromOtherThread(TSODeferredOptions, 3, 1, 100);
}

/* From a signal handler on the guest's own host thread, interrupting guest code on the
 * changed page. */
static struct LoopGuest* SignalLoop;
static _Atomic uint32_t SignalValue, SignalDone;
static void ChangeFromSignal(int Signal) {
  (void)Signal;
  const uint32_t Value = atomic_load(&SignalValue);
  ChangeImm(SignalLoop, Value);
  fexmac_memory_changed(SignalLoop->G.Context, A(SignalLoop->G.Code), LoopChanged);
  atomic_store(&SignalDone, Value);
}
static void TestFromSignalHandler(void) {
  struct LoopGuest L;
  memset(&L, 0, sizeof(L));
  SignalLoop = &L;
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_handler = ChangeFromSignal;
  sigaction(SIGUSR1, &Action, NULL);
  StartLoop(&L, MultiblockOption, 2);
  uint64_t Stale = 0, Missing = 0;
  const int Cycles = 100;
  for (int i = 0; i < Cycles; ++i) {
    const uint32_t Value = 5000 + (uint32_t)i;
    atomic_store(&SignalValue, Value);
    pthread_kill(L.Runner, SIGUSR1);
    while (atomic_load(&SignalDone) != Value) {
      sched_yield();
    }
    fexmac_memory_changed_wait(L.G.Context);
    uint64_t Ns = 0;
    if (!WatchValue(&L, Value, 1, &Stale, &Ns) && ++Missing >= 3) {
      printf("  the new code never ran, three times; giving up\n");
      break;
    }
  }
  printf("  %d changes from a signal handler on the guest's thread: stale after the wait %" PRIu64 ", never new %" PRIu64 "\n", Cycles, Stale, Missing);
  Check(Missing == 0 && Stale == 0, "every change announced from the signal handler took effect, none stale after the wait");
  StopLoop(&L);
}

/* ======================================================================================
 * The embedder's write-watch: every guest write to a watched page reaches its handler.
 * ====================================================================================== */

enum { WatchPages = 11 }; /* data pages; the code page is watched too */
static uint8_t* WatchRegion; /* 2 * WatchPages host pages: unwatched, watched, ... */
static uint8_t* WatchCode;
static fexmac_context* WatchContext;
static volatile int WatchHits[WatchPages + 1];
static volatile int WatchStray;
static volatile uint64_t WatchAddress[WatchPages + 1];
static struct sigaction WatchPrevious[2];
static int WatchLiftWith = 1; /* 1: fexmac_memory_limit, 0: raw mprotect (today) */

static uint8_t* Watched(int K) {
  return WatchRegion + (2 * (size_t)K + 1) * P16K;
}

static int WatchedIndex(uint64_t Address) {
  for (int K = 0; K < WatchPages; ++K) {
    if (Address >= A(Watched(K)) && Address < A(Watched(K)) + P16K) {
      return K;
    }
  }
  if (Address >= A(WatchCode) && Address < A(WatchCode) + P16K) {
    return WatchPages;
  }
  return -1;
}

static void Lift(void* Page) {
  if (WatchLiftWith) {
    fexmac_memory_limit(WatchContext, A(Page), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  } else {
    mprotect(Page, P16K, PROT_READ | PROT_WRITE);
  }
}
static void Arm(void* Page) {
  if (WatchLiftWith) {
    fexmac_memory_limit(WatchContext, A(Page), P16K, FEXMAC_PROT_READ);
  } else {
    mprotect(Page, P16K, PROT_READ);
  }
}

static void WatchHandler(int Signal, siginfo_t* Info, void* Context) {
  const uint64_t Address = A(Info->si_addr);
  const int K = WatchedIndex(Address);
  if (K >= 0) {
    WatchHits[K] += 1;
    WatchAddress[K] = Address;
    Lift(K == WatchPages ? WatchCode : Watched(K));
    return;
  }
  ++WatchStray;
  struct sigaction* Prev = &WatchPrevious[Signal == SIGBUS];
  if (Prev->sa_flags & SA_SIGINFO) {
    Prev->sa_sigaction(Signal, Info, Context);
  } else {
    signal(Signal, SIG_DFL);
  }
}
static void HostOwnsWatchHandler(int Signal, siginfo_t* Info, void* Context) {
  if (fexmac_handle_fault(Signal, Info, Context)) {
    return;
  }
  WatchHandler(Signal, Info, Context);
}

/* The guest program: one write of each kind into each watched page, then a rewrite of
 * its own code on the watched code page, then hlt. Expected memory is checked after. */
static uint8_t* WriteWatchProgram(uint8_t* Code, uint8_t* Source) {
  uint8_t* P = Code;
  /* 0: plain store */
  MovImm(&P, RCX, A(Watched(0)) + 0x100);
  Put(&P, "48 c7 01 01 00 00 00"); /* mov qword [rcx], 1 */
  /* 1: misaligned store (8 bytes at +0x10F) */
  MovImm(&P, RCX, A(Watched(1)) + 0x10F);
  Put(&P, "48 c7 01 02 00 00 00");
  /* 2: rep stosb crossing from the unwatched page into the watched one */
  MovImm(&P, RDI, A(Watched(2)) - 0x10);
  MovImm(&P, RCX, 0x40);
  Put(&P, "b0 03 f3 aa"); /* mov al, 3; rep stosb */
  /* 3: rep movsq crossing in */
  MovImm(&P, RSI, A(Source));
  MovImm(&P, RDI, A(Watched(3)) - 0x18);
  MovImm(&P, RCX, 8);
  Put(&P, "f3 48 a5");
  /* 4: 16-byte vector store */
  MovImm(&P, RCX, A(Source));
  Put(&P, "f3 0f 6f 01"); /* movdqu xmm0, [rcx] */
  MovImm(&P, RCX, A(Watched(4)) + 0x200);
  Put(&P, "f3 0f 7f 01"); /* movdqu [rcx], xmm0 */
  /* 5: atomic (lock xadd) */
  MovImm(&P, RCX, A(Watched(5)) + 0x40);
  MovImm(&P, RBX, 5);
  Put(&P, "f0 48 0f c1 19");
  /* 6: misaligned atomic across 16 bytes (the alignment-fault path) */
  MovImm(&P, RCX, A(Watched(6)) + 0x0C);
  Put(&P, "f0 48 83 01 01"); /* lock add qword [rcx], 1 */
  /* 7: push onto a stack in the watched page */
  Put(&P, "48 89 e5");    /* mov rbp, rsp */
  MovImm(&P, RSP, A(Watched(7)) + 0x1000);
  MovImm(&P, RAX, 0x7777);
  Put(&P, "50");          /* push rax */
  Put(&P, "48 89 ec");    /* mov rsp, rbp */
  /* 8: misaligned 8-byte store across the page boundary into the watched page */
  MovImm(&P, RCX, A(Watched(8)) - 4);
  MovImm(&P, RAX, 0x0807060504030201ull);
  Put(&P, "48 89 01");
  /* 9: 16-byte vector store across into the watched page */
  MovImm(&P, RCX, A(Watched(9)) - 8);
  Put(&P, "f3 0f 7f 01");
  /* 10: 32-byte AVX store across into the watched page */
  MovImm(&P, RCX, A(Source));
  Put(&P, "c5 fe 6f 01"); /* vmovdqu ymm0, [rcx] */
  MovImm(&P, RCX, A(Watched(10)) - 16);
  Put(&P, "c5 fe 7f 01"); /* vmovdqu [rcx], ymm0 */
  /* The code page: rewrite the immediate of the mov edx below (0x11 -> 0x22). */
  uint8_t* Patch = P;
  MovImm(&P, RCX, 0);
  Put(&P, "c6 01 22"); /* mov byte [rcx], 0x22 */
  uint8_t* Target = P;
  Put(&P, "ba 11 00 00 00 f4"); /* mov edx, 0x11; hlt */
  const uint64_t ImmAddress = A(Target) + 1;
  memcpy(Patch + 2, &ImmAddress, 8);
  return P;
}

static void CheckWatchedMemory(const uint8_t* Source) {
  uint64_t Q;
  memcpy(&Q, Watched(0) + 0x100, 8);
  Check(Q == 1, "plain store done");
  memcpy(&Q, Watched(1) + 0x10F, 8);
  Check(Q == 2, "misaligned store done");
  int Stos = 1;
  for (int i = -0x10; i < 0x30; ++i) {
    Stos &= Watched(2)[i] == 3;
  }
  Check(Stos && Watched(2)[0x30] == 0, "rep stosb done exactly");
  Check(memcmp(Watched(3) - 0x18, Source, 64) == 0, "rep movsq done exactly");
  Check(memcmp(Watched(4) + 0x200, Source, 16) == 0, "vector store done");
  memcpy(&Q, Watched(5) + 0x40, 8);
  Check(Q == 5, "lock xadd done");
  memcpy(&Q, Watched(6) + 0x0C, 8);
  Check(Q == 1, "misaligned lock add done (%" PRIu64 ")", Q);
  memcpy(&Q, Watched(7) + 0xFF8, 8);
  Check(Q == 0x7777, "push done");
  memcpy(&Q, Watched(8) - 4, 8);
  Check(Q == 0x0807060504030201ull, "store across the page boundary done");
  Check(memcmp(Watched(9) - 8, Source, 16) == 0, "vector store across done");
  Check(memcmp(Watched(10) - 16, Source, 32) == 0, "32-byte store across done");
}

static void WriteWatch(int HostOwns) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = HostOwns ? HostOwnsWatchHandler : WatchHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, &WatchPrevious[0]);
  sigaction(SIGBUS, &Action, &WatchPrevious[1]);
  struct Guest G;
  MapGuest(&G, P16K);
  if (!HostOwns) {
    fexmac_install_fault_handlers();
  }
  G.Context = WatchContext = CreateContext(NULL, NULL);
  WatchRegion = MapGuestMemory(2 * WatchPages * P16K);
  WatchCode = G.Code;
  uint8_t* Source = G.Data + 0x1000;
  for (int i = 0; i < 64; ++i) {
    Source[i] = (uint8_t)(0xA0 + i);
  }
  WriteWatchProgram(G.Code, Source);
  RegisterGuest(&G);
  CheckResult(fexmac_memory_map(G.Context, A(WatchRegion), 2 * WatchPages * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK,
              "register the watched region");
  fexmac_thread_create(G.Context, &G.Thread);
  for (int Round = 0; Round < 3; ++Round) {
    memset(WatchRegion, 0, 2 * WatchPages * P16K);
    memset((void*)WatchHits, 0, sizeof(WatchHits));
    WatchStray = 0;
    for (int K = 0; K < WatchPages; ++K) {
      Arm(Watched(K));
    }
    Arm(WatchCode);
    const uint64_t CodeWrites = fexmac_memory_code_write_count(G.Context);
    const fexmac_stop Stop = RunAt(&G, A(G.Code));
    PrintStop("watched run", &Stop);
    int Total = 0, Exact = 1, InPage = 1;
    for (int K = 0; K <= WatchPages; ++K) {
      Total += WatchHits[K];
      Exact &= WatchHits[K] == 1;
      if (WatchHits[K] && WatchedIndex(WatchAddress[K]) != K) {
        InPage = 0;
      }
      printf("  round %d page %d: %d fault(s), last at %#" PRIx64 "\n", Round, K, WatchHits[K], WatchAddress[K]);
    }
    Check(Stop.reason == FEXMAC_STOP_HALT, "round %d: the guest ran to its hlt", Round);
    Check(Exact && Total == WatchPages + 1, "round %d: %d guest writes, %d faults seen by the embedder, each page exactly once", Round, WatchPages + 1,
          Total);
    Check(InPage, "round %d: every fault address handed to the embedder lies in its watched page", Round);
    Check(WatchStray == 0, "round %d: no other fault reached the embedder (%d)", Round, WatchStray);
    if (Stop.reason == FEXMAC_STOP_HALT) {
      CheckWatchedMemory(Source);
      Check(GetState(G.Thread).gpr[RDX] == 0x22, "round %d: the guest's rewrite of its own (watched) code took effect (edx %#" PRIx64 ")", Round,
            GetState(G.Thread).gpr[RDX]);
    }
    /* Fifth pass: the page's first guest write (the run before the watch) was a code write
     * and moved it to byte checks; the rewrites under the watch are seen by the checks (edx
     * above). */
    (void)CodeWrites;
    Check(fexmac_memory_code_write_count(G.Context) >= 1, "round %d: the page's first write was handled as a code write", Round);
  }
  Teardown(&G);
}
static void TestWriteWatchInstalled(void) {
  WriteWatch(0);
}
static void TestWriteWatchHostOwns(void) {
  WriteWatch(1);
}

/* ======================================================================================
 * The limit is honoured by every protection change the library makes for itself.
 * ====================================================================================== */

static volatile int LimitHits;
static uint8_t* LimitPage;
static fexmac_context* LimitContext;
static void LimitHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Context;
  if (A(Info->si_addr) >= A(LimitPage) && A(Info->si_addr) < A(LimitPage) + P16K) {
    ++LimitHits;
    fexmac_memory_limit(LimitContext, A(LimitPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}

static void TestLimitHonoured(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = LimitHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, NULL);
  sigaction(SIGBUS, &Action, NULL);
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  LimitContext = G.Context;
  LimitPage = G.Code;
  ReturnValue(G.Code, 1);
  const uint64_t Page = A(G.Code);
  uint8_t* P = G.Code + 0x100; /* a guest store to the page itself, run later */
  MovImm(&P, RCX, Page + 0x2000);
  Put(&P, "48 c7 01 09 00 00 00 f4");
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  RunAt(&G, A(G.Code));
  Check(HostProt(G.Code) == 1, "translated code page write-protected by the library (R)");
  CheckResult(fexmac_memory_limit(G.Context, Page, P16K, FEXMAC_PROT_READ), FEXMAC_OK, "limit R (a write-watch)");
  Check(HostProt(G.Code) == 1, "R");
  CheckResult(fexmac_memory_write_begin(G.Context, Page, P16K), FEXMAC_OK, "a write window (the library would make it RW)");
  Check(HostProt(G.Code) == 1, "within the limit during the window: %s", ProtName(HostProt(G.Code)));
  fexmac_memory_write_end(G.Context, Page, P16K);
  Check(HostProt(G.Code) == 1, "after the window: %s", ProtName(HostProt(G.Code)));
  CheckResult(fexmac_memory_write_begin_ex(G.Context, Page, P16K, FEXMAC_WRITE_FORCE, NULL), FEXMAC_OK, "a forced write window");
  Check(HostProt(G.Code) == 1, "within the limit during the forced window: %s", ProtName(HostProt(G.Code)));
  fexmac_memory_write_end(G.Context, Page, P16K);
  CheckResult(fexmac_memory_protect(G.Context, Page, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
              "a guest mprotect(RWX)");
  Check(HostProt(G.Code) == 1, "within the limit after the guest's mprotect: %s", ProtName(HostProt(G.Code)));
  /* A guest write to the watched page: the embedder sees it, lifts, the write completes. */
  LimitHits = 0;
  fexmac_stop Stop = RunAt(&G, Page + 0x100);
  Check(Stop.reason == FEXMAC_STOP_HALT && LimitHits == 1 && *(uint64_t*)(G.Code + 0x2000) == 9,
        "a guest write to the watched page reaches the embedder once and completes (%d hits)", LimitHits);
  Check(HostProt(G.Code) == 3 || HostProt(G.Code) == 1, "lifted: the library's own protection only (%s)", ProtName(HostProt(G.Code)));
  RunAt(&G, Page);
  /* Round 5 (third review of 1b, F4): the embedder's write window above moved this page of
   * translated guest-writable code to byte checks, so it is not write-protected again. */
  Check(HostProt(G.Code) == 3, "translated again: byte-checked since the embedder's write window, not write-protected (%s)",
        ProtName(HostProt(G.Code)));
  /* No access: translated code from the page must not run without a fetch. */
  CheckResult(fexmac_memory_limit(G.Context, Page, P16K, FEXMAC_PROT_NONE), FEXMAC_OK, "limit NONE");
  Check(HostProt(G.Code) == 0, "NONE (%s)", ProtName(HostProt(G.Code)));
  Stop = RunAt(&G, Page);
  PrintStop("run with the code page limited to no access", &Stop);
  Check(IsHostRefusedFetch(&Stop, Page), "the fetch stops, flagged host-refused (the translation made before is not run)");
  CheckResult(fexmac_memory_limit(G.Context, Page, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK, "lifted");
  Stop = RunAt(&G, Page);
  PrintStop("lifted, run again", &Stop);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 1, "runs again");
  /* Arguments. */
  CheckResult(fexmac_memory_limit(G.Context, Page + 0x1000, P16K, FEXMAC_PROT_READ), FEXMAC_ERROR_INVALID_ARGUMENT, "unaligned address");
  CheckResult(fexmac_memory_limit(G.Context, Page, 0x1000, FEXMAC_PROT_READ), FEXMAC_ERROR_INVALID_ARGUMENT, "unaligned size");
  CheckResult(fexmac_memory_limit(G.Context, Page, P16K, 8), FEXMAC_ERROR_INVALID_ARGUMENT, "unknown bits");
  CheckResult(fexmac_memory_changed(G.Context, Page, 0), FEXMAC_ERROR_INVALID_ARGUMENT, "changed: size 0");
  CheckResult(fexmac_memory_changed(G.Context, 1ull << 47, P16K), FEXMAC_ERROR_INVALID_ARGUMENT, "changed: out of range");
  CheckResult(fexmac_memory_changed((fexmac_context*)&Stop, Page, P16K), FEXMAC_ERROR_INVALID_HANDLE, "changed: not the context");
  CheckResult(fexmac_memory_limit((fexmac_context*)&Stop, Page, P16K, FEXMAC_PROT_READ), FEXMAC_ERROR_INVALID_HANDLE, "limit: not the context");
  uint8_t* Hole = mmap(NULL, P16K, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  munmap(Hole, P16K);
  /* Not registered: refused (round 5 review, D8). Registered but not mapped on the host:
   * UNSUPPORTED (r1-limit-hole, fexmac_memory_review_test). */
  CheckResult(fexmac_memory_limit(G.Context, A(Hole), P16K, FEXMAC_PROT_READ), FEXMAC_ERROR_INVALID_ARGUMENT, "limit on memory never registered");
  Teardown(&G);
  CheckResult(fexmac_memory_changed(G.Context, Page, P16K), FEXMAC_ERROR_INVALID_HANDLE, "changed after destroy");
  Check(HostProt(G.Code) == 3, "after destroy the registered protection is back (%s)", ProtName(HostProt(G.Code)));
}

/* A no-access limit on data: the guest's load reaches the embedder, which lifts it. And a
 * guest access its own protection forbids is the guest's fault, whatever the limit. */
static void TestLimitNoAccessData(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = LimitHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, NULL);
  sigaction(SIGBUS, &Action, NULL);
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  LimitContext = G.Context;
  LimitPage = G.Data;
  uint8_t* P = G.Code;
  MovImm(&P, RCX, A(G.Data) + 8);
  Put(&P, "48 8b 01 f4");
  P = G.Code + 0x100;
  MovImm(&P, RCX, A(G.Data) + 8);
  Put(&P, "48 89 01 f4");
  RegisterGuest(&G);
  fexmac_thread_create(G.Context, &G.Thread);
  *(uint64_t*)(G.Data + 8) = 77;
  fexmac_memory_limit(G.Context, A(G.Data), P16K, FEXMAC_PROT_NONE);
  LimitHits = 0;
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 77 && LimitHits == 1,
        "a guest load from a no-access page reaches the embedder, which lifts; the load completes (%d)", LimitHits);
  CheckResult(fexmac_memory_protect(G.Context, A(G.Data), P16K, FEXMAC_PROT_READ), FEXMAC_OK, "guest makes the data read-only");
  fexmac_memory_limit(G.Context, A(G.Data), P16K, FEXMAC_PROT_READ);
  LimitHits = 0;
  Stop = RunAt(&G, A(G.Code) + 0x100);
  PrintStop("guest store to data its own protection forbids, also limited", &Stop);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.si_code == SEGV_ACCERR && LimitHits == 0 && Stop.reserved == 0,
        "the guest's own fault (SEGV_ACCERR), not the embedder's");
  Teardown(&G);
}

/* ======================================================================================
 * Three handlers chained: an embedder handler installed before the library's, the
 * library's, a newer embedder handler chaining to what it replaced (and, the other way,
 * the host owning the signals). Each embedder watches its own page; the guest writes
 * both from translated code, then makes a fault of its own.
 * ====================================================================================== */
static uint8_t *OldPage, *NewPage;
static volatile int OldHits, NewHits;
static struct sigaction NewPrev[2];
static fexmac_context* ChainContext;
static void OldHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Context;
  if (A(Info->si_addr) >= A(OldPage) && A(Info->si_addr) < A(OldPage) + P16K) {
    ++OldHits;
    fexmac_memory_limit(ChainContext, A(OldPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static void NewHandler(int Signal, siginfo_t* Info, void* Context) {
  if (A(Info->si_addr) >= A(NewPage) && A(Info->si_addr) < A(NewPage) + P16K) {
    ++NewHits;
    fexmac_memory_limit(ChainContext, A(NewPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  struct sigaction* Prev = &NewPrev[Signal == SIGBUS];
  if (Prev->sa_flags & SA_SIGINFO) {
    Prev->sa_sigaction(Signal, Info, Context);
  } else {
    signal(Signal, SIG_DFL);
  }
}
static void HostOwnsChainHandler(int Signal, siginfo_t* Info, void* Context) {
  if (fexmac_handle_fault(Signal, Info, Context)) {
    return;
  }
  NewHandler(Signal, Info, Context);
}
static void Chain3(int HostOwns) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = OldHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, NULL);
  sigaction(SIGBUS, &Action, NULL);
  if (!HostOwns) {
    fexmac_install_fault_handlers();
  }
  Action.sa_sigaction = HostOwns ? HostOwnsChainHandler : NewHandler;
  sigaction(SIGSEGV, &Action, &NewPrev[0]);
  sigaction(SIGBUS, &Action, &NewPrev[1]);
  struct Guest G;
  MapGuest(&G, P16K);
  G.Context = ChainContext = CreateContext(NULL, NULL);
  OldPage = MapGuestMemory(P16K);
  NewPage = MapGuestMemory(P16K);
  uint8_t* Hole = mmap(NULL, P16K, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* P = G.Code;
  MovImm(&P, RCX, A(OldPage) + 8);
  Put(&P, "48 c7 01 01 00 00 00");
  MovImm(&P, RCX, A(NewPage) + 8);
  Put(&P, "48 c7 01 02 00 00 00");
  MovImm(&P, RCX, A(Hole));
  const uint64_t Load = A(P);
  Put(&P, "48 8b 01 f4");
  RegisterGuest(&G);
  fexmac_memory_map(G.Context, A(OldPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(G.Context, A(NewPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread_create(G.Context, &G.Thread);
  for (int Round = 0; Round < 2; ++Round) {
    fexmac_memory_limit(G.Context, A(OldPage), P16K, FEXMAC_PROT_READ);
    fexmac_memory_limit(G.Context, A(NewPage), P16K, FEXMAC_PROT_READ);
    OldHits = NewHits = 0;
    const fexmac_stop Stop = RunAt(&G, A(G.Code));
    Check(OldHits == 1 && NewHits == 1, "round %d: each embedder's handler saw the guest's write to its page once (old %d, new %d)", Round, OldHits,
          NewHits);
    Check(OldPage[8] == 1 && NewPage[8] == 2, "round %d: both writes completed", Round);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.instruction_address == Load && Stop.fault_address == A(Hole),
          "round %d: the guest's own fault is the library's, exact (%d at %#" PRIx64 ")", Round, Stop.reason, Stop.instruction_address);
  }
  Teardown(&G);
}
static void TestChain3Installed(void) {
  Chain3(0);
}
static void TestChain3HostOwns(void) {
  Chain3(1);
}

/* ======================================================================================
 * The code cache, host-call points in a changed range, a mixed 16K page.
 * ====================================================================================== */

static void TestCodeCache(void) {
  char Dir[128];
  MakeTestTempDir(Dir, sizeof(Dir), "memchange-cache");
  /* The code lives at a fixed address so that a second context finds its cached code. */
  uint8_t* Code = mmap((void*)0x530000000000ull, P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  uint8_t* Stack = MapGuestMemory(0x10000);
  fexmac_install_fault_handlers();
  for (int Pass = 0; Pass < 2; ++Pass) {
    fexmac_config Config;
    fexmac_config_init(&Config);
    Config.code_cache_enabled = 1;
    Config.code_cache_directory = Dir;
    fexmac_context* Context = NULL;
    CheckResult(fexmac_context_create(&Config, &Context), FEXMAC_OK, "context with the code cache");
    ReturnValue(Code, 1);
    fexmac_memory_map(Context, A(Code), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
    fexmac_memory_map(Context, A(Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    fexmac_stop Stop = RunFrom(Thread, A(Code), A(Stack) + 0x8000);
    fexmac_translation_counters C0;
    fexmac_translation_counters_init(&C0);
    fexmac_context_get_counters(Context, &C0);
    printf("  pass %d: compiled %" PRIu64 ", loaded %" PRIu64 "\n", Pass, C0.blocks_compiled, C0.blocks_loaded);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 1, "pass %d: 1", Pass);
    if (Pass == 1) {
      Check(C0.blocks_loaded >= 1, "pass 1 loaded the block from the cache (the cache is in use)");
      /* The same bytes, announced: may come from the cache again. */
      fexmac_memory_changed(Context, A(Code), P16K);
      Stop = RunFrom(Thread, A(Code), A(Stack) + 0x8000);
      fexmac_translation_counters C1;
      fexmac_translation_counters_init(&C1);
      fexmac_context_get_counters(Context, &C1);
      Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 1 && C1.blocks_loaded > C0.blocks_loaded,
            "unchanged bytes announced: loaded from the cache again (loaded %" PRIu64 ")", C1.blocks_loaded);
      /* New bytes: the cached block for this address must not be loaded. */
      mprotect(Code, P16K, PROT_READ | PROT_WRITE);
      ReturnValue(Code, 2);
      fexmac_memory_changed(Context, A(Code), P16K);
      Stop = RunFrom(Thread, A(Code), A(Stack) + 0x8000);
      fexmac_translation_counters C2;
      fexmac_translation_counters_init(&C2);
      fexmac_context_get_counters(Context, &C2);
      Check(Stop.reason == FEXMAC_STOP_HALT && GetState(Thread).gpr[RAX] == 2, "changed bytes announced: the new code runs (%" PRIu64 ")",
            GetState(Thread).gpr[RAX]);
      Check(C2.blocks_compiled > C1.blocks_compiled, "and was compiled, not loaded (the cache compares the bytes' hash)");
    }
    fexmac_context_flush_cache(Context);
    fexmac_thread_destroy(Thread);
    fexmac_context_destroy(Context);
  }
}

static volatile int HostCalls;
static fexmac_host_call_action CountingHost(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  ++HostCalls;
  Call->rax = 42;
  return FEXMAC_HOST_CALL_RETURN;
}
static void TestHostCallInRange(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  const uint64_t Point = A(G.Code) + 0x800;
  uint8_t* P = G.Code;
  MovImm(&P, RAX, Point);
  Put(&P, "ff d0");          /* call rax (the host-call point) */
  Put(&P, "48 89 c3");       /* mov rbx, rax */
  Put(&P, "b8 01 00 00 00"); /* mov eax, 1 */
  uint8_t* Imm = P - 4;
  Put(&P, "f4");
  memset(G.Code + 0x800, 0xCC, 16); /* int3: bytes at the point are never run */
  RegisterGuest(&G);
  CheckResult(fexmac_host_call_add(G.Context, Point, CountingHost, NULL), FEXMAC_OK, "host-call point inside the code page");
  fexmac_thread_create(G.Context, &G.Thread);
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 42 && HostCalls == 1, "first run: the host function ran");
  mprotect(G.Code, P16K, PROT_READ | PROT_WRITE);
  memset(G.Code + 0x800, 0x90, 16); /* other bytes at the point */
  Imm[0] = 2;
  fexmac_memory_changed(G.Context, A(G.Code), P16K);
  Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 42 && HostCalls == 2 && GetState(G.Thread).gpr[RAX] == 2,
        "after the announcement: the point is still the host function (bytes there do not matter), the changed code is new");
  Teardown(&G);
}

/* ======================================================================================
 * Round 5 integration: host-call points (the lock-free registry, macos/wp-r5-checks) on
 * pages whose memory the embedder or the guest changes (macos/wp-r5-memory). Layout: two
 * host pages of RWX code; page E calls, page C holds code that runs on into a point:
 *   C+0x7F0  add rbx, 1        (the immediate at C+0x7F3)
 *   C+0x7F4  12 x nop          (a second point is registered at C+0x7F4 in one phase)
 *   C+0x800  the point; its bytes are guest code `mov rax, 7; ret`, run only once the
 *            point is removed
 * ====================================================================================== */

static volatile int HostCalls2;
static fexmac_host_call_action CountingHost2(fexmac_thread* Thread, fexmac_host_call* Call, void* UserData) {
  (void)Thread;
  (void)UserData;
  ++HostCalls2;
  Call->rax = 43;
  return FEXMAC_HOST_CALL_RETURN;
}

/* E+Offset: `call Target; hlt`. */
static void CallThenHlt(uint8_t* Page, size_t Offset, uint64_t Target) {
  uint8_t* P = Page + Offset;
  *P++ = 0xE8;
  Put32(&P, (uint32_t)(Target - (A(P) + 4)));
  Put(&P, "f4");
}

static void PointPage(uint8_t* C) {
  memset(C, 0xCC, P16K);
  uint8_t* P = C + 0x7F0;
  Put(&P, "48 83 c3 01");
  memset(P, 0x90, 12);
  P = C + 0x800;
  Put(&P, "48 c7 c0 07 00 00 00 c3"); /* mov rax, 7; ret: the point's bytes */
}

static fexmac_stop RunCall(struct Guest* G, size_t EntryOffset, uint64_t Rbx) {
  fexmac_x86_state S = GetState(G->Thread);
  S.rip = A(G->Code) + EntryOffset;
  S.gpr[RSP] = G->StackTop;
  S.gpr[RBX] = Rbx;
  S.gpr[RAX] = 0;
  SetState(G->Thread, &S);
  return Run(G->Thread);
}

/* mc-host-call-byte-checked-page: the point's page moves to byte checks (a guest store into
 * the code that runs on into the point); the point stays the host function and the new code
 * before it runs. Then a point is ADDED in the middle of a byte-checked translation that ran
 * through that address: the registration must discard the byte-checked translation too (its
 * checks compare bytes, which did not change; only the registry's discard can make the new
 * point take effect), and the removal likewise. */
static void TestHostCallByteCheckedPage(void) {
  struct Guest G;
  SetupGuest(&G, 2 * P16K, NULL, 0);
  uint8_t* E = G.Code;
  uint8_t* C = G.Code + P16K;
  const uint64_t Point = A(C) + 0x800, Fall = A(C) + 0x7F0, Mid = A(C) + 0x7F4;
  PointPage(C);
  /* E+0: call Fall; mov rcx, C+0x7F3; mov byte [rcx], 2; call Fall; hlt */
  uint8_t* P = E;
  *P++ = 0xE8;
  Put32(&P, (uint32_t)(Fall - (A(P) + 4)));
  MovImm(&P, RCX, A(C) + 0x7F3);
  Put(&P, "c6 01 02");
  *P++ = 0xE8;
  Put32(&P, (uint32_t)(Fall - (A(P) + 4)));
  Put(&P, "f4");
  CallThenHlt(E, 0x100, Fall); /* E+0x100: call Fall; hlt */
  RegisterGuest(&G);
  CheckResult(fexmac_host_call_add(G.Context, Point, CountingHost, NULL), FEXMAC_OK, "a point at C+0x800");
  fexmac_thread_create(G.Context, &G.Thread);
  HostCalls = 0;
  fexmac_stop Stop = RunCall(&G, 0, 0);
  fexmac_translation_counters C1;
  fexmac_translation_counters_init(&C1);
  fexmac_context_get_counters(G.Context, &C1);
  PrintStop("run with a code write before the point", &Stop);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 3 && GetState(G.Thread).gpr[RAX] == 42 && HostCalls == 2,
        "the code before the point was rewritten (rbx %" PRIu64 ", 3 wanted) and the point ran the host function twice (%d)",
        GetState(G.Thread).gpr[RBX], HostCalls);
  Check(fexmac_memory_code_write_count(G.Context) >= 1, "the store was a code write (%" PRIu64 ")", fexmac_memory_code_write_count(G.Context));
  /* Again, translated byte-checked this time. */
  HostCalls = 0;
  Stop = RunCall(&G, 0x100, 10);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 12 && HostCalls == 1, "byte-checked code runs on into the point (rbx %" PRIu64 ", %d calls)",
        GetState(G.Thread).gpr[RBX], HostCalls);
  fexmac_translation_counters C2;
  fexmac_translation_counters_init(&C2);
  fexmac_context_get_counters(G.Context, &C2);
  Check(C1.blocks_byte_checked >= 1 && C2.blocks_byte_checked >= C1.blocks_byte_checked,
        "the point's page moved to byte checks: byte-checked blocks were made (%" PRIu64 " after the code write)", C1.blocks_byte_checked);
  /* A point inside the byte-checked translation that just ran through it. */
  HostCalls = HostCalls2 = 0;
  CheckResult(fexmac_host_call_add(G.Context, Mid, CountingHost2, NULL), FEXMAC_OK, "a point added at C+0x7F4, inside that translation");
  Stop = RunCall(&G, 0x100, 20);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 22 && GetState(G.Thread).gpr[RAX] == 43 && HostCalls2 == 1 &&
          HostCalls == 0,
        "the new point is reached and the old one is not (rax %" PRIu64 ", new %d, old %d): the registration discarded the byte-checked translation",
        GetState(G.Thread).gpr[RAX], HostCalls2, HostCalls);
  CheckResult(fexmac_host_call_remove(G.Context, Mid), FEXMAC_OK, "removed");
  HostCalls = HostCalls2 = 0;
  Stop = RunCall(&G, 0x100, 30);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 42 && HostCalls == 1 && HostCalls2 == 0,
        "after the removal the code runs on to the first point again (rax %" PRIu64 ")", GetState(G.Thread).gpr[RAX]);
  /* The point removed: its own bytes are guest code now (byte-checked like the page). */
  CheckResult(fexmac_host_call_remove(G.Context, Point), FEXMAC_OK, "the first point removed");
  HostCalls = 0;
  Stop = RunCall(&G, 0x100, 40);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 7 && HostCalls == 0, "its bytes run as guest code (rax %" PRIu64 ")",
        GetState(G.Thread).gpr[RAX]);
  Teardown(&G);
}

/* mc-host-call-limited-page: the embedder limits the point's page to no access. A call to
 * the point reads nothing there: the host function runs and the embedder's handler is not
 * called; guest code on the page is a guest fetch fault flagged host-refused (as fexmac.h
 * says for any fetch from a limited page) and runs once the limit is lifted. Then the same
 * with the page announced as changed (raw rewrite of the code before it). */
static void TestHostCallLimitedPage(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = LimitHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, NULL);
  sigaction(SIGBUS, &Action, NULL);
  struct Guest G;
  SetupGuest(&G, 2 * P16K, NULL, 0);
  uint8_t* E = G.Code;
  uint8_t* C = G.Code + P16K;
  const uint64_t Point = A(C) + 0x800, Fall = A(C) + 0x7F0;
  LimitContext = G.Context;
  LimitPage = C;
  PointPage(C);
  CallThenHlt(E, 0, Point);
  CallThenHlt(E, 0x100, Fall);
  RegisterGuest(&G);
  CheckResult(fexmac_host_call_add(G.Context, Point, CountingHost, NULL), FEXMAC_OK, "a point at C+0x800");
  fexmac_thread_create(G.Context, &G.Thread);
  HostCalls = 0;
  fexmac_stop Stop = RunCall(&G, 0x100, 0);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 1 && HostCalls == 1, "unlimited: runs on into the point");
  for (int Round = 0; Round < 2; ++Round) {
    CheckResult(fexmac_memory_limit(G.Context, A(C), P16K, FEXMAC_PROT_NONE), FEXMAC_OK, "limit the point's page to no access");
    Check(HostProt(C) == 0, "no access on the host (%s)", ProtName(HostProt(C)));
    LimitHits = 0;
    HostCalls = 0;
    Stop = RunCall(&G, 0, 0);
    PrintStop("direct call of the point on the limited page", &Stop);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 42 && HostCalls == 1 && LimitHits == 0,
          "round %d: the point runs the host function without touching its page (%d calls, %d embedder faults)", Round, HostCalls, LimitHits);
    Stop = RunCall(&G, 0x100, 100);
    PrintStop("call of the code before the point on the limited page", &Stop);
    Check(IsHostRefusedFetch(&Stop, Fall) && LimitHits == 0 && HostCalls == 1,
          "round %d: the code before it is a guest fetch fault flagged host-refused (fexmac.h: fetches from a limited page never reach the "
          "embedder's handler; %d embedder faults)",
          Round, LimitHits);
    CheckResult(fexmac_memory_limit(G.Context, A(C), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK, "lifted");
    Stop = RunCall(&G, 0x100, 100);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 101 && HostCalls == 2,
          "round %d: lifted, the code runs on into the point (rbx %" PRIu64 ")", Round, GetState(G.Thread).gpr[RBX]);
    /* Round 1: the page rewritten raw and announced while the point is registered. */
    mprotect(C, P16K, PROT_READ | PROT_WRITE);
    C[0x7F3] = 2;
    CheckResult(fexmac_memory_changed(G.Context, A(C), P16K), FEXMAC_OK, "the rewrite announced");
    HostCalls = 0;
    Stop = RunCall(&G, 0x100, 200);
    Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 202 && HostCalls == 1,
          "round %d: after the announcement the new code runs on into the point (rbx %" PRIu64 ")", Round, GetState(G.Thread).gpr[RBX]);
    mprotect(C, P16K, PROT_READ | PROT_WRITE); /* translated again since: the library protected it */
    C[0x7F3] = 1;
    fexmac_memory_changed(G.Context, A(C), P16K);
  }
  Teardown(&G);
  signal(SIGSEGV, SIG_DFL);
  signal(SIGBUS, SIG_DFL);
}

/* mc-host-call-unmapped-page: the point's page is unregistered (fexmac_memory_unmap) and
 * registered again. The point stays the host function throughout; code on the page is a
 * guest fetch fault while it is unregistered; the point is removable, and after the removal
 * a call there is a fetch fault until the page is registered again. */
static void TestHostCallUnmappedPage(void) {
  struct Guest G;
  SetupGuest(&G, 2 * P16K, NULL, 0);
  uint8_t* E = G.Code;
  uint8_t* C = G.Code + P16K;
  const uint64_t Point = A(C) + 0x800, Fall = A(C) + 0x7F0;
  PointPage(C);
  CallThenHlt(E, 0, Point);
  CallThenHlt(E, 0x100, Fall);
  RegisterGuest(&G);
  CheckResult(fexmac_host_call_add(G.Context, Point, CountingHost, NULL), FEXMAC_OK, "a point at C+0x800");
  fexmac_thread_create(G.Context, &G.Thread);
  HostCalls = 0;
  fexmac_stop Stop = RunCall(&G, 0x100, 0);
  Check(Stop.reason == FEXMAC_STOP_HALT && HostCalls == 1, "registered: runs on into the point");
  CheckResult(fexmac_memory_unmap(G.Context, A(C), P16K), FEXMAC_OK, "the point's page unregistered");
  HostCalls = 0;
  Stop = RunCall(&G, 0, 0);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 42 && HostCalls == 1, "the point still runs the host function (%d)",
        HostCalls);
  Stop = RunCall(&G, 0x100, 0);
  PrintStop("code on the unregistered page", &Stop);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.access == FEXMAC_ACCESS_EXECUTE && Stop.fault_address == Fall,
        "code on the unregistered page: a guest fetch fault at it");
  CheckResult(fexmac_host_call_remove(G.Context, Point), FEXMAC_OK, "the point removed while its page is unregistered");
  HostCalls = 0;
  Stop = RunCall(&G, 0, 0);
  PrintStop("call of the removed point", &Stop);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.access == FEXMAC_ACCESS_EXECUTE && Stop.fault_address == Point && HostCalls == 0,
        "the removed point: a guest fetch fault at it, no host call");
  CheckResult(fexmac_host_call_add(G.Context, Point, CountingHost, NULL), FEXMAC_OK, "the point added again");
  CheckResult(fexmac_memory_map(G.Context, A(C), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK,
              "the page registered again (RWX)");
  Stop = RunCall(&G, 0x100, 5);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RBX] == 6 && HostCalls == 1, "registered again: runs on into the point");
  CheckResult(fexmac_host_call_remove(G.Context, Point), FEXMAC_OK, "removed");
  Stop = RunCall(&G, 0, 0);
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 7, "the point's bytes run as guest code");
  Teardown(&G);
}

/* ======================================================================================
 * Round 5 integration: the undo record (macos/wp-r5-checks: cleared at every block exit,
 * at run entry and by set_state) meets the embedder's limit faults (macos/wp-r5-memory:
 * the fault goes to the embedder's handler with the thread at a safe point, its state
 * written back at the faulting instruction, which runs again from its start). An
 * instruction that saved a record (iretq, enter with a nesting level, a far call) and
 * whose stack access hits a limit must run again from the state BEFORE it, and nothing of
 * the record may survive into a later fault. Each case in the four instruction-test option
 * sets (block boundaries differ).
 * ====================================================================================== */

static const fexmac_option UndoOpts[4][5] = {
  {{"MAXINST", "1"}, {"MULTIBLOCK", "0"}, {"TSOENABLED", "0"}, {"VECTORTSOENABLED", "0"}, {"MEMCPYSETTSOENABLED", "0"}},
  {{"MAXINST", "500"}, {"MULTIBLOCK", "0"}, {"TSOENABLED", "0"}, {"VECTORTSOENABLED", "0"}, {"MEMCPYSETTSOENABLED", "0"}},
  {{"MAXINST", "500"}, {"MULTIBLOCK", "1"}, {"TSOENABLED", "0"}, {"VECTORTSOENABLED", "0"}, {"MEMCPYSETTSOENABLED", "0"}},
  {{"MAXINST", "500"}, {"MULTIBLOCK", "1"}, {"TSOENABLED", "1"}, {"VECTORTSOENABLED", "1"}, {"MEMCPYSETTSOENABLED", "1"}},
};

/* Kind 0: iretq whose frame lies on a no-access page; 1: enter 16,1 whose pushes hit a
 * read-only (write-watched) stack page; 2: a 32-bit far call whose pushes hit it (its
 * target, 0x1000, cannot be guest memory on macOS: a fetch fault there after the push);
 * 3: enter 16,1 then, in the same block, a store to a watched page. After the first stop
 * the thread runs code whose load faults on an unregistered hole: the state there must be
 * the real one, not a record's. */
static void UndoLimit(int Kind) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = LimitHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, NULL);
  sigaction(SIGBUS, &Action, NULL);
  uint8_t* Hole = mmap(NULL, P16K, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (int Pass = 0; Pass < 8; ++Pass) {
    /* Split: the instruction's FIRST stack access succeeds and a LATER one hits the limit
     * (the stack straddles a host page boundary), where registers may have been written. */
    const int Mode = Pass % 4, Split = Pass / 4;
    if (Split && Kind == 3) {
      continue;
    }
    struct Guest G;
    SetupGuest(&G, P16K, UndoOpts[Mode], 5);
    LimitContext = G.Context;
    uint8_t* StackPage = G.Stack + 0x10000 - P16K; /* the stack's top host page */
    uint8_t* P = G.Code;
    const uint64_t Start = A(P);
    const uint64_t Rsp0 = A(StackPage) + (!Split ? 0x2000 : Kind == 1 ? 8 : Kind == 2 ? 4 : 0x2000);
    uint64_t WantRip = 0, WantRsp = 0, WantRbp = 0;
    int FetchFault = 0;
    fexmac_thread_create(G.Context, &G.Thread);
    fexmac_x86_state S = GetState(G.Thread);
    S.gpr[RBP] = A(G.Data) + 0x300;
    S.gpr[RAX] = 0x1122334455667788ull;
    S.rflags = 0x202;
    uint64_t Rsp = Rsp0;
    if (Kind == 0) {
      Put(&P, "48 cf"); /* iretq */
      const uint64_t Frame = Split ? A(StackPage) - 32 : A(G.Data) + 0x100; /* split: only ss (the 5th pop, after rsp is written) on the limited page */
      P = G.Code + 0x100;
      WantRip = A(P);
      Put(&P, "f4");
      uint64_t* F = (uint64_t*)(uintptr_t)Frame;
      F[0] = WantRip;
      F[1] = S.cs;
      F[2] = 0x247;
      WantRsp = Split ? A(StackPage) - 0x200 : Rsp0 - 0x80;
      F[3] = WantRsp;
      F[4] = S.ss;
      Rsp = Frame;
      LimitPage = Split ? StackPage : G.Data;
    } else if (Kind == 1 || Kind == 3) {
      Put(&P, "c8 10 00 01"); /* enter 16, 1 */
      if (Kind == 3) {
        MovImm(&P, RCX, A(G.Data) + 0x40);
        Put(&P, "48 89 01"); /* mov [rcx], rax: the watched data page */
      }
      WantRip = A(P);
      Put(&P, "f4");
      WantRsp = Rsp0 - 16 - 16;
      WantRbp = Rsp0 - 8;
      LimitPage = Kind == 3 ? G.Data : Split ? StackPage - P16K : StackPage; /* split: the second push faults */
    } else {
      Put(&P, "ff 1f"); /* call far [rdi]: m16:32 */
      const uint32_t Off = 0x1000;
      const uint16_t Sel = S.cs;
      memcpy(G.Data + 0x200, &Off, 4);
      memcpy(G.Data + 0x204, &Sel, 2);
      S.gpr[RDI] = A(G.Data) + 0x200;
      WantRip = 0x1000;
      WantRsp = Rsp0 - 8;
      FetchFault = 1;
      LimitPage = Split ? StackPage - P16K : StackPage; /* split: the second push (eip) faults */
    }
    P = G.Code + 0x200;
    const uint64_t Second = A(P);
    Put(&P, "48 8b 03 f4"); /* mov rax, [rbx]; hlt */
    RegisterGuest(&G);
    CheckResult(fexmac_memory_limit(G.Context, A(LimitPage), P16K, Kind == 0 ? FEXMAC_PROT_NONE : FEXMAC_PROT_READ), FEXMAC_OK,
                "limit the page");
    S.rip = Start;
    S.gpr[RSP] = Rsp;
    SetState(G.Thread, &S);
    LimitHits = 0;
    fexmac_stop Stop = Run(G.Thread);
    fexmac_x86_state After = GetState(G.Thread);
    PrintStop("first stop", &Stop);
    if (FetchFault) {
      Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.access == FEXMAC_ACCESS_EXECUTE && After.rip == WantRip,
            "mode %d split %d kind %d: the far call completed (a fetch fault at its target %#" PRIx64 ")", Mode, Split, Kind, After.rip);
      uint32_t Pushed[2];
      memcpy(Pushed, (void*)(uintptr_t)WantRsp, 8);
      Check(Pushed[0] == (uint32_t)(Start + 2) && Pushed[1] == S.cs, "mode %d split %d kind %d: it pushed the return address and cs once (%#x %#x)", Mode, Split,
            Kind, Pushed[0], Pushed[1]);
    } else {
      Check(Stop.reason == FEXMAC_STOP_HALT && After.rip == WantRip, "mode %d split %d kind %d: ran to its hlt (stop %s, rip %#" PRIx64 ")", Mode, Split, Kind,
            Stop.reason == FEXMAC_STOP_HALT ? "halt" : "other", After.rip);
    }
    Check(LimitHits == 1, "mode %d split %d kind %d: the embedder saw exactly one fault and lifted (%d)", Mode, Split, Kind, LimitHits);
    Check(After.gpr[RSP] == WantRsp, "mode %d split %d kind %d: rsp %#" PRIx64 " (%#" PRIx64 " wanted; %#" PRIx64 " before)", Mode, Split, Kind, After.gpr[RSP],
          WantRsp, Rsp);
    if (Kind == 0) {
      Check((After.rflags & 0xC5) == 0x45, "mode %d split %d iretq: flags %#" PRIx64 " (CF PF ZF as iretq set them)", Mode, Split, After.rflags);
    }
    if (Kind == 1 || Kind == 3) {
      uint64_t Frame[2];
      memcpy(Frame, (void*)(uintptr_t)(Rsp0 - 16), 16);
      Check(After.gpr[RBP] == WantRbp && Frame[1] == A(G.Data) + 0x300 && Frame[0] == WantRbp,
            "mode %d split %d kind %d: rbp %#" PRIx64 " and the pushed frame (%#" PRIx64 ", %#" PRIx64 ") as one enter makes them", Mode, Split, Kind,
            After.gpr[RBP], Frame[1], Frame[0]);
    }
    if (Kind == 3) {
      uint64_t Stored;
      memcpy(&Stored, G.Data + 0x40, 8);
      Check(Stored == 0x1122334455667788ull, "mode %d split %d kind 3: the store completed", Mode, Split);
    }
    /* No record may reach a later fault: a load from the hole. */
    fexmac_x86_state T = After;
    T.rip = Second;
    T.gpr[RSP] = Rsp0 - 0x400;
    T.gpr[RBX] = A(Hole);
    T.rflags = 0x2C3;
    SetState(G.Thread, &T);
    Stop = Run(G.Thread);
    After = GetState(G.Thread);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && After.rip == Second && After.gpr[RSP] == Rsp0 - 0x400 && (After.rflags & 0xC5) == 0xC1,
          "mode %d split %d kind %d: the next fault reports its own state (rip %#" PRIx64 ", rsp %#" PRIx64 ", flags %#" PRIx64 ")", Mode, Split, Kind, After.rip,
          After.gpr[RSP], After.rflags);
    Teardown(&G);
  }
  munmap(Hole, P16K);
  signal(SIGSEGV, SIG_DFL);
  signal(SIGBUS, SIG_DFL);
}
static void TestUndoIretqLimit(void) {
  UndoLimit(0);
}
static void TestUndoEnterLimit(void) {
  UndoLimit(1);
}
static void TestUndoFarCallLimit(void) {
  UndoLimit(2);
}
static void TestUndoEnterThenStoreLimit(void) {
  UndoLimit(3);
}

/* Round 4's mixed host page: guest page P0 R+X code, P1..P3 R+W data on one 16K host
 * page (FEXMAC_PROT_ALLOW_UNENFORCED). */
static void TestMixedPage(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = LimitHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, NULL);
  sigaction(SIGBUS, &Action, NULL);
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  LimitContext = G.Context;
  LimitPage = G.Code;
  ReturnValue(G.Code, 1);
  uint8_t* P = G.Code + 0x1000; /* P1: a store to P1, then to P0 */
  MovImm(&P, RCX, A(G.Code) + 0x1800);
  Put(&P, "48 c7 01 05 00 00 00 f4");
  P = G.Code + 0x1100;
  MovImm(&P, RCX, A(G.Code) + 0x800);
  Put(&P, "48 c7 01 05 00 00 00 f4");
  CheckResult(fexmac_memory_map(G.Context, A(G.Code), 0x1000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_ALLOW_UNENFORCED), FEXMAC_OK, "P0 R+X");
  CheckResult(fexmac_memory_map(G.Context, A(G.Code) + 0x1000, 0x3000,
                                FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC | FEXMAC_PROT_ALLOW_UNENFORCED),
              FEXMAC_OK, "P1..P3 R+W+X");
  fexmac_memory_map(G.Context, A(G.Data), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(G.Context, A(G.Stack), 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread_create(G.Context, &G.Thread);
  fexmac_stop Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 1, "P0: 1");
  ReturnValue(G.Code, 2); /* the host page is writable (the union) */
  fexmac_memory_changed(G.Context, A(G.Code), 0x1000);
  Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 2, "changed and announced: 2");
  fexmac_memory_limit(G.Context, A(G.Code), P16K, FEXMAC_PROT_READ);
  LimitHits = 0;
  Stop = RunAt(&G, A(G.Code) + 0x1000);
  Check(Stop.reason == FEXMAC_STOP_HALT && LimitHits == 1 && *(uint64_t*)(G.Code + 0x1800) == 5, "a write to P1 under the limit: the embedder's, once");
  fexmac_memory_limit(G.Context, A(G.Code), P16K, FEXMAC_PROT_READ);
  LimitHits = 0;
  Stop = RunAt(&G, A(G.Code) + 0x1100);
  PrintStop("a write to P0 (R+X for the guest) under the limit", &Stop);
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.si_code == SEGV_ACCERR && LimitHits == 0,
        "the guest's own fault: P0 is not writable for the guest (enforced now, as the limit makes the host page read-only)");
  Stop = RunAt(&G, A(G.Code));
  Check(Stop.reason == FEXMAC_STOP_HALT && GetState(G.Thread).gpr[RAX] == 2, "P0's code still runs under the limit");
  Teardown(&G);
}

/* ======================================================================================
 * Stress: guest threads translating and rewriting their own code on shared pages, while
 * host threads and signal handlers announce changes and set and lift limits there.
 * ====================================================================================== */

enum { MaxStressGuests = 4, StressIterations = 3000, StressPages = 1 + MaxStressGuests };
static int StressGuests = MaxStressGuests;
/* StressPages host pages of code: page 0 holds every guest's loop (all of them execute
 * and translate it); by default two guests rewrite their slots on one host page (pages 1
 * and 2; macos/v1 ran stale code there, round 5). MC_STRESS_SHARED_SMC=0: page 1 + I holds
 * guest I's slot alone. */
static int StressSharedSMC;
/* MC_STRESS_OPS: which notifier operations run (bit 0 changed, 1 limit R, 2 lift, 3 a
 * signal to a guest thread whose handler does one of them); all by default. */
static unsigned StressOps = 15;
static uint8_t* StressCode;
static uint8_t* StressData;   /* one 4K slot per guest */
static fexmac_context* StressContext;
static _Atomic int StressStop;
static _Atomic uint64_t StressLimitFaults, StressNotifications;
static pthread_t StressRunners[MaxStressGuests];

static void StressFaultHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Context;
  const uint64_t Address = A(Info->si_addr);
  if (Address >= A(StressCode) && Address < A(StressCode) + StressPages * P16K) {
    atomic_fetch_add(&StressLimitFaults, 1);
    fexmac_memory_limit(StressContext, Address & ~(P16K - 1), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static void StressSignal(int Signal) {
  (void)Signal;
  static _Atomic unsigned Turn;
  const unsigned T = atomic_fetch_add(&Turn, 1);
  const uint64_t Page = A(StressCode) + ((T >> 3) % StressPages) * P16K;
  if (T & 2) {
    fexmac_memory_changed(StressContext, Page, P16K);
  } else {
    fexmac_memory_limit(StressContext, Page, P16K, (T & 4) ? FEXMAC_PROT_READ : FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  }
  atomic_fetch_add(&StressNotifications, 1);
}

/* Each guest: its slot S on a shared page (mov eax, imm32; ret) and a loop that writes
 * the low byte of rcx into the imm32 and calls the slot, summing eax. */
static void WriteStressGuest(int I, uint8_t** Entry, uint64_t* Expected) {
  uint8_t* Slot = StressSharedSMC ? StressCode + (size_t)(1 + (I & 1)) * P16K + (size_t)(I >> 1) * 0x40 : StressCode + (size_t)(1 + I) * P16K;
  Slot[0] = 0xB8;
  memset(Slot + 1, 0, 4);
  Slot[5] = 0xC3;
  uint8_t* P = StressCode + (size_t)I * 0x200;
  *Entry = P;
  MovImm(&P, RDI, A(Slot));
  MovImm(&P, RSI, A(StressData) + (size_t)I * 0x1000);
  MovImm(&P, RCX, StressIterations);
  uint8_t* Loop = P;
  Put(&P, "88 4f 01");    /* mov [rdi+1], cl */
  Put(&P, "ff d7");       /* call rdi */
  Put(&P, "48 01 06");    /* add [rsi], rax */
  Put(&P, "48 ff c9");    /* dec rcx */
  Put(&P, "75");
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "f4");
  uint64_t Sum = 0;
  for (uint64_t C = StressIterations; C > 0; --C) {
    Sum += C & 0xFF;
  }
  *Expected = Sum;
}

struct StressArg {
  fexmac_thread* Thread;
  uint8_t* Entry;
  uint8_t* Stack;
  fexmac_stop Stop;
};
static _Atomic int StressFinished;
static void* StressRunner(void* Arg) {
  struct StressArg* S = Arg;
  S->Stop = RunFrom(S->Thread, A(S->Entry), A(S->Stack) + 0x8000);
  /* Stays alive until the notifiers stop, so that they never signal a finished thread. */
  atomic_fetch_add(&StressFinished, 1);
  while (!atomic_load(&StressStop)) {
    usleep(1000);
  }
  return NULL;
}
static void* StressNotifier(void* Arg) {
  const uintptr_t Seed = (uintptr_t)Arg;
  unsigned N = (unsigned)Seed;
  while (!atomic_load(&StressStop)) {
    N = N * 1103515245u + 12345u;
    const uint64_t Page = A(StressCode) + ((N >> 8) % StressPages) * P16K;
    const unsigned Op = (N >> 12) % 4;
    if (!(StressOps & (1u << Op))) {
      continue;
    }
    switch (Op) {
    case 0: fexmac_memory_changed(StressContext, Page, P16K); break;
    case 1: fexmac_memory_limit(StressContext, Page, P16K, FEXMAC_PROT_READ); break;
    case 2: fexmac_memory_limit(StressContext, Page, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE); break;
    default: pthread_kill(StressRunners[(N >> 16) % StressGuests], SIGUSR1); break;
    }
    atomic_fetch_add(&StressNotifications, 1);
    if ((N >> 20) % 8 == 0) {
      fexmac_memory_changed_wait(StressContext);
    }
  }
  return NULL;
}

static void TestStress(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = StressFaultHandler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, NULL);
  sigaction(SIGBUS, &Action, NULL);
  struct sigaction Usr;
  memset(&Usr, 0, sizeof(Usr));
  Usr.sa_handler = StressSignal;
  sigaction(SIGUSR1, &Usr, NULL);
  fexmac_install_fault_handlers();
  /* MC_STRESS_SMC=full|none: the core's other self-modifying-code detections. */
  fexmac_option SMC[] = {{"SMCCHECKS", getenv("MC_STRESS_SMC") ? getenv("MC_STRESS_SMC") : "mtrack"}};
  StressContext = CreateContextWithOptions(SMC, 1, NULL, NULL);
  StressCode = MapGuestMemory(StressPages * P16K);
  StressData = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(MaxStressGuests * 0x10000);
  StressSharedSMC = !getenv("MC_STRESS_SHARED_SMC") || atoi(getenv("MC_STRESS_SHARED_SMC"));
  if (getenv("MC_STRESS_OPS")) {
    StressOps = (unsigned)strtoul(getenv("MC_STRESS_OPS"), NULL, 0);
  }
  if (getenv("MC_STRESS_GUESTS")) {
    StressGuests = atoi(getenv("MC_STRESS_GUESTS"));
  }
  struct StressArg Args[MaxStressGuests];
  uint64_t Expected[MaxStressGuests];
  for (int I = 0; I < StressGuests; ++I) {
    WriteStressGuest(I, &Args[I].Entry, &Expected[I]);
  }
  fexmac_memory_map(StressContext, A(StressCode), StressPages * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(StressContext, A(StressData), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(StressContext, A(Stacks), MaxStressGuests * 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  for (int I = 0; I < StressGuests; ++I) {
    fexmac_thread_create(StressContext, &Args[I].Thread);
    Args[I].Stack = Stacks + (size_t)I * 0x10000;
  }
  pthread_t Notifiers[2];
  for (int I = 0; I < StressGuests; ++I) {
    pthread_create(&StressRunners[I], NULL, StressRunner, &Args[I]);
  }
  /* MC_STRESS_NOTIFIERS=0: the same guests alone (for comparison). */
  const int NotifierCount = getenv("MC_STRESS_NOTIFIERS") ? atoi(getenv("MC_STRESS_NOTIFIERS")) : 2;
  for (int I = 0; I < NotifierCount; ++I) {
    pthread_create(&Notifiers[I], NULL, StressNotifier, (void*)(uintptr_t)(I * 7919 + 1));
  }
  const uint64_t Start = NowNs();
  while (atomic_load(&StressFinished) != StressGuests) {
    usleep(1000);
  }
  const uint64_t Elapsed = NowNs() - Start;
  atomic_store(&StressStop, 1);
  for (int I = 0; I < NotifierCount; ++I) {
    pthread_join(Notifiers[I], NULL);
  }
  for (int I = 0; I < StressGuests; ++I) {
    pthread_join(StressRunners[I], NULL);
  }
  printf("  %d guest threads x %d self-modifying iterations in %.0f ms, %" PRIu64 " notifications, %" PRIu64
         " limit faults handled by the embedder, %" PRIu64 " code writes handled by the library\n",
         StressGuests, StressIterations, Elapsed / 1e6, atomic_load(&StressNotifications), atomic_load(&StressLimitFaults),
         fexmac_memory_code_write_count(StressContext));
  int AllRight = 1;
  for (int I = 0; I < StressGuests; ++I) {
    uint64_t Got;
    memcpy(&Got, StressData + (size_t)I * 0x1000, 8);
    if (Args[I].Stop.reason != FEXMAC_STOP_HALT || Got != Expected[I]) {
      AllRight = 0;
      printf("  guest %d: sum %" PRIu64 ", expected %" PRIu64 ", rcx %" PRIu64 "\n", I, Got, Expected[I], GetState(Args[I].Thread).gpr[RCX]);
      PrintStop("  its stop", &Args[I].Stop);
    }
  }
  Check(AllRight, "every guest thread computed x86's result (no stale code ran after its own write)");
  /* Quiet now: lift the limits; the host protection is the library's own again. */
  fexmac_memory_limit(StressContext, A(StressCode), StressPages * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_limit(StressContext, A(StressCode), StressPages * P16K, FEXMAC_PROT_READ);
  int Held = 1;
  for (int I = 0; I < StressPages; ++I) {
    Held &= HostProt(StressCode + (size_t)I * P16K) == 1;
  }
  Check(Held, "a limit set at the end holds on every page");
  for (int I = 0; I < StressGuests; ++I) {
    fexmac_thread_destroy(Args[I].Thread);
  }
  fexmac_context_destroy(StressContext);
}

/* ======================================================================================
 * Self-modifying code by several threads on one 16K host page (round 5: a defect of
 * macos/v1, found by mc-stress). x86: a thread's own store to code is seen by its next
 * execution of that code; another thread's store is seen after ordinary synchronisation.
 * Each guest loops N times: write the low byte of rcx into the imm32 of its slot
 * (mov eax, imm32; ret), call the slot, count the iterations where al != cl.
 * ====================================================================================== */

enum { SMCIterations = 20000 };
struct SMCGuest {
  fexmac_thread* Thread;
  uint8_t* Entry;
  uint8_t* Stack;
  uint8_t* Data; /* [0] sum, [8] mismatches */
  fexmac_stop Stop;
};
static void* SMCRunner(void* Arg) {
  struct SMCGuest* S = Arg;
  S->Stop = RunFrom(S->Thread, A(S->Entry), A(S->Stack) + 0x8000);
  return NULL;
}
static void WriteSMCLoop(uint8_t* Entry, uint8_t* Slot, uint8_t* Data) {
  Slot[0] = 0xB8; /* mov eax, imm32; ret */
  memset(Slot + 1, 0, 4);
  Slot[5] = 0xC3;
  uint8_t* P = Entry;
  MovImm(&P, RDI, A(Slot));
  MovImm(&P, RSI, A(Data));
  MovImm(&P, RCX, SMCIterations);
  uint8_t* Loop = P;
  /* loop: mov [rdi+1], cl; call rdi; add [rsi], rax; cmp al, cl; je ok;
   *       inc qword [rsi+8]; mov [rsi+16], rax; mov [rsi+24], rcx; ok: dec rcx; jnz loop; hlt */
  Put(&P, "88 4f 01 ff d7 48 01 06 38 c8 74 0c 48 ff 46 08 48 89 46 10 48 89 4e 18 48 ff c9 75");
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "f4");
}

/* Layout: Code is 4 host pages. Slots on page 1 (the shared page); loops on page 0 or
 * on page 1 too. Mode bits: 1 slots on the same 4K page (else different 4K pages), 2 the
 * loops on the shared page as well, 4 an embedder write-watch on the shared page
 * re-armed continually by a host thread, 8 the shared page mixed (its first 4K page R+X
 * only). */
static fexmac_context* SMCContext;
static uint8_t* SMCPage;
static _Atomic int SMCStopWatch;
static _Atomic uint64_t SMCWatchFaults;
static void SMCWatchHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Context;
  if (A(Info->si_addr) >= A(SMCPage) && A(Info->si_addr) < A(SMCPage) + P16K) {
    atomic_fetch_add(&SMCWatchFaults, 1);
    fexmac_memory_limit(SMCContext, A(SMCPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static void* SMCWatcher(void* Arg) {
  (void)Arg;
  while (!atomic_load(&SMCStopWatch)) {
    fexmac_memory_limit(SMCContext, A(SMCPage), P16K, FEXMAC_PROT_READ);
    usleep(50);
  }
  return NULL;
}

static void SharedPageSMC(int Mode, const fexmac_option* Options, size_t OptionCount, int Threads) {
  if (Mode & 4) {
    struct sigaction Action;
    memset(&Action, 0, sizeof(Action));
    Action.sa_sigaction = SMCWatchHandler;
    Action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &Action, NULL);
    sigaction(SIGBUS, &Action, NULL);
  }
  fexmac_install_fault_handlers();
  SMCContext = CreateContextWithOptions(Options, OptionCount, NULL, NULL);
  uint8_t* Code = MapGuestMemory(4 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(4 * 0x10000);
  SMCPage = Code + P16K;
  struct SMCGuest G[4];
  for (int I = 0; I < Threads; ++I) {
    uint8_t* Slot = (Mode & 1) ? SMCPage + 0x1000 + (size_t)I * 0x40 : SMCPage + 0x1000 * (size_t)(1 + I);
    G[I].Entry = (Mode & 2) ? SMCPage + 0x800 + (size_t)I * 0x100 : Code + (size_t)I * 0x100;
    G[I].Data = Data + (size_t)I * 0x100;
    G[I].Stack = Stacks + (size_t)I * 0x10000;
    WriteSMCLoop(G[I].Entry, Slot, G[I].Data);
  }
  if (Mode & 8) {
    fexmac_memory_map(SMCContext, A(Code), P16K, 7);
    fexmac_memory_map(SMCContext, A(SMCPage), 0x1000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_ALLOW_UNENFORCED);
    fexmac_memory_map(SMCContext, A(SMCPage) + 0x1000, 0x3000, 7 | FEXMAC_PROT_ALLOW_UNENFORCED);
    fexmac_memory_map(SMCContext, A(Code) + 2 * P16K, 2 * P16K, 7);
  } else {
    fexmac_memory_map(SMCContext, A(Code), 4 * P16K, 7);
  }
  fexmac_memory_map(SMCContext, A(Data), P16K, 3);
  fexmac_memory_map(SMCContext, A(Stacks), 4 * 0x10000, 3);
  pthread_t T[4], Watcher;
  for (int I = 0; I < Threads; ++I) {
    fexmac_thread_create(SMCContext, &G[I].Thread);
  }
  if (Mode & 4) {
    pthread_create(&Watcher, NULL, SMCWatcher, NULL);
  }
  for (int I = 0; I < Threads; ++I) {
    pthread_create(&T[I], NULL, SMCRunner, &G[I]);
  }
  for (int I = 0; I < Threads; ++I) {
    pthread_join(T[I], NULL);
  }
  if (Mode & 4) {
    atomic_store(&SMCStopWatch, 1);
    pthread_join(Watcher, NULL);
    fexmac_memory_limit(SMCContext, A(SMCPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  }
  uint64_t Expected = 0;
  for (uint64_t C = SMCIterations; C > 0; --C) {
    Expected += C & 0xFF;
  }
  int Right = 1;
  for (int I = 0; I < Threads; ++I) {
    uint64_t Sum, Bad;
    memcpy(&Sum, G[I].Data, 8);
    memcpy(&Bad, G[I].Data + 8, 8);
    uint64_t LastRax, LastRcx;
    memcpy(&LastRax, G[I].Data + 16, 8);
    memcpy(&LastRcx, G[I].Data + 24, 8);
    if (G[I].Stop.reason != FEXMAC_STOP_HALT) {
      PrintStop("  unexpected stop", &G[I].Stop);
    }
    printf("  thread %d: stop %d, %" PRIu64 " of %d iterations ran stale code, sum %" PRIu64 " (x86 %" PRIu64 "); last stale: rcx %#" PRIx64 " got eax %#" PRIx64 "\n", I, G[I].Stop.reason, Bad,
           SMCIterations, Sum, Expected, LastRcx, LastRax);
    Right &= G[I].Stop.reason == FEXMAC_STOP_HALT && Bad == 0 && Sum == Expected;
  }
  printf("  code writes handled %" PRIu64 ", watch faults %" PRIu64 "\n", fexmac_memory_code_write_count(SMCContext), atomic_load(&SMCWatchFaults));
  Check(Right, "every thread saw each of its own writes to its code (no stale iteration)");
  for (int I = 0; I < Threads; ++I) {
    fexmac_thread_destroy(G[I].Thread);
  }
  fexmac_context_destroy(SMCContext);
}
static void TestSMCSharedPage(void) {
  SharedPageSMC(0, NULL, 0, 2);
}
static void TestSMCSharedPage4K(void) {
  SharedPageSMC(1, NULL, 0, 2);
}
static void TestSMCSharedPageLoops(void) {
  SharedPageSMC(2, NULL, 0, 4);
}
static void TestSMCSharedPageMultiblock(void) {
  SharedPageSMC(2, MultiblockOption, 2, 4);
}
static void TestSMCSharedPageWatched(void) {
  SharedPageSMC(4, NULL, 0, 2);
}
static void TestSMCSharedPageMixed(void) {
  SharedPageSMC(8, NULL, 0, 2);
}
static void TestSMCSharedPageCache(void) {
  char Dir[128];
  MakeTestTempDir(Dir, sizeof(Dir), "smc-cache");
  fexmac_option Options[] = {{"MULTIBLOCK", "0"}};
  /* The cache is enabled through the configuration, so set it up here. */
  fexmac_install_fault_handlers();
  (void)Options;
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.code_cache_enabled = 1;
  Config.code_cache_directory = Dir;
  /* Two passes: the second loads the slots' and loops' blocks from the cache. */
  for (int Pass = 0; Pass < 2; ++Pass) {
    CheckResult(fexmac_context_create(&Config, &SMCContext), FEXMAC_OK, "context with the code cache");
    uint8_t* Code = mmap((void*)0x540000000000ull, 4 * P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    uint8_t* Data = MapGuestMemory(P16K);
    uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
    SMCPage = Code + P16K;
    struct SMCGuest G[2];
    for (int I = 0; I < 2; ++I) {
      G[I].Entry = SMCPage + 0x800 + (size_t)I * 0x100;
      G[I].Data = Data + (size_t)I * 0x100;
      G[I].Stack = Stacks + (size_t)I * 0x10000;
      WriteSMCLoop(G[I].Entry, SMCPage + 0x1000 * (size_t)(1 + I), G[I].Data);
    }
    fexmac_memory_map(SMCContext, A(Code), 4 * P16K, 7);
    fexmac_memory_map(SMCContext, A(Data), P16K, 3);
    fexmac_memory_map(SMCContext, A(Stacks), 2 * 0x10000, 3);
    pthread_t T[2];
    for (int I = 0; I < 2; ++I) {
      fexmac_thread_create(SMCContext, &G[I].Thread);
      pthread_create(&T[I], NULL, SMCRunner, &G[I]);
    }
    for (int I = 0; I < 2; ++I) {
      pthread_join(T[I], NULL);
    }
    uint64_t Expected = 0;
    for (uint64_t C = SMCIterations; C > 0; --C) {
      Expected += C & 0xFF;
    }
    int Right = 1;
    for (int I = 0; I < 2; ++I) {
      uint64_t Sum, Bad;
      memcpy(&Sum, G[I].Data, 8);
      memcpy(&Bad, G[I].Data + 8, 8);
      printf("  pass %d thread %d: %" PRIu64 " stale iterations, sum %" PRIu64 " (x86 %" PRIu64 ")\n", Pass, I, Bad, Sum, Expected);
      Right &= G[I].Stop.reason == FEXMAC_STOP_HALT && Bad == 0 && Sum == Expected;
      fexmac_thread_destroy(G[I].Thread);
    }
    Check(Right, "pass %d: every thread saw each of its own writes", Pass);
    fexmac_context_flush_cache(SMCContext);
    fexmac_context_destroy(SMCContext);
  }
}

/* One thread alone first (its page write-protected until its first code write moves it to
 * byte checks), then a second thread created while it runs, rewriting its own code on the
 * same page. */
static void TestSMCSecondThreadLater(void) {
  fexmac_install_fault_handlers();
  SMCContext = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(4 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  SMCPage = Code + P16K;
  struct SMCGuest G[2];
  for (int I = 0; I < 2; ++I) {
    G[I].Entry = SMCPage + 0x800 + (size_t)I * 0x100;
    G[I].Data = Data + (size_t)I * 0x100;
    G[I].Stack = Stacks + (size_t)I * 0x10000;
    WriteSMCLoop(G[I].Entry, SMCPage + 0x1000 * (size_t)(1 + I), G[I].Data);
  }
  fexmac_memory_map(SMCContext, A(Code), 4 * P16K, 7);
  fexmac_memory_map(SMCContext, A(Data), P16K, 3);
  fexmac_memory_map(SMCContext, A(Stacks), 2 * 0x10000, 3);
  pthread_t T[2];
  fexmac_thread_create(SMCContext, &G[0].Thread);
  pthread_create(&T[0], NULL, SMCRunner, &G[0]);
  const uint64_t Start = NowNs();
  while (fexmac_memory_code_write_count(SMCContext) < 1 && NowNs() - Start < 10000000000ull) {
    usleep(100);
  }
  usleep(20000);
  const uint64_t Alone = fexmac_memory_code_write_count(SMCContext);
  printf("  alone: %" PRIu64 " code write(s) handled (the page moved to byte checks at the first)\n", Alone);
  Check(Alone >= 1, "the first thread's first write was a code write while it was alone");
  fexmac_thread_create(SMCContext, &G[1].Thread);
  pthread_create(&T[1], NULL, SMCRunner, &G[1]);
  for (int I = 0; I < 2; ++I) {
    pthread_join(T[I], NULL);
  }
  uint64_t Expected = 0;
  for (uint64_t C = SMCIterations; C > 0; --C) {
    Expected += C & 0xFF;
  }
  int Right = 1;
  for (int I = 0; I < 2; ++I) {
    uint64_t Sum, Bad;
    memcpy(&Sum, G[I].Data, 8);
    memcpy(&Bad, G[I].Data + 8, 8);
    printf("  thread %d: stop %d, %" PRIu64 " stale iterations, sum %" PRIu64 " (x86 %" PRIu64 ")\n", I, G[I].Stop.reason, Bad, Sum, Expected);
    Right &= G[I].Stop.reason == FEXMAC_STOP_HALT && Bad == 0 && Sum == Expected;
  }
  printf("  code writes handled in all %" PRIu64 "\n", fexmac_memory_code_write_count(SMCContext));
  Check(Right, "both threads saw each of their own writes, before and after the second thread came");
  for (int I = 0; I < 2; ++I) {
    fexmac_thread_destroy(G[I].Thread);
  }
  fexmac_context_destroy(SMCContext);
}


/* Round 5, second review, E4: code on a page moved to byte checks (a code write with two
 * guest threads) reads its own bytes before every instruction. When the page is made
 * inaccessible, that read faults; x86 would have faulted FETCHING the instruction, so the
 * stop is an instruction fetch fault at it (access EXECUTE), and with the embedder's
 * no-access limit its handler sees no data access (the guest made none). Mode 0: the
 * embedder's own mprotect; mode 1: fexmac_memory_limit. */
static _Atomic int CheckedFetchFaults;
static uint8_t* CheckedFetchPage;
static void CheckedFetchHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Context;
  if (A(Info->si_addr) >= A(CheckedFetchPage) && A(Info->si_addr) < A(CheckedFetchPage) + P16K) {
    atomic_fetch_add(&CheckedFetchFaults, 1);
    fexmac_memory_limit(SMCContext, A(CheckedFetchPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    return;
  }
  signal(Signal, SIG_DFL);
}
static void CheckedFetch(int Mode) {
  if (Mode == 1) {
    struct sigaction Action;
    memset(&Action, 0, sizeof(Action));
    Action.sa_sigaction = CheckedFetchHandler;
    Action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &Action, NULL);
    sigaction(SIGBUS, &Action, NULL);
  }
  fexmac_install_fault_handlers();
  SMCContext = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  CheckedFetchPage = Code + P16K;
  /* On the checked page: slot (mov eax, imm32; ret) and the loop
   * loop: mov [rdi+1], cl; call rdi; inc qword [rsi]; dec rcx; jnz loop; hlt */
  uint8_t* Slot = CheckedFetchPage;
  Slot[0] = 0xB8;
  memset(Slot + 1, 0, 4);
  Slot[5] = 0xC3;
  uint8_t* P = CheckedFetchPage + 0x100;
  uint8_t* Entry = P;
  MovImm(&P, RDI, A(Slot));
  MovImm(&P, RSI, A(Data));
  MovImm(&P, RCX, 1ull << 40);
  uint8_t* Loop = P;
  Put(&P, "88 4f 01 ff d7 48 ff 06 48 ff c9 75");
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "f4");
  fexmac_memory_map(SMCContext, A(Code), 2 * P16K, 7);
  fexmac_memory_map(SMCContext, A(Data), P16K, 3);
  fexmac_memory_map(SMCContext, A(Stack), 0x10000, 3);
  struct SMCGuest G = {.Entry = Entry, .Stack = Stack, .Data = Data};
  fexmac_thread_create(SMCContext, &G.Thread);
  fexmac_thread* Idle;
  fexmac_thread_create(SMCContext, &Idle);
  pthread_t T;
  pthread_create(&T, NULL, SMCRunner, &G);
  const uint64_t Start = NowNs();
  while (*(volatile uint64_t*)Data < 100000 && NowNs() - Start < 10000000000ull) {
    usleep(1000);
  }
  Check(fexmac_memory_code_write_count(SMCContext) >= 1, "the page moved to byte checks at its code write (%" PRIu64 " code writes)",
        fexmac_memory_code_write_count(SMCContext));
  if (Mode == 0) {
    mprotect(CheckedFetchPage, P16K, PROT_NONE);
  } else {
    fexmac_memory_limit(SMCContext, A(CheckedFetchPage), P16K, FEXMAC_PROT_NONE);
  }
  usleep(100000);
  if (Mode == 1) {
    fexmac_thread_request_stop(G.Thread);
  }
  pthread_join(T, NULL);
  PrintStop("after the page was made inaccessible", &G.Stop);
  if (Mode == 0) {
    Check(G.Stop.reason == FEXMAC_STOP_GUEST_FAULT && G.Stop.trap_number == 14 && G.Stop.access == FEXMAC_ACCESS_EXECUTE &&
            G.Stop.instruction_address >= A(CheckedFetchPage) && G.Stop.instruction_address < A(CheckedFetchPage) + P16K &&
            G.Stop.fault_address == G.Stop.instruction_address,
          "an instruction fetch fault at the instruction (access %u, trap %u)", G.Stop.access, G.Stop.trap_number);
  } else {
    printf("  embedder handler: %d faults on the page\n", atomic_load(&CheckedFetchFaults));
    Check(atomic_load(&CheckedFetchFaults) == 0, "the embedder's handler saw no data access on the page (the guest made none)");
    Check((G.Stop.reason == FEXMAC_STOP_GUEST_FAULT && G.Stop.access == FEXMAC_ACCESS_EXECUTE) || G.Stop.reason == FEXMAC_STOP_REQUESTED,
          "the run stopped with a fetch fault (or for the request after the limit was lifted) (stop %d, access %u)", G.Stop.reason, G.Stop.access);
    fexmac_memory_limit(SMCContext, A(CheckedFetchPage), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  }
  fexmac_thread_destroy(Idle);
  fexmac_thread_destroy(G.Thread);
  fexmac_context_destroy(SMCContext);
}
static void TestCheckedFetchProtNone(void) {
  CheckedFetch(0);
}
static void TestCheckedFetchLimit(void) {
  CheckedFetch(1);
}


/* Round 5, second review, E1: memory the embedder unregistered (fexmac_memory_unmap),
 * unmapped and reused for another mapping is not the library's any more: no announcement,
 * write window or limit may change that mapping's protection, and a limit on it is
 * refused. (Before the fix an announcement re-applied the old limit and made the foreign
 * mapping inaccessible, and a new limit there was accepted.) */
static void TestLimitAfterUnmap(void) {
  struct Guest G;
  SetupGuest(&G, P16K, NULL, 0);
  G.Code[0] = 0xF4;
  RegisterGuest(&G);
  uint8_t* Page = MapGuestMemory(P16K);
  CheckResult(fexmac_memory_map(G.Context, A(Page), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "map the page");
  CheckResult(fexmac_memory_limit(G.Context, A(Page), P16K, FEXMAC_PROT_READ), FEXMAC_OK, "limit it read-only");
  CheckResult(fexmac_memory_unmap(G.Context, A(Page), P16K), FEXMAC_OK, "unregister it");
  munmap(Page, P16K);
  uint8_t* Foreign = mmap(Page, P16K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  Check(Foreign == Page, "another mapping at the address");
  CheckResult(fexmac_memory_changed(G.Context, A(Page), P16K), FEXMAC_OK, "an announcement covering it");
  CheckResult(fexmac_memory_changed_wait(G.Context), FEXMAC_OK, "processed");
  Check(HostProt(Page) == 3, "the foreign mapping keeps its protection after the announcement (%s)", ProtName(HostProt(Page)));
  fexmac_memory_write_begin_ex(G.Context, A(Page), P16K, FEXMAC_WRITE_FORCE, NULL);
  fexmac_memory_write_end(G.Context, A(Page), P16K);
  Check(HostProt(Page) == 3, "and after a write window over it (%s)", ProtName(HostProt(Page)));
  CheckResult(fexmac_memory_limit(G.Context, A(Page), P16K, FEXMAC_PROT_NONE), FEXMAC_ERROR_INVALID_ARGUMENT, "a limit on it");
  Check(HostProt(Page) == 3, "and after the refused limit (%s)", ProtName(HostProt(Page)));
  Foreign[0] = 1; /* its owner's access: the process lives */
  /* Mapped as guest memory again: a fresh life, no old limit. */
  CheckResult(fexmac_memory_map(G.Context, A(Page), P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE), FEXMAC_OK, "registered again");
  Check(HostProt(Page) == 3, "registered again without the old limit (%s)", ProtName(HostProt(Page)));
  Teardown(&G);
}

/* One thread alone: write protection as before (every write a code write), right results. */
static void TestSMCSingleThread(void) {
  fexmac_install_fault_handlers();
  SMCContext = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  struct SMCGuest G;
  G.Entry = Code + 0x800;
  G.Data = Data;
  G.Stack = Stack;
  WriteSMCLoop(G.Entry, Code + 0x1000, G.Data);
  fexmac_memory_map(SMCContext, A(Code), 2 * P16K, 7);
  fexmac_memory_map(SMCContext, A(Data), P16K, 3);
  fexmac_memory_map(SMCContext, A(Stack), 0x10000, 3);
  fexmac_thread_create(SMCContext, &G.Thread);
  SMCRunner(&G);
  uint64_t Sum, Bad, Expected = 0;
  for (uint64_t C = SMCIterations; C > 0; --C) {
    Expected += C & 0xFF;
  }
  memcpy(&Sum, Data, 8);
  memcpy(&Bad, Data + 8, 8);
  printf("  %" PRIu64 " stale iterations, sum %" PRIu64 " (x86 %" PRIu64 "), code writes handled %" PRIu64 "\n", Bad, Sum, Expected,
         fexmac_memory_code_write_count(SMCContext));
  Check(G.Stop.reason == FEXMAC_STOP_HALT && Bad == 0 && Sum == Expected, "right results");
  /* Fifth pass: one rule for any number of threads. The first write is a code write and
   * moves the page to byte checks, which see the rest. */
  Check(fexmac_memory_code_write_count(SMCContext) >= 1 && fexmac_memory_code_write_count(SMCContext) < 16,
        "the first write taken as a code write, the rest seen by byte checks (%" PRIu64 " code writes)", fexmac_memory_code_write_count(SMCContext));
  fexmac_thread_destroy(G.Thread);
  fexmac_context_destroy(SMCContext);
}

/* One thread patches the function the OTHER calls, then publishes the iteration through
 * memory (x86 orders the two stores); the reader waits for it, calls, checks, and
 * acknowledges. The synchronised form of cross-modifying code. */
static void TestSMCCrossThread(void) {
  fexmac_install_fault_handlers();
  SMCContext = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Data = MapGuestMemory(P16K);
  uint8_t* Stacks = MapGuestMemory(2 * 0x10000);
  uint8_t* Slot = Code + P16K + 0x1000;
  Slot[0] = 0xB8;
  memset(Slot + 1, 0, 4);
  Slot[5] = 0xC3;
  const uint64_t Flag = A(Data) + 0x800, Ack = A(Data) + 0x808;
  /* writer: rdi = slot, rsi = flag, rdx = ack, rcx = N
   * loop: mov [rdi+1], cl; mov [rsi], rcx; wait: cmp [rdx], rcx; jne wait; dec rcx; jnz loop; hlt */
  uint8_t* P = Code + P16K;
  uint8_t* Writer = P;
  MovImm(&P, RDI, A(Slot));
  MovImm(&P, RSI, Flag);
  MovImm(&P, RDX, Ack);
  MovImm(&P, RCX, SMCIterations);
  uint8_t* Loop = P;
  Put(&P, "88 4f 01 48 89 0e");
  uint8_t* Wait = P;
  Put(&P, "48 39 0a 75");
  *P = (uint8_t)(int8_t)(Wait - (P + 1));
  ++P;
  Put(&P, "48 ff c9 75");
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "f4");
  /* reader: rdi = slot, rsi = flag, rdx = ack, rbx = data, rcx = N
   * loop: wait: cmp [rsi], rcx; jne wait; call rdi; cmp al, cl; je ok; inc qword [rbx+8];
   *       ok: mov [rdx], rcx; dec rcx; jnz loop; hlt */
  P = Code + 0x100;
  uint8_t* Reader = P;
  MovImm(&P, RDI, A(Slot));
  MovImm(&P, RSI, Flag);
  MovImm(&P, RDX, Ack);
  MovImm(&P, RBX, A(Data));
  MovImm(&P, RCX, SMCIterations);
  Loop = P;
  Put(&P, "48 39 0e 75");
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "ff d7 38 c8 74 04 48 ff 43 08 48 89 0a 48 ff c9 75");
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  Put(&P, "f4");
  fexmac_memory_map(SMCContext, A(Code), 2 * P16K, 7);
  fexmac_memory_map(SMCContext, A(Data), P16K, 3);
  fexmac_memory_map(SMCContext, A(Stacks), 2 * 0x10000, 3);
  struct SMCGuest G[2];
  G[0].Entry = Writer;
  G[1].Entry = Reader;
  pthread_t T[2];
  for (int I = 0; I < 2; ++I) {
    G[I].Stack = Stacks + (size_t)I * 0x10000;
    fexmac_thread_create(SMCContext, &G[I].Thread);
  }
  for (int I = 0; I < 2; ++I) {
    pthread_create(&T[I], NULL, SMCRunner, &G[I]);
  }
  for (int I = 0; I < 2; ++I) {
    pthread_join(T[I], NULL);
  }
  uint64_t Bad;
  memcpy(&Bad, Data + 8, 8);
  printf("  reader: %" PRIu64 " of %d calls ran the function before the writer's patch (stops %d, %d)\n", Bad, SMCIterations, G[0].Stop.reason,
         G[1].Stop.reason);
  Check(G[0].Stop.reason == FEXMAC_STOP_HALT && G[1].Stop.reason == FEXMAC_STOP_HALT && Bad == 0,
        "the reader always ran the patched function after the writer published it");
  for (int I = 0; I < 2; ++I) {
    fexmac_thread_destroy(G[I].Thread);
  }
  fexmac_context_destroy(SMCContext);
}

const struct Subtest MemoryChangeSubtests[] = {
  {"mc-mprotect-same-thread", TestMprotectSameThread, 0, NULL, NULL, 0},
  {"mc-mmap-same-thread", TestMmapSameThread, 0, NULL, NULL, 0},
  {"mc-munmap-same-thread", TestMunmapSameThread, 0, NULL, NULL, 0},
  {"mc-protnone-same-thread", TestProtNoneSameThread, 0, NULL, NULL, 0},
  {"mc-other-thread-wait", TestOtherThreadWait, 0, NULL, NULL, 0},
  {"mc-other-thread-no-wait", TestOtherThreadNoWait, 0, NULL, NULL, 0},
  {"mc-far-entry-fault-state", TestFarEntryFaultState, 0, NULL, NULL, 0},
  {"mc-other-thread-no-multiblock", TestOtherThreadNoMultiblock, 0, NULL, NULL, 0},
  {"mc-other-thread-tsodeferred", TestOtherThreadTSODeferred, 0, NULL, NULL, 0},
  {"mc-from-signal-handler", TestFromSignalHandler, 0, NULL, NULL, 0},
  {"mc-write-watch-installed", TestWriteWatchInstalled, 0, NULL, NULL, 0},
  {"mc-write-watch-host-owns", TestWriteWatchHostOwns, 0, NULL, NULL, 0},
  {"mc-limit-honoured", TestLimitHonoured, 0, NULL, NULL, 0},
  {"mc-limit-no-access-data", TestLimitNoAccessData, 0, NULL, NULL, 0},
  {"mc-handlers-chained-three-installed", TestChain3Installed, 0, NULL, NULL, 0},
  {"mc-handlers-chained-three-host-owns", TestChain3HostOwns, 0, NULL, NULL, 0},
  {"mc-code-cache", TestCodeCache, 0, NULL, NULL, 0},
  {"mc-host-call-in-range", TestHostCallInRange, 0, NULL, NULL, 0},
  {"mc-host-call-byte-checked-page", TestHostCallByteCheckedPage, 0, NULL, NULL, 0},
  {"mc-host-call-limited-page", TestHostCallLimitedPage, 0, NULL, NULL, 0},
  {"mc-host-call-unmapped-page", TestHostCallUnmappedPage, 0, NULL, NULL, 0},
  {"mc-undo-iretq-limit", TestUndoIretqLimit, 0, NULL, NULL, 0},
  {"mc-undo-enter-limit", TestUndoEnterLimit, 0, NULL, NULL, 0},
  {"mc-undo-far-call-limit", TestUndoFarCallLimit, 0, NULL, NULL, 0},
  {"mc-undo-enter-then-store-limit", TestUndoEnterThenStoreLimit, 0, NULL, NULL, 0},
  {"mc-mixed-page", TestMixedPage, 0, NULL, NULL, 0},
  {"mc-stress", TestStress, 0, NULL, NULL, 0},
  {"mc-smc-shared-page", TestSMCSharedPage, 0, NULL, NULL, 0},
  {"mc-smc-shared-page-same-4k", TestSMCSharedPage4K, 0, NULL, NULL, 0},
  {"mc-smc-shared-page-loops-too", TestSMCSharedPageLoops, 0, NULL, NULL, 0},
  {"mc-smc-shared-page-multiblock", TestSMCSharedPageMultiblock, 0, NULL, NULL, 0},
  {"mc-smc-shared-page-watched", TestSMCSharedPageWatched, 0, NULL, NULL, 0},
  {"mc-smc-shared-page-mixed", TestSMCSharedPageMixed, 0, NULL, NULL, 0},
  {"mc-smc-shared-page-cache", TestSMCSharedPageCache, 0, NULL, NULL, 0},
  {"mc-smc-cross-thread", TestSMCCrossThread, 0, NULL, NULL, 0},
  {"mc-smc-second-thread-later", TestSMCSecondThreadLater, 0, NULL, NULL, 0},
  {"mc-limit-after-unmap", TestLimitAfterUnmap, 0, NULL, NULL, 0},
  {"mc-smc-checked-fetch-protnone", TestCheckedFetchProtNone, 0, NULL, NULL, 0},
  {"mc-smc-checked-fetch-limit", TestCheckedFetchLimit, 0, NULL, NULL, 0},
  {"mc-smc-single-thread", TestSMCSingleThread, 0, NULL, NULL, 0},
  {"mc-forgot-hlt-protnone", TestHltProtNone, 0, NULL, NULL, 0},
  {"mc-forgot-untranslated-protnone", TestUntranslatedProtNone, 0, NULL, NULL, 0},
  {"mc-forgot-protnone-near-translated", TestProtNoneNearTranslated, 0, NULL, NULL, 0},
  {"mc-forgot-data-protnone", TestDataProtNone, 0, NULL, NULL, 0},
  {"mc-forgot-stale-rep-protnone", TestStaleRepProtNone, 0, NULL, NULL, 0},
  {"mc-forgot-host-read-message", TestHostReadMessage, -1, "host code read guest address", "wrote", 0},
};

int main(int argc, char** argv) {
  return RunSubtests(argc, argv, MemoryChangeSubtests, sizeof(MemoryChangeSubtests) / sizeof(MemoryChangeSubtests[0]), 180);
}
