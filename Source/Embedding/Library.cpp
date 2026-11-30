// SPDX-License-Identifier: MIT
//
// fexmac: contexts, threads, guest state and running guest code. See fexmac.h.
//
// Locking. One registry lock guards the tables of live handles, every thread's Running
// and InCallback flags and every context's ActiveCalls count, so that checking a handle
// and changing its state is one step: a thread cannot be destroyed between the check
// in fexmac_thread_run and the moment it is marked running, and a context cannot be
// destroyed while a call that uses it is in progress. A context's ThreadsMutex may be
// taken while the registry lock is held, never the reverse.
#include <FEXCore/Utils/GuardedCopy.h>
#include "Internal.h"
#ifdef FEXMAC_TESTING
#include "fexmac_testing.h"
#endif

#include "Common/HostFeatures.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/CPUID.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/SignalScopeGuards.h>
#include <FEXCore/Utils/TypeDefines.h>
#include <FEXCore/Utils/IntervalList.h>
#include <FEXCore/fextl/set.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <mach/vm_param.h>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_set>

namespace fexmac {
namespace {
  pthread_key_t CurrentThreadKey;
  pthread_once_t CurrentThreadKeyOnce = PTHREAD_ONCE_INIT;
#ifdef FEXMAC_TESTING
  std::atomic<bool> TestForceLRCPC3 {false};
#endif
  void CreateCurrentThreadKey() {
    pthread_key_create(&CurrentThreadKey, nullptr);
  }
} // namespace

fexmac_thread* GetCurrentThread() {
  pthread_once(&CurrentThreadKeyOnce, CreateCurrentThreadKey);
  return static_cast<fexmac_thread*>(pthread_getspecific(CurrentThreadKey));
}

void SetCurrentThread(fexmac_thread* Thread) {
  pthread_once(&CurrentThreadKeyOnce, CreateCurrentThreadKey);
  pthread_setspecific(CurrentThreadKey, Thread);
}

void WriteRaw(const char* Message) {
  size_t Length = 0;
  while (Message[Length]) {
    ++Length;
  }
  (void)!::write(STDERR_FILENO, Message, Length);
}

void WriteHex(uint64_t Value) {
  char Buffer[19] = "0x";
  int Digits = 1;
  for (uint64_t V = Value >> 4; V; V >>= 4) {
    ++Digits;
  }
  for (int i = 0; i < Digits; ++i) {
    const unsigned Nibble = (Value >> (4 * (Digits - 1 - i))) & 0xF;
    Buffer[2 + i] = static_cast<char>(Nibble < 10 ? '0' + Nibble : 'a' + Nibble - 10);
  }
  Buffer[2 + Digits] = '\0';
  WriteRaw(Buffer);
}

void ProtectInterruptPage(fexmac_thread* Thread, bool ReadOnly) {
  ::mprotect(InterruptPage(Thread), FEXCore::Utils::FEX_HOST_PAGE_SIZE, ReadOnly ? PROT_READ : PROT_READ | PROT_WRITE);
}

namespace {
  std::mutex RegistryMutex;
  std::unordered_set<const void*> LiveContexts;
  std::unordered_set<const void*> LiveThreads;
  // The core's configuration and log hooks are process-wide: one context at a time.
  bool ContextExists {};

  // Log routing. The core's hooks are plain function pointers, so the embedder's
  // callback lives here.
  fexmac_log_fn LogFn {};
  void* LogUserData {};

  // Set while the embedder's log callback runs on this host thread. The core can log
  // while the library holds its registry lock, so a callback that called back into the
  // library could deadlock; such calls are refused with FEXMAC_ERROR_BUSY (or ignored,
  // for the functions that return no result). Never read from a signal handler.
  thread_local bool InLogCallback {};

  void MsgHandler(LogMan::DebugLevels Level, const char* Message) {
    if (InFaultHandling()) {
      // Never call the embedder or stdio from a signal handler.
      WriteRaw("fexmac: core message during fault handling: ");
      WriteRaw(Message);
      WriteRaw("\n");
      return;
    }
    if (LogFn) {
      // The core can log while translating for a running guest thread, in the guest's
      // floating-point mode: the callback runs in the host's.
      HostFPScope HostMode;
      InLogCallback = true;
      LogFn(static_cast<fexmac_log_level>(Level), Message, LogUserData);
      InLogCallback = false;
    } else {
      fprintf(stderr, "[%s] %s\n", LogMan::DebugLevelStr(Level), Message);
      fflush(stderr);
    }
  }

  void AssertHandler(const char* Message) {
    MsgHandler(LogMan::ASSERT, Message);
  }

  void InstallLogging(fexmac_log_fn Fn, void* UserData) {
    LogFn = Fn;
    LogUserData = UserData;
    LogMan::Throw::InstallHandler(AssertHandler);
    LogMan::Msg::InstallHandler(MsgHandler);
  }

  void RemoveLogging() {
    LogMan::Throw::UnInstallHandler();
    LogMan::Msg::UnInstallHandler();
    LogFn = nullptr;
    LogUserData = nullptr;
  }

  // Every host thread that runs guest code or creates threads needs the core
  // allocator's per-thread state. Initialising it again is harmless; this just avoids
  // the call on every run.
  //
  // The heap is given back when the host thread exits: the first review of round 5 (D4)
  // found every host thread that had used the library leaving its allocator heap behind
  // (with its 256 MB spans, about 1 GB of reserved address space each), until thread
  // creation failed after some 128,000 host threads. The core allocator (rpmalloc) has a
  // pthread key destructor for this, but on macOS it runs after the thread's
  // thread-local variables are torn down, so it no longer finds the heap (measured: it
  // saw the default heap every time). A C++ thread_local's destructor runs before that.
  struct AllocatorThreadState {
    bool Initialized {};
    ~AllocatorThreadState() {
      if (Initialized) {
        FEXCore::Allocator::FinalizeThread();
      }
    }
  };
  void InitializeAllocatorForThisThread() {
    static thread_local AllocatorThreadState State;
    if (!State.Initialized) {
      FEXCore::Allocator::InitializeThread();
      State.Initialized = true;
    }
  }

  // The child of a fork sometimes starts with its thread's MAP_JIT memory writable and not
  // executable, although the forking thread had it executable: the first jump into
  // translated code (the dispatcher) then dies with SIGBUS, an instruction-abort
  // permission fault. Seen in about 1 child in 200 (fexmac_c_test cache-fork: 5 of 1,000)
  // and reproduced without the library: a program that maps MAP_JIT code, forks and
  // calls the code in the child loses 9 of 5,000 children, and none of 5,000 when the
  // child first calls pthread_jit_write_protect_np(1) (round 4, A7). macOS documents no
  // fork rule for this per-thread state, so the library sets it in every child: from a
  // pthread_atfork child handler (registered with the first context) and in
  // fexmac_after_fork. Async-signal-safe (it is a per-thread register write).
  void ProtectJITInForkChild() {
    pthread_jit_write_protect_np(1);
  }

  bool InCallbackOnThisHostThread() {
    auto* Current = GetCurrentThread();
    return Current && Current->InCallback;
  }

  // Holds a context in use for the length of a call that does not keep the registry
  // lock, so fexmac_context_destroy refuses meanwhile.
  class ContextUse {
  public:
    explicit ContextUse(fexmac_context* Context) {
      std::lock_guard Lock {RegistryMutex};
      if (Context && LiveContexts.contains(Context)) {
        ++Context->ActiveCalls;
        Held = Context;
      }
    }
    ~ContextUse() {
      if (Held) {
        std::lock_guard Lock {RegistryMutex};
        --Held->ActiveCalls;
      }
    }
    ContextUse(const ContextUse&) = delete;
    ContextUse& operator=(const ContextUse&) = delete;
    explicit operator bool() const {
      return Held != nullptr;
    }

  private:
    fexmac_context* Held {};
  };

  // ---- Caller-allocated structures with a struct_size ----

  // struct_size must be the size of a layout this library knows, or nothing is read or
  // written: a garbage size (an uninitialised structure) must never make the library write
  // past the caller's object. Version 2.0 is the first layout of each structure, so its
  // size is the only one; a later minor version that grows a structure adds the older
  // size here and handles it field by field.
  template<typename T>
  bool KnownSize(const T* Value) {
    return Value->struct_size == sizeof(T);
  }
  // fexmac_config: 2.0/2.1 (72 bytes, up to reserved2) or this version's layout.
  // 2.2: 96 bytes, up to cache_build_identity_size.
  constexpr uint32_t ConfigSize21 = offsetof(fexmac_config, reserved2) + sizeof(uint32_t);
  constexpr uint32_t ConfigSize22 = offsetof(fexmac_config, cache_build_identity_size) + sizeof(size_t);
  static_assert(sizeof(fexmac_config) == 104);
  static_assert(ConfigSize21 == 72);
  static_assert(ConfigSize22 == 96);
  // fexmac_translation_counters: before 2.4 without blocks_byte_checked.
  constexpr uint32_t CountersSize23 = offsetof(fexmac_translation_counters, blocks_byte_checked);
  template<>
  bool KnownSize(const fexmac_translation_counters* Value) {
    return Value->struct_size == CountersSize23 || Value->struct_size == sizeof(fexmac_translation_counters);
  }
  template<>
  bool KnownSize(const fexmac_config* Value) {
    return Value->struct_size == ConfigSize21 || Value->struct_size == ConfigSize22 || Value->struct_size == sizeof(fexmac_config);
  }

  // ---- Leaving the dispatcher ----

  // Leaves the dispatcher the way the core itself does when a thread is stopped: reset
  // the stack to where the dispatcher saved it on entry and jump to its stop handler,
  // which restores the host's callee-saved registers and returns from ExecuteThread.
  // Only valid when the guest's registers are already written back to the frame, which
  // is the case in the system call and synchronous exception handlers (the core spills
  // them before calling either), so the stop handler's non-spilling entry is used.
  [[noreturn]]
  __attribute__((naked)) void JumpToStopHandler(uint64_t /*StackLocation*/, uint64_t /*Target*/) {
    asm volatile("mov sp, x0\n\t"
                 "br x1\n\t");
  }

  [[noreturn]]
  void LeaveDispatcher(fexmac_thread* Thread, FEXCore::Core::CpuStateFrame* Frame) {
    const uint64_t Target = Thread->Context->Delegator->GetConfig().ThreadStopHandlerAddress;
    JumpToStopHandler(Frame->ReturningStackLocation, Target);
  }

