/* SPDX-License-Identifier: MIT */
/* fexmac_registry_test (and fexmac_registry_hook_test, with the test-only hooks): stress
 * and interleaving tests of the host-call registry's lock-free read path. Written by the
 * round 5 review (reviewer A, review-r5-reg-a/src/Source/Embedding/tests/RegStressA.c) and
 * adopted unchanged apart from this comment.
 *
 * rs-churn: guest threads call cells, each a short run of code falling into a candidate
 * point X (or calling X directly), while a host thread registers and removes points and
 * ranges on the same pages (and dummy points elsewhere, filter growth, bulk churn).
 *  - permanent points (zone P, registered before any thread runs, never removed): their
 *    guest code counts a VIOLATION: it only runs if a translation decoded through, or
 *    jumped into, a registered point;
 *  - every call must be counted exactly once (guest code at X, or the host function);
 *  - every host call is checked against its registration: address == first + stride *
 *    index, index < count, the function is the one registered with that user data.
 * Env: RS_SECONDS (default 10), RS_THREADS (8), RS_QOS (none|super|perf|eff), RS_SEED,
 *      RS_ROUNDS (rounds per episode, 20), RS_WIDE (1: also wide-range episodes).
 *
 * rs-memory-churn (round 5 integration; RS_MEMORY=1 for rs-churn does the same): the same,
 * and the guest memory changes of fexmac 2.4 meet the registry on the same pages. Each
 * worker also stores an identical byte into a cell of the last quarter every round (a code
 * write: the page moves to byte checks) and calls a permanent point on a page of its own; a
 * third host thread announces changes (fexmac_memory_changed, _changed_wait), toggles the
 * first quarter's registration between RX and RWX (fexmac_memory_protect), limits it to
 * read-only and lifts (fexmac_memory_limit), opens write windows that rewrite a byte with
 * its own value (fexmac_memory_write_begin/_end), and unregisters and registers the point's
 * page (fexmac_memory_unmap/_map). Registry changes and these all take the threads lock
 * and the invalidation lock exclusively; a lock-order fault shows as a hang (the subtest's
 * timeout), a lost discard or a wrong binding as a call counted 0 or 2 times.
 */
#include "ReviewAsm.h"
#ifdef REG_HOOKS
#include "fexmac_testing.h"
#endif

#include <pthread.h>
#include <pthread/qos.h>
#include <time.h>
#include <unistd.h>

static uint64_t NowNs(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return (uint64_t)T.tv_sec * 1000000000ull + (uint64_t)T.tv_nsec;
}
static int EnvInt(const char* N, int D) {
  const char* V = getenv(N);
  return V ? atoi(V) : D;
}

/* ---- registrations and host functions ---- */
struct Reg {
  uint64_t First, Stride, Count;
  uint32_t FnId;
};
static struct Reg* RegPool;
static uint64_t RegNext;
static struct Reg* NewReg(uint64_t First, uint64_t Stride, uint64_t Count, uint32_t FnId) {
  struct Reg* R = &RegPool[RegNext++ % (1u << 22)];
  R->First = First;
  R->Stride = Count == 1 ? 1 : Stride;
  R->Count = Count;
  R->FnId = FnId;
  return R;
}
static uint64_t DataLo, DataHi;
static volatile uint64_t Wrong, WrongBadCounter;
static volatile uint64_t FirstWrong[4][4];
static uint64_t CpuMask[64];
static fexmac_host_call_action Common(fexmac_host_call* Call, void* UserData, uint32_t Fn) {
  const struct Reg* R = UserData;
  const uint64_t Expect = R->First + R->Stride * Call->index;
  if (Call->index >= R->Count || Call->address != Expect || R->FnId != Fn) {
    const uint64_t N = __atomic_fetch_add(&Wrong, 1, __ATOMIC_RELAXED);
    if (N < 4) {
      FirstWrong[N][0] = Call->address;
      FirstWrong[N][1] = Call->index;
      FirstWrong[N][2] = R->First;
      FirstWrong[N][3] = ((uint64_t)R->FnId << 32) | Fn;
    }
  }
  const uint64_t Block = Call->args[0];
  if (Block < DataLo || Block + 64 > DataHi) {
    __atomic_fetch_add(&WrongBadCounter, 1, __ATOMIC_RELAXED);
    return FEXMAC_HOST_CALL_RETURN;
  }
  uint64_t* C = (uint64_t*)(uintptr_t)Block;
  const uint64_t N = __atomic_add_fetch(&C[2], 1, __ATOMIC_RELAXED);
  if ((N & 63) == 0) {
    size_t Cpu = 0;
    pthread_cpu_number_np(&Cpu);
    const uint64_t W = C[4];
    if (W < 64 && Cpu < 64) {
      __atomic_fetch_or(&CpuMask[W], 1ull << Cpu, __ATOMIC_RELAXED);
    }
  }
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action HostA(fexmac_thread* T, fexmac_host_call* Call, void* U) {
  (void)T;
  return Common(Call, U, 0);
}
static fexmac_host_call_action HostB(fexmac_thread* T, fexmac_host_call* Call, void* U) {
  (void)T;
  return Common(Call, U, 1);
}
static fexmac_host_fn Fns[2] = {HostA, HostB};

static void SetQos(const char* Q) {
  if (!Q || !strcmp(Q, "none")) {
    return;
  }
  if (!strcmp(Q, "super")) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  } else if (!strcmp(Q, "perf")) {
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
  } else if (!strcmp(Q, "eff")) {
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
  }
}

static int MemMode; /* rs-memory-churn */

/* ---- layout ---- */
enum {
  CellSize = 64,
  NCells = 4096,               /* 256K of cells */
  CellsBytes = NCells * CellSize,
  ZoneP = NCells / 4,          /* [0, ZoneP): permanent points */
  ZoneC = NCells * 3 / 4,      /* [ZoneP, ZoneC): churned points; [ZoneC, NCells): never points */
  ProgBytes = 0x10000,         /* per worker program */
  MaxWorkers = 16,
  CodeBytes = CellsBytes + ProgBytes * MaxWorkers,
  StackBytes = 0x10000,
};
static uint64_t CellAddr(uint8_t* Code, int K) {
  return (uint64_t)(uintptr_t)Code + (uint64_t)K * CellSize;
}
static uint64_t XAddr(uint8_t* Code, int K) {
  return CellAddr(Code, K) + 16;
}
static uint64_t DummyAddr(uint8_t* Code, int K) {
  return CellAddr(Code, K) + 40; /* int3 area, never executed */
}

