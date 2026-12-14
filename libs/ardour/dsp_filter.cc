/*
 * Copyright (C) 2016-2017 Paul Davis <paul@linuxaudiosystems.com>
 * Copyright (C) 2016-2018 Robin Gareus <robin@gareus.org>
 * Copyright (C) 2004-2018 Fons Adriaensen <fons@linuxaudio.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdlib.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__SSE2__)
#include <xmmintrin.h>
#endif

#include "ardour/ardour.h"
#include "ardour/buffer.h"
#include "ardour/dB.h"
#include "ardour/dsp_filter.h"
#include "ardour/runtime_functions.h"

#ifdef COMPILER_MSVC
#include <float.h>
#define isfinite_local(val) (bool)_finite ((double)val)
#else
#define isfinite_local std::isfinite
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

using namespace ARDOUR::DSP;

namespace {
/* Export workers can inherit a different floating-point environment
 * from the engine callback. Keep the crossover tail deterministic and
 * restore the caller's denormal settings before processing other DSP. */
class CrossoverDenormals {
public:
#if defined(__aarch64__)
	CrossoverDenormals ()
	{
		__asm__ __volatile__ ("mrs %0, fpcr" : "=r" (saved) :: "memory");
		if (!(saved & (1u << 24))) {
			set (saved | (1u << 24));
		}
	}
	~CrossoverDenormals ()
	{
		if (!(saved & (1u << 24))) {
			set (saved);
		}
	}
private:
	static void set (uint64_t value)
	{
		__asm__ __volatile__ ("msr fpcr, %0\n\tisb" :: "r" (value) : "memory");
	}
	uint64_t saved;
#elif defined(__SSE2__)
	CrossoverDenormals () : saved (_mm_getcsr ()) { _mm_setcsr (saved | 0x8040u); }
	~CrossoverDenormals () { _mm_setcsr (saved | (_mm_getcsr () & 0x3fu)); }
private:
	unsigned int saved;
#else
	CrossoverDenormals () {}
#endif
};
}

ThreeBandCrossover::ThreeBandCrossover ()
{
	reset ();
	set_crossover (false, 100., 48000.);
	set_crossover (true, 2500., 48000.);
}

void
ThreeBandCrossover::reset ()
{
	_up   = HalfBand {};
	_down = HalfBand {};
	_odd  = 0;
	for (Section& s : _filter) {
		s.x1 = s.x2 = 0.f;
		s.y1 = s.y2 = 0.;
	}
}

bool
ThreeBandCrossover::set_crossover (bool upper, double hz, double sample_rate)
{
	if (!(hz > 0 && hz < sample_rate * .5) || !isfinite_local (sample_rate)) {
		return false;
	}
	/* Two identical second-order Butterworth sections per slope.
	 * Use the rounded coefficient design of the single-precision path.
	 */
	const float w   = M_PI * hz / sample_rate;
	const float cs  = std::cos (w);
	const float a   = std::sin (w) / 1.414f;
	const float inv = 1.f / (1.f + a);
	const float a1  = -2.f * cs * inv;
	float       a2  = (1.f - a) * inv;
	float       lp  = (1.f - cs) * .5f * inv;
	const float hp  = (1.f + cs) * .5f * inv;
	/* At very low normalized frequencies rounding can put a pole at
	 * DC. Keep a positive denominator and match its DC gain exactly.
	 */
	if (w < .003f) {
		const double s = std::sin (M_PI * .5 * hz / sample_rate);
		const double d = std::max (1. / 16777216., 4. * s * s * inv);
		a2 = d - 1. - a1;
		lp = .25 * (1. + a1 + a2);
	}
	if (!(a2 < 1.f && 1. + a1 + a2 > 0. && 1. - a1 + a2 > 0.)) {
		return false;
	}
	auto configure = [this, a1, a2] (uint32_t k, float b0, float b1, float b2) {
		Section& f = _filter[k];
		f.b0 = b0;
		f.b1 = b1;
		f.b2 = b2;
		f.a1 = a1;
		f.a2 = a2;
	};
	const uint32_t base = upper ? 4 : 0;
	for (uint32_t i = 0; i < 2; ++i) {
		configure (base + i, lp, 2.f * lp, lp);
		configure (base + i + 2, hp, -2.f * hp, hp);
	}
	configure (upper ? 8 : 9, a2, a1, 1.f);
	return true;
}

void
ThreeBandCrossover::set_double_precision (bool enabled)
{
	for (Section& s : _filter) {
		s.precise = enabled;
	}
}

void
ThreeBandCrossover::set_mid_gain (float gain)
{
	if (isfinite_local (gain)) {
		_mid_gain = gain;
	}
}

inline float
ThreeBandCrossover::HalfBand::process (float input, uint32_t phase)
{
	/* Interleave two four-section allpass chains. The phase difference
	 * has equal alternating extrema up to 0.98 times the input Nyquist.
	 * Keep the product rounded separately from the previous input.
	 */
	static const float coeff[] = { .07711508125f, .26596853137f, .48207062483f, .66510415077f,
	                               .79682046175f, .88410151005f, .94125145674f, .98200541735f };
	for (uint32_t k = phase; k < 8; k += 2) {
		const volatile float delta = coeff[k] * (input - previous_output[k]);
		const float output = previous_input[k] + delta;
		previous_input[k]  = input;
		previous_output[k] = output;
		input = output;
	}
	return input;
}

inline float
ThreeBandCrossover::Section::process (float x)
{
	double y;
	if (precise) {
		/* Keep the same transfer function but reduce the impact of
		 * roundoff at low crossover frequencies. The input and output
		 * of each section still use the host's native sample type. */
		y = static_cast<double> (b0) * x + static_cast<double> (b1) * x1
		    + static_cast<double> (b2) * x2 - a1 * y1 - a2 * y2;
	} else {
		/* Preserve single-precision rounding at every feedback term. */
		float f = std::fma (b0, x, b1 * x1);
		f = std::fma (b2, x2, f);
		f = std::fma (-a1, static_cast<float> (y1), f);
		y = std::fma (-a2, static_cast<float> (y2), f);
	}
	x2 = x1;
	x1 = x;
	y2 = y1;
	y1 = y;
	return static_cast<float> (y);
}

void
ThreeBandCrossover::upsample (float* input, float* output, uint32_t count)
{
	CrossoverDenormals guard;
	for (uint32_t i = 0; i < count; ++i) {
		*output++ = _up.process (input[i], 0);
		*output++ = _up.process (input[i], 1);
	}
}

void
ThreeBandCrossover::split (float* input, float* low, float* mid, float* high, uint32_t count)
{
	CrossoverDenormals guard;
	for (uint32_t i = 0; i < count; ++i) {
		for (uint32_t p = 0; p < 2; ++p) {
			const float x = _up.process (input[i], p);
			const float u = _filter[3].process (_filter[2].process (x));
			const float v = _filter[9].process (x);
			*low++  = _filter[8].process (_filter[1].process (_filter[0].process (x)));
			*mid++  = _filter[5].process (_filter[4].process (u)) * _mid_gain;
			*high++ = _filter[7].process (_filter[6].process (v));
		}
	}
}

void
ThreeBandCrossover::downsample (float* input, float* output, uint32_t count)
{
	CrossoverDenormals guard;
	for (uint32_t i = 0; i < count; ++i) {
		const float even = _down.process (*input++, 0);
		output[i] = .5f * (even + _odd);
		_odd = _down.process (*input++, 1);
	}
}

LookaheadLimiter::LookaheadLimiter (double rate)
	: _rate (isfinite_local (rate) && rate >= 8000. && rate <= 768000. ? rate : 48000.)
	, _delay (2 * static_cast<uint32_t> (std::floor (_rate / 1500. + .5)))
	, _width (_delay / 2 + 1)
{
	_inverse_width = 1.f / _width;
	for (Channel& c : _channel) {
		c.audio.resize (_delay);
		c.queue.resize (_delay);
		c.first.resize (_width);
		c.second.resize (_width);
	}
	set_controls (0., 0., -.2, 75., 0.);
}

void
LookaheadLimiter::reset ()
{
	_frame = _pos = _tap = _silence = 0;
	for (Channel& c : _channel) {
		c.head = c.size = 0;
		c.gain = 1.;
		c.sum_a = c.sum_b = 0.;
		std::fill (c.audio.begin (), c.audio.end (), 0.f);
		std::fill (c.first.begin (), c.first.end (), 0.);
		std::fill (c.second.begin (), c.second.end (), 0.);
	}
}

double
LookaheadLimiter::normalized_db (double db)
{
	// Round the normalized 48 dB control before translating back to dB.
	// The subtraction happens after widening to avoid a second rounding.
	return static_cast<float> ((db + 24.) / 48.) * 48. - 24.;
}

float
LookaheadLimiter::coefficient (double db)
{
	// An isolated gain sweep resolves 2^17 steps per octave. Each Horner
	// stage has one binary32 rounding, including the final offset.
	if (!isfinite_local (db)) {
		return 1.f;
	}
	const double bounded = std::max (-36., std::min (36., db));
	// Preserve this float boundary with -ffast-math. Reassociating the
	// two constants changes which tick wins on a slow fade.
	const volatile float decades = static_cast<float> (normalized_db (bounded)) * .05f;
	const float octaves = decades * 3.321928094887362f;
	const double value = std::nearbyint (octaves * 131072.) / 131072.;
	const double octave = std::floor (value);
	const float f = static_cast<float> (value - octave);
	float linear = std::fma (f, .013487903401255608f, .05217450112104416f);
	linear = std::fma (f, linear, .2412874847650528f);
	linear = std::fma (f, linear, .6930500864982605f);
	return std::ldexp (std::fma (f, linear, 1.f), static_cast<int> (octave));
}

void
LookaheadLimiter::set_controls (double trim_db, double slope_db, double ceiling_db, double release_ms, double link)
{
	_trim_db = isfinite_local (trim_db) ? trim_db : 0.;
	_slope = isfinite_local (slope_db) ? slope_db : 0.;
	_ceiling = coefficient (std::min (0., std::max (-24., ceiling_db)));
	// Decay rate estimated on an isolated over-ceiling transient.
	_release = static_cast<float> (std::exp (-999.9948 / (_rate * std::min (3000., std::max (.01, release_ms)))));
	_link = static_cast<float> (std::min (1., std::max (0., link)));
}

float
LookaheadLimiter::tick (Channel& c, float input, float peak)
{
	// A decreasing deque gives a sliding maximum without scanning the
	// window on every sample. At most one element can expire per frame.
	if (c.size && _frame - c.queue[c.head].frame >= _delay) {
		c.head = (c.head + 1) % _delay;
		--c.size;
	}
	while (c.size && c.queue[(c.head + c.size - 1) % _delay].level <= peak) {
		--c.size;
	}
	c.queue[(c.head + c.size) % _delay] = Peak { _frame, peak };
	++c.size;
	const float held = c.queue[c.head].level;
	const float target = held > _ceiling ? _ceiling / held : 1.f;
	// The short-release detector recovers in single precision. Long
	// releases use double so rounding cannot hold the detector far below
	// unity. Only clear the last two float steps after sustained silence.
	if (_release <= .8) {
		const float last = static_cast<float> (c.gain);
		// Keep the release increment separate from the accumulator. A
		// fused operation changes the next gain on some short transients.
		const volatile float increment = (1.f - last) * (1.f - static_cast<float> (_release));
		const float next = last + increment;
		c.gain = std::min (target, next);
	} else {
		c.gain = std::min<double> (target, 1. - (1. - c.gain) * _release);
	}
	if (_silence >= _rate * .1 && c.gain >= 1.f - std::numeric_limits<float>::epsilon ()) {
		c.gain = 1.;
	}

	// Two running means form a triangle. Normalize each gain *before*
	// summation, rounding the product and the intermediate gain to float.
	// Store deviations from the unity term so a quiet window is exact.
	const volatile float first_product = static_cast<float> (c.gain) * _inverse_width;
	const double first = _inverse_width - first_product;
	c.sum_a += first - c.first[_tap];
	c.first[_tap] = first;
	const float intermediate = static_cast<float> (1. - c.sum_a);
	const volatile float second_product = intermediate * _inverse_width;
	const double second = static_cast<double> (_inverse_width) - second_product;
	c.sum_b += second - c.second[_tap];
	c.second[_tap] = second;
	const float scale = static_cast<float> (std::min (1., std::max (0., 1. - c.sum_b)));
	const float result = c.audio[_pos] * scale;
	c.audio[_pos] = input;
	return std::max (-_ceiling, std::min (_ceiling, result));
}

