// SPDX-License-Identifier: MIT
//
// fexmac: the guest memory map the embedder describes, instruction-fetch ranges for the
// translator, and self-modifying-code detection by write-protecting translated pages.
// See "Guest memory" in fexmac.h and docs/macOS-embedding-interface.md.
//
// How a guest write to translated code is handled (SMCCHECKS mtrack):
//  1. The core translates a block and reports each 4K guest page it read code from
//     (MarkGuestExecutableRange, under the core's invalidation lock, shared). If the guest
//     page is writable, the library removes host write access from its 16K host page.
//  2. A guest store to that host page faults. The fault handler (Faults.cpp) writes the
//     guest state back from the host context, with rip at the storing instruction, and
//     returns from the signal into a trampoline instead of the faulting code.
//  3. The trampoline runs in ordinary context, on the dispatcher's stack, and calls
//     ResolveCodeWrite: it takes the context's thread lock and the core's invalidation
//     lock exclusively, gives the host page its write access back and discards the
//     translations of the whole host page for every thread. No lock is taken in the
//     signal handler, so the interrupted code cannot be holding one it needs: it was
//     translated guest code, which holds none.
//  4. The trampoline re-enters the dispatcher at its fill-state entry with the
//     single-instruction flag set, so the storing instruction is translated and run on
//     its own: a block that writes into itself never runs the stale rest of itself, and
//     because single-instruction translations do not report code pages, the page is not
//     protected again before the store is done (otherwise the store would fault forever).
//     The next block translated from the page protects it again.
#include <FEXCore/Utils/GuardedCopy.h>
#include "Internal.h"
#ifdef FEXMAC_TESTING
#include "fexmac_testing.h"
#endif

#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <optional>
#include <cstring>
#include <signal.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

