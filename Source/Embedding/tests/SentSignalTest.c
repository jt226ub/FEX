/* SPDX-License-Identifier: MIT */
/*
 * The statement in docs/macOS-embedding-interface.md ("Signals sent from outside"): with
 * fexmac_install_fault_handlers, a SIGSEGV or SIGBUS sent to the process (kill,
 * pthread_kill) while the embedder's chained handler for it is running re-enters that
 * handler, even if the handler was installed without SA_NODEFER (which without the
 * library would hold the second signal until the first handler returns). The library
 * never blocks SIGSEGV and SIGBUS around the chained handler, because on macOS a fault
 * while its signal is blocked hangs the thread.
 *
 * The embedder's handler is installed without SA_NODEFER and sends the same signal to
 * its own thread once, from inside itself. Recorded: the deepest nesting seen and how
 * many times it ran.
 */
#include "TestSupport.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile int Depth, MaxDepth, Calls;

static void EmbedderHandler(int Signal, siginfo_t* Info, void* Context) {
  (void)Info;
  (void)Context;
  ++Calls;
  if (++Depth > MaxDepth) {
    MaxDepth = Depth;
  }
  if (Calls == 1) {
    pthread_kill(pthread_self(), Signal);
  }
  --Depth;
}

static void Install(int Signal) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = EmbedderHandler;
  A.sa_flags = SA_SIGINFO; /* no SA_NODEFER */
  sigemptyset(&A.sa_mask);
  sigaction(Signal, &A, NULL);
}

static void SendTwice(int Signal, int WithLibrary) {
  Install(Signal);
  if (WithLibrary) {
    fexmac_install_fault_handlers();
  }
  Depth = MaxDepth = Calls = 0;
  pthread_kill(pthread_self(), Signal);
  const char* Name = Signal == SIGSEGV ? "SIGSEGV" : "SIGBUS";
  printf("  %s sent, %s the library: handler ran %d times, deepest nesting %d\n", Name, WithLibrary ? "with" : "without", Calls, MaxDepth);
  Check(Calls == 2, "%s: the handler ran for both signals", Name);
  if (WithLibrary) {
    Check(MaxDepth == 2, "%s with the library: the second sent signal re-entered the running handler (nesting %d)", Name, MaxDepth);
  } else {
    Check(MaxDepth == 1, "%s without the library: the second signal waited for the handler to return (nesting %d)", Name, MaxDepth);
  }
}

static void TestSegvWithout(void) {
  SendTwice(SIGSEGV, 0);
}
static void TestSegvWith(void) {
  SendTwice(SIGSEGV, 1);
}
static void TestBusWithout(void) {
  SendTwice(SIGBUS, 0);
}
static void TestBusWith(void) {
  SendTwice(SIGBUS, 1);
}

const struct Subtest SentSignalSubtests[] = {
  {"sent-segv-without-library", TestSegvWithout, 0, NULL, NULL, 0},
  {"sent-segv-reenters-chained", TestSegvWith, 0, NULL, NULL, 0},
  {"sent-bus-without-library", TestBusWithout, 0, NULL, NULL, 0},
  {"sent-bus-reenters-chained", TestBusWith, 0, NULL, NULL, 0},
};
const size_t SentSignalSubtestCount = sizeof(SentSignalSubtests) / sizeof(SentSignalSubtests[0]);
