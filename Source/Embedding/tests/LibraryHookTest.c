/* SPDX-License-Identifier: MIT */
/*
 * fexmac_library_hook_test: round 4 tests that need the test-only hooks (the separate
 * fexmac_testing build, never in production artefacts):
 *  - a real failure to place a code buffer's guard page (the kernel refuses the mapping;
 *    fexmac_testing_fail_code_buffer_guards makes the request misaligned): thread creation
 *    fails cleanly and frees the buffer, the next one works; a later buffer that fails
 *    while translating ends the process with the reason;
 *  - thread creation racing the replacement of the shared code buffer (the current
 *    buffer pointer was read without a lock at thread creation).
 */
#include "TestSupport.h"
#include "fexmac_testing.h"

#include <mach/mach.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define GUARD_TEXT(MiB) "Couldn't make a " MiB " MiB code buffer: couldn't place the guard page after it (errno 22)"

static char LogText[4096];
static size_t LogLength;
static void RecordLog(fexmac_log_level Level, const char* Message, void* User) {
  (void)Level;
  (void)User;
  const size_t N = strlen(Message);
  if (LogLength + N + 2 < sizeof LogText) {
    memcpy(LogText + LogLength, Message, N);
    LogLength += N;
    LogText[LogLength++] = '\n';
    LogText[LogLength] = 0;
  }
}

static fexmac_context* CreateLoggingContext(void) {
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.log = RecordLog;
  fexmac_context* Context = NULL;
  if (fexmac_context_create(&Config, &Context) != FEXMAC_OK) {
    fprintf(stderr, "context\n");
    exit(2);
  }
  return Context;
}

static uint64_t VirtualSize(void) {
  task_vm_info_data_t Info;
  mach_msg_type_number_t Count = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&Info, &Count) != KERN_SUCCESS) {
    return 0;
  }
  return Info.virtual_size;
}

/* mov eax, imm32 (Value); hlt, at Code; runs it on Thread. */
static int RunValue(fexmac_thread* Thread, uint8_t* Code, uint32_t Value) {
  Code[0] = 0xB8;
  memcpy(Code + 1, &Value, 4);
  Code[5] = 0xF4;
  fexmac_x86_state S = GetState(Thread);
  S.rip = (uint64_t)Code;
  SetState(Thread, &S);
  const fexmac_stop Stop = Run(Thread);
  return Stop.reason == FEXMAC_STOP_HALT && (uint32_t)GetState(Thread).gpr[RAX] == Value;
}

static void TestGuardFailsFirst(void) {
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateLoggingContext();
  uint8_t* Code = MapGuestMemory(0x4000);
  const uint64_t Before = VirtualSize();
  for (int i = 0; i < 20; ++i) {
    CheckResult(fexmac_testing_fail_code_buffer_guards(Context, 1), FEXMAC_OK, "forcing the next guard mapping to fail");
    fexmac_thread* Thread = NULL;
    const fexmac_result R = fexmac_thread_create(Context, &Thread);
    if (i == 0 || R != FEXMAC_ERROR_OUT_OF_MEMORY) {
      CheckResult(R, FEXMAC_ERROR_OUT_OF_MEMORY, "creating the first thread when its code buffer's guard cannot be placed");
      Check(Thread == NULL, "no thread was returned");
    }
  }
  const uint64_t After = VirtualSize();
  Check(strstr(LogText, GUARD_TEXT("16")) != NULL, "the reason was logged (\"" GUARD_TEXT("16") "\")");
  Check(After < Before + (64ull << 20), "20 failed 16 MiB code buffers were freed (virtual size %llu MiB before, %llu MiB after)",
        (unsigned long long)(Before >> 20), (unsigned long long)(After >> 20));
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)Code, 0);
  Check(RunValue(Thread, Code, 42), "the next attempt creates a thread that runs");
  Shared[0] = 1;
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* A later buffer while translating: no way back to the embedder, so the process stops
 * with the reason (as for a failed allocation, HookTest.c code-buffer-later-fails-dies). */
