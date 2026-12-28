/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single-vCPU virtual timer and preemption example for the Y700 guest. */
#include <stdint.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "../../BaldurVm.h"

#define REG(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define GICD_CTLR REG(0x08000000)
#define GICR_WAKER REG(0x080a0014)
#define GICR_IGROUPR0 REG(0x080b0080)
#define GICR_ISENABLER0 REG(0x080b0100)
#define TIMER_IRQ 27
#ifndef BLOCKS
#define BLOCKS 8
#endif
_Static_assert(BLOCKS > 0 && BLOCKS <= 128, "block count must fit the guest timer budget");
#define READ_SYS(reg) __extension__ ({ uint64_t v; __asm__ volatile("mrs %0, " #reg : "=r"(v)); v; })
#define WRITE_SYS(reg, v) __asm__ volatile("msr " #reg ", %0" :: "r"((uint64_t)(v)) : "memory")

extern void FreeRTOS_Tick_Handler(void);
extern _Noreturn void guestPowerOff(void);
static volatile uint32_t *const box = (volatile uint32_t *)0x80004000;
static const uint8_t *const input = (const uint8_t *)0x80008000;
static uint8_t *const output = (uint8_t *)0x8000c000;
static StaticTask_t tasks[2];
static StackType_t stacks[2][configMINIMAL_STACK_SIZE];
static volatile unsigned requested, completed, irqs, early;
static uint32_t hz, size;
static uint64_t started;

#if GUEST_CACHED
/* EL1 identity mappings, WBWA RAM and Device-nGnRnE for the virtual GIC.
 * Four 4 KiB tables live in unused guest RAM outside the mapped stack.
 * The host supplies a zeroed 2 MiB parcel for every invocation. */
static void guestEnableCache(void)
{
    volatile uint64_t *const root = (volatile uint64_t *)0x80020000;
    volatile uint64_t *const devices = root + 512;
    volatile uint64_t *const ram = devices + 512;
    volatile uint64_t *const pages = ram + 512;
    const uint64_t xn = (3ULL << 53);
    root[0] = (uintptr_t)devices | 3;
    root[2] = (uintptr_t)ram | 3;
    devices[0x08000000 >> 21] = xn | 0x08000605; /* AttrIdx 1, outer shareable. */
    ram[0] = (uintptr_t)pages | 3;
    for (unsigned i = 4; i < 0x20; ++i) {
        if (i > 4 && i < 8) continue;
        const int text = i >= 0x10 && i < 0x16;
        const int readonly = text || (i >= 8 && i < 0xc);
        pages[i] = (0x80000703ULL + (i << 12)) | (readonly ? 0x80 : 0) |
                   (text ? (1ULL << 54) : xn);
    }
    for (unsigned i = 0xe0; i < 0xf0; ++i)
        pages[i] = xn | (0x80000703ULL + (i << 12));

    WRITE_SYS(mair_el1, 0xff);
    WRITE_SYS(tcr_el1, 0x80a03520);
    WRITE_SYS(ttbr0_el1, (uintptr_t)root);
    __asm__ volatile("dsb sy; isb; tlbi vmalle1; dsb ish; isb" ::: "memory");
    WRITE_SYS(sctlr_el1, READ_SYS(sctlr_el1) | 0x1005);
    __asm__ volatile("isb" ::: "memory");
}

static void guestClean(const volatile void *base, size_t bytes)
{
    const uintptr_t line = 4ULL << ((READ_SYS(ctr_el0) >> 16) & 15);
    const uintptr_t start = (uintptr_t)base;
    for (uintptr_t p = start & ~(line - 1); p < start + bytes; p += line)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
}
#endif

void *memcpy(void *dst, const void *src, size_t n)
{
    for (size_t i = 0; i < n; ++i) ((uint8_t *)dst)[i] = ((const uint8_t *)src)[i];
    return dst;
}

void *memset(void *dst, int byte, size_t n)
{
    for (size_t i = 0; i < n; ++i) ((uint8_t *)dst)[i] = (uint8_t)byte;
    return dst;
}

static _Noreturn void finish(uint32_t reason, uint32_t detail)
{
    __asm__ volatile("msr daifset, #15" ::: "memory");
    box[1] = READ_SYS(CurrentEL);
    box[2] = reason ? 0 : size;
    box[3] = hz;
    box[4] = reason;
    box[5] = (uint32_t)(READ_SYS(cntvct_el0) - started);
    box[6] = detail;
    box[7] = (uint32_t)READ_SYS(CurrentEL) | (uint32_t)READ_SYS(SPSel);
    box[13] = READ_SYS(sctlr_el1);
    box[9] = ~box[0];
#if GUEST_CACHED
    if (box[13] & 4U) {
        guestClean(output, box[2]);
        guestClean(box, 14 * sizeof(uint32_t));
        __asm__ volatile("dsb sy" ::: "memory");
    }
#endif
    guestPowerOff();
}

_Noreturn void guestFault(unsigned esr)
{
    finish(BALDUR_VM_EXCEPTION, esr);
}