void
LookaheadLimiter::process (float* left, float* right, float* out_left, float* out_right, uint32_t count)
{
	float trim = coefficient (_trim_db);
	for (uint32_t i = 0; i < count; ++i) {
		if (i && _slope != 0.) {
			trim = coefficient (_trim_db + i * _slope);
		}
		const float l = left[i] * trim;
		const float r = right[i] * trim;
		const float ll = std::abs (l);
		const float rr = std::abs (r);
		const float peak = std::max (ll, rr);
		if (peak != 0.f) {
			_silence = 0;
		} else if (_silence < _rate) {
			++_silence;
		}
		out_left[i]  = tick (_channel[0], l, ll + _link * (peak - ll));
		out_right[i] = tick (_channel[1], r, rr + _link * (peak - rr));
		_pos = (_pos + 1) % _delay;
		_tap = (_tap + 1) % _width;
		++_frame;
	}
	_trim_db += count * _slope;
}

StereoDelay::StereoDelay (uint32_t maximum)
	: _maximum (std::min (maximum, 1u << 20))
	, _length (_maximum + 4096)
	, _samples (2 * _length, 0.f)
{
}

void
StereoDelay::reset ()
{
	_write = 0;
	std::fill (_samples.begin (), _samples.end (), 0.f);
}

bool
StereoDelay::run (float* left, float* right, float* out_left, float* out_right, uint32_t frames, uint32_t delay)
{
	if (delay > _maximum) {
		return false;
	}

	uint32_t read = (_write + _length - delay) % _length;
	while (frames > 0) {
		/* Store both inputs before writing either output. Stop before
		 * overwriting any delayed samples the reader still needs. */
		const uint32_t count = std::min (std::min (frames, _length - delay), _length - std::max (read, _write));
		const size_t bytes = count * sizeof (float);
		float* a = _samples.data ();
		float* b = a + _length;
		std::memcpy (a + _write, left, bytes);
		std::memcpy (b + _write, right, bytes);
		std::memcpy (out_left, a + read, bytes);
		std::memcpy (out_right, b + read, bytes);
		_write = (_write + count) % _length;
		read = (read + count) % _length;
		left += count;
		right += count;
		out_left += count;
		out_right += count;
		frames -= count;
	}
	return true;
}

StereoBlockGate::StereoBlockGate (uint32_t block)
	: _block (std::max (1u, std::min (block, 1u << 20)))
	, _samples (4 * _block, 0.f)
{
}

void
StereoBlockGate::reset (uint32_t phase)
{
	_pos = phase % _block;
	_write = 0;
	_pass = false;
	_peak = _previous = 0.f;
	std::fill (_samples.begin (), _samples.end (), 0.f);
}

void
StereoBlockGate::run (float* left, float* right, float* out_left, float* out_right, uint32_t frames, double threshold, bool enabled)
{
	while (frames > 0) {
		const uint32_t count = std::min (frames, _block - _pos);
		const size_t bytes = count * sizeof (float);
		float* dst = _samples.data () + _write + _pos;
		float const* src = _samples.data () + (2 * _block - _write) + _pos;
		_peak = ARDOUR::compute_peak (left, count, _peak);
		_peak = ARDOUR::compute_peak (right, count, _peak);
		std::memcpy (dst, left, bytes);
		std::memcpy (dst + _block, right, bytes);
		if (_pass || !enabled) {
			std::memcpy (out_left, src, bytes);
			std::memcpy (out_right, src + _block, bytes);
		} else {
			std::memset (out_left, 0, bytes);
			std::memset (out_right, 0, bytes);
		}
		_pos += count;
		if (_pos == _block) {
			/* Bypass leaves the delay and detector running. */
			_pass = _peak >= threshold || _previous >= threshold;
			_previous = _peak;
			_peak = 0.f;
			_pos = 0;
			_write = 2 * _block - _write;
		}
		left += count;
		right += count;
		out_left += count;
		out_right += count;
		frames -= count;
	}
}

StereoWidth::StereoWidth (uint32_t maximum_delay, uint32_t groups, uint32_t block)
	: _mid (std::min (maximum_delay, 1u << 20) + 1, 0.f)
	, _groups (std::min (groups, 256u))
	, _block (std::max (1u, block))
{
}

bool
StereoWidth::set_group (uint32_t index, uint32_t a, uint32_t b, bool pair, float weight)
{
	if (index >= _groups.size () || a >= _mid.size () || b >= _mid.size () || !isfinite_local (weight)) {
		return false;
	}
	_groups[index] = { a, b, pair, weight };
	return true;
}

void
StereoWidth::reset (uint32_t phase)
{
	_pos = 0;
	_phase = phase % _block;
	std::fill (_mid.begin (), _mid.end (), 0.f);
}

void
StereoWidth::run (float* left, float* right, float* out_left, float* out_right, uint32_t frames, float width, float generate)
{
#ifdef __clang__
#pragma float_control (precise, on)
#pragma clang fp contract (off)
#endif
	const uint32_t size = static_cast<uint32_t> (_mid.size ());
	for (uint32_t i = 0; i < frames; ++i) {
		const float l = left[i];
		const float r = right[i];
		const float mid = (l + r) * .5f;
		_mid[_pos] = mid;

		if (width == 0.f && generate == 0.f) {
			out_left[i] = l;
			out_right[i] = r;
		} else {
			const float side = (l - r) * .5f * (1.f + width);
			float mix = 0.f;
			if (generate != 0.f) {
				/* Round each pair, multiplication and addition in binary32.
				 * When a pair crosses the block edge its two contributions
				 * are weighted separately in their respective passes. */
				for (int prior = _phase < size - 1 ? 1 : 0; prior >= 0; --prior) {
					const auto tap = [&] (uint32_t delay) -> float {
						if ((delay > _phase) != (prior != 0)) {
							return 0.f;
						}
						return _mid[(_pos < delay ? _pos + size : _pos) - delay];
					};
					for (auto const& group : _groups) {
						const float sum = tap (group.a) + (group.pair ? tap (group.b) : 0.f);
						/* A fused multiply-add changes the last bit on ARM
						 * in builds with fast math, even with contract off. */
						const volatile float term = group.weight * sum;
						mix += term;
					}
				}
			}
			const float generated = generate * mix;
			out_left[i] = (mid + side) + generated;
			out_right[i] = (mid - side) - generated;
		}
		if (++_pos == size) {
			_pos = 0;
		}
		if (++_phase == _block) {
			_phase = 0;
		}
	}
}

void
LinkedDynamics::reset (double power)
{
	_power = power >= 0 && isfinite_local (power) ? power : 0;
}

void
LinkedDynamics::set_coefficients (double attack, double release)
{
	_attack  = std::min (1., std::max (0., attack));
	_release = std::min (1., std::max (0., release));
}

void
LinkedDynamics::set_levels (double input, double output, double amount, double width)
{
	_input_trim  = static_cast<float> (input);
	_output_trim = static_cast<float> (output);
	_input  = .5 * input * input;
	_gain   = input * output;
	_amount = amount;
	_width  = std::max (0., width);
}

void
LinkedDynamics::set_curve (double above, double above_slope, double below, double below_slope)
{
	_above = above;
	_above_slope = above_slope;
	_below = below;
	_below_slope = below_slope;
}

void
LinkedDynamics::set_log2 (double a, double b, double c, double d)
{
	_log2[0] = a;
	_log2[1] = b;
	_log2[2] = c;
	_log2[3] = d;
	_custom_log = true;
}

void
LinkedDynamics::set_exp2 (double a, double b, double c, double d)
{
	_exp2[0] = a;
	_exp2[1] = b;
	_exp2[2] = c;
	_exp2[3] = d;
	_custom_exp = true;
}

void
LinkedDynamics::set_gain_grid (uint32_t steps, double octave_db)
{
	_steps = isfinite_local (octave_db) && octave_db > 0. && steps <= (1u << 24) ? steps : 0;
	_octave_db = _steps ? octave_db : 6.020599913279624;
}

inline double
LinkedDynamics::knee (double x) const
{
	if (x <= -.5 * _width) {
		return 0.;
	}
	if (x >= .5 * _width) {
		return x;
	}
	const double y = x + .5 * _width;
	return .5 * y * y / _width;
}

inline double
LinkedDynamics::level (double power) const
{
	power = std::max (1.e-15, power);
	if (!_custom_log) {
		return _steps ? .5 * _octave_db * std::log2 (power) : 10. * std::log10 (power);
	}
	int exponent;
	const double x = std::frexp (std::sqrt (power), &exponent) * 2. - 1.;
	const double f = _log2[0] + x * (_log2[1] + x * (_log2[2] + x * _log2[3]));
	return _octave_db * (exponent - 1 + f);
}

inline double
LinkedDynamics::gain (double db) const
{
	if (db == 0) {
		return 1.;
	}
	double octaves = std::min (100., std::max (-100., db / _octave_db));
	if (_steps) {
		octaves = std::nearbyint (octaves * _steps) / _steps;
	}
	if (!_custom_exp) {
		return std::exp2 (octaves);
	}
	const double k = std::floor (octaves);
	const double x = octaves - k;
	const double f = _exp2[0] + x * (_exp2[1] + x * (_exp2[2] + x * _exp2[3]));
	return std::ldexp (f, static_cast<int> (k));
}

// Reassociation across the log, knee and exponent calculations can select
// the neighboring gain tick. Keep this restriction local to the new path.
#if defined(__clang__) || defined(_MSC_VER)
#pragma float_control (precise, on, push)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC optimize ("no-fast-math", "fp-contract=off")
#endif

namespace {

/* These rounding boundaries matter when a gain is almost halfway between
 * two grid points. The normal Ardour build permits FP contraction. */
inline float
band_product (float a, float b)
{
	const volatile float result = a * b;
	return result;
}

inline float
band_cubic (float x, const double* c)
{
	const float square = x * x;
	const volatile float first = static_cast<float> (c[0]) + band_product (c[1], x);
	const volatile float second = first + band_product (c[2], square);
	return second + band_product (c[3], square * x);
}

inline float
band_rms (float power)
{
	// One refinement each for inverse square root and reciprocal. The
	// square of the first estimate rounds before the refinement step.
	// Keep the detector active through quiet tails below -150 dB. A
	// positive floor bounds the inverse square root during digital silence.
	const float a = std::max (1.e-20f, power);
#if defined(__aarch64__)
	const float32x2_t x = vdup_n_f32 (a);
	float32x2_t r = vrsqrte_f32 (x);
	r = vmul_f32 (r, vrsqrts_f32 (x, vmul_f32 (r, r)));
	const float32x2_t q = vrecpe_f32 (r);
	return vget_lane_f32 (vmul_f32 (q, vrecps_f32 (r, q)), 0);
#else
	// Reproduce the estimate bins for other CPUs. Normalize to [1/4, 1)
	// so the exponent is even, then use the midpoint of each input bin.
	int e;
	double m = std::frexp (a, &e);
	if (e % 2) {
		m *= .5;
		++e;
	}
	const double bins = m < .5 ? 512. : 256.;
	const double midpoint = (std::floor (m * bins) + .5) / bins;
	float r = std::ldexp (static_cast<float> (std::round (256. / std::sqrt (midpoint))), -8 - e / 2);
	r = band_product (r, .5f * std::fma (-a, band_product (r, r), 3.f));
	m = std::frexp (r, &e);
	const double center = (std::floor (m * 512.) + .5) / 512.;
	const float q = std::ldexp (static_cast<float> (std::round (256. / center)), -8 - e);
	return band_product (q, std::fma (-r, q, 2.f));
#endif
}

struct OctaveKnee {
	OctaveKnee (float threshold, float width)
		: center (threshold)
		, start (threshold - .5f * width)
		, half (.5f * width)
		, scale (width > 0.f ? .5f / width : 0.f)
	{
	}

	float operator() (float level) const
	{
		const float excess = level - center;
		if (excess >= half) {
			return excess;
		}
		const float distance = std::max (0.f, level - start);
		return band_product (distance * distance, scale);
	}

	const float center, start, half, scale;
};
}

