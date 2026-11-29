/* SPDX-License-Identifier: MIT */
/*
 * fexmac 2.4, protection ownership (fexmac_testing build): an embedder's limit call made
 * by another thread at the worst moment of one of the library's own protection changes,
 * between its computing a protection and applying it (fexmac_testing_set_apply_hook).
 * Required: once the embedder's call has returned, the host protection is within its
 * limit at every moment (not only eventually), and the last protection is the one
 * computed from both. Deterministic. MC_BREAK_PAGE_LOCK=1 runs it against the
 * deliberately broken protocol (fexmac_testing_apply_without_page_lock), which it must
 * catch.
 */
#include "TestSupport.h"
#include "fexmac_testing.h"

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define P16K 0x4000ull

static int HostProt(uint64_t Address) {
  mach_vm_address_t Region = Address;
  mach_vm_size_t Size = 0;
  vm_region_basic_info_data_64_t Info;
  mach_msg_type_number_t Count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t Object = MACH_PORT_NULL;
  if (mach_vm_region(mach_task_self(), &Region, &Size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&Info, &Count, &Object) != KERN_SUCCESS ||
      Region > Address) {
    return -1;
  }
  return Info.protection & (VM_PROT_READ | VM_PROT_WRITE);
}
static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

/* The other thread: on request, makes the limit call, then watches the page for 100 ms
 * and records every protection it sees that the limit forbids. */
static fexmac_context* HookContext;
static uint64_t HookPage;
static uint32_t HookLimit;
static _Atomic int Request, Returned, Violations, Fired;
static int Forbids(int Prot) {
  if (Prot < 0) {
    return 0;
  }
  if (!(HookLimit & FEXMAC_PROT_READ)) {
    return Prot != 0;
  }
  if (!(HookLimit & FEXMAC_PROT_WRITE)) {
    return (Prot & 2) != 0;
  }
  return 0;
}
static void* Helper(void* Arg) {
  (void)Arg;
  while (!atomic_load(&Request)) {
    usleep(100);
  }
  fexmac_memory_limit(HookContext, HookPage, P16K, HookLimit);
  atomic_store(&Returned, 1);
  const uint64_t Start = NowNs();
  while (NowNs() - Start < 100000000ull) {
    if (Forbids(HostProt(HookPage))) {
      atomic_fetch_add(&Violations, 1);
    }
  }
  return NULL;
}
static void ApplyHook(uint64_t Page, void* User) {
  (void)User;
  if (Page != HookPage || atomic_exchange(&Fired, 1)) {
    return;
  }
  /* Let the other thread make its call now; give it 50 ms to finish (with the page lock
   * it cannot before this Apply has applied what it computed). */
  atomic_store(&Request, 1);
  const uint64_t Start = NowNs();
  while (!atomic_load(&Returned) && NowNs() - Start < 50000000ull) {
    usleep(100);
  }
}