  // Called by the core, from the dispatcher, for guest exceptions it detects without a
  // host fault (hlt, ud2, int3, ...). Guest state is in the frame.
  [[noreturn]]
  void SynchronousExceptionHandler(FEXCore::Context::Context*, FEXCore::Core::CpuStateFrame* Frame) {
    auto* Thread = static_cast<fexmac_thread*>(Frame->Thread->FrontendPtr);
    const auto& Fault = Frame->SynchronousFaultData;
    fexmac_stop Stop {};
    Stop.struct_size = sizeof(Stop);
    Stop.reason = FEXMAC_STOP_GUEST_FAULT;
    Stop.instruction_address = Frame->State.rip;
    Stop.signal = Fault.Signal;
    Stop.trap_number = Fault.TrapNo;
    Stop.si_code = Fault.si_code;
    Stop.error_code = Fault.err_code;
    Stop.fault_address = Fault.FaultAddress;

    // A user-mode `hlt` is a general protection fault at the instruction. The core
    // leaves rip on it. Its byte was readable when the instruction was translated, but
    // not necessarily now: the embedder may have made the page inaccessible since,
    // without telling the library (round 4, G0: reading it ended the process). Then x86
    // would have faulted fetching the instruction, and so does the guest here.
    constexpr uint8_t HLT = 0xF4;
    if (Fault.Signal == FEXCore::Core::FAULT_SIGSEGV && Fault.TrapNo == FEXCore::X86State::X86_TRAPNO_GP) {
      // One guarded read (FEXCore::Utils::GuardedCopy): no gap between a check and it.
      uint8_t Byte = 0;
      if (!GuestCodeReadable(Thread->Context, Frame->State.rip, 1) ||
          !FEXCore::Utils::GuardedCopy(&Byte, reinterpret_cast<const void*>(Frame->State.rip), 1)) {
        Stop.trap_number = FEXCore::X86State::X86_TRAPNO_PF;
        DescribePageFault(Thread->Context, &Stop, Frame->State.rip, FEXMAC_ACCESS_EXECUTE, SIGSEGV, true);
        Thread->PendingStop = Stop;
        LeaveDispatcher(Thread, Frame);
      }
      if (Byte == HLT) {
        Stop.reason = FEXMAC_STOP_HALT;
      }
    }
    // The core marks a block it could not translate at all (CompileBlockOrFault).
    if (Fault.Untranslatable) {
      Stop.reason = FEXMAC_STOP_UNSUPPORTED_INSTRUCTION;
    }
    // The only page fault the core raises itself is an instruction fetch from memory
    // QueryGuestExecutableRange says is not executable (NoExecOrPartialOp), at the first
    // byte it could not read. Describe it from the registered memory, as for data.
    // The address reported is x86's: the processor fetches an instruction page by page, so
    // the fault address is the first byte of the instruction that lies in the page it could
    // not fetch from: the instruction's own address, or the start of the next page for an
    // instruction that straddles into it. The translator reads byte by byte, and a page
    // made inaccessible between two of its reads (an embedder's raw mprotect) gave the
    // address of a byte in the MIDDLE of the instruction (round 5, fifth review: rip+1,
    // about one run in 200 of mc-smc-checked-fetch-protnone).
    if (Fault.TrapNo == FEXCore::X86State::X86_TRAPNO_PF && !Fault.Untranslatable) {
      const uint64_t Rip = Frame->State.rip;
      uint64_t Address = Fault.FaultAddress;
      if (Address > Rip && Address - Rip < 16) {
        Address = std::max(Rip, Address & ~(GuestMemory::GuestPage - 1));
      }
      DescribePageFault(Thread->Context, &Stop, Address, FEXMAC_ACCESS_EXECUTE, SIGSEGV, true);
    }
    Thread->PendingStop = Stop;
    LeaveDispatcher(Thread, Frame);
  }

  // ---- Guest state ----

  // What a user-mode program can set (popf, sigreturn): CF PF AF ZF SF TF DF OF NT AC ID.
  // Bit 1 and IF (bit 9) always read as set in user mode; IOPL, RF, VM, VIF and VIP are
  // system state that user mode cannot set, and the core does not honour.
  constexpr uint32_t X86UserFlags = 0x00244DD5;
  constexpr uint32_t X86FixedFlags = 0x00000202;

  void ReadState(fexmac_thread* Thread, fexmac_x86_state* Out) {
    auto* CTX = Thread->Context->CTX.get();
    const auto& State = Thread->Thread->CurrentFrame->State;
    const uint32_t Size = Out->struct_size;
    memset(Out, 0, sizeof(*Out));
    Out->struct_size = Size;
    memcpy(Out->gpr, State.gregs, sizeof(Out->gpr));
    Out->rip = State.rip;
    // The core's reconstruction also ORs in the bytes where it keeps NZCV (flag slots 24
    // to 27, shifted into bits 24 to 31), so bit 31 could read as set (0x80000a03 after an
    // rcl that set OF). Only the user-mode flags are reported, with bit 1 and IF set.
    Out->rflags = (CTX->ReconstructCompactedEFLAGS(Thread->Thread, false, nullptr, 0) & X86UserFlags) | X86FixedFlags;
    Out->fs_base = State.fs_cached;
    Out->gs_base = State.gs_cached;
    Out->cs = State.cs_idx;
    Out->ds = State.ds_idx;
    Out->es = State.es_idx;
    Out->fs = State.fs_idx;
    Out->gs = State.gs_idx;
    Out->ss = State.ss_idx;
    Out->mxcsr = State.mxcsr;
    Out->mxcsr_mask = 0xFFFF;
    Out->fcw = State.FCW;
    Out->ftw = State.AbridgedFTW;
    Out->fip = State.FIP;

    using namespace FEXCore::X86State;
    uint16_t FSW = static_cast<uint16_t>((State.flags[X87FLAG_TOP_LOC] & 0b111) << 11);
    for (unsigned Bit : {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 10U, 14U, 15U}) {
      FSW |= static_cast<uint16_t>((State.flags[X87FLAG_BASE + Bit] & 1) << Bit);
    }
    Out->fsw = FSW;
    memcpy(Out->mm, State.mm, sizeof(Out->mm));

    __uint128_t Low[16] {};
    __uint128_t High[16] {};
    CTX->ReconstructXMMRegisters(Thread->Thread, Low, High);
    memcpy(Out->xmm, Low, sizeof(Out->xmm));
    memcpy(Out->ymm_high, High, sizeof(Out->ymm_high));
  }

  void WriteState(fexmac_thread* Thread, const fexmac_x86_state* In) {
    auto* CTX = Thread->Context->CTX.get();
    auto& State = Thread->Thread->CurrentFrame->State;
    // A new state starts no instruction half way: no undo record applies to it (defence in
    // depth; the undo-fix review of round 5, L1).
    State.UndoMask = 0;
    memcpy(State.gregs, In->gpr, sizeof(In->gpr));
    State.rip = In->rip;
    // Only what a user-mode sigreturn may set; system and reserved bits are ignored.
    CTX->SetFlagsFromCompactedEFLAGS(Thread->Thread, (static_cast<uint32_t>(In->rflags) & X86UserFlags) | X86FixedFlags);
    State.fs_cached = In->fs_base;
    State.gs_cached = In->gs_base;

    // Selectors index the context's 8192-entry table (both TI values), so any 16-bit
    // value reads a valid entry.
    using CPUState = FEXCore::Core::CPUState;
    State.cs_idx = In->cs;
    State.ds_idx = In->ds;
    State.es_idx = In->es;
    State.ss_idx = In->ss;
    State.fs_idx = In->fs;
    State.gs_idx = In->gs;
    State.cs_cached = CPUState::CalculateGDTBase(*CPUState::GetSegmentFromIndex(State, State.cs_idx));
    State.ds_cached = CPUState::CalculateGDTBase(*CPUState::GetSegmentFromIndex(State, State.ds_idx));
    State.es_cached = CPUState::CalculateGDTBase(*CPUState::GetSegmentFromIndex(State, State.es_idx));
    State.ss_cached = CPUState::CalculateGDTBase(*CPUState::GetSegmentFromIndex(State, State.ss_idx));

    // The guest's floating-point mode, applied when guest code next runs (also when this
    // is called from a callback). Only a changed value changes it: writing back the state
    // that get_state read keeps the mode exactly as the guest left it, including an x87
    // rounding mode set by fldcw with X87REDUCEDPRECISION (which shares FPCR with MXCSR's).
    if (In->mxcsr != State.mxcsr) {
      Thread->GuestFPCR = FPCRModeFromMXCSR(In->mxcsr);
    }
    if (FEXCore::Config::Get_X87REDUCEDPRECISION() && ((In->fcw ^ State.FCW) & 0x0C00)) {
      Thread->GuestFPCR = (Thread->GuestFPCR & ~(3ull << 22)) | FPCRModeFromRounding(In->fcw >> 10);
    }
    State.mxcsr = In->mxcsr;
    State.FCW = In->fcw;
    State.AbridgedFTW = In->ftw;
    State.FIP = In->fip;

    using namespace FEXCore::X86State;
    State.flags[X87FLAG_TOP_LOC] = (In->fsw >> 11) & 0b111;
    for (unsigned Bit : {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 10U, 14U, 15U}) {
      State.flags[X87FLAG_BASE + Bit] = (In->fsw >> Bit) & 1;
    }
    memcpy(State.mm, In->mm, sizeof(State.mm));

    __uint128_t Low[16];
    __uint128_t High[16];
    memcpy(Low, In->xmm, sizeof(Low));
    memcpy(High, In->ymm_high, sizeof(High));
    CTX->SetXMMRegistersFromState(Thread->Thread, Low, High);
  }

  // Under the registry lock: state may be touched when the thread is not running, or
  // from its own system call callback on the host thread running it.
  bool MayAccessState(fexmac_thread* Thread) {
    if (!Thread->Running) {
      return true;
    }
    return (Thread->InCallback || Thread->InHost.load(std::memory_order_relaxed)) && GetCurrentThread() == Thread;
  }

  // The core keeps a private stack of return addresses so that guest `call` and `ret`
  // pair up as host calls and returns. It has an inaccessible guard page on each side;
  // guard pages are a whole host page, larger than a guest page on Apple silicon.
  // Running into a guard page is handled in Faults.cpp.
  bool AllocateCallRetStack(fexmac_thread* Thread) {
    constexpr size_t Guard = FEXCore::Utils::FEX_HOST_PAGE_SIZE;
    constexpr size_t Size = FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE;
    void* Alloc = ::mmap(nullptr, Size + 2 * Guard, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Alloc == MAP_FAILED) {
      return false;
    }
    const auto Base = reinterpret_cast<uint64_t>(Alloc) + Guard;
    if (::mprotect(reinterpret_cast<void*>(Base), Size, PROT_READ | PROT_WRITE) != 0) {
      ::munmap(Alloc, Size + 2 * Guard);
      return false;
    }
    Thread->CallRetAllocation = Alloc;
    Thread->CallRetAllocationSize = Size + 2 * Guard;
    Thread->Thread->CallRetStackBase = reinterpret_cast<void*>(Base);
    // Start a quarter of the way in, as FEX's Linux layer does, leaving room both ways.
    Thread->CallRetDefault = Base + Size / 4;
    Thread->Thread->CurrentFrame->State.callret_sp = Thread->CallRetDefault;
    return true;
  }

#ifdef FEXMAC_TESTING
  std::atomic<void (*)()> TestInvalidationHook {};
  // fexmac_testing_set_write_guest_stack_hook: in WriteGuestStack (HostCall.inl) between its
  // look at the registration and its copy.
  std::atomic<void (*)(uint64_t)> TestWriteGuestStackHook {};
  // Called where the core reports guest code it starts executing: in CompileBlock after
  // compiling and before storing to the code cache.
  std::atomic<void (*)(uint64_t, uint64_t, void*)> TestMarkHook {};
  std::atomic<void*> TestMarkHookData {};
  // fexmac_testing_break_ordering_switch: deliberately wrong switches, to show that the
  // switch tests can fail.
  std::atomic<uint32_t> TestBreakOrdering {};
#endif

