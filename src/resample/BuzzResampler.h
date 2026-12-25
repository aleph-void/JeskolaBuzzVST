#pragma once

// Streaming sample-rate converter for bridging Buzz machines (44100 Hz) to
// arbitrary VST host sample rates.  Uses cubic Hermite (Catmull-Rom)
// interpolation with:
//   - Anti-alias filter (pre-interpolation lowpass) when downsampling
//   - Anti-imaging filter (post-interpolation lowpass) when upsampling
//
// The resampler maintains phase and filter state between process() calls,
// producing seamless audio across block boundaries.

#include <cmath>
#include <cstring>
#include <vector>
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <xmmintrin.h>
#endif

namespace BuzzVst {

static const double kBuzzMachineRate = 44100.0;

// 2nd-order biquad section (transposed direct-form II)
struct Biquad {
	double b0, b1, b2, a1, a2;
	double z1 = 0.0, z2 = 0.0;

	void reset() { z1 = z2 = 0.0; }

	float process(float in) {
		double out = b0 * in + z1;
		z1 = b1 * in - a1 * out + z2;
		z2 = b2 * in - a2 * out;
		return (float)out;
	}

	// Butterworth lowpass (Q = 1/sqrt(2))
	static Biquad lowpass(double sampleRate, double cutoff) {
		const double pi = 3.14159265358979323846;
		double w0 = 2.0 * pi * cutoff / sampleRate;
		double cosw0 = cos(w0);
		double sinw0 = sin(w0);
		double alpha = sinw0 / (2.0 * 0.7071067811865476);

		double a0 = 1.0 + alpha;
		Biquad bq;
		bq.b0 = ((1.0 - cosw0) / 2.0) / a0;
		bq.b1 = (1.0 - cosw0) / a0;
		bq.b2 = bq.b0;
		bq.a1 = (-2.0 * cosw0) / a0;
		bq.a2 = (1.0 - alpha) / a0;
		return bq;
	}
};

// Streaming resampler: converts srcRate audio to dstRate audio using cubic
// Hermite interpolation with proper filtering for both directions:
//
//   Downsampling (srcRate > dstRate):
//     Anti-alias filter applied to source BEFORE interpolation.
//     Prevents frequencies above the destination Nyquist from aliasing.
//
//   Upsampling (srcRate < dstRate):
//     Anti-imaging filter applied to output AFTER interpolation.
//     Removes spectral images that cubic interpolation doesn't fully suppress.
//     Without this, images of e.g. a 15kHz tone at 29.1kHz alias to 18.9kHz
//     at 48kHz, creating audible metallic/robotic artifacts.
class BuzzResampler {
public:
	BuzzResampler() = default;

	void init(double srcRate, double dstRate) {
		// Store the phase as a rational number. Integer steps keep the
		// predictor and renderer in lockstep even at exact rate boundaries.
		// Whole microhertz fit exactly in a double for the supported rates
		// and avoid a 64-bit integer conversion per sample on Win32.
		step_ = std::round(srcRate * 1.e6);
		period_ = std::round(dstRate * 1.e6);
		invPeriod_ = 1.0 / period_;
		phase_ = 0;
		pendingInput_.clear();
		memset(hist_, 0, sizeof(hist_));
		active_ = true;

		// Anti-alias filter for downsampling: lowpass at destination Nyquist,
		// applied at source rate (before interpolation)
		antiAlias_ = (srcRate > dstRate);
		if (antiAlias_) {
			double cutoff = (dstRate * 0.5) * 0.9;
			aa1_ = Biquad::lowpass(srcRate, cutoff);
			aa2_ = Biquad::lowpass(srcRate, cutoff);
		}

		// Anti-imaging filter for upsampling: lowpass at source Nyquist,
		// applied at destination rate (after interpolation)
		antiImage_ = (srcRate < dstRate);
		if (antiImage_) {
			double cutoff = (srcRate * 0.5) * 0.9;
			ai1_ = Biquad::lowpass(dstRate, cutoff);
			ai2_ = Biquad::lowpass(dstRate, cutoff);
		}
	}

