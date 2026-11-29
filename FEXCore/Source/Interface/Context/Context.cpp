// SPDX-License-Identifier: MIT
#include "Interface/Context/Context.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/Core/Dispatcher/Dispatcher.h"
#include "Interface/Core/X86Tables/X86Tables.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CPUID.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/HLE/SyscallHandler.h>

#include <FEXCore/Core/Thunks.h>
#include "FEXCore/Debug/InternalThreadState.h"

#ifdef __APPLE__
#include <dlfcn.h>
#include <mach-o/dyld.h>

// The translator's build identity (DiskCacheMacOS.inl, MakePortIdentity). Zero here, a
// weak definition; the standalone archive's build replaces it with a hash of the
// archive's prelinked object (Source/Embedding/CMakeLists.txt, MakeBuildID.cmake). Read
// through volatile so the zeros are never folded into the code. Default visibility so
// that the second `ld -r` of the archive can replace it; that step then makes it private.
extern "C" __attribute__((weak, visibility("default"))) volatile unsigned char FEXCoreTranslatorBuildID[32] = {};

bool FEXCore::Context::ReadTranslatorBuildID(uint8_t Out[32]) {
  bool Any = false;
  for (int i = 0; i < 32; ++i) {
    Out[i] = FEXCoreTranslatorBuildID[i];
    Any |= Out[i] != 0;
  }
  return Any;
}

bool FEXCore::Context::TranslatorBuildIdentified() {
  uint8_t ID[32];
  if (ReadTranslatorBuildID(ID)) {
    return true;
  }
  // The core in an image of its own (the dylib form): that image's LC_UUID identifies it.
  Dl_info Info {};
  return dladdr(reinterpret_cast<const void*>(&TranslatorBuildIdentified), &Info) && Info.dli_fbase &&
         Info.dli_fbase != static_cast<const void*>(_dyld_get_image_header(0));
}
#endif

namespace FEXCore::Context {
fextl::unique_ptr<FEXCore::Context::Context> FEXCore::Context::Context::CreateNewContext(const FEXCore::HostFeatures& Features) {
  return fextl::make_unique<FEXCore::Context::ContextImpl>(Features);
}

void FEXCore::Context::ContextImpl::CompileRIP(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP) {
  CompileBlock(Thread->CurrentFrame, GuestRIP);
}

void FEXCore::Context::ContextImpl::CompileRIPCount(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestRIP, uint64_t MaxInst) {
  CompileBlock(Thread->CurrentFrame, GuestRIP, MaxInst);
}

void FEXCore::Context::ContextImpl::SetSignalDelegator(FEXCore::SignalDelegator* _SignalDelegation) {
  SignalDelegation = _SignalDelegation;
}

void FEXCore::Context::ContextImpl::SetSyscallHandler(FEXCore::HLE::SyscallHandler* Handler) {
  SyscallHandler = Handler;
  SourcecodeResolver = Handler->GetSourcecodeResolver();
}

void FEXCore::Context::ContextImpl::SetThunkHandler(FEXCore::ThunkHandler* Handler) {
  ThunkHandler = Handler;
}

FEXCore::CPUID::FunctionResults FEXCore::Context::ContextImpl::RunCPUIDFunction(uint32_t Function, uint32_t Leaf) {
  return CPUID.RunFunction(Function, Leaf);
}

FEXCore::CPUID::XCRResults FEXCore::Context::ContextImpl::RunXCRFunction(uint32_t Function) {
  return CPUID.RunXCRFunction(Function);
}

FEXCore::CPUID::FunctionResults FEXCore::Context::ContextImpl::RunCPUIDFunctionName(uint32_t Function, uint32_t Leaf, uint32_t CPU) {
  return CPUID.RunFunctionName(Function, Leaf, CPU);
}

bool FEXCore::Context::ContextImpl::IsAddressInCodeBuffer(FEXCore::Core::InternalThreadState* Thread, uintptr_t Address) const {
  return Thread->CPUBackend->IsAddressInCodeBuffer(Address) || CodeCache.IsAddressInMappedCodeBuffer(Address);
}

#ifdef __APPLE__
bool FEXCore::Context::ContextImpl::IsAddressInCodeBufferGuard(FEXCore::Core::InternalThreadState* Thread, uintptr_t Address) const {
  return Thread->CPUBackend->IsAddressInCodeBufferGuard(Address);
}

uintptr_t FEXCore::Context::ContextImpl::GetCodeBufferGuard(FEXCore::Core::InternalThreadState* Thread) const {
  return Thread->CPUBackend->GetCodeBufferGuard();
}

void FEXCore::Context::ContextImpl::GetCodeBufferUse(FEXCore::Core::InternalThreadState* Thread, uint64_t* Used, uint64_t* Usable) const {
  Thread->CPUBackend->GetCodeBufferUse(Used, Usable);
}

void FEXCore::Context::ContextImpl::SetCodeBufferUsedForTesting(FEXCore::Core::InternalThreadState* Thread, uint64_t Used) {
  Thread->CPUBackend->SetCodeBufferUsedForTesting(Used);
}
#endif

bool FEXCore::Context::ContextImpl::RequiresRelocatableConstants() const {
  // Support relocation when generating a cache or when generating reference code for validation
  return CodeCache.IsGeneratingCache || FEXCore::Config::Get_ENABLECODECACHEVALIDATION() || DiskCache.IsWritingDiskCache();
}

} // namespace FEXCore::Context
