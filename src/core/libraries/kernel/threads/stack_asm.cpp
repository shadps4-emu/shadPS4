// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(__x86_64__)
asm(".att_syntax prefix");
#endif

#if defined(__x86_64__)

asm(R"(
.global _getStackPointer
_getStackPointer:
  movq %rsp, %rax
  ret

.global _runOnAnotherStack
_runOnAnotherStack:
  pushq %r12
  pushq %r13
)");

#ifdef _WIN32

asm(R"(
  pushq %r14
  pushq %r15

  # save stack check registers
  movq %gs:0x08, %r14 # teb->NtTib.StackBase
  movq %gs:0x10, %r15 # teb->NtTib.StackLimit

  # Set the active stack bounds for Windows stack checks and unwinding.
  movq %r8, %gs:0x08 # teb->NtTib.StackBase
  movq %rcx, %gs:0x10 # teb->NtTib.StackLimit
)");

#endif

asm(R"(
  movq %rsp, %r12
  movq %rbp, %r13
  movq %rdx, %rsp

  # setup initial stack frame
  pushq $0
  pushq $0
  movq %rsp, %rbp
  subq $32, %rsp

  callq *%rsi
  movq %r13, %rbp
  movq %r12, %rsp
)");

#ifdef _WIN32

asm(R"(
  # restore stack check registers
  movq %r14, %gs:0x08 # teb->NtTib.StackBase
  movq %r15, %gs:0x10 # teb->NtTib.StackLimit
  popq %r15
  popq %r14
)");

#endif

asm(R"(
  popq %r13
  popq %r12
  ret
)");

#elif defined(__arm64__) || defined(__aarch64__)

asm(R"(
.global _getStackPointer
_getStackPointer:
  mov x0, sp
  ret

.global _runOnAnotherStack
_runOnAnotherStack:
  // Save frame pointer (x29), link register (x30), and callee-saved registers x19, x20
  stp x29, x30, [sp, #-32]!
  mov x29, sp
  stp x19, x20, [sp, #16]

  // Save the current stack pointer into x19 (callee-saved)
  mov x19, sp
  // Save the current frame pointer into x20 (callee-saved)
  mov x20, x29

  // Align the target stack pointer (x2) to 16 bytes (ARM64 constraint)
  and x2, x2, #-16

  // Switch stack pointer to the new stack (x2)
  mov sp, x2
  // Switch frame pointer to the new stack (x2)
  mov x29, x2

  // Call the function (target address is in x1)
  // Note: the argument is already in x0!
  blr x1

  // Restore the old stack pointer and frame pointer
  mov sp, x19
  mov x29, x20

  // Restore saved registers and return
  ldp x19, x20, [sp, #16]
  ldp x29, x30, [sp], #32
  ret

)");

#endif
