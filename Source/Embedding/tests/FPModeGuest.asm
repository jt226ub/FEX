; SPDX-License-Identifier: MIT
; Guest code of FPModeTest.c (the bytes there are this file assembled with
; `nasm -f bin FPModeGuest.asm`). Not part of the build.
BITS 64
DEFAULT REL
%macro COMPUTE 5
  movss %5, [denorm]
  mulss %5, [four]
  movss %1, [one]
  divss %1, [three]
  movss %2, [mone]
  divss %2, [three]
  movss %3, [minnorm]
  mulss %3, [half]
  movss %4, [denorm]
  addss %4, [zero]
%endmacro
; 0x000: compute, syscall, compute, hlt
plain:
  COMPUTE xmm2, xmm3, xmm4, xmm5, xmm10
  syscall
  COMPUTE xmm6, xmm7, xmm8, xmm9, xmm11
  hlt
times 0x100-($-$$) db 0xcc
; 0x100: ldmxcsr [rbx], then as plain
ldm:
  ldmxcsr [rbx]
  COMPUTE xmm2, xmm3, xmm4, xmm5, xmm10
  syscall
  COMPUTE xmm6, xmm7, xmm8, xmm9, xmm11
  hlt
times 0x200-($-$$) db 0xcc
; 0x200: ldmxcsr [rbx]; loop rcx times computing; then compute into 6..9, hlt
looper:
  ldmxcsr [rbx]
.l:
  COMPUTE xmm2, xmm3, xmm4, xmm5, xmm10
  dec rcx
  jnz .l
  COMPUTE xmm6, xmm7, xmm8, xmm9, xmm11
  hlt
times 0x300-($-$$) db 0xcc
; 0x300: ldmxcsr [rbx]; load [rsi] (faults when rsi is bad); compute; hlt
faulter:
  ldmxcsr [rbx]
  mov eax, [rsi]
  COMPUTE xmm2, xmm3, xmm4, xmm5, xmm10
  hlt
times 0x400-($-$$) db 0xcc
; 0x400: fldcw [rbx+4]; x87 1/3 stored to [rbx+16]; syscall; again to [rbx+24]; hlt
x87:
  fldcw [rbx+4]
  fld1
  fdiv qword [three_d]
  fstp qword [rbx+16]
  syscall
  fld1
  fdiv qword [three_d]
  fstp qword [rbx+24]
  hlt
times 0x500-($-$$) db 0xcc
; 0x500: ldmxcsr [rbx]; syscall in a loop rcx times (round-trip benchmark); hlt
sysloop:
  ldmxcsr [rbx]
.s:
  syscall
  dec r12
  jnz .s
  COMPUTE xmm6, xmm7, xmm8, xmm9, xmm11
  hlt
times 0x600-($-$$) db 0xcc
; 0x600: ldmxcsr [rbx]; an instruction the translator does not handle
unsupported:
  ldmxcsr [rbx]
  jmp rdx           ; rdx = unsupported_target: a separate block the core logs about
unsupported_target:
  db 0x06           ; push es: invalid in 64-bit mode
  hlt
times 0x700-($-$$) db 0xcc
one: dd 0x3f800000
three: dd 0x40400000
mone: dd 0xbf800000
minnorm: dd 0x00800000
half: dd 0x3f000000
denorm: dd 0x00400000
zero: dd 0
four: dd 0x40800000
align 8
three_d: dq 0x4008000000000000
