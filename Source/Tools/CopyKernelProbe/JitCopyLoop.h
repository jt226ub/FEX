// SPDX-License-Identifier: MIT
//
// The benchmark's copy_loop inner loop exactly as the port's JIT emitted it on the M6
// (macos/v1 ad23aebf8 code, MAXINST=500, MULTIBLOCK=1; dumped from the translated block of
// run_copy_loop with a diagnostic build that wrote each block's host code to a file; the
// raw disassembly is in round1-work/r3-logs/A/jit-copy_loop-*.txt). Register numbers,
// instruction order, the back-edge's store to the interrupt-check word ([x28, #0x3ec0])
// and the loop start's offset within a 64-byte line (as placed in that run) are the JIT's.
// Only the frame around the loop is the probe's: x19 = source, x16 = destination,
// x28 = a scratch page standing for the guest state, x10 = the element count (Size/8,
// in 8-byte units as the guest's index), and an outer loop for the passes.
//
//   on:    vector ordering on (TSOENABLED, VECTORTSOENABLED, MEMCPYSETTSOENABLED = 1)
//   merge: the same with TSOBARRIERMERGE=1 (the second load's DMB ISHLD becomes a NOP)
//   off:   no ordering (TSOENABLED=0 ...): the same loop without barriers
#define JIT_FRAME_BEGIN(Pad)                \
  "mov x19, %[s]\n"                         \
  "mov x16, %[d]\n"                         \
  "mov x28, %[dm]\n"                        \
  "movi v16.2d, #0\n"                       \
  "1:\n"                                    \
  "lsr x10, %[sz], #3\n"                    \
  "mov w12, #0x0\n"                         \
  "b 3f\n"                                  \
  ".p2align 6\n" Pad "3:\n"
#define JIT_FRAME_END   \
  "4:\n"                \
  "subs %[n], %[n], #1\n" \
  "b.ne 1b\n"
#define JIT_BACKEDGE         \
  "add x12, x12, #0x4\n"     \
  "eor x27, x10, x12\n"      \
  "subs x26, x10, x12\n"     \
  "b.eq 4f\n"                \
  "str xzr, [x28, #0x3ec0]\n" \
  "b 3b\n"
#define NOP4 "nop\nnop\nnop\nnop\n"
#define JIT_KERNEL(Name, Pad, Body)                                                                                                  \
  __attribute__((noinline)) static void Name(uint64_t Passes, uint64_t Size, uint8_t* Src, uint8_t* Dst, uint8_t* Dummy,            \
                                             uint64_t Pf) {                                                                          \
    (void)Pf;                                                                                                                        \
    __asm__ volatile(JIT_FRAME_BEGIN(Pad) Body JIT_BACKEDGE JIT_FRAME_END                                                            \
                     : [n] "+r"(Passes)                                                                                              \
                     : [s] "r"(Src), [d] "r"(Dst), [sz] "r"(Size), [dm] "r"(Dummy)                                                   \
                     : "x10", "x12", "x16", "x19", "x20", "x26", "x27", "x28", "v16", "v17", "v18", "memory", "cc");                  \
  }

// tso_on: loop start at 52 mod 64 in the dumped run (13 instructions of padding).
JIT_KERNEL(KJitOn, NOP4 NOP4 NOP4 "nop\n",
           "add x20, x19, x12, lsl #3\n"
           "ldr q17, [x20]\n"
           "dmb ishld\n"
           "eor v17.16b, v17.16b, v16.16b\n"
           "add x20, x19, x12, lsl #3\n"
           "ldr q18, [x20, #0x10]\n"
           "dmb ishld\n"
           "eor v18.16b, v18.16b, v16.16b\n"
           "add x20, x16, x12, lsl #3\n"
           "dmb ish\n"
           "str q17, [x20]\n"
           "add x20, x16, x12, lsl #3\n"
           "dmb ish\n"
           "str q18, [x20, #0x10]\n")
// tso_on + TSOBARRIERMERGE: loop start at 52 mod 64.
JIT_KERNEL(KJitMerge, NOP4 NOP4 NOP4 "nop\n",
           "add x20, x19, x12, lsl #3\n"
           "ldr q17, [x20]\n"
           "dmb ishld\n"
           "eor v17.16b, v17.16b, v16.16b\n"
           "add x20, x19, x12, lsl #3\n"
           "ldr q18, [x20, #0x10]\n"
           "nop\n"
           "eor v18.16b, v18.16b, v16.16b\n"
           "add x20, x16, x12, lsl #3\n"
           "dmb ish\n"
           "str q17, [x20]\n"
           "add x20, x16, x12, lsl #3\n"
           "dmb ish\n"
           "str q18, [x20, #0x10]\n")
