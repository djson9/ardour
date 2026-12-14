/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _ardour_silence_cycle_h_
#define _ardour_silence_cycle_h_

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ARDOUR {
namespace SilenceCycle {

/* Find a stable peak in two adjacent cycles of an effect's silence
 * response. Ignore audible output, all-zero buffers, ambiguous peaks
 * and signals whose period has not settled. No reference audio is used.
 * Return a zero-based position, or -1 to try a later silent block. */
inline int
peak (float const* left, float const* right, uint32_t frames)
{
	if (frames != 1024 || !left || !right) {
		return -1;
	}

	int index = -1;
	float high = 0.f;
	float next = 0.f;
	float spread = 0.f;
	for (uint32_t i = 0; i < 512; ++i) {
		float magnitude = 0.f;
		for (int channel = 0; channel < 2; ++channel) {
			float const* data = channel ? right : left;
			float a = data[i];
			float b = data[i + 512];
			if (!(std::abs (a) < 1e-12f && std::abs (b) < 1e-12f)) {
				return -1;
			}
			spread = std::max (spread, std::abs (a - b));
			magnitude = std::max (magnitude, std::abs (b));
		}
		if (magnitude > high) {
			next = high;
			high = magnitude;
			index = static_cast<int> (i);
		} else {
			next = std::max (next, magnitude);
		}
	}

	return high > 1e-20f && high - next >= high * .005f && spread <= high * .0025f ? index : -1;
}

inline uint32_t
advance (uint32_t observed, uint32_t requested)
{
	return (observed + 512 - requested) % 512;
}
} // namespace SilenceCycle
} // namespace ARDOUR
#endif
