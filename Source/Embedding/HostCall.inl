// SPDX-License-Identifier: MIT
//
// fexmac: host-call points, guest calls and nesting (fexmac.h, "Host calls and guest
// calls"). Included at the end of Library.cpp, whose locks and helpers it uses.
//
// How a host call runs. A registered point's translation (OpDispatchBuilder::
// HostCallBlock) is the core's Thunk op, which writes every guest register to the frame
// and calls HostCallEntry on the dispatcher's host stack, followed by a guest `ret`.
// HostCallEntry calls the embedder's function and returns into that translation (the
// common case: no fault, no return from fexmac_thread_run, no dispatcher lookup when the
// call/return stack predicts the return), or leaves it: for a stop, through the
// dispatcher's stop handler; to continue from a state the host function set, through the
// dispatcher's fill-state entry.
//
// How a guest call runs. fexmac_thread_call saves the whole CPUState in a GuestCallLevel,
// pushes the library's return address (the first address of a reserved inaccessible page,
// registered as the internal point ReturnPoint) and runs the dispatcher. Reaching the
// return point leaves the dispatcher with FEXMAC_STOP_RETURNED; the level then puts the
// saved state back. Nested inside a host function, the dispatcher runs again on top of
// the host function's stack: Frame->ReturningStackLocation (where stops leave to) is saved
// and restored around it, and SignalHandlerRefCounter is raised meanwhile so that a code
// buffer replaced by the nested call is kept (and still recognised as translated code by
// the fault handler) until the outer translated code that will be returned to is done.
//
// The floating-point mode: the host function runs in host mode (LeaveGuestFPMode before,
// ResumeGuestFPMode after, Internal.h); a nested guest call enters the guest's mode and
// leaves it again, giving the host function its own FPCR back.

namespace fexmac {
// fexmac_thread_run and fexmac_thread_call (Library.cpp): Call is null for a run.
fexmac_result RunOrCall(fexmac_thread* Thread, fexmac_stop* Stop, fexmac_guest_call* Call);

namespace {
  constexpr uint64_t GuestRedZone = 128;

  // ---- The registry ----

  // Re-enters the dispatcher at its fill-state entry: the guest's registers are in the
  // frame (x28 is STATE, x1 the single-instruction flag, Arm64Emitter.h).
  [[noreturn]]
  __attribute__((naked)) void ReenterDispatcherAt(uint64_t /*StackLocation*/, uint64_t /*Frame*/, uint64_t /*Target*/) {
    asm volatile("mov sp, x0\n\t"
                 "mov x28, x1\n\t"
                 "mov x1, #0\n\t"
                 "br x2\n\t");
  }

  [[noreturn]]
  void ReenterDispatcher(fexmac_thread* Thread, FEXCore::Core::CpuStateFrame* Frame) {
    ReenterDispatcherAt(Frame->ReturningStackLocation, reinterpret_cast<uint64_t>(Frame),
                        Thread->Context->Delegator->GetConfig().AbsoluteLoopTopAddressFillSRA);
  }

  // The invalidation lock (exclusively) and the threads lock, as Invalidate takes them,
  // around a registry change and the discarding of [Start, End).
  template<typename F>
  fexmac_result ChangeHostCalls(fexmac_context* Context, F&& Change) {
    auto* Current = GetCurrentThread();
    auto* Calling = Current && Current->Context == Context ? Current->Thread : nullptr;
    std::lock_guard ThreadsLock {Context->ThreadsMutex};
    auto Lock =
      FEXCore::GuardSignalDeferringSectionWithFallback(Context->CTX->GetCodeInvalidationMutex(), Calling, InvalidationSignalMask());
    uint64_t Start = 0, End = 0;
    const fexmac_result Result = Change(&Start, &End);
    if (Result == FEXMAC_OK && End > Start) {
      InvalidateLocked(Context, Start, End - Start);
    }
    return Result;
  }

  void CopyXMM(uint64_t (*Out)[2], const FEXCore::Core::CPUState& State, unsigned Count) {
    for (unsigned i = 0; i < Count; ++i) {
      Out[i][0] = State.xmm.sse.data[i][0];
      Out[i][1] = State.xmm.sse.data[i][1];
    }
  }
  void SetXMM(FEXCore::Core::CPUState& State, const uint64_t (*In)[2], unsigned Count) {
    for (unsigned i = 0; i < Count; ++i) {
      State.xmm.sse.data[i][0] = In[i][0];
      State.xmm.sse.data[i][1] = In[i][1];
    }
  }

  // The host stack pointer where this is used (always inlined: the caller's own).
  [[gnu::always_inline]] inline uintptr_t HostStackPosition() {
    uintptr_t SP;
    asm volatile("mov %0, sp" : "=r"(SP));
    return SP;
  }

  // How far above the host-call point's rsp a nested call's guest code may move rsp before
  // it is taken for unwinding into the outer level's frames (which are at and above that
  // rsp). The guest stack of a thread is rarely larger; a stack switch to memory beyond it
  // (a fiber or coroutine stack elsewhere) is not taken for unwinding.
  constexpr uint64_t UnwindWindow = 8ull << 20;

  bool ReadReturnAddress(fexmac_context* Context, uint64_t RSP, uint64_t* Out);

  // Guest code of the innermost (running) nested call has left its frame. Two signs, either
  // enough (fexmac.h, "UNWINDING"):
  //  - rsp is above the slot the call pushed the library's return address at (EntryRSP),
  //    and less than UnwindWindow above the host-call point's rsp: the call's own code
  //    never runs with rsp there (the slot, the stack arguments and the red zone lie
  //    between the two), so the guest jumped into the outer level's frames, possibly
  //    calling deeper again since;
  //  - the slot no longer holds the library's return address (or cannot be read): code
  //    that jumped out has pushed over it since.
  // A jump onto another stack that leaves the slot intact and rsp outside the window is
  // not seen.
  bool InOuterFrames(fexmac_thread* Thread, const GuestCallLevel& Level, uint64_t RSP) {
    if (!Level.Nested || !Level.UnwindCheck) {
      return false;
    }
    if (RSP > Level.EntryRSP && (RSP < Level.OuterRSP || RSP - Level.OuterRSP < UnwindWindow)) {
      return true;
    }
    uint64_t Slot;
    return !ReadReturnAddress(Thread->Context, Level.EntryRSP, &Slot) || Slot != reinterpret_cast<uint64_t>(Thread->Context->ReturnPage);
  }
  bool GuestLeftFrame(fexmac_thread* Thread, const GuestCallLevel& Level, uint64_t RSP) {
    return Level.Active && InOuterFrames(Thread, Level, RSP);
  }