void
LinkedDynamics::run_octaves (float* left, float* right, float* out_left, float* out_right, uint32_t count)
{
	const float attack = _attack, release = _release;
	const float units = 1.f / static_cast<float> (_octave_db);
	const float width = band_product (_width, units);
	// Mirror the below-threshold curve. Compute both start positions
	// before subtracting the measured level, including in the overlap.
	const OctaveKnee above (band_product (_above, units), width);
	const OctaveKnee below (band_product (-_below, units), width);
	const float high = band_product (_above_slope, _amount);
	const float low  = band_product (_below_slope, _amount);
	const float steps = _steps;
	for (uint32_t i = 0; i < count; ++i) {
		const float l = band_product (left[i], _input_trim);
		const float r = band_product (right[i], _input_trim);
		const float power = .5f * (band_product (l, l) + band_product (r, r));
		const float retain = power > _power ? attack : release;
		_power = std::fma (retain, _power, band_product (1.f - retain, power));
		int exponent;
		const float x = std::frexp (band_rms (_power), &exponent) * 2.f - 1.f;
		const volatile float level = (exponent - 1) + band_cubic (x, _log2);
		const float change = band_product (high, above (level)) + band_product (low, below (-level));
		const float gain = std::nearbyint (std::max (-100.f, std::min (100.f, change)) * steps) / steps;
		const float octave = std::floor (gain);
		const float scale = std::ldexp (band_cubic (gain - octave, _exp2), static_cast<int> (octave));
		out_left[i]  += band_product (band_product (l, scale), _output_trim);
		out_right[i] += band_product (band_product (r, scale), _output_trim);
	}
}

#if defined(__clang__) || defined(_MSC_VER)
#pragma float_control (pop)
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif

void
LinkedDynamics::run (float* left, float* right, float* out_left, float* out_right, uint32_t count)
{
	CrossoverDenormals guard;
	if (_octave_processing && _steps && _custom_log && _custom_exp) {
		run_octaves (left, right, out_left, out_right, count);
		return;
	}
	if (_steps) {
		// The measured control path rounds both time constants before
		// computing their complements. Keep trims outside dynamic gain.
		const float attack  = static_cast<float> (_attack);
		const float release = static_cast<float> (_release);
		for (uint32_t i = 0; i < count; ++i) {
			const float l = left[i] * _input_trim;
			const float r = right[i] * _input_trim;
			const float power = .5f * (l * l + r * r);
			const float retain = power > _power ? attack : release;
			_power = std::fma (retain, _power, (1.f - retain) * power);
			const double db = level (_power);
			const double above = _above_slope * knee (db - _above);
			const double below = _below_slope * knee (_below - db);
			const float scale = static_cast<float> (gain (_amount * (above + below)));
			out_left[i]  += l * scale * _output_trim;
			out_right[i] += r * scale * _output_trim;
		}
		return;
	}
	for (uint32_t i = 0; i < count; ++i) {
		const double l = left[i];
		const double r = right[i];
		const double power = _input * (l * l + r * r);
		/* A single-precision accumulator with double coefficients also
		 * resolves long attack and release times at high sample rates. */
		_power = static_cast<float> (power + (_power - power) * (power > _power ? _attack : _release));
		const double db = level (_power);
		const double above = _above_slope * knee (db - _above);
		const double below = _below_slope * knee (_below - db);
		const double scale = _gain * gain (_amount * (above + below));
		out_left[i]  += l * scale;
		out_right[i] += r * scale;
	}
}

bool
ButterworthBands::load (DspShm& source, size_t offset)
{
	_lower = -1.;
	if (!isfinite_local (_rate) || _rate <= 0. || _order < 2 || _order > 256 || (_order & 1)
	    || _source.empty () || offset > source.size () || _source.size () > source.size () - offset) {
		return false;
	}
	const float* in = source.to_float (offset);
	if (!in) {
		return false;
	}
	std::copy (in, in + _source.size (), _source.begin ());
	std::fill (_previous.begin (), _previous.end (), 0.);
	_lower = 0.;
	return true;
}

void
ButterworthBands::lowpass (double upper)
{
	const double omega = M_PI * upper / _rate;
	const double sn    = sin (omega);
	const double sine  = sin (2. * omega);
	const double c2    = cos (2. * omega);
	for (uint32_t step = 0; step < _order / 2; ++step) {
		/* Interleave opposite ends of the Q range to bound intermediate
		 * gain, especially within a few hundred Hz of Nyquist. */
		const uint32_t i = step & 1 ? (step + 1) / 2 : (_order - step) / 2;
		const double a   = sine * cos ((2. * i - 1.) * M_PI / (2. * _order));
		const double b0  = sn * sn / (1. + a);
		const double a1  = -2. * c2 / (1. + a);
		const double a2  = (1. - a) / (1. + a);
		double       s1  = 0.;
		double       s2  = 0.;
		for (double& x : _work) {
			const double y = fma (b0, x, s1);
			s1             = fma (2. * b0, x, fma (-a1, y, s2));
			s2             = fma (b0, x, -a2 * y);
			x              = y;
		}
	}
}

bool
ButterworthBands::next (DspShm& output, double upper)
{
	if (_lower < 0. || !(upper > _lower && upper <= .5 * _rate) || output.size () != _source.size ()) {
		return false;
	}
	float* out = output.to_float (0);
	if (!out) {
		return false;
	}
	std::copy (_source.begin (), _source.end (), _work.begin ());
	if (upper < .5 * _rate) {
		lowpass (upper);
		std::reverse (_work.begin (), _work.end ());
		lowpass (upper);
		std::reverse (_work.begin (), _work.end ());
	}
	for (size_t i = 0; i < _work.size (); ++i) {
		out[i] = static_cast<float> (_work[i] - _previous[i]);
	}
	_previous.swap (_work);
	_lower = upper;
	return true;
}

SpectralPhase::SpectralPhase (size_t source_offset, size_t available, size_t length, size_t release)
	: _offset (source_offset)
	, _available (available)
	, _length (length)
	, _release (release)
{
	/* The asymmetric exponential gives a smooth, almost constant
	 * signal some phase sensitivity away from DC. Cancel it in the
	 * synthesis window. Four overlapping squared Hann windows add
	 * up to 3/2 at every sample. */
	for (int i = 0; i < Width; ++i) {
		const double w = .5 - .5 * std::cos (2. * M_PI * (i + .5) / Width);
		_analysis[i] = std::exp (4. * (.5 - (i + .5) / Width));
		_window[i] = w * w / (1.5 * _analysis[i]);
	}
	for (int i = 0; i < Width / 2; ++i) {
		_cos[i] = std::cos (2. * M_PI * i / Width);
		_sin[i] = std::sin (2. * M_PI * i / Width);
	}
}

void
SpectralPhase::transform (double* real, double* imag, bool inverse) const
{
	/* Fixed-size double transform. No allocation or FFT planning on
	 * the audio thread. The inverse scaling is in the synthesis pass. */
	for (int i = 1, j = 0; i < Width; ++i) {
		int bit = Width >> 1;
		while (j & bit) {
			j ^= bit;
			bit >>= 1;
		}
		j ^= bit;
		if (i < j) {
			std::swap (real[i], real[j]);
			std::swap (imag[i], imag[j]);
		}
	}
	for (int span = 2; span <= Width; span *= 2) {
		const int step = Width / span;
		for (int base = 0; base < Width; base += span) {
			for (int j = 0; j < span / 2; ++j) {
				const int a = base + j;
				const int b = a + span / 2;
				const double co = _cos[j * step];
				const double si = inverse ? _sin[j * step] : -_sin[j * step];
				const double re = co * real[b] - si * imag[b];
				const double im = co * imag[b] + si * real[b];
				real[b] = real[a] - re;
				imag[b] = imag[a] - im;
				real[a] += re;
				imag[a] += im;
			}
		}
	}
}

bool
SpectralPhase::apply (DspShm& source, DspShm& angles, DspShm& audio, size_t at, size_t count, double amount) const
{
	if (!_available || !_length || _length > (1u << 24) || _offset > source.size () ||
	    _available > source.size () - _offset || at > _length || count > _length - at ||
	    count > audio.size () || &audio == &source || &audio == &angles ||
	    angles.size () != ((_length + Hop - 1) / Hop + 3) * Bands ||
	    !isfinite_local (amount) || amount < 0. || amount > 1.) {
		return false;
	}
	if (!count || !amount) {
		return true;
	}
	const float* input = source.to_float (_offset);
	const float* phase = angles.to_float (0);
	float* out = audio.to_float (0);
	if (!input || !phase || !out) {
		return false;
	}
	const size_t begin = at / Hop;
	const size_t end = (at + count - 1) / Hop + 4;
	for (size_t i = begin * Bands; i < end * Bands; ++i) {
		if (!isfinite_local (phase[i]) || std::abs (phase[i]) > M_PI) {
			return false;
		}
	}
	double real[Width], imag[Width], sum[1024];
	for (size_t done = 0; done < count; done += 1024) {
		const size_t n = std::min<size_t> (1024, count - done);
		const int start = static_cast<int> (at + done);
		const int stop = start + static_cast<int> (n);
		std::fill_n (sum, n, 0.);
		for (int g = start / Hop - 3; g <= (stop - 1) / Hop; ++g) {
			const int origin = g * Hop;
			for (int i = 0; i < Width; ++i) {
				const size_t frame = static_cast<size_t> (origin + i);
				float sample = 0.f;
				if (frame < _length) {
					if (frame < _available) {
						sample = input[frame];
					} else if (frame - _available < _release) {
						sample = static_cast<float> (input[_available - 1] * (1. - (frame - _available) / (double)_release));
					}
				}
				real[i] = sample * _analysis[i];
				imag[i] = 0.;
			}
			transform (real, imag, false);
			/* Apply the difference between the rotated spectrum and
			 * the unmodified one to the original input. Leave DC and
			 * Nyquist alone. A zero rotation is bit-transparent. */
			real[0] = imag[0] = real[Width / 2] = imag[Width / 2] = 0.;
			const float* row = phase + (g + 3) * Bands;
			for (int k = 1; k <= Bands; ++k) {
				const double a = amount * row[k - 1];
				const double half_sin = std::sin (.5 * a);
				const double co = -2. * half_sin * half_sin;
				const double si = std::sin (a);
				const double re = real[k] * co - imag[k] * si;
				const double im = real[k] * si + imag[k] * co;
				real[Width - k] = real[k] = re;
				imag[k] = im;
				imag[Width - k] = -im;
			}
			transform (real, imag, true);
			const int last = std::min<int> (Width, stop - origin);
			for (int i = std::max (0, start - origin); i < last; ++i) {
				sum[origin+i-start] += _window[i] * real[i];
			}
		}
		for (size_t i = 0; i < n; ++i) {
			out[done+i] = static_cast<float> (out[done+i] + sum[i] / Width);
		}
	}
	return true;
}

bool
WindowedSum::set_weight (size_t index, double value)
{
	if (index >= _window.size () || !isfinite_local (value)) {
		return false;
	}
	_window[index] = value;
	return true;
}

void
WindowedSum::clear ()
{
	std::fill (_sum.begin (), _sum.end (), 0.);
}

bool
WindowedSum::add (DspShm& source, size_t from, size_t weight, size_t to, size_t count)
{
	if (from > source.size () || weight > _window.size () || to > _sum.size ()
	    || count > source.size () - from || count > _window.size () - weight || count > _sum.size () - to) {
		return false;
	}
	if (count == 0) {
		return true;
	}
	const float* src = source.to_float (from);
	if (!src) {
		return false;
	}
	for (size_t i = 0; i < count; ++i) {
		_sum[to + i] += src[i] * _window[weight + i];
	}
	return true;
}

bool
WindowedSum::add_midpoint (DspShm& source, size_t from, size_t weight, size_t to, size_t count, double gain)
{
	if (!isfinite_local (gain) || from > source.size () || weight > _window.size () || to > _sum.size ()
	    || count > _window.size () - weight || count > _sum.size () - to) {
		return false;
	}
	if (count == 0) {
		return true;
	}
	/* A half sample needs the next source position even on the last frame. */
	if (count >= source.size () - from) {
		return false;
	}
	const float* src = source.to_float (from);
	if (!src) {
		return false;
	}
	for (size_t i = 0; i < count; ++i) {
		const double midpoint = .5 * (static_cast<double> (src[i]) + src[i + 1]);
		_sum[to + i] += midpoint * gain * _window[weight + i];
	}
	return true;
}

bool
WindowedSum::add_fractional (DspShm& source, double from, size_t weight, size_t to, size_t count, double midpoint_gain)
{
	if (!isfinite_local (from) || from < 0. || from > static_cast<double> (source.size ()) || !isfinite_local (midpoint_gain)) {
		return false;
	}
	const size_t index = static_cast<size_t> (from);
	const double phase = from - index;
	if (phase == 0. || count == 0) {
		return add (source, index, weight, to, count);
	}
	if (phase == .5) {
		return add_midpoint (source, index, weight, to, count, midpoint_gain);
	}
	if (count >= source.size () - index || weight > _window.size () || count > _window.size () - weight
	    || to > _sum.size () || count > _sum.size () - to) {
		return false;
	}
	const float* src = source.to_float (index);
	if (!src) {
		return false;
	}
	/* Split each interval at the midpoint.  The two input weights
	 * stay constant for the entire windowed span, including seeks. */
	const double mid   = std::min (phase, 1. - phase) * midpoint_gain;
	const double left  = mid + std::max (0., 1. - 2. * phase);
	const double right = mid + std::max (0., 2. * phase - 1.);
	for (size_t i = 0; i < count; ++i) {
		_sum[to + i] += (left * src[i] + right * src[i + 1]) * _window[weight + i];
	}
	return true;
}

