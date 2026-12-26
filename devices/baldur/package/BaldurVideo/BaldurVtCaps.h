// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Shared freestanding VideoToolbox paravirtualization `dcap` / `,dca` capability
// dictionary builder (protocol version 6) for SM8850P Iris VPU 4.0.
// Included by VtHost.cpp (kernel) and check-baldur-r159.py (host ASan/UBSan).
#ifndef BALDUR_VT_CAPS_H
#define BALDUR_VT_CAPS_H

#include <stdint.h>
#include "VtWire.h"

namespace baldur_vt_caps {

struct IrisCapabilityProfile {
	int32_t     profile;
	const char *key;
	int32_t     decodeLevel;
	int32_t     playbackLevel;
};

static inline int irisCapabilityProfile(
	vtwire::Plist &p,
	const IrisCapabilityProfile &profile,
	bool av1,
	bool tenBit)
{
	int keys[5];
	int values[5];
	uint32_t count = 0;

	keys[count] = p.string("VTIsHardwareAccelerated");
	values[count++] = p.boolean(true);

	keys[count] = p.string("VTMaxDecodeLevel");
	values[count++] = p.integer(profile.decodeLevel);

	keys[count] = p.string("VTMaxPlaybackLevel");
	values[count++] = p.integer(profile.playbackLevel);

	if (av1) {
		const int chroma[] = { p.string("110") };
		const int depths[] = {
			p.string("08"),
			p.string("10")
		};

		keys[count] = p.string("VTChromaSubsampling");
		values[count++] = p.array(chroma, 1);

		keys[count] = p.string("VTColorDepth");
		values[count++] = p.array(depths, tenBit ? 2U : 1U);
	}

	return p.dict(keys, values, count);
}

static inline int irisCapabilityDictionary(
	vtwire::Plist &p,
	uint32_t codec,
	bool vp9Profile2,
	bool av1TenBit)
{
	/* SM8850P Iris VPU 4.0: HEVC Main/Main10 up to Level 5.1 (153 = 4K60),
	 * VP9 Profile 0/2 up to Level 5.1 (51 = 4K60), AV1 Main up to Level 5.1 (13 = 4K60). */
	static const IrisCapabilityProfile hevc[] = {
		{ 1, "1", 153, 153 },
		{ 2, "2", 153, 153 },
	};

	static const IrisCapabilityProfile vp9[] = {
		{ 0, "0", 51, 51 },
		{ 2, "2", 51, 51 },
	};

	static const IrisCapabilityProfile av1[] = {
		{ 0, "0", 13, 13 },
	};

	const IrisCapabilityProfile *profiles = nullptr;
	uint32_t count = 0;

	switch (codec) {
	case vtwire::cc("hvc1"):
	case vtwire::cc("hev1"):
		profiles = hevc;
		count = 2;
		break;

	case vtwire::cc("vp09"):
		profiles = vp9;
		count = vp9Profile2 ? 2U : 1U;
		break;

	case vtwire::cc("av01"):
		profiles = av1;
		count = 1;
		break;

	default:
		return -1;
	}

	int ids[2];
	int profileKeys[2];
	int profileValues[2];

	for (uint32_t i = 0; i < count; ++i) {
		ids[i] = p.integer(profiles[i].profile);
		profileKeys[i] = p.string(profiles[i].key);
		profileValues[i] = irisCapabilityProfile(
			p, profiles[i], codec == vtwire::cc("av01"), av1TenBit);
	}

	const int profileArray = p.array(ids, count);
	const int perProfile = p.dict(profileKeys, profileValues, count);

	const int keys[] = {
		p.string("VTSupportedProfiles"),
		p.string("VTPerProfileSupport")
	};
	const int values[] = {
		profileArray,
		perProfile
	};

	return p.dict(keys, values, 2);
}

} // namespace baldur_vt_caps

#endif // BALDUR_VT_CAPS_H