void guestAssert(unsigned line)
{
    guestFault(0xa0000000U | line);
}

void guestTickRearm(void)
{
    __asm__ volatile("isb" ::: "memory");
    WRITE_SYS(cntv_cval_el0, READ_SYS(cntvct_el0) + hz / configTICK_RATE_HZ);
    __asm__ volatile("isb" ::: "memory");
}

void guestTickStart(void)
{
    guestTickRearm();
    WRITE_SYS(cntv_ctl_el0, 1);
    __asm__ volatile("isb" ::: "memory");
}

void vApplicationIRQHandler(uint64_t iar)
{
    /* The SRE entry has just acknowledged ICC_IAR1_EL1. Complete the
     * acknowledge before FreeRTOS samples ICC_RPR_EL1 on this vCPU. */
    __asm__ volatile("dsb sy; isb" ::: "memory");
    if (iar != TIMER_IRQ) guestFault(0xb0000000U | (unsigned)iar);
    /* A pending PPI can arrive after rearming. On the Y700 the timer
     * was still 18866 ticks from expiry at that point. Return through
     * the port's normal EOI without moving the deadline or scheduler. */
    const unsigned ctl = READ_SYS(cntv_ctl_el0);
    if ((ctl & 3U) != 1U) guestFault(0xb1000000U | (ctl & 7U));
    const uint64_t target = READ_SYS(cntv_cval_el0);
    __asm__ volatile("isb" ::: "memory");
    if (!(ctl & 4U) || READ_SYS(cntvct_el0) < target) {
        if (++early > 250) guestFault(0xb2000000U);
        return;
    }
    if (++irqs > 250) guestFault(0xb3000000U);
    FreeRTOS_Tick_Handler();
}

static void setupGic(void)
{
    WRITE_SYS(icc_sre_el1, 1);
    __asm__ volatile("isb" ::: "memory");
    GICR_WAKER &= ~2U;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; GICR_WAKER & 4U; ++i) configASSERT(i < 65536);
    GICR_IGROUPR0 |= 1U << TIMER_IRQ;
    *(volatile uint8_t *)(0x080b0400 + TIMER_IRQ) =
        portLOWEST_USABLE_INTERRUPT_PRIORITY << portPRIORITY_SHIFT;
    GICR_ISENABLER0 = 1U << TIMER_IRQ;
    GICD_CTLR |= 2;
    __asm__ volatile("dsb sy" ::: "memory");
    box[10] = GICD_CTLR;
    box[11] = GICR_ISENABLER0;
    WRITE_SYS(icc_pmr_el1, 255);
    WRITE_SYS(icc_ctlr_el1, 0);
    WRITE_SYS(icc_igrpen1_el1, 1);
    __asm__ volatile("isb" ::: "memory");
}

/* No yield or blocking calls. Only a real tick can preempt this worker. */
static void worker(void *unused)
{
    (void)unused;
    for (;;) {
        unsigned n = completed;
        if (n < requested) {
            for (unsigned i = n * size / BLOCKS; i < (n + 1) * size / BLOCKS; ++i)
                output[i] = (uint8_t)(255U - input[i]);
            __asm__ volatile("" ::: "memory");
            completed = n + 1;
        }
        if (READ_SYS(cntvct_el0) - started > hz / 2) guestFault(0xc0000001);
    }
}

static void supervisor(void *unused)
{
    (void)unused;
    unsigned wakes = 0;
    for (unsigned n = 1; n <= BLOCKS; ++n) {
        requested = n;
        do {
            vTaskDelay(1);
            ++wakes;
        } while (completed != n);
    }
    __asm__ volatile("msr daifset, #15" ::: "memory");
    configASSERT(xTaskGetTickCount() == irqs && wakes >= BLOCKS && irqs >= wakes);
    configASSERT(READ_SYS(cntvct_el0) - started >= (uint64_t)irqs * (hz / configTICK_RATE_HZ));
    finish(BALDUR_VM_RETURNED, (irqs << 16) | (wakes << 8) | completed);
}

void guestMain(void)
{
    started = READ_SYS(cntvct_el0);
    /* A failure during the MMU transition must still report a valid clock. */
    hz = (uint32_t)READ_SYS(cntfrq_el0);
#if GUEST_CACHED
    guestEnableCache();
    configASSERT((READ_SYS(sctlr_el1) & 0x1005U) == 0x1005U);
#endif
    size = box[8];
    configASSERT(hz >= configTICK_RATE_HZ && size <= BALDUR_VM_IO);
    setupGic();
    configASSERT(xTaskCreateStatic(worker, "invert", configMINIMAL_STACK_SIZE, NULL,
                                   1, stacks[0], &tasks[0]));
    configASSERT(xTaskCreateStatic(supervisor, "supervisor", configMINIMAL_STACK_SIZE, NULL,
                                   2, stacks[1], &tasks[1]));
    vTaskStartScheduler();
    guestFault(0xc0000002);
}
