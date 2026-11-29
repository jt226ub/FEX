/* SPDX-License-Identifier: MIT */
/*
 * fexmac_startup_bench: how long a caller waits when guest threads enter new code at
 * once (round 5, 1c). A measurement, not a pass/fail test; the guest and the full set of
 * runs come from Scripts/macos_startup_bench.py (read its description first).
 *
 *   fexmac_startup_bench --image guest.bin --mb M [--threads N] [--code distinct|same]
 *                        [--copies K] [--processes P] [--core fast|efficiency|default]
 *                        [--cache DIR] [--option NAME=VALUE]... [--no-host-call]
 *
 * The guest is a chain of functions (guest.bin, with offsets.txt beside it); running
 * the first n of them runs about M MiB of guest code once. Each guest thread runs the
 * chain from its own copy of the image (--code distinct: copy t at its own address, so
 * every thread translates its own code) or all from copy 0 (--code same: the threads
 * race for the same blocks). --copies K: each thread runs K copies one after the other
 * (--threads 1 --copies 8 is the same total work as 8 threads with distinct code, on one
 * thread). --processes P: P processes of this program, one thread each, copy p each.
 *
 * Printed: the first run (every block translated once, and run) as the time from the
 * moment all threads are released until the last one halts, each thread's own time; the
 * second run of the same chain on the same threads (everything already translated
 * unless the code buffer was full and started again) as the time running alone; the
 * blocks compiled and loaded from the code cache; and the CPUs each thread was seen on
 * (at a host-call point every 256th function; E = CPUs 0-5, S = 6-7, P = 8-11 on the
 * M6; with --no-host-call no host-call point is registered, the guest's call there runs a
 * `ret`, and only the CPUs seen at the start and end are recorded). Every checksum is compared with the arm64 build of the same C (guest-native
 * beside the image), so a run that did not really execute the code fails.
 *
 * --core fast: user-interactive QoS for every guest thread (Super and Performance cores
 * first); efficiency: background QoS, the creating thread polling instead of joining (a
 * joining creator lends its priority); default: neither.
 */
#include "fexmac.h"

#include <errno.h>
#include <libgen.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <pthread/spawn.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char** environ;

enum { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7 };
enum { MAX_THREADS = 64 };

static const uint64_t CopyBase = 0x40000000000ull;  /* copy t at CopyBase + t * CopyStride */
static const uint64_t CopyStride = 0x100000000ull;
static const uint64_t HostCallPage = 0x30000000000ull;
static const size_t ScratchSize = 65536 + 16384;    /* the guest's 64K scratch area, its result slot */
static const size_t StackSize = 1 << 20;

static uint8_t* Image;
static size_t ImageSize;
static uint64_t EntryOffset;
static uint64_t* Offsets;
static size_t OffsetCount;
static unsigned Threads = 1, Copies = 1, Processes = 0, CopyIndex = 0;
static int SameCode;
static const char* Core = "default";
static const char* CacheDir;
static int NoHostCall;
static const char* Options[32][2];
static size_t OptionCount;
static uint64_t Functions;
static double MiB;
static fexmac_context* Context;

struct Worker {
  unsigned Index;
  fexmac_thread* Thread;
  uint8_t* Scratch;
  uint8_t* Stack;
  uint64_t Checksum[16];
  double Start, First, Second; /* seconds: release, end of first run, end of second run */
  uint64_t Cpus;
  int Failed;
};
static struct Worker Workers[MAX_THREADS];
static atomic_int Ready, Go, Done;

static double Now(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (double)T.tv_sec + T.tv_nsec * 1e-9;
}

static void Die(const char* What) {
  fprintf(stderr, "fexmac_startup_bench: %s\n", What);
  exit(2);
}

static void SeeCpu(struct Worker* W) {
  size_t Cpu;
  if (pthread_cpu_number_np(&Cpu) == 0 && Cpu < 64) {
    W->Cpus |= 1ull << Cpu;
  }
}

