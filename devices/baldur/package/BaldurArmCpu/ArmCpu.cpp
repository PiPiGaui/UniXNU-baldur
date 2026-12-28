// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// BaldurArmCpu — ArmCpu for Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur).
//
// Adapted from the SM8850 (Xiaomi 17 / pudding) ArmCpu 7620b651 in
// UniXNU-pudding scripts/vendor/ArmCpu/ and upstream UniXNU/ArmCpu.
// SM8850P / baldur specifics kept in this copy:
//   * 8 Oryon cores: E-cluster MPIDR 0x0..0x500 and P-cluster 0x10000 / 0x10100.
//     The prime cores have Aff2=1, so every MPIDR comparison keeps the full
//     0xffffff field (Aff2|Aff1|Aff0) instead of the 0xffff Aff1|Aff0 mask
//     that made 0x10000 alias core 0.
//   * GICv3: GICD 0x17000000, GICR 0x17080000, redistributor stride 0x40000
//     (from the baldur DTB "interrupt-controller" node; the constants below are
//     the board.toml hardware baseline these must resolve to).
//   * kSgiPpiEnable = 0x0800ffff: SGI 0..15 plus the architectural virtual
//     timer PPI 27. SM8850P uses SGI 1 (ICC_SGI1R_EL1 INTID field, bit 24)
//     as its cross-CPU IPI; the stock 1U | PPI27 mask left SGI 1 disabled and
//     stranded cores in WFI.
//   * PSCI CPU_ON is preceded by a dc civac clean of the reset vector page to
//     the point of coherency (cleanToMemory), because a core starting with
//     caches off does not see the boot CPU's dirty lines.
//   * boot-args armcpu-spi-ipi=1 (Gunyah SPI-IPIs 1008..1015) and
//     armcpu-self-ipi=1 are parsed the same way as upstream.
#include <IOKit/IOCPU.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "ArmCpuSleep.h"
#include "BaldurGunyahProbe.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"

// Exact private entry from Darwin 23 arm/rtclock.h. Its full data header is
// not exported to IOKit; the IRQ path calls the real kernel implementation.
extern "C" void rtclock_intr (unsigned int);
// Kernel-internal entries used for secondary CPU startup (Darwin 23 osfmk).
extern "C" vm_offset_t ml_static_vtop (vm_offset_t);
extern "C" char LowResetVectorBase[], LowResetVectorEnd[], ResetHandlerData[], const_boot_args[];
extern "C" kern_return_t processor_start (processor_t);
extern "C" kern_return_t kernel_thread_start (void (*) (void *, wait_result_t), void *, thread_t *);
extern "C" void thread_deallocate (thread_t);
extern "C" thread_t current_thread (void);
extern "C" task_t current_task (void);
extern "C" kern_return_t thread_terminate (thread_t);
extern "C" IOReturn baldur_ufs_boot_update (const void *data, size_t length) __attribute__((weak_import));

extern "C" {
volatile uint32_t armcpu_registered = 0;
volatile uint32_t armcpu_gic_ready = 0;
volatile uint64_t armcpu_timer_interrupts = 0;
volatile uint64_t armcpu_ipi_interrupts = 0;
volatile uint64_t armcpu_ipi_sent = 0;       // SGIs the kernel asked ArmCpu::signalCPU to send
volatile uint64_t armcpu_ipi_selftest_sent = 0;
// Boot core's own GIC registers read back once after enabling (own frame, the same one just written): 0 IGROUPR0, 1 ISENABLER0, 2 GICD_CTLR,
// 3 GICD_TYPER, 4 IGRPMODR0, 5 ICC_PMR_EL1, 6 ICC_IGRPEN1_EL1, 7 ICC_SRE_EL1.
volatile uint32_t armcpu_gic_boot[8];
volatile uint32_t armcpu_core_timer[8], armcpu_core_sgi[8];   // per logical core: architectural timer interrupts and SGI 0 taken
static bool gSpiIpi = false;                // boot-arg armcpu-spi-ipi=1: IPIs are software-pended SPIs 1008+core routed to that core (ICC_SGI1R_EL1 generates nothing on this board)
static bool gSelfIpi = false;               // boot-arg armcpu-self-ipi=1: every core sends itself SGI 0 from initCPU
volatile uint32_t armcpu_irq_phase = 0,armcpu_irq_id = 1023;
// IRQ drains (ArmCpu::interrupt takes interrupts until none is pending) that took more than 128, and the most one took. A burst
// of timer pops is normal under a hypervisor: a vCPU held off its core finds the next deadline rtclock_intr set already past
// when it signals end of interrupt, and the virtual timer fires again.
volatile uint64_t armcpu_irq_long_drains = 0;
volatile uint32_t armcpu_irq_drain_most = 0;
volatile uint32_t armcpu_quiesce_calls = 0,armcpu_halt_calls = 0;
// Secondary-CPU bring-up evidence (smp=1). Step values: 1 nub started, 2 registered, 3 start thread running,
// 4 PSCI CPU_ON issued, 5 entered initCPU on the new core, 6 GIC redistributor ready, 7 running.
volatile uint32_t armcpu_smp_requested = 0, armcpu_smp_running = 0, armcpu_smp_conduit = 0;
volatile uint32_t armcpu_smp_step[8], armcpu_smp_mpidr[8], armcpu_smp_seen_mpidr[8], armcpu_smp_fail[8], armcpu_boot_mpidr = 0;
// System registers seen on each secondary core at initCPU entry: CurrentEL, SCTLR_EL1, TCR_EL1, MAIR_EL1 (low words), MIDR_EL1.
volatile uint32_t armcpu_smp_sys[8][5], armcpu_boot_sys[5];
volatile int32_t armcpu_smp_psci_rc[8];
// 1 once the scheduler was told that every core is registered and started (ml_cpu_init_completed, boot-arg armcpu-edge=1). Until then
// it keeps its start-up state: no thread moves between the clusters.
volatile uint32_t armcpu_cpu_init_completed = 0;
// PSCI as the firmware answers it, asked once with boot-arg diag=1: 0 how far the questions went (0 not asked, 1 version only, 2 all),
// 1 PSCI_VERSION, 2 PSCI_FEATURES of CPU_SUSPEND (negative: absent; bit 0 OS-initiated mode, bit 1 extended state IDs),
// 3 PSCI_FEATURES of PSCI_SET_SUSPEND_MODE (0: present).
volatile int32_t armcpu_psci[4];
// Platform sleep (boot-arg platform-sleep=1, ArmCpuSleep.h): what the last sleeps did; last_cpu_off_rc is the PSCI answer of the last
// CPU_OFF that returned (a CPU_OFF that works does not return).
volatile struct armcpu_sleep_stats armcpu_sleep_stats;
volatile uint32_t armcpu_sleep_deep[ARMCPU_SLEEP_DEEP_SLOTS];
volatile int32_t armcpu_sleep_last_cpu_off_rc = 0;
volatile int32_t armcpu_psci_osi_rc = -1000;
}
// The board XNU patch's hook in ml_arm_sleep (osfmk/arm64/cpu.c): called on each core on its way to sleep, the boot core last.
extern "C" void (*arm64_platform_sleep_hook) (boolean_t boot_cpu) __attribute__((weak_import));
extern "C" void ml_arm_sleep (void) __attribute__ ((noreturn));
extern "C" boolean_t ml_is_quiescing (void);

#define ARMCPU_SMP_SLOTS 8

// Wake and idle statistics of one logical core, on cache lines of its own: the core writes them on every interrupt and every IPI it
// sends. The counts are always kept. The times need boot-arg diag=1: the kernel then calls idleNotify around every WFI and each IPI
// stamps its target, so the rows say what ends a core's idle periods, how long they last, what a send costs the sender and how long
// the target takes to handle it, awake or out of idle. The last idle range is the one a core power-down state (PSCI CPU_SUSPEND) could
// use: such a state has a minimum residency of several milliseconds.
struct ArmCpuCoreStats {
  uint64_t idleSince;          // counter at the idle entry, 0 while not idle
  uint32_t wakeOpen;           // 1 from an idle exit until this core takes an interrupt
  uint32_t deviceInterrupts;   // shared peripheral interrupts taken
  uint32_t idlePeriods[4];     // idle periods under 100 us, under 1 ms, under 8 ms, longer
  uint64_t idleTicks[4];       // counter ticks spent in them
  uint32_t wokenBy[4];         // idle periods ended by the timer, an IPI, a device interrupt, no interrupt of this core
  uint32_t sent;               // IPIs this core sent
  uint32_t sentDeferred;       // those of them the scheduler asked to defer
  uint32_t cancelled;          // deferred IPIs the scheduler asked this core to take back
  uint32_t sendMost;           // counter ticks of the slowest timed send
  uint32_t sendsTimed;         // sends to another core while the times are kept
  uint64_t sendTicks;          // counter ticks of all timed sends
  uint64_t sentAt;             // counter at the oldest IPI sent to this core that it has not handled; 0 none. Atomic.
  uint32_t taken[2][4];        // IPIs handled under 50 us, under 200 us, under 1 ms, later after the send: [0] awake, [1] out of idle
  uint32_t takenMost[2];       // counter ticks of the slowest
  uint32_t timerLate[2][4];    // timer interrupts taken under 50 us, under 200 us, under 1 ms, later after their deadline: [0] awake, [1] out of idle
  uint32_t timerLateMost[2];   // counter ticks of the latest
} __attribute__ ((aligned (128)));
static ArmCpuCoreStats gCore[ARMCPU_SMP_SLOTS];
static volatile uint32_t gCoreSeen = 0;   // logical cores that registered, one bit each
static bool gStats = false;               // boot-arg diag=1
static uint64_t gCounterHz = 0;           // CNTFRQ_EL0
// Boot-arg armcpu-idle-latency-us: the time a core needs to leave idle, given to the kernel as the processor's power gate latency.
// The kernel then spins through a delay shorter than this instead of blocking the thread on a timer (ml_delay_should_spin), sets an
// idle core's timer this much ahead of the deadline and waits out the rest awake (SetIdlePop, rtclock_intr), and does not enter WFI
// for a deadline closer than this. 0, the default, registers no latency: every delay of a thread blocks and a timer is taken as late
// as the core takes to leave idle. The rows of armcpu_stats_row measure that time (timer late, in idle).
static uint32_t gIdleLatencyNs = 0;
// Platform sleep (see the functions above ArmCpu::enableCPUTimeBase).
static bool gSleepEnabled = false;                         // platform-sleep=1
static bool gSleepHvc = false;                             // the PSCI conduit, from /psci
static uint32_t gSleepWakeAfterS = 0;                      // platform-sleep-wake-after=<seconds>; 0 none
static const struct armcpu_sleep_board *volatile gSleepBoard = nullptr;
static int (*volatile gSleepPollWake) (void) = nullptr;    // optional low-duty wake poll (e.g. SPMI PON + Hall)
static uint32_t gSleepPollMs = 0;
static uint32_t gSleepPsciState = 0;
static uint64_t gSleepResetEntry = 0;
static int (*volatile gSleepTickSuspend) (void) = nullptr;
static void (*volatile gSleepTickResume) (void) = nullptr;
struct ArmcpuSleepDeepContext {
  uint32_t saved[ARMCPU_SLEEP_SPI_WORDS];
  uint32_t keep[ARMCPU_SLEEP_SPI_WORDS];
  uint32_t gicdCtlr;
  uint32_t gicdIgroupr[ARMCPU_SLEEP_SPI_WORDS];
  uint32_t gicdIpriorityr[256];
  uint32_t gicdIcfgr[64];
  uint64_t gicdIrouter[24];
  uint32_t gicdIrouterId[24];
  uint32_t gicdIrouterCount;
  unsigned words;
  uint64_t start;
  bool tickSuspended;
};
static struct ArmcpuSleepDeepContext *gSleepDeep = nullptr;
static volatile uint32_t gSleepDeepPending = 0;
static constexpr uint64_t kArmcpuPsciCpuSuspend = 0xc4000001ULL;
static const uint32_t kVirtualTimerPpi = 27;
static void cleanToMemory (const void *start, size_t length);
static bool psciConduit (bool *hvc);
static int64_t psciCall (bool hvc, uint64_t function, uint64_t a, uint64_t b, uint64_t c);
static void armcpuPlatformSleep (boolean_t bootCpu);
static void installBaldurRestart (void);

class ArmCpu : public IOCPU {
  OSDeclareDefaultStructors (ArmCpu)
  OSSharedPtr<IOMemoryMap> distributor;
  OSSharedPtr<IOMemoryMap> redistributors;
  IOCPUInterruptController *controller = nullptr;
  const OSSymbol *cpuName = nullptr;
  uintptr_t dist = 0;
  uintptr_t redist = 0;
  uint64_t affinity = 0;
  uintptr_t redistBase = 0;
  uint64_t redistSize = 0;
  bool skipGic = false;
  bool diagnosePower = false;
  bool secondary = false;
  bool bootInitialized = false;
  bool bootControlBusy = false;
  bool bootReasonOwned = false;
  IOReturn bootControl (unsigned action, uint32_t &raw);
  void publishBootControl (IOReturn status, uint32_t raw);
  uint32_t logicalId = 0;
  bool mapGic (void);
  bool initDistributor (void);
  bool wakeRedistributor (bool local);
  bool finishSecondary (void);
  static void drainPending (void);
  bool prepareGic (void);
  void startSecondary (void);
  static void startThread (void *argument, wait_result_t);
  void enableGic (void);
  void interrupt (void);
  static void dispatch (void *target, void *, void *, int);
  static void idleNotify (cpu_id_t cpu, boolean_t enter, uint64_t *timeout);
  void restoreGicAfterPowerdown (uint64_t *rewakes);
  void sleepDeepFinish (void);
public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  IOReturn setProperties (OSObject *properties) override;
  void initCPU (bool boot) override;
  void quiesceCPU (void) override;
  void haltCPU (void) override;
  kern_return_t startCPU (vm_offset_t, vm_offset_t) override;
  void signalCPU (IOCPU *target) override;
  void signalCPUDeferred (IOCPU *target) override;
  void signalCPUCancel (IOCPU *target) override;
  uint64_t signalTarget (void) const { return affinity; }
  void enableCPUTimeBase (bool enabled) override;
  const OSSymbol *getCPUName (void) override;
};

OSDefineMetaClassAndStructors (ArmCpu, IOCPU)

// Redistributor ISENABLER0: SGIs 0..15 and the virtual timer PPI 27 (0x0800ffff, also written 0x800ffff).
// SM8850P / baldur: the cross-CPU IPI is SGI 1 (ICC_SGI1R_EL1 bit 24), so the
// mask must enable every SGI. The stock 1U | (1U << 27) enabled only SGI 0 and
// left the SGI 1 IPI pending forever on this SoC.
static const uint32_t kSgiPpiEnable = 0x0800ffffU;
// SGI number used for cross-CPU IPIs: 1 on SM8850P (boot-arg armcpu-sgi=N overrides).
static uint32_t gIpiSgi = 1;

// Hardware baseline from board.toml [board.hardware] / the baldur DTS. mapGic()
// reads these from the "interrupt-controller" node so the driver stays DT-driven;
// these macros document the values that node has to carry.
#define BALDUR_GIC_DIST_PHYS   0x17000000ULL
#define BALDUR_GIC_REDIST_PHYS 0x17080000ULL
#define BALDUR_GIC_REDIST_STRIDE 0x40000U

static const uint32_t kIpiSpiBase = 1008;   // INTIDs 1008..1015 stand for 'IPI to logical core 0..7'

// Device registers. The hypervisor traps and emulates the GIC, and it can decode only a single load or store of one register without
// writeback; any other form (a post-indexed load the compiler picks for a loop over a register file, a pair) comes back as a
// synchronous external abort. Each access is therefore one instruction with its address in a register (tools/check-mmio-access.py).
static uint8_t read8 (uintptr_t base, unsigned offset)
{
  uint32_t value;
  __asm__ volatile ("ldrb %w0, [%1]" : "=r" (value) : "r" (base + offset) : "memory");
  return static_cast<uint8_t> (value);
}

static void write8 (uintptr_t base, unsigned offset, uint8_t value)
{
  __asm__ volatile ("strb %w0, [%1]" :: "r" (static_cast<uint32_t> (value)), "r" (base + offset) : "memory");
}

static uint32_t read32 (uintptr_t base, unsigned offset)
{
  uint32_t value;
  __asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (base + offset) : "memory");
  return value;
}

static void write32 (uintptr_t base, unsigned offset, uint32_t value)
{
  __asm__ volatile ("str %w0, [%1]" :: "r" (value), "r" (base + offset) : "memory");
}

static uint64_t read64 (uintptr_t base, unsigned offset)
{
  uint64_t value;
  __asm__ volatile ("ldr %0, [%1]" : "=r" (value) : "r" (base + offset) : "memory");
  return value;
}

static void write64 (uintptr_t base, unsigned offset, uint64_t value)
{
  __asm__ volatile ("str %0, [%1]" :: "r" (value), "r" (base + offset) : "memory");
}

// Distributor side of the software IPI of logical core `core`: group 1, edge-triggered, priority 0x80, routed to affinity `aff`, enabled.
static void spiIpiConfigure (uintptr_t dist, uint32_t core, uint64_t aff)
{
  const uint32_t id = kIpiSpiBase + core;
  write32 (dist, 0x80 + (id / 32) * 4, read32 (dist, 0x80 + (id / 32) * 4) | (1U << (id % 32)));
  write32 (dist, 0xc00 + (id / 16) * 4, read32 (dist, 0xc00 + (id / 16) * 4) | (2U << ((id % 16) * 2)));
  write32 (dist, 0x400 + (id / 4) * 4, 0x80808080);
  write64 (dist, 0x6000 + 8 * id, aff & 0xff00ffffffULL);
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (dist, 0x100 + (id / 32) * 4, 1U << (id % 32));
  __asm__ volatile ("dsb sy" ::: "memory");
}

static bool waitClear (uintptr_t base, unsigned offset, uint32_t mask);

// The startup threads share GICD IGROUPR/ICFGR words. Program every selected
// SPI-IPI route on the boot CPU before releasing secondary CPUs.
static void configureBootSpiIpis (uintptr_t dist)
{
  const ml_topology_info_t *topology = ml_get_topology_info ();
  uint32_t mask = 0;
  for (unsigned i = 0; i < topology->num_cpus; ++i) {
    const int core = ml_get_cpu_number (topology->cpus[i].phys_id);
    if (core >= 0 && core < ARMCPU_SMP_SLOTS) { mask |= 1U << ((kIpiSpiBase + static_cast<unsigned> (core)) % 32); }
  }
  const unsigned word = (kIpiSpiBase / 32) * 4;
  write32 (dist, 0x180 + word, mask);
  if (!waitClear (dist, 0, 1U << 31)) { panic ("ArmCpu: cannot mask SPI IPIs for setup"); }
  write32 (dist, 0x280 + word, mask);
  for (unsigned i = 0; i < topology->num_cpus; ++i) {
    const uint32_t aff = topology->cpus[i].phys_id;
    const int core = ml_get_cpu_number (aff);
    if (core >= 0 && core < ARMCPU_SMP_SLOTS) { spiIpiConfigure (dist, static_cast<unsigned> (core), aff); }
  }
}