  // The barriers at the boundary between guest code and host code while memory ordering
  // is emulated (fexmac.h, "Order of effects"). Translated code makes guest loads
  // acquire and guest stores release; host code's accesses are plain. Into host code:
  // the guest's earlier stores before the host's stores (dmb ishst; the guest's earlier
  // loads are acquire already). Back into guest code: the host's earlier loads before the
  // guest's loads (dmb ishld; the guest's stores are release already). x86 lets a store
  // pass a later load, so nothing more is needed.
#ifdef FEXMAC_TESTING
  // fexmac_testing_boundary_barriers: barriers executed (the ordering litmus cannot show
  // their absence on the M6, see hc-boundary-barriers).
  std::atomic<uint64_t> TestBarriers[2] {};
#define FEXMAC_COUNT_BARRIER(i) TestBarriers[i].fetch_add(1, std::memory_order_relaxed)
  // fexmac_testing_host_call_registry_counts: the registry's read path.
  std::atomic<uint64_t> TestRegistry[2] {};
#define FEXMAC_COUNT_REGISTRY(i) fexmac::TestRegistry[i].fetch_add(1, std::memory_order_relaxed)
  // fexmac_testing_set_registry_pause: 0, in HostCallEntry right after the site's binding
  // is read; 1, in a lock-free site search right after the table is read; 2, in
  // HostCallEntry right before the binding is read.
  std::atomic<void (*)(void)> TestRegistryPause[3] {};
#define FEXMAC_REGISTRY_PAUSE(i)                                                    \
  do {                                                                              \
    if (auto* Pause = fexmac::TestRegistryPause[i].load(std::memory_order_acquire)) { \
      Pause();                                                                      \
    }                                                                               \
  } while (0)
#else
#define FEXMAC_REGISTRY_PAUSE(i) ((void)0)
#define FEXMAC_COUNT_BARRIER(i) ((void)0)
#define FEXMAC_COUNT_REGISTRY(i) ((void)0)
#endif
  inline void BarrierIntoHost(fexmac_context* Context) {
    if (Context->OrderedNow()) {
      asm volatile("dmb ishst" ::: "memory");
      FEXMAC_COUNT_BARRIER(0);
    }
  }
  inline void BarrierIntoGuest(fexmac_context* Context) {
    if (Context->OrderedNow()) {
      asm volatile("dmb ishld" ::: "memory");
      FEXMAC_COUNT_BARRIER(1);
    }
  }

  // ---- In and out of host code ----

  // InHost is what state access and the ordering switch see. While ordering is deferred
  // (TSODEFERRED) it changes under the registry lock, in the same step as the ordering
  // acknowledgement, exactly as InCallback does for the system call callback; afterwards
  // no switch can come, and it is a plain store.
  void EnterHostState(fexmac_thread* Thread) {
    if (Thread->Context->OrderingDeferred.load(std::memory_order_acquire)) {
      std::lock_guard Lock {RegistryMutex};
      if (AcknowledgeOrdering(Thread)) {
        Thread->Context->OrderingAcksAtExit.fetch_add(1, std::memory_order_relaxed);
      }
      Thread->InHost.store(true, std::memory_order_relaxed);
      Thread->InHostLocked = true;
      return;
    }
    Thread->InHostLocked = false;
    Thread->InHost.store(true, std::memory_order_relaxed);
  }
  void LeaveHostState(fexmac_thread* Thread) {
    if (Thread->InHostLocked) {
      std::lock_guard Lock {RegistryMutex};
      Thread->InHost.store(false, std::memory_order_relaxed);
      Thread->InHostLocked = false;
      return;
    }
    Thread->InHost.store(false, std::memory_order_relaxed);
  }

  // ---- Guest call levels ----

  void RestoreLevelState(fexmac_thread* Thread, const GuestCallLevel& Level) {
    auto& State = Thread->Thread->CurrentFrame->State;
    // The lookup cache pointers and the block header are the thread's, not the guest's.
    const uint64_t L1Pointer = State.L1Pointer;
    const uint64_t L1Mask = State.L1Mask;
    const uint64_t BlockHeader = State.InlineJITBlockHeader;
    memcpy(&State, Level.Saved, sizeof(State));
    State.L1Pointer = L1Pointer;
    State.L1Mask = L1Mask;
    State.InlineJITBlockHeader = BlockHeader;
    Thread->GuestFPCR = Level.SavedGuestFPCR;
  }

  // Ends the innermost level: puts the state back as before the call. A level whose
  // dispatcher was left by a jump (Active) also gives back where stops leave to and the
  // code buffer reference.
  void PopLevel(fexmac_thread* Thread) {
    auto& Level = Thread->Levels.back();
    if (Level.Active) {
      auto* Frame = Thread->Thread->CurrentFrame;
      Frame->ReturningStackLocation = Level.SavedReturningStackLocation;
      if (Level.Nested) {
        --Frame->SignalHandlerRefCounter;
      }
    }
    RestoreLevelState(Thread, Level);
    Thread->Levels.pop_back();
    Thread->CallDepth.store(static_cast<uint32_t>(Thread->Levels.size()), std::memory_order_relaxed);
  }

  fexmac_stop MakeStop(fexmac_stop_reason Reason, uint64_t Address) {
    fexmac_stop Stop {};
    Stop.struct_size = sizeof(Stop);
    Stop.reason = Reason;
    Stop.instruction_address = Address;
    return Stop;
  }

  // Host code left a host function without returning: called on the host thread that
  // runs the thread, at a library entry from host code at stack position Here. Host
  // functions entered below Here are gone, with the guest calls they made; if none is left
  // the run itself was left. Returns whether anything was skipped (the caller then
  // reports FEXMAC_STOP_HOST_UNWOUND and does nothing else).
  bool RepairSkipped(fexmac_thread* Thread, uintptr_t Here) {
    if (!pthread_equal(Thread->RunHost, pthread_self())) {
      return false;
    }
    bool Skipped = false;
    while (Thread->HostFrameCount && Thread->HostFrames[Thread->HostFrameCount - 1].HostSP <= Here) {
      const auto& Gone = Thread->HostFrames[Thread->HostFrameCount - 1];
      while (Thread->Levels.size() > Gone.Levels) {
        PopLevel(Thread);
      }
      --Thread->HostFrameCount;
      Skipped = true;
    }
    if (!Skipped) {
      return false;
    }
    if (Thread->HostFrameCount == 0) {
      // Out of fexmac_thread_run (or a top-level fexmac_thread_call) altogether: the
      // levels it was running are gone too.
      while (!Thread->Levels.empty() && Thread->Levels.back().Active) {
        PopLevel(Thread);
      }
      LeaveHostState(Thread);
      Thread->Thread->CurrentFrame->SignalHandlerRefCounter = 0;
      SetCurrentThread(nullptr);
      std::lock_guard Lock {RegistryMutex};
      if (AcknowledgeOrdering(Thread)) {
        Thread->Context->OrderingAcksAtExit.fetch_add(1, std::memory_order_relaxed);
      }
      Thread->Running = false;
      Thread->RunHost = {};
    }
    return true;
  }

