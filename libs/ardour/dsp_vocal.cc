// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <vector>

#include "ardour/ardour.h"
#include "ardour/dsp_filter.h"
#include "ardour/dsp_vocal.h"

using namespace ARDOUR::DSP;

namespace {

float
limited (float value, float upper)
{
	return std::isfinite (value) ? std::min (upper, std::max (0.f, value)) : 0.f;
}

// The model data is owned by the caller only for the duration of load().
// Reject incompatible or unbounded values before updating the running model.
bool
check_model (DspShm& data, size_t count)
{
	if (data.size () != count) {
		return false;
	}
	float const* p = data.to_float (0);
	for (size_t i = 0; i < count; ++i) {
		if (!std::isfinite (p[i]) || std::abs (p[i]) > 32.f) {
			return false;
		}
	}
	return true;
}

// Keep the causal detector's projections in separate instantiations so
// sharing a second call site does not change rounding in older sessions.
template <size_t In, size_t Out, size_t Taps = 1, bool Causal = false>
struct Affine {
	typedef std::array<float, In>  Input;
	typedef std::array<float, Out> Output;

	Output weights[Taps][In];
	Output bias;

	static constexpr size_t count = (Taps * In + 1) * Out;

	void load (float const*& p)
	{
		for (auto& tap : weights) {
			for (auto& w : tap) {
				std::copy_n (p, Out, w.begin ());
				p += Out;
			}
		}
		std::copy_n (p, Out, bias.begin ());
		p += Out;
	}

	void add (Output& dst, Input const& src, size_t tap = 0) const
	{
		for (size_t i = 0; i < In; ++i) {
			for (size_t j = 0; j < Out; ++j) {
				dst[j] += src[i] * weights[tap][i][j];
			}
		}
	}

	Output map (Input const& src) const
	{
		Output result = bias;
		add (result, src);
		return result;
	}
};

// One centered three-tap layer. Streaming the center tap as a delayed skip
// keeps time alignment independent of the host's callback boundaries.
// Keep the legacy and subframe filters in separate instantiations. Sharing
// their inner loop changes inlining and floating point contraction on arm64.
template <size_t Width, size_t Bands, bool Fine = false>
struct TimeLayer : Affine<Width, Width, 3> {
	typedef std::array<float, Width> Point;
	typedef std::array<Point, Bands> Row;
	std::vector<Row> history;
	size_t dilation;

	void init (size_t d)
	{
		dilation = d;
		history.resize (d * 2 + 1);
	}

	void clear () { std::fill (history.begin (), history.end (), Row {}); }

	// Centered filters delay the residual path. A causal filter uses the
	// current row and extends its first (silent) frame into the past.
	template <bool Causal = false>
	void push (Row& v, uint64_t frame)
	{
		if constexpr (Causal) {
			if (!frame) {
				std::fill (history.begin (), history.end (), v);
			}
		}
		size_t const i = frame % history.size ();
		Row const&   a = history[(i + 1) % history.size ()];
		Row const&   b = history[(i + 1 + dilation) % history.size ()];
		history[i] = v;
		for (size_t k = 0; k < Bands; ++k) {
			Point out = this->bias;
			this->add (out, a[k], 0);
			this->add (out, b[k], 1);
			this->add (out, v[k], 2);
			for (size_t j = 0; j < Width; ++j) {
				v[k][j] = (Causal ? v[k][j] : b[k][j]) + std::tanh (out[j]);
			}
		}
	}
};

} // namespace

// Eight-sample stereo statistics drive one common gain. No audio or gain
// trajectory is stored in the parameters. Output gains are interpolated at
// the centers of the measurement blocks.
struct TransientGain::State {
	enum { Hop = 8, Delay = 3072, Width = 16 };
	typedef TimeLayer<Width, 1> Layer;

	Affine<12, Width> start;
	std::array<Layer, 9> layers;
	Affine<Width, 1> end;
	uint64_t clock;
	float input[2][Delay];
	float boost[Delay];
	float last;
	size_t lookahead;
	bool ready;

	State () : lookahead (0), ready (false)
	{
		size_t const distance[] = { 1, 2, 4, 8, 16, 32, 64, 96, 144 };
		for (size_t i = 0; i < layers.size (); ++i) {
			layers[i].init (distance[i]);
			lookahead += Hop * distance[i];
		}
		assert (lookahead + 3 * Hop < Delay);
		reset ();
	}

	void reset ()
	{
		clock = 0;
		last  = 0;
		std::memset (input, 0, sizeof input);
		std::memset (boost, 0, sizeof boost);
		for (auto& layer : layers) {
			layer.clear ();
		}
	}

	bool load (DspShm& model)
	{
		if (!check_model (model, start.count + layers.size () * Layer::count + end.count)) {
			return false;
		}
		float const* p = model.to_float (0);
		start.load (p);
		for (auto& layer : layers) {
			layer.load (p);
		}
		end.load (p);
		ready = true;
		reset ();
		return true;
	}