void
DspShm::reverse ()
{
	if (_data) {
		float* data = static_cast<float*> (_data);
		std::reverse (data, data + _size);
	}
}

bool
DspShm::sum_difference (DspShm& other, double scale)
{
	if (this == &other || !_data || !other._data || _size != other._size || !isfinite_local (scale)) {
		return false;
	}
	float* left  = static_cast<float*> (_data);
	float* right = static_cast<float*> (other._data);
	for (size_t i = 0; i < _size; ++i) {
		const double x = left[i];
		const double y = right[i];
		left[i]        = (x + y) * scale;
		right[i]       = (x - y) * scale;
	}
	return true;
}

void
StateVariable::reset ()
{
	_s = _t = _prev = 0.f;
	_remaining = 0;
}

void
StateVariable::set_coefficients (float alpha, float beta, float gamma, float drive)
{
	_alpha = alpha;
	_beta  = beta;
	_gamma = gamma;
	_drive = drive;
	_remaining = 0;
}

void
StateVariable::set_mix (float direct, float band, float low)
{
	_direct = direct;
	_band   = band;
	_low    = low;
}

/* Preserve individual single-precision rounding steps even when built
 * with fast-math. In particular, a fused update changes subsequent states.
 */
static inline float
svf_float (float value)
{
	volatile float rounded = value;
	// Keep the filter independent of the host thread's denormal mode.
	float result = rounded;
	uint32_t bits;
	std::memcpy (&bits, &result, sizeof (bits));
	return (bits & 0x7f800000u) ? result : 0.f;
}

/* Retune the existing integrators by moving all three filter coefficients
 * together. A new target can interrupt an earlier move. Accumulate the
 * rounded steps exactly as processed, even at the end of the ramp. */
void
StateVariable::set_cutoff (float g, float damping, uint32_t frames)
{
#ifdef __clang__
#pragma float_control (precise, on)
#endif
	if (!isfinite_local (g) || !isfinite_local (damping) || g < 0 || damping < 0) {
		return;
	}
	const float sum   = svf_float (g + damping);
	const float beta  = svf_float (g / svf_float (1.f + svf_float (g * sum)));
	const float alpha = svf_float (beta * sum);
	const float gamma = svf_float (beta * g);
	if (!isfinite_local (alpha) || !isfinite_local (gamma)) {
		return;
	}
	if (!frames) {
		set_coefficients (alpha, beta, gamma, _drive);
		return;
	}
	const float scale = svf_float (1.f / frames);
	_alpha_step = svf_float (svf_float (alpha - _alpha) * scale);
	_beta_step  = svf_float (svf_float (beta - _beta) * scale);
	_gamma_step = svf_float (svf_float (gamma - _gamma) * scale);
	_remaining = frames;
}

void
StateVariable::run (float* data, uint32_t count)
{
	float s = _s;
	float t = _t;
	float prev = _prev;
	for (uint32_t i = 0; i < count; ++i) {
		const float x = data[i];
		const float v = svf_float (_drive * x);
		const float r = svf_float (v + svf_float (prev - 2.f * t));
		const float p = svf_float (svf_float (s - svf_float (2.f * _alpha * s)) + svf_float (_beta * r));
		const float q = svf_float (svf_float (t + svf_float (2.f * _beta * s)) + svf_float (_gamma * r));
		const float dry_band = svf_float (svf_float (_direct * x) + svf_float (_band * p));
		data[i] = svf_float (dry_band + svf_float (_low * q));
		prev = v;
		s = p;
		t = q;
		if (_remaining) {
			_alpha = svf_float (_alpha + _alpha_step);
			_beta  = svf_float (_beta + _beta_step);
			_gamma = svf_float (_gamma + _gamma_step);
			--_remaining;
		}
	}
	_s = s;
	_t = t;
	_prev = prev;
}

void
ARDOUR::DSP::memset (float* data, const float val, const uint32_t n_samples)
{
	for (uint32_t i = 0; i < n_samples; ++i) {
		data[i] = val;
	}
}

void
ARDOUR::DSP::mmult (float* data, float* mult, const uint32_t n_samples)
{
	for (uint32_t i = 0; i < n_samples; ++i) {
		data[i] *= mult[i];
	}
}

float
ARDOUR::DSP::log_meter (float power)
{
	// compare to libs/ardour/log_meter.h
	static const float lower_db      = -192.f;
	static const float upper_db      = 0.f;
	static const float non_linearity = 8.0;
	return (power < lower_db ? 0.0 : powf ((power - lower_db) / (upper_db - lower_db), non_linearity));
}

float
ARDOUR::DSP::log_meter_coeff (float coeff)
{
	if (coeff <= 0) {
		return 0;
	}
	return log_meter (fast_coefficient_to_dB (coeff));
}

void
ARDOUR::DSP::peaks (const float* data, float& min, float& max, uint32_t n_samples)
{
	ARDOUR::find_peaks (data, n_samples, &min, &max);
}

void
ARDOUR::DSP::process_map (BufferSet* bufs, const ChanCount& n_out, const ChanMapping& in_map, const ChanMapping& out_map, pframes_t nframes, samplecnt_t offset)
{
	/* PluginInsert already handles most, in particular `no-inplace` buffers in case
	 * or x-over connections, and through connections.
	 *
	 * This just fills output buffers, forwarding inputs as needed:
	 * Input -> plugin-sink == plugin-src -> Output
	 */
	for (DataType::iterator t = DataType::begin (); t != DataType::end (); ++t) {
		for (uint32_t out = 0; out < n_out.get (*t); ++out) {
			bool     valid;
			uint32_t out_idx = out_map.get (*t, out, &valid);
			if (!valid) {
				continue;
			}
			uint32_t in_idx = in_map.get (*t, out, &valid);
			if (!valid) {
				bufs->get_available (*t, out_idx).silence (nframes, offset);
				continue;
			}
			if (in_idx != out_idx) {
				bufs->get_available (*t, out_idx).read_from (bufs->get_available (*t, in_idx), nframes, offset, offset);
			}
		}
	}
}

LowPass::LowPass (double samplerate, float freq)
	: _rate (samplerate)
	, _z (0)
{
	set_cutoff (freq);
}

void
LowPass::set_cutoff (float freq)
{
	_a = 1.f - expf (-2.f * M_PI * freq / _rate);
}

void
LowPass::proc (float* data, const uint32_t n_samples)
{
	// localize variables
	const float a = _a;
	float       z = _z;
	for (uint32_t i = 0; i < n_samples; ++i) {
		data[i] += a * (data[i] - z);
		z = data[i];
	}
	_z = z;
	if (!isfinite_local (_z)) {
		_z = 0;
	} else if (!std::isnormal (_z)) {
		_z = 0;
	}
}

void
LowPass::ctrl (float* data, const float val, const uint32_t n_samples)
{
	// localize variables
	const float a = _a;
	float       z = _z;
	for (uint32_t i = 0; i < n_samples; ++i) {
		data[i] += a * (val - z);
		z = data[i];
	}
	_z = z;
}

/* ****************************************************************************/

Biquad::Biquad (double samplerate)
	: _rate (samplerate)
	, _z1 (0.0)
	, _z2 (0.0)
	, _a1 (0.0)
	, _a2 (0.0)
	, _b0 (1.0)
	, _b1 (0.0)
	, _b2 (0.0)
{
}

Biquad::Biquad (const Biquad& other)
	: _rate (other._rate)
	, _z1 (0.0)
	, _z2 (0.0)
	, _a1 (other._a1)
	, _a2 (other._a2)
	, _b0 (other._b0)
	, _b1 (other._b1)
	, _b2 (other._b2)
{
}

void
Biquad::run (float* data, const uint32_t n_samples)
{
	for (uint32_t i = 0; i < n_samples; ++i) {
		const float xn = data[i];
		const float z  = fma (_b0, xn, _z1);
		_z1            = fma (_b1, xn, fma (- _a1, z, _z2));
		_z2            = fma (_b2, xn, - _a2 * z);
		data[i]        = z;
	}

	if (!isfinite_local (_z1)) {
		_z1 = 0;
	} else if (!std::isnormal (_z1)) {
		_z1 = 0;
	}
	if (!isfinite_local (_z2)) {
		_z2 = 0;
	} else if (!std::isnormal (_z2)) {
		_z2 = 0;
	}
}

OneShotEnvelope::OneShotEnvelope (uint32_t tail, uint32_t fade)
	: _release (std::min (tail, 1u << 20), 1.)
	, _retrigger (std::min (fade, 1u << 20), 1.)
{}

bool
OneShotEnvelope::set_release (uint32_t remaining, double value)
{
	if (remaining == 0 || remaining > _release.size () || !isfinite_local (value)) {
		return false;
	}
	_release[remaining - 1] = value;
	return true;
}

bool
OneShotEnvelope::set_retrigger (uint32_t remaining, double value)
{
	if (remaining == 0 || remaining > _retrigger.size () || !isfinite_local (value)) {
		return false;
	}
	_retrigger[remaining - 1] = value;
	return true;
}

OneShotMixer::OneShotMixer (uint32_t capacity)
	: _left (std::min (capacity, 1u << 16))
	, _right (_left.size ())
	, _frames (0)
	, _attack (0)
	, _fade (0)
	, _played (0)
	, _remaining (0)
	, _gain_l (1.)
	, _gain_r (1.)
	, _gain (1.)
	, _branch (false)
{}

bool
OneShotMixer::clear (uint32_t frames)
{
	_frames = 0;
	if (frames > _left.size ()) {
		return false;
	}
	std::fill_n (_left.begin (), frames, 0.);
	std::fill_n (_right.begin (), frames, 0.);
	_frames = frames;
	return true;
}

void
OneShotMixer::levels (double left, double right, bool branch, double gain)
{
	_gain_l = left;
	_gain_r = right;
	_branch = branch;
	_gain = gain;
}

void
OneShotMixer::envelope (uint32_t attack, uint64_t played, uint64_t remaining, uint32_t fade)
{
	_attack = attack;
	_played = played;
	_remaining = remaining;
	_fade = fade;
}

double
OneShotMixer::mix (DspShm& left, DspShm& right, OneShotEnvelope const& curve,
                   uint32_t offset, uint32_t frames, double position, double step)
{
#if defined(__clang__)
#pragma clang fp reassociate(off) contract(off)
#endif
	if (offset > _frames || frames > _frames - offset || _remaining < frames ||
	    (_fade && (frames > _fade || _fade > curve._retrigger.size ())) ||
	    !left.size () || left.size () != right.size () || position < 0. || step <= 0. ||
	    !isfinite_local (position) || !isfinite_local (step)) {
		return -1.;
	}
	const float* const l = left.to_float (0);
	const float* const r = right.to_float (0);
	for (uint32_t j = 0; j < frames && position < left.size (); ++j) {
		const size_t i = static_cast<size_t> (position);
		const double fraction = position - i;
		float a = l[i];
		float b = r[i];
		if (fraction != 0.) {
			/* Match the two rounding boundaries of the script, including
			 * repeated reads of the last sample at lower pitches. */
			const size_t k = i + 1 < left.size () ? i + 1 : i;
			a = static_cast<float> ((1. - fraction) * a + static_cast<float> (fraction * l[k]));
			b = static_cast<float> ((1. - fraction) * b + static_cast<float> (fraction * r[k]));
		}
		const uint64_t elapsed = _played + j;
		const uint64_t left_in_voice = _remaining - j;
		double amplitude = 1.;
		if (elapsed < _attack) {
			/* Keep a division, even when the compiler can hoist an
			 * approximate reciprocal out of the voice loop. */
			const volatile double denominator = std::max (1u, _attack - 1);
			amplitude = static_cast<double> (elapsed) / denominator;
		} else if (elapsed == 0 && !_attack) {
			amplitude = .5;
		}
		if (left_in_voice <= curve._release.size ()) {
			amplitude *= curve._release[left_in_voice - 1];
		}
		if (amplitude != 1.) {
			a = static_cast<float> (a * amplitude);
			b = static_cast<float> (b * amplitude);
		}
		if (_fade) {
			const double fade = curve._retrigger[_fade - j - 1];
			a = static_cast<float> (a * fade);
			b = static_cast<float> (b * fade);
		}
		if (_branch) {
			_left[offset + j]  += static_cast<float> (static_cast<float> (a * _gain_l) * _gain);
			_right[offset + j] += static_cast<float> (static_cast<float> (b * _gain_r) * _gain);
		} else {
			_left[offset + j]  += a * _gain_l;
			_right[offset + j] += b * _gain_r;
		}
		position += step;
	}
	return position;
}