static fexmac_thread* Setup(uint32_t Limit, int Translate) {
  uint8_t* Code = MapGuestMemory(P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  Code[0] = 0xF4; /* hlt */
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  if (getenv("MC_BREAK_PAGE_LOCK")) {
    fexmac_testing_apply_without_page_lock(1);
    printf("  (deliberately broken: no page lock)\n");
  }
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Code, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread* Thread = CreateThreadAt(HookContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
  if (Translate) {
    Run(Thread);
  }
  HookPage = (uint64_t)(uintptr_t)Code;
  HookLimit = Limit;
  atomic_store(&Request, 0);
  atomic_store(&Returned, 0);
  atomic_store(&Violations, 0);
  atomic_store(&Fired, 0);
  return Thread;
}

/* The library takes its code write protection off (a write window: computes RW); the
 * other thread sets a read-only limit in between. */
static void TestLimitDuringUnprotect(void) {
  fexmac_thread* Thread = Setup(FEXMAC_PROT_READ, 1);
  Check(HostProt(HookPage) == 1, "translated code write-protected (R)");
  pthread_t T;
  pthread_create(&T, NULL, Helper, NULL);
  fexmac_testing_set_apply_hook(ApplyHook, NULL);
  CheckResult(fexmac_memory_write_begin(HookContext, HookPage, P16K), FEXMAC_OK, "a write window (the library computes RW)");
  fexmac_testing_set_apply_hook(NULL, NULL);
  pthread_join(T, NULL);
  Check(atomic_load(&Fired), "the limit call was made between the library's computing and applying");
  Check(atomic_load(&Violations) == 0, "after the limit call returned the page was never writable (%d samples writable)", atomic_load(&Violations));
  Check(HostProt(HookPage) == 1, "the page ends read-only, the limit's (got %d)", HostProt(HookPage));
  fexmac_memory_write_end(HookContext, HookPage, P16K);
  Check(HostProt(HookPage) == 1, "still within the limit after the window");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(HookContext);
}

/* The library protects translated code (computes R); the other thread sets a no-access
 * limit in between. */
static void TestLimitDuringProtect(void) {
  fexmac_thread* Thread = Setup(FEXMAC_PROT_NONE, 0);
  pthread_t T;
  pthread_create(&T, NULL, Helper, NULL);
  fexmac_testing_set_apply_hook(ApplyHook, NULL);
  const fexmac_stop Stop = Run(Thread); /* translating protects the page */
  fexmac_testing_set_apply_hook(NULL, NULL);
  pthread_join(T, NULL);
  Check(atomic_load(&Fired), "the limit call was made while the library was protecting the page");
  Check(Stop.reason == FEXMAC_STOP_HALT || Stop.reason == FEXMAC_STOP_GUEST_FAULT, "the run ended (stop %d)", Stop.reason);
  Check(atomic_load(&Violations) == 0, "after the limit call returned the page was never accessible (%d samples)", atomic_load(&Violations));
  Check(HostProt(HookPage) == 0, "the page ends inaccessible, the limit's (got %d)", HostProt(HookPage));
  fexmac_memory_limit(HookContext, HookPage, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(HookContext);
}

/* The other thread lifts a limit while the library applies a guest mprotect to the page:
 * the guest's protection ends in place. */
static void TestLiftDuringGuestProtect(void) {
  fexmac_thread* Thread = Setup(FEXMAC_PROT_READ | FEXMAC_PROT_WRITE, 1);
  fexmac_memory_limit(HookContext, HookPage, P16K, FEXMAC_PROT_NONE);
  Check(HostProt(HookPage) == 0, "limited to no access");
  pthread_t T;
  pthread_create(&T, NULL, Helper, NULL);
  fexmac_testing_set_apply_hook(ApplyHook, NULL);
  fexmac_memory_protect(HookContext, HookPage, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_testing_set_apply_hook(NULL, NULL);
  pthread_join(T, NULL);
  Check(atomic_load(&Fired), "the limit was lifted while the library applied the guest's mprotect");
  Check(HostProt(HookPage) == 3, "the page ends RW, the guest's (got %d; 0 is the stale limited value)", HostProt(HookPage));
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(HookContext);
}

/* A stop request made at the moment a thread finishes a store to write-protected code
 * (between the library's making the interrupt page writable again and its looking at the
 * requests) must not be lost: the run must stop with FEXMAC_STOP_REQUESTED, not run to its
 * end. Before round 5 the requests were read first and the page made writable after,
 * which lost a request made in between. */
static fexmac_thread* FinishThread;
static _Atomic int FinishFired;
static void FinishHook(fexmac_thread* Thread) {
  if (Thread == FinishThread && !atomic_exchange(&FinishFired, 1)) {
    fexmac_thread_request_stop(Thread);
  }
}
static void TestRequestDuringCodeWriteFinish(void) {
  uint8_t* Code = MapGuestMemory(2 * P16K);
  uint8_t* Stack = MapGuestMemory(0x10000);
  uint8_t* Slot = Code + 0x1000;
  Slot[0] = 0xB8;
  memset(Slot + 1, 0, 4);
  Slot[5] = 0xC3;
  /* mov rdi, slot; call rdi (translates the slot: the page is write-protected);
   * mov byte [rdi+1], 7 (one code write); mov ecx, 100000000; loop: dec rcx; jnz loop; hlt
   * After the one code write nothing else protects the interrupt page: a lost request is
   * never answered and the loop runs to its hlt. */
  uint8_t* P = Code;
  *P++ = 0x48;
  *P++ = 0xBF;
  const uint64_t S = (uint64_t)(uintptr_t)Slot;
  memcpy(P, &S, 8);
  P += 8;
  const uint8_t Body[] = {0xFF, 0xD7, 0xC6, 0x47, 0x01, 0x07, 0xB9, 0x00, 0xE1, 0xF5, 0x05, 0x48, 0xFF, 0xC9, 0x75, 0xFB, 0xF4};
  memcpy(P, Body, sizeof(Body));
  fexmac_install_fault_handlers();
  HookContext = CreateContext(NULL, NULL);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Code, 2 * P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_memory_map(HookContext, (uint64_t)(uintptr_t)Stack, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  FinishThread = CreateThreadAt(HookContext, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
  fexmac_testing_set_finish_code_write_hook(FinishHook);
  const fexmac_stop Stop = Run(FinishThread);
  fexmac_testing_set_finish_code_write_hook(NULL);
  const fexmac_x86_state St = GetState(FinishThread);
  printf("  stop %d at %#llx (code at %#llx) with rcx %llu left (100,000,000 iterations in all)\n", Stop.reason, (unsigned long long)Stop.instruction_address,
         (unsigned long long)(uintptr_t)Code, (unsigned long long)St.gpr[RCX]);
  Check(atomic_load(&FinishFired), "the request was made while the code write finished");
  Check(Stop.reason == FEXMAC_STOP_REQUESTED, "the run stopped for the request (it was not lost)");
  fexmac_thread_destroy(FinishThread);
  fexmac_context_destroy(HookContext);
}

static const struct Subtest Subtests[] = {
  {"mc-hook-request-during-code-write-finish", TestRequestDuringCodeWriteFinish, 0, NULL, NULL, 0},
  {"mc-hook-limit-during-unprotect", TestLimitDuringUnprotect, 0, NULL, NULL, 0},
  {"mc-hook-limit-during-protect", TestLimitDuringProtect, 0, NULL, NULL, 0},
  {"mc-hook-lift-during-guest-protect", TestLiftDuringGuestProtect, 0, NULL, NULL, 0},
};

int main(int argc, char** argv) {
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), 60);
}