	void measure ()
	{
		size_t const pos = (clock - Hop) % Delay;
		std::array<float, 12> f {};
		for (int i = 0; i < Hop; ++i) {
			float const l = input[0][pos + i];
			float const r = input[1][pos + i];
			float const m = (l + r) * .5f;
			f[0] = std::max (f[0], std::max (std::abs (l), std::abs (r)));
			f[1] += l * l + r * r;
			f[2] += std::min (std::abs (l), std::abs (r));
			f[4] += m * m;
			f[6] += std::abs (l);
			f[7] += std::abs (r);
			f[8] = std::max (f[8], std::abs (m));
			f[9] += (l - r) * (l - r);
			f[10] += l * l * l * l + r * r * r * r;
			f[11] += (std::abs (l) > .63f) + (std::abs (r) > .63f);
			for (int ch = 0; ch < 2; ++ch) {
				float const* x = input[ch] + pos + i;
				if (i > 0) {
					float const d = x[0] - x[-1];
					f[3] += d * d;
					if (i > 1) {
						float const d2 = d - (x[-1] - x[-2]);
						f[5] += d2 * d2;
					}
				}
			}
		}
		f[1] = std::sqrt (f[1] / (2 * Hop));
		f[2] /= Hop;
		f[3] = std::sqrt (f[3] / (2 * (Hop - 1)));
		f[4] = std::sqrt (f[4] / Hop);
		f[5] = std::sqrt (f[5] / (2 * (Hop - 2)));
		f[6] /= Hop;
		f[7] /= Hop;
		f[9] = std::sqrt (f[9] / Hop);
		f[10] /= 2 * Hop;
		f[11] /= 2 * Hop;

		Layer::Row state;
		state[0] = start.map (f);
		for (auto& v : state[0]) {
			v = std::tanh (v);
		}
		for (auto& layer : layers) {
			layer.push (state, clock / Hop - 1);
		}

		float const logit = end.map (state[0])[0] * 3.f;
		float const gain = limited (std::log1p (std::exp (std::min (logit, 24.f))) / 30.f, .8f);
		size_t const first = (pos + Delay - lookahead - Hop / 2) % Delay;
		for (size_t i = 0; i < Hop; ++i) {
			boost[(first + i) % Delay] = last + (gain - last) * ((i + .5f) / Hop);
		}
		last = gain;
	}
};

TransientGain::TransientGain () : _state (new State) {}
TransientGain::~TransientGain () = default;

bool
TransientGain::load (DspShm& model)
{
	return _state->load (model);
}

void
TransientGain::reset ()
{
	_state->reset ();
}

template <class State>
static void
transient_process (State& s, float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount)
{
	amount = limited (amount, 2.f);
	for (uint32_t i = 0; i < count; ++i) {
		size_t const j = s.clock % State::Delay;
		float const  g = 1.f + amount * s.boost[j];
		float const  l = s.input[0][j];
		float const  r = s.input[1][j];
		s.input[0][j] = left[i];
		s.input[1][j] = right[i];
		out_l[i] = l * g;
		out_r[i] = r * g;
		if (++s.clock % State::Hop == 0 && s.ready) {
			s.measure ();
		}
	}
}

void
TransientGain::process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount)
{
	transient_process (*_state, left, right, out_l, out_r, count, amount);
}

// Measure relative peaks and spectral balance on the input. The model
// operates at 750 Hz and has no transport or file-position input.
namespace ARDOUR { namespace DSP {

// Retain the per-block inputs until the corresponding history prediction
// becomes available. The second detector predicts four small changes to
// the existing gain ramp instead of predicting the absolute level again.
struct SubframeDetector {
	using Layer = TimeLayer<48, 1>;
	using Measurement = std::array<double, 8>;
	using Gains = std::array<float, 4>;
	enum { Stride = 16, Ahead = 1 + 2 + 4 + 4 };

	Affine<224, 48> start;
	std::array<Layer, 4> layers;
	Affine<48, 4> end;
	std::array<std::array<float, 160>, 32> blocks;
	std::array<float, Ahead + 2> coarse;
	std::array<Measurement, 4> detail;

	static constexpr size_t count = decltype (start)::count + 4 * Layer::count + decltype (end)::count;

	SubframeDetector ()
	{
		for (size_t i = 0; i < layers.size (); ++i) {
			layers[i].init (1u << std::min (i, size_t (2)));
		}
	}

	void clear ()
	{
		blocks.fill ({});
		coarse.fill (0.f);
		detail.fill ({});
		for (auto& v : layers) {
			v.clear ();
		}
	}

	void load (float const*& weights)
	{
		start.load (weights);
		for (auto& v : layers) {
			v.load (weights);
		}
		end.load (weights);
	}

	void accumulate (size_t i, double x, double side, double dx, double low, double hot, double peak)
	{
		Measurement& d = detail[i / Stride];
		d[0] += x * x;
		d[1] += side * side;
		d[2] += dx * dx;
		d[3] += low * low;
		d[4] = std::max (d[4], x * x);
		d[5] += x * x * x * x;
		d[6] += hot;
		d[7] += peak;
	}

