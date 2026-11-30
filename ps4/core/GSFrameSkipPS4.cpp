// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) See GSFrameSkipPS4.h. Needs proper testing.

#include "GSFrameSkipPS4.h"

#include "pcsx2/MTGS.h"
#include "GS/Renderers/Common/GSRenderer.h"

#include <cstdio>

extern void ProbeLog(const char*, ...);
extern unsigned long long g_orbis_gs_idle_ticks; // pcsx2/MTGS.cpp: GS thread time waiting for work (TSC ticks)

namespace PS4GSFrameSkip
{
	std::atomic<int> mode{Off};
	bool skipping = false;
	bool lite_skip = false;

	namespace
	{
		enum FlipSource : int
		{
			FlipChanged = 0, // DISPFB pointed elsewhere
			FlipSame = 1,    // DISPFB rewritten with the same value
			FlipBlit = 2,    // first draw away from the displayed buffer
		};

		// GS thread.
		bool s_display_skipped = false;
		unsigned s_draws_since_flip = 0;
		bool s_prev_draw_to_display = false;
		unsigned long long s_flip_tsc = 0;
		unsigned long long s_flip_idle = 0;
		bool s_have_flip = false;
		unsigned s_skips_in_a_row = 0;
		unsigned s_vsync_count = 0;
		unsigned s_last_changed_vsync = 0, s_last_same_vsync = 0, s_last_accept_vsync = 0;
		bool s_seen_changed = false, s_seen_same = false;
		// Same-value rewrites on (nearly) every vsync aren't frame ends: a 25 fps game would be cut in two.
		bool s_same_this_vsync = false, s_same_every_vsync = false;
		unsigned s_window_vsyncs = 0, s_window_same = 0;
		constexpr unsigned TrustVSyncs = 100; // a better source seen within ~2 s wins

		// Counters for the log (written by the GS or EE thread, read by the heartbeat: approximate is fine).
		std::atomic<unsigned> s_ee_writes{0}, s_ee_changes{0}, s_ee_pmode{0};
		std::atomic<unsigned> s_flips[3] = {}, s_skipped_frames{0}, s_drawn_frames{0}, s_skipped_draws{0},
			s_present_skips{0}, s_display_draws{0}, s_forced_ends{0}, s_lite_frames{0};
		std::atomic<unsigned long long> s_busy_permille_sum{0};
		std::atomic<unsigned> s_busy_samples{0};

		// Auto: the share of the last drawn frame's time the GS thread spent working, from which it skips the next.
		constexpr unsigned BusySkipPermille = 920;

		// Puts the vertex handlers in line with skipping/lite_skip (GS thread, between packets).
		void SetLite(bool lite)
		{
			if (lite == lite_skip)
				return;
			lite_skip = lite;
			if (g_gs_renderer)
				g_gs_renderer->PS4OnFrameSkipChanged(lite);
		}

		void AcceptFlip(int source)
		{
			const int current = mode.load(std::memory_order_relaxed);
			const unsigned long long now = __builtin_ia32_rdtsc();
			const unsigned long long idle = g_orbis_gs_idle_ticks;
			unsigned busy = 0;
			if (s_have_flip && now > s_flip_tsc)
			{
				const unsigned long long span = now - s_flip_tsc;
				const unsigned long long idle_span = idle - s_flip_idle;
				busy = idle_span >= span ? 0u : static_cast<unsigned>(1000ull - idle_span * 1000ull / span);
			}
			s_flips[source].fetch_add(1, std::memory_order_relaxed);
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
			// Never two skipped frames in a row, but in "Auto máximo": more while the GS thread had no rest even during
			// the skipped frame (still behind the game), up to four. PKG-98: Auto took Bee Movie's heaviest spot from
			// 8 to 15 FPS; PKG-101: Auto máximo (two at most) to 16, with a drawn frame there costing the GS ~125 ms.
			if (skipping)
			{
				s_skips_in_a_row++;
				skipping = current == AutoMax && s_skips_in_a_row < 4 && busy >= BusySkipPermille;
				if (!skipping)
					s_skips_in_a_row = 0;
			}
			else if (current == Half)
				skipping = s_have_flip;
			else
				skipping = s_have_flip && busy >= BusySkipPermille;
			s_flip_tsc = now;
			s_flip_idle = idle;
			s_draws_since_flip = 0;
			skipped_work = 0;
			s_have_flip = true;
			s_last_accept_vsync = s_vsync_count;
			// A frame ended by a display write can skip its vertices too (PKG-101: a skipped frame still cost the
			// GS about a quarter of a drawn one, mostly queueing vertices for draws thrown away).
			SetLite(skipping && source != FlipBlit);
			if (lite_skip)
				s_lite_frames.fetch_add(1, std::memory_order_relaxed);
		}

