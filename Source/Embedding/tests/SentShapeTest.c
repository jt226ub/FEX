/* SPDX-License-Identifier: MIT */
/*
 * Part of fexmac_sent_review_test: signals that arrive TOGETHER with a real fault, and the
 * rule that tells them apart by where each was delivered (Faults.cpp, "Sent signal or fault";
 * round1-work/r5-reports/sent-signal-fable.md).
 *
 * The kernel delivers every signal pending at one return to user space before the thread runs
 * again, lowest number first, each on top of the last: the second one's context is the first
 * one's handler call, not yet started (pc at the signal trampoline, x2 the signal, x3 the
 * siginfo, x4 the context), and both carry the fault's syndrome and address. So a sent SIGSEGV
 * that coincides with a real protection fault (SIGBUS) is delivered on top of that SIGBUS, and
 * a real SIGSEGV that coincides with a sent SIGBUS, or with any signal of a lower number
 * (SIGINT), is delivered with a pc that is not the faulting instruction.
 *
 *  co-*           a guest takes one real fault per run while another thread sends signals;
 *                 afterwards every run was the guest's fault at the right address, every sent
 *                 signal reached the embedder's handler under its own number, and the
 *                 library's handlers are still installed. The -ignored forms run with SIGSEGV
 *                 and SIGBUS ignored (nothing can be counted: the process must live);
 *  rr-*           re-review 1: a guest write into the shared region's unused space (a real
 *                 SIGSEGV at an address the kernel reports mapped), and a way-2 handler that
 *                 passes a siginfo it keeps and refills (way2-kept-identical-repeat: with two
 *                 deliveries alike in every field);
 *  rv-nested-cap  re-review 2: more than 16 sent SIGSEGV merged with first touches inside
 *                 ONE handling;
 *  nested-*       the same with SIGBUS, and a fault inside the handling that never goes
 *                 away (a read past the end of a file): deferred while it could still be
 *                 one the kernel is resolving, then taken for what it is;
 *  host-*         SIGBUS ignored, no guest: sent SIGBUS merging with first touches in host
 *                 code (the handler stays installed), a read past the end of a file
 *                 (dropped for a second, then the process ends), a read of an inaccessible
 *                 page (the process ends at once);
 *  shape-rule     the rule on fabricated contexts, one row per case;
 *  decision-once-handling-way1  the library's handler decides once: a mapping change between
 *                 its decision and its handling does not change what it does.
 */
#include "TestSupport.h"
#include "fexmac_testing.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

static uint64_t ShNowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}

/* An entry inside the shared region (depth >= 1) with protection none and maximum none: a
 * write there raises SIGSEGV, a read SIGBUS, and mach_vm_region_recurse reports it mapped
 * (about 51 GB of address space from 0x180000000; re-review 1, probes2/segvregions.c). */
static uint64_t FindSharedHole(void) {
  mach_vm_address_t Addr = 0;
  natural_t Depth = 0;
  for (int k = 0; k < 20000; ++k) {
    mach_vm_size_t Size;
    vm_region_submap_short_info_data_64_t Info;
    mach_msg_type_number_t Cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    natural_t D = Depth;
    if (mach_vm_region_recurse(mach_task_self(), &Addr, &Size, &D, (vm_region_recurse_info_t)&Info, &Cnt) != KERN_SUCCESS) {
      return 0;
    }
    if (Info.is_submap) {
      Depth = D + 1;
      continue;
    }
    if (D >= 1 && Info.protection == 0 && Info.max_protection == 0 && Size >= 0x8000) {
      return Addr + 0x4000 + 0x40;
    }
    Depth = D;
    Addr += Size;
  }
  return 0;
}

/* The main thread's stack guard: tagged as stack, protection none, below this frame. */
static uint64_t FindMainStackGuard(void) {
  volatile int Local = 0;
  const uint64_t Here = (uint64_t)(uintptr_t)&Local;
  mach_vm_address_t Addr = 0;
  uint64_t Best = 0;
  for (int i = 0; i < 4000; ++i) {
    mach_vm_size_t Size;
    vm_region_submap_short_info_data_64_t Info;
    mach_msg_type_number_t Count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    natural_t Depth = 0;
    if (mach_vm_region_recurse(mach_task_self(), &Addr, &Size, &Depth, (vm_region_recurse_info_t)&Info, &Count) != KERN_SUCCESS) {
      break;
    }
    if (Info.user_tag == VM_MEMORY_STACK && Info.protection == 0 && Addr + Size <= Here) {
      Best = Addr + Size / 2;
    }
    Addr += Size;
  }
  return Best;
}

/* A sent SIGBUS that merged with a fault the kernel resolved while the TRANSLATOR read the
 * guest's code used to fail that read: the run stopped with a fetch fault at code that is
 * there, and the translation made from the failed read stayed until the code was invalidated
 * (1 run of 30 to 60 of nested-sigbus-many-pages while other tests kept the machine's memory
 * busy). The read is run again now (guarded-read-*). Returns 1 for such a stop, after
 * invalidating the code so that the test can go on and count it: there must be none. */
static int FetchFaultByMergedBus(fexmac_context* Context, const fexmac_stop* Stop, const uint8_t* Code) {
  if (Stop->reason != FEXMAC_STOP_GUEST_FAULT || Stop->access != FEXMAC_ACCESS_EXECUTE || Stop->fault_address < (uint64_t)(uintptr_t)Code ||
      Stop->fault_address >= (uint64_t)(uintptr_t)Code + 0x10000) {
    return 0;
  }
  fexmac_invalidate(Context, (uint64_t)(uintptr_t)Code, 0x10000);
  return 1;
}

static int LibraryInstalled(int Signal, const struct sigaction* Library) {
  struct sigaction Now;
  sigaction(Signal, NULL, &Now);
  return (Now.sa_flags & SA_SIGINFO) && Now.sa_sigaction == Library->sa_sigaction;
}

/* ======== signals that coincide with real faults ======== */

enum { F_UNMAPPED, F_NULL, F_NONE, F_STACK_TAGGED, F_SHARED_WRITE, F_STACK_GUARD };
enum { A_EXACT, A_COALESCED };

/* What the library did with every delivery of the signal being sent that it did NOT hand to
 * the embedder's handler (it took it for one of its faults, or did nothing with it): kept so
 * that a signal that never arrives can be named (third review, (c)). */
static int KeptSignal;
static fexmac_testing_delivery Kept_[64];
static atomic_int KeptCount;
static void KeepDelivery(const fexmac_testing_delivery* D) {
  if (D->signal != KeptSignal || D->outcome == FEXMAC_TESTING_DELIVERY_HANDED_ON || D->outcome == FEXMAC_TESTING_DELIVERY_DEFERRED) {
    return;
  }
  const int At = atomic_fetch_add(&KeptCount, 1);
  if (At < 64) {
    Kept_[At] = *D;
  }
}
static void PrintKept(const uint8_t* Code) {
  const int Count = atomic_load(&KeptCount);
  for (int i = 0; i < Count && i < 64; ++i) {
    const fexmac_testing_delivery* D = &Kept_[i];
    Dl_info Where;
    memset(&Where, 0, sizeof Where);
    dladdr((void*)(uintptr_t)D->pc, &Where);
    printf("  kept by the library: signal %d%s, pc 0x%llx (%s%s), fault address 0x%llx, ESR 0x%x, decision %s%s, outcome %s\n", D->signal,
           D->nested ? " inside its handling" : "", (unsigned long long)D->pc, Where.dli_sname ? Where.dli_sname : "no symbol",
           D->pc >= (uint64_t)(uintptr_t)Code && D->pc < (uint64_t)(uintptr_t)Code + 0x10000 ? ", guest memory" : "", (unsigned long long)D->far, D->esr,
           D->decision & 4 ? "run again" : D->decision & 1 ? "sent" : "fault", D->decision & 2 ? " (inferred)" : "",
           D->outcome == FEXMAC_TESTING_DELIVERY_HANDLED ? "handled as the library's fault" :
           D->outcome == FEXMAC_TESTING_DELIVERY_RUN_AGAIN ? "nothing done (run again)" :
           D->outcome == FEXMAC_TESTING_DELIVERY_DROPPED ? "dropped" : "default action");
  }
}

static atomic_int CoGot[NSIG];
static atomic_int CoCoincided;
static uint64_t CoTarget;
static void CoHandler(int Signal, siginfo_t* Info, void* Context) {
  const ucontext_t* U = Context;
  (void)Info;
  if (U->uc_mcontext->__es.__far == CoTarget && (U->uc_mcontext->__es.__esr >> 26) == 0x24) {
    atomic_fetch_add(&CoCoincided, 1); /* delivered with the real fault's syndrome and address */
  }
  atomic_fetch_add(&CoGot[Signal], 1);
}
struct CoSender {
  pthread_t Target;
  int Signal, Count, Wait;
  atomic_int Sent, Lost, Done;
};
static void* CoSend(void* Arg) {
  struct CoSender* S = Arg;
  struct timespec T = {0, 20000};
  nanosleep(&T, NULL);
  for (int i = 0; i < S->Count; ++i) {
    const int Before = atomic_load(&CoGot[SIGSEGV]) + atomic_load(&CoGot[SIGBUS]) + atomic_load(&CoGot[SIGINT]);
    pthread_kill(S->Target, S->Signal);
    atomic_fetch_add(&S->Sent, 1);
    if (!S->Wait) { /* nothing counts deliveries: a fixed pace */
      nanosleep(&T, NULL);
      continue;
    }
    const uint64_t Start = ShNowNs();
    while (atomic_load(&CoGot[SIGSEGV]) + atomic_load(&CoGot[SIGBUS]) + atomic_load(&CoGot[SIGINT]) == Before) {
      if (ShNowNs() - Start > 1000000000ull) {
        atomic_fetch_add(&S->Lost, 1);
        break;
      }
      nanosleep(&T, NULL);
    }
  }
  atomic_store(&S->Done, 1);
  return NULL;
}

