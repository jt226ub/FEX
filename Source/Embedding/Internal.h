// SPDX-License-Identifier: MIT
//
// Private to the fexmac library: the objects behind the opaque handles.
#pragma once

#include "fexmac.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Core/Thunks.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/string.h>
#include <FEXCore/fextl/vector.h>

#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <shared_mutex>
#include <utility>

namespace fexmac {

// The core needs somewhere to publish the dispatcher's entry and exit points. The
// library uses ThreadStopHandlerAddress to leave the dispatcher (stops, guest memory
// faults, stop requests) and AbsoluteLoopTopAddressFillSRA to re-enter it after a write
// to code it had write-protected (Memory.cpp).
class SignalDelegator final : public FEXCore::SignalDelegator, public FEXCore::Allocator::FEXAllocOperators {};

class SyscallHandler final : public FEXCore::HLE::SyscallHandler, public FEXCore::Allocator::FEXAllocOperators {
public:
  explicit SyscallHandler(fexmac_context* Context)
    : Context {Context} {}

  void HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) override;
  void InvalidateGuestCodeRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) override;

  // Until the embedder registers guest memory (fexmac_memory_map), every address is
  // executable and writable code, as before. Afterwards the registered protections are
  // reported, so the translator stops with a fetch fault at an unmapped or
  // non-executable address instead of reading it. Package F (cached-code keying) uses
  // the same answer. Memory.cpp.
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t Address) override;
  // The core reports each guest page it starts translating code from. With SMCCHECKS
  // mtrack and registered memory, the library write-protects the page. Memory.cpp.
  void MarkGuestExecutableRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) override;

  // Host-call points (HostCall.cpp).
  uint64_t HostCallAt(uint64_t Address) override;
  bool HostCallInRange(uint64_t Begin, uint64_t End) override;

  // File-backed cache keys (by file and offset) would come from the embedder's file
  // mappings; fexmac has none, so the cache keys guest code by its bytes.
  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }

private:
  fexmac_context* Context;
};

// Options checked and converted to the strings the core's configuration expects.
using ParsedOptions = fextl::vector<std::pair<FEXCore::Config::ConfigOption, fextl::string>>;
fexmac_result ParseOptions(const fexmac_config& Config, ParsedOptions* Out);
fextl::unique_ptr<FEXCore::Config::Layer> CreateOptionsLayer(ParsedOptions Options);

// The guest thread currently running on this host thread, or null. Read by the fault
// handler, so it is kept in a pthread key: on macOS the first access to a C++
// thread_local on a thread may allocate, which a signal handler must not do.
fexmac_thread* GetCurrentThread();
void SetCurrentThread(fexmac_thread* Thread);

// True while this host thread is inside the library's fault handling (fexmac_handle_fault
// or the library's own signal handler). Logging is diverted to write(2) then.
bool InFaultHandling();

// Writes a message to standard error with write(2) only. Async-signal-safe.
void WriteRaw(const char* Message);
void WriteHex(uint64_t Value);

// ---- Guest memory as the embedder describes it (Memory.cpp) ----
//
// Guest pages are 4K, host pages 16K. For each 4K guest page the library keeps one byte:
// the guest's protection (FEXMAC_PROT_* bits) and whether the embedder registered it as
// mapped. For each 16K host page one byte says whether the library has removed write
// access from it because code on it was translated (self-modifying-code detection).
// Tables are two-level (1GB chunks), allocated when a chunk is first registered and kept
// until the context is destroyed, so the fault handler reads them without locks.
class GuestMemory {
public:
  static constexpr uint8_t ProtMask = 7;
  static constexpr uint8_t Mapped = 8;
  static constexpr uint8_t HostCodeProtected = 1;
  // The core has translated code from the host page since its translations were last
  // discarded: changes to the page must discard them (and resync threads).
  static constexpr uint8_t HostHasCode = 2;

  static constexpr uint64_t GuestPage = 0x1000;
  static constexpr uint64_t HostPage = 0x4000;
  static constexpr unsigned ChunkShift = 30;
  static constexpr uint64_t AddressLimit = 1ULL << 47;