	Gains predict (uint64_t frame, std::array<float, 128> const& features,
	               std::array<float, 64> const& hidden, float gain)
	{
		constexpr double n = 2. * Stride;
		constexpr double divisor[] = { .07 * n, .015 * n, .01 * n, .017 * n, .48, .015 * n, .012 * n, .005 * n };
		auto& block = blocks[frame % blocks.size ()];
		std::copy (features.begin (), features.end (), block.begin ());
		auto dst = block.begin () + features.size ();
		for (auto& d : detail) {
			for (size_t j = 0; j < d.size (); ++j) {
				*dst++ = std::log1p (15. * d[j] / divisor[j]) / 1.62;
			}
			d.fill (0.);
		}
		// HistoryTransientGain has 31 blocks of lookahead.
		auto const& source = blocks[(frame + 1) % blocks.size ()];
		decltype (start)::Input input;
		std::copy (source.begin (), source.end (), input.begin ());
		for (size_t i = 0; i < hidden.size (); ++i) {
			input[source.size () + i] = hidden[i] * .4f;
		}
		Layer::Row state;
		state[0] = start.map (input);
		for (auto& v : state[0]) {
			v = std::tanh (v);
		}
		for (auto& layer : layers) {
			layer.push (state, frame);
		}
		auto const residual = end.map (state[0]);
		coarse[frame % coarse.size ()] = gain;
		const float left   = coarse[(frame + 1) % coarse.size ()];
		const float center = coarse[(frame + 2) % coarse.size ()];
		const float right  = coarse[(frame + 3) % coarse.size ()];
		Gains result {{
			.375f * left + .625f * center, .125f * left + .875f * center,
			.875f * center + .125f * right, .625f * center + .375f * right
		}};
		for (size_t i = 0; i < result.size (); ++i) {
			result[i] = limited (result[i] + .35f * std::tanh (residual[i]) * (result[i] + .002f), 1.62f);
		}
		return result;
	}
};

struct NoSubframes {};

template <size_t Width, bool History, bool Subframes = false>
struct TransientDetector {
	enum { Hop = 64, Delay = 3072, Hold = 300, Lookahead = 31 * Hop };
	typedef TimeLayer<Width, 1, Subframes> Layer;
	typedef std::array<double, 12> Statistics;
	typedef Affine<History ? 128 : 68, Width> Projection;

	Projection start;
	std::array<Layer, 5> layers;
	Affine<Width, 1> end;
	uint64_t clock;
	float input[2][Delay];
	float boost[Delay];
	float last;
	bool ready;

	std::array<double, Hold> peaks;
	std::array<Statistics, 4> smoothed;
	double decay[4];
	std::array<Statistics, History ? 4 : 0> long_average;
	std::array<double, History ? 4 : 0> long_decay;
	double low[2], previous[2], difference[2];
	typename std::conditional<Subframes, SubframeDetector, NoSubframes>::type sub;

	TransientDetector () : ready (false)
	{
		static_assert (Lookahead + 3 * Hop < Delay, "Transient detector exceeds the available latency");
		static_assert (!Subframes || (History && Width == 64 &&
		               Lookahead + (SubframeDetector::Ahead + 2) * Hop < Delay), "Invalid refinement configuration");
		for (size_t i = 0; i < layers.size (); ++i) {
			layers[i].init (1u << i);
		}
		double const ms[] = { 20., 160., 650., 3200. };
		for (size_t i = 0; i < smoothed.size (); ++i) {
			decay[i] = std::exp (-double (Hop) / (48. * ms[i]));
		}
		double const seconds[] = { 9., 22., 37., 75. };
		for (size_t i = 0; i < long_average.size (); ++i) {
			long_decay[i] = std::exp (-double (Hop) / (48000. * seconds[i]));
		}
		reset ();
	}

	void reset ()
	{
		clock = 0;
		last = 0;
		std::memset (input, 0, sizeof input);
		std::memset (boost, 0, sizeof boost);
		for (auto& layer : layers) {
			layer.clear ();
		}
		peaks.fill (0.);
		smoothed.fill (Statistics {});
		long_average.fill (Statistics {});
		if constexpr (Subframes) {
			sub.clear ();
		}
		for (size_t ch = 0; ch < 2; ++ch) {
			low[ch] = previous[ch] = difference[ch] = 0.;
		}
	}

	bool load (DspShm& model)
	{
		constexpr size_t extra = Subframes ? SubframeDetector::count : 0;
		if (!check_model (model, start.count + layers.size () * Layer::count + end.count + extra)) {
			return false;
		}
		float const* p = model.to_float (0);
		start.load (p);
		for (auto& layer : layers) {
			layer.load (p);
		}
		end.load (p);
		if constexpr (Subframes) {
			sub.load (p);
		}
		ready = true;
		reset ();
		return true;
	}

	static double fraction (double level, double threshold, double range)
	{
		double const a = std::max (0., std::min (1., (level - threshold) / range));
		return a * a * (3. - 2. * a);
	}

