/* SPDX-License-Identifier: MIT */
/*
 * The floating-point mode (MXCSR on the guest side, FPCR on the host) across the
 * boundary between guest code and the embedder:
 *  - an MXCSR given with fexmac_thread_set_state is in force from the first block;
 *  - while an embedder callback runs (the system call callback, the log callback, an
 *    embedder fault handler the library chains to), and after fexmac_thread_run returns,
 *    the host's mode is in force: the FPCR the host thread had when it entered
 *    fexmac_thread_run, not a fixed default;
 *  - when guest code runs again, the guest's mode is back, also after a stop in the
 *    middle of guest floating-point code and across get_state / set_state.
 * Each mode is checked separately with a computation whose result differs in it:
 * rounding (1/3 and -1/3 in single precision: the four modes give four different pairs),
 * flush-to-zero (the smallest normal number times 0.5, and a denormal plus 0: tiny
 * results are flushed; a denormal times 4 is normal and must survive, since FTZ alone
 * does not touch inputs) and denormals-are-zero (a denormal plus 0, and times 4: inputs
 * are zero). The host side is checked by reading FPCR and by doing the same
 * computations in host code. Guest code: FPModeGuest.asm.
 */
#include "TestSupport.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static const uint8_t GuestCode[] = {
  0xf3, 0x44, 0x0f, 0x10, 0x15, 0x0b, 0x07, 0x00, 0x00, 0xf3, 0x44, 0x0f,
  0x59, 0x15, 0x0a, 0x07, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x15, 0xe6, 0x06,
  0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x15, 0xe2, 0x06, 0x00, 0x00, 0xf3, 0x0f,
  0x10, 0x1d, 0xde, 0x06, 0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x1d, 0xd2, 0x06,
  0x00, 0x00, 0xf3, 0x0f, 0x10, 0x25, 0xd2, 0x06, 0x00, 0x00, 0xf3, 0x0f,
  0x59, 0x25, 0xce, 0x06, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x2d, 0xca, 0x06,
  0x00, 0x00, 0xf3, 0x0f, 0x58, 0x2d, 0xc6, 0x06, 0x00, 0x00, 0x0f, 0x05,
  0xf3, 0x44, 0x0f, 0x10, 0x1d, 0xb7, 0x06, 0x00, 0x00, 0xf3, 0x44, 0x0f,
  0x59, 0x1d, 0xb6, 0x06, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x35, 0x92, 0x06,
  0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x35, 0x8e, 0x06, 0x00, 0x00, 0xf3, 0x0f,
  0x10, 0x3d, 0x8a, 0x06, 0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x3d, 0x7e, 0x06,
  0x00, 0x00, 0xf3, 0x44, 0x0f, 0x10, 0x05, 0x7d, 0x06, 0x00, 0x00, 0xf3,
  0x44, 0x0f, 0x59, 0x05, 0x78, 0x06, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x10,
  0x0d, 0x73, 0x06, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x58, 0x0d, 0x6e, 0x06,
  0x00, 0x00, 0xf4, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0x0f, 0xae, 0x13, 0xf3, 0x44, 0x0f, 0x10, 0x15,
  0x08, 0x06, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x59, 0x15, 0x07, 0x06, 0x00,
  0x00, 0xf3, 0x0f, 0x10, 0x15, 0xe3, 0x05, 0x00, 0x00, 0xf3, 0x0f, 0x5e,
  0x15, 0xdf, 0x05, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x1d, 0xdb, 0x05, 0x00,
  0x00, 0xf3, 0x0f, 0x5e, 0x1d, 0xcf, 0x05, 0x00, 0x00, 0xf3, 0x0f, 0x10,
  0x25, 0xcf, 0x05, 0x00, 0x00, 0xf3, 0x0f, 0x59, 0x25, 0xcb, 0x05, 0x00,
  0x00, 0xf3, 0x0f, 0x10, 0x2d, 0xc7, 0x05, 0x00, 0x00, 0xf3, 0x0f, 0x58,
  0x2d, 0xc3, 0x05, 0x00, 0x00, 0x0f, 0x05, 0xf3, 0x44, 0x0f, 0x10, 0x1d,
  0xb4, 0x05, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x59, 0x1d, 0xb3, 0x05, 0x00,
  0x00, 0xf3, 0x0f, 0x10, 0x35, 0x8f, 0x05, 0x00, 0x00, 0xf3, 0x0f, 0x5e,
  0x35, 0x8b, 0x05, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x3d, 0x87, 0x05, 0x00,
  0x00, 0xf3, 0x0f, 0x5e, 0x3d, 0x7b, 0x05, 0x00, 0x00, 0xf3, 0x44, 0x0f,
  0x10, 0x05, 0x7a, 0x05, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x59, 0x05, 0x75,
  0x05, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x10, 0x0d, 0x70, 0x05, 0x00, 0x00,
  0xf3, 0x44, 0x0f, 0x58, 0x0d, 0x6b, 0x05, 0x00, 0x00, 0xf4, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x0f, 0xae, 0x13, 0xf3,
  0x44, 0x0f, 0x10, 0x15, 0x08, 0x05, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x59,
  0x15, 0x07, 0x05, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x15, 0xe3, 0x04, 0x00,
  0x00, 0xf3, 0x0f, 0x5e, 0x15, 0xdf, 0x04, 0x00, 0x00, 0xf3, 0x0f, 0x10,
  0x1d, 0xdb, 0x04, 0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x1d, 0xcf, 0x04, 0x00,
  0x00, 0xf3, 0x0f, 0x10, 0x25, 0xcf, 0x04, 0x00, 0x00, 0xf3, 0x0f, 0x59,
  0x25, 0xcb, 0x04, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x2d, 0xc7, 0x04, 0x00,
  0x00, 0xf3, 0x0f, 0x58, 0x2d, 0xc3, 0x04, 0x00, 0x00, 0x48, 0xff, 0xc9,
  0x75, 0xa9, 0xf3, 0x44, 0x0f, 0x10, 0x1d, 0xb1, 0x04, 0x00, 0x00, 0xf3,
  0x44, 0x0f, 0x59, 0x1d, 0xb0, 0x04, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x35,
  0x8c, 0x04, 0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x35, 0x88, 0x04, 0x00, 0x00,
  0xf3, 0x0f, 0x10, 0x3d, 0x84, 0x04, 0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x3d,
  0x78, 0x04, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x10, 0x05, 0x77, 0x04, 0x00,
  0x00, 0xf3, 0x44, 0x0f, 0x59, 0x05, 0x72, 0x04, 0x00, 0x00, 0xf3, 0x44,
  0x0f, 0x10, 0x0d, 0x6d, 0x04, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x58, 0x0d,
  0x68, 0x04, 0x00, 0x00, 0xf4, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0x0f, 0xae, 0x13, 0x8b, 0x06, 0xf3, 0x44, 0x0f, 0x10, 0x15, 0x06, 0x04,
  0x00, 0x00, 0xf3, 0x44, 0x0f, 0x59, 0x15, 0x05, 0x04, 0x00, 0x00, 0xf3,
  0x0f, 0x10, 0x15, 0xe1, 0x03, 0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x15, 0xdd,
  0x03, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x1d, 0xd9, 0x03, 0x00, 0x00, 0xf3,
  0x0f, 0x5e, 0x1d, 0xcd, 0x03, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x25, 0xcd,
  0x03, 0x00, 0x00, 0xf3, 0x0f, 0x59, 0x25, 0xc9, 0x03, 0x00, 0x00, 0xf3,
  0x0f, 0x10, 0x2d, 0xc5, 0x03, 0x00, 0x00, 0xf3, 0x0f, 0x58, 0x2d, 0xc1,
  0x03, 0x00, 0x00, 0xf4, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xd9, 0x6b, 0x04, 0xd9, 0xe8, 0xdc, 0x35, 0x15,
  0x03, 0x00, 0x00, 0xdd, 0x5b, 0x10, 0x0f, 0x05, 0xd9, 0xe8, 0xdc, 0x35,
  0x08, 0x03, 0x00, 0x00, 0xdd, 0x5b, 0x18, 0xf4, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0x0f, 0xae, 0x13, 0x0f,
  0x05, 0x49, 0xff, 0xcc, 0x75, 0xf9, 0xf3, 0x44, 0x0f, 0x10, 0x1d, 0x01,
  0x02, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x59, 0x1d, 0x00, 0x02, 0x00, 0x00,
  0xf3, 0x0f, 0x10, 0x35, 0xdc, 0x01, 0x00, 0x00, 0xf3, 0x0f, 0x5e, 0x35,
  0xd8, 0x01, 0x00, 0x00, 0xf3, 0x0f, 0x10, 0x3d, 0xd4, 0x01, 0x00, 0x00,
  0xf3, 0x0f, 0x5e, 0x3d, 0xc8, 0x01, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x10,
  0x05, 0xc7, 0x01, 0x00, 0x00, 0xf3, 0x44, 0x0f, 0x59, 0x05, 0xc2, 0x01,
  0x00, 0x00, 0xf3, 0x44, 0x0f, 0x10, 0x0d, 0xbd, 0x01, 0x00, 0x00, 0xf3,
  0x44, 0x0f, 0x58, 0x0d, 0xb8, 0x01, 0x00, 0x00, 0xf4, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0x0f, 0xae, 0x13, 0xff, 0xe2, 0x06, 0xf4, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc,
  0xcc, 0xcc, 0xcc, 0xcc, 0x00, 0x00, 0x80, 0x3f, 0x00, 0x00, 0x40, 0x40,
  0x00, 0x00, 0x80, 0xbf, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x3f,
  0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x40,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x40
};