  // Reached the library's return address: the innermost guest call returned.
  [[noreturn]]
  void ReturnPointReached(fexmac_thread* Thread, FEXCore::Core::CpuStateFrame* Frame, uint64_t Address) {
    auto& State = Frame->State;
    State.rip = Address;
    if (Thread->Levels.empty() || !Thread->Levels.back().Active) {
      Thread->PendingStop = MakeStop(FEXMAC_STOP_GUEST_UNWOUND, Address);
      LeaveDispatcher(Thread, Frame);
    }
    auto& Level = Thread->Levels.back();
    // The `ret` popped the return address the call pushed: rsp is one above it.
    if (Level.ReturnCheck && State.gregs[FEXCore::X86State::REG_RSP] != Level.EntryRSP + 8) {
      Level.StoppedUnwound = true;
      Thread->PendingStop = MakeStop(FEXMAC_STOP_GUEST_UNWOUND, Address);
      LeaveDispatcher(Thread, Frame);
    }
    auto* Call = Level.Call;
    Call->rax = State.gregs[FEXCore::X86State::REG_RAX];
    Call->rdx = State.gregs[FEXCore::X86State::REG_RDX];
    CopyXMM(Call->xmm_result, State, 2);
    Thread->PendingStop = MakeStop(FEXMAC_STOP_RETURNED, Call->function);
    LeaveDispatcher(Thread, Frame);
  }

  // Runs the innermost (nested) level's guest code from inside a host function until it
  // stops. The host function's FPCR, InHost and where stops leave to are put back after.
  fexmac_stop ExecuteNested(fexmac_thread* Thread) {
    auto* Frame = Thread->Thread->CurrentFrame;
    auto& Level = Thread->Levels.back();
    if (Thread->StopRequested.exchange(0)) {
      ProtectInterruptPage(Thread, false);
      return MakeStop(FEXMAC_STOP_REQUESTED, Frame->State.rip);
    }
    const uint64_t HostMode = ReadFPCR();
    if (Level.StoppedUnwound) {
      // Continued after an unwinding stop: the embedder has seen it.
      Level.UnwindCheck = Level.ReturnCheck = Level.StoppedUnwound = false;
    }
    Level.SavedReturningStackLocation = Frame->ReturningStackLocation;
    Level.HostSP = HostStackPosition();
    Level.Active = true;
    ++Frame->SignalHandlerRefCounter;
    LeaveHostState(Thread);
    Thread->PendingStop = {};

    ResumeGuestFPMode(Thread);
    BarrierIntoGuest(Thread->Context);
    Thread->Context->CTX->ExecuteThread(Thread->Thread);
    BarrierIntoHost(Thread->Context);
    LeaveGuestFPMode(Thread);
    if (ReadFPCR() != HostMode) {
      WriteFPCR(HostMode);
    }
    FinishCodeWrite(Thread);

    EnterHostState(Thread);
    // The level is the innermost one still: host functions it ran have returned or been
    // repaired before the dispatcher could stop.
    auto& Done = Thread->Levels.back();
    --Frame->SignalHandlerRefCounter;
    Frame->ReturningStackLocation = Done.SavedReturningStackLocation;
    Done.Active = false;
    fexmac_stop Stop = Thread->PendingStop;
    if (Stop.reason == FEXMAC_STOP_RETURNED) {
      PopLevel(Thread);
    } else if (Stop.reason != FEXMAC_STOP_GUEST_UNWOUND && Stop.reason != FEXMAC_STOP_NONE &&
               // Stopped (a stop request) right at the library's return address, after the
               // call's own `ret`: rsp is one above the slot, legitimately.
               !(Frame->State.rip == reinterpret_cast<uint64_t>(Thread->Context->ReturnPage) &&
                 Frame->State.gregs[FEXCore::X86State::REG_RSP] == Done.EntryRSP + 8) &&
               InOuterFrames(Thread, Done, Frame->State.gregs[FEXCore::X86State::REG_RSP])) {
      // Any other stop with the guest already in the outer level's frames (a fault, hlt,
      // a stop request after a longjmp out of the call) is reported as the unwinding,
      // with the stop that revealed it in `reserved` (fexmac.h).
      Stop.reserved = Stop.reason;
      Stop.reason = FEXMAC_STOP_GUEST_UNWOUND;
    }
    if (Stop.reason == FEXMAC_STOP_GUEST_UNWOUND) {
      Done.StoppedUnwound = true;
    }
    return Stop.reason == FEXMAC_STOP_NONE ? MakeStop(FEXMAC_STOP_NONE, 0) : Stop;
  }

  // Writes Size bytes at guest Address for a guest call (its arguments and return
  // address): memory the guest may write, through the write window if it may hold
  // translated code.
  bool WriteGuestStack(fexmac_context* Context, uint64_t Address, const void* Data, size_t Size) {
    auto& Memory = Context->Memory;
    if (Memory.Tracking()) {
      bool Protected = false;
      for (uint64_t Page = Address & ~(GuestMemory::GuestPage - 1); Page < Address + Size; Page += GuestMemory::GuestPage) {
        const uint8_t Info = Memory.Page(Page);
        if (!(Info & GuestMemory::Mapped) || !(Info & FEXMAC_PROT_WRITE)) {
          return false;
        }
        Protected |= Memory.CodeProtected(Page);
      }
      if (Protected) {
        if (WriteBegin(Context, Address, Size, true) != FEXMAC_OK) {
          return false;
        }
        memcpy(reinterpret_cast<void*>(Address), Data, Size);
        WriteBegin(Context, Address, Size, false);
        return true;
      }
    }
    memcpy(reinterpret_cast<void*>(Address), Data, Size);
    return true;
  }

