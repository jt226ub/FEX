// SPDX-License-Identifier: MIT
#pragma once
#include <functional>
#include <stdint.h>

#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/CodeCache.h>
#include <FEXCore/Core/CPUID.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/IntervalList.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/set.h>
#include <FEXCore/fextl/string.h>
#include <FEXCore/fextl/vector.h>
#include <FEXCore/Utils/WritePriorityMutex.h>

namespace FEXCore {
struct HostFeatures;
class ThunkHandler;
} // namespace FEXCore

namespace FEXCore::Core {
struct CPUState;
struct InternalThreadState;
} // namespace FEXCore::Core

namespace FEXCore::HLE {
class SyscallHandler;
} // namespace FEXCore::HLE

namespace FEXCore::IR {
class IREmitter;
} // namespace FEXCore::IR

namespace FEXCore::Context {
#ifdef __APPLE__
// Tests: the next Count lookup-cache allocations (one per thread creation) fail as if the
// address space were exhausted, so thread creation must fail cleanly.
FEX_DEFAULT_VISIBILITY void SetLookupCacheFailuresForTesting(int Count);
bool TakeLookupCacheFailureForTesting();
#endif

enum OperatingMode {
  MODE_32BIT,
  MODE_64BIT,
};

using CodeRangeInvalidationFn = std::function<void(uint64_t start, uint64_t Length)>;

using CustomIREntrypointHandler = std::function<void(uintptr_t Entrypoint, IR::IREmitter*)>;

using ExitHandler = std::function<void(Core::InternalThreadState* Thread)>;

/**
 * @brief Counts of how translations were produced, for the context's whole lifetime.
 *
 * Added by the macOS port so that an embedder (and the tests) can tell whether the
 * on-disk code cache was used: a second run of the same guest code with a warm cache
 * should report BlocksCompiled == 0.
 */
struct TranslationCounters {
  // Blocks the translator compiled from guest code.
  uint64_t BlocksCompiled;
#ifdef __APPLE__
  // Of those, translations that check their guest bytes before instructions (self-
  // modifying-code detection by bytes: SMCCHECKS full, mixed host pages, pages moved to
  // byte checks).
  uint64_t BlocksByteChecked;
#endif
  // Blocks copied from the on-disk code cache instead of being compiled.
  uint64_t BlocksLoadedFromCache;
  // Cache entries whose key matched but that failed an integrity or sanity check and were
  // ignored. Non-zero means a cache file is damaged; translation fell back to compiling.
  uint64_t CacheEntriesRejected;
  // Compiled blocks handed to the cache writer to be saved.
  uint64_t CacheEntriesQueued;
  // Whether the disk cache is being read and written by this context (it may be off,
  // refused, or read-only in a forked child).
  bool CacheReading;
  bool CacheWriting;
  // 0 off, 1 active, 2 read-only, 3 untrusted (refused for trust), 4 unavailable (busy,
  // I/O, no space, no build identity). macOS only; elsewhere 0 or 1.
  uint8_t CacheState;
  // Entries that could not be saved (the database stayed locked, could not grow, failed).
  uint64_t CacheEntriesDropped;
  // Untrusted cache files removed and started again, and damaged databases emptied.
  uint32_t UntrustedFilesReplaced;
  uint32_t DamagedDatabasesReset;
};

class Context {
public:
  virtual ~Context() = default;
  /**
   * @brief [[threadsafe]] Create a new FEXCore context object
   *
   * This is necessary to do when running threaded contexts
   *
   * @return a new context object
   */
  FEX_DEFAULT_VISIBILITY static fextl::unique_ptr<FEXCore::Context::Context> CreateNewContext(const FEXCore::HostFeatures& Features);

  /**
   * @brief Allows setting up in memory code and other things prior to launchign code execution
   *
   * @param CTX The context that we created
   * @param Loader The loader that will be doing all the code loading
   *
   * @return true if we loaded code
   */
  FEX_DEFAULT_VISIBILITY virtual bool InitCore() = 0;

  /**
   * @brief Executes the supplied thread context on the current thread until a return is requested
   */
  FEX_DEFAULT_VISIBILITY virtual void ExecuteThread(FEXCore::Core::InternalThreadState* Thread) = 0;