enum {
  OFF_PLAIN = 0x000,
  OFF_LDMXCSR = 0x100,
  OFF_LOOP = 0x200,
  OFF_FAULT = 0x300,
  OFF_X87 = 0x400,
  OFF_SYSLOOP = 0x500,
  OFF_UNSUPPORTED = 0x600,
  OFF_UNSUPPORTED_TARGET = 0x605,
  /* Data the test owns: [0] MXCSR for ldmxcsr, [4] x87 control word, [16] and [24] x87 results. */
  OFF_DATA = 0x1000,
  GUEST_SIZE = 0x40000,
};

static uint64_t ReadFPCR(void) {
  uint64_t Value;
  __asm__ volatile("mrs %0, fpcr" : "=r"(Value)::"memory");
  return Value;
}
static void WriteFPCR(uint64_t Value) {
  __asm__ volatile("msr fpcr, %0" ::"r"(Value) : "memory");
}

/* FPCR bits of the host mode the test enters fexmac_thread_run with: RMode, FZ. */
#define FPCR_MODE_MASK 0x01C00000ull

/* The four computations, in host code. */
struct Results {
  uint32_t Third, MinusThird, FlushProduct, DenormalSum, DenormalTimes4;
};
static volatile float VFour = 4.0f;
static volatile float VOne = 1.0f, VMinusOne = -1.0f, VThree = 3.0f, VMinNormal = 1.17549435e-38f, VHalf = 0.5f, VZero = 0.0f;
static volatile uint32_t VDenormalBits = 0x00400000u;
static uint32_t Bits(float F) {
  uint32_t U;
  memcpy(&U, &F, 4);
  return U;
}
static __attribute__((noinline)) struct Results HostCompute(void) {
  float Denormal;
  uint32_t D = VDenormalBits;
  memcpy(&Denormal, &D, 4);
  volatile float Dv = Denormal;
  struct Results R;
  R.Third = Bits(VOne / VThree);
  R.MinusThird = Bits(VMinusOne / VThree);
  R.FlushProduct = Bits(VMinNormal * VHalf);
  R.DenormalSum = Bits(Dv + VZero);
  R.DenormalTimes4 = Bits(Dv * VFour);
  return R;
}

