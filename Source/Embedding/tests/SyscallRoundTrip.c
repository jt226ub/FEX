/* SPDX-License-Identifier: MIT */
/*
 * fexmac_syscall_bench: the cost of one system call round trip (guest `syscall`, the
 * embedder's callback returning RESUME, back into translated code), which is the hot
 * path the floating-point mode switch at the boundary sits on.
 *
 *   fexmac_syscall_bench [--qos user-interactive|utility|background] [--calls N] [--reps R] [--mxcsr V]
 *
 * Prints the median, minimum and maximum nanoseconds per round trip over R repetitions of
 * N calls, and the CPU numbers the guest thread was seen on (pthread_cpu_number_np, once
 * every 4096 calls). The guest loop is: ldmxcsr; loop { syscall; dec r12; jnz }. The
 * guest's MXCSR is 0x9FC0 (flush-to-zero and denormals-are-zero, a mode other than the
 * host's, so every round trip switches FPCR twice) unless --mxcsr gives another.
 */
#include "fexmac.h"

#include <pthread.h>
#include <pthread/qos.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

/* ldmxcsr [rbx]; .s: syscall; dec r12; jnz .s; hlt */
static const uint8_t Loop[] = {0x0F, 0xAE, 0x13, 0x0F, 0x05, 0x49, 0xFF, 0xCC, 0x75, 0xF9, 0xF4};

static uint64_t CpusSeen;
static uint64_t Count;

static fexmac_syscall_action Empty(fexmac_thread* Thread, void* User) {
  (void)Thread;
  (void)User;
  if ((++Count & 4095) == 0) {
    size_t Cpu;
    if (pthread_cpu_number_np(&Cpu) == 0 && Cpu < 64) {
      CpusSeen |= 1ull << Cpu;
    }
  }
  return FEXMAC_SYSCALL_RESUME;
}

static int Compare(const void* A, const void* B) {
  const double X = *(const double*)A, Y = *(const double*)B;
  return X < Y ? -1 : X > Y;
}

int main(int argc, char** argv) {
  unsigned long Calls = 200000, Reps = 11;
  const char* Qos = "default";
  uint32_t MXCSR = 0x9FC0;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--calls")) {
      Calls = strtoul(argv[i + 1], NULL, 0);
    } else if (!strcmp(argv[i], "--mxcsr")) {
      MXCSR = (uint32_t)strtoul(argv[i + 1], NULL, 0);
    } else if (!strcmp(argv[i], "--reps")) {
      Reps = strtoul(argv[i + 1], NULL, 0);
    } else if (!strcmp(argv[i], "--qos")) {
      Qos = argv[i + 1];
      qos_class_t Class = !strcmp(Qos, "user-interactive") ? QOS_CLASS_USER_INTERACTIVE :
                          !strcmp(Qos, "utility")          ? QOS_CLASS_UTILITY :
                          !strcmp(Qos, "background")       ? QOS_CLASS_BACKGROUND :
                                                             QOS_CLASS_DEFAULT;
      pthread_set_qos_class_self_np(Class, 0);
    }
  }
  if (Reps < 1 || Reps > 1000 || Calls < 1) {
    return 2;
  }
  fexmac_install_fault_handlers();
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.syscall = Empty;
  fexmac_context* Context = NULL;
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    return 3;
  }
  uint8_t* Mem = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  memcpy(Mem, Loop, sizeof Loop);
  memcpy(Mem + 0x1000, &MXCSR, 4);
  fexmac_thread* Thread = NULL;
  if (fexmac_thread_create(Context, &Thread) != FEXMAC_OK) {
    return 4;
  }
  double* Ns = calloc(Reps, sizeof(double));
  for (unsigned long r = 0; r <= Reps; ++r) {
    fexmac_x86_state S;
    fexmac_x86_state_init(&S);
    fexmac_thread_get_state(Thread, &S);
    S.rip = (uint64_t)Mem;
    S.gpr[4] = (uint64_t)(Mem + 0x10000 - 64);
    S.gpr[3] = (uint64_t)(Mem + 0x1000);
    S.gpr[12] = Calls;
    fexmac_thread_set_state(Thread, &S);
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    const uint64_t T0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (fexmac_thread_run(Thread, &Stop) != FEXMAC_OK || Stop.reason != FEXMAC_STOP_HALT) {
      fprintf(stderr, "run failed (reason %d)\n", Stop.reason);
      return 5;
    }
    const uint64_t T1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (r > 0) { /* the first repetition translates and warms up */
      Ns[r - 1] = (double)(T1 - T0) / (double)Calls;
    }
  }
  qsort(Ns, Reps, sizeof(double), Compare);
  printf("syscall round trip, qos %s, guest mxcsr 0x%x, %lu calls x %lu reps: median %.1f ns, min %.1f, max %.1f; CPUs seen:", Qos, MXCSR, Calls, Reps, Ns[Reps / 2], Ns[0],
         Ns[Reps - 1]);
  for (int c = 0; c < 64; ++c) {
    if (CpusSeen & (1ull << c)) {
      printf(" %d", c);
    }
  }
  printf("\n");
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
  return 0;
}