	Statistics statistics (size_t pos, uint64_t frame, Statistics& absolute)
	{
		// Normalize against a trailing 400 ms peak, with a floor so that
		// low-level signals retain their absolute level.
		double peak = 0.;
		for (size_t i = 0; i < Hop; ++i) {
			peak = std::max (peak, double (std::max (std::abs (input[0][pos + i]), std::abs (input[1][pos + i]))));
		}
		peaks[frame % Hold] = peak;
		double const ceiling = std::max (.7, *std::max_element (peaks.begin (), peaks.end ()));
		double const scale = 1. / ceiling;
		Statistics result {};
		for (size_t i = 0; i < Hop; ++i) {
			double const l = input[0][pos + i];
			double const r = input[1][pos + i];
			double const mid = (l + r) * .5;
			double const side = (l - r) * .5;
			result[1] += 2. * mid * mid;
			result[2] += 2. * side * side;
			for (size_t ch = 0; ch < 2; ++ch) {
				double const x = input[ch][pos + i];
				double const dx = x - previous[ch];
				double const ddx = dx - difference[ch];
				previous[ch] = x;
				difference[ch] = dx;
				low[ch] += .032 * (x - low[ch]);
				result[0] += x * x;
				result[3] += low[ch] * low[ch];
				result[4] += dx * dx;
				result[5] += ddx * ddx;
				result[7] += x * x * x * x;
				double const level = std::abs (x) * scale;
				result[8] += fraction (level, .5, .2);
				result[9] += fraction (level, .7, .2);
				result[10] += fraction (level, .9, .075);
				result[11] += fraction (level, .977, .023);
				if constexpr (History) {
					const double amplitude = std::abs (x);
					const double hot = fraction (amplitude, .9, .08);
					const double peak_fraction = fraction (amplitude, .985, .0149);
					absolute[9] += hot;
					absolute[10] += peak_fraction;
					absolute[11] += fraction (amplitude, .9999, .0001);
					if constexpr (Subframes) {
						sub.accumulate (i, x, side, dx, low[ch], hot, peak_fraction);
					}
				}
			}
		}
		if constexpr (History) {
			// Absolute measurements survive normalization by the trailing
			// peak. Reuse the sums before scaling them for the first bank.
			absolute[0] = result[0] / (2. * Hop * .07);
			absolute[1] = result[2] / (2. * Hop * .015);
			absolute[2] = result[4] / (2. * Hop * .01);
			absolute[3] = result[3] / (2. * Hop * .017);
			absolute[4] = result[7] / (2. * Hop * .015);
			absolute[5] = peak * peak / .48;
			absolute[6] = fraction (peak, .7, .2) / .35;
			absolute[7] = fraction (peak, .9, .08) / .15;
			absolute[8] = fraction (peak, .982, .017) / .06;
			absolute[9] /= 2. * Hop * .012;
			absolute[10] /= 2. * Hop * .005;
			absolute[11] /= 2. * Hop * .004;
		}
		for (size_t j = 0; j < result.size (); ++j) {
			result[j] /= 2. * Hop;
			if (j < 8) {
				result[j] *= scale * scale;
			}
		}
		result[6] = peak * peak * scale * scale;
		result[7] *= scale * scale;
		return result;
	}

	void measure ()
	{
		size_t const pos = (clock - Hop) % Delay;
		uint64_t const frame = clock / Hop - 1;
		Statistics absolute {};
		Statistics const raw = statistics (pos, frame, absolute);
		double const norm[] = { .07, .06, .015, .017, .01, .01, .5, .015 };
		typename Projection::Input features;
		for (size_t j = 0; j < 8; ++j) {
			double const power = raw[j] / norm[j];
			features[j] = std::sqrt (power);
			features[12 + j] = .36 * std::log (power + .001);
		}
		for (size_t j = 8; j < 12; ++j) {
			features[j] = 3. * std::sqrt (raw[j]);
		}
		for (size_t k = 0; k < smoothed.size (); ++k) {
			Statistics& avg = smoothed[k];
			for (size_t j = 0; j < avg.size (); ++j) {
				avg[j] = decay[k] * avg[j] + (1. - decay[k]) * raw[j];
				features[20 + 12 * k + j] = j < 8 ? .36 * std::log (avg[j] / norm[j] + .001) : 4. * std::sqrt (avg[j]);
			}
		}
		if constexpr (History) {
			for (size_t j = 0; j < absolute.size (); ++j) {
				features[68 + j] = std::log1p (15. * absolute[j]) / 1.62;
				for (size_t k = 0; k < long_average.size (); ++k) {
					double& value = long_average[k][j];
					value = long_decay[k] * value + (1. - long_decay[k]) * absolute[j];
					features[80 + 12 * k + j] = std::log1p (15. * value) / 1.62;
				}
			}
		}
		typename Layer::Row state;
		state[0] = start.map (features);
		for (auto& v : state[0]) {
			v = std::tanh (v);
		}
		for (auto& layer : layers) {
			layer.push (state, frame);
		}
		float const logit = end.map (state[0])[0] * 2.f;
		constexpr float max_gain = History ? 1.62f : 1.5f;
		float const gain = limited (.1f * std::log1p (std::exp (std::min (logit, 10.f * max_gain))), max_gain);
		if constexpr (Subframes) {
			auto const refined = sub.predict (frame, features, state[0], gain);
			constexpr size_t stride = SubframeDetector::Stride;
			constexpr size_t lead = Lookahead + SubframeDetector::Ahead * Hop + stride / 2;
			size_t j = (pos + Delay - lead) % Delay;
			for (float target : refined) {
				for (size_t i = 0; i < stride; ++i) {
					boost[j] = last + (target - last) * ((i + .5f) / stride);
					j = (j + 1) % Delay;
				}
				last = target;
			}
			return;
		}
		size_t const first = (pos + Delay - Lookahead - Hop / 2) % Delay;
		for (size_t i = 0; i < Hop; ++i) {
			boost[(first + i) % Delay] = last + (gain - last) * ((i + .5f) / Hop);
		}
		last = gain;
	}
};

}} // namespace ARDOUR::DSP

