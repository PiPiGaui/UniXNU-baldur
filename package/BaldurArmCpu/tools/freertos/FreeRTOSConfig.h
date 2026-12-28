/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_FREERTOS_CONFIG_H
#define BALDUR_FREERTOS_CONFIG_H

#define configUSE_PREEMPTION                     1
#define configUSE_TIME_SLICING                   0
#define configUSE_IDLE_HOOK                      0
#define configUSE_TICK_HOOK                      0
#define configTICK_TYPE_WIDTH_IN_BITS            TICK_TYPE_WIDTH_64_BITS
#define configTICK_RATE_HZ                       1000
#define configMAX_PRIORITIES                     3
#define configMINIMAL_STACK_SIZE                 512
#define configMAX_TASK_NAME_LEN                  12
#define configSUPPORT_DYNAMIC_ALLOCATION         0
#define configSUPPORT_STATIC_ALLOCATION          1
#define configKERNEL_PROVIDED_STATIC_MEMORY      1
#define configUSE_TASK_FPU_SUPPORT               1
#define configUNIQUE_INTERRUPT_PRIORITIES        32
#define configMAX_API_CALL_INTERRUPT_PRIORITY    20
#define INCLUDE_vTaskDelay                       1

void guestTickStart(void);
void guestTickRearm(void);
void guestAssert(unsigned int line) __attribute__((noreturn));
#define configSETUP_TICK_INTERRUPT()             guestTickStart()
#define configCLEAR_TICK_INTERRUPT()             guestTickRearm()
#define configASSERT(x) do { if (!(x)) guestAssert(__LINE__); } while (0)
#endif
