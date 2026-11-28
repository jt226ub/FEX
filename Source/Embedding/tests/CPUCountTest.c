/* SPDX-License-Identifier: MIT */
/*
 * The logical CPU count the guest is told, and the per-thread CPU numbers, through
 * fexmac_cpuid and through guest code (cpuid, rdtscp, rdpid):
 *  - by default the host's active logical CPU count (sysctl hw.activecpu);
 *  - with fexmac_config.guest_cpu_count, that count; out-of-range values are refused;
 *  - a config of the 2.1 size (without the field) is accepted and means the default;
 *  - the same count in leaves 1 (EBX[23:16], HTT), 4 (EAX[31:26]), 0xB and 0x1F (topology
 *    levels) and 0x80000008 (ECX), and leaf 0 reaches 0x1F;
 *  - every guest thread has a CPU number in [0, count), stable for its life, distinct from
 *    the other live threads' while there are no more threads than CPUs, and the same in
 *    leaf 1 EBX[31:24], the x2APIC id of 0xB / 0x1F, rdtscp's TSC_AUX and rdpid.
 */
#include "TestSupport.h"

#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

/* cpuid; r8d..r11d = eax, ebx, ecx, edx; rdtscp; r12d = TSC_AUX (ecx); rdpid r13; hlt */
static const uint8_t CpuidCode[] = {0x0f, 0xa2, 0x41, 0x89, 0xc0, 0x41, 0x89, 0xd9, 0x41, 0x89, 0xca, 0x41, 0x89,
                                    0xd3, 0x0f, 0x01, 0xf9, 0x41, 0x89, 0xcc, 0xf3, 0x41, 0x0f, 0xc7, 0xfd, 0xf4};

static uint32_t HostActiveCPUs(void) {
  int Value = 0;
  size_t Size = sizeof(Value);
  if (sysctlbyname("hw.activecpu", &Value, &Size, NULL, 0) != 0 || Value < 1) {
    return 0;
  }
  return (uint32_t)Value;
}

static uint32_t CeilLog2(uint32_t N) {
  uint32_t Shift = 0;
  while ((1u << Shift) < N) {
    ++Shift;
  }
  return Shift;
}

/* The leaves that carry the count, through fexmac_cpuid. */
static void CheckCountLeaves(fexmac_context* Context, uint32_t N, const char* What) {
  uint32_t R[4];
  CheckResult(fexmac_cpuid(Context, 0, 0, R), FEXMAC_OK, "fexmac_cpuid 0");
  Check(R[0] >= 0x1F, "%s: leaf 0 maximum function 0x%x reaches 0x1F", What, R[0]);
  fexmac_cpuid(Context, 1, 0, R);
  Check(((R[1] >> 16) & 0xFF) == N, "%s: leaf 1 EBX[23:16] %u (expected %u)", What, (R[1] >> 16) & 0xFF, N);
  Check(((R[3] >> 28) & 1) == (N > 1), "%s: leaf 1 EDX HTT %u (expected %u)", What, (R[3] >> 28) & 1, N > 1);
  fexmac_cpuid(Context, 4, 0, R);
  Check((R[0] >> 26) + 1 == N, "%s: leaf 4 EAX[31:26] + 1 = %u (expected %u)", What, (R[0] >> 26) + 1, N);
  for (uint32_t Function = 0xB; Function <= 0x1F; Function += 0x14) {
    fexmac_cpuid(Context, Function, 0, R);
    Check((R[0] & 0x1F) == 0 && (R[1] & 0xFFFF) == 1 && (R[2] & 0xFFFF) == 0x0100, "%s: leaf 0x%x.0 (SMT level): shift %u, %u per core, ecx 0x%x", What,
          Function, R[0] & 0x1F, R[1] & 0xFFFF, R[2]);
    fexmac_cpuid(Context, Function, 1, R);
    Check((R[0] & 0x1F) == CeilLog2(N) && (R[1] & 0xFFFF) == N && (R[2] & 0xFFFF) == 0x0201, "%s: leaf 0x%x.1 (core level): shift %u (expected %u), %u in the package (expected %u), ecx 0x%x",
          What, Function, R[0] & 0x1F, CeilLog2(N), R[1] & 0xFFFF, N, R[2]);
    fexmac_cpuid(Context, Function, 2, R);
    Check(R[0] == 0 && R[1] == 0 && (R[2] & 0xFF00) == 0 && (R[2] & 0xFF) == 2, "%s: leaf 0x%x.2 is the end (ecx 0x%x)", What, Function, R[2]);
  }
  fexmac_cpuid(Context, 0x80000008u, 0, R);
  Check((R[2] & 0xFF) + 1 == N && ((R[2] >> 12) & 0xF) == CeilLog2(N), "%s: leaf 0x80000008 ECX: %u cores (expected %u), id size %u (expected %u)", What,
        (R[2] & 0xFF) + 1, N, (R[2] >> 12) & 0xF, CeilLog2(N));
}

struct GuestCpuid {
  uint32_t Out[4];
  uint32_t TscAux, Pid;
};

