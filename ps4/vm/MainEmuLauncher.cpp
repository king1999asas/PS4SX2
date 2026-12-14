// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) See MainEmuLauncher.h. The Sony emulator itself is never part of
// this project: it lives only in the launcher package the user builds locally.
#include "MainEmuLauncher.h"
#include "MainEmuConfigs.h"
#include "SessionLogs.h"
#include <cstdint>
#include <cstdio>
#include <cerrno>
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
		constexpr const char* AlternateLogDirectory = "/data/PPsuperIA2/emulador/registro-nativo";
		constexpr const char* GameFile = "/data/PPsuperIA2/emulador/juego.txt";
		// (AI-assisted) Lua title configs (SERIAL_config.lua): in-game menu and enabled cheats.
		constexpr const char* LuaDirectory = "/data/PPsuperIA2/emulador/lua";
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
				ok = std::rename(temporary.c_str(), path) == 0;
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

		bool IsDiscId(const std::string& id)
		{
			if (id.size() != 10 || id[4] != '-')
				return false;
			for (size_t i = 0; i < id.size(); ++i)
			{
				const char c = id[i];
				if (i < 4 && !((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')))
					return false;
				if (i > 4 && (c < '0' || c > '9'))
					return false;
			}
			return true;
		}

		bool EnsureLogDirectory(const std::string& path)
		{
			if (mkdir(path.c_str(), 0755) == 0 || errno == EEXIST)
				return true;
			ProbeLog("Main emulator: cannot create log directory %s (errno %d)\n", path.c_str(), errno);
			return false;
		}

		std::string PrepareTraceDirectory(std::string id, std::string& log_root)
		{
			if (!IsDiscId(id))
				return {};
			for (char& c : id)
				if (c >= 'A' && c <= 'Z')
					c += 'a' - 'A';

			std::string activity_dir;
			for (const char* root : {LauncherDirectory, AlternateLogDirectory})
			{
				const std::string dir = std::string(root) + "/" + id;
				if (!EnsureLogDirectory(root) || !EnsureLogDirectory(dir))
					continue;
				if (activity_dir.empty())
					activity_dir = dir;
				const std::string path = dir + "/emulog_" + id + ".txt";
				FILE* file = std::fopen(path.c_str(), "ab");
				if (file && std::fclose(file) == 0)
				{
					log_root = root;
					ProbeLog("Main emulator: prepared native log %s\n", path.c_str());
					return dir;
				}
				ProbeLog("Main emulator: cannot append to %s (errno %d)\n", path.c_str(), errno);
			}
			// Lua can sometimes write actividad.txt even when native log preparation fails.
			return activity_dir;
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

	namespace
	{
		// (AI-assisted) Lua title config for Sony's emulator (Lua 5.3). The emulator loads
		// <--path-patches>/<title id>_config.lua like the PS2 Classics' own configs; the calls used
		// here (getEEObject().ReadMem32/WriteMem32, getEmuObject().GetPad/AddVsyncHook/ThrottleFast/
		// ThrottleMax/ThrottleNorm/SetDisplayAspectWide/SetDisplayAspectNormal, getSpriteObject,
		// getTextureObject and Global_InitGpuResources) are the ones those configs use.
		// Part 1: memory helpers and the cheat runner (follows Patch::handle_extended_t).
		constexpr const char* LuaRuntime = R"LUA(apiRequest(1.1)
local ee = getEEObject()
local emu = getEmuObject()
local function r32(a) return ee.ReadMem32(a & 0x0FFFFFFC) & 0xFFFFFFFF end
local function w32(a, v)
	a = a & 0x0FFFFFFC
	v = v & 0xFFFFFFFF
	if r32(a) ~= v then ee.WriteMem32(a, v) end
end
local function r16(a) return (r32(a) >> ((a & 2) * 8)) & 0xFFFF end
local function w16(a, v)
	local s = (a & 2) * 8
	w32(a, (r32(a) & ~(0xFFFF << s)) | ((v & 0xFFFF) << s))
end
local function r8(a) return (r32(a) >> ((a & 3) * 8)) & 0xFF end
local function w8(a, v)
	local s = (a & 3) * 8
	w32(a, (r32(a) & ~(0xFF << s)) | ((v & 0xFF) << s))
end
local function isnull(m) return ((m & 0x0FFFFFFF) & 0x3FFFFFFC) == 0 end
local function run(c)
	local skip, prev, paddr, count, inc, last, null = 0, 0, 0, 0, 0, 0, false
	local function pointer_write()
		if last == 0 then w8(paddr, inc) elseif last == 1 then w16(paddr, inc) elseif last == 2 then w32(paddr, inc) end
	end
	for i = 1, #c, 3 do
		local k, a, d = c[i], c[i + 1], c[i + 2]
		if k == 0 then w8(a, d)
		elseif k == 1 then w16(a, d)
		elseif k == 2 then w32(a, d)
		elseif skip > 0 then skip = skip - 1
		elseif prev == 0x3040 then w32(paddr, r32(paddr) + a); prev = 0
		elseif prev == 0x3050 then w32(paddr, r32(paddr) - a); prev = 0
		elseif prev == 0x4000 then
			for n = 0, count - 1 do w32(paddr + n * inc, a + d * n) end
			prev = 0
		elseif prev == 0x5000 then
			for n = 0, count - 1 do w8((a + n) & 0x0FFFFFFF, r8(paddr + n)) end
			prev = 0
		elseif prev == 0x6000 then
			null = false
			count = a & 0xFFFF
			if count == 0 then count = 1 end
			last = (a >> 16) & 0xF
			local m = r32(paddr)
			if isnull(m) then null = true end
			paddr = (m + d) & 0xFFFFFFFF
			count = count - 1
			if count == 0 then
				prev = 0
				if not null then pointer_write() end
			else
				prev = 0x6001
			end
		elseif prev == 0x6001 then
			local m = 0
			if not null then
				m = r32(paddr)
				if isnull(m) then null = true end
			end
			paddr = (m + a) & 0xFFFFFFFF
			count = count - 1
			if count == 0 then
				prev = 0
				if not null then pointer_write() end
			else
				if not null then
					m = r32(paddr)
					if isnull(m) then null = true end
				else
					m = 0
				end
				paddr = (m + d) & 0xFFFFFFFF
				count = count - 1
				if count == 0 then
					prev = 0
					if not null then pointer_write() end
				end
			end
		else
			local t = a >> 28
			if t == 0 then w8(a, d); prev = 0
			elseif t == 1 then w16(a, d); prev = 0
			elseif t == 2 then w32(a, d); prev = 0
			elseif t == 3 then
				local s = a & 0xFFFF0000
				if s == 0x30000000 then w8(d, r8(d) + (a & 0xFF)); prev = 0
				elseif s == 0x30100000 then w8(d, r8(d) - (a & 0xFF)); prev = 0
				elseif s == 0x30200000 then w16(d, r16(d) + (a & 0xFFFF)); prev = 0
				elseif s == 0x30300000 then w16(d, r16(d) - (a & 0xFFFF)); prev = 0
				elseif s == 0x30400000 then prev = 0x3040; paddr = d
				elseif s == 0x30500000 then prev = 0x3050; paddr = d end
			elseif t == 4 then
				count = (d >> 16) & 0xFFFF; inc = (d & 0xFFFF) * 4; paddr = a & 0x0FFFFFFF; prev = 0x4000
			elseif t == 5 then
				paddr = a & 0x0FFFFFFF; count = d; prev = 0x5000
			elseif t == 6 then
				paddr = a & 0x0FFFFFFF; inc = d; count = 0; prev = 0x6000
			elseif t == 7 then
				local s = (d >> 20) & 0xF
				if s == 0 then w8(a, r8(a) | (d & 0xFF))
				elseif s == 1 then w16(a, r16(a) | (d & 0xFFFF))
				elseif s == 2 then w8(a, r8(a) & (d & 0xFF))
				elseif s == 3 then w16(a, r16(a) & (d & 0xFFFF))
				elseif s == 4 then w8(a, r8(a) ~ (d & 0xFF))
				elseif s == 5 then w16(a, r16(a) ~ (d & 0xFFFF)) end
			elseif t == 0xD or t == 0xE then
				local ca, cd = a, d
				if t == 0xE then
					ca = 0xD0000000 | (d & 0x0FFFFFFF)
					cd = (a & 0xFFFF) | ((a & 0x00FF0000) << 8) | ((a & 0x0F000000) >> 8) | ((d & 0xF0000000) >> 8)
				end
				local size, cond = (cd >> 16) & 0xF, (cd >> 20) & 0xF
				local m, v
				if size == 0 then m = r16(ca); v = cd & 0xFFFF elseif size == 1 then m = r8(ca); v = cd & 0xFF end
				if m then
					local fail = (cond == 0 and m ~= v) or (cond == 1 and m == v) or (cond == 2 and m >= v) or
						(cond == 3 and m <= v) or (cond == 4 and (m & v) ~= 0) or (cond == 5 and (m & v) == 0) or
						(cond == 6 and (m | v) ~= 0) or (cond == 7 and (m | v) == 0)
					if fail then
						skip = (cd >> 24) & 0xFF
						if skip == 0 then skip = 1 end
					end
					prev = 0
				end
			end
		end
	end
end
)LUA";
		// Part 2 (after "local groups = {...}"): the in-game menu (L3 + R3), drawn with sprites cut
		// from /app0/resources/ui/menu_juego.png (tools/ingame-menu/make_atlas.py has its layout).
		// Sprite 0 carries the game picture once the menu has been opened (see show_game).
		// A separate progress trace for builds which do not emit a native emulog.
		constexpr const char* LuaDiagnostics = R"LUA(local trace_tick
do
	local frames, buttons, previous = 0, 0, 0
	local last_action
	local function hexreg(reader, ...)
		local ok, value = pcall(reader, ...)
		if ok and math.type(value) == "integer" then
			return string.format("%08x", value & 0xffffffff)
		end
		return "?"
	end
	local function record(label, pressed)
		local line = string.format("%s vsync=%d ee_pc=%s ee_ra=%s ee_sp=%s pad_or=%04x pressed=%04x\n",
			label, frames, hexreg(ee.GetPc), hexreg(ee.GetGpr, 31), hexreg(ee.GetGpr, 29), buttons, pressed)
		local f = io.open(trace_path, "a")
		if f then
			f:write(line)
			f:close()
		end
	end
	pcall(record, "inicio", 0)
	trace_tick = function(pad)
		frames = frames + 1
		buttons = buttons | pad
		local pressed = pad & ~previous & 0xf000
		previous = pad
		if pressed ~= 0 then
			last_action = frames
			pcall(record, "pulsacion", pressed)
		elseif last_action then
			local age = frames - last_action
			if age == 1 or age == 4 or age == 16 then pcall(record, "despues", 0) end
			if age >= 16 then last_action = nil end
		end
		if frames == 1 or frames % 60 == 0 then
			pcall(record, "actividad", 0)
			buttons = 0
		end
	end
end
)LUA";

		constexpr const char* LuaMenu = R"LUA(local B_UP, B_DOWN, B_LEFT, B_RIGHT = 0x0010, 0x0040, 0x0080, 0x0020
local B_CROSS, B_CIRCLE, B_L3R3 = 0x4000, 0x2000, 0x0006
local M = {open = false, sel = 1, prev = 0, aspect = 1, speed = 1, cheats = #groups > 0, dirty = true}
local spr, tex = {}, nil
local sprites_ok = pcall(function()
	tex = getTextureObject(1)
	for i = 0, 5 do spr[i] = getSpriteObject(i) end
end)
-- The emulator aborts (File not found) when a texture is missing, and a relative name is taken
-- from --path-postproc or the working folder: load only an absolute path that opens.
local MENU_PNG = "/app0/resources/ui/menu_juego.png"
local texture_ok = false
Global_InitGpuResources = function()
	if not tex or not io or not io.open then return end
	local ok, file = pcall(io.open, MENU_PNG, "rb")
	if not ok or not file then return end
	file:close()
	texture_ok = pcall(function() tex.Load(MENU_PNG) end)
end
local PX, PY = 410, 160
local function place(s, u, v, w, h, x, y)
	s.BindTexture(1)
	s.BindFragmentShader(0)
	s.SetPosUV(u, v)
	s.SetSizeUV(w, h)
	s.SetPosXY(x, y)
	s.SetSizeXY(w, h)
	s.Enable()
end
-- Once a sprite has been enabled the emulator stops drawing the game by itself and draws only
-- the enabled sprites, for good: from the first opening on, sprite 0 shows the game (texture 0,
-- the PS2 picture, whose UV the emulator fills in) at 16:9 or at its own 4:3 width (1552).
local game_shown = false
local function show_game()
	local w = M.aspect == 1 and 1920 or 1552
	local s = spr[0]
	s.BindTexture(0)
	s.BindFragmentShader(0)
	s.SetPosUV(0, 0)
	s.SetSizeUV(640, 448)
	s.SetPosXY((1920 - w) // 2, 0)
	s.SetSizeXY(w, 1080)
	s.Enable()
	game_shown = true
end
local function value_index(row)
	if row == 2 then return M.aspect == 1 and 0 or 1 end
	if row == 3 then return M.speed + 1 end
	if #groups == 0 then return 7 end
	return M.cheats and 5 or 6
end
local function draw()
	if not sprites_ok or not texture_ok then return end
	if M.open or game_shown then show_game() end
	if not M.open then
		for i = 1, 5 do spr[i].Disable() end
		return
	end
	-- Atlas (tools/ingame-menu/make_atlas.py): panel, the highlighted rows and the value pills,
	-- all opaque because the emulator may draw sprites without alpha blending.
	place(spr[1], 0, 0, 1100, 760, PX, PY)
	place(spr[2], 0, 770 + (M.sel - 1) * 100, 1020, 96, PX + 40, PY + 136 + (M.sel - 1) * 104)
	for row = 2, 4 do
		local n = value_index(row)
		local base = row == M.sel and 1400 or 1280
		place(spr[row + 1], (n % 4) * 270, base + (n // 4) * 60, 260, 56, PX + 780, PY + 156 + (row - 1) * 104)
	end
end
local function change(row, dir)
	if row == 2 then
		M.aspect = M.aspect == 1 and 2 or 1
		if M.aspect == 1 then emu.SetDisplayAspectWide() else emu.SetDisplayAspectNormal() end
	elseif row == 3 then
		M.speed = (M.speed - 1 + dir) % 3 + 1
		if M.speed == 1 then emu.ThrottleNorm() end
	elseif row == 4 and #groups > 0 then
		M.cheats = not M.cheats
	end
end
local function input()
	local pad = emu.GetPad() or 0
	local pressed = pad & ~M.prev
	M.prev = pad
	if (pad & B_L3R3) == B_L3R3 and (pressed & B_L3R3) ~= 0 then
		M.open = not M.open
		M.dirty = true
		return
	end
	if not M.open or pressed == 0 then return end
	if (pressed & B_UP) ~= 0 then M.sel = (M.sel - 2) % 4 + 1
	elseif (pressed & B_DOWN) ~= 0 then M.sel = M.sel % 4 + 1
	elseif (pressed & B_LEFT) ~= 0 then change(M.sel, -1)
	elseif (pressed & B_RIGHT) ~= 0 then change(M.sel, 1)
	elseif (pressed & B_CROSS) ~= 0 then
		if M.sel == 1 then M.open = false
		else change(M.sel, 1) end
	elseif (pressed & B_CIRCLE) ~= 0 then M.open = false end
	M.dirty = true
end
local function frame()
	pcall(input)
	if trace_tick then pcall(trace_tick, M.prev) end
	if M.cheats then
		for _, g in ipairs(groups) do pcall(run, g) end
	end
	if M.speed == 2 then pcall(emu.ThrottleFast) elseif M.speed == 3 then pcall(emu.ThrottleMax) end
	if M.dirty then
		M.dirty = false
		pcall(draw)
	end
end
emu.AddVsyncHook(function() pcall(frame) end)
)LUA";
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

	bool UsesTitleLua(const std::string& serial)
	{
		return serial != "SLES-52768" || !Bundled();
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
		const std::string& cheat_groups)
	{
		mkdir(LauncherDirectory, 0777);
		std::string text = "# Escrito por PPsuperIA2: " + name + "\n";
		text += "--image-disc1=\"" + image_path + "\"\n";
		if (!serial.empty())
			text += "--ps2-title-id=" + serial + "\n";
		std::string log_root = LauncherDirectory;
		const bool log_emulator = PS4SessionLogs::FullDiagnostics() || access("/data/PPsuperIA2/vm-emulador-log", F_OK) == 0;
		const bool bundled = Bundled();
		const bool clean_strike_force = !UsesTitleLua(serial);
		const std::string lua_title_id = serial.empty() ? std::string("SLUS-99999") : serial;
		const std::string dir = log_emulator ? PrepareTraceDirectory(lua_title_id, log_root) : std::string();
		if (clean_strike_force)
		{
			// Keep native logging, but do not load the kit's menu, cheats or Lua frame hook.
			// Leave any existing Lua file, VMCs and user settings intact.
			text += "# Strike Force: prueba Primal sin menu Lua de PPsuperIA2\n";
			ProbeLog("Main emulator: clean Strike Force comparison (no launcher Lua)\n");
		}
		// (AI-assisted) In-game menu and cheats: a Lua title config for this game. The emulator loads
		// <path-patches>/<title id>_config.lua, as the PS2 Classics do from /app0/patches; without a
		// serial the title id of config-emu-ps4.txt (SLUS-99999) is the one used.
		else
		{
			mkdir(LuaDirectory, 0777);
			const std::string lua_path = std::string(LuaDirectory) + "/" + lua_title_id + "_config.lua";
			const std::string diagnostics = dir.empty() ? "local trace_tick\n" :
				"local trace_path = '" + dir + "/actividad.txt'\n" + LuaDiagnostics;
			const std::string lua = "-- PPsuperIA2: menú del juego (L3 + R3) y trucos de " + lua_title_id +
			                        ". Se escribe al abrir el juego; no lo edites.\n" + LuaRuntime + diagnostics + "local groups = {\n" +
			                        cheat_groups + "}\n" + LuaMenu;
			if (WriteText(lua_path.c_str(), lua))
				text += std::string("--path-patches=\"") + LuaDirectory + "\"\n";
			else
			{
				ProbeLog("Main emulator: could not write %s\n", lua_path.c_str());
				message = "No se pudo guardar el menú y los trucos. Comprueba el espacio en /data/PPsuperIA2.";
				return false;
			}
		}
		text += std::string("--ps2-lang=") + LanguageName() + "\n";
		// Older installations may already have full diagnostics enabled without the
		// main emulator's dedicated log marker. Honor both at launch.
		text += "--path-emulog=\"" + log_root + "\"\n";
		text += log_emulator ? "--emulog-file=1\n" : "--emulog-file=0\n";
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
		if (bundled)
		{
			// Combined package: main() execs the emulator once the launcher has closed.
			s_exec_requested = true;
			ProbeLog("Main emulator: %s serial=%s config=%s user=%s cheats=%s -> exec %s\n", image_path.c_str(), serial.c_str(),
				known ? "yes" : "no", user.empty() ? "no" : "yes", clean_strike_force || cheat_groups.empty() ? "no" : "yes", BundledEboot);
			message = clean_strike_force ? "Strike Force: iniciando sin menú Lua ni trucos." : "Abriendo " + name + " con PPsuperIA2...";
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

	static unsigned ExportLogDirectory(const std::string& root, const std::string& target)
	{
		DIR* source = opendir(root.c_str());
		if (!source)
			return 0;
		mkdir(target.c_str(), 0777);
		unsigned copied = 0;
		while (dirent* entry = readdir(source))
		{
			const std::string name(entry->d_name);
			if (IsDiscId(name))
			{
				const std::string from = root + "/" + name;
				DIR* game = opendir(from.c_str());
				if (!game)
					continue;
				const std::string to = target + "/" + name;
				mkdir(to.c_str(), 0777);
				while (dirent* file = readdir(game))
				{
					const std::string log(file->d_name);
					if (log.ends_with(".txt") && (log.starts_with("emulog") || log == "actividad.txt") &&
						CopyFile(from + "/" + log, to + "/" + log))
						++copied;
				}
				closedir(game);
				continue;
			}
			if (name.size() < 5 || name.compare(name.size() - 4, 4, ".txt") != 0)
				continue;
			if (CopyFile(root + "/" + name, target + "/" + name))
				++copied;
		}
		closedir(source);
		return copied;
	}

	void ExportLogs()
	{
		std::string target;
		for (int i = 0; i < 8 && target.empty(); ++i)
		{
			const std::string logs = "/mnt/usb" + std::to_string(i) + "/logs";
			struct stat info{};
			if (stat(logs.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && access(logs.c_str(), W_OK) == 0)
				target = logs + "/emulador";
		}
		if (target.empty())
			return;
		unsigned copied = ExportLogDirectory(LauncherDirectory, target);
		copied += ExportLogDirectory(AlternateLogDirectory, target + "/registro-nativo");
		ProbeLog("Main emulator: copied %u log/config files to %s\n", copied, target.c_str());
	}
} // namespace PPEmu