static void TestGuardFailsLaterDies(void) {
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Code = MapGuestMemory(0x10000);
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)Code, 0);
  Check(RunValue(Thread, Code, 1), "ran once");
  uint64_t Used = 0, Usable = 0;
  fexmac_testing_code_buffer_use(Thread, &Used, &Usable);
  fexmac_testing_set_code_buffer_used(Thread, Usable - 16);
  fexmac_testing_fail_code_buffer_guards(Context, 1);
  Shared[0] = 1;
  RunValue(Thread, Code + 0x100, 2);
  printf("  FAIL: survived a failed guard mapping while translating\n");
  exit(1);
}

/* Thread creation against code buffer replacement. One host thread keeps filling the
 * current buffer (fexmac_testing_set_code_buffer_used) and translating a new block, so the
 * context makes a new shared buffer each time; two others create and destroy guest
 * threads (each creation reads the current buffer) and run code on them. */
static fexmac_context* RaceContext;
static atomic_int RaceStop;
static atomic_ulong Replacements, Creations;
static void* Replacer(void* Arg) {
  (void)Arg;
  uint8_t* Code = MapGuestMemory(0x100000);
  fexmac_thread* Thread = CreateThreadAt(RaceContext, (uint64_t)Code, 0);
  uint32_t Slot = 0;
  while (!atomic_load(&RaceStop)) {
    uint64_t Used = 0, Usable = 0;
    fexmac_testing_code_buffer_use(Thread, &Used, &Usable);
    fexmac_testing_set_code_buffer_used(Thread, Usable - 16);
    /* Discarded first, so it is translated again (into the new buffer). */
    uint8_t* At = Code + (Slot % 0x1000) * 0x100;
    fexmac_invalidate(RaceContext, (uint64_t)At, 0x100);
    if (!RunValue(Thread, At, Slot % 0x1000)) {
      Check(0, "replacer: wrong result at slot %u", Slot);
      break;
    }
    ++Slot;
    atomic_fetch_add(&Replacements, 1);
  }
  fexmac_thread_destroy(Thread);
  return NULL;
}
static void* Creator(void* Arg) {
  (void)Arg;
  uint8_t* Code = MapGuestMemory(0x4000);
  uint32_t N = 0;
  while (!atomic_load(&RaceStop)) {
    fexmac_thread* Thread = NULL;
    if (fexmac_thread_create(RaceContext, &Thread) != FEXMAC_OK) {
      Check(0, "creator: fexmac_thread_create failed");
      break;
    }
    if ((++N & 7) == 0 && !RunValue(Thread, Code, 7)) {
      Check(0, "creator: a new thread ran wrongly");
    }
    fexmac_thread_destroy(Thread);
    atomic_fetch_add(&Creations, 1);
  }
  return NULL;
}
static void TestCreationRacesReplacement(void) {
  fexmac_install_fault_handlers();
  RaceContext = CreateContext(NULL, NULL);
  const char* Env = getenv("FEXMAC_RACE_SECONDS");
  const int Seconds = Env ? atoi(Env) : 5;
  pthread_t R, C1, C2;
  pthread_create(&R, NULL, Replacer, NULL);
  pthread_create(&C1, NULL, Creator, NULL);
  pthread_create(&C2, NULL, Creator, NULL);
  sleep((unsigned)Seconds);
  atomic_store(&RaceStop, 1);
  pthread_join(R, NULL);
  pthread_join(C1, NULL);
  pthread_join(C2, NULL);
  printf("  %lu code buffer replacements, %lu thread creations in %d s\n", atomic_load(&Replacements), atomic_load(&Creations), Seconds);
  Check(atomic_load(&Replacements) > 100 && atomic_load(&Creations) > 100, "both sides ran");
  fexmac_context_destroy(RaceContext);
}

/* The sent-signal decision for instructions the core emits but the M6 cannot execute
 * (FEAT_MOPS CPY* / SET*, which it uses for rep movs / rep stos where the host has MOPS)
 * and DC ZVA (clzero where the host has it). NEVER EXECUTED ON HARDWARE: the encodings
 * are fed to the decoder in a signal context built here. A data-abort syndrome with
 * address 0 (as macOS gives a signal sent from another thread), pc at the instruction:
 * a real fault at 0 must stay a fault, an instruction that cannot address 0 means sent. */