namespace fexmac {

std::atomic<fexmac_context*> ProcessContext {};

bool GuestMemory::Initialize() {
  void* Table = ::mmap(nullptr, ChunkCount * sizeof(std::atomic<uint8_t*>), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Table == MAP_FAILED) {
    return false;
  }
  Chunks = static_cast<std::atomic<uint8_t*>*>(Table);
  return true;
}

GuestMemory::~GuestMemory() {
  if (!Chunks) {
    return;
  }
  for (size_t i = 0; i < ChunkCount; ++i) {
    if (auto* Chunk = Chunks[i].load(std::memory_order_relaxed)) {
      ::munmap(Chunk, ChunkBytes);
    }
  }
  ::munmap(Chunks, ChunkCount * sizeof(std::atomic<uint8_t*>));
}

uint8_t* GuestMemory::Chunk(uint64_t Address, bool Create) {
  if (!Chunks || Address >= AddressLimit) {
    return nullptr;
  }
  auto& Slot = Chunks[Address >> ChunkShift];
  uint8_t* Chunk = Slot.load(std::memory_order_acquire);
  if (!Chunk && Create) {
    // Made by whoever needs it first: the library under Mutex, or fexmac_memory_limit on
    // any thread or in a signal handler (an anonymous mmap is a system call that takes no
    // user-space lock). The loser of the race unmaps its copy.
    void* Memory = ::mmap(nullptr, ChunkBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Memory == MAP_FAILED) {
      return nullptr;
    }
    uint8_t* Expected = nullptr;
    if (Slot.compare_exchange_strong(Expected, static_cast<uint8_t*>(Memory), std::memory_order_acq_rel)) {
      Chunk = static_cast<uint8_t*>(Memory);
    } else {
      ::munmap(Memory, ChunkBytes);
      Chunk = Expected;
    }
  }
  return Chunk;
}

const uint8_t* GuestMemory::ChunkIfAny(uint64_t Address) const {
  if (!Chunks || Address >= AddressLimit) {
    return nullptr;
  }
  return Chunks[Address >> ChunkShift].load(std::memory_order_acquire);
}

uint8_t GuestMemory::Page(uint64_t Address) const {
  const uint8_t* Chunk = ChunkIfAny(Address);
  if (!Chunk) {
    return 0;
  }
  const size_t Index = (Address & ((1ULL << ChunkShift) - 1)) / GuestPage;
  return __atomic_load_n(&Chunk[Index], __ATOMIC_ACQUIRE);
}

uint8_t GuestMemory::HostBits(uint64_t Address) const {
  const uint8_t* Chunk = ChunkIfAny(Address);
  if (!Chunk) {
    return 0;
  }
  const size_t Index = (Address & ((1ULL << ChunkShift) - 1)) / HostPage;
  return __atomic_load_n(&Chunk[GuestBytesPerChunk + Index], __ATOMIC_ACQUIRE);
}

bool GuestMemory::CodeProtected(uint64_t Address) const {
  return HostBits(Address) & HostCodeProtected;
}

void GuestMemory::ResetInForkChild() {
  // The child has one thread, the one that forked: a page lock word, or a count of
  // changes or emulations in progress, inherited from a thread the child does not have
  // would make every later protection change on that page wait for ever (review of 1b,
  // D7). Nothing in the child holds them.
  Appliers.store(0, std::memory_order_seq_cst);
  Emulations.store(0, std::memory_order_seq_cst);
  ProtectionChanges.store(0, std::memory_order_seq_cst);
  for (auto& Slot : ActiveChanges) {
    Slot.store(0, std::memory_order_seq_cst);
  }
  if (!Chunks) {
    return;
  }
  for (size_t i = 0; i < ChunkCount; ++i) {
    if (auto* Chunk = Chunks[i].load(std::memory_order_relaxed)) {
      auto* Locks = reinterpret_cast<uint32_t*>(Chunk + PageLockOffset);
      for (size_t Page = 0; Page < (1ULL << ChunkShift) / HostPage; ++Page) {
        __atomic_store_n(&Locks[Page], __atomic_load_n(&Locks[Page], __ATOMIC_RELAXED) & ~1U, __ATOMIC_RELEASE);
      }
    }
  }
}

uint32_t GuestMemory::PageGeneration(uint64_t Address) const {
  const uint8_t* Chunk = ChunkIfAny(Address);
  if (!Chunk) {
    return 0;
  }
  const size_t Index = (Address & ((1ULL << ChunkShift) - 1)) / HostPage;
  return __atomic_load_n(reinterpret_cast<const uint32_t*>(Chunk + PageLockOffset) + Index, __ATOMIC_SEQ_CST);
}

uint32_t* GuestMemory::PageLock(uint64_t HostPageAddress) {
  uint8_t* Chunk = this->Chunk(HostPageAddress, true);
  if (!Chunk) {
    return nullptr;
  }
  const size_t Index = (HostPageAddress & ((1ULL << ChunkShift) - 1)) / HostPage;
  return reinterpret_cast<uint32_t*>(Chunk + PageLockOffset) + Index;
}

bool GuestMemory::SetHostBits(uint64_t HostPageAddress, uint8_t Set, uint8_t Clear) {
  uint8_t* Chunk = this->Chunk(HostPageAddress, true);
  if (!Chunk) {
    return false;
  }
  const size_t Index = (HostPageAddress & ((1ULL << ChunkShift) - 1)) / HostPage;
  uint8_t* Byte = &Chunk[GuestBytesPerChunk + Index];
  // One atomic step, so that no reader sees half of it.
  uint8_t Old = __atomic_load_n(Byte, __ATOMIC_SEQ_CST);
  while (!__atomic_compare_exchange_n(Byte, &Old, static_cast<uint8_t>((Old & ~Clear) | Set), true, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
  }
  // The bits QueryGuestExecutableRange reads: translators look their range up again (a
  // page moves to byte checks only at a code write, rarely; its write protection changes
  // at code writes and the first translation from it).
  const uint8_t Changed = Old ^ ((Old & ~Clear) | Set);
  if (Changed & (HostLimitNoRead | HostSMCChecked | HostCodeProtected)) {
    RangeEpoch.fetch_add(1, std::memory_order_seq_cst);
  }
  return true;
}

#ifdef FEXMAC_TESTING
// fexmac_testing_set_apply_hook: called by Apply between computing a protection and
// applying it (the moment another change would make it stale without the page lock).
std::atomic<void (*)(uint64_t, void*)> TestApplyHook {};
std::atomic<void*> TestApplyHookData {};
std::atomic<bool> TestApplyNoLock {};
#endif

// A page lock word: bit 0 the lock, the bits above the page's protection generation,
// raised by 2 at every unlock (after the mprotect it guarded).
static void LockPageWord(uint32_t* Lock) {
  for (;;) {
    uint32_t Word = __atomic_load_n(Lock, __ATOMIC_RELAXED) & ~1U;
    if (__atomic_compare_exchange_n(Lock, &Word, Word | 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      return;
    }
    sched_yield();
  }
}
static void UnlockPageWord(uint32_t* Lock) {
  __atomic_store_n(Lock, (__atomic_load_n(Lock, __ATOMIC_RELAXED) & ~1U) + 2, __ATOMIC_RELEASE);
}

int GuestMemory::Apply(uint64_t HostPageAddress, bool BlockSignals, bool Releasing) {
  uint32_t* Lock = PageLock(HostPageAddress);
  if (!Lock) {
    return -1;
  }
  // Asynchronous signals stay blocked while the page lock is held, so that no signal
  // handler (an embedder's limit call) can interrupt its holder on this thread and wait
  // for it for ever; nothing in here can fault. The lock is held for one computation and
  // one mprotect. (Callers that block them already pass false.)
  sigset_t Block, Old;
  if (BlockSignals) {
    sigfillset(&Block);
    for (int Signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS}) {
      sigdelset(&Block, Signal);
    }
    pthread_sigmask(SIG_BLOCK, &Block, &Old);
  }
  // No reduction lands between a misaligned atomic's access check and its emulation
  // (Faults.cpp, HandleMisalignedAtomic): emulations in progress are waited for, new ones
  // back off while ProtectionChanges is raised. A call from a signal handler that
  // interrupted this thread's own fault handling (way 2 hosts whose handlers do not block
  // signals) cannot wait for it.
  ProtectionChanges.fetch_add(1, std::memory_order_seq_cst);
  if (!InFaultHandling()) {
    while (Emulations.load(std::memory_order_seq_cst) != 0) {
      sched_yield();
    }
  }
#ifdef FEXMAC_TESTING
  const bool UseLock = !TestApplyNoLock.load();
#else
  constexpr bool UseLock = true;
#endif
  if (UseLock) {
    LockPageWord(Lock);
  }
  // Computed from the page's state as it is now, under the lock: every change made to the
  // state before this point is in it, and no other applier's mprotect can land between
  // this computation and this mprotect. The caller changed the state before calling, so
  // the last mprotect on a page is always computed from its latest state, and a
  // protection is never wider than the state allows at any moment after a call that
  // narrowed it returned.
  int Prot = HostProtection(HostPageAddress);
  if (Prot < 0 && Releasing) {
    Prot = PROT_NONE;
  }
#ifdef FEXMAC_TESTING
  if (auto Hook = TestApplyHook.load()) {
    Hook(HostPageAddress, TestApplyHookData.load());
  }
#endif
  // A released page is the embedder's (another mapping may be there): left alone.
  const int Result = Prot < 0 ? 0 : ::mprotect(reinterpret_cast<void*>(HostPageAddress), HostPage, Prot);
  if (UseLock) {
    UnlockPageWord(Lock);
  } else {
    __atomic_fetch_add(Lock, 2, __ATOMIC_SEQ_CST);
  }
  ProtectionChanges.fetch_sub(1, std::memory_order_seq_cst);
  if (BlockSignals) {
    pthread_sigmask(SIG_SETMASK, &Old, nullptr);
  }
  return Result;
}

int GuestMemory::ApplyRange(uint64_t Start, uint64_t End) {
  // As Apply, for many host pages at once (a large limit), in batches of at most
  // ApplyBatch pages: every page's lock of a batch is taken in address order (single-page
  // appliers never wait while holding one, and every multi-page applier takes them in the
  // same order, so nobody waits for ever), each page's protection computed under its
  // lock, runs of equal protection applied with one mprotect each, and the batch's locks
  // released: a lock is never held across more than one batch's mprotects (review of 1b,
  // D7). A run whose mprotect fails (part of it is not mapped) is applied page by page, so
  // that every page that is mapped gets its protection (D4); the result is -1 if any page
  // could not be changed. The caller has blocked the asynchronous signals.
  constexpr uint64_t ApplyBatch = 64;
  ProtectionChanges.fetch_add(1, std::memory_order_seq_cst);
  if (!InFaultHandling()) {
    while (Emulations.load(std::memory_order_seq_cst) != 0) {
      sched_yield();
    }
  }
#ifdef FEXMAC_TESTING
  const bool UseLock = !TestApplyNoLock.load();
#else
  constexpr bool UseLock = true;
#endif
  int Result = 0;
  const auto Protect = [&](uint64_t From, uint64_t To, int Prot) {
    if (::mprotect(reinterpret_cast<void*>(From), To - From, Prot) == 0) {
      return;
    }
    for (uint64_t Page = From; Page < To; Page += HostPage) {
      if (::mprotect(reinterpret_cast<void*>(Page), HostPage, Prot) != 0) {
        Result = -1;
      }
    }
  };
  for (uint64_t BatchStart = Start; BatchStart < End; BatchStart += ApplyBatch * HostPage) {
    const uint64_t BatchEnd = std::min(End, BatchStart + ApplyBatch * HostPage);
    for (uint64_t Page = BatchStart; Page < BatchEnd && UseLock; Page += HostPage) {
      if (uint32_t* Lock = PageLock(Page)) {
        LockPageWord(Lock);
      }
    }
    uint64_t RunStart = BatchStart;
    int RunProt = -1;
    for (uint64_t Page = BatchStart; Page <= BatchEnd; Page += HostPage) {
      const int Prot = Page < BatchEnd ? HostProtection(Page) : -2;
      if (Prot != RunProt) {
        if (RunProt >= 0) {
          Protect(RunStart, Page, RunProt);
        }
        RunStart = Page;
        RunProt = Prot;
      }
    }
    for (uint64_t Page = BatchStart; Page < BatchEnd; Page += HostPage) {
      if (uint32_t* Lock = PageLock(Page)) {
        if (UseLock) {
          UnlockPageWord(Lock);
        } else {
          __atomic_fetch_add(Lock, 2, __ATOMIC_SEQ_CST);
        }
      }
    }
  }
  ProtectionChanges.fetch_sub(1, std::memory_order_seq_cst);
  return Result;
}

bool GuestMemory::SetPages(uint64_t Address, uint64_t Size, uint8_t Value) {
  for (uint64_t Page = Address; Page < Address + Size; Page += GuestPage) {
    uint8_t* Chunk = this->Chunk(Page, true);
    if (!Chunk) {
      return false;
    }
    __atomic_store_n(&Chunk[(Page & ((1ULL << ChunkShift) - 1)) / GuestPage], Value, __ATOMIC_RELEASE);
  }
  RangeEpoch.fetch_add(1, std::memory_order_seq_cst);
  return true;
}

void GuestMemory::SetCodeProtected(uint64_t HostPageAddress, bool Value) {
  SetHostBits(HostPageAddress, Value ? HostCodeProtected : 0, Value ? HostCodeWriteAllowed : (HostCodeProtected | HostCodeWriteAllowed));
}

bool GuestMemory::HasCode(uint64_t HostPageAddress) const {
  return HostBits(HostPageAddress) & HostHasCode;
}

void GuestMemory::SetHasCode(uint64_t HostPageAddress, bool Value) {
  uint8_t* Chunk = this->Chunk(HostPageAddress, true);
  if (!Chunk) {
    return;
  }
  // Not part of the protection.
  uint8_t* Byte = &Chunk[GuestBytesPerChunk + (HostPageAddress & ((1ULL << ChunkShift) - 1)) / HostPage];
  if (Value) {
    __atomic_fetch_or(Byte, HostHasCode, __ATOMIC_SEQ_CST);
  } else {
    __atomic_fetch_and(Byte, static_cast<uint8_t>(~HostHasCode), __ATOMIC_SEQ_CST);
  }
}

bool GuestMemory::AnyMapped(uint64_t HostPageAddress) const {
  const uint64_t First = HostPageAddress & ~(HostPage - 1);
  for (uint64_t Page = First; Page < First + HostPage; Page += GuestPage) {
    if (this->Page(Page) & Mapped) {
      return true;
    }
  }
  return false;
}

bool GuestMemory::Released(uint64_t HostPageAddress) const {
  const uint64_t First = HostPageAddress & ~(HostPage - 1);
  bool Unregistered = false;
  for (uint64_t Page = First; Page < First + HostPage; Page += GuestPage) {
    const uint8_t Info = this->Page(Page);
    if (Info & Mapped) {
      return false;
    }
    Unregistered |= (Info & Unmapped) != 0;
  }
  return Unregistered;
}

int GuestMemory::HostProtection(uint64_t HostPageAddress) const {
  const uint8_t Bits = HostBits(HostPageAddress);
  if ((Bits & HostRegistered) && Released(HostPageAddress)) {
    return -1;
  }
  int Host;
  if (Bits & HostForced) {
    Host = PROT_READ | PROT_WRITE;
  } else if (!(Bits & HostRegistered)) {
    // Never registered: the library needs nothing of its own here.
    Host = PROT_READ | PROT_WRITE;
  } else {
    uint32_t Prot = 0;
    for (uint64_t Page = HostPageAddress; Page < HostPageAddress + HostPage; Page += GuestPage) {
      const uint8_t Info = this->Page(Page);
      if (Info & Mapped) {
        Prot |= Info & ProtMask;
      }
    }
    if ((Bits & HostCodeProtected) && !(Bits & HostCodeWriteAllowed)) {
      Prot &= ~FEXMAC_PROT_WRITE;
    }
    // x86 has no write-only or execute-only pages: writable or executable implies readable.
    Host = Prot ? PROT_READ : PROT_NONE;
    if (Prot & FEXMAC_PROT_WRITE) {
      Host |= PROT_WRITE;
    }
  }
  // Guest memory is never executed by the host; the translator only reads it. The
  // embedder's limit last: nothing the library needs widens it.
  if (Bits & HostLimitNoRead) {
    Host = PROT_NONE;
  } else if (Bits & HostLimitNoWrite) {
    Host &= ~PROT_WRITE;
  }
  return Host;
}

uint64_t GuestMemory::MappingIdentity(uint64_t HostPageAddress) {
  mach_vm_address_t Address = HostPageAddress;
  mach_vm_size_t Size = 0;
  natural_t Depth = 0;
  vm_region_submap_info_data_64_t Info {};
  mach_msg_type_number_t Count = VM_REGION_SUBMAP_INFO_COUNT_64;
  if (mach_vm_region_recurse(mach_task_self(), &Address, &Size, &Depth, reinterpret_cast<vm_region_recurse_info_t>(&Info), &Count) != KERN_SUCCESS ||
      Address > HostPageAddress) {
    return 0;
  }
  // The object id identifies the memory object behind the region (another mmap there
  // is another object), and is never 0 for a mapped region with an object.
  return (static_cast<uint64_t>(Info.object_id) << 1) | 1;
}

void GuestMemory::RestoreRegisteredProtections() {
  if (!Chunks) {
    return;
  }
  std::lock_guard Lock {Mutex};
  uint64_t Skipped = 0;
  // Without the library's own reasons (code write protection, forced windows): the
  // registration's protection, within the embedder's limit (which stays its own).
  const auto Restore = [&](uint64_t HostPageAddress) {
    const uint32_t ChangeSlot = BeginChange();
    SetHostBits(HostPageAddress, HostCodeWriteAllowed, HostForced);
    const auto It = MappingAtProtection.find(HostPageAddress);
    if (It == MappingAtProtection.end() || It->second != MappingIdentity(HostPageAddress)) {
      // Unmapped and replaced behind the library's back: not the library's to change.
      if (Skipped++ < 4) {
        LogMan::Msg::EFmt("fexmac: at destroy, 0x{:x} is no longer the memory the library protected (munmapped without "
                          "fexmac_memory_unmap?); its protection is left as it is",
                          HostPageAddress);
      }
    } else {
      Apply(HostPageAddress);
    }
    SetHostBits(HostPageAddress, 0, HostCodeProtected | HostCodeWriteAllowed);
    EndChange(ChangeSlot);
  };
  for (size_t i = 0; i < ChunkCount; ++i) {
    const uint8_t* Chunk = Chunks[i].load(std::memory_order_acquire);
    if (!Chunk) {
      continue;
    }
    for (size_t h = 0; h < HostBytesPerChunk; ++h) {
      if (Chunk[GuestBytesPerChunk + h] & HostCodeProtected) {
        const uint64_t HostPageAddress = (static_cast<uint64_t>(i) << ChunkShift) + h * HostPage;
        Restore(HostPageAddress);
      }
    }
  }
  for (const auto& [HostPageAddress, Count] : Forced) {
    Restore(HostPageAddress);
  }
  MappingAtProtection.clear();
  Forced.clear();
  Writers.clear();
}

namespace {
  FEXCore::Core::InternalThreadState* CallingGuestThread(fexmac_context* Context) {
    auto* Current = GetCurrentThread();
    return Current && Current->Context == Context ? Current->Thread : nullptr;
  }

  constexpr uint64_t HostPageMask = GuestMemory::HostPage - 1;

  // Holds the context's thread list, the core's invalidation lock (exclusively) and the
  // memory lock, in that order, around Fn; then discards translations of
  // [InvalidateStart, InvalidateEnd) if Fn asks for it, still holding the first two.
  // Asynchronous signals stay blocked while the locks below are held, also on a guest
  // thread (the self-modifying-code trampolines run on one, where the core's
  // signal-deferring guard does not mask them): an embedder's asynchronous handler that
  // suspended the thread or left with siglongjmp would otherwise leave every thread's
  // translation waiting for these locks.
  class AsyncSignalsBlocked {
  public:
    AsyncSignalsBlocked() {
      sigset_t Block;
      sigfillset(&Block);
      for (int Signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS}) {
        sigdelset(&Block, Signal);
      }
      pthread_sigmask(SIG_BLOCK, &Block, &Old);
    }
    ~AsyncSignalsBlocked() {
      pthread_sigmask(SIG_SETMASK, &Old, nullptr);
    }

  private:
    sigset_t Old;
  };

  template<typename F>
  void WithCodeLocked(fexmac_context* Context, bool Resync, F&& Fn) {
    AsyncSignalsBlocked Blocked;
    std::lock_guard ThreadsLock {Context->ThreadsMutex};
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Context->CTX->GetCodeInvalidationMutex(), CallingGuestThread(Context),
                                                                 InvalidationSignalMask());
    uint64_t Start = 0, End = 0;
    {
      std::lock_guard MemoryLock {Context->Memory.Mutex};
      Fn(Start, End);
    }
    // Only host pages the core translated code from need their code discarded (and the
    // threads told): a write_end, map or protect of plain data costs no invalidation.
    {
      std::lock_guard MemoryLock {Context->Memory.Mutex};
      bool AnyCode = false;
      for (uint64_t Page = Start & ~(GuestMemory::HostPage - 1); Page < End; Page += GuestMemory::HostPage) {
        if (Context->Memory.HasCode(Page)) {
          AnyCode = true;
          Context->Memory.SetHasCode(Page, false);
        }
      }
      if (Context->Memory.UntrackedCode) {
        // Code translated before memory was tracked may be anywhere: discard all of it once.
        Context->Memory.UntrackedCode = false;
        Start = 0;
        End = GuestMemory::AddressLimit;
      } else if (!AnyCode) {
        End = Start;
      }
    }
    if (End > Start) {
      InvalidateLocked(Context, Start, End - Start);
      if (Resync) {
        // Threads inside a loop of the discarded code would not leave it on their own.
        auto* Current = GetCurrentThread();
        for (auto* Thread : Context->Threads) {
          if (Thread != Current) {
            Thread->ResyncRequested.store(1);
            ProtectInterruptPage(Thread, true);
          }
        }
      }
    }
  }