static void spiIpiSend (uintptr_t dist, uint32_t core)
{
  const uint32_t id = kIpiSpiBase + core;
  __asm__ volatile ("dsb ishst" ::: "memory");
  write32 (dist, 0x200 + (id / 32) * 4, 1U << (id % 32));
  __asm__ volatile ("dsb sy" ::: "memory");
}

// The cluster type the ADT gives this core (cluster-type 'E' or 'P'), so each cluster registers as its own processor set.
static cluster_type_t clusterType (uint32_t physical)
{
  const ml_topology_info_t *topology = ml_get_topology_info ();
  for (unsigned i = 0; i < topology->num_cpus; i++) {
    if (topology->cpus[i].phys_id == physical) { return topology->cpus[i].cluster_type; }
  }
  return ml_get_boot_cluster_type ();
}

static uint64_t counter (void)
{
  uint64_t value;
  __asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r" (value));
  return value;
}

// Which of four ranges a duration falls in: under a, under b, under c, longer.
static unsigned range (uint64_t ticks, uint64_t a, uint64_t b, uint64_t c)
{
  return ticks < a ? 0 : ticks < b ? 1 : ticks < c ? 2 : 3;
}

// The first interrupt a core takes after an idle exit is what ended that idle period: 0 timer, 1 IPI, 2 device.
static inline void wokenBy (ArmCpuCoreStats &core, unsigned source)
{
  if (core.wakeOpen != 0) { core.wakeOpen = 0; core.wokenBy[source] = core.wokenBy[source] + 1; }
}

// The delay from the oldest unhandled send to this core until its handler runs, for a core that was awake or came out of idle.
static inline void ipiTaken (ArmCpuCoreStats &core, bool fromIdle)
{
  if (!gStats) { return; }
  const uint64_t sent = __atomic_exchange_n (&core.sentAt, 0ULL, __ATOMIC_ACQ_REL);
  if (sent == 0) { return; }
  const uint64_t ticks = counter () - sent;
  const unsigned which = fromIdle ? 1 : 0, slot = range (ticks, gCounterHz / 20000, gCounterHz / 5000, gCounterHz / 1000);
  core.taken[which][slot] = core.taken[which][slot] + 1;
  if (ticks > core.takenMost[which]) { core.takenMost[which] = ticks > 0xffffffffULL ? 0xffffffffU : static_cast<uint32_t> (ticks); }
}

// How long after its deadline this core takes the timer interrupt, awake or out of idle. CNTV_TVAL_EL0 is the deadline minus the
// counter as a signed 32-bit value and goes on counting down after the timer fired, so here it is the delay, negated. The timer is
// one per core and one-shot: the kernel writes each next deadline (ml_set_decrementer).
static inline void timerTaken (ArmCpuCoreStats &core, bool fromIdle)
{
  if (!gStats) { return; }
  uint64_t value;
  __asm__ volatile ("mrs %0, cntv_tval_el0" : "=r" (value));
  const int64_t left = static_cast<int32_t> (static_cast<uint32_t> (value));
  const uint64_t ticks = left < 0 ? static_cast<uint64_t> (-left) : 0;
  const unsigned which = fromIdle ? 1 : 0, slot = range (ticks, gCounterHz / 20000, gCounterHz / 5000, gCounterHz / 1000);
  core.timerLate[which][slot] = core.timerLate[which][slot] + 1;
  if (ticks > core.timerLateMost[which]) { core.timerLateMost[which] = static_cast<uint32_t> (ticks); }
}

// Polls until the bits clear. The limit counts polls as well as time: the counter runs on while the host has this vCPU's thread
// descheduled, so a time limit alone (it was 100 ms) can fail a wake that had no chance to complete.
static bool waitClear (uintptr_t base, unsigned offset, uint32_t mask)
{
  uint64_t frequency;
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (frequency));
  uint64_t started = counter ();
  for (unsigned polls = 0; (read32 (base, offset) & mask) != 0; ++polls) {
    if (polls > 100000 && counter () - started > frequency) {
      return false;
    }
  }
  return true;
}

// Parks a core that cannot join for good, in WFI with its virtual timer and Group 1 interrupts off, so that it waits blocked:
// Gunyah traps WFI and blocks the vCPU but runs WFE in the guest, and a vCPU left in WFE kept its physical core until the host's
// watchdog rebooted the phone.
static void __attribute__ ((noreturn)) parkCore (void)
{
  __asm__ volatile ("msr daifset, #0xf\n msr cntv_ctl_el0, xzr\n isb" ::: "memory");
  uint64_t pfr0;
  __asm__ volatile ("mrs %0, id_aa64pfr0_el1" : "=r" (pfr0));
  if (((pfr0 >> 24) & 0xf) != 0) {
    uint64_t sre;
    __asm__ volatile ("mrs %0, S3_0_C12_C12_5" : "=r" (sre));           // ICC_SRE_EL1
    if ((sre & 1) != 0) { __asm__ volatile ("msr S3_0_C12_C12_7, xzr\n isb" ::: "memory"); }   // ICC_IGRPEN1_EL1
  }
  for (;;) { __asm__ volatile ("dsb sy\n wfi" ::: "memory"); }
}

// GIC state shared by all CPU nubs. The boot CPU maps the distributor and redistributor frames; a secondary core
// only needs the virtual addresses and its own redistributor frame.
static OSSharedPtr<IOMemoryMap> gDistMap, gRedistMap;
static uintptr_t gDist = 0, gFrames = 0;
static uint64_t gFramesSize = 0;
static IOCPUInterruptController *gController = nullptr;
static volatile uint32_t gGicShared = 0;
static uint64_t gRedistStride = 0; // DT redistributor-stride; 0 = infer from GICR_TYPER.VLPIS
volatile uint32_t armcpu_gic_stride = 0, armcpu_gic_typer_probe[2];
static bool gSmpWanted = false;
// Secondary nubs never wait for the boot CPU (IOSleep needs the timer that only the boot nub enables): they queue here and
// the boot nub, or a late secondary once the boot CPU is registered, finishes them.
static class ArmCpu *volatile gPending[ARMCPU_SMP_SLOTS];
static volatile uint32_t gBootRegistered = 0;
static bool gRemoteGic = false; // smp-gic=1: the boot CPU prepares a new core's redistributor before CPU_ON

