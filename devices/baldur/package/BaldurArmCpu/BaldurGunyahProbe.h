/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_GUNYAH_PROBE_H
#define BALDUR_GUNYAH_PROBE_H

#include "BaldurGunyah.h"
#include "BaldurGunyahGuest.h"

/* The host binds allocation and the three documented Gunyah operations.
 * No raw mapping, hypercall or VMID is accepted from a caller. */
struct BaldurGuestRam {
	void *owner;
	uint8_t *data;
	uint64_t pa;
};
/* The pool holds at most one whole, already reclaimed guest. The RM
 * lock serializes this with execution and explicit release. No VMID,
 * parcel, CPU state or content is reused when starting another guest. */
struct BaldurLinuxPool {
	bool enabled, full;
	BaldurGuestRam slots[kLinuxPieces];

	void set(bool on, void (*drop)(BaldurGuestRam *))
	{
		enabled = on;
		if (enabled || !full) return;
		for (auto &r : slots) { drop(&r); r = {}; }
		full = false;
	}
};

// Per proxy, including the secondary while it owns its vCPU. Gunyah
// VCPU_RUN state 8 supplies an absolute system counter deadline in x4.
// Keep a one-poll upper bound even with the proxy wake IRQ installed.
struct BaldurVcpuTiming {
	uint32_t timed, expired, shortened, waitIrq, blocked;
	uint32_t virq, route, irqs, wakes, races, timeouts;
	uint32_t *signal;
	bool secondary;

	bool waitInRun(uint32_t state) const
	{
		return state == 8 || (signal && (state == 1 || (secondary && state == 2)));
	}

	uint32_t delayNs(uint64_t deadline, uint64_t now, uint64_t hz)
	{
		++timed;
		const uint32_t pollNs = 1000000U;
		if (!hz || hz > UINT32_MAX) return pollNs;
		if (deadline <= now) { ++expired; return 0; }
		const uint64_t delta = deadline - now;
		if (delta >= (hz + 999U) / 1000U) return pollNs;
		// The bound above also keeps the product within 64 bits.
		const uint32_t ns = static_cast<uint32_t>((delta * 1000000000ULL + hz - 1) / hz);
		if (ns < pollNs) ++shortened;
		return ns;
	}
};

// CPU1 is initially powered off. It may transition through PSCI CPU_ON
// and CPU_OFF more than once. Only CPU0 and RM decide when the VM exits.
// The worker touches no RM queue, memory parcel or user buffer.
struct BaldurRmSecondary {
	uint64_t cap;
	uint32_t runs, active, state, stop, done;
	BaldurVcpuTiming timing;
	int rc, error;

	void execute(int (*run)(uint64_t, uint32_t *, BaldurVcpuTiming *), void (*pause)(bool))
	{
		while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
			++runs;
			rc = run(cap, &state, &timing);
			if (rc) { error = EIO; break; }
			if (state == 0x100) break;
			if (state != 0 && state != 1 && state != 2 && state != 3 && state != 8) {
				error = EIO;
				break;
			}
			if (state != 2) ++active;
			if (state && !timing.waitInRun(state)) pause(false);
		}
		// Last access. The owner joins us before any stop/reset/reclaim.
		__atomic_store_n(&done, 1U, __ATOMIC_RELEASE);
	}
};

struct BaldurRmOps {
	int (*transfer)(bool, uint64_t, void *, size_t, size_t *, bool);
	int (*run)(uint64_t, uint32_t *, BaldurVcpuTiming *);
	int (*allocate)(BaldurGuestRam *, size_t);
	void (*free)(BaldurGuestRam *);
	void (*sync)(const void *, size_t);
	void (*pause)(bool receive);
	uint64_t (*nowUs)();
	BaldurLinuxPool *pool;
	int (*startSecondary)(BaldurRmSecondary *);
	void (*wakeRoutes)(BaldurVcpuTiming &, BaldurVcpuTiming *, bool);
};

/* One transaction at a time under gBaldurRmLock. Keep ownership and the
 * request sequence across a timeout. A retry receives the missing reply
 * instead of reissuing the request or allocating a second VM. */
