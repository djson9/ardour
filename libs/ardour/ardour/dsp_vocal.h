// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef ARDOUR_DSP_VOCAL_H
#define ARDOUR_DSP_VOCAL_H

#include <cstdint>
#include <memory>

#include "ardour/libardour_visibility.h"

namespace ARDOUR { namespace DSP {

class DspShm;

/** Stereo-linked, look-ahead transient gain. The caller supplies the detector
 * coefficients at configuration time. The audio stream is delayed 3072 frames.
 */
class LIBARDOUR_API TransientGain {
public:
	TransientGain ();
	~TransientGain ();
	bool load (DspShm&);
	void reset ();
	void process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount);

private:
	struct State;
	std::unique_ptr<State> _state;
};

/** Level-normalized stereo transient expansion at 48 kHz. The 3072-frame
 * delay includes look-ahead, analysis and gain interpolation.
 */
class LIBARDOUR_API AdaptiveTransientGain {
public:
	AdaptiveTransientGain ();
	~AdaptiveTransientGain ();
	bool load (DspShm&);
	void reset ();
	void process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount);

private:
	struct State;
	std::unique_ptr<State> _state;
};

/** Transient expansion conditioned on recent levels and clipping. The gain
 * is shared by the two channels, with 3072 frames of latency at 48 kHz.
 */
class LIBARDOUR_API HistoryTransientGain {
public:
	HistoryTransientGain ();
	~HistoryTransientGain ();
	bool load (DspShm&);
	void reset ();
	void process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount);

private:
	struct State;
	std::unique_ptr<State> _state;
};

/** Stereo-linked expansion with a second, bounded detector refining the
 * gains at 16-frame intervals. Same latency as HistoryTransientGain.
 */
class LIBARDOUR_API SubframeTransientGain {
public:
	SubframeTransientGain ();
	~SubframeTransientGain ();
	bool load (DspShm&);
	void reset ();
	void process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount);

private:
	struct State;
	std::unique_ptr<State> _state;
};

/** Stereo expansion with sample-rate gain refinement. The centered
 * correction fits within the existing 3072-frame detector latency.
 */
class LIBARDOUR_API SampleTransientGain {
public:
	SampleTransientGain ();
	~SampleTransientGain ();
	bool load (DspShm& envelope, DspShm& detail);
	void reset ();
	void process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount);

private:
	struct State;
	std::unique_ptr<State> _state;
};

/** Minimum-phase resonance attenuation using a stereo-linked 160-band
 * detector. Fixed latency of 2048 frames, including look-ahead and overlap.
 */
class LIBARDOUR_API ResonanceReduction {
public:
	ResonanceReduction ();
	~ResonanceReduction ();
	bool load (DspShm&);
	void reset ();
	void process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float depth, float mix);

private:
	struct State;
	std::unique_ptr<State> _state;
};

/** Linked resonance suppression with short and long power envelopes in
 * each frequency band. Uses the same 2048-frame delay as ResonanceReduction.
 */
class LIBARDOUR_API AdaptiveResonanceReduction {
public:
	AdaptiveResonanceReduction ();
	~AdaptiveResonanceReduction ();
	bool load (DspShm&);
	void reset ();
	void process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float depth, float mix);

private:
	struct State;
	std::unique_ptr<State> _state;
};

/** Apply a linked, minimum-phase filter to overlapping input windows.
 * A causal detector updates every 512 frames. Fixed delay of 2048 frames.
 */
class LIBARDOUR_API WindowedResonanceReduction {
public:
	WindowedResonanceReduction ();
	~WindowedResonanceReduction ();
	bool load (DspShm&);
	void reset ();
	void process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float depth, float mix);

private:
	struct State;
	std::unique_ptr<State> _state;
};

}} // namespace ARDOUR::DSP

#endif