struct Worker {
  fexmac_context* Context;
  uint64_t Start, StackTop, Block;
  volatile int* Go;
  const char* Qos;
  fexmac_stop Stop;
  int Created;
  volatile int Finished;
};
static void* WorkerMain(void* Arg) {
  struct Worker* W = Arg;
  SetQos(W->Qos);
  fexmac_thread* Thread = NULL;
  if (fexmac_thread_create(W->Context, &Thread) != FEXMAC_OK) {
    __atomic_store_n(&W->Finished, 1, __ATOMIC_RELEASE);
    return NULL;
  }
  W->Created = 1;
  fexmac_x86_state S = GetState(Thread);
  S.rip = W->Start;
  S.gpr[RSP] = W->StackTop;
  S.gpr[R12] = W->Block;
  SetState(Thread, &S);
  while (!__atomic_load_n(W->Go, __ATOMIC_ACQUIRE)) {
  }
  W->Stop = Run(Thread);
  fexmac_thread_destroy(Thread);
  __atomic_store_n(&W->Finished, 1, __ATOMIC_RELEASE);
  return NULL;
}

struct ChurnReg {
  uint64_t First;
};
struct Churner {
  fexmac_context* Context;
  uint8_t* Code;
  uint8_t* Hole2;
  volatile int* Done;
  uint64_t Seed;
  uint64_t Ops, Adds, Busy, Removes, Errors, Probes, Bulk;
  int Wide;
};
static uint64_t Rand(uint64_t* S) {
  *S ^= *S << 13;
  *S ^= *S >> 7;
  *S ^= *S << 17;
  return *S;
}
static void ChurnErr(struct Churner* C, const char* What, uint64_t A, fexmac_result R) {
  if (C->Errors++ < 8) {
    printf("    churn error: %s at %#" PRIx64 ": %s\n", What, A, fexmac_result_string(R));
  }
}
static void* ChurnMain(void* Arg) {
  struct Churner* C = Arg;
  enum { MaxRegs = 128, MaxDummies = 256 };
  struct ChurnReg Regs[MaxRegs];
  uint64_t RegCount[MaxRegs];
  int NRegs = 0;
  uint64_t Dummies[MaxDummies];
  int NDummies = 0;
  uint64_t S = C->Seed | 1;
  while (!__atomic_load_n(C->Done, __ATOMIC_ACQUIRE)) {
    ++C->Ops;
    const unsigned Op = (unsigned)(Rand(&S) % 16);
    if (Op < 5 && NRegs < MaxRegs) {
      /* add a single point or a range of 1..16 contiguous churned cells */
      const int K = ZoneP + (int)(Rand(&S) % (ZoneC - ZoneP - 16));
      const uint64_t N = 1 + Rand(&S) % 16;
      const uint32_t Fn = (uint32_t)(Rand(&S) & 1);
      const uint64_t First = XAddr(C->Code, K);
      struct Reg* R = NewReg(First, CellSize, N, Fn);
      const fexmac_result Res = N == 1 && (Rand(&S) & 1) ? fexmac_host_call_add(C->Context, First, Fns[Fn], R)
                                                         : fexmac_host_call_add_range(C->Context, First, CellSize, N, Fns[Fn], R);
      if (Res == FEXMAC_OK) {
        Regs[NRegs].First = First;
        RegCount[NRegs] = N;
        ++NRegs;
        ++C->Adds;
      } else if (Res == FEXMAC_ERROR_BUSY) {
        ++C->Busy;
      } else {
        ChurnErr(C, "add", First, Res);
      }
    } else if (Op < 10 && NRegs > 0) {
      const int I = (int)(Rand(&S) % (uint64_t)NRegs);
      /* probe: a point inside a range (not its first) is not removable */
      if (RegCount[I] > 1) {
        const fexmac_result P = fexmac_host_call_remove(C->Context, Regs[I].First + CellSize);
        ++C->Probes;
        if (P != FEXMAC_ERROR_INVALID_ARGUMENT) {
          ChurnErr(C, "remove of a range's second point", Regs[I].First + CellSize, P);
        }
      }
      /* probe: registering the same point twice */
      {
        const fexmac_result P = fexmac_host_call_add(C->Context, Regs[I].First, HostA, NewReg(Regs[I].First, 1, 1, 0));
        ++C->Probes;
        if (P != FEXMAC_ERROR_BUSY) {
          ChurnErr(C, "second add of a registered point", Regs[I].First, P);
        }
      }
      const fexmac_result Res = fexmac_host_call_remove(C->Context, Regs[I].First);
      if (Res != FEXMAC_OK) {
        ChurnErr(C, "remove", Regs[I].First, Res);
      }
      ++C->Removes;
      Regs[I] = Regs[NRegs - 1];
      RegCount[I] = RegCount[NRegs - 1];
      --NRegs;
    } else if (Op < 12 && NDummies < MaxDummies) {
      /* a dummy point on a code page (any zone): the filter says "maybe" for that page */
      const int K = (int)(Rand(&S) % NCells);
      const uint64_t A = DummyAddr(C->Code, K);
      const fexmac_result Res = fexmac_host_call_add(C->Context, A, Fns[0], NewReg(A, 1, 1, 0));
      if (Res == FEXMAC_OK) {
        Dummies[NDummies++] = A;
      } else if (Res == FEXMAC_ERROR_BUSY) {
        ++C->Busy;
      } else {
        ChurnErr(C, "add dummy", A, Res);
      }
    } else if (Op < 14 && NDummies > 0) {
      const int I = (int)(Rand(&S) % (uint64_t)NDummies);
      const fexmac_result Res = fexmac_host_call_remove(C->Context, Dummies[I]);
      if (Res != FEXMAC_OK) {
        ChurnErr(C, "remove dummy", Dummies[I], Res);
      }
      Dummies[I] = Dummies[--NDummies];
    } else if (Op == 14 && (Rand(&S) % 8) == 0) {
      /* bulk: 2,000 single points on distinct pages elsewhere (filter growth), then gone */
      enum { BulkN = 2000 };
      static uint64_t Bulk[BulkN];
      int Got = 0;
      for (int i = 0; i < BulkN; ++i) {
        const uint64_t A = (uint64_t)(uintptr_t)C->Hole2 + (Rand(&S) % 16384) * 4096 + (Rand(&S) % 4096);
        if (A == (uint64_t)(uintptr_t)C->Hole2) {
          continue;
        }
        const fexmac_result Res = fexmac_host_call_add(C->Context, A, Fns[1], NewReg(A, 1, 1, 1));
        if (Res == FEXMAC_OK) {
          Bulk[Got++] = A;
        } else if (Res != FEXMAC_ERROR_BUSY) {
          ChurnErr(C, "bulk add", A, Res);
        }
      }
      for (int i = 0; i < Got; ++i) {
        const fexmac_result Res = fexmac_host_call_remove(C->Context, Bulk[i]);
        if (Res != FEXMAC_OK) {
          ChurnErr(C, "bulk remove", Bulk[i], Res);
        }
      }
      ++C->Bulk;
    } else if (Op == 15 && C->Wide) {
      /* a wide range (more than 65,536 pages) elsewhere, added and removed */
      const uint64_t A = (uint64_t)(uintptr_t)C->Hole2 + 8;
      const fexmac_result Res = fexmac_host_call_add_range(C->Context, A, 1024, 70000ull * 4, Fns[0], NewReg(A, 1024, 70000ull * 4, 0));
      if (Res == FEXMAC_OK) {
        const fexmac_result R2 = fexmac_host_call_remove(C->Context, A);
        if (R2 != FEXMAC_OK) {
          ChurnErr(C, "wide remove", A, R2);
        }
      } else {
        ChurnErr(C, "wide add", A, Res);
      }
    }
  }
  for (int i = 0; i < NRegs; ++i) {
    fexmac_host_call_remove(C->Context, Regs[i].First);
  }
  for (int i = 0; i < NDummies; ++i) {
    fexmac_host_call_remove(C->Context, Dummies[i]);
  }
  return NULL;
}