struct BaldurRmProbe {
	enum Phase {
		Idle, Query, Allocate, Share, Configure, Init, Resources, Start,
		Run, WaitExit, Stop, WaitStop, Reset, WaitReset, Reclaim, Release
	};
	Phase phase;
	int mode;
	uint16_t seq, self, guest;
	BaldurGuestRam ram;
	BaldurGuestRam extra[kLinuxPieces - 1];
	uint32_t handle, input;
	uint64_t vcpu;
	BaldurRmSecondary peer;
	BaldurVcpuTiming timing;
	bool smp;
	bool shared, running, resetNeeded, exited, resetDone, resetFailed;
	int firstError;
	const char *failedStep;
	uint32_t firstRmError;
	uint32_t sharedBytes, reclaimed, released, resourceCount, started;
	uint32_t runs, runState, exitType, vmStatus, el, value, verified;
	BaldurGuestResult task;
	BaldurGuestInterrupt irq;
	BaldurVmJob *app;
	int runRc, tx, rx;
	uint32_t error, size, other, polls, notifications;
	BaldurRmHeader pending;
	uint32_t used, more, fragments, sent;
	bool reused;
	uint32_t phaseUs[Release + 1], prepareUs;
	/* Only GET_HYP_RESOURCES spans multiple queue messages. */
	uint8_t payload[4096];

	void notice(const BaldurRmHeader &h, const uint8_t *buf, size_t n)
	{
		uint16_t id = 0;
		if (n < 8 || !guest) return;
		memcpy(&id, buf, 2);
		if (id != guest) return;
		if (h.msg == kBaldurRmExited) {
			uint16_t reason;
			memcpy(&reason, buf + 2, 2);
			exitType = reason;
			exited = true;
		} else if (h.msg == kBaldurRmStatus) {
			vmStatus = buf[4];
			if (vmStatus == 9) exited = true;
			if (vmStatus == 11) resetDone = true;
			if (vmStatus == 12) resetFailed = true;
		}
		++notifications;
	}

	int receive(const BaldurRmOps &ops, const BaldurRmInfo &rm)
	{
		alignas(16) uint8_t bytes[240];
		for (unsigned i = 0; i < 500; ++i) {
			if (!pending.msg && (phase == WaitReset ? resetDone || resetFailed : exited))
				return 0;
			size_t n = 0;
			rx = ops.transfer(false, rm.rx, bytes, sizeof(bytes), &n, false);
			++polls;
			if (rx == 60) { ops.pause(true); continue; } // MSGQUEUE_EMPTY
			if (rx || n > sizeof(bytes)) return EIO;
			BaldurRmHeader h;
			if (n < sizeof(h)) { ++other; continue; }
			memcpy(&h, bytes, sizeof(h));
			if (h.api != 0x21) { ++other; continue; }
			if (h.type == 3) {
				notice(h, bytes + 8, n - 8);
				continue;
			}
			if (!pending.msg || h.seq != pending.seq || h.msg != pending.msg) {
				++other;
				continue;
			}
			if (!more) {
				if ((h.type & 3) != 2 || n < 12) { ++other; continue; }
				fragments = h.type >> 2;
				if (fragments && h.msg != kBaldurRmResources) return EIO;
				BaldurRmReply r = {};
				memcpy(&r, bytes, n < sizeof(r) ? n : sizeof(r));
				r.header.type = 2;
				if (!baldur_rm_match(&r, n, pending)) return EIO;
				error = r.error;
				more = fragments;
				used = static_cast<uint32_t>(n - 12);
				memcpy(payload, bytes + 12, used);
			} else {
				if (h.type != fragments << 2 || n - 8 > sizeof(payload) - used)
					return EIO;
				memcpy(payload + used, bytes + 8, n - 8);
				used += static_cast<uint32_t>(n - 8);
				--more;
			}
			if (more) continue;
			size = used + 12;
			pending = {};
			return error ? EIO : 0;
		}
		return ETIMEDOUT;
	}