  bool Initialize();
  ~GuestMemory();

  // True once the embedder has registered any guest memory. Async-signal-safe.
  bool Tracking() const {
    return TrackingFlag.load(std::memory_order_acquire);
  }
  // The byte for the guest page holding Address (0 when never registered).
  // Async-signal-safe.
  uint8_t Page(uint64_t Address) const;
  // Whether the library write-protected the host page holding Address. Async-signal-safe.
  bool CodeProtected(uint64_t Address) const;

  // Everything below runs in ordinary context with Mutex held.
  std::mutex Mutex;
  bool SetPages(uint64_t Address, uint64_t Size, uint8_t Value);
  void SetCodeProtected(uint64_t HostPageAddress, bool Value);
  bool HasCode(uint64_t HostPageAddress) const;
  void SetHasCode(uint64_t HostPageAddress, bool Value);
  // The protection the host page should have: the union of its guest pages' protections,
  // without write access when the library write-protects it for code.
  int HostProtection(uint64_t HostPageAddress, bool IgnoreCodeProtection = false) const;
  // Host pages that the embedder is writing between fexmac_memory_write_begin and _end;
  // they are not write-protected meanwhile. Count per host page.
  std::map<uint64_t, uint32_t> Writers;
  // Of those, the ones fexmac_memory_write_begin_ex with FEXMAC_WRITE_FORCE made writable
  // although a guest page in them is not: count per host page; the guest's protection is
  // put back when it drops to zero.
  std::map<uint64_t, uint32_t> Forced;
  void StartTracking() {
    TrackingFlag.store(true, std::memory_order_release);
  }

  // Emulations of misaligned atomics in progress in fault handlers, and protection
  // reductions the library is about to apply. Before reducing a protection the library
  // raises ProtectionChanges and waits for Emulations to be zero; an emulation raises
  // Emulations and backs off (the instruction runs again) while ProtectionChanges is
  // raised. So the access check the handler makes before an emulation stays true until
  // the emulation ends. Sequentially consistent, lock-free.
  std::atomic<uint32_t> Emulations {};
  std::atomic<uint32_t> ProtectionChanges {};
  // mprotect that waits as described, for any change that may remove access.
  int ReduceProtection(uint64_t Address, uint64_t Size, int Prot);

  // Set at the first registration: code translated before then is not recorded per page,
  // so the next change discards translations regardless. Guarded by Mutex.
  bool UntrackedCode {};

  // Changes the embedder accepted with FEXMAC_PROT_ALLOW_UNENFORCED or by unmapping part
  // of a host page: host pages whose 4K guest pages do not all agree (relaxed).
  std::atomic<uint64_t> UnenforcedChanges {};

  // Number of writes to write-protected code handled (statistics, relaxed).
  std::atomic<uint64_t> CodeWriteFaults {};

  // When the context is destroyed: every host page the library changed for its own
  // purposes (write-protected for translated code, or made writable by a
  // FEXMAC_WRITE_FORCE window still open) gets the protection its registration gives it
  // again. Pages never registered, and the rest, are not touched.
  void RestoreRegisteredProtections();
  // Which mapping a host page belonged to when the library last changed its protection
  // for itself (code write protection, a forced write window), so that destroy changes it
  // back only if it is still that mapping: an embedder that munmapped it without
  // fexmac_memory_unmap and mapped something else there keeps the new mapping as it is.
  // The VM object id of the page's region (0: not mapped). Guarded by Mutex.
  std::map<uint64_t, uint64_t> MappingAtProtection;
  static uint64_t MappingIdentity(uint64_t HostPageAddress);

private:
  uint8_t* Chunk(uint64_t Address, bool Create);
  static constexpr size_t ChunkCount = AddressLimit >> ChunkShift;
  static constexpr size_t GuestBytesPerChunk = (1ULL << ChunkShift) / GuestPage;
  static constexpr size_t HostBytesPerChunk = (1ULL << ChunkShift) / HostPage;
  static constexpr size_t ChunkBytes = GuestBytesPerChunk + HostBytesPerChunk;
  std::atomic<uint8_t*>* Chunks {};
  std::atomic<bool> TrackingFlag {};
};

