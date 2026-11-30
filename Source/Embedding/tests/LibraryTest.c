/* SPDX-License-Identifier: MIT */
/*
 * fexmac_library_test: the round 4 library defect tests (floating-point mode, CPU count,
 * protections after destroy, cache identity, mixed pages and the cache, older open
 * items). Linked like fexmac_c_test: the standalone archive and libc++ only.
 */
#include "TestSupport.h"

#include <stdlib.h>
#include <string.h>

extern const struct Subtest FPModeSubtests[];
extern const size_t FPModeSubtestCount;
extern const struct Subtest CPUCountSubtests[];
extern const size_t CPUCountSubtestCount;
extern const struct Subtest DestroyProtSubtests[];
extern const size_t DestroyProtSubtestCount;
extern const struct Subtest CacheIdentitySubtests[];
extern const size_t CacheIdentitySubtestCount;
extern const struct Subtest MixedPageSubtests[];
extern const size_t MixedPageSubtestCount;
extern const struct Subtest SentSignalSubtests[];
extern const size_t SentSignalSubtestCount;
extern const struct Subtest SentStormSubtests[];
extern const size_t SentStormSubtestCount;

int main(int argc, char** argv) {
  const struct {
    const struct Subtest* List;
    size_t Count;
  } Groups[] = {
    {FPModeSubtests, FPModeSubtestCount},
    {CPUCountSubtests, CPUCountSubtestCount},
    {DestroyProtSubtests, DestroyProtSubtestCount},
    {CacheIdentitySubtests, CacheIdentitySubtestCount},
    {MixedPageSubtests, MixedPageSubtestCount},
    {SentSignalSubtests, SentSignalSubtestCount},
    {SentStormSubtests, SentStormSubtestCount},
  };
  size_t Total = 0;
  for (size_t i = 0; i < sizeof(Groups) / sizeof(Groups[0]); ++i) {
    Total += Groups[i].Count;
  }
  struct Subtest* All = malloc(sizeof(struct Subtest) * Total);
  size_t At = 0;
  for (size_t i = 0; i < sizeof(Groups) / sizeof(Groups[0]); ++i) {
    memcpy(All + At, Groups[i].List, sizeof(struct Subtest) * Groups[i].Count);
    At += Groups[i].Count;
  }
  return RunSubtests(argc, argv, All, Total, 120);
}