	int call(const BaldurRmOps &ops, const BaldurRmInfo &rm, uint32_t msg,
	         const void *data, size_t len)
	{
		if (pending.msg && pending.msg != msg) return EBUSY;
		constexpr size_t content = 240 - sizeof(BaldurRmHeader);
		const size_t continued = len ? (len - 1) / content : 0;
		if (continued >= rm.tx_depth || continued > 62 ||
		    (continued ? rm.tx_size != 240 : len + 8 > rm.tx_size)) return EINVAL;
		if (!pending.msg) {
			sent = used = more = error = size = 0;
			++seq;
		}
		// RM RPC v1 uses the same sequence and continuation count on
		// every packet. Resume at the first unsent byte after backpressure.
		while (!pending.msg || sent < len) {
			alignas(16) uint8_t request[240];
			BaldurRmHeader h = {0x21, static_cast<uint8_t>((continued << 2) | (sent ? 0 : 1)), seq, msg};
			const size_t n = len - sent > content ? content : len - sent;
			memcpy(request, &h, 8);
			if (n) memcpy(request + 8, static_cast<const uint8_t *>(data) + sent, n);
			size_t ignored = 0;
			tx = ops.transfer(true, rm.tx, request, n + 8, &ignored, sent + n == len);
			if (tx) return EIO;
			if (!pending.msg) pending = h;
			sent += static_cast<uint32_t>(n);
		}
		return receive(ops, rm);
	}

	uint32_t word() const
	{
		uint32_t v = 0;
		if (used >= sizeof(v)) memcpy(&v, payload, sizeof(v));
		return v;
	}

	bool findVcpu(const BaldurRmInfo &rm)
	{
		// 4-byte count, packed 44-byte entries, cap_id at +12.
		resourceCount = word();
		if (used < 4 || resourceCount > (used - 4) / 44) return false;
		unsigned matches = 0;
		for (uint32_t i = 0; i < resourceCount; ++i) {
			const uint8_t *p = payload + 4 + 44 * i;
			uint32_t label;
			memcpy(&label, p + 8, 4);
			if (p[0] != 4) continue;
			if (label > (smp ? 1U : 0U) || (matches & (1U << label))) return false;
			uint64_t id;
			memcpy(&id, p + 12, 8);
			if (id == UINT64_MAX) return false;
			// The resource carries the absolute wake INTID at offset 24.
			// A missing or unusable IRQ leaves the polling path intact.
			uint32_t irq;
			memcpy(&irq, p + 24, 4);
			if (irq >= 32 && irq <= 1019 && irq != rm.rx_irq && irq != rm.tx_irq)
				(label ? peer.timing : timing).virq = irq;
			if (label) peer.cap = id;
			else vcpu = id;
			matches |= 1U << label;
		}
		if (smp && timing.virq == peer.timing.virq) timing.virq = peer.timing.virq = 0;
		peer.timing.secondary = true;
		return smp ? (matches == 3 && vcpu != peer.cap) : matches == 1;
	}

	uint32_t ramSize() const
	{
		return mode == 3 ? 0x4000 : (mode == 9 ? kLinuxRam : kBaldurGuestBytes);
	}

	BaldurGuestRam &piece(size_t i) { return i ? extra[i - 1] : ram; }

	// All regions share a single parcel. The 796-byte payload fits
	// into four queue packets, including the split 64-bit descriptors.
	int shareRam(const BaldurRmOps &ops, const BaldurRmInfo &rm)
	{
		BaldurRmShare request;
		if (!baldur_rm_share(&request, self, guest, ram.pa,
		                     mode == 9 ? kLinuxPiece : ramSize(), mode >= 4)) return EINVAL;
		if (mode != 9) return call(ops, rm, kBaldurRmShare, &request, kBaldurShareBytes);
		constexpr size_t end = offsetof(BaldurRmShare, attributes);
		constexpr size_t len = kBaldurShareBytes + 16 * (kLinuxPieces - 1);
		static_assert(len == 796, "RM SHARE regions");
		uint8_t packet[len] = {};
		request.regionCount = kLinuxPieces;
		memcpy(packet, &request, end);
		for (size_t i = 0; i < kLinuxPieces - 1; ++i) {
			const uint64_t range[2] = {extra[i].pa, kLinuxPiece};
			if (!range[0] || (range[0] & 0x3fff) || range[0] > UINT64_MAX - range[1]) return EINVAL;
			memcpy(packet + end + i * sizeof(range), range, sizeof(range));
		}
		return call(ops, rm, kBaldurRmShare, packet, sizeof(packet));
	}

