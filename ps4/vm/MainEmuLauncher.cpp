// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) See MainEmuLauncher.h. The Sony emulator itself is never part of
// this project: it lives only in the launcher package the user builds locally.
#include "MainEmuLauncher.h"
#include "MainEmuConfigs.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

extern void ProbeLog(const char* format, ...);

// Declared here instead of through the Orbis headers so the parameter block's
// layout (LightningMods' LncAppParam, as used by Itemzflow) is explicit.
extern "C" {
struct PPEmuLncAppParam
{
	uint32_t size;
	uint32_t user_id;
	uint32_t app_opt;
	uint64_t crash_report;
	uint32_t check_flag; // 2: skip the system update check
};
// Not in the SDK's stub libraries: looked up at run time in libSceSystemService.
int sceKernelLoadStartModule(const char* name, size_t argc, const void* argv, uint32_t flags, void* option, int* result);
int sceKernelDlsym(int handle, const char* symbol, void** address);
int32_t sceSystemServiceParamGetInt(int32_t param_id, int32_t* value);
int32_t sceUserServiceGetInitialUser(int32_t* user_id);
}

namespace PPEmu
{
	namespace
	{
		constexpr const char* LauncherDirectory = "/data/PPsuperIA2/emulador";
		constexpr const char* GameFile = "/data/PPsuperIA2/emulador/juego.txt";
		// (AI-assisted) Lua title configs with the enabled cheats (SERIAL_config.lua).
		constexpr const char* CheatsDirectory = "/data/PPsuperIA2/emulador/trucos";
		constexpr const char* UserConfigDirectory = "/data/PPsuperIA2/ajustes-emulador";
		constexpr const char* TitleIdFile = "/data/PPsuperIA2/emulador-titleid.txt";
		constexpr const char* DefaultTitleId = "SLUS99999";
		constexpr int32_t ParamIdLanguage = 1;
		constexpr const char* BundledEboot = "/app0/emulador/eboot.bin";
		bool s_exec_requested = false;