struct AdaptiveTransientGain::State : TransientDetector<24, false> {};
struct HistoryTransientGain::State : TransientDetector<64, true> {};
struct SubframeTransientGain::State : TransientDetector<64, true, true> {};

struct SampleTransientGain::State : TransientDetector<64, true, true> {
	using Base = TransientDetector<64, true, true>;
	using Layer = TimeLayer<32, 1, true>;
	enum { Group = 4, Layers = 6, Radius = 8, Window = 2 * Radius + 1 };
	static constexpr size_t lead = Lookahead + SubframeDetector::Ahead * Hop + SubframeDetector::Stride / 2;
	static constexpr size_t offset = Group * ((1u << Layers) - 1) + Radius;
	static_assert (Hop + lead + offset < Delay, "Sample refinement exceeds the detector latency");
	static_assert (Hop % Group == 0 && lead % Group == 0, "Misaligned detector group");

	Affine<8 * Group, 32> project;
	std::array<Layer, Layers> temporal;
	Affine<32, Group> detail;
	std::array<float, Window> changes {};
	float last_l = 0.f, last_r = 0.f;
	double sum = 0.;

	State ()
	{
		for (size_t i = 0; i < temporal.size (); ++i) {
			temporal[i].init (1u << i);
		}
	}

	void reset ()
	{
		Base::reset ();
		last_l = last_r = 0.f;
		sum = 0.;
		changes.fill (0.f);
		for (auto& layer : temporal) {
			layer.clear ();
		}
	}

	bool load (DspShm& envelope, DspShm& data)
	{
		if (!check_model (data, project.count + Layers * Layer::count + detail.count) || !Base::load (envelope)) {
			return false;
		}
		float const* p = data.to_float (0);
		project.load (p);
		for (auto& layer : temporal) {
			layer.load (p);
		}
		detail.load (p);
		reset ();
		return true;
	}

	void refine (size_t pos, uint64_t frame)
	{
		decltype (project)::Input features;
		float* dst = features.data ();
		for (size_t i = 0; i < Group; ++i) {
			const float l = input[0][pos + i];
			const float r = input[1][pos + i];
			const float peak = std::max (std::abs (l), std::abs (r));
			*dst++ = l;
			*dst++ = r;
			*dst++ = .5f * std::abs (l + r);
			*dst++ = std::abs (l - r);
			*dst++ = std::abs (l - last_l) + std::abs (r - last_r);
			*dst++ = peak;
			*dst++ = peak * peak;
			*dst++ = boost[pos + i];
			last_l = l;
			last_r = r;
		}

		Layer::Row state;
		state[0] = project.map (features);
		for (auto& v : state[0]) {
			v = std::tanh (v);
		}
		// Each centered layer needs a future input. Only pass completed
		// rows to the next layer, including after a transport reset.
		for (auto& layer : temporal) {
			layer.push (state, frame);
			if (frame < layer.dilation) {
				return;
			}
			frame -= layer.dilation;
		}
		auto const change = detail.map (state[0]);
		for (size_t i = 0; i < Group; ++i) {
			const uint64_t sample = frame * Group + i;
			const size_t head = sample % Window;
			float const value = std::tanh (change[i]);
			sum += static_cast<double> (value) - changes[head];
			changes[head] = value;
			if (sample < Radius) {
				continue;
			}
			// Subtract the local mean so that the slower envelope
			// remains under the control of the 16-sample detector.
			const float center = changes[(head + Window - Radius) % Window];
			const float correction = center - static_cast<float> (sum / Window);
			const size_t idx = (pos + i + Delay - offset) % Delay;
			const float gain = boost[idx];
			boost[idx] = limited (gain + correction * (gain + .005f), 1.62f);
		}
	}

	void measure ()
	{
		Base::measure ();
		for (size_t i = 0; i < Hop; i += Group) {
			if (clock + i >= Hop + lead) {
				const uint64_t first = clock + i - Hop - lead;
				refine (first % Delay, first / Group);
			}
		}
	}
};

SampleTransientGain::SampleTransientGain () : _state (new State) {}
SampleTransientGain::~SampleTransientGain () = default;

bool
SampleTransientGain::load (DspShm& model, DspShm& detail)
{
	return _state->load (model, detail);
}

void
SampleTransientGain::reset ()
{
	_state->reset ();
}

void
SampleTransientGain::process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount)
{
	transient_process (*_state, left, right, out_l, out_r, count, amount);
}

AdaptiveTransientGain::AdaptiveTransientGain () : _state (new State) {}
AdaptiveTransientGain::~AdaptiveTransientGain () = default;

bool
AdaptiveTransientGain::load (DspShm& model)
{
	return _state->load (model);
}

void
AdaptiveTransientGain::reset ()
{
	_state->reset ();
}

