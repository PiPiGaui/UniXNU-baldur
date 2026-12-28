/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_GUNYAH_GUEST_H
#define BALDUR_GUNYAH_GUEST_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "BaldurVm.h"

/* RM receives the DT at offset 1 MiB with room
 * for its overlay. The host supplies all physical resources. */
static constexpr size_t kBaldurGuestBytes = 0x200000;
static constexpr size_t kBaldurGuestDtb = 0x100000;
static constexpr uint32_t kBaldurGuestBase = 0x80000000U;
static constexpr size_t kBaldurGuestDtBytes = 0x10000;

/* One contiguous guest IPA range backed by smaller host allocations. */
static constexpr uint32_t kLinuxPiece = 512U << 10;
static constexpr uint32_t kLinuxRam = 24U << 20;
static constexpr uint32_t kLinuxPieces = kLinuxRam / kLinuxPiece;
static constexpr uint32_t kLinuxEntry = 2U << 20;
static constexpr uint32_t kLinuxConsole = 0x20000, kLinuxConsoleBytes = 0x10000;

static inline bool
baldur_guest_fdt(uint8_t *dt, size_t bytes, const BaldurVmRequest *boot = nullptr)
{
	if (!dt || bytes < kBaldurGuestDtBytes) return false;
	const uint32_t names = 0x1000;
	const uint32_t start = boot ? 88 : 56; // header, reservations, zero terminator
	uint32_t cursor = start, next = names;
	bool ok = true;
	auto be = [&](uint32_t offset, uint32_t n) {
		uint32_t val = __builtin_bswap32(n);
		memcpy(dt + offset, &val, 4);
	};
	auto word = [&](uint32_t n) {
		if (cursor > names - 4) { ok = false; return; }
		be(cursor, n); cursor += 4;
	};
	auto put = [&](const char *s) {
		const size_t len = strlen(s) + 1;
		if (len > names - cursor) { ok = false; return; }
		memcpy(dt + cursor, s, len);
		cursor += (len + 3) & ~3U;
	};
	auto node = [&](const char *s) { word(1); put(s); };
	auto close = [&]() { word(2); };
	auto prop = [&](const char *s, uint32_t n) {
		const size_t len = strlen(s) + 1;
		if (len > kBaldurGuestDtBytes - next) { ok = false; return; }
		word(3); word(n); word(next - names);
		memcpy(dt + next, s, len);
		next += len;
	};
	auto string = [&](const char *key, const char *text) {
		prop(key, static_cast<uint32_t>(strlen(text) + 1)); put(text);
	};
	auto cell = [&](const char *key, uint32_t value) { prop(key, 4); word(value); };
	auto pair = [&](const char *key, uint32_t value) { prop(key, 8); word(0); word(value); };
	memset(dt, 0, kBaldurGuestDtBytes);
	// The loader and log are internal buffers within guest RAM. A static
	// /reserved-memory child instead describes an independent RM parcel.
	if (boot) {
		be(44, kBaldurGuestBase); be(52, 0x10000);
		be(60, kBaldurGuestBase + kLinuxConsole); be(68, kLinuxConsoleBytes);
	}
	node("");
	cell("#address-cells", 2); cell("#size-cells", 2);
	string("compatible", "linux,dummy-virt"); cell("interrupt-parent", 1);
	node("chosen");
	if (boot) {
		string("bootargs", "rdinit=/init panic=1 loglevel=7 ramoops.mem_address=0x80020000 "
		                  "ramoops.mem_size=65536 ramoops.console_size=65536 ramoops.record_size=0 "
		                  "ramoops.pmsg_size=0 ramoops.ftrace_size=0");
		const size_t n = boot->inputBytes;
		if (n > BALDUR_LINUX_INPUT) return false;
		if (n) {
			prop("baldur,input", static_cast<uint32_t>(n));
			if (n > names - cursor) return false;
			memcpy(dt + cursor, boot->input, n);
			cursor += (n + 3) & ~3U;
		}
	}
	close();
	if (boot) {
		node("timer");
		string("compatible", "arm,armv8-timer");
		prop("always-on", 0);
		prop("interrupts", 48);
		// Architected PPIs. Gunyah supplies the virtual timer on INTID 27.
		const uint32_t ppis[] = {13, 14, 11, 10};
		for (auto ppi : ppis) { word(1); word(ppi); word(4); }
		close();
	}
	node("cpus");
	cell("#address-cells", 1); cell("#size-cells", 0);
	const unsigned cores = boot && (boot->flags & BALDUR_LINUX_SMP) ? 2U : 1U;
	for (unsigned i = 0; i < cores; ++i) {
		node(i ? "cpu@1" : "cpu@0");
		string("device_type", "cpu"); string("compatible", "arm,arm-v8");
		string("enable-method", "psci"); cell("reg", i);
		close();
	}
	close();
	/* RM installs /memory in its overlay. Do not create a second,
	 * unit-addressed memory node outside that overlay. */
	node("psci");
	string("compatible", "arm,psci-1.0"); string("method", "hvc");
	close();
	node("intc@8000000");
	string("compatible", "arm,gic-v3"); cell("phandle", 1);
	prop("interrupt-controller", 0); cell("#interrupt-cells", 3);
	cell("#address-cells", 0);
	prop("reg", 32);
	word(0); word(0x08000000); word(0); word(0x10000);
	word(0); word(0x080a0000); word(0); word(cores * 0x20000);
	close();
	node("gunyah-vm-config");
	string("image-name", "baldur-test"); string("os-type", "linux");
	node("memory"); cell("#address-cells", 2); cell("#size-cells", 2);
	pair("base-address", kBaldurGuestBase); pair("size-max", boot ? kLinuxRam : kBaldurGuestBytes);
	close();
	node("interrupts"); cell("config", 1); close();
	node("vcpus"); string("affinity", "proxy"); close();
	node("vdevices"); string("generate", "/hypervisor"); close();
	close(); close(); word(9);
	if (!ok) return false;
	be(0, 0xd00dfeed); be(4, next); be(8, start); be(12, names); be(16, 40);
	be(20, 17); be(24, 16); be(28, 0); be(32, next - names); be(36, cursor - start);
	return true;
}

