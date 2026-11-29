/* SPDX-License-Identifier: MIT */
/*
 * fexmac_hostcall_bench: the cost of one guest-to-host call by each candidate mechanism,
 * of a nested guest call, of fexmac_thread_call, and of a native arm64 call.
 *
 *   fexmac_hostcall_bench --case NAME [--core super|performance|efficiency|default]
 *                         [--calls N] [--reps R] [--tso on|off]
 *
 * Cases:
 *   native        an indirect call to an empty arm64 function (not inlined)
 *   d-empty       a host-call point (fexmac_host_call_add), host function returns at once
 *   d-six         the host function reads the six integer arguments and returns their sum
 *   d-fpdiff      d-empty with the guest's MXCSR different from the host's mode (FZ, DAZ)
 *   d-getstate    the host function calls fexmac_thread_get_state (the full state copy)
 *   d-nested      the host function makes a nested fexmac_thread_call of a guest `ret`
 *   call-top      fexmac_thread_call of a guest `ret` from the host, top level
 *   a-syscall     a stub `mov eax, 0x7fff; syscall; ret`; the system call callback reads the
 *                 arguments with get_state and returns their sum in rax with set_state
 *   b-noexec      the call target is registered non-executable: fexmac_thread_run returns
 *                 a fetch fault; the embedder reads the state, pops the return address,
 *                 sets rax and runs again
 *
 * The guest loop is: loop { mov rdi..r9; call [slot]; dec r12; jnz }; hlt. Prints the
 * median, minimum and maximum nanoseconds per call over R repetitions (after one warm-up)
 * and the CPU numbers the measuring thread was seen on (pthread_cpu_number_np).
 *
 * --core: super runs the measuring thread at user-interactive QoS; performance at utility
 * QoS with two user-interactive spinning threads occupying the Super cores; efficiency at
 * background QoS while the creating thread polls (a creator blocked in pthread_join would
 * lend its priority). This is round 3's method (round-3-M6-core-map.md); the CPU numbers
 * printed say where the work ran.
 */
#include "fexmac.h"

#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7 };

static const char* Case = "d-empty";
static int TsoOff; /* --tso off: TSOENABLED=0 (no ordering emulation, so no boundary barriers) */
static unsigned long Calls = 200000, Reps = 11;
static uint64_t CpusSeen;
static uint64_t Count;
static atomic_int Stop;

static void SeeCpu(void) {
  if ((++Count & 1023) == 0) {
    size_t Cpu;
    if (pthread_cpu_number_np(&Cpu) == 0 && Cpu < 64) {
      CpusSeen |= 1ull << Cpu;
    }
  }
}

__attribute__((noinline)) static uint64_t NativeEmpty(uint64_t A) {
  __asm__ volatile("" ::: "memory");
  return A;
}

static uint64_t ReturnFunction; /* guest `ret` */
static fexmac_thread* TheThread;

