/* SPDX-License-Identifier: MIT */
/*
 * The host-call registry's two tables (HostCallRegistry, Internal.h and HostCall.inl): the
 * page filter and the table of sites. They are in a header of their own, depending on
 * nothing else in the library, so that fexmac_registry_tables_test can check them directly
 * against a model (round 5 review).
 *
 * The page filter is changed only by registry changes (with the core's code invalidation
 * lock held exclusively) and read only by translations (with it held shared), so it needs
 * no atomics. The table of sites is read without any lock while one thread at a time (the
 * registry's SiteMutex) inserts.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

#ifdef FEXMAC_TESTING
#include <sys/mman.h>
#endif

namespace fexmac::registry {

// ---- Allocation, and the test build's hooks ----

#ifdef FEXMAC_TESTING
// fexmac_testing_set_registry_pause: 0, in a host call right after the point's binding is
// read; 1, in a lock-free site search right after the table is read; 2, in a host call
// right before the binding is read.
inline std::atomic<void (*)(void)> TestPause[3] {};
inline void Pause(int Where) {
  if (auto* P = TestPause[Where].load(std::memory_order_acquire)) {
    P();
  }
}
// fexmac_testing_fail_registry_allocations: the next N allocations of registry memory fail.
inline std::atomic<int> TestFailAllocations {};
inline bool FailThisAllocation() {
  int N = TestFailAllocations.load(std::memory_order_relaxed);
  while (N > 0) {
    if (TestFailAllocations.compare_exchange_weak(N, N - 1, std::memory_order_relaxed)) {
      return true;
    }
  }
  return false;
}
// In the test build every array has pages of its own and is made inaccessible when freed
// (never unmapped, so the addresses are not reused): a read after an early free faults.
constexpr size_t TestPageSize = 16384;
inline size_t TestBytes(size_t Bytes) {
  return (Bytes + TestPageSize - 1) & ~(TestPageSize - 1);
}
template<typename T>
T* NewArray(size_t Count) {
  if (FailThisAllocation()) {
    return nullptr;
  }
  void* P = ::mmap(nullptr, TestBytes(sizeof(T) * Count), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (P == MAP_FAILED) {
    return nullptr;
  }
  T* A = static_cast<T*>(P);
  for (size_t i = 0; i < Count; ++i) {
    new (&A[i]) T {};
  }
  return A;
}
template<typename T>
void FreeArray(T* P, size_t Count) {
  if (P) {
    ::mprotect(P, TestBytes(sizeof(T) * Count), PROT_NONE);
  }
}
#else
inline void Pause(int) {}
template<typename T>
T* NewArray(size_t Count) {
  return new (std::nothrow) T[Count] {};
}
template<typename T>
void FreeArray(T* P, size_t) {
  delete[] P;
}
#endif

// ---- The page filter ----

// The guest pages holding at least one registered point, each with the number of
// registrations that put it there: open addressing with linear probing, kept at most half
// full.
class PageFilter {
public:
  PageFilter() = default;
  PageFilter(const PageFilter&) = delete;
  PageFilter& operator=(const PageFilter&) = delete;
  ~PageFilter() {
    FreeArray(Slots, Size());
  }

  bool Contains(uint64_t Page) const {
    if (!Slots) {
      return false;
    }
    const uint64_t Key = Page + 1;
    for (uint64_t i = Home(Key);; i = (i + 1) & Mask) {
      if (Slots[i].Key == Key) {
        return true;
      }
      if (Slots[i].Key == 0) {
        return false;
      }
    }
  }

  // Makes room for Extra more pages, so that that many Adds cannot need memory. False if
  // the memory cannot be had (the filter is unchanged).
  bool Reserve(uint64_t Extra) {
    uint64_t Want = Size() ? Size() : 64;
    while ((Used + Extra) * 2 > Want) {
      Want *= 2;
    }
    return Want == Size() || Grow(Want);
  }

  // False if a page new to the filter needed memory that could not be had (the filter is
  // unchanged): never after a successful Reserve covering it.
  bool Add(uint64_t Page) {
    if ((!Slots || (Used + 1) * 2 > Mask + 1) && !Grow(Slots ? Size() * 2 : 64)) {
      return false;
    }
    const uint64_t Key = Page + 1;
    uint64_t i = Home(Key);
    while (Slots[i].Key && Slots[i].Key != Key) {
      i = (i + 1) & Mask;
    }
    if (!Slots[i].Key) {
      Slots[i].Key = Key;
      ++Used;
    }
    ++Slots[i].Count;
    return true;
  }

  // True if the page was held (one registration fewer now).
  // False, at once, for a page it does not hold (an empty slot ends the probe; the table
  // is never full, and the probe is bounded by its size in any case).
  bool Remove(uint64_t Page) {
    if (!Slots) {
      return false;
    }
    const uint64_t Key = Page + 1;
    uint64_t i = Home(Key);
    for (uint64_t Probes = 0; Slots[i].Key != Key; i = (i + 1) & Mask) {
      if (Slots[i].Key == 0 || ++Probes > Mask) {
        return false;
      }
    }
    if (--Slots[i].Count) {
      return true;
    }
    // Backward-shift deletion: move up every later entry of the cluster whose home slot is
    // not cyclically in (i, j], so that no probe sequence crosses an empty slot.
    for (uint64_t j = (i + 1) & Mask; Slots[j].Key; j = (j + 1) & Mask) {
      const uint64_t K = Home(Slots[j].Key);
      const bool Stays = i <= j ? (i < K && K <= j) : (i < K || K <= j);
      if (!Stays) {
        Slots[i] = Slots[j];
        i = j;
      }
    }
    Slots[i] = Slot {};
    --Used;
    return true;
  }

  // For tests and the documented costs.
  uint64_t Size() const {
    return Slots ? Mask + 1 : 0;
  }
  uint64_t Pages() const {
    return Used;
  }
  uint64_t HomeOf(uint64_t Page) const {
    return Home(Page + 1);
  }

private:
  struct Slot {
    uint64_t Key;   // page + 1; 0: empty
    uint64_t Count; // registrations with a point on the page
  };
  uint64_t Home(uint64_t Key) const {
    uint64_t H = Key * 0x9E3779B97F4A7C15ull;
    return (H ^ (H >> 29)) & Mask;
  }
  bool Grow(uint64_t NewSize) {
    Slot* Old = Slots;
    const uint64_t OldSize = Size();
    Slot* New = NewArray<Slot>(NewSize);
    if (!New) {
      return false;
    }
    Slots = New;
    Mask = NewSize - 1;
    for (uint64_t i = 0; i < OldSize; ++i) {
      if (Old[i].Key) {
        uint64_t j = Home(Old[i].Key);
        while (Slots[j].Key) {
          j = (j + 1) & Mask;
        }
        Slots[j] = Old[i];
      }
    }
    FreeArray(Old, OldSize);
    return true;
  }
  Slot* Slots {};
  uint64_t Mask {};
  uint64_t Used {};
};

// ---- The table of sites ----

// Sites by address. Insert-only (so no ABA). Find reads without any lock; Insert must be
// serialised by the caller. A full table is replaced by a copy twice its size, complete
// before it is published; the old copy is kept until the set is destroyed, because a
// reader may still be searching it (it reads valid, older memory, and may miss sites
// inserted since: callers fall back to a locked search). Old copies together are smaller
// than the current one. SiteT has a uint64_t Address, never 0.
template<typename SiteT>
class SiteSet {
public:
  SiteSet() = default;
  SiteSet(const SiteSet&) = delete;
  SiteSet& operator=(const SiteSet&) = delete;
  ~SiteSet() {
    FreeTable(Current.load(std::memory_order_relaxed));
    for (auto* T : Retired) {
      FreeTable(T);
    }
  }

  SiteT* Find(uint64_t Address) const {
    const Table* T = Current.load(std::memory_order_acquire);
    if (!T) {
      return nullptr;
    }
#ifdef FEXMAC_TESTING
    Pause(1);
#endif
    for (uint64_t i = Home(Address, T->Mask);; i = (i + 1) & T->Mask) {
      const uint64_t Key = T->Keys[i].load(std::memory_order_acquire);
      if (Key == Address) {
        return T->Values[i].load(std::memory_order_relaxed);
      }
      if (Key == 0) {
        return nullptr; // not inserted yet, or inserted after this (retired) copy was replaced
      }
    }
  }

  void Insert(SiteT* Site) {
    Table* T = Current.load(std::memory_order_relaxed);
    if (!T || (Count + 1) * 2 > T->Mask + 1) {
      const uint64_t Size = T ? (T->Mask + 1) * 2 : 64;
      Table* New = MakeTable(Size);
      if (!New) {
        throw std::bad_alloc();
      }
      if (T) {
        for (uint64_t i = 0; i <= T->Mask; ++i) {
          if (T->Keys[i].load(std::memory_order_relaxed)) {
            Place(New, T->Values[i].load(std::memory_order_relaxed));
          }
        }
        Retired.push_back(T);
      }
      Current.store(New, std::memory_order_release);
      T = New;
    }
    Place(T, Site);
    ++Count;
  }

  uint64_t Size() const {
    const Table* T = Current.load(std::memory_order_relaxed);
    return T ? T->Mask + 1 : 0;
  }

private:
  struct Table {
    uint64_t Mask;
    std::atomic<uint64_t>* Keys;  // the site's address; 0: empty
    std::atomic<SiteT*>* Values;  // stored before the key is published
  };
  static uint64_t Home(uint64_t Address, uint64_t Mask) {
    uint64_t H = Address * 0x9E3779B97F4A7C15ull;
    return (H ^ (H >> 31)) & Mask;
  }
  static Table* MakeTable(uint64_t Size) {
    auto* Keys = NewArray<std::atomic<uint64_t>>(Size);
    auto* Values = NewArray<std::atomic<SiteT*>>(Size);
    // The table's own record is allocated like its arrays, so that in the test build a
    // reader still holding a freed table faults even on the record (instead of reading a
    // reused allocation that now holds a newer table).
    Table* T = Keys && Values ? NewArray<Table>(1) : nullptr;
    if (!T) {
      FreeArray(Keys, Size);
      FreeArray(Values, Size);
      return nullptr;
    }
    T->Mask = Size - 1;
    T->Keys = Keys;
    T->Values = Values;
    return T;
  }
  static void FreeTable(Table* T) {
    if (T) {
      FreeArray(T->Keys, T->Mask + 1);
      FreeArray(T->Values, T->Mask + 1);
      FreeArray(T, 1);
    }
  }
  static void Place(Table* T, SiteT* S) {
    uint64_t i = Home(S->Address, T->Mask);
    while (T->Keys[i].load(std::memory_order_relaxed)) {
      i = (i + 1) & T->Mask;
    }
    T->Values[i].store(S, std::memory_order_relaxed);
    T->Keys[i].store(S->Address, std::memory_order_release);
  }

  std::atomic<Table*> Current {};
  std::vector<Table*> Retired;
  uint64_t Count {};
};

} // namespace fexmac::registry
