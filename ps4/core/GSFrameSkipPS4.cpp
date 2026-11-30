// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) See GSFrameSkipPS4.h. Needs proper testing.

#include "GSFrameSkipPS4.h"

#include "pcsx2/MTGS.h"

#include <cstdio>

extern void ProbeLog(const char*, ...);
extern unsigned long long g_orbis_gs_idle_ticks; // pcsx2/MTGS.cpp: GS thread time waiting for work (TSC ticks)

namespace PS4GSFrameSkip
{
	std::atomic<int> mode{Off};
	bool skipping = false;

	namespace
	{
		// The DISPFB frame pointers the EE last wrote (EE thread).
		unsigned s_fbp[2] = {~0u, ~0u};

		// GS thread.
		bool s_display_skipped = false;
		unsigned s_draws_since_flip = 0;
		unsigned long long s_flip_tsc = 0;
		unsigned long long s_flip_idle = 0;
		bool s_have_flip = false;

		// Counters for the log (GS thread writes, heartbeat reads: approximate is fine).
		std::atomic<unsigned> s_flips{0}, s_skipped_frames{0}, s_drawn_frames{0}, s_skipped_draws{0}, s_present_skips{0};
		std::atomic<unsigned long long> s_busy_permille_sum{0};
		std::atomic<unsigned> s_busy_samples{0};

		// Auto: the share of the last drawn frame's time the GS thread spent working, from which it skips the next.
		constexpr unsigned BusySkipPermille = 920;

		void OnFlip()
		{
			const int current = mode.load(std::memory_order_relaxed);
			if (current == Off)
			{
				skipping = false;
				s_display_skipped = false;
				return;
			}
			// DISPFB1 and DISPFB2 both change at one flip: the second post finds no draws since the first.
			if (s_draws_since_flip == 0 && s_have_flip)
				return;
			const unsigned long long now = __builtin_ia32_rdtsc();
			const unsigned long long idle = g_orbis_gs_idle_ticks;
			unsigned busy = 0;
			if (s_have_flip && now > s_flip_tsc)
			{
				const unsigned long long span = now - s_flip_tsc;
				const unsigned long long idle_span = idle - s_flip_idle;
				busy = idle_span >= span ? 0u : static_cast<unsigned>(1000ull - idle_span * 1000ull / span);
			}
			s_flips.fetch_add(1, std::memory_order_relaxed);
			// The frame that just ended is the one on screen from now on.
			s_display_skipped = skipping;
			if (skipping)
				s_skipped_frames.fetch_add(1, std::memory_order_relaxed);
			else
			{
				s_drawn_frames.fetch_add(1, std::memory_order_relaxed);
				if (s_have_flip)
				{
					s_busy_permille_sum.fetch_add(busy, std::memory_order_relaxed);
					s_busy_samples.fetch_add(1, std::memory_order_relaxed);
				}
			}
			// Never two skipped frames in a row.
			if (skipping)
				skipping = false;
			else if (current == Half)
				skipping = s_have_flip;
			else
				skipping = s_have_flip && busy >= BusySkipPermille;
			s_flip_tsc = now;
			s_flip_idle = idle;
			s_draws_since_flip = 0;
			s_have_flip = true;
		}
	} // namespace

	void Reset()
	{
		skipping = false;
		s_display_skipped = false;
		s_draws_since_flip = 0;
		s_have_flip = false;
		s_fbp[0] = s_fbp[1] = ~0u;
	}

	void OnDisplayWrite(unsigned mem, unsigned long long value, unsigned long long old_value)
	{
		if (mode.load(std::memory_order_relaxed) == Off)
			return;
		// Only a new frame pointer (FBP, bits 0-8) is a flip: some games rewrite DISPFB every field to move it by
		// half a line, which must not cut a frame in two.
		const unsigned index = (mem & 0x20u) ? 1u : 0u; // DISPFB1 at 0x12000070, DISPFB2 at 0x12000090
		const unsigned fbp = static_cast<unsigned>(value & 0x1ffu);
		const bool changed = fbp != static_cast<unsigned>(old_value & 0x1ffu) || s_fbp[index] == ~0u;
		s_fbp[index] = fbp;
		if (!changed)
			return;
		MTGS::RunOnGSThread(&OnFlip);
	}

	void NoteDraw()
	{
		s_draws_since_flip++;
		if (skipping)
			s_skipped_draws.fetch_add(1, std::memory_order_relaxed);
	}

	bool DisplaySkipped()
	{
		if (!s_display_skipped)
			return false;
		s_present_skips.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	void LogInterval(double seconds)
	{
		const int current = mode.load(std::memory_order_relaxed);
		if (current == Off || seconds <= 0.0)
			return;
		const unsigned flips = s_flips.exchange(0, std::memory_order_relaxed);
		const unsigned skipped = s_skipped_frames.exchange(0, std::memory_order_relaxed);
		const unsigned drawn = s_drawn_frames.exchange(0, std::memory_order_relaxed);
		const unsigned draws = s_skipped_draws.exchange(0, std::memory_order_relaxed);
		const unsigned presents = s_present_skips.exchange(0, std::memory_order_relaxed);
		const unsigned long long busy_sum = s_busy_permille_sum.exchange(0, std::memory_order_relaxed);
		const unsigned busy_n = s_busy_samples.exchange(0, std::memory_order_relaxed);
		ProbeLog("GS frame skip: mode=%s flips_per_second=%.1f drawn=%u skipped=%u (%.0f%%) skipped_draws_per_second=%.0f "
				 "unpresented_vsyncs=%u gs_busy_drawn_frames=%.0f%%\n",
			current == Auto ? "auto" : "half", flips / seconds, drawn, skipped,
			(drawn + skipped) ? 100.0 * skipped / (drawn + skipped) : 0.0, draws / seconds, presents,
			busy_n ? busy_sum / (10.0 * busy_n) : 0.0);
	}
} // namespace PS4GSFrameSkip