	int prepareLinux(const BaldurRmOps &ops)
	{
		static_assert(kLinuxRam % kLinuxPiece == 0 && kLinuxEntry % kLinuxPiece == 0 &&
		              kLinuxConsole + kLinuxConsoleBytes <= kLinuxPiece &&
		              kBaldurGuestDtb % kLinuxPiece == 0 && kBaldurGuestDtBytes <= kLinuxPiece,
		              "Linux guest regions");
		BaldurLinuxPool &pool = *ops.pool;
		reused = pool.full;
		if (reused) {
			for (size_t i = 0; i < kLinuxPieces; ++i) {
				piece(i) = pool.slots[i];
				pool.slots[i] = {};
			}
			pool.full = false;
		}
		input = 0x59470000U | seq;
		size_t copied = 0;
		for (size_t i = 0; i < kLinuxPieces; ++i) {
			auto &r = piece(i);
			if (!reused) {
				const int err = ops.allocate(&r, kLinuxPiece);
				if (err) return err;
			}
			const size_t offset = i * kLinuxPiece;
			const size_t left = offset < kLinuxEntry ? 0 : app->in.imageBytes - copied;
			const size_t n = left > kLinuxPiece ? kLinuxPiece : left;
			if (n) memcpy(r.data, app->linuxImage + copied, n);
			memset(r.data + n, 0, kLinuxPiece - n);
			copied += n;
			if (!i) {
				memcpy(r.data, kLinuxBoot, sizeof(kLinuxBoot));
				memcpy(r.data + kBaldurGuestMailbox, &input, sizeof(input));
			}
			if (offset == kBaldurGuestDtb &&
			    !baldur_guest_fdt(r.data, kBaldurGuestDtBytes, &app->in)) return EIO;
			ops.sync(r.data, kLinuxPiece);
		}
		return copied == app->in.imageBytes ? 0 : EINVAL;
	}

	int prepare(const BaldurRmOps &ops)
	{
		if (ram.owner) return 0;
		if (mode == 9) return prepareLinux(ops);
		const size_t bytes = ramSize();
		int err = ops.allocate(&ram, bytes);
		if (err) return err;
		memset(ram.data, 0, bytes);
		input = 0x59470000U | seq;
		if (mode == 3) {
			memcpy(ram.data, &input, sizeof(input));
		} else {
			if (!baldur_guest_fdt(ram.data + kBaldurGuestDtb, kBaldurGuestDtBytes)) return EIO;
			if (mode == 8) baldur_vm_prepare(ram.data, app->in);
			else if (mode >= 6) baldur_guest_task(ram.data, input, mode == 7);
			else memcpy(ram.data, kBaldurGuestText, sizeof(kBaldurGuestText));
			memcpy(ram.data + kBaldurGuestMailbox, &input, sizeof(input));
		}
		ops.sync(ram.data, bytes);
		return 0;
	}

	void verify(const BaldurRmOps &ops)
	{
		// Do not touch the parcel between SHARE and acknowledged RECLAIM.
		uint32_t box[14];
		auto p = ram.data + (mode == 3 ? 0 : kBaldurGuestMailbox);
		ops.sync(p, sizeof(box));
		memcpy(box, p, sizeof(box));
		el = box[1];
		value = box[2];
		bool result = value == baldur_guest_expected(input);
		if (mode == 6) {
			ops.sync(ram.data + kGuestOutput, kGuestWords * sizeof(uint32_t));
			result = task.check(ram.data, box, input);
		} else if (mode == 7) result = irq.check(box, input);
		else if (mode == 9) {
			auto console = ram.data + kLinuxConsole;
			ops.sync(console, kLinuxConsoleBytes);
			result = !firstError && baldur_linux_result(*app, box, console, exitType);
		} else if (mode == 8) {
			result = !firstError && baldur_vm_result(*app, box, input);
			if (result && app->out.outputBytes) {
				ops.sync(ram.data + kAppOutput, app->out.outputBytes);
				memcpy(app->out.output, ram.data + kAppOutput, app->out.outputBytes);
			}
		}
		verified = !firstError && box[0] == input && (mode < 5 ?
		           el == 0 && value == 0 : started && runs && exited &&
		           el == 4 && result);
	}

