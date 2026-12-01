#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Checks a macOS build of the core for dependencies the hardened runtime would refuse, and
# that every binary's minimum macOS version is at most 26.0.
#
#     Scripts/macos_check_linkage.sh build
#
# The hardened runtime refuses libraries signed by anyone else, so the core and the test
# tools may depend on libSystem and libc++ only. This also checks that the bundled fmt
# was compiled into the build. Exits non-zero on any problem, including a missing file.
set -u

build="${1:?usage: $0 <build directory>}"
bad=0

# The files to check. Every one must exist.
dylibs=()
while IFS= read -r f; do
  dylibs+=("$f")
done < <(find "$build" \( -name 'libFEXCore*.dylib' -o -name 'libfexmac.dylib' \) -type f)
if [ "${#dylibs[@]}" -eq 0 ]; then
  echo "no libFEXCore dylib found under $build"
  bad=1
fi
files=(${dylibs[@]+"${dylibs[@]}"} "$build/Bin/FEXCoreSmokeTest" "$build/Bin/FEXCoreThreadTest" "$build/Bin/FEXCoreASMTestRunner" "$build/Bin/FEXCoreOrderingTest" "$build/Bin/FEXCoreOrderingSwitchTest" "$build/Bin/FEXCoreMutexWakeTest" "$build/Bin/FEXCoreBench" "$build/Bin/FEXCoreCacheTest" "$build/Bin/fexmac_c_test" "$build/Bin/fexmac_hook_test" "$build/Bin/fexmac_library_test" "$build/Bin/fexmac_library_hook_test" "$build/Bin/fexmac_syscall_bench" "$build/Bin/fexmac_cache_identity_helper_a" "$build/Bin/fexmac_cache_identity_helper_variant" "$build/Bin/fexmac_hostcall_test" "$build/Bin/fexmac_hostcall_hook_test" "$build/Bin/fexmac_hostcall_bench" "$build/Bin/fexmac_example_first_embedder" "$build/Bin/fexmac_startup_bench" "$build/Bin/fexmac_registry_test" "$build/Bin/fexmac_registry_hook_test" "$build/Bin/fexmac_registry_tables_test"
  "$build/Bin/fexmac_memory_test" "$build/Bin/fexmac_memory_hook_test" "$build/Bin/fexmac_memory_review_test" "$build/Bin/fexmac_memory_review2_test"
  "$build/Bin/fexmac_memory_review3_test" "$build/Bin/fexmac_memory_review4_test" "$build/Bin/fexmac_memory_review4_hook_test"
  "$build/Bin/fexmac_memory_review5_test" "$build/Bin/fexmac_memory_review5_hook_test" "$build/Bin/fexmac_memory_ownership_test"
  "$build/Bin/fexmac_memory_ownership_churn_test" "$build/Bin/fexmac_memory_ownership_churn_hook_test" "$build/Bin/fexmac_memory_bench"
  "$build/Bin/fexmac_backpatch_test" "$build/Bin/fexmac_review1b_test" "$build/Bin/fexmac_allocator_test" "$build/Bin/fexmac_sent_review_test")

allowed='^[[:space:]]*(/usr/lib/libSystem\.B\.dylib|/usr/lib/libc\+\+\.1\.dylib|@rpath/libFEXCore\.dylib|@rpath/libfexmac\.dylib) '
for f in "${files[@]}"; do
  [ -n "$f" ] || continue
  echo "--- $f"
  if [ ! -f "$f" ]; then
    echo "missing: $f"
    bad=1
    continue
  fi
  if ! deps="$(otool -L "$f")"; then
    echo "otool failed on $f"
    bad=1
    continue
  fi
  deps="$(printf '%s\n' "$deps" | tail -n +2)"
  printf '%s\n' "$deps"
  if [ -z "$deps" ]; then
    echo "otool listed no dependencies for $f"
    bad=1
  elif printf '%s\n' "$deps" | grep -v -E "$allowed"; then
    echo "unexpected dependency in $f (above)"
    bad=1
  fi
  # The minimum macOS version (support policy, round 5: macOS 26.0 and later). A binary
  # whose minimum is higher would not load on macOS 26; one with none is suspicious too.
  # MACOS_MINIMUM overrides the expected value.
  minos="$(otool -l "$f" | awk '/LC_BUILD_VERSION/ { b = 1 } b && $1 == "minos" { print $2; exit }')"
  if [ -z "$minos" ]; then
    echo "no LC_BUILD_VERSION minimum in $f"
    bad=1
  elif [ "$(printf '%s\n%s\n' "$minos" "${MACOS_MINIMUM:-26.0}" | sort -V | tail -1)" != "${MACOS_MINIMUM:-26.0}" ]; then
    echo "minimum macOS $minos in $f: above ${MACOS_MINIMUM:-26.0} (it would not load there)"
    bad=1
  else
    echo "minimum macOS $minos"
  fi
done

# otool only shows that no other dylib is linked. A system fmt could still have been used
# as a static library, so also check that the bundled one was compiled.
if grep -q 'External/fmt/src/format.cc' "$build/build.ninja" 2>/dev/null; then
  echo "--- bundled fmt (External/fmt) is compiled in this build"
else
  echo "bundled fmt (External/fmt) is not part of this build"
  bad=1
fi

exit "$bad"
