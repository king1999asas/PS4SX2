// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Soft edges for audio dropouts on the PS4 output (AudioStreamPS4.cpp).
//
// When the emulator falls behind, AudioStream runs out of frames: it fills the read with silence,
// or stretches the few frames it has crudely, and the sound stops and restarts with a step that is
// heard as a click (Bee Movie: ~300 such reads in 17 minutes, around loading and sudden slowdowns).
// This holds one block (512 frames, ~10.7 ms) back. A muted or empty underrun block goes out as silence;
// the good block before it fades out over its last FadeFrames, and the first good block after it
// fades in. Blocks with good neighbours pass bit for bit, one block late. Needs proper testing.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace PS4AudioDeclick
{
	inline constexpr unsigned MaxFrames = 512;
	inline constexpr unsigned FadeFrames = 256; // ~5.3 ms at 48 kHz

	struct State
	{
		float held[MaxFrames * 2] = {};
		float out[MaxFrames * 2] = {}; // scratch, kept here rather than on the audio thread's stack
		bool held_valid = false;
		bool held_starved = true; // nothing yet counts as silence, so the first sound fades in
		bool last_out_silent = true;
		std::uint64_t fades = 0; // fade-outs plus fade-ins, for the log
	};

	// `block` holds the block just read (interleaved stereo, `frames` <= MaxFrames) and whether it was
	// starved. On return it holds the block to output now (the previous one, with its edges softened).
	inline void Process(State& s, float* block, unsigned frames, bool starved)
	{
		const unsigned n = frames * 2;
		// ReadFrames stretches a partial read to fill the output block. Keep those
		// samples; only fade around an actual gap (including a pause or refill).
		if (starved)
			starved = std::none_of(block, block + n, [](float sample) { return sample != 0.0f; });
		float* const out = s.out;
		if (!s.held_valid || s.held_starved)
			std::memset(out, 0, n * sizeof(float));
		else
			std::memcpy(out, s.held, n * sizeof(float));
		const bool out_silent = !s.held_valid || s.held_starved;
		const unsigned fade = std::min(FadeFrames, frames);
		if (!out_silent)
		{
			if (s.last_out_silent)
			{
				// Sound comes back: fade in over the first frames.
				for (unsigned f = 0; f < fade; f++)
				{
					const float g = static_cast<float>(f + 1) / static_cast<float>(fade + 1);
					out[f * 2] *= g;
					out[f * 2 + 1] *= g;
				}
				s.fades++;
			}
			if (starved)
			{
				// The next block is silence: fade out over the last frames.
				for (unsigned f = 0; f < fade; f++)
				{
					const float g = static_cast<float>(fade - f) / static_cast<float>(fade + 1);
					const unsigned at = frames - fade + f;
					out[at * 2] *= g;
					out[at * 2 + 1] *= g;
				}
				s.fades++;
			}
		}
		s.last_out_silent = out_silent;
		std::memcpy(s.held, block, n * sizeof(float));
		s.held_valid = true;
		s.held_starved = starved;
		std::memcpy(block, out, n * sizeof(float));
	}
} // namespace PS4AudioDeclick