/* Runs cpuid (function, leaf), rdtscp and rdpid in guest code on Thread. */
static struct GuestCpuid RunGuestCpuid(fexmac_thread* Thread, uint8_t* Code, uint32_t Function, uint32_t Leaf) {
  fexmac_x86_state S = GetState(Thread);
  S.rip = (uint64_t)Code;
  S.gpr[RAX] = Function;
  S.gpr[RCX] = Leaf;
  SetState(Thread, &S);
  const fexmac_stop Stop = Run(Thread);
  struct GuestCpuid G = {{0}, 0, 0};
  if (Stop.reason != FEXMAC_STOP_HALT) {
    Check(0, "guest cpuid halted (stop %d at 0x%llx)", Stop.reason, (unsigned long long)Stop.instruction_address);
    return G;
  }
  S = GetState(Thread);
  G.Out[0] = (uint32_t)S.gpr[8];
  G.Out[1] = (uint32_t)S.gpr[9];
  G.Out[2] = (uint32_t)S.gpr[10];
  G.Out[3] = (uint32_t)S.gpr[11];
  G.TscAux = (uint32_t)S.gpr[12];
  G.Pid = (uint32_t)S.gpr[13];
  return G;
}

/* Guest cpuid agrees with fexmac_cpuid on the count; each thread's CPU number is the same
 * everywhere it shows, stable, in range, and distinct while threads <= count. */
static void CheckGuestThreads(fexmac_context* Context, uint32_t N, unsigned ThreadCount, const char* What) {
  uint8_t* Mem = MapGuestMemory(0x10000);
  memcpy(Mem, CpuidCode, sizeof CpuidCode);
  fexmac_thread* Threads[24];
  uint32_t Ids[24];
  for (unsigned t = 0; t < ThreadCount; ++t) {
    Threads[t] = CreateThreadAt(Context, (uint64_t)Mem, (uint64_t)(Mem + 0x10000 - 64));
  }
  for (unsigned t = 0; t < ThreadCount; ++t) {
    struct GuestCpuid L1 = RunGuestCpuid(Threads[t], Mem, 1, 0);
    struct GuestCpuid B1 = RunGuestCpuid(Threads[t], Mem, 0xB, 1);
    struct GuestCpuid F0 = RunGuestCpuid(Threads[t], Mem, 0x1F, 0);
    struct GuestCpuid Again = RunGuestCpuid(Threads[t], Mem, 0xB, 0);
    const uint32_t Id = B1.Out[3];
    Ids[t] = Id;
    Check(((L1.Out[1] >> 16) & 0xFF) == N && (B1.Out[1] & 0xFFFF) == N, "%s, thread %u: guest cpuid count: leaf 1 %u, leaf 0xB.1 %u (expected %u)", What, t,
          (L1.Out[1] >> 16) & 0xFF, B1.Out[1] & 0xFFFF, N);
    Check(Id < N, "%s, thread %u: CPU number %u in [0, %u)", What, t, Id, N);
    Check((L1.Out[1] >> 24) == (Id & 0xFF) && F0.Out[3] == Id && Again.Out[3] == Id && L1.TscAux == Id && L1.Pid == Id && B1.TscAux == Id,
          "%s, thread %u: the same number everywhere: leaf 1 APIC id %u, 0xB %u, 0x1F %u, again %u, rdtscp aux %u, rdpid %u", What, t, L1.Out[1] >> 24, Id,
          F0.Out[3], Again.Out[3], L1.TscAux, L1.Pid);
  }
  unsigned Duplicates = 0;
  for (unsigned i = 0; i < ThreadCount; ++i) {
    for (unsigned j = i + 1; j < ThreadCount; ++j) {
      Duplicates += Ids[i] == Ids[j];
    }
  }
  const unsigned Distinct = ThreadCount < N ? ThreadCount : N;
  unsigned DuplicatesAmongFirst = 0;
  for (unsigned i = 0; i < Distinct; ++i) {
    for (unsigned j = i + 1; j < Distinct; ++j) {
      DuplicatesAmongFirst += Ids[i] == Ids[j];
    }
  }
  Check(DuplicatesAmongFirst == 0, "%s: the first %u threads have distinct CPU numbers (%u duplicate pairs among %u threads)", What, Distinct, Duplicates,
        ThreadCount);
  /* A destroyed thread's number is given to the next thread created. */
  if (ThreadCount >= 2 && ThreadCount <= N) {
    const uint32_t Freed = Ids[1];
    fexmac_thread_destroy(Threads[1]);
    Threads[1] = CreateThreadAt(Context, (uint64_t)Mem, (uint64_t)(Mem + 0x10000 - 64));
    struct GuestCpuid B = RunGuestCpuid(Threads[1], Mem, 0xB, 0);
    Check(B.Out[3] == Freed, "%s: a new thread takes the freed CPU number %u (got %u)", What, Freed, B.Out[3]);
  }
  for (unsigned t = 0; t < ThreadCount; ++t) {
    fexmac_thread_destroy(Threads[t]);
  }
}

