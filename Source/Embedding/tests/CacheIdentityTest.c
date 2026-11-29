/* SPDX-License-Identifier: MIT */
/*
 * The code cache across binaries (fexmac_config.cache_build_identity,
 * fexmac_context_cache_identity). Runs the helper embedders (CacheIdentityHelper.c),
 * which sit next to this test (or in FEXMAC_HELPER_DIR):
 *  - _a and _b: two different binaries (different LC_UUIDs) linked with the same
 *    library; _variant: the same sources built as a deliberately different library.
 * Expected:
 *  - without an embedder identity, a cache made by _a is not used by _b (each binary is
 *    its own bucket: compiled everything, a different bucket identity);
 *  - with the same embedder identity, _b uses _a's cache (compiled 0) and reports the same
 *    bucket identity;
 *  - _variant with that same identity does not (the translator's own build identity
 *    stays in the key): compiled everything, another bucket;
 *  - another embedder identity is another bucket.
 */
#include "TestSupport.h"

#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

struct HelperResult {
  int Ok;
  unsigned long long Compiled, Loaded;
  unsigned State;
  char Identity[256];
  char UUID[64];
  char Line[1024];
};

static void HelperPath(char* Out, size_t Size, const char* Name) {
  const char* Dir = getenv("FEXMAC_HELPER_DIR");
  char Self[1024];
  uint32_t SelfSize = sizeof Self;
  if (!Dir) {
    if (_NSGetExecutablePath(Self, &SelfSize) != 0) {
      snprintf(Out, Size, "%s", Name);
      return;
    }
    char* Slash = strrchr(Self, '/');
    if (Slash) {
      *Slash = 0;
    }
    Dir = Self;
  }
  snprintf(Out, Size, "%s/fexmac_cache_identity_helper_%s", Dir, Name);
}

static struct HelperResult RunHelper(const char* Name, const char* CacheDir, const char* Identity) {
  struct HelperResult R;
  memset(&R, 0, sizeof R);
  char Path[1200];
  HelperPath(Path, sizeof Path, Name);
  int Pipe[2];
  if (pipe(Pipe) != 0) {
    return R;
  }
  posix_spawn_file_actions_t Actions;
  posix_spawn_file_actions_init(&Actions);
  posix_spawn_file_actions_adddup2(&Actions, Pipe[1], 1);
  posix_spawn_file_actions_addclose(&Actions, Pipe[0]);
  char* Argv[] = {Path, (char*)CacheDir, (char*)Identity, NULL};
  pid_t Pid;
  if (posix_spawn(&Pid, Path, &Actions, NULL, Argv, environ) != 0) {
    close(Pipe[0]);
    close(Pipe[1]);
    snprintf(R.Line, sizeof R.Line, "cannot run %s", Path);
    return R;
  }
  posix_spawn_file_actions_destroy(&Actions);
  close(Pipe[1]);
  size_t Length = 0;
  ssize_t N;
  while (Length + 1 < sizeof R.Line && (N = read(Pipe[0], R.Line + Length, sizeof R.Line - 1 - Length)) > 0) {
    Length += (size_t)N;
  }
  R.Line[Length] = 0;
  close(Pipe[0]);
  int Status = 0;
  waitpid(Pid, &Status, 0);
  if (Length && R.Line[Length - 1] == '\n') {
    R.Line[Length - 1] = 0;
  }
  const char* At = strstr(R.Line, "compiled ");
  R.Ok = WIFEXITED(Status) && WEXITSTATUS(Status) == 0 && At &&
         sscanf(At, "compiled %llu loaded %llu state %u identity %255s uuid %63s", &R.Compiled, &R.Loaded, &R.State, R.Identity, R.UUID) == 5;
  printf("  %s %s %s: %s\n", Name, Identity, CacheDir, R.Line);
  return R;
}

