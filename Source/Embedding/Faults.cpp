// SPDX-License-Identifier: MIT
//
// Host fault handling for translated code. See "Host fault handling" in fexmac.h for the
// contract with the embedder and docs/macOS-embedding-interface.md for the reasoning.
//
// Telling faults apart. macOS reports both a misaligned atomic access and an access to a
// protected page as SIGBUS with si_code 1 (BUS_ADRALN), so si_code says nothing here.
// The kernel passes the data abort's syndrome register in the signal context
// (uc_mcontext->__es.__esr); its exception class says whether this was a data abort and
// its fault status code (DFSC, bits 5:0) says which kind:
//   0x21              alignment fault
//   0x04 to 0x07      translation fault, level 0 to 3 (page not mapped, or never touched)
//   0x08 to 0x0B      access flag fault
//   0x0C to 0x0F      permission fault
// Measured on an Apple M4 (JITWriteProbe's fault-status cases): a load from a PROT_NONE
// page is a translation fault (SIGBUS), a store to a read-only page that was never read
// is a translation fault too, an atomic on a read-only page that was read is a permission
// fault, an unmapped address is a translation fault (SIGSEGV), and a misaligned atomic
// across 16 bytes is an alignment fault, also on a PROT_NONE page (alignment is checked
// first). So translation and permission faults both mean "the guest touched memory it
// may not"; which page state caused it must come from the embedder's own records, not
// from the fault kind. Bit 6 (WnR) says whether the access was a write, but an atomic
// read-modify-write can report a read.
//
// fexmac_handle_fault runs a fixed sequence of checks. Each claims a fault only when it
// is certain the fault is the core's or the guest's; anything left over is the
// embedder's:
//  1. the translator's scratch-buffer guard (restart the translation);
//  2. the call/return stack's own push or pop into its guard pages (reset x25);
//  3. a write to the thread's interrupt fault page, read-only because another thread
//     asked this one to stop (leave the dispatcher at a block entry, or step over the
//     write anywhere else);
//  4. a misaligned atomic in translated code (rewritten by the core; first checked
//     against write-protected code and inaccessible memory, which go to 5 and 6);
//  5. a guest write to a page the library write-protected for self-modifying-code
//     detection (Memory.cpp; the work is done after the signal returns);
//  6. any other memory access fault with the PC in translated code: the guest's page
//     fault, delivered as FEXMAC_STOP_GUEST_FAULT with the guest state written back.
// Package F adds nothing here; cached code runs from the same code buffers.
//
// Leaving translated code from a signal handler. At a fault in translated code the guest
// registers that the translator keeps in host registers (the static register
// allocation: GPRs, the low halves of the vector registers, NZCV, the PF/AF registers,
// the call/return stack pointer) are in the signal context. SpillGuestState writes them
// to the thread's frame, as the core's own spill would, with rip taken from the block's
// table of guest instruction starts (RestoreRIPFromHostPC). The handler then changes the
// context so that the signal returns to the dispatcher's stop handler with the stack
// pointer reset to where the dispatcher saved it on entry, which leaves the host stack
// and the call/return stack consistent (the reset DEF_OP(Break) does, and the route from
// ExitFunctionLink does not, is done by this). The advanced floating-point modes the
// translator sets in FPCR are cleared first, since host code runs next. Nothing here
// allocates, locks or logs.
#include <FEXCore/Utils/GuardedCopy.h>
#include "Internal.h"
#ifdef FEXMAC_TESTING
#include "fexmac_testing.h"
#endif

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/LongJump.h>
#include <FEXCore/Utils/TypeDefines.h>

#include <atomic>
#include <cstddef>
#include <cstring>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

namespace fexmac {
namespace {
  struct ResumePoint {
    uint64_t Frame;
    uint64_t Target;
  };
} // namespace
} // namespace fexmac

// Called by CodeWriteTrampoline in ordinary context (the signal has returned): resolve
// the write, then re-enter the dispatcher at its fill-state entry with the frame in x28
// and the single-instruction flag (x1) set, so the storing instruction runs on its own.
extern "C" __attribute__((visibility("hidden"))) fexmac::ResumePoint FexmacCodeWriteResume(fexmac_thread* Thread, uint64_t Address) {
  fexmac::ResolveCodeWrite(Thread, Address);
  return {reinterpret_cast<uint64_t>(Thread->Thread->CurrentFrame), Thread->Context->Delegator->GetConfig().AbsoluteLoopTopAddressFillSRA};
}

#ifdef FEXMAC_TESTING
namespace fexmac {
std::atomic<int> TestNoSafePointForEmbedder {};
std::atomic<int> TestNoCodeWriteRecheck {};
std::atomic<void (*)(void*)> TestFaultHook {};
std::atomic<void (*)(void*)> TestClassifyHook {};
std::atomic<void (*)(void*)> TestNotCodeProtectedHook {};
std::atomic<void (*)(void*)> TestDecidedHook {};
std::atomic<void (*)(int, int)> TestNestedHook {};
std::atomic<void (*)(const fexmac_testing_delivery*)> TestDeliveryHook {};
}
#endif

// Called by EmbedderFaultTrampoline in ordinary context, when the embedder's handler has
// returned from a fault of this thread that the library handed to it (DeliverToEmbedder):
// the thread is about to run guest code again. The mark is cleared FIRST and the announced
// changes looked at after (both sequentially consistent): whoever saw the mark and did not
// wait for this thread had published its change before it looked, so it is seen here, before
// any lookup. Then the dispatcher is re-entered at the faulting guest instruction.
extern "C" __attribute__((visibility("hidden"))) fexmac::ResumePoint FexmacEmbedderFaultResume(fexmac_thread* Thread) {
  Thread->InEmbedderFault.store(0, std::memory_order_seq_cst);
  fexmac::SyncChanges(Thread);
  return {reinterpret_cast<uint64_t>(Thread->Thread->CurrentFrame), Thread->Context->Delegator->GetConfig().AbsoluteLoopTopAddressFillSRA};
}

// Called by ChangesTrampoline in ordinary context after a resync found changes announced
// with fexmac_memory_changed (Memory.cpp, SyncChanges): discard, clear the call/return
// stack, then re-enter the dispatcher at its fill-state entry at the same guest
// instruction, which looks its code up anew.
extern "C" __attribute__((visibility("hidden"))) fexmac::ResumePoint FexmacChangesResume(fexmac_thread* Thread) {
  fexmac::SyncChanges(Thread);
  return {reinterpret_cast<uint64_t>(Thread->Thread->CurrentFrame), Thread->Context->Delegator->GetConfig().AbsoluteLoopTopAddressFillSRA};
}

namespace fexmac {
namespace {
  // Entered with sp at the dispatcher's saved stack location and x0 the fexmac_thread;
  // re-enters the dispatcher without the single-instruction flag.
  __attribute__((naked)) void ChangesTrampoline() {
    asm volatile("bl _FexmacChangesResume\n\t"
                 "mov x28, x0\n\t"
                 "mov x2, x1\n\t"
                 "mov x1, #0\n\t"
                 "br x2\n\t");
  }

  // Entered with sp at the dispatcher's saved stack location, x0 the fexmac_thread and
  // x1 the address written. STATE is x28 and ENTRY_FILL_SRA_SINGLE_INST_REG is x1 in
  // the core (Arm64Emitter.h).
  __attribute__((naked)) void CodeWriteTrampoline() {
    asm volatile("bl _FexmacCodeWriteResume\n\t"
                 "mov x28, x0\n\t"
                 "mov x2, x1\n\t"
                 "mov x1, #1\n\t"
                 "br x2\n\t");
  }

  // As ChangesTrampoline, for FexmacEmbedderFaultResume.
  __attribute__((naked)) void EmbedderFaultTrampoline() {
    asm volatile("bl _FexmacEmbedderFaultResume\n\t"
                 "mov x28, x0\n\t"
                 "mov x2, x1\n\t"
                 "mov x1, #0\n\t"
                 "br x2\n\t");
  }

  // Per host thread, kept in pthread keys rather than C++ thread_locals: on macOS the
  // first access to a thread_local on a thread may allocate memory, which must not
  // happen in a signal handler that may have interrupted malloc.
  //  - OwnDepthKey: how deep this thread is inside the library's own fault-handling code
  //    (the library's signal handler up to the point where it hands a fault on, and
  //    fexmac_handle_fault). That code never leaves by a jump, so the count cannot go
  //    stale. A fault while it is non-zero is a fault inside the library's handler.
  //    Non-zero also diverts logging away from the log callback.
  //  - EmulatingKey: see HandleMisalignedAtomic.
  //  - RefusedRepeatKey, RefusedWhereKey: how many deliveries in a row were decided by one of
  //    the two inferences that have a repeat limit, at one pc and address, and which (see
  //    "Sent signal or fault", RefusedRepeatLimit and HandlerCallRepeatLimit); reset by any
  //    other decision on the thread.
  //  - LearningKey: set by fexmac_install_fault_handlers around the one signal it sends to
  //    its own thread to learn where the kernel's signal trampoline is (TrampolineReturn).
  //  - PendingSentKey: counts of sent SIGSEGV (bits 0 to 15) and SIGBUS (above) that arrived while this
  //    thread was inside the library's own fault handling, raised again when it leaves
  //    (LibraryHandler, LeaveOwnCode).
  pthread_key_t OwnDepthKey;
  pthread_key_t EmulatingKey;
  pthread_key_t LearningKey;
  pthread_key_t RefusedRepeatKey;
  pthread_key_t RefusedWhereKey;
  pthread_key_t PendingSentKey;
  pthread_once_t KeysOnce = PTHREAD_ONCE_INIT;
  void CreateKeys() {
    pthread_key_create(&OwnDepthKey, nullptr);
    pthread_key_create(&EmulatingKey, nullptr);
    pthread_key_create(&LearningKey, nullptr);
    pthread_key_create(&RefusedRepeatKey, nullptr);
    pthread_key_create(&RefusedWhereKey, nullptr);
    pthread_key_create(&PendingSentKey, nullptr);
  }

#ifdef FEXMAC_TESTING
  std::atomic<void*> TestProtectBeforeEmulation {};
#endif

  uintptr_t GetKey(pthread_key_t Key) {
    return reinterpret_cast<uintptr_t>(pthread_getspecific(Key));
  }
  void SetKey(pthread_key_t Key, uintptr_t Value) {
    pthread_setspecific(Key, reinterpret_cast<void*>(Value));
  }

  std::atomic<bool> Installed {};
  // Written only by fexmac_install_fault_handlers (before the handlers can run) and for
  // SA_RESETHAND, as the kernel itself would reset the action.
  struct sigaction PreviousBusAction {};
  struct sigaction PreviousSegvAction {};

  // The synchronous fault signals. They stay unblocked inside the library's handler and
  // while waiting for the invalidation lock; every other signal is blocked in the
  // handler, so the only thing that can interrupt it on its thread is a fault it causes.
  constexpr int SynchronousSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS};

  // ---- Classification ----

  enum class FaultKind { NotDataAbort, Alignment, Access, Other };

  struct Classification {
    FaultKind Kind;
    bool Write;
    uint32_t StatusCode;
  };

  Classification ClassifyFault(const ucontext_t* Context) {
    const uint32_t ESR = Context->uc_mcontext->__es.__esr;
    const uint32_t ExceptionClass = ESR >> 26;
    // 0x24: data abort from a lower exception level (user space); 0x25: same level.
    constexpr uint32_t DataAbortLower = 0x24;
    constexpr uint32_t DataAbortSame = 0x25;
    if (ExceptionClass != DataAbortLower && ExceptionClass != DataAbortSame) {
      return {FaultKind::NotDataAbort, false, 0};
    }
    const uint32_t DFSC = ESR & 0x3F;
    const bool Write = (ESR >> 6) & 1;
    if (DFSC == 0x21) {
      return {FaultKind::Alignment, Write, DFSC};
    }
    if (DFSC >= 0x04 && DFSC <= 0x0F) {
      return {FaultKind::Access, Write, DFSC};
    }
    return {FaultKind::Other, Write, DFSC};
  }

  // Whether an ARM64 instruction writes memory: stores, store-pairs, store-exclusives
  // and store-releases, and the read-modify-write atomics (LSE and CAS). The syndrome's
  // WnR bit is not enough: an atomic on a PROT_NONE page reports the read.
  bool IsWritingInstruction(uint32_t Inst) {
    // Load/store exclusive and ordered, CAS and CASP: L (bit 22) clear is a store;
    // o1 (bit 21) set is CAS/CASP.
    if ((Inst & 0x3F000000) == 0x08000000) {
      return !(Inst & (1U << 22)) || (Inst & (1U << 21));
    }
    // LDAPR/STLUR (unscaled, release-consistent): opc 00 is the store.
    if ((Inst & 0x3F200C00) == 0x19000000) {
      return ((Inst >> 22) & 3) == 0;
    }
    // LSE atomic memory operations (LDADD, SWP, ...); LDAPR (o3=1, opc=100) only loads.
    if ((Inst & 0x3B200C00) == 0x38200000) {
      return ((Inst >> 10) & 0x3F) != 0x30;
    }
    // Load/store pair: L (bit 22).
    if ((Inst & 0x3A000000) == 0x28000000) {
      return !(Inst & (1U << 22));
    }
    // Load/store register (immediate, unscaled, register offset): opc bits 23:22.
    if ((Inst & 0x3A000000) == 0x38000000) {
      const uint32_t Opc = (Inst >> 22) & 3;
      const bool Vector = Inst & (1U << 26);
      return Opc == 0 || (Vector && Opc == 2);
    }
    // AdvSIMD load/store multiple and single structures: L (bit 22) clear is a store.
    if ((Inst & 0xBFBF0000) == 0x0C000000 || (Inst & 0xBFA00000) == 0x0C800000 || (Inst & 0xBF9F0000) == 0x0D000000 ||
        (Inst & 0xBF800000) == 0x0D800000) {
      return !(Inst & (1U << 22));
    }
    // DC ZVA writes zeros.
    if ((Inst & 0xFFFFFFE0) == 0xD50B7420) {
      return true;
    }
    return false;
  }

  bool IsWriteFault(const Classification& Kind, uint64_t PC) {
    const uint32_t Inst = *reinterpret_cast<const uint32_t*>(PC);
    // Cache maintenance other than DC ZVA (clflush, clflushopt, clwb: DC CIVAC, DC CVAC)
    // faults with the syndrome's write bit set; x86 checks those as reads (round 5, second
    // review, E6).
    if ((Inst & 0xFFF80000) == 0xD5080000 && (Inst & 0xFFFFFFE0) != 0xD50B7420) {
      return false;
    }
    return Kind.Write || IsWritingInstruction(Inst);
  }