static void TestDefaultCount(void) {
  fexmac_install_fault_handlers();
  const uint32_t N = HostActiveCPUs();
  Check(N >= 1, "hw.activecpu %u", N);
  printf("  host hw.activecpu %u\n", N);
  fexmac_context* Context = CreateContext(NULL, NULL);
  CheckCountLeaves(Context, N, "default");
  CheckGuestThreads(Context, N, N < 4 ? N : 4, "default");
  fexmac_context_destroy(Context);
}

#if FEXMAC_VERSION_MINOR >= 2
static fexmac_context* CreateWithCount(uint32_t Count, fexmac_result* Result) {
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.guest_cpu_count = Count;
  fexmac_context* Context = NULL;
  *Result = fexmac_context_create(&Config, &Context);
  return Context;
}

static void TestExplicitCount(void) {
  fexmac_install_fault_handlers();
  const uint32_t Counts[] = {8, 1, 3, 64};
  for (unsigned i = 0; i < sizeof Counts / sizeof Counts[0]; ++i) {
    char What[32];
    snprintf(What, sizeof What, "count %u", Counts[i]);
    fexmac_result Result;
    fexmac_context* Context = CreateWithCount(Counts[i], &Result);
    CheckResult(Result, FEXMAC_OK, What);
    if (!Context) {
      continue;
    }
    CheckCountLeaves(Context, Counts[i], What);
    /* More threads than CPUs for count 8: numbers stay in range, the first 8 distinct. */
    CheckGuestThreads(Context, Counts[i], Counts[i] == 8 ? 10 : (Counts[i] < 4 ? Counts[i] : 4), What);
    fexmac_context_destroy(Context);
  }
}

static void TestInvalidCount(void) {
  const uint32_t Bad[] = {65, 256, 0x80000000u, 0xFFFFFFFFu};
  for (unsigned i = 0; i < sizeof Bad / sizeof Bad[0]; ++i) {
    fexmac_result Result;
    fexmac_context* Context = CreateWithCount(Bad[i], &Result);
    char What[64];
    snprintf(What, sizeof What, "fexmac_context_create with guest_cpu_count %u", Bad[i]);
    CheckResult(Result, FEXMAC_ERROR_BAD_CONFIG, What);
    if (Context) {
      fexmac_context_destroy(Context);
    }
  }
  /* The new reserved field must be zero. */
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.reserved3 = 1;
  fexmac_context* Context = NULL;
  CheckResult(fexmac_context_create(&Config, &Context), FEXMAC_ERROR_UNSUPPORTED, "fexmac_context_create with reserved3 set (as for the other reserved fields)");
}

/* A caller built against the 2.1 header: its fexmac_config ends after reserved2. */
static void TestOldConfigSize(void) {
  fexmac_install_fault_handlers();
  const uint32_t OldSize = (uint32_t)(offsetof(fexmac_config, reserved2) + sizeof(uint32_t));
  Check(OldSize == 72, "the 2.1 fexmac_config is 72 bytes (offset computed %u)", OldSize);
  /* Garbage after the old structure must not be read. */
  unsigned char Buffer[sizeof(fexmac_config) + 16];
  memset(Buffer, 0xA5, sizeof Buffer);
  fexmac_config Old;
  fexmac_config_init(&Old);
  Old.struct_size = OldSize;
  memcpy(Buffer, &Old, OldSize);
  fexmac_context* Context = NULL;
  CheckResult(fexmac_context_create((const fexmac_config*)Buffer, &Context), FEXMAC_OK, "fexmac_context_create with a 2.1-size config");
  if (Context) {
    CheckCountLeaves(Context, HostActiveCPUs(), "2.1-size config");
    fexmac_context_destroy(Context);
  }
  Old.struct_size = OldSize + 4;
  memcpy(Buffer, &Old, sizeof Old);
  Context = NULL;
  CheckResult(fexmac_context_create((const fexmac_config*)Buffer, &Context), FEXMAC_ERROR_INVALID_ARGUMENT, "fexmac_context_create with an unknown size");
}
#else
static void TestExplicitCount(void) {
  Check(0, "fexmac_config has no guest_cpu_count before 2.2");
}
static void TestInvalidCount(void) {
  Check(0, "fexmac_config has no guest_cpu_count before 2.2");
}
static void TestOldConfigSize(void) {
  Check(0, "no 2.2 fexmac_config before 2.2");
}
#endif

const struct Subtest CPUCountSubtests[] = {
  {"cpu-count-default", TestDefaultCount, 0, NULL, NULL, 0},
  {"cpu-count-explicit", TestExplicitCount, 0, NULL, NULL, 0},
  {"cpu-count-invalid", TestInvalidCount, 0, NULL, NULL, 0},
  {"cpu-count-old-config", TestOldConfigSize, 0, NULL, NULL, 0},
};
const size_t CPUCountSubtestCount = sizeof(CPUCountSubtests) / sizeof(CPUCountSubtests[0]);