  bool ValidRange(uint64_t Address, uint64_t Size) {
    return Size != 0 && (Address % GuestMemory::GuestPage) == 0 && (Size % GuestMemory::GuestPage) == 0 &&
           Address < GuestMemory::AddressLimit && Size <= GuestMemory::AddressLimit - Address;
  }
} // namespace

// Sets the guest pages of [Address, Address + Size) to Value and every host page they
// touch to its new protection, discarding those host pages' translations.
// What a guest page needs from the host's single protection for its 16K host page: no
// access (unmapped or PROT_NONE), read (R, X or RX: x86 has no execute-only pages, and
// execute permission is checked by the library per 4K page, not by the host), or read and
// write (any W). With [Address, Address + Size) set to Value, every host page the range
// touches is enforceable when its four guest pages need the same: then the host's
// protection is each one's, and the rest (mapped or not, executable or not) comes from
// the per-4K table.
static uint8_t HostNeed(uint8_t Page) {
  if (!(Page & GuestMemory::Mapped) || !(Page & GuestMemory::ProtMask)) {
    return 0;
  }
  return (Page & FEXMAC_PROT_WRITE) ? 2 : 1;
}

static bool Enforceable(const GuestMemory& Memory, uint64_t Address, uint64_t Size, uint8_t Value) {
  for (uint64_t HostPage = Address & ~HostPageMask; HostPage < Address + Size; HostPage += GuestMemory::HostPage) {
    std::optional<uint8_t> First;
    for (uint64_t Page = HostPage; Page < HostPage + GuestMemory::HostPage; Page += GuestMemory::GuestPage) {
      const uint8_t Need = HostNeed((Page >= Address && Page < Address + Size) ? Value : Memory.Page(Page));
      if (First && *First != Need) {
        return false;
      }
      First = Need;
    }
  }
  return true;
}

