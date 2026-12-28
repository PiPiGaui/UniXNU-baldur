# BaldurArmCpu

`ArmCpu` driver for the Lenovo Legion Tab Y700 Gen 5 (`TB323FU` / `baldur`, Qualcomm
SM8850P / kaanapali, 8x Oryon). It brings up all eight CPUs, the GICv3, the
architectural timer and the PSCI CPU_ON path, so the macOS 27.3 XNU kernel can
run SMP on the tablet.

Built as `libBaldurArmCpu.a` by `scripts/build-baldur-armcpu.py` at
`{tree}/build/baldur-armcpu/libBaldurArmCpu.a`.  `XNU_ARMCPU=1` force-loads
`{tree}/build/armcpu/libArmCpu.a` (the `component:ArmCpu` product), so the
board build command — ordered after `component:ArmCpu` in
`board.toml [kernel].archives` — also installs the same archive there in
place.

## SM8850P specifics

| Item | Value |
| --- | --- |
| E-cluster MPIDR | `0x0, 0x100, 0x200, 0x300, 0x400, 0x500` (Aff2 = 0) |
| P-cluster MPIDR | `0x10000, 0x10100` (Aff2 = 1) |
| GICv3 Distributor | `0x17000000` (`0x10000`) |
| GICv3 Redistributors | `0x17080000` (`0x200000`, stride `0x40000`) |
| GICv3 ITS | `0x17040000` |
| Cross-CPU IPI | SGI 1 (`ICC_SGI1R_EL1` INTID field, bit 24) |
| Timer | `CNTFRQ_EL0 = 19200000` (19.2 MHz), PPI 27 |
| PSCI conduit | `smc` (Gunyah EL2) |

The source carries the SM8850 (pudding) ArmCpu 7620b651 fixes that were
verified on real SM8850 hardware and carry over to SM8850P:

* **MPIDR Aff2 mask `0xffffff`** — the Oryon prime cores only differ in Aff2
  (`0x10000` / `0x10100`); the old `0xffff` mask made them alias cpu0/cpu1.
* **`kSgiPpiEnable = 0x0800ffff`** — enables SGI 0..15 and the virtual timer
  PPI 27. SM8850P routes its cross-CPU IPI on SGI 1; the stock
  `1U | (1U << 27)` mask disabled it and left secondary cores stranded in WFI.
  `armcpu-sgi=0..15` can select another SGI for diagnostics.
* **`cleanToMemory()` (`dc civac` to PoC)** before `PSCI CPU_ON` — the new core
  starts with MMU and caches off, so the reset vector page, `ResetHandlerData`
  and `const_boot_args` are written back to the point of coherency first.
* **`armcpu-spi-ipi=1`** — software-pended SPIs 1008..1015 are the per-core
  IPIs on Gunyah (the `ICC_SGI1R_EL1` write is emulated by the hypervisor).
  `armcpu-self-ipi=1` makes every core send itself the start-up SGI from
  `initCPU`, as XNU's `processor_up()` expects.
* Boot-args: `armcpu-spi-ipi=1 armcpu-self-ipi=1 smp=1`, optional
  `armcpu-idle-latency-us=50`, `diag=1`, `armcpu-edge=1`.

## Files

* `ArmCpu.cpp` — the driver (adapted from `UniXNU-pudding` `scripts/vendor/ArmCpu/`).
* `ArmCpuSleep.h` — board sleep callback layout (`armcpu_sleep_register`).
* `tools/check-mmio-access.py` — host check that every device register access
  is a single load/store (Gunyah traps and emulates only those forms).

## Running a small AArch64 program on Gunyah

On this Y700 the stock hypervisor owns EL2. The XNU host and the single-vCPU guest each run at EL1. For ordinary tasks, a fixed guest monitor sets up the virtual GICv3 and enters the supplied program at EL0. This interface is independent of Hypervisor.framework.

