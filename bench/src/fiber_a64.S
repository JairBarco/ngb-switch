/* Minimal AArch64 user-mode context switch for the K8 fiber probe (our own code).
 * SPDX-License-Identifier: GPL-3.0-or-later
 * void fiber_switch(Fiber *from, Fiber *to): saves callee-saved x19-x30 and d8-d15 on the
 * current stack, stores sp in from->sp, loads to->sp, restores and returns into the other fiber.
 */
#if defined(__aarch64__)
.text
#if defined(__APPLE__)
  .globl _fiber_switch
  .p2align 2
_fiber_switch:
#else
  .globl fiber_switch
  .type fiber_switch, %function
  .p2align 2
fiber_switch:
#endif
  sub sp, sp, #160
  stp x19, x20, [sp, #0]
  stp x21, x22, [sp, #16]
  stp x23, x24, [sp, #32]
  stp x25, x26, [sp, #48]
  stp x27, x28, [sp, #64]
  stp x29, x30, [sp, #80]
  stp d8, d9, [sp, #96]
  stp d10, d11, [sp, #112]
  stp d12, d13, [sp, #128]
  stp d14, d15, [sp, #144]
  mov x2, sp
  str x2, [x0]
  ldr x2, [x1]
  mov sp, x2
  ldp x19, x20, [sp, #0]
  ldp x21, x22, [sp, #16]
  ldp x23, x24, [sp, #32]
  ldp x25, x26, [sp, #48]
  ldp x27, x28, [sp, #64]
  ldp x29, x30, [sp, #80]
  ldp d8, d9, [sp, #96]
  ldp d10, d11, [sp, #112]
  ldp d12, d13, [sp, #128]
  ldp d14, d15, [sp, #144]
  add sp, sp, #160
  ret
#if !defined(__APPLE__)
  .size fiber_switch, . - fiber_switch
#endif
#endif
#if defined(__linux__) && defined(__ELF__)
.section .note.GNU-stack,"",%progbits
#endif