static fexmac_host_call_action EmptyHost(fexmac_thread* Thread, fexmac_host_call* Call, void* User) {
  (void)Thread;
  (void)User;
  (void)Call;
  SeeCpu();
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action SixHost(fexmac_thread* Thread, fexmac_host_call* Call, void* User) {
  (void)Thread;
  (void)User;
  SeeCpu();
  Call->rax = Call->args[0] + Call->args[1] + Call->args[2] + Call->args[3] + Call->args[4] + Call->args[5];
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action GetStateHost(fexmac_thread* Thread, fexmac_host_call* Call, void* User) {
  (void)User;
  SeeCpu();
  fexmac_x86_state S;
  fexmac_x86_state_init(&S);
  fexmac_thread_get_state(Thread, &S);
  Call->rax = S.gpr[RDI] + S.gpr[RSI];
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action NestedHost(fexmac_thread* Thread, fexmac_host_call* Call, void* User) {
  (void)User;
  SeeCpu();
  fexmac_guest_call C;
  fexmac_guest_call_init(&C);
  C.function = ReturnFunction;
  fexmac_stop S;
  fexmac_stop_init(&S);
  fexmac_thread_call(Thread, &C, &S);
  Call->rax = S.reason;
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_syscall_action SyscallHost(fexmac_thread* Thread, void* User) {
  (void)User;
  SeeCpu();
  fexmac_x86_state S;
  fexmac_x86_state_init(&S);
  fexmac_thread_get_state(Thread, &S);
  if ((S.gpr[RAX] & 0xFFFF) == 0x7FFF) {
    S.gpr[RAX] = S.gpr[RDI] + S.gpr[RSI] + S.gpr[RDX] + S.gpr[10] + S.gpr[8] + S.gpr[9];
    fexmac_thread_set_state(Thread, &S);
  }
  return FEXMAC_SYSCALL_RESUME;
}

static int Compare(const void* A, const void* B) {
  const double X = *(const double*)A, Y = *(const double*)B;
  return X < Y ? -1 : X > Y;
}

static void Emit(uint8_t** P, const char* Hex) {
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

static double Results[1000];

/* --case reach-points: N points registered as one range, each reached once (a fresh
 * process's first calls into every import): the translations made and the time, which
 * is what every launch pays for them (a point's own translation is never cached). */
static int ReachPoints(unsigned long N) {
  fexmac_install_fault_handlers();
  fexmac_config Config;
  fexmac_config_init(&Config);
  fexmac_context* Context = NULL;
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    return 3;
  }
  uint8_t* Mem = mmap(NULL, 0x40000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const size_t HoleSize = (N * 16 + 0x3FFF) & ~(size_t)0x3FFF;
  uint8_t* Hole = mmap(NULL, HoleSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const uint64_t Base = (uint64_t)(uintptr_t)Mem, First = (uint64_t)(uintptr_t)Hole;
  fexmac_host_call_add_range(Context, First, 16, N, EmptyHost, NULL);
  /* rbx = First; loop r12 times { call rbx; add rbx, 16 }; hlt */
  uint8_t* P = Mem;
  Emit(&P, "48 bb");
  memcpy(P, &First, 8);
  P += 8;
  uint8_t* Top = P;
  Emit(&P, "ff d3 48 83 c3 10 49 ff cc 0f 85");
  const int32_t Back = (int32_t)((uint64_t)(uintptr_t)Top - ((uint64_t)(uintptr_t)P + 4));
  memcpy(P, &Back, 4);
  P += 4;
  Emit(&P, "f4");
  fexmac_memory_map(Context, Base, 0x40000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
  fexmac_thread* T = NULL;
  fexmac_thread_create(Context, &T);
  fexmac_x86_state S;
  fexmac_x86_state_init(&S);
  fexmac_thread_get_state(T, &S);
  S.rip = Base;
  S.gpr[RSP] = Base + 0x40000 - 64;
  S.gpr[12] = N;
  fexmac_thread_set_state(T, &S);
  fexmac_stop St;
  fexmac_stop_init(&St);
  const uint64_t T0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  fexmac_thread_run(T, &St);
  const uint64_t T1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
  fexmac_translation_counters C;
  fexmac_translation_counters_init(&C);
  fexmac_context_get_counters(Context, &C);
  printf("reach-points: %lu points reached once: %.1f ms, %llu translations made (%.2f us per point), stop %d\n", N, (T1 - T0) / 1e6,
         (unsigned long long)C.blocks_compiled, (T1 - T0) / 1e3 / N, St.reason);
  fexmac_thread_destroy(T);
  fexmac_context_destroy(Context);
  return 0;
}

static int Measure(void) {
  fexmac_install_fault_handlers();
  fexmac_config Config;
  fexmac_config_init(&Config);
  const int IsSyscall = !strcmp(Case, "a-syscall");
  const int IsNoExec = !strcmp(Case, "b-noexec");
  if (IsSyscall) {
    Config.syscall = SyscallHost;
  }
  static const fexmac_option Off[] = {{"TSOENABLED", "0"}};
  if (TsoOff) {
    Config.options = Off;
    Config.option_count = 1;
  }
  fexmac_context* Context = NULL;
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    return 3;
  }
  uint8_t* Mem = mmap(NULL, 0x40000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t* Hole = mmap(NULL, 0x10000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memset(Mem, 0xCC, 0x40000);
  /* guest code at Mem, slot at Mem+0x1000, stub at Mem+0x2000, ret at Mem+0x2100, data
   * at Mem+0x8000 (non-executable for b-noexec), stack at the top. */
  const uint64_t Base = (uint64_t)(uintptr_t)Mem;
  uint64_t Target = (uint64_t)(uintptr_t)Hole + 0x40;
  if (IsSyscall) {
    Target = Base + 0x2000;
    uint8_t* S = Mem + 0x2000;
    Emit(&S, "b8 ff 7f 00 00 49 89 ca 0f 05 c3"); /* mov eax, 0x7fff; mov r10, rcx; syscall; ret */
  } else if (IsNoExec) {
    Target = Base + 0x8000;
  }
  memcpy(Mem + 0x1000, &Target, 8);
  Mem[0x2100] = 0xC3;
  ReturnFunction = Base + 0x2100;
  uint8_t* P = Mem;
  Emit(&P, "0f ae 13"); /* ldmxcsr [rbx] */
  uint8_t* Top = P;
  Emit(&P, "bf 01 00 00 00 be 02 00 00 00 ba 03 00 00 00 b9 04 00 00 00 41 b8 05 00 00 00 41 b9 06 00 00 00");
  Emit(&P, "ff 15");
  const int32_t Disp = (int32_t)((Base + 0x1000) - ((uint64_t)(uintptr_t)P + 4));
  memcpy(P, &Disp, 4);
  P += 4;
  Emit(&P, "49 ff cc 0f 85");
  const int32_t Back = (int32_t)((uint64_t)(uintptr_t)Top - ((uint64_t)(uintptr_t)P + 4));
  memcpy(P, &Back, 4);
  P += 4;
  Emit(&P, "f4");
  uint32_t MXCSR = !strcmp(Case, "d-fpdiff") ? 0x9FC0 : 0x1F80;
  memcpy(Mem + 0x1800, &MXCSR, 4);

  if (IsNoExec || !strcmp(Case, "call-top") || !strncmp(Case, "d-", 2)) {
    fexmac_memory_map(Context, Base, 0x8000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC);
    fexmac_memory_map(Context, Base + 0x8000, 0x38000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  }
  fexmac_host_fn Fn = !strcmp(Case, "d-six") ? SixHost : !strcmp(Case, "d-getstate") ? GetStateHost : !strcmp(Case, "d-nested") ? NestedHost : EmptyHost;
  if (!strncmp(Case, "d-", 2)) {
    fexmac_host_call_add(Context, Target, Fn, NULL);
  }
  if (fexmac_thread_create(Context, &TheThread) != FEXMAC_OK) {
    return 4;
  }
  for (unsigned long r = 0; r <= Reps; ++r) {
    fexmac_x86_state S;
    fexmac_x86_state_init(&S);
    fexmac_thread_get_state(TheThread, &S);
    S.rip = Base;
    S.gpr[RSP] = Base + 0x40000 - 64;
    S.gpr[RBX] = Base + 0x1800;
    S.gpr[12] = Calls;
    fexmac_thread_set_state(TheThread, &S);
    fexmac_stop St;
    fexmac_stop_init(&St);
    const uint64_t T0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!strcmp(Case, "native")) {
      uint64_t (*volatile Fp)(uint64_t) = NativeEmpty;
      uint64_t Sum = 0;
      for (unsigned long i = 0; i < Calls; ++i) {
        Sum += Fp(i);
      }
      SeeCpu();
      __asm__ volatile("" ::"r"(Sum));
    } else if (!strcmp(Case, "call-top")) {
      for (unsigned long i = 0; i < Calls; ++i) {
        fexmac_guest_call C;
        fexmac_guest_call_init(&C);
        C.function = ReturnFunction;
        if (fexmac_thread_call(TheThread, &C, &St) != FEXMAC_OK || St.reason != FEXMAC_STOP_RETURNED) {
          fprintf(stderr, "call failed (%d)\n", St.reason);
          return 5;
        }
        SeeCpu();
      }
    } else {
      for (;;) {
        if (fexmac_thread_run(TheThread, &St) != FEXMAC_OK) {
          return 5;
        }
        if (St.reason == FEXMAC_STOP_HALT) {
          break;
        }
        if (IsNoExec && St.reason == FEXMAC_STOP_GUEST_FAULT && St.access == FEXMAC_ACCESS_EXECUTE) {
          /* Emulate the call: the host function, then the return. */
          SeeCpu();
          fexmac_x86_state G;
          fexmac_x86_state_init(&G);
          fexmac_thread_get_state(TheThread, &G);
          uint64_t Ret;
          memcpy(&Ret, (void*)(uintptr_t)G.gpr[RSP], 8);
          G.gpr[RAX] = G.gpr[RDI] + G.gpr[RSI];
          G.rip = Ret;
          G.gpr[RSP] += 8;
          fexmac_thread_set_state(TheThread, &G);
          continue;
        }
        fprintf(stderr, "unexpected stop %d at %#llx\n", St.reason, (unsigned long long)St.instruction_address);
        return 6;
      }
    }
    const uint64_t T1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (r > 0) {
      Results[r - 1] = (double)(T1 - T0) / (double)Calls;
    }
  }
  fexmac_thread_destroy(TheThread);
  fexmac_context_destroy(Context);
  return 0;
}

static int Status = -1;
static void* Worker(void* Arg) {
  (void)Arg;
  Status = Measure();
  atomic_store(&Stop, 1);
  return NULL;
}
static void* Blocker(void* Arg) {
  (void)Arg;
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  volatile uint64_t X = 0;
  while (!atomic_load(&Stop)) {
    ++X;
  }
  return NULL;
}

int main(int argc, char** argv) {
  const char* Core = "default";
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--case")) {
      Case = argv[i + 1];
    } else if (!strcmp(argv[i], "--core")) {
      Core = argv[i + 1];
    } else if (!strcmp(argv[i], "--calls")) {
      Calls = strtoul(argv[i + 1], NULL, 0);
    } else if (!strcmp(argv[i], "--reps")) {
      Reps = strtoul(argv[i + 1], NULL, 0);
    } else if (!strcmp(argv[i], "--tso")) {
      TsoOff = !strcmp(argv[i + 1], "off");
    }
  }
  if (Reps < 1 || Reps > 999 || Calls < 1) {
    return 2;
  }
  if (!strcmp(Case, "reach-points")) {
    return ReachPoints(Calls);
  }
  pthread_attr_t Attr;
  pthread_attr_init(&Attr);
  pthread_attr_setstacksize(&Attr, 8 << 20);
  qos_class_t Class = QOS_CLASS_DEFAULT;
  pthread_t Blockers[2];
  int BlockerCount = 0;
  if (!strcmp(Core, "super")) {
    Class = QOS_CLASS_USER_INTERACTIVE;
  } else if (!strcmp(Core, "performance")) {
    Class = QOS_CLASS_UTILITY;
    for (; BlockerCount < 2; ++BlockerCount) {
      pthread_create(&Blockers[BlockerCount], NULL, Blocker, NULL);
    }
  } else if (!strcmp(Core, "efficiency")) {
    Class = QOS_CLASS_BACKGROUND;
  }
  pthread_attr_set_qos_class_np(&Attr, Class, 0);
  pthread_t T;
  pthread_create(&T, &Attr, Worker, NULL);
  /* Poll rather than join: a joining creator lends the worker its priority. */
  while (!atomic_load(&Stop)) {
    usleep(2000);
  }
  pthread_join(T, NULL);
  for (int i = 0; i < BlockerCount; ++i) {
    pthread_join(Blockers[i], NULL);
  }
  if (Status != 0) {
    fprintf(stderr, "measurement failed: %d\n", Status);
    return Status;
  }
  qsort(Results, Reps, sizeof(double), Compare);
  printf("case %s%s, core %s, %lu calls x %lu reps: median %.1f ns, min %.1f, max %.1f; CPUs seen:", Case, TsoOff ? " (tso off)" : "", Core, Calls, Reps, Results[Reps / 2], Results[0],
         Results[Reps - 1]);
  for (int c = 0; c < 64; ++c) {
    if (CpusSeen & (1ull << c)) {
      printf(" %d", c);
    }
  }
  printf("\n");
  return 0;
}