static void Coincide(const char* Name, int Fault, int Sent, int Ignored, int Accounting) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  if (Ignored) {
    A.sa_handler = SIG_IGN;
  } else {
    A.sa_sigaction = CoHandler;
    A.sa_flags = SA_SIGINFO | SA_NODEFER;
  }
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  if (Sent == SIGINT) {
    A.sa_handler = NULL;
    A.sa_sigaction = CoHandler;
    A.sa_flags = SA_SIGINFO;
    sigaction(SIGINT, &A, NULL);
  }
  fexmac_install_fault_handlers();
  struct sigaction Library;
  sigaction(SIGSEGV, NULL, &Library);
  KeptSignal = Sent;
  if (Sent != SIGINT && !Ignored) {
    fexmac_testing_set_delivery_hook(KeepDelivery);
  }

  const int Write = Fault == F_SHARED_WRITE;
  uint8_t* Reservation = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint64_t Target = 0;
  switch (Fault) {
  case F_UNMAPPED:
    Target = (uint64_t)(uintptr_t)Reservation + ((size_t)1 << 29);
    munmap((void*)(uintptr_t)Target, 0x4000);
    Target += 8;
    break;
  case F_NULL: Target = 0; break;
  case F_NONE: Target = (uint64_t)(uintptr_t)mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) + 16; break;
  case F_STACK_TAGGED:
    /* As an embedder's guest stack would be: tagged as stack, its guard page inaccessible. */
    Target = (uint64_t)(uintptr_t)mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, VM_MAKE_TAG(VM_MEMORY_STACK), 0) + 16;
    break;
  case F_SHARED_WRITE: Target = FindSharedHole(); break;
  case F_STACK_GUARD: Target = FindMainStackGuard(); break;
  }
  Check(Fault == F_NULL || Target != 0, "%s: found the address to fault at", Name);
  CoTarget = Target;

  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Load[] = {0x8B, 0x02, 0xF4};  /* mov eax, [rdx]; hlt */
  const uint8_t Store[] = {0x89, 0x02, 0xF4}; /* mov [rdx], eax; hlt */
  memcpy(Code, Write ? Store : Load, 3);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));

  struct CoSender Sender;
  memset(&Sender, 0, sizeof Sender);
  Sender.Target = pthread_self();
  Sender.Signal = Sent;
  Sender.Wait = !Ignored;
  Sender.Count = getenv("FEXMAC_STORM_SIGNALS") ? atoi(getenv("FEXMAC_STORM_SIGNALS")) : Ignored ? 20000 : Accounting == A_COALESCED ? 100 : 2000; /* each coalesced one costs the 1 s wait */
  pthread_t T;
  pthread_create(&T, NULL, CoSend, &Sender);
  uint64_t Runs = 0, Right = 0, Other = 0, FetchFaults = 0;
  int Printed = 0;
  while (!atomic_load(&Sender.Done)) {
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RDX] = Target;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    ++Runs;
    if (Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14 && Stop.fault_address == Target &&
        Stop.access == (Write ? FEXMAC_ACCESS_WRITE : FEXMAC_ACCESS_READ)) {
      ++Right;
    } else if (Sent == SIGBUS && FetchFaultByMergedBus(Context, &Stop, Code)) {
      ++FetchFaults; /* the stated limit; that SIGBUS is lost */
    } else {
      ++Other;
      if (++Printed <= 3) {
        printf("  run %llu: reason %d trap %u address 0x%llx access %u instead of the guest's fault at 0x%llx\n", (unsigned long long)Runs, Stop.reason,
               Stop.trap_number, (unsigned long long)Stop.fault_address, Stop.access, (unsigned long long)Target);
      }
    }
  }
  pthread_join(T, NULL);
  const int Segv = atomic_load(&CoGot[SIGSEGV]), Bus = atomic_load(&CoGot[SIGBUS]), Int = atomic_load(&CoGot[SIGINT]);
  printf("  %s: %llu runs, %llu the guest's fault at 0x%llx, %llu other, %llu fetch faults from a SIGBUS merged with the translator's read of the code\n",
         Name, (unsigned long long)Runs, (unsigned long long)Right, (unsigned long long)Target, (unsigned long long)Other, (unsigned long long)FetchFaults);
  printf("  %d %s sent; the embedder's handler got SIGSEGV %d, SIGBUS %d, SIGINT %d (%d of them carrying the fault's address); %d not seen within 1 s\n",
         atomic_load(&Sender.Sent), Sent == SIGSEGV ? "SIGSEGV" : Sent == SIGBUS ? "SIGBUS" : "SIGINT", Segv, Bus, Int, atomic_load(&CoCoincided),
         atomic_load(&Sender.Lost));
  fexmac_testing_set_delivery_hook(NULL);
  /* With a real SIGBUS fault the library keeps that fault's own SIGBUS: nothing to name. */
  const int RealIsSent = (Fault == F_NONE || Fault == F_STACK_TAGGED) ? SIGBUS : SIGSEGV;
  if (!Ignored && Sent != SIGINT && Sent != RealIsSent && atomic_load(&KeptCount) > 0) {
    printf("  %d of the sent signals were not handed on:\n", atomic_load(&KeptCount));
    PrintKept(Code);
  }
  Check(Runs > 0 && Other == 0 && FetchFaults == 0, "%s: every run ended with the guest's fault at its address, with the right access", Name);
  Check(LibraryInstalled(SIGSEGV, &Library) && LibraryInstalled(SIGBUS, &Library), "%s: the library's handlers are still installed", Name);
  if (!Ignored) {
    const int Own = Sent == SIGSEGV ? Segv : Sent == SIGBUS ? Bus : Int;
    if (Accounting == A_EXACT && Sent == SIGBUS) {
      /* A sent SIGBUS that merges with a fault the kernel resolves while the library runs
       * the guest is taken for that fault if the library handles such faults there: the
       * stated limit. Seen 1 in 2,000 in 3 runs of about 100 under load; allowed 1 in 200.
       * Whatever the library kept is printed above with its pc, address and decision, so
       * that the limit can be told from a loss. Everything that coincides with the REAL
       * fault must arrive. */
      const int Lost = atomic_load(&Sender.Lost);
      Check(Own + Lost == Sender.Count && Segv + Bus + Int == Own && Lost <= Sender.Count / 200,
            "%s: every sent SIGBUS reached the embedder's handler as SIGBUS, and nothing else did (%d lost to merges with resolved faults)", Name, Lost);
    } else if (Accounting == A_EXACT) {
      Check(Own == Sender.Count && Segv + Bus + Int == Sender.Count && atomic_load(&Sender.Lost) == 0,
            "%s: every sent signal reached the embedder's handler under its own number, and nothing else did", Name);
    } else {
      /* Sent and real are the same signal: the kernel keeps one pending bit, one delivery. */
      Check(Own + atomic_load(&Sender.Lost) == Sender.Count && Segv + Bus + Int == Own,
            "%s: every sent signal reached the handler or was coalesced with the real one by the kernel", Name);
    }
    if (Accounting != A_COALESCED) {
      Check(atomic_load(&CoCoincided) > 0, "%s: some sent signals did coincide with the real fault (otherwise this run shows nothing)", Name);
    }
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

static void TestCoBusUnmapped(void) { Coincide("co-bus-on-unmapped", F_UNMAPPED, SIGBUS, 0, A_EXACT); }
static void TestCoBusUnmappedIgnored(void) { Coincide("co-bus-on-unmapped-ignored", F_UNMAPPED, SIGBUS, 1, A_EXACT); }
static void TestCoBusNull(void) { Coincide("co-bus-on-null", F_NULL, SIGBUS, 0, A_EXACT); }
static void TestCoBusNullIgnored(void) { Coincide("co-bus-on-null-ignored", F_NULL, SIGBUS, 1, A_EXACT); }
static void TestCoBusSharedWrite(void) { Coincide("co-bus-on-shared-write", F_SHARED_WRITE, SIGBUS, 0, A_EXACT); }
static void TestCoBusStackGuard(void) { Coincide("co-bus-on-stack-guard", F_STACK_GUARD, SIGBUS, 0, A_EXACT); }
static void TestCoSegvNone(void) { Coincide("co-segv-on-none", F_NONE, SIGSEGV, 0, A_EXACT); }
static void TestCoSegvStackTagged(void) { Coincide("co-segv-on-stack-tagged", F_STACK_TAGGED, SIGSEGV, 0, A_EXACT); }
static void TestCoSegvStackTaggedIgnored(void) { Coincide("co-segv-on-stack-tagged-ignored", F_STACK_TAGGED, SIGSEGV, 1, A_EXACT); }
static void TestCoSegvSharedWrite(void) { Coincide("co-segv-on-shared-write", F_SHARED_WRITE, SIGSEGV, 0, A_COALESCED); }
static void TestCoSegvSharedWriteIgnored(void) { Coincide("co-segv-on-shared-write-ignored", F_SHARED_WRITE, SIGSEGV, 1, A_EXACT); }
static void TestCoIntUnmapped(void) { Coincide("co-int-on-unmapped", F_UNMAPPED, SIGINT, 0, A_EXACT); }
static void TestCoIntNone(void) { Coincide("co-int-on-none", F_NONE, SIGINT, 0, A_EXACT); }
static void TestCoIntUnmappedIgnored(void) { Coincide("co-int-on-unmapped-ignored", F_UNMAPPED, SIGINT, 1, A_EXACT); }

/* ======== re-review 1: the shared region's unused space ======== */

static atomic_int RrDelivered;
static void RrCount(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal;
  (void)Info;
  (void)Context;
  atomic_fetch_add(&RrDelivered, 1);
}
static void SharedAccess(int WithHandler, int Write, const char* Name) {
  if (WithHandler) {
    struct sigaction A;
    memset(&A, 0, sizeof A);
    A.sa_sigaction = RrCount;
    A.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &A, NULL);
    sigaction(SIGBUS, &A, NULL);
  }
  fexmac_install_fault_handlers();
  const uint64_t Target = FindSharedHole();
  printf("  target 0x%llx (%s)\n", (unsigned long long)Target, Write ? "write" : "read");
  Check(Target != 0, "%s: found a target", Name);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Store[] = {0x89, 0x03, 0xF4}; /* mov [rbx], eax; hlt */
  const uint8_t Load[] = {0x8B, 0x03, 0xF4};  /* mov eax, [rbx]; hlt */
  memcpy(Code, Write ? Store : Load, 3);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = Target;
  SetState(Thread, &S);
  fexmac_stop Stop = Run(Thread);
  printf("  stop reason %d trap %u address 0x%llx access %u; embedder handler called %d times\n", Stop.reason, Stop.trap_number,
         (unsigned long long)Stop.fault_address, Stop.access, atomic_load(&RrDelivered));
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14 && Stop.fault_address == Target &&
          Stop.access == (Write ? FEXMAC_ACCESS_WRITE : FEXMAC_ACCESS_READ),
        "%s: the guest's access is reported as its page fault", Name);
  Check(atomic_load(&RrDelivered) == 0, "%s: the embedder's handler is not called", Name);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestSharedWriteHandler(void) { SharedAccess(1, 1, "rr-shared-region-write-handler"); }
static void TestSharedWriteNoHandler(void) { SharedAccess(0, 1, "rr-shared-region-write-nohandler"); }
static void TestSharedRead(void) { SharedAccess(1, 0, "rr-shared-region-read"); }

/* ======== re-review 1: way 2 with a siginfo the handler keeps and refills ======== */

/* On an alternate signal stack, so the context pointer repeats. First a sent SIGSEGV, then a
 * real guest page fault: fexmac_handle_fault must claim the second whatever the first left in
 * the kept siginfo. Then the same real fault again, through the same kept siginfo. */
static siginfo_t Kept;
static atomic_int Way2Claimed, Way2Calls, Way2Sending;
static int ZeroEach;
static void Way2Handler(int Signal, siginfo_t* Info, void* Context) {
  if (ZeroEach) {
    memset(&Kept, 0, sizeof Kept);
  }
  Kept.si_signo = Info->si_signo;
  Kept.si_code = Info->si_code;
  Kept.si_addr = Info->si_addr;
  Kept.si_errno = Info->si_errno;
  atomic_fetch_add(&Way2Calls, 1);
  if (fexmac_handle_fault(Signal, &Kept, Context)) {
    atomic_fetch_add(&Way2Claimed, 1);
    return;
  }
  if (atomic_load(&Way2Sending)) {
    return; /* the sent one */
  }
  printf("  real fault not claimed by the library (si_code %d, address %p): ending\n", Info->si_code, Info->si_addr);
  fflush(stdout);
  _exit(3);
}
static void Way2(int Zero) {
  static char Alt[1 << 16];
  stack_t SS = {.ss_sp = Alt, .ss_size = sizeof Alt};
  sigaltstack(&SS, NULL);
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = Way2Handler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  ZeroEach = Zero;
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Load[] = {0x8B, 0x03, 0xF4};
  memcpy(Code, Load, 3);
  uint8_t* Res = mmap(NULL, (size_t)1 << 24, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* Hole = Res + ((size_t)1 << 23);
  munmap(Hole, 0x4000);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  atomic_store(&Way2Sending, 1);
  pthread_kill(pthread_self(), SIGSEGV); /* sent: decided, and recorded in Kept */
  atomic_store(&Way2Sending, 0);
  for (int Round = 0; Round < 3; ++Round) {
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RBX] = (uint64_t)(uintptr_t)Hole + 8;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    printf("  handler calls %d, claimed %d; stop reason %d trap %u address 0x%llx\n", atomic_load(&Way2Calls), atomic_load(&Way2Claimed), Stop.reason,
           Stop.trap_number, (unsigned long long)Stop.fault_address);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.fault_address == (uint64_t)(uintptr_t)Hole + 8, "way 2: the real guest fault is the guest's page fault");
    if (Round == 1) {
      atomic_store(&Way2Sending, 1);
      pthread_kill(pthread_self(), SIGSEGV);
      atomic_store(&Way2Sending, 0);
    }
  }
  Check(atomic_load(&Way2Claimed) == 3 && atomic_load(&Way2Calls) == 5, "way 2: three real faults claimed, two sent signals not");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestWay2Kept(void) { Way2(0); }