	void reset() {
		phase_ = 0;
		pendingInput_.clear();
		memset(hist_, 0, sizeof(hist_));
		if (antiAlias_) { aa1_.reset(); aa2_.reset(); }
		if (antiImage_) { ai1_.reset(); ai2_.reset(); }
	}

	bool isActive() const { return active_; }
	void reserveInput(int samples) { pendingInput_.reserve(samples); }

	// Consumption comes before each phase increment, so only the first
	// outputLen - 1 steps contribute. Also maps host event offsets to the
	// machine sample immediately following the corresponding output prefix.
	int inputSamplesRequired(int outputLen) const {
		if (outputLen <= 0) return 0;
		return (int)((phase_ + (outputLen - 1) * step_) / period_);
	}

	// Accept an entire source block and retain its unused tail for the next
	// call. This is needed for effect inputs, whose host and machine block
	// boundaries generally do not coincide. Also accepts zero-output blocks.
	void processBuffered(const float* input, int inputLen, float* output, int outputLen) {
		if (inputLen > 0)
			pendingInput_.insert(pendingInput_.end(), input, input + inputLen);
		int consumed = process(pendingInput_.data(), (int)pendingInput_.size(), output, outputLen);
		pendingInput_.erase(pendingInput_.begin(), pendingInput_.begin() + consumed);
	}

	// Produce exactly outputLen output samples from up to inputLen input samples.
	// Returns the number of input samples consumed.  The internal phase state
	// carries over between calls so that consecutive blocks are seamless.
	int process(const float* input, int inputLen, float* output, int outputLen) {
		int inPos = 0;

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
		// Recursive filters can spend an entire silent passage processing
		// subnormal tails. Limit flush-to-zero to our own DSP.
		const unsigned csr = _mm_getcsr();
		if (!(csr & _MM_FLUSH_ZERO_ON)) _mm_setcsr(csr | _MM_FLUSH_ZERO_ON);
#endif

		for (int o = 0; o < outputLen; o++) {
			// Consume input samples as the phase crosses integer boundaries
			while (phase_ >= period_) {
				float s = (inPos < inputLen) ? input[inPos++] : 0.0f;
				if (antiAlias_) { s = aa1_.process(s); s = aa2_.process(s); }
				hist_[0] = hist_[1];
				hist_[1] = hist_[2];
				hist_[2] = hist_[3];
				hist_[3] = s;
				phase_ -= period_;
			}

			// Cubic Hermite (Catmull-Rom) interpolation at fractional position
			float t  = (float)(phase_ * invPeriod_);
			float c0 = hist_[1];
			float c1 = 0.5f * (hist_[2] - hist_[0]);
			float c2 = hist_[0] - 2.5f * hist_[1] + 2.0f * hist_[2] - 0.5f * hist_[3];
			float c3 = 0.5f * (hist_[3] - hist_[0]) + 1.5f * (hist_[1] - hist_[2]);
			float sample = ((c3 * t + c2) * t + c1) * t + c0;

			// Anti-imaging filter: remove spectral images after interpolation
			if (antiImage_) { sample = ai1_.process(sample); sample = ai2_.process(sample); }

			output[o] = sample;

			phase_ += step_;
		}

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
		if (!(csr & _MM_FLUSH_ZERO_ON)) _mm_setcsr(csr);
#endif
		return inPos;
	}

private:
	double step_ = 1, period_ = 1, phase_ = 0;
	double invPeriod_ = 1.0;
	std::vector<float> pendingInput_;
	float  hist_[4] = {};
	bool   active_    = false;
	bool   antiAlias_ = false;   // downsampling: pre-interpolation lowpass
	bool   antiImage_ = false;   // upsampling: post-interpolation lowpass
	Biquad aa1_{}, aa2_{};       // anti-alias (4th-order Butterworth)
	Biquad ai1_{}, ai2_{};       // anti-imaging (4th-order Butterworth)
};

} // namespace BuzzVst