// Shared peripheral interrupts (GICv3 SPIs, INTID 32..1019). A driver attaches a handler for one INTID; the line is set to
// Group 1 non-secure, priority 0xa0, the given trigger and routed to the boot CPU (GICD_IROUTER, affinity routing is on),
// then enabled. The handler runs in the primary interrupt context, before the EOI, and must clear a level source.
// An SPI without a handler is counted and disabled instead of being acknowledged forever.
#define ARMCPU_SPI_SLOTS 24
struct ArmCpuSpi {uint32_t id; void (*handler) (void *); void *context; volatile uint64_t count;};
static ArmCpuSpi gSpi[ARMCPU_SPI_SLOTS];
static uint32_t gSpiRoutes[1024];
static volatile uint32_t gSpiUsed = 0;
static uint64_t gBootAffinity = 0;
static IOLock *gSpiRegistrationLock;
static IOLock *spiRegistrationLock (void)
{
  IOLock *lock = __atomic_load_n (&gSpiRegistrationLock, __ATOMIC_ACQUIRE);
  if (lock != nullptr) { return lock; }
  IOLock *candidate = IOLockAlloc ();
  if (candidate == nullptr) { return nullptr; }
  if (!__atomic_compare_exchange_n (&gSpiRegistrationLock, &lock, candidate, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    IOLockFree (candidate); return lock;
  }
  return candidate;
}
static bool spiDispatch (uint32_t intid)
{
  bool handled = false;
  if (intid < 32 || intid >= 1024) { return false; }
  uint32_t routes = __atomic_load_n (&gSpiRoutes[intid], __ATOMIC_ACQUIRE);
  while (routes) {
    const uint32_t slot = __builtin_ctz (routes); routes &= routes - 1;
    ArmCpuSpi &spi = gSpi[slot];
    spi.count = spi.count + 1;
    spi.handler (spi.context); handled = true;
  }
  return handled;
}
extern "C" {
volatile uint64_t armcpu_spi_unhandled = 0;
volatile uint32_t armcpu_spi_unhandled_id = 0;
}

IOService *ArmCpu::probe (IOService *provider, SInt32 *score)
{
  OSData *type = OSDynamicCast (OSData, provider->getProperty ("device_type"));
  OSData *reg = OSDynamicCast (OSData, provider->getProperty ("reg"));
  uint32_t id;
  if ((type == nullptr) || (type->getLength () != 4) ||
      (memcmp (type->getBytesNoCopy (), "cpu", 4) != 0) ||
      (reg == nullptr) || (reg->getLength () < sizeof (id))) {
    return nullptr;
  }
  memcpy (&id, reg->getBytesNoCopy (), sizeof (id));
  if (ml_get_cpu_number (id) != ml_get_boot_cpu_number ()) {
    unsigned smp = 0;
    PE_parse_boot_argn ("smp", &smp, sizeof (smp));
    if (smp == 0 || ml_get_cpu_number (id) < 0 || ml_get_cpu_number (id) >= ARMCPU_SMP_SLOTS) {
      return nullptr; // Secondary startup is opt-in (smp=1).
    }
  }
  return IOCPU::probe (provider, score);
}

bool ArmCpu::mapGic (void)
{
  IORegistryEntry *soc = IORegistryEntry::fromPath ("/arm-io", gIODTPlane);
  IORegistryEntry *gic = IORegistryEntry::fromPath ("/arm-io/intc", gIODTPlane);
  if ((soc == nullptr) || (gic == nullptr)) {
    if (soc != nullptr) { soc->release (); }
    if (gic != nullptr) { gic->release (); }
    return false;
  }
  OSData *ranges = OSDynamicCast (OSData, soc->getProperty ("ranges"));
  OSData *reg = OSDynamicCast (OSData, gic->getProperty ("reg"));
  OSData *compatible = OSDynamicCast (OSData, gic->getProperty ("compatible"));
  uint64_t bus[3];
  uint64_t regions[4];
  bool valid = (ranges != nullptr) && (ranges->getLength () == sizeof (bus)) &&
               (reg != nullptr) && (reg->getLength () == sizeof (regions)) &&
               (compatible != nullptr) && (compatible->getLength () == 11) &&
               (memcmp (compatible->getBytesNoCopy (), "arm,gic-v3", 11) == 0);
  if (valid) {
    memcpy (bus, ranges->getBytesNoCopy (), sizeof (bus));
    memcpy (regions, reg->getBytesNoCopy (), sizeof (regions));
  }
  OSData *strideProperty = OSDynamicCast (OSData, gic->getProperty ("redistributor-stride"));
  if (strideProperty != nullptr && strideProperty->getLength () == sizeof (uint64_t)) {
    memcpy (&gRedistStride, strideProperty->getBytesNoCopy (), sizeof (uint64_t));
    if (gRedistStride != 0x20000 && gRedistStride != 0x30000 && gRedistStride != 0x40000) { gRedistStride = 0; }
  }
  armcpu_gic_stride = static_cast<uint32_t> (gRedistStride);
  soc->release ();
  gic->release ();
  if (!valid || (regions[1] < 0x10000) || (regions[3] < 0x20000)) {
    return false;
  }
  for (unsigned index = 0; index < 4; index += 2) {
    if ((regions[index] < bus[0]) || (regions[index] - bus[0] > bus[2]) ||
        (regions[index + 1] > bus[2] - (regions[index] - bus[0])) ||
        (bus[1] + regions[index] - bus[0] < bus[1])) {
      return false;
    }
  }
  OSSharedPtr<IOMemoryDescriptor> distMemory (IOMemoryDescriptor::withPhysicalAddress (
      bus[1] + regions[0] - bus[0], regions[1], kIODirectionInOut), OSNoRetain);
  OSSharedPtr<IOMemoryDescriptor> rdMemory (IOMemoryDescriptor::withPhysicalAddress (
      bus[1] + regions[2] - bus[0], regions[3], kIODirectionInOut), OSNoRetain);
  if (!distMemory || !rdMemory) {
    return false;
  }
  distributor = OSSharedPtr<IOMemoryMap> (distMemory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  redistributors = OSSharedPtr<IOMemoryMap> (rdMemory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  if (!distributor || !redistributors) {
    return false;
  }
  dist = static_cast<uintptr_t> (distributor->getVirtualAddress ());
  if (((read32 (dist, 0xffe8) >> 4) & 15) != 3) {
    return false;
  }
  redistBase = static_cast<uintptr_t> (redistributors->getVirtualAddress ());
  redistSize = regions[3];
  gDistMap = distributor;
  gRedistMap = redistributors;
  gDist = dist;
  gFrames = redistBase;
  gFramesSize = redistSize;
  return true;
}

bool ArmCpu::initDistributor (void)
{
  uint32_t ctl = read32 (dist, 0);
  write32 (dist, 0, ctl & ~3U);
  if (!waitClear (dist, 0, 1U << 31)) { return false; }
  write32 (dist, 0, (ctl & ~3U) | 16U);
  if (!waitClear (dist, 0, 1U << 31)) { return false; }
  unsigned interrupts = ((read32 (dist, 4) & 31) + 1) * 32;
  for (unsigned id = 32; id < interrupts && id < 1020; id += 32) {
    write32 (dist, 0x180 + id / 8, 0xffffffff);
  }
  return true;
}

// Runs on the core whose redistributor is configured: the frame is selected by that core's own MPIDR affinity.
bool ArmCpu::wakeRedistributor (bool local)
{
  uintptr_t frames = redistBase;
  // local: this core finds its own frame from MPIDR. Remote: the boot CPU prepares a not-yet-started core's frame
  // from the DT affinity, so the new core never needs GIC MMIO of its own.
  if (local) { __asm__ volatile ("mrs %0, mpidr_el1" : "=r" (affinity)); }
  uint32_t target = static_cast<uint32_t> ((affinity & 0xffffff) | ((affinity >> 8) & 0xff000000));
  redist = 0;
  for (uint64_t offset = 0; offset + 0x20000 <= redistSize;) {
    armcpu_gic_typer_probe[0] = static_cast<uint32_t> (offset);
    uint64_t typer = read64 (frames + offset, 8);
    armcpu_gic_typer_probe[1] = static_cast<uint32_t> (typer);
    if (static_cast<uint32_t> (typer >> 32) == target) {
      redist = frames + offset;
      break;
    }
    if ((typer & 16) != 0) { break; }
    offset += gRedistStride != 0 ? gRedistStride : ((typer & 2) != 0 ? 0x40000 : 0x20000);
  }
  if (redist == 0) { return false; }
  write32 (redist, 0x14, read32 (redist, 0x14) & ~2U);
  if (!waitClear (redist, 0x14, 4)) { return false; }
  uintptr_t sgi = redist + 0x10000;
  write32 (sgi, 0x180, 0xffffffff);
  write32 (sgi, 0x80, 0xffffffff);
  write32 (sgi, 0xd00, 0);
  write32 (sgi, 0x280, 0xffffffff);
  for (unsigned offset = 0x400; offset < 0x420; offset += 4) {
    write32 (sgi, offset, offset == 0x418 ? 0x60808080U : 0x80808080U);
  }
  if (!local) { write32 (sgi, 0x100, kSgiPpiEnable); }
  __asm__ volatile ("dsb sy" ::: "memory");
  return waitClear (redist, 0, 8);
}

bool ArmCpu::prepareGic (void)
{
  bool mg = mapGic ();
  printf ("[ArmCpu] mapGic=%d dist=0x%lx rd=0x%lx\n", mg, (unsigned long)dist, (unsigned long)redistBase);
  if (!mg) { return false; }
  bool id = initDistributor ();
  printf ("[ArmCpu] initDistributor=%d\n", id);
  if (!id) { return false; }
  bool wr = wakeRedistributor (true);
  printf ("[ArmCpu] wakeRedistributor=%d rd=0x%lx\n", wr, (unsigned long)redist);
  if (!wr) { return false; }
  gGicShared = 1;
  return true;
}

void ArmCpu::enableGic (void)
{
  uint64_t value;
  __asm__ volatile ("mrs %0, icc_sre_el1" : "=r" (value));
  value |= 1;
  __asm__ volatile ("msr icc_sre_el1, %0\n\tisb" :: "r" (value) : "memory");
  __asm__ volatile ("mrs %0, icc_sre_el1" : "=r" (value));
  if ((value & 1) == 0) { panic ("ArmCpu: GICv3 system register interface unavailable"); }
  __asm__ volatile ("mrs %0, icc_ctlr_el1" : "=r" (value));
  value &= ~2ULL; // EOImode 0: EOIR also deactivates the interrupt.
  __asm__ volatile ("msr icc_ctlr_el1, %0" :: "r" (value) : "memory");
  value = 0xff;
  __asm__ volatile ("msr icc_pmr_el1, %0" :: "r" (value) : "memory");
  value = 0;
  __asm__ volatile ("msr icc_bpr1_el1, %0" :: "r" (value) : "memory");
  if (!secondary) { gBootAffinity = affinity & 0xff00ffffffULL; }
  if (!secondary || !gRemoteGic) {
    write32 (redist + 0x10000, 0x100, kSgiPpiEnable);
    write32 (dist, 0, read32 (dist, 0) | 0x12U);
  }
  value = 1;
  __asm__ volatile ("msr icc_igrpen1_el1, %0\n\tdsb sy\n\tisb" :: "r" (value) : "memory");
  if (!secondary) {
    uint64_t pmr, ig, sre;
    __asm__ volatile ("mrs %0, icc_pmr_el1" : "=r" (pmr));
    __asm__ volatile ("mrs %0, icc_igrpen1_el1" : "=r" (ig));
    __asm__ volatile ("mrs %0, icc_sre_el1" : "=r" (sre));
    armcpu_gic_boot[0] = read32 (redist + 0x10000, 0x80);
    armcpu_gic_boot[1] = read32 (redist + 0x10000, 0x100);
    armcpu_gic_boot[2] = read32 (dist, 0);
    armcpu_gic_boot[3] = read32 (dist, 4);
    armcpu_gic_boot[4] = read32 (redist + 0x10000, 0xd00);
    armcpu_gic_boot[5] = static_cast<uint32_t> (pmr);
    armcpu_gic_boot[6] = static_cast<uint32_t> (ig);
    armcpu_gic_boot[7] = static_cast<uint32_t> (sre);
  }
  armcpu_gic_ready = 1;
}


bool ArmCpu::start (IOService *provider)
{
  unsigned skip = 0;
  PE_parse_boot_argn ("armcpu-skip-gic", &skip, sizeof (skip));
  skipGic = skip != 0;
  unsigned selfIpi = 0;
  PE_parse_boot_argn ("armcpu-self-ipi", &selfIpi, sizeof (selfIpi));
  gSelfIpi = selfIpi == 1;
  unsigned spiIpi = 0;
  PE_parse_boot_argn ("armcpu-spi-ipi", &spiIpi, sizeof (spiIpi));
  gSpiIpi = spiIpi == 1;
  // SM8850P cross-CPU IPI is SGI 1 by default; armcpu-sgi=0..15 selects another.
  unsigned ipiSgi = 1;
  PE_parse_boot_argn ("armcpu-sgi", &ipiSgi, sizeof (ipiSgi));
  if (ipiSgi < 16) { gIpiSgi = ipiSgi; }
  unsigned diagnostic = 0;
  PE_parse_boot_argn("armcpu-diagnostics", &diagnostic, sizeof(diagnostic));
  diagnosePower=diagnostic==1;
  unsigned stats = 0;
  PE_parse_boot_argn ("diag", &stats, sizeof (stats));
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (gCounterHz));
  gStats = stats == 1 && gCounterHz != 0;
  unsigned idleLatencyUs = 0;
  PE_parse_boot_argn ("armcpu-idle-latency-us", &idleLatencyUs, sizeof (idleLatencyUs));
  gIdleLatencyNs = idleLatencyUs > 4000000U ? 4000000000U : idleLatencyUs * 1000U;
  uint32_t physical;
  OSData *reg = OSDynamicCast (OSData, provider->getProperty ("reg"));
  memcpy (&physical, reg->getBytesNoCopy (), sizeof (physical));
  logicalId = static_cast<uint32_t> (ml_get_cpu_number (physical));
  secondary = logicalId != static_cast<uint32_t> (ml_get_boot_cpu_number ());
  printf ("[ArmCpu] start cpu=%u phys=0x%x sec=%d\n", logicalId, physical, secondary);
  if (secondary) {
    if (!IOCPU::start (provider)) { return false; }
    armcpu_smp_step[logicalId] = 1;
    affinity = physical;
    armcpu_smp_mpidr[logicalId] = physical;
    cpuName = OSSymbol::withCStringNoCopy ("ARM architectural secondary CPU");
    if (cpuName == nullptr) { return false; }
    retain ();
    __atomic_store_n (&gPending[logicalId], this, __ATOMIC_RELEASE);
    if (gBootRegistered != 0) { drainPending (); }
    return true;
  } else {
    uint64_t bootMpidr;
    __asm__ volatile ("mrs %0, mpidr_el1" : "=r" (bootMpidr));
    armcpu_boot_mpidr = static_cast<uint32_t> (bootMpidr);
    if ((!skipGic && !prepareGic ()) || !IOCPU::start (provider)) { return false; }
    // Platform sleep: the hook goes in only with the switch on and a PSCI conduit to turn cores off; otherwise ml_arm_sleep keeps its
    // own path and the system keeps its sleep-disabled default.
    unsigned sleep = 0;
    PE_parse_boot_argn ("platform-sleep", &sleep, sizeof (sleep));
    unsigned wakeAfter = 0;
    PE_parse_boot_argn ("platform-sleep-wake-after", &wakeAfter, sizeof (wakeAfter));
    gSleepWakeAfterS = wakeAfter;
    if (sleep == 1 && &arm64_platform_sleep_hook && !skipGic && psciConduit (&gSleepHvc)) {
      gSleepEnabled = true;
      arm64_platform_sleep_hook = &armcpuPlatformSleep;
      // PSCI 1.0 OSI mode (PSCI_SET_SUSPEND_MODE = 0x8400000F, mode=1) MUST be set
      // on CPU0 before secondary CPUs are brought online (required for SM8850P SS3 0x0200C354).
      unsigned wantOsi = 1;
      PE_parse_boot_argn ("platform-sleep-osi", &wantOsi, sizeof (wantOsi));
      if (wantOsi != 0) {
        const int32_t pver = static_cast<int32_t> (psciCall (gSleepHvc, 0x84000000ULL, 0, 0, 0));
        if (pver >= 0x10000 && static_cast<int32_t> (psciCall (gSleepHvc, 0x8400000aULL, 0x8400000fULL, 0, 0)) == 0) {
          armcpu_psci_osi_rc = static_cast<int32_t> (psciCall (gSleepHvc, 0x8400000fULL, 1ULL, 0, 0));
        } else {
          armcpu_psci_osi_rc = -1;
        }
      }
      unsigned sleepPsci = 0;
      PE_parse_boot_argn ("platform-sleep-psci", &sleepPsci, sizeof (sleepPsci));
      if (sleepPsci == ARMCPU_KAANAPALI_SS3) {
        gSleepPsciState = sleepPsci;
        armcpu_sleep_deep[ArmcpuDeepState] = sleepPsci;
      } else if (sleepPsci != 0) {
        gSleepDeep = static_cast<struct ArmcpuSleepDeepContext *> (IOMallocZero (sizeof (struct ArmcpuSleepDeepContext)));
        if (gSleepDeep != nullptr) {
          gSleepResetEntry = static_cast<uint64_t> (ml_static_vtop (reinterpret_cast<vm_offset_t> (LowResetVectorBase)));
          gSleepPsciState = sleepPsci;
          armcpu_sleep_deep[ArmcpuDeepState] = sleepPsci;
        }
      }
    }
  }
  cpuName = OSSymbol::withCStringNoCopy ("ARM architectural boot CPU");
  if (cpuName == nullptr) { return false; }
  ml_processor_info_t info = {};
  info.cpu_id = this;
  info.phys_id = physical;
  info.log_id = logicalId;
  info.cluster_id = static_cast<uint32_t> (ml_get_cluster_number (physical));
  info.cluster_type = clusterType (physical);
  info.powergate_latency = gIdleLatencyNs;
  if (gStats) { info.processor_idle = &ArmCpu::idleNotify; }
  __atomic_fetch_or (&gCoreSeen, 1U << (logicalId & 7), __ATOMIC_RELEASE);
  setCPUNumber (info.log_id);
  unsigned smp = 0;
  PE_parse_boot_argn ("smp", &smp, sizeof (smp));
  gSmpWanted = smp != 0;
  unsigned remote = 0;
  PE_parse_boot_argn ("smp-gic", &remote, sizeof (remote));
  gRemoteGic = remote != 0;
  armcpu_smp_requested = gSmpWanted ? 1 : 0;
  unsigned cpuCount = static_cast<unsigned> (ml_get_max_cpu_number ()) + 1;
  controller = new IOCPUInterruptController;
  if ((controller == nullptr) || (controller->initCPUInterruptController (cpuCount, 1) != kIOReturnSuccess)) {
    panic ("ArmCpu: CPU interrupt controller allocation failed");
  }
  controller->registerCPUInterruptController ();
  controller->enableCPUInterrupt (this);
  if (controller->registerInterrupt (provider, logicalId, this, &ArmCpu::dispatch, nullptr) != kIOReturnSuccess) {
    panic ("ArmCpu: CPU IRQ action registration failed");
  }
  gController = controller;
  // Newer kernels boot the processor from ml_processor_register, which calls initCPU and enables the GIC and
  // timer; the handler above must already be installed. Older kernels leave initCPU to the driver.
  perfmon_interrupt_handler_func pmi = nullptr;
  kern_return_t status = ml_processor_register (&info, &machProcessor, &ipi_handler, &pmi);
  if (status != KERN_SUCCESS) { panic ("ArmCpu: CPU %u registration failed: %d", logicalId, status); }
  armcpu_registered = 1;
  printf ("[ArmCpu] registered cpu=%u bootInit=%d\n", logicalId, bootInitialized);
  if (!bootInitialized) { initCPU (true); }
  installBaldurRestart ();
  publishBootControl (kIOReturnNotReady, UINT32_MAX);
  IORegistryEntry::setProperty ("BaldurBootControlVersion", 1ULL, 32);
  registerService ();
  __atomic_store_n (&gBootRegistered, 1U, __ATOMIC_RELEASE);
  drainPending ();
  return true;
}

void ArmCpu::drainPending (void)
{
  for (unsigned id = 1; id < ARMCPU_SMP_SLOTS; id++) {
    ArmCpu *cpu = __atomic_exchange_n (&gPending[id], static_cast<ArmCpu *> (nullptr), __ATOMIC_ACQ_REL);
    if (cpu != nullptr) { cpu->finishSecondary (); }
  }
}

bool ArmCpu::finishSecondary (void)
{
  dist = gDist;
  redistBase = gFrames;
  redistSize = gFramesSize;
  if (gRemoteGic && !wakeRedistributor (false)) { armcpu_smp_fail[logicalId] = 3; return false; }
  ml_processor_info_t info = {};
  info.cpu_id = this;
  info.phys_id = static_cast<uint32_t> (affinity);
  info.log_id = logicalId;
  info.cluster_id = static_cast<uint32_t> (ml_get_cluster_number (static_cast<uint32_t> (affinity)));
  info.cluster_type = clusterType (static_cast<uint32_t> (affinity));
  info.powergate_latency = gIdleLatencyNs;
  if (gStats) { info.processor_idle = &ArmCpu::idleNotify; }
  __atomic_fetch_or (&gCoreSeen, 1U << (logicalId & 7), __ATOMIC_RELEASE);
  perfmon_interrupt_handler_func pmi = nullptr;
  kern_return_t status = ml_processor_register (&info, &machProcessor, &ipi_handler, &pmi);
  if (status != KERN_SUCCESS) { armcpu_smp_fail[logicalId] = 4; return false; }
  setCPUNumber (info.log_id);
  armcpu_smp_step[logicalId] = 2;
  setCPUState (kIOCPUStateUninitalized);
  registerService ();
  startSecondary ();
  return true;
}

// PSCI conduit comes from the /psci node of the device tree ("smc" or "hvc"); no default is assumed.
static bool psciConduit (bool *hvc)
{
  IORegistryEntry *psci = IORegistryEntry::fromPath ("/psci", gIODTPlane);
  if (psci == nullptr) { return false; }
  OSData *method = OSDynamicCast (OSData, psci->getProperty ("method"));
  bool ok = false;
  if (method != nullptr && method->getLength () == 4 && memcmp (method->getBytesNoCopy (), "smc", 4) == 0) {
    *hvc = false; ok = true;
  } else if (method != nullptr && method->getLength () == 4 && memcmp (method->getBytesNoCopy (), "hvc", 4) == 0) {
    *hvc = true; ok = true;
  }
  psci->release ();
  return ok;
}

// The callee may change x0 to x17 (SMC calling convention): x0 to x3 carry results, the others are scratch.
struct SmcccResult { uint64_t x0, x1, x2, x3; };
static inline SmcccResult smcccCall (bool hvc, uint64_t function, uint64_t a, uint64_t b, uint64_t c)
{
  register uint64_t x0 __asm__ ("x0") = function;
  register uint64_t x1 __asm__ ("x1") = a;
  register uint64_t x2 __asm__ ("x2") = b;
  register uint64_t x3 __asm__ ("x3") = c;
  if (hvc) {
    __asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
  } else {
    __asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
  }
  return { x0, x1, x2, x3 };
}

static int64_t psciCall (bool hvc, uint64_t function, uint64_t a, uint64_t b, uint64_t c)
{
  return static_cast<int64_t> (smcccCall (hvc, function, a, b, c).x0);
}

struct BaldurHypervisor {
  uint64_t el, pfr;
  bool hvc, conduit, gunyah, hasRm;
  SmcccResult uid, api, area;
  BaldurRmInfo rm;
};

static void queryHypervisor (BaldurHypervisor &h)
{
  auto &el = h.el, &pfr = h.pfr;
  auto &hvc = h.hvc, &conduit = h.conduit, &gunyah = h.gunyah, &hasRm = h.hasRm;
  auto &uid = h.uid, &api = h.api, &area = h.area;
  area.x0 = ~0ULL;
  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (el));
  __asm__ volatile ("mrs %0, ID_AA64PFR0_EL1" : "=r" (pfr));
  el = (el >> 2) & 3;
  conduit = psciConduit (&hvc);
  if (el == 1 && conduit) {
    uid = smcccCall (hvc, 0x8600ff01U, 0, 0, 0);
  }
  // SMCCC returns the 16 UUID bytes as four little-endian 32-bit words.
  gunyah = (uint32_t)uid.x0 == 0xcd8fd5c1U && (uint32_t)uid.x1 == 0xdb5f53a4U &&
                      (uint32_t)uid.x2 == 0x36ce6592U && (uint32_t)uid.x3 == 0x145f3d67U;
  if (gunyah) {
    api = smcccCall (true, 0xc6008000U, 0, 0, 0);
  }
  if (gunyah && (api.x0 & 0x7fffU) == 1) {
    // The vendor info area belongs to this VM. The bootloader need not
    // forward /hypervisor if the RM endpoint is described here.
    area = smcccCall (true, 0xc600806aU, 0, 0, 0);
    if (area.x0 == 0 && area.x1 && area.x2 >= 16 && area.x2 <= 0x100000 &&
        area.x1 <= UINT64_MAX - area.x2) {
      OSSharedPtr<IOMemoryDescriptor> memory (IOMemoryDescriptor::withPhysicalAddress (
          area.x1, area.x2, kIODirectionIn), OSNoRetain);
      if (memory) {
        OSSharedPtr<IOMemoryMap> map (memory->map (kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache), OSNoRetain);
        if (map && map->getLength () >= area.x2) {
          hasRm = baldur_gunyah_rm_info (reinterpret_cast<const uint32_t *> (map->getVirtualAddress ()),
                                         area.x2, &h.rm);
        }
      }
    }
  }
}

// Read-only vendor identification. Unlike /defaults/vmm-present this is
// supplied by the running hypervisor. The guest cannot infer ownership
// of EL2 or permission to create VMs from the feature ID register.
extern "C" size_t baldur_hypervisor_status (char *b, size_t cap)
{
  if (!b || !cap) return 0;
  BaldurHypervisor h = {};
  queryHypervisor (h);
  const auto &el = h.el, &pfr = h.pfr;
  const auto &hvc = h.hvc, &conduit = h.conduit, &gunyah = h.gunyah, &hasRm = h.hasRm;
  const auto &uid = h.uid, &api = h.api, &area = h.area;
  const auto &rm = h.rm;
  IORegistryEntry *hyp = IORegistryEntry::fromPath ("/hypervisor", gIODTPlane);
  bool dt = hyp != nullptr;
  if (hyp) hyp->release ();
  int n = snprintf (b, cap, "el=%u pfr_el2=%x psci=%s dt_hypervisor=%u "
                    "uid=%08x/%08x/%08x/%08x gunyah=%u api=%u variant=%x raw=%llx features=%llx/%llx/%llx"
                    " info_rc=%d info_bytes=%llu rm=%u irq=%u/%u tx=%ux%u rx=%ux%u",
                    (unsigned)el, (unsigned)((pfr >> 8) & 15), !conduit ? "unknown" : (hvc ? "hvc" : "smc"),
                    dt ? 1U : 0U, (unsigned)uid.x0, (unsigned)uid.x1, (unsigned)uid.x2, (unsigned)uid.x3,
                    gunyah ? 1U : 0U, (unsigned)(api.x0 & 0x3fff), (unsigned)(api.x0 >> 56),
                    api.x0, api.x1, api.x2, api.x3, (int)area.x0, area.x0 == 0 ? area.x2 : 0ULL,
                    hasRm ? 1U : 0U, rm.tx_irq, rm.rx_irq, rm.tx_depth, rm.tx_size, rm.rx_depth, rm.rx_size);
  return n <= 0 ? 0 : ((size_t)n < cap ? (size_t)n : cap - 1);
}

// The Gunyah message queue ABI takes a guest virtual buffer, with PUSH
// for the last request fragment. Only the RM endpoints from
// this VM's info area are used. There is no generic user hypercall path.
static SmcccResult rmTransfer (bool send, uint64_t channel, void *buffer, size_t bytes, bool push)
{
  const auto address = reinterpret_cast<uintptr_t> (buffer);
  register uint64_t x0 __asm__ ("x0") = send ? 0xc600801bU : 0xc600801cU;
  register uint64_t x1 __asm__ ("x1") = channel;
  register uint64_t x2 __asm__ ("x2") = send ? bytes : address;
  register uint64_t x3 __asm__ ("x3") = send ? address : bytes;
  register uint64_t x4 __asm__ ("x4") = send && push ? 1 : 0;
  register uint64_t x5 __asm__ ("x5") = 0;
  __asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5)
                    : : "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
  return { x0, x1, x2, x3 };
}

extern "C" IOReturn armcpu_spi_attach (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *);

// The RM information area supplies an absolute GIC INTID. As with other
// SPIs this registration lives until shutdown. The ISR only publishes a
// sequence and wakes a waiter. The serialized caller drains the RX queue.
static uint32_t rmRxSequence;
static struct {
  uint32_t intid, route, ticket;
  uint32_t waits, races, timeouts;
  bool enabled;
} rmRx;

static void rmRxSignal (void *)
{
  __atomic_fetch_add (&rmRxSequence, 1U, __ATOMIC_RELEASE);
  thread_wakeup (reinterpret_cast<event_t> (&rmRxSequence));
}

static void rmRxBegin (const BaldurRmInfo &rm, bool poll)
{
  rmRx.waits = rmRx.races = rmRx.timeouts = 0;
  rmRx.enabled = false;
  if (poll || rm.rx_irq < 32 || rm.rx_irq >= 1020 || rm.rx_irq == rm.tx_irq) return;
  if (!rmRx.intid) {
    if (armcpu_spi_attach (rm.rx_irq, true, rmRxSignal, nullptr, &rmRx.route, nullptr)) return;
    rmRx.intid = rm.rx_irq;
  }
  rmRx.enabled = rmRx.intid == rm.rx_irq && (rmRx.route & 6U) == 6U;
}

static int rmQueue (bool send, uint64_t channel, void *data, size_t bytes, size_t *received, bool push)
{
  // Sample before MSGQ_RECV so an edge between the empty result and
  // registration of the wait cannot be lost.
  if (!send && rmRx.enabled) rmRx.ticket = __atomic_load_n (&rmRxSequence, __ATOMIC_ACQUIRE);
  const auto response = rmTransfer (send, channel, data, bytes, push);
  *received = response.x1;
  return static_cast<int> (response.x0);
}

