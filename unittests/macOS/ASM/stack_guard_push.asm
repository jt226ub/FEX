%ifdef CONFIG
{
  "RegData": {
    "RAX": "0"
  }
}
%endif

; SPDX-License-Identifier: MIT
; Round 4, task A1: a push across the bottom of the mapped area (rsp misaligned:
; the lower 4 bytes are on the unmapped page below).
; Nothing is mapped there, so the run must stop with a guest page fault at the instruction
; (recorded in unittests/ASM/Known_Failures_macOS); with memory ordering on the access is
; an acquire load or release store, and a misaligned one is back-patched first.
mov rsp, 0xe0000004
mov eax, 0
push rax
hlt