From `package/BaldurArmCpu/tools` on the arm64 macOS build host, with Clang and LLD in PATH, build the CLI and the example program.

```sh
clang -arch arm64 -O2 -Wall -Wextra -Werror baldur-vm.c -o baldur-vm
codesign -s - -f baldur-vm
clang -target aarch64-none-elf -ffreestanding -Os -fno-stack-protector -mgeneral-regs-only -mstrict-align -c guest-hello.c -o hello.o
ld.lld -T guest.ld --oformat=binary hello.o -o hello.bin
```

Copy the CLI and the flat image to the tablet and run from a local directory.

```sh
printf 'hello\n' | sudo ./baldur-vm hello.bin
printf 'hello\n' | sudo ./baldur-vm --paged hello.bin
```

The driver accepts one synchronous request per call to `hw.baldur_vm_run`. Input comes from stdin. The CLI writes the result to stdout and reports timing on stderr. Guest ticks cover the EL0 call and its return through the guest monitor. Host time also includes VM allocation, start, exit, reset and reclamation. An outstanding RM reply can be collected by retrying the same image, flags and input. The separate `hw.baldur_rm_status` diagnostic contains no image or buffer contents.

Use trusted freestanding programs only. By default the monitor and program share a flat address space within the 2 MiB guest, with the guest MMU off. The input and output areas each hold 16 KiB, with a maximum 32 KiB program linked at 0x80010000. Entrypoint `start` receives the input pointer, byte count, output pointer and capacity in x0 through x3. Return the byte count in w0. A return above capacity, a synchronous exception, and virtual timer IRQ 27 after 100 ms have distinct outcomes. A malformed program can disrupt its own monitor. No device passthrough or guest-supplied physical address is supported.

With `--paged`, the monitor enables stage 1 translation, instruction cache and data cache for the guest. It uses 4 KiB guest pages on the 16 KiB XNU host. The EL0 program and return stub are read-only and executable. The input is read-only. Use the 64 KiB stack and output buffer for writable data. Flat paged images have no writable global storage. Use the two-segment ELF profile below for initialized data and BSS. The monitor and its mailbox are privileged, and the page tables have no guest virtual mapping. The driver checks the actual M, C and I bits reported in `hw.baldur_rm_status`.

The driver takes the RX interrupt number from the Gunyah information area and requests an edge-triggered route. Only the caller reads queue messages. A sequence check closes the gap between an empty receive and blocking. A 1 ms timeout keeps the timed retry path available. The optional `--poll` flag selects the old fixed 1 ms wait per empty receive for that request, with either guest memory mode. It does not detach an already registered interrupt. The diagnostic reports `rx_intid` (zero for polling), route, delivered edges, blocking attempts, changes before blocking and timeout counts.

When the screen is off, a synchronous program run requests a CPU frequency floor while the kernel is inside the VM operation. Both clusters can run the proxy vCPU. The adaptive governor uses one third of the highest OPP index, rounded up, subject to its battery and thermal limits. The request ends on return, including a failed or incomplete call. Use `--no-floor` to compare against the original policy. The screen-on path leaves the governor alone. The `vm_floor` field reports a request. Read `hw.baldur_cpufreq_diag` for the active flag and actual frequency readbacks.

`hw.baldur_rm_status` reports elapsed microseconds by operation. `id_us` includes discovery of the local ID and allocation of the guest ID. `prep_us` includes memory allocation, zeroing, copying and synchronization. `share_us` excludes that preparation. Configuration and initialization have separate fields. `start_us` includes the resource query. `run_us` covers the vCPU calls and any waits between them. Exit and reset include their respective notifications. Reclaim includes result verification and release includes freeing the pages. A retry adds only time in the kernel to the existing counters. CLI host time also covers time outside these phases.

For a second example, compile `guest-filter.c` using the same commands in place of `guest-hello.c`. It processes a grayscale image with 128 pixels per row and up to 128 rows.