// ---- Host-call points and guest calls (HostCall.cpp) ----
//
// A registered point's translation calls HostCallEntry with a HostCallSite (made when the
// point is first translated, kept until the context is destroyed, so translated code may
// hold its address). Its Binding is the registration in force (null after removal); a
// binding is never freed before the context, so a thread that read one may use it.
struct HostCallBinding {
  fexmac_host_fn Fn;
  void* UserData;
  uint32_t Index;
};
struct HostCallSite {
  uint64_t Address;
  std::atomic<HostCallBinding*> Binding {};
  // The library's own return address for guest calls (fexmac_thread_call).
  bool ReturnPoint {};
};

// The registry of host-call points. READS (TokenAt, AnyInRange: the core's questions,
// asked for every decoded instruction once a point exists) take no lock and write nothing
// shared. They rely on the core's contract (FEXCore/HLE/SyscallHandler.h): both are asked
// only with the code invalidation lock held shared (CompileBlock, CompileSingleStep:
// FEXCore/Source/Interface/Core/Core.cpp), and every CHANGE (Add, Remove, through
// ChangeHostCalls) runs with that lock held exclusively. So Ranges, the page filter and
// WideSpans, which only changes modify, never change while a read runs: readers see
// either the registry before a change or after it, and nothing they read is freed under
// them. The one thing reads add is a point's site, at the point's first translation, and
// sites are made while other reads run: they live in a table readers search without a lock
// (insert-only, so no ABA; a full table is replaced by a larger copy and the old one kept
// until the registry is destroyed, so a reader still in it reads valid, merely older,
// memory), with SiteMutex serialising the few that make one. Sites and bindings are kept
// until the context is destroyed, as before (translated code holds a site's address).
class HostCallRegistry {
public:
  ~HostCallRegistry();
  // The core's questions (HLE::SyscallHandler), under the core's invalidation lock (shared).
  uint64_t TokenAt(uint64_t Address);
  bool AnyInRange(uint64_t Begin, uint64_t End);
  bool Any() const {
    return AnyFlag.load(std::memory_order_acquire);
  }
  // Changes, under the core's invalidation lock held exclusively.
  fexmac_result Add(uint64_t First, uint64_t Stride, uint64_t Count, fexmac_host_fn Fn, void* UserData, uint64_t* SpanEnd);
  fexmac_result Remove(uint64_t First, uint64_t* SpanEnd);
  // At context creation, before any thread exists.
  void SetReturnPoint(uint64_t Address);

private:
  struct Range {
    uint64_t Stride;
    uint64_t Count;
    fexmac_host_fn Fn;
    void* UserData;
    HostCallBinding* Single; // the binding of a one-point registration
  };
  bool Lookup(uint64_t Address, const Range** Found, uint32_t* Index) const;
  // May Address be a registered point? False: certainly not (the cheap answer for almost
  // every address); true: ask Lookup.
  bool MayBePoint(uint64_t Address) const;

  // The guest pages (4K) holding at least one registered point, each with the number of
  // registrations that put it there: an open-addressed table (linear probing) that only
  // changes modify. A registration whose points lie on more than MaxFilterPages pages is
  // listed in WideSpans instead (its first and last point), so a registration never costs
  // more than MaxFilterPages entries (16 bytes each).
  class PageFilter {
  public:
    ~PageFilter();
    bool Contains(uint64_t Page) const;
    void Add(uint64_t Page);
    void Remove(uint64_t Page);