  void Invalidate(fexmac_context* Context, FEXCore::Core::InternalThreadState* CallingThread, uint64_t Start, uint64_t Length) {
    std::lock_guard ThreadsLock {Context->ThreadsMutex};
    // Holding the core's invalidation lock keeps other threads from compiling or linking
    // blocks for the range meanwhile. A guest thread defers its signals; any other thread
    // masks the asynchronous ones.
    auto Lock =
      FEXCore::GuardSignalDeferringSectionWithFallback(Context->CTX->GetCodeInvalidationMutex(), CallingThread, InvalidationSignalMask());
#ifdef FEXMAC_TESTING
    if (auto Hook = TestInvalidationHook.load()) {
      Hook();
    }
#endif
    InvalidateLocked(Context, Start, Length);
  }

  // ---- Ordering deferred while single-threaded (TSODEFERRED) ----
  //
  // With the option, the context starts with the core's TSO emulation deferred: code is
  // translated without ordering. x86 ordering is only observable by another agent
  // touching the same memory at the same time, so while one guest thread exists and no
  // memory is declared shared nothing can tell. When a second thread is created, or the
  // embedder declares memory shared, EnableOrderingLocked switches ordering on for good:
  //
  //  1. With ThreadsMutex and the core's invalidation lock held exclusively: the core's
  //     flags flip and every translation of every thread and code buffer is discarded.
  //     Translation (and the code cache lookup and store, whose key carries the effective
  //     ordering) runs under that lock shared, so a block is either finished and inserted
  //     before step 1 (and discarded by it) or made entirely with ordering on.
  //  2. Under the registry lock: every thread running translated code (Running and not in
  //     its system call callback) is counted in OrderingAcksPending, marked
  //     OrderingAckPending and asked to resync (interrupt fault page made read-only).
  //     Every other thread is in host code that returns to the dispatcher's lookup, and
  //     its call/return stack is cleared here, where it cannot be pushed to.
  //  3. OrderingDeferred becomes false.
  //
  // A counted thread acknowledges (AcknowledgeOrdering) on its own host thread at its
  // next resync (a block entry or loop back-edge: Faults.cpp), system call or end of run,
  // each a point where it next looks code up anew; it first clears its own call/return
  // stack, which may hold return addresses into discarded code that it pushed after
  // step 1 (a return lands inside a block, past any check). fexmac_thread_run does not
  // start guest code while OrderingAcksPending is non-zero, and
  // fexmac_context_mark_memory_shared does not return until it is zero. So once any
  // other agent can run, no thread can reach code made without ordering. The argument in
  // full is in docs/macOS-embedding-interface.md ("Ordering deferred while
  // single-threaded").
  void ClearCallRet(fexmac_thread* Thread) {
    FEXCore::Allocator::VirtualDontNeed(Thread->Thread->CallRetStackBase, FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE);
  }
} // namespace

void ClearCallRetStack(fexmac_thread* Thread) {
  ClearCallRet(Thread);
}

namespace {

  // The caller holds OrderingSwitchMutex.
  void EnableOrderingLocked(fexmac_context* Context) {
    if (!Context->OrderingDeferred.load(std::memory_order_acquire)) {
      return;
    }
#ifdef FEXMAC_TESTING
    const uint32_t Break = TestBreakOrdering.load();
#else
    constexpr uint32_t Break = 0;
#endif
    auto* Current = GetCurrentThread();
    auto* Calling = Current && Current->Context == Context ? Current->Thread : nullptr;
    {
      std::lock_guard ThreadsLock {Context->ThreadsMutex};
      auto Lock =
        FEXCore::GuardSignalDeferringSectionWithFallback(Context->CTX->GetCodeInvalidationMutex(), Calling, InvalidationSignalMask());
      Context->CTX->SetTSOEmulationDeferred(false);
      if (!(Break & BreakOrderingNoDiscard)) {
        InvalidateLocked(Context, 0, GuestMemory::AddressLimit);
      }
    }
    {
      std::lock_guard Registry {RegistryMutex};
      std::lock_guard ThreadsLock {Context->ThreadsMutex};
      for (auto* Thread : Context->Threads) {
        if (!LiveThreads.contains(Thread)) {
          continue;
        }
        // A thread in a host function (InHost, changed under this lock while ordering is
        // deferred) is in host code like one in its system call callback. So is a thread
        // whose fault is in the embedder's handler (InEmbedderFault: its state is written
        // back and it looks its code up anew when the handler returns; a thread that sets
        // the mark after this look acknowledges there: Faults.cpp, DeliverToEmbedder).
        if (Thread->Running && !Thread->InCallback && !Thread->InHost.load(std::memory_order_relaxed) &&
            Thread->InEmbedderFault.load(std::memory_order_seq_cst) == 0) {
          if (Break & BreakOrderingNoWait) {
            continue;
          }
          // Counted before the mark, so the count never drops below the marks.
          Context->OrderingAcksPending.fetch_add(1, std::memory_order_seq_cst);
          Thread->OrderingAckPending.store(1, std::memory_order_seq_cst);
          Thread->ResyncRequested.store(1, std::memory_order_seq_cst);
          ProtectInterruptPage(Thread, true);
        } else if (!(Break & BreakOrderingKeepCallRet)) {
          ClearCallRet(Thread);
        }
      }
    }
    Context->OrderingSwitches.fetch_add(1, std::memory_order_relaxed);
    Context->OrderingDeferred.store(false, std::memory_order_release);
  }

  // Until no thread may still be running code made without ordering. Holds no lock. Self
  // is the thread about to run (or null): a switch made while it waits here can mark it
  // (it is Running), and it has run nothing in this run, so it acknowledges at once,
  // in every round, instead of waiting for itself.
  void WaitForOrdering(fexmac_context* Context, fexmac_thread* Self) {
    auto AckSelf = [&] {
      if (Self && AcknowledgeOrdering(Self)) {
        Context->OrderingAcksAtStart.fetch_add(1, std::memory_order_relaxed);
      }
    };
    AckSelf();
    if (Context->OrderingAcksPending.load(std::memory_order_acquire) == 0) {
      return;
    }
    Context->OrderingWaits.fetch_add(1, std::memory_order_relaxed);
    for (unsigned Round = 0; AckSelf(), Context->OrderingAcksPending.load(std::memory_order_acquire) != 0; ++Round) {
      if (Round < 64) {
        sched_yield();
      } else {
        const timespec Pause {0, 20'000};
        nanosleep(&Pause, nullptr);
      }
    }
  }

  // A write window (fexmac_memory_write_begin to _end) opened by a host thread that is
  // not running a guest thread of this context is the embedder touching guest memory from
  // another thread. While ordering is deferred it ends the deferral if a guest thread runs
  // during the window: at the begin if one is running then (the full switch and the
  // wait, before the begin returns), or when a run starts while a window is open
  // (fexmac_thread_run). The decision and the count are under the registry lock, which
  // runs also take to mark themselves running, so neither order of the two is missed.
  template<typename F>
  fexmac_result HostWrite(fexmac_context* Context, bool Begin, F&& Write) {
    auto* Current = GetCurrentThread();
    const bool FromGuest = Current && Current->Context == Context;
    if (FromGuest || !Context->OrderingDeferred.load(std::memory_order_acquire)) {
      if (!FromGuest) {
        // Keep the count right across a switch made meanwhile by something else.
        const fexmac_result Result = Write();
        if (Result == FEXMAC_OK) {
          std::lock_guard Registry {RegistryMutex};
          if (Begin) {
            ++Context->OpenHostWriteWindows;
          } else if (Context->OpenHostWriteWindows) {
            --Context->OpenHostWriteWindows;
          }
        }
        return Result;
      }
      return Write();
    }
    if (Begin) {
      bool AnyRunning = false;
      {
        std::lock_guard Registry {RegistryMutex};
        ++Context->OpenHostWriteWindows;
        std::lock_guard ThreadsLock {Context->ThreadsMutex};
        for (auto* Thread : Context->Threads) {
          AnyRunning |= Thread->Running;
        }
      }
      if (AnyRunning) {
        {
          std::lock_guard Switch {Context->OrderingSwitchMutex};
          EnableOrderingLocked(Context);
        }
        WaitForOrdering(Context, nullptr);
      }
      const fexmac_result Result = Write();
      if (Result != FEXMAC_OK) {
        std::lock_guard Registry {RegistryMutex};
        --Context->OpenHostWriteWindows;
      }
      return Result;
    }
    const fexmac_result Result = Write();
    if (Result == FEXMAC_OK) {
      std::lock_guard Registry {RegistryMutex};
      if (Context->OpenHostWriteWindows) {
        --Context->OpenHostWriteWindows;
      }
    }
    return Result;
  }

  void SetInCallback(fexmac_thread* Thread, bool Value) {
    std::lock_guard Lock {RegistryMutex};
    Thread->InCallback = Value;
  }
} // namespace

// The signals a thread that waits for the invalidation lock blocks when it is not a
// guest thread: every asynchronous one, so the core's lock is not taken re-entrantly
// from a host signal handler, but no synchronous fault signal, so a fault while
// waiting still reaches its handler instead of hanging the thread.
uint64_t InvalidationSignalMask() {
  uint64_t Mask = ~0ULL;
  for (int Signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS}) {
    Mask &= ~(1ULL << (Signal - 1));
  }
  return Mask;
}

bool AcknowledgeOrdering(fexmac_thread* Thread) {
  if (Thread->OrderingAckPending.load(std::memory_order_seq_cst) == 0) {
    return false;
  }
#ifdef FEXMAC_TESTING
  if (!(TestBreakOrdering.load() & BreakOrderingKeepCallRet))
#endif
  {
    ClearCallRet(Thread);
  }
  // Only this thread clears its mark, and the switch sets it once.
  Thread->OrderingAckPending.store(0, std::memory_order_seq_cst);
  // Release: every access this thread made before (unordered ones included) is visible
  // to a thread that then sees the count drop.
  Thread->Context->OrderingAcksPending.fetch_sub(1, std::memory_order_seq_cst);
  return true;
}

void InvalidateLocked(fexmac_context* Context, uint64_t Start, uint64_t Length) {
  Context->CTX->InvalidateCodeBuffersCodeRange(Start, Length);
  for (auto* Thread : Context->Threads) {
    Context->CTX->InvalidateThreadCachedCodeRange(Thread->Thread, Start, Length);
  }
}

fexmac_result SetGuestMemory(fexmac_context* Context, uint64_t Address, uint64_t Size, uint8_t Value, bool RequireMapped, bool AllowUnenforced,
                             bool* Unenforced = nullptr);
fexmac_result WriteBegin(fexmac_context* Context, uint64_t Address, uint64_t Size, bool Begin, uint32_t Flags = 0,
                         uint64_t* FirstUnwritable = nullptr);
bool GuestLeftCall(fexmac_thread* Thread, uint64_t RSP);
void BarrierIntoHostCode(fexmac_context* Context);
void BarrierIntoGuestCode(fexmac_context* Context);
fexmac_result SetUpHostCalls(fexmac_context* Context, uint64_t Wanted);
void TearDownHostCalls(fexmac_context* Context);

void SyscallHandler::HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) {
  auto* Thread = static_cast<fexmac_thread*>(Frame->Thread->FrontendPtr);
  // The core leaves rip on the start of the `syscall` instruction, prefixes included,
  // and has just stored the address of the next instruction in rcx, as the instruction
  // itself does. Skipping the instruction is the handler's job; the length comes from
  // there because a `syscall` may carry prefixes (48 0F 05 is three bytes). Done before
  // the callback, so it sees the same rip as the guest's rcx.
  const uint64_t InstructionAddress = Frame->State.rip;
  // Inside a guest call, guest code that has left the call's frame is stopped here,
  // before the callback (fexmac.h, "Unwinding").
  if (GuestLeftCall(Thread, Frame->State.gregs[FEXCore::X86State::REG_RSP])) {
    LeaveGuestFPMode(Thread);
    Thread->PendingStop = fexmac_stop {.struct_size = sizeof(fexmac_stop), .reason = FEXMAC_STOP_GUEST_UNWOUND, .instruction_address = InstructionAddress};
    Frame->InSyscallInfo = 0;
    LeaveDispatcher(Thread, Frame);
  }
  Frame->State.rip = Frame->State.gregs[FEXCore::X86State::REG_RCX];

  // The system call ended the block (the core's Syscall op does not return to it) and the
  // dispatcher looks the next block up after this handler: a safe point for the ordering
  // switch, taken before the callback so that a callback that waits for another guest
  // thread (or calls fexmac_context_mark_memory_shared) cannot wait for this one.
  // Under the registry lock, in the same step that marks the thread as in its callback:
  // a switch then either marked it before (and this acknowledges) or sees it in the
  // callback (and does not count it). Done separately, a switch in between would count
  // a thread that then sits in its callback.
  {
    std::lock_guard Lock {RegistryMutex};
    if (AcknowledgeOrdering(Thread)) {
      Context->OrderingAcksAtExit.fetch_add(1, std::memory_order_relaxed);
    }
    if (Context->SyscallFn) {
      Thread->InCallback = true;
    }
  }

  fexmac_syscall_action Action = FEXMAC_SYSCALL_STOP;
  if (Context->SyscallFn) {
    // The callback runs in the host's floating-point mode; a set_state it makes applies
    // when the guest resumes.
    LeaveGuestFPMode(Thread);
    BarrierIntoHostCode(Context);
    Action = Context->SyscallFn(Thread, Context->SyscallUserData);
    SetInCallback(Thread, false);
    if (Action != FEXMAC_SYSCALL_STOP) {
      ResumeGuestFPMode(Thread);
      BarrierIntoGuestCode(Context);
    }
  }
  if (Action == FEXMAC_SYSCALL_RESUME) {
    return;
  }
  if (Action == FEXMAC_SYSCALL_RESTART) {
    Frame->State.rip = InstructionAddress;
    return;
  }
  Thread->PendingStop = fexmac_stop {.struct_size = sizeof(fexmac_stop), .reason = FEXMAC_STOP_SYSCALL, .instruction_address = InstructionAddress};
  // The dispatcher marks the thread as inside a system call until the handler returns;
  // this one does not return, so clear the mark here.
  Frame->InSyscallInfo = 0;
  LeaveDispatcher(Thread, Frame);
}

