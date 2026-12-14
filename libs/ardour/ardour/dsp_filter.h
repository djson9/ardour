/*
 * Copyright (C) 2016-2017 Robin Gareus <robin@gareus.org>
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
#ifndef _dsp_filter_h_
#define _dsp_filter_h_

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>
#include <assert.h>
#include <glib.h>
#include <glibmm.h>
#include <fftw3.h>

#include "pbd/enum_convert.h"
#include "pbd/malign.h"

#include "ardour/buffer_set.h"
#include "ardour/chan_mapping.h"
#include "ardour/libardour_visibility.h"
#include "ardour/types.h"

namespace ARDOUR { namespace DSP {

	/** C/C++ Shared Memory
	 *
	 * A convenience class representing a C array of float[] or int32_t[]
	 * data values. This is useful for lua scripts to perform DSP operations
	 * directly using C/C++ with CPU Hardware acceleration.
	 *
	 * Access to this memory area is always 4 byte aligned. The data
	 * is interpreted either as float or as int.
	 *
	 * This memory area can also be shared between different instances
	 * or the same lua plugin (DSP, GUI).
	 *
	 * Since memory allocation is not realtime safe it should be
	 * allocated during dsp_init() or dsp_configure().
	 * The memory is free()ed automatically when the lua instance is
	 * destroyed.
	 */
	class DspShm {
		public:
			DspShm (size_t s = 0)
				: _data (0)
				, _size (0)
			{
				assert (sizeof(float) == sizeof (int32_t));
				assert (sizeof(float) == sizeof (int));
				allocate (s);
			}

			~DspShm () {
				cache_aligned_free (_data);
			}

			/** [re] allocate memory in host's memory space
			 *
			 * @param s size, total number of float or integer elements to store.
			 */
			void allocate (size_t s) {
				if (s == _size) { return; }
				cache_aligned_free (_data);
				cache_aligned_malloc ((void**) &_data, sizeof (float) * s);
				if (_data) { _size = s; }
			}

			/** clear memory (set to zero) */
			void clear () {
				memset (_data, 0, sizeof(float) * _size);
			}

			size_t size () const { return _size; }

			/** Reverse all float samples in place. */
			void reverse ();

			/** Replace two equally sized, distinct float buffers with
			 * their scaled sum and scaled difference, respectively.
			 */
			bool sum_difference (DspShm& other, double scale);

			/** access memory as float array
			 *
			 * @param off offset in shared memory region
			 * @returns float[]
			 */
			float* to_float (size_t off) {
				if (off >= _size) { return 0; }
				return &(((float*)_data)[off]);
			}

			/** access memory as integer array
			 *
			 * @param off offset in shared memory region
			 * @returns int_32_t[]
			 */
			int32_t* to_int (size_t off) {
				if (off >= _size) { return 0; }
				return &(((int32_t*)_data)[off]);
			}

			/** atomically set integer at offset
			 *
			 * This involves a memory barrier. This call
			 * is intended for buffers which are
			 * shared with another instance.
			 *
			 * @param off offset in shared memory region
			 * @param val value to set
			 */
			void atomic_set_int (size_t off, int32_t val) {
				/* no read or write that precedes the write we are
				   about to do can be reordered past this fence.
				*/
				std::atomic_thread_fence (std::memory_order_release);
				((int32_t*)_data)[off] = val;
			}

			/** atomically read integer at offset
			 *
			 * This involves a memory barrier. This call
			 * is intended for buffers which are
			 * shared with another instance.
			 *
			 * @param off offset in shared memory region
			 * @returns value at offset
			 */
			int32_t atomic_get_int (size_t off) {
				/* no read that precedes the read we are
				   about to do can be reordered past this fence.
				*/
				std::atomic_thread_fence (std::memory_order_acquire);
				return (((int32_t*)_data)[off]);
			}

		private:
			void* _data;
			size_t _size;
	};

	/** Offline zero-phase Butterworth band splitter for a source excerpt.
	 * Load one channel, then request increasing upper cutoffs through
	 * Nyquist. Each call writes the difference from the previous lowpass.
	 * Keep all intermediate sections and the subtraction in double.
	 * Construct and use during source preparation, outside process().
	 */
	class ButterworthBands {
	public:
		ButterworthBands (size_t frames, double rate, uint32_t order)
			: _source (frames, 0.)
			, _previous (frames, 0.)
			, _work (frames, 0.)
			, _rate (rate)
			, _order (order)
		{}

		bool load (DspShm& source, size_t offset);
		bool next (DspShm& output, double upper);

	private:
		void lowpass (double upper);
		std::vector<double> _source;
		std::vector<double> _previous;
		std::vector<double> _work;
		double              _rate;
		uint32_t            _order;
		double              _lower = -1.;
	};

	/** Local phase rotation of a straight source clip at unity speed.
	 * Angles are in radians, ordered by frame then positive frequency.
	 * Read the analysis windows from the original audio at absolute
	 * clip positions, so a seek does not depend on prior callbacks.
	 */
	class SpectralPhase {
	public:
		SpectralPhase (size_t source_offset, size_t available, size_t length, size_t release);
		bool apply (DspShm& source, DspShm& angles, DspShm& audio, size_t at, size_t count, double amount) const;

	private:
		enum { Width = 128, Hop = Width / 4, Bands = Width / 2 - 1 };
		void transform (double* real, double* imag, bool inverse) const;
		size_t _offset;
		size_t _available;
		size_t _length;
		size_t _release;
		double _analysis[Width];
		double _window[Width];
		double _cos[Width / 2];
		double _sin[Width / 2];
	};

	/** Overlap-add into a fixed-size double buffer. The window and
	 * accumulation buffers are allocated at construction. All offsets
	 * are zero based. No per-span array views are allocated in Lua.
	 */
	class WindowedSum {
	public:
		WindowedSum (size_t capacity, size_t width)
			: _sum (capacity, 0.)
			, _window (width, 0.)
		{}

		bool set_weight (size_t index, double value);
		void clear ();
		bool add (DspShm& source, size_t from, size_t weight, size_t to, size_t count);
		/** Add consecutive half-sample positions, optionally compensating the response of the average. */
		bool add_midpoint (DspShm& source, size_t from, size_t weight, size_t to, size_t count, double gain);
		/** Interpolate between samples and compensated midpoints. A gain of 1 gives linear interpolation. */
		bool add_fractional (DspShm& source, double from, size_t weight, size_t to, size_t count, double midpoint_gain);

		double sample (size_t index) const {
			return index < _sum.size () ? _sum[index] : 0.;
		}

	private:
		std::vector<double> _sum;
		std::vector<double> _window;
	};

	/** Single-channel, 2x oversampled three-band crossover. Each band
	 * buffer holds 2 * count floats. Each outer band includes an
	 * allpass for the opposite split to align its phase.
	 * Configuration changes preserve the delay lines.
	 */
	class LIBARDOUR_API ThreeBandCrossover {
	public:
		ThreeBandCrossover ();
		void reset ();
		bool set_crossover (bool upper, double hz, double sample_rate);
		void set_mid_gain (float gain);
		/** Keep the section feedback in double without resetting delay lines. */
		void set_double_precision (bool enabled);
		/** Alternative to split() for a full-band detector. The separate
		 * output buffer holds 2 * count floats, in chronological order. */
		void upsample (float* input, float* output, uint32_t count);
		void split (float* input, float* low, float* mid, float* high, uint32_t count);
		void downsample (float* input, float* output, uint32_t count);

	private:
		struct Section {
			double y1, y2;
			float x1, x2;
			float b0, b1, b2, a1, a2;
			bool precise = false;
			float process (float input);
		};
		struct HalfBand {
			float previous_input[8];
			float previous_output[8];
			float process (float input, uint32_t phase);
		};
		Section _filter[10];
		HalfBand _up, _down;
		float _odd;
		float _mid_gain = 1.f;
	};

	/** Two independent lookahead peak detectors with adjustable stereo
	 * linking. Size all delay and smoothing lines before the audio callback.
	 */
	class LIBARDOUR_API LookaheadLimiter {
	public:
		explicit LookaheadLimiter (double rate);
		void reset ();
		uint32_t latency () const { return _delay; }
		void set_controls (double trim_db, double slope_db, double ceiling_db, double release_ms, double link);
		void process (float* left, float* right, float* out_left, float* out_right, uint32_t count);
		static double normalized_db (double db);
		static float coefficient (double db);

	private:
		struct Peak {
			uint64_t frame;
			float level;
		};
		struct Channel {
			std::vector<float> audio;
			std::vector<Peak> queue;
			std::vector<double> first, second;
			uint32_t head = 0, size = 0;
			double gain = 1., sum_a = 0, sum_b = 0;
		};
		float tick (Channel&, float input, float peak);
		Channel _channel[2];
		double _rate, _trim_db = 0, _slope = 0, _release = 0;
		float _ceiling = 1.f, _link = 0, _inverse_width;
		uint64_t _frame = 0;
		uint32_t _delay, _width, _pos = 0, _tap = 0, _silence = 0;
	};

	/** Integer stereo delay. The current tap may change on any callback.
	 * Retain history even at zero delay. Buffers may be in place. */
	class LIBARDOUR_API StereoDelay {
	public:
		explicit StereoDelay (uint32_t maximum);
		void reset ();
		bool run (float* left, float* right, float* out_left, float* out_right, uint32_t frames, uint32_t delay);

	private:
		uint32_t _maximum, _length, _write = 0;
		std::vector<float> _samples;
	};

	/** Delay by one analysis block and gate both channels together. Pass the
	 * whole block, including the onset, when it or its predecessor exceeds
	 * threshold. The analysis grid is independent of the caller's buffers. */
	class LIBARDOUR_API StereoBlockGate {
	public:
		explicit StereoBlockGate (uint32_t block);
		void reset (uint32_t phase);
		void run (float* left, float* right, float* out_left, float* out_right, uint32_t frames, double threshold, bool enabled);

	private:
		uint32_t _block, _write = 0, _pos = 0;
		float _peak = 0.f, _previous = 0.f;
		bool _pass = false;
		std::vector<float> _samples;
	};

	/** Mid/side width with optional side synthesis from the recent mid
	 * Each group weights one tap or the sum of two taps. Accumulate
	 * taps from earlier blocks first, preserving operation order when
	 * the host splits a block. Retuning delays preserves the history. */
	class LIBARDOUR_API StereoWidth {
	public:
		StereoWidth (uint32_t maximum_delay, uint32_t groups, uint32_t block);
		bool set_group (uint32_t index, uint32_t a, uint32_t b, bool pair, float weight);
		void reset (uint32_t phase);
		void run (float* left, float* right, float* out_left, float* out_right, uint32_t frames, float width, float generate);

	private:
		struct Group {
			uint32_t a;
			uint32_t b;
			bool pair;
			float weight;
		};
		std::vector<float> _mid;
		std::vector<Group> _groups;
		const uint32_t _block;
		uint32_t _pos = 0;
		uint32_t _phase = 0;
	};

	/** Stereo-linked RMS gain computer with independent slopes above
	 * and below threshold. Adds the result into an existing stereo pair.
	 * Optional cubic curves operate on one octave's normalized argument.
	 */
	class LIBARDOUR_API LinkedDynamics {
	public:
		LinkedDynamics () = default;
		void reset (double power);
		void set_coefficients (double attack, double release);
		void set_levels (double input, double output, double amount, double width);
		void set_curve (double above, double above_slope, double below, double below_slope);
		void set_log2 (double a, double b, double c, double d);
		void set_exp2 (double a, double b, double c, double d);
		/** Select a stepped control law and binary32 detector. Zero
		 * steps restores continuous gain and the original arithmetic. */
		void set_gain_grid (uint32_t steps_per_octave, double octave_db);
		/** Apply both thresholds and the soft knees in octave units. This
		 * requires a gain grid and both polynomial coefficient sets. */
		void set_octave_processing (bool enabled) { _octave_processing = enabled; }
		void run (float* left, float* right, float* out_left, float* out_right, uint32_t count);

	private:
		float _power = 0;
		double _input = .5, _gain = 1, _amount = 1, _width = 0;
		double _attack = 0, _release = 0;
		double _above = 0, _above_slope = 0, _below = 0, _below_slope = 0;
		double _log2[4] = {}, _exp2[4] = {};
		double _octave_db = 6.020599913279624;
		uint32_t _steps = 0;
		float _input_trim = 1.f, _output_trim = 1.f;
		bool _custom_log = false, _custom_exp = false;
		bool _octave_processing = false;
		void run_octaves (float*, float*, float*, float*, uint32_t);
		double knee (double excess) const;
		double level (double power) const;
		double gain (double db) const;
	};

	/** Trapezoidal state-variable filter. The state follows coefficient
	 * changes and can be paused for silent intervals by omitting run().
	 * Input, band and low taps mix independently of the filter input.
	 */
	class LIBARDOUR_API StateVariable {
	public:
		StateVariable () { reset (); }
		void reset ();
		void set_coefficients (float alpha, float beta, float gamma, float drive);
		void set_mix (float direct, float band, float low);
		/* g = tan (pi * cutoff / sample-rate), damping = 1/Q. */
		void set_cutoff (float g, float damping, uint32_t frames);
		void run (float* data, uint32_t count);

	private:
		float _alpha  = 0;
		float _beta   = 0;
		float _gamma  = 0;
		float _drive  = 1;
		float _direct = 1;
		float _band   = 0;
		float _low    = 0;
		float _s, _t, _prev;
		float _alpha_step = 0;
		float _beta_step  = 0;
		float _gamma_step = 0;
		uint32_t _remaining = 0;
	};

	/** lua wrapper to memset() */
	void memset (float *data, const float val, const uint32_t n_samples);
	/** matrix multiply
	 * multiply every sample of `data' with the corresponding sample at `mult'.
	 *
	 * @param data multiplicand
	 * @param mult multiplicand
	 * @param n_samples number of samples in data and mmult
	 */
	void mmult (float *data, float *mult, const uint32_t n_samples);
	/** calculate peaks
	 *
	 * @param data data to analyze
	 * @param min result, minimum value found in range
	 * @param max result, max value found in range
	 * @param n_samples number of samples to analyze
	 */
	void peaks (const float *data, float &min, float &max, uint32_t n_samples);

	/** non-linear power-scale meter deflection
	 *
	 * @param power signal power (dB)
	 * @returns deflected value
	 */
	float log_meter (float power);
	/** non-linear power-scale meter deflection
	 *
	 * @param coeff signal value
	 * @returns deflected value
	 */
	float log_meter_coeff (float coeff);

	void process_map (BufferSet* bufs,
	                  const ChanCount&   n_out,
	                  const ChanMapping& in_map,
	                  const ChanMapping& out_map,
	                  pframes_t nframes, samplecnt_t offset);

	/** 1st order Low Pass filter */
	class LIBARDOUR_API LowPass {
		public:
			/** instantiate a LPF
			 *
			 * @param samplerate samplerate
			 * @param freq cut-off frequency
			 */
			LowPass (double samplerate, float freq);
			/** process audio data
			 *
			 * @param data pointer to audio-data
			 * @param n_samples number of samples to process
			 */
			void proc (float *data, const uint32_t n_samples);
			/** filter control data
			 *
			 * This is useful for parameter smoothing.
			 *
			 * @param data pointer to control-data array
			 * @param val target value
			 * @param n_samples array length
			 */
			void ctrl (float *data, const float val, const uint32_t n_samples);
			/** update filter cut-off frequency
			 *
			 * @param freq cut-off frequency
			 */
			void set_cutoff (float freq);
			/** reset filter state */
			void reset () { _z =  0.f; }
		private:
			float _rate;
			float _z;
			float _a;
	};

	/** Biquad Filter */
	class LIBARDOUR_API Biquad {
		public:
			enum Type {
				LowPass,
				HighPass,
				BandPassSkirt,
				BandPass0dB,
				Notch,
				AllPass,
				Peaking,
				LowShelf,
				HighShelf,
				MatchedLowPass,
				MatchedHighPass,
				MatchedBandPass0dB,
				MatchedPeaking
			};

			/** Instantiate Biquad Filter
			 *
			 * @param samplerate Samplerate
			 */
			Biquad (double samplerate);
			Biquad (const Biquad &other);

			/** process audio data
			 *
			 * @param data pointer to audio-data
			 * @param n_samples number of samples to process
			 */
			void run (float *data, const uint32_t n_samples);
			/** setup filter, compute coefficients
			 *
			 * @param t filter type (LowPass, HighPass, etc)
			 * @param freq filter frequency
			 * @param Q filter quality
			 * @param gain filter gain
			 */
			void compute (Type t, double freq, double Q, double gain);

			/** setup filter, set coefficients directly */
			void configure (double a1, double a2, double b0, double b1, double b2);

			/* copy coefficients from other instance, retain state */
			void configure (Biquad const&);

			/** filter transfer function (filter response for spectrum visualization)
			 * @param freq frequency
			 * @return gain at given frequency in dB (clamped to -120..+120)
			 */
			float dB_at_freq (float freq) const;

			/** reset filter state */
			void reset () { _z1 = _z2 = 0.0; }

			void coefficients (double& a1, double& a2, double& b0, double& b1, double& b2) const;
		private:
			void set_vicanek_poles (const double W0, const double Q, const double A = 1.0);
			void calc_vicanek (const double W0, double& A0, double& A1, double& A2, double& phi0, double& phi1, double& phi2);

			double _rate;
			float  _z1, _z2;
			double _a1, _a2;
			double _b0, _b1, _b2;
	};

	/** Same filter design as Biquad, with double precision feedback.
	 * Useful for low cutoffs where float state can dominate the output.
	 * The signal is rounded to float only when written to the audio buffer.
	 */
	class LIBARDOUR_API BiquadDouble : public Biquad {
	public:
		explicit BiquadDouble (double samplerate) : Biquad (samplerate), _s1 (0), _s2 (0) {}

		void run (float* data, uint32_t n_samples);
		void reset () { _s1 = _s2 = 0.0; }

	private:
		double _s1, _s2;
	};

	/** Release and retrigger gains, indexed by remaining output frames.
	 * Build these curves at setup time. One curve can be shared by many
	 * voices and zones, including different transpositions.
	 */
	class LIBARDOUR_API OneShotEnvelope {
	public:
		OneShotEnvelope (uint32_t tail, uint32_t fade);
		bool set_release (uint32_t remaining, double value);
		bool set_retrigger (uint32_t remaining, double value);

	private:
		friend class OneShotMixer;
		std::vector<double> _release, _retrigger;
	};

	/** Accumulate stereo one-shots between MIDI events. The script owns
	 * the samples, voice lifetimes, pitch, pan and envelope selection.
	 * No pointers into the script survive a call. Only setup allocates.
	 */
	class LIBARDOUR_API OneShotMixer {
	public:
		explicit OneShotMixer (uint32_t capacity);
		bool clear (uint32_t frames);
		void levels (double left, double right, bool branch, double gain);
		void envelope (uint32_t attack, uint64_t played, uint64_t remaining, uint32_t fade);
		double mix (DspShm& left, DspShm& right, OneShotEnvelope const& curve,
		            uint32_t offset, uint32_t frames, double position, double step);
		bool write (float* left, float* right, uint32_t frames) const;

	private:
		std::vector<double> _left, _right;
		uint32_t _frames, _attack, _fade;
		uint64_t _played, _remaining;
		double _gain_l, _gain_r, _gain;
		bool _branch;
	};

	/** Linked feedback compressor with two release reservoirs, AC
	 * coupling and an optional soft ceiling. The script maps user
	 * controls to coefficients once per block.
	 */
	class LIBARDOUR_API FeedbackCompressor {
	public:
		FeedbackCompressor ();
		void reset ();
		void detector (double hp_in, double hp_out, double normalize, double feedback);
		void attack (double response, double pole, double second, double scale);
		void release (double share, double fast, double slow);
		void output (double maximum, double dry, double wet, bool clip, double knee, double width);
		void process (float* left, float* right, float* out_l, float* out_r, uint32_t frames);
		void process_diodes (float* left, float* right, float* out_l, float* out_r, uint32_t frames);

	private:
		static double charge (double left, double right, double state, double fast);
		double clip (double input) const;
		double _hp_in, _hp_out, _normalize, _feedback;
		double _response, _pole, _second, _scale;
		double _share, _release, _sustain;
		double _maximum, _dry, _wet, _knee, _width;
		bool _clip;
		double _dc_l, _dc_r, _low_l, _low_r, _previous_l, _previous_r;
		double _fast, _slow, _last, _older, _third, _fourth, _current;
	};

	/** Mono soft clipper with two optional 2x allpass stages. One instance
	 * per channel. Both modes have a fixed latency of three frames.
	 */
	class LIBARDOUR_API AnalogClip {
	public:
		AnalogClip ();
		void reset ();
		void set_controls (double drive_db, double slope_db, double output_db, double wet, bool oversample);
		void run (float* input, float* output, uint32_t count);

	private:
		struct HalfBand {
			float state[4];
			float previous;
			float phase (float sample, uint32_t branch);
			float decimate (float even, float odd);
		};
		static float shape (float sample);
		float inner (float sample);
		HalfBand _up[2], _down[2];
		double _drive_db, _slope_db;
		float _gain, _wet, _dry[3], _driven[3];
		uint32_t _pos;
		bool _oversample;
	};

	/** Odd-symmetric waveshaper with a linear region and a cubic Hermite
	 * transition to a constant ceiling. Abscissas are uniformly spaced.
	 * filter-in -> shape -> filter-out remains under the script's control.
	 * All counts use the original sample rate, including in oversampled mode.
	 */
	class LIBARDOUR_API CubicWaveshaper {
	public:
		CubicWaveshaper (double knee, double points_per_unit, uint32_t points, uint32_t factor, uint32_t delay);
		bool set_point (uint32_t index, double level, double tangent);
		void set_levels (double drive, double drive_step, double gain, double wet);
		void reset ();
		bool expand (float* input, DspShm& buffer, uint32_t count);
		bool shape (DspShm& buffer, uint32_t count) const;
		bool mix (float* input, float* output, DspShm& buffer, uint32_t count);
		void direct (float* input, float* output, uint32_t count);

	private:
		struct Point {
			double level;
			double tangent;
		};

		double lookup (double x) const;
		float delayed (float x);

		double             _knee;
		double             _density;
		std::vector<Point> _points;
		uint32_t           _factor;
		std::vector<float> _delay;
		size_t             _pos;
		double             _drive;
		double             _step;
		double             _wet;
		double             _dry;
	};

	class LIBARDOUR_API SpectrumAnalyzer {
	public:
		virtual ~SpectrumAnalyzer () {}
		virtual float power_at_bin (const uint32_t bin, const float gain, bool pink) const = 0;
		virtual float freq_at_bin (const uint32_t bin) const = 0;
	};

	class LIBARDOUR_API FFTSpectrum : public SpectrumAnalyzer {
		public:
			FFTSpectrum (uint32_t window_size, double rate);
			~FFTSpectrum ();

			/** set data to be analyzed and pre-process with hanning window
			 * n_samples + offset must not be larger than the configured window_size
			 *
			 * @param data raw audio data
			 * @param n_samples number of samples to write to analysis buffer
			 * @param offset destination offset
			 */
			void set_data_hann (float const * const data, const uint32_t n_samples, const uint32_t offset = 0);

			/** process current data in buffer */
			void execute ();

			/** query
			 * @param bin the frequency bin 0 .. window_size / 2
			 * @param norm gain factor (set equal to \p bin for 1/f normalization)
			 * @return signal power at given bin (in dBFS)
			 */
			float power_at_bin (const uint32_t bin, const float gain = 1.f, bool pink = false) const;

			float freq_at_bin (const uint32_t bin) const {
				return bin * _fft_freq_per_bin;
			}

		private:
			float* hann_window;

			void init (uint32_t window_size, double rate);
			void reset ();

			uint32_t _fft_window_size;
			uint32_t _fft_data_size;
			double   _fft_freq_per_bin;

			float* _fft_data_in;
			float* _fft_data_out;
			float* _fft_power;

			fftwf_plan _fftplan;
	};

	class LIBARDOUR_API PerceptualAnalyzer : public SpectrumAnalyzer {
		public:
			PerceptualAnalyzer (double rate, int ipsize = 4096);
			~PerceptualAnalyzer ();
			PerceptualAnalyzer (PerceptualAnalyzer const&) = delete;

			class Trace {
				public:
					Trace (int size);
					~Trace ();

					bool     _valid;
					int32_t  _count;
					float   *_data;
			};

			enum ProcessMode {
					MM_NONE,
					MM_PEAK,
					MM_AVER
			};

			enum Speed {
				Rapid,
				Fast,
				Moderate,
				Slow,
				Noise
			};

			enum Warp {
				Bark,
				Medium,
				High
			};

			void set_wfact (float wfact);
			void set_speed (float speed);

			void set_wfact (enum Warp);
			void set_speed (enum Speed);

			void reset ();

			int    fftlen () const { return _fftlen; }
			float* ipdata () const { return _ipdata; }
			Trace* power ()  const { return _power; }
			Trace* peakp ()  const { return _peakp; }
			float  pmax ()   const { return _pmax; }

			/** process current data in buffer */
			void process (int iplen, ProcessMode mode = MM_NONE);

			static double warp_freq (double w, double f);

			float freq_at_bin (const uint32_t bin) const;
			float power_at_bin (const uint32_t bin, const float gain = 1.f, bool pink = false) const;

		private:
			static const int _fftlen = 512;

			void  init ();
			float conv0 (fftwf_complex*);
			float conv1 (fftwf_complex*);

			int              _ipsize;
			int              _icount;
			fftwf_plan       _fftplan;
			float           *_ipdata;
			float           *_warped;
			fftwf_complex   *_trdata;
			Trace           *_power;
			Trace           *_peakp;
			float            _fsamp;
			float            _wfact;
			float            _speed;
			float            _pmax;
			float            _fscale[513];
			float            _bwcorr[513];
	};

	class LIBARDOUR_API StereoCorrelation {
		public:
			StereoCorrelation (float samplerate, float lp_freq = 2e3f, float tc_corr = .3f);

			void process (float const*, float const*, uint32_t n_samples);
			void reset ();
			float read () const;

		private:
			float _zl;
			float _zr;
			float _zlr;
			float _zll;
			float _zrr;
			float _w1;  // lowpass filter coefficient
			float _w2;  // correlation filter coeffient
	};

	class LIBARDOUR_API Generator {
		public:
			Generator ();

			enum Type {
				UniformWhiteNoise,
				GaussianWhiteNoise,
				PinkNoise,
			};

			void run (float *data, const uint32_t n_samples);
			void set_type (Type t);

		private:
			uint32_t randi ();
			float    randf () { return (randi () / 1073741824.f) - 1.f; }
			float    grandf ();

			Type     _type;
			uint32_t _rseed;
			/* pink-noise */
			float _b0, _b1, _b2, _b3, _b4, _b5, _b6;
			/* gaussian white */
			bool _pass;
			float _rn;

	};

} } /* namespace */

namespace PBD {
DEFINE_ENUM_CONVERT(ARDOUR::DSP::PerceptualAnalyzer::Speed);
DEFINE_ENUM_CONVERT(ARDOUR::DSP::PerceptualAnalyzer::Warp);
}
#endif