/* Position-independent AArch64 test at the RAM base, mailbox at +16 KiB.
 * Read CurrentEL and transform the host's per-run word. PSCI SYSTEM_OFF
 * is issued by the guest, using its virtual HVC conduit. Mode 5 only.
 * Never execute guest instructions in the host mapping. */
static constexpr size_t kBaldurGuestMailbox = 0x4000;
static constexpr uint32_t kBaldurGuestText[] = {
	0x10000009, // adr x9, .
	0x91401129, // add x9,x9,#4,lsl #12
	0xd538424a, // mrs x10,CurrentEL
	0xb940012b, // ldr w11,[x9]
	0x4acb356b, // eor w11,w11,w11,ror #13
	0x2900ad2a, // stp w10,w11,[x9,#4]
	0xd50b7e29, // dc civac,x9
	0xd5033f9f, // dsb sy
	0x52800100, // mov w0,#8
	0x72b08000, // movk w0,#0x8400,lsl #16
	0xd4000002, // hvc #0
	0xd503207f, // wfi
	0x17ffffff, // b .-4
};

static inline uint32_t baldur_guest_expected(uint32_t input)
{
	return input ^ ((input >> 13) | (input << 19));
}

/* Mode 6 uses the same 2 MiB parcel. The extra guest remains fixed.
 * At EL1 poll the masked virtual timer with a finite count, then ERET
 * to EL0. Transform 1024 words, enter EL1 twice via SVC, return to EL0
 * once and finally power off. No host data selects a PC or instruction.
 * Bits 4:0 of SPSR_EL1 identify the originating exception level.
 * Assembled using clang -target arm64-apple-macos13. Labels are local. */
static constexpr uint32_t kBaldurGuestTask[] = {
	0x14000003U, // b entry
	0x14000034U, // b svc_handler
	0x14000047U, // b poweroff
	// entry
	0x10000009U, // adr x9,.
	0xd1003129U, // sub x9,x9,#12
	0x91200130U, // add x16,x9,#2048
	0xd518c010U, // msr vbar_el1,x16
	0xd5034fdfU, // msr daifset,#15
	0xd5033fdfU, // isb
	0x91401129U, // add x9,x9,#4,lsl #12
	0xd538424aU, // mrs x10,CurrentEL
	0xb900052aU, // str w10,[x9,#4]
	0xd53be00cU, // mrs x12,cntfrq_el0
	0xb9000d2cU, // str w12,[x9,#12]
	0xd5033fdfU, // isb
	0xd53be04dU, // mrs x13,cntvct_el0
	0x914005aeU, // add x14,x13,#1,lsl #12
	0xd51be34eU, // msr cntv_cval_el0,x14
	0x5280006cU, // mov w12,#3
	0xd51be32cU, // msr cntv_ctl_el0,x12
	0xd5033fdfU, // isb
	0x52a0008fU, // mov w15,#0x40000
	// poll_timer
	0xd53be32cU, // mrs x12,cntv_ctl_el0
	0x3710006cU, // tbnz w12,#2,timer_done
	0x710005efU, // subs w15,w15,#1
	0x54ffffa1U, // b.ne poll_timer
	// timer_done
	0xd51be33fU, // msr cntv_ctl_el0,xzr
	0xd5033fdfU, // isb
	0xd53be04eU, // mrs x14,cntvct_el0
	0xcb0d01ceU, // sub x14,x14,x13
	0xb900112cU, // str w12,[x9,#16]
	0xb900152eU, // str w14,[x9,#20]
	0xd280780cU, // mov x12,#0x3c0
	0xd518400cU, // msr spsr_el1,x12
	0x1000006cU, // adr x12,user
	0xd518402cU, // msr elr_el1,x12
	0xd69f03e0U, // eret
	// user
	0x91400520U, // add x0,x9,#1,lsl #12
	0x91400921U, // add x1,x9,#2,lsl #12
	0x52808002U, // mov w2,#1024
	0x528000e3U, // mov w3,#7
	0x52800544U, // mov w4,#42
	0x5280000bU, // mov w11,#0
	// loop
	0xb8404405U, // ldr w5,[x0],#4
	0x1b0310a5U, // madd w5,w5,w3,w4
	0xb8004425U, // str w5,[x1],#4
	0x0b05016bU, // add w11,w11,w5
	0x71000442U, // subs w2,w2,#1
	0x54ffff61U, // b.ne loop
	0xd402ec01U, // svc #0x1760
	0x1101916bU, // add w11,w11,#100
	0xd402ec21U, // svc #0x1761
	0x14000015U, // b poweroff
	// svc_handler
	0xd538520cU, // mrs x12,esr_el1
	0xd538400dU, // mrs x13,spsr_el1
	0x120011adU, // and w13,w13,#31
	0x12003d8eU, // and w14,w12,#0xffff
	0x5282ec0fU, // mov w15,#0x1760
	0x6b0f01dfU, // cmp w14,w15
	0x54000081U, // b.ne finish
	0x2903352cU, // stp w12,w13,[x9,#24]
	0x1100056bU, // add w11,w11,#1
	0xd69f03e0U, // eret
	// finish
	0x2904352cU, // stp w12,w13,[x9,#32]
	0xb900092bU, // str w11,[x9,#8]
	0x91400920U, // add x0,x9,#2,lsl #12
	0x91400401U, // add x1,x0,#1,lsl #12
	// flush
	0xd50b7e20U, // dc civac,x0
	0x91010000U, // add x0,x0,#64
	0xeb01001fU, // cmp x0,x1
	0x54ffffa3U, // b.lo flush
	0xd50b7e29U, // dc civac,x9
	0xd5033f9fU, // dsb sy
	// poweroff
	0x52800100U, // mov w0,#8
	0x72b08000U, // movk w0,#0x8400,lsl #16
	0xd4000002U, // hvc #0
	0xd503207fU, // wfi
	0x17ffffffU, // b .-4
};

