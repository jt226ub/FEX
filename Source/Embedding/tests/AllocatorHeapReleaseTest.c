// SPDX-License-Identifier: MIT
//
// fexmac_allocator_test: the core allocator (rpmalloc) as FEX builds it, white box. The
// allocator's source is included below as part of this translation unit (with FEX's
// compile definitions, set by the build), so the test can see its heaps and pages.
//
//   fexmac_allocator_test [subtest ...]       (no argument: every subtest)
//
// Since round 5 the library gives a host thread's heap back when the thread exits (a C++
// thread_local destructor calls rpmalloc_thread_finalize; AllocatorThreadExit.cpp does the
// same here). The heap goes on the allocator's queue for the next thread that starts. The
// allocator decides whether a free is the owner's (plain list updates) or another
// thread's (atomic deferred list) by comparing the heap's owner_thread with the freeing
// thread's id, which on macOS arm64 is tpidrro_el0. macOS gives that value to the next
// thread it creates. Unless a queued heap's owner is cleared, a new thread with the dead
// thread's id frees into the queued heap as if it owned it, while a starting thread may
// be taking the heap over: both change the same lists without synchronisation (found by
// the round 5 gate, round1-work/r5-reports/tsan-allocator.md).
//
//  1. released-heap-owner: thread A allocates and exits through the library's path; the
//     heap it gave back must be on the queue and must no longer carry A's id.
//  2. recycled-id-not-owner: threads are created (at most 256) until one has A's recycled
//     id (none in 256 is a FAILURE, not a skip); that thread must not pass the owner test
//     for the page of a block A allocated, and its free of the block must take the
//     deferred path (the page's or heap's atomic list).
//  3. recycled-id-stress [rounds]: A allocates 4,096 blocks and exits; then D (created
//     first, so it gets A's id) frees them while C starts (taking A's heap) and allocates
//     and frees blocks it fills with a pattern. A crash or a changed pattern is a failure.
//     ALLOC_STRESS_ROUNDS sets the rounds (default 300). Under ThreadSanitizer, the
//     signature of the race (block_deallocate's local path or page_is_thread_heap against
//     heap_allocate, page_get_local_free_block, heap_pop_local_free) must not appear.
#include RPMALLOC_SOURCE

#include <pthread.h>

// AllocatorThreadExit.cpp: the library's per-thread allocator state, reproduced.
void TestInitializeAllocatorForThisThread(void);

static int Failures;
#define CHECK(Cond, ...)               \
  do {                                 \
    if (!(Cond)) {                     \
      printf("  FAIL: " __VA_ARGS__);  \
      printf("\n");                    \
      ++Failures;                      \
    }                                  \
  } while (0)

static int HeapIsQueued(heap_t* Heap) {
  heap_lock_acquire();
  int Found = 0;
  for (heap_t* H = global_heap_queue; H; H = H->next) {
    if (H == Heap) {
      Found = 1;
    }
  }
  heap_lock_release();
  return Found;
}

typedef struct {
  void* Block;
  heap_t* Heap;
  uintptr_t Id;
} AState;

static void* ThreadA(void* Arg) {
  AState* S = Arg;
  TestInitializeAllocatorForThisThread();
  S->Block = rpmalloc(64);
  S->Heap = get_thread_heap();
  S->Id = get_thread_id();
  return NULL; // the thread_local destructor gives the heap back
}

static void RunA(AState* S) {
  memset(S, 0, sizeof(*S));
  pthread_t T;
  pthread_create(&T, NULL, ThreadA, S);
  pthread_join(T, NULL);
}

static page_t* PageOf(void* Block) {
  span_t* Span = block_get_span(Block);
  return span_get_page_from_block(Span, Block);
}

static void TestReleasedHeapOwner(void) {
  AState S;
  RunA(&S);
  CHECK(S.Heap && S.Heap != global_heap_default, "thread A had no heap of its own");
  CHECK(HeapIsQueued(S.Heap), "A's heap is not on the queue after A exited (the finalize path did not run)");
  CHECK(S.Heap->owner_thread != S.Id, "the queued heap still carries A's thread id %#lx", (unsigned long)S.Id);
  rpfree(S.Block);
}

typedef struct {
  AState* A;
  uintptr_t Id;
  int Matched;
  int IsOwner;
  int LocalFreeChanged;
  int DeferredSeen;
} DState;

static void* ThreadD(void* Arg) {
  DState* D = Arg;
  D->Id = get_thread_id();
  if (D->Id != D->A->Id) {
    return NULL;
  }
  D->Matched = 1;
  page_t* Page = PageOf(D->A->Block);
  D->IsOwner = page_is_thread_heap(Page);
  block_t* LocalBefore = Page->local_free;
  unsigned long long PageDeferredBefore = atomic_load(&Page->thread_free);
  uintptr_t HeapDeferredBefore = atomic_load(&D->A->Heap->thread_free[Page->page_type]);
  rpfree(D->A->Block);
  D->LocalFreeChanged = Page->local_free != LocalBefore;
  D->DeferredSeen = atomic_load(&Page->thread_free) != PageDeferredBefore ||
                    atomic_load(&D->A->Heap->thread_free[Page->page_type]) != HeapDeferredBefore;
  return NULL;
}