fexmac_result SetGuestMemory(fexmac_context* Context, uint64_t Address, uint64_t Size, uint8_t Value, bool RequireMapped, bool AllowUnenforced,
                             bool* Unenforced) {
  if (!ValidRange(Address, Size) || (Value & GuestMemory::ProtMask) != (Value & ~GuestMemory::Mapped)) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  // The library's reserved return page (fexmac_config.return_page_address) is never guest
  // memory: guest code there would be taken for the end of a guest call.
  const uint64_t Reserved = reinterpret_cast<uint64_t>(Context->ReturnPage);
  if (Reserved && Address < Reserved + GuestMemory::HostPage && Reserved < Address + Size) {
    return FEXMAC_ERROR_BUSY;
  }
  fexmac_result Result = FEXMAC_OK;
  // A host page the library write-protects for translated code loses that protection here
  // (its translations are discarded below). A thread still running one of them until its
  // next safe point could then store to its own code unseen (round 5, third review of 1b:
  // the path table). So such pages' translations are discarded and every thread asked to
  // look its code up again FIRST, with the protection kept, and the change is made once
  // every thread running translated code has passed a safe point since.
  if (Context->WriteProtectCode) {
    uint64_t Target = 0;
    bool Discarded = false;
    WithCodeLocked(Context, true, [&](uint64_t& Start, uint64_t& End) {
      auto& Memory = Context->Memory;
      uint64_t First = GuestMemory::AddressLimit, Last = 0;
      for (uint64_t HostPage = Address & ~HostPageMask; HostPage < Address + Size; HostPage += GuestMemory::HostPage) {
        if (Memory.CodeProtected(HostPage) && Memory.HasCode(HostPage)) {
          First = std::min(First, HostPage);
          Last = std::max(Last, HostPage + GuestMemory::HostPage);
        }
      }
      if (First < Last) {
        Start = First;
        End = Last;
        NotifyChanged(Context, First, Last - First);
        Target = Context->ChangeRequests.load(std::memory_order_seq_cst);
        Discarded = true;
      }
    });
    if (Discarded) {
      WaitForSafePoints(Context, GetCurrentThread(), Target, false);
    }
  }
  WithCodeLocked(Context, true, [&](uint64_t& Start, uint64_t& End) {
    auto& Memory = Context->Memory;
    if (RequireMapped) {
      for (uint64_t Page = Address; Page < Address + Size; Page += GuestMemory::GuestPage) {
        if (!(Memory.Page(Page) & GuestMemory::Mapped)) {
          Result = FEXMAC_ERROR_INVALID_ARGUMENT;
          return;
        }
      }
    }
    if (!Enforceable(Memory, Address, Size, Value)) {
      if (!AllowUnenforced) {
        // Refused, nothing changed: the embedder can choose a 16K-aligned layout, or say
        // that it accepts the host page's union protection.
        Result = FEXMAC_ERROR_UNSUPPORTED;
        return;
      }
      Memory.UnenforcedChanges.fetch_add(1, std::memory_order_relaxed);
      if (Unenforced) {
        *Unenforced = true;
      }
    }
    if (!Memory.Tracking()) {
      // Code translated before memory was tracked has no record of its pages.
      Memory.UntrackedCode = true;
    }
    // Host pages released before (see GuestMemory::Unmapped) that a guest page is mapped in
    // again: the limit and byte-check state of their earlier life does not carry over.
    fextl::vector<uint64_t> Reused;
    if (Value & GuestMemory::Mapped) {
      for (uint64_t HostPage = Address & ~HostPageMask; HostPage < Address + Size; HostPage += GuestMemory::HostPage) {
        if (Memory.Released(HostPage)) {
          Reused.push_back(HostPage);
        }
      }
    }
    if (!Memory.SetPages(Address, Size, (Value & GuestMemory::Mapped) ? Value : GuestMemory::Unmapped)) {
      Result = FEXMAC_ERROR_OUT_OF_MEMORY;
      return;
    }
    for (uint64_t HostPage : Reused) {
      Memory.SetHostBits(HostPage, 0, GuestMemory::HostLimitNoRead | GuestMemory::HostLimitNoWrite | GuestMemory::HostSMCChecked);
    }
    Memory.StartTracking();
    Start = Address & ~HostPageMask;
    End = (Address + Size + HostPageMask) & ~HostPageMask;
    for (uint64_t HostPage = Start; HostPage < End; HostPage += GuestMemory::HostPage) {
      bool Mapped = false;
      for (uint64_t Page = HostPage; Page < HostPage + GuestMemory::HostPage; Page += GuestMemory::GuestPage) {
        Mapped |= (Memory.Page(Page) & GuestMemory::Mapped) != 0;
      }
      // A host page none of whose guest pages is mapped any more becomes inaccessible
      // here, through the same wait for emulations in progress as any reduction, so an
      // embedder's munmap that follows fexmac_memory_unmap cannot land between a
      // misaligned atomic's access check and its emulation.
      // Translations of the page are discarded below, so it needs no write protection.
      // The host protection changes first and the mark after: a fault handler that finds
      // the page not marked must find the host's protection already the guest's.
      // (One owner of mprotect: the protection comes from the page's state, through
      // Apply, so that the embedder's limit applies and a concurrent limit call is not
      // overwritten.)
      const uint32_t ChangeSlot = Memory.BeginChange();
      Memory.SetHostBits(HostPage, GuestMemory::HostRegistered | GuestMemory::HostCodeWriteAllowed, 0);
      if (Memory.Apply(HostPage, false, !Mapped) != 0 && Mapped) {
        Result = FEXMAC_ERROR_UNSUPPORTED;
      }
      // Released (no guest page mapped): nothing of the library's is left on it; the limit
      // and byte checks were for the memory that was there (round 5, second review, E1).
      Memory.SetHostBits(HostPage, 0,
                         GuestMemory::HostCodeProtected | GuestMemory::HostCodeWriteAllowed |
                           (Mapped ? 0 : (GuestMemory::HostLimitNoRead | GuestMemory::HostLimitNoWrite | GuestMemory::HostSMCChecked)));
      Memory.EndChange(ChangeSlot);
    }
  });
  return Result;
}