  // Whether the host currently allows [Address, Address + Size) to be read, or written.
  // Asked in the fault handler before the core rewrites a misaligned atomic, because the
  // rewrite would fault inside the handler on memory the guest cannot access. User space
  // has no non-faulting probe instruction; the kernel's region query is the native way.
  bool HostAllows(uint64_t Address, uint64_t Size, bool Write) {
    uint64_t Cursor = Address;
    while (Cursor < Address + Size) {
      mach_vm_address_t RegionAddress = Cursor;
      mach_vm_size_t RegionSize = 0;
      vm_region_basic_info_data_64_t Info {};
      mach_msg_type_number_t Count = VM_REGION_BASIC_INFO_COUNT_64;
      mach_port_t Object = MACH_PORT_NULL;
      if (mach_vm_region(mach_task_self(), &RegionAddress, &RegionSize, VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&Info),
                         &Count, &Object) != KERN_SUCCESS ||
          RegionAddress > Cursor) {
        return false;
      }
      if (!(Info.protection & VM_PROT_READ) || (Write && !(Info.protection & VM_PROT_WRITE))) {
        return false;
      }
      Cursor = RegionAddress + RegionSize;
    }
    return true;
  }

  // ---- Leaving translated code (see the top of this file) ----

  // The static registers holding the raw PF and AF values (REG_PF, REG_AF in the core's
  // Arm64Emitter.h).
  constexpr unsigned PFRegister = 26;
  constexpr unsigned AFRegister = 27;

  void SpillGuestState(fexmac_thread* Current, ucontext_t* Context) {
    auto* Thread = Current->Thread;
    auto* Frame = Thread->CurrentFrame;
    auto* CTX = Thread->CTX;
    const auto& Config = Current->Context->Delegator->GetConfig();
    auto& State = Context->uc_mcontext->__ss;
    auto& Vector = Context->uc_mcontext->__ns;
    // x0 to x31, see the static_asserts in fexmac_handle_fault.
    const uint64_t* X = &State.__x[0];

    Frame->State.rip = CTX->RestoreRIPFromHostPC(Thread, State.__pc);
    // Registers the system call path has already written back are not in host registers.
    const uint32_t AlreadySpilled = Frame->InSyscallInfo & 0xFFFF;
    for (size_t i = 0; i < Config.SRAGPRCount; ++i) {
      const uint8_t Register = Config.SRAGPRMapping[i];
      if (!(AlreadySpilled & (1U << Register))) {
        Frame->State.gregs[i] = X[Register];
      }
    }
    // The static vector registers hold the low 128 bits (Apple silicon has no SVE, so
    // the translator keeps the upper AVX halves in the frame already).
    for (size_t i = 0; i < Config.SRAFPRCount; ++i) {
      memcpy(&Frame->State.xmm.sse.data[i][0], &Vector.__v[Config.SRAFPRMapping[i]], sizeof(__uint128_t));
    }
    constexpr unsigned CallRetStackRegister = 25;
    Frame->State.callret_sp = X[CallRetStackRegister];
    // NZCV from PSTATE and PF/AF from their registers, written back in the frame's form.
    // An instruction that changes them (or rsp) before its last access that can fault
    // saved them first (the undo record, CPUState::UndoMask): use the saved values, the
    // state before the instruction.
    const uint32_t Undo = Frame->State.UndoMask;
    uint64_t Registers[32];
    memcpy(Registers, X, sizeof(Registers));
    uint64_t PSTATE = State.__cpsr;
    if (Undo & FEXCore::Core::CPUState::UNDO_FLAGS) {
      PSTATE = Frame->State.UndoNZCV;
    }
    if (Undo & FEXCore::Core::CPUState::UNDO_PFAF) {
      Registers[PFRegister] = Frame->State.UndoPF;
      Registers[AFRegister] = Frame->State.UndoAF;
    }
    const uint32_t EFLAGS = CTX->ReconstructCompactedEFLAGS(Thread, true, Registers, PSTATE);
    CTX->SetFlagsFromCompactedEFLAGS(Thread, EFLAGS);
    if (Undo & FEXCore::Core::CPUState::UNDO_RSP) {
      Frame->State.gregs[FEXCore::X86State::REG_RSP] = Frame->State.UndoRSP;
    }
    if (Undo & FEXCore::Core::CPUState::UNDO_RBP) {
      Frame->State.gregs[FEXCore::X86State::REG_RBP] = Frame->State.UndoRBP;
    }
    Frame->State.UndoMask = 0;
    Frame->InSyscallInfo = 0;
  }

  void ClearTranslatorFPCR(ucontext_t* Context) {
    // FPCR.NEP, AH and FIZ: set by the translator, wrong for host code.
    Context->uc_mcontext->__ns.__fpcr &= ~0x7U;
  }

  // Makes the signal return into the dispatcher's stop handler, which returns from
  // ExecuteThread to fexmac_thread_run. The guest state must be in the frame.
  void LeaveDispatcherFromHandler(fexmac_thread* Current, ucontext_t* Context, const fexmac_stop& Stop) {
    auto* Frame = Current->Thread->CurrentFrame;
    Current->PendingStop = Stop;
    Current->PendingStop.struct_size = sizeof(fexmac_stop);
    auto& State = Context->uc_mcontext->__ss;
    State.__sp = Frame->ReturningStackLocation;
    State.__pc = Current->Context->Delegator->GetConfig().ThreadStopHandlerAddress;
    ClearTranslatorFPCR(Context);
  }

  // Makes the signal return into CodeWriteTrampoline (below), on the dispatcher's stack.
  void ResolveCodeWriteAfterHandler(fexmac_thread* Current, ucontext_t* Context, uint64_t Address) {
    auto& State = Context->uc_mcontext->__ss;
    State.__sp = Current->Thread->CurrentFrame->ReturningStackLocation;
    State.__x[0] = reinterpret_cast<uint64_t>(Current);
    State.__x[1] = Address;
    State.__lr = 0;
    State.__pc = reinterpret_cast<uint64_t>(&CodeWriteTrampoline);
    ClearTranslatorFPCR(Context);
  }

  // A fault of this thread goes to the EMBEDDER's handler (an access its limit refused:
  // LeftToEmbedder said so and set si_addr). The thread is put at a SAFE POINT first (fifth
  // pass; the fourth review's deadlock): the guest state is written back at the faulting
  // instruction (the state reported for a fault there, exact and restartable, as for a
  // fault that is run again: RunAgain), the mark InEmbedderFault is set, and the signal
  // context is made to return into EmbedderFaultTrampoline, which clears the mark, catches
  // up with announced changes and re-enters the dispatcher at that guest instruction. So for
  // as long as the embedder's handler runs (it may block on the embedder's own locks for any
  // time) the thread is outside translated code, like a thread in its system call callback,
  // and nothing in the library waits for it. The embedder must not change the context; the
  // faulting host instruction and its kind are kept for fexmac_fault_access.
  void DeliverToEmbedder(fexmac_thread* Current, const Classification& Kind, ucontext_t* Context) {
    auto& State = Context->uc_mcontext->__ss;
#ifdef FEXMAC_TESTING
    // The deliberately wrong builds: 1, the context untouched and the thread counted as
    // inside translated code (as before the fifth pass); 2, not waited for although it
    // returns into the middle of its block.
    if (const int Broken = TestNoSafePointForEmbedder.load()) {
      if (Broken == 2) {
        Current->InEmbedderFault.store(1, std::memory_order_seq_cst);
      }
      return;
    }
#endif
    Current->EmbedderFaultPC = State.__pc;
    Current->EmbedderFaultWrite = IsWriteFault(Kind, State.__pc);
    SpillGuestState(Current, Context);
    State.__sp = Current->Thread->CurrentFrame->ReturningStackLocation;
    State.__x[0] = reinterpret_cast<uint64_t>(Current);
    State.__lr = 0;
    State.__pc = reinterpret_cast<uint64_t>(&EmbedderFaultTrampoline);
    ClearTranslatorFPCR(Context);
    Current->InEmbedderFault.store(1, std::memory_order_seq_cst);
    // An ordering switch that counted this thread before it saw the mark is answered here:
    // the thread runs no more code made without ordering (Library.cpp, ordering deferred).
    if (AcknowledgeOrdering(Current)) {
      Current->Context->OrderingAcksAtResync.fetch_add(1, std::memory_order_relaxed);
    }
  }

  // ---- The core's faults ----

  // Whether PC is in translated code or the dispatcher of this thread's context.
  bool IsTranslatedOrDispatcher(fexmac_thread* Current, uint64_t PC) {
    const auto& Config = Current->Context->Delegator->GetConfig();
    return Current->Thread->CTX->IsAddressInCodeBuffer(Current->Thread, PC) || (PC >= Config.DispatcherBegin && PC < Config.DispatcherEnd);
  }

  // The translator writes each block into a per-thread scratch buffer followed by an
  // inaccessible page. Running into it means the buffer was too small: resume the thread
  // at the translator's restart point, which retries with a larger buffer. On macOS the
  // inaccessible page is one whole host page and JITGuardPage is exactly where it starts.
  //
  // Only a translation that is running may be restarted: guest addresses are host
  // addresses, so a guest load from that page, or a bug in the embedder's system call
  // callback touching it, lands in the same range and must not jump to a restart point.
  // On macOS the core arms JITGuardPage when it starts emitting a block and disarms it
  // when the block is emitted (Arm64JITCore::EmitJITCode), so a non-zero value means the
  // translator is writing on this thread right now; neither guest code nor a callback runs
  // on the thread then. The library disarms it too before restarting; the core arms it
  // again for the retry.
  bool HandleScratchBufferOverflow(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context) {
    auto* Thread = Current->Thread;
    if (!Thread->JITGuardPage || Kind.Kind != FaultKind::Access) {
      return false;
    }
    const uintptr_t HostPage = FEXCore::Utils::FEX_HOST_PAGE_SIZE;
    const uintptr_t GuardBegin = Thread->JITGuardPage;
    const uintptr_t GuardEnd = GuardBegin + HostPage;
    const auto Address = reinterpret_cast<uintptr_t>(Info->si_addr);
    if (Address < GuardBegin || Address >= GuardEnd) {
      return false;
    }
    auto& State = Context->uc_mcontext->__ss;
    Thread->JITGuardPage = 0;
    FEXCore::UncheckedLongJump::ManuallyLoadJumpBuf(Thread->RestartJump, Thread->JITGuardOverflowArgument, &State.__x[0],
                                                    &Context->uc_mcontext->__ns.__v[0], &State.__pc);
    return true;
  }

  // The call/return stack overflowed (many calls without returns) or underflowed (more
  // returns than calls) into one of its guard pages. The stack only predicts returns,
  // so losing its contents is harmless: reset its pointer to the starting position and
  // retry the instruction, as FEX's Linux front end does. The pointer lives in x25
  // (REG_CALLRET_SP in FEXCore's Arm64Emitter.h) while translated code runs.
  //
  // Claimed only for the call/return stack's own push or pop: the faulting instruction
  // is in translated code or the dispatcher, is a load/store pair whose base register is
  // x25, and the fault address is within the 16 bytes it moves. A guest access to the
  // guard page (a wild pointer, a memory scan) or a host bug reading it is not this, and
  // resetting x25 then would corrupt a host register and retry the access forever.
  bool HandleCallRetStackGuard(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context) {
    if (Kind.Kind != FaultKind::Access || !Current->CallRetAllocation) {
      return false;
    }
    const auto Address = reinterpret_cast<uintptr_t>(Info->si_addr);
    const auto Begin = reinterpret_cast<uintptr_t>(Current->CallRetAllocation);
    if (Address < Begin || Address >= Begin + Current->CallRetAllocationSize) {
      return false;
    }
    auto& State = Context->uc_mcontext->__ss;
    if (!IsTranslatedOrDispatcher(Current, State.__pc)) {
      return false;
    }
    constexpr unsigned CallRetStackRegister = 25;
    // Load/store pair, any indexing mode: bits 29:27 are 101 (bit 26 selects SIMD).
    const uint32_t Instruction = *reinterpret_cast<const uint32_t*>(State.__pc);
    const bool IsPair = (Instruction & 0x3A000000) == 0x28000000;
    const unsigned BaseRegister = (Instruction >> 5) & 0x1F;
    const uint64_t Pointer = State.__x[CallRetStackRegister];
    if (!IsPair || BaseRegister != CallRetStackRegister || Address + 16 < Pointer || Address >= Pointer + 16) {
      return false;
    }
    State.__x[CallRetStackRegister] = Current->CallRetDefault;
    return true;
  }

  // The address a misaligned atomic is being rewritten for, per thread, so that a fault
  // on it inside the rewrite (the target page is also protected) is reported as the
  // guest memory fault it is rather than as a bug in the handler (EmulatingKey).

  // ARM64 atomic instructions raise an alignment fault on an address that is not a
  // multiple of the operand size where the access crosses 16 bytes; x86 allows it. The
  // core rewrites the instruction sequence and execution resumes after it.
#ifdef FEXMAC_TESTING
  // Called in HandleMisalignedAtomic with the core's handling about to start (package E's
  // test of the signal blocking), after the asynchronous signals are blocked.
  std::atomic<void (*)()> TestMisalignedHook {};
  std::atomic<void (*)()> TestMisalignedEarlyHook {};