/* Mode 7. Use only the virtual distributor and redistributor described
 * by the guest DT (0x08000000 and 0x080a0000). The guest enables only
 * its own virtual timer PPI 27. No host interrupt state is changed.
 * Finite polling observes the return from the handler, never ISTATUS.
 * Vector 5 is IRQ taken from the current EL using SP_EL1. */
static constexpr uint32_t kBaldurGuestIrq[] = {
	0x14000003U, // b entry
	0x1400004cU, // b on_irq
	0x14000046U, // b poweroff
	// entry
	0x10000009U, // adr x9,.
	0xd1003129U, // sub x9,x9,#12
	0xd5034fdfU, // msr daifset,#15
	0xd50041bfU, // msr spsel,#1
	0x91200130U, // add x16,x9,#2048
	0xd518c010U, // msr vbar_el1,x16
	0xd5033fdfU, // isb
	0x91401129U, // add x9,x9,#4,lsl #12
	0xd538424aU, // mrs x10,CurrentEL
	0xb900052aU, // str w10,[x9,#4]
	0xd53be00aU, // mrs x10,cntfrq_el0
	0xb9000d2aU, // str w10,[x9,#12]
	0x52800021U, // mov w1,#1
	0xd518cca1U, // msr icc_sre_el1,x1
	0xd5033fdfU, // isb
	0x52a10002U, // mov w2,#0x08000000
	0x52a10143U, // mov w3,#0x080a0000
	0x52a10164U, // mov w4,#0x080b0000
	0xb9401465U, // ldr w5,[x3,#20]
	0x121e78a5U, // bic w5,w5,#2
	0xb9001465U, // str w5,[x3,#20]
	0xd5033f9fU, // dsb sy
	0x52a00026U, // mov w6,#0x10000
	// wake
	0xb9401465U, // ldr w5,[x3,#20]
	0x36100085U, // tbz w5,#2,ready
	0x710004c6U, // subs w6,w6,#1
	0x54ffffa1U, // b.ne wake
	0x1400002aU, // b poweroff
	// ready
	0x52a10006U, // mov w6,#0x08000000
	0xb9408085U, // ldr w5,[x4,#128]
	0x2a0600a5U, // orr w5,w5,w6
	0xb9008085U, // str w5,[x4,#128]
	0x52801005U, // mov w5,#0x80
	0x39106c85U, // strb w5,[x4,#0x41b]
	0xb9010086U, // str w6,[x4,#256]
	0xb9400045U, // ldr w5,[x2]
	0x321f00a5U, // orr w5,w5,#2
	0xb9000045U, // str w5,[x2]
	0xd5033f9fU, // dsb sy
	0xb9400045U, // ldr w5,[x2]
	0xb9002925U, // str w5,[x9,#40]
	0xb9410085U, // ldr w5,[x4,#256]
	0xb9002d25U, // str w5,[x9,#44]
	0x52801fe2U, // mov w2,#255
	0xd5184602U, // msr icc_pmr_el1,x2
	0xd518cc9fU, // msr icc_ctlr_el1,xzr
	0xd518cce1U, // msr icc_igrpen1_el1,x1
	0xd5033fdfU, // isb
	0x5280000fU, // mov w15,#0
	0x52800011U, // mov w17,#0
	0x52a00212U, // mov w18,#0x100000
	0xd53be04dU, // mrs x13,cntvct_el0
	0x914005aeU, // add x14,x13,#1,lsl #12
	0xd51be34eU, // msr cntv_cval_el0,x14
	0xd51be321U, // msr cntv_ctl_el0,x1
	0xd5033fdfU, // isb
	0xd50342ffU, // msr daifclr,#2
	// wait_irq
	0x35000071U, // cbnz w17,resumed
	0x71000652U, // subs w18,w18,#1
	0x54ffffc1U, // b.ne wait_irq
	// resumed
	0xd50342dfU, // msr daifset,#2
	0xd51be33fU, // msr cntv_ctl_el0,xzr
	0xd5033fdfU, // isb
	0xb9001d31U, // str w17,[x9,#28]
	0xb940012bU, // ldr w11,[x9]
	0x0b0f016bU, // add w11,w11,w15
	0xb900092bU, // str w11,[x9,#8]
	0xd50b7e29U, // dc civac,x9
	0xd5033f9fU, // dsb sy
	// poweroff
	0x52800100U, // mov w0,#8
	0x72b08000U, // movk w0,#0x8400,lsl #16
	0xd4000002U, // hvc #0
	0xd503207fU, // wfi
	0x17ffffffU, // b .-4
	// on_irq
	0xd538cc0fU, // mrs x15,icc_iar1_el1
	0xd5033fdfU, // isb
	0xd53be32cU, // mrs x12,cntv_ctl_el0
	0xd53be04eU, // mrs x14,cntvct_el0
	0xd51be33fU, // msr cntv_ctl_el0,xzr
	0xd5033fdfU, // isb
	0xcb0d01ceU, // sub x14,x14,x13
	0xb900112cU, // str w12,[x9,#16]
	0xb900152eU, // str w14,[x9,#20]
	0xb900192fU, // str w15,[x9,#24]
	0xd5384010U, // mrs x16,spsr_el1
	0x12001210U, // and w16,w16,#31
	0xb9002130U, // str w16,[x9,#32]
	0x11000631U, // add w17,w17,#1
	0x7100063fU, // cmp w17,#1
	0x54fffd81U, // b.ne poweroff
	0x71006dffU, // cmp w15,#27
	0x54fffd41U, // b.ne poweroff
	0xd518cc2fU, // msr icc_eoir1_el1,x15
	0xd5033fdfU, // isb
	0xd69f03e0U, // eret
};