// tso_off: loop start at 16 mod 64.
JIT_KERNEL(KJitOff, NOP4,
           "add x20, x19, x12, lsl #3\n"
           "ldr q17, [x20]\n"
           "eor v17.16b, v17.16b, v16.16b\n"
           "add x20, x19, x12, lsl #3\n"
           "ldr q18, [x20, #0x10]\n"
           "eor v18.16b, v18.16b, v16.16b\n"
           "add x20, x16, x12, lsl #3\n"
           "str q17, [x20]\n"
           "add x20, x16, x12, lsl #3\n"
           "str q18, [x20, #0x10]\n")
// Variants of the JIT's loop for the questions A1 raises (same frame, same back-edge store;
// only the barriers change):
//   jit-ldonly:  the load barriers only (DMB ISH before the stores removed)
//   jit-stonly:  the store barriers only (DMB ISHLD after the loads removed)
//   jit-ishst:   DMB ISHST in place of the stores' DMB ISH (loads keep DMB ISHLD)
JIT_KERNEL(KJitLdOnly, NOP4 NOP4 NOP4 "nop\n",
           "add x20, x19, x12, lsl #3\n"
           "ldr q17, [x20]\n"
           "dmb ishld\n"
           "eor v17.16b, v17.16b, v16.16b\n"
           "add x20, x19, x12, lsl #3\n"
           "ldr q18, [x20, #0x10]\n"
           "dmb ishld\n"
           "eor v18.16b, v18.16b, v16.16b\n"
           "add x20, x16, x12, lsl #3\n"
           "nop\n"
           "str q17, [x20]\n"
           "add x20, x16, x12, lsl #3\n"
           "nop\n"
           "str q18, [x20, #0x10]\n")
JIT_KERNEL(KJitStOnly, NOP4 NOP4 NOP4 "nop\n",
           "add x20, x19, x12, lsl #3\n"
           "ldr q17, [x20]\n"
           "nop\n"
           "eor v17.16b, v17.16b, v16.16b\n"
           "add x20, x19, x12, lsl #3\n"
           "ldr q18, [x20, #0x10]\n"
           "nop\n"
           "eor v18.16b, v18.16b, v16.16b\n"
           "add x20, x16, x12, lsl #3\n"
           "dmb ish\n"
           "str q17, [x20]\n"
           "add x20, x16, x12, lsl #3\n"
           "dmb ish\n"
           "str q18, [x20, #0x10]\n")
JIT_KERNEL(KJitIshst, NOP4 NOP4 NOP4 "nop\n",
           "add x20, x19, x12, lsl #3\n"
           "ldr q17, [x20]\n"
           "dmb ishld\n"
           "eor v17.16b, v17.16b, v16.16b\n"
           "add x20, x19, x12, lsl #3\n"
           "ldr q18, [x20, #0x10]\n"
           "dmb ishld\n"
           "eor v18.16b, v18.16b, v16.16b\n"
           "add x20, x16, x12, lsl #3\n"
           "dmb ishst\n"
           "str q17, [x20]\n"
           "add x20, x16, x12, lsl #3\n"
           "dmb ishst\n"
           "str q18, [x20, #0x10]\n")


// Prefetch beside the ordered accesses, placed as a translator would place it (one PRFM per
// guest vector access, for the address D bytes beyond that access's own address register):
//   jit-on-pfst<D>: PRFM PSTL1KEEP before each store's DMB ISH (store stream only)
//   jit-on-pfld<D>: PRFM PLDL1KEEP before each load (load stream only)
//   jit-ishst-pfst<D>: jit-ishst with the store prefetch
#define JIT_ON_PFST(D)                    \
  "add x20, x19, x12, lsl #3\n"          \
  "ldr q17, [x20]\n"                     \
  "dmb ishld\n"                          \
  "eor v17.16b, v17.16b, v16.16b\n"      \
  "add x20, x19, x12, lsl #3\n"          \
  "ldr q18, [x20, #0x10]\n"              \
  "dmb ishld\n"                          \
  "eor v18.16b, v18.16b, v16.16b\n"      \
  "add x20, x16, x12, lsl #3\n"          \
  "prfm pstl1keep, [x20, #" #D "]\n"     \
  "dmb ish\n"                            \
  "str q17, [x20]\n"                     \
  "add x20, x16, x12, lsl #3\n"          \
  "prfm pstl1keep, [x20, #(" #D "+16)]\n" \
  "dmb ish\n"                            \
  "str q18, [x20, #0x10]\n"