#endif

  bool LeftToEmbedder(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context);

  // THE ONE PLACE that decides what a fault is whose access the guest's registration allows
  // and the host refused, before it may be REPORTED as the guest's (fifth pass; the reviews'
  // D0, F6 and R4-2 were this decision made from looks at different moments, in the ordinary
  // path and again in the misaligned-atomic path). Every way such a refusal can be someone
  // else's doing is asked here, in an order that a change in flight cannot slip through:
  //  1. the embedder's limit refuses it now: the embedder's;
  //  2. every protection change that began before now is waited for (it holds no lock of
  //     ours; this thread holds none);
  //  3. the page's protection was applied since the handler first looked (PageGenAtEntry,
  //     read before any other look): whatever refused the access may be gone, or new: the
  //     instruction runs again and is classified afresh;
  //  4. the library write-protects the page for code now, and the access writes: a code
  //     write (the protection was put on, by another thread's translation, after the
  //     handler's first look found none);
  //  5. otherwise nothing of the library's or the embedder's explains it: reported.
  // A change that begins after step 2 and lands before the caller's last question to the
  // host set its mark before its mprotect, and the caller asked the host before coming here,
  // so steps 1 and 4 see it, or its mprotect had not landed and it refused nothing.
  enum class Refusal { Embedder, RunAgain, CodeWrite, Report };
  Refusal ClassifyRefusal(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context, uint64_t Address, bool Write,
                          uint32_t PageGenAtEntry) {
    auto& Memory = Current->Context->Memory;
    if (LeftToEmbedder(Current, Kind, Info, Context)) {
      return Refusal::Embedder;
    }
    Memory.WaitForChangesBefore();
#ifdef FEXMAC_TESTING
    // The deliberately wrong builds: 2, neither step 3 nor step 4; 1, no step 4.
    if (TestNoCodeWriteRecheck.load() == 2) {
      return Refusal::Report;
    }
#endif
    if ((Memory.PageGeneration(Address) | 1U) != (PageGenAtEntry | 1U)) {
      return Refusal::RunAgain;
    }
#ifdef FEXMAC_TESTING
    if (TestNoCodeWriteRecheck.load()) {
      return Refusal::Report;
    }
#endif
    if (Write && Current->Context->WriteProtectCode && Memory.Tracking() && Memory.CodeProtected(Address)) {
      return Refusal::CodeWrite;
    }
    return Refusal::Report;
  }

  void DeliverToEmbedder(fexmac_thread* Current, const Classification& Kind, ucontext_t* Context);
  void ResolveCodeWriteAfterHandler(fexmac_thread* Current, ucontext_t* Context, uint64_t Address);
  void SpillGuestState(fexmac_thread* Current, ucontext_t* Context);
  bool HandleMisalignedAtomic(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context) {
    auto* Thread = Current->Thread;
    auto& State = Context->uc_mcontext->__ss;
    const uint64_t PC = State.__pc;
    if (Kind.Kind != FaultKind::Alignment || !Thread->CTX->IsAddressInCodeBuffer(Thread, PC)) {
      return false;
    }
    // ARM64 checks alignment before permissions, so the memory may not allow the access
    // at all. The core's rewrite (for a locked operation, an emulation under the core's
    // process-wide split-lock lock) must never fault on it: a fault there is inside this
    // handler, with the lock held and one half possibly written, and cannot be left. So
    // the access is checked first and a guest fault is reported from this, the outer,
    // context, with nothing written. The check is only valid if no protection is reduced
    // between it and the emulation: the library's own changes (write protection of
    // translated code, fexmac_memory_*) wait for emulations in progress and make new ones
    // retry (GuestMemory::Emulations); a raw mprotect or munmap of the page by the
    // embedder at that moment is outside the contract, and the nested fault then ends the
    // process (it never hangs; see fexmac_handle_fault). The access is at most 16 bytes
    // from the fault address.
    const auto Address = reinterpret_cast<uint64_t>(Info->si_addr);
    const bool Write = IsWriteFault(Kind, PC);
    auto* Embedding = Current->Context;
    auto& Memory = Embedding->Memory;
    // Before any other look (ClassifyRefusal): the access is at most 16 bytes, so at most
    // these two host pages.
    const uint32_t PageGenAtEntry[2] = {Memory.PageGeneration(Address), Memory.PageGeneration(Address + 15)};
    const auto GenAtEntry = [&](uint64_t Byte) {
      return PageGenAtEntry[(Byte & ~(GuestMemory::HostPage - 1)) == (Address & ~(GuestMemory::HostPage - 1)) ? 0 : 1];
    };
    // Asynchronous signals blocked from before the access check until the emulation is
    // done (also when the host owns the signals and installed its handler with a narrower
    // mask): a handler that interrupted the check could otherwise narrow this very page
    // with fexmac_memory_limit, which cannot wait for this thread's emulation (it
    // interrupted it), and the emulation would fault inside this handler (review of 1b,
    // D9). Nor may such a handler leave with siglongjmp or suspend the thread while the
    // emulation holds the core's locks and the thread's JIT write mode.
    // pthread_sigmask is async-signal-safe.
    struct SignalsBlocked {
      sigset_t Old;
      SignalsBlocked() {
        sigset_t Block;
        sigfillset(&Block);
        for (int Synchronous : SynchronousSignals) {
          sigdelset(&Block, Synchronous);
        }
        pthread_sigmask(SIG_BLOCK, &Block, &Old);
      }
      ~SignalsBlocked() {
        pthread_sigmask(SIG_SETMASK, &Old, nullptr);
      }
    } Blocked;
    Memory.Emulations.fetch_add(1, std::memory_order_seq_cst);
    struct EmulationGuard {
      GuestMemory& Memory;
      bool Held = true;
      void Release() {
        if (Held) {
          Memory.Emulations.fetch_sub(1, std::memory_order_seq_cst);
          Held = false;
        }
      }
      ~EmulationGuard() {
        Release();
      }
    } Guard {Memory};
    if (Memory.ProtectionChanges.load(std::memory_order_seq_cst) != 0) {
      // A protection change is about to be applied: run the instruction again, which
      // faults again once it is done.
      return true;
    }
    if (Write && Embedding->WriteProtectCode && Memory.Tracking()) {
      for (uint64_t Byte : {Address, Address + 15}) {
        const uint8_t Page = Memory.Page(Byte);
        if ((Page & GuestMemory::Mapped) && (Page & FEXMAC_PROT_WRITE) && Memory.CodeProtected(Byte)) {
          // Translated code on the page: resolve that first; the atomic then runs again
          // as a single instruction and is rewritten on writable memory.
          SpillGuestState(Current, Context);
          ResolveCodeWriteAfterHandler(Current, Context, Byte);
          return true;
        }
      }
    }
#ifdef FEXMAC_TESTING
    // After the code-protection look, before the host is asked (round 5, fourth review).
    if (auto Hook = TestMisalignedEarlyHook.load()) {
      Hook();
    }
#endif
    // The bytes the access touches. A single access: the size is in bits 31:30. CASP and
    // LDXP/STXP: two registers of 4 << bit 30 bytes each (CASP has bit 31 clear: the final
    // review of round 4 found cmpxchg8b checked as 2 bytes and cmpxchg16b as 4, so a
    // failing one across into a read-only page did not fault and a succeeding one ended
    // the process). LDP/STP: opc in bits 31:30, general registers 4 or 8 bytes each (opc
    // 0 or 1, 2), SIMD registers 4 << opc.
    const uint32_t Instruction = *reinterpret_cast<const uint32_t*>(PC);
    uint64_t Size = 1ULL << (Instruction >> 30);
    if ((Instruction & 0x3F200000) == 0x08200000) {
      Size = 2 * (4ULL << ((Instruction >> 30) & 1));
    } else if ((Instruction & 0x3A000000) == 0x28000000) {
      const uint32_t Opc = Instruction >> 30;
      const bool SIMD = (Instruction >> 26) & 1;
      Size = 2 * (SIMD ? (4ULL << Opc) : (Opc == 2 ? 8 : 4));
    }
    // cmpxchg16b (CASPAL of two 64-bit registers) needs its operand 16-byte aligned: x86
    // raises #GP(0) otherwise, whatever the memory (final review of round 4, F2: the core
    // ended the process with "Unhandled JIT SIGBUS CASPAL"). The guest state is the state
    // before the instruction, as for any fault at it.
    if ((Instruction & 0xFFA07C00u) == 0x48207C00u) {
      const uint32_t BaseRegister = (Instruction >> 5) & 31;
      const uint64_t Base = BaseRegister == 31 ? State.__sp : State.__x[BaseRegister];
      if (Base & 15) {
        SpillGuestState(Current, Context);
        fexmac_stop Stop {};
        Stop.instruction_address = Thread->CurrentFrame->State.rip;
        Stop.reason = FEXMAC_STOP_GUEST_FAULT;
        Stop.signal = SIGSEGV;
        Stop.si_code = 0x80; // SI_KERNEL, as Linux reports #GP
        Stop.trap_number = FEXCore::X86State::X86_TRAPNO_GP;
        Stop.error_code = 0;
        Stop.fault_address = 0;
        Stop.access = 0;
        LeaveDispatcherFromHandler(Current, Context, Stop);
        return true;
      }
    }
    if (!HostAllows(Address, Size, Write)) {
      for (uint64_t Byte : {Address, (Address + Size - 1) & ~(GuestMemory::GuestPage - 1)}) {
        if (Byte < Address) {
          continue;
        }
        if (!HostAllows(Byte, 1, Write)) {
          // An access the guest's registration allows is not reported while the refusal may
          // be the embedder's limit (handed on) or a protection change in progress (round
          // 5, third review of 1b, F6: a lift whose bits were cleared before its mprotect).
          // The emulation count is dropped first: a change waits for emulations.
          const uint8_t Info8 = Memory.Page(Byte);
          const bool GuestAllowsByte =
            !Memory.Tracking() || ((Info8 & GuestMemory::Mapped) && (Write ? (Info8 & FEXMAC_PROT_WRITE) : (Info8 & GuestMemory::ProtMask)));
          if (GuestAllowsByte) {
            Guard.Release();
            switch (ClassifyRefusal(Current, Kind, Info, Context, Byte, Write, GenAtEntry(Byte))) {
            case Refusal::Embedder:
              DeliverToEmbedder(Current, Kind, Context);
              return false;
            case Refusal::RunAgain: return true;
            case Refusal::CodeWrite:
              SpillGuestState(Current, Context);
              ResolveCodeWriteAfterHandler(Current, Context, Byte);
              return true;
            case Refusal::Report: break;
            }
            if (HostAllows(Byte, 1, Write)) {
              return true;
            }
          }
          SpillGuestState(Current, Context);
          fexmac_stop Stop {};
          Stop.instruction_address = Thread->CurrentFrame->State.rip;
          // Without registered memory: present (a protection fault) if the page is readable.
          DescribePageFault(Embedding, &Stop, Byte, Write ? FEXMAC_ACCESS_WRITE : FEXMAC_ACCESS_READ, SIGBUS, Write && HostAllows(Byte, 1, false));
          LeaveDispatcherFromHandler(Current, Context, Stop);
          return true;
        }
      }
    }
#ifdef FEXMAC_TESTING
    if (void* Page = TestProtectBeforeEmulation.load()) {
      ::mprotect(Page, FEXCore::Utils::FEX_HOST_PAGE_SIZE, PROT_NONE);
    }
    if (auto Hook = TestMisalignedHook.load()) {
      Hook();
    }
#endif
    SetKey(EmulatingKey, reinterpret_cast<uintptr_t>(Info->si_addr));
    const auto Result = FEXCore::ArchHelpers::Arm64::HandleUnalignedAccess(
      Thread, FEXCore::ArchHelpers::Arm64::UnalignedHandlerType::HalfBarrier, PC, &State.__x[0]);
    SetKey(EmulatingKey, 0);
    if (!Result.has_value()) {
      return false;
    }
    State.__pc = PC + *Result;
    return true;
  }

  // Makes the interrupt fault page writable again, then checks for a request that arrived
  // in between (its store and mprotect may both have come before the unprotect) and makes
  // the page read-only again if so, so that no request is left with a writable page.
  void UnprotectInterruptPageUnlessRequested(fexmac_thread* Current) {
    ProtectInterruptPage(Current, false);
    if (Current->StopRequested.load() || Current->ResyncRequested.load()) {
      ProtectInterruptPage(Current, true);
    }
  }

  // Another thread asked this one to stop (fexmac_thread_request_stop) and made its
  // interrupt fault page read-only; this thread has just written to it. Translated code
  // writes it only at block entries and loop back-edges, where the guest state is at an
  // instruction boundary (or part-way through a rep loop, resumable), so the thread
  // leaves the dispatcher there. The dispatcher writes it after its own calls, and the
  // core's C++ code at the end of every signal-deferring section (a lock guard); there
  // the store is stepped over (it has no other effect: nothing reads the page) and the
  // page stays read-only, so the next block entry stops the thread.
  bool HandleInterruptPage(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context) {
    const auto Address = reinterpret_cast<uint64_t>(Info->si_addr);
    const auto Page = reinterpret_cast<uint64_t>(InterruptPage(Current));
    if (Kind.Kind != FaultKind::Access || Address < Page || Address >= Page + FEXCore::Utils::FEX_HOST_PAGE_SIZE) {
      return false;
    }
    auto& State = Context->uc_mcontext->__ss;
    const bool StopWanted = Current->StopRequested.load() != 0;
    if (!StopWanted && Current->ResyncRequested.load() == 0) {
      // Stale: the request was answered between its store and its mprotect.
      UnprotectInterruptPageUnlessRequested(Current);
      return true;
    }
    if (!Current->Thread->CTX->IsAddressInCodeBuffer(Current->Thread, State.__pc)) {
      State.__pc += 4;
      return true;
    }
    if (!StopWanted) {
      // Code was discarded by another thread: re-enter the dispatcher at this guest
      // instruction (the fill-state entry, not single-stepping), which looks it up anew.
      Current->ResyncRequested.store(0);
      UnprotectInterruptPageUnlessRequested(Current);
      // Checked after the request is consumed: the ordering switch marks before it asks.
      // The thread looks its code up anew from here (Library.cpp, ordering deferred).
      if (AcknowledgeOrdering(Current)) {
        Current->Context->OrderingAcksAtResync.fetch_add(1, std::memory_order_relaxed);
      }
      SpillGuestState(Current, Context);
      State.__sp = Current->Thread->CurrentFrame->ReturningStackLocation;
      if (ChangesPending(Current)) {
        // The embedder announced changed memory (fexmac_memory_changed): this block entry
        // or back-edge is the thread's safe point. The discarding takes locks, so it is
        // done after the signal returns, in ordinary context, before any lookup.
        State.__x[0] = reinterpret_cast<uint64_t>(Current);
        State.__lr = 0;
        State.__pc = reinterpret_cast<uint64_t>(&ChangesTrampoline);
        ClearTranslatorFPCR(Context);
        return true;
      }
      State.__x[1] = 0;
      State.__x[28] = reinterpret_cast<uint64_t>(Current->Thread->CurrentFrame);
      State.__pc = Current->Context->Delegator->GetConfig().AbsoluteLoopTopAddressFillSRA;
      return true;
    }
    Current->ResyncRequested.store(0);
    // Consume first, then make the page writable: a request made in between is not lost
    // (it leaves the flag set, so the next run answers it at once).
    Current->StopRequested.store(0);
    UnprotectInterruptPageUnlessRequested(Current);
    SpillGuestState(Current, Context);
    fexmac_stop Stop {};
    Stop.reason = FEXMAC_STOP_REQUESTED;
    Stop.instruction_address = Current->Thread->CurrentFrame->State.rip;
    LeaveDispatcherFromHandler(Current, Context, Stop);
    return true;
  }

  // Whether a fault on an access the guest may make is stale, and so runs again rather
  // than being reported (round 5, reviews of 1b: D0, D3, E2). Classified, not budgeted, and
  // from the faulting page's own history, not from unrelated activity:
  //  - every protection change that began before the handler looked is waited for
  //    (GuestMemory::WaitForChangesBefore; this thread holds nothing, a signal handler may
  //    interrupt it; changes that begin later are not waited for);
  //  - then, if the host allows the access now, it runs again, once per change of the
  //    page's protection (GuestMemory::PageGeneration, raised by every Apply of it): the
  //    same instruction faulting on the same address with the page unchanged is a fault the
  //    host can never satisfy (a read past the end of a mapped file, a hardware error) or
  //    the embedder's own protection, and is reported. An announced change (it may stand
  //    for a remap) allows two more runs, not more: announcements elsewhere cannot hold it;
  //  - otherwise the host refuses it: reported (or the embedder's, see LeftToEmbedder).
  template<typename F>
  bool RunAgainIfStale(fexmac_thread* Current, uint64_t PC, uint64_t FaultAddress, F&& HostAllowsNow) {
    auto& Memory = Current->Context->Memory;
    Memory.WaitForChangesBefore();
    const uint32_t PageGen = Memory.PageGeneration(FaultAddress) & ~1U;
    const uint64_t Announced = Memory.AnnounceGeneration.load(std::memory_order_seq_cst);
    if (!HostAllowsNow()) {
      Current->StalePC = 0;
      return false;
    }
    const bool Same = Current->StalePC == PC && Current->StaleAddress == FaultAddress;
    if (Same && Current->StalePageGeneration == PageGen &&
        (Current->StaleAnnounceGeneration == Announced || Current->StaleAnnounceRuns >= 2)) {
      Current->StalePC = 0;
      return false;
    }
    Current->StaleAnnounceRuns = Same && Current->StalePageGeneration == PageGen ? Current->StaleAnnounceRuns + 1 : 0;
    Current->StalePC = PC;
    Current->StaleAddress = FaultAddress;
    Current->StalePageGeneration = PageGen;
    Current->StaleAnnounceGeneration = Announced;
    return true;
  }

  // Runs the faulting guest instruction again through the dispatcher instead of returning
  // to the host instruction, when the thread has a request to answer (a stop, a resync,
  // an announced change): the lookup's block entry is a safe point, so repeated runs of a
  // stale fault never hold a request back (round 5, second review, E2). The state is the
  // one reported for a fault at the instruction.
  bool RunAgain(fexmac_thread* Current, ucontext_t* Context) {
    if (Current->StopRequested.load() == 0 && Current->ResyncRequested.load() == 0 && !ChangesPending(Current)) {
      return true;
    }
    auto& State = Context->uc_mcontext->__ss;
    SpillGuestState(Current, Context);
    State.__sp = Current->Thread->CurrentFrame->ReturningStackLocation;
    State.__x[1] = 0;
    State.__x[28] = reinterpret_cast<uint64_t>(Current->Thread->CurrentFrame);
    State.__pc = Current->Context->Delegator->GetConfig().AbsoluteLoopTopAddressFillSRA;
    return true;
  }

  // A guest store to a page the library write-protected because code on it was
  // translated (Memory.cpp). Only from translated code: a host write (the embedder) is
  // not the guest's and is passed on; fexmac_memory_write_begin is the way for that.
  bool HandleCodeWrite(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context) {
    auto* Embedding = Current->Context;
    if (Kind.Kind != FaultKind::Access || !Embedding->WriteProtectCode || !Embedding->Memory.Tracking()) {
      return false;
    }
    const auto Address = reinterpret_cast<uint64_t>(Info->si_addr);
    const uint8_t Page = Embedding->Memory.Page(Address);
    const uint64_t PC = Context->uc_mcontext->__ss.__pc;
    if (!(Page & GuestMemory::Mapped) || !(Page & FEXMAC_PROT_WRITE) || !Current->Thread->CTX->IsAddressInCodeBuffer(Current->Thread, PC) ||
        !IsWriteFault(Kind, PC)) {
      return false;
    }
    if (!Embedding->Memory.CodeProtected(Address)) {
#ifdef FEXMAC_TESTING
      if (auto Hook = TestNotCodeProtectedHook.load()) {
        Hook(Info->si_addr);
      }
#endif
      // Another thread gave the page its write access back after this store faulted:
      // run it again. If the host still refuses the write, or the same store faults again
      // with nothing changed since, it is not ours (RunAgainIfStale).
      return RunAgainIfStale(Current, PC, Address, [&] { return HostAllows(Address, 1, true); });
    }
    SpillGuestState(Current, Context);
    ResolveCodeWriteAfterHandler(Current, Context, Address);
    return true;
  }

  // The address x86 reports (CR2) for a fault in rep movs/stos. The in-place loops move
  // 32-byte chunks; the host reports some address of the faulting chunk (for a backward
  // chunk its lowest byte), x86 the first inaccessible byte of the element at rdi (store)
  // or at rsi plus the segment base (load), whose registers are exact here. Anything
  // that is not such an instruction, or a host address too far from that element, is
  // left as the host gave it.
  uint64_t RepStringFaultAddress(const FEXCore::Core::CPUState& State, uint64_t HostAddress, bool Write) {
    // The guest's code bytes, read here in a signal handler: the host may have made them
    // inaccessible since they were translated (2.4). The kernel copies them (no fault, and
    // no gap between a check and the read); bytes it cannot read end the scan.
    uint8_t Bytes[15] {};
    size_t Readable = 0;
    const auto Read = [&](uint64_t At, size_t Size) {
      mach_vm_size_t Got = 0;
      return mach_vm_read_overwrite(mach_task_self(), At, Size, reinterpret_cast<mach_vm_address_t>(&Bytes[At - State.rip]), &Got) == KERN_SUCCESS &&
             Got == Size;
    };
    // At most two calls: the bytes on rip's 4K page, then those on the next.
    const size_t First = std::min<size_t>(sizeof(Bytes), 0x1000 - (State.rip & 0xFFF));
    if (Read(State.rip, First)) {
      Readable = First;
      if (First < sizeof(Bytes) && Read(State.rip + First, sizeof(Bytes) - First)) {
        Readable = sizeof(Bytes);
      }
    }
    if (Readable == 0) {
      return HostAddress;
    }
    bool Rep = false;
    uint64_t SegmentBase = 0;
    size_t i = 0;
    for (; i < Readable; ++i) {
      const uint8_t B = Bytes[i];
      if (B == 0xF2 || B == 0xF3) {
        Rep = true;
      } else if (B == 0x64) {
        SegmentBase = State.fs_cached;
      } else if (B == 0x65) {
        SegmentBase = State.gs_cached;
      } else if (B == 0x26 || B == 0x2E || B == 0x36 || B == 0x3E || B == 0x66 || B == 0x67 || B == 0xF0 || (B & 0xF0) == 0x40) {
      } else {
        break;
      }
    }
    const uint8_t Opcode = i < Readable ? Bytes[i] : 0;
    if (!Rep || (Opcode != 0xA4 && Opcode != 0xA5 && Opcode != 0xAA && Opcode != 0xAB) || (!Write && (Opcode & 0xFE) == 0xAA)) {
      return HostAddress;
    }
    const uint64_t Element = Write ? State.gregs[FEXCore::X86State::REG_RDI] : State.gregs[FEXCore::X86State::REG_RSI] + SegmentBase;
    if (HostAddress + 64 < Element || HostAddress > Element + 64) {
      return HostAddress;
    }
    const uint64_t PageStart = HostAddress & ~uint64_t {0xFFF};
    return Element > PageStart ? Element : PageStart;
  }

  // Whether a read in translated code is the byte check of a block that checks its guest
  // bytes (self-modifying code: the check loads the instruction's own bytes before it
  // runs): a read of the current guest instruction's bytes. x86 fetches an instruction
  // before any data access of it, so a fault there is an instruction fetch fault at that
  // instruction (round 5, second review, E4), whoever made the bytes inaccessible. Rip
  // receives the guest instruction's address.
  bool IsCodeCheckRead(fexmac_thread* Current, bool Write, uint64_t PC, uint64_t FaultAddress, uint64_t* Rip) {
    if (Write) {
      return false;
    }
    // Recognised by the HOST instruction, never by the data address (round 5, third review
    // of 1b, F2: a guest data read of the bytes after its instruction is the guest's): the
    // check (JIT/BranchOps.cpp, ValidateCode) loads with post-index from TMP2 (x1) into
    // TMP3 (x2) and folds the value into a CRC32 at once (crc32x/w/h/b ..., x2). Translated
    // guest code does not emit that pair (a guest crc32 reads its operand through the
    // ordinary load paths).
    const auto* Code = reinterpret_cast<const uint32_t*>(PC);
    const uint32_t Load = Code[0];
    const uint32_t Next = Code[1];
    const bool PostIndexLoad = (Load & 0x3FE00C00) == 0x38400400 && (Load & 31) == 2 && ((Load >> 5) & 31) == 1;
    const bool Crc = (Next & 0x7FE0F000) == 0x1AC04000 && ((Next >> 16) & 31) == 2;
    if (!PostIndexLoad || !Crc) {
      return false;
    }
    *Rip = Current->Thread->CTX->RestoreRIPFromHostPC(Current->Thread, PC);
    (void)FaultAddress;
    return true;
  }

  uint64_t AccessSize(uint32_t Inst);
  bool LeftToEmbedder(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context);

  // Any other memory access fault in translated code is the guest's own page fault.
  bool HandleGuestMemoryFault(fexmac_thread* Current, int Signal, const Classification& Kind, siginfo_t* Info, ucontext_t* Context) {
    const uint64_t PC = Context->uc_mcontext->__ss.__pc;
    if (Kind.Kind != FaultKind::Access || !Current->Thread->CTX->IsAddressInCodeBuffer(Current->Thread, PC)) {
      return false;
    }
    const bool Write = IsWriteFault(Kind, PC);
    const auto& Memory = Current->Context->Memory;
    const auto FaultAddress = reinterpret_cast<uint64_t>(Info->si_addr);
    const uint8_t Page = Memory.Page(FaultAddress);
    const bool GuestAllows = !Memory.Tracking() || ((Page & GuestMemory::Mapped) && (Write ? (Page & FEXMAC_PROT_WRITE) : (Page & GuestMemory::ProtMask)));
    const uint32_t PageGen = Memory.PageGeneration(FaultAddress) & ~1U;
    // An access the guest's registration allows, refused by the host: a protection being
    // changed (the library's own, or the embedder's limit from another thread) may have
    // refused it, and then it is not the guest's fault. One the registration forbids is the
    // guest's fault whatever the host does, and is reported at once.
    if (GuestAllows && RunAgainIfStale(Current, PC, FaultAddress, [&] {
          return Memory.Tracking() && HostAllows(FaultAddress, AccessSize(*reinterpret_cast<const uint32_t*>(PC)), Write);
        })) {
      return RunAgain(Current, Context);
    }
#ifdef FEXMAC_TESTING
    // After the classification found the fault not stale, before the final checks.
    if (auto Hook = TestClassifyHook.load()) {
      Hook(Info->si_addr);
    }
#endif
    // A byte check's read of the guest instruction's own bytes: an instruction fetch fault
    // at the instruction, flagged as refused by the host (a no-read limit or the embedder's
    // own protection), with the guest state before it.
    uint64_t Rip;
    if (IsCodeCheckRead(Current, Write, PC, FaultAddress, &Rip)) {
      SpillGuestState(Current, Context);
      fexmac_stop Stop {};
      Stop.instruction_address = Current->Thread->CurrentFrame->State.rip;
      // x86's address: the first byte of the instruction in the page that could not be
      // fetched from (never a byte in the middle of the instruction: the check loads the
      // bytes in pieces, and the page may have become inaccessible between two of them).
      uint64_t First = FaultAddress & ~(GuestMemory::GuestPage - 1);
      if (HostAllows(First, 1, false)) {
        First += GuestMemory::GuestPage;
      }
      DescribePageFault(Current->Context, &Stop, std::max(First, Rip), FEXMAC_ACCESS_EXECUTE, SIGSEGV, true);
      LeaveDispatcherFromHandler(Current, Context, Stop);
      return true;
    }
    // An access the registration allows is reported only after ClassifyRefusal found
    // nobody else's doing in it: an embedder's limit set since the fault was first looked
    // at, a change in flight (a lift whose mark was cleared before its mprotect: round 5,
    // third review, F6), a code write protection put on since.
    if (GuestAllows) {
      switch (ClassifyRefusal(Current, Kind, Info, Context, FaultAddress, Write, PageGen)) {
      case Refusal::Embedder:
        DeliverToEmbedder(Current, Kind, Context);
        return false;
      case Refusal::RunAgain:
        Current->StalePC = 0;
        return RunAgain(Current, Context);
      case Refusal::CodeWrite:
        SpillGuestState(Current, Context);
        ResolveCodeWriteAfterHandler(Current, Context, FaultAddress);
        return true;
      case Refusal::Report: break;
      }
    } else if (LeftToEmbedder(Current, Kind, Info, Context)) {
      DeliverToEmbedder(Current, Kind, Context);
      return false;
    }
    SpillGuestState(Current, Context);
    fexmac_stop Stop {};
    Stop.instruction_address = Current->Thread->CurrentFrame->State.rip;
    const bool Permission = Kind.StatusCode >= 0x0C && Kind.StatusCode <= 0x0F;
    const uint64_t Address = RepStringFaultAddress(Current->Thread->CurrentFrame->State, reinterpret_cast<uint64_t>(Info->si_addr), Write);
    DescribePageFault(Current->Context, &Stop, Address, Write ? FEXMAC_ACCESS_WRITE : FEXMAC_ACCESS_READ, Signal, Permission);
    LeaveDispatcherFromHandler(Current, Context, Stop);
    return true;
  }

  // ---- The embedder's limit (fexmac_memory_limit, 2.4) ----

  // The number of bytes a load or store instruction accesses, for telling which pages an
  // access that faulted touches. Every memory instruction the translator emits is
  // decoded (JIT/MemoryOps.cpp and the others: plain, unscaled, ordered, exclusive and
  // atomic loads and stores of every size, pairs including no-allocate ones, AdvSIMD
  // multiple and single structures including lane stores and replicating loads, DC ZVA);
  // one not recognised here (SVE, which the translator uses only where the host has it)
  // counts as 1 byte: only the reported address is checked, so no page the access may not
  // touch is ever reported (review of 1b, D6: a lane store counted as 64 bytes reported a
  // fault on the untouched page after it).
  uint64_t AccessSize(uint32_t Inst) {
    // DC ZVA: one cache line (DCZID_EL0 says 64 bytes on Apple silicon).
    if ((Inst & 0xFFFFFFE0) == 0xD50B7420) {
      return 64;
    }
    // AdvSIMD load/store single structure (lane: ST1 {v.b}[i] for pextrb, movhps's
    // 64-bit lane; LD1R replicate): no offset or post-index. Registers from opcode bit 0
    // and R, element size from opcode bits 2:1 (and size for 32 or 64 bits; for LD1R
    // size alone).
    if ((Inst & 0xBF9F0000) == 0x0D000000 || (Inst & 0xBF800000) == 0x0D800000) {
      const uint32_t Opcode = (Inst >> 13) & 7;
      const uint32_t SizeBits = (Inst >> 10) & 3;
      const uint64_t Registers = (((Opcode & 1) << 1) | ((Inst >> 21) & 1)) + 1;
      uint64_t Element;
      switch (Opcode >> 1) {
      case 0: Element = 1; break;
      case 1: Element = 2; break;
      case 2: Element = (SizeBits & 1) ? 8 : 4; break;
      default: Element = 1ULL << SizeBits; break;
      }
      return Registers * Element;
    }
    // CASP and LDXP/STXP: two registers of 4 << bit 30 bytes (as HandleMisalignedAtomic).
    if ((Inst & 0x3F200000) == 0x08200000) {
      return 2 * (4ULL << ((Inst >> 30) & 1));
    }
    // Exclusive, ordered, CAS: size in bits 31:30.
    if ((Inst & 0x3F000000) == 0x08000000) {
      return 1ULL << (Inst >> 30);
    }
    // LDAPR/STLUR (unscaled): size in bits 31:30.
    if ((Inst & 0x3B200C00) == 0x19000000) {
      return 1ULL << (Inst >> 30);
    }
    // Load/store pair: opc in bits 31:30; general registers 4 or 8 bytes, SIMD 4 << opc.
    if ((Inst & 0x3A000000) == 0x28000000) {
      const uint32_t Opc = Inst >> 30;
      const bool SIMD = (Inst >> 26) & 1;
      return 2 * (SIMD ? (4ULL << Opc) : (Opc == 2 ? 8 : 4));
    }
    // Load/store register, every addressing form, and the LSE atomics: size in bits
    // 31:30; a SIMD register with size 0 and opc bit 1 set is 16 bytes.
    if ((Inst & 0x3A000000) == 0x38000000) {
      const bool SIMD = (Inst >> 26) & 1;
      if (SIMD && (Inst >> 30) == 0 && ((Inst >> 23) & 1)) {
        return 16;
      }
      return 1ULL << (Inst >> 30);
    }
    // AdvSIMD load/store multiple structures (LD1/ST1 and the others): registers by
    // opcode (bits 15:12), 8 or 16 bytes each (Q, bit 30).
    if ((Inst & 0xBFBF0000) == 0x0C000000 || (Inst & 0xBFA00000) == 0x0C800000) {
      const uint32_t Opcode = (Inst >> 12) & 0xF;
      const uint64_t Registers = Opcode == 0x7 ? 1 : Opcode == 0xA ? 2 : Opcode == 0x6 ? 3 : 4;
      return Registers * (((Inst >> 30) & 1) ? 16 : 8);
    }
    return 1;
  }

  // A guest access in translated code that the guest's own protection allows but the
  // embedder's limit refuses is the embedder's (fexmac.h, "Guest accesses the limit
  // refuses"): not claimed, with si_addr moved to the first byte of the access in a host
  // page whose limit refuses it (the host may report an address below that page for an
  // access that crosses into it). The pieces of the access are checked in address order,
  // as x86 checks them: a piece the guest may not access comes first and is the guest's
  // fault (claimed below as usual). Checked before the misaligned-atomic and code-write
  // handling, so that the embedder sees the access first; when it lifts the limit and the
  // instruction runs again, those handle it as usual. One load when no limit was ever set.
  bool LeftToEmbedder(fexmac_thread* Current, const Classification& Kind, siginfo_t* Info, ucontext_t* Context) {
    const auto& Memory = Current->Context->Memory;
    if (!Memory.AnyLimit.load(std::memory_order_acquire) || (Kind.Kind != FaultKind::Access && Kind.Kind != FaultKind::Alignment)) {
      return false;
    }
    const uint64_t PC = Context->uc_mcontext->__ss.__pc;
    if (!Current->Thread->CTX->IsAddressInCodeBuffer(Current->Thread, PC)) {
      return false;
    }
    const bool Write = IsWriteFault(Kind, PC);
    const uint64_t Address = reinterpret_cast<uint64_t>(Info->si_addr);
    // An instruction fetch (a byte check of the guest's own code) is never the embedder's:
    // the guest stops with a fetch fault, as for any fetch from a no-read limit.
    uint64_t Rip;
    if (IsCodeCheckRead(Current, Write, PC, Address, &Rip)) {
      return false;
    }
    const uint64_t Size = AccessSize(*reinterpret_cast<const uint32_t*>(PC));
    for (uint64_t Piece = Address; Piece < Address + Size; Piece = (Piece & ~(GuestMemory::GuestPage - 1)) + GuestMemory::GuestPage) {
      if (Memory.Tracking()) {
        const uint8_t Page = Memory.Page(Piece);
        const bool Allowed = (Page & GuestMemory::Mapped) && (Write ? (Page & FEXMAC_PROT_WRITE) : (Page & GuestMemory::ProtMask));
        if (!Allowed) {
          return false;
        }
      }
      if (LimitForbids(Memory, Piece, Write)) {
        Info->si_addr = reinterpret_cast<void*>(Piece);
        return true;
      }
    }
    return false;
  }

  // ---- The library's own signal handler ----

  // Whether the signal was sent (kill, pthread_kill, raise) rather than raised by a fault.
  // macOS reports a sent SIGSEGV with si_code 2 and a sent SIGBUS with si_code 1, the same
  // codes as real faults, so si_code cannot tell (measured on the M4). The syndrome can:
  // a real fault was a synchronous abort, while a signal sent by this thread arrives
  // after its kill system call (exception class 0x15, SVC). A signal sent by another
  // thread or process interrupts this one at any point and the syndrome is whatever this
  // thread's last exception left, so the fault address is compared as well: a sent signal
  // has si_addr 0 while a stale abort's address is usually not 0.
  //
  // But macOS gives a signal sent from another thread a fault address of 0 in the context
  // while the syndrome stays whatever this thread took last, often a page fault (measured
  // on the M6: ESR 0x92000007, FAR 0), so "stale abort, address 0" is common, and a sent
  // SIGSEGV was taken for a guest access to address 0 in about 1 to 5 of 100 signals
  // sent to a thread running a loop of loads and stores (round 4, A7;
  // fexmac_library_test sent-segv-during-guest-code). For that case the instruction at
  // pc decides: a real fault at address 0 needs an instruction that accesses address 0.
  // An instruction abort or PC alignment fault needs pc itself to be 0 or misaligned, an
  // SP alignment fault a misaligned sp; a data abort an instruction of the load/store
  // class whose address can be 0: a literal (pc-relative) load cannot, a register-offset
  // form is computed exactly, every other form addresses its base register plus less
  // than 64K. Any other instruction there means the signal was sent. A signal sent while
  // the thread executes a load or store whose base register is within 64K of 0 is still
  // taken for a fault (not seen in the test).
  bool IsLoadStoreAt(uint64_t PC, const ucontext_t* Context, bool* MayAddressZero) {
    if (PC & 3) {
      return false;
    }
    // The interrupted pc is code this thread was running, so it is mapped and readable
    // (translated code is readable while executable).
    const uint32_t Inst = *reinterpret_cast<const uint32_t*>(PC);
    const auto& SS = Context->uc_mcontext->__ss;
    const auto Near0 = [](uint64_t A) {
      return A < 0x10000 || A > ~uint64_t(0) - 0x10000;
    };
    // DC ZVA, Xt (system class; the core emits it for clzero on hosts with CLZERO): the
    // cache line holding Xt.
    if ((Inst & 0xFFFFFFE0u) == 0xD50B7420u) {
      const uint32_t T = Inst & 31;
      const uint64_t Address = T < 29 ? SS.__x[T] : T == 29 ? SS.__fp : T == 30 ? SS.__lr : 0;
      *MayAddressZero = Near0(Address);
      return true;
    }
    // Loads and stores: op0 (bits 28:25) = x1x0.
    if ((Inst & 0x0A000000u) != 0x08000000u) {
      return false;
    }
    const auto Reg = [&](uint32_t N, bool SPForm) -> uint64_t {
      if (N < 29) {
        return SS.__x[N];
      }
      if (N == 29) {
        return SS.__fp;
      }
      if (N == 30) {
        return SS.__lr;
      }
      return SPForm ? SS.__sp : 0; // 31: sp as a base, xzr as an index
    };
    // Load register (literal): pc-relative, never address 0 from code at a non-zero pc.
    if ((Inst & 0x3B000000u) == 0x18000000u) {
      *MayAddressZero = false;
      return true;
    }
    // FEAT_MOPS CPY* / SET* (the core emits them for rep movs / rep stos on hosts with
    // MOPS): Rd (4:0) is the destination, Rn (9:5) the size, Rs (20:16) the source for
    // CPY* and the value for SET*. The registers hold either the current addresses or
    // end addresses with a negative size; either can reach 0. NOT EXECUTED on any host
    // this was tested on (the M6 has no MOPS): tested by feeding the encodings
    // (fexmac_library_hook_test sent-decode-mops-not-executed).
    if ((Inst & 0x3B200C00u) == 0x19000400u) {
      const bool Set = ((Inst >> 22) & 3) == 3;
      const uint64_t Size = Reg((Inst >> 5) & 31, false);
      const uint64_t D = Reg(Inst & 31, false);
      *MayAddressZero = Near0(D) || Near0(D + Size);
      if (!Set) {
        const uint64_t S = Reg((Inst >> 16) & 31, false);
        *MayAddressZero |= Near0(S) || Near0(S + Size);
      }
      return true;
    }
    const uint64_t Base = Reg((Inst >> 5) & 31, true);
    // Load/store register (register offset): base + extend(Xm) << (0 or size).
    if ((Inst & 0x3B200C00u) == 0x38200800u) {
      const uint64_t M = Reg((Inst >> 16) & 31, false);
      const uint32_t Option = (Inst >> 13) & 7;
      uint64_t Index = M;
      if (Option == 2) {
        Index = static_cast<uint32_t>(M); // uxtw
      } else if (Option == 6) {
        Index = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(M))); // sxtw
      }
      *MayAddressZero = false;
      for (uint32_t Shift = 0; Shift <= 4; ++Shift) {
        *MayAddressZero |= Base + (Index << Shift) == 0;
      }
      return true;
    }
    // Every other form: base plus an immediate of less than 64K either way (or none).
    *MayAddressZero = Near0(Base);
    return true;
  }

  // ---- Sent signal or fault: one decision per signal ----
  //
  // WHAT THE KERNEL DELIVERS (measured on the M6, macOS 27.2, as built and hardened; probes
  // and logs: round1-work/r5-sent-fable/probes, r5-logs/sent-signal-fable; report
  // r5-reports/sent-signal-fable.md).
  //
  // 1. A SIGSEGV or SIGBUS sent from another thread (pthread_kill, kill) that is pending when
  //    the thread returns to user space from a fault carries that fault's syndrome and
  //    address: si_addr equals FAR and the syndrome is an abort, exactly as for a real fault;
  //    si_code is 2 (SIGSEGV) or 1 (SIGBUS) as for any sent signal, and no other field of the
  //    siginfo or of the exception state differs. (Sent at any other moment it has FAR 0 and
  //    whatever syndrome the thread took last: "Address 0" above.) The kernel has resolved
  //    that fault (a first touch, a page-in, copy-on-write), or has given it up because of
  //    the pending signal: the instruction then takes the same fault again, and with another
  //    signal pending again; the same pc and address arrived so up to 16 times in a row.
  // 2. Every signal pending at one return to user space is delivered before the thread runs
  //    again, LOWEST NUMBER FIRST, each on top of the last. The first one's context is the
  //    interrupted code; every later one's context is the handler call of the one before,
  //    which has not started: pc at the signal trampoline, x2 the signal number, x3 the
  //    siginfo and x4 the context of that call, both just above sp, and that call's
  //    exception state is the same (FAR and ESR equal). A signal that becomes pending while
  //    these are being delivered goes on top, whatever its number.
  // 3. The fault's own signal is made pending before any of them is delivered. So it is the
  //    first delivered among those of its number or higher: a real SIGBUS (10) is delivered
  //    at the faulting instruction, or on top of handler calls for lower numbers only (SIGINT
  //    and the like); a real SIGSEGV (11) likewise, where the calls under it may include a
  //    sent SIGBUS. Conversely a SIGSEGV or SIGBUS delivered on top of a handler call for the
  //    SAME signal or a HIGHER number, with the same exception state, was sent.
  //    Measured (shape.c, stacked.c; 20,000 faults per row): a sent SIGSEGV that coincides
  //    with a real protection fault is delivered on top of that fault's SIGBUS every time
  //    (1,115 and 1,375 of them; none at the faulting instruction); a real SIGSEGV that
  //    coincides with a sent SIGBUS is delivered on top of the SIGBUS (1,250 and 1,426),
  //    which itself arrives at the faulting instruction with the fault's address; a real
  //    fault that coincides with a SIGINT is delivered on top of the SIGINT (268 SIGSEGV,
  //    315 SIGBUS).
  // 4. Which signal a real fault raises (scan2.c: every entry of the address space, submaps
  //    descended, read, write and execute, 4,585 attempts, main thread and a pthread):
  //    SIGSEGV for an address with no entry; SIGBUS for an access an entry's protection
  //    refuses, EXCEPT that the kernel raises SIGSEGV for a write into the shared region's
  //    unused entries (about 51 GB from 0x180000000, protection none, maximum none; a read
  //    there is SIGBUS) and for a refused access in the main thread's stack range (its guard
  //    region, and execution from the stack itself). The stack range is a range of
  //    ADDRESSES, 64 MB down from kern.usrstack64, whatever is mapped there and whichever
  //    thread faults (mainstack.c: this program's own untagged PROT_NONE page placed inside
  //    it raises SIGSEGV, from a pthread too; a page just below the range, or above the
  //    stack's top, SIGBUS); the tag has nothing to do with it (a pthread's stack guard and
  //    memory an embedder tags as stack raise SIGBUS). So "a refused access at a mapped
  //    address is a SIGBUS" is FALSE as a general premise (the previous rule relied on it,
  //    with an exception for regions tagged as stack: a guest write into the shared region
  //    then ran again for ever; re-review 1, R1). What does hold, with no exception found:
  //    NO SIGSEGV is raised for an access that the protection of the deepest entry allows
  //    (class A of the scan: 0 of 4,585). The kernel goes by the deepest entry: shared-cache
  //    text is r-x under a top-level entry that says r--.
  //
  // THE RULE (ClassifySignal). It uses where the signal was delivered (LookBelow: the handler
  // calls under it, the interrupted code under those) and, for the cases that leaves open,
  // what the kernel says NOW of the deepest entry holding the address and of the access the
  // interrupted instruction makes (FaultingAccess: execute for an instruction abort; otherwise
  // read, plus write when the syndrome says write or the instruction writes, never write for
  // cache maintenance).
  //  a. On top of a handler call for the same signal or a higher number: SENT (3).
  //  b. SIGSEGV with a translation, access-flag or permission status (0x04 to 0x0F):
  //     - at the interrupted instruction (nothing under it): the access is allowed now: SENT
  //       (merged with a fault the kernel resolved, or a real fault whose cause another
  //       thread removed). No mapping: a FAULT. Mapped and refused: a FAULT in two cases
  //       (RaisesSegvWhenRefused). One: the entry's MAXIMUM protection refuses the access.
  //       The access can then never have been allowed, so no fault there was resolved and
  //       the signal is no merge; this needs no knowledge of the kernel and is what catches
  //       the shared region's unused space. Two: the address is in the main thread's stack
  //       range, where the kernel raises SIGSEGV for a refused access. Anywhere else a
  //       refused access raises SIGBUS (4), so the SIGSEGV is SENT: it merged with a fault
  //       the kernel resolved, and another thread took the access away before this look.
  //       That is no rare race here: the library itself protects and unprotects pages that
  //       guest code is touching (the interrupt page for a stop or a safe point, code pages
  //       for write detection), and with that branch a fault 82 to 105 of 2,000 sent
  //       SIGSEGV were lost in rv-safe-points. A sent SIGSEGV merged with a
  //       REAL protection fault never arrives here at all: it arrives on top of that fault's
  //       SIGBUS (3). This last branch is the one place that rests on knowing which refused
  //       accesses the kernel answers with SIGSEGV (4), so it alone has a repeat limit
  //       (below);
  //     - on top of handler calls for lower numbers: allowed now: SENT. No mapping: the
  //       fault's own SIGSEGV. Mapped and refused where the kernel NEVER raises SIGBUS for
  //       the access (NeverRaisesBus: the main thread's stack range; a write into the shared
  //       region's unused space): the fault's own SIGSEGV, and a SIGBUS call under it was
  //       sent. Mapped and refused elsewhere: SENT if a SIGBUS call is among those under it
  //       (that SIGBUS is the protection fault's) or the kernel raises no SIGSEGV for a
  //       refused access there, else the fault's own SIGSEGV.
  //  c. SIGBUS on top of handler calls for lower numbers: a translation, access-flag or
  //     permission fault whose access is allowed now: SENT; otherwise the fault's own SIGBUS.
  //  d. SIGBUS at the interrupted instruction: a FAULT, not re-examined (a stated limit: a
  //     real protection fault whose protection another thread lifted before the handler
  //     looked, the library's own code-write unprotect, a lifted limit, a guest mprotect, all
  //     designed races, looks the same as a sent SIGBUS merged with a resolved fault, and the
  //     library must keep handling it as a fault). Except inside the library's own handling
  //     (Nested), where a translation or access-flag fault (0x04 to 0x0B) whose access WORKS
  //     now (AccessWorksNow: the entry allows it and the kernel can read the byte) is taken
  //     for resolved: there it used to end the process (review 2, D3). Not a permission
  //     status there: MAP_JIT reports rwx while the thread's own write protection refuses,
  //     and such a fault must stay loud. (One that nothing claims and no previous handler
  //     would take: UnclaimedFaultIsGone, below. One in the translator's guarded read of
  //     guest code: HandleFault.) And except on the thread's own interrupt page while nothing
  //     is asked of the thread and the page is writable: only the thread itself makes it
  //     writable, so no store of its own faulted for its protection, and the SIGBUS is
  //     taken for SENT.
  //  e. Address 0: the instruction of the INTERRUPTED code decides whether a fault at 0 is
  //     possible ("Address 0" above); if it is, a and b apply with "no mapping".
  // THE FAULT'S OWN SIGNAL ON TOP OF ANOTHER HANDLER CALL (b, c, e) cannot be handled where it
  // was delivered: the faulting instruction's context is the one under the handler calls.
  // Nothing is done with it (Decision::RunAgain: the library's handler returns, and
  // fexmac_handle_fault returns 1 with the context untouched): the handler calls under it run,
  // the instruction runs again and faults again, and that delivery is at the instruction.
  // (It used to be taken for a fault of host code: handed to the embedder's handler as a
  // fault, or the default action was installed and the process died at the next fault.) When
  // the real SIGSEGV has a SIGBUS call under it, that SIGBUS was sent (one fault raises one
  // signal): its decision is recorded in ITS siginfo there and then (DecideSignal), so that
  // it is handed on and not consumed as the fault, which the re-run reports.
  // Every "sent" above is an inference from a merged delivery (Decision::Resolved): with no
  // previous handler (default action or ignored) the signal is dropped, never re-sent with the
  // default action, and the library's handlers stay installed.
  //
  // WHY NO REAL FAULT RUNS AGAIN FOR EVER. A signal is not handled as a fault, and its
  // instruction runs again, in four cases only:
  //  - SENT at the interrupted instruction because the kernel allows the access now (b). The
  //    re-run succeeds, or takes a fault on the mapping as it is then, decided afresh. For
  //    this to repeat without end the kernel would have to raise SIGSEGV for an access the
  //    entry's protection allows, each time; no access of any kind on any entry does (4,
  //    class A); or another thread would have to unmap and map the address again between
  //    every fault and every look, which is that thread's progress each time (rv-toggle);
  //  - SENT at the interrupted instruction although the protection refuses the access (b,
  //    last branch). If the kernel did raise SIGSEGV for a refused access somewhere this
  //    rule does not know of, that fault would arrive here again at once, with the same pc
  //    and address and nothing else decided on the thread in between: the fourth such
  //    delivery in a row is taken for the fault it then must be (RefusedRepeatLimit;
  //    DecideSignal). A genuine merge cannot be mistaken so in ordinary traffic: after it the
  //    instruction runs again on a page that refuses the access and takes that fault's own
  //    SIGBUS, which is another decision and ends the row; four in a row would need the
  //    protection lifted and put back around four consecutive runs of one instruction, each
  //    with a new signal pending. If that ever happened the cost is one sent signal taken
  //    for a fault, the limit that every fault at a refused address had before;
  //  - SENT on top of other handler calls (a, b, c), and
  //  - the fault's own signal on top of other handler calls: each such delivery needs another
  //    signal pending at that very return to user space. The count of these is bounded by the
  //    count of signals other code sends; the next fault without one is decided at the
  //    instruction. This holds for a REAL handler call. Registers and stack contents that
  //    only look like one would make a real fault "sent" or "run again" for ever (third
  //    review, D-B), so a handler call must have its pc at the kernel's signal trampoline
  //    (HandlerCallAt, TrampolineReturn: learned when the library installs its handlers).
  //    Where that is not known (way 2), the 64th such decision in a row at one pc and
  //    address, with nothing else decided in between, is made as if nothing lay under the
  //    signal (HandlerCallRepeatLimit).
  // NO REPEAT COUNTER guards the first case, on purpose. A counter of consecutive "sent"
  // decisions at one pc and address fires on ordinary traffic: a loop that maps, touches and
  // unmaps one page while signals are sent merges 9 of 10 touches (rv-same-page-*,
  // review-backstop-ignored), with identical pc, address and registers each time; that was
  // the first version's 64-repeat backstop. Nothing the signal context offers tells such a
  // loop's progress from no progress.
  // Nor is a SIGBUS counted that is taken for resolved (inside the library's handling: d; one
  // nobody claims: UnclaimedFaultIsGone; one in a guarded read: HandleFault). A fault that
  // looks resolved by its entry and never goes away (a read past the end of a file) is told
  // from one the kernel resolved or gave up by asking the kernel to read the byte
  // (AccessWorksNow), at the first look. Two counting forms of this were tried and both fired
  // on sent signals (16 arrivals of either signal per handling: re-review 2; "the same pc
  // and address more than 16 times and for more than a second": third review, G1).
  //
  // ONE DECISION PER SIGNAL. One signal is looked at by the library's handler, by the handling
  // it then calls, by the embedder's handler through fexmac_fault_access, and when an
  // unhandled fault is reported; each look at the kernel's answer can differ (another thread
  // maps or unmaps the address in between), and two different answers for one signal ended
  // the process. So the first look decides and RECORDS the decision in the siginfo's reserved
  // padding (__pad, which the kernel zeroes for every delivery: measured over 6,000 and 4,500
  // deliveries of real faults and sent signals, each after the previous one had written it),
  // together with what identifies the delivery: the siginfo's own address, the context's
  // address, the signal, si_code, ESR and FAR. (Not si_addr, pc or sp: the library itself
  // rewrites them when it hands a fault to the embedder, DeliverToEmbedder, and the
  // embedder's later fexmac_fault_access must still find the record.)
  //  - Way 1: LibraryHandler decides, records, and passes its decision to the handling
  //    (HandleFault), which does not decide again.
  //  - Way 2: every call of fexmac_handle_fault DECIDES AFRESH and records. It is the host
  //    handler's first look at a delivery by contract (fexmac.h), and deciding afresh is what
  //    makes it immune to a siginfo the host keeps and refills field by field, whose padding
  //    still holds another delivery's record (the context's address repeats from delivery to
  //    delivery: re-review 1, R2). It honours only a record the library itself wrote into the
  //    kernel's own siginfo at that siginfo's address (RecordOwn: way 1's, and the SIGBUS
  //    marked under a real SIGSEGV), which a kept copy can never hold.
  //  - A look through a const siginfo (fexmac_fault_access, the tests) reads any record that
  //    matches the delivery, or decides afresh without recording.
  struct Decision {
    bool Sent = false;     // not this instruction's fault: handed on, never handled as a fault
    bool Resolved = false; // sent by inference from a merged delivery: dropped when nobody handles it
    bool RunAgain = false; // the fault's own signal on top of another handler call: nothing is done
    bool Refused = false;  // a SIGSEGV taken for sent although its access is refused now (b): RefusedRepeatLimit
    bool ByHandlerCall = false; // decided so because it lies on top of a handler call: HandlerCallRepeatLimit
    // A SIGBUS handler call under a real SIGSEGV: sent, to be recorded there (DecideSignal).
    siginfo_t* SentBelow = nullptr;
    ucontext_t* SentBelowContext = nullptr;
  };
  constexpr Decision IsFault {};
  constexpr Decision IsSent {true, false, false, false, false, nullptr, nullptr};
  constexpr Decision IsSentInferred {true, true, false, false, false, nullptr, nullptr};
  constexpr Decision IsSentByHandlerCall {true, true, false, false, true, nullptr, nullptr};

  enum class AccessKind { Read, Write, Execute };

  // The access the interrupted instruction makes (Context: the interrupted code's).
  AccessKind FaultingAccess(const ucontext_t* Context) {
    const uint32_t ESR = Context->uc_mcontext->__es.__esr;
    const uint32_t ExceptionClass = ESR >> 26;
    if (ExceptionClass == 0x20 || ExceptionClass == 0x21) {
      return AccessKind::Execute;
    }
    if ((ESR >> 8) & 1) {
      return AccessKind::Read; // cache maintenance (DC CIVAC and the like): read permission
    }
    const uint64_t PC = Context->uc_mcontext->__ss.__pc;
    const bool Write = ((ESR >> 6) & 1) || ((PC & 3) == 0 && PC != 0 && IsWritingInstruction(*reinterpret_cast<const uint32_t*>(PC)));
    return Write ? AccessKind::Write : AccessKind::Read;
  }

  // What the kernel says now of the deepest entry holding Address (shared-region submaps are
  // descended; the kernel decides a fault by that entry's protection): whether there is one
  // (an entry that starts above the address is the next one, not this), and whether its
  // current protection allows the access, and whether its maximum protection does.
  struct RegionNow {
    bool Mapped;
    bool Allows;
    bool MaximumAllows;
    bool WriteAndExecute; // the entry allows both: a MAP_JIT region (nothing else may be rwx here)
    bool SharedUnused;    // an entry under a submap with no access even at its maximum
  };
  RegionNow LookAtRegion(uint64_t Address, AccessKind Access) {
    natural_t Depth = 0;
    for (int Level = 0; Level < 8; ++Level) {
      mach_vm_address_t RegionAddress = Address;
      mach_vm_size_t RegionSize = 0;
      vm_region_submap_short_info_data_64_t Region {};
      mach_msg_type_number_t Count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
      if (mach_vm_region_recurse(mach_task_self(), &RegionAddress, &RegionSize, &Depth, reinterpret_cast<vm_region_recurse_info_t>(&Region), &Count) !=
            KERN_SUCCESS ||
          RegionAddress > Address || Address - RegionAddress >= RegionSize) {
        return {false, false, false, false, false};
      }
      if (Region.is_submap) {
        ++Depth;
        continue;
      }
      const vm_prot_t Need = Access == AccessKind::Execute ? VM_PROT_EXECUTE : Access == AccessKind::Write ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ;
      return {true, (Region.protection & Need) == Need, (Region.max_protection & Need) == Need,
              (Region.protection & (VM_PROT_WRITE | VM_PROT_EXECUTE)) == (VM_PROT_WRITE | VM_PROT_EXECUTE),
              Depth > 0 && Region.protection == VM_PROT_NONE && Region.max_protection == VM_PROT_NONE};
    }
    return {false, false, false, false, false};
  }

  // Whether the kernel can read the byte at Address now: it is asked to (mach_vm_read_overwrite
  // of one byte, which raises no signal and brings the page in as an access would). Measured
  // (kread.c, kread2.c): where an entry allows reading, this and a read by the processor
  // agree for every kind of memory tried; the one readable kind that never reads is a
  // shared file mapping past the end of its file, and there this fails too.
  bool KernelCanRead(uint64_t Address) {
    uint8_t Byte;
    mach_vm_size_t Got = 0;
    return mach_vm_read_overwrite(mach_task_self(), Address, 1, reinterpret_cast<mach_vm_address_t>(&Byte), &Got) == KERN_SUCCESS && Got == 1;
  }

  // Whether the access that a SIGBUS (or SIGSEGV) in Context reports WORKS NOW, so that the
  // instruction can simply run again: a translation, access-flag or permission fault at an
  // address whose entry allows the access and which the kernel can read. Two kinds of fault
  // look resolved by their entry and never go away, and both are excluded:
  //  - a read past the end of a shared file mapping: the kernel cannot read it either;
  //  - an access to a MAP_JIT region that the thread's own write protection refuses: the
  //    entry says rwx whatever the thread's mode. Such a fault has a PERMISSION status, and a
  //    fault the kernel resolves in such a region does not (2,372 of them after a first read:
  //    access-flag status, every one; in a plain rw- region some are permission faults). So a
  //    permission fault in an entry that allows write and execute is taken to be real.
  // Nothing is counted: a fault the kernel gives up for a pending signal arrives again at the
  // same pc and address any number of times in a row (rows of 16 were seen), and any count
  // or duration fires on that (round 5 gate, third review: G1).
  bool AccessWorksNow(const ucontext_t* Context) {
    const uint32_t ESR = Context->uc_mcontext->__es.__esr;
    const uint32_t ExceptionClass = ESR >> 26;
    const uint32_t Status = ESR & 0x3F;
    const uint64_t FAR = Context->uc_mcontext->__es.__far;
    if ((ExceptionClass != 0x20 && ExceptionClass != 0x21 && ExceptionClass != 0x24 && ExceptionClass != 0x25) || Status < 0x04 || Status > 0x0F ||
        FAR == 0) {
      return false;
    }
    const RegionNow Region = LookAtRegion(FAR, FaultingAccess(Context));
    if (!Region.Allows || (Status >= 0x0C && Region.WriteAndExecute)) {
      return false;
    }
    return KernelCanRead(FAR);
  }

  // The main thread's stack range, where the kernel turns a refused access into SIGSEGV
  // (see 4 above): 64 MB of addresses below the top of the main thread's stack
  // (kern.usrstack64, a public sysctl; read once, a system call that allocates nothing).
  // If the size ever differs, a real fault in the difference is caught by RefusedRepeatLimit
  // and shape-rule's rows at the range's two ends fail.
  constexpr uint64_t MainStackRange = 64ull << 20;
  std::atomic<uint64_t> MainStackTop {};
  bool InMainStackRange(uint64_t Address) {
    uint64_t Top = MainStackTop.load(std::memory_order_relaxed);
    if (Top == 0) {
      int Name[2] = {CTL_KERN, KERN_USRSTACK64};
      uint64_t Value = 0;
      size_t Size = sizeof(Value);
      Top = sysctl(Name, 2, &Value, &Size, nullptr, 0) == 0 && Value != 0 ? Value : 1;
      MainStackTop.store(Top, std::memory_order_relaxed);
    }
    return Address < Top && Top - Address <= MainStackRange;
  }
  // Whether a SIGSEGV whose access this mapped address refuses is a real fault: the access
  // can never have been allowed (so the signal did not merge with a resolved fault), or the
  // kernel raises SIGSEGV, not SIGBUS, for a refused access here (rule b above).
  bool RaisesSegvWhenRefused(const RegionNow& Region, uint64_t Address) {
    return !Region.MaximumAllows || InMainStackRange(Address);
  }
  // Whether the kernel raises SIGSEGV and NEVER SIGBUS for this refused access (4 above): any
  // access in the main thread's stack range, and a write into the shared region's unused
  // space. There a SIGSEGV on top of a SIGBUS handler call is the fault's own and the SIGBUS
  // was sent; everywhere else a refused access raises SIGBUS and it is the other way round.
  bool NeverRaisesBus(const RegionNow& Region, uint64_t Address, AccessKind Access) {
    return InMainStackRange(Address) || (Region.SharedUnused && Access == AccessKind::Write);
  }

  // Whether Context is a signal handler call that has not started, made at the same return to
  // user space as the delivery it was found under (2 above): x2 names the signal of the
  // siginfo x3 points to, x3 and x4 point just above the stack pointer, the machine context
  // of x4 lies there too and holds the same FAR and ESR, and the pc is the trampoline's entry
  // where the library knows it. Every read is of memory the kernel says is readable (x3 and
  // x4 are only register values). Nothing else leaves the registers so
  // (a handler that has started has its own arguments in x0 to x2; a fault inside it is
  // another exception, with another FAR or ESR). The offsets are not relied on (this kernel
  // puts the siginfo at sp and the context 104 bytes above).
  struct HandlerCall {
    int Signal;
    siginfo_t* Info;
    ucontext_t* Context;
  };
  // The return address of the library's own handler when the kernel's trampoline called it:
  // a handler call that has not started has its pc at that trampoline's entry, a few
  // instructions before (56 bytes on this system). Learned by fexmac_install_fault_handlers
  // (way 1), which sends its own thread one signal; 0 when not learned (way 2, or the signal
  // was blocked there).
  std::atomic<uintptr_t> TrampolineReturn {};
  constexpr uintptr_t TrampolineSpan = 256;

  // Whether [Address, Address + Size) can be read now, asked of the kernel before the
  // library reads memory it was only pointed at.
  bool Readable(uint64_t Address, uint64_t Size) {
    return HostAllows(Address, Size, false);
  }

  bool HandlerCallAt(const ucontext_t* Context, HandlerCall* Out) {
    const auto& State = Context->uc_mcontext->__ss;
    const uint64_t SP = State.__sp;
    const uint64_t Signal = State.__x[2];
    const uint64_t InfoAt = State.__x[3];
    const uint64_t ContextAt = State.__x[4];
    constexpr uint64_t Near = 1024;
    constexpr uint64_t MachineNear = 4096;
    if (Signal == 0 || Signal >= NSIG || SP == 0 || (SP & 15) || ((InfoAt | ContextAt) & 7) || InfoAt < SP || InfoAt - SP >= Near || ContextAt < SP ||
        ContextAt - SP >= Near || InfoAt == ContextAt) {
      return false;
    }
    // The pc must be the trampoline's entry, where that is known. Without this, code whose
    // registers and stack only look like a handler call was taken for one: a real fault there
    // was "sent" for ever (third review, D-B: probes3/forged.c).
    if (const uintptr_t Trampoline = TrampolineReturn.load(std::memory_order_relaxed)) {
      const uint64_t PC = State.__pc;
      if (PC > Trampoline || Trampoline - PC >= TrampolineSpan) {
        return false;
      }
    }
    // Nothing is read before the kernel says it can be: x3 and x4 are only register values,
    // and a thread near the top of a stack with nothing readable above it (a fiber's) was
    // killed by the read (third review, D-A: probes3/framecrash.c).
    const uint64_t Lowest = InfoAt < ContextAt ? InfoAt : ContextAt;
    const uint64_t Highest = InfoAt < ContextAt ? ContextAt + sizeof(ucontext_t) : InfoAt + sizeof(siginfo_t);
    if ((InfoAt < ContextAt ? ContextAt - InfoAt < sizeof(siginfo_t) : InfoAt - ContextAt < sizeof(ucontext_t)) || !Readable(Lowest, Highest - Lowest)) {
      return false;
    }
    auto* Info = reinterpret_cast<siginfo_t*>(InfoAt);
    auto* Below = reinterpret_cast<ucontext_t*>(ContextAt);
    if (Info->si_signo != static_cast<int>(Signal)) {
      return false;
    }
    const auto Machine = reinterpret_cast<uint64_t>(Below->uc_mcontext);
    if ((Machine & 7) || Machine < SP || Machine - SP >= MachineNear || !Readable(Machine, sizeof(*Below->uc_mcontext))) {
      return false;
    }
    const auto& Exception = Context->uc_mcontext->__es;
    if (Below->uc_mcontext->__es.__far != Exception.__far || Below->uc_mcontext->__es.__esr != Exception.__esr) {
      return false;
    }
    *Out = {static_cast<int>(Signal), Info, Below};
    return true;
  }

  // Where a signal was delivered: the handler calls under it, down to the interrupted code.
  struct Delivery {
    bool OnHandlerCall = false; // on top of at least one handler call that has not started
    bool SentForSure = false;   // ... one of them for the same signal or a higher number (3 above)
    siginfo_t* BusBelow = nullptr; // a SIGBUS call among them, and its context
    ucontext_t* BusBelowContext = nullptr;
    const ucontext_t* Interrupted = nullptr; // the code under all of them
  };
  Delivery LookBelow(int Signal, const ucontext_t* Context, bool IgnoreHandlerCalls) {
    Delivery Result;
    Result.Interrupted = Context;
    HandlerCall Below;
    for (int Level = 0; !IgnoreHandlerCalls && Level < NSIG && HandlerCallAt(Result.Interrupted, &Below); ++Level) {
      Result.OnHandlerCall = true;
      Result.SentForSure |= Below.Signal >= Signal;
      if (Below.Signal == SIGBUS && !Result.BusBelow) {
        Result.BusBelow = Below.Info;
        Result.BusBelowContext = Below.Context;
      }
      Result.Interrupted = Below.Context;
    }
    return Result;
  }

  // The fault's own signal, delivered on top of other handler calls. SentBelow: the SIGBUS
  // call under a real SIGSEGV, or none.
  Decision FaultOnHandlerCall(siginfo_t* SentBelow, ucontext_t* SentBelowContext) {
    Decision D;
    D.RunAgain = true;
    D.ByHandlerCall = true;
    D.SentBelow = SentBelow;
    D.SentBelowContext = SentBelowContext;
    return D;
  }

  // On the thread's own interrupt page while no stop or resync is asked of it.
  bool OnOwnInterruptPageUnasked(uint64_t Address) {
    auto* Current = GetCurrentThread();
    if (!Current) {
      return false;
    }
    const auto Page = reinterpret_cast<uint64_t>(InterruptPage(Current));
    return Address >= Page && Address < Page + FEXCore::Utils::FEX_HOST_PAGE_SIZE && Current->StopRequested.load() == 0 &&
           Current->ResyncRequested.load() == 0;
  }

  Decision ClassifySignal(const siginfo_t* Info, const ucontext_t* Context, bool Nested, bool IgnoreHandlerCalls = false) {
    if (Info->si_code == SI_USER || Info->si_code == SI_QUEUE || Info->si_code == SI_TIMER || Info->si_code == SI_ASYNCIO ||
        Info->si_code == SI_MESGQ) {
      return IsSent;
    }
    const uint32_t ESR = Context->uc_mcontext->__es.__esr;
    const uint32_t ExceptionClass = ESR >> 26;
    // Instruction abort (0x20, 0x21), PC alignment (0x22), data abort (0x24, 0x25),
    // SP alignment (0x26).
    const bool Abort = ExceptionClass == 0x20 || ExceptionClass == 0x21 || ExceptionClass == 0x22 || ExceptionClass == 0x24 ||
                       ExceptionClass == 0x25 || ExceptionClass == 0x26;
    if (!Abort) {
      return IsSent;
    }
    const uint64_t FAR = Context->uc_mcontext->__es.__far;
    if (reinterpret_cast<uint64_t>(Info->si_addr) != FAR) {
      return IsSent;
    }
    const int Signal = Info->si_signo;
    const Delivery Where = LookBelow(Signal, Context, IgnoreHandlerCalls);
    const bool SegvOverBus = Signal == SIGSEGV && Where.BusBelow;
    if (FAR == 0) {
      // Address 0: the ambiguous case above. The interrupted instruction decides whether a
      // fault at 0 is possible at all.
      const uint64_t PC = Where.Interrupted->uc_mcontext->__ss.__pc;
      bool Possible;
      if (ExceptionClass == 0x20 || ExceptionClass == 0x21) {
        Possible = PC == 0;
      } else if (ExceptionClass == 0x22) {
        Possible = (PC & 3) != 0;
      } else if (ExceptionClass == 0x26) {
        Possible = (Where.Interrupted->uc_mcontext->__ss.__sp & 15) != 0;
      } else {
        bool MayAddressZero = false;
        Possible = PC == 0 || (IsLoadStoreAt(PC, Where.Interrupted, &MayAddressZero) && MayAddressZero);
      }
      if (!Possible) {
        return IsSent;
      }
      if (!Where.OnHandlerCall) {
        return IsFault;
      }
      // Nothing is mapped at 0: a real fault there raises SIGSEGV.
      if (Where.SentForSure || Signal != SIGSEGV) {
        return IsSentByHandlerCall;
      }
      return FaultOnHandlerCall(Where.BusBelow, Where.BusBelowContext);
    }
    if (Where.SentForSure) {
      return IsSentByHandlerCall;
    }
    const bool MemoryAbort = ExceptionClass == 0x20 || ExceptionClass == 0x21 || ExceptionClass == 0x24 || ExceptionClass == 0x25;
    const uint32_t Status = ESR & 0x3F;
    const bool PageFault = MemoryAbort && Status >= 0x04 && Status <= 0x0F;
    if (Signal == SIGSEGV) {
      if (!PageFault) {
        // An alignment fault and the like: no kernel-resolved fault has such a status, and a
        // real one raises SIGBUS. At the instruction it is left a fault, as before; over a
        // SIGBUS call the SIGBUS is the fault's.
        if (!Where.OnHandlerCall) {
          return IsFault;
        }
        return SegvOverBus ? IsSentByHandlerCall : FaultOnHandlerCall(nullptr, nullptr);
      }
      const AccessKind Access = FaultingAccess(Where.Interrupted);
      const RegionNow Region = LookAtRegion(FAR, Access);
      if (Region.Mapped && Region.Allows) {
        return Where.OnHandlerCall ? IsSentByHandlerCall : IsSentInferred;
      }
      const bool RealIfRefused = !Region.Mapped || RaisesSegvWhenRefused(Region, FAR);
      if (!Where.OnHandlerCall) {
        if (RealIfRefused) {
          return IsFault;
        }
        // Mapped, refused, and no SIGSEGV is raised for that here: merged with a fault the
        // kernel resolved, whose access another thread took away since.
        Decision D = IsSentInferred;
        D.Refused = true;
        return D;
      }
      if (!Region.Mapped || NeverRaisesBus(Region, FAR, Access)) {
        // The fault's own SIGSEGV: no SIGBUS is ever raised for this access, so one under it
        // was sent.
        return FaultOnHandlerCall(Where.BusBelow, Where.BusBelowContext);
      }
      return SegvOverBus || !RealIfRefused ? IsSentByHandlerCall : FaultOnHandlerCall(nullptr, nullptr);
    }
    // SIGBUS.
    if (Where.OnHandlerCall) {
      if (PageFault && LookAtRegion(FAR, FaultingAccess(Where.Interrupted)).Allows) {
        return IsSentByHandlerCall;
      }
      return FaultOnHandlerCall(nullptr, nullptr);
    }
    if (Nested && Status <= 0x0B && AccessWorksNow(Context)) {
      return IsSentInferred;
    }
    if (!Nested && PageFault && OnOwnInterruptPageUnasked(FAR) && AccessWorksNow(Context)) {
      // The thread's own interrupt page, with no request pending and writable now. Only
      // this thread ever makes it writable, so a store of its own that really faulted (for
      // a request answered meanwhile) finds it read-only here: this one did not fault for
      // the page's protection. A SIGBUS sent to the thread that merged with a fault the
      // kernel resolved there. HandleInterruptPage took it for a request answered meanwhile
      // and the sent SIGBUS was lost (traced: co-bus-on-unmapped, pc at the store that ends
      // a signal-deferring section, ESR 0x9200004b). With a request pending nothing is
      // asked: that is the common real fault here, and it must not pay for a look at the
      // mapping.
      return IsSentInferred;
    }
    return IsFault;
  }

  // The recorded decision (see above), in the siginfo's reserved padding: __pad[1] the
  // siginfo's own address, [2] the context's address, [3] FAR, [4] ESR, the signal and
  // si_code, [5] a mark, [6] the decision.
  constexpr unsigned long DecisionMark = 0x6665786D61637367; // "fexmacsg"
  constexpr uintptr_t RefusedRepeatLimit = 4;
  // For a decision made because the signal lies on top of a handler call, where the pc of
  // such a call cannot be checked (the trampoline was not learned: way 2). Code whose
  // registers and stack only look like a handler call makes a real fault arrive so again and
  // again with nothing else decided in between; the 64th in a row is decided as if nothing
  // lay under it. A real row needs another signal pending at each of 64 consecutive returns
  // to user space from one fault.
  constexpr uintptr_t HandlerCallRepeatLimit = 64;
  enum : unsigned long {
    RecordSent = 1,
    RecordResolved = 2,
    RecordRunAgain = 4,
    RecordRefused = 16,
    RecordOwn = 32, // written by the library into the kernel's own siginfo (way 1, a SIGBUS under a real SIGSEGV)
  };
  unsigned long DeliveryWord(const siginfo_t* Info, const ucontext_t* Context) {
    return (static_cast<unsigned long>(Context->uc_mcontext->__es.__esr) << 32) | (static_cast<unsigned long>(Info->si_signo & 0xFF) << 8) |
           static_cast<unsigned long>(Info->si_code & 0xFF);
  }
  bool RecordedDecision(const siginfo_t* Info, const ucontext_t* Context, bool OwnOnly, Decision* Out) {
    if (Info->__pad[5] != DecisionMark || Info->__pad[1] != reinterpret_cast<unsigned long>(Info) ||
        Info->__pad[2] != reinterpret_cast<unsigned long>(Context) || Info->__pad[3] != Context->uc_mcontext->__es.__far ||
        Info->__pad[4] != DeliveryWord(Info, Context) || (OwnOnly && !(Info->__pad[6] & RecordOwn))) {
      return false;
    }
    *Out = Decision {};
    Out->Sent = Info->__pad[6] & RecordSent;
    Out->Resolved = Info->__pad[6] & RecordResolved;
    Out->RunAgain = Info->__pad[6] & RecordRunAgain;
    Out->Refused = Info->__pad[6] & RecordRefused;
    return true;
  }
  void RecordDecision(siginfo_t* Info, const ucontext_t* Context, const Decision& D, bool Own) {
    Info->__pad[1] = reinterpret_cast<unsigned long>(Info);
    Info->__pad[2] = reinterpret_cast<unsigned long>(Context);
    Info->__pad[3] = Context->uc_mcontext->__es.__far;
    Info->__pad[4] = DeliveryWord(Info, Context);
    Info->__pad[6] = (D.Sent ? RecordSent : 0) | (D.Resolved ? RecordResolved : 0) | (D.RunAgain ? RecordRunAgain : 0) |
                     (D.Refused ? RecordRefused : 0) | (Own ? RecordOwn : 0);
    Info->__pad[5] = DecisionMark;
  }
  // The pc and fault address of a delivery as one non-zero word, for the repeat limits.
  uintptr_t DeliveryPlace(const ucontext_t* Context) {
    return static_cast<uintptr_t>((Context->uc_mcontext->__ss.__pc * 0x9E3779B97F4A7C15ull ^ Context->uc_mcontext->__es.__far) | 1);
  }

  // The first look at a delivery. Own: the library's handler looking at the siginfo the
  // kernel gave it; otherwise fexmac_handle_fault called by the host's handler (way 2), which
  // decides afresh unless the library itself wrote the record there.
  Decision DecideSignal(siginfo_t* Info, const ucontext_t* Context, bool Nested, bool Own) {
    // The repeat limits of the two inferences that need one (see "Why no real fault runs
    // again for ever"): how many deliveries in a row, with nothing else decided on this
    // thread in between, were decided so at this pc and address.
    pthread_once(&KeysOnce, CreateKeys);
    Decision D;
    if (RecordedDecision(Info, Context, true, &D)) {
      // Decided before it arrived (a SIGBUS under a real SIGSEGV), or looked at before.
      if (GetKey(RefusedWhereKey) != 0) {
        SetKey(RefusedWhereKey, 0);
      }
      return D;
    }
    D = ClassifySignal(Info, Context, Nested);
    const bool Unchecked = D.ByHandlerCall && TrampolineReturn.load(std::memory_order_relaxed) == 0;
    if (D.Refused || Unchecked) {
      const uintptr_t Where = DeliveryPlace(Context);
      const uintptr_t Times = GetKey(RefusedWhereKey) == Where ? GetKey(RefusedRepeatKey) + 1 : 1;
      SetKey(RefusedWhereKey, Where);
      SetKey(RefusedRepeatKey, Times);
      if (Times >= (Unchecked ? HandlerCallRepeatLimit : RefusedRepeatLimit)) {
        // Decided as if nothing lay under it; and a SIGSEGV whose access is refused is then
        // the fault it must be.
        D = Unchecked ? ClassifySignal(Info, Context, Nested, true) : IsFault;
        if (D.Refused) {
          D = IsFault;
        }
        SetKey(RefusedWhereKey, 0);
      }
    } else if (GetKey(RefusedWhereKey) != 0) {
      SetKey(RefusedWhereKey, 0);
    }
    RecordDecision(Info, Context, D, Own);
    if (D.SentBelow) {
      // The SIGBUS under this real SIGSEGV was sent: say so where its handler will look. In
      // the kernel's own frame, at the siginfo's own address: honoured in both ways.
      RecordDecision(D.SentBelow, D.SentBelowContext, IsSentInferred, true);
    }
    return D;
  }
  Decision LookUpSignal(const siginfo_t* Info, const ucontext_t* Context) {
    Decision D;
    if (RecordedDecision(Info, Context, false, &D)) {
      return D;
    }
    return ClassifySignal(Info, Context, false);
  }
  bool IsSentSignal(const siginfo_t* Info, const ucontext_t* Context) {
    return LookUpSignal(Info, Context).Sent;
  }

  void SetDefaultAction(int Signal) {
    struct sigaction Default {};
    Default.sa_handler = SIG_DFL;
    sigemptyset(&Default.sa_mask);
    sigaction(Signal, &Default, nullptr);
  }

  // Says why a fault is passed on when the cause is a known misuse, so the crash that
  // follows names it: host code writing a page the library write-protected for code; host
  // code reading such a page that the host made inaccessible behind the library (round
  // 4, G0: that read was called a write); an access the embedder's own limit refuses.
  void ReportUnhandledFault(int Signal, siginfo_t* Info, ucontext_t* Context) {
    if (IsSentSignal(Info, Context)) {
      return;
    }
    const auto Address = reinterpret_cast<uint64_t>(Info->si_addr);
    auto* Context_ = ProcessContext.load();
    if (!Context_) {
      return;
    }
    const auto Kind = ClassifyFault(Context);
    if (Kind.Kind != FaultKind::Access && Kind.Kind != FaultKind::Alignment) {
      return;
    }
    // A data abort: the instruction at pc is the one that faulted, and readable.
    const bool Write = IsWriteFault(Kind, Context->uc_mcontext->__ss.__pc);
    const char* Prefix = Signal == SIGBUS ? "fexmac: SIGBUS" : "fexmac: SIGSEGV";
    if (LimitForbids(Context_->Memory, Address, Write)) {
      WriteRaw(Prefix);
      WriteRaw(Write ? ": a write to guest address " : ": a read of guest address ");
      WriteHex(Address);
      WriteRaw(" was refused by the embedder's own limit (fexmac_memory_limit) and no handler took the fault\n");
      return;
    }
    if (!Context_->Memory.CodeProtected(Address)) {
      return;
    }
    WriteRaw(Prefix);
    if (Write) {
      WriteRaw(": host code wrote guest address ");
      WriteHex(Address);
      WriteRaw(", which holds translated code and is write-protected for self-modifying-code detection; "
               "bracket such writes with fexmac_memory_write_begin and fexmac_memory_write_end\n");
    } else {
      WriteRaw(": host code read guest address ");
      WriteHex(Address);
      WriteRaw(", which holds translated code; the page is not readable, so its protection was changed outside the library "
               "(announce such changes with fexmac_memory_changed or fexmac_memory_limit)\n");
    }
  }

  // The core keeps an inaccessible host page after each code buffer, so an access that
  // runs past a buffer's end faults instead of landing in whatever is mapped next. Every
  // write into a code buffer is bounds-checked first, so from the core's own code this is
  // a core bug and nothing can be repaired. Reported whatever handles the fault next, then
  // passed on like any other. From translated code or the dispatcher it is a guest access
  // that happens to hit the page (guest addresses are host addresses): the guest's fault,
  // reported as such elsewhere.
  void ReportCodeBufferOverrun(int Signal, siginfo_t* Info, ucontext_t* Context) {
    auto* Current = GetCurrentThread();
    if (!Current) {
      return;
    }
    const auto Kind = ClassifyFault(Context);
    const auto Address = reinterpret_cast<uintptr_t>(Info->si_addr);
    if (Kind.Kind != FaultKind::Access || !Current->Thread->CTX->IsAddressInCodeBufferGuard(Current->Thread, Address) ||
        IsTranslatedOrDispatcher(Current, Context->uc_mcontext->__ss.__pc)) {
      return;
    }
    WriteRaw(Signal == SIGBUS ? "fexmac: SIGBUS" : "fexmac: SIGSEGV");
    WriteRaw(Kind.Write ? ": write" : ": read");
    WriteRaw(" past the end of a code buffer, at address ");
    WriteHex(Address);
    WriteRaw(" (its guard page) from host pc ");
    WriteHex(Context->uc_mcontext->__ss.__pc);
    WriteRaw("; a bug in the translator core, passing it on\n");
  }

  // Calls the action that was installed before the library's: with its mask added and
  // reset to the default first if it had SA_RESETHAND, as the kernel would. One
  // difference, on purpose: SIGSEGV and SIGBUS (and the other synchronous fault signals)
  // are never blocked around it, even without SA_NODEFER, because on macOS a fault while
  // its signal is blocked hangs the thread. The library does not police handlers it
  // chains to: while the previous handler runs, the library is not handling anything, so
  // a fault inside it re-enters, is not the library's, and is passed to the previous
  // handler again, as if the library were not installed. If that recurses, it ends in a
  // stack overflow and the process dies; it does not hang.
  void CallPrevious(int Signal, siginfo_t* Info, void* RawContext, struct sigaction* Stored) {
    const struct sigaction Previous = *Stored;
    if (Previous.sa_flags & SA_RESETHAND) {
      memset(Stored, 0, sizeof(*Stored));
      Stored->sa_handler = SIG_DFL;
    }
    sigset_t Mask = Previous.sa_mask;
    for (int Synchronous : SynchronousSignals) {
      sigdelset(&Mask, Synchronous);
    }
    sigset_t Old;
    pthread_sigmask(SIG_BLOCK, &Mask, &Old);
    // If the previous handler leaves with siglongjmp, the mask is whatever the jump
    // restores, as without the library; the library holds no state that the jump skips.
    {
      // The handler is embedder code: the host's floating-point mode if the signal came
      // while this host thread was in the guest's (the interrupted FPCR is put back
      // when the handler returns, by this scope and then by the kernel from the context).
      HostFPScope HostMode;
      if (Previous.sa_flags & SA_SIGINFO) {
        Previous.sa_sigaction(Signal, Info, RawContext);
      } else {
        Previous.sa_handler(Signal);
      }
    }
    pthread_sigmask(SIG_SETMASK, &Old, nullptr);
  }