void
AdaptiveTransientGain::process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount)
{
	transient_process (*_state, left, right, out_l, out_r, count, amount);
}

SubframeTransientGain::SubframeTransientGain () : _state (new State) {}
SubframeTransientGain::~SubframeTransientGain () = default;

bool
SubframeTransientGain::load (DspShm& model)
{
	return _state->load (model);
}

void
SubframeTransientGain::reset ()
{
	_state->reset ();
}

void
SubframeTransientGain::process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount)
{
	transient_process (*_state, left, right, out_l, out_r, count, amount);
}

HistoryTransientGain::HistoryTransientGain () : _state (new State) {}
HistoryTransientGain::~HistoryTransientGain () = default;

bool
HistoryTransientGain::load (DspShm& model)
{
	return _state->load (model);
}

void
HistoryTransientGain::reset ()
{
	_state->reset ();
}

void
HistoryTransientGain::process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float amount)
{
	transient_process (*_state, left, right, out_l, out_r, count, amount);
}

namespace ARDOUR { namespace DSP {

constexpr size_t ResonanceBands = 160;
constexpr size_t ResonanceHop   = 256;

// An empty base preserves the original detector's allocation and FFT
// buffer layout. Changing the layout can change rounding on old sessions.
template <bool Enabled, size_t Hop>
struct BandHistory {};

template <size_t Hop>
struct BandHistory<true, Hop> {
	double history[2][ResonanceBands + 1];
	double const smoothing[2] {
		-std::expm1 (-double (Hop) / (48. * 27.)),
		-std::expm1 (-double (Hop) / (48. * 220.))
	};

	// Smooth power before converting to log amplitude. The last entry in
	// each envelope tracks the full spectrum, independent of the band map.
	float history_level (size_t speed, size_t index, float power)
	{
		double& v = history[speed][index];
		v += smoothing[speed] * (power - v);
		if (v < 1.e-30) {
			v = 0.;
		}
		return .5 * std::log (1.e-12 + v);
	}
};

// The original detector holds three spectra for 16 ms of lookahead and
// uses a Hann analysis/synthesis pair. The causal version instead applies
// a filter to the full 2048-frame input window, with room for its tail.
template <size_t Width, bool Adaptive, bool Causal = false>
struct ResonanceState : private BandHistory<Adaptive, Causal ? 512 : ResonanceHop> {
	enum { Hop = Causal ? 512 : ResonanceHop, Window = 4 * Hop, Transform = Causal ? 2 * Window : Window,
	       Bins = Transform / 2 + 1, Delay = 2048, OutputSize = Causal ? Transform : Delay,
	       Bands = ResonanceBands, Future = Causal ? 0 : 3, Features = Adaptive ? 10 : 6 };
	typedef TimeLayer<Width, Bands> Layer;
	typedef typename Layer::Row Row;
	typedef Affine<Width, Width, 5> FrequencyLayer;

	Affine<Features, Width, 1, Causal> start;
	Row offsets;
	FrequencyLayer near, far;
	Layer short_time, long_time;
	Affine<Width, 1, 1, Causal> end;

	struct Position {
		size_t left;
		float fraction;
	};

	Position positions[Bins];
	float norm[Bands];
	float window[Window];
	float input[2][Delay];
	float correction[2][OutputSize];
	fftwf_complex spectra[Future + 1][2][Bins];
	float block[Transform];
	fftwf_complex spectrum[Bins];
	fftwf_plan forward, inverse;
	uint64_t clock;
	bool ready;

	ResonanceState () : clock (0), ready (false)
	{
		short_time.init (1);
		long_time.init (2);
		init_bands ();
		for (size_t i = 0; i < Window; ++i) {
			window[i] = .5 - .5 * std::cos (2. * M_PI * i / Window);
		}
		{
			PBD::Mutex::Lock lk (ARDOUR::fft_planner_lock);
			forward = fftwf_plan_dft_r2c_1d (Transform, block, spectrum, FFTW_ESTIMATE);
			inverse = fftwf_plan_dft_c2r_1d (Transform, spectrum, block, FFTW_ESTIMATE);
		}
		reset ();
	}

	~ResonanceState ()
	{
		PBD::Mutex::Lock lk (ARDOUR::fft_planner_lock);
		if (forward) {
			fftwf_destroy_plan (forward);
		}
		if (inverse) {
			fftwf_destroy_plan (inverse);
		}
	}

	void reset ()
	{
		clock = 0;
		std::memset (input, 0, sizeof input);
		std::memset (correction, 0, sizeof correction);
		std::memset (spectra, 0, sizeof spectra);
		if constexpr (Adaptive) {
			std::memset (this->history, 0, sizeof this->history);
		}
		short_time.clear ();
		long_time.clear ();
		if constexpr (Causal) {
			if (ready) {
				float silence[Bins] {};
				float unused[Bands];
				detect (silence, unused, 0);
			}
		}
	}