/* A guest MXCSR mode and the results x86 gives for it (checked against Rosetta 2 by the
 * round 4 review: under FTZ the exact tiny results min*0.5 and denormal+0 are flushed,
 * a normal result from a denormal input is not; under DAZ the input reads as 0). */
struct Mode {
  const char* Name;
  uint32_t MXCSR;
  struct Results Expected;
  int CheckDenormalSum;
};
static const struct Mode Modes[] = {
  {"nearest", 0x1F80, {0x3EAAAAABu, 0xBEAAAAABu, 0x00400000u, 0x00400000u, 0x01000000u}, 1},
  {"down", 0x3F80, {0x3EAAAAAAu, 0xBEAAAAABu, 0x00400000u, 0x00400000u, 0x01000000u}, 1},
  {"up", 0x5F80, {0x3EAAAAABu, 0xBEAAAAAAu, 0x00400000u, 0x00400000u, 0x01000000u}, 1},
  {"toward-zero", 0x7F80, {0x3EAAAAAAu, 0xBEAAAAAAu, 0x00400000u, 0x00400000u, 0x01000000u}, 1},
  {"ftz", 0x9F80, {0x3EAAAAABu, 0xBEAAAAABu, 0x00000000u, 0x00000000u, 0x01000000u}, 1},
  {"daz", 0x1FC0, {0x3EAAAAABu, 0xBEAAAAABu, 0x00400000u, 0x00000000u, 0x00000000u}, 1},
};
#define MODE_COUNT (sizeof(Modes) / sizeof(Modes[0]))

/* Host modes the test enters fexmac_thread_run with: the default, and one that is not
 * (round toward minus infinity with FZ), so a library that restores a fixed default
 * instead of the host's own mode fails. */
static const uint64_t HostModes[] = {0x0, 0x01800000ull};

static struct Results GuestResults(const fexmac_x86_state* S, int First) {
  const int B = First ? 2 : 6;
  struct Results R = {(uint32_t)S->xmm[B][0], (uint32_t)S->xmm[B + 1][0], (uint32_t)S->xmm[B + 2][0], (uint32_t)S->xmm[B + 3][0],
                      (uint32_t)S->xmm[First ? 10 : 11][0]};
  return R;
}

static int SameResults(const struct Results* A, const struct Results* B, int CheckDenormalSum) {
  return A->Third == B->Third && A->MinusThird == B->MinusThird && A->FlushProduct == B->FlushProduct &&
         A->DenormalTimes4 == B->DenormalTimes4 && (!CheckDenormalSum || A->DenormalSum == B->DenormalSum);
}

static void CheckGuest(const struct Mode* M, const struct Results* Got, const char* Where) {
  Check(SameResults(Got, &M->Expected, M->CheckDenormalSum),
        "%s: guest %s: 1/3 %08x -1/3 %08x min*0.5 %08x denormal+0 %08x denormal*4 %08x (expected %08x %08x %08x %08x %08x)", M->Name, Where, Got->Third,
        Got->MinusThird, Got->FlushProduct, Got->DenormalSum, Got->DenormalTimes4, M->Expected.Third, M->Expected.MinusThird, M->Expected.FlushProduct,
        M->CheckDenormalSum ? M->Expected.DenormalSum : Got->DenormalSum, M->Expected.DenormalTimes4);
}

/* What the system call callback saw. */
struct CallbackRecord {
  uint64_t FPCR;
  struct Results Host;
  fexmac_x86_state State;
  int Calls;
  /* If non-zero, the callback sets the guest's MXCSR to this before returning. */
  uint32_t SetMXCSR;
};

static fexmac_syscall_action RecordingSyscall(fexmac_thread* Thread, void* User) {
  struct CallbackRecord* R = User;
  R->FPCR = ReadFPCR();
  R->Host = HostCompute();
  fexmac_x86_state_init(&R->State);
  fexmac_thread_get_state(Thread, &R->State);
  ++R->Calls;
  if (R->SetMXCSR) {
    fexmac_x86_state S = R->State;
    S.mxcsr = R->SetMXCSR;
    fexmac_thread_set_state(Thread, &S);
  }
  return FEXMAC_SYSCALL_RESUME;
}

static uint8_t* SetupGuest(void) {
  uint8_t* Mem = MapGuestMemory(GUEST_SIZE);
  memcpy(Mem, GuestCode, sizeof(GuestCode));
  return Mem;
}

static void SetData(uint8_t* Mem, uint32_t MXCSR, uint16_t FCW) {
  memcpy(Mem + OFF_DATA, &MXCSR, 4);
  memcpy(Mem + OFF_DATA + 4, &FCW, 2);
}

