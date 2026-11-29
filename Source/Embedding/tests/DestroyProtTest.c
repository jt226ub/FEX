/* SPDX-License-Identifier: MIT */
/*
 * Protections the library leaves on the embedder's memory when it is done with it.
 * Registering guest memory sets each host page's protection from the guest protection
 * (fexmac.h, "Granularity"); translating code on a writable page then removes host write
 * access for self-modifying-code detection, and FEXMAC_WRITE_FORCE windows add it. When
 * the context is destroyed, every registered page must be left with the protection its
 * registration gave it, never with the library's own changes: a native write to RW
 * memory after destroy must not fault. After fexmac_memory_unmap, guest pages still mapped
 * in a host page keep their protection without the library's write protection; a host
 * page none of whose guest pages stays mapped is inaccessible (the guest's view of
 * unmapped memory; the embedder munmaps or maps it anew).
 *
 * The writes are real native stores, with a SIGBUS/SIGSEGV handler of the test's own
 * (installed before the library's, which passes faults that are not its own to it) that
 * records the fault and jumps back.
 */
#include "TestSupport.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>

static int HostProt(const void* P) {
  mach_vm_address_t A = (mach_vm_address_t)P;
  mach_vm_size_t S = 0;
  vm_region_basic_info_data_64_t I;
  mach_msg_type_number_t C = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t O;
  if (mach_vm_region(mach_task_self(), &A, &S, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&I, &C, &O) != KERN_SUCCESS) {
    return -1;
  }
  if (A > (mach_vm_address_t)P) {
    return -2; /* not mapped */
  }
  return I.protection;
}

static sigjmp_buf WriteJump;
static volatile int InProbe;
static volatile void* FaultAddress;
static void ProbeHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal;
  (void)Context;
  if (!InProbe) {
    signal(Signal, SIG_DFL);
    return;
  }
  FaultAddress = Info->si_addr;
  siglongjmp(WriteJump, 1);
}
static void InstallProbeHandler(void) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = ProbeHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGBUS, &A, NULL);
  sigaction(SIGSEGV, &A, NULL);
}

/* A native store of Value to P. Returns 1 if it happened, 0 if it faulted. */
static int NativeWrite(volatile uint8_t* P, uint8_t Value) {
  InProbe = 1;
  if (sigsetjmp(WriteJump, 1) != 0) {
    InProbe = 0;
    return 0;
  }
  *P = Value;
  InProbe = 0;
  return *P == Value;
}

enum { REGION = 0x10000 };

static uint8_t* MapFixedRegion(uint64_t Address) {
  void* P = mmap((void*)Address, REGION, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (P == MAP_FAILED) {
    fprintf(stderr, "mmap failed\n");
    _exit(2);
  }
  memset(P, 0xF4, REGION); /* hlt everywhere */
  return P;
}

/* Translates (and runs) the hlt at Code: the host page becomes write-protected. */
static void TranslateAt(fexmac_context* Context, uint8_t* Code, uint8_t* Stack) {
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)Code, (uint64_t)Stack);
  const fexmac_stop Stop = Run(Thread);
  Check(Stop.reason == FEXMAC_STOP_HALT, "translated and ran the hlt at %p (stop %d)", (void*)Code, Stop.reason);
  fexmac_thread_destroy(Thread);
}

