// SPDX-License-Identifier: MIT
//
// fexmac_allocator_test: the library's per-thread allocator state (Library.cpp,
// AllocatorThreadState), reproduced: the heap is set up on first use and given back from a
// C++ thread_local destructor when the thread exits.
extern "C" {
void rpmalloc_thread_initialize(void);
void rpmalloc_thread_finalize(void);
void TestInitializeAllocatorForThisThread(void);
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
