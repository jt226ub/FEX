#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Differential test of fexmac's guest fault delivery and write-protection SMC path.

For every case (a short x86-64 program with one instruction marked FAULT:) and every
multiblock/TSO combination it runs build/Bin/fexmac_fault_diff and compares:

  at-fault  the full guest state when the marked instruction faults on the test page
            against a reference run in which that instruction is replaced by hlt
            (x86: the state before the faulting instruction);
  resume    the state after the page is made accessible and the run resumed, against a
            clean run with the page accessible from the start;
  smc       the result with the test page holding translated code under SMCCHECKS mtrack
            (the marked instruction's write goes through the write-protection path)
            against SMCCHECKS full.

Every difference fails the run unless KNOWN lists it (case, check); a listed difference
that no longer occurs also fails, so the list cannot go stale. Written from the package D
review's harness.

    python3 Scripts/macos_fault_diff.py --tool build/Bin/fexmac_fault_diff [--filter text] [--option NAME=VALUE]...

--option passes further fexmac options to every run (they take effect where they apply:
the string-ordering options only in the modes with TSOENABLED=1; VECTORTSOENABLED=1 makes
the TSO modes order vector accesses too, and VECTORTSOSPLIT/TSOBARRIERMERGE then apply).
"""

import argparse
import re
import concurrent.futures
import os
import struct
import subprocess
import sys
import tempfile

# (name, source, protection of the test page in the fault run: 0 none, 1 read-only[,
# False: no resume or clean-run comparison, for programs whose clean run jumps to an
# address taken from the test data])
CASES = [
    ("adc-rmw-ro", "stc\nFAULT: adc qword ptr [r15], 0\nhlt", 1),
    ("add-rmw-ro-flags", "mov rax, -1\nFAULT: add qword ptr [r15], rax\npushfq\npop rbx\nhlt", 1),
    ("leave-stack-fault", "mov rbp, r15\nFAULT: leave\nhlt", 0),
    ("pop-mem-dst-fault", "push 77\nFAULT: pop qword ptr [r15]\nhlt", 1),
    ("std-then-fault", "std\nFAULT: mov rax, [r15]\nrep movsb\nhlt", 0),
    ("std-smc-pushf", "std\nFAULT: mov qword ptr [r15], 1\npushfq\npop rbx\ncld\nhlt", 1),
    ("mmx-then-fault", "movq mm0, rax\nFAULT: mov rbx, [r15]\nhlt", 0),
    # A fault after emms (round 4 integration: the x87 tags at the fault, and after the
    # resume, were the ones before the emms with SMCCHECKS none; also on macos/v1).
    ("mmx-emms-then-fault", "movq mm0, rax\nemms\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("mmx-emms-fld-then-fault", "pcmpeqb mm1, mm1\nemms\nfld1\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("ymm-then-fault", "vpcmpeqb ymm0, ymm0, ymm0\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("ymm-then-store", "vpcmpeqb ymm0, ymm0, ymm0\nFAULT: mov qword ptr [r15], rbx\nhlt", 1),
    ("x87-then-fault", "fld1\nfldpi\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("x87-then-store", "fld1\nfldpi\nFAULT: mov qword ptr [r15], rbx\nfstp qword ptr [rdi]\nhlt", 1),
    ("call-stack-ro", "lea rsp, [r15+0x100]\nFAULT: call 1f\n1: hlt", 1),
    ("push-stack-ro", "lea rsp, [r15+0x100]\nFAULT: push rax\nhlt", 1),
    ("push-mem-src-none", "FAULT: push qword ptr [r15]\nhlt", 0),
    ("ret-stack-none", "mov rsp, r15\nFAULT: ret\nhlt", 0, False),
    ("call-mem-target-none", "FAULT: call qword ptr [r15]\nhlt", 0, False),
    ("partial-al-ah", "mov ah, 0x55\nmov al, 0x66\nFAULT: mov bl, [r15]\nhlt", 0),
    ("zext32-then-fault", "mov eax, 0x55\nFAULT: mov ebx, [r15]\nhlt", 0),
    ("xchg-mem-ro", "FAULT: xchg [r15], rax\nhlt", 1),
    ("cmpxchg-mem-ro", "mov rax, [r15]\nFAULT: cmpxchg [r15], rbx\nhlt", 1),
    ("xadd-mem-ro", "FAULT: xadd [r15], rax\nhlt", 1),
    ("inc-mem-ro-cf", "stc\nFAULT: inc qword ptr [r15]\nhlt", 1),
    ("movsq-dst-ro", "mov rdi, r15\nFAULT: movsq\nhlt", 1),
    ("movsq-src-none", "mov rsi, r15\nFAULT: movsq\nhlt", 0),
    ("load-cross-none", "FAULT: mov rax, [r14]\nhlt", 0),
    ("store-cross-ro", "FAULT: mov [r14], rax\nhlt", 1),
    ("vstore-cross-ro", "FAULT: movups [r14], xmm1\nhlt", 1),
    ("ystore-cross-ro", "FAULT: vmovdqu [r14-12], ymm1\nhlt", 1),
    ("fstp-ro", "fld1\nFAULT: fstp qword ptr [r15]\nhlt", 1),
    ("fxsave-ro", "FAULT: fxsave [r15]\nhlt", 1),
                    ("enter-ro", "lea rsp, [r15+0x100]\nFAULT: enter 16, 0\nhlt", 1),
    ("pushf-ro", "lea rsp, [r15+0x100]\nstc\nFAULT: pushfq\nhlt", 1),
    ("ldmxcsr-then-fault", "mov dword ptr [rdi], 0x3f80\nldmxcsr [rdi]\nFAULT: mov rax, [r15]\nhlt", 0),
    ("wrfsbase-then-fault", "mov rax, 0x12345000\nwrfsbase rax\nFAULT: mov rax, [r15]\nhlt", 0),
    ("flags-multiblock-edge", "add rax, rbx\njmp 1f\n1: FAULT: mov rcx, [r15]\nadc rdx, 0\nhlt", 0),
    ("cmp-then-load-then-jcc", "cmp rax, rbx\nFAULT: mov rcx, [r15]\njb 1f\nmov r8, 1\n1: hlt", 0),
    ("sub-carry-then-load-adc", "mov rax, 1\nsub rax, 2\nFAULT: mov rcx, [r15]\nadc rdx, 0\nhlt", 0),
    ("lock-add-cross-ro", "FAULT: lock add qword ptr [r14], 1\nhlt", 1),
    ("lock-cmpxchg16b-none", "FAULT: lock cmpxchg16b [r15]\nhlt", 0),
] + [
    ("carry-" + ins.split()[0] + "-" + str(i), "stc\nFAULT: " + ins + "\nhlt", 1)
    for i, ins in enumerate([
        "rcl qword ptr [r15], 1", "rcr qword ptr [r15], 3", "sbb qword ptr [r15], 1", "adc dword ptr [r15], 7",
        "rcl byte ptr [r15], 1", "inc qword ptr [r15]\nadc rax, 0", "neg qword ptr [r15]", "shl qword ptr [r15], cl\nadc rax,0",
        "btc qword ptr [r15], 3\nadc rax, 0", "xadd [r15], rax\nadc rdx, 0", "cmpxchg [r15], rbx\nadc rdx,0"])
]

# rep string instructions report their progress at a fault, as x86 does: the at-fault
# reference is the same program run with rcx set to the elements that must be done
# before the fault (their memory effect included), and rcx set to the rest afterwards.
# (name, setup, instruction, element size, elements done, elements in all, protection)
def rep_case(name, setup, ins, done, total, prot=1):
    fault = setup + "\nmov rcx, %d\nFAULT: %s\nhlt" % (total, ins)
    ref = setup + "\nmov rcx, %d\n%s\nmov rcx, %d\nhlt" % (done, ins, total - done)
    return (name, fault, prot, True, ref)

REP_CASES = []
for ins, size in (("rep movsb", 1), ("rep movsw", 2), ("rep movsd", 4), ("rep movsq", 8), ("rep stosb", 1), ("rep stosw", 2),
                  ("rep stosd", 4), ("rep stosq", 8)):
    for k in (1, 8, 31, 32, 33, 64, 65):
        done = k // size
        # Forward into the read-only test page from below: the elements wholly below it.
        REP_CASES.append(rep_case("%s-fwd-%d" % (ins.replace(" ", "-"), k), "lea rdi, [r15-%d]\nlea rsi, [rdi-0x2000]" % k, ins, done, 128))
        # Backward (DF=1) into it from above.
        REP_CASES.append(rep_case("%s-back-%d" % (ins.replace(" ", "-"), k),
                                  "std\nlea rdi, [r15+0x4000+%d]\nlea rsi, [rdi+0x2000]" % (k - size), ins, done, 128))
# Source and destination aligned differently within 8 bytes (with MEMCPYSETTSOWIDE the
# source is read as aligned words and each destination word assembled from two), forward
# and backward into the read-only page, at counts below, at and past one 32-byte chunk.
for ins, size, skew in (("rep movsb", 1, 3), ("rep movsb", 1, 7), ("rep movsw", 2, 6), ("rep movsd", 4, 4)):
    for k in (40, 64, 100, 1000):
        name = "%s-skew%d" % (ins.replace(" ", "-"), skew)
        REP_CASES.append(rep_case("%s-fwd-%d" % (name, k), "lea rdi, [r15-%d]\nlea rsi, [rdi-0x2000-%d]" % (k, skew), ins, k // size, k // size + 128))
        REP_CASES.append(rep_case("%s-back-%d" % (name, k), "std\nlea rdi, [r15+0x4000+%d]\nlea rsi, [rdi+0x2000+%d]" % (k - size, skew), ins,
                                  k // size, k // size + 128))
# Backward memmove (destination above the source, overlapping, by more than the element
# loop's distance): whole units downward.
for d in (5, 65):
    REP_CASES.append(rep_case("rep-movsb-back-dst-above-%d" % d, "std\nlea rdi, [r15+0x4000+99]\nlea rsi, [rdi-%d]" % d, "rep movsb", 100,
                              228))
# Overlapping copies (memmove patterns), forward and backward, element by element.
for d in (1, 3, 8, 31):
    REP_CASES.append(rep_case("rep-movsb-overlap-ahead-%d" % d, "lea rdi, [r15-40]\nlea rsi, [rdi-%d]" % d, "rep movsb", 40, 128))
    REP_CASES.append(rep_case("rep-movsb-overlap-behind-%d" % d, "lea rdi, [r15-40]\nlea rsi, [rdi+%d]" % d, "rep movsb", 40, 128))
    REP_CASES.append(rep_case("rep-movsb-back-overlap-%d" % d, "std\nlea rdi, [r15+0x4000+39]\nlea rsi, [rdi+%d]" % d, "rep movsb", 40,
                              128))
# Overlap by one byte forward (the fill path) running into the inaccessible page after
# 33, 100 and 4000 bytes.
for k in (33, 100, 4000):
    REP_CASES.append(rep_case("rep-movsb-overlap1-%d" % k, "lea rdi, [r15-%d]\nlea rsi, [rdi-1]" % k, "rep movsb", k, k + 128))
# The source runs into the inaccessible page part-way through a 32-byte chunk while the
# destination is 32-byte aligned (the chunked path): progress is still x86's.
for ins, size in (("rep movsb", 1), ("rep movsd", 4), ("rep movsq", 8)):
    for k in (8, 20, 24, 40, 1000, 4000):
        if k % size:
            continue
        REP_CASES.append(rep_case("%s-src-mid-%d" % (ins.replace(" ", "-"), k), "lea rsi, [r15-%d]\nlea rdi, [r15-0x3100]" % k, ins,
                                  k // size, k // size + 128, 0))
        REP_CASES.append(rep_case("%s-src-back-mid-%d" % (ins.replace(" ", "-"), k),
                                  "std\nlea rsi, [r15+0x4000+%d]\nlea rdi, [r15+0x6100-%d]" % (k - size, size), ins, k // size,
                                  k // size + 128, 0))
# fs:/gs: on the source (the in-place loop with the base added per access): with a zero
# base and with fs set so that fs:[rsi] reaches the same addresses as before.
for seg in ("fs", "gs"):
    for ins, size in (("movsb", 1), ("movsq", 8)):
        for k in (8, 40, 1000):
            setup = "lea rdi, [r15-%d]\nlea rsi, [rdi-0x2000]" % k
            REP_CASES.append(rep_case("rep-%s-%s-fwd-%d" % (seg, ins, k), setup, "rep %s %s ptr [rdi], %s:[rsi]" %
                                      (ins, "byte" if size == 1 else "qword", seg), k // size, k // size + 64))
        REP_CASES.append(rep_case("rep-%s-%s-src-mid" % (seg, ins), "lea rsi, [r15-40]\nlea rdi, [r15-0x3100]",
                                  "rep %s %s ptr [rdi], %s:[rsi]" % (ins, "byte" if size == 1 else "qword", seg), 40 // size,
                                  40 // size + 64, 0))
    REP_CASES.append(rep_case("rep-%s-movsb-overlap1" % seg, "lea rdi, [r15-100]\nlea rsi, [rdi-1]", "rep movsb byte ptr [rdi], %s:[rsi]" % seg,
                              100, 228))
    REP_CASES.append(rep_case("rep-%s-movsb-back-overlap3" % seg, "std\nlea rdi, [r15+0x4000+39]\nlea rsi, [rdi+3]",
                              "rep movsb byte ptr [rdi], %s:[rsi]" % seg, 40, 128))
# A non-zero fs base: rsi counts in the segment, the access goes to rsi + base.
REP_CASES.append(rep_case("rep-fs-base-movsq", "lea rax, [r15-0x1000]\nwrfsbase rax\nmov rsi, 0xf00\nlea rdi, [r15-0x3000]",
                          "rep movsq qword ptr [rdi], fs:[rsi]", 32, 96, 0))
# Overlaps with the source ahead in the direction of copying use whole chunks.
for d in (1, 8, 31):
    REP_CASES.append(rep_case("rep-movsb-src-ahead-%d" % d, "lea rdi, [r15-100]\nlea rsi, [rdi+%d]" % d, "rep movsb", 100 + 0, 200))
    REP_CASES.append(rep_case("rep-movsb-back-src-ahead-%d" % d, "std\nlea rdi, [r15+0x4000+99]\nlea rsi, [rdi-%d]" % d, "rep movsb",
                              100, 200))
# The source page inaccessible instead.
REP_CASES.append(rep_case("rep-movsq-src-none", "lea rsi, [r15-64]\nlea rdi, [rsi-0x2000]", "rep movsq", 8, 32, 0))

# Read-modify-write and stack forms (undo records): every ALU, shift, rotate and bit-test
# form on memory at each size, with CF live afterwards and the flags pushed.
RMW_CASES = []
for ins in ["add {s} [r15], 3", "or {s} [r15], rax", "adc {s} [r15], 7", "sbb {s} [r15], 1", "and {s} [r15], 0x55", "sub {s} [r15], rcx",
            "xor {s} [r15], 1", "inc {s} [r15]", "dec {s} [r15]", "neg {s} [r15]", "not {s} [r15]", "rol {s} [r15], 1", "ror {s} [r15], 3",
            "rcl {s} [r15], 1", "rcr {s} [r15], 2", "shl {s} [r15], cl", "shr {s} [r15], 1", "sar {s} [r15], 3", "shl {s} [r15], 5", "shr {s} [r15], 7", "shl {s} [r15], 1", "bts {s} [r15], 3",
            "btr {s} [r15], 1", "btc {s} [r15], 2", "lock add {s} [r15], 1", "lock sbb {s} [r15], 1"]:
    for size in ("byte ptr", "word ptr", "dword ptr", "qword ptr"):
        if ins.startswith("bt") and size == "byte ptr":
            continue
        text = ins.format(s=size).replace(", rax", ", " + {"byte ptr": "al", "word ptr": "ax", "dword ptr": "eax", "qword ptr": "rax"}[size])
        text = text.replace(", rcx", ", " + {"byte ptr": "cl", "word ptr": "cx", "dword ptr": "ecx", "qword ptr": "rcx"}[size])
        RMW_CASES.append(("rmw-" + text.replace(" ptr", "").replace(" ", "-").replace(",", "").replace("[", "").replace("]", ""),
                          "stc\nFAULT: " + text + "\nadc rbx, 0\npushfq\npop rdx\nhlt", 1))
for ins in ["shld qword ptr [r15], rax, 3", "shrd dword ptr [r15], eax, cl", "xadd qword ptr [r15], rbx", "xadd word ptr [r15], bx",
            "cmpxchg dword ptr [r15], ebx", "xchg qword ptr [r15], rax", "pop qword ptr [r15]", "pop word ptr [r15]"]:
    RMW_CASES.append(("rmw-" + ins.split()[0] + "-" + ins.split()[1], "stc\npush 77\nFAULT: " + ins + "\nadc rbx, 0\npushfq\npop rdx\nhlt", 1))
RMW_CASES.append(("leave-rbp-none", "lea rbp, [r15+8]\nFAULT: leave\nhlt", 0))
RMW_CASES += [
    ("pop-rsp-based-dst", "lea rsp, [r15-16]\nFAULT: pop qword ptr [rsp+8]\nhlt", 1),
    ("pop-sib-dst", "lea rsp, [r15-16]\nlea rax, [r15-8]\nFAULT: pop qword ptr [rax+rax*1+8]\nhlt", 1),
    ("pop-word-mem", "FAULT: pop word ptr [r15]\nhlt", 1),
    ("leave-word", "lea rbp, [r15+8]\nFAULT: data16 leave\nhlt", 0),
]
# Misaligned lock forms across into the read-only page (the split-lock emulation path),
# with CF live after them.
for ins in ["lock xadd qword ptr [r15-4], rax", "lock adc qword ptr [r15-4], 1", "lock sbb dword ptr [r15-2], 1",
            "lock bts qword ptr [r15-4], 40", "lock cmpxchg qword ptr [r15-4], rbx", "lock inc qword ptr [r15-4]",
            "lock or word ptr [r15-1], 0x100"]:
    RMW_CASES.append(("split-" + ins.split()[1] + "-" + ins.split()[2], "stc\nFAULT: " + ins + "\nadc rdx, 0\npushfq\npop rcx\nhlt", 1))
# Multi-part stores across a page boundary.
RMW_CASES += [
    ("ystore-cross-low-ro", "FAULT: vmovdqu [r15+0x4000-16], ymm1\nhlt", 1),
    ("fxsave-cross-ro", "FAULT: fxsave [r15-256]\nhlt", 1),
    ("xsave-like-movdqu-pair", "FAULT: movdqu [r15-8], xmm2\nhlt", 1),
    ("enter-cross-ro", "lea rsp, [r15+8]\nlea rbp, [r15+0x200]\nFAULT: enter 32, 2\nhlt", 1),
    ("cmpxchg16b-cross-ro", "lea rdi, [r15-8]\nFAULT: lock cmpxchg16b [r15]\nhlt", 1),
    ("push-cross-ro", "lea rsp, [r15+4]\nFAULT: push rax\nhlt", 1),
    ("call-cross-ro", "lea rsp, [r15+4]\nFAULT: call 1f\n1: hlt", 1),
    ("fstp-tbyte-cross-ro", "fld1\nFAULT: fstp tbyte ptr [r15-4]\nhlt", 1),
    # x87 stores across the page (round 2 review). An 80-bit store whose upper page faults
    # leaves its lower 8 bytes written (cross8, cross9: listed as known); the others hold.
    ("rvw-fstp-tbyte-cross8-ro", "fldpi\nFAULT: fstp tbyte ptr [r15-8]\nhlt", 1),
    ("rvw-fstp-tbyte-cross9-ro", "fldpi\nFAULT: fstp tbyte ptr [r15-9]\nhlt", 1),
    ("rvw-fstp-tbyte-cross2-ro", "fldpi\nFAULT: fstp tbyte ptr [r15-2]\nhlt", 1),
    ("rvw-fstp-qword-cross-ro", "fldpi\nFAULT: fstp qword ptr [r15-4]\nhlt", 1),
    ("rvw-fst-dword-cross-ro", "fldpi\nFAULT: fst dword ptr [r15-2]\nhlt", 1),
    ("rvw-fistp-qword-cross-ro", "fldpi\nFAULT: fistp qword ptr [r15-4]\nhlt", 1),
    ("rvw-fbstp-cross-ro", "fldpi\nFAULT: fbstp tbyte ptr [r15-4]\nhlt", 1),
    ("rvw-fstp-tbyte-mis16-ok", "fldpi\nlea rax, [r15-0x1000+7]\nfstp tbyte ptr [rax]\nFAULT: mov rbx, [r15]\nhlt", 0),
]
# Stack instructions with rsp misaligned (round 4, task A1): with TSOENABLED push, pop,
# call, ret, enter and leave are release stores and acquire loads, so an access across 16
# bytes takes the alignment fault and is back-patched (a misaligned stack is legal x86).
# Across 16 bytes inside one page, across the 16K host page and a 4K guest page between
# two accessible pages (B+0x1C000 = r15+0x8000, B+0x19000 = r15+0x5000), and into the
# inaccessible or read-only test page (the guard page: the fault is at the instruction,
# rsp as before it).
CASES += [
    ("stk-push-mis16-ok", "lea rsp, [r15-0x1000+4]\npush rax\npush rbx\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-push-mis3-ok", "lea rsp, [r15-0x1000+3]\npush rax\npush rbx\npush 7\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-pop-mis16-ok", "lea rsp, [r15-0x1000-4]\npop rax\npop rbx\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-pushpop-mis1-ok", "lea rsp, [r15-0x1000+1]\npush rax\npush rbx\npop rcx\npop rdx\npush 5\npop r8\nFAULT: mov r9, [r15]\nhlt", 0),
    ("stk-call-mis16-ok", "lea rsp, [r15-0x1000+4]\ncall 1f\n1: nop\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-ret-mis16-ok", "lea rax, [rip+1f]\nlea rsp, [r15-0x1000+4]\npush rax\nret\n1: nop\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-callret-mis12-ok", "lea rsp, [r15-0x1000+12]\ncall 2f\njmp 3f\n2: ret\n3: nop\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-enterleave-mis-ok", "lea rsp, [r15-0x1000+4]\nenter 8, 0\nleave\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-pushf-mis-ok", "lea rsp, [r15-0x1000+4]\nstc\npushfq\npopfq\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-push-page16k-ok", "lea rsp, [r15+0x8000+4]\npush rax\ncall 1f\n1: pop rcx\npop rdx\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("stk-push-page4k-ok", "lea rsp, [r15+0x5000+4]\npush rax\ncall 1f\n1: pop rcx\npop rdx\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("stk-vec-mis-ok", "lea rsp, [r15-0x1000+8]\nmovdqu [rsp], xmm1\nmovdqu xmm2, [rsp]\nmovsd [rsp+12], xmm3\nmovsd xmm4, [rsp+12]\nFAULT: mov rcx, [r15]\nhlt", 0),
    ("stk-push-guard-none", "lea rsp, [r15+0x100]\nFAULT: push rax\nhlt", 0),
    ("stk-push-cross-none", "lea rsp, [r15+4]\nFAULT: push rax\nhlt", 0),
    ("stk-call-cross-none", "lea rsp, [r15+4]\nFAULT: call 1f\n1: hlt", 0),
    ("stk-pop-cross-none", "lea rsp, [r15-4]\nFAULT: pop rax\nhlt", 0),
    ("stk-pop-guard-none", "lea rsp, [r15+8]\nFAULT: pop rax\nhlt", 0),
    ("stk-ret-cross-none", "lea rsp, [r15-4]\nFAULT: ret\nhlt", 0, False),
    ("stk-leave-cross-none", "lea rbp, [r15-4]\nFAULT: leave\nhlt", 0),
    ("stk-enter-cross-ro", "lea rsp, [r15+4]\nFAULT: enter 16, 0\nhlt", 1),
    ("stk-pushf-cross-ro", "lea rsp, [r15+4]\nstc\nFAULT: pushfq\nhlt", 1),
    ("stk-push-mis-cross-ro", "lea rsp, [r15+3]\nFAULT: push rax\nhlt", 1),
    ("stk-vstore-rsp-cross-ro", "lea rsp, [r15-8]\nFAULT: movdqu [rsp], xmm1\nhlt", 1),
    ("stk-vload-rsp-cross-none", "lea rsp, [r15-8]\nFAULT: movdqu xmm0, [rsp]\nhlt", 0),
    ("stk-load-rsp-cross-none", "lea rsp, [r15-4]\nFAULT: mov rax, [rsp]\nhlt", 0),
    ("stk-store-rsp-cross-ro", "lea rsp, [r15-4]\nFAULT: mov [rsp], rax\nhlt", 1),
    ("stk-movntdqa-none", "FAULT: movntdqa xmm0, [r15]\nhlt", 0),
]

# Round 4 integration: real faults at and near address 0 in the ordered stack forms
# (ldapur/stlur, also back-patched when misaligned) and in a failing compare-exchange
# (casal/caspal and the dmb after it), which the sent-signal check (Faults.cpp,
# IsLoadStoreAt) must take for guest faults, not for signals sent from another thread.
CASES += [
    ("zero-push-rsp8", "mov rsp, 8\nFAULT: push rax\nhlt", 0, False),
    ("zero-push-mis16", "mov rsp, 0x14\nFAULT: push rax\nhlt", 0, False),
    ("zero-call-rsp8", "mov rsp, 8\nFAULT: call 1f\n1: hlt", 0, False),
    ("zero-pop-rsp0", "mov rsp, 0\nFAULT: pop rax\nhlt", 0, False),
    ("zero-pop-mis16", "mov rsp, 0xc\nFAULT: pop rax\nhlt", 0, False),
    ("zero-ret-rsp0", "mov rsp, 0\nFAULT: ret\nhlt", 0, False),
    ("zero-leave-rbp0", "mov rbp, 0\nFAULT: leave\nhlt", 0, False),
    ("zero-load-rsp0", "mov rsp, 0\nFAULT: mov rax, [rsp]\nhlt", 0, False),
    ("zero-cmpxchg-fail", "xor ecx, ecx\nmov rax, -1\nFAULT: lock cmpxchg [rcx], rdx\nhlt", 0, False),
    ("zero-cmpxchg16b", "xor esi, esi\nFAULT: lock cmpxchg16b [rsi]\nhlt", 0, False),
    ("zero-cmpxchg8b-0x10", "mov esi, 0x10\nFAULT: lock cmpxchg8b [rsi]\nhlt", 0, False),
]

# From the independent review of round 4 task A1 (round1-work/review-r4-A-ord): stack
# forms with several pops or pushes faulting part-way (iretq, retfq, enter with nesting,
# far call), 16-bit and rsp-based forms, pop rsp, push rsp, and failing lock cmpxchg of
# every width on a read-only page.
CASES += [
    ("rv-enter-nest-load-none", "lea rbp, [r15+16]\nFAULT: enter 16, 3\nhlt", 0),
    ("rv-enter-l1-push2-ro", "lea rsp, [r15+0x4008]\nFAULT: enter 16, 1\nhlt", 1),
    ("rv-enter-l2-push3-ro", "lea rsp, [r15+0x4010]\nlea rbp, [r15+0x4100]\nFAULT: enter 16, 2\nhlt", 1),
    ("rv-enter16-l1-push2-ro", "lea rsp, [r15+0x4002]\nFAULT: data16 enter 16, 1\nhlt", 1),
    # (The review's 32-bit form, call fword ptr, pushes two 4-byte values that both fit, and
    # then faults fetching at its target 0x1000, as x86 does: not a push fault. With REX.W
    # the pushes are 8 bytes and the second faults.)
    ("rv-callfar64-push2-ro", "lea rsp, [r15+0x4008]\nmov dword ptr [rdi], 0x1000\nmov word ptr [rdi+4], 0x33\nFAULT: rex64 call fword ptr [rdi]\nhlt", 1, False),
    ("rv-retfq-pop2-none", "lea rsp, [r15-8]\nFAULT: .byte 0x48, 0xcb\nhlt", 0, False),
    ("rv-iretq-pop5-none", "lea rsp, [r15-32]\nFAULT: iretq\nhlt", 0, False),
    ("rv-ret16-cross-none", "lea rsp, [r15-4]\nFAULT: ret 16\nhlt", 0, False),
    ("rv-push16-cross-ro", "lea rsp, [r15+1]\nFAULT: push ax\nhlt", 1),
    ("rv-pop16-cross-none", "lea rsp, [r15-1]\nFAULT: pop ax\nhlt", 0),
    ("rv-pushmem-rspbase-none", "lea rsp, [r15-8]\nFAULT: push qword ptr [rsp+8]\nhlt", 0),
    ("rv-pushmem-cross-none", "FAULT: push qword ptr [r14]\nhlt", 0),
    ("rv-poprsp-none", "lea rsp, [r15]\nFAULT: pop rsp\nhlt", 0),
    ("rv-poprsp-cross-none", "lea rsp, [r15-4]\nFAULT: pop rsp\nhlt", 0),
    ("rv-pushrsp-ro", "lea rsp, [r15+8]\nFAULT: push rsp\nhlt", 1),
    ("rv-callind-rsp-none", "lea rsp, [r15-8]\nFAULT: call qword ptr [rsp+8]\nhlt", 0, False),
    ("rv-popf-cross-none", "lea rsp, [r15-4]\nstc\nFAULT: popfq\nhlt", 0),
    ("rv-pushfs-ro", "lea rsp, [r15+8]\nFAULT: push fs\nhlt", 1),
    ("rv-popfs-none", "lea rsp, [r15]\nFAULT: pop fs\nhlt", 0),
    ("rv-popmem-rsp-cross-ro", "lea rsp, [r15-0x10]\nFAULT: pop qword ptr [rsp+4]\nhlt", 1),
    ("rv-popmem-loadfault-none", "lea rsp, [r15]\nFAULT: pop qword ptr [rdi]\nhlt", 0),
    ("rv-cmpxchg-fail-ro", "mov rax, 1\nFAULT: lock cmpxchg [r15], rbx\nhlt", 1),
    ("rv-cmpxchg8-fail-ro", "mov al, 1\nFAULT: lock cmpxchg byte ptr [r15], bl\nhlt", 1),
    ("rv-cmpxchg16-fail-ro", "mov ax, 1\nFAULT: lock cmpxchg word ptr [r15], bx\nhlt", 1),
    ("rv-cmpxchg32-fail-ro", "mov eax, 1\nFAULT: lock cmpxchg dword ptr [r15], ebx\nhlt", 1),
    ("rv-cmpxchg-fail-cross-ro", "mov rax, 1\nFAULT: lock cmpxchg [r14], rbx\nhlt", 1),
    ("rv-cmpxchg-fail-rsp-ro", "lea rsp, [r15]\nmov rax, 1\nFAULT: lock cmpxchg [rsp], rbx\nhlt", 1),
    ("rv-cmpxchg16b-fail-ro", "xor eax, eax\nxor edx, edx\nFAULT: lock cmpxchg16b [r15]\nhlt", 1),
    ("rv-cmpxchg8b-fail-ro", "xor eax, eax\nxor edx, edx\nFAULT: lock cmpxchg8b [r15]\nhlt", 1),
    ("rv-cmpxchg-nolock-fail-ro", "mov rax, 1\nFAULT: cmpxchg [r15], rbx\nhlt", 1),
]

# From the final review of round 4 (round1-work/review-r4-final/tools/xfault.py): lock
# cmpxchg failing and succeeding at every width and offset on read-only and inaccessible
# pages, across a page, through rsp and rip; cmpxchg8b/16b; iretq with each pop faulting,
# enter with each push faulting, far calls, retfq. Plus a misaligned cmpxchg16b, which x86
# refuses with #GP(0) (the core used to end the process).
def _final_review_cases():
    C = []
    # Item 1: failing / succeeding cmpxchg in every addressing form, onto RO / none pages.
    for w, reg, acc in (("byte", "bl", "al"), ("word", "bx", "ax"), ("dword", "ebx", "eax"), ("qword", "rbx", "rax")):
        for off in (0, 1, 3, 7, 12, 15, 0x7c, 0x7f):
            for prot in (0, 1):
                for res in ("fail", "ok"):
                    setup = "mov %s, 1" % acc if res == "fail" else "mov %s, %s ptr [r15]" % (acc, w) if prot else "xor eax, eax"
                    if prot == 0 and res == "ok":
                        continue
                    C.append(("x1-%s-%s-off%x-p%d" % (w, res, off, prot), setup + "\nmov rbx, 0x1122334455667788\nFAULT: lock cmpxchg %s ptr [r15+%d], %s\npushfq\npop rdx\nhlt" % (w, off, reg), prot))
        # across the page boundary from the RW page below
        for k in (1, 2, 4, 7):
            if k >= {"byte": 1, "word": 2, "dword": 4, "qword": 8}[w]:
                continue  # does not reach the page (dropped from the review's list)
            C.append(("x1-%s-cross%d-ro" % (w, k), "mov %s, 1\nmov rbx, -1\nFAULT: lock cmpxchg %s ptr [r15-%d], %s\npushfq\npop rdx\nhlt" % (acc, w, k, reg), 1))
        # through rsp, misaligned
        C.append(("x1-%s-rsp-mis-ro" % w, "lea rsp, [r15+13]\nmov %s, 1\nFAULT: lock cmpxchg %s ptr [rsp], %s\npushfq\npop rdx\nhlt" % (acc, w, reg), 1))
        if w in ("dword", "qword"):  # 3 bytes below the page: only these reach it
            C.append(("x1-%s-rsp-cross-ro" % w, "lea rsp, [r15-3]\nmov %s, 1\nFAULT: lock cmpxchg %s ptr [rsp], %s\nhlt" % (acc, w, reg), 1))
        # rip-relative
        C.append(("x1-%s-rip-ro" % w, "_s0:\nmov %s, 1\nFAULT: lock cmpxchg %s ptr [rip + _s0 + 0x14005], %s\npushfq\npop rdx\nhlt" % (acc, w, reg), 1))
        C.append(("x1-%s-rip-none" % w, "_s0:\nmov %s, 1\nFAULT: lock cmpxchg %s ptr [rip + _s0 + 0x14000], %s\nhlt" % (acc, w, reg), 0))
    # cmpxchg8b in aligned / misaligned / split positions (x86: any alignment for 8b)
    for off in (0, 4, 12, 0x7c):
        for prot in (0, 1):
            C.append(("x1-8b-fail-off%x-p%d" % (off, prot), "mov eax, 1\nxor edx, edx\nmov ebx, 5\nmov ecx, 6\nFAULT: lock cmpxchg8b [r15+%d]\npushfq\npop rsi\nhlt" % off, prot))
        C.append(("x1-8b-ok-off%x-ro" % off, "mov eax, [r15+%d]\nmov edx, [r15+%d]\nmov ebx, 5\nmov ecx, 6\nFAULT: lock cmpxchg8b [r15+%d]\nhlt" % (off, off + 4, off), 1))
    C.append(("x1-8b-cross4-ro", "mov eax, 1\nxor edx, edx\nFAULT: lock cmpxchg8b [r15-4]\npushfq\npop rsi\nhlt", 1))
    C.append(("x1-16b-fail-ro", "mov eax, 1\nxor edx, edx\nmov ebx, 5\nmov ecx, 6\nFAULT: lock cmpxchg16b [r15+0x20]\npushfq\npop rsi\nhlt", 1))
    C.append(("x1-16b-rsp-ro", "lea rsp, [r15+0x40]\nmov eax, 1\nFAULT: lock cmpxchg16b [rsp]\nhlt", 1))
    C.append(("x1-16b-none", "mov eax, 1\nFAULT: lock cmpxchg16b [r15+0x10]\nhlt", 0))
    # non-locked cmpxchg (same semantics on x86 for a fault)
    C.append(("x1-nolock-mis-ro", "mov rax, 1\nFAULT: cmpxchg qword ptr [r15+12], rbx\nhlt", 1))

    # Item 2: iretq with each of the 5 pops faulting (rsp placed so pop k is the first on the
    # none page), retfq, enter N,L for L 0..4 with each push faulting, far call.
    for k in range(1, 6):
        C.append(("x2-iretq-pop%d-none" % k, "lea rsp, [r15-%d]\nstc\nFAULT: iretq\nhlt" % (8 * (k - 1)), 0, False))
        # misaligned: pop k straddles
        C.append(("x2-iretq-pop%d-split-none" % k, "lea rsp, [r15-%d]\nFAULT: iretq\nhlt" % (8 * (k - 1) + 4), 0, False))
    for lvl in range(0, 6):
        for pushk in range(1, lvl + 2):
            # push k (1 = rbp, 2..lvl = nested copies, lvl+1 = frame ptr when lvl>0) is the first to fault on a RO page
            C.append(("x2-enter-l%d-push%d-ro" % (lvl, pushk), "lea rsp, [r15+0x4000+%d]\nlea rbp, [r15+0x4200]\nmov rax, 0x99\nFAULT: enter 32, %d\nmov rcx, [rbp]\nhlt" % (8 * (pushk - 1), lvl), 1))
        if lvl >= 2:
            C.append(("x2-enter-l%d-nestload-none" % lvl, "lea rbp, [r15+0x10]\nFAULT: enter 16, %d\nhlt" % lvl, 0))
            C.append(("x2-enter-l%d-mis-ro" % lvl, "lea rsp, [r15+0x4000+12]\nlea rbp, [r15+0x4200+4]\nFAULT: enter 16, %d\nhlt" % lvl, 1))
    # 16-bit enter with nesting
    C.append(("x2-enter16-l2-push3-ro", "lea rsp, [r15+0x4004]\nlea rbp, [r15+0x4200]\nFAULT: data16 enter 16, 2\nhlt", 1))
    # enter N,0 / leave common path
    C.append(("x2-enter0-ro", "lea rsp, [r15+0x4000]\nFAULT: enter 64, 0\nhlt", 1))
    C.append(("x2-enter0-frame-ok", "lea rsp, [r15+0x4100]\nenter 0x200, 0\nFAULT: mov qword ptr [rsp], 1\nhlt", 1))
    # far call 64: push1 (cs) faults / push2 (rip) faults
    C.append(("x2-callfar64-push1-ro", "lea rsp, [r15+0x4000]\nmov qword ptr [rdi], 0x1000\nmov word ptr [rdi+8], 0x33\nFAULT: rex64 call fword ptr [rdi]\nhlt", 1, False))
    C.append(("x2-callfar64-mis-ro", "lea rsp, [r15+0x4004]\nmov qword ptr [rdi], 0x1000\nmov word ptr [rdi+8], 0x33\nFAULT: rex64 call fword ptr [rdi]\nhlt", 1, False))
    C.append(("x2-callfar32-push1-ro", "lea rsp, [r15+0x4000]\nmov dword ptr [rdi], 0x1000\nmov word ptr [rdi+4], 0x33\nFAULT: call fword ptr [rdi]\nhlt", 1, False))
    C.append(("x2-retfq-pop1-none", "lea rsp, [r15]\nFAULT: .byte 0x48, 0xcb\nhlt", 0, False))


    C.append(("x1-8b-cross4-ok-ro", "mov eax, [r15-4]\nmov edx, [r15]\nmov ebx, 5\nmov ecx, 6\nFAULT: lock cmpxchg8b [r15-4]\nhlt", 1))
    C.append(("x1-16b-mis-gp", "mov rax, 1\nFAULT: lock cmpxchg16b [rdi+8]\nhlt", 1, False))
    C.append(("x1-16b-mis-gp-fail", "mov rax, 1\nmov rdx, 2\nFAULT: lock cmpxchg16b [rdi+4]\nhlt", 1, False))
    return C


CASES += _final_review_cases()

# From the final review of round 4 (review-r4-final/tools/x3.py): masked moves and gathers.
# Masked-off lanes on an inaccessible or read-only page must neither fault nor be written
# (the *-off cases do the access and then fault on a plain load); with a lane on there, the
# access faults. At the fault, three are known to differ from x86 (fault_diff_known.txt):
# a 256-bit masked load has written the low half of its destination, a masked store the
# lanes before the faulting one, and a gather its completed elements without clearing
# their mask bits; resuming is exact in each.
def _masked_cases():
    def setmask(reg, lanes, n=8, q=False):
        out = ["mov rax, 0x8000000000000000"] if q else []
        size = 8 if q else 4
        for i in range(n):
            value = ("rax" if i in lanes else "0") if q else ("0x80000000" if i in lanes else "0")
            out.append("mov %s ptr [rdi+0x800+%d], %s" % ("qword" if q else "dword", i * size, value))
        return "\n".join(out) + "\nvmovdqu %s, [rdi+0x800]" % reg
    def gidx(vals):
        return "\n".join("mov dword ptr [rdi+0x880+%d], %d" % (i * 4, v) for i, v in enumerate(vals)) + "\nvmovdqu ymm2, [rdi+0x880]"
    then = "\nvmovdqu [rdi+0x900], ymm0\nFAULT: mov rcx, [r15]\nhlt"
    C = [
        ("msk-vmaskmovps-ld-off-none", setmask("ymm1", [0, 1, 2, 3]) + "\nvmaskmovps ymm0, ymm1, [r15-16]" + then, 0),
        ("msk-vpmaskmovd-x-ld-off-none", setmask("xmm1", [0, 1], 4) + "\nvpmaskmovd xmm0, xmm1, [r15-8]" + then, 0),
        ("msk-vmaskmovps-st-off-ro", setmask("ymm1", [0, 1, 2, 3]) + "\nvpcmpeqb ymm0, ymm0, ymm0\nvmaskmovps [r15-16], ymm1, ymm0\nFAULT: mov [r15], rcx\nhlt", 1),
        ("msk-vmaskmovpd-st-all-off-ro", setmask("ymm1", [], 4, True) + "\nvmaskmovpd [r15], ymm1, ymm0\nFAULT: mov [r15], rcx\nhlt", 1),
        ("msk-gather-off-none", setmask("ymm1", [0, 1, 2]) + "\n" + gidx([0, 4, 8, 0x4000, 0x4004, 0x4008, 0x400c, 0x4010]) +
         "\nmov dword ptr [r15-16], 7\nvpgatherdd ymm0, [r15-16+ymm2], ymm1" + then, 0),
        ("msk-vmaskmovps-ld-on-none", setmask("ymm1", [0, 1, 5]) + "\nFAULT: vmaskmovps ymm0, ymm1, [r15-16]\nhlt", 0),
        ("msk-vmaskmovps-x-ld-on-none", setmask("xmm1", [0, 3], 4) + "\nFAULT: vmaskmovps xmm0, xmm1, [r15-8]\nhlt", 0),
        ("msk-vmaskmovps-st-on-ro", setmask("ymm1", [0, 6]) + "\nvpcmpeqb ymm0, ymm0, ymm0\nFAULT: vmaskmovps [r15-16], ymm1, ymm0\nhlt", 1),
        ("msk-vpmaskmovq-st-on-ro", setmask("ymm1", [1, 3], 4, True) + "\nvpcmpeqb ymm0, ymm0, ymm0\nFAULT: vpmaskmovq [r15-16], ymm1, ymm0\nhlt", 1),
        ("msk-gather-on-none", setmask("ymm1", [0, 1, 2, 3, 4, 5, 6, 7]) + "\n" + gidx([0, 4, 8, 0x4000, 0x4004, 0x4008, 0x400c, 0x4010]) +
         "\nFAULT: vpgatherdd ymm0, [r15-16+ymm2], ymm1\nhlt", 0),
        ("msk-gather-on-none-first", setmask("ymm1", [0, 1, 2, 3, 4, 5, 6, 7]) + "\n" + gidx([0x4000, 0, 4, 8, 12, 0, 4, 8]) +
         "\nFAULT: vpgatherdd ymm0, [r15-16+ymm2], ymm1\nhlt", 0),
        ("msk-gatherq-on-none", setmask("ymm1", [0, 1, 2, 3], 4, True) + "\n" + gidx([0, 0, 8, 0, 0x4000, 0, 16, 0]) +
         "\nFAULT: vpgatherqq ymm0, [r15-16+ymm2], ymm1\nhlt", 0),
        ("msk-gather-x-on-none", setmask("xmm1", [0, 1, 2, 3], 4) + "\n" + gidx([0, 4, 0x4000, 8]) + "\nFAULT: vpgatherdd xmm0, [r15-16+xmm2], xmm1\nhlt", 0),
        ("msk-maskmovdqu-ro", "pcmpeqb xmm1, xmm1\nmov rdi, r15\nFAULT: maskmovdqu xmm0, xmm1\nhlt", 1),
        # Bytes masked off on the inaccessible page: maskmovdqu writes only selected bytes,
        # so it must neither fault there nor touch them (it was a 16-byte load, blend, store).
        ("msk-maskmovdqu-off-none", "pcmpeqb xmm1, xmm1\npsrldq xmm1, 8\nlea rdi, [r15-8]\nmaskmovdqu xmm0, xmm1\nFAULT: mov rcx, [r15]\nhlt", 0),
        ("msk-maskmovq-off-none", "pcmpeqb mm1, mm1\npsrlq mm1, 32\nlea rdi, [r15-4]\nmaskmovq mm0, mm1\nFAULT: mov rcx, [r15]\nhlt", 0),
    ]
    return C


CASES += _masked_cases()


# Round 5, after the undo-record fix (adopted from its review, reviewer C,
# review-r5-undo/notes/after_record_cases.py): a fault in the instruction right AFTER each
# instruction that saves an undo record, in the same block and in the next block (iretq).
# Before the fix the iretq cases failed (rsp and flags from the stale record), also on the
# write-protection path where no fault reaches the embedder.
def _after_record_cases():
    # iretq frame built in the program: rip=label 1, cs, rflags 0x247 (CF PF ZF IF), rsp, ss.
    IRET_FRAME = ("mov rcx, rsp\nsub rcx, 0x40\nmov eax, ss\npush rax\npush rcx\npush 0x247\nmov eax, cs\npush rax\n"
                  "lea rax, [rip+1f]\npush rax\n")

    C = []
    for f, prot, tag in (("mov rax, [r15]", 0, "load-none"), ("mov qword ptr [r15], rax", 1, "store-ro")):
        # enter with nesting: same block (falls through)
        C.append(("u-enter1-then-%s" % tag, "lea rbp, [rdi+0x200]\nenter 16, 1\nFAULT: %s\nhlt" % f, prot))
        C.append(("u-enter3-then-%s" % tag, "lea rbp, [rdi+0x200]\nenter 32, 3\nFAULT: %s\nhlt" % f, prot))
        C.append(("u-enter16-2-then-%s" % tag, "lea rbp, [rdi+0x200]\ndata16 enter 16, 2\nFAULT: %s\nhlt" % f, prot))
        # enter, then a jump: next block without multiblock, an internal branch with it
        C.append(("u-enter2-jmp-%s" % tag, "lea rbp, [rdi+0x200]\nenter 16, 2\njmp 1f\nint3\n1: FAULT: %s\nhlt" % f, prot))
        # enter, then a conditional jump: both arms
        C.append(("u-enter2-jcc-taken-%s" % tag, "lea rbp, [rdi+0x200]\nenter 16, 2\nxor eax, eax\njz 1f\nint3\n1: FAULT: %s\nhlt" % f, prot))
        C.append(("u-enter2-jcc-not-%s" % tag, "lea rbp, [rdi+0x200]\nenter 16, 2\nxor eax, eax\njnz 1f\nFAULT: %s\n1: hlt" % f, prot))
        # enter in a loop with a back-edge, the fault after the loop
        C.append(("u-enter-loop-%s" % tag, "mov ecx, 3\n2: lea rbp, [rdi+0x200]\nenter 16, 1\nleave\ndec ecx\njnz 2b\nFAULT: %s\nhlt" % f, prot))
        # iretq: always ends its block; the fault is in the next block
        C.append(("u-iretq-then-%s" % tag, IRET_FRAME + "iretq\n1: FAULT: %s\nhlt" % f, prot))
        C.append(("u-iretq-twice-then-%s" % tag, IRET_FRAME + "iretq\n1: lea rbx, [rip+2f]\nmov rcx, rsp\nmov eax, ss\npush rax\npush rcx\npush 0x202\nmov eax, cs\npush rax\npush rbx\niretq\n2: FAULT: %s\nhlt" % f, prot))
        # flag-keeping read-modify-writes on memory (record: flags): same block
        C.append(("u-rolcl-then-%s" % tag, "mov ecx, 5\nstc\nrol qword ptr [rdi], cl\nFAULT: %s\nhlt" % f, prot))
        C.append(("u-shlcl-then-%s" % tag, "mov ecx, 5\nmov qword ptr [rdi], 3\nshl qword ptr [rdi], cl\nFAULT: %s\nhlt" % f, prot))
        C.append(("u-shlcl0-then-%s" % tag, "xor ecx, ecx\nstc\nshl qword ptr [rdi], cl\nFAULT: %s\nhlt" % f, prot))
        C.append(("u-sarcl-then-%s" % tag, "mov ecx, 2\nmov qword ptr [rdi], -8\nsar qword ptr [rdi], cl\nFAULT: %s\nhlt" % f, prot))
        C.append(("u-shld-then-%s" % tag, "mov ecx, 4\nmov rax, -1\nshld qword ptr [rdi], rax, cl\nFAULT: %s\nhlt" % f, prot))
        C.append(("u-rcr1-then-%s" % tag, "stc\nrcr qword ptr [rdi], 1\nFAULT: %s\nhlt" % f, prot))
        # pop to an rsp-based address (record: rsp): same block
        C.append(("u-poprsp-then-%s" % tag, "push 1\npush 2\npop qword ptr [rsp+8]\nFAULT: %s\nhlt" % f, prot))
        # several record-setters in a row, then the fault
        C.append(("u-mixed-then-%s" % tag, "mov ecx, 3\nlea rbp, [rdi+0x200]\nenter 16, 2\nrol qword ptr [rdi], cl\npush 5\npop qword ptr [rsp+8]\nFAULT: %s\nhlt" % f, prot))
        # record-setter as the last instruction before an unconditional jump back into a block
        C.append(("u-rol-jmp-%s" % tag, "mov ecx, 1\nrol qword ptr [rdi], cl\njmp 1f\n1: FAULT: %s\nhlt" % f, prot))
    return C


CASES += _after_record_cases()

# Control transfers to an address with no code (round 2 review, item 1): the fetch fault
# at the target, with the state the transfer leaves (x86: rip the target, a call's return
# address pushed). The reference ends where the transfer would land. No resume: the
# target cannot be made into code. Address 0, the test page while inaccessible (prot 0)
# and while only readable (prot 1, not executable).
XFER_CASES = []
for target, setup, prot in (("zero", "xor eax, eax", 0), ("none", "lea rax, [r15]", 0), ("noexec", "lea rax, [r15]", 1)):
    XFER_CASES += [
        ("xfer-jmp-" + target, setup + "\nFAULT: jmp rax\nhlt", prot, False, setup + "\nFAULT:\nhlt"),
        # call rax (2 bytes) after 3 one-byte nops ends where call rel32 (5 bytes) does, so
        # both push the same return address.
        ("xfer-call-" + target, setup + "\nnop\nnop\nnop\nFAULT: call rax\nhlt", prot, False, setup + "\nFAULT:\ncall 1f\n1: hlt"),
        ("xfer-ret-" + target, setup + "\npush rax\nFAULT: ret\nhlt", prot, False, setup + "\npush rax\nFAULT:\nlea rsp, [rsp+8]\nhlt"),
        ("xfer-jmpmem-" + target, setup + "\nmov [rdi], rax\nFAULT: jmp qword ptr [rdi]\nhlt", prot, False,
         setup + "\nmov [rdi], rax\nFAULT:\nhlt"),
        ("xfer-callpopret-" + target, setup + "\ncall 1f\n1: pop rcx\npush rax\nFAULT: ret\nhlt", prot, False,
         setup + "\ncall 1f\n1: pop rcx\npush rax\nFAULT:\nlea rsp, [rsp+8]\nhlt"),
    ]

MODES = [(0, 0), (1, 0), (0, 1), (1, 1)]
# The guest-fault comparisons run with each way of translating: SMCCHECKS full (the
# default; its per-instruction check also splits blocks, which can hide a missing flush)
# and none (no check, the code mtrack produces).
FAULT_SMC = ["full", "none"]

# Differences known not to be fixed, as (case, check). See docs/macOS-embedding-interface.md,
# "Guest memory faults", for what each is.
KNOWN_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "Source", "Embedding", "tests", "fault_diff_known.txt")

SKIP = {"reason", "trap", "ia", "faddr", "access", "err", "sig", "code", "rip"}


def assemble(src, d, tag="t"):
    # Into the caller's temporary directory, which it removes (also on failure).
    s, o = os.path.join(d, tag + ".s"), os.path.join(d, tag + ".o")
    with open(s, "w") as f:
        f.write(".intel_syntax noprefix\n.text\n" + src + "\n")
    subprocess.check_call(["clang", "-target", "x86_64-linux-gnu", "-c", s, "-o", o])
    b = open(o, "rb").read()
    shoff = struct.unpack_from("<Q", b, 0x28)[0]
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", b, 0x3A)
    secs = [struct.unpack_from("<IIQQQQIIQQ", b, shoff + i * shentsize) for i in range(shnum)]
    strtab = secs[shstrndx]
    for sec in secs:
        if b[strtab[4] + sec[0]:].split(b"\0")[0] == b".text":
            path = os.path.join(d, tag + ".bin")
            with open(path, "wb") as f:
                f.write(b[sec[4]:sec[4] + sec[5]])
            return path
    raise RuntimeError("no .text")


# Round 3 (task A, from the independent review): vector stores that fault on the
# inaccessible or read-only test page (aligned, misaligned, crossing into it, 8/4/32-byte
# forms), and stores that do not fault but whose VECTORTSOPREFETCH target lies on that page
# (immediate offset, register index, large displacement, 32-byte, x87). They matter only with
# --option VECTORTSOENABLED=1 --option VECTORTSOPREFETCH=...; a prefetch that faulted (or was
# a real load) would make them differ. A build whose prefetch is an ldr fails them.
CASES += [
    ("pft-vstore-a-ro", "FAULT: movdqa [r15], xmm1\nhlt", 1),
    ("pft-vstore-a-none", "FAULT: movdqa [r15], xmm1\nhlt", 0),
    ("pft-vstore-mis-ro", "FAULT: movdqu [r15+7], xmm1\nhlt", 1),
    ("pft-vstore-cross-none", "FAULT: movups [r14], xmm1\nhlt", 0),
    ("pft-vstore-cross1-ro", "FAULT: movdqu [r15-1], xmm1\nhlt", 1),
    ("pft-vstore-cross15-none", "FAULT: movdqu [r15-15], xmm1\nhlt", 0),
    ("pft-movq-store-ro", "FAULT: movq [r15], xmm1\nhlt", 1),
    ("pft-movss-cross-ro", "FAULT: movss [r15-2], xmm1\nhlt", 1),
    ("pft-ystore-cross-none", "FAULT: vmovdqu [r15-16], ymm1\nhlt", 0),
    ("pft-before-none", "movdqa [r15-16], xmm1\nmovups [r15-200], xmm2\nFAULT: mov rax, [r15]\nhlt", 0),
    ("pft-before-ro", "movdqa [r15-16], xmm1\nmovups [r15-8+0-8], xmm2\nFAULT: mov [r15], rax\nhlt", 1),
    ("pft-regidx-none", "mov rax, -16\nmovdqu [r15+rax], xmm1\nmov rcx, -2\nmovdqu [r15+rcx*8], xmm2\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("pft-ymm-before-none", "vmovdqu [r15-32], ymm1\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("pft-bigdisp-none", "lea rax, [r15-0x3000]\nmovdqu [rax+0x2ff0], xmm1\nFAULT: mov rbx, [r15]\nhlt", 0),
    ("pft-x87-before-none", "fldpi\nfstp qword ptr [r15-8]\nFAULT: mov rbx, [r15]\nhlt", 0),
]


# Round 5 (1a): faults inside a back-patch stub. With ordering on, a misaligned ordered
# access is run from a stub once its first execution has faulted for alignment (core
# ArchHelpers/Arm64.cpp). Each case runs the same instruction twice in a loop: first on
# accessible memory, misaligned across 16 bytes (the alignment fault makes the stub),
# then across into the test page, so the guest fault is taken on the stub's access and
# must be reported, and resumed, as at the guest instruction. The reference stops at the
# second execution (jrcxz leaves the flags alone, so the preludes still apply).
def _stub_cases():
    cases = []
    forms = [
        # (name, instruction, register set per iteration, first, second, protection)
        ("ld64", "mov rax, [rdx]", "rdx", "r15-0x1000+12", "r15-4", 0),
        ("ld32", "mov eax, [rdx]", "rdx", "r15-0x1000+14", "r15-2", 0),
        ("ld16", "mov ax, [rdx]", "rdx", "r15-0x1000+15", "r15-1", 0),
        ("ldsx32", "movsxd rax, dword ptr [rdx]", "rdx", "r15-0x1000+14", "r15-2", 0),
        ("ldsx16", "movsx rax, word ptr [rdx]", "rdx", "r15-0x1000+15", "r15-1", 0),
        ("ldzx16", "movzx eax, word ptr [rdx]", "rdx", "r15-0x1000+15", "r15-1", 0),
        ("st64", "mov [rdx], rax", "rdx", "r15-0x1000+12", "r15-4", 1),
        ("st32", "mov [rdx], eax", "rdx", "r15-0x1000+14", "r15-2", 1),
        ("st16", "mov [rdx], ax", "rdx", "r15-0x1000+15", "r15-1", 1),
        ("st64-none", "mov [rdx], rax", "rdx", "r15-0x1000+12", "r15-4", 0),
        ("st64-imm", "mov qword ptr [rdx], -2", "rdx", "r15-0x1000+12", "r15-4", 1),
        ("rmw-add", "add [rdx], rax", "rdx", "r15-0x1000+12", "r15-4", 1),
        ("push", "push rax", "rsp", "r15-0x1000+20", "r15+4", 1),
        ("pop", "pop rax", "rsp", "r15-0x1000+12", "r15-4", 0),
        ("vld64", "movq xmm0, qword ptr [rdx]", "rdx", "r15-0x1000+12", "r15-4", 0),
        ("vst64", "movq qword ptr [rdx], xmm1", "rdx", "r15-0x1000+12", "r15-4", 1),
        ("vld32", "movd xmm0, dword ptr [rdx]", "rdx", "r15-0x1000+14", "r15-2", 0),
        ("vst32", "movd dword ptr [rdx], xmm1", "rdx", "r15-0x1000+14", "r15-2", 1),
    ]
    for name, ins, reg, first, second, prot in forms:
        # add r8, 1 first in the loop: the access is not the first instruction of its
        # block, so a fault reported at the block's start would be resumed with r8 one
        # higher.
        head = "lea %s, [%s]\nmov ecx, 1\n1:\nadd r8, 1\n" % (reg, first)
        tail = "\nlea %s, [%s]\nsub ecx, 1\njnc 1b\n" % (reg, second)
        fault = head + "FAULT: " + ins + tail + "hlt"
        ref = head + "FAULT:\njrcxz 2f\n" + ins + tail + "2: hlt"
        cases.append(("stub-" + name, fault, prot, True, ref))
    return cases


CASES += _stub_cases()


# Round 5 (1a), from the first review: more faults inside a stub, and rep string elements
# through a stub (they need MEMCPYSETTSOENABLED=1 to be ordered: element 1 crosses 16 bytes
# and takes the alignment fault, element 3 crosses into the page). A copy whose source and
# destination are both misaligned runs through the fused copy stub, whose store is mapped to
# the store's site (the dst cases) and whose load to the load's (the src cases).
def _review_stub_cases():
    cases = []
    forms = [
        ("call", "call 3f\n3:", "rsp", "r15-0x1000+20", "r15+4", 1),
        ("lockxadd", "lock xadd qword ptr [rdx], rax", "rdx", "r15-0x1000+12", "r15-4", 1),
        ("lockcmpxchg", "lock cmpxchg qword ptr [rdx], rbx", "rdx", "r15-0x1000+12", "r15-4", 1),
        ("lockadd-none", "lock add qword ptr [rdx], 1", "rdx", "r15-0x1000+12", "r15-4", 0),
        ("xchg", "xchg [rdx], rax", "rdx", "r15-0x1000+12", "r15-4", 1),
        ("st16-imm", "mov word ptr [rdx], 0x1234", "rdx", "r15-0x1000+15", "r15-1", 1),
        ("ld32-none-zx", "mov eax, dword ptr [rdx]", "rdx", "r15-0x1000+13", "r15-3", 0),
        ("vst64-none", "movq qword ptr [rdx], xmm1", "rdx", "r15-0x1000+12", "r15-4", 0),
        ("st32-cross1", "mov [rdx], eax", "rdx", "r15-0x1000+13", "r15-1", 1),
    ]
    for name, ins, reg, first, second, prot in forms:
        head = "lea %s, [%s]\nmov ecx, 1\n1:\nadd r8, 1\n" % (reg, first)
        tail = "\nlea %s, [%s]\nsub ecx, 1\njnc 1b\n" % (reg, second)
        pad = "xchg ax, ax\n" if name == "call" else ""  # same layout as the reference's jrcxz (the pushed address)
        cases.append(("rvw1a-stub-" + name, head + pad + "FAULT: " + ins + tail + "hlt", prot, True, head + "FAULT:\njrcxz 2f\n" + ins + tail + "2: hlt"))
    cases.append(rep_case("rvw1a-rep-stosq-stub", "mov rax, -1\nlea rdi, [r15-20]", "rep stosq", 2, 3))
    cases.append(rep_case("rvw1a-rep-stosd-stub", "mov rax, -1\nlea rdi, [r15-18]", "rep stosd", 4, 5))
    cases.append(rep_case("rvw1a-rep-movsq-dst-stub", "lea rdi, [r15-20]\nlea rsi, [rdi-0x2000]", "rep movsq", 2, 3))
    cases.append(rep_case("rvw1a-rep-movsq-src-stub", "lea rsi, [r15-20]\nlea rdi, [rsi-0x2000]", "rep movsq", 2, 3, 0))
    cases.append(rep_case("rvw1a-rep-movsw-src-stub", "lea rsi, [r15-17]\nlea rdi, [rsi-0x2000]", "rep movsw", 8, 9, 0))
    # Only the destination misaligned (a plain store stub, no fused stub), and only the source.
    cases.append(rep_case("stub-rep-movsq-dstonly", "lea rdi, [r15-20]\nlea rsi, [rdi-0x2004]", "rep movsq", 2, 3))
    cases.append(rep_case("stub-rep-movsd-both", "lea rdi, [r15-18]\nlea rsi, [rdi-0x2000]", "rep movsd", 4, 5))
    return cases


CASES += _review_stub_cases()


# Reviewer B (round 5, 1a, second review): the fused stub between TWO guest instructions
# (a load into a register, then a store of it), its store faulting; and fused rep copies
# backward and into a PROT_NONE page.
def _review_b_cases():
    cases = []
    forms = [
        ("pair64-st-ro", "mov rax, [rsi]\n", "mov [rdx], rax", "r15-0x1000+12", "r15-4", 1, "r15-0x1800+12"),
        ("pair64-st-none", "mov rax, [rsi]\n", "mov [rdx], rax", "r15-0x1000+12", "r15-4", 0, "r15-0x1800+12"),
        ("pair32-st-ro", "mov eax, [rsi]\n", "mov [rdx], eax", "r15-0x1000+14", "r15-2", 1, "r15-0x1800+14"),
        ("pairdisp-st-ro", "mov rbx, [rsi+8]\n", "mov [rdx+16], rbx", "r15-0x1000+12-16", "r15-4-16", 1, "r15-0x1800+12-8"),
        # the load overwrites its own base: a fault reported at the load (and resumed there)
        # would load again from the loaded value
        ("pairself-st-ro", "mov rax, rsi\nmov rax, [rax]\n", "mov [rdx], rax", "r15-0x1000+12", "r15-4", 1, "r15-0x1800+12"),
        ("pairself-st-none", "mov rax, rsi\nmov rax, [rax]\n", "mov [rdx], rax", "r15-0x1000+12", "r15-4", 0, "r15-0x1800+12"),
    ]
    for name, pre, ins, first, second, prot, src in forms:
        head = "lea rsi, [%s]\nlea rdx, [%s]\nmov ecx, 1\n1:\nadd r8, 1\n" % (src, first)
        tail = "\nlea rdx, [%s]\nsub ecx, 1\njnc 1b\n" % second
        cases.append(("rvw1b-" + name, head + pre + "FAULT: " + ins + tail + "hlt", prot, True, head + pre + "FAULT:\njrcxz 2f\n" + ins + tail + "2: hlt"))
    cases.append(rep_case("rvw1b-rep-movsq-fused-dst-none", "lea rdi, [r15-20]\nlea rsi, [rdi-0x2000]", "rep movsq", 2, 3, 0))
    cases.append(rep_case("rvw1b-rep-movsq-back-fused-dst", "std\nlea rdi, [r15+0x4000+12]\nlea rsi, [rdi+0x2000]", "rep movsq", 2, 3))
    cases.append(rep_case("rvw1b-rep-movsd-back-fused-dst", "std\nlea rdi, [r15+0x4000+14]\nlea rsi, [rdi+0x2000]", "rep movsd", 4, 5))
    cases.append(rep_case("rvw1b-rep-movsq-back-fused-src-none", "std\nlea rsi, [r15+0x4000+12]\nlea rdi, [rsi+0x2000]", "rep movsq", 2, 3, 0))
    return cases


CASES += _review_b_cases()

def run(tool, path, mb, tso, prot, resume=False, env=None):
    e = dict(os.environ)
    e.update(env or {})
    args = ["perl", "-e", "alarm 30; exec @ARGV", tool, path, str(mb), str(tso), str(prot)] + (["resume"] if resume else [])
    p = subprocess.run(args, capture_output=True, text=True, env=e)
    out = {}
    for line in p.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k] = v
    if p.returncode:
        out["_rc"] = str(p.returncode)
    return out


def diff(a, b, pa, pb):
    keys = set(k[2:] for k in a if k.startswith(pa + ".")) | set(k[2:] for k in b if k.startswith(pb + "."))
    return ["%s: got %s want %s" % (k, a.get(pa + "." + k), b.get(pb + "." + k)) for k in sorted(keys) if k not in SKIP and
            a.get(pa + "." + k) != b.get(pb + "." + k)]


# Flags set to non-default values immediately before the faulting instruction, in each
# polarity (r13 is not used by the cases): every case also runs with each of these
# inserted before its marked line (and before the same instruction in a case's own
# reference). fA: CF PF AF SF OF set, ZF clear; fB: ZF PF set, the rest clear; fC: all clear.
PRELUDES = {
    "fA": "mov r13d, 0x7fffffff\nadd r13d, 1\nstc",
    "fB": "xor r13d, r13d",
    "fC": "mov r13d, 1\nadd r13d, 0",
}


def with_prelude(case, tag):
    name, src, prot = case[0], case[1], case[2]
    clean = case[3] if len(case) > 3 else True
    ref = case[4] if len(case) > 4 else None
    prelude = PRELUDES[tag]
    lines = src.splitlines()
    marked = next(i for i, l in enumerate(lines) if "FAULT:" in l)
    instruction = lines[marked].split("FAULT:", 1)[1].strip()
    lines[marked:marked] = prelude.splitlines()
    if ref:
        rlines = ref.splitlines()
        # A line "FAULT:" alone marks where the case's own reference stands for the marked
        # instruction (a transfer whose target faults has no instruction to keep there).
        at = next(i for i, l in enumerate(rlines) if l.strip() in (instruction, "FAULT:"))
        rlines[at:at] = prelude.splitlines()
        ref = "\n".join(rlines)
    return (name + "~" + tag, "\n".join(lines), prot, clean, ref)


def check_case(tool, name, src, prot, clean=True, ref_src=None):
    with tempfile.TemporaryDirectory(prefix="fexmac-fault-diff-") as d:
        return check_case_in(tool, name, src, prot, clean, ref_src, d)


def check_case_in(tool, name, src, prot, clean, ref_src, d):
    fault = assemble(src.replace("FAULT:", ""), d, "fault")
    # The reference replaces the marked instruction (and nothing else on its line, such
    # as a label) by hlt, unless the case gives its own.
    if ref_src:
        ref_src = "\n".join(l for l in ref_src.splitlines() if l.strip() != "FAULT:")
    ref = assemble(ref_src, d, "ref") if ref_src else assemble("\n".join((l.split("FAULT:")[0] + "hlt" if "FAULT:" in l else l)
                                                                       for l in src.splitlines()), d, "ref")
    found = {}
    for mb, tso, smc in [(mb, tso, smc) for mb, tso in MODES for smc in FAULT_SMC + ["smc-path"]]:
        tag = "mb=%d tso=%d smc=%s" % (mb, tso, smc)
        if smc == "smc-path":
            if not clean:
                continue
            w = run(tool, fault, mb, tso, 7, False, {"SMC": "mtrack", "WARM": "1"})
            g = run(tool, fault, mb, tso, 7, False, {"SMC": "full", "WARM": "1"})
            if "_rc" in w or "_rc" in g:
                found.setdefault("smc", []).append(tag + ": died")
            else:
                lines = diff(w, g, "a", "a")
                if lines:
                    found.setdefault("smc", []).append(tag + " (%s code writes): " % w.get("codewrites") + "; ".join(lines))
            continue
        nohash = {"NOHASHPAGE": "1", "SMC": smc}
        f = run(tool, fault, mb, tso, prot, clean, nohash)
        r = run(tool, ref, mb, tso, 3, False, nohash)
        c = run(tool, fault, mb, tso, 3, False, {"SMC": smc}) if clean else {}
        for what, out in (("fault run", f), ("reference run", r), ("clean run", c)):
            if "_rc" in out:
                found.setdefault("died", []).append(tag + " " + what)
        if "_rc" in f or "_rc" in r or "_rc" in c:
            continue
        # A case named *-gp* must stop with #GP (trap 13) instead of a page fault.
        if f.get("a.reason") != "3" or f.get("a.trap") != ("13" if "-gp" in name else "14"):
            found.setdefault("no-fault", []).append(tag + " reason " + str(f.get("a.reason")))
        checks = [("at-fault", diff(f, r, "a", "a"))]
        if name.startswith("rep-") and f.get("a.reason") == "3":
            # x86 reports the first inaccessible byte of the element at rdi (store) or at
            # rsi plus the segment base (load), with the registers as at the fault (the
            # reference run's).
            def offset(value):
                value = value or "0"
                return int(value.replace("B+", "").replace("+", ""), 16) if "B" in value or value.startswith("+") else None
            write = f.get("a.access") == "2"
            element = offset(r.get("a.gpr7" if write else "a.gpr6"))
            got = offset(f.get("a.faddr"))
            if element is not None and got is not None and not write:
                base = r.get("a.fsbase" if ":[rsi]" in src and "fs:" in src else "a.gsbase" if "gs:" in src else None)
                element += offset(base) if base and base.startswith("B+") else 0
            if element is not None and got is not None and got != max(element, got & ~0xFFF):
                checks.append(("fault-address", ["faddr: got +%x, element at +%x" % (got, element)]))
        if clean:
            checks.append(("resume", diff(f, c, "b", "a")))
            # The embedder's guest-signal round trip: the state read at the stop written
            # back unchanged before running again.
            t = run(tool, fault, mb, tso, prot, True, dict(nohash, ROUNDTRIP="1"))
            checks.append(("roundtrip", ["died"] if "_rc" in t else diff(t, c, "b", "a")))
        for check, lines in checks:
            if lines:
                found.setdefault(check, []).append(tag + ": " + "; ".join(lines))
    return name, found


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tool", required=True)
    parser.add_argument("--filter", default="")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--option", action="append", default=[], metavar="NAME=VALUE",
                        help="a further fexmac option for every run (repeatable), e.g. MEMCPYSETTSOENABLED=1")
    args = parser.parse_args()
    for o in args.option:
        if "=" not in o or "," in o:
            parser.error("--option takes NAME=VALUE (no commas): " + o)
    if args.option:
        os.environ["FAULTDIFF_OPTIONS"] = ",".join(args.option)
        print("options for every run: " + ",".join(args.option))
    known = set()
    if os.path.exists(KNOWN_FILE):
        for line in open(KNOWN_FILE):
            words = line.split("#", 1)[0].split()
            if len(words) >= 2:
                known.add((words[0], words[1]))
    base = CASES + REP_CASES + RMW_CASES + XFER_CASES
    cases = [c for c in base + [with_prelude(c, t) for c in base for t in PRELUDES] if args.filter in c[0]]
    failures = 0
    seen = set()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for name, found in pool.map(lambda c: check_case(args.tool, *c), cases):
            for check, lines in sorted(found.items()):
                seen.add((name, check))
                expected = (name, check) in known or (name.split("~")[0], check) in known
                print("%s %s %s" % ("known     " if expected else "UNEXPECTED", name, check))
                if args.verbose or not expected:
                    for line in lines:
                        print("    " + line)
                failures += not expected
    names = set(c[0] for c in cases)
    seen |= set((n.split("~")[0], c) for n, c in seen)
    for name, check in sorted(known):
        if name in names and (name, check) not in seen:
            print("FIXED (remove from %s): %s %s" % (os.path.basename(KNOWN_FILE), name, check))
            failures += 1
    print("%d cases x %d modes x %d ways; %d known differences; %d failures" % (len(cases), len(MODES), len(FAULT_SMC) + 2,
                                                                             len(seen & known), failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
