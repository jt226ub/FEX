#!/bin/bash
# SPDX-License-Identifier: MIT
# Syntax-checks the non-Apple side of the core files the macOS port changes, on a Mac.
# Each source and the port's headers it includes are copied with their __APPLE__ blocks
# removed (Scripts/macos_strip_apple.py), the headers into an overlay include directory
# that comes first, and the copies are compiled with -fsyntax-only using the build's own
# compile commands. It catches code that uses something declared only for macOS (the
# Linux build broke that way once: MemCpySrcBase's handler). It is not a Linux build:
# system headers are still macOS's; the fork's Linux workflow is the real check.
#
#   Scripts/macos_check_nonapple.sh [build-dir]
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$(cd "${1:-$ROOT/build}" && pwd)"
strip_apple() { python3 "$ROOT/Scripts/macos_strip_apple.py" "$@"; }
OV="$(mktemp -d)"
TMPS=()
cleanup() { rm -rf "$OV"; rm -f "${TMPS[@]}"; }
trap cleanup EXIT INT TERM
mkdir -p "$OV/FEXCore/Core" "$OV/FEXCore/HLE" "$OV/Interface/Core/JIT" "$OV/Interface/Core/X86Tables" "$OV/Interface/Context"
# Public headers the port changes (angle includes).
for h in Core/CoreState.h Core/CPUID.h Core/HostFeatures.h Core/Context.h HLE/SyscallHandler.h; do
  strip_apple "$ROOT/FEXCore/include/FEXCore/$h" "$OV/FEXCore/$h"
done
# Internal headers the port changes (quoted includes, rewritten below to reach the overlay).
INTERNAL=(Interface/Core/JIT/JITClass.h Interface/Core/OpcodeDispatcher.h Interface/Core/X86Tables/X86Tables.h Interface/Core/Frontend.h
  Interface/Core/DiskCache.h Interface/Core/SharedCodeBufferManager.h Interface/Core/CPUID.h Interface/Context/Context.h)
REWRITE=()
for h in "${INTERNAL[@]}"; do
  strip_apple "$ROOT/FEXCore/Source/$h" "$OV/$h"
  REWRITE+=(-e "s|#include \"$h\"|#include <$h>|")
done
S="$ROOT/FEXCore/Source"
bad=0
cd "$BUILD"
for f in Interface/Core/JIT/MemoryOps.cpp Interface/Core/JIT/BranchOps.cpp Interface/Core/JIT/MiscOps.cpp Interface/Core/JIT/JIT.cpp \
  Interface/Core/OpcodeDispatcher.cpp Interface/Core/OpcodeDispatcher/AVX_128.cpp Interface/Core/Core.cpp Interface/Core/CPUID.cpp \
  Interface/Core/Frontend.cpp Interface/Core/DiskCache.cpp Interface/Core/SharedCodeBufferManager.cpp Interface/Context/Context.cpp; do
  src="$S/$f"; tmp="${src%.cpp}.nonapple_check.cpp"; TMPS+=("$tmp")
  strip_apple "$src" "$tmp"
  # Quoted includes resolve next to the source first: make the overlaid ones angle includes.
  sed -i '' "${REWRITE[@]}" "$tmp"
  C=$(ninja -t commands "FEXCore/Source/CMakeFiles/FEXCore_object.dir/$f.o" | tail -1)
  C=$(echo "$C" | sed 's/ -MD -MT [^ ]* -MF [^ ]*//; s/ -o [^ ]*\.o / -o \/dev\/null /')
  C="${C//$src/$tmp}"
  C="${C/ -I/ -I$OV -I}"
  # Linux names the macOS system headers lack, for the Linux branches this now reaches
  # (the getcpu fallback in MiscOps.cpp).
  C="$C -DSYS_getcpu=168"
  if out=$(eval "$C -fsyntax-only" 2>&1); then
    echo "ok   $f"
  else
    echo "FAIL $f"; echo "$out" | grep -E "error:" | head -10; bad=1
  fi
  rm -f "$tmp"
done
exit $bad