static void TestWay2Control(void) { Way2(1); }

/* The same handler, and two deliveries that are IDENTICAL in everything a record could be
 * tied to (signal, si_code, si_addr, syndrome, fault address, pc, the context's address and
 * the kept siginfo's): a guest load from an unmapped address, twice. The first time the
 * handler maps the address before it calls fexmac_handle_fault, which therefore takes the
 * signal for sent (the access is allowed) and says so in the kept siginfo; the load then
 * succeeds. The address is unmapped again and the load repeated: a real fault, which must
 * be claimed. Only deciding afresh on every call can get this right. */
static uint64_t RepeatTarget;
static atomic_int RepeatMapFirst, RepeatClaimed, RepeatNotClaimed;
static void RepeatHandler(int Signal, siginfo_t* Info, void* Context) {
  Kept.si_signo = Info->si_signo;
  Kept.si_code = Info->si_code;
  Kept.si_addr = Info->si_addr;
  Kept.si_errno = Info->si_errno;
  if (atomic_load(&RepeatMapFirst)) {
    mmap((void*)(uintptr_t)(RepeatTarget & ~0x3FFFull), 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  }
  if (fexmac_handle_fault(Signal, &Kept, Context)) {
    atomic_fetch_add(&RepeatClaimed, 1);
    return;
  }
  if (atomic_fetch_add(&RepeatNotClaimed, 1) > 4) {
    _exit(4); /* a real fault that is never claimed would run again for ever */
  }
}
static void TestWay2IdenticalRepeat(void) {
  static char Alt[1 << 16];
  stack_t SS = {.ss_sp = Alt, .ss_size = sizeof Alt};
  sigaltstack(&SS, NULL);
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = RepeatHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Load[] = {0x8B, 0x03, 0xF4};
  memcpy(Code, Load, 3);
  uint8_t* Res = mmap(NULL, (size_t)1 << 24, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* Hole = Res + ((size_t)1 << 23);
  munmap(Hole, 0x4000);
  RepeatTarget = (uint64_t)(uintptr_t)Hole + 8;
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  for (int Round = 0; Round < 2; ++Round) {
    atomic_store(&RepeatMapFirst, Round == 0);
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RBX] = RepeatTarget;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    printf("  round %d: stop reason %d trap %u address 0x%llx; claimed %d, not claimed %d\n", Round, Stop.reason, Stop.trap_number,
           (unsigned long long)Stop.fault_address, atomic_load(&RepeatClaimed), atomic_load(&RepeatNotClaimed));
    if (Round == 0) {
      Check(Stop.reason == FEXMAC_STOP_HALT && atomic_load(&RepeatNotClaimed) == 1 && atomic_load(&RepeatClaimed) == 0,
            "the fault whose address the handler mapped first is taken for sent, and the load succeeds");
      munmap(Hole, 0x4000);
    } else {
      Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.fault_address == RepeatTarget && atomic_load(&RepeatClaimed) == 1 &&
              atomic_load(&RepeatNotClaimed) == 1,
            "the identical real fault afterwards is claimed as the guest's page fault");
    }
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ======== nested arrivals: many in one handling, and a persistent one ======== */

/* For the faults that never go away: Shared[0] is 1 + the number of times the library let the
 * faulting instruction run again before it took the fault for what it is. The driver checks
 * it after the process ended: it must be 1 (not once). */
static atomic_int LooksBeforeGivingUp;
static void NoteLook(int RunsAgain) {
  Shared[0] = (uint32_t)(1 + atomic_fetch_add(&LooksBeforeGivingUp, RunsAgain) + RunsAgain);
}

static atomic_int NestedDeferred[NSIG], NestedRefused[NSIG];
static atomic_int NestedInHandling, NestedMaxInHandling;
static void NestedHook(int Signal, int Deferred) {
  atomic_fetch_add(Deferred ? &NestedDeferred[Signal] : &NestedRefused[Signal], 1);
  if (Deferred) {
    const int Now = atomic_fetch_add(&NestedInHandling, 1) + 1;
    if (Now > atomic_load(&NestedMaxInHandling)) {
      atomic_store(&NestedMaxInHandling, Now);
    }
  }
  NoteLook(Deferred);
}

static atomic_int CapDelivered[NSIG];
static void CapHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Info;
  (void)Context;
  atomic_fetch_add(&CapDelivered[Signal], 1);
}
static int CapPages = 256;
static void TouchHook(void* Address) {
  (void)Address;
  atomic_store(&NestedInHandling, 0);
  uint8_t* P = mmap(NULL, (size_t)CapPages * 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (int i = 0; i < CapPages; ++i) {
    P[(size_t)i * 0x4000] = 1; /* first touches inside the library's handling */
  }
  munmap(P, (size_t)CapPages * 0x4000);
}
static atomic_int CapDone, CapSent;
static pthread_t CapTarget;
static int CapSignal;
static void* CapSender(void* Arg) {
  (void)Arg;
  struct timespec T = {0, 2000};
  while (!atomic_load(&CapDone)) {
    pthread_kill(CapTarget, CapSignal);
    atomic_fetch_add(&CapSent, 1);
    nanosleep(&T, NULL);
  }
  return NULL;
}
/* More than 16 sent signals merged with first touches inside ONE handling of a real guest
 * fault (re-review 2's rv-nested-cap, and the same with SIGBUS): each is deferred and raised
 * again afterwards; none may be taken for a fault of the handler. */
static void ManyInOneHandling(const char* Name, int Signal) {
  if (getenv("RV_CAP_PAGES")) {
    CapPages = atoi(getenv("RV_CAP_PAGES"));
  }
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = CapHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  fexmac_install_fault_handlers();
  struct sigaction Library;
  sigaction(SIGSEGV, NULL, &Library);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Load[] = {0x8B, 0x02, 0xF4};
  memcpy(Code, Load, sizeof Load);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  /* Below 4 GB nothing is ever mapped (page zero), so the real fault's address cannot be
   * taken by one of the hook's own mappings, as a hole in a reservation can (seen: every
   * run then halted instead of faulting). */
  uint8_t* Target = (uint8_t*)(uintptr_t)0x100000;
  fexmac_testing_set_fault_hook(TouchHook);
  fexmac_testing_set_nested_hook(NestedHook);
  CapTarget = pthread_self();
  CapSignal = Signal;
  pthread_t T;
  pthread_create(&T, NULL, CapSender, NULL);
  const int MaxRuns = getenv("RV_CAP_RUNS") ? atoi(getenv("RV_CAP_RUNS")) : 3000;
  int Runs = 0, Faults = 0, Printed = 0, FetchFaults = 0;
  /* Until one handling has deferred more than 16 (and at least 300 runs). */
  while (Runs < MaxRuns && (Runs < 300 || atomic_load(&NestedMaxInHandling) <= 16)) {
    fexmac_x86_state S = GetState(Thread);
    S.rip = (uint64_t)(uintptr_t)Code;
    S.gpr[RDX] = (uint64_t)(uintptr_t)Target + 8;
    SetState(Thread, &S);
    fexmac_stop Stop = Run(Thread);
    ++Runs;
    if (Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.fault_address == (uint64_t)(uintptr_t)Target + 8) {
      ++Faults;
    } else if (Signal == SIGBUS && FetchFaultByMergedBus(Context, &Stop, Code)) {
      ++FetchFaults; /* the stated limit */
      --Runs;
    } else if (++Printed <= 3) {
      printf("  run %d: reason %d trap %u address 0x%llx access %u rip 0x%llx (code at %p)\n", Runs, Stop.reason, Stop.trap_number,
             (unsigned long long)Stop.fault_address, Stop.access, (unsigned long long)GetState(Thread).rip, (void*)Code);
    }
  }
  atomic_store(&CapDone, 1);
  pthread_join(T, NULL);
  fexmac_testing_set_fault_hook(NULL);
  fexmac_testing_set_nested_hook(NULL);
  usleep(100000);
  printf("  %d runs (%d pages first-touched inside each handling), %d guest faults; %d sent; inside the handling: %d deferred, %d taken for a fault "
         "of the handler, at most %d deferred in one handling; delivered to the embedder: SIGSEGV %d, SIGBUS %d\n",
         Runs, CapPages, Faults, atomic_load(&CapSent), atomic_load(&NestedDeferred[Signal]), atomic_load(&NestedRefused[SIGSEGV]) + atomic_load(&NestedRefused[SIGBUS]),
         atomic_load(&NestedMaxInHandling), atomic_load(&CapDelivered[SIGSEGV]), atomic_load(&CapDelivered[SIGBUS]));
  if (FetchFaults) {
    printf("  %d runs stopped with a fetch fault from a SIGBUS merged with the translator's read of the code (the stated limit)\n", FetchFaults);
  }
  Check(Faults == Runs && FetchFaults == 0, "%s: every real fault reported", Name);
  Check(LibraryInstalled(SIGSEGV, &Library) && LibraryInstalled(SIGBUS, &Library), "%s: the library's handlers are still installed", Name);
  Check(atomic_load(&NestedRefused[SIGSEGV]) + atomic_load(&NestedRefused[SIGBUS]) == 0, "%s: no arrival was taken for a fault of the handler", Name);
  Check(atomic_load(&NestedMaxInHandling) > 16, "%s: one handling did defer more than 16 (otherwise this run shows nothing)", Name);
  Check(atomic_load(&CapDelivered[Signal]) >= atomic_load(&NestedDeferred[Signal]), "%s: every deferred signal was raised again and delivered", Name);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}
static void TestNestedCap(void) { ManyInOneHandling("rv-nested-cap", SIGSEGV); }
static void TestNestedBusMany(void) { ManyInOneHandling("nested-sigbus-many-pages", SIGBUS); }

/* A fault inside the handling that never goes away although the protection allows the access:
 * a read past the end of a file. The kernel cannot read the byte either, so it is not taken
 * for resolved even once: a fault of the handler, the default action is restored and the
 * process ends by SIGBUS (the driver checks the signal, the message, and that the instruction
 * was not run again). */
static volatile uint8_t* PastEnd;
static volatile uint8_t PastSink;
static void PastEndHook(void* Address) {
  (void)Address;
  PastSink = *PastEnd;
}
static void TestNestedBusPersistent(void) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = CapHandler;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  fexmac_install_fault_handlers();
  char Dir[512], Path[600];
  MakeTestTempDir(Dir, sizeof Dir, "past-end");
  snprintf(Path, sizeof Path, "%s/file", Dir);
  const int Fd = open(Path, O_RDWR | O_CREAT, 0600);
  ftruncate(Fd, 0x8000);
  uint8_t* Map = mmap(NULL, 0x8000, PROT_READ, MAP_SHARED, Fd, 0);
  ftruncate(Fd, 0);
  PastEnd = Map + 0x4000;
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Load[] = {0x8B, 0x02, 0xF4};
  memcpy(Code, Load, sizeof Load);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  uint8_t* Target = (uint8_t*)(uintptr_t)0x100000; /* page zero: never mapped */
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RDX] = (uint64_t)(uintptr_t)Target + 8;
  SetState(Thread, &S);
  fexmac_testing_set_nested_hook(NestedHook);
  fexmac_testing_set_fault_hook(PastEndHook);
  Run(Thread);
  /* Not reached. */
  Shared[0] = 0xDEAD;
  printf("  the run returned although the handling read past the end of a file\n");
  Check(0, "nested-sigbus-persistent: the process ends");
}

/* ======== a SIGBUS nobody claims, with SIGBUS ignored ======== */

/* Host code (no guest runs) touches fresh pages while SIGBUS is sent to it, with SIGBUS
 * ignored before the library was installed. A sent SIGBUS that merges with a first touch is
 * taken for a fault (it is not examined), claimed by nobody, and the access is allowed: it
 * must be dropped. Restoring the default action for it ended the process at the next SIGBUS. */