fexmac_result WriteBegin(fexmac_context* Context, uint64_t Address, uint64_t Size, bool Begin, uint32_t Flags, uint64_t* FirstUnwritable) {
  if (Size == 0 || Address >= GuestMemory::AddressLimit || Size > GuestMemory::AddressLimit - Address ||
      (Flags & ~uint32_t {FEXMAC_WRITE_FORCE}) != 0) {
    return Size == 0 && Flags == 0 ? FEXMAC_OK : FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  if (!Context->Memory.Tracking()) {
    // Nothing registered: the memory is the embedder's own.
    return FEXMAC_OK;
  }
  const bool Force = (Flags & FEXMAC_WRITE_FORCE) != 0;
  fexmac_result Result = FEXMAC_OK;
  // An embedder's write window makes the page writable for every thread, so a guest
  // thread's store to its own code there would not fault (round 5, third review of 1b, F4;
  // with one thread too). Pages of the range holding translated guest-writable code move to
  // byte checks first, as at a code write with several threads: marked, their translations
  // discarded and every thread asked to look its code up again; the window opens only once
  // every thread running translated code has passed a safe point since.
  if (Begin && Context->WriteProtectCode) {
    uint64_t Target = 0;
    bool Moved = false;
    WithCodeLocked(Context, true, [&](uint64_t& Start, uint64_t& End) {
      auto& Memory = Context->Memory;
      uint64_t First = GuestMemory::AddressLimit, Last = 0;
      for (uint64_t HostPage = Address & ~HostPageMask; HostPage < Address + Size; HostPage += GuestMemory::HostPage) {
        bool Writable = false;
        for (uint64_t Page = HostPage; Page < HostPage + GuestMemory::HostPage; Page += GuestMemory::GuestPage) {
          const uint8_t Info = Memory.Page(Page);
          Writable |= (Info & GuestMemory::Mapped) && (Info & FEXMAC_PROT_WRITE);
        }
        if (!Writable || !Memory.HasCode(HostPage) || (Memory.HostBits(HostPage) & GuestMemory::HostSMCChecked)) {
          continue;
        }
        Memory.SetHostBits(HostPage, GuestMemory::HostSMCChecked, 0);
        Memory.SMCCheckedPages.fetch_add(1, std::memory_order_relaxed);
        First = std::min(First, HostPage);
        Last = std::max(Last, HostPage + GuestMemory::HostPage);
      }
      if (First < Last) {
        Start = First;
        End = Last;
        NotifyChanged(Context, First, Last - First);
        RaiseSMCReleaseTarget(Context);
        Target = Context->SMCReleaseTarget.load(std::memory_order_seq_cst);
        Moved = true;
      }
    });
    if (Moved) {
      WaitForSafePoints(Context, GetCurrentThread(), Target, false);
    }
  }
  WithCodeLocked(Context, !Begin, [&](uint64_t& Start, uint64_t& End) {
    auto& Memory = Context->Memory;
    Start = Address & ~HostPageMask;
    End = (Address + Size + HostPageMask) & ~HostPageMask;
    if (Begin && !Force) {
      // A write on the guest's behalf (a kernel call it makes) may only reach memory the
      // guest may write: refused, nothing changed, naming the first page it may not.
      for (uint64_t Page = Address & ~(GuestMemory::GuestPage - 1); Page < Address + Size; Page += GuestMemory::GuestPage) {
        const uint8_t Info = Memory.Page(Page);
        if (!(Info & GuestMemory::Mapped) || !(Info & FEXMAC_PROT_WRITE)) {
          if (FirstUnwritable) {
            *FirstUnwritable = Page < Address ? Address : Page;
          }
          Result = FEXMAC_ERROR_INVALID_ARGUMENT;
          Start = End = 0;
          return;
        }
      }
    }
    for (uint64_t HostPage = Start; HostPage < End; HostPage += GuestMemory::HostPage) {
      if (Begin) {
        ++Memory.Writers[HostPage];
        if (Force) {
          if (Memory.Forced[HostPage]++ == 0) {
            const uint32_t ChangeSlot = Memory.BeginChange();
            Memory.SetHostBits(HostPage, GuestMemory::HostForced, 0);
            Memory.Apply(HostPage, false);
            Memory.EndChange(ChangeSlot);
            Memory.MappingAtProtection[HostPage] = GuestMemory::MappingIdentity(HostPage);
          }
          Memory.SetCodeProtected(HostPage, false);
        } else if (Memory.CodeProtected(HostPage)) {
          const uint32_t ChangeSlot = Memory.BeginChange();
          Memory.SetHostBits(HostPage, GuestMemory::HostCodeWriteAllowed, 0);
          Memory.Apply(HostPage, false);
          Memory.SetCodeProtected(HostPage, false);
          Memory.EndChange(ChangeSlot);
        }
      } else {
        auto It = Memory.Writers.find(HostPage);
        if (It == Memory.Writers.end()) {
          Result = FEXMAC_ERROR_INVALID_ARGUMENT;
          continue;
        }
        if (--It->second == 0) {
          Memory.Writers.erase(It);
        }
        auto ForcedIt = Memory.Forced.find(HostPage);
        if (ForcedIt != Memory.Forced.end() && --ForcedIt->second == 0) {
          Memory.Forced.erase(ForcedIt);
          // Back to the guest's protection (translations of the page are discarded below,
          // so it needs no write protection now).
          const uint32_t ChangeSlot = Memory.BeginChange();
          Memory.SetHostBits(HostPage, 0, GuestMemory::HostForced | GuestMemory::HostCodeProtected);
          Memory.Apply(HostPage, false);
          Memory.EndChange(ChangeSlot);
        }
      }
    }
    // Begin: translations of these pages are no longer protected. End: code translated
    // from them during the write may have read bytes the write then changed.
  });
  return Result;
}

uint64_t SyscallHandler::ExecutableRangeEpoch() {
  return Context->Memory.RangeEpoch.load(std::memory_order_seq_cst);
}

FEXCore::HLE::ExecutableRangeInfo SyscallHandler::QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t Address) {
  auto& Memory = Context->Memory;
  if (!Memory.Tracking()) {
    // Nothing registered: any host memory the process can read is executable guest code,
    // as before. Memory it cannot read is not: the translator's reads are guarded
    // (FEXCore::Utils::GuardedCopy, undone by the fault handler), and a byte they cannot
    // read is not executable, so a guest jump to 0 or to any unmapped address is a guest
    // fetch fault (round 2 review: the process died). No kernel query (round 5 review,
    // D2). Writable stays true, as before, because the code cache key uses it.
    return {0, GuestMemory::AddressLimit, true};
  }
  // Executable for the guest, and readable for the translator: not under an embedder
  // limit that forbids reading (fexmac_memory_limit).
  const auto Executable = [&](uint64_t Page) {
    const uint8_t Info = Memory.Page(Page);
    return (Info & GuestMemory::Mapped) && (Info & FEXMAC_PROT_EXEC) && !(Memory.HostBits(Page) & GuestMemory::HostLimitNoRead);
  };
  const uint64_t Page = Address & ~(GuestMemory::GuestPage - 1);
  if (!Executable(Page)) {
    return {0, 0, false};
  }
  const bool Writable = Memory.Page(Page) & FEXMAC_PROT_WRITE;
  // A page the guest may not write on a host page another guest page makes writable
  // (FEXMAC_PROT_ALLOW_UNENFORCED, or a partial unmap): the host page is writable, and
  // translating code from this page does not write-protect it (MarkGuestExecutableRange
  // protects only for guest-writable code), so a store the guest makes to it (one x86
  // would refuse with a fault) changes the code unseen. With write protection as the
  // detection (SMCCHECKS mtrack), blocks from such a page check their bytes before every
  // instruction instead (as SMCCHECKS full does everywhere); round 4, A6.
  const auto HostWritable = [&](uint64_t Other) {
    const uint64_t HostPage = Other & ~HostPageMask;
    for (uint64_t Guest = HostPage; Guest < HostPage + GuestMemory::HostPage; Guest += GuestMemory::GuestPage) {
      const uint8_t Info = Memory.Page(Guest);
      if ((Info & GuestMemory::Mapped) && (Info & FEXMAC_PROT_WRITE)) {
        return true;
      }
    }
    return false;
  };
  // And code on a host page that a code write with more than one guest thread moved to byte
  // checks (GuestMemory::HostSMCChecked: it is not write-protected any more).
  const auto CheckCode = [&](uint64_t Other) {
    return Context->WriteProtectCode &&
           ((!(Memory.Page(Other) & FEXMAC_PROT_WRITE) && HostWritable(Other)) || (Memory.HostBits(Other) & GuestMemory::HostSMCChecked));
  };
  bool Check = CheckCode(Page);
  const uint64_t QueriedHostPage = Page & ~HostPageMask;
  // PROTECT, THEN READ (round 5, third review of 1b, F1). Guest-writable code that will be
  // translated without byte checks must be write-protected against every thread BEFORE the
  // translator reads it: a store between the read and the protection would never fault, and
  // the translation would run the old bytes for good. The translator asks this before it
  // reads any byte of the page (the decoder, the code cache's lookup), holding the core's
  // invalidation lock shared, so a code write's resolution (exclusive) cannot run between
  // this protection and the end of the translation, and discards it after. If the page
  // cannot be protected (an open write window, a failed mprotect, memory the host does not
  // let anyone read), the translation checks its bytes instead.
  if (Context->WriteProtectCode && Writable && !Check) {
    std::lock_guard MemoryLock {Memory.Mutex};
    if (!Memory.CodeProtected(QueriedHostPage)) {
      if (Memory.Writers.contains(QueriedHostPage) || !HostMayRead(QueriedHostPage, 1)) {
        Check = true;
      } else {
        const uint32_t ChangeSlot = Memory.BeginChange();
        Memory.SetCodeProtected(QueriedHostPage, true);
        if (Memory.Apply(QueriedHostPage) != 0) {
          Memory.SetCodeProtected(QueriedHostPage, false);
          Check = true;
        } else {
          Memory.MappingAtProtection[QueriedHostPage] = GuestMemory::MappingIdentity(QueriedHostPage);
        }
        Memory.EndChange(ChangeSlot);
      }
    }
  }
  // The range reaches other host pages only where translating needs no protection now:
  // pages the guest may not write, or guest-writable pages already write-protected (or
  // checked). A writable host page not yet protected is asked about (and protected) when
  // the translator reaches it.
  const auto Protected = [&](uint64_t Other) {
    return !Writable || (Other & ~HostPageMask) == QueriedHostPage || !Context->WriteProtectCode || Memory.CodeProtected(Other);
  };
  const auto Same = [&](uint64_t Other) {
    return Executable(Other) && ((Memory.Page(Other) & FEXMAC_PROT_WRITE) != 0) == Writable && CheckCode(Other) == Check && (Check || Protected(Other));
  };
  // The frontend caches the range for the block being decoded and asks again when it
  // leaves it; a few pages either way are enough for most blocks, and each costs a few
  // table reads per block.
  constexpr uint64_t Reach = 8 * GuestMemory::GuestPage;
  uint64_t Begin = Page;
  while (Begin >= GuestMemory::GuestPage && Page - Begin < Reach && Same(Begin - GuestMemory::GuestPage)) {
    Begin -= GuestMemory::GuestPage;
  }
  uint64_t End = Page + GuestMemory::GuestPage;
  while (End - Page < Reach && Same(End)) {
    End += GuestMemory::GuestPage;
  }
  // Readable in the host's own map is not asked here: the embedder may make the memory
  // inaccessible, or unmap it, at any moment without telling the library (2.4), even
  // while a block is decoded, and the translator's reads are guarded instead (see above).
  FEXCore::HLE::ExecutableRangeInfo Info {Begin, End - Begin, Writable};
  Info.CheckCode = Check;
  return Info;
}

void SyscallHandler::MarkGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t Start, uint64_t Length) {
#ifdef FEXMAC_TESTING
  CallTestMarkHook(Start, Length);
#endif
  auto& Memory = Context->Memory;
  if (!Memory.Tracking() || Length == 0) {
    return;
  }
  // Called by the core while translating, holding its invalidation lock shared, so no
  // invalidation (and no ResolveCodeWrite) runs meanwhile.
  std::lock_guard MemoryLock {Memory.Mutex};
  const uint64_t First = Start & ~HostPageMask;
  const uint64_t Last = (Start + Length - 1) & ~HostPageMask;
  for (uint64_t HostPage = First; HostPage <= Last; HostPage += GuestMemory::HostPage) {
    Memory.SetHasCode(HostPage, true);
  }
  if (!Context->WriteProtectCode) {
    return;
  }
  for (uint64_t HostPage = First; HostPage <= Last; HostPage += GuestMemory::HostPage) {
    // A page under byte checks (GuestMemory::HostSMCChecked) is not write-protected.
    if (Memory.CodeProtected(HostPage) || Memory.Writers.contains(HostPage) || (Memory.HostBits(HostPage) & GuestMemory::HostSMCChecked)) {
      continue;
    }
    bool Writable = false;
    for (uint64_t Page = std::max(HostPage, Start & ~(GuestMemory::GuestPage - 1));
         Page < HostPage + GuestMemory::HostPage && Page < Start + Length; Page += GuestMemory::GuestPage) {
      const uint8_t Info = Memory.Page(Page);
      Writable |= (Info & GuestMemory::Mapped) && (Info & FEXMAC_PROT_WRITE);
    }
    if (!Writable) {
      continue;
    }
    // Nothing was read from a page the host does not let anyone read (the core also
    // reports the page of a block that only raises an instruction fetch fault). Its
    // protection is the embedder's own change (2.4): protecting it for code would widen
    // it.
    if (!HostMayRead(HostPage, 1)) {
      continue;
    }
    // The mark first, then the protection: a fault handler that finds the page
    // read-only finds it marked.
    const uint32_t ChangeSlot = Memory.BeginChange();
    Memory.SetCodeProtected(HostPage, true);
    if (Memory.Apply(HostPage) != 0) {
      Memory.SetCodeProtected(HostPage, false);
    } else {
      Memory.MappingAtProtection[HostPage] = GuestMemory::MappingIdentity(HostPage);
    }
    Memory.EndChange(ChangeSlot);
  }
}

