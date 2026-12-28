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

#endif