// The core calls this when translated code finds that the guest code it came from has
// changed. Without discarding the stale translations it finds the same block again and
// never makes progress. The calling thread is running, so the context is alive.
void SyscallHandler::InvalidateGuestCodeRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) {
  Invalidate(Context, Thread, Start, Length);
}

// Whether every thread of the context other than Self that may be INSIDE TRANSLATED CODE has
// caught up with ChangeRequests value Target (SyncChanges at a safe point). A thread is not
// inside translated code, and passes a safe point before its next guest instruction, when it
// is not in a run, is in its system call callback or a host function, or has a fault in the
// embedder's hands (InEmbedderFault: its state was written back and it resumes through a
// trampoline that syncs, Faults.cpp). The caller published Target (inside the invalidation
// lock) before this looks, and the flags are read under the registry lock or are sequentially
// consistent, so a thread seen outside translated code here sees Target when it comes back.
bool AllPassedSafePoint(fexmac_context* Context, fexmac_thread* Self, uint64_t Target) {
  std::lock_guard Registry {RegistryMutex};
  std::lock_guard ThreadsLock {Context->ThreadsMutex};
  for (auto* Thread : Context->Threads) {
    if (Thread != Self && Thread->Running && !Thread->InCallback && !Thread->InHost.load(std::memory_order_relaxed) &&
        Thread->InEmbedderFault.load(std::memory_order_seq_cst) == 0 && Thread->ChangesSeen.load(std::memory_order_seq_cst) < Target) {
      return false;
    }
  }
  return true;
}

// Until AllPassedSafePoint. With SyncSelf, Self (a guest thread in ordinary context) catches
// up itself on every round, so that two threads waiting for each other this way both make
// progress. Holds no lock while it waits. WHO MAY CALL THIS (docs/macOS-foreign-memory-
// design.md, "What waits for what"): a guest thread resolving its own store to protected
// code (it left translated code by a fault and holds nothing), fexmac_memory_changed_wait,
// and fexmac_memory_write_begin for the first window on a page write-protected for code.
// Nothing else, and never with a library lock held.
void WaitForSafePoints(fexmac_context* Context, fexmac_thread* Self, uint64_t Target, bool SyncSelf) {
  for (unsigned Round = 0;; ++Round) {
    if (SyncSelf) {
      SyncChanges(Self);
    }
    if (AllPassedSafePoint(Context, Self, Target)) {
      return;
    }
    if (Round < 64) {
      sched_yield();
    } else {
      const timespec Pause {0, 20'000};
      nanosleep(&Pause, nullptr);
    }
  }
}

#ifdef FEXMAC_TESTING
void CallTestMarkHook(uint64_t Start, uint64_t Length) {
  if (auto Hook = TestMarkHook.load()) {
    Hook(Start, Length, TestMarkHookData.load());
  }
}
#endif
} // namespace fexmac

using namespace fexmac;

#include "HostCall.inl"