static fexmac_host_call_action HostCall(fexmac_thread* Thread, fexmac_host_call* Call, void* User) {
  (void)Call;
  (void)User;
  SeeCpu((struct Worker*)fexmac_thread_get_user_data(Thread));
  return FEXMAC_HOST_CALL_RETURN;
}

static uint64_t CopyAddress(unsigned Copy) {
  return CopyBase + Copy * CopyStride;
}

static uint64_t Seed(unsigned Thread, unsigned Copy) {
  return 1000 + Thread * 16 + Copy;
}

/* Runs the chain on copies [first, first + Copies) and records the checksums. */
static int RunChain(struct Worker* W, unsigned FirstCopy) {
  for (unsigned c = 0; c < Copies; ++c) {
    const unsigned Copy = SameCode ? 0 : FirstCopy + c;
    memset(W->Scratch, 0, ScratchSize);
    fexmac_x86_state S;
    fexmac_x86_state_init(&S);
    fexmac_thread_get_state(W->Thread, &S);
    S.rip = CopyAddress(Copy) + EntryOffset;
    S.gpr[RSP] = (uint64_t)(W->Stack + StackSize - 64);
    S.gpr[RDI] = Seed(W->Index, c);
    S.gpr[RSI] = Functions;
    S.gpr[RDX] = (uint64_t)W->Scratch;
    S.gpr[RCX] = (uint64_t)(W->Scratch + 65536 + 256);
    fexmac_thread_set_state(W->Thread, &S);
    fexmac_stop Stop;
    fexmac_stop_init(&Stop);
    if (fexmac_thread_run(W->Thread, &Stop) != FEXMAC_OK || Stop.reason != FEXMAC_STOP_HALT) {
      fprintf(stderr, "thread %u copy %u: stop reason %d at 0x%llx\n", W->Index, Copy, (int)Stop.reason, (unsigned long long)Stop.instruction_address);
      return 1;
    }
    uint64_t Value;
    memcpy(&Value, W->Scratch + 65536 + 256, 8);
    if (c < 16) {
      W->Checksum[c] = Value;
    }
  }
  return 0;
}

static void* WorkerMain(void* Arg) {
  struct Worker* W = Arg;
  if (fexmac_thread_create(Context, &W->Thread) != FEXMAC_OK) {
    Die("fexmac_thread_create");
  }
  fexmac_thread_set_user_data(W->Thread, W);
  SeeCpu(W);
  atomic_fetch_add(&Ready, 1);
  while (atomic_load(&Go) < 1) {
  }
  W->Failed |= RunChain(W, W->Index * Copies);
  W->First = Now();
  SeeCpu(W);
  atomic_fetch_add(&Done, 1);
  while (atomic_load(&Go) < 2) {
  }
  W->Failed |= RunChain(W, W->Index * Copies);
  W->Second = Now();
  atomic_fetch_add(&Done, 1);
  return NULL;
}

static void LoadImage(const char* Path) {
  FILE* F = fopen(Path, "rb");
  if (!F) {
    Die("cannot open the image");
  }
  fseek(F, 0, SEEK_END);
  ImageSize = (size_t)ftell(F);
  fseek(F, 0, SEEK_SET);
  Image = malloc(ImageSize);
  if (!Image || fread(Image, 1, ImageSize, F) != ImageSize) {
    Die("cannot read the image");
  }
  fclose(F);
  char Dir[4096], Name[4200];
  snprintf(Dir, sizeof Dir, "%s", Path);
  snprintf(Name, sizeof Name, "%s/offsets.txt", dirname(Dir));
  F = fopen(Name, "r");
  if (!F) {
    Die("cannot open offsets.txt beside the image");
  }
  size_t Cap = 1 << 16;
  Offsets = malloc(Cap * sizeof(uint64_t));
  unsigned long long V;
  if (fscanf(F, "%llu", &V) != 1) {
    Die("offsets.txt is empty");
  }
  EntryOffset = V;
  while (fscanf(F, "%llu", &V) == 1) {
    if (OffsetCount == Cap) {
      Cap *= 2;
      Offsets = realloc(Offsets, Cap * sizeof(uint64_t));
    }
    Offsets[OffsetCount++] = V;
  }
  fclose(F);
}

