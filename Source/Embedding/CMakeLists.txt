# fexmac: the C embedding interface for the translator core on macOS. See
# include/fexmac.h and docs/macOS-embedding-interface.md.
#
# Three forms of the same library:
#  - fexmac: a static library for targets in this build. Its dependencies (the core and
#    the third-party libraries it uses) are linked into whatever links it, by CMake.
#  - libfexmac_bundle.a (target fexmac_bundle): a single archive for projects outside
#    this build. It holds one prelinked object in which only the fexmac_* functions are
#    global; everything else, the core and its fmt, xxhash and so on, is made private,
#    so it cannot clash with the embedder's own copies. Linking it needs only libSystem
#    and libc++. This is the form for a program signed ad hoc for the hardened runtime:
#    such a program cannot load a separately signed dylib (library validation compares
#    Team IDs, and an ad hoc signature has none).
#  - libfexmac.dylib (target fexmac_shared): the same interface as a dylib exporting only
#    fexmac_*, for an embedder that signs it and itself with the same Team ID.

set(FEXMAC_SRCS Library.cpp Options.cpp Faults.cpp Memory.cpp)
set_source_files_properties(Library.cpp PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/HostCall.inl")
set(FEXMAC_EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/exports.txt")

function(fexmac_setup Target)
  target_include_directories(${Target}
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_BINARY_DIR}/generated ${CMAKE_SOURCE_DIR}/Source)
  target_link_libraries(${Target} PRIVATE FEXCore Common JemallocLibs)
  set_target_properties(${Target} PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN TRUE)
endfunction()

add_library(fexmac STATIC ${FEXMAC_SRCS})
fexmac_setup(fexmac)

# The same library with the test-only hooks of fexmac_testing.h, for fexmac_hook_test only.
# The production forms above and below never contain them (checked after each is built).
add_library(fexmac_testing STATIC ${FEXMAC_SRCS})
fexmac_setup(fexmac_testing)
target_compile_definitions(fexmac_testing PRIVATE FEXMAC_TESTING=1)

set(FEXMAC_NO_HOOKS_CHECK "${CMAKE_CURRENT_SOURCE_DIR}/check_no_test_hooks.sh")

add_library(fexmac_shared SHARED ${FEXMAC_SRCS})
fexmac_setup(fexmac_shared)
set_target_properties(fexmac_shared PROPERTIES OUTPUT_NAME fexmac)
target_link_options(fexmac_shared PRIVATE "LINKER:-exported_symbols_list,${FEXMAC_EXPORTS}" "LINKER:-dead_strip")
set_property(TARGET fexmac_shared APPEND PROPERTY LINK_DEPENDS "${FEXMAC_EXPORTS}")
add_custom_command(TARGET fexmac_shared POST_BUILD
  COMMAND sh "${FEXMAC_NO_HOOKS_CHECK}" $<TARGET_FILE:fexmac_shared>
  VERBATIM)
add_custom_command(TARGET fexmac POST_BUILD
  COMMAND sh "${FEXMAC_NO_HOOKS_CHECK}" $<TARGET_FILE:fexmac>
  VERBATIM)

# The standalone archive. `ld -r` combines the library's objects with every archive the
# core needs into one object, keeping only what fexmac_* reaches and turning every other
# global symbol private (Apple's single-object prelink). The archive list matches what
# CMake links for the fexmac target; the C test below fails to link if one is missing.
#
# Built in two steps so that it carries its own build identity (the code cache key;
# DiskCacheMacOS.inl, MakePortIdentity): the first `ld -r` keeps every global symbol and
# leaves FEXCoreTranslatorBuildID at its weak zero definition; MakeBuildID.cmake hashes
# that object (SHA-256) into a strong definition; the second `ld -r` adds it and makes
# everything but fexmac_* private. The same sources, options and compiler give the same
# hash; any change to the translator's code gives another.
set(FEXMAC_BUNDLE_ARCHIVES
  $<TARGET_FILE:FEXCore> $<TARGET_FILE:Common> $<TARGET_FILE:JemallocLibs> $<TARGET_FILE:FEXCore_Base>
  $<TARGET_FILE:cpp-optparse> $<TARGET_FILE:tiny-json> $<TARGET_FILE:fmt> $<TARGET_FILE:xxhash>
  $<TARGET_FILE:cephes_128bit> $<TARGET_FILE:softfloat_3e> $<TARGET_FILE:rpmalloc>)
set(FEXMAC_BUNDLE_DEPENDS FEXCore Common JemallocLibs FEXCore_Base cpp-optparse tiny-json fmt xxhash cephes_128bit softfloat_3e rpmalloc
  "${FEXMAC_EXPORTS}" "${FEXMAC_NO_HOOKS_CHECK}" "${CMAKE_CURRENT_SOURCE_DIR}/MakeBuildID.cmake")
# The prelink runs the compiler driver by hand, so it gets the build's SDK and deployment
# target by hand too: without them it uses xcrun's default SDK, and with another toolchain
# (an Xcode leg) the bundle's object is made for another macOS than the rest of the build
# ("object file ... was built for newer 'macOS' version (28.0) than being linked (26.5)").
set(FEXMAC_PRELINK_FLAGS -arch arm64)
if (CMAKE_OSX_SYSROOT)
  list(APPEND FEXMAC_PRELINK_FLAGS -isysroot "${CMAKE_OSX_SYSROOT}")
endif()
if (CMAKE_OSX_DEPLOYMENT_TARGET)
  list(APPEND FEXMAC_PRELINK_FLAGS "-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()
function(fexmac_bundle_from Library Bundle Name)
  set(Stage1 "${CMAKE_CURRENT_BINARY_DIR}/${Name}_stage1.o")
  set(IDSource "${CMAKE_CURRENT_BINARY_DIR}/${Name}_build_id.c")
  set(IDObject "${CMAKE_CURRENT_BINARY_DIR}/${Name}_build_id.o")
  set(Prelinked "${CMAKE_CURRENT_BINARY_DIR}/${Name}_prelinked.o")
  add_custom_command(
    OUTPUT "${Bundle}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/Lib"
    COMMAND ${CMAKE_CXX_COMPILER} ${FEXMAC_PRELINK_FLAGS} -nostdlib -r -o "${Stage1}"
      -Wl,-force_load,$<TARGET_FILE:${Library}> ${FEXMAC_BUNDLE_ARCHIVES}
    COMMAND ${CMAKE_COMMAND} -DOBJECT=${Stage1} -DOUTPUT=${IDSource} -P "${CMAKE_CURRENT_SOURCE_DIR}/MakeBuildID.cmake"
    COMMAND ${CMAKE_C_COMPILER} ${FEXMAC_PRELINK_FLAGS} -c -o "${IDObject}" "${IDSource}"
    COMMAND ${CMAKE_CXX_COMPILER} ${FEXMAC_PRELINK_FLAGS} -nostdlib -r -o "${Prelinked}" "${Stage1}" "${IDObject}"
      -Wl,-exported_symbols_list,${FEXMAC_EXPORTS}
    COMMAND ${CMAKE_COMMAND} -E rm -f "${Bundle}"
    COMMAND libtool -static -no_warning_for_no_symbols -o "${Bundle}" "${Prelinked}"
    COMMAND sh "${FEXMAC_NO_HOOKS_CHECK}" "${Bundle}"
    DEPENDS ${Library} ${FEXMAC_BUNDLE_DEPENDS}
    COMMENT "Prelinking the standalone archive ${Name}"
    VERBATIM)
endfunction()
set(FEXMAC_BUNDLE "${CMAKE_BINARY_DIR}/Lib/libfexmac_bundle.a")
fexmac_bundle_from(fexmac "${FEXMAC_BUNDLE}" fexmac)
add_custom_target(fexmac_bundle ALL DEPENDS "${FEXMAC_BUNDLE}")

# Tests that use the public header only, written in C, linked the way an outside
# project would link: the standalone archive plus libc++.
add_executable(fexmac_c_test tests/CApiTest.c tests/FaultHandlingTest.c tests/VectorOrderingTest.c tests/RepStringTest.c
               tests/OrderingSwitchTest.c tests/NullTransferTest.c tests/TestSupport.c tests/NoFramePointer.c)
set_source_files_properties(tests/NoFramePointer.c PROPERTIES COMPILE_OPTIONS "-fomit-frame-pointer;-O2")
set_target_properties(fexmac_c_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_c_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_c_test PRIVATE -Wall -Wextra -Wshadow -Werror -pedantic)
add_dependencies(fexmac_c_test fexmac_bundle)
target_link_libraries(fexmac_c_test PRIVATE "${FEXMAC_BUNDLE}" c++)
set_property(TARGET fexmac_c_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
target_link_libraries(fexmac_c_test PRIVATE Threads::Threads)

# The state-comparison tool driven by Scripts/macos_fault_diff.py.
add_executable(fexmac_fault_diff tests/FaultDiffTool.c)
set_target_properties(fexmac_fault_diff PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_fault_diff PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(fexmac_fault_diff PRIVATE -Wall -Wextra -Werror)
add_dependencies(fexmac_fault_diff fexmac_bundle)
target_link_libraries(fexmac_fault_diff PRIVATE "${FEXMAC_BUNDLE}" c++)
set_property(TARGET fexmac_fault_diff APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")

# Tests of behaviour that needs the test-only hooks: a fault inside the library's
# handler, and where core messages go. Linked against the fexmac_testing build.
add_executable(fexmac_hook_test tests/HookTest.c tests/OrderingSwitchTest.c tests/TestSupport.c)
# The ordering-switch subtests with their hook-only checks and deliberately broken switches.
target_compile_definitions(fexmac_hook_test PRIVATE ORDERING_SWITCH_HOOKS=1)
set_target_properties(fexmac_hook_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_hook_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_hook_test PRIVATE -Wall -Wextra -Wshadow -Werror -pedantic)
target_link_libraries(fexmac_hook_test PRIVATE fexmac_testing)

# The round 4 library tests (floating-point mode at the boundary, CPU count, protections
# after destroy, cache identity, mixed pages and the cache), linked like fexmac_c_test.
add_executable(fexmac_library_test tests/LibraryTest.c tests/FPModeTest.c tests/CPUCountTest.c tests/DestroyProtTest.c tests/CacheIdentityTest.c tests/MixedPageCacheTest.c tests/SentSignalTest.c tests/SentStormTest.c tests/TestSupport.c)
set_target_properties(fexmac_library_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_library_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_library_test PRIVATE -Wall -Wextra -Wshadow -Werror -pedantic)
add_dependencies(fexmac_library_test fexmac_bundle)
target_link_libraries(fexmac_library_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_library_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")

# The system call round trip benchmark (the hot path of the floating-point mode switch).
add_executable(fexmac_syscall_bench tests/SyscallRoundTrip.c)
set_target_properties(fexmac_syscall_bench PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_syscall_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(fexmac_syscall_bench PRIVATE -Wall -Wextra -Werror)
add_dependencies(fexmac_syscall_bench fexmac_bundle)
target_link_libraries(fexmac_syscall_bench PRIVATE "${FEXMAC_BUNDLE}" c++)
set_property(TARGET fexmac_syscall_bench APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")

# Host-call points, guest calls and nesting (round 4, task B). fexmac_hostcall_test links
# like an outside program; fexmac_hostcall_hook_test adds the subtests that need the
# test-only build. HostCallThrow.cpp throws a C++ exception from a host function.
foreach(HostCallTarget fexmac_hostcall_test fexmac_hostcall_hook_test)
  add_executable(${HostCallTarget} tests/HostCallTest.c tests/HostCallThrow.cpp tests/ForeignMemoryTest.c tests/TestSupport.c)
  set_target_properties(${HostCallTarget} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
  target_include_directories(${HostCallTarget} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_options(${HostCallTarget} PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Wshadow -Werror -pedantic>)
  target_link_libraries(${HostCallTarget} PRIVATE Threads::Threads)
endforeach()
add_dependencies(fexmac_hostcall_test fexmac_bundle)
target_link_libraries(fexmac_hostcall_test PRIVATE "${FEXMAC_BUNDLE}" c++)
set_property(TARGET fexmac_hostcall_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
target_compile_definitions(fexmac_hostcall_hook_test PRIVATE HOSTCALL_HOOKS=1)
target_link_libraries(fexmac_hostcall_hook_test PRIVATE fexmac_testing)

# Guest memory changed behind the library's back (fexmac 2.4): linked as an outside
# program, and the protection-ownership races with the test hooks.
add_executable(fexmac_memory_test tests/MemoryChangeTest.c tests/TestSupport.c)
set_target_properties(fexmac_memory_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_test PRIVATE -Wall -Wextra -Wshadow -Werror -pedantic)
add_dependencies(fexmac_memory_test fexmac_bundle)
target_link_libraries(fexmac_memory_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
add_executable(fexmac_memory_review_test tests/MemoryReviewTest.c tests/TestSupport.c)
set_target_properties(fexmac_memory_review_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_review_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_review_test PRIVATE -Wall -Wextra -Wshadow -Werror -pedantic)
add_dependencies(fexmac_memory_review_test fexmac_bundle)
target_link_libraries(fexmac_memory_review_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_review_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
add_executable(fexmac_memory_review2_test tests/MemoryReview2Test.c tests/TestSupport.c)
set_target_properties(fexmac_memory_review2_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_review2_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_review2_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
add_dependencies(fexmac_memory_review2_test fexmac_bundle)
target_link_libraries(fexmac_memory_review2_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_review2_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
add_executable(fexmac_memory_review3_test tests/MemoryReview3Test.c tests/TestSupport.c)
set_target_properties(fexmac_memory_review3_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_review3_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_review3_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
add_dependencies(fexmac_memory_review3_test fexmac_bundle)
target_link_libraries(fexmac_memory_review3_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_review3_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
add_executable(fexmac_memory_review4_test tests/MemoryReview4Test.c tests/TestSupport.c)
set_target_properties(fexmac_memory_review4_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_review4_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_review4_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
add_dependencies(fexmac_memory_review4_test fexmac_bundle)
target_link_libraries(fexmac_memory_review4_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_review4_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
add_executable(fexmac_memory_review4_hook_test tests/MemoryReview4HookTest.c tests/TestSupport.c)
set_target_properties(fexmac_memory_review4_hook_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_memory_review4_hook_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_review4_hook_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
target_link_libraries(fexmac_memory_review4_hook_test PRIVATE fexmac_testing)
add_executable(fexmac_memory_review5_test tests/MemoryReview5Test.c tests/TestSupport.c)
set_target_properties(fexmac_memory_review5_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_review5_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_review5_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
add_dependencies(fexmac_memory_review5_test fexmac_bundle)
target_link_libraries(fexmac_memory_review5_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_review5_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
add_executable(fexmac_memory_review5_hook_test tests/MemoryReview5Test.c tests/TestSupport.c)
set_target_properties(fexmac_memory_review5_hook_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_memory_review5_hook_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(fexmac_memory_review5_hook_test PRIVATE FEXMAC_TESTING=1)
target_compile_options(fexmac_memory_review5_hook_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
target_link_libraries(fexmac_memory_review5_hook_test PRIVATE fexmac_testing)
add_executable(fexmac_memory_ownership_churn_test tests/MemoryOwnershipChurnTest.c)
set_target_properties(fexmac_memory_ownership_churn_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_ownership_churn_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_ownership_churn_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
add_dependencies(fexmac_memory_ownership_churn_test fexmac_bundle)
target_link_libraries(fexmac_memory_ownership_churn_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_ownership_churn_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
# The same with the test hooks: `fexmac_memory_ownership_churn_hook_test 5 nolock` is the
# control that must FAIL (no page lock: wide protections are seen).
add_executable(fexmac_memory_ownership_churn_hook_test tests/MemoryOwnershipChurnTest.c)
set_target_properties(fexmac_memory_ownership_churn_hook_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_memory_ownership_churn_hook_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(fexmac_memory_ownership_churn_hook_test PRIVATE OWN_TESTING=1)
target_compile_options(fexmac_memory_ownership_churn_hook_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
target_link_libraries(fexmac_memory_ownership_churn_hook_test PRIVATE fexmac_testing)
add_executable(fexmac_memory_ownership_test tests/MemoryOwnershipTest.c)
set_target_properties(fexmac_memory_ownership_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_ownership_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_ownership_test PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function -Werror)
add_dependencies(fexmac_memory_ownership_test fexmac_bundle)
target_link_libraries(fexmac_memory_ownership_test PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_ownership_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
add_executable(fexmac_memory_hook_test tests/MemoryHookTest.c tests/TestSupport.c)
set_target_properties(fexmac_memory_hook_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_memory_hook_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_memory_hook_test PRIVATE -Wall -Wextra -Wshadow -Werror -pedantic)
target_link_libraries(fexmac_memory_hook_test PRIVATE fexmac_testing)
# The cost of an announcement, a limit and a write-watch round trip.
add_executable(fexmac_memory_bench tests/MemoryBench.c)
set_target_properties(fexmac_memory_bench PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_memory_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(fexmac_memory_bench PRIVATE -Wall -Wextra -Werror)
add_dependencies(fexmac_memory_bench fexmac_bundle)
target_link_libraries(fexmac_memory_bench PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_memory_bench APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")

# The cost of a host call by each candidate mechanism (round 4, task B).
add_executable(fexmac_hostcall_bench tests/HostCallBench.c)
set_target_properties(fexmac_hostcall_bench PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_hostcall_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(fexmac_hostcall_bench PRIVATE -Wall -Wextra -Werror)
add_dependencies(fexmac_hostcall_bench fexmac_bundle)
target_link_libraries(fexmac_hostcall_bench PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_hostcall_bench APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")

# A deliberately different build of the library (one string differs; Library.cpp,
# FEXMAC_TEST_BUILD_VARIANT), as a standalone archive, for the cache identity test only.
add_library(fexmac_variant STATIC ${FEXMAC_SRCS})
fexmac_setup(fexmac_variant)
target_compile_definitions(fexmac_variant PRIVATE FEXMAC_TEST_BUILD_VARIANT=1)
set(FEXMAC_BUNDLE_VARIANT "${CMAKE_BINARY_DIR}/Lib/libfexmac_bundle_variant.a")
fexmac_bundle_from(fexmac_variant "${FEXMAC_BUNDLE_VARIANT}" fexmac_variant)
add_custom_target(fexmac_bundle_variant DEPENDS "${FEXMAC_BUNDLE_VARIANT}")

# The embedders the cache identity test runs: two binaries linked with the same library
# (different contents, so different LC_UUIDs), and one linked with the variant build.
set(FEXMAC_HELPER_BUNDLE_a "${FEXMAC_BUNDLE}")
set(FEXMAC_HELPER_BUNDLE_b "${FEXMAC_BUNDLE}")
set(FEXMAC_HELPER_BUNDLE_variant "${FEXMAC_BUNDLE_VARIANT}")
set(FEXMAC_HELPER_TARGET_a fexmac_bundle)
set(FEXMAC_HELPER_TARGET_b fexmac_bundle)
set(FEXMAC_HELPER_TARGET_variant fexmac_bundle_variant)
foreach(Helper a b variant)
  add_executable(fexmac_cache_identity_helper_${Helper} tests/CacheIdentityHelper.c)
  set_target_properties(fexmac_cache_identity_helper_${Helper} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  target_compile_definitions(fexmac_cache_identity_helper_${Helper} PRIVATE HELPER_NAME="${Helper}")
  target_include_directories(fexmac_cache_identity_helper_${Helper} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_compile_options(fexmac_cache_identity_helper_${Helper} PRIVATE -Wall -Wextra -Werror)
  add_dependencies(fexmac_cache_identity_helper_${Helper} ${FEXMAC_HELPER_TARGET_${Helper}})
  target_link_libraries(fexmac_cache_identity_helper_${Helper} PRIVATE "${FEXMAC_HELPER_BUNDLE_${Helper}}" c++)
  set_property(TARGET fexmac_cache_identity_helper_${Helper} APPEND PROPERTY LINK_DEPENDS "${FEXMAC_HELPER_BUNDLE_${Helper}}")
  add_dependencies(fexmac_library_test fexmac_cache_identity_helper_${Helper})
endforeach()

# The same embedder with the core linked in as the plain static library (no build step
# that identifies the translator): an embedder identity must be refused there.
add_executable(fexmac_cache_identity_helper_static tests/CacheIdentityHelper.c)
set_target_properties(fexmac_cache_identity_helper_static PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_compile_definitions(fexmac_cache_identity_helper_static PRIVATE HELPER_NAME="static")
target_compile_options(fexmac_cache_identity_helper_static PRIVATE -Wall -Wextra -Werror)
target_link_libraries(fexmac_cache_identity_helper_static PRIVATE fexmac)
add_dependencies(fexmac_library_test fexmac_cache_identity_helper_static)
# The same with a strong definition of the build identity linked in (final review of
# round 4, F5): it must not count as the translator's build identity.
add_executable(fexmac_cache_identity_helper_static_forged tests/CacheIdentityHelper.c tests/ForgedBuildID.c)
set_target_properties(fexmac_cache_identity_helper_static_forged PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_compile_definitions(fexmac_cache_identity_helper_static_forged PRIVATE HELPER_NAME="static_forged")
target_compile_options(fexmac_cache_identity_helper_static_forged PRIVATE -Wall -Wextra -Werror)
target_link_libraries(fexmac_cache_identity_helper_static_forged PRIVATE fexmac)
add_dependencies(fexmac_library_test fexmac_cache_identity_helper_static_forged)

# The round 4 tests that need the test-only hooks (fexmac_testing build).
add_executable(fexmac_library_hook_test tests/LibraryHookTest.c tests/TestSupport.c)
set_target_properties(fexmac_library_hook_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_library_hook_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_library_hook_test PRIVATE -Wall -Wextra -Wshadow -Werror -pedantic)
target_link_libraries(fexmac_library_hook_test PRIVATE fexmac_testing)

# The independent reviewer's tests of round 4 task B, adopted (ReviewTest.c, ReviewStress.c).
add_executable(fexmac_review_test tests/ReviewTest.c tests/ReviewStress.c tests/TestSupport.c)
set_target_properties(fexmac_review_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_review_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_review_test PRIVATE -Wall -Wextra -Wno-unused-function)
target_link_libraries(fexmac_review_test PRIVATE Threads::Threads)
add_dependencies(fexmac_review_test fexmac_bundle)
target_link_libraries(fexmac_review_test PRIVATE "${FEXMAC_BUNDLE}" c++)
set_property(TARGET fexmac_review_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")

# The dylib form of the cache identity test: a second dylib build differing by one string
# (FEXMAC_TEST_BUILD_VARIANT), and the helper embedder linked against each dylib (as built
# only: under the hardened runtime an ad hoc signed program cannot load an ad hoc dylib).
add_library(fexmac_shared_variant SHARED ${FEXMAC_SRCS})
fexmac_setup(fexmac_shared_variant)
set_target_properties(fexmac_shared_variant PROPERTIES OUTPUT_NAME fexmac LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/variantlib")
target_compile_definitions(fexmac_shared_variant PRIVATE FEXMAC_TEST_BUILD_VARIANT=1)
target_link_options(fexmac_shared_variant PRIVATE "LINKER:-exported_symbols_list,${FEXMAC_EXPORTS}" "LINKER:-dead_strip")
foreach(Helper shared shared_variant)
  add_executable(fexmac_cache_identity_helper_${Helper} tests/CacheIdentityHelper.c)
  set_target_properties(fexmac_cache_identity_helper_${Helper} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  target_compile_definitions(fexmac_cache_identity_helper_${Helper} PRIVATE HELPER_NAME="${Helper}")
  target_include_directories(fexmac_cache_identity_helper_${Helper} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_compile_options(fexmac_cache_identity_helper_${Helper} PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(fexmac_cache_identity_helper_${Helper} PRIVATE fexmac_${Helper})
  add_dependencies(fexmac_library_test fexmac_cache_identity_helper_${Helper})
endforeach()

# An example embedder (round 4 final review's first-embedder check, adopted): a program
# written from the documents alone, with its hand-written guest (needs nasm). Run by the
# round 4 suite as built and hardened: fexmac_example_first_embedder <guest.bin> [cache dir].
find_program(FEXMAC_NASM nasm)
if (FEXMAC_NASM)
  set(FEXMAC_EXAMPLE_GUEST "${CMAKE_BINARY_DIR}/Bin/first-embedder-guest.bin")
  add_custom_command(OUTPUT "${FEXMAC_EXAMPLE_GUEST}"
    COMMAND "${FEXMAC_NASM}" -f bin -DIMPORTS=0x600000100000 -DDATA=0x600000004000 -o "${FEXMAC_EXAMPLE_GUEST}"
      "${CMAKE_CURRENT_SOURCE_DIR}/examples/first-embedder/guest.asm"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/examples/first-embedder/guest.asm"
    COMMENT "Assembling the example embedder's guest" VERBATIM)
  add_custom_target(fexmac_example_guest ALL DEPENDS "${FEXMAC_EXAMPLE_GUEST}")
  add_executable(fexmac_example_first_embedder examples/first-embedder/embed.c)
  set_target_properties(fexmac_example_first_embedder PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  target_include_directories(fexmac_example_first_embedder PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_compile_options(fexmac_example_first_embedder PRIVATE -Wall -Wextra -pedantic)
  add_dependencies(fexmac_example_first_embedder fexmac_bundle fexmac_example_guest)
  target_link_libraries(fexmac_example_first_embedder PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
  set_property(TARGET fexmac_example_first_embedder APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
endif()

# What a caller waits for when guest threads enter new code at once (round 5, 1c). A
# measurement; Scripts/macos_startup_bench.py builds its guest and runs it.
add_executable(fexmac_startup_bench tests/StartupBench.c)
set_target_properties(fexmac_startup_bench PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(fexmac_startup_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(fexmac_startup_bench PRIVATE -Wall -Wextra -Werror)
add_dependencies(fexmac_startup_bench fexmac_bundle)
target_link_libraries(fexmac_startup_bench PRIVATE "${FEXMAC_BUNDLE}" c++ Threads::Threads)
set_property(TARGET fexmac_startup_bench APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")

# The host-call registry's page filter and table of sites (HostCallTables.h), checked
# directly against a model (round 5, adopted from the review's white-box harness).
add_executable(fexmac_registry_tables_test tests/RegistryTablesTest.cpp)
target_include_directories(fexmac_registry_tables_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_registry_tables_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(fexmac_registry_tables_test PRIVATE Threads::Threads)

# The core allocator (rpmalloc) as the build compiles it, white box: a heap given back at
# thread exit must not keep the dead thread's id (round 5 gate, tsan-allocator). The
# allocator's source is part of the test's translation unit, with FEX's definitions.
if (FEX_RPMALLOC_SOURCE)
  add_executable(fexmac_allocator_test tests/AllocatorHeapReleaseTest.c tests/AllocatorThreadExit.cpp)
  set_target_properties(fexmac_allocator_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
  target_include_directories(fexmac_allocator_test PRIVATE ${PROJECT_SOURCE_DIR}/External/rpmalloc/rpmalloc)
  # The rpmalloc target's own definitions, so the test's copy cannot drift from the library's.
  target_compile_definitions(fexmac_allocator_test PRIVATE "RPMALLOC_SOURCE=\"${FEX_RPMALLOC_SOURCE}\""
    $<TARGET_PROPERTY:rpmalloc,COMPILE_DEFINITIONS>)
  set_property(SOURCE tests/AllocatorHeapReleaseTest.c APPEND PROPERTY OBJECT_DEPENDS "${FEX_RPMALLOC_SOURCE}")
  target_link_libraries(fexmac_allocator_test PRIVATE Threads::Threads)
endif()

# Stress and interleaving tests of the host-call registry (round 5, adopted from the review):
# fexmac_registry_test links the standalone archive, fexmac_registry_hook_test the test-only
# build (REG_HOOKS: the subtests that pause readers and count the registry's slow paths).
foreach(RS fexmac_registry_test fexmac_registry_hook_test)
  add_executable(${RS} tests/RegistryStressTest.c tests/TestSupport.c)
  set_target_properties(${RS} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
  target_include_directories(${RS} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_options(${RS} PRIVATE -Wall -Wextra -Wno-unused-function)
  target_link_libraries(${RS} PRIVATE Threads::Threads)
endforeach()
add_dependencies(fexmac_registry_test fexmac_bundle)
target_link_libraries(fexmac_registry_test PRIVATE "${FEXMAC_BUNDLE}" c++)
set_property(TARGET fexmac_registry_test APPEND PROPERTY LINK_DEPENDS "${FEXMAC_BUNDLE}")
target_compile_definitions(fexmac_registry_hook_test PRIVATE REG_HOOKS=1)
target_link_libraries(fexmac_registry_hook_test PRIVATE fexmac_testing)

# The misaligned back-patch (round 5, 1a): the translator-level cross-modification test
# ("gap") and the stub tests. Linked against the fexmac_testing build.
add_executable(fexmac_backpatch_test tests/BackPatchTest.c tests/TestSupport.c)
set_target_properties(fexmac_backpatch_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_backpatch_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_backpatch_test PRIVATE -Wall -Wextra -Wshadow -Werror -pedantic)
target_link_libraries(fexmac_backpatch_test PRIVATE fexmac_testing)

# Signals sent to threads running guest code (round 5 gate): the two reviews' tests, adopted,
# and the rule's unit tests. Linked against the fexmac_testing build (the fault hook and the
# classification hooks).
add_executable(fexmac_sent_review_test tests/SentReviewTest.c tests/SentShapeTest.c tests/TestSupport.c)
set_target_properties(fexmac_sent_review_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_sent_review_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(fexmac_sent_review_test PRIVATE -Wall -Wextra -Wno-unused-function)
target_link_libraries(fexmac_sent_review_test PRIVATE fexmac_testing)

# The second review of round 5, 1a: the fused copy stub between two guest instructions
# (pair), its double store (dblstore-mis), mixed copies, overlaps, thread lifetimes.
add_executable(fexmac_review1b_test tests/Review1bTest.c tests/TestSupport.c)
set_target_properties(fexmac_review1b_test PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON LINKER_LANGUAGE CXX)
target_include_directories(fexmac_review1b_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_link_libraries(fexmac_review1b_test PRIVATE fexmac_testing)