extern "C" {

const char* fexmac_result_string(fexmac_result result) {
  switch (result) {
  case FEXMAC_OK: return "success";
  case FEXMAC_ERROR_INVALID_ARGUMENT: return "invalid argument";
  case FEXMAC_ERROR_INVALID_HANDLE: return "not a live handle";
  case FEXMAC_ERROR_BAD_CONFIG: return "bad configuration option";
  case FEXMAC_ERROR_BUSY: return "busy";
  case FEXMAC_ERROR_INIT_FAILED: return "core initialisation failed";
  case FEXMAC_ERROR_OUT_OF_MEMORY: return "out of memory";
  case FEXMAC_ERROR_UNSUPPORTED: return "not supported";
#ifdef FEXMAC_TEST_BUILD_VARIANT
  // A deliberately different build of the library, for the code cache identity test
  // only (libfexmac_bundle_variant.a): one string differs, so its build identity does.
  case FEXMAC_ERROR_INTERNAL: return "internal error (test variant build)";
#else
  case FEXMAC_ERROR_INTERNAL: return "internal error";
#endif
  case FEXMAC_DONE_UNENFORCED: return "done, but the host page keeps the unmapped guest pages accessible";
  case FEXMAC_ERROR_TOO_DEEP: return "too many guest calls in progress on the thread";
  }
  return "unknown result";
}

uint32_t fexmac_version(void) {
  return FEXMAC_VERSION;
}

void fexmac_config_init(fexmac_config* config) {
  if (config) {
    memset(config, 0, sizeof(*config));
    config->struct_size = sizeof(*config);
  }
}

void fexmac_x86_state_init(fexmac_x86_state* state) {
  if (state) {
    memset(state, 0, sizeof(*state));
    state->struct_size = sizeof(*state);
  }
}

void fexmac_stop_init(fexmac_stop* stop) {
  if (stop) {
    memset(stop, 0, sizeof(*stop));
    stop->struct_size = sizeof(*stop);
  }
}

fexmac_result fexmac_context_create(const fexmac_config* config, fexmac_context** out_context) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (!config || !out_context) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  if (!KnownSize(config)) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  *out_context = nullptr;
  // An older, smaller config: the fields it does not have are their defaults (zero).
  // Nothing past its struct_size is read.
  fexmac_config Full {};
  memcpy(&Full, config, config->struct_size);
  Full.struct_size = sizeof(Full);
  config = &Full;
  if (config->reserved || config->reserved2 || config->reserved3) {
    return FEXMAC_ERROR_UNSUPPORTED;
  }
  if (config->guest_cpu_count > 64) {
    return FEXMAC_ERROR_BAD_CONFIG;
  }
  if (config->return_page_address &&
      (config->return_page_address % GuestMemory::HostPage || config->return_page_address < (4ull << 30) ||
       config->return_page_address > GuestMemory::AddressLimit - GuestMemory::HostPage ||
       // Above what macOS lets a process map (MACH_VM_MAX_ADDRESS, 0x7ffffe000000 on Apple
       // silicon): a configuration error, not a busy address.
       config->return_page_address > MACH_VM_MAX_ADDRESS - GuestMemory::HostPage)) {
    return FEXMAC_ERROR_BAD_CONFIG;
  }
  if ((config->cache_build_identity != nullptr) != (config->cache_build_identity_size != 0) || config->cache_build_identity_size > 256 ||
      (config->cache_build_identity && !config->code_cache_enabled)) {
    return FEXMAC_ERROR_BAD_CONFIG;
  }
  if (config->cache_build_identity && !FEXCore::Context::TranslatorBuildIdentified()) {
    // Only the program's LC_UUID would identify the translator; replacing it would let
    // another build of the library use the cache.
    return FEXMAC_ERROR_UNSUPPORTED;
  }
  if (config->code_cache_enabled > 1 || (!config->code_cache_enabled && config->code_cache_directory) ||
      (config->code_cache_directory && !config->code_cache_directory[0])) {
    return FEXMAC_ERROR_BAD_CONFIG;
  }

  {
    std::lock_guard Lock {RegistryMutex};
    if (ContextExists) {
      return FEXMAC_ERROR_BUSY;
    }
    ContextExists = true;
  }
  // Undoes everything process-wide on a failure.
  auto Fail = [](fexmac_result Result, bool ConfigInitialised) {
    if (ConfigInitialised) {
      FEXCore::Config::Shutdown();
    }
    RemoveLogging();
    std::lock_guard Lock {RegistryMutex};
    ContextExists = false;
    return Result;
  };

  InstallLogging(config->log, config->log_user_data);
  InitializeAllocatorForThisThread();
  // Every fork child, with or without fexmac_before_fork/_after_fork (ProtectJITInForkChild).
  static pthread_once_t AtForkOnce = PTHREAD_ONCE_INIT;
  pthread_once(&AtForkOnce, [] { pthread_atfork(nullptr, nullptr, ProtectJITInForkChild); });

  // Library defaults first, so the embedder's options override them.
  ParsedOptions Parsed {
    {FEXCore::Config::CONFIG_DISABLETELEMETRY, "1"},
    // Always on, whatever the core's built-in default; the option is not one an embedder
    // can set. Without it, a locked operation on a word crossing 16 bytes is emulated by
    // two compare-and-swaps that tear under contention and lose the update. The fault
    // handler then takes the core's process-wide split-lock spin lock around each such
    // emulation; why that is safe is in docs/macOS-embedding-interface.md (fault handler
    // locks).
    {FEXCore::Config::CONFIG_STRICTINPROCESSSPLITLOCKS, "1"},
  };
  if (const auto Result = ParseOptions(*config, &Parsed); Result != FEXMAC_OK) {
    return Fail(Result, false);
  }

  // The code cache: the core reads these when the context is created. Its own options
  // for them are refused in ParseOptions; the config fields are the interface.
  if (config->code_cache_enabled) {
    // Before the embedder's options, so DISKCACHEMAXFILESIZE overrides it. 256MB a file:
    // every process reads the whole index at start (fexmac.h, code_cache_enabled).
    Parsed.insert(Parsed.begin(), {FEXCore::Config::CONFIG_DISKCACHEMAXFILESIZE, "268435456"});
    Parsed.emplace_back(FEXCore::Config::CONFIG_DISKCACHE, "1");
    if (config->code_cache_directory) {
      Parsed.emplace_back(FEXCore::Config::CONFIG_DISKCACHEPATH, config->code_cache_directory);
    }
  }
  FEXCore::Config::Initialize();
  FEXCore::Config::AddLayer(CreateOptionsLayer(std::move(Parsed)));
  FEXCore::Config::Load();
  FEXCore::Config::ReloadMetaLayer();
  FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");

  auto* Context = new (std::nothrow) fexmac_context {};
  if (!Context) {
    return Fail(FEXMAC_ERROR_OUT_OF_MEMORY, true);
  }
  if (!Context->Memory.Initialize()) {
    delete Context;
    return Fail(FEXMAC_ERROR_OUT_OF_MEMORY, true);
  }
  // Self-modifying-code policy. Without the option the core keeps its own default,
  // mtrack: with no memory registered that detects nothing, as on macos/v1 before
  // package D (the embedder calls fexmac_invalidate); once memory is registered,
  // translated pages of it are write-protected (mtrack). SMCCHECKS full or none
  // explicitly chooses the core's per-instruction check or nothing.
  Context->WriteProtectCode = FEXCore::Config::Get_SMCCHECKS() == FEXCore::Config::CONFIG_SMC_MTRACK;
  Context->SyscallFn = config->syscall;
  Context->SyscallUserData = config->syscall_user_data;
  Context->CacheRequested = config->code_cache_enabled != 0;

  {
    auto HostFeatures = FEX::FetchHostFeatures(true);
#ifdef FEXMAC_TESTING
    // fexmac_testing_force_lrcpc3: the next context records FEAT_LRCPC3 whatever the host
    // says, so that code using it can be translated and inspected (never run) here.
    if (TestForceLRCPC3.exchange(false)) {
      HostFeatures.SupportsLRCPC3 = true;
    }
#endif
    // The guest's CPU count (fexmac_config.guest_cpu_count; 0: the host's, at most 64).
    HostFeatures.GuestLogicalCPUs = config->guest_cpu_count ? config->guest_cpu_count :
                                                              std::clamp<uint32_t>(HostFeatures.CPUMIDRs.size(), 1, 64);
    Context->GuestCPUCount = HostFeatures.GuestLogicalCPUs;
    if (config->cache_build_identity) {
      const auto* Identity = static_cast<const uint8_t*>(config->cache_build_identity);
      HostFeatures.CacheBuildIdentity.assign(Identity, Identity + config->cache_build_identity_size);
    }
    Context->HostFeatures = HostFeatures;
    Context->CTX = FEXCore::Context::Context::CreateNewContext(HostFeatures);
  }
  Context->Delegator = fextl::make_unique<fexmac::SignalDelegator>();
  Context->Syscalls = fextl::make_unique<fexmac::SyscallHandler>(Context);
  Context->CTX->SetSignalDelegator(Context->Delegator.get());
  Context->CTX->SetSyscallHandler(Context->Syscalls.get());
  // Before InitCore: the thunk handler (host-call points) is part of what the core is
  // set up with.
  if (const fexmac_result Reserved = SetUpHostCalls(Context, config->return_page_address); Reserved != FEXMAC_OK) {
    delete Context;
    return Fail(Reserved, true);
  }
  if (!Context->CTX->InitCore()) {
    TearDownHostCalls(Context);
    delete Context;
    return Fail(FEXMAC_ERROR_INIT_FAILED, true);
  }
  // TSODEFERRED: no ordering until a second thread or shared memory. Nothing to defer
  // when the configuration has no ordering emulation at all.
  if (FEXCore::Config::Get_TSODEFERRED() && FEXCore::Config::Get_TSOENABLED()) {
    Context->CTX->SetTSOEmulationDeferred(true);
    Context->OrderingDeferred.store(true, std::memory_order_release);
  }

  Context->Descriptors = new (std::nothrow) FEXCore::Core::CPUState::gdt_segment[fexmac_context::DescriptorCount] {};
  if (!Context->Descriptors) {
    delete Context;
    return Fail(FEXMAC_ERROR_OUT_OF_MEMORY, true);
  }
  // A 64-bit user code segment, as a 64-bit Linux process has.
  auto& CodeSegment = Context->Descriptors[FEXCore::Core::CPUState::DEFAULT_USER_CS];
  FEXCore::Core::CPUState::SetGDTBase(&CodeSegment, 0);
  FEXCore::Core::CPUState::SetGDTLimit(&CodeSegment, 0xF'FFFFU);
  CodeSegment.L = 1;
  CodeSegment.D = 0;

  {
    std::lock_guard Lock {RegistryMutex};
    LiveContexts.insert(Context);
  }
  ProcessContext.store(Context);
  *out_context = Context;
  return FEXMAC_OK;
}

fexmac_result fexmac_context_destroy(fexmac_context* context) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  {
    std::lock_guard Lock {RegistryMutex};
    if (!context || !LiveContexts.contains(context)) {
      return FEXMAC_ERROR_INVALID_HANDLE;
    }
    if (context->ActiveCalls != 0) {
      return FEXMAC_ERROR_BUSY;
    }
    std::lock_guard ThreadsLock {context->ThreadsMutex};
    if (!context->Threads.empty()) {
      return FEXMAC_ERROR_BUSY;
    }
    // From here no call can find the context.
    LiveContexts.erase(context);
  }
  ProcessContext.store(nullptr);
  // fexmac_memory_changed and fexmac_memory_limit (any thread, signal handlers) that
  // found the context before this: let them finish before anything is freed.
  WaitForSignalSafeCalls();
  // The embedder's memory outlives the context: leave it with the protections its
  // registration gave it, not the library's write protection of translated code.
  context->Memory.RestoreRegisteredProtections();

  for (auto* Dead : context->DeadThreads) {
    delete Dead;
  }
  context->DeadThreads.clear();
  context->CTX.reset();
  TearDownHostCalls(context);
  context->Syscalls.reset();
  context->Delegator.reset();
  delete[] context->Descriptors;
  delete context;
  FEXCore::Config::Shutdown();
  RemoveLogging();

  std::lock_guard Lock {RegistryMutex};
  ContextExists = false;
  return FEXMAC_OK;
}

fexmac_result fexmac_cpuid(fexmac_context* context, uint32_t function, uint32_t leaf, uint32_t out[4]) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (!out) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  const auto Result = context->CTX->RunCPUIDFunction(function, leaf);
  out[0] = Result.eax;
  out[1] = Result.ebx;
  out[2] = Result.ecx;
  out[3] = Result.edx;
  return FEXMAC_OK;
}

fexmac_result fexmac_invalidate(fexmac_context* context, uint64_t address, uint64_t size) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  if (size == 0) {
    return FEXMAC_OK;
  }
  auto* Current = GetCurrentThread();
  auto* Calling = Current && Current->Context == context ? Current->Thread : nullptr;
  Invalidate(context, Calling, address, size);
  return FEXMAC_OK;
}

void fexmac_translation_counters_init(fexmac_translation_counters* counters) {
  if (counters) {
    memset(counters, 0, sizeof(*counters));
    counters->struct_size = sizeof(*counters);
  }
}

fexmac_result fexmac_context_get_counters(fexmac_context* context, fexmac_translation_counters* counters) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (!counters || !KnownSize(counters)) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  const auto Counters = context->CTX->GetTranslationCounters();
  counters->blocks_compiled = Counters.BlocksCompiled;
  counters->blocks_loaded = Counters.BlocksLoadedFromCache;
  counters->cache_entries_rejected = Counters.CacheEntriesRejected;
  counters->cache_entries_queued = Counters.CacheEntriesQueued;
  counters->cache_entries_dropped = Counters.CacheEntriesDropped;
  counters->untrusted_files_replaced = Counters.UntrustedFilesReplaced;
  counters->damaged_databases_reset = Counters.DamagedDatabasesReset;
  if (counters->struct_size == sizeof(fexmac_translation_counters)) {
    counters->blocks_byte_checked = Counters.BlocksByteChecked;
  }
  // The core's states, in fexmac_cache_state's order.
  counters->cache_state = context->CacheRequested ? static_cast<fexmac_cache_state>(Counters.CacheState) : FEXMAC_CACHE_OFF;
  if (counters->cache_state > FEXMAC_CACHE_UNAVAILABLE) {
    counters->cache_state = FEXMAC_CACHE_UNAVAILABLE;
  }
  return FEXMAC_OK;
}

