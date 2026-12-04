// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Block peak limiter for the PS4 audio output (AudioStreamPS4.cpp).
//
// The SPU2 already saturates its mix to 16 bits, so samples above 1.0 come after it, from the
// time-stretcher's overlap-add (SoundTouch sums two overlapping segments). Bee Movie's loud
// scenes reached ~550,000 such samples in a few minutes, and a hard clamp turns each one into a
// click. The output thread holds a whole block (512 frames) before converting it, so the block's
// peak is known in advance: the gain drops to fit it at once (a short ramp from the previous gain,
// then flat) and comes back up slowly, ramped across each block. Signals below the ceiling pass
// untouched (gain exactly 1). Needs proper testing on console.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace PS4AudioLimiter
{
	struct State
	{
		float gain = 1.0f;
		std::uint64_t limited_blocks = 0;
		float min_gain = 1.0f; // lowest gain since the last report
	};

	// Peak a block may reach after the gain (just under full scale).
	inline constexpr float Ceiling = 0.98f;
	// Recovery: about +6 dB in 200 ms at 48 kHz with 512-frame blocks (~19 blocks).
	inline constexpr float ReleasePerBlock = 1.0377f;
	// Frames over which a gain drop is ramped at the start of a block.
	inline constexpr unsigned AttackFrames = 32;

	// Scales the interleaved stereo block in place. Non-finite samples must already be zeroed.
	inline void Process(State& state, float* samples, unsigned frames)
	{
		// Independent lanes let the PS4 compiler find four absolute peaks in parallel.
		float peaks[4] = {};
		const unsigned count = frames * 2;
		unsigned i = 0;
		for (; i < (count & ~3u); i += 4)
		{
			for (unsigned lane = 0; lane < 4; ++lane)
				peaks[lane] = std::max(peaks[lane], std::fabs(samples[i + lane]));
		}
		float peak = std::max(std::max(peaks[0], peaks[1]), std::max(peaks[2], peaks[3]));
		for (; i < count; ++i)
			peak = std::max(peak, std::fabs(samples[i]));
		const float needed = peak > Ceiling ? Ceiling / peak : 1.0f;
		const float start = state.gain;
		float end;
		unsigned ramp;
		if (needed < start)
		{
			end = needed; // attack: reach the block's gain within AttackFrames
			ramp = std::min(AttackFrames, frames);
			// Finish the attack before an early transient exceeds the ceiling.
			// A peak on the first frame needs the full reduction immediately.
			for (unsigned f = 0; f + 1 < ramp; f++)
			{
				const float frame_peak = std::max(std::fabs(samples[2 * f]), std::fabs(samples[2 * f + 1]));
				if (frame_peak * start > Ceiling)
				{
					ramp = f + 1;
					break;
				}
			}
		}
		else
		{
			end = std::min(needed, start * ReleasePerBlock); // release: ramp across the block
			ramp = frames;
		}
		if (start == 1.0f && end == 1.0f)
			return; // nothing to do: the usual case
		for (unsigned f = 0; f < frames; f++)
		{
			const float g = f + 1 < ramp ? start + (end - start) * (static_cast<float>(f + 1) / static_cast<float>(ramp)) : end;
			samples[f * 2] *= g;
			samples[f * 2 + 1] *= g;
		}
		state.gain = end >= 0.9999f ? 1.0f : end;
		if (needed < 1.0f)
			state.limited_blocks++;
		state.min_gain = std::min(state.min_gain, end);
	}
} // namespace PS4AudioLimiter