		std::string ReadText(const std::string& path, size_t limit)
		{
			std::string text;
			if (FILE* file = std::fopen(path.c_str(), "rb"))
			{
				char buffer[4096];
				size_t read = 0;
				while (text.size() < limit && (read = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
					text.append(buffer, read);
				std::fclose(file);
			}
			if (text.size() > limit)
				text.resize(limit);
			return text;
		}

		bool WriteText(const char* path, const std::string& text)
		{
			const std::string temporary = std::string(path) + ".tmp";
			FILE* file = std::fopen(temporary.c_str(), "wb");
			if (!file)
				return false;
			bool ok = std::fwrite(text.data(), 1, text.size(), file) == text.size();
			ok = std::fclose(file) == 0 && ok;
			if (ok)
			{
				std::remove(path);
				ok = std::rename(temporary.c_str(), path) == 0;
			}
			if (!ok)
				std::remove(temporary.c_str());
			return ok;
		}

		// Names accepted by the emulator's --ps2-lang, from the PS4 system language.
		const char* LanguageName()
		{
			int32_t language = -1;
			if (sceSystemServiceParamGetInt(ParamIdLanguage, &language) != 0)
				return "system";
			switch (language)
			{
				case 0: return "japanese";
				case 1: return "english";
				case 2: case 22: return "french";
				case 3: case 20: return "spanish";
				case 4: return "german";
				case 5: return "italian";
				case 6: return "dutch";
				case 7: return "portuguese";
				case 8: return "russian";
				case 9: return "korean";
				case 10: return "traditonal-chinese"; // the emulator's own spelling
				case 11: return "simplified-chinese";
				case 12: return "finnish";
				case 13: return "swedish";
				case 14: return "danish";
				case 15: return "norwegian";
				case 16: return "polish";
				case 17: return "portuguese-brazil";
				case 18: return "english-uk";
				default: return "system";
			}
		}

		const char* KnownConfig(const std::string& serial)
		{
			for (const GameConfig& config : GameConfigs)
			{
				if (serial == config.serial)
					return config.lines;
			}
			return nullptr;
		}

		using LaunchAppFunction = int32_t (*)(const char* title_id, const char* argv[], PPEmuLncAppParam* param);

		LaunchAppFunction FindLaunchApp(const char*& name)
		{
			const int module = sceKernelLoadStartModule("/system/common/lib/libSceSystemService.sprx", 0, nullptr, 0, nullptr, nullptr);
			if (module < 0)
			{
				ProbeLog("Main emulator: libSceSystemService load -> %#x\n", static_cast<unsigned>(module));
				return nullptr;
			}
			for (const char* candidate : {"sceLncUtilLaunchApp", "sceSystemServiceLaunchApp"})
			{
				void* address = nullptr;
				if (sceKernelDlsym(module, candidate, &address) == 0 && address)
				{
					name = candidate;
					return reinterpret_cast<LaunchAppFunction>(address);
				}
			}
			ProbeLog("Main emulator: no launch function in libSceSystemService (module %#x)\n", static_cast<unsigned>(module));
			return nullptr;
		}

		bool CopyFile(const std::string& from, const std::string& to)
		{
			FILE* in = std::fopen(from.c_str(), "rb");
			if (!in)
				return false;
			FILE* out = std::fopen(to.c_str(), "wb");
			if (!out)
			{
				std::fclose(in);
				return false;
			}
			char buffer[64 * 1024];
			size_t read = 0;
			bool ok = true;
			while (ok && (read = std::fread(buffer, 1, sizeof(buffer), in)) > 0)
				ok = std::fwrite(buffer, 1, read, out) == read;
			std::fclose(in);
			return std::fclose(out) == 0 && ok;
		}
	} // namespace

	std::string LauncherTitleId()
	{
		std::string id = ReadText(TitleIdFile, 64);
		while (!id.empty() && (id.back() == '\n' || id.back() == '\r' || id.back() == ' '))
			id.pop_back();
		return id.size() == 9 ? id : std::string(DefaultTitleId);
	}

	bool Bundled()
	{
		return access(BundledEboot, F_OK) == 0;
	}

	bool ExecRequested()
	{
		return s_exec_requested;
	}

	const char* ExecPath()
	{
		return BundledEboot;
	}

	bool Launch(const std::string& image_path, const std::string& serial, const std::string& name, std::string& message,
		const std::string& cheats_lua)
	{
		mkdir(LauncherDirectory, 0777);
		std::string text = "# Escrito por PPsuperIA2: " + name + "\n";
		text += "--image-disc1=\"" + image_path + "\"\n";
		if (!serial.empty())
			text += "--ps2-title-id=" + serial + "\n";
		// (AI-assisted) Cheats: the emulator loads <path-patches>/<title id>_config.lua, as the
		// PS2 Classics do from /app0/patches. Only pointed there when this game has cheats on.
		bool cheats = false;
		if (!serial.empty())
		{
			mkdir(CheatsDirectory, 0777);
			const std::string lua_path = std::string(CheatsDirectory) + "/" + serial + "_config.lua";
			if (cheats_lua.empty())
				unlink(lua_path.c_str());
			else if (WriteText(lua_path.c_str(), cheats_lua))
			{
				text += std::string("--path-patches=\"") + CheatsDirectory + "\"\n";
				cheats = true;
			}
			else
				ProbeLog("Main emulator: could not write %s\n", lua_path.c_str());
		}
		text += std::string("--ps2-lang=") + LanguageName() + "\n";
		// The emulator's own log only when asked for (/data/PPsuperIA2/vm-emulador-log):
		// writing it while a game streams from disc can cause hitches.
		text += "--path-emulog=\"/data/PPsuperIA2/emulador\"\n";
		text += access("/data/PPsuperIA2/vm-emulador-log", F_OK) == 0 ? "--emulog-file=1\n" : "--emulog-file=0\n";
		const char* known = serial.empty() ? nullptr : KnownConfig(serial);
		if (known)
			text += std::string("# Ajustes conocidos para ") + serial + "\n" + known;
		const std::string user = serial.empty() ? std::string() :
		                         ReadText(std::string(UserConfigDirectory) + "/" + serial + ".txt", 16 * 1024);
		if (!user.empty())
			text += "# Ajustes propios (" + std::string(UserConfigDirectory) + "/" + serial + ".txt)\n" + user + "\n";
		if (!WriteText(GameFile, text))
		{
			message = "No se pudo escribir /data/PPsuperIA2/emulador/juego.txt.";
			ProbeLog("Main emulator: could not write %s\n", GameFile);
			return false;
		}
		if (Bundled())
		{
			// Combined package: main() execs the emulator once the launcher has closed.
			s_exec_requested = true;
			ProbeLog("Main emulator: %s serial=%s config=%s user=%s cheats=%s -> exec %s\n", image_path.c_str(), serial.c_str(),
				known ? "yes" : "no", user.empty() ? "no" : "yes", cheats ? "yes" : "no", BundledEboot);
			message = "Abriendo " + name + " con PPsuperIA2...";
			return true;
		}
		int32_t user_id = 0;
		sceUserServiceGetInitialUser(&user_id);
		PPEmuLncAppParam param{};
		param.size = sizeof(param);
		param.user_id = static_cast<uint32_t>(user_id);
		param.check_flag = 2;
		const std::string title_id = LauncherTitleId();
		const char* function_name = "none";
		const LaunchAppFunction launch_app = FindLaunchApp(function_name);
		if (!launch_app)
		{
			message = "Esta PS4 no permite abrir el emulador PPsuperIA2 (no se encontró la función del sistema).";
			return false;
		}
		const int32_t result = launch_app(title_id.c_str(), nullptr, &param);
		ProbeLog("Main emulator: %s serial=%s config=%s user=%s %s(%s) -> %#x\n", image_path.c_str(), serial.c_str(),
			known ? "yes" : "no", user.empty() ? "no" : "yes", function_name, title_id.c_str(), static_cast<unsigned>(result));
		if (result < 0)
		{
			const unsigned code = static_cast<unsigned>(result);
			char detail[160];
			if (code == 0x80940031u || code == 0x80940005u)
				std::snprintf(detail, sizeof(detail), "No se encuentra el emulador PPsuperIA2 (%s): instala el PKG PPsuperIA2 completo.", title_id.c_str());
			else if (code == 0x8094000cu)
				std::snprintf(detail, sizeof(detail), "El emulador PPsuperIA2 ya está abierto: ciérralo desde el menú de la PS4 y vuelve a probar.");
			else
				std::snprintf(detail, sizeof(detail), "No se pudo abrir el emulador PPsuperIA2 (error %#x).", code);
			message = detail;
			return false;
		}
		message = "Abriendo " + name + " con PPsuperIA2...";
		return true;
	}

	void ExportLogs()
	{
		DIR* source = opendir(LauncherDirectory);
		if (!source)
			return;
		std::string target;
		for (int i = 0; i < 8 && target.empty(); ++i)
		{
			const std::string logs = "/mnt/usb" + std::to_string(i) + "/logs";
			struct stat info{};
			if (stat(logs.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && access(logs.c_str(), W_OK) == 0)
				target = logs + "/emulador";
		}
		if (target.empty())
		{
			closedir(source);
			return;
		}
		mkdir(target.c_str(), 0777);
		unsigned copied = 0;
		while (dirent* entry = readdir(source))
		{
			const std::string name(entry->d_name);
			if (name.size() < 5 || name.compare(name.size() - 4, 4, ".txt") != 0)
				continue;
			if (CopyFile(std::string(LauncherDirectory) + "/" + name, target + "/" + name))
				++copied;
		}
		closedir(source);
		ProbeLog("Main emulator: copied %u log/config files to %s\n", copied, target.c_str());
	}
} // namespace PPEmu