bool
OneShotMixer::write (float* left, float* right, uint32_t frames) const
{
	if (!left || !right || frames != _frames) {
		return false;
	}
	for (uint32_t j = 0; j < frames; ++j) {
		left[j] = static_cast<float> (_left[j]);
		right[j] = static_cast<float> (_right[j]);
	}
	return true;
}

FeedbackCompressor::FeedbackCompressor ()
{
	detector (0., 0., 1., 1.);
	attack (0., 0., 0., 0.);
	release (0., 0., 0.);
	output (0., 1., 0., false, 1., 1.);
	reset ();
}

void
FeedbackCompressor::reset ()
{
	_dc_l = _dc_r = _low_l = _low_r = _previous_l = _previous_r = 0.;
	_fast = _slow = _last = _older = _third = _fourth = _current = 0.;
}

void
FeedbackCompressor::detector (double hp_in, double hp_out, double normalize, double feedback)
{
	_hp_in = hp_in;
	_hp_out = hp_out;
	_normalize = normalize;
	_feedback = feedback;
}

void
FeedbackCompressor::attack (double response, double pole, double second, double scale)
{
	_response = response;
	_pole = pole;
	_second = second;
	_scale = scale;
}

void
FeedbackCompressor::release (double share, double fast, double slow)
{
	_share = share;
	_release = fast;
	_sustain = slow;
}

void
FeedbackCompressor::output (double maximum, double dry, double wet, bool enable, double knee, double width)
{
	_maximum = maximum;
	_dry = dry;
	_wet = wet;
	_clip = enable && width > 0.;
	_knee = knee;
	_width = width;
}

double
FeedbackCompressor::clip (double input) const
{
#if defined(__clang__)
#pragma clang fp reassociate(off) contract(off)
#endif
	const double amplitude = std::abs (input);
	if (amplitude <= _knee) {
		return input;
	}
	const double u = std::min (1., (amplitude - _knee) / _width);
	const double value = _knee + _width * u * (1. - u * u * (1. - .5 * u));
	return input < 0. ? -value : value;
}

/* An empirical stereo rectifier fit. Its two channels interact through a
 * shared voltage. Retain the order of operations of the Lua reference,
 * particularly where a small current can start or end an attack. */
double
FeedbackCompressor::charge (double a, double b, double state, double fast)
{
#if defined(__clang__)
#pragma clang fp reassociate(off) contract(off)
#endif
	auto rectify = [] (double d) {
		const double slope = .073898327327706;
		const double width = .0093149065652949;
		if (d >= width) {
			return slope * d;
		}
		const double x = 1. - d / width;
		if (x >= 9.) {
			return 0.;
		}
		const double k = x / (x + 2.);
		const double response = 1. + k * (.7176792528434 + k * (-1.9933845550334 + k * 1.9400480843137));
		return slope * width * std::exp (-x * std::max (.4, response));
	};
	const double bias = -1.5953766052239e-05 - state * 3.4198876954872e-05;
	const double target = .34632227978315 + state * (.17713839934006 + state * .00012970131798738);
	auto drive = [=] (double x) {
		double d = std::abs (x - bias) - target - .0068644099607728 * x;
		const double curve = .0027793428053397 * d * d;
		d += x < 0. ? -curve : curve;
		return d + .0080427888182047 * d * state;
	};
	const double l = drive (a);
	const double r = drive (b);
	const double i = rectify (l);
	const double j = rectify (r);
	const double sum = i + j;
	if (sum <= 0.) {
		return 0.;
	}
	const double link = std::max (0., .42285065561118 - .089833114679821 * state);
	const double u = rectify (l - link * j);
	const double v = rectify (r - link * i);
	double value = rectify (l - link * v) + rectify (r - link * u);
	const double lo = std::min (i, j);
	const double hi = std::max (i, j);
	const double polarity = a * b < 0. ? -1. : 1.;
	const double distance = std::abs (l - r);
	const double share = lo / sum;
	const double pair = share * (1. - share);
	const double delta = 1. - 2. * share;
	const double single = delta * delta * delta * delta;
	const double near = 1. / (1. + 150. * distance);

	/* At low currents, account for how much of the detector is driven
	 * by the weaker channel. The correction diminishes at high levels. */
	double weak = lo * (5.9860084396381 - share * 35.745328240323) / (1. + 1e5 * sum);
	weak += (.34012403004862 * lo * share - .012373775380666 * sum * polarity) / (1. + 600. * sum);
	const double knee = -20.763408579617 * single / (1. + 5e6 * sum)
	                  + (-135.85561861733 * pair + 48.773213870046 * near - 1.2425891255875 * single) / (1. + 625000. * sum)
	                  + (78.977089319884 * pair * pair - 2.1193988915501 * near) / (1. + 78125. * sum)
	                  + .017688826436057 / (1. + 1220.703125 * sum)
	                  + (.0037407875124458 + .0037127040873113 * polarity) / (1. + 152.587890625 * sum);

	value += 2.0814313674248e-05 * hi * polarity;
	value = value - .0087520347513629 * value * state * state + .0017867230442786 * value * fast;
	value = value - .14385284227518 * lo / (1. + 1000. * hi) - .16111206298014 * lo / (1. + 10000. * hi);
	value += .0055879497033883 * value / (1. + 9000. * value);
	value -= .0011260676371227 * value * std::exp (-30. * distance);
	value += weak;
	value -= .0036943968161135 * value * std::abs (a + b);
	return value + knee * sum;
}

void
FeedbackCompressor::process (float* left, float* right, float* out_l, float* out_r, uint32_t frames)
{
#if defined(__clang__)
#pragma clang fp reassociate(off) contract(off)
#endif
	for (uint32_t k = 0; k < frames; ++k) {
		const double x = left[k];
		const double y = right[k];
		double state = _fast + _slow + .18836918640239 * _last - .088674157632208 * _current
		             + .082955152051961 * _older + .009992080177209 * _third;
		state = _feedback * std::max (-.15, std::min (2., state));
		const double sc = std::exp (-1.0032560495607 * state);

		/* AC coupling on both sides of the feedback gain. */
		double u = x - _dc_l;
		double v = y - _dc_r;
		_dc_l += _hp_in * u;
		_dc_r += _hp_in * v;
		u *= sc;
		v *= sc;
		_low_l += _hp_out * (u - _low_l);
		_low_r += _hp_out * (v - _low_r);
		u -= .99731463224627 * _low_l - .0018415768174175 * _low_r;
		v -= .99731463224627 * _low_r - .0018415768174175 * _low_l;
		double a = (u - 1.0196489826551e-05 * (u - _previous_l) + .00047361888910543 * v) * _normalize;
		double b = (v - 1.0196489826551e-05 * (v - _previous_r) + .00047361888910543 * u) * _normalize;
		_previous_l = u;
		_previous_r = v;
		double excitation = 0.;
		if (_response > 0. && std::max (std::abs (a), std::abs (b)) > .17) {
			a = std::max (-8., std::min (8., a));
			b = std::max (-8., std::min (8., b));
			excitation = std::min (4., _response * charge (a, b, state, _fast));
		}
		_current = _scale * (excitation + (1. + _second) * _last + _second * _older) + _pole * _current;
		_third = _older;
		_older = _last;
		_last = excitation;
		_fast = std::max (0., std::min (12., _fast * _release + (1. - _share) * _current));
		_slow = std::max (0., std::min (12., _slow * _sustain + _share * _current));
		const double total = _fast + _slow;
		const double red = total + .000528002650825 * total * total + .00013384303612625 * _fast
		                 + 2.7821769052847e-06 * _fast * _fast - 4.6604593416981e-05 * _slow * _slow;
		const double gain = _dry + _wet * std::exp (-std::min (_maximum, std::max (0., red)));
		out_l[k] = static_cast<float> (_clip ? clip (x * gain) : x * gain);
		out_r[k] = static_cast<float> (_clip ? clip (y * gain) : y * gain);
	}
}

namespace {

/* Measured stereo feedback detector. The master script carries the same
 * arithmetic for hosts without process_diodes(). The earlier process()
 * entry point keeps the transfer saved in existing sessions. */
static inline double
diode_limit (double value, double low, double high)
{
	return std::max (low, std::min (high, value));
}

static inline double
diode_voltage (double input, double state, double fast)
{
#if defined(__clang__)
#pragma clang fp reassociate(off) contract(off)
#endif
	/* A signed correction accounts for the two different polarities.
	 * Bound the polynomial when a threshold edit drives it past the
	 * calibration levels. */
	const double sign = input < 0. ? -1. : 1.;
	const double v = diode_limit (std::abs (input) - .00678 * input - .34623 - .1772 * state, -.16, .7);
	const double dz = state - .45;
	const double memory = dz * dz * (3.365816592932173e-06 * dz - 2.940150416605161e-06 * fast - 2.16031707871564e-07 * sign * dz)
	                    + v * (fast * (-2.481631326595726e-05 - 1.166612753358488e-06 * sign) + v * (0.0001857615030744151 * fast + 0.0001325980406218008 * state * state));
	const double common = memory - 9.853192318343542e-07 - 7.476240762320675e-05 * state + 6.057974678189784e-06 * fast - 4.438268831637117e-05 * state * state
	                    + v * (0.07423479302950708 + state * (-0.000462709901520677 + state * 5.023596656813308e-05)
	                         + v * (-0.001127965985486615 + state * 0.0004643091709380791 + v * (1.297925981744599e-05 + v * 0.0003583474174882511)));
	const double odd = -1.300073071813618e-06 + state * (2.947858320652944e-06 + state * -1.86140647891532e-06)
	                 + v * (1.294481817937897e-05 + state * (-4.965632621942795e-05 + state * 4.990602030377224e-05)
	                      + v * (7.519292737831465e-05 + state * 6.717973889708878e-05 + v * -0.0005212689863152127));
	return common + sign * odd;
}

static inline double
diode_current (double voltage, double width)
{
#if defined(__clang__)
#pragma clang fp reassociate(off) contract(off)
#endif
	if (voltage >= width) {
		return voltage;
	}
	const double q = voltage / width - 1.;
	if (q < -16.) {
		return 0.;
	}
	return width * std::exp (q * (1. + q * (-0.009336929744259481 - 0.001099786286676928 * q)));
}

static double
diode_pair (double a, double b, double state, double fast)
{
#if defined(__clang__)
#pragma clang fp reassociate(off) contract(off)
#endif
	const double left = diode_voltage (a, state, fast);
	const double right = diode_voltage (b, state, fast);
	const double high = std::max (left, right);
	const double low = std::min (left, right);
	const double strong = left >= right ? a : b;
	const double weak = left >= right ? b : a;
	const double sign = strong < 0. ? -1. : 1.;
	const double gate = -0.004173156452999999 - 1.3374555e-05 * state + 6.494458e-06 * state * state
	                  + sign * (-2.4495e-07 + state * (3.831990999999999e-06 - 3.52004e-06 * state)) - 1.2286e-07 * fast;
	if (high < gate) {
		return 0.;
	}

	/* The quieter channel can affect the charge even when it supplies
	 * almost no forward current. */
	const double x = std::abs (weak) - 0.006498126888978053 * weak;
	const double gap = std::max (0., 0.2301818794479317 - x);
	const double bias = gap * gap / (0.06739949159824542 + gap)
	                  * (1.015179629177136 + 0.0511242717782507 * gap + 0.2175126541968134 * gap * gap + 0.6253391554400036 * gap * gap * gap
	                     + 0.02496019690034112 * state - 0.3121606403963423 * state * gap);
	const double axis = diode_limit (x - .24, -.24, .24);
	const double reverse = 0.2825483961481238 + 0.1723049099372637 * state - x - bias - 0.007768195400706758 * state * state
	                     + 0.0007833579589150536 * gap / (0.06739949159824542 + gap) + 0.05930360252494501 * axis * axis + 0.04803094540124613 * axis * state;
	const double loss = 1.e-6 * (32.02454376969939 + 2.514510782085233 * state) * std::max (0., reverse);

	/* Solve for both forward currents using the same previous pair
	 * at every iteration. Neither channel gets priority. */
	const double zero = 4.136013846120528e-06 + 6.188026898619929e-06 * state;
	const double width = 0.0006352888409675958 - 7.572768879604579e-07 * state;
	const double link = 0.03146477313216456 - 0.0006677515291608042 * state;
	double l = diode_current (high + zero, width);
	double r = diode_current (low + zero, width);
	for (int j = 0; j < 4; ++j) {
		const double next_l = diode_current (high + zero - link * r, width);
		r = diode_current (low + zero - link * l, width);
		l = next_l;
	}

	const double total = l + r;
	const double shared = total > 0. ? l * r / total : 0.;
	const double parity = strong * weak < 0. ? -1. : 1.;
	const double balance = total * (-0.0003306112034499031 * axis + 0.0005132851501711916 * axis * state - 0.0007482040064613789 * axis * axis
	                               - 5.353352536802835e-05 * weak - 3.126472980845276e-05 * std::abs (weak) * parity)
	                     + shared * (0.0008390214774338296 - 0.002176898565322204 * state + 0.03246729573714744 * total - 0.0001121915261651147 * parity)
	                     + total / (total + .0004) * (-1.602469094118046e-06 + 1.431763890350914e-06 * state);
	return total + balance - 6.516805034057806e-07 + 3.69995193948958e-08 * state - loss;
}
} // namespace