	Phase cleanup() const
	{
		if (running && !exited) return Stop;
		if (resetNeeded) return Reset;
		if (shared) return Reclaim;
		return guest ? Release : Idle;
	}

	int advance(const BaldurRmOps &ops, const BaldurRmInfo &rm, const char **where)
	{
		uint32_t id = guest;
		auto rpc = [&](uint32_t msg) { return call(ops, rm, msg, &id, sizeof(id)); };
		int rc = 0;
		switch (phase) {
		case Query:
			*where = "get-vmid";
			rc = call(ops, rm, kBaldurRmGetVmid, nullptr, 0);
			if (!rc) {
				self = static_cast<uint16_t>(word());
				if (self == 0xffff) return EIO;
				phase = mode == 1 ? Idle : Allocate;
			}
			break;
		case Allocate:
			*where = "allocate";
			id = 0;
			rc = rpc(kBaldurRmAlloc);
			if (!rc) {
				auto allocated = static_cast<uint16_t>(word());
				if (!allocated || allocated == 0xffff || allocated == self) return EIO;
				guest = allocated;
				phase = mode == 2 ? Release : Share;
			}
			break;
		case Share: {
			*where = "ram";
			const uint64_t start = ops.nowUs();
			rc = prepare(ops);
			prepareUs += static_cast<uint32_t>(ops.nowUs() - start);
			if (rc) return rc;
			*where = "share";
			rc = shareRam(ops, rm);
			if (!rc) {
				handle = word();
				shared = true;
				sharedBytes = ramSize();
				phase = mode == 3 ? Reclaim : Configure;
			}
			break;
		}
		case Configure: {
			*where = "configure";
			// Generic shared VM: all RAM in the config parcel upfront.
			// No demand paging, firmware or protected-VM auth service.
			BaldurRmImage image = {guest, 0, handle, 0, 0, kBaldurGuestDtb, kBaldurGuestDtBytes};
			rc = call(ops, rm, kBaldurRmConfigure, &image, sizeof(image));
			if (!rc) phase = Init;
			break;
		}
		case Init:
			*where = "vm-init";
			rc = rpc(kBaldurRmInit);
			if (!tx) resetNeeded = true; // RM requires RESET after INIT_FAILED too
			if (!rc) phase = Resources;
			break;
		case Resources:
			*where = "resources";
			rc = rpc(kBaldurRmResources);
			if (!rc) {
				if (!findVcpu(rm)) return ENODEV;
				phase = mode >= 5 ? Start : Reset;
			}
			break;
		case Start:
			*where = "vm-start";
			rc = rpc(kBaldurRmStart);
			if (!rc) { started = 1; running = true; phase = Run; }
			break;
		case Run: {
			*where = "vcpu";
			const uint64_t begin = mode == 9 ? ops.nowUs() : 0;
			const uint32_t limit = mode == 9 ? 65536U : (mode == 8 ? 1024U : 64U);
			if (smp) {
				rc = ops.startSecondary(&peer);
				if (rc) return rc;
			}
			rc = ETIMEDOUT;
			while (runs < limit) {
				if (mode == 9 && ops.nowUs() - begin >= 5000000U) break;
				if (smp && __atomic_load_n(&peer.done, __ATOMIC_ACQUIRE) && peer.error) {
					rc = peer.error;
					break;
				}
				++runs;
				runRc = ops.run(vcpu, &runState, &timing);
				if (runRc) { rc = EIO; break; }
				if (runState == 0x100 || runState == 2) { rc = 0; break; }
				if (runState != 0 && runState != 1 && runState != 3 && runState != 8) {
					rc = EIO;
					break;
				}
				if (runState && !timing.waitInRun(runState)) ops.pause(false);
			}
			if (smp) {
				__atomic_store_n(&peer.stop, 1U, __ATOMIC_RELEASE);
				while (!__atomic_load_n(&peer.done, __ATOMIC_ACQUIRE)) ops.pause(false);
				if (!rc) rc = peer.error;
			}
			if (!rc) phase = WaitExit;
			return rc;
		}
		case WaitExit:
		case WaitStop:
			*where = "wait-exit";
			rc = receive(ops, rm);
			if (!rc) { running = false; phase = Reset; }
			break;
		case Stop: {
			*where = "vm-stop";
			uint32_t stop[] = {id | (1U << 16), 3U};
			rc = call(ops, rm, kBaldurRmStop, stop, sizeof(stop));
			if (!rc || (!pending.msg && exited)) { phase = WaitStop; return 0; }
			break;
		}
		case Reset:
			*where = "vm-reset";
			rc = rpc(kBaldurRmReset);
			if (!rc) phase = WaitReset;
			break;
		case WaitReset:
			*where = "wait-reset";
			rc = receive(ops, rm);
			if (resetFailed) return EIO;
			if (!rc) { resetNeeded = false; phase = Reclaim; }
			break;
		case Reclaim: {
			*where = "reclaim";
			const uint32_t req[] = {handle, 0};
			rc = call(ops, rm, kBaldurRmReclaim, req, sizeof(req));
			if (!rc) {
				shared = false;
				reclaimed = 1;
				verify(ops);
				phase = Release;
				if (!verified && !firstError) { *where = "mailbox"; return EIO; }
			}
			break;
		}
		case Release:
			*where = "release";
			rc = rpc(kBaldurRmRelease);
			if (!rc) { released = 1; phase = Idle; }
			break;
		default: return EINVAL;
		}
		return rc;
	}