  FEX_DEFAULT_VISIBILITY virtual bool CheckIfBlockIsCacheable(FEXCore::Core::InternalThreadState& Thread, uint64_t GuestRIP, uint64_t MaxInst) = 0;
  FEX_DEFAULT_VISIBILITY virtual void CompileRIP(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP) = 0;
  FEX_DEFAULT_VISIBILITY virtual void CompileRIPCount(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP, uint64_t MaxInst) = 0;

  FEX_DEFAULT_VISIBILITY virtual void HandleCallback(FEXCore::Core::InternalThreadState* Thread, uint64_t RIP) = 0;

  FEX_DEFAULT_VISIBILITY virtual bool IsAddressInCurrentBlock(FEXCore::Core::InternalThreadState* Thread, uint64_t Address, uint64_t Size) = 0;
  FEX_DEFAULT_VISIBILITY virtual bool IsCurrentBlockSingleInst(FEXCore::Core::InternalThreadState* Thread) = 0;
  FEX_DEFAULT_VISIBILITY virtual uint64_t GetGuestBlockEntry(FEXCore::Core::InternalThreadState* Thread) = 0;

  ///< State reconstruction helpers
  ///< Reconstructs the guest RIP from the passed in thread context and related Host PC.
  FEX_DEFAULT_VISIBILITY virtual uint64_t RestoreRIPFromHostPC(FEXCore::Core::InternalThreadState* Thread, uint64_t HostPC) = 0;
  /**
   * @brief Reconstructs a compacted EFLAGS from FEX's internal EFLAG representation.
   *
   * @param Thread The thread getting the state reconstructed
   * @param WasInJIT If the code was in the JIT at the time.
   * @param HostGPRs The host Arm64 GPRs at the point of state inside the JIT.
   * @param PSTATE The Arm64 PState value.
   *
   * If WasInJIT is false then HostGPRs and PSTATE is ignored, with the assumption that the FEX JIT has already stored all state in to the
   * ThreadState object.
   *
   * @return x86 EFLAGS reconstructed
   */
  FEX_DEFAULT_VISIBILITY virtual uint32_t
  ReconstructCompactedEFLAGS(FEXCore::Core::InternalThreadState* Thread, bool WasInJIT, const uint64_t* HostGPRs, uint64_t PSTATE) = 0;
  ///< Sets FEX's internal EFLAGS representation to the passed in compacted form.
  FEX_DEFAULT_VISIBILITY virtual void SetFlagsFromCompactedEFLAGS(FEXCore::Core::InternalThreadState* Thread, uint32_t EFLAGS) = 0;

  FEX_DEFAULT_VISIBILITY virtual void
  ReconstructXMMRegisters(const FEXCore::Core::InternalThreadState* Thread, __uint128_t* XMM_Low, __uint128_t* YMM_High) = 0;
  FEX_DEFAULT_VISIBILITY virtual void
  SetXMMRegistersFromState(FEXCore::Core::InternalThreadState* Thread, const __uint128_t* XMM_Low, const __uint128_t* YMM_High) = 0;

  /**
   * @brief Create a new thread object that doesn't inherit any state.
   * Used to create FEX thread objects in preparation for creating a true OS thread.
   *
   * @param NewThreadState The thread state to inherit from if not nullptr.
   *
   * @return A new InternalThreadState object for using with a new guest thread.
   */

  FEX_DEFAULT_VISIBILITY virtual FEXCore::Core::InternalThreadState* CreateThread(const FEXCore::Core::CPUState* NewThreadState = nullptr) = 0;

  FEX_DEFAULT_VISIBILITY virtual void DestroyThread(FEXCore::Core::InternalThreadState* Thread) = 0;
#ifndef _WIN32
  FEX_DEFAULT_VISIBILITY virtual void LockBeforeFork(FEXCore::Core::InternalThreadState* Thread) {}
  FEX_DEFAULT_VISIBILITY virtual void UnlockAfterFork(FEXCore::Core::InternalThreadState* Thread, bool Child) {}
#endif
  FEX_DEFAULT_VISIBILITY virtual void SetSignalDelegator(FEXCore::SignalDelegator* SignalDelegation) = 0;
  FEX_DEFAULT_VISIBILITY virtual void SetSyscallHandler(FEXCore::HLE::SyscallHandler* Handler) = 0;
  FEX_DEFAULT_VISIBILITY virtual void SetThunkHandler(FEXCore::ThunkHandler* Handler) = 0;