static uint8_t* HostRegion;
static size_t HostRegionSize;
static atomic_int HostMerged;
static void HostDecided(void* Address) {
  const uint8_t* A = Address;
  if (A >= HostRegion && A < HostRegion + HostRegionSize) {
    atomic_fetch_add(&HostMerged, 1);
  }
}
static atomic_int HostDone;
static pthread_t HostTarget;
static void* HostSender(void* Arg) {
  (void)Arg;
  struct timespec T = {0, 2000};
  while (!atomic_load(&HostDone)) {
    pthread_kill(HostTarget, SIGBUS);
    nanosleep(&T, NULL);
  }
  return NULL;
}
static void TestHostTouchesBusIgnored(void) {
  signal(SIGBUS, SIG_IGN);
  signal(SIGSEGV, SIG_IGN);
  fexmac_install_fault_handlers();
  struct sigaction Library;
  sigaction(SIGBUS, NULL, &Library);
  fexmac_testing_set_decided_hook(HostDecided);
  HostTarget = pthread_self();
  pthread_t T;
  pthread_create(&T, NULL, HostSender, NULL);
  HostRegionSize = (size_t)256 << 20;
  uint64_t Touched = 0;
  for (int Round = 0; Round < 40 && (Round < 4 || atomic_load(&HostMerged) < 100); ++Round) {
    HostRegion = mmap(NULL, HostRegionSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (size_t At = 0; At < HostRegionSize; At += 0x4000) {
      ((volatile uint8_t*)HostRegion)[At] = 1;
      ++Touched;
    }
    munmap(HostRegion, HostRegionSize);
  }
  atomic_store(&HostDone, 1);
  pthread_join(T, NULL);
  fexmac_testing_set_decided_hook(NULL);
  printf("  %llu first touches in host code; %d SIGBUS arrived carrying one's address; library's SIGBUS handler still installed: %s\n",
         (unsigned long long)Touched, atomic_load(&HostMerged), LibraryInstalled(SIGBUS, &Library) ? "yes" : "NO");
  Check(atomic_load(&HostMerged) > 0, "some sent SIGBUS did merge with a first touch (otherwise this run shows nothing)");
  Check(LibraryInstalled(SIGBUS, &Library), "the library's SIGBUS handler is still installed (the default action was not restored)");
}

/* The other side: a fault in host code that never goes away although its access is allowed
 * (a read past the end of a file), with SIGBUS ignored. The kernel cannot read the byte
 * either: the default action is restored at the first look and the process ends by SIGBUS
 * (Shared[0] counts the looks: 1). It must neither hang nor live nor spin first. */
static atomic_int PastLooks;
static void PastDecided(void* Address) {
  (void)Address;
  Shared[0] = (uint32_t)(atomic_fetch_add(&PastLooks, 1) + 1);
}
static void TestHostPastEndBusIgnored(void) {
  signal(SIGBUS, SIG_IGN);
  fexmac_install_fault_handlers();
  char Dir[512], Path[600];
  MakeTestTempDir(Dir, sizeof Dir, "past-end-host");
  snprintf(Path, sizeof Path, "%s/file", Dir);
  const int Fd = open(Path, O_RDWR | O_CREAT, 0600);
  ftruncate(Fd, 0x8000);
  volatile uint8_t* Map = mmap(NULL, 0x8000, PROT_READ, MAP_SHARED, Fd, 0);
  ftruncate(Fd, 0);
  fexmac_testing_set_decided_hook(PastDecided);
  const uint8_t Value = Map[0x4000];
  Shared[0] = 0xDEAD;
  printf("  the read past the end of the file returned %u\n", Value);
  Check(0, "host-past-end-sigbus-ignored: the process ends");
}

/* And a fault in host code whose access the mapping refuses (a PROT_NONE page), with SIGBUS
 * ignored: a fault nobody handles, as ever. The default action is restored at the first
 * look and the process ends by SIGBUS (1 look: Shared[0] stays 1). */
static void TestHostNoneBusIgnored(void) {
  signal(SIGBUS, SIG_IGN);
  fexmac_install_fault_handlers();
  volatile uint8_t* None = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  fexmac_testing_set_decided_hook(PastDecided);
  const uint8_t Value = None[8];
  Shared[0] = 0xDEAD;
  printf("  the read of the inaccessible page returned %u\n", Value);
  Check(0, "host-none-sigbus-ignored: the process ends");
}

/* The same for a write to a page that can only be read: the kernel can read the byte, so
 * only the mapping's refusal of the write says that the access does not work. */
static void TestHostReadOnlyWriteBusIgnored(void) {
  signal(SIGBUS, SIG_IGN);
  fexmac_install_fault_handlers();
  volatile uint8_t* Page = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  Page[0] = 1;
  mprotect((void*)Page, 0x4000, PROT_READ);
  fexmac_testing_set_decided_hook(PastDecided);
  Page[8] = 2;
  Shared[0] = 0xDEAD;
  printf("  the write to the read-only page went through\n");
  Check(0, "host-readonly-write-sigbus-ignored: the process ends");
}

/* A write to MAP_JIT memory while the thread's write protection is on (an embedder's own JIT
 * bug), with SIGBUS ignored: the entry says rwx, so the access looks allowed, but it never
 * works. The process ends by SIGBUS at the first look (third review, D-C: a second of spinning
 * came first). */
static void TestHostJitWriteBusIgnored(void) {
  signal(SIGBUS, SIG_IGN);
  fexmac_install_fault_handlers();
  volatile uint8_t* Jit = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
  Check(Jit != MAP_FAILED, "a MAP_JIT page");
  pthread_jit_write_protect_np(0);
  Jit[0] = 1;
  pthread_jit_write_protect_np(1);
  fexmac_testing_set_decided_hook(PastDecided);
  Jit[8] = 2;
  Shared[0] = 0xDEAD;
  printf("  the write to write-protected MAP_JIT memory went through\n");
  Check(0, "host-jit-write-sigbus-ignored: the process ends");
}

/* Third review, G1 (reviewer 1's rr-gone-row-ignored): SIGBUS ignored, a host thread touching
 * ONE page afresh again and again (the same pc and address every time), SIGBUS sent every
 * 5 ms, 600 times. Each one that merges with a touch is a SIGBUS nobody claims whose access
 * works: dropped. Counting such arrivals, however spaced, restored the default action and the
 * next SIGBUS ended the process (13 of 14 runs). The dense form sends every 50 us or so, about
 * 18,000 a second for two seconds. (Not without any pause: a million a second arrive faster
 * than a handler installed with SA_NODEFER can return, the handler calls nest until the stack
 * is used up and the kernel ends the process with SIGILL. That is so for any such handler,
 * with no library: probes/flood.c, and it happened to this test in 5 of 20 runs while three
 * other test series ran.) */
static atomic_int GoneStop, GoneSent;
static pthread_t GoneTarget;
static int GoneDense;
static void* GoneSender(void* Arg) {
  (void)Arg;
  if (GoneDense) {
    const uint64_t Start = ShNowNs();
    while (ShNowNs() - Start < 2000000000ull) {
      pthread_kill(GoneTarget, SIGBUS);
      atomic_fetch_add(&GoneSent, 1);
      usleep(50);
    }
  } else {
    for (int i = 0; i < 600; ++i) {
      pthread_kill(GoneTarget, SIGBUS);
      atomic_fetch_add(&GoneSent, 1);
      usleep(5000);
    }
  }
  atomic_store(&GoneStop, 1);
  return NULL;
}
static uint8_t* GonePage;
static atomic_int GoneMerged;
static void GoneDecided(void* Address) {
  if ((uint8_t*)Address >= GonePage && (uint8_t*)Address < GonePage + 0x4000) {
    atomic_fetch_add(&GoneMerged, 1);
  }
}
static void GoneRow(int Dense, const char* Name) {
  GoneDense = Dense;
  signal(SIGBUS, SIG_IGN);
  fexmac_install_fault_handlers();
  struct sigaction Library;
  sigaction(SIGBUS, NULL, &Library);
  GonePage = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  fexmac_testing_set_decided_hook(GoneDecided);
  GoneTarget = pthread_self();
  pthread_t T;
  pthread_create(&T, NULL, GoneSender, NULL);
  uint64_t Touches = 0;
  while (!atomic_load(&GoneStop)) {
    mmap(GonePage, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    *(volatile uint32_t*)(GonePage + 64) = 7; /* a first touch, same pc and address every time */
    ++Touches;
  }
  pthread_join(T, NULL);
  fexmac_testing_set_decided_hook(NULL);
  printf("  %d SIGBUS sent, %llu touches of one page, %d SIGBUS carried the touch's address; the library's SIGBUS handler still installed: %s\n",
         atomic_load(&GoneSent), (unsigned long long)Touches, atomic_load(&GoneMerged), LibraryInstalled(SIGBUS, &Library) ? "yes" : "NO");
  Check(atomic_load(&GoneMerged) > 16, "%s: more than 16 sent SIGBUS did merge with a touch of the page (otherwise this run shows nothing)", Name);
  Check(LibraryInstalled(SIGBUS, &Library), "%s: the process that ignores SIGBUS lives, the library's handler installed", Name);
}
static void TestGoneRowIgnored(void) { GoneRow(0, "rr-gone-row-ignored"); }
static void TestGoneRowDenseIgnored(void) { GoneRow(1, "gone-row-dense-ignored"); }

/* ======== registers that only look like a handler call ======== */

/* Third review, D-A (reviewer 2's framecrash.c): a thread running near the top of its own
 * mmap'd stack, as a fiber does, with nothing readable above it; x2 = 11 and x3 = the stack's
 * top, an end-of-buffer pointer 512 bytes above sp. Its last exception was a first touch.
 * SIGSEGV is sent 200 times. Every one must reach the embedder's handler; reading at x3 to
 * see whether it is a siginfo ended the process ("fault inside the fault handler").
 * Unlike the reviewer's probe, x4 points above the stack's top too: which of the two the
 * library read first depended on how it was compiled (the probe as written passed against
 * the test build of the library and failed against the production build). It points where
 * the kernel puts the context, a siginfo's size above x3, so that only the question "can
 * this be read" stands between these registers and a read (with way 2; with way 1 the pc
 * does too). */
__attribute__((naked)) static void SpinShaped(uint64_t NewSP, volatile int* Flag, uint64_t X3, volatile char* Fresh, volatile char* FreshEnd) {
  /* Touches a fresh page every few microseconds, so that the thread's last exception is a
   * fault whenever a signal arrives (after a signal it would otherwise be the handler's
   * return, a system call, and such a signal is told for sent before any register is looked at). */
  __asm__ volatile("mov x9, sp\n"
                   "mov sp, x0\n"
                   "mov x10, x1\n"
                   "mov x11, x3\n"
                   "mov x13, x4\n"
                   "mov x3, x2\n"
                   "mov x2, #11\n"
                   "add x4, x3, #104\n"
                   "1: cmp x11, x13\n"
                   "b.hs 2f\n"
                   "strb w2, [x11]\n"
                   "add x11, x11, #0x4000\n"
                   "2: mov x14, #20000\n"
                   "3: subs x14, x14, #1\n"
                   "b.ne 3b\n"
                   "ldr w12, [x10]\n"
                   "cbz w12, 1b\n"
                   "mov sp, x9\n"
                   "ret\n");
}
static volatile int FiberStop, FiberReady;
static uint8_t* FiberRegion;
static atomic_int FiberDelivered;
static int FiberWay2;
static void FiberCount(int Signal, siginfo_t* Info, void* Context) {
  if (FiberWay2 && fexmac_handle_fault(Signal, Info, Context)) {
    return;
  }
  atomic_fetch_add(&FiberDelivered, 1);
}
static void* FiberWorker(void* Arg) {
  (void)Arg;
  uint8_t* Top = FiberRegion + 0x8000; /* [0, 0x8000) rw, [0x8000, 0xC000) PROT_NONE */
  const size_t FreshSize = (size_t)1 << 30;
  volatile char* Fresh = mmap(NULL, FreshSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  FiberReady = 1;
  SpinShaped((uint64_t)(uintptr_t)(Top - 512), &FiberStop, (uint64_t)(uintptr_t)Top, Fresh, Fresh + FreshSize);
  return NULL;
}
static void FrameUnreadable(int Way2, const char* Name) {
  FiberWay2 = Way2;
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = FiberCount;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  if (!Way2) {
    fexmac_install_fault_handlers();
  }
  FiberRegion = mmap(NULL, 0xC000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  mprotect(FiberRegion + 0x8000, 0x4000, PROT_NONE);
  pthread_t T;
  pthread_create(&T, NULL, FiberWorker, NULL);
  while (!FiberReady) {
  }
  usleep(20000);
  /* Each one is waited for before the next is sent: two SIGSEGV pending at once are one
   * signal, and on a loaded machine the thread may not run for longer than any fixed pause
   * (seen as 199 of 200 with three other test series running). One not delivered within two
   * seconds is lost, and the count below says so. */
  const int Count = 200;
  for (int i = 0; i < Count; ++i) {
    pthread_kill(T, SIGSEGV);
    for (int Waited = 0; atomic_load(&FiberDelivered) <= i && Waited < 20000; ++Waited) {
      usleep(100);
    }
    usleep(400);
  }
  FiberStop = 1;
  pthread_join(T, NULL);
  printf("  x2 = 11, x3 = the top of the thread's stack, nothing readable above: %d of %d sent SIGSEGV reached the embedder's handler\n",
         atomic_load(&FiberDelivered), Count);
  Check(atomic_load(&FiberDelivered) == Count, "%s: every sent SIGSEGV delivered, the process alive", Name);
}
static void TestFrameUnreadable(void) { FrameUnreadable(0, "frame-unreadable-above-stack"); }
/* The same with the host owning the signals: there the pc of a handler call is not known, so
 * the check that the memory can be read is all that stands between the registers and a read. */
static void TestFrameUnreadableWay2(void) { FrameUnreadable(1, "frame-unreadable-above-stack-way2"); }

/* Third review, D-B (reviewer 2's forged.c): host code whose registers and stack look like a
 * handler call for SIGSEGV that has not started, carrying the very fault address and syndrome
 * of the load it then makes from an unmapped address. A real fault: with the library's
 * handlers and no previous handler the process must end by SIGSEGV, as it does without the
 * library. Taking it for "sent" (on top of a handler call for the same signal) ran it again
 * for ever. Way 1: the pc is not the signal trampoline's, so this is no handler call. */
static sigjmp_buf LookJump;
static uint64_t LookFar, LookEsr;
static void LookProbe(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal;
  (void)Info;
  const ucontext_t* U = Context;
  LookFar = U->uc_mcontext->__es.__far;
  LookEsr = U->uc_mcontext->__es.__esr;
  siglongjmp(LookJump, 1);
}
__attribute__((naked)) static void LoadShaped(uint64_t NewSP, uint64_t X3, uint64_t X4, uint64_t Address) {
  __asm__ volatile("mov x9, sp\n mov sp, x0\n mov x10, x3\n mov x3, x1\n mov x4, x2\n mov x2, #11\n ldr w11, [x10]\n mov sp, x9\n ret\n");
}
static atomic_int LookCalls;
static void LookWay2(int Signal, siginfo_t* Info, void* Context) {
  const int Calls = atomic_fetch_add(&LookCalls, 1) + 1;
  Shared[0] = (uint32_t)Calls;
  if (fexmac_handle_fault(Signal, Info, Context)) {
    return; /* "nothing to do yet" */
  }
  if (!fexmac_testing_is_sent_signal(Info, Context)) {
    _exit(0); /* the library says: a fault, not its own. The host would end here. */
  }
  if (Calls > 100000) {
    _exit(5); /* taken for sent for ever */
  }
}
static void Lookalike(int Way2) {
  uint8_t* Hole = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* Target = Hole + ((size_t)1 << 29);
  munmap(Target, 0x4000);
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = LookProbe;
  A.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &A, NULL);
  if (!sigsetjmp(LookJump, 1)) {
    (void)*(volatile uint32_t*)(Target + 8);
  }
  printf("  the load faults with FAR 0x%llx ESR 0x%llx\n", (unsigned long long)LookFar, (unsigned long long)LookEsr);
  fflush(stdout);
  static uint8_t Stack[65536] __attribute__((aligned(16)));
  uint8_t* SP = Stack + 32768;
  siginfo_t* Info = (siginfo_t*)(void*)(SP + 0);
  memset(Info, 0, sizeof *Info);
  Info->si_signo = SIGSEGV;
  ucontext_t* U = (ucontext_t*)(void*)(SP + 128);
  memset(U, 0, sizeof *U);
  _STRUCT_MCONTEXT64* M = (_STRUCT_MCONTEXT64*)(void*)(SP + 512);
  memset(M, 0, sizeof *M);
  M->__es.__far = LookFar;
  M->__es.__esr = (uint32_t)LookEsr;
  U->uc_mcontext = M;
  if (Way2) {
    memset(&A, 0, sizeof A);
    A.sa_sigaction = LookWay2;
    A.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &A, NULL);
  } else {
    signal(SIGSEGV, SIG_DFL);
    fexmac_install_fault_handlers();
  }
  LoadShaped((uint64_t)(uintptr_t)SP, (uint64_t)(uintptr_t)Info, (uint64_t)(uintptr_t)U, (uint64_t)(uintptr_t)(Target + 8));
  printf("  the load from an unmapped address returned\n");
  Check(0, "frame-lookalike: the load does not return");
}
static void TestLookalikeWay1(void) { Lookalike(0); }
/* Way 2 (the host owns the signals; the library was never told where the trampoline is): the
 * lookalike is believed, but only 63 times in a row: the 64th delivery at one pc and address
 * with nothing else decided in between is decided as if nothing lay under it, a fault. The
 * host's handler leaves then (exit 0, and Shared[0] says after how many calls: 64). */
static void TestLookalikeWay2(void) { Lookalike(1); }

/* ======== the translator's own read of guest code ======== */

/* Third review, (a). The guest's code page is inaccessible when the translator reads it; the
 * read is a guarded one (the fault handler undoes it and the translator takes the bytes for
 * not executable: a guest fetch fault). Then:
 *  - genuinely inaccessible: a fetch fault at the code, at once, each time it is run;
 *  - made accessible again and invalidated: runs;
 *  - made accessible between the fault and the library's handling of it (the hook), which is
 *    what a sent SIGBUS merged with a page-in of the code looks like to the handler: nothing
 *    failed, the read is run again and the code runs. It used to stop with a fetch fault, and
 *    the translation made from the failed read made every later run stop so too. */
static uint8_t* GuardedPage;
static atomic_int GuardedRestored, GuardedLooks;
static void GuardedDecided(void* Address) {
  atomic_fetch_add(&GuardedLooks, 1);
  if (GuardedPage && (uint8_t*)Address >= GuardedPage && (uint8_t*)Address < GuardedPage + 0x4000) {
    mprotect(GuardedPage, 0x4000, PROT_READ | PROT_WRITE);
    atomic_fetch_add(&GuardedRestored, 1);
  }
}
static fexmac_stop RunAt(fexmac_thread* Thread, const uint8_t* Code) {
  fexmac_x86_state S = GetState(Thread);
  S.rip = (uint64_t)(uintptr_t)Code;
  SetState(Thread, &S);
  return Run(Thread);
}
static void TestGuardedRead(void) {
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Memory = MapGuestMemory(0x10000);
  uint8_t* First = Memory;           /* genuinely inaccessible */
  uint8_t* Second = Memory + 0x4000; /* accessible again before the library handles the fault */
  First[0] = 0xF4;                   /* hlt */
  Second[0] = 0xF4;
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)First, (uint64_t)(uintptr_t)(Memory + 0x10000 - 64));
  fexmac_testing_set_decided_hook(GuardedDecided);

  mprotect(First, 0x4000, PROT_NONE);
  for (int Round = 0; Round < 3; ++Round) {
    const int Before = atomic_load(&GuardedLooks);
    const uint64_t Start = ShNowNs();
    fexmac_stop Stop = RunAt(Thread, First);
    printf("  inaccessible code, run %d: reason %d trap %u address 0x%llx access %u, %d faults looked at, %.2f ms\n", Round, Stop.reason,
           Stop.trap_number, (unsigned long long)Stop.fault_address, Stop.access, atomic_load(&GuardedLooks) - Before, (ShNowNs() - Start) / 1e6);
    Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14 && Stop.access == FEXMAC_ACCESS_EXECUTE &&
            Stop.fault_address == (uint64_t)(uintptr_t)First,
          "code that cannot be read is a fetch fault at it");
    Check(atomic_load(&GuardedLooks) - Before <= 8 && ShNowNs() - Start < 500000000ull, "reported at once, the read not tried again and again");
  }
  mprotect(First, 0x4000, PROT_READ | PROT_WRITE);
  fexmac_invalidate(Context, (uint64_t)(uintptr_t)First, 0x4000);
  fexmac_stop Stop = RunAt(Thread, First);
  Check(Stop.reason == FEXMAC_STOP_HALT, "readable again and invalidated: it runs (reason %d)", Stop.reason);

  mprotect(Second, 0x4000, PROT_NONE);
  GuardedPage = Second;
  for (int Round = 0; Round < 2; ++Round) {
    Stop = RunAt(Thread, Second);
    printf("  code readable again before the fault is handled, run %d: reason %d trap %u address 0x%llx access %u (restored %d times)\n", Round,
           Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address, Stop.access, atomic_load(&GuardedRestored));
    Check(Stop.reason == FEXMAC_STOP_HALT, "a read that works by the time the fault is handled did not fail: the code runs");
  }
  Check(atomic_load(&GuardedRestored) == 1, "the translator's read did fault once on the inaccessible page");
  fexmac_testing_set_decided_hook(NULL);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ======== the thread's interrupt page ======== */