#ifdef FEXMAC_TESTING
  std::atomic<volatile uint32_t*> TestFaultPage {};
  std::atomic<volatile uint32_t*> TestFaultFired {};
  std::atomic<bool> TestLogFromHandler {};
#endif

  void EnterOwnCode() {
    SetKey(OwnDepthKey, GetKey(OwnDepthKey) + 1);
  }
  void LeaveOwnCode() {
    const uintptr_t Depth = GetKey(OwnDepthKey) - 1;
    SetKey(OwnDepthKey, Depth);
    // Signals sent to this thread while it was inside the library's own fault handling
    // (LibraryHandler, nested branch): raised again now that it has left, so each reaches
    // the previous handler (or its default action) from outside the library's code. They
    // are raised in a fixed order, SIGSEGV then SIGBUS, before the previous handler is
    // called for the signal being handled (if it is called at all).
    if (Depth == 0) {
      if (const uintptr_t Pending = GetKey(PendingSentKey)) {
        SetKey(PendingSentKey, 0);
        for (uintptr_t i = 0; i < (Pending & 0xFFFF); ++i) {
          pthread_kill(pthread_self(), SIGSEGV);
        }
        for (uintptr_t i = 0; i < (Pending >> 16); ++i) {
          pthread_kill(pthread_self(), SIGBUS);
        }
      }
    }
  }

  struct sigaction* PreviousAction(int Signal) {
    return Signal == SIGBUS ? &PreviousBusAction : &PreviousSegvAction;
  }
  bool PreviousHasHandler(int Signal) {
    const struct sigaction* Stored = PreviousAction(Signal);
    return (Stored->sa_flags & SA_SIGINFO) ? Stored->sa_sigaction != nullptr : (Stored->sa_handler != SIG_DFL && Stored->sa_handler != SIG_IGN);
  }

  // A SIGBUS at the faulting instruction is not examined before the library's handling (rule
  // d). When that handling did not claim it and NO previous handler would take it, the
  // library used to restore the default action at once, as for any fault nobody handles. But
  // if the access works now the instruction simply runs again: the signal was sent and merged
  // with a fault the kernel resolved or was resolving in host code (a first touch, a
  // page-in), or a real fault's cause went away. Either way there is nothing to die of, and
  // with the default action restored the process died at the next SIGBUS sent to it,
  // although the embedder had SIGBUS ignored (host-touches-sigbus-ignored). So such a signal
  // is dropped, like every other signal taken for sent by inference. "Works now" is asked of
  // the kernel (AccessWorksNow), so a fault that does not go away is not dropped even once:
  // a read past the end of a file, or a write to MAP_JIT memory under the thread's write
  // protection, gets the default action at the first look and the process ends by SIGBUS as
  // it always did (host-past-end-sigbus-ignored, host-jit-write-sigbus-ignored).
  // (Two earlier forms of this counted arrivals at one pc and address, 4 in a row and then
  // "more than 16 and more than a second". Both fired on sent signals: a fault the kernel
  // gives up for a pending signal arrives again at the same place, and so does a page that is
  // touched afresh every few milliseconds. Third review, G1: rr-gone-row-ignored.)
  bool UnclaimedFaultIsGone(const siginfo_t* Info, const ucontext_t* Context, uint64_t PCAtEntry) {
    // Not a fault handed to the embedder (DeliverToEmbedder moved the pc and si_addr): that
    // one is refused by the embedder's limit, and dies with its message if nobody takes it.
    if (Context->uc_mcontext->__ss.__pc != PCAtEntry || reinterpret_cast<uint64_t>(Info->si_addr) != Context->uc_mcontext->__es.__far) {
      return false;
    }
    return AccessWorksNow(Context);
  }

  int HandleFault(int Signal, siginfo_t* Info, ucontext_t* Context);

  // What was done with one delivery, for the tests' hook (the values of
  // FEXMAC_TESTING_DELIVERY_* in fexmac_testing.h).
  enum { DeliveryHandedOn = 1, DeliveryHandled = 2, DeliveryRunAgain = 3, DeliveryDropped = 4, DeliveryDeferred = 5, DeliveryDefaultAction = 6 };