/* rs-memory-churn's third host thread: guest memory changes on the cells' pages. */
struct MemChurner {
  fexmac_context* Context;
  uint8_t* Code;
  uint8_t* UPage;
  volatile int* Done;
  uint64_t Seed;
  uint64_t Ops, Errors;
};
static uint64_t MemOpsTotal;
static void MemErr(struct MemChurner* C, const char* What, fexmac_result R) {
  if (C->Errors++ < 8) {
    printf("    memory churn error: %s: %s\n", What, fexmac_result_string(R));
  }
}
static void* MemChurnMain(void* Arg) {
  struct MemChurner* C = Arg;
  uint64_t S = C->Seed | 1;
  const uint64_t Base = (uint64_t)(uintptr_t)C->Code, U = (uint64_t)(uintptr_t)C->UPage;
  enum { HostPage = 0x4000, Pages = CellsBytes / HostPage, PPages = ZoneP * CellSize / HostPage };
  const uint32_t RWX = FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC;
  fexmac_result R;
  while (!__atomic_load_n(C->Done, __ATOMIC_ACQUIRE)) {
    ++C->Ops;
    const uint64_t Page = Base + (Rand(&S) % Pages) * HostPage;
    const uint64_t PPage = Base + (Rand(&S) % PPages) * HostPage; /* zone P: no guest stores */
    switch (Rand(&S) % 6) {
    case 0:
      if ((R = fexmac_memory_changed(C->Context, Page, HostPage)) != FEXMAC_OK) {
        MemErr(C, "changed", R);
      }
      break;
    case 1:
      if ((R = fexmac_memory_protect(C->Context, PPage, HostPage, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC)) != FEXMAC_OK) {
        MemErr(C, "protect RX", R);
      }
      if ((R = fexmac_memory_protect(C->Context, PPage, HostPage, RWX)) != FEXMAC_OK) {
        MemErr(C, "protect RWX", R);
      }
      break;
    case 2:
      if ((R = fexmac_memory_write_begin(C->Context, Page, HostPage)) != FEXMAC_OK) {
        MemErr(C, "write_begin", R);
        break;
      }
      {
        volatile uint8_t* Byte = (volatile uint8_t*)(uintptr_t)(Page + (Rand(&S) % (HostPage / CellSize)) * CellSize);
        *Byte = *Byte;
      }
      if ((R = fexmac_memory_write_end(C->Context, Page, HostPage)) != FEXMAC_OK) {
        MemErr(C, "write_end", R);
      }
      break;
    case 3:
      if ((R = fexmac_memory_limit(C->Context, PPage, HostPage, FEXMAC_PROT_READ)) != FEXMAC_OK) {
        MemErr(C, "limit R", R);
      }
      if ((R = fexmac_memory_limit(C->Context, PPage, HostPage, RWX)) != FEXMAC_OK) {
        MemErr(C, "lift", R);
      }
      break;
    case 4:
      if ((R = fexmac_memory_changed_wait(C->Context)) != FEXMAC_OK) {
        MemErr(C, "changed_wait", R);
      }
      break;
    case 5:
      if ((R = fexmac_memory_unmap(C->Context, U, HostPage)) != FEXMAC_OK) {
        MemErr(C, "unmap the point's page", R);
      }
      if ((R = fexmac_memory_map(C->Context, U, HostPage, RWX)) != FEXMAC_OK) {
        MemErr(C, "map the point's page", R);
      }
      break;
    }
  }
  return NULL;
}

