// SPDX-License-Identifier: MIT
#include <FEXHeaderUtils/Filesystem.h>

#include <fmt/compile.h>
#include <fmt/format.h>

#include <cstddef>
#include <cstdint>
#ifdef _WIN32
#include <thread>
#else
#ifdef __APPLE__
#include <limits.h> // PATH_MAX -- POSIX-standard, not linux/limits.h here
#else
#include <linux/limits.h>
#endif
#endif

#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

namespace FEX::CPUInfo {
#ifdef __APPLE__
uint32_t CalculateNumberOfCPUs() {
  // macOS has no /sys. hw.activecpu is the number of logical CPUs available to run
  // threads now (hw.logicalcpu_max counts ones that may be offline).
  int Count = 0;
  size_t Size = sizeof(Count);
  if (::sysctlbyname("hw.activecpu", &Count, &Size, nullptr, 0) != 0 || Count < 1) {
    return 1;
  }
  return static_cast<uint32_t>(Count);
}
#elif !defined(_WIN32)
uint32_t CalculateNumberOfCPUs() {
  constexpr auto parse_string = FMT_COMPILE("/sys/devices/system/cpu/cpu{}");
  constexpr auto max_parse_size = ::fmt::formatted_size(parse_string, UINT32_MAX);
  char Tmp[max_parse_size];
  size_t CPUs = 1;

  for (;; ++CPUs) {
    auto Size = fmt::format_to_n(Tmp, max_parse_size, parse_string, CPUs);
    Tmp[Size.size] = 0;
    if (!FHU::Filesystem::Exists(Tmp)) {
      break;
    }
  }

  return CPUs;
}
#else
uint32_t CalculateNumberOfCPUs() {
  // May not return correct number of cores if some are parked.
  return std::thread::hardware_concurrency();
}
#endif
} // namespace FEX::CPUInfo