struct BaldurGuestInterrupt {
	uint32_t hz, ctl, ticks, iar, count, origin, gicd, enable;
	bool check(const uint32_t *box, uint32_t input)
	{
		hz = box[3]; ctl = box[4]; ticks = box[5];
		iar = box[6]; count = box[7]; origin = box[8];
		gicd = box[10]; enable = box[11];
		return hz && (ctl & 7) == 5 && ticks >= 4096 && iar == 27 &&
		       count == 1 && origin == 5 && box[2] == input + 27 &&
		       (enable & (1U << 27)) && (gicd & 2);
	}
};

static constexpr uint32_t kGuestVector = 0x800;
static constexpr uint32_t kGuestInput = kBaldurGuestMailbox + 0x1000;
static constexpr uint32_t kGuestOutput = kBaldurGuestMailbox + 0x2000;
static constexpr uint32_t kGuestWords = 1024;
static_assert(sizeof(kBaldurGuestTask) <= kGuestVector &&
              sizeof(kBaldurGuestIrq) <= kGuestVector &&
              kGuestVector + 0x800 <= kBaldurGuestMailbox &&
              kGuestOutput + 4 * kGuestWords <= kBaldurGuestDtb, "guest layout");

static inline void baldur_guest_task(uint8_t *data, uint32_t input, bool irq)
{
	if (irq) memcpy(data, kBaldurGuestIrq, sizeof(kBaldurGuestIrq));
	else memcpy(data, kBaldurGuestTask, sizeof(kBaldurGuestTask));
	// Either current EL SPx IRQ (0x280) or lower-EL AArch64 sync (0x400).
	// All other exceptions take the fixed shutdown path and fail verification.
	for (uint32_t i = 0; i < 16; ++i) {
		const uint32_t pc = kGuestVector + 128 * i;
		const uint32_t target = i == (irq ? 5U : 8U) ? 4 : 8;
		const uint32_t insn = 0x14000000U | (((target - pc) >> 2) & 0x03ffffffU);
		memcpy(data + pc, &insn, sizeof(insn));
	}
	if (irq) return;
	for (uint32_t i = 0; i < kGuestWords; ++i) {
		uint32_t v = input + i * 3U;
		memcpy(data + kGuestInput + 4 * i, &v, sizeof(v));
	}
}

/* RM assigns a 2 MiB memory parcel to this single-vCPU guest. The
 * original ABI keeps the MMU off. With BALDUR_VM_PAGED the monitor
 * enables translation and caches before entering the trusted task.
 * A virtual timer normally ends a non-returning task after 100 ms. */