// Each proxy can signal WFI completion before the next poll. SPI
// registrations live until shutdown. The ISR only sees this static
// sequence, never the transaction or the worker that may have exited.
extern "C" IOReturn armcpu_spi_mask (uint32_t intid, bool masked);
struct RmVcpuSource {
  uint32_t intid, route, sequence;
};
static RmVcpuSource rmSources[2];
static bool rmWakeEnabled = true;

// Read or changed under gBaldurRmLock.
extern "C" int baldur_vm_wake_irq (int value)
{
  if (value >= 0) rmWakeEnabled = value != 0;
  return rmWakeEnabled ? 1 : 0;
}

static void rmVcpuSignal (void *context)
{
  auto *seq = static_cast<uint32_t *> (context);
  __atomic_fetch_add (seq, 1U, __ATOMIC_RELEASE);
  thread_wakeup (reinterpret_cast<event_t> (seq));
}

static void rmVcpuRoute (BaldurVcpuTiming &t, bool enable)
{
  if (!enable) {
    if (t.signal) {
      armcpu_spi_mask (t.virq, true);
      t.irqs = __atomic_load_n (t.signal, __ATOMIC_ACQUIRE) - t.irqs;
      t.signal = nullptr;
    }
    return;
  }
  if (!rmWakeEnabled || !t.virq ||
      (t.virq >= kIpiSpiBase && t.virq < kIpiSpiBase + 8U)) return;
  // Match by interrupt rather than by CPU so a change in RM ordering
  // reuses the existing exclusive route. Never grow beyond two slots.
  RmVcpuSource *source = nullptr;
  for (auto &s : rmSources) {
    if (s.intid == t.virq) { source = &s; break; }
    if (!s.intid && !source) source = &s;
  }
  if (!source) return;
  if (!source->intid) {
    if (armcpu_spi_attach (t.virq, true, rmVcpuSignal, &source->sequence, &source->route, nullptr)) return;
    source->intid = t.virq;
  } else if (armcpu_spi_mask (t.virq, false)) return;
  t.route = source->route;
  if ((t.route & 6U) != 6U) { armcpu_spi_mask (t.virq, true); return; }
  t.signal = &source->sequence;
  t.irqs = __atomic_load_n (t.signal, __ATOMIC_ACQUIRE);
}

static void rmVcpuRoutes (BaldurVcpuTiming &primary, BaldurVcpuTiming *secondary, bool enable)
{
  rmVcpuRoute (primary, enable);
  if (secondary) rmVcpuRoute (*secondary, enable);
}

static void rmVcpuWait (BaldurVcpuTiming &t, uint32_t before, uint32_t ns)
{
  if (!ns) return;
  const event_t event = t.signal ? reinterpret_cast<event_t> (t.signal) : reinterpret_cast<event_t> (&t);
  if (assert_wait_timeout (event, THREAD_UNINT, ns, 1) != THREAD_WAITING) return;
  if (t.signal && __atomic_load_n (t.signal, __ATOMIC_ACQUIRE) != before) {
    ++t.races;
    clear_wait (current_thread (), THREAD_AWAKENED);
    return;
  }
  if (thread_block (THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) ++t.timeouts;
  else ++t.wakes;
}

// Donate this timeslice to one proxy vCPU supplied by RM. No MMIO
// emulation or caller-supplied resume registers.
static int rmVcpuRun (uint64_t cap, uint32_t *state, BaldurVcpuTiming *timing)
{
  // Sample before HVC. An edge before wait registration must not be lost.
  const uint32_t before = timing->signal ? __atomic_load_n (timing->signal, __ATOMIC_ACQUIRE) : 0;
  register uint64_t x0 __asm__ ("x0") = 0xc6008065U;
  register uint64_t x1 __asm__ ("x1") = cap;
  register uint64_t x2 __asm__ ("x2") = 0;
  register uint64_t x3 __asm__ ("x3") = 0;
  register uint64_t x4 __asm__ ("x4") = 0;
  register uint64_t x5 __asm__ ("x5") = 0;
  __asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5)
                    : : "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
  *state = static_cast<uint32_t> (x1);
  if (x0 == 0) {
    if (*state == 1) ++timing->waitIrq;
    if (*state == 3) ++timing->blocked;
    if (timing->waitInRun (*state)) {
      const uint32_t ns = *state == 8 ? timing->delayNs (x4, counter (), gCounterHz) : 1000000U;
      rmVcpuWait (*timing, before, ns);
    }
  }
  return static_cast<int> (x0);
}

static void rmFree (BaldurGuestRam *ram)
{
  auto *mem = static_cast<IOBufferMemoryDescriptor *> (ram->owner);
  mem->complete (kIODirectionInOut);
  mem->release ();
  *ram = {};
}

static int rmAllocate (BaldurGuestRam *ram, size_t size)
{
  IOOptionBits flags = static_cast<IOOptionBits> (kIODirectionInOut) |
                       static_cast<IOOptionBits> (kIOMemoryMapperNone) |
                       static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous);
  auto *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask (
      kernel_task, flags, size, ((1ULL << 40) - 1) & ~0x3fffULL);
  if (!mem) return ENOMEM;
  if (mem->prepare (kIODirectionInOut) != kIOReturnSuccess) {
    mem->release ();
    return ENOMEM;
  }
  IOByteCount len = 0;
  ram->owner = mem;
  ram->data = static_cast<uint8_t *> (mem->getBytesNoCopy ());
  ram->pa = mem->getPhysicalSegment (0, &len, kIOMemoryMapperNone);
  if (!ram->data || !ram->pa || len < size || (ram->pa & 0x3fff)) {
    rmFree (ram);
    return ENOMEM;
  }
  return 0;
}