void
FeedbackCompressor::process_diodes (float* left, float* right, float* out_l, float* out_r, uint32_t frames)
{
#if defined(__clang__)
#pragma clang fp reassociate(off) contract(off)
#endif
	for (uint32_t k = 0; k < frames; ++k) {
		const double x = left[k];
		const double y = right[k];
		/* The control voltage and the sidechain gain respond to an
		 * attack at different rates. */
		const double red = _fast + _slow;
		const double voltage = red + 0.5963018637856266 * _last + 0.1263174845621268 * _older + 0.00140972261739281 * _third - 0.01081247513183907 * _fourth;
		const double state = diode_limit (_feedback * voltage, -.15, 2.);
		const double drive = 0.9998537965692897 * red + 0.006236531013474154 * _last - 0.003307260397966995 * _older + 3.479862755856713e-05 * _third
		                   + 0.004359867167522354 * _fourth - 6.677856710063195e-05 * _fast - 0.0002150264213888665 * red * red;
		const double sc = std::exp (-diode_limit (_feedback * drive, -.15, 2.));

		double u = x - _dc_l;
		double v = y - _dc_r;
		_dc_l += _hp_in * u;
		_dc_r += _hp_in * v;
		u *= sc;
		v *= sc;
		_low_l += _hp_out * (u - _low_l);
		_low_r += _hp_out * (v - _low_r);
		const double a = diode_limit ((u - _low_l) * _normalize, -8., 8.);
		const double b = diode_limit ((v - _low_r) * _normalize, -8., 8.);
		double excitation = 0.;
		if (_response > 0. && std::max (std::abs (a), std::abs (b)) > .14) {
			excitation = _response * diode_pair (a, b, state, _fast);
		}

		_current = _scale * (excitation + (1. + _second) * _last + _second * _older) + _pole * _current;
		_fourth = _third;
		_third = _older;
		_older = _last;
		_last = excitation;
		/* The measured release can cross zero briefly at the knee. */
		_fast = diode_limit (_fast * _release + (1. - _share) * _current, -.025, 12.);
		_slow = diode_limit (_slow * _sustain + _share * _current, -.025, 12.);
		const double amount = diode_limit (_fast + _slow, -std::min (.00005, _maximum), _maximum);
		const double gain = _dry + _wet * std::exp (-amount);
		out_l[k] = static_cast<float> (_clip ? clip (x * gain) : x * gain);
		out_r[k] = static_cast<float> (_clip ? clip (y * gain) : y * gain);
	}
}

AnalogClip::AnalogClip ()
	: _oversample (true)
{
	reset ();
	set_controls (0., 0., 0., 1., true);
}

void
AnalogClip::reset ()
{
	for (uint32_t i = 0; i < 2; ++i) {
		_up[i] = _down[i] = HalfBand {};
	}
	std::fill_n (_dry, 3, 0.f);
	std::fill_n (_driven, 3, 0.f);
	_pos = 0;
}

void
AnalogClip::set_controls (double drive_db, double slope_db, double output_db, double wet, bool oversample)
{
	_drive_db = isfinite_local (drive_db) ? drive_db : 0.;
	_slope_db = isfinite_local (slope_db) ? slope_db : 0.;
	_gain = LookaheadLimiter::coefficient (output_db);
	_wet = isfinite_local (wet) ? static_cast<float> (std::max (0., std::min (1., wet))) : 1.f;
	if (oversample && !_oversample) {
		// A bypassed interpolation bank must not replay a stale tail.
		for (uint32_t i = 0; i < 2; ++i) {
			_up[i] = _down[i] = HalfBand {};
		}
	}
	_oversample = oversample;
}

float
AnalogClip::HalfBand::phase (float sample, uint32_t branch)
{
	// Four-section equiripple half-band design, pass edge 0.9 of the
	// original Nyquist frequency. Keep the products separately rounded.
	static const float a[] = { .12073211751675426f, .39036218723450034f, .6632020224193993f, .8907868326534983f };
	for (uint32_t k = branch; k < 4; k += 2) {
		const volatile float ax = a[k] * sample;
		const float y = state[k] + ax;
		const volatile float ay = a[k] * y;
		state[k] = sample - ay;
		sample = y;
	}
	return sample;
}

float
AnalogClip::HalfBand::decimate (float even, float odd)
{
	const float result = (phase (even, 0) + previous) * .5f;
	previous = phase (odd, 1);
	return result;
}

float
AnalogClip::shape (float sample)
{
	const float x = std::min (2.f, std::abs (sample));
	if (x <= .7079f) {
		return sample;
	}
	// Quartic inferred from an independent linear sweep. Each operation
	// rounds once. In particular the flat tail is the polynomial at 2.
	float y = std::fma (-.2274f, x, 1.5589f);
	y = std::fma (y, x, -4.0289f);
	y = std::fma (y, x, 4.6832f);
	return std::copysign (std::fma (y, x, -1.0843f), sample);
}

float
AnalogClip::inner (float sample)
{
	const float even = shape (_up[1].phase (sample, 0));
	const float odd  = shape (_up[1].phase (sample, 1));
	return _down[0].decimate (even, odd);
}

void
AnalogClip::run (float* input, float* output, uint32_t count)
{
	CrossoverDenormals guard;
	const float drive = LookaheadLimiter::coefficient (_drive_db);
	for (uint32_t i = 0; i < count; ++i) {
		const float x = input[i];
		const float driven = x * (_slope_db == 0. ? drive : LookaheadLimiter::coefficient (_drive_db + i * _slope_db));
		float processed;
		if (_oversample) {
			// The inner bank sees two consecutive samples per input frame.
			const float even = inner (_up[0].phase (driven, 0));
			const float odd  = inner (_up[0].phase (driven, 1));
			processed = _down[1].decimate (even, odd);
		} else {
			processed = shape (_driven[_pos]);
		}
		const float dry = _dry[_pos];
		_dry[_pos] = x;
		_driven[_pos] = driven;
		_pos = (_pos + 1) % 3;
		output[i] = _wet == 1.f ? processed * _gain : dry * (1.f - _wet) + processed * (_gain * _wet);
	}
}

CubicWaveshaper::CubicWaveshaper (double knee, double density, uint32_t points, uint32_t factor, uint32_t delay)
	: _knee (isfinite_local (knee) && knee > 0. ? knee : 0.)
	, _density (isfinite_local (density) && density > 0. ? density : 1.)
	, _points (std::max (2u, std::min (points, 65536u)))
	, _factor (std::max (1u, std::min (factor, 64u)))
	, _delay (std::min (delay, 1048576u))
{
	reset ();
}

void
CubicWaveshaper::reset ()
{
	std::fill (_delay.begin (), _delay.end (), 0.f);
	_pos = 0;
	set_levels (1., 1., 1., 1.);
}

bool
CubicWaveshaper::set_point (uint32_t index, double level, double tangent)
{
	if (index >= _points.size () || !isfinite_local (level) || !isfinite_local (tangent)) {
		return false;
	}
	_points[index] = { level, tangent };
	return true;
}

void
CubicWaveshaper::set_levels (double drive, double drive_step, double gain, double wet)
{
	_drive = drive;
	_step  = drive_step;
	_dry   = 1. - wet;
	_wet   = gain * wet;
}

double
CubicWaveshaper::lookup (double x) const
{
#ifdef __clang__
#pragma float_control (precise, on)
#pragma clang fp contract (off)
#endif
	const double a = std::abs (x);
	if (a <= _knee) {
		return x;
	}
	const double q = (a - _knee) * _density;
	double v = _points.back ().level;
	if (q >= 0. && q < _points.size () - 1) {
		const size_t i = static_cast<size_t> (q);
		const double t = q - i;
		const double d = _points[i + 1].level - _points[i].level;
		const double m = _points[i].tangent;
		const double n = _points[i + 1].tangent;
		v = _points[i].level + t * (m + t * ((3. * d - 2. * m - n) + t * (m + n - 2. * d)));
	}
	return x < 0. ? -v : v;
}

float
CubicWaveshaper::delayed (float x)
{
	if (_delay.empty ()) {
		return x;
	}
	const float y = _delay[_pos];
	_delay[_pos] = x;
	if (++_pos == _delay.size ()) {
		_pos = 0;
	}
	return y;
}

bool
CubicWaveshaper::expand (float* input, DspShm& buffer, uint32_t count)
{
	if (count > buffer.size () / _factor) {
		return false;
	}
	float* dst = buffer.to_float (0);
	for (uint32_t i = 0; i < count; ++i, dst += _factor) {
		dst[0] = double (_factor) * input[i] * _drive;
		std::fill (dst + 1, dst + _factor, 0.f);
		_drive *= _step;
	}
	return true;
}

bool
CubicWaveshaper::shape (DspShm& buffer, uint32_t count) const
{
	if (count > buffer.size () / _factor) {
		return false;
	}
	float* data = buffer.to_float (0);
	for (size_t i = 0; i < size_t (count) * _factor; ++i) {
		data[i] = lookup (data[i]);
	}
	return true;
}

bool
CubicWaveshaper::mix (float* input, float* output, DspShm& buffer, uint32_t count)
{
#ifdef __clang__
#pragma float_control (precise, on)
#pragma clang fp contract (off)
#endif
	if (count > buffer.size () / _factor) {
		return false;
	}
	float const* src = buffer.to_float (0);
	for (uint32_t i = 0; i < count; ++i, src += _factor) {
		const double dry = delayed (input[i]);
		output[i] = dry * _dry + _wet * src[0];
	}
	return true;
}

void
CubicWaveshaper::direct (float* input, float* output, uint32_t count)
{
#ifdef __clang__
#pragma float_control (precise, on)
#pragma clang fp contract (off)
#endif
	for (uint32_t i = 0; i < count; ++i) {
		const double dry = delayed (input[i]);
		output[i] = dry * _dry + _wet * lookup (_drive * dry);
		_drive *= _step;
	}
}

void
BiquadDouble::run (float* data, uint32_t n_samples)
{
	double a1, a2, b0, b1, b2;
	coefficients (a1, a2, b0, b1, b2);
	double s1 = _s1;
	double s2 = _s2;
	for (uint32_t i = 0; i < n_samples; ++i) {
		const double x = data[i];
		const double y = fma (b0, x, s1);
		s1             = fma (b1, x, fma (-a1, y, s2));
		s2             = fma (b2, x, -a2 * y);
		data[i]        = static_cast<float> (y);
	}
	_s1 = std::isnormal (s1) ? s1 : 0.0;
	_s2 = std::isnormal (s2) ? s2 : 0.0;
}

void
Biquad::configure (double a1, double a2, double b0, double b1, double b2)
{
	_a1 = a1;
	_a2 = a2;
	_b0 = b0;
	_b1 = b1;
	_b2 = b2;
}

void
Biquad::coefficients (double& a1, double& a2, double& b0, double& b1, double& b2) const
{
	a1 = _a1;
	a2 = _a2;
	b0 = _b0;
	b1 = _b1;
	b2 = _b2;
}

void
Biquad::configure (Biquad const& other)
{
	_a1 = other._a1;
	_a2 = other._a2;
	_b0 = other._b0;
	_b1 = other._b1;
	_b2 = other._b2;
}