/* One episode: a new context, permanent points, workers and a churner. Returns failures. */
static int Episode(int Threads, int Rounds, const char* Qos, uint64_t Seed, int Wide, int WidePerm, double* Ms, uint64_t* CallsOut,
                   uint64_t* OpsOut) {
  static uint8_t *Code, *Data, *Stacks, *Hole2, *UPage;
  if (!Code) {
    UPage = MapGuestMemory(0x4000);
    Code = MapGuestMemory(CodeBytes);
    Data = MapGuestMemory(0x10000);
    Stacks = MapGuestMemory((size_t)StackBytes * MaxWorkers);
    /* 64 MiB reserved for bulk points; and, for WidePerm, a wide range's span */
    Hole2 = mmap(NULL, 1ull << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    DataLo = (uint64_t)(uintptr_t)Data;
    DataHi = DataLo + 0x10000;
  }
  mprotect(Code, CodeBytes, PROT_READ | PROT_WRITE);
  memset(Code, 0xCC, CodeBytes);
  memset(Data, 0, 0x10000);
  memset(CpuMask, 0, sizeof(CpuMask));
  /* cells */
  for (int K = 0; K < NCells; ++K) {
    struct Asm A = {Code, (size_t)K * CellSize};
    for (int i = 0; i < 4; ++i) {
      Bytes(&A, "48 83 c0 01"); /* add rax, 1 */
    }
    Bytes(&A, K < ZoneP ? "f0 48 ff 47 18" : "f0 48 ff 47 08"); /* lock inc qword [rdi+24 | rdi+8] */
    Ret(&A);
  }
  memset(UPage, 0xCC, 0x4000);
  const uint64_t UPoint = (uint64_t)(uintptr_t)UPage + 0x100;
  /* worker programs: mov rdi, r12; mov r13, rounds; top: call ... (each cell, fall-through
   * or direct, in a per-worker order); dec r13; jnz top; hlt */
  uint64_t Starts[MaxWorkers];
  uint64_t S = Seed | 1;
  for (int W = 0; W < Threads; ++W) {
    struct Asm A = {Code, (size_t)CellsBytes + (size_t)W * ProgBytes};
    Starts[W] = Here(&A);
    MovReg(&A, RDI, R12);
    MovImm(&A, R13, (uint64_t)Rounds);
    const uint64_t Top = Here(&A);
    const int Offset = (int)(Rand(&S) % NCells);
    const int Step = 1 + 2 * (int)(Rand(&S) % 64); /* odd: a permutation of 4096 */
    for (int i = 0; i < NCells; ++i) {
      const int K = (Offset + i * Step) % NCells;
      CallTo(&A, ((K + W) & 1) ? CellAddr(Code, K) : XAddr(Code, K));
    }
    if (MemMode) {
      /* mov rcx, cell; mov byte [rcx], 0x48 (the byte already there: a code write that changes
       * nothing); call the permanent point on the page that is unregistered and registered */
      MovImm(&A, RCX, CellAddr(Code, ZoneC + (int)((W * 131 + 7) % (NCells - ZoneC))));
      Bytes(&A, "c6 01 48");
      CallTo(&A, UPoint);
    }
    Bytes(&A, "49 ff cd 0f 85"); /* dec r13; jnz top */
    D32(&A, (uint32_t)(Top - (Here(&A) + 4)));
    Hlt(&A);
  }
  fexmac_context* Context = CreateContext(NULL, NULL);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Code, CodeBytes, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_WRITE);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Data, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  fexmac_memory_map(Context, (uint64_t)(uintptr_t)Stacks, (uint64_t)StackBytes * MaxWorkers, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
  int Fail = 0;
  if (MemMode) {
    fexmac_memory_map(Context, (uint64_t)(uintptr_t)UPage, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_WRITE);
    if (fexmac_host_call_add(Context, UPoint, HostA, NewReg(UPoint, 1, 1, 0)) != FEXMAC_OK) {
      printf("    the point on the unmapped page refused\n");
      ++Fail;
    }
  }
  /* permanent points: zone P, as single points and as ranges of 1..32 contiguous cells */
  int PermPoints = 0;
  if (WidePerm) {
    /* zone P as ONE range of stride 64 (one filter entry per page, one Ranges entry) */
    struct Reg* R = NewReg(XAddr(Code, 0), CellSize, ZoneP, 1);
    if (fexmac_host_call_add_range(Context, XAddr(Code, 0), CellSize, ZoneP, HostB, R) != FEXMAC_OK) {
      printf("    permanent range refused\n");
      ++Fail;
    }
    PermPoints = ZoneP;
  } else {
    for (int K = 0; K < ZoneP;) {
      const int N = (int)(1 + Rand(&S) % 32) > ZoneP - K ? ZoneP - K : (int)(1 + Rand(&S) % 32);
      const uint32_t Fn = (uint32_t)(Rand(&S) & 1);
      struct Reg* R = NewReg(XAddr(Code, K), CellSize, (uint64_t)N, Fn);
      const fexmac_result Res = N == 1 ? fexmac_host_call_add(Context, XAddr(Code, K), Fns[Fn], R)
                                       : fexmac_host_call_add_range(Context, XAddr(Code, K), CellSize, (uint64_t)N, Fns[Fn], R);
      if (Res != FEXMAC_OK) {
        printf("    permanent registration at cell %d refused: %s\n", K, fexmac_result_string(Res));
        ++Fail;
      }
      PermPoints += N;
      K += N;
    }
  }
  (void)PermPoints;
  volatile int Go = 0, Done = 0;
  struct Worker Wk[MaxWorkers];
  pthread_t T[MaxWorkers];
  for (int W = 0; W < Threads; ++W) {
    uint64_t* B = (uint64_t*)(Data + 64 * W);
    B[4] = (uint64_t)W;
    Wk[W] = (struct Worker) {Context, Starts[W], (uint64_t)(uintptr_t)Stacks + (uint64_t)StackBytes * (uint64_t)(W + 1) - 0x100,
                             (uint64_t)(uintptr_t)B, &Go, Qos, {0}, 0, 0};
    pthread_create(&T[W], NULL, WorkerMain, &Wk[W]);
  }
  struct Churner Ch = {Context, Code, Hole2, &Done, Seed * 7919 + 1, 0, 0, 0, 0, 0, 0, 0, Wide};
  pthread_t CT, MT;
  struct MemChurner Mc = {Context, Code, UPage, &Done, Seed * 104729 + 3, 0, 0};
  usleep(10000);
  const uint64_t T0 = NowNs();
  __atomic_store_n(&Go, 1, __ATOMIC_RELEASE);
  pthread_create(&CT, NULL, ChurnMain, &Ch);
  if (MemMode) {
    pthread_create(&MT, NULL, MemChurnMain, &Mc);
  }
  /* poll (do not block in join: a blocked creator lends its priority) */
  for (;;) {
    int Alive = 0;
    for (int W = 0; W < Threads; ++W) {
      Alive += !__atomic_load_n(&Wk[W].Finished, __ATOMIC_ACQUIRE);
    }
    if (!Alive) {
      break;
    }
    usleep(2000);
  }
  for (int W = 0; W < Threads; ++W) {
    pthread_join(T[W], NULL);
  }
  const uint64_t T1 = NowNs();
  __atomic_store_n(&Done, 1, __ATOMIC_RELEASE);
  pthread_join(CT, NULL);
  if (MemMode) {
    pthread_join(MT, NULL);
    if (Mc.Errors) {
      ++Fail;
    }
    if (Fail || getenv("RS_VERBOSE")) {
      printf("    memory changes: %" PRIu64 ", errors %" PRIu64 "\n", Mc.Ops, Mc.Errors);
    }
    MemOpsTotal += Mc.Ops;
  }
  uint64_t Calls = 0, Viol = 0, Host = 0, Guest = 0;
  for (int W = 0; W < Threads; ++W) {
    const uint64_t* B = (const uint64_t*)(Data + 64 * W);
    const uint64_t Sum = B[1] + B[2] + B[3];
    Calls += Sum;
    Viol += B[3];
    Host += B[2];
    Guest += B[1];
    if (Wk[W].Stop.reason != FEXMAC_STOP_HALT || Sum != (uint64_t)Rounds * (NCells + (MemMode ? 1 : 0))) {
      printf("    worker %d: stop %s at %#" PRIx64 ", counted %" PRIu64 " of %" PRIu64 " (guest %" PRIu64 ", host %" PRIu64
             ", through a permanent point %" PRIu64 ")\n",
             W, StopName(Wk[W].Stop.reason), Wk[W].Stop.instruction_address, Sum, (uint64_t)Rounds * (NCells + (MemMode ? 1 : 0)), B[1], B[2],
             B[3]);
      ++Fail;
    }
  }
  if (Viol) {
    printf("    %" PRIu64 " runs of a PERMANENT point's guest code (a translation ran through or into a registered point)\n", Viol);
    ++Fail;
  }
  if (Wrong || WrongBadCounter) {
    printf("    %" PRIu64 " host calls reached a wrong registration, %" PRIu64 " with a bad rdi\n", (uint64_t)Wrong, (uint64_t)WrongBadCounter);
    for (int i = 0; i < 4 && i < (int)Wrong; ++i) {
      printf("      address %#" PRIx64 " index %" PRIu64 " reg first %#" PRIx64 " fn %#" PRIx64 "\n", FirstWrong[i][0], FirstWrong[i][1],
             FirstWrong[i][2], FirstWrong[i][3]);
    }
    ++Fail;
  }
  if (Ch.Errors) {
    ++Fail;
  }
  if (Fail || getenv("RS_VERBOSE")) {
    printf("    episode seed %" PRIu64 ": %.1f ms, %" PRIu64 " calls (host %" PRIu64 ", guest %" PRIu64 "), churn ops %" PRIu64 " (adds %" PRIu64
           ", busy %" PRIu64 ", removes %" PRIu64 ", probes %" PRIu64 ", bulk %" PRIu64 ", errors %" PRIu64 ")\n",
           Seed, (double)(T1 - T0) / 1e6, Calls, Host, Guest, Ch.Ops, Ch.Adds, Ch.Busy, Ch.Removes, Ch.Probes, Ch.Bulk, Ch.Errors);
  }
  if (getenv("RS_VERBOSE")) {
    for (int W = 0; W < Threads; ++W) {
      printf("      worker %d CPUs:", W);
      for (int c = 0; c < 64; ++c) {
        if (CpuMask[W] & (1ull << c)) {
          printf(" %d", c);
        }
      }
      printf("\n");
    }
  }
  fexmac_context_destroy(Context);
  *Ms = (double)(T1 - T0) / 1e6;
  *CallsOut = Calls;
  *OpsOut = Ch.Ops;
  return Fail;
}

static void TestMemoryChurn(void);
static void TestChurn(void) {
  if (EnvInt("RS_MEMORY", 0) && !MemMode) {
    TestMemoryChurn();
    return;
  }
  fexmac_install_fault_handlers();
  RegPool = calloc(1u << 22, sizeof(struct Reg));
  const int Seconds = EnvInt("RS_SECONDS", 10), Threads = EnvInt("RS_THREADS", 8), Rounds = EnvInt("RS_ROUNDS", 20);
  const int Wide = EnvInt("RS_WIDE", 1);
  const char* Qos = getenv("RS_QOS");
  uint64_t Seed = (uint64_t)EnvInt("RS_SEED", (int)time(NULL));
  SetQos(Qos); /* the creating thread too (it polls) */
  const uint64_t End = NowNs() + (uint64_t)Seconds * 1000000000ull;
  int Episodes = 0, Failed = 0;
  uint64_t Calls = 0, Ops = 0;
  double Ms = 0;
  uint64_t AllCpus = 0;
  while (NowNs() < End || Episodes == 0) {
    double M;
    uint64_t C, O;
    const int F = Episode(Threads > MaxWorkers ? MaxWorkers : Threads, Rounds, Qos, Seed + (uint64_t)Episodes, Wide, Episodes % 3 == 2, &M, &C, &O);
    for (int W = 0; W < 64; ++W) {
      AllCpus |= CpuMask[W];
    }
    Failed += F != 0;
    ++Episodes;
    Calls += C;
    Ops += O;
    Ms += M;
  }
  printf("  %d episodes (first seed %" PRIu64 "), %d threads, qos %s, %.0f ms running, %" PRIu64 " guest calls, %" PRIu64 " registry changes\n",
         Episodes, Seed, Threads, Qos ? Qos : "none", Ms, Calls, Ops);
  printf("  CPUs the host functions ran on:");
  for (int c = 0; c < 64; ++c) {
    if (AllCpus & (1ull << c)) {
      printf(" %d", c);
    }
  }
  printf("\n");
  if (MemMode) {
    printf("  %" PRIu64 " guest memory changes beside the registry changes\n", MemOpsTotal);
  }
  Check(Failed == 0, "%d of %d episodes failed (wrong registration, a call counted 0 or 2 times, a run through a permanent point, a churn error)",
        Failed, Episodes);
}
static void TestMemoryChurn(void) {
  MemMode = 1;
  TestChurn();
  MemMode = 0;
}


/* rs-wide: a range over more than 65,536 guest pages (kept as one entry, not in the page
 * filter), stride 4096 and stride 1024, over code: its points are reached by falling into
 * them and by direct calls from 4 threads; an address inside its span but off the stride
 * is ordinary code. Then the range is removed and the same code runs as guest code. */
static void TestWide(void) {
  fexmac_install_fault_handlers();
  RegPool = calloc(1u << 16, sizeof(struct Reg));
  enum { Pages = 256, WThreads = 4 };
  /* the program below the span (an address in the span on the stride is a point even in
   * the program), the cells in it */
  uint8_t* Region = MapGuestMemory(Pages * 4096 + 0x10000);
  uint8_t* Prog = Region;
  uint8_t* Code = Region + 0x10000;
  uint8_t* Data = MapGuestMemory(0x10000);
  uint8_t* Stacks = MapGuestMemory((size_t)StackBytes * WThreads);
  DataLo = (uint64_t)(uintptr_t)Data;
  DataHi = DataLo + 0x10000;
  for (int Stride = 4096; Stride >= 1024; Stride /= 4) {
    memset(Region, 0xCC, Pages * 4096 + 0x10000);
    memset(Data, 0, 0x10000);
    for (int n = 0; n < Pages; ++n) {
      struct Asm A = {Code, (size_t)n * 4096 + 0x20};
      for (int i = 0; i < 4; ++i) {
        Bytes(&A, "48 83 c0 01");
      }
      Bytes(&A, "f0 48 ff 47 18"); /* +0x30: the point: guest code counts [rdi+24] */
      Ret(&A);
      A.At = (size_t)n * 4096 + 0x40;
      Bytes(&A, "f0 48 ff 47 08"); /* +0x40: in the span, off the stride: [rdi+8] */
      Ret(&A);
    }
    struct Asm A = {Prog, 0};
    const uint64_t Start = Here(&A);
    MovReg(&A, RDI, R12);
    for (int n = 0; n < Pages; ++n) {
      const uint64_t Pg = (uint64_t)(uintptr_t)Code + (uint64_t)n * 4096;
      CallTo(&A, Pg + 0x20);
      CallTo(&A, Pg + 0x30);
      CallTo(&A, Pg + 0x40);
    }
    Hlt(&A);
    fexmac_context* Context = CreateContext(NULL, NULL);
    fexmac_memory_map(Context, (uint64_t)(uintptr_t)Region, Pages * 4096 + 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC | FEXMAC_PROT_WRITE);
    fexmac_memory_map(Context, (uint64_t)(uintptr_t)Data, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    fexmac_memory_map(Context, (uint64_t)(uintptr_t)Stacks, (uint64_t)StackBytes * WThreads, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    const uint64_t First = (uint64_t)(uintptr_t)Code + 0x30;
    const uint64_t Count = 70000ull * (4096 / (uint64_t)Stride);
    CheckResult(fexmac_host_call_add_range(Context, First, (uint64_t)Stride, Count, HostA, NewReg(First, (uint64_t)Stride, Count, 0)), FEXMAC_OK,
                "wide range");
    /* a small registration on the page just below the span's first point, same page */
    CheckResult(fexmac_host_call_add(Context, (uint64_t)(uintptr_t)Code + 0x8, HostB, NewReg((uint64_t)(uintptr_t)Code + 0x8, 1, 1, 1)),
                FEXMAC_OK, "a single point on the wide range's first page, before its span");
    for (int Phase = 0; Phase < 2; ++Phase) {
      volatile int Go = 0;
      struct Worker Wk[WThreads];
      pthread_t T[WThreads];
      for (int W = 0; W < WThreads; ++W) {
        uint64_t* Bk = (uint64_t*)(Data + 64 * W);
        memset(Bk, 0, 64);
        Bk[4] = (uint64_t)W;
        Wk[W] = (struct Worker) {Context, Start, (uint64_t)(uintptr_t)Stacks + (uint64_t)StackBytes * (uint64_t)(W + 1) - 0x100,
                                 (uint64_t)(uintptr_t)Bk, &Go, NULL, {0}, 0, 0};
        pthread_create(&T[W], NULL, WorkerMain, &Wk[W]);
      }
      usleep(10000);
      __atomic_store_n(&Go, 1, __ATOMIC_RELEASE);
      int Bad = 0;
      for (int W = 0; W < WThreads; ++W) {
        pthread_join(T[W], NULL);
        const uint64_t* Bk = (const uint64_t*)(Data + 64 * W);
        const uint64_t WantHost = Phase == 0 ? 2 * Pages : 0, WantPointGuest = Phase == 0 ? 0 : 2 * Pages;
        if (Wk[W].Stop.reason != FEXMAC_STOP_HALT || Bk[2] != WantHost || Bk[3] != WantPointGuest || Bk[1] != Pages) {
          printf("    stride %d phase %d worker %d: stop %s at %#" PRIx64 ", host %" PRIu64 " (%" PRIu64 "), guest at the points %" PRIu64
                 " (%" PRIu64 "), off-stride guest %" PRIu64 " (%d)\n",
                 Stride, Phase, W, StopName(Wk[W].Stop.reason), Wk[W].Stop.instruction_address, Bk[2], WantHost, Bk[3], WantPointGuest, Bk[1], Pages);
          ++Bad;
        }
      }
      Check(Bad == 0 && Wrong == 0, "stride %d, %s: every point reached as a host call or as guest code as it should (%d bad, %" PRIu64 " wrong)",
            Stride, Phase == 0 ? "registered" : "after removal", Bad, (uint64_t)Wrong);
      if (Phase == 0) {
        CheckResult(fexmac_host_call_remove(Context, First), FEXMAC_OK, "remove the wide range");
      }
    }
    fexmac_context_destroy(Context);
  }
}

/* rs-cache-2page: hc-cache with the cached block spanning a page boundary and the point
 * registered on its SECOND page: the cache must refuse the block (HostCallInRange over
 * every page of the block's guest bytes). */
#include <sys/wait.h>
#define C2_CODE 0x7100000000ull
#define C2_STACK 0x7100100000ull
#define C2_HOLE 0x7100200000ull
static fexmac_host_call_action AddHost2(fexmac_thread* T, fexmac_host_call* Call, void* U) {
  (void)T;
  (void)U;
  Call->rax = Call->args[0] + Call->args[1];
  return FEXMAC_HOST_CALL_RETURN;
}
static int C2Phase(const char* Dir, int InsidePoint) {
  fflush(stdout);
  const pid_t Child = fork();
  if (Child == 0) {
    uint8_t* Code = mmap((void*)C2_CODE, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    uint8_t* Stack = mmap((void*)C2_STACK, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (Code == MAP_FAILED || Stack == MAP_FAILED) {
      _exit(100);
    }
    memset(Code, 0xCC, 0x10000);
    struct Asm A = {Code, 0};
    MovImm(&A, RCX, 1000);
    MovImm(&A, RBX, 0);
    const uint64_t Top = Here(&A);
    Push(&A, RCX);
    MovImm(&A, RDI, 3);
    MovImm(&A, RSI, 4);
    CallTo(&A, C2_CODE + 0xFC0);
    Pop(&A, RCX);
    AddReg(&A, RBX, RAX);
    CallTo(&A, C2_HOLE + 0x10);
    AddReg(&A, RBX, RAX);
    LoopRcx(&A, Top);
    Hlt(&A);
    /* f at +0xFC0: mov eax, 1; 20 x add eax, 1; at +0x1001 (next page): add eax, 16; ret */
    A.At = 0xFC0;
    Bytes(&A, "b8 01 00 00 00");
    for (int i = 0; i < 20; ++i) {
      Bytes(&A, "83 c0 01");
    }
    if (A.At != 0x1001) {
      _exit(102);
    }
    Bytes(&A, "83 c0 10");
    Ret(&A);
    fexmac_install_fault_handlers();
    fexmac_config Config;
    fexmac_config_init(&Config);
    Config.code_cache_enabled = 1;
    Config.code_cache_directory = Dir;
    fexmac_context* Context = NULL;
    if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
      _exit(101);
    }
    fexmac_memory_map(Context, C2_CODE, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
    fexmac_memory_map(Context, C2_STACK, 0x10000, FEXMAC_PROT_READ | FEXMAC_PROT_WRITE);
    fexmac_host_call_add(Context, C2_HOLE + 0x10, AddHost2, NULL);
    if (InsidePoint) {
      fexmac_host_call_add(Context, C2_CODE + 0x1001, AddHost2, NULL);
    }
    fexmac_thread* Thread = NULL;
    fexmac_thread_create(Context, &Thread);
    fexmac_x86_state S = GetState(Thread);
    S.rip = C2_CODE;
    S.gpr[RSP] = C2_STACK + 0x8000;
    SetState(Thread, &S);
    const fexmac_stop Stop = Run(Thread);
    S = GetState(Thread);
    fexmac_translation_counters C;
    fexmac_translation_counters_init(&C);
    fexmac_context_get_counters(Context, &C);
    fexmac_context_flush_cache(Context);
    printf("  phase (point on f's second page: %d): stop %s, rbx %" PRIu64 ", compiled %" PRIu64 ", loaded %" PRIu64 "\n", InsidePoint,
           StopName(Stop.reason), S.gpr[RBX], C.blocks_compiled, C.blocks_loaded);
    fflush(stdout);
    const uint64_t Want = InsidePoint ? 1000ull * (7 + 7) : 1000ull * (37 + 7);
    _exit((Stop.reason != FEXMAC_STOP_HALT || S.gpr[RBX] != Want) | (C.blocks_loaded > 0 ? 2 : 0) | (C.blocks_compiled > 0 ? 4 : 0));
  }
  int Status = 0;
  waitpid(Child, &Status, 0);
  return WIFEXITED(Status) ? WEXITSTATUS(Status) : 200;
}
static void TestCache2Page(void) {
  char Dir[160];
  MakeTestTempDir(Dir, sizeof(Dir), "rs-cache-2page");
  int R = C2Phase(Dir, 0);
  Check((R & 1) == 0 && (R & 4), "first process: right result, compiled (%d)", R);
  R = C2Phase(Dir, 0);
  Check((R & 1) == 0 && (R & 2), "second: loaded from the cache (%d)", R);
  R = C2Phase(Dir, 1);
  Check((R & 1) == 0, "third: a point on the cached block's second page is honoured (%d)", R);
}

#ifdef REG_HOOKS
/* ---- deterministic interleavings with the pause hooks ---- */
static volatile int PauseArmed, PauseReached, PauseRelease;
static void PauseOnce(void) {
  if (__atomic_exchange_n(&PauseArmed, 0, __ATOMIC_ACQ_REL)) {
    __atomic_store_n(&PauseReached, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&PauseRelease, __ATOMIC_ACQUIRE)) {
    }
  }
}
static int WaitFlag(volatile int* F, int Ms) {
  for (int i = 0; i < Ms && !__atomic_load_n(F, __ATOMIC_ACQUIRE); ++i) {
    usleep(1000);
  }
  return __atomic_load_n(F, __ATOMIC_ACQUIRE);
}
struct RunArgs {
  fexmac_thread* Thread;
  uint64_t Start, StackTop;
  fexmac_stop Stop;
};
static void* RunArgsMain(void* Arg) {
  struct RunArgs* R = Arg;
  R->Stop = RunFrom(R->Thread, R->Start, R->StackTop);
  return NULL;
}
struct ChangeArgs {
  fexmac_context* Context;
  uint64_t Address;
  int Add;
  fexmac_host_fn Fn;
  void* User;
  fexmac_result Result;
  volatile int Done;
};
static void* ChangeMain(void* Arg) {
  struct ChangeArgs* C = Arg;
  C->Result = C->Add ? fexmac_host_call_add(C->Context, C->Address, C->Fn, C->User) : fexmac_host_call_remove(C->Context, C->Address);
  __atomic_store_n(&C->Done, 1, __ATOMIC_RELEASE);
  return NULL;
}
static uint32_t CountA, CountB;
static fexmac_host_call_action CountHostA(fexmac_thread* T, fexmac_host_call* Call, void* U) {
  (void)T;
  (void)Call;
  if (U != &CountA) {
    __atomic_fetch_add(&Wrong, 1, __ATOMIC_RELAXED);
  }
  __atomic_fetch_add(&CountA, 1, __ATOMIC_RELAXED);
  return FEXMAC_HOST_CALL_RETURN;
}
static fexmac_host_call_action CountHostB(fexmac_thread* T, fexmac_host_call* Call, void* U) {
  (void)T;
  (void)Call;
  if (U != &CountB) {
    __atomic_fetch_add(&Wrong, 1, __ATOMIC_RELAXED);
  }
  __atomic_fetch_add(&CountB, 1, __ATOMIC_RELAXED);
  return FEXMAC_HOST_CALL_RETURN;
}

/* rs-change-waits-for-reader: a translating thread is paused inside the lock-free site
 * search (pause 1); a removal from another thread must not complete until it goes on (the
 * contract: changes hold the invalidation lock exclusively, readers hold it shared). */
static void TestChangeWaitsForReader(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x80, Q = (uint64_t)(uintptr_t)M.Hole + 0x2000;
  CheckResult(fexmac_host_call_add(Context, P, CountHostA, &CountA), FEXMAC_OK, "add P");
  CheckResult(fexmac_host_call_add(Context, Q, CountHostB, &CountB), FEXMAC_OK, "add Q");
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  CallTo(&A, P);
  Hlt(&A);
  struct RunArgs R = {NULL, Start, M.StackTop, {0}};
  CheckResult(fexmac_thread_create(Context, &R.Thread), FEXMAC_OK, "thread");
  PauseReached = PauseRelease = 0;
  PauseArmed = 1;
  fexmac_testing_set_registry_pause(1, PauseOnce);
  pthread_t T;
  pthread_create(&T, NULL, RunArgsMain, &R);
  Check(WaitFlag(&PauseReached, 10000), "the translating thread paused in the site search");
  struct ChangeArgs C = {Context, Q, 0, NULL, NULL, FEXMAC_OK, 0};
  pthread_t CT;
  pthread_create(&CT, NULL, ChangeMain, &C);
  usleep(300000);
  const int EarlyDone = __atomic_load_n(&C.Done, __ATOMIC_ACQUIRE);
  Check(!EarlyDone, "the removal of another point waited while a reader was in the lock-free search (done early: %d)", EarlyDone);
  __atomic_store_n(&PauseRelease, 1, __ATOMIC_RELEASE);
  pthread_join(T, NULL);
  pthread_join(CT, NULL);
  fexmac_testing_set_registry_pause(1, NULL);
  CheckResult(C.Result, FEXMAC_OK, "the removal, after the reader went on");
  Check(R.Stop.reason == FEXMAC_STOP_HALT && CountA == 1, "the paused thread's call completed once: stop %s, %u", StopName(R.Stop.reason), CountA);
  fexmac_thread_destroy(R.Thread);
  fexmac_context_destroy(Context);
}

/* rs-rebind-while-in-call: a thread has read P's binding (pause 0) when P is removed and
 * re-registered with ANOTHER function and user data. The call in progress completes with
 * the old function and the old user data (never a mix); the next call reaches the new one. */
static void TestRebindWhileInCall(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t P = (uint64_t)(uintptr_t)M.Hole + 0x80;
  CountA = CountB = 0;
  Wrong = 0;
  CheckResult(fexmac_host_call_add(Context, P, CountHostA, &CountA), FEXMAC_OK, "add P -> A");
  struct Asm A = {M.Code, 0};
  const uint64_t Start = Here(&A);
  CallTo(&A, P);
  Hlt(&A);
  struct RunArgs R = {NULL, Start, M.StackTop, {0}};
  CheckResult(fexmac_thread_create(Context, &R.Thread), FEXMAC_OK, "thread");
  PauseReached = PauseRelease = 0;
  PauseArmed = 1;
  fexmac_testing_set_registry_pause(0, PauseOnce);
  pthread_t T;
  pthread_create(&T, NULL, RunArgsMain, &R);
  Check(WaitFlag(&PauseReached, 10000), "the thread read P's binding");
  CheckResult(fexmac_host_call_remove(Context, P), FEXMAC_OK, "remove P");
  CheckResult(fexmac_host_call_add(Context, P, CountHostB, &CountB), FEXMAC_OK, "add P -> B");
  __atomic_store_n(&PauseRelease, 1, __ATOMIC_RELEASE);
  pthread_join(T, NULL);
  fexmac_testing_set_registry_pause(0, NULL);
  Check(R.Stop.reason == FEXMAC_STOP_HALT && CountA == 1 && CountB == 0 && Wrong == 0,
        "the call in progress completed with the old registration: stop %s, A %u, B %u, mixed %" PRIu64, StopName(R.Stop.reason), CountA, CountB,
        (uint64_t)Wrong);
  R.Stop = RunFrom(R.Thread, Start, M.StackTop);
  Check(R.Stop.reason == FEXMAC_STOP_HALT && CountA == 1 && CountB == 1 && Wrong == 0, "the next call reaches the new one: A %u, B %u, mixed %" PRIu64,
        CountA, CountB, (uint64_t)Wrong);
  fexmac_thread_destroy(R.Thread);
  fexmac_context_destroy(Context);
}

/* rs-first-translation-race: thread A is paused in its lock-free search for point P's
 * site (pause 1, P never translated yet); thread B then translates and calls P (making its
 * site) and 300 more points (growing the table). A must find P's existing site through
 * the locked path, not make a second one: every call to P counted once, and the slow path
 * ran exactly once more for A (made-sites count, test build). */
static uint32_t RangeCounts[4096];
static fexmac_host_call_action RangeHost(fexmac_thread* T, fexmac_host_call* Call, void* U) {
  (void)T;
  if (U != RangeCounts || Call->index >= 4096) {
    __atomic_fetch_add(&Wrong, 1, __ATOMIC_RELAXED);
    return FEXMAC_HOST_CALL_RETURN;
  }
  __atomic_fetch_add(&RangeCounts[Call->index], 1, __ATOMIC_RELAXED);
  return FEXMAC_HOST_CALL_RETURN;
}
static void TestFirstTranslationRace(void) {
  fexmac_install_fault_handlers();
  struct Mem M = MapMem();
  Writable(&M);
  fexmac_context* Context = CreateContext(NULL, NULL);
  RegisterMem(Context, &M);
  const uint64_t Base = (uint64_t)(uintptr_t)M.Hole;
  memset(RangeCounts, 0, sizeof(RangeCounts));
  Wrong = 0;
  CheckResult(fexmac_host_call_add_range(Context, Base + 16, 16, 4000, RangeHost, RangeCounts), FEXMAC_OK, "range");
  struct Asm A = {M.Code, 0};
  const uint64_t Loop = Here(&A);
  Push(&A, RCX);
  Push(&A, R11);
  CallReg(&A, R11);
  Pop(&A, R11);
  Pop(&A, RCX);
  Bytes(&A, "49 83 c3 10");
  LoopRcx(&A, Loop);
  Hlt(&A);
  fexmac_thread *TA = NULL, *TB = NULL;
  fexmac_thread_create(Context, &TA);
  fexmac_thread_create(Context, &TB);
  /* one site made first, so the table exists and pause 1 is reached */
  fexmac_x86_state S = GetState(TA);
  S.gpr[R11] = Base + 16 * 3000;
  S.gpr[RCX] = 1;
  SetState(TA, &S);
  RunFrom(TA, Loop, M.StackTop);
  uint64_t Locks0 = 0;
  S = GetState(TA);
  S.gpr[R11] = Base + 16 * 1;
  S.gpr[RCX] = 1;
  SetState(TA, &S);
  struct RunArgs RA = {TA, Loop, M.StackTop, {0}};
  PauseReached = PauseRelease = 0;
  PauseArmed = 1;
  fexmac_testing_set_registry_pause(1, PauseOnce);
  pthread_t T;
  pthread_create(&T, NULL, RunArgsMain, &RA);
  Check(WaitFlag(&PauseReached, 10000), "A paused in its first search for point 0");
  fexmac_testing_host_call_registry_counts(&Locks0, NULL);
  S = GetState(TB);
  S.gpr[R11] = Base + 16 * 1;
  S.gpr[RCX] = 300;
  SetState(TB, &S);
  fexmac_stop St = RunFrom(TB, Loop, M.StackTop - 0x8000);
  uint64_t Locks1 = 0;
  fexmac_testing_host_call_registry_counts(&Locks1, NULL);
  Check(St.reason == FEXMAC_STOP_HALT, "B made point 0's site and 299 more: stop %s (slow paths %" PRIu64 ")", StopName(St.reason), Locks1 - Locks0);
  __atomic_store_n(&PauseRelease, 1, __ATOMIC_RELEASE);
  pthread_join(T, NULL);
  fexmac_testing_set_registry_pause(1, NULL);
  uint64_t Locks2 = 0;
  fexmac_testing_host_call_registry_counts(&Locks2, NULL);
  Check(RA.Stop.reason == FEXMAC_STOP_HALT && RangeCounts[0] == 2 && Wrong == 0, "A's call to point 0 completed: stop %s, point 0 called %u times (2 wanted)",
        StopName(RA.Stop.reason), RangeCounts[0]);
  int Bad = 0;
  for (int i = 1; i < 300; ++i) {
    Bad += RangeCounts[i] != 1;
  }
  Check(Bad == 0 && RangeCounts[2999] == 1, "points 1-299 once each (%d wrong), point 2999 once", Bad);
  printf("  slow paths: B %" PRIu64 ", A after release %" PRIu64 "\n", Locks1 - Locks0, Locks2 - Locks1);
  /* A again: its site exists, no slow path */
  fexmac_testing_host_call_registry_counts(&Locks1, NULL);
  S = GetState(TA);
  S.gpr[R11] = Base + 16 * 1;
  S.gpr[RCX] = 1;
  SetState(TA, &S);
  RunFrom(TA, Loop, M.StackTop);
  fexmac_testing_host_call_registry_counts(&Locks2, NULL);
  Check(RangeCounts[0] == 3, "point 0 a third time: %u", RangeCounts[0]);
  /* the range removed and registered again (every translation discarded): all 300 sites
   * exist, so translating the 300 points again must find each without the locked path */
  CheckResult(fexmac_host_call_remove(Context, Base + 16), FEXMAC_OK, "remove the range");
  CheckResult(fexmac_host_call_add_range(Context, Base + 16, 16, 4000, RangeHost, RangeCounts), FEXMAC_OK, "register it again");
  fexmac_testing_host_call_registry_counts(&Locks1, NULL);
  S = GetState(TB);
  S.gpr[R11] = Base + 16 * 1;
  S.gpr[RCX] = 300;
  SetState(TB, &S);
  St = RunFrom(TB, Loop, M.StackTop - 0x8000);
  fexmac_testing_host_call_registry_counts(&Locks2, NULL);
  Check(St.reason == FEXMAC_STOP_HALT && RangeCounts[0] == 4 && RangeCounts[299] == 2,
        "the 300 points again after re-registration: stop %s, point 0 %u (4), point 299 %u (2)", StopName(St.reason), RangeCounts[0], RangeCounts[299]);
  Check(Locks2 - Locks1 == 0, "their sites were found without the locked path: %" PRIu64 " slow paths (0 wanted; >0: sites lost from the table)",
        Locks2 - Locks1);
  fexmac_thread_destroy(TA);
  fexmac_thread_destroy(TB);
  fexmac_context_destroy(Context);
}
#endif

static const struct Subtest Subtests[] = {
  {"rs-churn", TestChurn, 0, NULL, NULL, 0},
  {"rs-memory-churn", TestMemoryChurn, 0, NULL, NULL, 0},
  {"rs-wide", TestWide, 0, NULL, NULL, 0},
  {"rs-cache-2page", TestCache2Page, 0, NULL, NULL, 0},
#ifdef REG_HOOKS
  {"rs-change-waits-for-reader", TestChangeWaitsForReader, 0, NULL, NULL, 0},
  {"rs-rebind-while-in-call", TestRebindWhileInCall, 0, NULL, NULL, 0},
  {"rs-first-translation-race", TestFirstTranslationRace, 0, NULL, NULL, 0},
#endif
};

int main(int argc, char** argv) {
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), (unsigned)EnvInt("RS_TIMEOUT", 3600));
}
