// SPDX-License-Identifier: MIT
//
// fexmac_allocator_test: the library's per-thread allocator state (Library.cpp,
// AllocatorThreadState), reproduced: the heap is set up on first use and given back from a
// C++ thread_local destructor when the thread exits.
extern "C" {
void rpmalloc_thread_initialize(void);
void rpmalloc_thread_finalize(void);
void TestInitializeAllocatorForThisThread(void);
void TestRunAfterFinalize(void (*Fn)(void*), void* Arg);
}

namespace {
struct AllocatorThreadState {
  bool Initialized {};
  ~AllocatorThreadState() {
    if (Initialized) {
      rpmalloc_thread_finalize();
    }
  }
};
} // namespace

extern "C" void TestInitializeAllocatorForThisThread(void) {
  static thread_local AllocatorThreadState State;
  if (!State.Initialized) {
    rpmalloc_thread_initialize();
    State.Initialized = true;
  }
}

// A thread_local constructed BEFORE the allocator state is destroyed AFTER it (thread_local
// objects are destroyed in the reverse order of construction): its function runs after the
// thread's heap was given back, as a later thread_local or pthread-key destructor would.
namespace {
struct AfterFinalize {
  void (*Fn)(void*) {};
  void* Arg {};
  ~AfterFinalize() {
    if (Fn) {
      Fn(Arg);
    }
  }
};
} // namespace

extern "C" void TestRunAfterFinalize(void (*Fn)(void*), void* Arg) {
  static thread_local AfterFinalize State;
  State.Fn = Fn;
  State.Arg = Arg;
}