/* The lost SIGBUS of the co-bus tests, traced with the delivery hook: pc at the store to the
 * thread's interrupt page that ends a signal-deferring section, a fault the kernel resolved
 * there (ESR 0x9200004b), nothing asked of the thread, and the library took the SIGBUS for a
 * stop request answered meanwhile. Here, way 2:
 *  1. a guest loop is asked to stop; the host's handler learns the page from that fault and
 *     the library answers the request;
 *  2. the test makes the page read-only itself (nothing is asked) and runs the loop again.
 *     Its store faults, and the host's handler makes the page writable before the library
 *     looks, which is what a sent SIGBUS merged with a resolved fault on that page looks
 *     like. The library must say "sent" (fexmac_handle_fault 0, fexmac_fault_access 0) and
 *     leave the context alone;
 *  3. a stop request is then answered as ever. */
static atomic_int IPPhase, IPLooks, IPHandled = -1, IPAccess = -1, IPPcMoved;
static void* IPPage;
static void IPHost(int Signal, siginfo_t* Info, void* Context) {
  ucontext_t* U = Context;
  atomic_fetch_add(&IPLooks, 1);
  if (atomic_load(&IPPhase) == 0) {
    IPPage = (void*)((uintptr_t)Info->si_addr & ~(uintptr_t)0x3FFF);
  }
  if (atomic_load(&IPPhase) == 1) {
    const uint64_t PC = U->uc_mcontext->__ss.__pc;
    mprotect(IPPage, 0x4000, PROT_READ | PROT_WRITE);
    atomic_store(&IPHandled, fexmac_handle_fault(Signal, Info, Context));
    atomic_store(&IPAccess, fexmac_fault_access(Signal, Info, Context));
    atomic_store(&IPPcMoved, U->uc_mcontext->__ss.__pc != PC);
    atomic_store(&IPPhase, 2);
    return;
  }
  if (!fexmac_handle_fault(Signal, Info, Context)) {
    _exit(7);
  }
}
static fexmac_stop IPStop;
static void* IPRun(void* Arg) {
  IPStop = Run(Arg);
  return NULL;
}
static void TestInterruptPageSent(void) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = IPHost;
  A.sa_flags = SA_SIGINFO;
  sigaction(SIGBUS, &A, NULL);
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Memory = MapGuestMemory(0x10000);
  Memory[0] = 0xEB; /* jmp to itself */
  Memory[1] = 0xFE;
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Memory, (uint64_t)(uintptr_t)(Memory + 0x10000 - 64));
  pthread_t T;
  pthread_create(&T, NULL, IPRun, Thread);
  usleep(50000);
  fexmac_thread_request_stop(Thread);
  pthread_join(T, NULL);
  Check(IPPage != NULL && IPStop.reason == FEXMAC_STOP_REQUESTED, "a stop request faults at the interrupt page and is answered");

  atomic_store(&IPPhase, 1);
  mprotect(IPPage, 0x4000, PROT_READ);
  pthread_create(&T, NULL, IPRun, Thread);
  for (int Waited = 0; atomic_load(&IPPhase) != 2 && Waited < 20000; ++Waited) {
    usleep(100);
  }
  const int Phase = atomic_load(&IPPhase);
  usleep(20000);
  fexmac_thread_request_stop(Thread);
  pthread_join(T, NULL);
  printf("  %d SIGBUS looked at; the one with nothing asked and the page writable again: fexmac_handle_fault %d, fexmac_fault_access %d, pc %s; the "
         "run ended with reason %d\n",
         atomic_load(&IPLooks), atomic_load(&IPHandled), atomic_load(&IPAccess), atomic_load(&IPPcMoved) ? "moved" : "left", IPStop.reason);
  Check(Phase == 2 && atomic_load(&IPHandled) == 0 && atomic_load(&IPAccess) == 0 && !atomic_load(&IPPcMoved),
        "a SIGBUS at the interrupt page while nothing is asked and it is writable is a sent one, not the library's");
  Check(IPStop.reason == FEXMAC_STOP_REQUESTED, "the next stop request is answered");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* ======== the rule, on fabricated contexts ======== */