// The store has not run yet when this is called, and other threads may translate the
// page's old bytes meanwhile. So the page is treated as written by the embedder
// (Writers, as fexmac_memory_write_begin): it is not write-protected again, and the store
// cannot fault again however often other threads translate from it. Threads in a loop of
// the discarded code are told to look it up again now (they may never leave the loop of
// their own) and once more by FinishCodeWrite, after the store, which also discards what
// they translated meanwhile from the old bytes.
static void ReleaseSMCChecked(fexmac_thread* Thread, uint64_t HostPage);

#ifdef FEXMAC_TESTING
// fexmac_testing_set_code_write_hooks: Decided, inside the locks, once the window was
// chosen; Window, after it opened, with no lock held.
std::atomic<void (*)(uint64_t)> TestCodeWriteDecidedHook {};
std::atomic<void (*)(uint64_t)> TestCodeWriteWindowHook {};
#endif

void ResolveCodeWrite(fexmac_thread* Thread, uint64_t Address) {
  FinishCodeWrite(Thread);
  auto* Context = Thread->Context;
  const uint64_t HostPage = Address & ~HostPageMask;
  // One hold of the thread lock (WithCodeLocked) for the decision and the window (round 5,
  // third review of 1b, F7): a thread created between them would otherwise run with a
  // window that thread creation did not see (EnterMultiThreadedSMC moves only pages with an
  // open window, under the same lock).
  bool Several = false;
  WithCodeLocked(Context, true, [&](uint64_t& Start, uint64_t& End) {
    auto& Memory = Context->Memory;
    if (Context->Threads.size() > 1 || Memory.MultiThreadedSMC() || (Memory.HostBits(HostPage) & GuestMemory::HostSMCChecked)) {
      Several = true;
      return;
    }
#ifdef FEXMAC_TESTING
    if (auto Hook = TestCodeWriteDecidedHook.load()) {
      Hook(HostPage);
    }
#endif
    ++Memory.Writers[HostPage];
    // Write access first, then the mark: a fault handler that finds the page not marked
    // (HandleMisalignedAtomic, HandleCodeWrite) must find it writable (within the
    // embedder's limit: a write the limit refuses goes to the embedder first).
    const uint32_t ChangeSlot = Memory.BeginChange();
    Memory.SetHostBits(HostPage, GuestMemory::HostCodeWriteAllowed, 0);
    Memory.Apply(HostPage, false);
    Memory.SetCodeProtected(HostPage, false);
    Memory.EndChange(ChangeSlot);
    Memory.CodeWriteFaults.fetch_add(1, std::memory_order_relaxed);
    Start = HostPage;
    End = HostPage + GuestMemory::HostPage;
  });
  if (Several) {
    ReleaseSMCChecked(Thread, HostPage);
    return;
  }
#ifdef FEXMAC_TESTING
  if (auto Hook = TestCodeWriteWindowHook.load()) {
    Hook(HostPage);
  }
#endif
  Thread->PendingCodeWritePage = HostPage;
  Thread->PendingCodeWriteChecks = 2;
  ProtectInterruptPage(Thread, true);
}

#ifdef FEXMAC_TESTING
std::atomic<void (*)()> TestSMCConvertHook {};
std::atomic<void (*)(fexmac_context*)> TestPostChangeHook {};
#endif

void EnterMultiThreadedSMC(fexmac_context* Context) {
  auto& Memory = Context->Memory;
  if (!Context->WriteProtectCode || !Memory.Tracking()) {
    return;
  }
  uint64_t First = GuestMemory::AddressLimit, Last = 0;
  WithCodeLocked(Context, true, [&](uint64_t& Start, uint64_t& End) {
    // Pages write-protected for code stay so, with their translations (no checks): one of
    // them moves to byte checks only when it is written as code (ReleaseSMCChecked). What
    // a second thread could get wrong is a page writable for everyone right now: a code
    // write window of the single-threaded scheme still open (or an embedder's write
    // window). Its translations from now on check their bytes, and what was translated from
    // it is discarded.
    for (const auto& [HostPage, Count] : Memory.Writers) {
      (void)Count;
      if (!(Memory.HostBits(HostPage) & GuestMemory::HostSMCChecked)) {
        Memory.SetHostBits(HostPage, GuestMemory::HostSMCChecked, 0);
        Memory.SMCCheckedPages.fetch_add(1, std::memory_order_relaxed);
      }
      First = std::min(First, HostPage);
      Last = std::max(Last, HostPage + GuestMemory::HostPage);
    }
#ifdef FEXMAC_TESTING
    if (auto Hook = TestSMCConvertHook.load()) {
      Hook();
    }
#endif
    Start = First < Last ? First : 0;
    End = First < Last ? Last : 0;
    if (First < Last) {
      // Every thread drops what it translated from these pages and empties its call/return
      // stack at its next safe point. Inside the locks: a code write that finds a page
      // marked finds the target raised too (ReleaseSMCChecked).
      NotifyChanged(Context, First, Last - First);
      RaiseSMCReleaseTarget(Context);
    }
  });
}

void RaiseSMCReleaseTarget(fexmac_context* Context) {
  const uint64_t Target = Context->ChangeRequests.load(std::memory_order_seq_cst);
  uint64_t Old = Context->SMCReleaseTarget.load(std::memory_order_relaxed);
  while (Old < Target && !Context->SMCReleaseTarget.compare_exchange_weak(Old, Target, std::memory_order_seq_cst)) {
  }
}

// A guest store to a write-protected code page of a context with more than one guest
// thread (from ResolveCodeWrite, in ordinary context on the storing thread, holding
// nothing): the page's first code write since the context has several threads. The
// write-protection window (below) would make the page writable for every thread while this
// store runs, and a write another thread made to its own code then would go unseen (round
// 5). Instead THIS PAGE leaves write protection for good: every block translated from it
// from now on checks its bytes (GuestMemory::HostSMCChecked); pages never written as code
// keep write protection and translations without checks (round 5, second review, E3). Before it
// is made writable, every other thread running translated code must have passed a safe
// point since the translations without checks were discarded (as for
// fexmac_memory_changed_wait), so that none is still running one: its stores must fault
// until then. This thread catches up itself on every round, so two threads doing this at
// once cannot wait for each other.
static void ReleaseSMCChecked(fexmac_thread* Thread, uint64_t HostPage) {
  auto* Context = Thread->Context;
  WithCodeLocked(Context, true, [&](uint64_t& Start, uint64_t& End) {
    auto& Memory = Context->Memory;
    if (!(Memory.HostBits(HostPage) & GuestMemory::HostSMCChecked)) {
      Memory.SetHostBits(HostPage, GuestMemory::HostSMCChecked, 0);
      Memory.SMCCheckedPages.fetch_add(1, std::memory_order_relaxed);
      Start = HostPage;
      End = HostPage + GuestMemory::HostPage;
      // Inside the locks: another thread's code write to this page that finds it marked
      // (and so does not convert it again) finds the target raised too, and waits for it.
      NotifyChanged(Context, HostPage, GuestMemory::HostPage);
      RaiseSMCReleaseTarget(Context);
    }
  });
  WaitForSafePoints(Context, Thread, Context->SMCReleaseTarget.load(std::memory_order_seq_cst), true);
  WithCodeLocked(Context, false, [&](uint64_t&, uint64_t&) {
    auto& Memory = Context->Memory;
    if (Memory.CodeProtected(HostPage)) {
      const uint32_t ChangeSlot = Memory.BeginChange();
      Memory.SetCodeProtected(HostPage, false);
      Memory.Apply(HostPage, false);
      Memory.EndChange(ChangeSlot);
    }
    Memory.CodeWriteFaults.fetch_add(1, std::memory_order_relaxed);
  });
}

void FinishCodeWrite(fexmac_thread* Thread) {
  const uint64_t HostPage = Thread->PendingCodeWritePage;
  if (!HostPage) {
    return;
  }
  Thread->PendingCodeWritePage = 0;
  Thread->PendingCodeWriteChecks = 0;
  auto* Context = Thread->Context;
  WithCodeLocked(Context, true, [&](uint64_t& Start, uint64_t& End) {
    auto& Memory = Context->Memory;
    auto It = Memory.Writers.find(HostPage);
    if (It != Memory.Writers.end() && --It->second == 0) {
      Memory.Writers.erase(It);
    }
    Start = HostPage;
    End = HostPage + GuestMemory::HostPage;
  });
}

