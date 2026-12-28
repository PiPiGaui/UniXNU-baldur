/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_GUNYAH_GUEST_H
#define BALDUR_GUNYAH_GUEST_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* Self-contained single-vCPU diagnostic guest. RM receives the DT at
 * offset 1 MiB with room for its overlay. No file or userspace payload. */
static constexpr size_t kBaldurGuestBytes = 0x200000;
static constexpr size_t kBaldurGuestDtb = 0x100000;
static constexpr uint32_t kBaldurGuestBase = 0x80000000U;
static constexpr size_t kBaldurGuestDtBytes = 0x10000;

static inline bool
baldur_guest_fdt(uint8_t *dt, size_t bytes)
{
	if (!dt || bytes < kBaldurGuestDtBytes) return false;
	const uint32_t names = 0x1000;
	const uint32_t start = 56; // header + empty reserve map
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
	node("");
	cell("#address-cells", 2); cell("#size-cells", 2);
	string("compatible", "linux,dummy-virt"); cell("interrupt-parent", 1);
	node("chosen"); close();
	node("cpus");
	cell("#address-cells", 1); cell("#size-cells", 0);
	node("cpu@0");
	string("device_type", "cpu"); string("compatible", "arm,arm-v8");
	string("enable-method", "psci"); cell("reg", 0);
	close(); close();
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
	word(0); word(0x080a0000); word(0); word(0x20000);
	close();
	node("gunyah-vm-config");
	string("image-name", "baldur-test"); string("os-type", "linux");
	node("memory"); cell("#address-cells", 2); cell("#size-cells", 2);
	pair("base-address", kBaldurGuestBase); pair("size-max", kBaldurGuestBytes);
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
 * is issued by the guest, using its virtual HVC conduit. Only this fixed
 * payload can be selected. Never execute anything in the host mapping. */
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