	void init_bands ()
	{
		// Express the same physical band centres on the padded FFT grid.
		constexpr size_t grid = 512;
		constexpr size_t scale = (Bins - 1) / grid;
		double centers[Bands];
		for (size_t i = 0; i < Bands; ++i) {
			double const t = double (i) / (Bands - 1);
			centers[i] = scale * (i + (grid + 1 - Bands) * std::expm1 (t * 3.6) / std::expm1 (3.6));
			norm[i] = 0.f;
		}
		size_t index = 0;
		for (size_t i = 0; i < Bins; ++i) {
			while (index + 2 < Bands && centers[index+1] <= i) {
				++index;
			}
			float const frac = (i - centers[index]) / (centers[index+1] - centers[index]);
			positions[i] = {index, frac};
			norm[index] += 1.f - frac;
			norm[index + 1] += frac;
		}
		for (float& n : norm) {
			n = 1.f / n;
		}
	}

	bool load (DspShm& model)
	{
		size_t const count = start.count + Width * Bands + 2 * FrequencyLayer::count + 2 * Layer::count + end.count;
		if (!forward || !inverse || !check_model (model, count)) {
			return false;
		}
		float const* p = model.to_float (0);
		start.load (p);
		for (auto& offset : offsets) {
			std::copy_n (p, Width, offset.begin ());
			p += Width;
		}
		near.load (p);
		far.load (p);
		short_time.load (p);
		long_time.load (p);
		end.load (p);
		ready = true;
		reset ();
		return true;
	}

	void analyze (size_t index, float* energy)
	{
		size_t const start_index = (clock + Delay - Window) % Delay;
		for (int ch = 0; ch < 2; ++ch) {
			for (size_t i = 0; i < Window; ++i) {
				block[i] = window[i] * input[ch][(start_index + i) % Delay];
			}
			if constexpr (Causal) {
				std::fill (block + Window, block + Transform, 0.f);
			}
			fftwf_execute (forward);
			std::memcpy (spectra[index][ch], spectrum, sizeof spectrum);
			for (size_t i = 0; i < Bins; ++i) {
				float const a = spectrum[i][0];
				float const b = spectrum[i][1];
				energy[i] += (a * a + b * b) * (8.f / (Window * Window));
			}
		}
	}

	static void spectral_layer (FrequencyLayer const& filter, Row const& src, Row& dst, int spacing)
	{
		for (int i = 0; i < Bands; ++i) {
			typename Layer::Point v = filter.bias;
			for (int j = 0; j < 5; ++j) {
				int const k = i + (j - 2) * spacing;
				if (k >= 0 && k < Bands) {
					filter.add (v, src[k], j);
				}
			}
			for (size_t j = 0; j < Width; ++j) {
				dst[i][j] = src[i][j] + std::tanh (v[j]);
			}
		}
	}

	// Local log-power contrasts at three scales retain narrow resonances
	// without making the estimate depend only on the absolute input level.
	void detect (float const* energy, float* attenuation, uint64_t frame)
	{
		float bands[Bands] {};
		float total = 0.f;
		for (size_t i = 0; i < Bins; ++i) {
			Position const& p = positions[i];
			bands[p.left] += energy[i] * (1.f - p.fraction);
			bands[p.left + 1] += energy[i] * p.fraction;
			total += energy[i];
		}
		if constexpr (Causal) {
			total *= float (Window) / Transform;
		}
		float const sum_power = total;
		float power[Bands];
		total = .5f * std::log (1e-12f + total);
		for (size_t i = 0; i < Bands; ++i) {
			if constexpr (Adaptive) {
				power[i] = bands[i] * norm[i];
			}
			// Keep the multiply-add together for existing sessions.
			bands[i] = .5f * std::log (1e-12f + bands[i] * norm[i]);
		}
		float global[2] {};
		if constexpr (Adaptive) {
			for (size_t j = 0; j < 2; ++j) {
				global[j] = .5f * (total - this->history_level (j, Bands, sum_power));
			}
		}
		double sums[Bands + 43] {};
		for (int i = 0; i < Bands + 42; ++i) {
			sums[i+1] = sums[i] + bands[std::min (int (Bands) - 1, std::max (0, i - 21))];
		}
		Row current, other;
		for (int i = 0; i < Bands; ++i) {
			auto contrast = [&] (int radius) -> float {
				return bands[i] - (sums[i + 22 + radius] - sums[i + 21 - radius]) / (2 * radius + 1);
			};
			typename Affine<Features, Width>::Input features {{
				(bands[i] + 5.f) * .3f, (bands[i] - total + 3.f) * .3f,
				contrast (2), contrast (7), contrast (21), (total + 2.f) * .5f
			}};
			if constexpr (Adaptive) {
				for (size_t j = 0; j < 2; ++j) {
					features[6 + 2 * j] = .35f * (bands[i] - this->history_level (j, i, power[i]));
					features[7 + 2 * j] = global[j];
				}
			}
			auto v = start.map (features);
			for (size_t j = 0; j < Width; ++j) {
				current[i][j] = std::tanh (v[j] + offsets[i][j]);
			}
		}
		spectral_layer (near, current, other, 1);
		spectral_layer (far, other, current, 2);
		short_time.template push<Causal> (current, frame);
		long_time.template push<Causal> (current, frame);
		for (size_t i = 0; i < Bands; ++i) {
			float const a = end.map (current[i])[0] - 1.65f;
			attenuation[i] = -limited (std::log1p (std::exp (std::min (a, 3.f))), 2.5f);
		}
	}