  // Pushes a level for `Call` and sets the guest up to start it. Nested: the stack below
  // the host-call point's. Returns FEXMAC_OK or the refusal.
  fexmac_result SetUpCall(fexmac_thread* Thread, fexmac_guest_call* Call, bool Nested) {
    if (Call->flags & ~uint32_t {FEXMAC_CALL_NO_UNWIND_CHECK}) {
      return FEXMAC_ERROR_INVALID_ARGUMENT;
    }
    if (Thread->Levels.size() >= FEXMAC_CALL_DEPTH_LIMIT) {
      return FEXMAC_ERROR_TOO_DEEP;
    }
    auto* Context = Thread->Context;
    auto& State = Thread->Thread->CurrentFrame->State;
    using namespace FEXCore::X86State;
    uint64_t Base = State.gregs[REG_RSP];
    if (Nested) {
      Base -= GuestRedZone;
    } else if (Call->stack) {
      Base = Call->stack;
    }
    if (Call->stack_arg_count > (1u << 20) || (Call->stack_arg_count && !Call->stack_args)) {
      return FEXMAC_ERROR_INVALID_ARGUMENT;
    }
    const uint64_t ArgBytes = Call->stack_arg_count * 8;
    const uint64_t ArgsAt = (Base - ArgBytes) & ~uint64_t {15};
    const uint64_t EntryRSP = ArgsAt - 8;
    if (Base < ArgBytes + 16 || EntryRSP >= GuestMemory::AddressLimit) {
      return FEXMAC_ERROR_INVALID_ARGUMENT;
    }
    if (ArgBytes && !WriteGuestStack(Context, ArgsAt, Call->stack_args, ArgBytes)) {
      return FEXMAC_ERROR_INVALID_ARGUMENT;
    }
    const uint64_t ReturnAddress = reinterpret_cast<uint64_t>(Context->ReturnPage);
    if (!WriteGuestStack(Context, EntryRSP, &ReturnAddress, 8)) {
      return FEXMAC_ERROR_INVALID_ARGUMENT;
    }

    auto& Level = Thread->Levels.emplace_back();
    Thread->CallDepth.store(static_cast<uint32_t>(Thread->Levels.size()), std::memory_order_relaxed);
    memcpy(Level.Saved, &State, sizeof(State));
    Level.SavedGuestFPCR = Thread->GuestFPCR;
    Level.EntryRSP = EntryRSP;
    Level.Call = Call;
    Level.Nested = Nested;
    Level.Active = false;
    // At the top level no host frame can be crossed: only the wrong-frame return is
    // checked there.
    Level.UnwindCheck = Nested && !(Call->flags & FEXMAC_CALL_NO_UNWIND_CHECK);
    Level.ReturnCheck = !(Call->flags & FEXMAC_CALL_NO_UNWIND_CHECK);
    Level.StoppedUnwound = false;
    Level.OuterRSP = State.gregs[REG_RSP];

    static constexpr unsigned ArgRegisters[6] = {REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9};
    for (unsigned i = 0; i < 6; ++i) {
      State.gregs[ArgRegisters[i]] = Call->args[i];
    }
    State.gregs[REG_RAX] = Call->vector_count & 0xFF;
    SetXMM(State, Call->xmm, 8);
    State.gregs[REG_RSP] = EntryRSP;
    State.rip = Call->function;
    return FEXMAC_OK;
  }

  // ---- The host call itself ----

  // The return address of a point, read as the translation's `ret` would read it.
  bool ReadReturnAddress(fexmac_context* Context, uint64_t RSP, uint64_t* Out) {
    auto& Memory = Context->Memory;
    if (Memory.Tracking()) {
      for (uint64_t Page = RSP & ~(GuestMemory::GuestPage - 1); Page < RSP + 8; Page += GuestMemory::GuestPage) {
        const uint8_t Info = Memory.Page(Page);
        if (!(Info & GuestMemory::Mapped) || !(Info & FEXMAC_PROT_READ)) {
          return false;
        }
      }
    }
    memcpy(Out, reinterpret_cast<const void*>(RSP), 8);
    return true;
  }