static int Decide(uint32_t Inst, const uint64_t* Regs, size_t RegCount) {
  static uint32_t Code[4];
  Code[0] = Inst;
  _STRUCT_MCONTEXT64 M;
  memset(&M, 0, sizeof M);
  M.__es.__esr = 0x92000007; /* data abort, translation fault */
  M.__es.__far = 0;
  M.__ss.__pc = (uint64_t)(uintptr_t)Code;
  M.__ss.__sp = 0x16f000000ull;
  for (size_t i = 0; i < RegCount; ++i) {
    M.__ss.__x[i] = Regs[i];
  }
  ucontext_t U;
  memset(&U, 0, sizeof U);
  U.uc_mcontext = &M;
  siginfo_t Info;
  memset(&Info, 0, sizeof Info);
  Info.si_signo = SIGSEGV;
  Info.si_code = SEGV_ACCERR;
  Info.si_addr = NULL;
  return fexmac_testing_is_sent_signal(&Info, &U);
}
static void TestSentDecodeMOPS(void) {
  const uint64_t Big = 0x10000000ull, Big2 = 0x20000000ull;
  const struct {
    const char* Name;
    uint32_t Inst;
    uint64_t X0, X1, X2, X3;
    int Sent;
  } Cases[] = {
    /* cpyfp [x0]!, [x1]!, x2! : destination x0, source x1, size x2 */
    {"cpyfp, destination 0", 0x19010440u, 0, Big, 64, 0, 0},
    {"cpyfp, source 0", 0x19010440u, Big, 0, 64, 0, 0},
    {"cpyfp, both far from 0 (small size)", 0x19010440u, Big, Big2, 64, 0, 1},
    {"cpyfp, both far from 0 (size 0)", 0x19010440u, Big, Big2, 0, 0, 1},
    /* cpyfm, the main part: option A keeps end addresses and a negative size */
    {"cpyfm, end address plus negative size reaches 0", 0x19410440u, 0x1000, Big, (uint64_t)-0x1000, 0, 0},
    /* setp [x0]!, x1!, x2 : destination x0, size x1, value x2 */
    {"setp, destination 0, large size", 0x19C20420u, 0, 0x100000, 0x41, 0, 0},
    {"setp, destination far from 0, small size", 0x19C20420u, Big, 64, 0, 0, 1},
    {"sete, destination far from 0, value 0", 0x19C28420u, Big, 64, 0, 0, 1},
    /* dc zva, x3 */
    {"dc zva, address 0", 0xD50B7423u, Big, Big, Big, 0, 0},
    {"dc zva, address far from 0", 0xD50B7423u, 0, 0, 0, Big, 1},
    /* controls: an ordinary load from x0, and an ALU instruction */
    {"ldr w1, [x0] with x0 = 0", 0xB9400001u, 0, 0, 0, 0, 0},
    {"ldr w1, [x0] with x0 far from 0", 0xB9400001u, Big, 0, 0, 0, 1},
    {"add x0, x0, #1", 0x91000400u, 0, 0, 0, 0, 1},
  };
  for (unsigned i = 0; i < sizeof Cases / sizeof Cases[0]; ++i) {
    const uint64_t Regs[4] = {Cases[i].X0, Cases[i].X1, Cases[i].X2, Cases[i].X3};
    const int Got = Decide(Cases[i].Inst, Regs, 4);
    Check(Got == Cases[i].Sent, "%s (0x%08x): %s (expected %s)", Cases[i].Name, Cases[i].Inst, Got ? "sent" : "fault", Cases[i].Sent ? "sent" : "fault");
  }
}

static const struct Subtest Subtests[] = {
  {"sent-decode-mops-not-executed", TestSentDecodeMOPS, 0, NULL, NULL, 0},
  {"code-buffer-guard-fails-first", TestGuardFailsFirst, 0, NULL, NULL, 1},
  {"code-buffer-guard-fails-later-dies", TestGuardFailsLaterDies, SIGILL, GUARD_TEXT("32"), NULL, 1},
  {"code-buffer-creation-race", TestCreationRacesReplacement, 0, NULL, NULL, 0},
};

int main(int argc, char** argv) {
  return RunSubtests(argc, argv, Subtests, sizeof(Subtests) / sizeof(Subtests[0]), 120);
}
