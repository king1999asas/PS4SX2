// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Opens a disc image with PPsuperIA2's main emulator: Sony's PS2
// emulator, taken by the user from their own copy of a PS2 Classics game and
// packaged beside PPsuperIA2 (/app0/emulador) or as a separate package. It reads
// the game to boot from /data/PPsuperIA2/emulador/juego.txt (--config-opt).
#pragma once
#include <string>

namespace PPEmu
{
	// Title ID of the launcher package; /data/PPsuperIA2/emulador-titleid.txt overrides it.
	std::string LauncherTitleId();
	// Writes juego.txt for this image (path, serial, system language and the
	// game's known settings) and asks the system to open the launcher.
	// cheats_lua: the game's enabled cheats as the emulator's Lua title config
	// (Patch::BuildMainEmulatorLua); empty = none.
	// False: message says why. True: message is the status to show meanwhile.
	bool Launch(const std::string& image_path, const std::string& serial, const std::string& name, std::string& message,
		const std::string& cheats_lua = {});
	// True when Sony's emulator is packaged beside PS4SX2 (one combined PKG,
	// /app0/emulador/eboot.bin). Launch then asks main() to replace PS4SX2 with it.
	bool Bundled();
	bool ExecRequested();
	const char* ExecPath();
	// Copies the main emulator's logs (/data/PPsuperIA2/emulador/*.txt) to logs/emulador
	// on the first USB drive that has a logs folder.
	void ExportLogs();
} // namespace PPEmu