fexmac_result fexmac_context_cache_identity(fexmac_context* context, char* buffer, size_t size) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (!buffer || size < FEXMAC_CACHE_IDENTITY_SIZE) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  uint64_t Machine, Process;
  if (!context->CTX->GetCacheBucketIdentity(&Machine, &Process)) {
    return FEXMAC_ERROR_UNSUPPORTED;
  }
  // The bucket directory's name and the database's (RWCacheDB_<process>).
  snprintf(buffer, size, "%016llx-%016llx", static_cast<unsigned long long>(Machine), static_cast<unsigned long long>(Process));
  return FEXMAC_OK;
}

fexmac_result fexmac_context_flush_cache(fexmac_context* context) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  if (!context->CTX->GetTranslationCounters().CacheWriting) {
    return FEXMAC_ERROR_UNSUPPORTED;
  }
  return context->CTX->FlushDiskCache() ? FEXMAC_OK : FEXMAC_ERROR_INTERNAL;
}

fexmac_result fexmac_context_mark_memory_shared(fexmac_context* context) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  // On a host thread that is running a guest thread outside its system call callback,
  // the only way here is a signal handler that interrupted the guest code: that thread
  // would be counted by the switch and then wait for itself (round 2 review). Refused
  // before any lock. Running and InCallback are written by this host thread itself.
  if (auto* Current = GetCurrentThread(); Current && Current->Running && !Current->InCallback && !Current->InHost.load(std::memory_order_relaxed)) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  {
    std::lock_guard Switch {context->OrderingSwitchMutex};
    EnableOrderingLocked(context);
  }
  // A guest thread calling from its system call callback is not waited for: it has
  // acknowledged at the system call, or was in it when the switch was made.
  WaitForOrdering(context, nullptr);
  return FEXMAC_OK;
}

int fexmac_context_ordering_deferred(fexmac_context* context) {
  if (InLogCallback) {
    return 0;
  }
  ContextUse Use {context};
  if (!Use) {
    return 0;
  }
  return context->OrderingDeferred.load(std::memory_order_acquire) ? 1 : 0;
}

namespace {
  // The context whose locks fexmac_before_fork holds, until fexmac_after_fork. Checked
  // before taking the registry lock: the caller of a second fexmac_before_fork may be the
  // thread that holds it.
  std::atomic<fexmac_context*> ForkingContext {};
} // namespace

fexmac_result fexmac_before_fork(fexmac_context* context) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (ForkingContext.load()) {
    return FEXMAC_ERROR_BUSY;
  }
  RegistryMutex.lock();
  if (!context || !LiveContexts.contains(context)) {
    RegistryMutex.unlock();
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  for (auto* Thread : context->Threads) {
    if (Thread->Running) {
      RegistryMutex.unlock();
      return FEXMAC_ERROR_BUSY;
    }
  }
  // An ordering switch in progress on another host thread (which the contract excludes:
  // no other call may run) would leave the child with this lock held. try_lock: the
  // switch takes it before the registry lock.
  if (!context->OrderingSwitchMutex.try_lock()) {
    RegistryMutex.unlock();
    return FEXMAC_ERROR_BUSY;
  }
  // Every lock the library and the core might hold on another host thread, so the child
  // does not inherit one held by a thread it does not have. The registry lock stays held
  // until fexmac_after_fork.
  ForkingContext = context;
  context->ThreadsMutex.lock();
  context->Memory.Mutex.lock();
  context->CTX->LockBeforeFork(nullptr);
  return FEXMAC_OK;
}

fexmac_result fexmac_after_fork(fexmac_context* context, int child) {
  if (!context || context != ForkingContext.load()) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  if (child) {
    // See ProtectJITInForkChild (also run by the atfork handler; harmless twice).
    ProtectJITInForkChild();
    // An asynchronous-signal-safe call (fexmac_memory_limit, _changed) from a signal
    // handler on another thread may have been inside a page's protection change at the
    // fork.
    context->Memory.ResetInForkChild();
  }
  context->CTX->UnlockAfterFork(nullptr, child != 0);
  context->Memory.Mutex.unlock();
  context->ThreadsMutex.unlock();
  context->OrderingSwitchMutex.unlock();
  ForkingContext = nullptr;
  RegistryMutex.unlock();
  return FEXMAC_OK;
}

fexmac_result fexmac_thread_create(fexmac_context* context, fexmac_thread** out_thread) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (!out_thread) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  *out_thread = nullptr;
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  InitializeAllocatorForThisThread();

  // While ordering is deferred, creation is serialised with the switch, and a second
  // live thread switches it on before it exists (Ordering deferred while single-threaded).
  std::unique_lock<std::mutex> SwitchLock;
  if (context->OrderingDeferred.load(std::memory_order_acquire)) {
    SwitchLock = std::unique_lock {context->OrderingSwitchMutex};
    bool HaveThread;
    {
      std::lock_guard Lock {context->ThreadsMutex};
      HaveThread = !context->Threads.empty();
    }
    if (HaveThread) {
      EnableOrderingLocked(context);
    }
  }

  auto* Thread = new (std::nothrow) fexmac_thread {};
  if (!Thread) {
    return FEXMAC_ERROR_OUT_OF_MEMORY;
  }
  Thread->Context = context;

  {
    std::lock_guard Lock {context->ThreadsMutex};
    // The context's first code buffer is made with its first thread; making it here
    // first turns a failure into an error instead of a stop inside the core.
    if (!context->CTX->PrepareCodeBuffer()) {
      delete Thread;
      return FEXMAC_ERROR_OUT_OF_MEMORY;
    }
    Thread->Thread = context->CTX->CreateThread();
    if (!Thread->Thread) {
      delete Thread;
      return FEXMAC_ERROR_OUT_OF_MEMORY;
    }
    Thread->HostFrames = new (std::nothrow) fexmac::HostCallFrame[FEXMAC_CALL_DEPTH_LIMIT + 1] {};
    if (!Thread->HostFrames || !AllocateCallRetStack(Thread)) {
      delete[] Thread->HostFrames;
      context->CTX->DestroyThread(Thread->Thread);
      delete Thread;
      return FEXMAC_ERROR_OUT_OF_MEMORY;
    }

    auto* Frame = Thread->Thread->CurrentFrame;
    Thread->Thread->FrontendPtr = Thread;
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = context->Descriptors;
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = context->Descriptors;
    Frame->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
    Frame->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(context->Descriptors[FEXCore::Core::CPUState::DEFAULT_USER_CS]);
    Frame->Pointers.SynchronousExceptionHandler = reinterpret_cast<uintptr_t>(&SynchronousExceptionHandler);
    Thread->GuestFPCR = FPCRModeFromMXCSR(Frame->State.mxcsr);
    // The lowest logical CPU number no live thread has; when all are taken, the next in
    // turn (fexmac_config.guest_cpu_count).
    {
      const uint32_t Count = context->GuestCPUCount;
      uint64_t Used[1] {};
      static_assert(sizeof(Used) * 8 >= 64);
      for (auto* Other : context->Threads) {
        Used[0] |= 1ull << Other->VirtualCPU;
      }
      uint32_t CPU = 0;
      while (CPU < Count && (Used[0] & (1ull << CPU))) {
        ++CPU;
      }
      if (CPU == Count) {
        CPU = context->NextSharedCPU++ % Count;
      }
      Thread->VirtualCPU = CPU;
      Frame->VirtualCPU = CPU;
    }
    context->Threads.push_back(Thread);
    // The list fexmac_memory_changed walks without a lock (handles live as long as the
    // context).
    Thread->NextInContext = context->AllThreads.load(std::memory_order_relaxed);
    context->AllThreads.store(Thread, std::memory_order_release);
  }
  {
    std::lock_guard RegistryLock {RegistryMutex};
    LiveThreads.insert(Thread);
  }
  *out_thread = Thread;
  return FEXMAC_OK;
}

fexmac_result fexmac_thread_destroy(fexmac_thread* thread) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  {
    std::lock_guard Lock {RegistryMutex};
    if (!thread || !LiveThreads.contains(thread)) {
      return FEXMAC_ERROR_INVALID_HANDLE;
    }
    if (thread->Running) {
      return FEXMAC_ERROR_BUSY;
    }
    // From here no call can find the thread.
    LiveThreads.erase(thread);
  }

  // A stop request in progress on another thread (or in a signal handler) still uses the
  // core's thread state: wait for it, and make later ones find the handle dead.
  thread->Dead.store(1, std::memory_order_seq_cst);
  while (thread->StopCallers.load(std::memory_order_seq_cst) != 0) {
    sched_yield();
  }

  // Still listed in its context, so the context cannot be destroyed until this is done.
  auto* Context = thread->Context;
  {
    std::lock_guard Lock {Context->ThreadsMutex};
    auto& Threads = Context->Threads;
    Threads.erase(std::remove(Threads.begin(), Threads.end(), thread), Threads.end());
    Context->CTX->DestroyThread(thread->Thread);
    thread->Thread = nullptr;
    // The handle stays allocated until the context is destroyed (fexmac_thread::Dead), so
    // that fexmac_thread_request_stop on a destroyed handle is refused instead of touching
    // freed memory. The cost is a small allocation per destroyed thread held for the life
    // of the context (documented in fexmac.h): an embedder that creates and destroys
    // threads for ever in one context grows by that much each time.
    Context->DeadThreads.push_back(thread);
  }
  thread->Levels.clear();
  thread->Levels.shrink_to_fit();
  thread->CallDepth.store(0, std::memory_order_relaxed);
  delete[] thread->HostFrames;
  thread->HostFrames = nullptr;
  if (thread->CallRetAllocation) {
    ::munmap(thread->CallRetAllocation, thread->CallRetAllocationSize);
    thread->CallRetAllocation = nullptr;
  }
  return FEXMAC_OK;
}

fexmac_context* fexmac_thread_context(fexmac_thread* thread) {
  if (InLogCallback) {
    return nullptr;
  }
  std::lock_guard Lock {RegistryMutex};
  return thread && LiveThreads.contains(thread) ? thread->Context : nullptr;
}

void fexmac_thread_set_user_data(fexmac_thread* thread, void* user_data) {
  if (InLogCallback) {
    return;
  }
  std::lock_guard Lock {RegistryMutex};
  if (thread && LiveThreads.contains(thread)) {
    thread->UserData = user_data;
  }
}

void* fexmac_thread_get_user_data(fexmac_thread* thread) {
  if (InLogCallback) {
    return nullptr;
  }
  std::lock_guard Lock {RegistryMutex};
  return thread && LiveThreads.contains(thread) ? thread->UserData : nullptr;
}