#ifdef FEXMAC_TESTING
  static_assert(int(DeliveryHandedOn) == int(FEXMAC_TESTING_DELIVERY_HANDED_ON) && int(DeliveryHandled) == int(FEXMAC_TESTING_DELIVERY_HANDLED) &&
                int(DeliveryRunAgain) == int(FEXMAC_TESTING_DELIVERY_RUN_AGAIN) && int(DeliveryDropped) == int(FEXMAC_TESTING_DELIVERY_DROPPED) &&
                int(DeliveryDeferred) == int(FEXMAC_TESTING_DELIVERY_DEFERRED) &&
                int(DeliveryDefaultAction) == int(FEXMAC_TESTING_DELIVERY_DEFAULT_ACTION));
  struct DeliveryReport {
    fexmac_testing_delivery Record {};
    DeliveryReport(int Signal, const ucontext_t* Context, bool Nested) {
      Record.signal = Signal;
      Record.nested = Nested;
      Record.pc = Context->uc_mcontext->__ss.__pc;
      Record.far = Context->uc_mcontext->__es.__far;
      Record.esr = Context->uc_mcontext->__es.__esr;
    }
    void Decided(const Decision& D) {
      Record.decision = (D.Sent ? 1 : 0) | (D.Resolved ? 2 : 0) | (D.RunAgain ? 4 : 0);
    }
    void Outcome(int What) {
      Record.outcome = What;
      if (auto Hook = TestDeliveryHook.load()) {
        Hook(&Record);
      }
    }
  };
