%ifdef CONFIG
{
  "RegData": {
    "RAX": "0"
  }
}
%endif

; SPDX-License-Identifier: MIT
; Round 4, task A1: a pop across the top of the mapped area (rsp misaligned: the
; upper 4 bytes are on the unmapped page above).
; Nothing is mapped there, so the run must stop with a guest page fault at the instruction
; (recorded in unittests/ASM/Known_Failures_macOS); with memory ordering on the access is
; an acquire load or release store, and a misaligned one is back-patched first.
mov rsp, 0xe0027ffc
mov eax, 0
pop rax
hlt