static void TestCrossBinary(void) {
  char DirNone[256], DirShared[256];
  MakeTestTempDir(DirNone, sizeof DirNone, "cache-identity-none");
  MakeTestTempDir(DirShared, sizeof DirShared, "cache-identity-shared");

  /* No embedder identity: each binary is its own bucket. */
  const struct HelperResult A0 = RunHelper("a", DirNone, "-");
  const struct HelperResult B0 = RunHelper("b", DirNone, "-");
  Check(A0.Ok && B0.Ok, "helpers ran");
  Check(strcmp(A0.UUID, B0.UUID) != 0, "the two helpers are different binaries (LC_UUID %s and %s)", A0.UUID, B0.UUID);
  Check(A0.Compiled > 0 && A0.State == FEXMAC_CACHE_ACTIVE, "a, cold, no identity: compiled %llu (cache state %u)", A0.Compiled, A0.State);
  /* "loaded" also counts blocks a run serves from entries it made itself (one compile can
   * cover several entry points), so the measure is what was compiled. */
  Check(B0.Compiled == A0.Compiled, "b after a, no identity: compiled %llu of %llu: a's cache is not used", B0.Compiled, A0.Compiled);
  Check(strcmp(A0.Identity, B0.Identity) != 0, "and the two report different bucket identities (%s, %s)", A0.Identity, B0.Identity);
  const struct HelperResult A0b = RunHelper("a", DirNone, "-");
  Check(A0b.Ok && A0b.Compiled == 0 && A0b.Loaded > 0 && strcmp(A0b.Identity, A0.Identity) == 0,
        "a again, no identity: compiled %llu, loaded %llu, same bucket (the cache works for one binary)", A0b.Compiled, A0b.Loaded);

  /* The same embedder identity: shared deliberately. */
  const struct HelperResult A1 = RunHelper("a", DirShared, "example-game-build-1");
  const struct HelperResult B1 = RunHelper("b", DirShared, "example-game-build-1");
  Check(A1.Ok && A1.Compiled > 0, "a, cold, identity example-game-build-1: compiled %llu", A1.Compiled);
  Check(B1.Ok && B1.Compiled == 0 && B1.Loaded > 0, "b after a, same identity: compiled %llu, loaded %llu (a's cache used)", B1.Compiled, B1.Loaded);
  Check(B1.Ok && strcmp(A1.Identity, B1.Identity) == 0, "and the same bucket identity (%s, %s)", A1.Identity, B1.Identity);
  Check(strcmp(A1.Identity, A0.Identity) != 0, "an identity makes another bucket than the binary's own");

  /* A different build of the library with the same embedder identity. */
  const struct HelperResult V1 = RunHelper("variant", DirShared, "example-game-build-1");
  Check(V1.Ok && V1.Compiled == A1.Compiled, "variant library, same identity: compiled %llu of %llu (not shared)", V1.Compiled, A1.Compiled);
  Check(V1.Ok && strcmp(V1.Identity, A1.Identity) != 0, "and another bucket identity (%s)", V1.Identity);

  /* The core linked in without the archive's build identity: only the program's LC_UUID
   * identifies the translator, so an embedder identity is refused. */
  const struct HelperResult S1 = RunHelper("static", DirShared, "example-game-build-1");
  Check(strstr(S1.Line, "create not supported") != NULL, "core linked without a build identity: an embedder identity is refused (%s)",
        S1.Line);
  /* With a strong definition of the build identity symbol linked in: still refused, and
   * not sharing the archive helpers' bucket (final review of round 4, F5). */
  const struct HelperResult F1 = RunHelper("static_forged", DirShared, "example-game-build-1");
  Check(strstr(F1.Line, "create not supported") != NULL, "a forged build identity symbol does not identify the translator (%s)", F1.Line);
  const struct HelperResult S0 = RunHelper("static", DirNone, "-");
  Check(S0.Ok && S0.Compiled == A0.Compiled, "and without one it works as before (compiled %llu)", S0.Compiled);

  /* Another embedder identity. */
  const struct HelperResult B2 = RunHelper("b", DirShared, "example-game-build-2");
  Check(B2.Ok && B2.Compiled == A1.Compiled && strcmp(B2.Identity, A1.Identity) != 0, "another identity: compiled %llu of %llu, another bucket",
        B2.Compiled, A1.Compiled);
}

/* The dylib form: libfexmac.dylib and a variant dylib (one string differs), each loaded
 * by its own helper. The core's image is the dylib, so its LC_UUID identifies the
 * translator build, and must stay in the key when an embedder identity is given. Runs
 * as built only: a program signed for the hardened runtime ad hoc cannot load an ad hoc
 * signed dylib (library validation), and the helpers are found next to the test. */