fexmac_result fexmac_thread_get_state(fexmac_thread* thread, fexmac_x86_state* state) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (!state) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  if (!KnownSize(state)) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  std::lock_guard Lock {RegistryMutex};
  if (!thread || !LiveThreads.contains(thread)) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  if (!MayAccessState(thread)) {
    return FEXMAC_ERROR_BUSY;
  }
  ReadState(thread, state);
  return FEXMAC_OK;
}

fexmac_result fexmac_thread_set_state(fexmac_thread* thread, const fexmac_x86_state* state) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (!state) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  if (!KnownSize(state)) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  std::lock_guard Lock {RegistryMutex};
  if (!thread || !LiveThreads.contains(thread)) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  if (!MayAccessState(thread)) {
    return FEXMAC_ERROR_BUSY;
  }
  WriteState(thread, state);
  return FEXMAC_OK;
}

} // extern "C"

namespace fexmac {
namespace {
  void ReturnStop(fexmac_stop* Out, const fexmac_stop& Stop) {
    if (Out) {
      const uint32_t Size = Out->struct_size;
      *Out = Stop;
      Out->struct_size = Size;
    }
  }
} // namespace

// fexmac_thread_run (Call null) and fexmac_thread_call. From inside a host function of the
// thread itself, a call nests and a run continues the innermost pending call that host
// function made (HostCall.inl); otherwise both run the thread on this host thread.
fexmac_result RunOrCall(fexmac_thread* thread, fexmac_stop* stop, fexmac_guest_call* Call) {
  bool Inside = false;
  {
    std::lock_guard Lock {RegistryMutex};
    if (!thread || !LiveThreads.contains(thread)) {
      return FEXMAC_ERROR_INVALID_HANDLE;
    }
    // Running any guest thread from inside a system call callback would nest
    // dispatchers on one host stack; so would running another thread from a host function.
    auto* Current = GetCurrentThread();
    if (InCallbackOnThisHostThread() || (Current && Current != thread)) {
      return FEXMAC_ERROR_BUSY;
    }
    if (thread->Running) {
      if (Current != thread || !pthread_equal(thread->RunHost, pthread_self())) {
        return FEXMAC_ERROR_BUSY;
      }
      Inside = true;
    } else {
      thread->Running = true;
    }
  }

  if (Inside) {
    // A host function of this thread, or host code a jump took out of one.
    if (RepairSkipped(thread, HostStackPosition())) {
      ReturnStop(stop, MakeStop(FEXMAC_STOP_HOST_UNWOUND, thread->Thread->CurrentFrame->State.rip));
      return FEXMAC_OK;
    }
    if (!thread->InHost.load(std::memory_order_relaxed) || !thread->HostFrameCount) {
      return FEXMAC_ERROR_BUSY;
    }
    if (Call) {
      if (const auto Result = SetUpCall(thread, Call, true); Result != FEXMAC_OK) {
        return Result;
      }
    } else if (thread->Levels.size() <= thread->HostFrames[thread->HostFrameCount - 1].Levels) {
      // No pending call of this host function to continue.
      return FEXMAC_ERROR_BUSY;
    }
    // A safe point for announced changes (fexmac_memory_changed).
    SyncChanges(thread);
    const fexmac_stop Result = ExecuteNested(thread);
    ReturnStop(stop, Result);
    return Result.reason == FEXMAC_STOP_NONE ? FEXMAC_ERROR_INTERNAL : FEXMAC_OK;
  }

  InitializeAllocatorForThisThread();
  thread->RunHost = pthread_self();
  thread->RunHostSP = HostStackPosition();
  thread->HostFrameCount = 0;

  // Faults are only claimed for the thread this host thread is running.
  auto* Previous = GetCurrentThread();
  SetCurrentThread(thread);
  thread->PendingStop = {};
  // A top-level run starts at an instruction boundary: no undo record may be left from a
  // previous stop (defence in depth; nothing leaves one since 35661bc79).
  thread->Thread->CurrentFrame->State.UndoMask = 0;
  if (Call) {
    if (const auto Result = SetUpCall(thread, Call, false); Result != FEXMAC_OK) {
      SetCurrentThread(Previous);
      std::lock_guard Lock {RegistryMutex};
      thread->Running = false;
      thread->RunHost = {};
      return Result;
    }
  }
  // Marked by an ordering switch that came between this run being entered and now: it has
  // run nothing yet. Then no guest code until every thread that may still be running
  // code made without ordering has left it (Ordering deferred while single-threaded).
  // A host write window open while ordering is deferred: this run makes the guest
  // concurrent with it (HostWrite).
  if (thread->Context->OrderingDeferred.load(std::memory_order_acquire)) {
    bool WindowOpen;
    {
      std::lock_guard Lock {RegistryMutex};
      WindowOpen = thread->Context->OpenHostWriteWindows != 0;
    }
    if (WindowOpen) {
      std::lock_guard Switch {thread->Context->OrderingSwitchMutex};
      EnableOrderingLocked(thread->Context);
    }
  }
  WaitForOrdering(thread->Context, thread);
  // A safe point for announced changes (fexmac_memory_changed): a thread that never ran
  // since one, or was stopped, discards and clears before its first instruction.
  SyncChanges(thread);

  if (thread->StopRequested.exchange(0)) {
    // A stop requested while the thread was not running (or one that arrived as the last
    // run ended): answer it before running anything. Writable again unless a request
    // came meanwhile (its flag is stored before its page is protected).
    ProtectInterruptPage(thread, false);
    if (thread->StopRequested.load() || thread->ResyncRequested.load()) {
      ProtectInterruptPage(thread, true);
    }
    thread->PendingStop = fexmac_stop {.struct_size = sizeof(fexmac_stop),
                                       .reason = FEXMAC_STOP_REQUESTED,
                                       .instruction_address = thread->Thread->CurrentFrame->State.rip};
  } else {
    // A guest call (just set up, or pending and continued now) runs in this dispatcher.
    if (!thread->Levels.empty()) {
      auto& Level = thread->Levels.back();
      if (Level.StoppedUnwound) {
        // Continued after an unwinding stop: the embedder has seen it (fexmac.h).
        Level.UnwindCheck = Level.ReturnCheck = Level.StoppedUnwound = false;
      }
      Level.Active = true;
      Level.HostSP = thread->RunHostSP;
      Level.SavedReturningStackLocation = thread->Thread->CurrentFrame->ReturningStackLocation;
    }
    // The guest's floating-point mode from the first block; the host's again after the
    // run, however it ended (EnterGuestFPMode in Internal.h).
    FEXCore::CPUID::SetHostThreadVirtualCPU(thread->VirtualCPU);
    EnterGuestFPMode(thread);
    BarrierIntoGuestCode(thread->Context);
    thread->Context->CTX->ExecuteThread(thread->Thread);
    BarrierIntoHostCode(thread->Context);
    LeaveGuestFPMode(thread);
    FEXCore::CPUID::SetHostThreadVirtualCPU(0);
    if (!thread->Levels.empty()) {
      thread->Levels.back().Active = false;
      if (thread->PendingStop.reason == FEXMAC_STOP_RETURNED) {
        PopLevel(thread);
      } else if (thread->PendingStop.reason == FEXMAC_STOP_GUEST_UNWOUND) {
        thread->Levels.back().StoppedUnwound = true;
      }
    }
  }

  SetCurrentThread(Previous);
  const fexmac_stop Result = thread->PendingStop;
  {
    std::lock_guard Lock {RegistryMutex};
    // Under the lock that the switch marks running threads under, so a mark made after
    // the run ended is not left pending.
    if (AcknowledgeOrdering(thread)) {
      thread->Context->OrderingAcksAtExit.fetch_add(1, std::memory_order_relaxed);
    }
    thread->Running = false;
    thread->RunHost = {};
  }

  ReturnStop(stop, Result);
  return Result.reason == FEXMAC_STOP_NONE ? FEXMAC_ERROR_INTERNAL : FEXMAC_OK;
}
} // namespace fexmac

extern "C" {

fexmac_result fexmac_thread_run(fexmac_thread* thread, fexmac_stop* stop) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (stop && !KnownSize(stop)) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  return RunOrCall(thread, stop, nullptr);
}

void fexmac_fp_mode_save_init(fexmac_fp_mode_save* save) {
  if (save) {
    memset(save, 0, sizeof(*save));
    save->struct_size = sizeof(*save);
  }
}

// Async-signal-safe: no lock, no allocation (EnterHostFPState).
fexmac_result fexmac_host_fp_mode_enter(fexmac_fp_mode_save* save) {
  if (!save || save->struct_size != sizeof(*save)) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  const auto State = EnterHostFPState();
  save->active = State.Restore;
  save->fpcr = State.FPCR;
  save->fpsr = State.FPSR;
  return FEXMAC_OK;
}

fexmac_result fexmac_host_fp_mode_leave(const fexmac_fp_mode_save* save) {
  if (!save || save->struct_size != sizeof(*save)) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  LeaveHostFPState(HostFPState {.FPCR = save->fpcr, .FPSR = save->fpsr, .Restore = save->active != 0});
  return FEXMAC_OK;
}

fexmac_result fexmac_thread_request_stop(fexmac_thread* thread) {
  // Async-signal-safe: no lock, no allocation. The store comes first so that the fault
  // the read-only page causes always finds the request.
  if (!thread) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  thread->StopCallers.fetch_add(1, std::memory_order_seq_cst);
  if (thread->Dead.load(std::memory_order_seq_cst)) {
    thread->StopCallers.fetch_sub(1, std::memory_order_seq_cst);
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  thread->StopRequested.store(1, std::memory_order_seq_cst);
  ProtectInterruptPage(thread, true);
  thread->StopCallers.fetch_sub(1, std::memory_order_seq_cst);
  return FEXMAC_OK;
}

fexmac_result fexmac_memory_map(fexmac_context* context, uint64_t address, uint64_t size, uint32_t prot) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  const bool AllowUnenforced = prot & FEXMAC_PROT_ALLOW_UNENFORCED;
  prot &= ~FEXMAC_PROT_ALLOW_UNENFORCED;
  if (prot & ~GuestMemory::ProtMask) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  return SetGuestMemory(context, address, size, static_cast<uint8_t>(prot | GuestMemory::Mapped), false, AllowUnenforced);
}

fexmac_result fexmac_memory_protect(fexmac_context* context, uint64_t address, uint64_t size, uint32_t prot) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  const bool AllowUnenforced = prot & FEXMAC_PROT_ALLOW_UNENFORCED;
  prot &= ~FEXMAC_PROT_ALLOW_UNENFORCED;
  if (prot & ~GuestMemory::ProtMask) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  return SetGuestMemory(context, address, size, static_cast<uint8_t>(prot | GuestMemory::Mapped), true, AllowUnenforced);
}