void DescribePageFault(fexmac_context* Context, fexmac_stop* Stop, uint64_t Address, uint32_t Access, int HostSignal, bool HostPermissionFault) {
  const bool Write = Access & FEXMAC_ACCESS_WRITE;
  const bool Execute = Access & FEXMAC_ACCESS_EXECUTE;
  bool Present {};
  int Signal = SIGSEGV;
  int Code {};
  const auto& Memory = Context->Memory;
  if (Memory.Tracking()) {
    const uint8_t Info = Memory.Page(Address);
    if (!(Info & GuestMemory::Mapped)) {
      Code = SEGV_MAPERR;
    } else {
      const uint32_t Prot = Info & GuestMemory::ProtMask;
      const uint32_t Needed = Execute ? FEXMAC_PROT_EXEC : Write ? FEXMAC_PROT_WRITE : FEXMAC_PROT_READ;
      if (Prot & Needed) {
        // The guest may make this access, but the host refused it: a protection the
        // library did not set (2.4: flagged, so that the embedder can tell it from a
        // fault of the guest's own making).
        Signal = SIGBUS;
        Code = BUS_ADRERR;
        Present = true;
        Stop->reserved = FEXMAC_FAULT_HOST_REFUSED;
      } else {
        Code = SEGV_ACCERR;
        // Linux reports a PROT_NONE page as not present, with SEGV_ACCERR.
        Present = Prot != 0;
      }
    }
  } else if (HostSignal == SIGSEGV) {
    // macOS raises SIGSEGV for an unmapped address and SIGBUS for a protected page.
    Code = SEGV_MAPERR;
  } else {
    Code = SEGV_ACCERR;
    Present = HostPermissionFault;
  }
  Stop->reason = FEXMAC_STOP_GUEST_FAULT;
  Stop->signal = Signal;
  Stop->si_code = Code;
  Stop->trap_number = 14;
  Stop->error_code = (Present ? FEXMAC_PF_PRESENT : 0) | (Write ? FEXMAC_PF_WRITE : 0) | FEXMAC_PF_USER | (Execute ? FEXMAC_PF_INSTRUCTION : 0);
  Stop->fault_address = Address;
  Stop->access = Access;
}


// ---- Changes behind the library's back (2.4) ----
//
// See "Guest memory changed outside the library" in fexmac.h and
// docs/macOS-foreign-memory-design.md. Everything up to ProcessChanges is
// async-signal-safe: atomics, mprotect of the threads' interrupt pages, and nothing else.

// Whether the host lets the process read the first byte of each 4K page of the range now:
// a guarded read (FEXCore::Utils::GuardedCopy, undone by the fault handler), no kernel
// query. Not in a signal handler that may run with SIGSEGV or SIGBUS blocked.
bool HostMayRead(uint64_t Address, uint64_t Size) {
  for (uint64_t Page = Address & ~(GuestMemory::GuestPage - 1); Page < Address + Size; Page += GuestMemory::GuestPage) {
    uint8_t Byte;
    if (!FEXCore::Utils::GuardedCopy(&Byte, reinterpret_cast<const void*>(std::max(Page, Address)), 1)) {
      return false;
    }
  }
  return true;
}

bool GuestCodeReadable(fexmac_context* Context, uint64_t Address, uint64_t Size) {
  const auto& Memory = Context->Memory;
  for (uint64_t Page = Address & ~(GuestMemory::GuestPage - 1); Page < Address + Size; Page += GuestMemory::GuestPage) {
    if (Memory.Tracking()) {
      const uint8_t Info = Memory.Page(Page);
      if (!(Info & GuestMemory::Mapped) || !(Info & FEXMAC_PROT_EXEC)) {
        return false;
      }
    }
    if (Memory.HostBits(Page) & GuestMemory::HostLimitNoRead) {
      return false;
    }
  }
  return HostMayRead(Address, Size);
}

bool LimitForbids(const GuestMemory& Memory, uint64_t Address, bool Write) {
  const uint8_t Bits = Memory.HostBits(Address);
  return (Bits & GuestMemory::HostLimitNoRead) || (Write && (Bits & GuestMemory::HostLimitNoWrite));
}

namespace {
  std::atomic<uint32_t> SignalSafeCallers {};

  // A pending range: first 16K host page (33 bits) and host page count (31 bits).
  constexpr unsigned CountBits = 31;
  constexpr uint64_t CountMask = (1ULL << CountBits) - 1;
  // Everything (a count too large for the field).
  constexpr uint64_t AllPending = CountMask;

  uint64_t PackRange(uint64_t First, uint64_t Pages) {
    return Pages >= CountMask ? AllPending : (First << CountBits) | Pages;
  }
  void UnpackRange(uint64_t Packed, uint64_t* Start, uint64_t* Length) {
    if (Packed == AllPending) {
      *Start = 0;
      *Length = GuestMemory::AddressLimit;
      return;
    }
    *Start = (Packed >> CountBits) * GuestMemory::HostPage;
    *Length = (Packed & CountMask) * GuestMemory::HostPage;
  }
  uint64_t MergeRanges(uint64_t A, uint64_t B) {
    if (A == AllPending || B == AllPending) {
      return AllPending;
    }
    const uint64_t FirstA = A >> CountBits, FirstB = B >> CountBits;
    const uint64_t Low = std::min(FirstA, FirstB);
    const uint64_t High = std::max(FirstA + (A & CountMask), FirstB + (B & CountMask));
    return PackRange(Low, High - Low);
  }

  // Records [Start, End) (16K pages) in a free slot, or merges it into a used one, then
  // counts the request. Lock-free.
  void PostChange(fexmac_context* Context, uint64_t Start, uint64_t End) {
    // A guest fault taken before the change (on memory the embedder remapped, say) may be
    // stale (HandleGuestMemoryFault).
    Context->Memory.ChangeGeneration.fetch_add(1, std::memory_order_seq_cst);
    Context->Memory.AnnounceGeneration.fetch_add(1, std::memory_order_seq_cst);
    const uint64_t First = Start / GuestMemory::HostPage;
    const uint64_t Last = (End + GuestMemory::HostPage - 1) / GuestMemory::HostPage;
    const uint64_t Packed = PackRange(First, Last - First);
#ifdef FEXMAC_TESTING
    // Before the range is stored (and so before the count that publishes it is raised).
    if (auto Hook = TestPostChangeHook.load()) {
      Hook(Context);
    }
#endif
    bool Stored = false;
    for (auto& Slot : Context->PendingChanges) {
      uint64_t Expected = 0;
      if (Slot.compare_exchange_strong(Expected, Packed, std::memory_order_seq_cst)) {
        Stored = true;
        break;
      }
    }
    if (!Stored) {
      auto& Slot = Context->PendingChanges[First % fexmac_context::ChangeSlots];
      uint64_t Old = Slot.load(std::memory_order_seq_cst);
      while (!Slot.compare_exchange_weak(Old, Old ? MergeRanges(Old, Packed) : Packed, std::memory_order_seq_cst)) {
      }
    }
    // After the range is in its slot: a processor that sees the count sees the range.
    Context->ChangeRequests.fetch_add(1, std::memory_order_seq_cst);
  }

  // Every guest thread of the context resynchronises at its next safe point (the
  // interrupt fault page made read-only, as fexmac_thread_request_stop does), including
  // the calling host thread's own guest thread, which a signal handler may have
  // interrupted in guest code.
  void RequestResync(fexmac_context* Context) {
    for (auto* Thread = Context->AllThreads.load(std::memory_order_acquire); Thread; Thread = Thread->NextInContext) {
      Thread->StopCallers.fetch_add(1, std::memory_order_seq_cst);
      if (!Thread->Dead.load(std::memory_order_seq_cst)) {
        Thread->ResyncRequested.store(1, std::memory_order_seq_cst);
        ProtectInterruptPage(Thread, true);
      }
      Thread->StopCallers.fetch_sub(1, std::memory_order_seq_cst);
    }
  }

  bool ValidAnyRange(uint64_t Address, uint64_t Size) {
    return Size != 0 && Address < GuestMemory::AddressLimit && Size <= GuestMemory::AddressLimit - Address;
  }
} // namespace

bool EnterSignalSafeCall(fexmac_context* Context) {
  SignalSafeCallers.fetch_add(1, std::memory_order_seq_cst);
  if (!Context || ProcessContext.load(std::memory_order_seq_cst) != Context) {
    SignalSafeCallers.fetch_sub(1, std::memory_order_seq_cst);
    return false;
  }
  return true;
}
void LeaveSignalSafeCall() {
  SignalSafeCallers.fetch_sub(1, std::memory_order_seq_cst);
}
void WaitForSignalSafeCalls() {
  while (SignalSafeCallers.load(std::memory_order_seq_cst) != 0) {
    sched_yield();
  }
}