static void TestDylib(void) {
  char Dir[256];
  MakeTestTempDir(Dir, sizeof Dir, "cache-identity-dylib");
  const struct HelperResult A = RunHelper("shared", Dir, "example-game-build-1");
  if (!A.Ok && (strstr(A.Line, "cannot run") || A.Line[0] == 0)) {
    printf("  skipped: the dylib helpers do not run here (a hardened copy cannot load an ad hoc dylib)\n");
    return;
  }
  const struct HelperResult V = RunHelper("shared_variant", Dir, "example-game-build-1");
  const struct HelperResult A2 = RunHelper("shared", Dir, "example-game-build-1");
  Check(A.Ok && V.Ok && A2.Ok, "dylib helpers ran");
  Check(A.Compiled > 0, "dylib, identity: compiled %llu cold", A.Compiled);
  Check(V.Compiled == A.Compiled, "a variant dylib build with the same identity compiles everything (%llu of %llu): no sharing across builds",
        V.Compiled, A.Compiled);
  Check(strcmp(V.Identity, A.Identity) != 0, "and reports another bucket (%s, %s)", A.Identity, V.Identity);
  Check(A2.Compiled == 0 && strcmp(A2.Identity, A.Identity) == 0, "the same dylib again uses its cache (compiled %llu)", A2.Compiled);
}

static fexmac_result CreateWith(int CacheOn, const void* Identity, size_t Size, fexmac_context** Out) {
  fexmac_config Config;
  fexmac_config_init(&Config);
  static char Dir[256];
  if (!Dir[0]) {
    MakeTestTempDir(Dir, sizeof Dir, "cache-identity-api");
  }
  Config.code_cache_enabled = (uint32_t)CacheOn;
  Config.code_cache_directory = CacheOn ? Dir : NULL;
  Config.cache_build_identity = Identity;
  Config.cache_build_identity_size = Size;
  *Out = NULL;
  return fexmac_context_create(&Config, Out);
}

static void TestIdentityArguments(void) {
  static const char Long[300] = {'x'};
  fexmac_context* Context;
  CheckResult(CreateWith(0, "id", 2, &Context), FEXMAC_ERROR_BAD_CONFIG, "an identity with the cache off");
  CheckResult(CreateWith(1, "id", 0, &Context), FEXMAC_ERROR_BAD_CONFIG, "an identity pointer with size 0");
  CheckResult(CreateWith(1, NULL, 2, &Context), FEXMAC_ERROR_BAD_CONFIG, "a size without an identity");
  CheckResult(CreateWith(1, Long, 257, &Context), FEXMAC_ERROR_BAD_CONFIG, "an identity of 257 bytes");
  CheckResult(CreateWith(1, Long, 256, &Context), FEXMAC_OK, "an identity of 256 bytes");
  char Buffer[FEXMAC_CACHE_IDENTITY_SIZE];
  CheckResult(fexmac_context_cache_identity(Context, Buffer, sizeof Buffer - 1), FEXMAC_ERROR_INVALID_ARGUMENT, "a buffer shorter than FEXMAC_CACHE_IDENTITY_SIZE");
  CheckResult(fexmac_context_cache_identity(Context, NULL, sizeof Buffer), FEXMAC_ERROR_INVALID_ARGUMENT, "a NULL buffer");
  CheckResult(fexmac_context_cache_identity(Context, Buffer, sizeof Buffer), FEXMAC_OK, "the identity");
  Check(strlen(Buffer) == 33, "identity text %s", Buffer);
  fexmac_context_destroy(Context);
  CheckResult(CreateWith(0, NULL, 0, &Context), FEXMAC_OK, "no cache");
  CheckResult(fexmac_context_cache_identity(Context, Buffer, sizeof Buffer), FEXMAC_ERROR_UNSUPPORTED, "the identity with the cache off");
  fexmac_context_destroy(Context);
  CheckResult(fexmac_context_cache_identity(Context, Buffer, sizeof Buffer), FEXMAC_ERROR_INVALID_HANDLE, "the identity of a destroyed context");
}

const struct Subtest CacheIdentitySubtests[] = {
  {"cache-identity-cross-binary", TestCrossBinary, 0, NULL, NULL, 0},
  {"cache-identity-arguments", TestIdentityArguments, 0, NULL, NULL, 0},
  {"cache-identity-dylib", TestDylib, 0, NULL, NULL, 0},
};
const size_t CacheIdentitySubtestCount = sizeof(CacheIdentitySubtests) / sizeof(CacheIdentitySubtests[0]);