static fexmac_thread* NewThread(fexmac_context* Context, uint8_t* Mem, uint64_t Offset, uint32_t MXCSR) {
  fexmac_thread* Thread = CreateThreadAt(Context, (uint64_t)(Mem + Offset), (uint64_t)(Mem + GUEST_SIZE - 256));
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RBX] = (uint64_t)(Mem + OFF_DATA);
  S.mxcsr = MXCSR;
  SetState(Thread, &S);
  return Thread;
}

/* Runs with the host in HostMode and checks the host side: FPCR after the run, and (when
 * the callback ran) FPCR and the host computations inside it. */
static fexmac_stop RunInHostMode(fexmac_thread* Thread, uint64_t HostMode, struct CallbackRecord* R, const struct Results* HostBaseline,
                                 const char* What) {
  const uint64_t Saved = ReadFPCR();
  WriteFPCR(HostMode);
  if (R) {
    R->Calls = 0;
  }
  fexmac_stop Stop = Run(Thread);
  const uint64_t After = ReadFPCR();
  WriteFPCR(Saved);
  Check((After & FPCR_MODE_MASK) == HostMode && (After & 0x7) == 0, "%s: host FPCR after fexmac_thread_run 0x%llx (entered with 0x%llx)", What,
        (unsigned long long)After, (unsigned long long)HostMode);
  if (R && R->Calls) {
    Check((R->FPCR & FPCR_MODE_MASK) == HostMode && (R->FPCR & 0x7) == 0, "%s: host FPCR in the system call callback 0x%llx (entered with 0x%llx)",
          What, (unsigned long long)R->FPCR, (unsigned long long)HostMode);
    Check(SameResults(&R->Host, HostBaseline, 1), "%s: host computation in the callback %08x %08x %08x %08x (host mode gives %08x %08x %08x %08x)",
          What, R->Host.Third, R->Host.MinusThird, R->Host.FlushProduct, R->Host.DenormalSum, HostBaseline->Third, HostBaseline->MinusThird,
          HostBaseline->FlushProduct, HostBaseline->DenormalSum);
  }
  return Stop;
}

static struct Results BaselineFor(uint64_t HostMode) {
  const uint64_t Saved = ReadFPCR();
  WriteFPCR(HostMode);
  const struct Results R = HostCompute();
  WriteFPCR(Saved);
  return R;
}

/* The host-side computations really do differ between the host modes used, so a guest
 * mode leaking into the callback shows in them. */
static void TestHostControl(void) {
  const struct Results A = BaselineFor(HostModes[0]);
  const struct Results B = BaselineFor(HostModes[1]);
  Check(!SameResults(&A, &B, 1), "host control: FPCR 0 gives %08x %08x %08x %08x, 0x01800000 gives %08x %08x %08x %08x", A.Third, A.MinusThird,
        A.FlushProduct, A.DenormalSum, B.Third, B.MinusThird, B.FlushProduct, B.DenormalSum);
  for (unsigned i = 0; i < MODE_COUNT; ++i) {
    for (unsigned j = i + 1; j < MODE_COUNT; ++j) {
      Check(!SameResults(&Modes[i].Expected, &Modes[j].Expected, Modes[i].CheckDenormalSum && Modes[j].CheckDenormalSum),
            "guest modes %s and %s expect different results", Modes[i].Name, Modes[j].Name);
    }
  }
}

/* MXCSR from fexmac_thread_set_state, in force from the first block; host mode in the
 * callback and after the run; guest mode again after the callback. */
static void TestSetStateFirstBlock(void) {
  fexmac_install_fault_handlers();
  struct CallbackRecord R = {0};
  fexmac_context* Context = CreateContext(RecordingSyscall, &R);
  uint8_t* Mem = SetupGuest();
  for (unsigned h = 0; h < 2; ++h) {
    const struct Results Baseline = BaselineFor(HostModes[h]);
    for (unsigned m = 0; m < MODE_COUNT; ++m) {
      char What[96];
      snprintf(What, sizeof What, "set_state %s, host 0x%llx", Modes[m].Name, (unsigned long long)HostModes[h]);
      fexmac_thread* Thread = NewThread(Context, Mem, OFF_PLAIN, Modes[m].MXCSR);
      const fexmac_stop Stop = RunInHostMode(Thread, HostModes[h], &R, &Baseline, What);
      Check(Stop.reason == FEXMAC_STOP_HALT && R.Calls == 1, "%s: halted after one callback", What);
      struct Results G = GuestResults(&R.State, 1);
      CheckGuest(&Modes[m], &G, "first block (before the callback)");
      const fexmac_x86_state End = GetState(Thread);
      G = GuestResults(&End, 0);
      CheckGuest(&Modes[m], &G, "after the callback");
      Check(End.mxcsr == Modes[m].MXCSR, "%s: mxcsr 0x%x at the end", What, End.mxcsr);
      fexmac_thread_destroy(Thread);
    }
  }
  fexmac_context_destroy(Context);
}

/* A guest ldmxcsr: host mode in the callback and after the run; on re-entry (a second
 * run, after get_state and set_state of the unchanged state) the guest's mode is back. A
 * set_state that changes MXCSR between runs or in the callback wins. */
