// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) "Saltar fotogramas": when the GS thread can't keep up, the draws of every other game frame are
// thrown away, so the emulated game runs faster with fewer frames shown. Frames are cut where the game ends one,
// never in the middle, and a skipped frame is never presented: the screen keeps the last drawn one. Needs proper
// testing.
//
// Where a game frame ends, in order of trust:
//  1. the game points the display at another buffer (DISPFB's FBP, DBX or DBY change), posted from the EE;
//  2. the game rewrites DISPFB with the same value once per frame (not on every vsync), also from the EE;
//  3. the game copies its finished frame into the displayed buffer: the first draw to another buffer after
//     draws to the displayed one starts the next frame (seen on the GS thread).
// PKG-96 used only 1, and Bee Movie never changes DISPFB in game, so nothing was skipped there.
#pragma once

#include <atomic>

namespace PS4GSFrameSkip
{
	enum Mode : int
	{
		Off = 0,
		Auto = 1, // skip the next frame when the GS thread was busy for (nearly) all of the last drawn one
		Half = 2, // every other frame
		AutoMax = 3, // like Auto, and up to four skipped frames in a row while the GS thread stays saturated
	};

	// The game's choice (launcher setting, per game); read by the EE thread to post display writes.
	extern std::atomic<int> mode;

	// GS thread: the current game frame's draws are discarded.
	extern bool skipping;
	// GS thread: and its vertices aren't even queued (GSState's PS4Skip* handlers). Only when a display write ends
	// the frame: a frame copied to the screen is found from its draws, which these handlers don't make.
	extern bool lite_skip;
	// GS thread: vertex work in a skipped frame, which queues no draws, so a display write can tell frames apart.
	inline unsigned skipped_work = 0;
	inline void NoteSkippedWork() { skipped_work++; }

	// GS thread state, back to drawing every frame (game start, GS reset, state load).
	void Reset();

	// EE thread, on a write to DISPFB1/DISPFB2 (before it is stored) or PMODE.
	void OnDisplayWrite(unsigned mem, unsigned long long value, unsigned long long old_value);
	void OnPmodeWrite();

	// GS thread, from FlushPrim before the draw: one draw, and whether it targets the displayed buffer.
	void NoteDraw(bool to_display);

	// GS thread, at each VSync.
	void NoteVSync();

	// GS thread, at VSync: the buffer on screen holds a skipped frame, so don't present it.
	bool DisplaySkipped();

	// Heartbeat: one log line while the option is on.
	void LogInterval(double seconds);
} // namespace PS4GSFrameSkip
