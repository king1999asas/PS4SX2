// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Small controller-driven launcher for the PS4 VM frontend.
#pragma once
#include "GamePlatform.h"
#include <string>

namespace PS4GameMenu
{
	const char* ActivePerformanceProfileName();
	// CPU thread, after CPUThreadInitialize. Empty path means BIOS; false means exit/error.
	bool Select(int& pad, std::string& path, GamePlatform& platform);
	// GS thread only, called from RenderOSD for the launcher or pause panel.
	bool Render();
	// CPU thread: update the full-screen boot artwork and its real startup stage.
	void ShowLoading(unsigned progress, const char* status);
	void HideLoading();
	// CPU thread: publish the pause panel and request a presentation while paused.
	void SetInGameMenu(bool visible, unsigned selected, unsigned upscale = 1, unsigned max_upscale = 1,
		unsigned aspect = 1, bool show_performance_overlay = true, unsigned quick_slot = 1, bool reset_armed = false);
	// CPU thread: the game's name shown in the pause panel's header (empty: none).
	void SetInGameTitle(std::string title);
	// CPU thread: the lines shown under the quick save and quick load rows, with
	// their InGameMenuTone. Takes effect at the next SetInGameMenu.
	void SetInGameQuickStateText(std::string save_text, unsigned save_tone, std::string load_text, unsigned load_tone);
} // namespace PS4GameMenu
