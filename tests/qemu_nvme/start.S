/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com> */

    .section .text.boot, "ax"
    .global _start
    .global psci_system_off

_start:
    /* Mask all asynchronous exceptions (Debug, SError, IRQ, FIQ) */
    msr daifset, #0xF

    /* Enable FP/SIMD at EL1 (CPACR_EL1.FPEN = 0b11) */
    mov x0, #(3 << 20)
    msr cpacr_el1, x0
    isb

    /* Initialize stack pointer */
    ldr x0, =__stack_top
    mov sp, x0

    /* Zero .bss */
    ldr x1, =__bss_start
    ldr x2, =__bss_end
1:
    cmp x1, x2
    b.hs 2f
    str xzr, [x1], #8
    b 1b
2:
    dsb sy

    /* Enter C++ test harness */
    bl kmain

    /* Power off QEMU cleanly via PSCI SYSTEM_OFF */
psci_system_off:
    ldr x0, =0x84000008
    hvc #0
3:
    wfe
    b 3b