  private:
    struct Slot {
      uint64_t Key;   // page + 1; 0: empty
      uint64_t Count; // registrations with a point on the page
    };
    uint64_t Home(uint64_t Key) const;
    void Grow();
    Slot* Slots {};
    uint64_t Mask {};
    uint64_t Used {};
  };
  static constexpr uint64_t FilterPageShift = 12;
  static constexpr uint64_t MaxFilterPages = 65536;
  // Calls Fn(page) once for every guest page that holds a point of the registration.
  template<typename F>
  static void ForEachPage(uint64_t First, uint64_t Stride, uint64_t Count, F&& Fn);
  static uint64_t PageCount(uint64_t First, uint64_t Stride, uint64_t Count);

  // The sites made so far, by address: written under SiteMutex, read without a lock.
  struct SiteTable {
    uint64_t Mask;
    std::atomic<uint64_t>* Keys;        // the site's address; 0: empty
    std::atomic<HostCallSite*>* Values; // stored before the key is published
  };
  HostCallSite* FindSite(uint64_t Address) const;
  HostCallSite* MakeSite(uint64_t Address, const Range& R, uint32_t Index);
  void InsertSite(HostCallSite* Site); // SiteMutex held
  static void FreeSiteTable(SiteTable* T);

  std::map<uint64_t, Range> Ranges; // by first point; spans never overlap
  PageFilter Pages;
  fextl::vector<std::pair<uint64_t, uint64_t>> WideSpans;
  std::mutex SiteMutex;
  std::atomic<SiteTable*> Sites {};
  fextl::vector<SiteTable*> RetiredSiteTables; // SiteMutex
  uint64_t SiteCount {};                       // SiteMutex
  std::map<uint64_t, HostCallSite*> SiteIndex; // SiteMutex: the sites in address order
  fextl::vector<HostCallBinding*> Bindings;    // SiteMutex
  uint64_t ReturnAddress {};
  HostCallSite* ReturnSite {};
  std::atomic<bool> AnyFlag {};
};

// What the core calls a host-call point's translation through (HLE::HostCallThunkName).
class HostCallThunks final : public FEXCore::ThunkHandler, public FEXCore::Allocator::FEXAllocOperators {
public:
  FEXCore::ThunkedFunction* LookupThunk(const FEXCore::IR::SHA256Sum& Name) override;
};

// One guest call in progress (fexmac_thread_call): what it puts back when it ends.
struct GuestCallLevel {
  // The CPUState (as bytes: no alignment needed for the copy).
  uint8_t Saved[sizeof(FEXCore::Core::CPUState)];
  uint64_t SavedReturningStackLocation;
  uint64_t SavedGuestFPCR;
  // rsp at the function's first instruction (where the return address was pushed).
  uint64_t EntryRSP;
  fexmac_guest_call* Call;
  bool Nested;
  // Its dispatcher is on the host stack (not pending), from this host stack position.
  bool Active;
  // Nested only, and not disarmed: guest code that moves rsp into the window above the
  // call's frame (OuterRSP and up) is taken for unwinding across the host function
  // (GuestLeftFrame). FEXMAC_CALL_NO_UNWIND_CHECK clears it, and so does continuing the
  // call after an unwinding stop.
  bool UnwindCheck;
  // Returning to the library's address with rsp not right above the pushed slot is the
  // wrong frame returning; disarmed with UnwindCheck when the call is continued.
  bool ReturnCheck;
  // The last stop of this call was FEXMAC_STOP_GUEST_UNWOUND: continuing disarms both.
  bool StoppedUnwound;
  // The guest's rsp at the host-call point (nested calls only): the outer level's frames
  // are at and above it.
  uint64_t OuterRSP;
  uintptr_t HostSP;
};
// One host function in progress.
struct HostCallFrame {
  uintptr_t HostSP;
  uint32_t Levels; // guest calls in progress when it was entered
};
} // namespace fexmac

struct fexmac_context {
  fextl::unique_ptr<FEXCore::Context::Context> CTX;
  // The host features the context was created with, kept for reporting.
  FEXCore::HostFeatures HostFeatures {};
  fextl::unique_ptr<fexmac::SignalDelegator> Delegator;
  fextl::unique_ptr<fexmac::SyscallHandler> Syscalls;

  fexmac_syscall_fn SyscallFn {};
  void* SyscallUserData {};