#else
  struct DeliveryReport {
    DeliveryReport(int, const ucontext_t*, bool) {}
    void Decided(const Decision&) {}
    void Outcome(int) {}
  };
#endif

  void LibraryHandler(int Signal, siginfo_t* Info, void* RawContext) {
    pthread_once(&KeysOnce, CreateKeys);
    if (GetKey(LearningKey) != 0) {
      // The one signal fexmac_install_fault_handlers sends to its own thread: the kernel's
      // trampoline called this handler, so its return address lies in that trampoline.
      SetKey(LearningKey, 0);
      TrampolineReturn.store(reinterpret_cast<uintptr_t>(__builtin_return_address(0)), std::memory_order_relaxed);
      return;
    }
    auto* Context = static_cast<ucontext_t*>(RawContext);
    if (GetKey(OwnDepthKey) != 0) {
      DeliveryReport Report(Signal, Context, true);
      const Decision D = DecideSignal(Info, Context, true, true);
      Report.Decided(D);
      if (D.RunAgain) {
        // The fault's own signal on top of another handler call: that call runs, then the
        // instruction faults again and is decided where it happened.
        Report.Outcome(DeliveryRunAgain);
        return;
      }
      const bool Sent = D.Sent;
#ifdef FEXMAC_TESTING
      if (auto Hook = TestNestedHook.load()) {
        Hook(Signal, Sent ? 1 : 0);
      }
#endif
      if (Sent) {
        // A signal SENT to this thread while it is inside the library's own fault handling
        // (SIGSEGV and SIGBUS cannot be blocked there), or a fault inside it that the
        // kernel resolved (it merged with a sent signal, or another thread removed its
        // cause): not a fault of that code. It used to be taken for one, and the process
        // ended ("fault inside the fault handler"; round 5 gate, sent-signal.md). The
        // embedder's handler must not run here, in the middle of the library's handling
        // (it may hold the core's locks): the signal is raised again when the thread leaves
        // the library's code (LeaveOwnCode), as many times as it arrived. One taken for
        // sent by inference is raised again only if a previous handler would take it: with
        // none, raising it would end the process for a fault that went away.
        if (!D.Resolved || PreviousHasHandler(Signal)) {
          // Counted (SIGSEGV in bits 0 to 15, SIGBUS above): each is raised again.
          const uintptr_t Pending = GetKey(PendingSentKey);
          const uintptr_t Count = Signal == SIGBUS ? Pending >> 16 : Pending & 0xFFFF;
          if (Count < 0xFFFF) {
            SetKey(PendingSentKey, Pending + (Signal == SIGBUS ? 0x10000 : 1));
          }
          Report.Outcome(DeliveryDeferred);
        } else {
          Report.Outcome(DeliveryDropped);
        }
        return;
      }
      Report.Outcome(DeliveryDefaultAction);
      // A fault inside the library's own handling code. Every asynchronous signal is
      // blocked there, and the handler is installed with SA_NODEFER, so the nested fault
      // reaches here instead of hanging the thread with the signal blocked. Put the
      // default action back and return: the instruction faults again and the process dies
      // with the usual signal, where a crash report shows it.
      const auto Emulating = GetKey(EmulatingKey);
      const auto Address = reinterpret_cast<uintptr_t>(Info->si_addr);
      if (Emulating && Address + 16 >= Emulating && Address < Emulating + 32) {
        // The core was emulating a misaligned atomic and its memory became inaccessible
        // under it (see HandleMisalignedAtomic), with the split-lock lock held: end the
        // process rather than leave the emulation. (An access the protection allows now was
        // taken for resolved above; it gets here only when it keeps faulting, as a read past
        // the end of a file does.)
        WriteRaw(Signal == SIGBUS ? "fexmac: SIGBUS" : "fexmac: SIGSEGV");
        WriteRaw(": fault while emulating a misaligned atomic at address ");
        WriteHex(Address);
        WriteRaw(" (the page's protection changed under it, or it cannot be read although its protection allows it); ending the process\n");
      } else {
        WriteRaw("fexmac: fault inside the fault handler; restoring the default action\n");
      }
      SetDefaultAction(Signal);
      return;
    }
    EnterOwnCode();

#ifdef FEXMAC_TESTING
    if (auto* Fired = TestFaultFired.load()) {
      *Fired += 1;
    }
    if (auto* Page = TestFaultPage.load()) {
      *Page = 1;
    }
    if (TestLogFromHandler.load()) {
      LogMan::Msg::IFmt("test message from the fault handler");
    }
#endif

    // The one decision for this signal (recorded in Info: the previous handler's
    // fexmac_fault_access and ReportUnhandledFault read it; the handling below is given it).
    const uint64_t PCAtEntry = Context->uc_mcontext->__ss.__pc;
    DeliveryReport Report(Signal, Context, false);
    const Decision D = DecideSignal(Info, Context, false, true);
    Report.Decided(D);
    bool Sent = D.Sent;
    bool Resolved = D.Resolved;
#ifdef FEXMAC_TESTING
    // The decision is made; the handling has not started.
    if (auto Hook = TestDecidedHook.load()) {
      Hook(Info->si_addr);
    }
#endif
    if (D.RunAgain) {
      // As in the nested branch: nothing is done with the fault's own signal here.
      Report.Outcome(DeliveryRunAgain);
      LeaveOwnCode();
      return;
    }
    const bool Handled = !Sent && HandleFault(Signal, Info, Context) != 0;
    if (Handled) {
      Report.Outcome(DeliveryHandled);
      LeaveOwnCode();
      return;
    }

    // Not the library's: pass it to whatever was installed before. The library's own
    // handling ends here, before the previous handler runs.
    struct sigaction* Stored = PreviousAction(Signal);
    const bool HasHandler = PreviousHasHandler(Signal);
    const bool Ignored = !(Stored->sa_flags & SA_SIGINFO) && Stored->sa_handler == SIG_IGN;
    if (!Sent && !HasHandler && Signal == SIGBUS && UnclaimedFaultIsGone(Info, Context, PCAtEntry)) {
      // Nobody's fault any more, and nobody to hand it to: dropped below, as a signal taken
      // for sent by inference is.
      Sent = true;
      Resolved = true;
    }
    if (!Sent) {
      ReportCodeBufferOverrun(Signal, Info, Context);
    }
    if (!HasHandler && !Sent) {
      // Written while still in the library's own code.
      ReportUnhandledFault(Signal, Info, Context);
    }
    LeaveOwnCode();
    if (HasHandler) {
      Report.Outcome(DeliveryHandedOn);
      CallPrevious(Signal, Info, RawContext, Stored);
      return;
    }
    Report.Outcome(!Sent || (!Ignored && !Resolved) ? DeliveryDefaultAction : DeliveryDropped);
    if (Sent) {
      // Sent with kill() or similar. Ignored before the library: ignore it now. Default
      // before: re-send it with the default action, which ends the process as it would
      // have; the library stays installed for as long as the process lives. Except a
      // signal taken for sent by inference from a merged delivery (Resolved): it may be a
      // real fault whose cause went away, whose instruction now runs again, so it is
      // dropped rather than allowed to end the process.
      if (!Ignored && !Resolved) {
        SetDefaultAction(Signal);
        pthread_kill(pthread_self(), Signal);
      }
      return;
    }
    // A real fault cannot be ignored: let it happen again with the default action, so the
    // process dies with the usual signal.
    SetDefaultAction(Signal);
  }

  // The handling of a signal decided to be a fault (not sent, not to be run again): the
  // fixed sequence of checks at the top of this file. Returns non-zero when the fault was
  // the core's or the guest's and is dealt with.
  int HandleFault(int signal, siginfo_t* info, ucontext_t* Context) {
    // A read of guest code by the translator (FEXCore::Utils::GuardedCopy) from memory made
    // inaccessible meanwhile, on any thread: the read fails, and the translator treats the
    // bytes as not executable (a guest fetch fault). Nothing to undo: the loads hold nothing.
    if (FEXCore::Utils::IsGuardedCopyFault(Context->uc_mcontext->__ss.__pc)) {
      // Unless the access works now: then nothing failed. The signal was a SIGBUS sent to the
      // thread that merged with a fault the kernel resolved (a page-in of the guest's code),
      // or the memory came back in between; the copy's instruction just runs again. Failing
      // the read for it made the translator build, and keep until the code was invalidated,
      // a translation that raises a fetch fault at code that is there (round 5 gate, third
      // review, (a)). A read that really cannot be done fails at once, as before.
      if (reinterpret_cast<uint64_t>(info->si_addr) == Context->uc_mcontext->__es.__far && AccessWorksNow(Context)) {
        return 1;
      }
      Context->uc_mcontext->__ss.__pc = FEXCore::Utils::GuardedCopyFixupAddress();
      return 1;
    }
    // Only faults on a host thread that is running guest code can be the core's.
    auto* Current = GetCurrentThread();
    if (!Current) {
      return 0;
    }
    auto* Thread = Current->Thread;

    // macOS keeps x0 to x28 in an array followed directly by the frame pointer (x29),
    // link register (x30) and stack pointer, so the array serves as x0 to x31 for the
    // core's helpers.
    static_assert(offsetof(__darwin_arm_thread_state64, __fp) == 29 * sizeof(uint64_t));
    static_assert(offsetof(__darwin_arm_thread_state64, __lr) == 30 * sizeof(uint64_t));
    static_assert(offsetof(__darwin_arm_thread_state64, __sp) == 31 * sizeof(uint64_t));

    pthread_once(&KeysOnce, CreateKeys);
    if (GetKey(EmulatingKey) != 0) {
      // A fault inside the core's emulation of a misaligned atomic, with its split-lock
      // lock held (only possible if the embedder changed the page's protection directly at
      // that moment; see HandleMisalignedAtomic). It must not reach the host's handler,
      // which might leave it with siglongjmp and the lock held: every later split locked
      // operation would then spin forever. End the process instead: claim it and let it
      // fault again with the default action.
      WriteRaw("fexmac: fault while emulating a misaligned atomic (the page's protection changed under it); "
                       "ending the process\n");
      SetDefaultAction(signal);
      return 1;
    }
    EnterOwnCode();

    const auto Kind = ClassifyFault(Context);
    // A fault on a back-patch stub's access (ArchHelpers/Arm64.cpp: a misaligned ordered
    // access is run from a 16-byte stub outside its block once it has faulted) is handled
    // as the fault of the access the stub stands for: same registers, same address, and
    // that pc is in its block, where the guest state is found. Put back if not handled AND
    // the context was left as it was: a fault handed to the embedder (DeliverToEmbedder)
    // also returns 0, with the context made to return into the library's resume trampoline,
    // which must stay (round 5 integration: putting the pc back there left the thread in the
    // middle of its block, marked as in the embedder's handler for good).
    const uint64_t InterruptedPC = Context->uc_mcontext->__ss.__pc;
    uint64_t HandledPC = InterruptedPC;
    if (Kind.Kind == FaultKind::Access && Thread->CTX->IsAddressInCodeBuffer(Thread, InterruptedPC)) {
      if (const auto Site = FEXCore::ArchHelpers::Arm64::BackPatchStubSite(Thread, InterruptedPC)) {
        Context->uc_mcontext->__ss.__pc = *Site;
        HandledPC = *Site;
      }
    }
    int Handled = 0;
    if (HandleScratchBufferOverflow(Current, Kind, info, Context) || HandleCallRetStackGuard(Current, Kind, info, Context) ||
        HandleInterruptPage(Current, Kind, info, Context)) {
      Handled = 1;
    } else if (LeftToEmbedder(Current, Kind, info, Context)) {
      DeliverToEmbedder(Current, Kind, Context);
      Handled = 0;
    } else {
  #ifdef FEXMAC_TESTING
      // Between the first look at the embedder's limit and the handling that follows.
      if (auto Hook = TestFaultHook.load()) {
        Hook(info->si_addr);
      }
  #endif
      if (HandleMisalignedAtomic(Current, Kind, info, Context) || HandleCodeWrite(Current, Kind, info, Context) ||
          HandleGuestMemoryFault(Current, signal, Kind, info, Context)) {
        Handled = 1;
      }
    }
    if (!Handled && Context->uc_mcontext->__ss.__pc == HandledPC) {
      Context->uc_mcontext->__ss.__pc = InterruptedPC;
    }

    LeaveOwnCode();
    return Handled;
  }
} // namespace