static void TestLdmxcsrAndReentry(void) {
  fexmac_install_fault_handlers();
  struct CallbackRecord R = {0};
  fexmac_context* Context = CreateContext(RecordingSyscall, &R);
  uint8_t* Mem = SetupGuest();
  for (unsigned h = 0; h < 2; ++h) {
    const struct Results Baseline = BaselineFor(HostModes[h]);
    for (unsigned m = 0; m < MODE_COUNT; ++m) {
      char What[96];
      snprintf(What, sizeof What, "ldmxcsr %s, host 0x%llx", Modes[m].Name, (unsigned long long)HostModes[h]);
      SetData(Mem, Modes[m].MXCSR, 0x037F);
      fexmac_thread* Thread = NewThread(Context, Mem, OFF_LDMXCSR, 0x1F80);
      fexmac_stop Stop = RunInHostMode(Thread, HostModes[h], &R, &Baseline, What);
      Check(Stop.reason == FEXMAC_STOP_HALT && R.Calls == 1, "%s: halted after one callback", What);
      struct Results G = GuestResults(&R.State, 1);
      CheckGuest(&Modes[m], &G, "before the callback");
      fexmac_x86_state S = GetState(Thread);
      G = GuestResults(&S, 0);
      CheckGuest(&Modes[m], &G, "after the callback");

      /* Re-entry: the same state written back, the plain program (no ldmxcsr). */
      S.rip = (uint64_t)(Mem + OFF_PLAIN);
      memset(S.xmm, 0, sizeof S.xmm);
      SetState(Thread, &S);
      snprintf(What, sizeof What, "ldmxcsr %s, host 0x%llx, second run", Modes[m].Name, (unsigned long long)HostModes[h]);
      Stop = RunInHostMode(Thread, HostModes[h], &R, &Baseline, What);
      Check(Stop.reason == FEXMAC_STOP_HALT, "%s: halted", What);
      G = GuestResults(&R.State, 1);
      CheckGuest(&Modes[m], &G, "second run, first block");
      S = GetState(Thread);
      G = GuestResults(&S, 0);
      CheckGuest(&Modes[m], &G, "second run, after the callback");

      /* set_state with a different MXCSR between runs wins; and one made in the callback
       * applies when the guest resumes. */
      const struct Mode* Next = &Modes[(m + 1) % MODE_COUNT];
      const struct Mode* InCallback = &Modes[(m + 2) % MODE_COUNT];
      S.rip = (uint64_t)(Mem + OFF_PLAIN);
      S.mxcsr = Next->MXCSR;
      SetState(Thread, &S);
      R.SetMXCSR = InCallback->MXCSR;
      snprintf(What, sizeof What, "ldmxcsr %s, then set_state %s, callback sets %s", Modes[m].Name, Next->Name, InCallback->Name);
      Stop = RunInHostMode(Thread, HostModes[h], &R, &Baseline, What);
      R.SetMXCSR = 0;
      G = GuestResults(&R.State, 1);
      CheckGuest(Next, &G, "after set_state between runs");
      S = GetState(Thread);
      G = GuestResults(&S, 0);
      CheckGuest(InCallback, &G, "after set_state in the callback");
      fexmac_thread_destroy(Thread);
    }
  }
  fexmac_context_destroy(Context);
}

struct StopLater {
  fexmac_thread* Thread;
  unsigned DelayMs;
};
static void* StopLaterThread(void* Arg) {
  struct StopLater* S = Arg;
  struct timespec T = {0, (long)S->DelayMs * 1000000L};
  nanosleep(&T, NULL);
  fexmac_thread_request_stop(S->Thread);
  return NULL;
}

/* A stop in the middle of a loop of guest floating-point code, and a guest fault: host
 * mode after the run, guest mode when it runs again (after get_state / set_state). */
static void TestStopAndFault(void) {
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Mem = SetupGuest();
  uint8_t* Bad = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (unsigned h = 0; h < 2; ++h) {
    const struct Results Baseline = BaselineFor(HostModes[h]);
    for (unsigned m = 0; m < MODE_COUNT; ++m) {
      char What[96];
      snprintf(What, sizeof What, "stop in a loop, %s, host 0x%llx", Modes[m].Name, (unsigned long long)HostModes[h]);
      SetData(Mem, Modes[m].MXCSR, 0x037F);
      fexmac_thread* Thread = NewThread(Context, Mem, OFF_LOOP, 0x1F80);
      fexmac_x86_state S = GetState(Thread);
      S.gpr[RCX] = 1ull << 40;
      SetState(Thread, &S);
      struct StopLater Later = {Thread, 20};
      pthread_t Stopper;
      pthread_create(&Stopper, NULL, StopLaterThread, &Later);
      fexmac_stop Stop = RunInHostMode(Thread, HostModes[h], NULL, &Baseline, What);
      pthread_join(Stopper, NULL);
      Check(Stop.reason == FEXMAC_STOP_REQUESTED, "%s: stopped on request (reason %d)", What, Stop.reason);
      S = GetState(Thread);
      struct Results G = GuestResults(&S, 1);
      CheckGuest(&Modes[m], &G, "loop before the stop");
      Check(S.mxcsr == Modes[m].MXCSR, "%s: mxcsr 0x%x at the stop", What, S.mxcsr);
      memset(S.xmm, 0, sizeof S.xmm);
      S.gpr[RCX] = 3;
      SetState(Thread, &S);
      snprintf(What, sizeof What, "stop in a loop, %s, host 0x%llx, resumed", Modes[m].Name, (unsigned long long)HostModes[h]);
      Stop = RunInHostMode(Thread, HostModes[h], NULL, &Baseline, What);
      Check(Stop.reason == FEXMAC_STOP_HALT, "%s: halted", What);
      S = GetState(Thread);
      G = GuestResults(&S, 1);
      CheckGuest(&Modes[m], &G, "loop after resuming");
      G = GuestResults(&S, 0);
      CheckGuest(&Modes[m], &G, "after the loop");
      fexmac_thread_destroy(Thread);

      snprintf(What, sizeof What, "guest fault, %s, host 0x%llx", Modes[m].Name, (unsigned long long)HostModes[h]);
      Thread = NewThread(Context, Mem, OFF_FAULT, 0x1F80);
      S = GetState(Thread);
      S.gpr[RSI] = (uint64_t)Bad;
      SetState(Thread, &S);
      Stop = RunInHostMode(Thread, HostModes[h], NULL, &Baseline, What);
      Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT, "%s: guest fault (reason %d)", What, Stop.reason);
      S = GetState(Thread);
      S.gpr[RSI] = (uint64_t)(Mem + OFF_DATA);
      SetState(Thread, &S);
      snprintf(What, sizeof What, "guest fault, %s, host 0x%llx, run again", Modes[m].Name, (unsigned long long)HostModes[h]);
      Stop = RunInHostMode(Thread, HostModes[h], NULL, &Baseline, What);
      Check(Stop.reason == FEXMAC_STOP_HALT, "%s: halted", What);
      S = GetState(Thread);
      G = GuestResults(&S, 1);
      CheckGuest(&Modes[m], &G, "after the fault");
      fexmac_thread_destroy(Thread);
    }
  }
  fexmac_context_destroy(Context);
}

