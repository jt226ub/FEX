// SPDX-License-Identifier: MIT
//
// fexmac_registry_tables_test: the host-call registry's page filter and table of sites
// (Source/Embedding/HostCallTables.h, the code the library uses), checked directly.
// Adopted from the round 5 review's white-box harness (reviewer A), which checked a copy of
// the code text; this one includes the header itself.
//
//   fexmac_registry_tables_test [seed] [iterations]
//
//  1. The filter against a model (std::map of counts): small universes of pages, so that
//     clusters collide and wrap past the table's end, counts go to zero and back, the table
//     grows. After every operation every page of the universe must give the model's answer.
//  2. Clusters that wrap: pages chosen so their home slots are the last slots of the table,
//     added and removed in every order.
//  3. Removing a page the filter does not hold: must return false at once (it must never
//     loop, whatever assertions do).
//  4. The table of sites: one writer inserting (as MakeSite does, one at a time), four
//     readers searching without a lock while the table grows: never a wrong site, and an
//     inserted site is always found under the writer's lock (sites lost by a growth show
//     here).
#include "HostCallTables.h"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>

using fexmac::registry::PageFilter;
using fexmac::registry::SiteSet;

namespace {
uint64_t Rand(uint64_t& S) {
  S ^= S << 13;
  S ^= S >> 7;
  S ^= S << 17;
  return S;
}

int Failures = 0;
#define CHECK(Cond, ...)               \
  do {                                 \
    if (!(Cond)) {                     \
      std::printf("  FAIL: " __VA_ARGS__); \
      std::printf("\n");               \
      ++Failures;                      \
    }                                  \
  } while (0)

bool AgreesWithModel(const PageFilter& F, const std::map<uint64_t, uint64_t>& Model, const std::vector<uint64_t>& Universe, uint64_t* Wrong) {
  for (uint64_t Page : Universe) {
    if (F.Contains(Page) != (Model.count(Page) != 0)) {
      *Wrong = Page;
      return false;
    }
  }
  return F.Pages() == Model.size();
}

void FilterModel(uint64_t Seed, long Iterations) {
  uint64_t Wraps = 0, Ops = 0;
  for (int Trial = 0; Trial < 200; ++Trial) {
    PageFilter F;
    std::map<uint64_t, uint64_t> Model;
    const uint64_t U = 8 + Rand(Seed) % 120;
    std::vector<uint64_t> Universe;
    for (uint64_t i = 0; i < U; ++i) {
      Universe.push_back(Rand(Seed) % 4096 + ((Trial & 1) ? 0 : (1ull << 35)));
    }
    for (long It = 0; It < Iterations / 200; ++It) {
      const uint64_t Page = Universe[Rand(Seed) % U];
      if ((Rand(Seed) & 1) || !Model.count(Page)) {
        F.Add(Page);
        ++Model[Page];
      } else {
        const bool Held = F.Remove(Page);
        CHECK(Held, "trial %d: removing a held page 0x%llx returned false", Trial, (unsigned long long)Page);
        if (--Model[Page] == 0) {
          Model.erase(Page);
        }
      }
      ++Ops;
      if (F.Size() && F.HomeOf(Page) >= F.Size() - 2) {
        ++Wraps;
      }
      uint64_t Wrong = 0;
      if (!AgreesWithModel(F, Model, Universe, &Wrong)) {
        CHECK(false, "trial %d op %ld: page 0x%llx: filter %d, model %d (filter holds %llu pages, model %zu)", Trial, It,
              (unsigned long long)Wrong, F.Contains(Wrong), (int)Model.count(Wrong), (unsigned long long)F.Pages(), Model.size());
        return;
      }
    }
  }
  std::printf("  ok  : filter against the model: 200 trials, %llu operations, %llu at the table's last two slots\n",
              (unsigned long long)Ops, (unsigned long long)Wraps);
}

void FilterWrap() {
  // Find pages whose home slots are the last three of a 64-slot table (the first size).
  PageFilter Probe;
  Probe.Add(0);
  const uint64_t Size = Probe.Size();
  std::vector<uint64_t> Tail;
  for (uint64_t Page = 1; Tail.size() < 12 && Page < 1u << 20; ++Page) {
    if (Probe.HomeOf(Page) >= Size - 3) {
      Tail.push_back(Page);
    }
  }
  CHECK(Tail.size() == 12, "found %zu pages homed at the table's end", Tail.size());
  int Orders = 0;
  uint64_t S = 12345;
  for (int Round = 0; Round < 500; ++Round) {
    PageFilter F;
    F.Add(0); // so the table exists with the size probed above
    std::map<uint64_t, uint64_t> Model {{0, 1}};
    std::vector<uint64_t> In;
    for (size_t i = 0; i < Tail.size(); ++i) {
      if (Rand(S) & 1) {
        F.Add(Tail[i]);
        ++Model[Tail[i]];
        In.push_back(Tail[i]);
      }
    }
    while (!In.empty()) {
      const size_t k = Rand(S) % In.size();
      F.Remove(In[k]);
      if (--Model[In[k]] == 0) {
        Model.erase(In[k]);
      }
      In.erase(In.begin() + (long)k);
      uint64_t Wrong = 0;
      std::vector<uint64_t> Universe(Tail);
      Universe.push_back(0);
      if (!AgreesWithModel(F, Model, Universe, &Wrong)) {
        CHECK(false, "wrapping cluster, round %d: page 0x%llx wrong after a removal", Round, (unsigned long long)Wrong);
        return;
      }
    }
    ++Orders;
  }
  std::printf("  ok  : clusters wrapping past the table's end: %d orders of insertion and removal\n", Orders);
}

void RemoveAbsent() {
  // A full-ish table with no empty slot between a page's home and the end of the cluster,
  // and an empty table: both must answer at once. Run under an alarm: the old code looped.
  alarm(10);
  PageFilter Empty;
  CHECK(!Empty.Remove(42), "removing from an empty filter returned true");
  PageFilter F;
  for (uint64_t Page = 0; Page < 31; ++Page) {
    F.Add(Page);
  }
  CHECK(!F.Remove(1000), "removing a page the filter does not hold returned true");
  for (uint64_t Page = 0; Page < 31; ++Page) {
    CHECK(F.Contains(Page), "page %llu lost after a failed removal", (unsigned long long)Page);
  }
  alarm(0);
  std::printf("  ok  : removing a page the filter does not hold returns at once\n");
}

struct TestSite {
  uint64_t Address;
};

void SitesConcurrent(uint64_t Seed) {
  int Wrong = 0, Lost = 0;
  for (int Trial = 0; Trial < 20; ++Trial) {
    SiteSet<TestSite> Set;
    std::mutex Writer;
    const int N = 20000;
    std::vector<TestSite> Sites(N);
    for (int i = 0; i < N; ++i) {
      Sites[i].Address = 0x100000000ull + (uint64_t)i * 16 * (uint64_t)(1 + Trial % 3);
    }
    std::atomic<int> Inserted {0}, WrongHere {0}, LostHere {0};
    std::thread W([&] {
      for (int i = 0; i < N; ++i) {
        std::lock_guard L {Writer};
        Set.Insert(&Sites[i]);
        Inserted.store(i + 1, std::memory_order_release);
      }
    });
    std::vector<std::thread> Readers;
    for (int r = 0; r < 4; ++r) {
      Readers.emplace_back([&, r] {
        uint64_t S = Seed + (uint64_t)r * 77 + (uint64_t)Trial;
        while (Inserted.load(std::memory_order_acquire) < N) {
          const int K = Inserted.load(std::memory_order_acquire);
          if (!K) {
            continue;
          }
          const int i = (int)(Rand(S) % (uint64_t)K);
          TestSite* Found = Set.Find(Sites[i].Address);
          if (Found && Found != &Sites[i]) {
            ++WrongHere;
          }
          if (!Found) {
            std::lock_guard L {Writer};
            if (Set.Find(Sites[i].Address) != &Sites[i]) {
              ++LostHere;
            }
          }
        }
      });
    }
    W.join();
    for (auto& T : Readers) {
      T.join();
    }
    for (int i = 0; i < N; ++i) {
      if (Set.Find(Sites[i].Address) != &Sites[i]) {
        ++LostHere;
      }
    }
    Wrong += WrongHere;
    Lost += LostHere;
  }
  CHECK(Wrong == 0 && Lost == 0, "table of sites: %d wrong sites found, %d inserted sites not found under the writer's lock", Wrong, Lost);
  if (!Wrong && !Lost) {
    std::printf("  ok  : table of sites: 20 trials, 20,000 sites each, 4 readers without a lock while it grew\n");
  }
}
} // namespace

int main(int argc, char** argv) {
  const uint64_t Seed = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 1;
  const long Iterations = argc > 2 ? std::atol(argv[2]) : 2000000;
  RemoveAbsent();
  FilterModel(Seed | 1, Iterations);
  FilterWrap();
  SitesConcurrent(Seed);
  std::printf("%s: %d failed\n", Failures ? "FAIL" : "PASS", Failures);
  return Failures ? 1 : 0;
}