### Running an ELF with initialized data and BSS

The CLI recognizes the static little-endian ELF64 format produced by `guest-paged.ld` and enables paging automatically. A first read/execute segment starts at 0x80010000 and includes up to 24 KiB of code and constants. The second segment at 0x80016000 is read/write and non-executable. It supports up to 8 KiB of file data and a total size of 40 KiB including BSS. The 64 KiB stack is separate. Each invocation starts with a fresh image. The two segments use the same freestanding `start` ABI as the flat examples. There is no dynamic loader, libc or Linux syscall layer.

```sh
clang -target aarch64-none-elf -ffreestanding -O2 -fno-stack-protector -mgeneral-regs-only -mstrict-align -c guest-equalize.c -o equalize.o
ld.lld -T guest-paged.ld -z max-page-size=4096 equalize.o -o equalize.elf
```

On the tablet, the following example reads 8-bit grayscale samples and writes the histogram-equalized result. A uniform image retains its original value.

```sh
sudo ./baldur-vm equalize.elf <input.gray >output.gray
```

### Booting the FreeRTOS example at guest EL1

The `--rtos` option selects a different entry path. The guest installs its own vectors, GICv3 driver, virtual timer and FreeRTOS scheduler. Only use trusted images. The OS owns its exception handlers, so the EL0 monitor's timeout does not apply. Gunyah continues to own physical EL2. This is a single-vCPU guest with no device passthrough.

From `package/BaldurArmCpu/tools`, build with Clang, LLD and a separate, unmodified [FreeRTOS-Kernel V11.2.0 checkout](https://github.com/FreeRTOS/FreeRTOS-Kernel/releases/tag/V11.2.0). The helper uses the ARM_AARCH64_SRE port with GUEST defined. It neither fetches nor modifies the dependency.

```sh
sh freertos/build.sh /path/to/FreeRTOS-Kernel freertos.elf cached
sh freertos/build.sh /path/to/FreeRTOS-Kernel freertos-flat.elf flat
sh freertos/build.sh /path/to/FreeRTOS-Kernel freertos-long.elf cached 128
```

On the tablet, send up to 16384 grayscale bytes. Each output byte is 255 minus the input value. The example inverts eight blocks by default. The last build argument selects 1 through 128 blocks. The lower priority task never yields. The supervisor uses vTaskDelay and can only resume when the virtual timer on PPI 27 interrupts the worker. The handler checks the enabled timer, expiry status and compare value. An early PPI leaves the current deadline in place and returns through the port's normal end-of-interrupt path. Diagnostics count accepted timer ticks, supervisor wakes and completed blocks.

```sh
sudo /Library/UniXNU/baldur-vm --rtos /Library/UniXNU/GuestExamples/freertos.elf <input.gray >output.gray
sysctl hw.baldur_rm_status
```

This profile uses the same ELF layout as `guest-paged.ld`, with an entry branch over the BRT1 tag. The guest starts with stage 1 translation off. The host branches from the base of the 2 MiB parcel to 0x80010000. It supplies the per-run word and input length at 0x80004000 and 0x80004020, followed by separate input and output buffers at 0x80008000 and 0x8000c000. The guest reports its completion in that mailbox and shuts down through virtual PSCI. The host reads the result after reset and memory reclamation. An EL1 exception produces a diagnostic instead of output.

The build defaults to `flat` for compatibility. The installed Y700 example uses `cached`. In that build the guest constructs four 4 KiB translation tables starting at 0x80020000, maps the virtual GIC as device memory, maps read-only text and input separately from writable data, and enables both caches. It cleans the output and mailbox to the point of coherency before shutdown. `--rtos` and `--paged` remain mutually exclusive. The host's `paged=0` describes the absence of the EL0 monitor. Check guest `sctlr & 0x1005` for the actual M, C and I bits.

SPDX-License-Identifier: BSD-2-Clause-Patent (see `LICENSE`).