/* x87: fldcw with rounding up. 1/3 in double precision is ...55 to nearest, ...56 up.
 * With X87REDUCEDPRECISION the core puts the x87 rounding mode into FPCR; without it
 * x87 arithmetic is done in software from the control word and FPCR is not involved.
 * Either way the host's mode in the callback and after, and the guest's x87 rounding
 * after the callback. */
static void RunX87(int Reduced) {
  fexmac_install_fault_handlers();
  struct CallbackRecord R = {0};
  const fexmac_option Options[] = {{"X87REDUCEDPRECISION", Reduced ? "1" : "0"}};
  fexmac_context* Context = CreateContextWithOptions(Options, 1, RecordingSyscall, &R);
  uint8_t* Mem = SetupGuest();
  for (unsigned h = 0; h < 2; ++h) {
    const struct Results Baseline = BaselineFor(HostModes[h]);
    const struct {
      const char* Name;
      uint16_t FCW;
      uint64_t Expected;
    } Cases[] = {{"nearest", 0x037F, 0x3FD5555555555555ull}, {"up", 0x0B7F, 0x3FD5555555555556ull}};
    for (unsigned c = 0; c < 2; ++c) {
      char What[96];
      snprintf(What, sizeof What, "x87 %s%s, host 0x%llx", Cases[c].Name, Reduced ? " (reduced precision)" : "", (unsigned long long)HostModes[h]);
      SetData(Mem, 0x1F80, Cases[c].FCW);
      memset(Mem + OFF_DATA + 16, 0, 16);
      fexmac_thread* Thread = NewThread(Context, Mem, OFF_X87, 0x1F80);
      const fexmac_stop Stop = RunInHostMode(Thread, HostModes[h], &R, &Baseline, What);
      uint64_t First, Second;
      memcpy(&First, Mem + OFF_DATA + 16, 8);
      memcpy(&Second, Mem + OFF_DATA + 24, 8);
      Check(Stop.reason == FEXMAC_STOP_HALT && R.Calls == 1, "%s: halted after one callback", What);
      Check(First == Cases[c].Expected && Second == Cases[c].Expected, "%s: guest 1/3 before the callback %016llx, after %016llx (expected %016llx)",
            What, (unsigned long long)First, (unsigned long long)Second, (unsigned long long)Cases[c].Expected);
      fexmac_thread_destroy(Thread);
    }
  }
  fexmac_context_destroy(Context);
}
static void TestX87(void) {
  RunX87(0);
}
static void TestX87Reduced(void) {
  RunX87(1);
}

/* The log callback runs while the core translates a block that cannot be translated
 * (the core logs "Invalid instruction in entry block"): the guest's mode is set by an
 * ldmxcsr in the block before. */
struct LogRecord {
  int Count;
  uint64_t FPCR[4];
  struct Results Host[4];
};
static void RecordingLog(fexmac_log_level Level, const char* Message, void* User) {
  (void)Level;
  (void)Message;
  struct LogRecord* L = User;
  if (L->Count < 4) {
    L->FPCR[L->Count] = ReadFPCR();
    L->Host[L->Count] = HostCompute();
  }
  ++L->Count;
}
static void TestLogCallback(void) {
  fexmac_install_fault_handlers();
  struct LogRecord Log = {0};
  fexmac_config Config;
  fexmac_config_init(&Config);
  Config.log = RecordingLog;
  Config.log_user_data = &Log;
  fexmac_context* Context = NULL;
  CheckResult(fexmac_context_create(&Config, &Context), FEXMAC_OK, "fexmac_context_create");
  uint8_t* Mem = SetupGuest();
  for (unsigned h = 0; h < 2; ++h) {
    const struct Results Baseline = BaselineFor(HostModes[h]);
    for (unsigned m = 0; m < MODE_COUNT; ++m) {
      char What[96];
      snprintf(What, sizeof What, "log callback, %s, host 0x%llx", Modes[m].Name, (unsigned long long)HostModes[h]);
      SetData(Mem, Modes[m].MXCSR, 0x037F);
      /* A fresh copy of the code at a new address each time (kept mapped, so the address
       * is not reused), so the bad block is translated (and logged about) again. */
      uint8_t* Copy = SetupGuest();
      SetData(Copy, Modes[m].MXCSR, 0x037F);
      fexmac_thread* Thread = NewThread(Context, Copy, OFF_UNSUPPORTED, 0x1F80);
      fexmac_x86_state S = GetState(Thread);
      S.gpr[RDX] = (uint64_t)(Copy + OFF_UNSUPPORTED_TARGET);
      SetState(Thread, &S);
      Log.Count = 0;
      const fexmac_stop Stop = RunInHostMode(Thread, HostModes[h], NULL, &Baseline, What);
      Check(Stop.reason == FEXMAC_STOP_GUEST_FAULT || Stop.reason == FEXMAC_STOP_UNSUPPORTED_INSTRUCTION, "%s: stopped at the bad instruction (%d)",
            What, Stop.reason);
      Check(Log.Count >= 1, "%s: the log callback ran during the run (%d messages)", What, Log.Count);
      for (int i = 0; i < Log.Count && i < 4; ++i) {
        Check((Log.FPCR[i] & FPCR_MODE_MASK) == HostModes[h] && (Log.FPCR[i] & 0x7) == 0, "%s: host FPCR in log callback %d: 0x%llx", What, i,
              (unsigned long long)Log.FPCR[i]);
        Check(SameResults(&Log.Host[i], &Baseline, 1), "%s: host computation in log callback %d", What, i);
      }
      fexmac_thread_destroy(Thread);
    }
  }
  fexmac_context_destroy(Context);
}