	int execute(const BaldurRmOps &ops, const BaldurRmInfo &rm, int requested,
	            char *buf, size_t cap, BaldurVmJob *job = nullptr)
	{
		if (requested < 1 || requested > 9 || !buf || !cap ||
		    (requested >= 8) != (job != nullptr)) return EINVAL;
		if (requested == 8 && !baldur_vm_valid(job->in)) return EINVAL;
		if (requested == 9 && (!ops.pool || !baldur_linux_valid(*job))) return EINVAL;
		if (requested == 9 && (job->in.flags & BALDUR_LINUX_SMP) && !ops.startSecondary) return ENOTSUP;
		if (phase != Idle && (requested != mode || app != job)) return EBUSY;
		if (phase == Idle) {
			uint16_t saved = seq;
			memset(this, 0, sizeof(*this));
			seq = saved;
			mode = requested;
			app = job;
			smp = mode == 9 && (app->in.flags & BALDUR_LINUX_SMP);
			if (app) {
				memset(&app->out, 0, sizeof(app->out));
				app->sctlr = app->bootArg = app->consoleBytes = 0;
			}
			phase = Query;
		}
		int rc = 0;
		const char *step = "endpoint";
		while (phase != Idle) {
			const auto from = phase;
			const uint64_t start = ops.nowUs();
			// The route is active only while RM owns a running Linux guest.
			// Run joins the secondary on every path, including failures.
			const bool routes = from == Run && mode == 9 && ops.wakeRoutes &&
			                    !(app->in.flags & BALDUR_VM_POLL);
			if (routes) ops.wakeRoutes(timing, smp ? &peer.timing : nullptr, true);
			rc = advance(ops, rm, &step);
			if (routes) ops.wakeRoutes(timing, smp ? &peer.timing : nullptr, false);
			// Charge retries to the original phase, excluding time in
			// userspace between a timeout and the matching retry.
			phaseUs[from] += static_cast<uint32_t>(ops.nowUs() - start);
			if (!rc) continue;
			// Unanswered calls and cleanup errors retain the VM and pages.
			// Retry the same mode to finish this exact operation.
			if (pending.msg || (from >= Stop && phase == from)) break;
			if (!firstError) {
				failedStep = step;
				firstError = rc;
				firstRmError = error;
			}
			phase = cleanup();
		}
		if (phase == Idle) {
			if (ram.owner) {
				const uint64_t start = ops.nowUs();
				const bool save = mode == 9 && ops.pool->enabled && !firstError &&
				                  verified && reclaimed && released;
				for (size_t i = 0; i < (mode == 9 ? kLinuxPieces : 1U); ++i) {
					auto &r = piece(i);
					if (save) ops.pool->slots[i] = r;
					else if (r.owner) ops.free(&r);
					r = {};
				}
				if (save) ops.pool->full = true;
				phaseUs[Release] += static_cast<uint32_t>(ops.nowUs() - start);
			}
			rc = firstError;
			step = failedStep ? failedStep : "ok";
			if (firstError) error = firstRmError;
			vcpu = peer.cap = 0;
			handle = 0;
		}
		int written = snprintf(buf, cap, "mode=%d step=%s rc=%d self=%u guest=%u released=%u held=%u seq=%u pending=%x "
		         "tx_rc=%d rx_rc=%d rm_error=%x bytes=%u other=%u polls=%u shared=%u reclaimed=%u "
		         "pinned=%u resources=%u started=%u runs=%u run_rc=%d state=%x notices=%u status=%u "
		         "exited=%u exit_type=%u reset=%u input=%x current_el=%x output=%x verified=%u",
		         mode, step, rc, self, guest, released, released ? 0U : guest, seq, pending.msg,
		         tx, rx, error, size, other, polls, sharedBytes, reclaimed, ram.owner ? 1U : 0U,
		         resourceCount, started, runs, runRc, runState, notifications, vmStatus,
		         exited ? 1U : 0U, exitType, resetDone ? 1U : 0U, input, el, value, verified);
		if (mode == 6 && written > 0 && static_cast<size_t>(written) < cap)
			snprintf(buf + written, cap - written, " hz=%u ctl=%x ticks=%u svc=%x/%x origin=%x/%x words=%u",
			         task.hz, task.ctl, task.ticks, task.svc1, task.svc2,
			         task.origin1, task.origin2, task.matches);
		if (mode == 7 && written > 0 && static_cast<size_t>(written) < cap)
			snprintf(buf + written, cap - written,
			         " hz=%u ctl=%x ticks=%u iar=%u irqs=%u origin=%x gicd=%x enable=%x",
			         irq.hz, irq.ctl, irq.ticks, irq.iar, irq.count, irq.origin, irq.gicd, irq.enable);
		if (mode == 8 && written > 0 && static_cast<size_t>(written) < cap)
			snprintf(buf + written, cap - written,
			         " hz=%u ticks=%u reason=%u detail=%x origin=%x image_bytes=%u input_bytes=%u output_bytes=%u paged=%u sctlr=%x segments=%u%s",
			         app->out.hz, app->out.ticks, app->out.reason, app->out.detail, app->out.origin,
			         app->in.imageBytes, app->in.inputBytes, app->out.outputBytes,
			         app->in.flags & BALDUR_VM_PAGED, app->sctlr,
			         (app->in.flags & BALDUR_VM_SEGMENTS) ? 1U : 0U,
			         (app->in.flags & BALDUR_VM_RTOS) ? " rtos=1" : "");
		if (mode == 9 && written > 0 && static_cast<size_t>(written) < cap)
			snprintf(buf + written, cap - written,
			         " linux=1 regions=%u hz=%u image_bytes=%u input_bytes=%u output_bytes=%u console_bytes=%u boot_x0=%x sctlr=%x reused=%u pool_bytes=%u vcpus=%u cpu1_runs=%u cpu1_active=%u cpu1_state=%x cpu1_rc=%d joined=%u",
			         kLinuxPieces, app->out.hz, app->in.imageBytes, app->in.inputBytes, app->out.outputBytes,
			         app->consoleBytes, app->bootArg, app->sctlr, reused ? 1U : 0U,
			         ops.pool->full ? kLinuxRam : 0U, smp ? 2U : 1U, peer.runs, peer.active, peer.state, peer.rc, peer.done);
		if (phase == Idle) app = nullptr;
		return rc;
	}
};
#endif