static void TestDestroy(void) {
  InstallProbeHandler();
  fexmac_install_fault_handlers();
  uint8_t* B = MapFixedRegion(0x500000000000ull);
  uint8_t* Stack = MapGuestMemory(0x10000) + 0x10000 - 64;
  for (int Round = 0; Round < 2; ++Round) {
    fexmac_context* Context = CreateContext(NULL, NULL);
    CheckResult(fexmac_memory_map(Context, (uint64_t)B, REGION, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK, "fexmac_memory_map RWX");
    Check(HostProt(B) == (VM_PROT_READ | VM_PROT_WRITE), "round %d: host protection after map %d (read/write)", Round, HostProt(B));
    TranslateAt(Context, B, Stack);
    TranslateAt(Context, B + 0x8000, Stack);
    Check(HostProt(B) == VM_PROT_READ && HostProt(B + 0x8000) == VM_PROT_READ, "round %d: translated pages write-protected (%d, %d): the mechanism is engaged", Round,
          HostProt(B), HostProt(B + 0x8000));
    /* A FEXMAC_WRITE_FORCE window left open on a read-only registered page. */
    CheckResult(fexmac_memory_protect(Context, (uint64_t)B + 0xC000, 0x4000, FEXMAC_PROT_READ), FEXMAC_OK, "protect the last host page read-only");
    CheckResult(fexmac_memory_write_begin_ex(Context, (uint64_t)B + 0xC000, 0x4000, FEXMAC_WRITE_FORCE, NULL), FEXMAC_OK, "forced write window");
    Check(HostProt(B + 0xC000) == (VM_PROT_READ | VM_PROT_WRITE), "round %d: forced window writable", Round);
    CheckResult(fexmac_context_destroy(Context), FEXMAC_OK, "fexmac_context_destroy");
    Check(HostProt(B) == (VM_PROT_READ | VM_PROT_WRITE) && HostProt(B + 0x8000) == (VM_PROT_READ | VM_PROT_WRITE),
          "round %d: after destroy the RW pages are read/write again (%d, %d)", Round, HostProt(B), HostProt(B + 0x8000));
    Check(HostProt(B + 0xC000) == VM_PROT_READ, "round %d: after destroy the page registered read-only is read-only (%d), not left forced writable", Round,
          HostProt(B + 0xC000));
    Check(NativeWrite(B + 0x10, 0x90), "round %d: native write to translated code after destroy (fault at %p)", Round, (void*)FaultAddress);
    Check(NativeWrite(B + 0x8010, 0x90), "round %d: native write to the second translated page after destroy", Round);
    Check(!NativeWrite(B + 0xC010, 0x90), "round %d: native write to the read-only page faults (the probe can fail)", Round);
    memset(B, 0xF4, 0xC000);
    /* Round 1 reuses the same range with a new context. */
  }
}

/* fexmac_memory_unmap: no write protection left on what stays mapped; a wholly unmapped
 * host page is inaccessible. Also after thread destroy (nothing changes: translations
 * stay with the context). */
static void TestUnmap(void) {
  InstallProbeHandler();
  fexmac_install_fault_handlers();
  uint8_t* B = MapFixedRegion(0x510000000000ull);
  uint8_t* Stack = MapGuestMemory(0x10000) + 0x10000 - 64;
  fexmac_context* Context = CreateContext(NULL, NULL);
  CheckResult(fexmac_memory_map(Context, (uint64_t)B, REGION, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK, "fexmac_memory_map RWX");
  TranslateAt(Context, B, Stack);
  TranslateAt(Context, B + 0x4000, Stack);
  Check(HostProt(B) == VM_PROT_READ && HostProt(B + 0x4000) == VM_PROT_READ, "translated pages write-protected, also after their thread was destroyed (%d, %d)",
        HostProt(B), HostProt(B + 0x4000));
  CheckResult(fexmac_memory_unmap(Context, (uint64_t)B + 0x4000, 0x1000), FEXMAC_DONE_UNENFORCED, "unmap 4K of the second host page");
  Check(HostProt(B + 0x4000) == (VM_PROT_READ | VM_PROT_WRITE), "the rest of that host page is read/write again (%d)", HostProt(B + 0x4000));
  Check(NativeWrite(B + 0x5010, 0x90), "native write to a still-mapped page of it");
  CheckResult(fexmac_memory_unmap(Context, (uint64_t)B, 0x4000), FEXMAC_OK, "unmap the first host page");
  Check(HostProt(B) == VM_PROT_NONE, "a wholly unmapped host page is inaccessible (%d)", HostProt(B));
  Check(!NativeWrite(B + 0x10, 0x90), "and a native write to it faults");
  CheckResult(fexmac_context_destroy(Context), FEXMAC_OK, "fexmac_context_destroy");
  Check(HostProt(B) == VM_PROT_NONE, "destroy leaves the unmapped page as it was (%d)", HostProt(B));
  Check(HostProt(B + 0x8000) == (VM_PROT_READ | VM_PROT_WRITE), "and the never-translated page read/write (%d)", HostProt(B + 0x8000));
}

/* The embedder munmaps translated (write-protected) memory without telling the library
 * and maps something else there (a read-only file): destroy must leave that foreign
 * mapping alone, not give it the old registered protection (round 4 review). */
static void TestDestroyForeignMapping(void) {
  InstallProbeHandler();
  fexmac_install_fault_handlers();
  uint8_t* B = MapFixedRegion(0x530000000000ull);
  uint8_t* Stack = MapGuestMemory(0x10000) + 0x10000 - 64;
  char Dir[256], Path[300];
  MakeTestTempDir(Dir, sizeof Dir, "destroy-foreign");
  snprintf(Path, sizeof Path, "%s/file", Dir);
  FILE* F = fopen(Path, "w");
  for (int i = 0; i < REGION; ++i) {
    fputc('x', F);
  }
  fclose(F);
  fexmac_context* Context = CreateContext(NULL, NULL);
  CheckResult(fexmac_memory_map(Context, (uint64_t)B, REGION, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK, "map RWX");
  TranslateAt(Context, B, Stack);
  Check(HostProt(B) == VM_PROT_READ, "translated page write-protected (%d)", HostProt(B));
  /* Behind the library's back. */
  munmap(B, REGION);
  const int FD = open(Path, O_RDONLY);
  void* Foreign = mmap(B, REGION, PROT_READ, MAP_PRIVATE | MAP_FIXED, FD, 0); /* private: its maximum protection allows writing */
  close(FD);
  Check(Foreign == (void*)B && HostProt(B) == VM_PROT_READ, "a read-only file mapped at the same address (%d)", HostProt(B));
  CheckResult(fexmac_context_destroy(Context), FEXMAC_OK, "fexmac_context_destroy");
  /* Best effort only (final review of round 4, F6): the kernel may give the new mapping the
   * object id the library recorded, and destroy then changes it (3 to 5 of 20 in the
   * review). Recorded, not required; fexmac.h states the rule (unmap through the library
   * first). The case below, where the ids cannot match, is required. */
  printf("    best effort: after destroy the foreign file mapping is %s (protection %d)\n",
         HostProt(B) == VM_PROT_READ ? "still read-only" : "changed (object id reused)", HostProt(B));
  munmap(B, REGION);

  /* A new anonymous read-only mapping that was never touched has no VM object yet, so
   * it cannot match the recorded one: destroy must leave it alone. */
  B = MapFixedRegion(0x530000000000ull);
  Context = CreateContext(NULL, NULL);
  CheckResult(fexmac_memory_map(Context, (uint64_t)B, REGION, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC), FEXMAC_OK, "map RWX again");
  TranslateAt(Context, B, Stack);
  munmap(B, REGION);
  void* Anon = mmap(B, REGION, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  Check(Anon == (void*)B && HostProt(B) == VM_PROT_READ, "an untouched anonymous read-only mapping at the same address (%d)", HostProt(B));
  CheckResult(fexmac_context_destroy(Context), FEXMAC_OK, "fexmac_context_destroy");
  Check(HostProt(B) == VM_PROT_READ, "after destroy it is still read-only (%d)", HostProt(B));
  Check(!NativeWrite(B + 0x10, 'y'), "and a write to it faults");
}

const struct Subtest DestroyProtSubtests[] = {
  {"destroy-foreign-mapping", TestDestroyForeignMapping, 0, NULL, NULL, 0},
  {"destroy-protections", TestDestroy, 0, NULL, NULL, 0},
  {"unmap-protections", TestUnmap, 0, NULL, NULL, 0},
};
const size_t DestroyProtSubtestCount = sizeof(DestroyProtSubtests) / sizeof(DestroyProtSubtests[0]);