  FEX_DEFAULT_VISIBILITY virtual FEXCore::CPUID::FunctionResults RunCPUIDFunction(uint32_t Function, uint32_t Leaf) = 0;
  FEX_DEFAULT_VISIBILITY virtual FEXCore::CPUID::XCRResults RunXCRFunction(uint32_t Function) = 0;
  FEX_DEFAULT_VISIBILITY virtual FEXCore::CPUID::FunctionResults RunCPUIDFunctionName(uint32_t Function, uint32_t Leaf, uint32_t CPU) = 0;

  virtual void InitDiskCache() = 0;

  /**
   * @brief Returns how many blocks were compiled and how many were loaded from the disk cache.
   */
  FEX_DEFAULT_VISIBILITY virtual TranslationCounters GetTranslationCounters() const = 0;

  /**
   * @brief Waits until every translation queued for the on-disk code cache is written, then
   * flushes the cache files to stable storage. Call before the process exits; queued
   * entries are otherwise lost (never half-written). Returns false if the cache is off.
   */
  FEX_DEFAULT_VISIBILITY virtual bool FlushDiskCache() = 0;

  virtual AbstractCodeCache& GetCodeCache() = 0;
  virtual void SetCodeMapWriter(fextl::unique_ptr<CodeMapWriter>) = 0;
  virtual void FlushAndCloseCodeMap() = 0;

  FEX_DEFAULT_VISIBILITY virtual void ClearCodeCache(FEXCore::Core::InternalThreadState* Thread, bool NewCodeBuffer = true) = 0;
  FEX_DEFAULT_VISIBILITY virtual void InvalidateCodeBuffersCodeRange(uint64_t Start, uint64_t Length) = 0;
  FEX_DEFAULT_VISIBILITY virtual void
  InvalidateThreadCachedCodeRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) = 0;
  FEX_DEFAULT_VISIBILITY virtual FEXCore::Utils::WritePriorityMutex::Mutex& GetCodeInvalidationMutex() = 0;

  FEX_DEFAULT_VISIBILITY virtual void
  ConfigureAOTGen(FEXCore::Core::InternalThreadState* Thread, fextl::set<uint64_t>* ExternalBranches, uint64_t SectionMaxAddress) = 0;

  /**
   * @brief Checks if a PC is inside any code buffer used by the thread's JIT.
   *
   * @param Thread Which thread's code buffers to check inside of.
   * @param Address The PC to check against.
   *
   * @return true if PC is inside the thread's code buffers.
   */
  FEX_DEFAULT_VISIBILITY virtual bool IsAddressInCodeBuffer(FEXCore::Core::InternalThreadState* Thread, uintptr_t Address) const = 0;

#ifdef __APPLE__
  /**
   * @brief Checks if an address is in the inaccessible guard page after one of the code
   * buffers the thread uses (the same buffers IsAddressInCodeBuffer checks). Touching it
   * means a write ran past the end of a code buffer: a bug in the core, never the guest.
   * Safe to call from a fault handler on that thread.
   */
  FEX_DEFAULT_VISIBILITY virtual bool IsAddressInCodeBufferGuard(FEXCore::Core::InternalThreadState* Thread, uintptr_t Address) const = 0;

  /**
   * @brief The first address of the guard page after the code buffer the thread
   * currently writes to. For tests.
   */
  FEX_DEFAULT_VISIBILITY virtual uintptr_t GetCodeBufferGuard(FEXCore::Core::InternalThreadState* Thread) const = 0;

  /**
   * @brief Makes the first code buffer if there is none yet. Returns false (with a
   * logged reason) if it cannot be made; creating a thread then would stop the process.
   * Call it before CreateThread, serialised with it.
   */
  FEX_DEFAULT_VISIBILITY virtual bool PrepareCodeBuffer() = 0;

  /**
   * @brief Tests: the next Count code buffer allocations fail.
   */
  FEX_DEFAULT_VISIBILITY virtual void FailCodeBufferAllocationsForTesting(int Count) = 0;