/* The first n functions that make at least `mb` MiB of code. */
static void ChooseFunctions(double Mb) {
  const uint64_t Want = (uint64_t)(Mb * 1048576.0);
  for (Functions = 1; Functions < OffsetCount; ++Functions) {
    if (Offsets[Functions] - Offsets[0] >= Want) {
      break;
    }
  }
  const uint64_t End = Functions < OffsetCount ? Offsets[Functions] : Offsets[OffsetCount - 1];
  MiB = (double)(End - Offsets[0]) / 1048576.0;
  if (Offsets[OffsetCount - 1] - Offsets[0] < Want) {
    Die("the image is smaller than --mb");
  }
}

static void MapCopy(unsigned Copy) {
  const uint64_t Address = CopyAddress(Copy);
  const size_t Size = (ImageSize + 16383) & ~(size_t)16383;
  void* M = mmap((void*)Address, Size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
  if (M != (void*)Address) {
    Die("cannot map a copy of the image");
  }
  memcpy(M, Image, ImageSize);
  if (mprotect(M, Size, PROT_READ) != 0 || fexmac_memory_map(Context, Address, Size, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC) != FEXMAC_OK) {
    Die("cannot register a copy of the image");
  }
}

static uint8_t* MapData(size_t Size) {
  void* M = mmap(NULL, Size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (M == MAP_FAILED || fexmac_memory_map(Context, (uint64_t)M, Size, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE) != FEXMAC_OK) {
    Die("cannot map guest data");
  }
  return M;
}

static void CreateContext(void) {
  fexmac_install_fault_handlers();
  static fexmac_option Opt[32];
  for (size_t i = 0; i < OptionCount; ++i) {
    Opt[i].name = Options[i][0];
    Opt[i].value = Options[i][1];
  }
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.options = Opt;
  Config.option_count = OptionCount;
  if (CacheDir) {
    Config.code_cache_enabled = 1;
    Config.code_cache_directory = CacheDir;
  }
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    Die("fexmac_context_create");
  }
  void* P = mmap((void*)HostCallPage, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
  if (P == (void*)HostCallPage) {
    *(volatile uint8_t*)P = 0xC3; /* ret: with --no-host-call, the guest's calls there return at once */
  }
  if (P != (void*)HostCallPage || fexmac_memory_map(Context, HostCallPage, 16384, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC) != FEXMAC_OK ||
      (!NoHostCall && fexmac_host_call_add(Context, HostCallPage, HostCall, NULL) != FEXMAC_OK)) {
    Die("cannot set up the host-call point");
  }
}

static char CoreLetter(unsigned Cpu) {
  return Cpu <= 5 ? 'E' : Cpu <= 7 ? 'S' : 'P';
}

static void PrintCpus(uint64_t Mask, char* Out, size_t Size) {
  size_t N = 0;
  Out[0] = 0;
  for (unsigned c = 0; c < 64 && N + 8 < Size; ++c) {
    if (Mask & (1ull << c)) {
      N += (size_t)snprintf(Out + N, Size - N, "%s%u%c", N ? "," : "", c, CoreLetter(c));
    }
  }
}

/* The arm64 build's checksums for the seeds used; 0 if they all match. */
static int CheckSums(const char* ImagePath, unsigned Count, const unsigned* ThreadIndex) {
  char Dir[4096], Cmd[16384];
  snprintf(Dir, sizeof Dir, "%s", ImagePath);
  int N = snprintf(Cmd, sizeof Cmd, "'%s/guest-native' %llu", dirname(Dir), (unsigned long long)Functions);
  for (unsigned i = 0; i < Count; ++i) {
    for (unsigned c = 0; c < Copies && c < 16; ++c) {
      N += snprintf(Cmd + N, sizeof Cmd - (size_t)N, " %llu", (unsigned long long)Seed(ThreadIndex[i], c));
    }
  }
  FILE* P = popen(Cmd, "r");
  if (!P) {
    return 1;
  }
  int Bad = 0;
  for (unsigned i = 0; i < Count; ++i) {
    for (unsigned c = 0; c < Copies && c < 16; ++c) {
      unsigned long long S, V;
      if (fscanf(P, "%llu %llx", &S, &V) != 2 || S != Seed(ThreadIndex[i], c) || V != Workers[i].Checksum[c]) {
        fprintf(stderr, "checksum of thread %u copy %u: 0x%llx, the arm64 build gives 0x%llx\n", ThreadIndex[i], c,
                (unsigned long long)Workers[i].Checksum[c], (unsigned long long)V);
        Bad = 1;
      }
    }
  }
  return pclose(P) != 0 || Bad;
}

static qos_class_t QosClass(void) {
  if (!strcmp(Core, "fast")) {
    return QOS_CLASS_USER_INTERACTIVE;
  }
  if (!strcmp(Core, "efficiency")) {
    return QOS_CLASS_BACKGROUND;
  }
  return QOS_CLASS_DEFAULT;
}

/* One process: Threads guest threads. Child mode (--child): prints "ready", waits for a
 * byte on stdin, runs, prints its result line. */
static int RunThreads(const char* ImagePath, int Child) {
  CreateContext();
  const unsigned CopiesNeeded = SameCode ? 1 : Threads * Copies;
  for (unsigned c = 0; c < CopiesNeeded; ++c) {
    MapCopy((SameCode ? 0 : CopyIndex * Copies) + c);
  }
  pthread_attr_t Attr;
  pthread_attr_init(&Attr);
  pthread_attr_setstacksize(&Attr, 8 << 20);
  pthread_attr_set_qos_class_np(&Attr, QosClass(), 0);
  pthread_t T[MAX_THREADS];
  for (unsigned i = 0; i < Threads; ++i) {
    Workers[i].Index = CopyIndex + i;
    Workers[i].Scratch = MapData(ScratchSize);
    Workers[i].Stack = MapData(StackSize);
    pthread_create(&T[i], &Attr, WorkerMain, &Workers[i]);
  }
  while (atomic_load(&Ready) < (int)Threads) {
    usleep(1000);
  }
  if (Child) {
    printf("ready\n");
    fflush(stdout);
    char B;
    if (read(0, &B, 1) != 1) {
      return 2;
    }
  } else {
    usleep(50000);
  }
  struct rusage R0, R1;
  getrusage(RUSAGE_SELF, &R0);
  const double Start = Now();
  atomic_store(&Go, 1);
  /* Poll, never join: a joining creator lends the workers its priority. */
  while (atomic_load(&Done) < (int)Threads) {
    usleep(500);
  }
  const double FirstEnd = Now();
  getrusage(RUSAGE_SELF, &R1);
  fexmac_translation_counters After1;
  fexmac_translation_counters_init(&After1);
  fexmac_context_get_counters(Context, &After1);
  atomic_store(&Go, 2);
  while (atomic_load(&Done) < 2 * (int)Threads) {
    usleep(500);
  }
  const double SecondEnd = Now();
  for (unsigned i = 0; i < Threads; ++i) {
    pthread_join(T[i], NULL);
  }
  fexmac_translation_counters After2;
  fexmac_translation_counters_init(&After2);
  fexmac_context_get_counters(Context, &After2);
  if (CacheDir) {
    fexmac_context_flush_cache(Context);
  }
  int Failed = 0;
  unsigned Index[MAX_THREADS];
  double MinT = 1e9, MaxT = 0, MinS = 1e9, MaxS = 0;
  uint64_t AllCpus = 0;
  for (unsigned i = 0; i < Threads; ++i) {
    Failed |= Workers[i].Failed;
    Index[i] = Workers[i].Index;
    const double F = Workers[i].First - Start, S = Workers[i].Second - FirstEnd;
    MinT = F < MinT ? F : MinT;
    MaxT = F > MaxT ? F : MaxT;
    MinS = S < MinS ? S : MinS;
    MaxS = S > MaxS ? S : MaxS;
    AllCpus |= Workers[i].Cpus;
  }
  if (!Failed) {
    Failed = CheckSums(ImagePath, Threads, Index);
  }
  char Cpus[512];
  PrintCpus(AllCpus, Cpus, sizeof Cpus);
  printf("%s: first run %.3f s [threads %.3f-%.3f], second run %.3f s [%.3f-%.3f], compiled %llu then %llu, loaded %llu, "
         "cache %d, first run: %ld page faults, %ld voluntary and %ld involuntary context switches, %.3f s user %.3f s system, CPUs %s%s\n",
         Child ? "child" : "result", FirstEnd - Start, MinT, MaxT, SecondEnd - FirstEnd, MinS, MaxS,
         (unsigned long long)After1.blocks_compiled, (unsigned long long)(After2.blocks_compiled - After1.blocks_compiled),
         (unsigned long long)After1.blocks_loaded, (int)After1.cache_state, R1.ru_minflt - R0.ru_minflt, R1.ru_nvcsw - R0.ru_nvcsw, R1.ru_nivcsw - R0.ru_nivcsw,
         (R1.ru_utime.tv_sec - R0.ru_utime.tv_sec) + (R1.ru_utime.tv_usec - R0.ru_utime.tv_usec) * 1e-6,
         (R1.ru_stime.tv_sec - R0.ru_stime.tv_sec) + (R1.ru_stime.tv_usec - R0.ru_stime.tv_usec) * 1e-6, Cpus, Failed ? " CHECKSUM OR STOP FAILED" : "");
  fflush(stdout);
  return Failed ? 1 : 0;
}

/* --processes P: P children of this program, one thread each, released together. */
static int RunProcesses(int argc, char** argv) {
  pid_t Pid[MAX_THREADS];
  int In[MAX_THREADS], Out[MAX_THREADS];
  for (unsigned p = 0; p < Processes; ++p) {
    int ToChild[2], FromChild[2];
    if (pipe(ToChild) || pipe(FromChild)) {
      Die("pipe");
    }
    char Copy[16];
    snprintf(Copy, sizeof Copy, "%u", p);
    char* Args[96];
    int n = 0;
    Args[n++] = argv[0];
    for (int i = 1; i < argc && n < 88; ++i) {
      if (!strcmp(argv[i], "--processes")) {
        ++i;
        continue;
      }
      Args[n++] = argv[i];
    }
    Args[n++] = "--child";
    Args[n++] = "--copy";
    Args[n++] = Copy;
    Args[n] = NULL;
    posix_spawn_file_actions_t FA;
    posix_spawn_file_actions_init(&FA);
    posix_spawn_file_actions_adddup2(&FA, ToChild[0], 0);
    posix_spawn_file_actions_adddup2(&FA, FromChild[1], 1);
    posix_spawn_file_actions_addclose(&FA, ToChild[1]);
    posix_spawn_file_actions_addclose(&FA, FromChild[0]);
    posix_spawnattr_t SA;
    posix_spawnattr_init(&SA);
    posix_spawnattr_set_qos_class_np(&SA, QosClass());
    if (posix_spawn(&Pid[p], argv[0], &FA, &SA, Args, environ) != 0) {
      Die("posix_spawn");
    }
    close(ToChild[0]);
    close(FromChild[1]);
    In[p] = ToChild[1];
    Out[p] = FromChild[0];
  }
  FILE* Res[MAX_THREADS];
  for (unsigned p = 0; p < Processes; ++p) {
    Res[p] = fdopen(Out[p], "r");
    char Line[64];
    if (!fgets(Line, sizeof Line, Res[p]) || strcmp(Line, "ready\n")) {
      Die("a child did not get ready");
    }
  }
  usleep(50000);
  const double Start = Now();
  for (unsigned p = 0; p < Processes; ++p) {
    if (write(In[p], "g", 1) != 1) {
      Die("write");
    }
  }
  int Status[MAX_THREADS];
  unsigned Left = Processes;
  double End = Start;
  int Reaped[MAX_THREADS] = {0};
  while (Left) {
    for (unsigned p = 0; p < Processes; ++p) {
      if (!Reaped[p] && waitpid(Pid[p], &Status[p], WNOHANG) == Pid[p]) {
        Reaped[p] = 1;
        --Left;
        End = Now();
      }
    }
    usleep(500);
  }
  int Failed = 0;
  double MaxFirst = 0;
  for (unsigned p = 0; p < Processes; ++p) {
    char Line[1024];
    while (fgets(Line, sizeof Line, Res[p])) {
      double F;
      if (sscanf(Line, "child: first run %lf", &F) == 1 && F > MaxFirst) {
        MaxFirst = F;
      }
      printf("  process %u %s", p, Line);
    }
    Failed |= !WIFEXITED(Status[p]) || WEXITSTATUS(Status[p]) != 0;
  }
  printf("result: %u processes: all released to all exited %.3f s (includes each one's second run and exit), "
         "longest first run %.3f s%s\n",
         Processes, End - Start, MaxFirst, Failed ? " A CHILD FAILED" : "");
  return Failed;
}

static double Load(void) {
  double L[1];
  return getloadavg(L, 1) == 1 ? L[0] : -1;
}

int main(int argc, char** argv) {
  const char* ImagePath = NULL;
  double Mb = 1;
  int Child = 0;
  for (int i = 1; i < argc; ++i) {
    const char* A = argv[i];
    const char* V = i + 1 < argc ? argv[i + 1] : NULL;
    if (!strcmp(A, "--child")) {
      Child = 1;
      continue;
    }
    if (!strcmp(A, "--no-host-call")) {
      NoHostCall = 1;
      continue;
    }
    if (!V) {
      Die("an option needs a value");
    }
    ++i;
    if (!strcmp(A, "--image")) {
      ImagePath = V;
    } else if (!strcmp(A, "--mb")) {
      Mb = atof(V);
    } else if (!strcmp(A, "--threads")) {
      Threads = (unsigned)atoi(V);
    } else if (!strcmp(A, "--copies")) {
      Copies = (unsigned)atoi(V);
    } else if (!strcmp(A, "--processes")) {
      Processes = (unsigned)atoi(V);
    } else if (!strcmp(A, "--copy")) {
      CopyIndex = (unsigned)atoi(V);
    } else if (!strcmp(A, "--code")) {
      SameCode = !strcmp(V, "same");
    } else if (!strcmp(A, "--core")) {
      Core = V;
    } else if (!strcmp(A, "--cache")) {
      CacheDir = V;
    } else if (!strcmp(A, "--option") && OptionCount < 32) {
      char* Eq = strchr(V, '=');
      if (!Eq) {
        Die("--option NAME=VALUE");
      }
      Options[OptionCount][0] = strndup(V, (size_t)(Eq - V));
      Options[OptionCount][1] = Eq + 1;
      ++OptionCount;
    } else {
      Die("unknown option");
    }
  }
  if (!ImagePath || Threads < 1 || Threads > MAX_THREADS || Copies < 1 || Processes > MAX_THREADS ||
      (Processes && Threads != 1)) {
    Die("usage: see the comment at the top of StartupBench.c");
  }
  LoadImage(ImagePath);
  ChooseFunctions(Mb);
  if (!Child) {
    printf("guest code: %.2f MiB (%llu functions) per thread%s, %u thread(s) x %u cop%s%s, core %s, cache %s, load %.2f\n", MiB,
           (unsigned long long)Functions, SameCode ? " (the same code for all)" : "", Processes ? Processes : Threads, Copies,
           Copies == 1 ? "y" : "ies", Processes ? " in separate processes" : "", Core, CacheDir ? CacheDir : "off",
           Load());
  }
  if (Processes) {
    return RunProcesses(argc, argv);
  }
  return RunThreads(ImagePath, Child);
}
