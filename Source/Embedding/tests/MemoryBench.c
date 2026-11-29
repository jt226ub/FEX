/* SPDX-License-Identifier: MIT */
/*
 * The cost of fexmac 2.4's calls: an announcement (fexmac_memory_changed) of 1 page and
 * of 1GB, the processing that follows (fexmac_memory_changed_wait), a limit
 * (fexmac_memory_limit) of 1 page and 1GB, and a write-watch round trip (a guest store
 * to a watched page, the embedder's handler lifting the limit, the store completing),
 * against the same round trip in native code with a raw mprotect. Prints the median and
 * a 95% interval of the mean over the trials. No assertion on timing.
 *
 *   fexmac_memory_bench [trials]       (runs at user-interactive QoS)
 */
#include "fexmac.h"

#include <math.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define P16K 0x4000ull
#define GB (1ull << 30)

static uint64_t Now(void) {
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
static int Compare(const void* A, const void* B) {
  const double X = *(const double*)A, Y = *(const double*)B;
  return X < Y ? -1 : X > Y;
}
static void Report(const char* What, double* Values, int N, const char* Unit) {
  double Sum = 0, Sq = 0;
  for (int i = 0; i < N; ++i) {
    Sum += Values[i];
  }
  const double Mean = Sum / N;
  for (int i = 0; i < N; ++i) {
    Sq += (Values[i] - Mean) * (Values[i] - Mean);
  }
  const double Half = N > 1 ? 1.96 * sqrt(Sq / (N - 1)) / sqrt(N) : 0;
  qsort(Values, (size_t)N, sizeof(double), Compare);
  printf("%-62s median %10.2f %s, mean %10.2f +- %.2f (95%%), n=%d\n", What, Values[N / 2], Unit, Mean, Half, N);
}

static uint8_t* Map(size_t Size) {
  void* P = mmap(NULL, Size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (P == MAP_FAILED) {
    perror("mmap");
    exit(2);
  }
  return P;
}

static fexmac_context* Context;
static uint8_t* Watched;
static int WatchCount;
static volatile int Hits;
static int UseLibrary = 1;
static void Handler(int Signal, siginfo_t* Info, void* Ucontext) {
  (void)Ucontext;
  uint8_t* A = Info->si_addr;
  if (A >= Watched && A < Watched + (size_t)WatchCount * P16K) {
    ++Hits;
    uint8_t* Page = (uint8_t*)((uintptr_t)A & ~(uintptr_t)(P16K - 1));
    if (UseLibrary) {
      fexmac_memory_limit(Context, (uint64_t)(uintptr_t)Page, P16K, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    } else {
      mprotect(Page, P16K, PROT_READ | PROT_WRITE);
    }
    return;
  }
  signal(Signal, SIG_DFL);
}

/* A guest loop that stores one byte into each of WatchCount pages, then hlt. */
static void WriteStoreLoop(uint8_t* Code, uint8_t* Pages, int Count) {
  uint8_t* P = Code;
  *P++ = 0x48;
  *P++ = 0xB9; /* mov rcx, Pages */
  uint64_t V = (uint64_t)(uintptr_t)Pages;
  memcpy(P, &V, 8);
  P += 8;
  *P++ = 0xBA; /* mov edx, Count */
  uint32_t C = (uint32_t)Count;
  memcpy(P, &C, 4);
  P += 4;
  uint8_t* Loop = P;
  const uint8_t Body[] = {0xC6, 0x01, 0x01,                   /* mov byte [rcx], 1 */
                          0x48, 0x81, 0xC1, 0x00, 0x40, 0x00, 0x00, /* add rcx, 0x4000 */
                          0xFF, 0xCA};                        /* dec edx */
  memcpy(P, Body, sizeof(Body));
  P += sizeof(Body);
  *P++ = 0x75;
  *P = (uint8_t)(int8_t)(Loop - (P + 1));
  ++P;
  *P++ = 0xF4;
}

static fexmac_stop RunFrom(fexmac_thread* Thread, uint64_t Rip, uint64_t Rsp) {
  fexmac_x86_state S;
  fexmac_x86_state_init(&S);
  fexmac_thread_get_state(Thread, &S);
  S.rip = Rip;
  S.gpr[4] = Rsp;
  fexmac_thread_set_state(Thread, &S);
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_run(Thread, &Stop);
  return Stop;
}

/* A guest thread that loops until told to stop, so that announcements have a running
 * thread to resynchronise. */
static uint8_t* SpinCode;
static uint8_t* SpinFlag;
static uint8_t* SpinStack;
static fexmac_thread* SpinThread;
static void* Spinner(void* Arg) {
  (void)Arg;
  RunFrom(SpinThread, (uint64_t)(uintptr_t)SpinCode, (uint64_t)(uintptr_t)SpinStack + 0x8000);
  return NULL;
}

int main(int argc, char** argv) {
  const int Trials = argc > 1 ? atoi(argv[1]) : 31;
  /* User-interactive QoS: on the M6 this is what reaches the Super cores (round 3 core map). */
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  double* V = calloc((size_t)Trials, sizeof(double));
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  Action.sa_sigaction = Handler;
  Action.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &Action, NULL);
  sigaction(SIGBUS, &Action, NULL);
  fexmac_install_fault_handlers();
  fexmac_config Config;
  fexmac_config_init(&Config);
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    fprintf(stderr, "context\n");
    return 2;
  }
  uint8_t* Code = Map(P16K);
  uint8_t* Stack = Map(0x10000);
  uint8_t* Big = Map(GB);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Code, P16K, 7);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Stack, 0x10000, 3);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Big, GB, 3);
  printf("fexmac_memory_bench: %d trials\n", Trials);

  for (int WithThread = 0; WithThread < 2; ++WithThread) {
    pthread_t T;
    if (WithThread) {
      SpinCode = Map(P16K);
      SpinFlag = Map(P16K);
      SpinStack = Map(0x10000);
      fexmac_memory_map(Context, (uint64_t)(uintptr_t)SpinCode, P16K, 7);
      fexmac_memory_map(Context, (uint64_t)(uintptr_t)SpinFlag, P16K, 3);
      fexmac_memory_map(Context, (uint64_t)(uintptr_t)SpinStack, 0x10000, 3);
      /* loop: cmp byte [rcx], 0; je loop; hlt   (rcx = flag) */
      uint8_t* P = SpinCode;
      *P++ = 0x48;
      *P++ = 0xB9;
      uint64_t F = (uint64_t)(uintptr_t)SpinFlag;
      memcpy(P, &F, 8);
      P += 8;
      const uint8_t Loop[] = {0x80, 0x39, 0x00, 0x74, 0xFB, 0xF4};
      memcpy(P, Loop, sizeof(Loop));
      fexmac_thread_create(Context, &SpinThread);
      pthread_create(&T, NULL, Spinner, NULL);
      usleep(100000);
    }
    const char* Suffix = WithThread ? " (1 guest thread looping)" : " (no guest thread running)";
    char Name[128];
    for (int Big1 = 0; Big1 < 2; ++Big1) {
      const uint64_t Address = Big1 ? (uint64_t)(uintptr_t)Big : (uint64_t)(uintptr_t)Code;
      const uint64_t Size = Big1 ? GB : P16K;
      for (int i = 0; i < Trials; ++i) {
        const uint64_t S = Now();
        for (int k = 0; k < 100; ++k) {
          fexmac_memory_changed(Context, Address, Size);
        }
        V[i] = (Now() - S) / 1000.0 / 100;
        fexmac_memory_changed_wait(Context);
      }
      snprintf(Name, sizeof(Name), "fexmac_memory_changed (mean of 100 calls), %s%s", Big1 ? "1GB" : "1 page", Suffix);
      Report(Name, V, Trials, "us");
      for (int i = 0; i < Trials; ++i) {
        const uint64_t S = Now();
        fexmac_memory_changed(Context, Address, Size);
        fexmac_memory_changed_wait(Context);
        V[i] = (Now() - S) / 1000.0;
      }
      snprintf(Name, sizeof(Name), "  + fexmac_memory_changed_wait, %s%s", Big1 ? "1GB" : "1 page", Suffix);
      Report(Name, V, Trials, "us");
      if (!WithThread) {
        for (int i = 0; i < Trials; ++i) {
          const uint64_t S = Now();
          fexmac_memory_limit(Context, Address, Size, FEXMAC_PROT_READ);
          V[i] = (Now() - S) / 1000.0;
          fexmac_memory_limit(Context, Address, Size, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
        }
        snprintf(Name, sizeof(Name), "fexmac_memory_limit(R), %s", Big1 ? "1GB" : "1 page");
        Report(Name, V, Trials, "us");
        for (int i = 0; i < Trials; ++i) {
          const uint64_t S = Now();
          mprotect((void*)(uintptr_t)Address, Size, PROT_READ);
          V[i] = (Now() - S) / 1000.0;
          mprotect((void*)(uintptr_t)Address, Size, PROT_READ | PROT_WRITE);
        }
        snprintf(Name, sizeof(Name), "  raw mprotect(R) for comparison, %s", Big1 ? "1GB" : "1 page");
        Report(Name, V, Trials, "us");
      }
    }
    if (WithThread) {
      *(volatile uint8_t*)SpinFlag = 1;
      pthread_join(T, NULL);
      fexmac_thread_destroy(SpinThread);
    }
  }

  /* Write-watch round trip. */
  WatchCount = 256;
  Watched = Map((size_t)WatchCount * P16K);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Watched, (uint64_t)WatchCount * P16K, 3);
  WriteStoreLoop(Code, Watched, WatchCount);
  fexmac_thread* Thread;
  fexmac_thread_create(Context, &Thread);
  RunFrom(Thread, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000); /* translate */
  for (int Mode = 0; Mode < 3; ++Mode) {
    for (int i = 0; i < Trials; ++i) {
      if (Mode == 1) {
        fexmac_memory_limit(Context, (uint64_t)(uintptr_t)Watched, (uint64_t)WatchCount * P16K, FEXMAC_PROT_READ);
      } else if (Mode == 2) {
        mprotect(Watched, (size_t)WatchCount * P16K, PROT_READ);
      }
      Hits = 0;
      uint64_t S;
      if (Mode == 2) {
        S = Now();
        for (int K = 0; K < WatchCount; ++K) {
          ((volatile uint8_t*)Watched)[(size_t)K * P16K] = 1;
        }
      } else {
        S = Now();
        RunFrom(Thread, (uint64_t)(uintptr_t)Code, (uint64_t)(uintptr_t)Stack + 0x8000);
      }
      V[i] = (Now() - S) / 1000.0 / WatchCount;
      if (Mode && Hits != WatchCount) {
        fprintf(stderr, "mode %d: %d hits, expected %d\n", Mode, Hits, WatchCount);
        return 1;
      }
    }
    UseLibrary = Mode != 2 ? 1 : 0;
    if (Mode == 1) {
      UseLibrary = 0; /* next mode: native */
    }
    Report(Mode == 0   ? "guest store per page, no watch (run included)"
           : Mode == 1 ? "guest store per page, watched (fault, handler, limit lifted)"
                       : "native store per page, raw mprotect watch (fault, handler, mprotect)",
           V, Trials, "us");
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
  return 0;
}