static constexpr uint32_t kAppInput = 0x8000;
static constexpr uint32_t kAppOutput = 0xc000;
static constexpr uint32_t kAppText = 0x10000;
static constexpr uint32_t kAppMonitor[] = {
	// boot
	0x14000004U, // b entry
	0x1400006dU, // b on_sync
	0x14000062U, // b on_timeout
	0x14000096U, // b poweroff
	// entry
	0x10ffff89U, // adr x9,boot
	0xd5034fdfU, // msr daifset,#15
	0xd50041bfU, // msr spsel,#1
	0x91200130U, // add x16,x9,#2048
	0xd518c010U, // msr vbar_el1,x16
	0xd5033fdfU, // isb
	0x91401129U, // add x9,x9,#4,lsl #12
	0xd538424aU, // mrs x10,CurrentEL
	0xb900052aU, // str w10,[x9,#4]
	0xd53be00aU, // mrs x10,cntfrq_el0
	0xb9000d2aU, // str w10,[x9,#12]
	0x52800021U, // mov w1,#1
	0xd518cca1U, // msr icc_sre_el1,x1
	0xd5033fdfU, // isb
	0x52a10002U, // mov w2,#0x08000000
	0x52a10143U, // mov w3,#0x080a0000
	0x52a10164U, // mov w4,#0x080b0000
	0xb9401465U, // ldr w5,[x3,#20]
	0x121e78a5U, // bic w5,w5,#2
	0xb9001465U, // str w5,[x3,#20]
	0xd5033f9fU, // dsb sy
	0x52a00026U, // mov w6,#0x10000
	// wake
	0xb9401465U, // ldr w5,[x3,#20]
	0x36100085U, // tbz w5,#2,ready
	0x710004c6U, // subs w6,w6,#1
	0x54ffffa1U, // b.ne wake
	0x1400007bU, // b poweroff
	// ready
	0x52a10006U, // mov w6,#0x08000000
	0xb9408085U, // ldr w5,[x4,#128]
	0x2a0600a5U, // orr w5,w5,w6
	0xb9008085U, // str w5,[x4,#128]
	0x52801005U, // mov w5,#0x80
	0x39106c85U, // strb w5,[x4,#0x41b]
	0xb9010086U, // str w6,[x4,#256]
	0xb9400045U, // ldr w5,[x2]
	0x321f00a5U, // orr w5,w5,#2
	0xb9000045U, // str w5,[x2]
	0xd5033f9fU, // dsb sy
	0xb9400045U, // ldr w5,[x2]
	0xb9002925U, // str w5,[x9,#40]
	0xb9410085U, // ldr w5,[x4,#256]
	0xb9002d25U, // str w5,[x9,#44]
	0x52801fe2U, // mov w2,#255
	0xd5184602U, // msr icc_pmr_el1,x2
	0xd518cc9fU, // msr icc_ctlr_el1,xzr
	0xd518cce1U, // msr icc_igrpen1_el1,x1
	0xd5033fdfU, // isb
	0xd140112bU, // sub x11,x9,#4,lsl #12
	0xb9403130U, // ldr w16,[x9,#48]
	0x340002b0U, // cbz w16,flat
	0xd2801fecU, // mov x12,#0xff
	0xd518a20cU, // msr mair_el1,x12
	0x5286a40cU, // mov w12,#0x3520
	0x72b0140cU, // movk w12,#0x80a0,lsl #16
	0xd518204cU, // msr tcr_el1,x12
	0x9140816cU, // add x12,x11,#32,lsl #12
	0xd518200cU, // msr ttbr0_el1,x12
	0xd5033f9fU, // dsb sy
	0xd5033fdfU, // isb
	0xd508871fU, // tlbi vmalle1
	0xd5033b9fU, // dsb ish
	0xd5033fdfU, // isb
	0xd538100cU, // mrs x12,sctlr_el1
	0xb240018cU, // orr x12,x12,#1
	0xb27e018cU, // orr x12,x12,#4
	0xb274018cU, // orr x12,x12,#0x1000
	0xd518100cU, // msr sctlr_el1,x12
	0xd5033fdfU, // isb
	0x91401d7eU, // add x30,x11,#7,lsl #12
	0x14000002U, // b configured
	// flat
	0x1000031eU, // adr x30,finish_el0
	// configured
	0xd538100cU, // mrs x12,sctlr_el1
	0xb900352cU, // str w12,[x9,#52]
	0x9143c16cU, // add x12,x11,#0xf0,lsl #12
	0xd518410cU, // msr sp_el0,x12
	0x9140416cU, // add x12,x11,#16,lsl #12
	0xd518402cU, // msr elr_el1,x12
	0x5280680cU, // mov w12,#0x340
	0xd518400cU, // msr spsr_el1,x12
	0x91402160U, // add x0,x11,#8,lsl #12
	0xb9402121U, // ldr w1,[x9,#32]
	0x91403162U, // add x2,x11,#12,lsl #12
	0x52880003U, // mov w3,#0x4000
	0xd53be04dU, // mrs x13,cntvct_el0
	0xd518d08dU, // msr tpidr_el1,x13
	0xd53be00eU, // mrs x14,cntfrq_el0
	0x5280014fU, // mov w15,#10
	0x9acf09ceU, // udiv x14,x14,x15
	0x8b0d01ceU, // add x14,x14,x13
	0xd51be34eU, // msr cntv_cval_el0,x14
	0x5280002cU, // mov w12,#1
	0xd51be32cU, // msr cntv_ctl_el0,x12
	0xd5033fdfU, // isb
	0xd69f03e0U, // eret
	// finish_el0
	0xd402eda1U, // svc #0x176d
	0x14000000U, // b .
	// on_timeout
	0xd538cc0aU, // mrs x10,icc_iar1_el1
	0xd5033fdfU, // isb
	0xd51be33fU, // msr cntv_ctl_el0,xzr
	0xd5033fdfU, // isb
	0x71006d5fU, // cmp w10,#27
	0x54000601U, // b.ne poweroff
	0xd518cc2aU, // msr icc_eoir1_el1,x10
	0x5280002bU, // mov w11,#1
	0x52800000U, // mov w0,#0
	0x1400000fU, // b report
	// on_sync
	0xd51be33fU, // msr cntv_ctl_el0,xzr
	0xd5033fdfU, // isb
	0xd538520aU, // mrs x10,esr_el1
	0x5280004bU, // mov w11,#2
	0x5282edacU, // mov w12,#0x176d
	0x72aac00cU, // movk w12,#0x5600,lsl #16
	0x6b0c015fU, // cmp w10,w12
	0x540000c1U, // b.ne fault
	0x5280006bU, // mov w11,#3
	0x7140101fU, // cmp w0,#0x4000
	0x54000068U, // b.hi fault
	0x5280000bU, // mov w11,#0
	0x14000002U, // b report
	// fault
	0x52800000U, // mov w0,#0
	// report
	0x10fff089U, // adr x9,boot
	0x91401129U, // add x9,x9,#4,lsl #12
	0xd53be04cU, // mrs x12,cntvct_el0
	0xd538d08dU, // mrs x13,tpidr_el1
	0xcb0d018cU, // sub x12,x12,x13
	0xd538400dU, // mrs x13,spsr_el1
	0x120011adU, // and w13,w13,#31
	0xb9000920U, // str w0,[x9,#8]
	0xb900112bU, // str w11,[x9,#16]
	0xb900152cU, // str w12,[x9,#20]
	0xb900192aU, // str w10,[x9,#24]
	0xb9001d2dU, // str w13,[x9,#28]
	0xb940012eU, // ldr w14,[x9]
	0x2a2e03eeU, // mvn w14,w14
	0xb900252eU, // str w14,[x9,#36]
	0xb940312eU, // ldr w14,[x9,#48]
	0x3400016eU, // cbz w14,clean_box
	0x9140b12bU, // add x11,x9,#44,lsl #12
	0x9140116cU, // add x12,x11,#4,lsl #12
	0xd53b002dU, // mrs x13,ctr_el0
	0xd3504dadU, // ubfx x13,x13,#16,#4
	0x5280008eU, // mov w14,#4
	0x9acd21ceU, // lsl x14,x14,x13
	// clean_output
	0xd50b7e2bU, // dc civac,x11
	0x8b0e016bU, // add x11,x11,x14
	0xeb0c017fU, // cmp x11,x12
	0x54ffffa3U, // b.lo clean_output
	// clean_box
	0xd50b7e29U, // dc civac,x9
	0xd5033f9fU, // dsb sy
	// poweroff
	0x52800100U, // mov w0,#8
	0x72b08000U, // movk w0,#0x8400,lsl #16
	0xd4000002U, // hvc #0
	0xd503207fU, // wfi
	0x17ffffffU, // b .-4
};
static_assert(sizeof(kAppMonitor) <= kGuestVector &&
              kAppInput + BALDUR_VM_IO <= kAppOutput &&
              kAppOutput + BALDUR_VM_IO <= kAppText &&
              kAppText + BALDUR_VM_IMAGE < 0xf0000 &&
              0xf0000 < kBaldurGuestDtb, "flat guest and stack layout");