bool IsEmbedderFaultResume(uint64_t PC) {
  return PC == reinterpret_cast<uint64_t>(&EmbedderFaultTrampoline);
}

bool InFaultHandling() {
  pthread_once(&KeysOnce, CreateKeys);
  return GetKey(OwnDepthKey) != 0;
}
} // namespace fexmac

extern "C" {

int fexmac_handle_fault(int signal, siginfo_t* info, void* ucontext) {
  if ((signal != SIGBUS && signal != SIGSEGV) || !info || !ucontext) {
    return 0;
  }
  auto* Context = static_cast<ucontext_t*>(ucontext);
  // Way 2: the host handler's first look at this delivery. Decided here, afresh (see "One
  // decision per signal"), and recorded in *info for fexmac_fault_access.
  const fexmac::Decision D = fexmac::DecideSignal(info, Context, false, false);
  if (D.Sent) {
    // A signal sent to the thread is never one of the core's faults, whatever the syndrome
    // in its context says.
    return 0;
  }
  if (D.RunAgain) {
    // The fault's own signal, delivered on top of another handler call that has not
    // started: nothing to do, and nothing for the host's handler to do either. That call
    // runs, the instruction faults again, and that delivery is handled.
    return 1;
  }
  return fexmac::HandleFault(signal, info, Context);
}

int fexmac_fault_access(int signal, const siginfo_t* info, const void* ucontext) {
  if ((signal != SIGBUS && signal != SIGSEGV) || !info || !ucontext) {
    return 0;
  }
  const auto* Context = static_cast<const ucontext_t*>(ucontext);
  const fexmac::Decision D = fexmac::LookUpSignal(info, Context);
  if (D.Sent || D.RunAgain) {
    return 0;
  }
  auto* Current = fexmac::GetCurrentThread();
  const uint64_t PC = Context->uc_mcontext->__ss.__pc;
  // A fault handed to the embedder: the context returns into the library's resume point
  // (DeliverToEmbedder); the faulting instruction's kind was kept.
  if (Current && Current->InEmbedderFault.load(std::memory_order_seq_cst) != 0 && fexmac::IsEmbedderFaultResume(PC)) {
    return Current->EmbedderFaultWrite ? FEXMAC_ACCESS_WRITE : FEXMAC_ACCESS_READ;
  }
  if (!Current || !Current->Thread->CTX->IsAddressInCodeBuffer(Current->Thread, PC)) {
    return 0;
  }
  const auto Kind = fexmac::ClassifyFault(const_cast<ucontext_t*>(Context));
  if (Kind.Kind != fexmac::FaultKind::Access && Kind.Kind != fexmac::FaultKind::Alignment) {
    return 0;
  }
  return fexmac::IsWriteFault(Kind, PC) ? FEXMAC_ACCESS_WRITE : FEXMAC_ACCESS_READ;
}

fexmac_result fexmac_install_fault_handlers(void) {
  if (fexmac::Installed.exchange(true)) {
    return FEXMAC_OK;
  }
  // Create the per-thread keys now rather than inside the first signal, and read the main
  // thread's stack top (InMainStackRange) outside a signal handler.
  (void)fexmac::GetCurrentThread();
  pthread_once(&fexmac::KeysOnce, fexmac::CreateKeys);
  (void)fexmac::InMainStackRange(0);

  struct sigaction Action {};
  Action.sa_sigaction = fexmac::LibraryHandler;
  // SA_NODEFER: see LibraryHandler. SA_ONSTACK: use the host's alternate signal stack if
  // it has one, so a fault on an exhausted stack can still be reported.
  Action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigfillset(&Action.sa_mask);
  for (int Signal : fexmac::SynchronousSignals) {
    sigdelset(&Action.sa_mask, Signal);
  }
  if (sigaction(SIGBUS, &Action, &fexmac::PreviousBusAction) != 0 || sigaction(SIGSEGV, &Action, &fexmac::PreviousSegvAction) != 0) {
    fexmac::Installed.store(false);
    return FEXMAC_ERROR_UNSUPPORTED;
  }
  // Learn where the kernel's signal trampoline is (HandlerCallAt): one SIGBUS sent to this
  // thread, which the library's handler takes for that and nothing else sees. It is delivered
  // before pthread_kill returns. Not sent if this thread has SIGBUS blocked (it would arrive
  // later, as an ordinary signal): the trampoline then stays unknown, as with way 2.
  sigset_t Blocked;
  if (pthread_sigmask(SIG_BLOCK, nullptr, &Blocked) == 0 && !sigismember(&Blocked, SIGBUS)) {
    fexmac::SetKey(fexmac::LearningKey, 1);
    pthread_kill(pthread_self(), SIGBUS);
    fexmac::SetKey(fexmac::LearningKey, 0);
  }
  return FEXMAC_OK;
}

#ifdef FEXMAC_TESTING
// Tests: IsSentSignal on a signal context the test builds (it reads the instruction at
// the context's pc), for decoding cases that cannot be executed on this host.
int fexmac_testing_is_sent_signal(const siginfo_t* info, const void* ucontext) {
  return fexmac::IsSentSignal(info, static_cast<const ucontext_t*>(ucontext)) ? 1 : 0;
}

// Tests: the decision the library's handler makes for a signal that arrives while the thread
// is inside its own fault handling (nested), never recorded.
int fexmac_testing_is_sent_signal_nested(const siginfo_t* info, const void* ucontext) {
  return fexmac::ClassifySignal(info, static_cast<const ucontext_t*>(ucontext), true).Sent ? 1 : 0;
}

// Tests: the whole decision for a signal (bit 0 sent, bit 1 resolved), outside (nested 0) or
// inside (1) the library's handling: fexmac_testing_classify never records and reads no
// record; fexmac_testing_decide decides as the library's own handler does and records.
int fexmac_testing_classify(const siginfo_t* info, const void* ucontext, int nested) {
  const fexmac::Decision D = fexmac::ClassifySignal(info, static_cast<const ucontext_t*>(ucontext), nested != 0);
  return (D.Sent ? 1 : 0) | (D.Resolved ? 2 : 0) | (D.RunAgain ? 4 : 0);
}
int fexmac_testing_decide(siginfo_t* info, void* ucontext, int nested) {
  const fexmac::Decision D = fexmac::DecideSignal(info, static_cast<ucontext_t*>(ucontext), nested != 0, true);
  return (D.Sent ? 1 : 0) | (D.Resolved ? 2 : 0) | (D.RunAgain ? 4 : 0);
}

void fexmac_testing_fault_inside_handler(int enable, volatile uint32_t* fired) {
  fexmac::TestFaultFired.store(enable ? fired : nullptr);
  if (!enable) {
    fexmac::TestFaultPage.store(nullptr);
    return;
  }
  void* Page = ::mmap(nullptr, FEXCore::Utils::FEX_HOST_PAGE_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Page != MAP_FAILED) {
    fexmac::TestFaultPage.store(static_cast<volatile uint32_t*>(Page));
  }
}

void fexmac_testing_protect_before_emulation(void* page) {
  fexmac::TestProtectBeforeEmulation.store(page);
}

void fexmac_testing_set_misaligned_early_hook(void (*hook)(void)) {
  fexmac::TestMisalignedEarlyHook.store(hook);
}

void fexmac_testing_set_misaligned_hook(void (*hook)(void)) {
  fexmac::TestMisalignedHook.store(hook);
}

void fexmac_testing_log_from_fault_handler(int enable) {
  fexmac::TestLogFromHandler.store(enable != 0);
}

void fexmac_testing_log(const char* message) {
  LogMan::Msg::IFmt("{}", message);
}

void fexmac_testing_set_not_code_protected_hook(void (*hook)(void* fault_address)) {
  fexmac::TestNotCodeProtectedHook.store(hook);
}

void fexmac_testing_set_classify_hook(void (*hook)(void* fault_address)) {
  fexmac::TestClassifyHook.store(hook);
}

void fexmac_testing_set_fault_hook(void (*hook)(void* fault_address)) {
  fexmac::TestFaultHook.store(hook);
}

void fexmac_testing_set_decided_hook(void (*hook)(void* fault_address)) {
  fexmac::TestDecidedHook.store(hook);
}

void fexmac_testing_set_nested_hook(void (*hook)(int signal, int deferred)) {
  fexmac::TestNestedHook.store(hook);
}

void fexmac_testing_set_delivery_hook(void (*hook)(const fexmac_testing_delivery* delivery)) {
  fexmac::TestDeliveryHook.store(hook);
}

uint64_t fexmac_testing_signal_trampoline(void) {
  return fexmac::TrampolineReturn.load();
}

void fexmac_testing_no_safe_point_for_embedder_faults(int mode) {
  fexmac::TestNoSafePointForEmbedder.store(mode);
}

void fexmac_testing_no_code_write_recheck(int mode) {
  fexmac::TestNoCodeWriteRecheck.store(mode);
}
#endif

} // extern "C"