fexmac_result NotifyChanged(fexmac_context* Context, uint64_t Address, uint64_t Size) {
  if (!EnterSignalSafeCall(Context)) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  if (!ValidAnyRange(Address, Size)) {
    LeaveSignalSafeCall();
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  PostChange(Context, Address, Address + Size);
  RequestResync(Context);
  LeaveSignalSafeCall();
  return FEXMAC_OK;
}

fexmac_result SetLimit(fexmac_context* Context, uint64_t Address, uint64_t Size, uint32_t MaxProt) {
  if (!EnterSignalSafeCall(Context)) {
    return FEXMAC_ERROR_INVALID_HANDLE;
  }
  struct Leave {
    ~Leave() {
      LeaveSignalSafeCall();
    }
  } LeaveOnReturn;
  if (!ValidAnyRange(Address, Size) || (Address % GuestMemory::HostPage) != 0 || (Size % GuestMemory::HostPage) != 0 ||
      (MaxProt & ~uint32_t {FEXMAC_PROT_READ | FEXMAC_PROT_WRITE | FEXMAC_PROT_EXEC}) != 0) {
    return FEXMAC_ERROR_INVALID_ARGUMENT;
  }
  auto& Memory = Context->Memory;
  // Only registered guest memory: the library computes a page's protection from its
  // registration, and for memory it knows nothing of, lifting a limit would give it read
  // and write whatever it had before (review of 1b, D8: read-only memory became writable).
  // Registered NOW: a guest page of every host page mapped (one whose guest pages were all
  // unmapped is the embedder's again: round 5, second review, E1).
  for (uint64_t Page = Address; Page < Address + Size; Page += GuestMemory::HostPage) {
    if (!(Memory.HostBits(Page) & GuestMemory::HostRegistered) || !Memory.AnyMapped(Page)) {
      return FEXMAC_ERROR_INVALID_ARGUMENT;
    }
  }
  uint8_t Set = 0;
  if (!(MaxProt & FEXMAC_PROT_READ)) {
    Set = GuestMemory::HostLimitNoRead | GuestMemory::HostLimitNoWrite;
  } else if (!(MaxProt & FEXMAC_PROT_WRITE)) {
    Set = GuestMemory::HostLimitNoWrite;
  }
  const uint8_t Clear = (GuestMemory::HostLimitNoRead | GuestMemory::HostLimitNoWrite) & ~Set;
  // Every table first, so that a failure changes nothing.
  for (uint64_t Page = Address; Page < Address + Size; Page = (Page | ((1ULL << GuestMemory::ChunkShift) - 1)) + 1) {
    if (!Memory.SetHostBits(Page, 0, 0)) {
      return FEXMAC_ERROR_OUT_OF_MEMORY;
    }
  }
  if (Set) {
    Memory.AnyLimit.store(true, std::memory_order_seq_cst);
  }
  fexmac_result Result = FEXMAC_OK;
  bool Readability = (Set & GuestMemory::HostLimitNoRead) != 0;
  // Asynchronous signals blocked once for the whole range (Apply's page lock needs it).
  sigset_t Block, Old;
  sigfillset(&Block);
  for (int Signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS}) {
    sigdelset(&Block, Signal);
  }
  pthread_sigmask(SIG_BLOCK, &Block, &Old);
  const uint32_t ChangeSlot = Memory.BeginChange();
  for (uint64_t Page = Address; Page < Address + Size; Page += GuestMemory::HostPage) {
    Readability |= (Memory.HostBits(Page) & GuestMemory::HostLimitNoRead) != 0;
    Memory.SetHostBits(Page, Set, Clear);
  }
  if ((Size == GuestMemory::HostPage ? Memory.Apply(Address, false) : Memory.ApplyRange(Address, Address + Size)) != 0) {
    Result = FEXMAC_ERROR_UNSUPPORTED;
  }
  Memory.EndChange(ChangeSlot);
  pthread_sigmask(SIG_SETMASK, &Old, nullptr);
  if (Readability) {
    // Whether guest code there may be read changed: translated code from memory that may
    // not be read must not run without a fetch, and the blocks that raise the fetch fault
    // must not outlive the limit.
    PostChange(Context, Address, Address + Size);
    RequestResync(Context);
  }
  return Result;
}

// In ordinary context. Discards the translations of every range announced so far, for
// every thread, and forgets the library's own write protection of translated code where
// it is no longer in place (the embedder changed the protection or the mapping).
void ProcessChanges(fexmac_context* Context) {
  AsyncSignalsBlocked Blocked;
  std::lock_guard ThreadsLock {Context->ThreadsMutex};
  auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(Context->CTX->GetCodeInvalidationMutex(), CallingGuestThread(Context),
                                                               InvalidationSignalMask());
  const uint64_t Requests = Context->ChangeRequests.load(std::memory_order_seq_cst);
  if (Context->ChangesDone.load(std::memory_order_seq_cst) >= Requests) {
    return;
  }
  uint64_t Ranges[fexmac_context::ChangeSlots][2];
  size_t Count = 0;
  for (auto& Slot : Context->PendingChanges) {
    if (const uint64_t Packed = Slot.exchange(0, std::memory_order_seq_cst)) {
      UnpackRange(Packed, &Ranges[Count][0], &Ranges[Count][1]);
      ++Count;
    }
  }
  {
    std::lock_guard MemoryLock {Context->Memory.Mutex};
    auto& Memory = Context->Memory;
    for (size_t i = 0; i < Count; ++i) {
      const uint64_t Start = Ranges[i][0];
      const uint64_t End = std::min(Start + Ranges[i][1], GuestMemory::AddressLimit);
      for (uint64_t Page = Start; Page < End;) {
        if (!Memory.HasTable(Page)) {
          // No table for this 1GB region: nothing of the library's there.
          Page = (Page | ((1ULL << GuestMemory::ChunkShift) - 1)) + 1;
          continue;
        }
        if (Memory.HasCode(Page)) {
          Memory.SetHasCode(Page, false);
        }
        if (Memory.CodeProtected(Page)) {
          // Still the library's protection on the same memory? Then it stays (the page's
          // code is discarded below; a guest write is still detected). Otherwise the
          // embedder changed it: the library no longer protects this page, and its next
          // translation from it protects it again. The host's protection is compared with
          // the page's state only while no limit call is applying one (the library's own
          // changes cannot run now: this holds the invalidation lock exclusively), or an
          // embedder's limit half applied would look like a raw change.
          while (Memory.Appliers.load(std::memory_order_seq_cst) != 0) {
            sched_yield();
          }
          mach_vm_address_t Region = Page;
          mach_vm_size_t RegionSize = 0;
          vm_region_basic_info_data_64_t Info {};
          mach_msg_type_number_t InfoCount = VM_REGION_BASIC_INFO_COUNT_64;
          mach_port_t Object = MACH_PORT_NULL;
          const bool Mapped = mach_vm_region(mach_task_self(), &Region, &RegionSize, VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&Info),
                                             &InfoCount, &Object) == KERN_SUCCESS &&
                              Region <= Page;
          const auto It = Memory.MappingAtProtection.find(Page);
          const bool SameMapping = It != Memory.MappingAtProtection.end() && It->second == GuestMemory::MappingIdentity(Page);
          if (!Mapped || !SameMapping || static_cast<int>(Info.protection & (VM_PROT_READ | VM_PROT_WRITE)) != Memory.HostProtection(Page)) {
            Memory.SetCodeProtected(Page, false);
            if (It != Memory.MappingAtProtection.end()) {
              Memory.MappingAtProtection.erase(It);
            }
          }
        }
        // The embedder's limit is its stated intent for the address: memory it remapped
        // there (and announced) gets it again (review of 1b, D5). Asynchronous signals are
        // blocked here already.
        if (Memory.HostBits(Page) & (GuestMemory::HostLimitNoRead | GuestMemory::HostLimitNoWrite)) {
          const uint32_t ChangeSlot = Memory.BeginChange();
          Memory.Apply(Page, false);
          Memory.EndChange(ChangeSlot);
        }
        Page += GuestMemory::HostPage;
      }
    }
  }
  for (size_t i = 0; i < Count; ++i) {
    InvalidateLocked(Context, Ranges[i][0], Ranges[i][1]);
  }
  // Every thread's call/return stack may hold return addresses into the discarded code.
  // A thread running translated code may push more until its safe point, where it
  // clears its own again (SyncChanges).
  for (auto* Thread : Context->Threads) {
    ClearCallRetStack(Thread);
  }
  Context->ChangesDone.store(Requests, std::memory_order_seq_cst);
  Context->ChangePasses.fetch_add(1, std::memory_order_relaxed);
}

void SyncChanges(fexmac_thread* Thread) {
  auto* Context = Thread->Context;
  const uint64_t Target = Context->ChangeRequests.load(std::memory_order_seq_cst);
  if (Thread->ChangesSeen.load(std::memory_order_relaxed) == Target) {
    return;
  }
  if (Context->ChangesDone.load(std::memory_order_seq_cst) < Target) {
    ProcessChanges(Context);
  }
  ClearCallRetStack(Thread);
  // Release: everything this thread did before (stale code included) happened before a
  // waiter that sees this (fexmac_memory_changed_wait).
  Thread->ChangesSeen.store(Target, std::memory_order_seq_cst);
  Context->ChangeResyncs.fetch_add(1, std::memory_order_relaxed);
}

} // namespace fexmac

#ifdef FEXMAC_TESTING
extern "C" void fexmac_testing_set_apply_hook(void (*hook)(uint64_t host_page, void* user_data), void* user_data) {
  fexmac::TestApplyHookData.store(user_data);
  fexmac::TestApplyHook.store(hook);
}

extern "C" int fexmac_testing_code_checked(fexmac_context* context, uint64_t address) {
  const auto Info = context->Syscalls->QueryGuestExecutableRange(nullptr, address);
  return Info.Size != 0 && Info.CheckCode ? 1 : 0;
}

extern "C" void fexmac_testing_set_post_change_hook(void (*hook)(fexmac_context* context)) {
  fexmac::TestPostChangeHook.store(hook);
}

extern "C" void fexmac_testing_set_code_write_hooks(void (*decided)(uint64_t host_page), void (*window)(uint64_t host_page)) {
  fexmac::TestCodeWriteDecidedHook.store(decided);
  fexmac::TestCodeWriteWindowHook.store(window);
}

extern "C" void fexmac_testing_set_smc_convert_hook(void (*hook)(void)) {
  fexmac::TestSMCConvertHook.store(hook);
}

extern "C" void fexmac_testing_apply_without_page_lock(int enable) {
  fexmac::TestApplyNoLock.store(enable != 0);
}
#endif