struct BaldurVmJob {
	BaldurVmRequest in;
	BaldurVmReply out;
	uint32_t sctlr;
	const uint8_t *linuxImage; // kernel-owned until RM is idle
	uint32_t bootArg, consoleBytes;
};

/* Linux boot protocol, arm64 4 KiB, zero text offset, relocatable physical
 * placement at +2 MiB. Image includes its own initramfs. */
static inline bool baldur_linux_valid(const BaldurVmJob &job)
{
	const auto &in = job.in;
	if (!job.linuxImage || in.version != BALDUR_VM_ABI ||
	    in.inputBytes > BALDUR_LINUX_INPUT || in.imageBytes < 64 ||
	    in.imageBytes > BALDUR_LINUX_IMAGE || (in.flags & ~(BALDUR_VM_POLL | BALDUR_VM_NO_FLOOR | BALDUR_LINUX_SMP)))
		return false;
	uint64_t header[3];
	memcpy(header, job.linuxImage + 8, sizeof(header));
	return !memcmp(job.linuxImage + 56, "ARM\x64", 4) && !header[0] &&
	       header[1] >= in.imageBytes && header[1] <= kLinuxRam - kLinuxEntry &&
	       header[2] == 0xa;
}

/* RM enters at the RAM base. Preserve its x0 and the actual EL in the
 * reserved page, then enter Linux with the configured in-place FDT. */
static constexpr uint32_t kLinuxBoot[] = {
	0xd5034fdf, // msr daifset,#0xf
	0xd2b00004, // mov x4,#0x80000000
	0x91401085, // add x5,x4,#0x4000
	0xd5384246, // mrs x6,CurrentEL
	0xb90004a6, // str w6,[x5,#4]
	0xf90008a0, // str x0,[x5,#16]
	0xd53be006, // mrs x6,cntfrq_el0
	0xb9000ca6, // str w6,[x5,#12]
	0xd5381006, // mrs x6,sctlr_el1
	0xb90018a6, // str w6,[x5,#24]
	0x91440080, // add x0,x4,#0x100000
	0xb9400006, // ldr w6,[x0]
	0xb90008a6, // str w6,[x5,#8]
	0xaa1f03e1, // mov x1,xzr
	0xaa1f03e2, // mov x2,xzr
	0xaa1f03e3, // mov x3,xzr
	0x91480084, // add x4,x4,#0x200000
	0xd5033f9f, // dsb sy
	0xd5033fdf, // isb
	0xd61f0080, // br x4
};
static_assert(kBaldurGuestBase == 0x80000000 && kBaldurGuestMailbox == 0x4000 &&
              kBaldurGuestDtb == 0x100000 && kLinuxEntry == 0x200000 &&
              kLinuxConsole == 0x20000 && kLinuxConsoleBytes == 65536 &&
              kLinuxConsole + kLinuxConsoleBytes <= kBaldurGuestDtb &&
              kBaldurGuestDtb + kBaldurGuestDtBytes <= kLinuxEntry, "Linux guest layout");

