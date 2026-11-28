/* SPDX-License-Identifier: MIT */
/*
 * A small embedder for the cache identity test (CacheIdentityTest.c): runs fixed guest
 * code with the code cache in a given directory, optionally with an embedder build
 * identity, and prints what the cache did.
 *
 *   helper <cache directory> <identity | ->
 *
 * Output, one line: "compiled N loaded N state N identity <bucket identity> uuid <LC_UUID>".
 * Built several times (fexmac_cache_identity_helper_a and _b from the same library,
 * _variant from a deliberately different build of it), with HELPER_NAME making each
 * binary's contents, and so its LC_UUID, differ.
 */
#include "fexmac.h"

#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#ifndef HELPER_NAME
#define HELPER_NAME "helper"
#endif
const char* volatile HelperName = HELPER_NAME;

static void QuietLog(fexmac_log_level Level, const char* Message, void* User) {
  (void)Level;
  (void)Message;
  (void)User;
}

static void PrintOwnUUID(void) {
  const struct mach_header_64* Header = (const struct mach_header_64*)_dyld_get_image_header(0);
  const struct load_command* Command = (const struct load_command*)(Header + 1);
  for (uint32_t i = 0; i < Header->ncmds; ++i) {
    if (Command->cmd == LC_UUID) {
      const uint8_t* U = ((const struct uuid_command*)Command)->uuid;
      for (int j = 0; j < 16; ++j) {
        printf("%02x", U[j]);
      }
      return;
    }
    Command = (const struct load_command*)((const uint8_t*)Command + Command->cmdsize);
  }
  printf("none");
}

int main(int argc, char** argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <cache directory> <identity | ->\n", argv[0]);
    return 2;
  }
  fexmac_install_fault_handlers();
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.code_cache_enabled = 1;
  Config.code_cache_directory = argv[1];
  Config.log = QuietLog;
  /* One block per jump, so the run translates 41 blocks. */
  static const fexmac_option Options[] = {{"MULTIBLOCK", "0"}};
  Config.options = Options;
  Config.option_count = 1;
  const int WithIdentity = strcmp(argv[2], "-") != 0;
#ifdef FEXMAC_CACHE_IDENTITY_SIZE
  if (WithIdentity) {
    Config.cache_build_identity = argv[2];
    Config.cache_build_identity_size = strlen(argv[2]);
  }
#else
  if (WithIdentity) {
    printf("identity-unsupported ");
  }
#endif
  fexmac_context* Context = NULL;
  const fexmac_result Created = fexmac_context_create(&Config, &Context);
  if (Created != FEXMAC_OK) {
    printf("create %s\n", fexmac_result_string(Created));
    return 0;
  }

  /* 40 blocks: add eax, i; jmp to the next 16-byte slot; then hlt. */
  uint8_t* Code = mmap((void*)0x600000000000ull, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (Code == MAP_FAILED) {
    return 3;
  }
  memset(Code, 0xCC, 0x4000);
  for (int i = 0; i < 40; ++i) {
    uint8_t* Slot = Code + i * 16;
    Slot[0] = 0x05; /* add eax, imm32 */
    const uint32_t Imm = (uint32_t)i + 1;
    memcpy(Slot + 1, &Imm, 4);
    Slot[5] = 0xE9; /* jmp rel32 to the next slot */
    const int32_t Rel = 16 - 10;
    memcpy(Slot + 6, &Rel, 4);
  }
  Code[40 * 16] = 0xF4;
  fexmac_memory_map(Context, (uint64_t)Code, 0x4000, FEXMAC_PROT_READ | FEXMAC_PROT_EXEC);
  fexmac_thread* Thread = NULL;
  fexmac_thread_create(Context, &Thread);
  fexmac_x86_state S;
  fexmac_x86_state_init(&S);
  fexmac_thread_get_state(Thread, &S);
  S.rip = (uint64_t)Code;
  fexmac_thread_set_state(Thread, &S);
  fexmac_stop Stop;
  fexmac_stop_init(&Stop);
  fexmac_thread_run(Thread, &Stop);
  fexmac_thread_get_state(Thread, &S);
  if (Stop.reason != FEXMAC_STOP_HALT || S.gpr[0] != 820) {
    printf("wrong result (stop %d, rax %llu)\n", Stop.reason, (unsigned long long)S.gpr[0]);
    return 4;
  }
  fexmac_context_flush_cache(Context);
  fexmac_translation_counters C;
  fexmac_translation_counters_init(&C);
  fexmac_context_get_counters(Context, &C);
  char Identity[256] = "none";
#ifdef FEXMAC_CACHE_IDENTITY_SIZE
  if (fexmac_context_cache_identity(Context, Identity, sizeof Identity) != FEXMAC_OK) {
    strcpy(Identity, "unavailable");
  }
#endif
  printf("compiled %llu loaded %llu state %u identity %s uuid ", (unsigned long long)C.blocks_compiled, (unsigned long long)C.blocks_loaded,
         (unsigned)C.cache_state, Identity);
  PrintOwnUUID();
  printf(" name %s\n", HelperName);
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
  return 0;
}