  [[noreturn]]
  void StopAtPoint(fexmac_thread* Thread, FEXCore::Core::CpuStateFrame* Frame, fexmac_stop_reason Reason, uint64_t Address) {
    Frame->State.rip = Address;
    Thread->PendingStop = MakeStop(Reason, Address);
    LeaveDispatcher(Thread, Frame);
  }
} // namespace

// The translation of a host-call point calls this (HostCallThunks), with the guest's
// registers in the frame. Returning resumes the translation, which returns to the guest.
void HostCallEntry(void* Argument) {
  auto* Site = static_cast<HostCallSite*>(Argument);
  auto* Thread = GetCurrentThread();
  auto* Frame = Thread->Thread->CurrentFrame;
  auto& State = Frame->State;
  LeaveGuestFPMode(Thread);
  State.rip = Site->Address;
  if (Site->ReturnPoint) {
    ReturnPointReached(Thread, Frame, Site->Address);
  }
  FEXMAC_REGISTRY_PAUSE(2);
  HostCallBinding* Binding = Site->Binding.load(std::memory_order_acquire);
  FEXMAC_REGISTRY_PAUSE(0);
  if (!Binding) {
    // Removed after this translation was found: run whatever is at the address now.
    ResumeGuestFPMode(Thread);
    ReenterDispatcher(Thread, Frame);
  }
  using namespace FEXCore::X86State;
  if (!Thread->Levels.empty()) {
    auto& Level = Thread->Levels.back();
    if (GuestLeftFrame(Thread, Level, State.gregs[REG_RSP])) {
      Level.StoppedUnwound = true;
      StopAtPoint(Thread, Frame, FEXMAC_STOP_GUEST_UNWOUND, Site->Address);
    }
  }
  BarrierIntoHost(Thread->Context);

  const uint32_t FrameIndex = Thread->HostFrameCount;
  Thread->HostFrames[FrameIndex] = {HostStackPosition(), static_cast<uint32_t>(Thread->Levels.size())};
  Thread->HostFrameCount = FrameIndex + 1;
  EnterHostState(Thread);

  fexmac_host_call Call;
  Call.struct_size = sizeof(Call);
  Call.index = Binding->Index;
  Call.address = Site->Address;
  Call.rsp = State.gregs[REG_RSP];
  Call.args[0] = State.gregs[REG_RDI];
  Call.args[1] = State.gregs[REG_RSI];
  Call.args[2] = State.gregs[REG_RDX];
  Call.args[3] = State.gregs[REG_RCX];
  Call.args[4] = State.gregs[REG_R8];
  Call.args[5] = State.gregs[REG_R9];
  Call.rax = State.gregs[REG_RAX];
  Call.rdx = State.gregs[REG_RDX];
  CopyXMM(Call.xmm, State, 8);

  fexmac_host_call_action Action = FEXMAC_HOST_CALL_RETURN;
  bool Threw = false;
  try {
    Action = Binding->Fn(Thread, &Call, Binding->UserData);
  } catch (...) {
    Threw = true;
  }

  // Guest calls the host function left pending are abandoned; ones whose dispatcher is
  // still marked running were left by a jump out of a deeper host function, as were host
  // frames above this one. Either way the state is back to the one at this point.
  bool Skipped = Thread->HostFrameCount != FrameIndex + 1;
  while (Thread->Levels.size() > Thread->HostFrames[FrameIndex].Levels) {
    Skipped |= Thread->Levels.back().Active;
    PopLevel(Thread);
  }
  Thread->HostFrameCount = FrameIndex;
  LeaveHostState(Thread);
  if (Skipped || Threw) {
    StopAtPoint(Thread, Frame, FEXMAC_STOP_HOST_UNWOUND, Site->Address);
  }

  switch (Action) {
  case FEXMAC_HOST_CALL_JUMP:
    ResumeGuestFPMode(Thread);
    BarrierIntoGuest(Thread->Context);
    ReenterDispatcher(Thread, Frame);
  case FEXMAC_HOST_CALL_STOP: {
    State.gregs[REG_RAX] = Call.rax;
    State.gregs[REG_RDX] = Call.rdx;
    SetXMM(State, Call.xmm, 2);
    uint64_t Return;
    const uint64_t RSP = State.gregs[REG_RSP];
    if (!ReadReturnAddress(Thread->Context, RSP, &Return)) {
      fexmac_stop Stop = MakeStop(FEXMAC_STOP_GUEST_FAULT, Site->Address);
      DescribePageFault(Thread->Context, &Stop, RSP, FEXMAC_ACCESS_READ, SIGSEGV, false);
      Thread->PendingStop = Stop;
      LeaveDispatcher(Thread, Frame);
    }
    // Pop the call/return stack's entry for this call, if it is the top one, so that the
    // caller's own return is still predicted.
    auto* Entry = reinterpret_cast<const uint64_t*>(State.callret_sp);
    if (Entry && Entry[0] == Return) {
      State.callret_sp += 16;
    }
    State.rip = Return;
    State.gregs[REG_RSP] = RSP + 8;
    Thread->PendingStop = MakeStop(FEXMAC_STOP_HOST_CALL, Site->Address);
    LeaveDispatcher(Thread, Frame);
  }
  case FEXMAC_HOST_CALL_RETURN:
  default:
    State.gregs[REG_RAX] = Call.rax;
    State.gregs[REG_RDX] = Call.rdx;
    SetXMM(State, Call.xmm, 2);
    ResumeGuestFPMode(Thread);
    BarrierIntoGuest(Thread->Context);
    return;
  }
}

FEXCore::ThunkedFunction* HostCallThunks::LookupThunk(const FEXCore::IR::SHA256Sum& Name) {
  if (memcmp(Name.data, FEXCore::HLE::HostCallThunkName, sizeof(Name.data)) == 0) {
    return &HostCallEntry;
  }
  return nullptr;
}

// ---- The registry ----

// Bindings and the arrays of site tables. Test builds give each its own pages and make
// them inaccessible when freed (never unmapped, so the addresses are not reused), so that a
// read after an early free faults instead of reading stale memory
// (hc-registry-binding-kept, hc-registry-old-table-kept).
namespace {
#ifdef FEXMAC_TESTING
  size_t TestPages(size_t Bytes) {
    return (Bytes + GuestMemory::HostPage - 1) & ~(GuestMemory::HostPage - 1);
  }
  template<typename T>
  T* NewArray(size_t Count) {
    void* P = ::mmap(nullptr, TestPages(sizeof(T) * Count), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    LOGMAN_THROW_A_FMT(P != MAP_FAILED, "test build: cannot map a registry array");
    return new (P) T[Count] {};
  }
  template<typename T>
  void FreeArray(T* P, size_t Count) {
    ::mprotect(P, TestPages(sizeof(T) * Count), PROT_NONE);
  }
  HostCallBinding* NewBinding(fexmac_host_fn Fn, void* UserData, uint32_t Index) {
    return new (NewArray<HostCallBinding>(1)) HostCallBinding {Fn, UserData, Index};
  }
  void FreeBinding(HostCallBinding* B) {
    FreeArray(B, 1);
  }
#else
  template<typename T>
  T* NewArray(size_t Count) {
    return new T[Count] {};
  }
  template<typename T>
  void FreeArray(T* P, size_t) {
    delete[] P;
  }
  HostCallBinding* NewBinding(fexmac_host_fn Fn, void* UserData, uint32_t Index) {
    return new HostCallBinding {Fn, UserData, Index};
  }
  void FreeBinding(HostCallBinding* B) {
    delete B;
  }
#endif
} // namespace

HostCallRegistry::~HostCallRegistry() {
  for (auto& [Address, Site] : SiteIndex) {
    delete Site;
  }
  delete ReturnSite;
  for (auto* Binding : Bindings) {
    FreeBinding(Binding);
  }
  FreeSiteTable(Sites.load(std::memory_order_relaxed));
  for (auto* T : RetiredSiteTables) {
    FreeSiteTable(T);
  }
}

void HostCallRegistry::FreeSiteTable(SiteTable* T) {
  if (T) {
    FreeArray(T->Keys, T->Mask + 1);
    FreeArray(T->Values, T->Mask + 1);
    delete T;
  }
}

// ---- The page filter (changed only with the invalidation lock held exclusively) ----

HostCallRegistry::PageFilter::~PageFilter() {
  delete[] Slots;
}

uint64_t HostCallRegistry::PageFilter::Home(uint64_t Key) const {
  uint64_t H = Key * 0x9E3779B97F4A7C15ull;
  return (H ^ (H >> 29)) & Mask;
}

bool HostCallRegistry::PageFilter::Contains(uint64_t Page) const {
  if (!Slots) {
    return false;
  }
  const uint64_t Key = Page + 1;
  for (uint64_t i = Home(Key);; i = (i + 1) & Mask) {
    if (Slots[i].Key == Key) {
      return true;
    }
    if (Slots[i].Key == 0) {
      return false;
    }
  }
}

void HostCallRegistry::PageFilter::Grow() {
  Slot* Old = Slots;
  const uint64_t OldSize = Old ? Mask + 1 : 0;
  const uint64_t Size = OldSize ? OldSize * 2 : 64;
  Slots = new Slot[Size]();
  Mask = Size - 1;
  for (uint64_t i = 0; i < OldSize; ++i) {
    if (Old[i].Key) {
      uint64_t j = Home(Old[i].Key);
      while (Slots[j].Key) {
        j = (j + 1) & Mask;
      }
      Slots[j] = Old[i];
    }
  }
  delete[] Old;
}

void HostCallRegistry::PageFilter::Add(uint64_t Page) {
  if (!Slots || (Used + 1) * 2 > Mask + 1) {
    Grow();
  }
  const uint64_t Key = Page + 1;
  uint64_t i = Home(Key);
  while (Slots[i].Key && Slots[i].Key != Key) {
    i = (i + 1) & Mask;
  }
  if (!Slots[i].Key) {
    Slots[i].Key = Key;
    ++Used;
  }
  ++Slots[i].Count;
}

void HostCallRegistry::PageFilter::Remove(uint64_t Page) {
  const uint64_t Key = Page + 1;
  uint64_t i = Home(Key);
  while (Slots[i].Key != Key) {
    LOGMAN_THROW_A_FMT(Slots[i].Key != 0, "host-call page filter: removing a page it does not hold");
    i = (i + 1) & Mask;
  }
  if (--Slots[i].Count) {
    return;
  }
  // Backward-shift deletion: move up every later entry of the cluster whose home slot is
  // not cyclically in (i, j], so that no probe sequence crosses an empty slot.
  for (uint64_t j = (i + 1) & Mask; Slots[j].Key; j = (j + 1) & Mask) {
    const uint64_t K = Home(Slots[j].Key);
    const bool Stays = i <= j ? (i < K && K <= j) : (i < K || K <= j);
    if (!Stays) {
      Slots[i] = Slots[j];
      i = j;
    }
  }
  Slots[i] = Slot {};
  --Used;
}

uint64_t HostCallRegistry::PageCount(uint64_t First, uint64_t Stride, uint64_t Count) {
  const uint64_t Last = First + Stride * (Count - 1);
  // Points less than a page apart leave no page between the first and the last empty;
  // points a page or more apart are each on a page of their own.
  return Stride < (1ull << FilterPageShift) ? (Last >> FilterPageShift) - (First >> FilterPageShift) + 1 : Count;
}

template<typename F>
void HostCallRegistry::ForEachPage(uint64_t First, uint64_t Stride, uint64_t Count, F&& Fn) {
  if (Stride < (1ull << FilterPageShift)) {
    const uint64_t Last = First + Stride * (Count - 1);
    for (uint64_t Page = First >> FilterPageShift; Page <= Last >> FilterPageShift; ++Page) {
      Fn(Page);
    }
  } else {
    for (uint64_t i = 0; i < Count; ++i) {
      Fn((First + Stride * i) >> FilterPageShift);
    }
  }
}

bool HostCallRegistry::MayBePoint(uint64_t Address) const {
  if (Pages.Contains(Address >> FilterPageShift)) {
    return true;
  }
  for (const auto& [First, Last] : WideSpans) {
    if (First <= Address && Address <= Last) {
      return true;
    }
  }
  return false;
}

// ---- Sites (made by reads, under SiteMutex; found without a lock) ----

namespace {
  uint64_t SiteHome(uint64_t Address, uint64_t Mask) {
    uint64_t H = Address * 0x9E3779B97F4A7C15ull;
    return (H ^ (H >> 31)) & Mask;
  }
} // namespace

HostCallSite* HostCallRegistry::FindSite(uint64_t Address) const {
  const SiteTable* T = Sites.load(std::memory_order_acquire);
  if (!T) {
    return nullptr;
  }
  FEXMAC_REGISTRY_PAUSE(1);
  for (uint64_t i = SiteHome(Address, T->Mask);; i = (i + 1) & T->Mask) {
    const uint64_t Key = T->Keys[i].load(std::memory_order_acquire);
    if (Key == Address) {
      return T->Values[i].load(std::memory_order_relaxed);
    }
    if (Key == 0) {
      return nullptr; // not made yet, or made after this (retired) copy was replaced
    }
  }
}

void HostCallRegistry::InsertSite(HostCallSite* Site) {
  auto Place = [](SiteTable* T, HostCallSite* S) {
    uint64_t i = SiteHome(S->Address, T->Mask);
    while (T->Keys[i].load(std::memory_order_relaxed)) {
      i = (i + 1) & T->Mask;
    }
    T->Values[i].store(S, std::memory_order_relaxed);
    T->Keys[i].store(S->Address, std::memory_order_release);
  };
  SiteTable* T = Sites.load(std::memory_order_relaxed);
  if (!T || (SiteCount + 1) * 2 > T->Mask + 1) {
    // A larger copy, complete before it is published; the old one stays readable until the
    // registry is destroyed (a reader may still be searching it). Sizes double, so the old
    // copies together are smaller than the current one.
    const uint64_t Size = T ? (T->Mask + 1) * 2 : 64;
    auto* New = new SiteTable {Size - 1, NewArray<std::atomic<uint64_t>>(Size), NewArray<std::atomic<HostCallSite*>>(Size)};
    if (T) {
      for (uint64_t i = 0; i <= T->Mask; ++i) {
        if (T->Keys[i].load(std::memory_order_relaxed)) {
          Place(New, T->Values[i].load(std::memory_order_relaxed));
        }
      }
      RetiredSiteTables.push_back(T);
    }
    Sites.store(New, std::memory_order_release);
    T = New;
  }
  Place(T, Site);
  ++SiteCount;
}

HostCallSite* HostCallRegistry::MakeSite(uint64_t Address, const Range& R, uint32_t Index) {
  std::lock_guard Lock {SiteMutex};
  HostCallSite* Site = FindSite(Address);
  const bool New = !Site;
  if (New) {
    Site = new HostCallSite {.Address = Address};
  }
  if (!Site->Binding.load(std::memory_order_relaxed)) {
    HostCallBinding* Binding = R.Single;
    if (!Binding) {
      Binding = NewBinding(R.Fn, R.UserData, Index);
      Bindings.push_back(Binding);
    }
    Site->Binding.store(Binding, std::memory_order_release);
  }
  if (New) {
    SiteIndex[Address] = Site;
    InsertSite(Site);
  }
  return Site;
}

// ---- The registry ----

bool HostCallRegistry::Lookup(uint64_t Address, const Range** Found, uint32_t* Index) const {
  auto It = Ranges.upper_bound(Address);
  if (It == Ranges.begin()) {
    return false;
  }
  --It;
  const uint64_t Offset = Address - It->first;
  const Range& R = It->second;
  if (Offset % R.Stride != 0 || Offset / R.Stride >= R.Count) {
    return false;
  }
  *Found = &R;
  *Index = static_cast<uint32_t>(Offset / R.Stride);
  return true;
}

uint64_t HostCallRegistry::TokenAt(uint64_t Address) {
  // No point registered: one load and a branch (the return point is fixed at creation).
  if (!AnyFlag.load(std::memory_order_acquire)) {
    return Address == ReturnAddress ? reinterpret_cast<uint64_t>(ReturnSite) : 0;
  }
  if (Address == ReturnAddress) {
    return reinterpret_cast<uint64_t>(ReturnSite);
  }
  if (!MayBePoint(Address)) {
    return 0;
  }
  FEXMAC_COUNT_REGISTRY(1);
  const Range* R;
  uint32_t Index;
  if (!Lookup(Address, &R, &Index)) {
    return 0;
  }
  // A registered point: its site, made at its first translation. A registered point's site
  // always has a binding (Add gives every site in its span one), so a site found without
  // one is a site still being made: take the slow path, which waits for it.
  if (HostCallSite* Site = FindSite(Address); Site && Site->Binding.load(std::memory_order_acquire)) {
    return reinterpret_cast<uint64_t>(Site);
  }
  FEXMAC_COUNT_REGISTRY(0);
  return reinterpret_cast<uint64_t>(MakeSite(Address, *R, Index));
}

bool HostCallRegistry::AnyInRange(uint64_t Begin, uint64_t End) {
  if (Begin < ReturnAddress + 1 && ReturnAddress < End) {
    return true;
  }
  if (!AnyFlag.load(std::memory_order_acquire) || End <= Begin) {
    return false;
  }
  // The filter first: a translation's guest bytes span a page or two.
  bool Maybe = false;
  for (uint64_t Page = Begin >> FilterPageShift; !Maybe && Page <= (End - 1) >> FilterPageShift; ++Page) {
    Maybe = Pages.Contains(Page);
  }
  for (const auto& [First, Last] : WideSpans) {
    Maybe |= First < End && Begin <= Last;
  }
  if (!Maybe) {
    return false;
  }
  FEXMAC_COUNT_REGISTRY(1);
  auto It = Ranges.upper_bound(Begin);
  if (It != Ranges.begin()) {
    --It;
  }
  for (; It != Ranges.end() && It->first < End; ++It) {
    const uint64_t First = It->first;
    const Range& R = It->second;
    const uint64_t Last = First + R.Stride * (R.Count - 1);
    if (Last < Begin) {
      continue;
    }
    // The first point at or after Begin.
    const uint64_t Point = Begin <= First ? First : First + ((Begin - First + R.Stride - 1) / R.Stride) * R.Stride;
    if (Point <= Last && Point < End) {
      return true;
    }
  }
  return false;
}

fexmac_result HostCallRegistry::Add(uint64_t First, uint64_t Stride, uint64_t Count, fexmac_host_fn Fn, void* UserData, uint64_t* SpanEnd) {
  if (!Fn || First == 0 || Count == 0 || Stride == 0 || First >= GuestMemory::AddressLimit || Count > UINT32_MAX) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  if (Count == 1) {
    Stride = 1;
  }
  if ((Count - 1) > (GuestMemory::AddressLimit - 1 - First) / Stride) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  const uint64_t Last = First + Stride * (Count - 1);
  std::lock_guard Lock {SiteMutex};
  if (First <= ReturnAddress && ReturnAddress <= Last) {
    return FEXMAC_ERROR_BUSY;
  }
  auto It = Ranges.upper_bound(Last);
  if (It != Ranges.begin()) {
    --It;
    const uint64_t OtherLast = It->first + It->second.Stride * (It->second.Count - 1);
    if (OtherLast >= First) {
      return FEXMAC_ERROR_BUSY;
    }
  }
  Range R {Stride, Count, Fn, UserData, nullptr};
  if (Count == 1) {
    R.Single = NewBinding(Fn, UserData, 0);
    Bindings.push_back(R.Single);
  }
  Ranges.emplace(First, R);
  if (PageCount(First, Stride, Count) > MaxFilterPages) {
    WideSpans.emplace_back(First, Last);
  } else {
    ForEachPage(First, Stride, Count, [&](uint64_t Page) { Pages.Add(Page); });
  }
  // Points translated before (registered earlier, then removed) get the new binding.
  for (auto SiteIt = SiteIndex.lower_bound(First); SiteIt != SiteIndex.end() && SiteIt->first <= Last; ++SiteIt) {
    const uint64_t Offset = SiteIt->first - First;
    if (Offset % Stride == 0) {
      HostCallBinding* Binding = R.Single;
      if (!Binding) {
        Binding = NewBinding(Fn, UserData, static_cast<uint32_t>(Offset / Stride));
        Bindings.push_back(Binding);
      }
      SiteIt->second->Binding.store(Binding, std::memory_order_release);
    }
  }
  AnyFlag.store(true, std::memory_order_release);
  *SpanEnd = Last + 1;
  return FEXMAC_OK;
}

fexmac_result HostCallRegistry::Remove(uint64_t First, uint64_t* SpanEnd) {
  std::lock_guard Lock {SiteMutex};
  auto It = Ranges.find(First);
  if (It == Ranges.end()) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  const uint64_t Stride = It->second.Stride, Count = It->second.Count;
  const uint64_t Last = First + Stride * (Count - 1);
  Ranges.erase(It);
  if (PageCount(First, Stride, Count) > MaxFilterPages) {
    for (auto W = WideSpans.begin(); W != WideSpans.end(); ++W) {
      if (W->first == First) {
        WideSpans.erase(W);
        break;
      }
    }
  } else {
    ForEachPage(First, Stride, Count, [&](uint64_t Page) { Pages.Remove(Page); });
  }
  for (auto SiteIt = SiteIndex.lower_bound(First); SiteIt != SiteIndex.end() && SiteIt->first <= Last; ++SiteIt) {
    if (!SiteIt->second->ReturnPoint) {
      SiteIt->second->Binding.store(nullptr, std::memory_order_release);
    }
  }
  AnyFlag.store(!Ranges.empty(), std::memory_order_release);
  *SpanEnd = Last + 1;
  return FEXMAC_OK;
}

void HostCallRegistry::SetReturnPoint(uint64_t Address) {
  std::lock_guard Lock {SiteMutex};
  ReturnAddress = Address;
  ReturnSite = new HostCallSite {.Address = Address};
  ReturnSite->ReturnPoint = true;
}

uint64_t SyscallHandler::HostCallAt(uint64_t Address) {
  return Context->HostCalls.TokenAt(Address);
}

bool SyscallHandler::HostCallInRange(uint64_t Begin, uint64_t End) {
  return Context->HostCalls.AnyInRange(Begin, End);
}

// Context creation and destruction (Library.cpp).
// The default place of the reserved return page: near the top of the 47-bit guest address
// range, far from where guest images and the embedder's own mappings go.
constexpr uint64_t DefaultReturnPage = 0x7FF000000000ull;

fexmac_result SetUpHostCalls(fexmac_context* Context, uint64_t Wanted) {
  // Never MAP_FIXED: whatever is mapped at the wanted address stays. Given by the embedder:
  // that address or nothing; by default: the hint, else wherever the kernel puts it.
  const uint64_t Hint = Wanted ? Wanted : DefaultReturnPage;
  void* Page = ::mmap(reinterpret_cast<void*>(Hint), GuestMemory::HostPage, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Page == MAP_FAILED) {
    return FEXMAC_ERROR_OUT_OF_MEMORY;
  }
  if (Wanted && reinterpret_cast<uint64_t>(Page) != Wanted) {
    ::munmap(Page, GuestMemory::HostPage);
    return FEXMAC_ERROR_BUSY;
  }
  if (!Wanted && reinterpret_cast<uint64_t>(Page) != Hint) {
    // The hint is taken: anywhere else above 4GB (the kernel's choice).
    ::munmap(Page, GuestMemory::HostPage);
    Page = ::mmap(nullptr, GuestMemory::HostPage, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Page == MAP_FAILED) {
      return FEXMAC_ERROR_OUT_OF_MEMORY;
    }
  }
  Context->ReturnPage = Page;
  Context->HostCalls.SetReturnPoint(reinterpret_cast<uint64_t>(Page));
  Context->Thunks = fextl::make_unique<HostCallThunks>();
  Context->CTX->SetThunkHandler(Context->Thunks.get());
  return FEXMAC_OK;
}

void TearDownHostCalls(fexmac_context* Context) {
  if (Context->ReturnPage) {
    ::munmap(Context->ReturnPage, GuestMemory::HostPage);
    Context->ReturnPage = nullptr;
  }
}

// The guest-unwinding check at a system call inside a guest call (Library.cpp).
bool GuestLeftCall(fexmac_thread* Thread, uint64_t RSP) {
  if (Thread->Levels.empty()) {
    return false;
  }
  auto& Level = Thread->Levels.back();
  if (!GuestLeftFrame(Thread, Level, RSP)) {
    return false;
  }
  Level.StoppedUnwound = true;
  return true;
}

void BarrierIntoHostCode(fexmac_context* Context) {
  BarrierIntoHost(Context);
}
void BarrierIntoGuestCode(fexmac_context* Context) {
  BarrierIntoGuest(Context);
}
} // namespace fexmac

extern "C" {

fexmac_result fexmac_host_call_add_range(fexmac_context* context, uint64_t first, uint64_t stride, uint64_t count, fexmac_host_fn fn,
                                         void* user_data) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  return ChangeHostCalls(context, [&](uint64_t* Start, uint64_t* End) {
    *Start = first;
    return context->HostCalls.Add(first, stride, count, fn, user_data, End);
  });
}

uint64_t fexmac_context_return_address(fexmac_context* context) {
  if (InLogCallback) {
    return 0;
  }
  ContextUse Use {context};
  return Use ? reinterpret_cast<uint64_t>(context->ReturnPage) : 0;
}

fexmac_result fexmac_host_call_add(fexmac_context* context, uint64_t address, fexmac_host_fn fn, void* user_data) {
  return fexmac_host_call_add_range(context, address, 1, 1, fn, user_data);
}

fexmac_result fexmac_host_call_remove(fexmac_context* context, uint64_t address) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  ContextUse Use {context};
  if (!Use) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  return ChangeHostCalls(context, [&](uint64_t* Start, uint64_t* End) {
    *Start = address;
    return context->HostCalls.Remove(address, End);
  });
}