		void OnFlip(int source)
		{
			if (mode.load(std::memory_order_relaxed) == Off)
			{
				skipping = false;
				s_display_skipped = false;
				return;
			}
			if (source == FlipChanged)
			{
				s_seen_changed = true;
				s_last_changed_vsync = s_vsync_count;
			}
			else if (source == FlipSame)
			{
				s_same_this_vsync = true;
				// Trusted only when the game doesn't flip by pointing DISPFB elsewhere, nor rewrites it every vsync.
				if ((s_seen_changed && s_vsync_count - s_last_changed_vsync < TrustVSyncs) || s_same_every_vsync)
					return;
				s_seen_same = true;
				s_last_same_vsync = s_vsync_count;
			}
			else if ((s_seen_changed && s_vsync_count - s_last_changed_vsync < TrustVSyncs) ||
					 (s_seen_same && s_vsync_count - s_last_same_vsync < TrustVSyncs))
				return; // a display write marks the frames
			// The game's display write lands between draws: a draw still being gathered belongs to the frame that
			// just ended, so it's drawn (or thrown away) with that frame before the next one starts. Before PKG-99
			// it went with the next frame, and was lost when that one was skipped.
			if (source != FlipBlit && g_gs_renderer)
				g_gs_renderer->Flush(GSState::VSYNC);
			// DISPFB1 and DISPFB2 both written at one flip: the second finds no draws (or skipped vertices) since the
			// first.
			if (s_draws_since_flip == 0 && skipped_work == 0 && s_have_flip)
				return;
			// A copied frame ends at most once per vsync: several bursts of draws to the screen in one frame
			// (the copy, then the HUD on top) must not cut it.
			if (source == FlipBlit && s_have_flip && s_last_accept_vsync == s_vsync_count)
				return;
			AcceptFlip(source);
		}

		void OnFlipChanged() { OnFlip(FlipChanged); }
		void OnFlipSame() { OnFlip(FlipSame); }
	} // namespace

	void Reset()
	{
		skipping = false;
		lite_skip = false;
		skipped_work = 0;
		s_display_skipped = false;
		s_draws_since_flip = 0;
		s_prev_draw_to_display = false;
		s_have_flip = false;
		s_skips_in_a_row = 0;
		s_seen_changed = s_seen_same = false;
		s_same_this_vsync = s_same_every_vsync = false;
		s_window_vsyncs = s_window_same = 0;
	}

	void OnDisplayWrite(unsigned mem, unsigned long long value, unsigned long long old_value)
	{
		(void)mem;
		if (mode.load(std::memory_order_relaxed) == Off)
			return;
		// The fields that choose what is shown: FBP (bits 0-8), DBX (32-42) and DBY (43-53).
		constexpr unsigned long long where = 0x1ffull | (0x7ffull << 32) | (0x7ffull << 43);
		const bool changed = ((value ^ old_value) & where) != 0;
		s_ee_writes.fetch_add(1, std::memory_order_relaxed);
		if (changed)
			s_ee_changes.fetch_add(1, std::memory_order_relaxed);
		MTGS::RunOnGSThread(changed ? &OnFlipChanged : &OnFlipSame);
	}

