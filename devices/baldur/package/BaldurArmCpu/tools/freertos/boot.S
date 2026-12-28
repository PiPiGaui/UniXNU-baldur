/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Trusted single-vCPU guest at 0x80010000. All addresses are guest IPAs. */
.section .text.entry,"ax"
.global start
start:
    b       1f
    .ascii  "BRT1"
1:
    msr     daifset, #15
    msr     spsel, #1
    movz    x0, #0x800f, lsl #16
    mov     sp, x0
    adr     x0, _freertos_vector_table
    msr     vbar_el1, x0
    isb
    bl      guestMain
    b       fault

/* The SRE port runs tasks in EL1t with a separate EL1h interrupt stack. */
.balign 2048
.global _freertos_vector_table
_freertos_vector_table:
    b       sync
    .balign 128
    b       FreeRTOS_IRQ_Handler
    .balign 128
    .rept 14
    b       fault
    .balign 128
    .endr
sync:
    stp     x0, x1, [sp, #-16]!
    mrs     x0, esr_el1
    lsr     x0, x0, #26
    cmp     x0, #0x15
    ldp     x0, x1, [sp], #16
    b.eq    FreeRTOS_SWI_Handler
fault:
    msr     daifset, #15
    mrs     x0, esr_el1
    cbnz    x0, 1f
    mov     w0, #1
1:
    bl      guestFault

.global guestPowerOff
guestPowerOff:
    msr     daifset, #15
    msr     cntv_ctl_el0, xzr
    dsb     sy
    isb
    mov     w0, #8
    movk    w0, #0x8400, lsl #16
    hvc     #0
1:  wfi
    b       1b