/* A signal frame as the kernel builds it for a handler call that has not started: the
 * siginfo at the stack pointer, the context after it, its machine context after that. */
struct Frame {
  _Alignas(16) uint8_t Stack[2048];
};
static const uint32_t StoreWord[2] = {0xB9000020u, 0}; /* str w0, [x1] */
static const uint32_t LoadWord[2] = {0xB9400020u, 0};  /* ldr w0, [x1] */
static const uint32_t NopWord[2] = {0xD503201Fu, 0};
static siginfo_t* FrameInfo(struct Frame* F) { return (siginfo_t*)(void*)F->Stack; }
static ucontext_t* FrameContext(struct Frame* F) { return (ucontext_t*)(void*)(F->Stack + 104); }
static _STRUCT_MCONTEXT64* FrameMachine(struct Frame* F) { return (_STRUCT_MCONTEXT64*)(void*)(F->Stack + 512); }
/* The interrupted code: Signal delivered with the fault's state, pc at Instruction. */
static void Bottom(struct Frame* F, int Signal, uint32_t Esr, uint64_t Far, const uint32_t* Instruction) {
  memset(F, 0, sizeof *F);
  FrameInfo(F)->si_signo = Signal;
  FrameInfo(F)->si_code = Signal == SIGBUS ? 1 : Signal == SIGSEGV ? 2 : 0;
  FrameInfo(F)->si_addr = Signal == SIGBUS || Signal == SIGSEGV ? (void*)(uintptr_t)Far : NULL;
  FrameContext(F)->uc_mcontext = FrameMachine(F);
  FrameMachine(F)->__es.__esr = Esr;
  FrameMachine(F)->__es.__far = Far;
  FrameMachine(F)->__ss.__pc = (uint64_t)(uintptr_t)Instruction;
  FrameMachine(F)->__ss.__x[1] = Far;
  static _Alignas(16) uint8_t Interrupted[256];
  FrameMachine(F)->__ss.__sp = (uint64_t)(uintptr_t)Interrupted;
}
/* Signal delivered on top of Under's handler call, which has not started. */
static void Over(struct Frame* F, int Signal, struct Frame* Under) {
  Bottom(F, Signal, FrameMachine(Under)->__es.__esr, FrameMachine(Under)->__es.__far, NopWord);
  FrameMachine(F)->__ss.__sp = (uint64_t)(uintptr_t)Under->Stack;
  FrameMachine(F)->__ss.__x[1] = 30;
  FrameMachine(F)->__ss.__x[2] = (uint64_t)FrameInfo(Under)->si_signo;
  FrameMachine(F)->__ss.__x[3] = (uint64_t)(uintptr_t)FrameInfo(Under);
  FrameMachine(F)->__ss.__x[4] = (uint64_t)(uintptr_t)FrameContext(Under);
}
enum { D_FAULT = 0, D_SENT = 1, D_RESOLVED = 3, D_AGAIN = 4 };
static const char* DecisionName(int D) {
  return D == D_FAULT ? "fault" : D == D_SENT ? "sent" : D == D_RESOLVED ? "sent (inferred)" : D == D_AGAIN ? "run again" : "?";
}
static int RuleFailures;
static void Row(const char* What, int Got, int Want) {
  printf("    %-88s %-16s %s\n", What, DecisionName(Got), Got == Want ? "" : "<== WRONG");
  if (Got != Want) {
    ++RuleFailures;
  }
}
static int Classify(struct Frame* F, int Nested) {
  return fexmac_testing_classify(FrameInfo(F), FrameContext(F), Nested);
}
static void TestShapeRule(void) {
  static struct Frame A, B, C;
  uint8_t* Reservation = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const uint64_t Unmapped = (uint64_t)(uintptr_t)Reservation + ((size_t)1 << 29) + 8;
  munmap((void*)(uintptr_t)(Unmapped - 8), 0x4000);
  const uint64_t Refused = (uint64_t)(uintptr_t)mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) + 8;
  const uint64_t ReadOnly = (uint64_t)(uintptr_t)mmap(NULL, 0x4000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) + 8;
  uint8_t* RW = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  RW[0] = 1;
  const uint64_t Allowed = (uint64_t)(uintptr_t)RW + 8;
  const uint64_t StackTagged = (uint64_t)(uintptr_t)mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, VM_MAKE_TAG(VM_MEMORY_STACK), 0) + 8;
  const uint64_t SharedHole = FindSharedHole();
  const uint64_t Guard = FindMainStackGuard();
  char Dir[512], Path[600];
  MakeTestTempDir(Dir, sizeof Dir, "rule-past-end");
  snprintf(Path, sizeof Path, "%s/file", Dir);
  const int Fd = open(Path, O_RDWR | O_CREAT, 0600);
  ftruncate(Fd, 0x8000);
  const uint64_t PastEndOfFile = (uint64_t)(uintptr_t)mmap(NULL, 0x8000, PROT_READ, MAP_SHARED, Fd, 0) + 0x4000 + 8;
  ftruncate(Fd, 0);
  /* Read-only at the maximum: a write there can never have been allowed. */
  mach_vm_address_t MaxRead = 0;
  mach_vm_allocate(mach_task_self(), &MaxRead, 0x4000, VM_FLAGS_ANYWHERE);
  *(volatile uint8_t*)(uintptr_t)MaxRead = 1;
  mach_vm_protect(mach_task_self(), MaxRead, 0x4000, 1, VM_PROT_READ);
  const uint64_t MaxReadOnly = (uint64_t)MaxRead + 8;
  /* The main thread's stack range is 64 MB of addresses below kern.usrstack64, whatever is
   * mapped there: this test's own untagged pages at its two ends, just inside and just
   * below (the lowest 16 MB of the range are the stack guard; a page of it is replaced). */
  uint64_t StackTop = 0;
  size_t StackTopSize = sizeof StackTop;
  int Name[2] = {CTL_KERN, KERN_USRSTACK64};
  sysctl(Name, 2, &StackTop, &StackTopSize, NULL, 0);
  const uint64_t RangeStart = StackTop - ((uint64_t)64 << 20);
  const uint64_t Inside = (uint64_t)(uintptr_t)mmap((void*)(uintptr_t)RangeStart, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) + 8;
  uint64_t Below = (uint64_t)(uintptr_t)mmap((void*)(uintptr_t)(RangeStart - 0x4000), 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  printf("  main stack top 0x%llx; own pages at 0x%llx (inside the range) and 0x%llx (%s)\n", (unsigned long long)StackTop, (unsigned long long)Inside - 8,
         (unsigned long long)Below, Below == RangeStart - 0x4000 ? "just below it" : "NOT placed just below it");
  Check(StackTop != 0 && Inside == RangeStart + 8 && Below == RangeStart - 0x4000, "placed a page at each end of the main stack range");
  Below += 8;
  const uint32_t ReadFault = 0x92000007, WriteFault = 0x92000047, WritePermission = 0x9200004F, Alignment = 0x92000021, Fetch = 0x82000007;
  Check(SharedHole != 0 && Guard != 0, "found the shared region's unused space and the main stack guard");

  printf("  a SIGSEGV at the faulting instruction (nothing under it):\n");
  Bottom(&A, SIGSEGV, ReadFault, Unmapped, LoadWord);
  Row("no mapping", Classify(&A, 0), D_FAULT);
  Bottom(&A, SIGSEGV, ReadFault, Allowed, LoadWord);
  Row("mapped, the read allowed now (merged with a fault the kernel resolved)", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, WriteFault, Allowed, StoreWord);
  Row("mapped, the write allowed now", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, ReadFault, ReadOnly, LoadWord);
  Row("mapped read-only, a read", Classify(&A, 0), D_RESOLVED);
  printf("    refused now where the kernel raises SIGBUS for a refused access: merged with a resolved fault whose access was taken away since\n");
  Bottom(&A, SIGSEGV, ReadFault, Refused, LoadWord);
  Row("mapped, protection none", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, WriteFault, ReadOnly, StoreWord);
  Row("mapped read-only, a write", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, ReadFault, StackTagged, LoadWord);
  Row("memory tagged as stack, protection none (the tag does not matter)", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, Fetch, Refused, NopWord);
  Row("an instruction abort at a protection-none page", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, ReadFault, Below, LoadWord);
  Row("a protection-none page just BELOW the main thread's stack range", Classify(&A, 0), D_RESOLVED);
  printf("    refused now where the kernel raises SIGSEGV for a refused access:\n");
  Bottom(&A, SIGSEGV, WriteFault, SharedHole, StoreWord);
  Row("the shared region's unused space, a write (re-review 1, R1)", Classify(&A, 0), D_FAULT);
  Bottom(&A, SIGSEGV, WriteFault, MaxReadOnly, StoreWord);
  Row("read-only at the maximum, a write", Classify(&A, 0), D_FAULT);
  Bottom(&A, SIGSEGV, ReadFault, MaxReadOnly, StoreWord);
  Row("read-only at the maximum, a read syndrome on a storing instruction", Classify(&A, 0), D_FAULT);
  Bottom(&A, SIGSEGV, ReadFault, MaxReadOnly, LoadWord);
  Row("read-only at the maximum, a read: allowed", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, ReadFault, Guard, LoadWord);
  Row("the main thread's stack guard", Classify(&A, 0), D_FAULT);
  Bottom(&A, SIGSEGV, ReadFault, Inside, LoadWord);
  Row("an untagged protection-none page at the low end of the main thread's stack range", Classify(&A, 0), D_FAULT);
  Bottom(&A, SIGSEGV, Fetch, StackTop - 0x4000, NopWord);
  Row("execution from the main thread's stack", Classify(&A, 0), D_FAULT);
  Bottom(&A, SIGSEGV, WriteFault, StackTop - 0x4000, StoreWord);
  Row("a write to the main thread's stack: allowed, so merged with a resolved fault", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, Fetch, Unmapped, NopWord);
  Row("an instruction abort at an address with no mapping", Classify(&A, 0), D_FAULT);
  Bottom(&A, SIGSEGV, ReadFault, Allowed, LoadWord);
  Row("inside the library's handling: mapped, allowed now", Classify(&A, 1), D_RESOLVED);
  Bottom(&A, SIGSEGV, ReadFault, Refused, LoadWord);
  Row("inside the library's handling: mapped, protection none", Classify(&A, 1), D_RESOLVED);
  Bottom(&A, SIGSEGV, ReadFault, Unmapped, LoadWord);
  Row("inside the library's handling: no mapping", Classify(&A, 1), D_FAULT);

  printf("  the repeat limit of \"sent although refused\" (the library's handler deciding one delivery after another):\n");
  for (int i = 1; i <= 4; ++i) {
    Bottom(&A, SIGSEGV, ReadFault, Refused, LoadWord);
    Row(i < 4 ? "protection none, same pc and address: sent" : "the fourth in a row: taken for the fault it must be",
        fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), i < 4 ? D_RESOLVED : D_FAULT);
  }
  for (int i = 1; i <= 3; ++i) {
    Bottom(&A, SIGSEGV, ReadFault, Refused, LoadWord);
    Row("after that the row starts again: sent", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_RESOLVED);
  }
  Bottom(&A, SIGBUS, ReadFault, Refused, LoadWord);
  Row("any other decision on the thread (the page's own SIGBUS: a fault) ends the row", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_FAULT);
  for (int i = 1; i <= 3; ++i) {
    Bottom(&A, SIGSEGV, ReadFault, Refused, LoadWord);
    Row("so three more are sent", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_RESOLVED);
  }
  Bottom(&A, SIGSEGV, ReadFault, StackTagged, LoadWord);
  Row("another address starts a new row", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_RESOLVED);
  for (int i = 1; i <= 3; ++i) {
    Bottom(&A, SIGSEGV, ReadFault, Refused, LoadWord);
    Row("and three more of the first are sent again", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_RESOLVED);
  }
  Bottom(&A, SIGSEGV, ReadFault, Refused, LoadWord);
  Row("a look that only reads (fexmac_fault_access) does not count", Classify(&A, 0), D_RESOLVED);
  Bottom(&A, SIGSEGV, ReadFault, Refused, LoadWord);
  Row("the fourth decided in a row is the fault", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_FAULT);
  Row("  ... and every later look at that delivery says the same", fexmac_testing_classify(FrameInfo(&A), FrameContext(&A), 0) /* decides afresh */ == D_RESOLVED &&
                                                                    fexmac_testing_is_sent_signal(FrameInfo(&A), FrameContext(&A)) == 0 ? D_FAULT : D_SENT, D_FAULT);

  printf("  a SIGSEGV on top of a SIGBUS handler call that has not started (one of the two was sent):\n");
  Bottom(&A, SIGBUS, ReadFault, Refused, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("mapped, refused: the SIGBUS is the fault's, the SIGSEGV was sent", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGBUS, ReadFault, StackTagged, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("the same in memory tagged as stack", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGBUS, WritePermission, ReadOnly, StoreWord);
  Over(&B, SIGSEGV, &A);
  Row("the same for a write to a read-only page", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGBUS, Alignment, Allowed, StoreWord);
  Over(&B, SIGSEGV, &A);
  Row("the same over an alignment fault's SIGBUS", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGBUS, ReadFault, Allowed, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("mapped, allowed now: sent", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGBUS, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("no mapping: the SIGSEGV is the fault's; nothing is done, the instruction faults again", Classify(&B, 0), D_AGAIN);
  Row("  ... and the SIGBUS under it, looked at alone, is taken for a fault", Classify(&A, 0), D_FAULT);
  Row("  ... the library's handler deciding the SIGSEGV", fexmac_testing_decide(FrameInfo(&B), FrameContext(&B), 0), D_AGAIN);
  Row("  ... marks the SIGBUS under it as sent", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_RESOLVED);
  printf("    where the kernel never raises SIGBUS for the refused access, the SIGSEGV is the fault's and the SIGBUS was sent:\n");
  Bottom(&A, SIGBUS, ReadFault, Guard, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("the main thread's stack guard: run again", fexmac_testing_decide(FrameInfo(&B), FrameContext(&B), 0), D_AGAIN);
  Row("  ... and the SIGBUS under it is marked as sent", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_RESOLVED);
  Bottom(&A, SIGBUS, ReadFault, Inside, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("an untagged protection-none page in the main thread's stack range: run again", Classify(&B, 0), D_AGAIN);
  Bottom(&A, SIGBUS, WriteFault, SharedHole, StoreWord);
  Over(&B, SIGSEGV, &A);
  Row("a write into the shared region's unused space: run again", fexmac_testing_decide(FrameInfo(&B), FrameContext(&B), 0), D_AGAIN);
  Row("  ... and the SIGBUS under it is marked as sent", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_RESOLVED);
  Bottom(&A, SIGBUS, ReadFault, SharedHole, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("a READ there raises SIGBUS: the SIGBUS is the fault's, the SIGSEGV was sent", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGBUS, WriteFault, MaxReadOnly, StoreWord);
  Over(&B, SIGSEGV, &A);
  Row("a write to memory read-only at its maximum raises SIGBUS: the SIGSEGV was sent", Classify(&B, 0), D_RESOLVED);

  printf("  where the pc of a handler call cannot be checked (the trampoline is not known here: way 2), the 64th in a row is decided as if nothing lay under it:\n");
  Check(fexmac_testing_signal_trampoline() == 0, "the library's handlers are not installed in this test: no trampoline known");
  for (int i = 1; i <= 64; ++i) {
    Bottom(&A, SIGSEGV, ReadFault, Unmapped, LoadWord);
    Over(&B, SIGSEGV, &A);
    const int Got = fexmac_testing_decide(FrameInfo(&B), FrameContext(&B), 0);
    if (i == 1 || i == 63 || i == 64 || Got != D_RESOLVED) {
      Row(i < 64 ? "SIGSEGV over SIGSEGV, no mapping: sent" : "the 64th in a row: no mapping, a fault", Got, i < 64 ? D_RESOLVED : D_FAULT);
    }
  }
  for (int i = 1; i <= 64; ++i) {
    Bottom(&A, SIGINT, ReadFault, Unmapped, LoadWord);
    Over(&B, SIGSEGV, &A);
    const int Got = fexmac_testing_decide(FrameInfo(&B), FrameContext(&B), 0);
    if (i == 1 || i == 63 || i == 64 || Got != D_AGAIN) {
      Row(i < 64 ? "SIGSEGV over SIGINT, no mapping: run again" : "the 64th in a row: a fault", Got, i < 64 ? D_AGAIN : D_FAULT);
    }
  }
  for (int i = 1; i <= 40; ++i) {
    Bottom(&A, SIGINT, ReadFault, Unmapped, LoadWord);
    Over(&B, SIGSEGV, &A);
    (void)fexmac_testing_decide(FrameInfo(&B), FrameContext(&B), 0);
  }
  Bottom(&A, SIGBUS, ReadFault, Refused, LoadWord);
  Row("(40 more of them, then any other decision ends the row)", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_FAULT);
  for (int i = 1; i <= 40; ++i) {
    Bottom(&A, SIGINT, ReadFault, Unmapped, LoadWord);
    Over(&B, SIGSEGV, &A);
    const int Got = fexmac_testing_decide(FrameInfo(&B), FrameContext(&B), 0);
    if (i == 40 || Got != D_AGAIN) {
      Row("so 40 more are run again", Got, D_AGAIN);
    }
  }
  Bottom(&A, SIGBUS, ReadFault, Refused, LoadWord);
  (void)fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0);

  printf("  on top of a handler call for a signal of a LOWER number (SIGINT): the fault's own signal may be this one:\n");
  Bottom(&A, SIGINT, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV, no mapping: the fault's; run again", Classify(&B, 0), D_AGAIN);
  Bottom(&A, SIGINT, WriteFault, SharedHole, StoreWord);
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV, mapped and refused, no SIGBUS under it: the fault's; run again", Classify(&B, 0), D_AGAIN);
  Bottom(&A, SIGINT, ReadFault, Guard, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV, the main thread's stack guard: the fault's; run again", Classify(&B, 0), D_AGAIN);
  Bottom(&A, SIGINT, ReadFault, Refused, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV, protection none where a refused access raises SIGBUS: sent", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGINT, ReadFault, Allowed, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV, allowed now: sent", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGINT, ReadFault, Refused, LoadWord);
  Over(&B, SIGBUS, &A);
  Row("SIGBUS, refused now: the fault's; run again", Classify(&B, 0), D_AGAIN);
  Bottom(&A, SIGINT, ReadFault, Allowed, LoadWord);
  Over(&B, SIGBUS, &A);
  Row("SIGBUS, allowed now: sent", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGINT, Alignment, Allowed, StoreWord);
  Over(&B, SIGBUS, &A);
  Row("SIGBUS, an alignment fault: the fault's; run again", Classify(&B, 0), D_AGAIN);
  Bottom(&A, SIGBUS, ReadFault, Refused, LoadWord);
  Over(&B, SIGINT, &A); /* a late SIGINT over the fault's SIGBUS */
  Over(&C, SIGSEGV, &B);
  Row("SIGSEGV over SIGINT over SIGBUS, refused: the SIGBUS further down is the fault's: sent", Classify(&C, 0), D_RESOLVED);

  printf("  on top of a handler call for the SAME signal or one of a HIGHER number: this one was sent\n");
  Bottom(&A, SIGSEGV, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV over SIGSEGV, no mapping", Classify(&B, 0), D_RESOLVED);
  Over(&B, SIGBUS, &A);
  Row("SIGBUS over SIGSEGV, no mapping", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGBUS, ReadFault, Refused, LoadWord);
  Over(&B, SIGBUS, &A);
  Row("SIGBUS over SIGBUS, refused", Classify(&B, 0), D_RESOLVED);
  Bottom(&A, SIGUSR1, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV over SIGUSR1, no mapping", Classify(&B, 0), D_RESOLVED);

  printf("  address 0 (a signal sent while the thread runs has it too): the interrupted instruction decides\n");
  Bottom(&A, SIGBUS, ReadFault, 0, LoadWord); /* ldr w0, [x1] with x1 = 0 */
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV over SIGBUS, the instruction under both loads from 0: the fault's; run again", Classify(&B, 0), D_AGAIN);
  Row("  ... the library's handler deciding the SIGSEGV", fexmac_testing_decide(FrameInfo(&B), FrameContext(&B), 0), D_AGAIN);
  Row("  ... marks the SIGBUS under it as sent", fexmac_testing_decide(FrameInfo(&A), FrameContext(&A), 0), D_RESOLVED);
  Bottom(&A, SIGBUS, ReadFault, 0, LoadWord);
  FrameMachine(&A)->__ss.__x[1] = 0x100000; /* the load is nowhere near 0: a stale syndrome */
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV over SIGBUS, the instruction under both cannot address 0: sent", Classify(&B, 0), D_SENT);
  Bottom(&A, SIGINT, ReadFault, 0, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("SIGSEGV over SIGINT, the instruction under both loads from 0: the fault's; run again", Classify(&B, 0), D_AGAIN);

  printf("  not a handler call (the registers only look like one): decided as at the faulting instruction\n");
  Bottom(&A, SIGBUS, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("(a handler call under it, no mapping: run again)", Classify(&B, 0), D_AGAIN);
  FrameMachine(&A)->__es.__far += 0x4000; /* another exception's state under it */
  Row("the frame under it carries another fault address", Classify(&B, 0), D_FAULT);
  Bottom(&A, SIGBUS, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  FrameMachine(&A)->__es.__esr ^= 0x40; /* another syndrome */
  Row("the frame under it carries another syndrome", Classify(&B, 0), D_FAULT);
  Bottom(&A, SIGBUS, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  FrameMachine(&B)->__ss.__x[2] = SIGINT; /* x2 does not name the siginfo's signal */
  Row("x2 is not the signal of the siginfo x3 points to", Classify(&B, 0), D_FAULT);
  Bottom(&A, SIGBUS, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  FrameMachine(&B)->__ss.__sp -= 0x1000; /* x3 and x4 are not just above the stack pointer */
  Row("x3 and x4 do not point just above the stack pointer", Classify(&B, 0), D_FAULT);
  Bottom(&A, SIGBUS, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  FrameContext(&A)->uc_mcontext = (void*)(uintptr_t)Allowed; /* the machine context is somewhere else */
  Row("the context x4 points to has its machine context elsewhere", Classify(&B, 0), D_FAULT);

  printf("  SIGBUS at the faulting instruction:\n");
  Bottom(&A, SIGBUS, ReadFault, Allowed, LoadWord);
  Row("outside the library's handling, allowed now: not re-examined (the stated limit)", Classify(&A, 0), D_FAULT);
  Row("inside the library's handling, a translation fault allowed now: resolved", Classify(&A, 1), D_RESOLVED);
  Bottom(&A, SIGBUS, WritePermission, Allowed, StoreWord);
  Row("inside the library's handling, a permission fault allowed now (MAP_JIT reports rwx): a fault", Classify(&A, 1), D_FAULT);
  Bottom(&A, SIGBUS, ReadFault, Refused, LoadWord);
  Row("inside the library's handling, refused now: a fault", Classify(&A, 1), D_FAULT);
  Bottom(&A, SIGBUS, ReadFault, PastEndOfFile, LoadWord);
  Row("inside the library's handling, past the end of a file (allowed, but the kernel cannot read it): a fault", Classify(&A, 1), D_FAULT);
  Check(RuleFailures == 0, "shape-rule: every row decided as stated (%d wrong)", RuleFailures);
}

/* With the library's handlers installed the pc of a handler call is known: the entry of the
 * kernel's signal trampoline, a few instructions before the return address the library's
 * handler was called with (56 bytes here). Registers and a frame that only look like a
 * handler call, at any other pc, are not one (third review, D-B); nor is anything read at
 * x3 or x4 that the kernel says cannot be read (D-A). */
static void TestShapeRuleTrampoline(void) {
  static struct Frame A, B;
  fexmac_install_fault_handlers();
  const uint64_t Trampoline = fexmac_testing_signal_trampoline();
  printf("  the library's handler returns to 0x%llx in the kernel's trampoline\n", (unsigned long long)Trampoline);
  Check(Trampoline != 0, "the trampoline was learned at install");
  uint8_t* Reservation = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const uint64_t Unmapped = (uint64_t)(uintptr_t)Reservation + ((size_t)1 << 29) + 8;
  munmap((void*)(uintptr_t)(Unmapped - 8), 0x4000);
  const uint32_t ReadFault = 0x92000007;
  static const struct {
    int64_t Before;
    int Want;
    const char* What;
  } Rows[] = {
    {56, D_AGAIN, "pc 56 bytes before it (the trampoline's entry): a handler call; the SIGSEGV over it runs again"},
    {0, D_AGAIN, "pc at it: inside the span"},
    {255, D_AGAIN, "pc 255 bytes before it: inside the span"},
    {256, D_FAULT, "pc 256 bytes before it: not a handler call; no mapping, a fault"},
    {-4, D_FAULT, "pc 4 bytes after it: not a handler call"},
  };
  for (unsigned i = 0; i < sizeof Rows / sizeof Rows[0]; ++i) {
    Bottom(&A, SIGBUS, ReadFault, Unmapped, LoadWord);
    Over(&B, SIGSEGV, &A);
    FrameMachine(&B)->__ss.__pc = Trampoline - (uint64_t)Rows[i].Before;
    Row(Rows[i].What, Classify(&B, 0), Rows[i].Want);
  }
  Bottom(&A, SIGBUS, ReadFault, Unmapped, LoadWord);
  Over(&B, SIGSEGV, &A);
  Row("pc somewhere in this program: not a handler call, whatever the registers and the stack say", Classify(&B, 0), D_FAULT);
  /* x3 and x4 pointing at memory that cannot be read, at the trampoline's entry and elsewhere. */
  uint8_t* Region = mmap(NULL, 0xC000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  mprotect(Region + 0x8000, 0x4000, PROT_NONE);
  for (int AtEntry = 0; AtEntry < 2; ++AtEntry) {
    Bottom(&B, SIGSEGV, ReadFault, Unmapped, NopWord);
    FrameMachine(&B)->__ss.__sp = (uint64_t)(uintptr_t)(Region + 0x8000 - 512);
    FrameMachine(&B)->__ss.__x[2] = SIGBUS;
    FrameMachine(&B)->__ss.__x[3] = (uint64_t)(uintptr_t)(Region + 0x8000);
    FrameMachine(&B)->__ss.__x[4] = (uint64_t)(uintptr_t)(Region + 0x8000 + 128);
    if (AtEntry) {
      FrameMachine(&B)->__ss.__pc = Trampoline - 56;
    }
    Row(AtEntry ? "x3 and x4 point at unreadable memory, pc at the trampoline's entry: nothing is read" : "x3 and x4 point at unreadable memory: nothing is read",
        Classify(&B, 0), D_FAULT);
  }
  Check(RuleFailures == 0, "shape-rule-trampoline: every row decided as stated (%d wrong)", RuleFailures);
}

/* ======== one decision: the library's handler does not decide again ======== */

static uint64_t OnceTarget;
static atomic_int OnceMapped, OnceEmbedder;
static void MapWhenDecided(void* Address) {
  if ((uint64_t)(uintptr_t)Address == OnceTarget && !atomic_exchange(&OnceMapped, 1)) {
    mmap((void*)(uintptr_t)(OnceTarget & ~0x3FFFull), 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  }
}
static void OnceCount(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal;
  (void)Info;
  (void)Context;
  atomic_fetch_add(&OnceEmbedder, 1);
}
/* A real guest load from an unmapped address. The library's handler decides (a fault); then,
 * before it handles the fault, the address is mapped (the hook). Deciding again there would
 * say "sent": the fault would be handed to the embedder's handler and the load would simply
 * succeed, a guest fault that never happened for the guest. */
static void TestDecisionOnceHandling(void) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = OnceCount;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  sigaction(SIGBUS, &A, NULL);
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  const uint8_t Load[] = {0x8B, 0x02, 0xF4};
  memcpy(Code, Load, sizeof Load);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)(Code + 0x10000 - 64));
  uint8_t* Reservation = mmap(NULL, (size_t)1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  OnceTarget = (uint64_t)(uintptr_t)Reservation + ((size_t)1 << 29);
  munmap((void*)(uintptr_t)OnceTarget, 0x4000);
  OnceTarget += 8;
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RDX] = OnceTarget;
  SetState(Thread, &S);
  fexmac_testing_set_decided_hook(MapWhenDecided);
  fexmac_stop Stop = Run(Thread);
  fexmac_testing_set_decided_hook(NULL);
  printf("  the address was mapped after the decision: %s; stop reason %d trap %u address 0x%llx; embedder's handler called %d times\n",
         atomic_load(&OnceMapped) ? "yes" : "NO", Stop.reason, Stop.trap_number, (unsigned long long)Stop.fault_address, atomic_load(&OnceEmbedder));
  Check(atomic_load(&OnceMapped), "the hook ran between the decision and the handling");
  Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT && Stop.trap_number == 14 && Stop.fault_address == OnceTarget,
        "the fault decided at the first look is handled as the guest's page fault");
  Check(atomic_load(&OnceEmbedder) == 0, "and is not handed to the embedder's handler");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

const struct Subtest SentShapeSubtests[] = {
  {"rr-shared-region-write-handler", TestSharedWriteHandler, 0, NULL, NULL, 0},
  {"rr-shared-region-write-nohandler", TestSharedWriteNoHandler, 0, NULL, NULL, 0},
  {"rr-shared-region-read", TestSharedRead, 0, NULL, NULL, 0},
  {"rr-way2-kept-siginfo", TestWay2Kept, 0, NULL, NULL, 0},
  {"rr-way2-control", TestWay2Control, 0, NULL, NULL, 0},
  {"way2-kept-identical-repeat", TestWay2IdenticalRepeat, 0, NULL, NULL, 0},
  {"rv-nested-cap", TestNestedCap, 0, NULL, NULL, 0},
  {"nested-sigbus-many-pages", TestNestedBusMany, 0, NULL, NULL, 0},
  {"nested-sigbus-persistent", TestNestedBusPersistent, SIGBUS, "fexmac: fault inside the fault handler", NULL, 1},
  {"host-touches-sigbus-ignored", TestHostTouchesBusIgnored, 0, NULL, NULL, 0},
  {"host-past-end-sigbus-ignored", TestHostPastEndBusIgnored, SIGBUS, NULL, NULL, 1},
  {"host-none-sigbus-ignored", TestHostNoneBusIgnored, SIGBUS, NULL, NULL, 1},
  {"host-readonly-write-sigbus-ignored", TestHostReadOnlyWriteBusIgnored, SIGBUS, NULL, NULL, 1},
  {"host-jit-write-sigbus-ignored", TestHostJitWriteBusIgnored, SIGBUS, NULL, NULL, 1},
  {"rr-gone-row-ignored", TestGoneRowIgnored, 0, NULL, NULL, 0},
  {"gone-row-dense-ignored", TestGoneRowDenseIgnored, 0, NULL, NULL, 0},
  {"frame-unreadable-above-stack", TestFrameUnreadable, 0, NULL, NULL, 0},
  {"frame-unreadable-above-stack-way2", TestFrameUnreadableWay2, 0, NULL, NULL, 0},
  {"frame-lookalike-fault-way1", TestLookalikeWay1, SIGSEGV, NULL, NULL, 0},
  {"frame-lookalike-fault-way2", TestLookalikeWay2, 0, NULL, NULL, 64},
  {"interrupt-page-sigbus-while-writable", TestInterruptPageSent, 0, NULL, NULL, 0},
  {"guarded-read-of-guest-code", TestGuardedRead, 0, NULL, NULL, 0},
  {"shape-rule", TestShapeRule, 0, NULL, NULL, 0},
  {"shape-rule-trampoline", TestShapeRuleTrampoline, 0, NULL, NULL, 0},
  {"decision-once-handling-way1", TestDecisionOnceHandling, 0, NULL, NULL, 0},
  {"co-bus-on-unmapped", TestCoBusUnmapped, 0, NULL, NULL, 0},
  {"co-bus-on-unmapped-ignored", TestCoBusUnmappedIgnored, 0, NULL, NULL, 0},
  {"co-bus-on-null", TestCoBusNull, 0, NULL, NULL, 0},
  {"co-bus-on-null-ignored", TestCoBusNullIgnored, 0, NULL, NULL, 0},
  {"co-bus-on-shared-write", TestCoBusSharedWrite, 0, NULL, NULL, 0},
  {"co-bus-on-stack-guard", TestCoBusStackGuard, 0, NULL, NULL, 0},
  {"co-segv-on-none", TestCoSegvNone, 0, NULL, NULL, 0},
  {"co-segv-on-stack-tagged", TestCoSegvStackTagged, 0, NULL, NULL, 0},
  {"co-segv-on-stack-tagged-ignored", TestCoSegvStackTaggedIgnored, 0, NULL, NULL, 0},
  {"co-segv-on-shared-write", TestCoSegvSharedWrite, 0, NULL, NULL, 0},
  {"co-segv-on-shared-write-ignored", TestCoSegvSharedWriteIgnored, 0, NULL, NULL, 0},
  {"co-int-on-unmapped", TestCoIntUnmapped, 0, NULL, NULL, 0},
  {"co-int-on-unmapped-ignored", TestCoIntUnmappedIgnored, 0, NULL, NULL, 0},
  {"co-int-on-none", TestCoIntNone, 0, NULL, NULL, 0},
};
const size_t SentShapeSubtestCount = sizeof(SentShapeSubtests) / sizeof(SentShapeSubtests[0]);