void fexmac_guest_call_init(fexmac_guest_call* call) {
  if (call) {
    memset(call, 0, sizeof(*call));
    call->struct_size = sizeof(*call);
  }
}

uint32_t fexmac_thread_call_depth(fexmac_thread* thread) {
  if (InLogCallback) {
    return 0;
  }
  std::lock_guard Lock {RegistryMutex};
  if (!thread || !LiveThreads.contains(thread)) {
    return 0;
  }
  // The owner changes the list without the lock; the count is kept apart for this.
  return thread->CallDepth.load(std::memory_order_relaxed);
}

fexmac_result fexmac_thread_call(fexmac_thread* thread, fexmac_guest_call* call, fexmac_stop* stop) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  if (!call || !KnownSize(call) || (stop && !KnownSize(stop))) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  return RunOrCall(thread, stop, call);
}

fexmac_result fexmac_thread_call_abandon(fexmac_thread* thread) {
  if (InLogCallback) {
    return FEXMAC_ERROR_BUSY;
  }
  bool Inside = false;
  {
    std::lock_guard Lock {RegistryMutex};
    if (!thread || !LiveThreads.contains(thread)) {
      return FEXMAC_ERROR_INVALID_HANDLE;
    }
    if (thread->Running) {
      if (GetCurrentThread() != thread || !thread->InHost.load(std::memory_order_relaxed)) {
        return FEXMAC_ERROR_BUSY;
      }
      Inside = true;
    } else if (InCallbackOnThisHostThread() || (GetCurrentThread() && GetCurrentThread()->InHost.load(std::memory_order_relaxed))) {
      return FEXMAC_ERROR_BUSY;
    }
  }
  if (Inside) {
    if (RepairSkipped(thread, HostStackPosition())) {
      return FEXMAC_OK;
    }
    // Only a call this host function made.
    const uint32_t Own = thread->HostFrameCount ? thread->HostFrames[thread->HostFrameCount - 1].Levels : 0;
    if (thread->Levels.size() <= Own) {
      return FEXMAC_ERROR_INVALID_ARGUMENT;
    }
    PopLevel(thread);
    return FEXMAC_OK;
  }
  std::lock_guard Lock {RegistryMutex};
  if (thread->Running) {
    return FEXMAC_ERROR_BUSY;
  }
  if (thread->Levels.empty()) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  PopLevel(thread);
  return FEXMAC_OK;
}

} // extern "C"

#ifdef FEXMAC_TESTING
extern "C" void fexmac_testing_boundary_barriers(uint64_t* into_host, uint64_t* into_guest) {
  *into_host = fexmac::TestBarriers[0].load();
  *into_guest = fexmac::TestBarriers[1].load();
}
extern "C" void fexmac_testing_set_registry_pause(int where, void (*hook)(void)) {
  if (where >= 0 && where < 3) {
    fexmac::TestRegistryPause[where].store(hook, std::memory_order_release);
  }
}
extern "C" void fexmac_testing_host_call_registry_counts(uint64_t* reader_locks, uint64_t* exact_lookups) {
  if (reader_locks) {
    *reader_locks = fexmac::TestRegistry[0].load();
  }
  if (exact_lookups) {
    *exact_lookups = fexmac::TestRegistry[1].load();
  }
}
#endif