  // The logical CPU count the guest is told (fexmac_config.guest_cpu_count, or the host's)
  // and the next number to hand out when every one is taken (fexmac_thread_create, under
  // ThreadsMutex).
  uint32_t GuestCPUCount {};
  uint32_t NextSharedCPU {};

  // One descriptor table for every thread, used as both GDT and LDT. Every selector a
  // guest can load reads a present-but-null descriptor instead of memory past the end.
  static constexpr size_t DescriptorCount = 8192;
  FEXCore::Core::CPUState::gdt_segment* Descriptors {};

  // Calls in progress that use the context without holding the registry lock (thread
  // creation, CPUID, invalidation). Guarded by the registry lock; the context cannot be
  // destroyed while it is non-zero.
  uint32_t ActiveCalls {};

  // Live threads, in the order the core needs for invalidation. Lock order: the registry
  // lock may be held when taking this one, never the other way round. Then the core's
  // invalidation lock, then GuestMemory::Mutex.
  std::mutex ThreadsMutex;
  fextl::vector<fexmac_thread*> Threads;

  fexmac::GuestMemory Memory;
  // Destroyed threads' handles, freed with the context (see fexmac_thread::Dead).
  // Guarded by ThreadsMutex.
  fextl::vector<fexmac_thread*> DeadThreads;
  // SMCCHECKS mtrack (the default): translated pages are write-protected once memory is
  // registered.
  bool WriteProtectCode {};

  // Whether the embedder asked for the code cache.
  bool CacheRequested {};

  // TSODEFERRED (Library.cpp, "Ordering deferred while single-threaded"). True while code
  // is translated without memory-ordering emulation; cleared once, never set again, at
  // the end of the switch (EnableOrdering), so a reader that sees it false knows every
  // thread that may still run unordered code is counted in OrderingAcksPending.
  std::atomic<bool> OrderingDeferred {};
  // Held for the whole switch, and by thread creation while OrderingDeferred is set.
  // Taken before the registry lock and ThreadsMutex.
  std::mutex OrderingSwitchMutex;
  // Threads that were running translated code at the switch and have not yet passed a
  // point where they look up code anew. No guest thread starts running guest code while
  // it is non-zero (fexmac_thread_run waits).
  std::atomic<uint32_t> OrderingAcksPending {};
  // Write windows (fexmac_memory_write_begin to _end) open from host threads that are not
  // running a guest thread of this context. Guarded by the registry lock.
  uint32_t OpenHostWriteWindows {};
  // Statistics for the tests (relaxed): switches made, acknowledgements at a resync, at
  // a system call or the end of a run, and at the start of one, and waits for them.
  std::atomic<uint64_t> OrderingSwitches {};
  std::atomic<uint64_t> OrderingAcksAtResync {};
  std::atomic<uint64_t> OrderingAcksAtExit {};
  std::atomic<uint64_t> OrderingAcksAtStart {};
  std::atomic<uint64_t> OrderingWaits {};

  // Host-call points (HostCall.cpp) and the reserved page whose first address is the
  // return address of guest calls.
  fexmac::HostCallRegistry HostCalls;
  fextl::unique_ptr<fexmac::HostCallThunks> Thunks;
  void* ReturnPage {};
  // Whether translated code orders memory between guest threads now (TSOENABLED in
  // effect, also after a TSODEFERRED switch): the host-call boundary then has barriers.
  bool OrderedNow() const {
    return (CTX->GetEffectiveTSOEmulation() & 1) != 0;
  }
};

struct fexmac_thread {
  fexmac_context* Context {};
  FEXCore::Core::InternalThreadState* Thread {};
  void* CallRetAllocation {};
  size_t CallRetAllocationSize {};
  // Where the call/return stack pointer starts, and is reset to after an overflow or
  // underflow into a guard page.
  uint64_t CallRetDefault {};
  void* UserData {};

  // Both guarded by the registry lock. Running: a host thread is inside
  // fexmac_thread_run for this thread. InCallback: its system call callback runs.
  bool Running {};
  bool InCallback {};