/* Linux persistent_ram_buffer with ECC off. Only read after RECLAIM.
 * Preserve the newest bytes even when the console has wrapped. */
static inline bool baldur_linux_result(BaldurVmJob &job, const uint32_t *box,
                                       const uint8_t *console, uint32_t exitType)
{
	job.bootArg = box[4];
	job.sctlr = box[6];
	auto &out = job.out;
	out.version = BALDUR_VM_ABI;
	out.currentEL = box[1];
	out.hz = box[3];
	out.origin = 4;
	out.detail = exitType;
	uint32_t h[3];
	memcpy(h, console, sizeof(h));
	const uint32_t cap = kLinuxConsoleBytes - sizeof(h);
	const uint32_t start = h[1], len = h[2];
	job.consoleBytes = len;
	if (box[2] != 0xedfe0dd0u || !box[3] || h[0] != 0x43474244 ||
	    !len || len > cap || start >= cap || (len < cap && start != len)) return false;
	const uint32_t n = len < BALDUR_VM_IO ? len : BALDUR_VM_IO;
	const uint32_t pos = (cap + start - n) % cap;
	const uint32_t first = n < cap - pos ? n : cap - pos;
	memcpy(out.output, console + sizeof(h) + pos, first);
	memcpy(out.output + first, console + sizeof(h), n - first);
	out.outputBytes = n;
	return true;
}

static inline bool baldur_vm_valid(const BaldurVmRequest &in)
{
	const uint32_t known = BALDUR_VM_PAGED | BALDUR_VM_POLL | BALDUR_VM_SEGMENTS |
	                       BALDUR_VM_NO_FLOOR | BALDUR_VM_RTOS;
	const bool os = (in.flags & BALDUR_VM_RTOS) != 0;
	const bool tagged = in.imageBytes >= 8 && !memcmp(in.image, BALDUR_VM_RTOS_TAG, 8);
	if (os != tagged) return false;
	if (os) {
		if (!(in.flags & BALDUR_VM_SEGMENTS) || (in.flags & BALDUR_VM_PAGED) ||
		    in.imageBytes < 12) return false;
	} else if ((in.flags & BALDUR_VM_SEGMENTS) && !(in.flags & BALDUR_VM_PAGED)) return false;
	return in.version == BALDUR_VM_ABI && !(in.flags & ~known) &&
	       in.imageBytes >= 4U &&
	       in.imageBytes <= BALDUR_VM_IMAGE && in.inputBytes <= BALDUR_VM_IO;
}

/* 32-bit guest VA, 4 KiB translation granule, three levels. The
 * host VM16K mapping and the Gunyah stage 2 parcel stay unchanged.
 * The host zeroes all 2 MiB before each run. All unlisted pages,
 * including the translation tables and the stack guard, stay invalid. */
static constexpr uint32_t kAppTables = 0x20000;
static constexpr uint32_t kAppClean = 0x30000;
static_assert(kAppText + BALDUR_VM_IMAGE <= kAppTables &&
              kAppTables + 0x3000 <= kAppClean &&
              kAppClean + BALDUR_VM_IO <= 0xe0000, "guest table layout");

static_assert(kBaldurGuestBase + kAppText == BALDUR_VM_ENTRY &&
              kAppText + BALDUR_VM_RX_BYTES + BALDUR_VM_RW_BYTES == kAppTables &&
              BALDUR_VM_RX_BYTES < BALDUR_VM_IMAGE, "segmented guest layout");

static inline void baldur_vm_pages(uint8_t *data, bool segments)
{
	constexpr uint64_t pxn = 1ULL << 53, uxn = 1ULL << 54;
	constexpr uint64_t kernelData = pxn | uxn, userData = kernelData | 0x40;
	constexpr uint64_t userText = pxn | 0xc0, kernelText = uxn | 0x80;
	auto desc = [&](uint32_t off, uint64_t value) { memcpy(data + off, &value, 8); };
	desc(kAppTables + 8 * (kBaldurGuestBase >> 30), kBaldurGuestBase + kAppTables + 0x1003);
	desc(kAppTables + 0x1000, kBaldurGuestBase + kAppTables + 0x2003);
	auto map = [&](uint32_t va, uint32_t offset, uint32_t size, uint64_t access) {
		for (uint32_t j = 0; j < size; j += 4096) {
			const uint32_t slot = (va + j) >> 12;
			desc(kAppTables + 0x2000 + 8 * slot,
			     (kBaldurGuestBase + offset + j) | 0x703ULL | access);
		}
	};
	map(0, 0, 4096, kernelText);
	map(kBaldurGuestMailbox, kBaldurGuestMailbox, 4096, kernelData);
	// Separate EL0 return stub. No user execution of the EL1 vectors.
	const uint32_t stub[] = {0xd402eda1U, 0x14000000U}; // svc #0x176d; b .
	memcpy(data + 0x7000, stub, sizeof(stub));
	map(0x7000, 0x7000, 4096, userText);
	map(kAppInput, kAppInput, BALDUR_VM_IO, userData | 0x80);
	map(kAppOutput, kAppOutput, BALDUR_VM_IO, userData);
	if (segments) {
		// The userspace loader prepares a flat image. Only this fixed
		// boundary is accepted, never guest-supplied page descriptors.
		const uint32_t writable = kAppText + BALDUR_VM_RX_BYTES;
		map(kAppText, kAppText, BALDUR_VM_RX_BYTES, userText);
		map(writable, writable, BALDUR_VM_RW_BYTES, userData);
	} else {
		map(kAppText, kAppText, BALDUR_VM_IMAGE, userText);
	}
	// Kernel-only alias for the final clean to PoC, independent of PAN.
	map(kAppClean, kAppOutput, BALDUR_VM_IO, kernelData);
	map(0xe0000, 0xe0000, 0x10000, userData);
}

