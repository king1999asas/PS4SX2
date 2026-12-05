// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Opens a disc image with Sony's PS2 emulator (Primal) through the
// separately installed "Lanzador PS2 (Primal)" package. That package reads the
// game to boot from /data/ps2launcher/juego.txt (--config-opt in its own config).
#pragma once
#include <string>

namespace PS4Primal
{
	// Title ID of the launcher package; /data/PS4SX2/primal-titleid.txt overrides it.
	std::string LauncherTitleId();
	// Writes juego.txt for this image (path, serial, system language and the
	// game's known settings) and asks the system to open the launcher.
	// False: message says why. True: message is the status to show meanwhile.
	bool Launch(const std::string& image_path, const std::string& serial, const std::string& name, std::string& message);
	// True when Sony's emulator is packaged beside PS4SX2 (one combined PKG,
	// /app0/primal/eboot.bin). Launch then asks main() to replace PS4SX2 with it.
	bool Bundled();
	bool ExecRequested();
	const char* ExecPath();
	// Copies the Primal emulator's logs (/data/ps2launcher/*.txt) to logs/primal
	// on the first USB drive that has a logs folder.
	void ExportLogs();
} // namespace PS4Primal