static void rmPause (bool receive)
{
  if (!receive || !rmRx.enabled) { IOSleep (1); return; }
  ++rmRx.waits;
  const event_t ev = reinterpret_cast<event_t> (&rmRxSequence);
  // A missed edge or an unavailable route retains the old 1 ms retry.
  if (assert_wait_timeout (ev, THREAD_UNINT, 1, NSEC_PER_MSEC) != THREAD_WAITING) return;
  if (__atomic_load_n (&rmRxSequence, __ATOMIC_ACQUIRE) != rmRx.ticket) {
    ++rmRx.races;
    clear_wait (current_thread (), THREAD_AWAKENED);
    return;
  }
  if (thread_block (THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) ++rmRx.timeouts;
}
static void rmSecondaryThread (void *context, wait_result_t)
{
  auto *peer = static_cast<BaldurRmSecondary *> (context);
  peer->execute (rmVcpuRun, rmPause);
  thread_terminate (current_thread ());
}

static int rmStartSecondary (BaldurRmSecondary *peer)
{
  thread_t worker;
  if (kernel_thread_start (&rmSecondaryThread, peer, &worker) != KERN_SUCCESS) return EAGAIN;
  thread_deallocate (worker);
  return 0;
}

static BaldurRmProbe rmProbe;
static BaldurLinuxPool rmPool = {true, false, {}};

// Called with gBaldurRmLock held. In-flight regions are owned by the
// transaction, never by the pool, even while awaiting a deferred reply.
extern "C" int baldur_vm_pool (int value)
{
  if (value >= 0) rmPool.set (value != 0, rmFree);
  return rmPool.enabled ? 1 : 0;
}

static uint64_t rmNowUs ()
{
  uint64_t ns;
  absolutetime_to_nanoseconds (mach_absolute_time (), &ns);
  return ns / 1000U;
}

static int rmInvoke (int mode, char *b, size_t cap, BaldurVmJob *job)
{
  if (!b || !cap) return EINVAL;
  BaldurHypervisor h = {};
  queryHypervisor (h);
  const auto &rm = h.rm;
  if (!h.hasRm || rm.tx == rm.rx || !rm.tx_depth || !rm.rx_depth ||
      rm.tx_size < 52 || rm.rx_size != 240) {
    snprintf (b, cap, "mode=%d step=endpoint rc=%d held=%u pinned=%u", mode, ENODEV,
              rmProbe.released ? 0U : rmProbe.guest, rmProbe.ram.owner ? 1U : 0U);
    return ENODEV;
  }
  const BaldurRmOps ops = { rmQueue, rmVcpuRun, rmAllocate, rmFree, cleanToMemory, rmPause, rmNowUs, &rmPool, rmStartSecondary, rmVcpuRoutes };
  rmRxBegin (rm, job && (job->in.flags & BALDUR_VM_POLL));
  const uint32_t before = __atomic_load_n (&rmRxSequence, __ATOMIC_ACQUIRE);
  const bool vote = job && !(job->in.flags & BALDUR_VM_NO_FLOOR) &&
                    (__atomic_load_n (&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U);
  if (vote) baldur_cpufreq_vm (true);
  const int rc = rmProbe.execute (ops, rm, mode, b, cap, job);
  if (vote) baldur_cpufreq_vm (false);
  const size_t used = strnlen (b, cap);
  if (used < cap) {
    using P = BaldurRmProbe;
    const auto *us = rmProbe.phaseUs;
    const auto &t = rmProbe.timing;
    const auto &p = rmProbe.peer.timing;
    snprintf (b + used, cap - used, " rx_intid=%u rx_route=%x rx_irqs=%u rx_wait=%u rx_race=%u rx_to=%u"
              " vm_floor=%u id_us=%u prep_us=%u share_us=%u config_us=%u init_us=%u start_us=%u"
              " run_us=%u exit_us=%u reset_us=%u reclaim_us=%u release_us=%u"
              " timer=%u/%u/%u wait_irq=%u blocked=%u timer1=%u/%u/%u wait_irq1=%u blocked1=%u"
              " vcpu_irq=%u/%x/%u/%u/%u/%u vcpu_irq1=%u/%x/%u/%u/%u/%u",
              rmRx.enabled ? rmRx.intid : 0U, rmRx.route,
              __atomic_load_n (&rmRxSequence, __ATOMIC_ACQUIRE) - before,
              rmRx.waits, rmRx.races, rmRx.timeouts, vote ? 1U : 0U,
              us[P::Query] + us[P::Allocate], rmProbe.prepareUs, us[P::Share] - rmProbe.prepareUs,
              us[P::Configure], us[P::Init], us[P::Resources] + us[P::Start], us[P::Run],
              us[P::WaitExit] + us[P::Stop] + us[P::WaitStop], us[P::Reset] + us[P::WaitReset],
              us[P::Reclaim], us[P::Release],
              t.timed, t.expired, t.shortened, t.waitIrq, t.blocked,
              p.timed, p.expired, p.shortened, p.waitIrq, p.blocked,
              t.virq, t.route, t.irqs, t.wakes, t.races, t.timeouts,
              p.virq, p.route, p.irqs, p.wakes, p.races, p.timeouts);
  }
  return rc;
}

extern "C" int baldur_rm_probe (int mode, char *b, size_t cap)
{
  if (mode < 1 || mode > 7) return EINVAL;
  return rmInvoke (mode, b, cap, nullptr);
}

// All calls share gBaldurRmLock. Retain a kernel-owned copy across a
// pending RM reply. Only an identical retry may collect the result.
extern "C" int baldur_vm_run (const BaldurVmRequest *in, BaldurVmReply *out, char *b, size_t cap)
{
  static BaldurVmJob job;
  if (!in || !out || !b || !cap || !baldur_vm_valid (*in)) return EINVAL;
  if (rmProbe.phase != BaldurRmProbe::Idle) {
    if (rmProbe.mode != 8 || memcmp (&job.in, in, sizeof (*in))) return EBUSY;
  } else {
    memcpy (&job.in, in, sizeof (*in));
  }
  const int rc = rmInvoke (8, b, cap, &job);
  if (rmProbe.phase == BaldurRmProbe::Idle) {
    if (!rc) memcpy (out, &job.out, sizeof (*out));
    memset (&job, 0, sizeof (job));
  }
  return rc;
}

// A pending operation owns the original request until VMID release. The
// same lock as baldur_vm_run serializes its lifetime and exact retries.
extern "C" int baldur_linux_run (uint8_t **packet, size_t bytes, BaldurVmReply *out,
                                  char *b, size_t cap)
{
  static BaldurVmJob job;
  static uint8_t *saved;
  if (!packet || !*packet || !out || !b || !cap || bytes < sizeof (BaldurLinuxRequest)) return EINVAL;
  const auto &in = *reinterpret_cast<const BaldurLinuxRequest *> (*packet);
  if (in.imageBytes != bytes - sizeof (in) || in.inputBytes > BALDUR_LINUX_INPUT) return EINVAL;
  if (rmProbe.phase != BaldurRmProbe::Idle) {
    if (rmProbe.mode != 9 || !saved || job.in.imageBytes != in.imageBytes ||
        memcmp (saved, *packet, bytes)) return EBUSY;
  } else {
    job.in.version = in.version;
    job.in.flags = in.flags;
    job.in.inputBytes = in.inputBytes;
    job.in.imageBytes = in.imageBytes;
    memcpy (job.in.input, in.input, in.inputBytes);
    job.linuxImage = *packet + sizeof (in);
    if (!baldur_linux_valid (job)) {
      memset (&job, 0, sizeof (job));
      return EINVAL;
    }
    saved = *packet;
    *packet = nullptr;
  }
  const int rc = rmInvoke (9, b, cap, &job);
  if (rmProbe.phase == BaldurRmProbe::Idle) {
    if (!rc) memcpy (out, &job.out, sizeof (*out));
    IOFreeData (saved, bytes);
    saved = nullptr;
    memset (&job, 0, sizeof (job));
  }
  return rc;
}

extern "C" int (*baldur_c4_wait) (unsigned) __attribute__((weak_import));

static uint32_t c4Ready;
static uint32_t c4On;
static uint32_t c4Auto;
static uint32_t c4Mask = 0xFEU; // R171: CPU 1..7 verified C4 mask (CPU0 kept WFI for SPI + anti-CL5/SS3 safety); override via baldur-psci-c4-mask or hw.baldur_psci_c4_mask

static bool c4Hvc;

static int32_t c4Feat = -1;
static int32_t c4Last;

static uint64_t c4Min[2];
static uint64_t c4Calls[8];
static uint64_t c4Returns[8];
static uint64_t c4Errors;

static int c4Wait (unsigned cpu)
{
  const uint32_t mask = __atomic_load_n (&c4Mask, __ATOMIC_ACQUIRE);
  if (!__atomic_load_n (&c4On, __ATOMIC_ACQUIRE) ||
      cpu >= 8 ||
      !(mask & (1U << cpu)) ||
      ml_is_quiescing ()) {
    return 0;
  }

  uint64_t ctl, at, daif, group, pmr, pending;
  __asm__ volatile (
    "isb\n\t"
    "mrs %0, cntv_ctl_el0\n\t"
    "mrs %1, cntv_cval_el0\n\t"
    "mrs %2, daif\n\t"
    "mrs %3, icc_igrpen1_el1\n\t"
    "mrs %4, icc_pmr_el1\n\t"
    "mrs %5, icc_hppir1_el1"
    : "=r" (ctl), "=r" (at), "=r" (daif), "=r" (group), "=r" (pmr), "=r" (pending)
    :
    : "memory"
  );

  /*
   * ENABLE=1, IMASK=0, ISTATUS=0.
   * IRQ masked at the normal XNU idle site.
   * Group 1 and SGI/PPI priorities admitted, no pending IRQ.
   */
  if ((ctl & 7U) != 1 ||
      !(daif & 0x80U) ||
      !(group & 1U) ||
      (pmr & 255U) <= 0x80U ||
      (pending & 0xffffffU) != 1023) {
    return 0;
  }

  uint64_t now = counter ();
  if (at <= now ||
      at == UINT64_MAX ||
      at - now < c4Min[cpu >= 6] ||
      !__atomic_load_n (&c4On, __ATOMIC_ACQUIRE)) {
    return 0;
  }

  __atomic_fetch_add (&c4Calls[cpu], 1ULL, __ATOMIC_RELAXED);
  __asm__ volatile ("dsb sy" ::: "memory");

  int32_t rc = static_cast<int32_t> (psciCall (c4Hvc, 0xc4000001ULL, 4ULL, 0, 0));
  __asm__ volatile ("isb" ::: "memory");

  if (rc) {
    __atomic_store_n (&c4Last, rc, __ATOMIC_RELAXED);
    __atomic_fetch_add (&c4Errors, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n (&c4Auto, 0U, __ATOMIC_RELEASE);
    __atomic_store_n (&c4On, 0U, __ATOMIC_RELEASE);
  } else {
    __atomic_fetch_add (&c4Returns[cpu], 1ULL, __ATOMIC_RELAXED);
  }

  /*
   * Even on a rejected PSCI call, exit this idle attempt.
   * Subsequent entries fall back to WFI.
   */
  return 1;
}

extern "C" void baldur_c4_prepare (void)
{
  if (&baldur_c4_wait == nullptr ||
      !__atomic_load_n (&gBootRegistered, __ATOMIC_ACQUIRE) ||
      !armcpu_gic_ready ||
      gSpiIpi ||
      gIpiSgi != 1 ||
      !gCounterHz ||
      !psciConduit (&c4Hvc)) {
    return;
  }

  int32_t ver = static_cast<int32_t> (psciCall (c4Hvc, 0x84000000U, 0, 0, 0));
  if (ver < 0x10000) { return; }

  c4Feat = static_cast<int32_t> (psciCall (c4Hvc, 0x8400000aU, 0xc4000001U, 0, 0));
  if (c4Feat < 0) { return; }

  uint32_t boot = 0;
  uint32_t autoBoot = 1;
  uint32_t mask = 0xFEU;
  PE_parse_boot_argn ("baldur-psci-c4", &boot, sizeof (boot));
  PE_parse_boot_argn ("baldur-psci-c4-auto", &autoBoot, sizeof (autoBoot));
  PE_parse_boot_argn ("baldur-psci-c4-mask", &mask, sizeof (mask));
  if (!mask || (mask & ~0xffU)) { return; }

  c4Min[0] = (gCounterHz * 560ULL + 999999ULL) / 1000000ULL;
  c4Min[1] = (gCounterHz * 686ULL + 999999ULL) / 1000000ULL;

  __atomic_store_n (&c4Mask, mask, __ATOMIC_RELEASE);
  __atomic_store_n (&baldur_c4_wait, &c4Wait, __ATOMIC_RELEASE);
  __atomic_store_n (&c4Auto, (boot == 0 && autoBoot != 0) ? 1U : 0U, __ATOMIC_RELEASE);
  __atomic_store_n (&c4On, boot == 1 ? 1U : 0U, __ATOMIC_RELEASE);
  __atomic_store_n (&c4Ready, 1U, __ATOMIC_RELEASE);
}

extern "C" int baldur_c4_get (void)
{
  return static_cast<int> (__atomic_load_n (&c4On, __ATOMIC_ACQUIRE));
}

extern "C" int baldur_c4_set (int mode)
{
  if (static_cast<unsigned> (mode) > 1U) { return EINVAL; }
  if (!__atomic_load_n (&c4Ready, __ATOMIC_ACQUIRE)) { return mode ? ENOTSUP : 0; }
  __atomic_store_n (&c4Auto, 0U, __ATOMIC_RELEASE);
  __atomic_store_n (&c4On, static_cast<uint32_t> (mode), __ATOMIC_RELEASE);
  return 0;
}

extern "C" int baldur_c4_auto_get (void)
{
  return static_cast<int> (__atomic_load_n (&c4Auto, __ATOMIC_ACQUIRE));
}

extern "C" int baldur_c4_auto_set (int mode)
{
  if (static_cast<unsigned> (mode) > 1U) { return EINVAL; }
  if (!__atomic_load_n (&c4Ready, __ATOMIC_ACQUIRE)) { return mode ? ENOTSUP : 0; }
  if (mode && __atomic_load_n (&c4Errors, __ATOMIC_ACQUIRE) != 0ULL) { return EIO; }
  __atomic_store_n (&c4Auto, static_cast<uint32_t> (mode), __ATOMIC_RELEASE);
  if (!mode) {
    __atomic_store_n (&c4On, 0U, __ATOMIC_RELEASE);
  }
  return 0;
}

extern "C" void baldur_c4_auto_update (bool screen_off, bool low_power)
{
  if (!__atomic_load_n (&c4Ready, __ATOMIC_ACQUIRE) ||
      !__atomic_load_n (&c4Auto, __ATOMIC_ACQUIRE) ||
      __atomic_load_n (&c4Errors, __ATOMIC_ACQUIRE) != 0ULL) {
    return;
  }
  const uint32_t want = (screen_off || low_power) ? 1U : 0U;
  if (__atomic_load_n (&c4On, __ATOMIC_RELAXED) != want) {
    __atomic_store_n (&c4On, want, __ATOMIC_RELEASE);
  }
}

extern "C" uint32_t baldur_c4_mask_get (void)
{
  return __atomic_load_n (&c4Mask, __ATOMIC_ACQUIRE);
}

extern "C" int baldur_c4_mask_set (uint32_t mask)
{
  if (!mask || (mask & ~0xffU)) { return EINVAL; }
  if (__atomic_load_n (&c4On, __ATOMIC_ACQUIRE) != 0U) { return EBUSY; }
  __atomic_store_n (&c4Mask, mask, __ATOMIC_RELEASE);
  return 0;
}

extern "C" size_t baldur_c4_stats (char *b, size_t cap)
{
  if (!b || !cap) { return 0; }

  uint32_t ready = __atomic_load_n (&c4Ready, __ATOMIC_ACQUIRE);
  uint32_t mask = __atomic_load_n (&c4Mask, __ATOMIC_ACQUIRE);

  int k = snprintf (
    b, cap,
    " c4_ready=%u c4=%d c4_auto=%d mask=0x%x feat=%d errors=%llu last=%d",
    ready,
    baldur_c4_get (),
    baldur_c4_auto_get (),
    ready ? mask : 0U,
    ready ? c4Feat : -1,
    static_cast<unsigned long long> (__atomic_load_n (&c4Errors, __ATOMIC_RELAXED)),
    __atomic_load_n (&c4Last, __ATOMIC_RELAXED)
  );

  if (k < 0) { return 0; }
  size_t n = static_cast<size_t> (k);

  for (unsigned c = 0; c < 8 && n < cap; c++) {
    k = snprintf (
      b + n, cap - n,
      " c%u=%llu/%llu",
      c,
      static_cast<unsigned long long> (__atomic_load_n (&c4Calls[c], __ATOMIC_RELAXED)),
      static_cast<unsigned long long> (__atomic_load_n (&c4Returns[c], __ATOMIC_RELAXED))
    );
    if (k < 0) { break; }
    n += static_cast<size_t> (k);
  }

  return n < cap ? n : cap - 1;
}

// halt_all_cpus() spins if the platform returns. The firmware call belongs
// at the end of XNU's normal shutdown sequence, never in the request path.
// Resolve the conduit while the registry is available. No locks, I/O or
// sleeps in the callback. Preserve panic hang/debug behaviour.
static bool gRestartHvc;
static bool gSystemOffReady;
static constexpr uint32_t kBaldurSystemOff   = 0x84000008U;
static constexpr uint32_t kBaldurSystemReset = 0x84000009U;

static int baldurRestart (unsigned type)
{
  if (type == kPERestartCPU) {
    __asm__ volatile ("dsb sy" ::: "memory");
    (void)psciCall (gRestartHvc, kBaldurSystemReset, 0, 0, 0);
    return -1; // PSCI SYSTEM_RESET must not return on success.
  }
  if ((type == kPEHaltCPU || type == kPEUPSDelayHaltCPU) &&
      __atomic_load_n (&gSystemOffReady, __ATOMIC_ACQUIRE)) {
    __asm__ volatile ("dsb sy" ::: "memory");
    (void)psciCall (gRestartHvc, kBaldurSystemOff, 0, 0, 0);
    return -1; // PSCI SYSTEM_OFF must not return on success.
  }
  return -1;
}

extern "C" bool baldur_poweroff_ready (void)
{
  return __atomic_load_n (&gSystemOffReady, __ATOMIC_ACQUIRE) &&
         PE_halt_restart == baldurRestart;
}

static void installBaldurRestart (void)
{
  if (PE_halt_restart || !psciConduit (&gRestartHvc)) { return; }
  const int32_t version = static_cast<int32_t> (psciCall (gRestartHvc, 0x84000000U, 0, 0, 0));
  if (version < 2) { return; } // 0.2 introduced SYSTEM_OFF and SYSTEM_RESET
  if (version >= 0x10000 &&
      static_cast<int32_t> (psciCall (gRestartHvc, 0x8400000aU, kBaldurSystemReset, 0, 0)) < 0) {
    printf ("[Baldur] PSCI SYSTEM_RESET unavailable\n");
    return;
  }
  uint32_t pwrOffArg = 1U;
  (void)PE_parse_boot_argn ("baldur-poweroff", &pwrOffArg, sizeof (pwrOffArg));
  const bool offFeat = (version < 0x10000) ||
      static_cast<int32_t> (psciCall (gRestartHvc, 0x8400000aU, kBaldurSystemOff, 0, 0)) >= 0;
  __atomic_store_n (&gSystemOffReady, (pwrOffArg != 0U) && offFeat, __ATOMIC_RELEASE);
  int (*empty) (unsigned) = nullptr;
  if (__atomic_compare_exchange_n (&PE_halt_restart, &empty, &baldurRestart, false,
                                   __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    printf ("[Baldur] PSCI SYSTEM_RESET/OFF installed via %s version=%x off=%u\n",
            gRestartHvc ? "hvc" : "smc", static_cast<unsigned> (version),
            gSystemOffReady ? 1U : 0U);
  }
}

// TB323FU dtbo_a/b entry 47 (msm 0x295 v2, board 0x2000b): spmi0_bus,
// pmk8850@0/sdam@7100/restart@48, bits=<1 7>, qcom,reboot-reason.
// Both vendor_boot qcom-reboot-reason.ko tables (SHA256 4ee0509fd8af...)
// map "bootloader" to 2. Leave bit 0, PON PS_HOLD and the reset type alone.
static constexpr uint32_t kBootBus = 0, kBootPpid = 0x071;
static constexpr uint8_t kBootReg = 0x48, kBootMask = 0xfe, kBootloader = 2U << 1;
enum { kBootCancel = 0, kBootProbe = 1, kBootPrepare = 2 };

void ArmCpu::publishBootControl (IOReturn status, uint32_t raw)
{
  IORegistryEntry::setProperty ("BaldurBootResetReady", PE_halt_restart == baldurRestart, 32);
  IORegistryEntry::setProperty ("BaldurBootPowerOffReady", baldur_poweroff_ready (), 32);
  IORegistryEntry::setProperty ("BaldurBootReasonSupported", 1ULL, 32);
  IORegistryEntry::setProperty ("BaldurBootArmed", bootReasonOwned && raw != UINT32_MAX, 32);
  IORegistryEntry::setProperty ("BaldurBootReasonRaw", raw, 32);
  IORegistryEntry::setProperty ("BaldurBootControlStatus", static_cast<uint32_t> (status), 32);
}

// The caller requests a normal macOS restart only after successful preparation.
// The SPMI helpers map memory and take locks, so never run them in PE_halt_restart.
IOReturn ArmCpu::bootControl (unsigned action, uint32_t &raw)
{
  if (action == kBootCancel && !bootReasonOwned) { return kIOReturnSuccess; }
  if (action != kBootCancel && PE_halt_restart != baldurRestart) { return kIOReturnNotReady; }

  uint8_t before = 0;
  if (baldur_spmi_read8 (kBootBus, kBootPpid, kBootReg, &before)) { return kIOReturnIOError; }
  raw = before;
  const uint8_t reason = before & kBootMask;
  // Never claim a reason set elsewhere. Only undo our own pending request.
  if (reason != kBootloader) { bootReasonOwned = false; }
  if (action == kBootProbe) { return kIOReturnSuccess; }
  const bool prepare = action == kBootPrepare;
  if (prepare && bootReasonOwned) { return kIOReturnSuccess; }
  if (prepare ? reason != 0 : !bootReasonOwned) { return kIOReturnBusy; }

  const uint8_t value = (before & ~kBootMask) | (prepare ? kBootloader : 0);
  const int rc = baldur_spmi_write8 (kBootBus, kBootPpid, kBootReg, value);
  // On a failed readback allow cancel to retry. Do not advertise an unknown state.
  if (prepare && !rc) { bootReasonOwned = true; }
  uint8_t after = 0;
  raw = UINT32_MAX;
  IODelay (100);
  if (baldur_spmi_read8 (kBootBus, kBootPpid, kBootReg, &after)) { return kIOReturnIOError; }
  raw = after;
  bootReasonOwned = (after & kBootMask) == kBootloader;
  return !rc && after == value ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn ArmCpu::setProperties (OSObject *properties)
{
  OSDictionary *dict = OSDynamicCast (OSDictionary, properties);
  OSObject *request = dict ? dict->getObject ("BaldurBootControl") : nullptr;
  OSObject *update = dict ? dict->getObject ("BaldurBootUpdate") : nullptr;
  if (!request && !update) { return IOCPU::setProperties (properties); }
  if (secondary) { return kIOReturnUnsupported; }
  const IOReturn auth = IOUserClient::clientHasPrivilege (current_task (), kIOClientPrivilegeAdministrator);
  if (auth != kIOReturnSuccess) { return auth; }
  if (dict->getCount () != 1) { return kIOReturnBadArgument; }
  OSNumber *number = OSDynamicCast (OSNumber, request);
  OSData *data = OSDynamicCast (OSData, update);
  if (request && (!number || number->unsigned64BitValue () > kBootPrepare)) { return kIOReturnBadArgument; }
  if (update && (!data || data->getLength () != 80 || !data->getBytesNoCopy ())) { return kIOReturnBadArgument; }
  if (__atomic_exchange_n (&bootControlBusy, true, __ATOMIC_ACQUIRE)) { return kIOReturnBusy; }
  IOReturn rc;
  if (update) {
    // The synchronous UFS handler consumes this request while the dictionary is alive.
    rc = &baldur_ufs_boot_update ? baldur_ufs_boot_update (data->getBytesNoCopy (), data->getLength ())
                                : kIOReturnUnsupported;
  } else {
    uint32_t raw = UINT32_MAX;
    rc = bootControl (number->unsigned32BitValue (), raw);
    publishBootControl (rc, raw);
  }
  __atomic_store_n (&bootControlBusy, false, __ATOMIC_RELEASE);
  return rc;
}

void ArmCpu::startThread (void *argument, wait_result_t)
{
  ArmCpu *self = static_cast<ArmCpu *> (argument);
  armcpu_smp_step[self->logicalId] = 3;
  // Kernels that leave the start to the driver block here until the new core reaches the scheduler; a core that never arrives only
  // stalls this helper thread. Kernels that start a core when it registers return at once.
  processor_start (self->machProcessor);
  // Once every secondary core has started, the scheduler sets up its cluster edges (Edge migration and steal rules).
  static uint32_t started = 0;
  // armcpu-edge=0 leaves the Edge matrix all-disallowed (no thread moves between clusters). On iPadOS 27 the matrix fails the scheduler's
  // own consistency check, which the kernel now reports instead of asserting.
  unsigned edge = 0;
  PE_parse_boot_argn ("armcpu-edge", &edge, sizeof (edge));
  if (__atomic_add_fetch (&started, 1U, __ATOMIC_ACQ_REL) + 1 == ml_get_topology_info ()->num_cpus && edge != 0) {
    ml_cpu_init_completed ();
    armcpu_cpu_init_completed = 1;
  }
  thread_terminate (current_thread ());
}

void ArmCpu::startSecondary (void)
{
  thread_t thread;
  if (kernel_thread_start (&ArmCpu::startThread, this, &thread) != KERN_SUCCESS) {
    armcpu_smp_psci_rc[logicalId] = -1000;
    return;
  }
  thread_deallocate (thread);
}

void ArmCpu::initCPU (bool boot)
{
  if (secondary) {
    // !boot: the core comes back from platform sleep (CPU_OFF, then CPU_ON through the reset vector) and is set up as at its first
    // start; only the start-up counters are left alone.
    armcpu_smp_step[logicalId] = 5;
    uint64_t mpidr;
    __asm__ volatile ("mrs %0, mpidr_el1" : "=r" (mpidr));
    armcpu_smp_seen_mpidr[logicalId] = static_cast<uint32_t> (mpidr);
    // A failure is recorded and the core parked (rather than a panic that hides the other cores' state).
    // SM8850P Oryon: the prime cores differ from cpu0/cpu1 only in Aff2 (0x10000 / 0x10100),
    // so the comparison must keep the whole 0xffffff field.
    if ((mpidr & 0xffffff) != (affinity & 0xffffff)) { armcpu_smp_fail[logicalId] = 1; parkCore (); }
    if (!gRemoteGic && !wakeRedistributor (true)) { armcpu_smp_fail[logicalId] = 2; parkCore (); }
    armcpu_smp_step[logicalId] = 6;
    enableGic ();
    // The shared IOCPUInterruptController blocks registrations until every core is enabled, so the secondary cores
    // install their handler directly. ml_install_interrupt_handler() records it in the calling core's cpu_data.
    ml_install_interrupt_handler (this, static_cast<int> (logicalId), this, reinterpret_cast<IOInterruptHandler> (&ArmCpu::dispatch), nullptr);
    enableCPUTimeBase (true);
    setCPUState (kIOCPUStateRunning);
    armcpu_smp_step[logicalId] = 7;
    if (boot) { armcpu_smp_running = armcpu_smp_running + 1; }
    // XNU clears SIGPdisabled for a core the first time that core takes an IPI, and cpu_signal() silently skips a core until then; Apple's
    // CPU driver provokes it with a self-IPI from initCPU (osfmk/kern/machine.c, processor_up).
    // Back from platform sleep the self-IPI is sent whatever armcpu-self-ipi says: processor_cpu_reinit waits for it.
    if (gSelfIpi || !boot) { signalCPU (this); }
    return;
  }
  if (!boot) {
    // The boot core back from platform sleep (arm_init_cpu's wake path): its CPU interface and timer on again. The distributor kept its
    // configuration; sleepBootWait put its enables back before returning, or, when its deep wait powered the core down and it came
    // back through the reset vector, sleepDeepFinish does that here first.
    if (__atomic_exchange_n (&gSleepDeepPending, 0U, __ATOMIC_ACQ_REL) != 0U) { sleepDeepFinish (); }
    if (!skipGic) {
      enableGic ();
      if (gSpiIpi) { configureBootSpiIpis (gDist); }
      enableCPUTimeBase (true);
    }
    setCPUState (kIOCPUStateRunning);
    // processor_cpu_reinit then turns interrupts on and waits until this core takes an IPI (SIGPdisabled, osfmk/kern/machine.c); no other
    // core runs yet to send one, so the core sends itself one.
    if (!skipGic) { signalCPU (this); }
    return;
  }
  if (skipGic) {
    // Explicit A/B hardware diagnostic: do not touch GIC MMIO or enable an
    // interrupt source. CPU registration still happens; the timer is left off.
    setCPUState (kIOCPUStateRunning);
    bootInitialized = true;
    return;
  }
  enableGic ();
  if (gSpiIpi) { configureBootSpiIpis (gDist); }
  enableCPUTimeBase (true);
  setCPUState (kIOCPUStateRunning);
  bootInitialized = true;
  if (gSelfIpi) { signalCPU (this); }
}

void ArmCpu::dispatch (void *target, void *, void *, int)
{
  static_cast<ArmCpu *> (target)->interrupt ();
}

// The kernel's idle callback (registered with diag=1 only): called with interrupts masked right before a core's WFI and right after
// it. An idle period that follows one with no interrupt taken in between means the earlier WFI returned without an interrupt for
// this core. The idle timeout is left alone.
void ArmCpu::idleNotify (cpu_id_t cpu, boolean_t enter, uint64_t *)
{
  ArmCpuCoreStats &core = gCore[static_cast<ArmCpu *> (cpu)->logicalId & 7];
  const uint64_t now = counter ();
  if (enter) {
    if (core.wakeOpen != 0) { core.wakeOpen = 0; core.wokenBy[3] = core.wokenBy[3] + 1; }
    core.idleSince = now;
    return;
  }
  if (core.idleSince == 0) { return; }
  const uint64_t ticks = now - core.idleSince;
  const unsigned slot = range (ticks, gCounterHz / 10000, gCounterHz / 1000, gCounterHz / 125);
  core.idlePeriods[slot] = core.idlePeriods[slot] + 1;
  core.idleTicks[slot] = core.idleTicks[slot] + ticks;
  core.idleSince = 0;
  core.wakeOpen = 1;
}

void ArmCpu::interrupt (void)
{
  unsigned drained=0;
  ArmCpuCoreStats &core = gCore[logicalId & 7];
  const bool fromIdle = core.wakeOpen != 0;
  for (;;) {
    armcpu_irq_phase=1;
    uint64_t id;
    __asm__ volatile ("mrs %0, icc_iar1_el1" : "=r" (id));
    armcpu_irq_id=static_cast<uint32_t>(id & 0xffffff);
    if ((id & 0xffffff) >= 1020) {
      armcpu_irq_phase=0;
      if (drained > 128) { armcpu_irq_long_drains = armcpu_irq_long_drains + 1; }
      if (drained > armcpu_irq_drain_most) { armcpu_irq_drain_most = drained; }
      break;
    }
    // Only an interrupt that never stops coming (a level line nobody clears) is a fault: a million in one drain.
    ++drained;
    if(diagnosePower && drained>1000000)panic("ArmCpu: IRQ drain exceeds 1000000 id=%llx timer=%llu IPI=%llu",id,armcpu_timer_interrupts,armcpu_ipi_interrupts);
    if ((id & 0xffffff) == 27) {
      armcpu_timer_interrupts = armcpu_timer_interrupts + 1;
      armcpu_core_timer[logicalId & 7] = armcpu_core_timer[logicalId & 7] + 1;
      timerTaken (core, core.wakeOpen != 0);
      wokenBy (core, 0);
      armcpu_irq_phase=2;
      rtclock_intr (0);
      armcpu_irq_phase=3;
    } else if ((id & 0xffffff) == gIpiSgi || (id & 0xffffff) == 0) {
      armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;
      armcpu_core_sgi[logicalId & 7] = armcpu_core_sgi[logicalId & 7] + 1;
      wokenBy (core, 1);
      ipiTaken (core, fromIdle);
      armcpu_irq_phase=4;
      if (ipi_handler != nullptr) { ipi_handler (); }
      armcpu_irq_phase=5;
    } else if (gSpiIpi && (id & 0xffffff) >= kIpiSpiBase && (id & 0xffffff) < kIpiSpiBase + 8) {
      armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;
      armcpu_core_sgi[logicalId & 7] = armcpu_core_sgi[logicalId & 7] + 1;
      wokenBy (core, 1);
      ipiTaken (core, fromIdle);
      armcpu_irq_phase = 4;
      if (ipi_handler != nullptr) { ipi_handler (); }
      armcpu_irq_phase = 5;
    } else {
      const uint32_t intid = static_cast<uint32_t> (id & 0xffffff);
      core.deviceInterrupts = core.deviceInterrupts + 1;
      wokenBy (core, 2);
      armcpu_irq_phase = 7;
      if (spiDispatch (intid)) {
      } else if (intid >= 32 && gDist != 0) {
        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;
        armcpu_spi_unhandled_id = intid;
        write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));
      } else {
        panic ("ArmCpu: unexpected architectural IRQ %llu", id);
      }
    }
    armcpu_irq_phase=6;
    __asm__ volatile ("msr icc_eoir1_el1, %0\n\tisb" :: "r" (id) : "memory");
  }
}

void ArmCpu::signalCPU (IOCPU *target)
{
  ArmCpu *peer = OSDynamicCast (ArmCpu, target);
  if (peer == nullptr || (peer->signalTarget () & 0xff) >= 16) {
    panic ("ArmCpu: unsupported CPU signal target");
  }
  uint64_t aff = peer->signalTarget ();
  uint64_t sgi = ((aff & 0xff00000000ULL) << 16) | ((aff & 0xff0000) << 16) |
                 ((aff & 0xff00) << 8) | (1ULL << (aff & 0xff)) | (static_cast<uint64_t> (gIpiSgi) << 24);
  __atomic_fetch_add (&armcpu_ipi_sent, 1, __ATOMIC_RELAXED);
  // The kernel's cpu_signal path calls this on the sending core with interrupts masked, so that core's statistics need no lock and
  // nothing runs between the two counter reads. The start-up IPI a core sends itself from initCPU is counted but neither stamped
  // nor timed: the core takes it only when it first unmasks interrupts, which is not a cross-core delay, and on the boot core
  // initCPU runs in thread context, where the handler could run inside the timed send.
  ArmCpuCoreStats &core = gCore[logicalId & 7];
  core.sent = core.sent + 1;
  const bool timed = gStats && peer != this;
  uint64_t before = 0;
  if (timed) {
    before = counter ();
    uint64_t none = 0;
    __atomic_compare_exchange_n (&gCore[peer->logicalId & 7].sentAt, &none, before, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
  }
  if (gSpiIpi) {
    spiIpiSend (gDist, peer->logicalId & 7);
  } else {
    __asm__ volatile ("dsb ishst\n\tmsr icc_sgi1r_el1, %0\n\tisb" :: "r" (sgi) : "memory");
  }
  if (timed) {
    const uint64_t ticks = counter () - before;
    core.sendsTimed = core.sendsTimed + 1;
    core.sendTicks = core.sendTicks + ticks;
    if (ticks > core.sendMost) { core.sendMost = ticks > 0xffffffffULL ? 0xffffffffU : static_cast<uint32_t> (ticks); }
  }
}

// The scheduler asks for a deferred IPI when it wakes an idle core for a thread that is not realtime, and takes it back when the
// sending core runs that thread itself first. The GIC has no delayed signal: the IPI goes out at once and a cancel finds nothing to
// take back, as IOCPU does by default. Both requests are counted, which says how many wakes a delayed signal would have saved.
void ArmCpu::signalCPUDeferred (IOCPU *target)
{
  ArmCpuCoreStats &core = gCore[logicalId & 7];
  core.sentDeferred = core.sentDeferred + 1;
  signalCPU (target);
}

void ArmCpu::signalCPUCancel (IOCPU *)
{
  ArmCpuCoreStats &core = gCore[logicalId & 7];
  core.cancelled = core.cancelled + 1;
}

// Diagnostic: sends SGI 0 to the core whose MPIDR affinity is aff (the DT "reg" value, e.g. 0x100 for core 1) exactly as signalCPU
// does. The handler on the target runs the kernel's IPI callback with nothing pending, which is harmless. Returns nothing: the caller
// compares armcpu_ipi_interrupts before and after.
// Read-only snapshot of the GIC state that decides whether SGI 0 reaches the core with MPIDR affinity aff: its redistributor's SGI frame and
// the distributor control register. out: 0 IGROUPR0, 1 ISENABLER0, 2 ISPENDR0, 3 IGRPMODR0, 4 GICR_WAKER, 5 GICD_CTLR, 6 IPRIORITYR0, 7 found(1).
// armcpu_gic_diag_stage names the access in progress, so a read that never returns is identified from another thread:
// 0x100+frame walk, 2 IGROUPR0, 3 ISENABLER0, 4 ISPENDR0, 5 IGRPMODR0, 6 WAKER, 7 GICD_CTLR, 8 IPRIORITYR0, 9 done, 0xe not found.
volatile uint32_t armcpu_gic_diag_stage = 0;
extern "C" void armcpu_gic_diag (uint64_t aff, uint32_t *out)
{
  for (unsigned i = 0; i < 8; i++) { out[i] = 0xdeadbeef; }
  if (gDist == 0 || gFrames == 0) { armcpu_gic_diag_stage = 0xe; return; }
  const uint32_t target = static_cast<uint32_t> ((aff & 0xffffff) | ((aff >> 8) & 0xff000000));
  for (uint64_t offset = 0; offset + 0x20000 <= gFramesSize;) {
    armcpu_gic_diag_stage = 0x100 + static_cast<uint32_t> (offset >> 16);
    const uint64_t typer = read64 (gFrames + offset, 8);
    if (static_cast<uint32_t> (typer >> 32) == target) {
      const uintptr_t redist = gFrames + offset, sgi = redist + 0x10000;
      armcpu_gic_diag_stage = 2; out[0] = read32 (sgi, 0x80);
      armcpu_gic_diag_stage = 3; out[1] = read32 (sgi, 0x100);
      armcpu_gic_diag_stage = 4; out[2] = read32 (sgi, 0x200);
      armcpu_gic_diag_stage = 5; out[3] = read32 (sgi, 0xd00);
      armcpu_gic_diag_stage = 6; out[4] = read32 (redist, 0x14);
      armcpu_gic_diag_stage = 7; out[5] = read32 (gDist, 0);
      armcpu_gic_diag_stage = 8; out[6] = read32 (sgi, 0x400);
      out[7] = 1;
      armcpu_gic_diag_stage = 9;
      return;
    }
    if ((typer & 16) != 0) { break; }
    offset += gRedistStride != 0 ? gRedistStride : ((typer & 2) != 0 ? 0x40000 : 0x20000);
  }
  armcpu_gic_diag_stage = 0xe;
}

// Measure self-delivery of the owned SGIs with IRQs masked. A pending SGI is acknowledged and ended here; a delayed delivery is handled
// by the kernel's registered IPI handler. out[8], out[9]: CNTVCT ticks for an ICC_SGI1R_EL1 write and ICC_PMR_EL1 read. out: 0 MPIDR,
// 1 pending Group 1 mask, 2 pending Group 0 mask, 3 ICC_PMR, 4 ICC_IGRPEN1, 5 ICC_SRE, 6 ICC_CTLR, 7 ICC_RPR.
extern "C" void armcpu_sgi_selfprobe (uint64_t *out)
{
  uint64_t mpidr, daif, v;
  __asm__ volatile ("mrs %0, mpidr_el1" : "=r" (mpidr));
  __asm__ volatile ("mrs %0, daif\n\tmsr daifset, #2\n\tisb" : "=r" (daif) :: "memory");
  for (unsigned i = 0; i < 10; i++) { out[i] = 0; }
  out[0] = mpidr;
  __asm__ volatile ("mrs %0, icc_pmr_el1" : "=r" (v)); out[3] = v;
  __asm__ volatile ("mrs %0, icc_igrpen1_el1" : "=r" (v)); out[4] = v;
  __asm__ volatile ("mrs %0, icc_sre_el1" : "=r" (v)); out[5] = v;
  __asm__ volatile ("mrs %0, icc_ctlr_el1" : "=r" (v)); out[6] = v;
  __asm__ volatile ("mrs %0, icc_rpr_el1" : "=r" (v)); out[7] = v;
  if ((mpidr & 0xff) < 16) {
    const uint64_t base = ((mpidr & 0xff00000000ULL) << 16) | ((mpidr & 0xff0000) << 16) | ((mpidr & 0xff00) << 8) | (1ULL << (mpidr & 0xff));
    for (uint64_t intid = 0; intid < 16; intid++) {
      if (!(kSgiPpiEnable & (1U << intid))) { continue; }
      const uint64_t sgi = base | (intid << 24);
      uint64_t h = 1023, ta, tb;
      __asm__ volatile ("dsb ishst\n\tisb\n\tmrs %0, cntvct_el0\n\tisb" : "=r" (ta) :: "memory");
      __asm__ volatile ("msr icc_sgi1r_el1, %1\n\tisb\n\tmrs %0, cntvct_el0" : "=r" (tb) : "r" (sgi) : "memory");
      if (intid == 0) { out[8] = tb - ta; }
      for (unsigned polls = 0; polls < 400; polls++) {
        __asm__ volatile ("mrs %0, icc_hppir1_el1" : "=r" (h));
        if ((h & 0xffffff) == intid) { break; }
        __asm__ volatile ("isb" ::: "memory");
      }
      if ((h & 0xffffff) == intid) {
        out[1] |= 1ULL << intid;
        __asm__ volatile ("mrs %0, icc_iar1_el1" : "=r" (v));
        __asm__ volatile ("msr icc_eoir1_el1, %0\n\tisb" :: "r" (v) : "memory");
        continue;
      }
      __asm__ volatile ("dsb ishst\n\tmsr icc_sgi0r_el1, %0\n\tisb" :: "r" (sgi) : "memory");
      for (unsigned polls = 0; polls < 400; polls++) {
        __asm__ volatile ("mrs %0, icc_hppir0_el1" : "=r" (h));
        if ((h & 0xffffff) == intid) { break; }
        __asm__ volatile ("isb" ::: "memory");
      }
      if ((h & 0xffffff) == intid) {
        out[2] |= 1ULL << intid;
        __asm__ volatile ("mrs %0, icc_iar0_el1" : "=r" (v));
        __asm__ volatile ("msr icc_eoir0_el1, %0\n\tisb" :: "r" (v) : "memory");
      }
    }
  }
  {
    uint64_t ta, tb;
    __asm__ volatile ("isb\n\tmrs %0, cntvct_el0\n\tisb\n\tmrs %2, icc_pmr_el1\n\tisb\n\tmrs %1, cntvct_el0" : "=r" (ta), "=r" (tb), "=r" (v) :: "memory");
    out[9] = tb - ta;
  }
  __asm__ volatile ("msr daif, %0\n\tisb" :: "r" (daif) : "memory");
}

extern "C" void armcpu_ipi_selftest (uint64_t aff)
{
  uint64_t sgi = ((aff & 0xff00000000ULL) << 16) | ((aff & 0xff0000) << 16) | ((aff & 0xff00) << 8) | (1ULL << (aff & 0xff)) |
                 (static_cast<uint64_t> (gIpiSgi) << 24);
  armcpu_ipi_selftest_sent = armcpu_ipi_selftest_sent + 1;
  if (gSpiIpi) { spiIpiSend (gDist, static_cast<uint32_t> ((aff >> 8) & 7)); return; }
  __asm__ volatile ("dsb ishst\n\tmsr icc_sgi1r_el1, %0\n\tisb" :: "r" (sgi) : "memory");
}

// ---- Platform sleep (boot-arg platform-sleep=1; ArmCpuSleep.h) ----
// XNU's sleep ends in ml_arm_sleep, whose non-Apple arm64_prepare_for_sleep is a WFI loop with no way back. The board XNU patch calls
// arm64_platform_sleep_hook there instead: a core other than the boot core goes off with PSCI CPU_OFF (it comes back through CPU_ON
// and the reset vector when the system wakes, as at boot); the boot core waits here with interrupts masked for one of the board's
// wake sources, then returns, and the patch resumes it through arm_init_cpu's wake path.
extern "C" int armcpu_sleep_register (const struct armcpu_sleep_board *board)
{
  if (!gSleepEnabled) { return KERN_NOT_SUPPORTED; }
  __atomic_store_n (&gSleepBoard, board, __ATOMIC_RELEASE);
  return 0;
}

extern "C" int armcpu_sleep_register_deep (int (*tick_suspend) (void), void (*tick_resume) (void))
{
  if (!gSleepEnabled) { return KERN_NOT_SUPPORTED; }
  gSleepTickResume = tick_resume;
  __atomic_store_n (&gSleepTickSuspend, tick_suspend, __ATOMIC_RELEASE);
  return 0;
}

extern "C" int armcpu_sleep_register_poll (int (*poll_wake) (void), uint32_t poll_ms)
{
  if (!gSleepEnabled) { return KERN_NOT_SUPPORTED; }
  if (poll_wake != nullptr && (poll_ms < 50U || poll_ms > 60000U)) { return EINVAL; }
  __atomic_store_n (&gSleepPollMs, poll_wake != nullptr ? poll_ms : 0U, __ATOMIC_RELEASE);
  __atomic_store_n (&gSleepPollWake, poll_wake, __ATOMIC_RELEASE);
  return 0;
}

extern "C" int armcpu_sleep_wake_after_control (int set, uint32_t seconds)
{
  if (!set) { return static_cast<int> (__atomic_load_n (&gSleepWakeAfterS, __ATOMIC_ACQUIRE)); }
  if (seconds > 86400U) { return -EINVAL; }
  __atomic_store_n (&gSleepWakeAfterS, seconds, __ATOMIC_RELEASE);
  return 0;
}

extern "C" int armcpu_sleep_psci_control (int set, uint32_t value)
{
  if (!gSleepEnabled) { return -1; }
  if (!set) { return static_cast<int> (__atomic_load_n (&gSleepPsciState, __ATOMIC_ACQUIRE)); }
  if (value == ARMCPU_KAANAPALI_SS3 && armcpu_psci_osi_rc != 0) { return -ENOTSUP; }
  if (value != 0 && value != ARMCPU_KAANAPALI_SS3 && gSleepDeep == nullptr) {
    struct ArmcpuSleepDeepContext *context =
      static_cast<struct ArmcpuSleepDeepContext *> (IOMallocZero (sizeof (struct ArmcpuSleepDeepContext)));
    if (context == nullptr) { return -12; }
    gSleepDeep = context;
    gSleepResetEntry = static_cast<uint64_t> (ml_static_vtop (reinterpret_cast<vm_offset_t> (LowResetVectorBase)));
  }
  __atomic_store_n (&gSleepPsciState, value, __ATOMIC_RELEASE);
  armcpu_sleep_deep[ArmcpuDeepState] = value;
  return 0;
}

extern "C" int armcpu_sleep_is_enabled (void)
{
  return gSleepEnabled ? 1 : 0;
}

static void sleepCoreOff (void)
{
  uint64_t value = 2;   // timer masked
  __asm__ volatile ("msr cntv_ctl_el0, %0\n\tisb" :: "r" (value) : "memory");
  value = 0;
  __asm__ volatile ("msr icc_igrpen1_el1, %0\n\tdsb sy\n\tisb" :: "r" (value) : "memory");
  // PSCI 0.2 CPU_OFF. It returns only when it fails; the core then waits as XNU's own loop would.
  const int64_t rc = psciCall (gSleepHvc, 0x84000002ULL, 0, 0, 0);
  armcpu_sleep_last_cpu_off_rc = static_cast<int32_t> (rc);
  armcpu_sleep_stats.cpu_off_failures = armcpu_sleep_stats.cpu_off_failures + 1;
  __asm__ volatile ("msr daifset, #15" ::: "memory");
  for (;;) { __asm__ volatile ("dsb sy\n\twfi" ::: "memory"); }
}

static bool sleepIsWakeSource (const struct armcpu_sleep_board *board, uint32_t intid)
{
  for (uint32_t i = 0; board != nullptr && i < board->wake_spi_count; i++) {
    if (board->wake_spis[i] == intid) { return true; }
  }
  return false;
}

// The virtual timer while asleep: the next of the wake-after deadline and the board's tick, as an absolute CNTV_CVAL; off for neither.
static void sleepArmTimer (uint64_t at)
{
  uint64_t value = 2;   // masked, off
  if (at != ARMCPU_SLEEP_NEVER) {
    __asm__ volatile ("msr cntv_cval_el0, %0" :: "r" (at) : "memory");
    value = 1;          // enabled, not masked
  }
  __asm__ volatile ("msr cntv_ctl_el0, %0\n\tisb" :: "r" (value) : "memory");
}

// Acknowledges and ends the highest pending interrupt (EOImode 0: EOIR1 also deactivates it). A level line still asserted is pending
// again at once; the wait loop counts that towards a storm.
static void sleepAcknowledge (void)
{
  uint64_t id;
  __asm__ volatile ("mrs %0, icc_iar1_el1" : "=r" (id));
  id &= 0xffffff;
  if (id < 1020) { __asm__ volatile ("msr icc_eoir1_el1, %0\n\tisb" :: "r" (id) : "memory"); }
}

// The boot core, interrupts masked: only the board's enabled wake sources stay on at the distributor, and the CPU interface's Group 1 is
// on so that WFI ends on a pending one. A wake source the board accepts stays pending for its driver to take after the wake; every other
// interrupt is acknowledged and ended, and a line that keeps firing after the board turned it down (ARMCPU_SLEEP_STORM_LIMIT times in a
// row, each within a millisecond) is turned off for the rest of the sleep. The virtual timer carries the wake-after deadline and the
// board's ticks; when it fires, a wake source pending behind it (its PPI outranks device SPIs) is asked about first. With no wake
// source enabled and no wake-after deadline, nothing could end the wait, so it returns at once.
static void sleepBootWait (void)
{
  volatile struct armcpu_sleep_stats &st = armcpu_sleep_stats;
  __asm__ volatile ("msr daifset, #15" ::: "memory");
  const struct armcpu_sleep_board *board = __atomic_load_n (&gSleepBoard, __ATOMIC_ACQUIRE);
  st.phase = 2;
  if (gDist == 0) {
    st.unarmed = st.unarmed + 1;
    st.last_reason = ArmcpuWakeNone;
    st.phase = 5;
    return;
  }
  const unsigned lines = ((read32 (gDist, 4) & 31) + 1) * 32;
  const unsigned words = lines / 32 < ARMCPU_SLEEP_SPI_WORDS ? lines / 32 : ARMCPU_SLEEP_SPI_WORDS;
  uint32_t saved[ARMCPU_SLEEP_SPI_WORDS] = {}, keep[ARMCPU_SLEEP_SPI_WORDS];
  for (unsigned w = 1; w < words; w++) { saved[w] = read32 (gDist, 0x100 + 4 * w); }
  armcpu_sleep_keep (saved, board != nullptr ? board->wake_spis : nullptr, board != nullptr ? board->wake_spi_count : 0, keep);
  const uint64_t start = counter ();
  const uint32_t wakeAfterS = __atomic_load_n (&gSleepWakeAfterS, __ATOMIC_ACQUIRE);
  const uint64_t wakeAt = armcpu_sleep_deadline (start, wakeAfterS, gCounterHz);
  int (*pollWake) (void) = __atomic_load_n (&gSleepPollWake, __ATOMIC_ACQUIRE);
  const uint32_t pollMs = __atomic_load_n (&gSleepPollMs, __ATOMIC_ACQUIRE);
  const bool pollArmed = (pollWake != nullptr && pollMs != 0U);
  if (!armcpu_sleep_armed (keep) && wakeAt == ARMCPU_SLEEP_NEVER && !pollArmed) {
    st.unarmed = st.unarmed + 1;
    st.last_reason = ArmcpuWakeNone;
    st.phase = 5;
    return;
  }
  uint64_t tickTicks = 0;
  if (pollArmed) {
    tickTicks = (uint64_t (pollMs) * gCounterHz) / 1000ULL;
  } else if (board != nullptr && board->tick != nullptr && board->tick_s != 0) {
    tickTicks = uint64_t (board->tick_s) * gCounterHz;
  }
  uint64_t tickAt = tickTicks != 0 ? start + tickTicks : ARMCPU_SLEEP_NEVER;
  bool tickSuspended = false;
  uint32_t deepState = 0;
  const uint32_t cfgPsci = __atomic_load_n (&gSleepPsciState, __ATOMIC_ACQUIRE);
  if (cfgPsci == ARMCPU_KAANAPALI_SS3) {
    if (armcpu_sleep_ss3_ready (cfgPsci, armcpu_psci_osi_rc, armcpu_sleep_next (wakeAt, tickAt),
                               board && board->tick && board->tick_s, st.cpu_off_failures)) {
      deepState = cfgPsci;
    } else {
      armcpu_sleep_deep[ArmcpuDeepTickRefused] = armcpu_sleep_deep[ArmcpuDeepTickRefused] + 1;
    }
  } else if (cfgPsci != 0 && gSleepDeep != nullptr) {
    int (*suspendTick) (void) = __atomic_load_n (&gSleepTickSuspend, __ATOMIC_ACQUIRE);
    if (tickTicks != 0 && suspendTick != nullptr && suspendTick () == 0) {
      tickSuspended = true;
      tickAt = ARMCPU_SLEEP_NEVER;
    }
    deepState = armcpu_sleep_deep_state (cfgPsci, gSleepResetEntry, tickTicks != 0 ? 1 : 0, tickSuspended ? 1 : 0);
    if (deepState == 0) { armcpu_sleep_deep[ArmcpuDeepTickRefused] = armcpu_sleep_deep[ArmcpuDeepTickRefused] + 1; }
    cleanToMemory (LowResetVectorBase, 0x10000);
    cleanToMemory (ResetHandlerData, 0x1000);
    cleanToMemory (const_boot_args, 0x1000);
  }
  for (unsigned w = 1; w < words; w++) { write32 (gDist, 0x180 + 4 * w, 0xffffffff); }
  (void)waitClear (gDist, 0, 1U << 31);
  for (unsigned w = 1; w < words; w++) { if (keep[w] != 0) { write32 (gDist, 0x100 + 4 * w, keep[w]); } }
  if (board != nullptr && board->prepare != nullptr) { board->prepare (); }
  sleepArmTimer (armcpu_sleep_next (wakeAt, tickAt));
  uint64_t value = 1;
  __asm__ volatile ("msr icc_igrpen1_el1, %0\n\tdsb sy\n\tisb" :: "r" (value) : "memory");
  st.phase = 3;
  struct armcpu_sleep_storm storm = {};
  uint32_t intid = ARMCPU_SLEEP_SPURIOUS;
  enum armcpu_wake_reason reason = ArmcpuWakeNone;
  for (;;) {
    if (deepState == ARMCPU_KAANAPALI_SS3) {
      // SS3 returns here with the CPU context retained, just like C4. No
      // reset vector, GIC distributor reload or suspension of wake polling.
      armcpu_sleep_deep[ArmcpuDeepAttempts] = armcpu_sleep_deep[ArmcpuDeepAttempts] + 1;
      const uint64_t before = counter ();
      __asm__ volatile ("dsb sy" ::: "memory");
      const int32_t rc = static_cast<int32_t> (psciCall (gSleepHvc, kArmcpuPsciCpuSuspend, deepState, 0, 0));
      __asm__ volatile ("isb" ::: "memory");
      const uint64_t elapsed = counter () - before;
      armcpu_sleep_deep[ArmcpuDeepLastUs] = gCounterHz ? static_cast<uint32_t> (elapsed * 1000000ULL / gCounterHz) : 0;
      armcpu_sleep_deep[ArmcpuDeepInline] = armcpu_sleep_deep[ArmcpuDeepInline] + 1;
      armcpu_sleep_deep[ArmcpuDeepLastRc] = static_cast<uint32_t> (rc);
      if (rc != 0) {
        armcpu_sleep_deep[ArmcpuDeepErrors] = armcpu_sleep_deep[ArmcpuDeepErrors] + 1;
        deepState = 0;
      } else {
        armcpu_sleep_deep[ArmcpuDeepRetained] = armcpu_sleep_deep[ArmcpuDeepRetained] + 1;
        if (elapsed < gCounterHz / 1000) {
          // Do not spin on firmware returning success without waiting.
          armcpu_sleep_deep[ArmcpuDeepShort] = armcpu_sleep_deep[ArmcpuDeepShort] + 1;
          deepState = 0;
        }
      }
    } else if (deepState != 0) {
      memcpy (gSleepDeep->saved, saved, sizeof (saved));
      memcpy (gSleepDeep->keep, keep, sizeof (keep));
      // Preserve distributor state for CPU power-down requests.
      gSleepDeep->gicdCtlr = read32 (gDist, 0x000);
      for (unsigned w = 1; w < words; w++) { gSleepDeep->gicdIgroupr[w] = read32 (gDist, 0x080 + 4 * w); }
      const unsigned prioWords = words * 8 < 256 ? words * 8 : 256;
      for (unsigned i = 8; i < prioWords; i++) { gSleepDeep->gicdIpriorityr[i] = read32 (gDist, 0x400 + 4 * i); }
      const unsigned cfgWords = words * 2 < 64 ? words * 2 : 64;
      for (unsigned i = 2; i < cfgWords; i++) { gSleepDeep->gicdIcfgr[i] = read32 (gDist, 0xc00 + 4 * i); }
      const uint32_t usedSpi = __atomic_load_n (&gSpiUsed, __ATOMIC_ACQUIRE);
      uint32_t nR = 0;
      for (uint32_t i = 0; i < usedSpi && i < ARMCPU_SPI_SLOTS && nR < 24U; ++i) {
        const uint32_t sid = gSpi[i].id;
        if (sid >= 32U && sid < 1020U) {
          gSleepDeep->gicdIrouterId[nR] = sid;
          gSleepDeep->gicdIrouter[nR] = read64 (gDist, 0x6000 + 8 * sid);
          ++nR;
        }
      }
      gSleepDeep->gicdIrouterCount = nR;
      gSleepDeep->words = words;
      gSleepDeep->start = start;
      gSleepDeep->tickSuspended = tickSuspended;
      __atomic_store_n (&gSleepDeepPending, 1U, __ATOMIC_RELEASE);
      armcpu_sleep_deep[ArmcpuDeepAttempts] = armcpu_sleep_deep[ArmcpuDeepAttempts] + 1;
      cleanToMemory (gSleepDeep, sizeof (*gSleepDeep));
      cleanToMemory (const_cast<const uint32_t *> (&gSleepDeepPending), sizeof (gSleepDeepPending));
      cleanToMemory (const_cast<const uint32_t *> (armcpu_sleep_deep), sizeof (armcpu_sleep_deep));
      const int64_t rc = psciCall (gSleepHvc, kArmcpuPsciCpuSuspend, deepState, gSleepResetEntry, 0);
      __atomic_store_n (&gSleepDeepPending, 0U, __ATOMIC_RELEASE);
      armcpu_sleep_deep[ArmcpuDeepInline] = armcpu_sleep_deep[ArmcpuDeepInline] + 1;
      armcpu_sleep_deep[ArmcpuDeepLastRc] = static_cast<uint32_t> (rc);
      if (rc < 0) { armcpu_sleep_deep[ArmcpuDeepErrors] = armcpu_sleep_deep[ArmcpuDeepErrors] + 1; }
      deepState = armcpu_sleep_deep_after_inline (deepState, rc);
      __asm__ volatile ("isb" ::: "memory");
    } else {
      __asm__ volatile ("dsb sy\n\twfi\n\tisb" ::: "memory");
    }
    uint64_t hppir;
    __asm__ volatile ("mrs %0, icc_hppir1_el1" : "=r" (hppir));
    intid = static_cast<uint32_t> (hppir & 0xffffff);
    if (intid >= 1020) { continue; }
    if (intid == kVirtualTimerPpi) {
      uint32_t pending[ARMCPU_SLEEP_SPI_WORDS] = {};
      for (unsigned w = 1; w < words; w++) { pending[w] = read32 (gDist, 0x200 + 4 * w); }   // ISPENDR
      const uint32_t source = armcpu_sleep_pending_source (pending, keep);
      if (source != ARMCPU_SLEEP_SPURIOUS && board != nullptr && board->should_wake != nullptr && board->should_wake (source)) {
        intid = source;
        reason = ArmcpuWakeSource;
        break;
      }
      const enum armcpu_timer_event event = armcpu_sleep_timer (counter (), wakeAt, &tickAt, tickTicks);
      bool pollWoke = false;
      if (event == ArmcpuTimerTick) {
        if (pollArmed && pollWake () != 0) {
          pollWoke = true;
        } else if (board != nullptr && board->tick != nullptr) {
          board->tick ();
        }
        st.ticks = st.ticks + 1;
      }
      sleepArmTimer ((event == ArmcpuTimerWake || pollWoke) ? ARMCPU_SLEEP_NEVER : armcpu_sleep_next (wakeAt, tickAt));
      sleepAcknowledge ();
      if (pollWoke) {
        intid = 0;
        reason = ArmcpuWakeSource;
        break;
      }
      if (event == ArmcpuTimerWake) {
        reason = ArmcpuWakeTimer;
        break;
      }
      continue;
    }
    int says = 0;
    if (board != nullptr && board->should_wake != nullptr && sleepIsWakeSource (board, intid)) { says = board->should_wake (intid); }
    reason = armcpu_sleep_decide (intid, says, ARMCPU_SLEEP_NO_TIMER);
    if (reason != ArmcpuWakeNone) { break; }
    sleepAcknowledge ();
    st.spurious = st.spurious + 1;
    if (!armcpu_sleep_storm (&storm, intid, counter (), gCounterHz / 1000)) { continue; }
    const uint32_t bit = 1U << (intid % 32);
    if (intid >= 32 && (keep[intid / 32] & bit) != 0) {
      keep[intid / 32] &= ~bit;
      write32 (gDist, 0x180 + 4 * (intid / 32), bit);   // ICENABLER: off until the enables are put back
      (void)waitClear (gDist, 0, 1U << 31);
      st.masked = st.masked + 1;
      if (armcpu_sleep_armed (keep) || wakeAt != ARMCPU_SLEEP_NEVER) { continue; }
    }
    reason = ArmcpuWakeStorm;   // nothing left to wake the system, or a line this wait cannot turn off
    break;
  }
  st.phase = 4;
  value = 0;
  __asm__ volatile ("msr icc_igrpen1_el1, %0\n\tdsb sy\n\tisb" :: "r" (value) : "memory");
  sleepArmTimer (ARMCPU_SLEEP_NEVER);
  if (board != nullptr && board->restore != nullptr) { board->restore (); }
  for (unsigned w = 1; w < words; w++) { write32 (gDist, 0x180 + 4 * w, 0xffffffff); }
  (void)waitClear (gDist, 0, 1U << 31);
  for (unsigned w = 1; w < words; w++) { if (saved[w] != 0) { write32 (gDist, 0x100 + 4 * w, saved[w]); } }
  st.last_intid = intid;
  st.last_reason = reason;
  st.asleep_ticks = counter () - start;
  st.entries = st.entries + 1;
  if (tickSuspended) {
    void (*resumeTick) (void) = __atomic_load_n (&gSleepTickResume, __ATOMIC_ACQUIRE);
    if (resumeTick != nullptr) { resumeTick (); }
  }
  st.phase = 5;
}

void ArmCpu::restoreGicAfterPowerdown (uint64_t *rewakes)
{
  if (skipGic) { return; }
  if (redist != 0) {
    if ((read32 (redist, 0x14) & 6U) != 0) {
      write32 (redist, 0x14, read32 (redist, 0x14) & ~2U);
      (void)waitClear (redist, 0x14, 4U);
      *rewakes = *rewakes + 1;
    }
    uintptr_t sgi = redist + 0x10000;
    if ((read32 (sgi, 0x100) & kSgiPpiEnable) != kSgiPpiEnable) {
      write32 (sgi, 0x80, 0xffffffff);
      write32 (sgi, 0xd00, 0);
      for (unsigned off = 0x400; off < 0x420; off += 4) {
        write32 (sgi, off, off == 0x418 ? 0x60808080U : 0x80808080U);
      }
      write32 (sgi, 0x100, kSgiPpiEnable);
      __asm__ volatile ("dsb sy" ::: "memory");
      (void)waitClear (redist, 0, 8U);
      *rewakes = *rewakes + 1;
    }
  }
  uint64_t value;
  __asm__ volatile ("mrs %0, icc_sre_el1" : "=r" (value));
  value |= 1;
  __asm__ volatile ("msr icc_sre_el1, %0\n\tisb" :: "r" (value) : "memory");
  __asm__ volatile ("mrs %0, icc_ctlr_el1" : "=r" (value));
  value &= ~2ULL;
  __asm__ volatile ("msr icc_ctlr_el1, %0\n\tisb" :: "r" (value) : "memory");
  value = 0xff;
  __asm__ volatile ("msr icc_pmr_el1, %0" :: "r" (value) : "memory");
  value = 0;
  __asm__ volatile ("msr icc_bpr1_el1, %0" :: "r" (value) : "memory");
  value = 1;
  __asm__ volatile ("msr icc_igrpen1_el1, %0\n\tdsb sy\n\tisb" :: "r" (value) : "memory");
}

void ArmCpu::sleepDeepFinish (void)
{
  volatile struct armcpu_sleep_stats &st = armcpu_sleep_stats;
  const struct armcpu_sleep_board *board = __atomic_load_n (&gSleepBoard, __ATOMIC_ACQUIRE);
  st.phase = 4;
  armcpu_sleep_deep[ArmcpuDeepPowerdowns] = armcpu_sleep_deep[ArmcpuDeepPowerdowns] + 1;
  sleepArmTimer (ARMCPU_SLEEP_NEVER);
  const unsigned words = gSleepDeep->words < ARMCPU_SLEEP_SPI_WORDS ? gSleepDeep->words : ARMCPU_SLEEP_SPI_WORDS;
  uint32_t pending[ARMCPU_SLEEP_SPI_WORDS] = {};
  for (unsigned w = 1; w < words; w++) { pending[w] = read32 (gDist, 0x200 + 4 * w); }
  const uint32_t source = armcpu_sleep_pending_source (pending, gSleepDeep->keep);
  armcpu_sleep_deep[ArmcpuDeepLastSource] = source;
  if (source != ARMCPU_SLEEP_SPURIOUS && board != nullptr && board->should_wake != nullptr) { (void)board->should_wake (source); }
  if (board != nullptr && board->restore != nullptr) { board->restore (); }
  // Restore the distributor for a power-down wake (CTLR/IGROUPR/IPRIORITYR/ICFGR/IROUTER).
  write32 (gDist, 0x000, gSleepDeep->gicdCtlr & ~3U);
  (void)waitClear (gDist, 0x000, 1U << 31);
  for (unsigned w = 1; w < words; w++) { write32 (gDist, 0x180 + 4 * w, 0xffffffff); }
  (void)waitClear (gDist, 0, 1U << 31);
  for (unsigned w = 1; w < words; w++) { write32 (gDist, 0x080 + 4 * w, gSleepDeep->gicdIgroupr[w]); }
  const unsigned prioWords = words * 8 < 256 ? words * 8 : 256;
  for (unsigned i = 8; i < prioWords; i++) { write32 (gDist, 0x400 + 4 * i, gSleepDeep->gicdIpriorityr[i]); }
  const unsigned cfgWords = words * 2 < 64 ? words * 2 : 64;
  for (unsigned i = 2; i < cfgWords; i++) { write32 (gDist, 0xc00 + 4 * i, gSleepDeep->gicdIcfgr[i]); }
  for (uint32_t i = 0; i < gSleepDeep->gicdIrouterCount && i < 24U; ++i) {
    const uint32_t sid = gSleepDeep->gicdIrouterId[i];
    if (sid >= 32U && sid < 1020U) { write64 (gDist, 0x6000 + 8 * sid, gSleepDeep->gicdIrouter[i]); }
  }
  write32 (gDist, 0x000, gSleepDeep->gicdCtlr | (1U << 4) | (1U << 1));
  (void)waitClear (gDist, 0x000, 1U << 31);
  for (unsigned w = 1; w < words; w++) { if (gSleepDeep->saved[w] != 0) { write32 (gDist, 0x100 + 4 * w, gSleepDeep->saved[w]); } }
  if (gSpiIpi) { configureBootSpiIpis (gDist); }
  uint64_t rewakes = 0;
  restoreGicAfterPowerdown (&rewakes);
  st.last_intid = source;
  st.last_reason = ArmcpuWakePowerdown;
  st.asleep_ticks = counter () - gSleepDeep->start;
  st.entries = st.entries + 1;
  if (gSleepDeep->tickSuspended) {
    void (*resumeTick) (void) = __atomic_load_n (&gSleepTickResume, __ATOMIC_ACQUIRE);
    if (resumeTick != nullptr) { resumeTick (); }
  }
  st.phase = 5;
}

static void armcpuPlatformSleep (boolean_t bootCpu)
{
  if (!bootCpu) { sleepCoreOff (); }
  armcpu_sleep_stats.phase = 1;
  sleepBootWait ();
}

void ArmCpu::enableCPUTimeBase (bool enabled)
{
  uint64_t value = enabled ? 1 : 2;
  __asm__ volatile ("msr cntv_ctl_el0, %0\n\tisb" :: "r" (value) : "memory");
}

void ArmCpu::quiesceCPU (void)
{
  armcpu_quiesce_calls=armcpu_quiesce_calls+1;
  // System sleep: XNU's cpu_sleep (no USE_APPLEARMSMP on this kernel) only calls this, and a return is a "zombie processor" panic.
  // ml_arm_sleep takes the core to the platform hook above; the boot core comes back through arm_init_cpu, never here.
  if (gSleepEnabled && ml_is_quiescing ()) {
    enableCPUTimeBase (false);
    ml_arm_sleep ();
  }
  if(diagnosePower)panic("ArmCpu: unsupported quiesce requested before timer/GIC disable caller=%p halt=%u timer=%llu phase=%u",__builtin_return_address(0),armcpu_halt_calls,armcpu_timer_interrupts,armcpu_irq_phase);
  enableCPUTimeBase (false);
  uint64_t value = 0;
  __asm__ volatile ("msr icc_igrpen1_el1, %0\n\tdsb sy\n\tisb" :: "r" (value) : "memory");
}

// IOCPUSleepKernel, its only caller, calls this on the boot core for every core in turn before processor_sleep() takes that core
// down from its own context (cpu_sleep → quiesceCPU): only the state is recorded here.
void ArmCpu::haltCPU (void)
{
  armcpu_halt_calls=armcpu_halt_calls+1;
  setCPUState (kIOCPUStateStopped);
}

// The new core runs with its MMU and caches off until start_cpu enables them, so it reads the reset vector, ResetHandlerData
// and the boot arguments from memory. Write those lines back to the point of coherency first: on this SoC the boot CPU's
// dirty cache lines are not guaranteed to be visible to a core with caches off (XNU only flushes the per-CPU data).
static void cleanToMemory (const void *start, size_t length)
{
  uint64_t ctr;
  __asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
  uintptr_t line = static_cast<uintptr_t> (4) << ((ctr >> 16) & 15);
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~(line - 1), end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += line) { __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory"); }
  __asm__ volatile ("dsb sy\n\tisb" ::: "memory");
}

kern_return_t ArmCpu::startCPU (vm_offset_t, vm_offset_t)
{
  if (!secondary) { return KERN_NOT_SUPPORTED; }
  bool hvc = false;
  if (!psciConduit (&hvc)) { armcpu_smp_psci_rc[logicalId] = -1001; return KERN_NOT_SUPPORTED; }
  armcpu_smp_conduit = hvc ? 2 : 1;
  static volatile uint32_t asked = 0;
  if (gStats && __atomic_exchange_n (&asked, 1U, __ATOMIC_ACQ_REL) == 0) {
    // What the firmware offers for idle. These calls change no state: PSCI_VERSION, then from PSCI 1.0 on PSCI_FEATURES of the SMC64
    // CPU_SUSPEND and of PSCI_SET_SUSPEND_MODE.
    // PSCI_VERSION is a 32-bit call: its answer is the low half of x0, and a negative one is an error.
    const int32_t version = static_cast<int32_t> (psciCall (hvc, 0x84000000ULL, 0, 0, 0));
    armcpu_psci[1] = version;
    armcpu_psci[0] = 1;
    if (version >= 0x10000) {
      armcpu_psci[2] = static_cast<int32_t> (psciCall (hvc, 0x8400000aULL, 0xc4000001ULL, 0, 0));
      armcpu_psci[3] = static_cast<int32_t> (psciCall (hvc, 0x8400000aULL, 0x8400000fULL, 0, 0));
      armcpu_psci[0] = 2;
    }
  }
  // PSCI 0.2 CPU_ON (SMC64 function id); the entry point is the kernel's physical reset vector page, whose reset
  // code selects this core's cpu_data entry by MPIDR affinity. The context id is unused by that code.
  uint64_t entry = static_cast<uint64_t> (ml_static_vtop (reinterpret_cast<vm_offset_t> (LowResetVectorBase)));
  cleanToMemory (LowResetVectorBase, 0x10000);   // reset vector, start_cpu and the code up to the MMU enable
  cleanToMemory (ResetHandlerData, 0x1000);
  cleanToMemory (const_boot_args, 0x1000);
  armcpu_smp_step[logicalId] = 4;
  int64_t result = psciCall (hvc, 0xc4000003ULL, affinity & 0xff00ffffffULL, entry, 0);
  armcpu_smp_psci_rc[logicalId] = static_cast<int32_t> (result);
  return result == 0 ? KERN_SUCCESS : KERN_FAILURE;
}

const OSSymbol *ArmCpu::getCPUName (void)
{
  return cpuName;
}

// Readback after configuration: bit 0 group 1, bit 1 enabled, bit 2 edge, bits 8..15 priority; IROUTER separately.
static IOReturn spiAttachUnlocked (uint32_t intid, bool edge, void (*handler) (void *), void *context,
                                   uint32_t *readback, uint64_t *router)
{
  if (gDist == 0 || armcpu_gic_ready == 0 || handler == nullptr) { return kIOReturnNotReady; }
  const unsigned interrupts = ((read32 (gDist, 4) & 31) + 1) * 32;
  if (intid < 32 || intid >= 1020 || intid >= interrupts) { return kIOReturnBadArgument; }
  const uint32_t used = __atomic_load_n (&gSpiUsed, __ATOMIC_ACQUIRE);
  for (uint32_t slot = 0; slot < used; slot++) {
    if (gSpi[slot].id == intid) { return kIOReturnExclusiveAccess; }
  }
  if (used >= ARMCPU_SPI_SLOTS) { return kIOReturnNoResources; }
  const uint32_t word = (intid / 32) * 4, bit = 1U << (intid % 32);
  write32 (gDist, 0x180 + word, bit); // ICENABLER while it is reconfigured
  if (!waitClear (gDist, 0, 1U << 31)) { return kIOReturnTimeout; }
  write32 (gDist, 0x80 + word, read32 (gDist, 0x80 + word) | bit); // IGROUPR: group 1 (RAZ/WI if secure owns it)
  write8 (gDist, 0x400 + intid, 0xa0);
  const unsigned cfg = 0xc00 + (intid / 16) * 4, shift = (intid % 16) * 2 + 1;
  write32 (gDist, cfg, (read32 (gDist, cfg) & ~(1U << shift)) | ((edge ? 1U : 0U) << shift));
  write64 (gDist, 0x6000 + 8 * intid, gBootAffinity);
  gSpi[used] = {intid, handler, context, 0};
  __atomic_store_n (&gSpiUsed, used + 1, __ATOMIC_RELEASE);
  __atomic_fetch_or (&gSpiRoutes[intid], 1U << used, __ATOMIC_RELEASE);
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gDist, 0x100 + word, bit); // ISENABLER
  if (readback != nullptr) {
    *readback = ((read32 (gDist, 0x80 + word) & bit) ? 1U : 0U) | ((read32 (gDist, 0x100 + word) & bit) ? 2U : 0U) |
                (((read32 (gDist, cfg) >> shift) & 1U) << 2) |
                (static_cast<uint32_t> (read8 (gDist, 0x400 + intid)) << 8);
  }
  if (router != nullptr) { *router = read64 (gDist, 0x6000 + 8 * intid); }
  return kIOReturnSuccess;
}

extern "C" IOReturn armcpu_spi_attach (uint32_t intid, bool edge, void (*handler) (void *), void *context,
                                       uint32_t *readback, uint64_t *router)
{
  IOLock *lock = spiRegistrationLock ();
  if (lock == nullptr) { return kIOReturnNoResources; }
  IOLockLock (lock);
  IOReturn result = spiAttachUnlocked (intid, edge, handler, context, readback, router);
  IOLockUnlock (lock); return result;
}

// Level summary sources acknowledge their own pin/peripheral status. Keep all
// handlers until platform shutdown, so IRQ dispatch needs no locks or allocation.
extern "C" IOReturn armcpu_spi_share (uint32_t intid, void (*handler) (void *), void *context)
{
  if (gDist == 0 || !armcpu_gic_ready || handler == nullptr || intid < 32 || intid >= 1020) { return kIOReturnBadArgument; }
  IOLock *lock = spiRegistrationLock ();
  if (lock == nullptr) { return kIOReturnNoResources; }
  IOLockLock (lock);
  const uint32_t used = __atomic_load_n (&gSpiUsed, __ATOMIC_ACQUIRE);
  bool found = false; IOReturn result = kIOReturnSuccess;
  for (uint32_t slot = 0; slot < used; ++slot) {
    if (gSpi[slot].id != intid) { continue; }
    found = true;
    if (gSpi[slot].handler == handler && gSpi[slot].context == context) { IOLockUnlock (lock); return kIOReturnSuccess; }
  }
  if (!found) { result = spiAttachUnlocked (intid, false, handler, context, nullptr, nullptr); }
  else if (read32 (gDist, 0xc00 + (intid / 16) * 4) & (2U << ((intid % 16) * 2))) { result = kIOReturnBadArgument; }
  else if (used >= ARMCPU_SPI_SLOTS) { result = kIOReturnNoResources; }
  else {
    gSpi[used] = {intid, handler, context, 0};
    __atomic_store_n (&gSpiUsed, used + 1, __ATOMIC_RELEASE);
    __atomic_fetch_or (&gSpiRoutes[intid], 1U << used, __ATOMIC_RELEASE);
  }
  IOLockUnlock (lock); return result;
}

// Usable from primary IRQ context; no lock, allocation or serial-engine access.
extern "C" IOReturn armcpu_spi_mask (uint32_t intid, bool masked)
{
  if (!gDist || !armcpu_gic_ready || intid < 32 || intid >= 1020) { return kIOReturnNotReady; }
  if (!__atomic_load_n (&gSpiRoutes[intid], __ATOMIC_ACQUIRE)) { return kIOReturnNotFound; }
  write32 (gDist, (masked ? 0x180U : 0x100U) + (intid / 32) * 4, 1U << (intid % 32));
  __asm__ volatile ("dsb sy" ::: "memory");
  return kIOReturnSuccess;
}

// The driver owns the route and serializes changes to it. For an idle power
// transition, reject an in-flight ISR instead of waiting with a device lock.
extern "C" IOReturn armcpu_spi_mask_idle (uint32_t intid)
{
  if (!gDist || !armcpu_gic_ready || intid < 32 || intid >= 1020) { return kIOReturnNotReady; }
  const unsigned word = (intid / 32) * 4;
  const uint32_t bit = 1U << (intid % 32);
  if (!(read32 (gDist, 0x100 + word) & bit)) { return kIOReturnNotReady; }
  IOReturn rc = armcpu_spi_mask (intid, true);
  if (rc != kIOReturnSuccess) { return rc; }
  const uint64_t start = counter ();
  while ((read32 (gDist, 0) & (1U << 31)) && counter () - start < gCounterHz / 1000) {}
  if ((read32 (gDist, 0) & (1U << 31)) ||
      ((read32 (gDist, 0x100 + word) | read32 (gDist, 0x200 + word) | read32 (gDist, 0x300 + word)) & bit)) {
    (void)armcpu_spi_mask (intid, false);
    return kIOReturnBusy;
  }
  return kIOReturnSuccess;
}

extern "C" uint64_t armcpu_spi_count (uint32_t intid)
{
  const uint32_t used = __atomic_load_n (&gSpiUsed, __ATOMIC_ACQUIRE);
  for (uint32_t slot = 0; slot < used; slot++) {
    if (gSpi[slot].id == intid) { return gSpi[slot].count; }
  }
  return 0;
}

// One text row of the statistics for a board log. Row 0, always there: the IPI totals, whether the scheduler got
// ml_cpu_init_completed, the idle latency the cores are registered with, and the firmware's PSCI answers. With diag=1 one more row
// per registered core follows, each list in the order of the ranges of ArmCpuCoreStats:
//   idle n= periods, ms= time in them | woken by timer, IPI, device interrupt, none
//   ipi out= sent, def= asked deferred, can= cancel requests, ns= mean and longest send
//   in awake / in idle: IPIs by the delay from the send to the handler, us= the longest
// and after those one row per registered core with its timer interrupts by the delay after their deadline, us= the longest.
// Returns the row's length, 0 past the last row.
extern "C" unsigned armcpu_stats_row (unsigned index, char *row, unsigned size)
{
  if (row == nullptr || size == 0) { return 0; }
  const uint32_t seen = __atomic_load_n (&gCoreSeen, __ATOMIC_ACQUIRE);
  if (index == 0) {
    // Sums of the per-core counters, each written by its own core only. armcpu_ipi_sent and armcpu_ipi_interrupts are shared by
    // all cores without a lock and lose counts.
    uint64_t sent = 0, taken = 0, deferred = 0, cancelled = 0;
    for (unsigned c = 0; c < ARMCPU_SMP_SLOTS; c++) {
      sent += gCore[c].sent; taken += armcpu_core_sgi[c]; deferred += gCore[c].sentDeferred; cancelled += gCore[c].cancelled;
    }
    snprintf (row, size, "[cpu wake] ipi sent=%llu taken=%llu deferred=%llu cancel=%llu | sched init completed=%u | idle latency us=%u | psci ",
              static_cast<unsigned long long> (sent), static_cast<unsigned long long> (taken),
              static_cast<unsigned long long> (deferred), static_cast<unsigned long long> (cancelled), armcpu_cpu_init_completed,
              gIdleLatencyNs / 1000U);
    const unsigned n = static_cast<unsigned> (strnlen (row, size));
    if (n + 1 < size) {
      if (armcpu_psci[0] == 0) {
        snprintf (row + n, size - n, "not asked");
      } else if (armcpu_psci[0] == 1) {
        snprintf (row + n, size - n, "version=%x", static_cast<uint32_t> (armcpu_psci[1]));
      } else {
        snprintf (row + n, size - n, "version=%x suspend=%d mode=%d", static_cast<uint32_t> (armcpu_psci[1]), armcpu_psci[2], armcpu_psci[3]);
      }
    }
    return static_cast<unsigned> (strnlen (row, size));
  }
  if (!gStats) { return 0; }
  const unsigned cores = static_cast<unsigned> (__builtin_popcount (seen));
  const bool timerRow = index > cores;
  if (timerRow) { index -= cores; }
  unsigned cpu = ARMCPU_SMP_SLOTS;
  for (unsigned c = 0, at = 0; c < ARMCPU_SMP_SLOTS; c++) {
    if ((seen & (1U << c)) != 0 && ++at == index) { cpu = c; break; }
  }
  if (cpu == ARMCPU_SMP_SLOTS) { return 0; }
  const ArmCpuCoreStats &core = gCore[cpu];
  const uint64_t hz = gCounterHz;
  if (timerRow) {
    snprintf (row, size, "[cpu%u timer] late awake %u/%u/%u/%u us=%llu | late in idle %u/%u/%u/%u us=%llu", cpu,
              core.timerLate[0][0], core.timerLate[0][1], core.timerLate[0][2], core.timerLate[0][3],
              static_cast<unsigned long long> (core.timerLateMost[0] * 1000000ULL / hz),
              core.timerLate[1][0], core.timerLate[1][1], core.timerLate[1][2], core.timerLate[1][3],
              static_cast<unsigned long long> (core.timerLateMost[1] * 1000000ULL / hz));
    return static_cast<unsigned> (strnlen (row, size));
  }
  const uint32_t sent = core.sent, timed = core.sendsTimed;
  snprintf (row, size, "[cpu%u] idle n=%u/%u/%u/%u ms=%llu/%llu/%llu/%llu woke t=%u i=%u d=%u n=%u | irq t=%u i=%u d=%u | ipi out=%u def=%u can=%u "
            "ns=%llu/%llu | in awake %u/%u/%u/%u us=%llu | in idle %u/%u/%u/%u us=%llu",
            cpu, core.idlePeriods[0], core.idlePeriods[1], core.idlePeriods[2], core.idlePeriods[3],
            static_cast<unsigned long long> (core.idleTicks[0] * 1000 / hz), static_cast<unsigned long long> (core.idleTicks[1] * 1000 / hz),
            static_cast<unsigned long long> (core.idleTicks[2] * 1000 / hz), static_cast<unsigned long long> (core.idleTicks[3] * 1000 / hz),
            core.wokenBy[0], core.wokenBy[1], core.wokenBy[2], core.wokenBy[3],
            armcpu_core_timer[cpu], armcpu_core_sgi[cpu], core.deviceInterrupts, sent, core.sentDeferred, core.cancelled,
            static_cast<unsigned long long> (timed != 0 ? core.sendTicks * 1000ULL / timed * 1000000ULL / hz : 0),
            static_cast<unsigned long long> (core.sendMost * 1000000000ULL / hz),
            core.taken[0][0], core.taken[0][1], core.taken[0][2], core.taken[0][3],
            static_cast<unsigned long long> (core.takenMost[0] * 1000000ULL / hz),
            core.taken[1][0], core.taken[1][1], core.taken[1][2], core.taken[1][3],
            static_cast<unsigned long long> (core.takenMost[1] * 1000000ULL / hz));
  return static_cast<unsigned> (strnlen (row, size));
}
