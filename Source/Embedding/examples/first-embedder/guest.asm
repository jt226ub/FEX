; SPDX-License-Identifier: MIT
; Hand-written guest for the first-embedder check. Position independent; IMPORTS given by -D.
bits 64
default rel
section .text
entry:                      ; rdi = thread id, rsi = read-only page to write
  push rbx
  push r12
  push r13
  push r14
  sub rsp, 8
  mov r12, rdi
  mov r13, rsi
  xor r14, r14
  mov ebx, 1000
.loop:
  mov rax, DATA
  lock inc qword [rax]
  mov rdi, r12
  mov rax, IMPORTS+0
  call rax                  ; host_get(id)
  add r14, rax
  dec ebx
  jnz .loop
  movsd xmm0, [two]
  movsd xmm1, [three]
  mov rax, IMPORTS+16
  call rax                  ; host_mul(2.0, 3.0) -> 6.0
  cvttsd2si rax, xmm0
  add r14, rax
  lea rdi, [square]
  mov rsi, 7
  mov rax, IMPORTS+48
  call rax                  ; host_callback(square, 7) -> 49 + 1
  add r14, rax
  lea rdi, [msg]
  mov rax, IMPORTS+32
  call rax                  ; host_log(msg)
  mov dword [r13], 0x1234   ; faults: the page is read-only until the host fixes it
  mov eax, [r13]
  add r14, rax
  mov eax, 1
  cpuid
  shr ebx, 16
  and ebx, 0xff
  mov rdx, rbx              ; logical CPU count from CPUID leaf 1
  mov rax, r14
  add rsp, 8
  pop r14
  pop r13
  pop r12
  pop rbx
  ret
square:
  mov rax, rdi
  imul rax, rdi
  ret
align 8
two: dq 2.0
three: dq 3.0
msg: db "hello from the guest", 0