	void OnPmodeWrite()
	{
		if (mode.load(std::memory_order_relaxed) != Off)
			s_ee_pmode.fetch_add(1, std::memory_order_relaxed);
	}

	void NoteDraw(bool to_display)
	{
		if (to_display)
			s_display_draws.fetch_add(1, std::memory_order_relaxed);
		else if (s_prev_draw_to_display)
			OnFlip(FlipBlit); // the finished frame was copied to the screen: this draw starts the next one
		s_prev_draw_to_display = to_display;
		s_draws_since_flip++;
		if (skipping)
			s_skipped_draws.fetch_add(1, std::memory_order_relaxed);
	}

	void NoteVSync()
	{
		s_vsync_count++;
		// A skipped frame never lasts more than a few vsyncs: if the game stops writing DISPFB (a load, a video),
		// draw again rather than keep the screen frozen.
		if (skipping && s_vsync_count - s_last_accept_vsync > 6)
		{
			skipping = false;
			s_display_skipped = false;
			s_skips_in_a_row = 0;
			SetLite(false);
			s_forced_ends.fetch_add(1, std::memory_order_relaxed);
		}
		s_window_vsyncs++;
		s_window_same += s_same_this_vsync ? 1u : 0u;
		s_same_this_vsync = false;
		if (s_window_vsyncs >= 50)
		{
			s_same_every_vsync = s_window_same >= 45;
			s_window_vsyncs = s_window_same = 0;
		}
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
		const unsigned changed = s_flips[FlipChanged].exchange(0, std::memory_order_relaxed);
		const unsigned same = s_flips[FlipSame].exchange(0, std::memory_order_relaxed);
		const unsigned blit = s_flips[FlipBlit].exchange(0, std::memory_order_relaxed);
		const unsigned skipped = s_skipped_frames.exchange(0, std::memory_order_relaxed);
		const unsigned drawn = s_drawn_frames.exchange(0, std::memory_order_relaxed);
		const unsigned draws = s_skipped_draws.exchange(0, std::memory_order_relaxed);
		const unsigned presents = s_present_skips.exchange(0, std::memory_order_relaxed);
		const unsigned display_draws = s_display_draws.exchange(0, std::memory_order_relaxed);
		const unsigned forced = s_forced_ends.exchange(0, std::memory_order_relaxed);
		const unsigned lite = s_lite_frames.exchange(0, std::memory_order_relaxed);
		const unsigned writes = s_ee_writes.exchange(0, std::memory_order_relaxed);
		const unsigned changes = s_ee_changes.exchange(0, std::memory_order_relaxed);
		const unsigned pmode = s_ee_pmode.exchange(0, std::memory_order_relaxed);
		const unsigned long long busy_sum = s_busy_permille_sum.exchange(0, std::memory_order_relaxed);
		const unsigned busy_n = s_busy_samples.exchange(0, std::memory_order_relaxed);
		ProbeLog("GS frame skip: mode=%s frames_per_second=%.1f (pointer=%u same_value=%u copy=%u) drawn=%u skipped=%u "
				 "(%.0f%%) skipped_draws_per_second=%.0f unpresented_vsyncs=%u gs_busy_drawn_frames=%.0f%% | "
				 "dispfb_writes=%u changes=%u pmode_writes=%u draws_to_display=%u same_every_vsync=%d vertexless_skips=%u "
				 "forced_ends=%u\n",
			current == Auto ? "auto" : current == AutoMax ? "auto_max" : "half", (changed + same + blit) / seconds, changed, same, blit, drawn, skipped,
			(drawn + skipped) ? 100.0 * skipped / (drawn + skipped) : 0.0, draws / seconds, presents,
			busy_n ? busy_sum / (10.0 * busy_n) : 0.0, writes, changes, pmode, display_draws, s_same_every_vsync ? 1 : 0,
			lite, forced);
	}
} // namespace PS4GSFrameSkip
