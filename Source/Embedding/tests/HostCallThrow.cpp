// SPDX-License-Identifier: MIT
// A C++ exception thrown from a host function (HostCallTest.c, unwind-host).
#include <stdexcept>

extern "C" void HostCallTestThrow(void) {
  throw std::runtime_error("thrown by a host function");
}
