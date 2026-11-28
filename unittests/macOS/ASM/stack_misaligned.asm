%ifdef CONFIG
{
  "RegData": {
    "R8": "0xcd55de66ef77f800",
    "R9": "0x89119a22ab33bc40",
    "R10": "0xcd55de66ef77f800",
    "R11": "0x89119a22ab33bc40",
    "R12": "0x4444444444444440",
    "RBP": "0x0",
    "RSP": "0xe0008008"
  }
}
%endif

; SPDX-License-Identifier: MIT
; Round 4, task A1: push, pop, call, ret, enter and leave with rsp misaligned (legal x86).
; With memory ordering on (mode jit_500_tso) they are release stores and acquire loads,
; and an access across 16 bytes takes the alignment fault and is back-patched; the whole
; sequence runs twice, so the second pass runs the patched code. Bases: across 16 bytes
; (by 4 and by 3), across a 4K guest page, across the 16K host page, misaligned by 4 but
; not across 16 bytes, and aligned. Every value goes through the stack and is checked.
%macro STACKTEST 1
  mov rsp, %1
  mov rax, 0x1122334455667788
  push rax
  mov rcx, 0x99aabbccddeeff00
  push rcx
  call %%f
  jmp %%after
%%f:
  enter 16, 0
  mov rdx, [rbp + 16]
  add r10, rdx
  mov rsi, [rbp + 24]
  add r11, rsi
  mov rdi, rdx
  xor rdi, rsi
  mov [rbp - 8], rdi
  mov rdi, [rsp + 8]
  add r12, rdi
  leave
  ret
%%after:
  pop rdx
  pop rsi
  add r8, rdx
  add r9, rsi
%endmacro

  mov rbp, 0
  mov r13, 2
.again:
  xor r8, r8
  xor r9, r9
  xor r10, r10
  xor r11, r11
  xor r12, r12
  STACKTEST 0xe0002014
  STACKTEST 0xe0002013
  STACKTEST 0xe0001004
  STACKTEST 0xe0001001
  STACKTEST 0xe0004004
  STACKTEST 0xe0004003
  STACKTEST 0xe000800c
  STACKTEST 0xe0008008
  dec r13
  jnz .again
  hlt
