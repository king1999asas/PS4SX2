// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) "Saltar fotogramas": when the GS thread can't keep up, the draws of every other game frame are
// thrown away, so the emulated game runs faster with fewer frames shown. Frames are cut where the game flips its
// display buffer (a new DISPFB frame pointer, posted from the EE into the GS stream), never in the middle of a
// frame, and a skipped frame is never presented: the screen keeps the last drawn one. Needs proper testing.
#pragma once

#include <atomic>

namespace PS4GSFrameSkip
{
	enum Mode : int
	{
		Off = 0,
		Auto = 1, // skip the next frame when the GS thread was busy for (nearly) all of the last drawn one
		Half = 2, // every other frame
	};

	// The game's choice (launcher setting, per game); read by the EE thread to post flips.
	extern std::atomic<int> mode;

	// GS thread: the current game frame's draws are discarded.
	extern bool skipping;

	// GS thread state, back to drawing every frame (game start, GS reset, state load).
	void Reset();

	// EE thread, on a write to DISPFB1/DISPFB2: posts a flip to the GS thread when the frame pointer changes.
	void OnDisplayWrite(unsigned mem, unsigned long long value, unsigned long long old_value);

	// GS thread, from FlushPrim: one draw (counted, discarded or not).
	void NoteDraw();

	// GS thread, at VSync: the buffer on screen holds a skipped frame, so don't present it.
	bool DisplaySkipped();

	// Heartbeat: one log line while the option is on.
	void LogInterval(double seconds);
} // namespace PS4GSFrameSkip