static void TestRecycledIdNotOwner(void) {
  AState S;
  RunA(&S);
  DState D = {&S, 0, 0, 0, 0, 0};
  int Tries = 0;
  while (!D.Matched && Tries < 256) {
    ++Tries;
    pthread_t T;
    pthread_create(&T, NULL, ThreadD, &D);
    pthread_join(T, NULL);
  }
  printf("  thread A's id %#lx came back after %d thread creation(s)%s\n", (unsigned long)S.Id, Tries, D.Matched ? "" : ": NEVER");
  CHECK(D.Matched, "no new thread got A's recycled id in 256 creations (the test could not check anything)");
  if (D.Matched) {
    CHECK(!D.IsOwner, "a new thread with A's recycled id passes the owner test for A's page (heap %p, queued %d)", (void*)S.Heap,
          HeapIsQueued(S.Heap));
    CHECK(!D.LocalFreeChanged && D.DeferredSeen, "its free took the owner's path (local list changed %d, deferred list changed %d)",
          D.LocalFreeChanged, D.DeferredSeen);
  }
}

#define STRESS_BLOCKS 4096
static void* StressBlocks[STRESS_BLOCKS];
static atomic_int StressGo;
static atomic_int StressBad;
static uintptr_t StressIdA, StressIdD;

static void* StressA(void* Arg) {
  (void)Arg;
  TestInitializeAllocatorForThisThread();
  StressIdA = get_thread_id();
  for (int i = 0; i < STRESS_BLOCKS; ++i) {
    StressBlocks[i] = rpmalloc(64);
  }
  return NULL;
}
static void* StressD(void* Arg) {
  (void)Arg;
  StressIdD = get_thread_id();
  while (!atomic_load(&StressGo)) {
  }
  for (int i = 0; i < STRESS_BLOCKS; ++i) {
    rpfree(StressBlocks[i]);
  }
  return NULL;
}
static void* StressC(void* Arg) {
  (void)Arg;
  while (!atomic_load(&StressGo)) {
  }
  TestInitializeAllocatorForThisThread(); // takes A's heap from the queue
  unsigned char* Local[256];
  for (int r = 0; r < 2000; ++r) {
    for (int i = 0; i < 256; ++i) {
      Local[i] = rpmalloc(64);
      memset(Local[i], i, 64);
    }
    for (int i = 0; i < 256; ++i) {
      for (int k = 0; k < 64; ++k) {
        if (Local[i][k] != (unsigned char)i) {
          atomic_fetch_add(&StressBad, 1);
          break;
        }
      }
    }
    for (int i = 0; i < 256; ++i) {
      rpfree(Local[i]);
    }
  }
  return NULL;
}

static void TestRecycledIdStress(void) {
  const char* E = getenv("ALLOC_STRESS_ROUNDS");
  int Rounds = E ? atoi(E) : 300;
  int Same = 0;
  for (int r = 0; r < Rounds; ++r) {
    pthread_t A, C, D;
    atomic_store(&StressGo, 0);
    pthread_create(&A, NULL, StressA, NULL);
    pthread_join(A, NULL);
    pthread_create(&D, NULL, StressD, NULL);
    pthread_create(&C, NULL, StressC, NULL);
    atomic_store(&StressGo, 1);
    pthread_join(C, NULL);
    pthread_join(D, NULL);
    Same += StressIdD == StressIdA;
  }
  printf("  %d rounds, the freeing thread had the dead thread's id in %d, blocks found changed: %d\n", Rounds, Same,
         atomic_load(&StressBad));
  CHECK(atomic_load(&StressBad) == 0, "blocks changed while in use");
  CHECK(Same > 0, "the freeing thread never had the dead thread's id (the stress checked nothing)");
}

static const struct {
  const char* Name;
  void (*Fn)(void);
} Subtests[] = {
  {"released-heap-owner", TestReleasedHeapOwner},
  {"recycled-id-not-owner", TestRecycledIdNotOwner},
  {"recycled-id-stress", TestRecycledIdStress},
};

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  rpmalloc_initialize(0);
  int Ran = 0;
  for (size_t i = 0; i < sizeof(Subtests) / sizeof(Subtests[0]); ++i) {
    int Selected = argc < 2;
    for (int a = 1; a < argc; ++a) {
      Selected |= !strcmp(argv[a], Subtests[i].Name);
    }
    if (!Selected) {
      continue;
    }
    int Before = Failures;
    printf("%s\n", Subtests[i].Name);
    Subtests[i].Fn();
    printf("%s: %s\n", Failures == Before ? "ok  " : "FAIL", Subtests[i].Name);
    ++Ran;
  }
  if (!Ran) {
    printf("no such subtest\n");
    return 2;
  }
  printf("%d subtest(s), %s\n", Ran, Failures ? "FAILED" : "all passed");
  return Failures ? 1 : 0;
}