/* Signals while guest code runs (a loop with the guest's mode set).
 *  - SIGSEGV sent with pthread_kill: the library's handler is not for it and passes it to
 *    the embedder's handler installed before fexmac_install_fault_handlers. That handler
 *    is embedder code called by the library: it must see the host's mode.
 *  - SIGUSR1: the library has no handler for it; the kernel runs the embedder's handler
 *    directly, in whatever mode the interrupted code had (the guest's). Recorded here as
 *    the documented behaviour ("Floating-point mode" in the embedding document). */
static volatile uint64_t SignalFPCR[4];
static volatile int SignalSeen[3];
static void ChainedSegv(int Signal, siginfo_t* Info, void* Context) {
  (void)Signal;
  (void)Info;
  (void)Context;
  SignalFPCR[0] = ReadFPCR();
  SignalSeen[0] = 1;
}
static void Usr1(int Signal) {
  (void)Signal;
  SignalFPCR[1] = ReadFPCR();
  SignalSeen[1] = 1;
}
/* An embedder handler that uses fexmac_host_fp_mode_enter / _leave (2.2). */
static volatile int SaveResults[2];
static void Usr2(int Signal) {
  (void)Signal;
  fexmac_fp_mode_save Save;
  fexmac_fp_mode_save_init(&Save);
  SaveResults[0] = fexmac_host_fp_mode_enter(&Save);
  SignalFPCR[2] = ReadFPCR();
  SaveResults[1] = fexmac_host_fp_mode_leave(&Save);
  SignalFPCR[3] = ReadFPCR();
  SignalSeen[2] = 1 + (int)Save.active;
}
struct SignalLater {
  fexmac_thread* Thread;
  pthread_t Target;
};
static void* SignalLaterThread(void* Arg) {
  struct SignalLater* S = Arg;
  struct timespec T = {0, 20 * 1000000L};
  nanosleep(&T, NULL);
  pthread_kill(S->Target, SIGSEGV);
  for (int i = 0; i < 250 && !SignalSeen[0]; ++i) {
    nanosleep(&T, NULL);
  }
  pthread_kill(S->Target, SIGUSR1);
  for (int i = 0; i < 250 && !SignalSeen[1]; ++i) {
    nanosleep(&T, NULL);
  }
  pthread_kill(S->Target, SIGUSR2);
  for (int i = 0; i < 250 && !SignalSeen[2]; ++i) {
    nanosleep(&T, NULL);
  }
  fexmac_thread_request_stop(S->Thread);
  return NULL;
}
static void TestSignals(void) {
  struct sigaction A;
  memset(&A, 0, sizeof A);
  A.sa_sigaction = ChainedSegv;
  A.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigaction(SIGSEGV, &A, NULL);
  signal(SIGUSR1, Usr1);
  signal(SIGUSR2, Usr2);
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateContext(NULL, NULL);
  uint8_t* Mem = SetupGuest();
  const uint64_t HostMode = HostModes[1];
  const struct Mode* M = &Modes[3]; /* toward zero */
  const struct Mode* Ftz = &Modes[4];
  const uint32_t GuestMXCSR = M->MXCSR | Ftz->MXCSR; /* toward zero with FTZ: FPCR 0x01C00000 */
  SetData(Mem, GuestMXCSR, 0x037F);
  fexmac_thread* Thread = NewThread(Context, Mem, OFF_LOOP, 0x1F80);
  fexmac_x86_state S = GetState(Thread);
  S.gpr[RCX] = 1ull << 40;
  SetState(Thread, &S);
  struct SignalLater Later = {Thread, pthread_self()};
  pthread_t Sender;
  pthread_create(&Sender, NULL, SignalLaterThread, &Later);
  const struct Results Baseline = BaselineFor(HostMode);
  const fexmac_stop Stop = RunInHostMode(Thread, HostMode, NULL, &Baseline, "signals");
  printf("  signals: the run ended with reason %d (trap %u, signal %d, si_code %d, address 0x%llx), SIGSEGV handler ran %d\n", Stop.reason,
         Stop.trap_number, Stop.signal, Stop.si_code, (unsigned long long)Stop.fault_address, SignalSeen[0]);
  fflush(stdout);
  pthread_join(Sender, NULL);
  Check(Stop.reason == FEXMAC_STOP_REQUESTED, "signals: stopped on request (%d)", Stop.reason);
  Check(SignalSeen[0] && (SignalFPCR[0] & FPCR_MODE_MASK) == HostMode && (SignalFPCR[0] & 0x7) == 0,
        "sent SIGSEGV passed to the embedder's handler: host FPCR there 0x%llx (host mode 0x%llx)", (unsigned long long)SignalFPCR[0],
        (unsigned long long)HostMode);
  printf("  note: SIGUSR1 handler (not the library's) ran with FPCR 0x%llx; guest mode 0x01c00000, host mode 0x%llx\n",
         (unsigned long long)SignalFPCR[1], (unsigned long long)HostMode);
  Check(SignalSeen[1] && (SignalFPCR[1] & FPCR_MODE_MASK) == 0x01C00000ull,
        "SIGUSR1 (no library handler) runs in the interrupted guest code's mode, as documented: FPCR 0x%llx", (unsigned long long)SignalFPCR[1]);
  Check(SignalSeen[2] == 2 && SaveResults[0] == FEXMAC_OK && SaveResults[1] == FEXMAC_OK, "SIGUSR2: fexmac_host_fp_mode_enter found guest code interrupted");
  Check(SignalFPCR[2] == HostMode, "SIGUSR2 handler between fexmac_host_fp_mode_enter and _leave: FPCR 0x%llx, the host's 0x%llx exactly",
        (unsigned long long)SignalFPCR[2], (unsigned long long)HostMode);
  Check(SignalFPCR[3] == SignalFPCR[1], "after fexmac_host_fp_mode_leave: the interrupted guest code's FPCR again (0x%llx)", (unsigned long long)SignalFPCR[3]);
  {
    fexmac_fp_mode_save Save;
    fexmac_fp_mode_save_init(&Save);
    const uint64_t Before = ReadFPCR();
    CheckResult(fexmac_host_fp_mode_enter(&Save), FEXMAC_OK, "fexmac_host_fp_mode_enter outside guest code");
    Check(Save.active == 0 && ReadFPCR() == Before, "outside guest code it changes nothing");
    CheckResult(fexmac_host_fp_mode_leave(&Save), FEXMAC_OK, "fexmac_host_fp_mode_leave outside guest code");
    Save.struct_size = 4;
    CheckResult(fexmac_host_fp_mode_enter(&Save), FEXMAC_ERROR_INVALID_ARGUMENT, "an unknown struct_size");
    CheckResult(fexmac_host_fp_mode_enter(NULL), FEXMAC_ERROR_INVALID_ARGUMENT, "NULL");
  }
  fexmac_thread_destroy(Thread);
  fexmac_context_destroy(Context);
}