void
Biquad::set_vicanek_poles (const double W0, const double Q, const double A)
{
	/* https://www.vicanek.de/articles/BiquadFits.pdf */
	const double Q2 = Q * Q;
	const double AA = A * A;
	const double p  = 1. / (4 * AA * Q2);

	_a2 = exp (-.5 * W0 / (A * Q));
	_a1 = p <= 1.
	          ? -2 * _a2 * cos (W0 * sqrt (1 - p))
	          : -2 * _a2 * cosh (W0 * sqrt (p - 1));
	_a2 = _a2 * _a2;
}

void
Biquad::calc_vicanek (const double W0, double& A0, double& A1, double& A2, double& phi0, double& phi1, double& phi2)
{
#define SQR(x) ((x) * (x))
	A0 = SQR (1. + _a1 + _a2);
	A1 = SQR (1. - _a1 + _a2);
	A2 = -4 * _a2;

	phi1 = SQR (sin (.5 * W0));
	phi0 = 1.0 - phi1;
	phi2 = 4 * phi0 * phi1;
#undef SQR
}

void
Biquad::compute (Type type, double freq, double Q, double gain)
{
	if (Q <= .001) {
		Q = 0.001;
	}
	if (freq <= 1.) {
		freq = 1.;
	}
	if (freq >= 0.4998 * _rate) {
		freq = 0.4998 * _rate;
	}

	/* Compute biquad filter settings.
	 * Based on 'Cookbook formulae for audio EQ biquad filter coefficents'
	 * by Robert Bristow-Johnson
	 */
	const double A  = pow (10.0, (gain / 40.0));
	const double W0 = (2.0 * M_PI * freq) / _rate;

	const double sinW0 = sin (W0);
	const double cosW0 = cos (W0);
	const double alpha = sinW0 / (2.0 * Q);
	const double beta  = sqrt (A) / Q;

	double _a0;
	double A0, A1, A2;
	double phi0, phi1, phi2;

	switch (type) {
		case LowPass:
			_b0 = (1.0 - cosW0) / 2.0;
			_b1 =  1.0 - cosW0;
			_b2 = (1.0 - cosW0) / 2.0;
			_a0 =  1.0 + alpha;
			_a1 = -2.0 * cosW0;
			_a2 =  1.0 - alpha;
			break;

		case HighPass:
			_b0 =  (1.0 + cosW0) / 2.0;
			_b1 = -(1.0 + cosW0);
			_b2 =  (1.0 + cosW0) / 2.0;
			_a0 =   1.0 + alpha;
			_a1 =  -2.0 * cosW0;
			_a2 =   1.0 - alpha;
			break;

		case BandPassSkirt: /* Constant skirt gain, peak gain = Q */
			_b0 =  sinW0 / 2.0;
			_b1 =  0.0;
			_b2 = -sinW0 / 2.0;
			_a0 =  1.0 + alpha;
			_a1 = -2.0 * cosW0;
			_a2 =  1.0 - alpha;
			break;

		case BandPass0dB: /* Constant 0 dB peak gain */
			_b0 =  alpha;
			_b1 =  0.0;
			_b2 = -alpha;
			_a0 =  1.0 + alpha;
			_a1 = -2.0 * cosW0;
			_a2 =  1.0 - alpha;
			break;

		case Notch:
			_b0 =  1.0;
			_b1 = -2.0 * cosW0;
			_b2 =  1.0;
			_a0 =  1.0 + alpha;
			_a1 = -2.0 * cosW0;
			_a2 =  1.0 - alpha;
			break;

		case AllPass:
			_b0 =  1.0 - alpha;
			_b1 = -2.0 * cosW0;
			_b2 =  1.0 + alpha;
			_a0 =  1.0 + alpha;
			_a1 = -2.0 * cosW0;
			_a2 =  1.0 - alpha;
			break;

		case Peaking:
			_b0 =  1.0 + (alpha * A);
			_b1 = -2.0 * cosW0;
			_b2 =  1.0 - (alpha * A);
			_a0 =  1.0 + (alpha / A);
			_a1 = -2.0 * cosW0;
			_a2 =  1.0 - (alpha / A);
			break;

		case LowShelf:
			_b0 =         A * ((A + 1) - ((A - 1) * cosW0) + (beta * sinW0));
			_b1 = (2.0 * A) * ((A - 1) - ((A + 1) * cosW0));
			_b2 =         A * ((A + 1) - ((A - 1) * cosW0) - (beta * sinW0));
			_a0 =              (A + 1) + ((A - 1) * cosW0) + (beta * sinW0);
			_a1 =      -2.0 * ((A - 1) + ((A + 1) * cosW0));
			_a2 =              (A + 1) + ((A - 1) * cosW0) - (beta * sinW0);
			break;

		case HighShelf:
			_b0 =          A * ((A + 1) + ((A - 1) * cosW0) + (beta * sinW0));
			_b1 = -(2.0 * A) * ((A - 1) + ((A + 1) * cosW0));
			_b2 =          A * ((A + 1) + ((A - 1) * cosW0) - (beta * sinW0));
			_a0 =               (A + 1) - ((A - 1) * cosW0) + (beta * sinW0);
			_a1 =        2.0 * ((A - 1) - ((A + 1) * cosW0));
			_a2 =               (A + 1) - ((A - 1) * cosW0) - (beta * sinW0);
			break;

		case MatchedHighPass:
			_a0 = 1.0;
			set_vicanek_poles (W0, Q);
			calc_vicanek (W0, A0, A1, A2, phi0, phi1, phi2);

			_b0 = sqrt (A0 * phi0 + A1 * phi1 + A2 * phi2) / (4 * phi1) * Q;
			_b1 = -2 * _b0;
			_b2 = _b0;
			break;

		case MatchedLowPass:
			_a0 = 1.0;
			set_vicanek_poles (W0, Q);
			calc_vicanek (W0, A0, A1, A2, phi0, phi1, phi2);
			{
				const double B0_2 = 1 + _a1 + _a2; // = sqrt (B0)
				const double B1   = ((A0 * phi0 + A1 * phi1 + A2 * phi2) * Q * Q - A0 * phi0) / phi1;

				_b0 = .5 * (B0_2 + sqrt (B1));
				_b1 = B0_2 - _b0;
				_b2 = 0;
			}
			break;

		case MatchedBandPass0dB: /* Constant 0 dB peak gain */
			_a0 = 1.0;
			set_vicanek_poles (W0, Q);
			{
				float fq  = 2 * freq / _rate;
				float fq2 = fq * fq;

				_b1 = -.5 * (1 - _a1 + _a2) * fq / Q / sqrt ((1 - fq2) * (1 - fq2) + fq2 / (Q * Q));
				_b0 = .5 * ((1 + _a1 + _a2) / (W0 * Q) - _b1);
				_b2 = -_b0 - _b1;
			}
			break;

		case MatchedPeaking:
			_a0 = 1.0;
			set_vicanek_poles (W0, Q, A);
			calc_vicanek (W0, A0, A1, A2, phi0, phi1, phi2);
			{
				const double AA   = A * A;
				const double AAAA = AA * AA;

				const double R1 = (phi0 * A0 + phi1 * A1 + phi2 * A2) * AAAA;
				const double R2 = (A1 - A0 + 4 * (phi0 - phi1) * A2) * AAAA;

				const double B0 = A0;
				const double B2 = (R1 - phi1 * R2 - B0) / (4 * phi1 * phi1);
				const double B1 = R2 + B0 + 4 * (phi1 - phi0) * B2;

				const double B0_2 = 1 + _a1 + _a2; // = sqrt (B0)

				_b1 = .5 * (B0_2 - sqrt (B1));

				const double w = B0_2 - _b1;

				_b0 = .5 * (w + sqrt (w * w + B2));
				_b2 = -B2 / (4 * _b0);
			}
			break;

		default:
			abort (); /*NOTREACHED*/
			break;
	}

	_b0 /= _a0;
	_b1 /= _a0;
	_b2 /= _a0;
	_a1 /= _a0;
	_a2 /= _a0;
}

float
Biquad::dB_at_freq (float freq) const
{
	const double W0 = (2.0 * M_PI * freq) / _rate;
	const float  c1 = cosf (W0);
	const float  s1 = sinf (W0);

	const float A = _b0 + _b2;
	const float B = _b0 - _b2;
	const float C = 1.0 + _a2;
	const float D = 1.0 - _a2;

	const float a = A * c1 + _b1;
	const float b = B * s1;
	const float c = C * c1 + _a1;
	const float d = D * s1;

#define SQUARE(x) ((x) * (x))
	float rv = 20.f * log10f (sqrtf ((SQUARE (a) + SQUARE (b)) * (SQUARE (c) + SQUARE (d))) / (SQUARE (c) + SQUARE (d)));
	if (!isfinite_local (rv)) {
		rv = 0;
	}
	return std::min (120.f, std::max (-120.f, rv));
}

/* ****************************************************************************/

FFTSpectrum::FFTSpectrum (uint32_t window_size, double rate)
	: hann_window (0)
{
	init (window_size, rate);
}

FFTSpectrum::~FFTSpectrum ()
{
	{
		PBD::Mutex::Lock lk (ARDOUR::fft_planner_lock);
		fftwf_destroy_plan (_fftplan);
	}
	fftwf_free (_fft_data_in);
	fftwf_free (_fft_data_out);
	free (_fft_power);
	free (hann_window);
}

void
FFTSpectrum::init (uint32_t window_size, double rate)
{
	assert (window_size > 0);
	PBD::Mutex::Lock lk (ARDOUR::fft_planner_lock);

	_fft_window_size  = window_size;
	_fft_data_size    = window_size / 2;
	_fft_freq_per_bin = rate / _fft_data_size / 2.f;

	_fft_data_in  = (float*)fftwf_malloc (sizeof (float) * _fft_window_size);
	_fft_data_out = (float*)fftwf_malloc (sizeof (float) * _fft_window_size);
	_fft_power    = (float*)malloc (sizeof (float) * _fft_data_size);

	reset ();

	_fftplan = fftwf_plan_r2r_1d (_fft_window_size, _fft_data_in, _fft_data_out, FFTW_R2HC, FFTW_MEASURE);

	hann_window = (float*)malloc (sizeof (float) * window_size);
	double sum  = 0.0;

	for (uint32_t i = 0; i < window_size; ++i) {
		hann_window[i] = 0.5f - (0.5f * (float)cos (2.0f * M_PI * (float)i / (float)(window_size)));
		sum += hann_window[i];
	}
	const double isum = 2.0 / sum;
	for (uint32_t i = 0; i < window_size; ++i) {
		hann_window[i] *= isum;
	}
}

void
FFTSpectrum::reset ()
{
	for (uint32_t i = 0; i < _fft_data_size; ++i) {
		_fft_power[i] = 0;
	}
	for (uint32_t i = 0; i < _fft_window_size; ++i) {
		_fft_data_out[i] = 0;
	}
}

void
FFTSpectrum::set_data_hann (float const* const data, uint32_t n_samples, uint32_t offset)
{
	assert (n_samples + offset <= _fft_window_size);
	for (uint32_t i = 0; i < n_samples; ++i) {
		_fft_data_in[i + offset] = data[i] * hann_window[i + offset];
	}
}

void
FFTSpectrum::execute ()
{
	fftwf_execute (_fftplan);

	_fft_power[0] = _fft_data_out[0] * _fft_data_out[0];

#define FRe (_fft_data_out[i])
#define FIm (_fft_data_out[_fft_window_size - i])
	for (uint32_t i = 1; i < _fft_data_size - 1; ++i) {
		_fft_power[i] = (FRe * FRe) + (FIm * FIm);
		//_fft_phase[i] = atan2f (FIm, FRe);
	}
#undef FRe
#undef FIm
}

float
FFTSpectrum::power_at_bin (const uint32_t b, const float gain, bool pink) const
{
	assert (b < _fft_data_size);
	const float a = _fft_power[b] * gain * (pink ? b : 1.f);
	return a > 1e-12 ? 10.0 * fast_log10 (a) : -INFINITY;
}

/* ****************************************************************************/

PerceptualAnalyzer::Trace::Trace (int size)
	: _valid (false)
{
	_data = new float [size];
}

PerceptualAnalyzer::Trace::~Trace ()
{
	delete[] _data;
}

PerceptualAnalyzer::PerceptualAnalyzer (double sample_rate, int ipsize)
	: _ipsize (ipsize)
	, _icount (0)
	, _fftplan (0)
	, _fsamp (sample_rate)
	, _wfact (0.9f)
	, _speed (1.0f)
{
	_ipdata = new float [ipsize];
	_warped = (float *) fftwf_malloc ((_fftlen + 1) * sizeof (float));
	_trdata = (fftwf_complex *) fftwf_malloc ((_fftlen / 2 + 9) * sizeof (fftwf_complex));
	_power = new Trace (_fftlen + 1);
	_peakp = new Trace (_fftlen + 1);

	init ();
}