static inline void baldur_vm_prepare(uint8_t *data, const BaldurVmRequest &in)
{
	memcpy(data + kAppText, in.image, in.imageBytes);
	memcpy(data + kAppInput, in.input, in.inputBytes);
	memcpy(data + kBaldurGuestMailbox + 32, &in.inputBytes, sizeof(in.inputBytes));
	if (in.flags & BALDUR_VM_RTOS) {
		// RM starts at the parcel base. Branch directly to the guest OS
		// without installing the EL0 monitor, vectors or stage-1 tables.
		const uint32_t branch = 0x14000000U | (kAppText >> 2);
		memcpy(data, &branch, sizeof(branch));
		return;
	}
	memcpy(data, kAppMonitor, sizeof(kAppMonitor));
	for (uint32_t i = 0; i < 16; ++i) {
		const uint32_t pc = kGuestVector + 128 * i;
		const uint32_t target = i == 8 ? 4 : (i == 9 ? 8 : 12);
		const uint32_t insn = 0x14000000U | (((target - pc) >> 2) & 0x03ffffffU);
		memcpy(data + pc, &insn, sizeof(insn));
	}
	const uint32_t paged = in.flags & BALDUR_VM_PAGED;
	memcpy(data + kBaldurGuestMailbox + 48, &paged, sizeof(paged));
	if (paged) baldur_vm_pages(data, (in.flags & BALDUR_VM_SEGMENTS) != 0);
}

static inline bool baldur_vm_result(BaldurVmJob &job, const uint32_t *box, uint32_t input)
{
	const uint32_t n = box[2], reason = box[4], detail = box[6];
	job.sctlr = box[13];
	if (box[12] != (job.in.flags & BALDUR_VM_PAGED) ||
	    ((job.in.flags & BALDUR_VM_PAGED) && (job.sctlr & 0x1005U) != 0x1005U)) return false;
	if (box[0] != input || box[1] != 4 || !box[3] || box[8] != job.in.inputBytes ||
	    box[9] != ~input || n > BALDUR_VM_IO || (reason && n)) return false;
	const bool gic = (box[10] & 2U) && (box[11] & (1U << 27));
	if (job.in.flags & BALDUR_VM_RTOS) {
		// Failures before the scheduler starts can originate at EL1h,
		// before the virtual GIC has been configured.
		if (reason == BALDUR_VM_EXCEPTION) {
			if ((box[7] != 4 && box[7] != 5) || !detail) return false;
		} else {
			const uint32_t irqs = detail >> 16, wakes = (detail >> 8) & 255U, blocks = detail & 255U;
			if (reason != BALDUR_VM_RETURNED || box[7] != 4 || !gic ||
			    !box[5] || !blocks || irqs < wakes || wakes < blocks) return false;
		}
	} else if (box[7] || !gic) return false;
	else switch (reason) {
	case BALDUR_VM_RETURNED:
	case BALDUR_VM_OVERFLOW:
		if (detail != 0x5600176dU) return false;
		break;
	case BALDUR_VM_TIMER:
		if (detail != 27 || box[5] < box[3] / 10U) return false;
		break;
	case BALDUR_VM_EXCEPTION:
		if (detail == 0x5600176dU) return false;
		break;
	default: return false;
	}
	auto &out = job.out;
	out.version = BALDUR_VM_ABI;
	out.reason = reason;
	out.outputBytes = n;
	out.detail = detail;
	out.hz = box[3];
	out.ticks = box[5];
	out.currentEL = box[1];
	out.origin = box[7];
	return true;
}

struct BaldurGuestResult {
	uint32_t hz, ctl, ticks, svc1, origin1, svc2, origin2, matches;
	bool check(const uint8_t *data, const uint32_t *box, uint32_t input)
	{
		hz = box[3]; ctl = box[4]; ticks = box[5];
		svc1 = box[6]; origin1 = box[7]; svc2 = box[8]; origin2 = box[9];
		matches = 0;
		uint32_t expected = 0;
		for (uint32_t i = 0; i < kGuestWords; ++i) {
			uint32_t v;
			memcpy(&v, data + kGuestOutput + 4 * i, sizeof(v));
			const uint32_t word = (input + i * 3U) * 7U + 42U;
			expected += word;
			if (v == word) ++matches;
		}
		// EL1 adds 1 before ERET. The resumed EL0 context adds 100.
		return matches == kGuestWords && box[2] == expected + 101U &&
		       hz && (ctl & 7U) == 7U && ticks >= 4096 &&
		       svc1 == 0x56001760 && svc2 == 0x56001761 && !origin1 && !origin2;
	}
};

#endif