  // Written just before leaving the dispatcher.
  fexmac_stop PendingStop {};

  // fexmac_thread_request_stop sets this and makes the interrupt fault page read-only;
  // it is consumed by the one FEXMAC_STOP_REQUESTED stop that answers it.
  std::atomic<uint32_t> StopRequested {};
  // Set (with the interrupt fault page made read-only) when code this thread may be
  // running was discarded by another thread: at its next block entry or loop back-edge
  // the thread re-enters the dispatcher at the same guest instruction, so a loop that
  // never leaves its block cannot keep running the stale translation.
  std::atomic<uint32_t> ResyncRequested {};

  // fexmac_thread_request_stop takes no lock and may race with fexmac_thread_destroy (or
  // run in a signal handler after it). The destroy sets Dead and waits until no request
  // is in progress before freeing the core's thread state; the handle itself is kept
  // until the context is destroyed, so a late request finds Dead and touches nothing.
  std::atomic<uint32_t> Dead {};
  std::atomic<uint32_t> StopCallers {};

  // A guest store to write-protected code is in progress on this thread (Memory.cpp): the
  // host page it writes, kept writable and unprotected until the store has run, and the
  // interrupt checks to pass before then (the single-instruction block's entry, then the
  // next block's). Only this thread touches these.
  uint64_t PendingCodeWritePage {};
  uint32_t PendingCodeWriteChecks {};

  // Set by the ordering switch when this thread was running translated code made without
  // ordering; cleared (with Context->OrderingAcksPending lowered) by this thread itself
  // when it next re-enters the dispatcher through a resync, or ends or starts a run
  // (AcknowledgeOrdering).
  std::atomic<uint32_t> OrderingAckPending {};

  // The floating-point mode at the boundary (fexmac::EnterGuestFPMode and the functions
  // after it). GuestFPCR: the guest's FPCR mode bits (rounding, flush-to-zero) while the
  // thread is in host mode (stopped, or in a callback); set from MXCSR by set_state and
  // at creation, captured from FPCR when the guest leaves. HostFPCR: the FPCR of the host
  // thread when it entered fexmac_thread_run. InGuestFPMode: FPCR holds the guest's mode
  // now. All three are touched only by the host thread running the thread (and by
  // set_state while it is not in guest mode); InGuestFPMode is also read by that host
  // thread's signal handlers.
  uint64_t GuestFPCR {};
  uint64_t HostFPCR {};
  // The host's FPSR (sticky exception flags) while guest code runs: taken at the start of
  // the run, updated with what the host raised in a callback, put back whenever the guest
  // leaves. The guest's own flags are never read by the core (MXCSR's flags read as 0).
  uint64_t HostFPSR {};
  std::atomic<bool> InGuestFPMode {};

  // Host calls and guest calls (HostCall.cpp). Touched by the host thread running the
  // thread; InHost (a host function of the thread runs, outside any nested guest call)
  // is also read under the registry lock by state access and the ordering switch.
  std::atomic<bool> InHost {};
  // InHost was set under the registry lock (ordering was deferred at the host call).
  bool InHostLocked {};
  fextl::vector<fexmac::GuestCallLevel> Levels;
  // Levels.size(), for fexmac_thread_call_depth from any host thread.
  std::atomic<uint32_t> CallDepth {};
  uint32_t HostFrameCount {};
  // FEXMAC_CALL_DEPTH_LIMIT + 1 entries, allocated with the thread and freed when it is
  // destroyed (the handle itself is kept until the context goes).
  fexmac::HostCallFrame* HostFrames {};
  // The host thread inside fexmac_thread_run or a top-level fexmac_thread_call for it, and
  // its stack position there (for noticing a jump out of a host function).
  pthread_t RunHost {};
  uintptr_t RunHostSP {};
  // The guest's logical CPU number (fexmac_config.guest_cpu_count), fixed at creation.
  uint32_t VirtualCPU {};
};