fexmac_result fexmac_memory_unmap(fexmac_context* context, uint64_t address, uint64_t size) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  // Unmapping part of a host page is always done (the memory is gone for the guest), but
  // if the rest of the host page stays mapped and accessible the guest can still reach
  // the unmapped part: counted in fexmac_memory_unenforced_count and reported as
  // FEXMAC_DONE_UNENFORCED, so that an embedder cannot miss it.
  bool Unenforced = false;
  const fexmac_result Result = SetGuestMemory(context, address, size, 0, false, true, &Unenforced);
  return Result == FEXMAC_OK && Unenforced ? FEXMAC_DONE_UNENFORCED : Result;
}

fexmac_result fexmac_memory_query(fexmac_context* context, uint64_t address, uint32_t* prot, int* mapped) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  const uint8_t Info = context->Memory.Page(address);
  if (prot) {
    *prot = Info & GuestMemory::ProtMask;
  }
  if (mapped) {
    *mapped = (Info & GuestMemory::Mapped) != 0;
  }
  return FEXMAC_OK;
}

fexmac_result fexmac_memory_write_begin(fexmac_context* context, uint64_t address, uint64_t size) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  return HostWrite(context, true, [&] { return WriteBegin(context, address, size, true); });
}

fexmac_result fexmac_memory_write_begin_ex(fexmac_context* context, uint64_t address, uint64_t size, uint32_t flags, uint64_t* first_unwritable) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  return HostWrite(context, true, [&] { return WriteBegin(context, address, size, true, flags, first_unwritable); });
}

fexmac_result fexmac_memory_write_end(fexmac_context* context, uint64_t address, uint64_t size) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  return HostWrite(context, false, [&] { return WriteBegin(context, address, size, false); });
}

// Async-signal-safe (fexmac.h, "Guest memory changed outside the library"): no
// InLogCallback check (a thread_local) and no ContextUse (the registry lock); the
// context is checked against the live one instead (EnterSignalSafeCall).
fexmac_result fexmac_memory_changed(fexmac_context* context, uint64_t address, uint64_t size) {
  return NotifyChanged(context, address, size);
}

fexmac_result fexmac_memory_limit(fexmac_context* context, uint64_t address, uint64_t size, uint32_t max_prot) {
  return SetLimit(context, address, size, max_prot);
}

fexmac_result fexmac_memory_changed_wait(fexmac_context* context) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  const uint64_t Target = context->ChangeRequests.load(std::memory_order_seq_cst);
  if (context->ChangesDone.load(std::memory_order_seq_cst) < Target) {
    ProcessChanges(context);
  }
  // Then every thread that is executing translated code passes a safe point. A thread
  // that is not (stopped, in its system call callback, in a host function: the caller
  // itself may be one) passes one before its next guest instruction.
  WaitForSafePoints(context, GetCurrentThread(), Target, false);
  return FEXMAC_OK;
}

uint64_t fexmac_memory_unenforced_count(fexmac_context* context) {
  if (InLogCallback) {
    return 0;
  }
  ContextUse Use {context};
  if (!Use) {
    return 0;
  }
  return context->Memory.UnenforcedChanges.load(std::memory_order_relaxed);
}

uint64_t fexmac_memory_code_write_count(fexmac_context* context) {
  if (InLogCallback) {
    return 0;
  }
  ContextUse Use {context};
  if (!Use) {
    return 0;
  }
  return context->Memory.CodeWriteFaults.load(std::memory_order_relaxed);
}

#ifdef FEXMAC_TESTING
void fexmac_testing_guard_pages(fexmac_thread* thread, uint64_t* callret_low, uint64_t* callret_high, uint64_t* scratch) {
  std::lock_guard Lock {RegistryMutex};
  if (!thread || !LiveThreads.contains(thread)) {
    return;
  }
  constexpr uint64_t HostPage = FEXCore::Utils::FEX_HOST_PAGE_SIZE;
  const auto Base = reinterpret_cast<uint64_t>(thread->CallRetAllocation);
  *callret_low = Base;
  *callret_high = Base + thread->CallRetAllocationSize - HostPage;
  // The core arms JITGuardPage with the exact first address of the guard.
  *scratch = thread->Thread->JITGuardPage;
}

uint64_t fexmac_testing_scratch_overflows(fexmac_thread* thread) {
  return thread ? thread->Thread->JITScratchOverflows : 0;
}

void fexmac_testing_set_scratch_limit(fexmac_thread* thread, uint64_t limit) {
  if (thread) {
    thread->Thread->JITScratchBufferLimit = limit;
  }
}

void fexmac_testing_set_scratch_start(fexmac_thread* thread, uint32_t bytes_per_node) {
  if (thread) {
    thread->Thread->JITScratchStartMultiplier = bytes_per_node;
  }
}

fexmac_result fexmac_testing_fail_code_buffers(fexmac_context* context, int count) {
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  context->CTX->FailCodeBufferAllocationsForTesting(count);
  return FEXMAC_OK;
}

fexmac_result fexmac_testing_fail_code_buffer_guards(fexmac_context* context, int count) {
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  context->CTX->FailCodeBufferGuardsForTesting(count);
  return FEXMAC_OK;
}

void fexmac_testing_set_block_placement(int remainder) {
  FEXCore::ArchHelpers::Arm64::SetBlockPlacementForTesting(remainder);
}

int fexmac_testing_fused_store_matches(fexmac_thread* thread, const uint32_t* words) {
  return FEXCore::ArchHelpers::Arm64::FusedStoreMatchesForTesting(thread->Thread, words) ? 1 : 0;
}

void fexmac_testing_fail_lookup_caches(int count) {
  FEXCore::Context::SetLookupCacheFailuresForTesting(count);
}

void fexmac_testing_backpatch_counts(uint64_t* made, uint64_t* reused, uint64_t* emulated) {
  FEXCore::ArchHelpers::Arm64::GetBackPatchCounts(made, reused, emulated);
}

void fexmac_testing_set_backpatch_trace(void (*trace)(int step, uintptr_t address)) {
  FEXCore::ArchHelpers::Arm64::SetBackPatchTraceForTesting(trace);
}

void fexmac_testing_code_buffer_use(fexmac_thread* thread, uint64_t* used, uint64_t* usable) {
  thread->Thread->CTX->GetCodeBufferUse(thread->Thread, used, usable);
}

void fexmac_testing_set_code_buffer_used(fexmac_thread* thread, uint64_t used) {
  thread->Thread->CTX->SetCodeBufferUsedForTesting(thread->Thread, used);
}

uint64_t fexmac_testing_code_buffer_guard(fexmac_thread* thread) {
  return thread ? thread->Thread->CTX->GetCodeBufferGuard(thread->Thread) : 0;
}

void fexmac_testing_overrun_code_buffer(fexmac_thread* thread) {
  auto* End = reinterpret_cast<uint8_t*>(fexmac_testing_code_buffer_guard(thread));
  if (!End) {
    return;
  }
  static const uint8_t Bytes[64] {};
  pthread_jit_write_protect_np(0);
  // volatile: the store must happen, byte by byte, as an overrunning copy would.
  volatile uint8_t* Destination = End - 32;
  for (size_t i = 0; i < sizeof(Bytes); ++i) {
    Destination[i] = Bytes[i];
  }
  pthread_jit_write_protect_np(1);
}

void fexmac_testing_set_invalidation_hook(void (*hook)(void)) {
  TestInvalidationHook.store(hook);
}

// Code generation state outside the configuration, for the code cache tests.
fexmac_result fexmac_testing_add_thunk_trampoline(fexmac_context* context, uint64_t entry, uint64_t target) {
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  context->CTX->AddThunkTrampolineIRHandler(entry, target);
  return FEXMAC_OK;
}

fexmac_result fexmac_testing_rcpc_features(fexmac_context* context, int* rcpc, int* rcpc2, int* rcpc3) {
  ContextUse Use {context};
  if (!Use || !rcpc || !rcpc2 || !rcpc3) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  *rcpc = context->HostFeatures.SupportsRCPC;
  *rcpc2 = context->HostFeatures.SupportsTSOImm9;
  *rcpc3 = context->HostFeatures.SupportsLRCPC3;
  return FEXMAC_OK;
}

void fexmac_testing_force_lrcpc3_next_context(void) {
  TestForceLRCPC3.store(true);
}

fexmac_result fexmac_testing_set_hardware_tso(fexmac_context* context, int supported) {
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  context->CTX->SetHardwareTSOSupport(supported != 0);
  return FEXMAC_OK;
}

void fexmac_testing_plant_undo_record(fexmac_thread* thread, uint64_t rsp) {
  auto& State = thread->Thread->CurrentFrame->State;
  State.UndoRSP = rsp;
  State.UndoMask = FEXCore::Core::CPUState::UNDO_RSP;
}

int fexmac_testing_assertions_enabled(void) {
#if defined(ASSERTIONS_ENABLED) && ASSERTIONS_ENABLED
  return 1;
#else
  return 0;
#endif
}

fexmac_result fexmac_testing_invalidate_without_lock(fexmac_context* context, uint64_t address, uint64_t size) {
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  // Deliberately without the invalidation lock the core requires: what the core's checks
  // that the lock is held do when it is not.
  std::lock_guard ThreadsLock {context->ThreadsMutex};
  InvalidateLocked(context, address, size);
  return FEXMAC_OK;
}

fexmac_result fexmac_testing_force_tso(fexmac_context* context, uint64_t begin, uint64_t end, uint64_t instruction) {
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  std::unique_lock Lock {context->CTX->GetCodeInvalidationMutex()};
  FEXCore::IntervalList<uint64_t> Ranges;
  Ranges.Insert({begin, end});
  fextl::set<uint64_t> Instructions {instruction};
  context->CTX->AddForceTSOInformation(Ranges, std::move(Instructions));
  return FEXMAC_OK;
}

fexmac_result fexmac_testing_ordering_state(fexmac_context* context, uint32_t* effective, uint64_t stats[5]) {
  ContextUse Use {context};
  if (!Use || !effective || !stats) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  *effective = context->CTX->GetEffectiveTSOEmulation();
  stats[0] = context->OrderingSwitches.load();
  stats[1] = context->OrderingAcksAtResync.load();
  stats[2] = context->OrderingAcksAtExit.load();
  stats[3] = context->OrderingAcksAtStart.load();
  stats[4] = context->OrderingWaits.load();
  return FEXMAC_OK;
}

void fexmac_testing_break_ordering_switch(uint32_t flags) {
  TestBreakOrdering.store(flags);
}

uint64_t fexmac_testing_callret_sp(fexmac_thread* thread) {
  return thread ? thread->Thread->CurrentFrame->State.callret_sp : 0;
}

void fexmac_testing_set_write_guest_stack_hook(void (*hook)(uint64_t address)) {
  fexmac::TestWriteGuestStackHook.store(hook);
}

void fexmac_testing_set_mark_executable_hook(void (*hook)(uint64_t start, uint64_t length, void* user_data), void* user_data) {
  TestMarkHookData.store(user_data);
  TestMarkHook.store(hook);
}
#endif

} // extern "C"