	// Real cepstrum lifter. Preserve DC and Nyquist, double positive
	// quefrencies, and discard the negative half for minimum phase.
	void minimum_phase (float const* attenuation, float depth)
	{
		for (size_t i = 0; i < Bins; ++i) {
			Position const& p = positions[i];
			float const a = attenuation[p.left];
			float const b = attenuation[p.left + 1];
			spectrum[i][0] = (a + p.fraction * (b - a)) * (depth / Transform);
			spectrum[i][1] = 0.f;
		}
		fftwf_execute (inverse);
		for (size_t i = 1; i < Transform / 2; ++i) {
			block[i] *= 2.f;
			block[Transform - i] = 0.f;
		}
		fftwf_execute (forward);
		for (size_t i = 0; i < Bins; ++i) {
			float const amp = std::exp (spectrum[i][0]);
			float const phi = spectrum[i][1];
			spectrum[i][0] = amp * std::cos (phi) - 1.f;
			spectrum[i][1] = amp * std::sin (phi);
		}
	}

	void update (float depth)
	{
		uint64_t const frame = clock / Hop - 1;
		float energy[Bins] {};
		float attenuation[Bands];
		analyze (frame % (Future + 1), energy);
		detect (energy, attenuation, Causal ? frame + 1 : frame);
		if (frame < Future || depth == 0.f) {
			return;
		}
		minimum_phase (attenuation, depth);
		fftwf_complex difference[Bins];
		std::memcpy (difference, spectrum, sizeof difference);
		size_t const index = (frame - Future) % (Future + 1);
		size_t const first = (clock + Delay - Window - Hop * Future) % Delay;
		for (size_t ch = 0; ch < 2; ++ch) {
			for (size_t i = 0; i < Bins; ++i) {
				float const a = spectra[index][ch][i][0];
				float const b = spectra[index][ch][i][1];
				spectrum[i][0] = a * difference[i][0] - b * difference[i][1];
				spectrum[i][1] = b * difference[i][0] + a * difference[i][1];
			}
			fftwf_execute (inverse);
			if constexpr (Causal) {
				// Four overlapping periodic Hann windows sum to two.
				// The filter rings past the input window. Do not taper it.
				for (size_t i = 0; i < Transform; ++i) {
					correction[ch][(clock + i) % OutputSize] += block[i] * (.5f / Transform);
				}
			} else {
				for (size_t i = 0; i < Window; ++i) {
					correction[ch][(first + i) % Delay] += block[i] * window[i] * (2.f / (3.f * Window));
				}
			}
		}
	}
};

}} // namespace ARDOUR::DSP

struct ResonanceReduction::State : ResonanceState<12, false> {};
struct AdaptiveResonanceReduction::State : ResonanceState<24, true> {};
struct WindowedResonanceReduction::State : ResonanceState<24, true, true> {};

ResonanceReduction::ResonanceReduction () : _state (new State) {}
ResonanceReduction::~ResonanceReduction () = default;

bool
ResonanceReduction::load (DspShm& model)
{
	return _state->load (model);
}

void
ResonanceReduction::reset ()
{
	_state->reset ();
}

template <class State>
static void
resonance_process (State& s, float* left, float* right, float* out_l, float* out_r, uint32_t count, float depth, float mix)
{
	depth = limited (depth, 2.f);
	mix = limited (mix, 1.f);
	for (uint32_t i = 0; i < count; ++i) {
		size_t const j = s.clock % State::Delay;
		float const  l = s.input[0][j];
		float const  r = s.input[1][j];
		s.input[0][j] = left[i];
		s.input[1][j] = right[i];
		size_t const k = s.clock % State::OutputSize;
		out_l[i] = l + mix * s.correction[0][k];
		out_r[i] = r + mix * s.correction[1][k];
		s.correction[0][k] = s.correction[1][k] = 0.f;
		if (++s.clock % State::Hop == 0 && s.ready) {
			s.update (depth);
		}
	}
}

void
ResonanceReduction::process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float depth, float mix)
{
	resonance_process (*_state, left, right, out_l, out_r, count, depth, mix);
}

AdaptiveResonanceReduction::AdaptiveResonanceReduction () : _state (new State) {}
AdaptiveResonanceReduction::~AdaptiveResonanceReduction () = default;

bool
AdaptiveResonanceReduction::load (DspShm& model)
{
	return _state->load (model);
}

void
AdaptiveResonanceReduction::reset ()
{
	_state->reset ();
}

void
AdaptiveResonanceReduction::process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float depth, float mix)
{
	resonance_process (*_state, left, right, out_l, out_r, count, depth, mix);
}

WindowedResonanceReduction::WindowedResonanceReduction () : _state (new State) {}
WindowedResonanceReduction::~WindowedResonanceReduction () = default;

bool
WindowedResonanceReduction::load (DspShm& model)
{
	return _state->load (model);
}

void
WindowedResonanceReduction::reset ()
{
	_state->reset ();
}

void
WindowedResonanceReduction::process (float* left, float* right, float* out_l, float* out_r, uint32_t count, float depth, float mix)
{
	resonance_process (*_state, left, right, out_l, out_r, count, depth, mix);
}