namespace fexmac {
// The interrupt fault page of a thread, which translated code writes at every block
// entry and loop back-edge (see fexmac_thread_request_stop).
inline void* InterruptPage(fexmac_thread* Thread) {
  return &Thread->Thread->InterruptFaultPage;
}
void ProtectInterruptPage(fexmac_thread* Thread, bool ReadOnly);

// Discards translations of [Start, Start + Length) for every thread. The caller holds the
// context's ThreadsMutex and the core's invalidation lock exclusively.
void InvalidateLocked(fexmac_context* Context, uint64_t Start, uint64_t Length);
// The signals blocked while a host thread that is not a guest thread waits for the
// invalidation lock.
uint64_t InvalidationSignalMask();

// Called in ordinary context after the fault handler left translated code because a
// guest write hit a page the library write-protected for code (Memory.cpp), and once the
// store has run (or the run ended first).
void ResolveCodeWrite(fexmac_thread* Thread, uint64_t Address);
void FinishCodeWrite(fexmac_thread* Thread);

#ifdef FEXMAC_TESTING
// fexmac_testing_set_mark_executable_hook's hook, called from MarkGuestExecutableRange.
void CallTestMarkHook(uint64_t Start, uint64_t Length);
#endif

// The ordering switch's acknowledgement, on the thread's own host thread, at a point where
// it is about to look code up anew: clears its call/return stack (which may hold return
// addresses into discarded code, pushed after the switcher cleared it), then lowers the
// context's count. Async-signal-safe (mmap and atomics). Returns whether it was pending.
bool AcknowledgeOrdering(fexmac_thread* Thread);
// fexmac_testing_break_ordering_switch's flags (same values as in fexmac_testing.h).
enum : uint32_t { BreakOrderingNoWait = 1, BreakOrderingNoDiscard = 2, BreakOrderingKeepCallRet = 4 };

// The process's one context, for the fault handler's message about host writes to
// write-protected code from any host thread. Set while the context exists.
extern std::atomic<fexmac_context*> ProcessContext;

// Fills a stop record for a guest page fault: signal, si_code, #PF error code and access
// from what the embedder registered (or, without registration, from the host fault).
void DescribePageFault(fexmac_context* Context, fexmac_stop* Stop, uint64_t Address, uint32_t Access, int HostSignal, bool HostPermissionFault);

// ---- The floating-point mode at the boundary ----
//
// While guest code runs, FPCR holds the guest's mode: rounding (RMode) and flush-to-zero
// (FZ) from MXCSR (or from the x87 control word with X87REDUCEDPRECISION), plus the
// translator's own bits (AH, NEP, and FIZ for MXCSR.DAZ), which the dispatcher sets on
// entry and clears whenever translated code calls out. Embedder code must never run in
// that mode, so every way from guest code to embedder code goes through these:
//  - EnterGuestFPMode at the start of fexmac_thread_run: remembers the host thread's
//    FPCR and sets the guest's;
//  - LeaveGuestFPMode when the guest stops running (the end of the run, the start of a
//    callback that is called with the guest's registers spilled, such as the system call
//    callback): keeps the guest's mode bits and puts the host's FPCR back;
//  - ResumeGuestFPMode when guest code continues after such a callback;
//  - HostFPScope around embedder code that the library calls at an arbitrary point
//    (the log callback, an embedder signal handler it chains to): if this host thread is
//    in guest mode, the host's FPCR for the length of the scope, and the exact FPCR back
//    after it.
// Any new path from guest code to embedder code must use one of them.
constexpr uint64_t FPCRModeMask = (3ull << 22) | (1ull << 24); // RMode, FZ
// The translator's own bits: FIZ, AH, NEP.
constexpr uint64_t FPCRTranslatorMask = 0x7;

inline uint64_t ReadFPCR() {
  uint64_t Value;
  asm volatile("mrs %0, fpcr" : "=r"(Value)::"memory");
  return Value;
}
inline void WriteFPCR(uint64_t Value) {
  asm volatile("msr fpcr, %0" ::"r"(Value) : "memory");
}
inline uint64_t ReadFPSR() {
  uint64_t Value;
  asm volatile("mrs %0, fpsr" : "=r"(Value)::"memory");
  return Value;
}
inline void WriteFPSR(uint64_t Value) {
  asm volatile("msr fpsr, %0" ::"r"(Value) : "memory");
}

// FPCR mode bits for an MXCSR: RC (bits 13-14; 0 nearest, 1 down, 2 up, 3 toward zero)
// to RMode (bits 22-23; 0 nearest, 1 up, 2 down, 3 toward zero), FZ (bit 15) to FZ (bit
// 24). DAZ becomes FIZ, which the dispatcher sets from MXCSR on every entry.
inline uint64_t FPCRModeFromRounding(uint32_t RC) {
  constexpr uint64_t RMode[4] = {0, 2, 1, 3};
  return RMode[RC & 3] << 22;
}
inline uint64_t FPCRModeFromMXCSR(uint32_t MXCSR) {
  return FPCRModeFromRounding(MXCSR >> 13) | (static_cast<uint64_t>((MXCSR >> 15) & 1) << 24);
}

inline void EnterGuestFPMode(fexmac_thread* Thread) {
  Thread->HostFPCR = ReadFPCR();
  Thread->HostFPSR = ReadFPSR();
  Thread->InGuestFPMode.store(true, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  WriteFPCR(Thread->GuestFPCR);
}
inline void LeaveGuestFPMode(fexmac_thread* Thread) {
  if (!Thread->InGuestFPMode.load(std::memory_order_relaxed)) {
    return;
  }
  // A write to FPCR costs about 10 ns on the M6 (measured with fexmac_syscall_bench), so
  // it is skipped when FPCR already holds the value (a guest whose mode is the host's).
  const uint64_t Current = ReadFPCR();
  Thread->GuestFPCR = Current & FPCRModeMask;
  if (Current != Thread->HostFPCR) {
    WriteFPCR(Thread->HostFPCR);
  }
  // The guest's sticky flags out of the host's FPSR (the guest cannot read them back).
  if (ReadFPSR() != Thread->HostFPSR) {
    WriteFPSR(Thread->HostFPSR);
  }
  std::atomic_signal_fence(std::memory_order_seq_cst);
  Thread->InGuestFPMode.store(false, std::memory_order_relaxed);
}
inline void ResumeGuestFPMode(fexmac_thread* Thread) {
  // Flags the host raised in the callback are the host's, kept for after the run.
  Thread->HostFPSR = ReadFPSR();
  Thread->InGuestFPMode.store(true, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  if (ReadFPCR() != Thread->GuestFPCR) {
    WriteFPCR(Thread->GuestFPCR);
  }
}

// Async-signal-safe (fexmac_host_fp_mode_enter uses it from embedder signal handlers):
// a TSD read and register moves. In the scope, FPCR is the host's and FPSR the host's
// flags as of the run's start (or last callback); at the end both are put back as they
// were, so flags the scope's code raises are not kept.
struct HostFPState {
  uint64_t FPCR {}, FPSR {};
  bool Restore {};
};
inline HostFPState EnterHostFPState() {
  HostFPState State;
  auto* Current = GetCurrentThread();
  if (Current && Current->InGuestFPMode.load(std::memory_order_relaxed)) {
    State.FPCR = ReadFPCR();
    State.FPSR = ReadFPSR();
    State.Restore = true;
    WriteFPCR(Current->HostFPCR);
    WriteFPSR(Current->HostFPSR);
  }
  return State;
}
inline void LeaveHostFPState(const HostFPState& State) {
  if (State.Restore) {
    WriteFPCR(State.FPCR);
    WriteFPSR(State.FPSR);
  }
}
class HostFPScope {
public:
  HostFPScope()
    : State(EnterHostFPState()) {}
  ~HostFPScope() {
    LeaveHostFPState(State);
  }
  HostFPScope(const HostFPScope&) = delete;
  HostFPScope& operator=(const HostFPScope&) = delete;

private:
  HostFPState State;
};
} // namespace fexmac