#define JIT_ISHST_PFST(D)                 \
  "add x20, x19, x12, lsl #3\n"          \
  "ldr q17, [x20]\n"                     \
  "dmb ishld\n"                          \
  "eor v17.16b, v17.16b, v16.16b\n"      \
  "add x20, x19, x12, lsl #3\n"          \
  "ldr q18, [x20, #0x10]\n"              \
  "dmb ishld\n"                          \
  "eor v18.16b, v18.16b, v16.16b\n"      \
  "add x20, x16, x12, lsl #3\n"          \
  "prfm pstl1keep, [x20, #" #D "]\n"     \
  "dmb ishst\n"                          \
  "str q17, [x20]\n"                     \
  "add x20, x16, x12, lsl #3\n"          \
  "prfm pstl1keep, [x20, #(" #D "+16)]\n" \
  "dmb ishst\n"                          \
  "str q18, [x20, #0x10]\n"
#define JIT_ON_PFLD(D)                    \
  "add x20, x19, x12, lsl #3\n"          \
  "prfm pldl1keep, [x20, #" #D "]\n"     \
  "ldr q17, [x20]\n"                     \
  "dmb ishld\n"                          \
  "eor v17.16b, v17.16b, v16.16b\n"      \
  "add x20, x19, x12, lsl #3\n"          \
  "prfm pldl1keep, [x20, #(" #D "+16)]\n" \
  "ldr q18, [x20, #0x10]\n"              \
  "dmb ishld\n"                          \
  "eor v18.16b, v18.16b, v16.16b\n"      \
  "add x20, x16, x12, lsl #3\n"          \
  "dmb ish\n"                            \
  "str q17, [x20]\n"                     \
  "add x20, x16, x12, lsl #3\n"          \
  "dmb ish\n"                            \
  "str q18, [x20, #0x10]\n"
#define PAD52 NOP4 NOP4 NOP4 "nop\n"
JIT_KERNEL(KJitOnPfst0, PAD52, JIT_ON_PFST(0))
JIT_KERNEL(KJitOnPfst256, PAD52, JIT_ON_PFST(256))
JIT_KERNEL(KJitOnPfst1024, PAD52, JIT_ON_PFST(1024))
JIT_KERNEL(KJitOnPfst4096, PAD52, JIT_ON_PFST(4096))
JIT_KERNEL(KJitOnPfld1024, PAD52, JIT_ON_PFLD(1024))
JIT_KERNEL(KJitIshstPfst1024, PAD52, JIT_ISHST_PFST(1024))

#define JIT_COPY_LOOP_VARIANTS                                                                                \
  {"jit-off", KJitOff, NULL, 64, "copy_loop as the JIT emits it, ordering off"},                              \
    {"jit-on", KJitOn, NULL, 64, "copy_loop as the JIT emits it, vector ordering on"},                       \
    {"jit-merge", KJitMerge, NULL, 64, "copy_loop as the JIT emits it, ordering on + TSOBARRIERMERGE"},       \
    {"jit-ldonly", KJitLdOnly, NULL, 64, "jit-on with the stores' DMB ISH removed (load barriers only)"},     \
    {"jit-stonly", KJitStOnly, NULL, 64, "jit-on with the loads' DMB ISHLD removed (store barriers only)"},   \
    {"jit-ishst", KJitIshst, NULL, 64, "jit-on with DMB ISHST for the stores"},                              \
    {"jit-on-pfst0", KJitOnPfst0, NULL, 64, "jit-on + PRFM PSTL1KEEP of each store's own address (VECTORTSOPREFETCH=1)"}, \
    {"jit-on-pfst256", KJitOnPfst256, NULL, 64, "jit-on + PRFM PSTL1KEEP 256 bytes ahead of each store"},    \
    {"jit-on-pfst1024", KJitOnPfst1024, NULL, 64, "jit-on + PRFM PSTL1KEEP 1K ahead of each store"},         \
    {"jit-on-pfst4096", KJitOnPfst4096, NULL, 64, "jit-on + PRFM PSTL1KEEP 4K ahead of each store"},         \
    {"jit-on-pfld1024", KJitOnPfld1024, NULL, 64, "jit-on + PRFM PLDL1KEEP 1K ahead of each load"},          \
    {"jit-ishst-pfst1024", KJitIshstPfst1024, NULL, 64, "jit-ishst + PRFM PSTL1KEEP 1K ahead of each store"},