  /**
   * @brief Tests: the guard page mappings of the next Count code buffers fail (the
   * kernel refuses them), as a real failure to place a guard would.
   */
  FEX_DEFAULT_VISIBILITY virtual void FailCodeBufferGuardsForTesting(int Count) = 0;

  /**
   * @brief Tests: the bytes used and usable in the code buffer the thread writes to, and
   * setting the bytes used (16-byte aligned, at most the usable size).
   */
  FEX_DEFAULT_VISIBILITY virtual void
  GetCodeBufferUse(FEXCore::Core::InternalThreadState* Thread, uint64_t* Used, uint64_t* Usable) const = 0;
  FEX_DEFAULT_VISIBILITY virtual void SetCodeBufferUsedForTesting(FEXCore::Core::InternalThreadState* Thread, uint64_t Used) = 0;
#endif

  /**
   * @brief Informs the context if hardware TSO is supported.
   * Once hardware TSO is enabled, then TSO emulation through atomics is disabled and relies on the hardware.
   *
   * @param HardwareTSOSupported If the hardware supports the TSO memory model or not.
   */
  FEX_DEFAULT_VISIBILITY virtual void SetHardwareTSOSupport(bool HardwareTSOSupported) = 0;

#ifdef __APPLE__
  /**
   * @brief macOS embedding (fexmac, TSODEFERRED): while deferred, code is translated
   * without TSO emulation whatever the configuration says (CPUID still reports what the
   * configuration gives). Set before the first thread; cleared with the code invalidation
   * lock held exclusively, after which the caller discards every translation.
   */
  FEX_DEFAULT_VISIBILITY virtual void SetTSOEmulationDeferred(bool Deferred) = 0;

  /**
   * @brief The TSO emulation translations are made with now: bit 0 scalar, bit 1 vector,
   * bit 2 string instructions. For tests.
   */
  FEX_DEFAULT_VISIBILITY virtual uint32_t GetEffectiveTSOEmulation() const = 0;

  /**
   * @brief The code cache's machine and process bucket hashes, once known (false if the
   * cache is off or the build could not be identified).
   */
  FEX_DEFAULT_VISIBILITY virtual bool GetCacheBucketIdentity(uint64_t* Machine, uint64_t* Process) const = 0;
#endif

  /**
   * @brief Adds a new Thunk trampoline handler
   *
   * @param Entrypoint The guest PC that the custom thunk trampoline IR handler will be installed at.
   * @param GuestThunkEntrypoint The thunk entrypoint that the IR handler will redirect to.
   */
  FEX_DEFAULT_VISIBILITY virtual void AddThunkTrampolineIRHandler(uintptr_t Entrypoint, uintptr_t GuestThunkEntrypoint) = 0;

  /**
   * @brief Adds additional per-instruction granularity TSO enable/disable information for the given range.
   *
   * @param ValidRanges The set of address ranges covered by this information
   * @param Instructions The set of instruction addresses within the given ranges for which TSO should be enabled
   */
  FEX_DEFAULT_VISIBILITY virtual void AddForceTSOInformation(const IntervalList<uint64_t>& ValidRanges, fextl::set<uint64_t>&& Instructions) = 0;

  FEX_DEFAULT_VISIBILITY virtual void RemoveForceTSOInformation(uint64_t Address, uint64_t Size) = 0;

  FEX_DEFAULT_VISIBILITY virtual void MarkMonoDetected() = 0;

  FEX_DEFAULT_VISIBILITY virtual void MarkMonoBackpatcherBlock(uint64_t BlockEntry) = 0;
private:
};

#ifdef __APPLE__
/**
 * @brief The translator's own build identity in the standalone archive (a hash of its
 * prelinked object, FEXCoreTranslatorBuildID); false (and zeros) in other forms.
 */
FEX_DEFAULT_VISIBILITY bool ReadTranslatorBuildID(uint8_t Out[32]);
/**
 * @brief Whether something identifies the translator's build apart from the program it
 * is linked into: the archive's build identity, or the core being in its own image.
 */
FEX_DEFAULT_VISIBILITY bool TranslatorBuildIdentified();
#endif
} // namespace FEXCore::Context