PerceptualAnalyzer::~PerceptualAnalyzer ()
{
	if (_fftplan) {
		PBD::Mutex::Lock lk (ARDOUR::fft_planner_lock);
		fftwf_destroy_plan (_fftplan);
	}
	delete _power;
	delete _peakp;
	fftwf_free (_trdata);
	fftwf_free (_warped);
	delete[] _ipdata;
}

void
PerceptualAnalyzer::init ()
{
	PBD::Mutex::Lock lk (ARDOUR::fft_planner_lock);
	if (_fftplan) {
		fftwf_destroy_plan (_fftplan);
	}
	_fftplan = fftwf_plan_dft_r2c_1d (_fftlen, _warped, _trdata + 4, FFTW_ESTIMATE);
	set_wfact (_wfact);
	set_speed (_speed);
}

void
PerceptualAnalyzer::set_wfact (Warp warp)
{
	float wfact;
	switch (warp) {
		case Bark:
			wfact = 0.8517f * sqrtf (atanf (65.83e-6f * _fsamp)) - 0.1916f;
			break;
		case Medium:
			wfact = 0.90;
			break;
		case High:
			wfact = 0.95;
			break;
	}
	set_wfact (wfact);
}

void
PerceptualAnalyzer::set_wfact (float wfact)
{
	_wfact = wfact;

	reset ();

	for (int i = 0; i <= _fftlen; ++i) {
		const double f = 0.5 * i / _fftlen;
		_fscale [i] = warp_freq (-wfact, f);
	}
	for (int i = 1; i < _fftlen; ++i) {
		_bwcorr [i] = 30.0f * (_fscale [i + 1] - _fscale [i - 1]) / _fscale [i];
	}

	_bwcorr [0]       = _bwcorr [1];
	_bwcorr [_fftlen] = _bwcorr [_fftlen - 1];
}

void
PerceptualAnalyzer::set_speed (Speed speed)
{
	switch (speed) {
		case Noise:
			_speed = 20.0;
			break;
		case Slow:
			_speed = 2.0;
			break;
		case Moderate:
			_speed = 0.2;
			break;
		case Fast:
			_speed = 0.08;
			break;
		case Rapid:
			_speed = 0.03;
			break;
	}
}

void
PerceptualAnalyzer::set_speed (float speed)
{
	_speed = speed;
}

void
PerceptualAnalyzer::reset ()
{
	_power->_valid = false;
	_peakp->_valid = false;
	_peakp->_count = 0;
	::memset (_warped, 0, (_fftlen + 1) * sizeof (float));
	::memset (_power->_data,  0, (_fftlen + 1) * sizeof (float));
	::memset (_peakp->_data,  0, (_fftlen + 1) * sizeof (float));
}

float
PerceptualAnalyzer::conv0 (fftwf_complex *v)
{
	float x, y;
	x =  v [0][0]
	    - 0.677014f * (v [-1][0] + v [1][0])
	    + 0.195602f * (v [-2][0] + v [2][0])
	    - 0.019420f * (v [-3][0] + v [3][0])
	    + 0.000741f * (v [-4][0] + v [4][0]);
	y =  v [0][1]
	    - 0.677014f * (v [-1][1] + v [1][1])
	    + 0.195602f * (v [-2][1] + v [2][1])
	    - 0.019420f * (v [-3][1] + v [3][1])
	    + 0.000741f * (v [-4][1] + v [4][1]);
	return x * x + y * y;
}

float PerceptualAnalyzer::conv1 (fftwf_complex *v)
{
	float x, y;
	x =   0.908040f * (v [ 0][0] - v [1][0])
	    - 0.409037f * (v [-1][0] - v [2][0])
	    + 0.071556f * (v [-2][0] - v [3][0])
	    - 0.004085f * (v [-3][0] - v [4][0]);
	y =   0.908040f * (v [ 0][1] - v [1][1])
	    - 0.409037f * (v [-1][1] - v [2][1])
	    + 0.071556f * (v [-2][1] - v [3][1])
	    - 0.004085f * (v [-3][1] - v [4][1]);
	return x * x + y * y;
}

void
PerceptualAnalyzer::process (int iplen, ProcessMode mode)
{
	int    i, j, k, l, n;
	float  a, b, c, d, m, p, s, w, z;
	float  *p1, *p2;

	w = -_wfact;
	l = _fftlen / 2;

	for (k = 0; k < iplen; k += l) {
		p1 = _ipdata + _icount;
		_icount += l;
		if (_icount == _ipsize) {
			_icount = 0;
		}

		for (j = 0; j < l; j += 4) {
			a = _warped [0];
			b = *p1++ + 1e-20f;
			c = *p1++ - 1e-20f;
			d = *p1++ + 1e-20f;
			_warped [0] = z = *p1++ - 1e-20f;

			for (i = 0; i < _fftlen; i += 4) {
				s = _warped [i + 1];
				a += w * (b - s);
				b += w * (c - a);
				c += w * (d - b);
				_warped [i + 1] = z = d + w * (z - c);
				d = s;
				s = _warped [i + 2];
				d += w * (a - s);
				a += w * (b - d);
				b += w * (c - a);
				_warped [i + 2] = z = c + w * (z - b);
				c = s;
				s = _warped [i + 3];
				c += w * (d - s);
				d += w * (a - c);
				a += w * (b - d);
				_warped [i + 3] = z = b + w * (z - a);
				b = s;
				s = _warped [i + 4];
				b += w * (c - s);
				c += w * (d - b);
				d += w * (a - c);
				_warped [i + 4] = z = a + w * (z - d);
				a = s;
			}
		}

		fftwf_execute (_fftplan);

		for (i = 1; i <= 4; i++) {
			_trdata [4 - i][0]     =  _trdata [4 + i][0];
			_trdata [4 - i][1]     = -_trdata [4 + i][1];
			_trdata [4 + l + i][0] =  _trdata [4 + l - i][0];
			_trdata [4 + l + i][1] = -_trdata [4 + l - i][1];
		}

		a = 1.0f - powf (0.1f, l / (_fsamp * _speed));
		b = 4.0f / ((float)_fftlen * (float)_fftlen);
		s = 0;
		m = 0;
		p1 = _power->_data;

		for (i = 0; i < l; i++) {
			p = b * conv0 (_trdata + 4 + i) + 1e-20f;
			if (m < p) {
				m = p;
			}
			s += p;
			*p1 += a * (p - *p1);
			p1++;
			p = b * conv1 (_trdata + 4 + i) + 1e-20f;
			if (m < p) {
				m = p;
			}
			s += p;
			*p1 += a * (p - *p1);
			p1++;
		}

		p = b * conv0 (_trdata + 4 + i) + 1e-20f;
		s += p;
		*p1 += a * (p - *p1);
		_power->_valid = true;

		if (_pmax < m) {
			_pmax = m;
		} else {
			_pmax *= 0.95f;
		}

		if (mode == MM_PEAK) {
			p1 = _power->_data;
			p2 = _peakp->_data;
			for (i = 0; i <= 2 * l; i++) {
				if (p2 [i] < p1 [i]) p2 [i] = p1 [i];
			}
			_peakp->_valid = true;
		} else if (mode == MM_AVER) {
			p1 = _power->_data;
			p2 = _peakp->_data;
			n = _peakp->_count;
			a = n;
			b = a + 1;
			for (i = 0; i <= 2 * l; i++) {
				p2 [i] = (a * p2 [i] + p1 [i]) / b;
			}
			if (n < 1000000) _peakp->_count = n + 1;
			_peakp->_valid = true;
		}
	}
}

double
PerceptualAnalyzer::warp_freq (double w, double f)
{
	f *= 2 * M_PI;
	return fabs (atan2 ((1 - w * w) * sin (f), (1 + w * w) * cos (f) - 2 * w) / (2 * M_PI));
}

float
PerceptualAnalyzer::freq_at_bin (const uint32_t bin) const
{
	assert (bin <= _fftlen);
	return _fscale [bin] * _fsamp;
}

float
PerceptualAnalyzer::power_at_bin (const uint32_t b, float gain, bool pink) const
{
	assert (b <= _fftlen);
	if (!pink) {
		return 10.f * log10f (_power->_data[b] + 1e-30);
	} else {
		/* proportional */
		return 10.f * log10f ((_power->_data[b] + 1e-30) / _bwcorr[b]);
	}
}

/* ****************************************************************************/
StereoCorrelation::StereoCorrelation (float samplerate, float lp_freq, float tc_corr)
{
	_w1 = 6.28f * lp_freq / samplerate;
	_w2 = 1.f / (tc_corr * samplerate);
	reset ();
}

void
StereoCorrelation::reset ()
{
	_zl  = 0;
	_zr  = 0;
	_zlr = 0;
	_zll = 0;
	_zrr = 0;
}

float
StereoCorrelation::read () const
{
	return _zlr / sqrtf (_zll * _zrr + 1e-10f);
}

void
StereoCorrelation::process (float const* pl, float const* pr, uint32_t n)
{
	float zl, zr, zlr, zll, zrr;

	zl  = _zl;
	zr  = _zr;
	zlr = _zlr;
	zll = _zll;
	zrr = _zrr;
	while (n--) {
		zl += _w1 * (*pl++ - zl) + 1e-20f;
		zr += _w1 * (*pr++ - zr) + 1e-20f;
		zlr += _w2 * (zl * zr - zlr);
		zll += _w2 * (zl * zl - zll);
		zrr += _w2 * (zr * zr - zrr);
	}

	if (!isfinite (zl)) {
		zl = 0;
	}
	if (!isfinite (zr)) {
		zr = 0;
	}
	if (!isfinite (zlr)) {
		zlr = 0;
	}
	if (!isfinite (zll)) {
		zll = 0;
	}
	if (!isfinite (zrr)) {
		zrr = 0;
	}

	_zl  = zl;
	_zr  = zr;
	_zlr = zlr + 1e-10f;
	_zll = zll + 1e-10f;
	_zrr = zrr + 1e-10f;
}

/* ****************************************************************************/

Generator::Generator ()
	: _type (UniformWhiteNoise)
	, _rseed (1)
{
	set_type (UniformWhiteNoise);
}

void
Generator::set_type (Generator::Type t)
{
	_type = t;
	_b0 = _b1 = _b2 = _b3 = _b4 = _b5 = _b6 = 0;
	_pass = false;
	_rn = 0;
}

void
Generator::run (float* data, const uint32_t n_samples)
{
	switch (_type) {
		default:
		case UniformWhiteNoise:
			for (uint32_t i = 0; i < n_samples; ++i) {
				data[i] = randf ();
			}
			break;
		case GaussianWhiteNoise:
			for (uint32_t i = 0; i < n_samples; ++i) {
				data[i] = 0.7079f * grandf ();
			}
			break;
		case PinkNoise:
			for (uint32_t i = 0; i < n_samples; ++i) {
				const float white = .39572f * randf ();
				_b0 = .99886f * _b0 + white * .0555179f;
				_b1 = .99332f * _b1 + white * .0750759f;
				_b2 = .96900f * _b2 + white * .1538520f;
				_b3 = .86650f * _b3 + white * .3104856f;
				_b4 = .55000f * _b4 + white * .5329522f;
				_b5 = -.7616f * _b5 - white * .0168980f;
				data[i] = _b0 + _b1 + _b2 + _b3 + _b4 + _b5 + _b6 + white * 0.5362f;
				_b6 = white * 0.115926f;
			}
			break;
	}
}

inline uint32_t
Generator::randi ()
{
	// 31bit Park-Miller-Carta Pseudo-Random Number Generator
	uint32_t hi, lo;
	lo = 16807 * (_rseed & 0xffff);
	hi = 16807 * (_rseed >> 16);
	lo += (hi & 0x7fff) << 16;
	lo += hi >> 15;
	lo = (lo & 0x7fffffff) + (lo >> 31);
	return (_rseed = lo);
}

inline float
Generator::grandf ()
{
	float x1, x2, r;

	if (_pass) {
		_pass = false;
		return _rn;
	}

	do {
		x1 = randf ();
		x2 = randf ();
		r  = x1 * x1 + x2 * x2;
	} while ((r >= 1.0f) || (r < 1e-22f));

	r = sqrtf (-2.f * logf (r) / r);

	_pass = true;
	_rn   = r * x2;
	return r * x1;
}