/* Sticky exception flags (FPSR: IOC 0, DZC 1, OFC 2, UFC 3, IXC 4, IDC 7). The guest's
 * computations raise IXC, UFC and IDC; the host enters with no flag set, sees none in
 * the callback, raises DZC there (1/0), and after the run must see exactly its own DZC,
 * not the guest's flags. */
static uint64_t ReadFPSR(void) {
  uint64_t V;
  __asm__ volatile("mrs %0, fpsr" : "=r"(V)::"memory");
  return V;
}
static void WriteFPSR(uint64_t V) {
  __asm__ volatile("msr fpsr, %0" ::"r"(V) : "memory");
}
static volatile float VZeroDivisor = 0.0f;
static volatile float VQuotient;
static uint64_t FlagsInCallback;
static fexmac_syscall_action FlagSyscall(fexmac_thread* Thread, void* User) {
  (void)Thread;
  (void)User;
  FlagsInCallback = ReadFPSR();
  VQuotient = VOne / VZeroDivisor; /* the host's own DZC */
  return FEXMAC_SYSCALL_RESUME;
}
static void TestStatusFlags(void) {
  fexmac_install_fault_handlers();
  fexmac_context* Context = CreateContext(FlagSyscall, NULL);
  uint8_t* Mem = SetupGuest();
  for (unsigned m = 0; m < MODE_COUNT; ++m) {
    fexmac_thread* Thread = NewThread(Context, Mem, OFF_PLAIN, Modes[m].MXCSR);
    WriteFPSR(0);
    const fexmac_stop Stop = Run(Thread);
    const uint64_t After = ReadFPSR();
    Check(Stop.reason == FEXMAC_STOP_HALT, "%s: halted", Modes[m].Name);
    Check((FlagsInCallback & 0x9F) == 0, "%s: no guest exception flag in the host's FPSR in the callback (0x%llx)", Modes[m].Name,
          (unsigned long long)FlagsInCallback);
    Check((After & 0x9F) == 0x2, "%s: after the run the host's FPSR has exactly its own DZC (0x%llx)", Modes[m].Name, (unsigned long long)After);
    fexmac_thread_destroy(Thread);
  }
  fexmac_context_destroy(Context);
}

const struct Subtest FPModeSubtests[] = {
  {"fp-status-flags", TestStatusFlags, 0, NULL, NULL, 0},
  {"fp-host-control", TestHostControl, 0, NULL, NULL, 0},
  {"fp-set-state-first-block", TestSetStateFirstBlock, 0, NULL, NULL, 0},
  {"fp-ldmxcsr-reentry", TestLdmxcsrAndReentry, 0, NULL, NULL, 0},
  {"fp-stop-and-fault", TestStopAndFault, 0, NULL, NULL, 0},
  {"fp-x87", TestX87, 0, NULL, NULL, 0},
  {"fp-x87-reduced", TestX87Reduced, 0, NULL, NULL, 0},
  {"fp-log-callback", TestLogCallback, 0, NULL, NULL, 0},
  {"fp-signals", TestSignals, 0, NULL, NULL, 0},
};
const size_t FPModeSubtestCount = sizeof(FPModeSubtests) / sizeof(FPModeSubtests[0]);
