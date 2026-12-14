// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Uses the same Vulkan/ImGui presentation as the in-game HUD.
#include "GameMenu.h"
#include "InGameMenuState.h"
#include "PhysicalDisc.h"
#include "CoverDownload.h"
#include "GameHackingCheats.h"
#include "ReleaseCheck.h"
#include "MainEmuLauncher.h"
#include "GameDatabase.h"
#include "GameList.h"
#include "Patch.h"
#include "ps2/BiosTools.h"
#include "CDVD/IsoFileFormats.h"
#include "common/Error.h"
#include "MTGS.h"
#include "GS/GS.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "common/Threading.h"
#include "common/Timer.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "stb_image.h"
#include <orbis/Pad.h>
#include <orbis/AudioOut.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cfloat>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <pthread.h>
#include <set>
#include <string>
#include <tuple>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

extern void ProbeLog(const char* format, ...);

namespace PS4GameMenu
{
	namespace
	{
		constexpr const char* Directory = "/data/PPsuperIA2/roms";
		constexpr const char* CoversDirectory = "/data/PPsuperIA2/covers";
		constexpr const char* FavoritesFile = "/data/PPsuperIA2/favorites.txt";
		constexpr const char* RecentFile = "/data/PPsuperIA2/recent.txt";
		// Extra games folder chosen in Settings (USB or internal), scanned with Directory.
		constexpr const char* GamesFolderFile = "/data/PPsuperIA2/games-folder.txt";
		// Folder browser cards: the Settings entry, "use this folder" and folders.
		constexpr const char* GamesFolderPath = "ps4sx2://games-folder";
		constexpr const char* UseFolderPath = "ps4sx2://use-folder";
		constexpr const char* FolderPrefix = "ps4sx2://folder/"; // + absolute path; empty = drive list
		constexpr const char* BiosDirectory = "/data/PPsuperIA2/bios";
		// Library card that boots the PS2 BIOS with no disc (original system menu).
		// Not a real file path; Select() returns an empty path for it.
		constexpr const char* BiosEntryPath = "ps4sx2://bios";
		constexpr const char* BiosEntryName = "Menú del sistema PS2 (BIOS)";
		constexpr const char* UiAssetsDirectory = "/app0/resources/ui";
		constexpr const char* IntroDirectory = "/app0/resources/intro";
		enum class LibraryView : unsigned
		{
			Library,
			Disc,
			Recent,
			Favorites,
			Settings,
			Cheats, // opened with OPTIONS on a game; not part of the sidebar
			Folders, // games folder browser, opened from Settings; not part of the sidebar
		};
		struct CoverImage
		{
			std::string path;
			int width = 0;
			int height = 0;
			std::vector<unsigned char> pixels;
		};
		struct Item
		{
			std::string name;
			std::string path;
			std::shared_ptr<CoverImage> cover;
			bool favorite = false;
			std::string serial;
			GamePlatform platform = GamePlatform::Unknown;
			std::string detail; // Settings cards: current value
			u32 crc = 0; // ELF CRC of disc images (cheat and patch files are named SERIAL_CRC)
			std::string help; // Cheat cards: description
		};
		struct CoverTexture
		{
			std::shared_ptr<CoverImage> source;
			ImTextureData* texture = nullptr;
		};
		struct DiscProbe
		{
			pthread_t thread{};
			bool active = false;
			std::atomic<bool> done{false};
			std::unique_ptr<PS4Disc::Reader> reader;
			std::string error;
			bool Start()
			{
				if (active) return false;
				reader.reset();
				error.clear();
				done.store(false, std::memory_order_relaxed);
				const int result = pthread_create(&thread, nullptr, [](void* context) -> void* {
					auto* probe = static_cast<DiscProbe*>(context);
					probe->reader = PS4Disc::Reader::Open(probe->error);
					probe->done.store(true, std::memory_order_release);
					return nullptr;
				}, this);
				active = result == 0;
				if (!active) error = "No se pudo iniciar la detección del disco.";
				return active;
			}
			bool Collect()
			{
				if (!active || !done.load(std::memory_order_acquire)) return false;
				pthread_join(thread, nullptr);
				active = false;
				return true;
			}
			~DiscProbe() { if (active) pthread_join(thread, nullptr); }
		};
		struct UiImage
		{
			std::string name;
			std::shared_ptr<CoverImage> source;
		};
		// Only accessed by GS callbacks. The CPU owns a separate list for selection.
		std::vector<Item> s_items;
		size_t s_selected = 0;
		bool s_visible = false;
		bool s_connected = false;
		bool s_sidebar_focused = false;
		bool s_main_emu = false; // (AI-assisted) "Emulador de PS2: PPsuperIA2" is on (for the game chips)
		bool s_exit_dialog_visible = false;
		bool s_exit_confirm = false;
		LibraryView s_library_view = LibraryView::Library;
		bool s_loading_visible = false;
		bool s_loading_carousel = false;
		unsigned s_loading_progress = 0;
		float s_loading_carousel_phase = 0.0f;
		std::string s_loading_status;
		bool s_intro_visible = false;
		std::shared_ptr<CoverImage> s_intro_frame;
		ImTextureData* s_intro_texture = nullptr;
		// One atomic snapshot shared by CPU and GS; field widths are defined
		// in InGameMenuState.h so publication and rendering stay consistent.
		std::atomic<unsigned> s_in_game_state{0};
		// Quick save/load status lines. GS thread only: the CPU thread changes
		// them through RunOnGSThread (SetInGameQuickStateText).
		std::string s_quick_save_text;
		std::string s_quick_load_text;
		std::string s_in_game_title; // GS thread only (SetInGameTitle)
		unsigned s_quick_save_tone = 0;
		unsigned s_quick_load_tone = 0;
		std::string s_status;
		std::vector<CoverTexture> s_cover_textures;
		std::vector<UiImage> s_ui_images;

		std::shared_ptr<CoverImage> LoadImageFile(const std::string& image_path, const char* kind, bool log_success = true)
		{
			int width = 0, height = 0, channels = 0;
			unsigned char* decoded = stbi_load(image_path.c_str(), &width, &height, &channels, 4);
			if (!decoded || width <= 0 || height <= 0 || static_cast<size_t>(width) * static_cast<size_t>(height) > 8 * 1024 * 1024)
			{
				if (decoded)
					stbi_image_free(decoded);
				ProbeLog("Game menu: invalid or oversized %s %s\n", kind, image_path.c_str());
				return {};
			}
			auto cover = std::make_shared<CoverImage>();
			cover->path = image_path;
			cover->width = width;
			cover->height = height;
			cover->pixels.assign(decoded, decoded + static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
			stbi_image_free(decoded);
			if (log_success)
				ProbeLog("Game menu: %s loaded %s (%dx%d)\n", kind, image_path.c_str(), width, height);
			return cover;
		}

		std::shared_ptr<CoverImage> LoadCover(const std::string& name)
		{
			const size_t dot = name.find_last_of('.');
			if (dot == std::string::npos)
				return {};
			const std::string stem = name.substr(0, dot);
			const char* const extensions[] = {".png", ".jpg", ".jpeg", ".PNG", ".JPG", ".JPEG"};
			for (const char* extension : extensions)
			{
				const std::string candidate = std::string(CoversDirectory) + "/" + stem + extension;
				struct stat info{};
				if (stat(candidate.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0)
					return LoadImageFile(candidate, "cover");
			}
			return {};
		}

		// Read the disc serial from the image instead of guessing from its display
		// name. This keeps automatic cover downloads working for ISO, BIN and CHD.
		void ReadImageInfo(Item& item)
		{
			if (item.path.empty())
				return;
			GameList::Entry entry;
			if (!GameList::PopulateEntryFromPath(item.path, &entry))
			{
				ProbeLog("Game menu: metadata unavailable for %s\n", item.path.c_str());
				return;
			}
			item.platform = entry.type == GameList::EntryType::PS1Disc ? GamePlatform::PS1 :
				entry.type == GameList::EntryType::PS2Disc ? GamePlatform::PS2 : GamePlatform::Unknown;
			item.serial = entry.serial;
			item.crc = entry.crc;
			std::transform(item.serial.begin(), item.serial.end(), item.serial.begin(), [](unsigned char c) {
				return static_cast<char>(std::toupper(c));
			});
			ProbeLog("Game menu: image metadata %s -> serial=%s platform=%s\n", item.path.c_str(), item.serial.c_str(),
				item.platform == GamePlatform::PS1 ? "PS1" : item.platform == GamePlatform::PS2 ? "PS2" : "unknown");
		}

		void LoadUiAssets()
		{
			if (!s_ui_images.empty())
				return;
			static constexpr const char* names[] = {
				"menu_logo", "status_controle", "controle_x", "controle_bola", "loading_carousel_1", "loading_carousel_2",
				"loading_carousel_3", "loading_carousel_4"};
			for (const char* name : names)
			{
				const std::string path = std::string(UiAssetsDirectory) + "/" + name + ".png";
				s_ui_images.push_back({name, LoadImageFile(path, "UI asset")});
			}
			// (AI-assisted) Reuse the package background at runtime so the PS4 tile
			// and emulator loading screen always show the exact same artwork.
			// PPsuperIA2 loading background (red, with the name); pic1 if it is missing.
			auto loading_background = LoadImageFile(std::string(UiAssetsDirectory) + "/loading_fondo.png", "loading background");
			if (!loading_background)
				loading_background = LoadImageFile("/app0/sce_sys/pic1.png", "loading background");
			s_ui_images.push_back({"loading_background", loading_background});
			ProbeLog("Game menu: loaded %zu UI button assets\n", s_ui_images.size());
		}

		std::shared_ptr<CoverImage> FindUiAsset(const char* name)
		{
			for (const UiImage& image : s_ui_images)
				if (image.name == name)
					return image.source;
			return {};
		}

		void ClearCoverTextures()
		{
			for (CoverTexture& cover : s_cover_textures)
			{
				if (!cover.texture)
					continue;
				if (GSTexture* texture = static_cast<GSTexture*>(cover.texture->BackendUserData); texture && g_gs_device)
					g_gs_device->Recycle(texture);
				if (ImGui::GetCurrentContext())
					ImGui::UnregisterUserTexture(cover.texture);
				delete cover.texture;
			}
			s_cover_textures.clear();
		}

		void ClearIntroTexture()
		{
			if (!s_intro_texture)
				return;
			if (GSTexture* texture = static_cast<GSTexture*>(s_intro_texture->BackendUserData); texture && g_gs_device)
				g_gs_device->Recycle(texture);
			if (ImGui::GetCurrentContext())
				ImGui::UnregisterUserTexture(s_intro_texture);
			delete s_intro_texture;
			s_intro_texture = nullptr;
		}

		ImTextureData* GetIntroTexture()
		{
			if (s_intro_texture || !s_intro_frame)
				return s_intro_texture;
			s_intro_texture = new ImTextureData();
			s_intro_texture->Create(ImTextureFormat_RGBA32, s_intro_frame->width, s_intro_frame->height);
			std::memcpy(s_intro_texture->Pixels, s_intro_frame->pixels.data(), s_intro_frame->pixels.size());
			s_intro_texture->UseColors = true;
			ImGui::RegisterUserTexture(s_intro_texture);
			return s_intro_texture;
		}

		ImTextureData* GetCoverTexture(const std::shared_ptr<CoverImage>& source)
		{
			if (!source)
				return nullptr;
			for (const CoverTexture& cover : s_cover_textures)
			{
				if (cover.source && cover.source->path == source->path)
					return cover.texture;
			}
			auto* texture = new ImTextureData();
			texture->Create(ImTextureFormat_RGBA32, source->width, source->height);
			std::memcpy(texture->Pixels, source->pixels.data(), source->pixels.size());
			texture->UseColors = true;
			ImGui::RegisterUserTexture(texture);
			s_cover_textures.push_back({source, texture});
			return texture;
		}

		bool IsGameImageName(const std::string& name)
		{
			const size_t dot = name.find_last_of('.');
			if (name.empty() || name[0] == '.' || dot == std::string::npos)
				return false;
			std::string extension = name.substr(dot);
			std::transform(extension.begin(), extension.end(), extension.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return extension == ".iso" || extension == ".bin" || extension == ".chd";
		}

		std::string CustomGamesFolder()
		{
			std::string folder;
			if (FILE* file = std::fopen(GamesFolderFile, "rb"))
			{
				char line[1024];
				if (std::fgets(line, sizeof(line), file))
					folder = line;
				std::fclose(file);
			}
			while (!folder.empty() && (folder.back() == '\n' || folder.back() == '\r' || folder.back() == '/'))
				folder.pop_back();
			return folder;
		}

		bool SaveGamesFolder(const std::string& folder)
		{
			FILE* file = std::fopen(GamesFolderFile, "wb");
			if (!file)
				return false;
			const bool ok = std::fprintf(file, "%s\n", folder.c_str()) >= 0;
			return std::fclose(file) == 0 && ok;
		}

		std::vector<Item> Scan()
		{
			std::vector<Item> items;
			std::vector<std::string> folders{Directory};
			const std::string custom = CustomGamesFolder();
			if (!custom.empty() && custom != Directory)
				folders.push_back(custom);
			for (const std::string& folder : folders)
			if (DIR* dir = opendir(folder.c_str()))
			{
				while (dirent* entry = readdir(dir))
				{
					const std::string name(entry->d_name);
					const size_t dot = name.find_last_of('.');
					if (name.empty() || name[0] == '.' || dot == std::string::npos)
						continue;
					std::string extension = name.substr(dot);
					std::transform(extension.begin(), extension.end(), extension.begin(),
						[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					if (extension != ".iso" && extension != ".bin" && extension != ".chd")
						continue;
					const std::string path = folder + "/" + name;
					struct stat info{};
					if (stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0)
					{
						Item item{name.substr(0, dot), path, LoadCover(name), false, {}};
						ReadImageInfo(item);
						if (!item.cover && !item.serial.empty())
							item.cover = LoadCover(item.serial + ".iso");
						items.push_back(std::move(item));
					}
				}
				closedir(dir);
			}
			std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.name < b.name; });
			ProbeLog("Game menu: found %zu .iso/.bin/.chd files in %s%s%s\n", items.size(), Directory,
				folders.size() > 1 ? " and " : "", folders.size() > 1 ? folders[1].c_str() : "");
			return items;
		}

		size_t CountGames(const std::string& folder)
		{
			size_t count = 0;
			if (DIR* dir = opendir(folder.c_str()))
			{
				while (dirent* entry = readdir(dir))
					if (IsGameImageName(entry->d_name))
						++count;
				closedir(dir);
			}
			return count;
		}

		// Parent shown by the browser: above a drive (/mnt/usbN, /data) is the drive list.
		std::string ParentFolder(const std::string& folder)
		{
			const size_t slash = folder.find_last_of('/');
			if (slash == std::string::npos || slash == 0)
				return {};
			std::string parent = folder.substr(0, slash);
			return parent == "/mnt" ? std::string() : parent;
		}

		std::vector<Item> BuildFolderItems(const std::string& folder)
		{
			std::vector<Item> items;
			const auto card = [&](std::string name, std::string path, std::string detail, std::string help) {
				Item item{std::move(name), std::move(path), {}, false};
				item.detail = std::move(detail);
				item.help = std::move(help);
				items.push_back(std::move(item));
			};
			if (folder.empty())
			{
				for (int i = 0; i < 8; ++i)
				{
					const std::string root = "/mnt/usb" + std::to_string(i);
					if (DIR* dir = opendir(root.c_str()))
					{
						closedir(dir);
						card("USB " + std::to_string(i), FolderPrefix + root, "Abrir", root);
					}
				}
				card("Disco interno", std::string(FolderPrefix) + "/data", "Abrir", "/data");
				card("Carpeta interna", std::string(FolderPrefix) + Directory, "Abrir", Directory);
				return items;
			}
			const size_t games = CountGames(folder);
			card("Usar esta carpeta", UseFolderPath, games == 1 ? "1 juego" : std::to_string(games) + " juegos", folder);
			const std::string parent = ParentFolder(folder);
			card("Subir", FolderPrefix + parent, "Atrás", parent.empty() ? "Lista de unidades" : parent);
			std::vector<std::string> names;
			if (DIR* dir = opendir(folder.c_str()))
			{
				while (dirent* entry = readdir(dir))
				{
					const std::string name(entry->d_name);
					if (name.empty() || name[0] == '.' || names.size() >= 400)
						continue;
					struct stat info{};
					if (stat((folder + "/" + name).c_str(), &info) == 0 && S_ISDIR(info.st_mode))
						names.push_back(name);
				}
				closedir(dir);
			}
			std::sort(names.begin(), names.end());
			for (const std::string& name : names)
				card(name, FolderPrefix + folder + "/" + name, "Abrir", folder + "/" + name);
			return items;
		}

		bool IsFolderCard(const std::string& path)
		{
			return path == GamesFolderPath || path == UseFolderPath || path.rfind(FolderPrefix, 0) == 0;
		}

		bool ContainsPath(const std::vector<std::string>& paths, const std::string& path)
		{
			return std::find(paths.begin(), paths.end(), path) != paths.end();
		}

		std::vector<std::string> LoadPathList(const char* filename)
		{
			std::vector<std::string> paths;
			FILE* file = std::fopen(filename, "rb");
			if (!file)
				return paths;
			char line[1024];
			while (std::fgets(line, sizeof(line), file))
			{
				std::string path(line);
				while (!path.empty() && (path.back() == '\n' || path.back() == '\r'))
					path.pop_back();
				if (!path.empty() && !ContainsPath(paths, path))
					paths.push_back(std::move(path));
			}
			std::fclose(file);
			return paths;
		}

		bool SavePathList(const char* filename, const std::vector<std::string>& paths)
		{
			const std::string temporary = std::string(filename) + ".tmp";
			FILE* file = std::fopen(temporary.c_str(), "wb");
			if (!file)
				return false;
			bool success = true;
			for (const std::string& path : paths)
				success = success && std::fprintf(file, "%s\n", path.c_str()) >= 0;
			success = std::fclose(file) == 0 && success;
			if (success)
				success = std::rename(temporary.c_str(), filename) == 0;
			if (!success)
				std::remove(temporary.c_str());
			return success;
		}

		// Settings view. Each option is stored as the marker files that main.cpp
		// reads, so it applies to the next game started from the launcher.
		constexpr const char* SettingPrefix = "ps4sx2://setting/";
		constexpr size_t SettingCount = 19;
		// Settings from here on apply to every game (not saved per game).
		constexpr size_t FirstGlobalSetting = 16;
		struct LauncherSetting
		{
			const char* name;
			const char* help;
			const char* values[4];
			unsigned count; // selectable values; a 4th value is display-only
		};
		constexpr LauncherSetting LauncherSettings[SettingCount] = {
			{"Perfil de rendimiento", "Compatible: EE 100%. Recomendado: EE 75% y JIT seguro. Máximo: EE 60%, JIT seguro y dibujo en paralelo. Los tres desactivan el salto de ciclos.",
				{"Compatible", "Recomendado", "Máximo rendimiento", "Personalizado"}, 3},
			{"Carga de CPU (EE)", "Bájala solo si la Velocidad (%) baja del 100. Si va al 100% y bajan los FPS, súbela.",
				{"Normal (100%)", "Reducida (75%)", "Muy reducida (60%)", "Mínima (50%)"}, 4},
			{"Saltar ciclos EE", "Solo si la Velocidad baja del 100%. Con la velocidad al 100% baja los FPS del juego.",
				{"No", "Nivel 1", "Nivel 2", "Nivel 3"}, 4},
			{"Carga rápida de disco", "Acorta las cargas. Algunos juegos se cuelgan con esto activado.",
				{"No", "Sí"}, 2},
			{"JIT rápido", "Seguro: protege el código por páginas, más CPU sin romper juegos (en pruebas). Máximo: aún más, pero rompe GTA San Andreas.",
				{"No", "Seguro", "Máximo"}, 3},
			{"Lecturas de GPU", "Quita tirones al leer la pantalla. Si ves negro o fallos, pon Precisas.",
				{"Precisas", "Sin sincronizar", "Desactivadas"}, 3},
			{"Precisión de mezcla", "Mínima solo alivia la GPU y puede estropear efectos. Mejor Básica.",
				{"Básica", "Mínima"}, 2},
			{"Intro de la BIOS", "Al iniciar un juego, salta o muestra la animación de la PS2.",
				{"Saltar", "Mostrar"}, 2},
			{"Sonido", "Desactivado: el sonido no se calcula y libera algo de CPU.",
				{"Activado", "Desactivado"}, 2},
			{"Precisión matemática", "Rápida acelera la geometría 3D (VU1) sin tocar la lógica ni el sonido; puede causar fallos de imagen. Mejor Normal.",
				{"Normal", "Rápida"}, 2},
			{"Atajos del kernel", "Acelera las esperas del juego (vídeos, cargas) y algunas llamadas al sistema de la PS2. Si un juego se cuelga o va raro, pon No.",
				{"Sí", "No"}, 2},
			{"Saltar fotogramas", "Auto: si los gráficos (GS) no dan abasto, no dibuja uno de cada dos fotogramas. Auto máximo: hasta cuatro de cada cinco. Más velocidad, menos fluidez.",
				{"No", "Auto", "1 de cada 2", "Auto máximo"}, 4},
			{"Agrupar dibujos", "Junta los dibujos que alternan entre pocos estados y los hace de una vez: alivia los gráficos (GS). Puede dar fallos de imagen.",
				{"No", "Sí"}, 2},
			{"Mezcla dinámica", "Experimental: la GPU cambia la transparencia en cada dibujo sin cambiar de programa. En Bee Movie no ayudó; si ves colores o transparencias mal, pon No.",
				{"No", "Sí"}, 2},
			{"Dibujo en paralelo", "Experimental: otro núcleo de la PS4 prepara los dibujos para la GPU y los gráficos (GS) quedan más libres. Si el juego se cuelga o ves fallos, pon No.",
				{"No", "Sí"}, 2},
			{"Filtro de efectos", "Básico: chispas pequeñas. Intenso: también brillos aditivos y posibles reflejos transparentes. Puede ocultar luces, cristales o elementos del menú.",
				{"No", "Partículas (básico)", "Partículas, brillos y reflejos"}, 3},
			{"Prioridad de hilos", "Alta evita que el sistema frene al emulador. Se aplica al volver a abrir PPsuperIA2.",
				{"Alta", "Normal"}, 2},
			{"Diagnóstico completo", "Para pruebas: logs completos con perfiles y copia al USB (20 partidas), también del emulador PPsuperIA2. Añade carga. Con No: un log pequeño de las 10 últimas.",
				{"No", "Sí"}, 2},
			{"Emulador de PS2", "PPsuperIA2: el emulador principal, más rápido en muchos juegos (solo ISO). PCSX2: el emulador interno, para BIN y CHD o si un juego falla. Los juegos de PS1 siempre usan PCSX2.",
				{"PCSX2", "PPsuperIA2"}, 2},
		};
		bool IsGlobalSetting(size_t id) { return id >= FirstGlobalSetting; }
		// Presets control EE timing and renderer scheduling. The effects filter,
		// sound and diagnostic settings are independent per their menu controls.
		constexpr size_t ProfileSettingCount = 12;
		constexpr size_t ProfileSettings[ProfileSettingCount] = {1, 2, 3, 4, 5, 6, 9, 10, 11, 12, 13, 14};
		constexpr unsigned ProfileValues[3][ProfileSettingCount] = {
			{0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0},
			{1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0},
			{2, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1},
		};
		bool Marker(const char* name)
		{
			return access((std::string("/data/PPsuperIA2/") + name).c_str(), F_OK) == 0;
		}
		void SetMarker(const char* name, bool on)
		{
			const std::string path = std::string("/data/PPsuperIA2/") + name;
			if (on)
			{
				if (FILE* file = std::fopen(path.c_str(), "wb"))
					std::fclose(file);
			}
			else
				std::remove(path.c_str());
		}
		bool IsSettingPath(const std::string& path)
		{
			return path.rfind(SettingPrefix, 0) == 0;
		}
		size_t SettingIndex(const std::string& path)
		{
			return std::min<size_t>(std::strtoul(path.c_str() + std::strlen(SettingPrefix), nullptr, 10), SettingCount - 1);
		}
		template <typename ReadMarker>
		unsigned GetSetting(size_t id, const ReadMarker& marked)
		{
			switch (id)
			{
				case 0:
					for (unsigned profile = 0; profile < 3; ++profile)
					{
						bool match = true;
						for (size_t i = 0; i < ProfileSettingCount && match; ++i)
							match = GetSetting(ProfileSettings[i], marked) == ProfileValues[profile][i];
						if (match)
							return profile;
					}
					return 3;
				case 1:
					return marked("vm-ee-cycle-normal") ? 0u : marked("vm-ee-cycle-minimum") ? 3u :
					       marked("vm-ee-cycle-underclock") ? 2u : 1u;
				case 2:
					return marked("vm-ee-cycle-skip3") ? 3u : marked("vm-ee-cycle-skip2") ? 2u :
					       marked("vm-ee-cycle-skip") ? 1u : 0u;
				case 3: return marked("vm-fast-cdvd") && !marked("vm-no-fast-cdvd") ? 1u : 0u;
				case 4: return marked("vm-skip-smc") ? 2u : marked("vm-smc-pages") ? 1u : 0u;
				case 5: return marked("vm-gpu-readback-off") ? 2u : marked("vm-gpu-readback-unsync") ? 1u : 0u;
				case 6: return marked("vm-blend-minimum") ? 1u : 0u;
				case 7: return marked("vm-no-fast-boot") ? 1u : 0u;
				case 8: return marked("vm-no-audio") ? 1u : 0u;
				case 9: return marked("vm-fast-math") ? 1u : 0u;
				case 10: return marked("vm-no-kernel-hle") ? 1u : 0u;
				case 11: return marked("vm-gs-frameskip-max") ? 3u : marked("vm-gs-frameskip-half") ? 2u :
				                marked("vm-gs-frameskip-auto") ? 1u : 0u;
				case 12: return marked("vm-gs-draw-buffering") ? 1u : 0u;
				case 13: return marked("vm-dyn-blend") ? 1u : 0u;
				case 14: return marked("vm-vk-worker") ? 1u : 0u;
				case 15: return marked("vm-filter-glows-reflections") ? 2u : marked("vm-reduce-particles") ? 1u : 0u;
				case 16: return marked("vm-no-thread-priority") ? 1u : 0u;
				case 17:
					return marked("vm-ee-hotspots") || marked("vm-profile-perf") ||
					       marked("vm-profile-ee") || marked("vm-profile-gs") || marked("vm-profile-ipu") ? 1u : 0u;
				case 18: return marked("vm-use-ppsuperia2") ? 1u : 0u;
				default: return 0u;
			}
		}
		template <typename WriteMarker>
		void SetSetting(size_t id, unsigned value, const WriteMarker& set)
		{
			switch (id)
			{
				case 0:
					for (size_t i = 0; i < ProfileSettingCount; ++i)
						SetSetting(ProfileSettings[i], ProfileValues[std::min(value, 2u)][i], set);
					break;
				case 1:
					set("vm-ee-cycle-mild", false);
					set("vm-ee-cycle-normal", value == 0);
					set("vm-ee-cycle-underclock", value == 2);
					set("vm-ee-cycle-minimum", value == 3);
					break;
				case 2:
					set("vm-ee-cycle-skip", value == 1);
					set("vm-ee-cycle-skip2", value == 2);
					set("vm-ee-cycle-skip3", value == 3);
					break;
				case 3:
					set("vm-no-fast-cdvd", false);
					set("vm-fast-cdvd", value == 1);
					break;
				case 4:
					set("vm-smc-pages", value == 1);
					set("vm-skip-smc", value == 2);
					break;
				case 5:
					set("vm-gpu-readback-unsync", value == 1);
					set("vm-gpu-readback-off", value == 2);
					break;
				case 6: set("vm-blend-minimum", value == 1); break;
				case 7: set("vm-no-fast-boot", value == 1); break;
				case 8: set("vm-no-audio", value == 1); break;
				case 9: set("vm-fast-math", value == 1); break;
				case 10: set("vm-no-kernel-hle", value == 1); break;
				case 11:
					set("vm-gs-frameskip-auto", value == 1);
					set("vm-gs-frameskip-half", value == 2);
					set("vm-gs-frameskip-max", value == 3);
					break;
				case 12: set("vm-gs-draw-buffering", value == 1); break;
				case 13:
					set("vm-no-dyn-blend", false);
					set("vm-dyn-blend", value == 1);
					break;
				case 14: set("vm-vk-worker", value == 1); break;
				case 15:
					set("vm-reduce-particles", value == 1);
					set("vm-filter-glows-reflections", value == 2);
					break;
				case 16: set("vm-no-thread-priority", value == 1); break;
				case 18: set("vm-use-ppsuperia2", value == 1); break;
				case 17:
					set("vm-no-ee-hotspots", false);
					set("vm-no-perf-profile", false);
					set("vm-no-ee-profile", false);
					set("vm-no-gs-profile", false);
					set("vm-no-ipu-profile", false);
					set("vm-ee-hotspots", value == 1);
					set("vm-profile-perf", value == 1);
					set("vm-profile-ee", value == 1);
					set("vm-profile-gs", value == 1);
					set("vm-profile-ipu", value == 1);
					set("vm-emulador-log", value == 1); // (AI-assisted) also the main emulator's own log
					break;
			}
		}

		// Per-game settings: the Settings markers (except the app-wide thread
		// priority) saved per disc serial, loaded when that game starts.
		constexpr const char* GameSettingsDirectory = "/data/PPsuperIA2/game-settings";
		constexpr const char* CurrentGameFile = "/data/PPsuperIA2/game-settings/current.txt";
		constexpr const char* GameMarkers[] = {"vm-ee-cycle-normal", "vm-ee-cycle-underclock", "vm-ee-cycle-minimum",
			"vm-ee-cycle-skip", "vm-ee-cycle-skip2", "vm-ee-cycle-skip3", "vm-fast-cdvd", "vm-skip-smc", "vm-smc-pages",
			"vm-gpu-readback-unsync", "vm-gpu-readback-off", "vm-blend-minimum", "vm-no-fast-boot", "vm-no-audio",
			"vm-fast-math", "vm-no-kernel-hle", "vm-gs-frameskip-auto", "vm-gs-frameskip-half", "vm-gs-frameskip-max",
			"vm-gs-draw-buffering", "vm-dyn-blend", "vm-vk-worker", "vm-reduce-particles", "vm-filter-glows-reflections"};
		struct CurrentGame
		{
			std::string serial;
			std::string name;
		};
		std::string GameProfilePath(const std::string& serial)
		{
			return std::string(GameSettingsDirectory) + "/" + serial + ".txt";
		}
		std::vector<std::string> CurrentMarkers()
		{
			std::vector<std::string> enabled;
			for (const char* marker : GameMarkers)
				if (Marker(marker))
					enabled.emplace_back(marker);
			return enabled;
		}
		// Older installs may have a game's active markers left over from launch.
		// Seed new profiles once, before a game can replace those markers.
		constexpr const char* DefaultProfilePath = "/data/PPsuperIA2/game-settings/default.markers";
		void InitializeDefaultProfile()
		{
			if (access(DefaultProfilePath, F_OK) == 0)
				return;
			mkdir(GameSettingsDirectory, 0777);
			const auto previous = LoadPathList(CurrentGameFile);
			SavePathList(DefaultProfilePath, previous.empty() ? CurrentMarkers() : std::vector<std::string>{});
		}
		bool SaveGameProfile(const std::string& serial, const std::vector<std::string>& enabled)
		{
			mkdir(GameSettingsDirectory, 0777);
			return SavePathList(GameProfilePath(serial).c_str(), enabled);
		}
		bool ReadGameProfile(const std::string& serial, std::vector<std::string>& enabled)
		{
			FILE* file = std::fopen(GameProfilePath(serial).c_str(), "rb");
			if (!file)
			{
				if (errno != ENOENT)
					return false;
				enabled = LoadPathList(DefaultProfilePath);
				return true;
			}
			enabled.clear();
			char line[128];
			while (std::fgets(line, sizeof(line), file))
			{
				std::string value(line);
				while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' '))
					value.pop_back();
				if (!value.empty())
					enabled.push_back(value);
			}
			const bool success = !std::ferror(file);
			std::fclose(file);
			return success;
		}
		struct SettingsEditor
		{
			CurrentGame game;
			std::vector<std::string> enabled;
			Item disc;

			unsigned Value(size_t id) const
			{
				if (IsGlobalSetting(id))
					return GetSetting(id, Marker);
				return GetSetting(id, [&](const char* key) { return ContainsPath(enabled, key); });
			}
			bool Change(size_t id, unsigned value)
			{
				if (IsGlobalSetting(id))
				{
					SetSetting(id, value, SetMarker);
					return true;
				}
				if (game.serial.empty())
					return false;
				auto next = enabled;
				SetSetting(id, value, [&](const char* key, bool on) {
					const auto it = std::find(next.begin(), next.end(), key);
					if (on && it == next.end())
						next.emplace_back(key);
					else if (!on)
						next.erase(std::remove(next.begin(), next.end(), key), next.end());
				});
				if (!SaveGameProfile(game.serial, next))
					return false;
				enabled = std::move(next);
				return true;
			}
		};
		void SaveCurrentGame(const std::string& serial, const std::string& name)
		{
			mkdir(GameSettingsDirectory, 0777);
			if (FILE* file = std::fopen(CurrentGameFile, "wb"))
			{
				std::fprintf(file, "%s\n%s\n", serial.c_str(), name.c_str());
				std::fclose(file);
			}
		}
		// Applies a game's saved settings, or saves the current ones as its own.
		void PrepareGameSettings(const std::string& serial, const std::string& name)
		{
			if (serial.empty())
			{
				SaveCurrentGame({}, {});
				return;
			}
			std::vector<std::string> enabled;
			if (ReadGameProfile(serial, enabled))
			{
				if (access(GameProfilePath(serial).c_str(), F_OK) != 0)
					SaveGameProfile(serial, enabled);
				SetMarker("vm-ee-cycle-mild", false);
				SetMarker("vm-no-fast-cdvd", false);
				for (const char* marker : GameMarkers)
					SetMarker(marker, ContainsPath(enabled, marker));
			}
			SaveCurrentGame(serial, name);
		}

		// ---- Cheats ("Trucos") -------------------------------------------------
		// Cheat files live in /data/PPsuperIA2/cheats and patch files in
		// /data/PPsuperIA2/patches, named SERIAL_CRC*.pnach like PCSX2 expects.
		// The enabled ones are stored per game in game-settings/SERIAL.cheats
		// ("C|name" for cheats, "P|name" for patches) and applied by main.cpp.
		constexpr const char* CheatPrefix = "ps4sx2://cheat/";
		constexpr const char* CheatSearchPath = "ps4sx2://cheat-search";
		constexpr const char* CheatsDirectory = "/data/PPsuperIA2/cheats";
		constexpr const char* PatchesDirectory = "/data/PPsuperIA2/patches";
		// Public pnach collections, tried in order; the first hit is saved (one
		// file per type, so two sources never apply conflicting codes).
		constexpr const char* CheatSources[] = {
			"https://raw.githubusercontent.com/XiGuanChi/PCSX2-CheatsDB/main/cheats-v6/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/XiGuanChi/PCSX2-CheatsDB/main/cheats-v5/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/XiGuanChi/PCSX2-CheatsDB/main/cheats-v4/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/XiGuanChi/PCSX2-CheatsDB/main/cheats-v3/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/XiGuanChi/PCSX2-CheatsDB/main/cheats-v2/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/XiGuanChi/PCSX2-CheatsDB/main/cheats-v1/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/OctopusButtons/pcsx2_cheats_collection/main/cheats/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/OctopusButtons/pcsx2_cheats_collection/main/cheats/{CRC}.pnach",
			"https://raw.githubusercontent.com/heavyjam-code/pcsx2-cheats-n-patches/main/cheats/{SERIAL}_{CRC}.pnach",
		};
		// Game patches (widescreen, 480p, frame rate...): official PCSX2 first,
		// then the authors' own collections (PeterDelta's has Spanish descriptions).
		constexpr const char* PatchSources[] = {
			"https://raw.githubusercontent.com/PCSX2/pcsx2_patches/main/patches/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/PeterDelta/PCSX2/main/descripcion%20traducida/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/Gabominated/PCSX2/main/PCSX2%20Patches/{SERIAL}_{CRC}.pnach",
			"https://raw.githubusercontent.com/heavyjam-code/pcsx2-cheats-n-patches/main/patches/{SERIAL}_{CRC}.pnach",
		};
		struct CheatGame
		{
			std::string serial;
			std::string title;
			u32 crc = 0;
		};
		struct CheatEntry
		{
			std::string name;
			std::string help;
			bool patch = false;
		};
		bool IsCheatPath(const std::string& path)
		{
			return path.rfind(CheatPrefix, 0) == 0;
		}
		std::string CrcText(u32 crc)
		{
			char text[16];
			std::snprintf(text, sizeof(text), "%08X", crc);
			return text;
		}
		std::string CheatFileStem(const CheatGame& game)
		{
			return game.serial + "_" + CrcText(game.crc);
		}
		std::string CheatListPath(const std::string& serial)
		{
			return std::string(GameSettingsDirectory) + "/" + serial + ".cheats";
		}
		std::string CheatSearchedMarker(const CheatGame& game)
		{
			return std::string(CheatsDirectory) + "/.found-" + CheatFileStem(game);
		}
		std::vector<std::string> LoadEnabledCheats(const std::string& serial)
		{
			std::vector<std::string> enabled;
			if (FILE* file = serial.empty() ? nullptr : std::fopen(CheatListPath(serial).c_str(), "rb"))
			{
				char line[512];
				while (std::fgets(line, sizeof(line), file))
				{
					std::string value(line);
					while (!value.empty() && (value.back() == '\n' || value.back() == '\r'))
						value.pop_back();
					if (value.size() > 2 && value[1] == '|')
						enabled.push_back(std::move(value));
				}
				std::fclose(file);
			}
			return enabled;
		}
		bool SaveEnabledCheats(const std::string& serial, const std::vector<std::string>& enabled)
		{
			if (serial.empty())
				return false;
			mkdir(GameSettingsDirectory, 0777);
			return SavePathList(CheatListPath(serial).c_str(), enabled);
		}

		// One-time fix of the saved settings ("settings v2"). The old Máximo
		// rendimiento also switched on image options (fast math, minimum blending,
		// unsynchronized GPU readbacks) and fast disc loading, which can leave a game
		// on a black screen. They are removed from the live settings and from every
		// saved game profile; the CPU options stay. Enabled 50/60 FPS patches need an
		// EE overclock while the profiles slow the EE down, so they are switched off.
		// The performance diagnostics (they cost CPU) are switched off too.
		constexpr const char* SettingsVersionMarker = "settings-v2";
		constexpr const char* RiskyMarkers[] = {"vm-fast-math", "vm-blend-minimum", "vm-gpu-readback-unsync",
			"vm-gpu-readback-off", "vm-fast-cdvd"};
		bool IsFrameRatePatch(const std::string& entry)
		{
			if (entry.size() < 3 || entry[0] != 'P')
				return false;
			std::string name = entry.substr(2);
			std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::toupper(c); });
			return name.find("FPS") != std::string::npos;
		}
		void MigrateSettings()
		{
			if (Marker(SettingsVersionMarker))
				return;
			for (const char* marker : RiskyMarkers)
				SetMarker(marker, false);
			for (const char* marker : {"vm-ee-hotspots", "vm-profile-perf", "vm-profile-ee", "vm-profile-gs", "vm-profile-ipu"})
				SetMarker(marker, false);
			u32 profiles = 0, patches = 0;
			std::vector<std::string> names;
			if (DIR* dir = opendir(GameSettingsDirectory))
			{
				while (dirent* entry = readdir(dir))
					names.emplace_back(entry->d_name);
				closedir(dir);
			}
			for (const std::string& name : names)
			{
				const size_t dot = name.rfind('.');
				if (dot == std::string::npos || dot == 0 || name == "current.txt")
					continue;
				const std::string serial = name.substr(0, dot);
				const std::string extension = name.substr(dot);
				if (extension == ".txt")
				{
					const std::string path = GameProfilePath(serial);
					std::vector<std::string> kept;
					bool changed = false;
					if (FILE* file = std::fopen(path.c_str(), "rb"))
					{
						char line[128];
						while (std::fgets(line, sizeof(line), file))
						{
							std::string value(line);
							while (!value.empty() && (value.back() == '\n' || value.back() == '\r' || value.back() == ' '))
								value.pop_back();
							if (value.empty())
								continue;
							const bool risky = std::any_of(std::begin(RiskyMarkers), std::end(RiskyMarkers),
								[&](const char* marker) { return value == marker; });
							changed |= risky;
							if (!risky)
								kept.push_back(std::move(value));
						}
						std::fclose(file);
					}
					if (changed)
					{
						if (FILE* file = std::fopen(path.c_str(), "wb"))
						{
							for (const std::string& value : kept)
								std::fprintf(file, "%s\n", value.c_str());
							std::fclose(file);
							++profiles;
						}
					}
				}
				else if (extension == ".cheats")
				{
					std::vector<std::string> enabled = LoadEnabledCheats(serial);
					const size_t before = enabled.size();
					enabled.erase(std::remove_if(enabled.begin(), enabled.end(), IsFrameRatePatch), enabled.end());
					if (enabled.size() != before)
					{
						SaveEnabledCheats(serial, enabled);
						patches += static_cast<u32>(before - enabled.size());
					}
				}
			}
			SetMarker(SettingsVersionMarker, true);
			ProbeLog("Settings v2: image options removed from %u game profiles, %u frame-rate patches disabled, diagnostics off\n",
				profiles, patches);
		}

		// Game-specific performance patches shipped with the emulator. Each is
		// written to the patches folder if missing and switched on once for its
		// game (it can then be turned off in Trucos like any other patch).
		struct BundledPatch
		{
			const char* serial;
			const char* file;
			const char* name;
			const char* text;
			const char* enabled_marker;
		};
		constexpr BundledPatch BundledPatches[] = {
			{"SLES-55016", "SLES-55016_9D6AA1B8_rendimiento.pnach", "Rendimiento: sin sombras proyectadas",
				"gametitle=DreamWorks Bee Movie Game (PAL) [SLES-55016] (9D6AA1B8)\n"
				"\n"
				"[Rendimiento: sin sombras proyectadas]\n"
				"author=PPsuperIA2 (experimental)\n"
				"description=Desactiva las proyecciones sobre el suelo y las paredes (probablemente las sombras de personajes y coches). Libera CPU en zonas abiertas con trafico.\n"
				"// 0x203140 projects each nearby object onto the scenery (transforms and clips the\n"
				"// surrounding triangles, then draws the result). It allocates and frees its own\n"
				"// scratch memory, so returning at entry skips the whole effect cleanly.\n"
				"// Original: addiu sp,sp,-0x190 / lui v0,0x43  ->  jr ra / nop\n"
				"patch=1,EE,00203140,word,03e00008\n"
				"patch=1,EE,00203144,word,00000000\n",
				"bundled-bee-shadows-v1"},
			// Applied by the emulator itself while the disc is read (see BeeCarMute in
			// main.cpp); the entry only switches it on and off.
			{"SLES-55016", "SLES-55016_9D6AA1B8_sonido.pnach", "Sonido: sin motores de coches",
				"gametitle=DreamWorks Bee Movie Game (PAL) [SLES-55016] (9D6AA1B8)\n"
				"\n"
				"[Sonido: sin motores de coches]\n"
				"author=PPsuperIA2\n"
				"description=Silencia los motores (trafico, tu coche, moto y carreras), derrapes y bocinas, que se oian en las cinematicas y tapaban todo. Golpes, musica y voces siguen igual. Se aplica al iniciar el juego.\n"
				"// No patch lines: PPsuperIA2 lowers those sounds to the game's own -96 dB silence and\n"
				"// blanks the recorded engine, drift, scooter and horn sounds as the disc is read.\n",
				"bundled-bee-carmute-v1"},
		};
		void InstallBundledPatches()
		{
			mkdir(PatchesDirectory, 0777);
			for (const BundledPatch& patch : BundledPatches)
			{
				const std::string path = std::string(PatchesDirectory) + "/" + patch.file;
				if (access(path.c_str(), F_OK) != 0)
				{
					if (FILE* file = std::fopen(path.c_str(), "wb"))
					{
						std::fputs(patch.text, file);
						std::fclose(file);
						ProbeLog("Bundled patch installed: %s\n", path.c_str());
					}
				}
				if (!Marker(patch.enabled_marker))
				{
					std::vector<std::string> enabled = LoadEnabledCheats(patch.serial);
					const std::string key = std::string("P|") + patch.name;
					if (std::find(enabled.begin(), enabled.end(), key) == enabled.end())
					{
						enabled.push_back(key);
						if (!SaveEnabledCheats(patch.serial, enabled))
							continue;
					}
					SetMarker(patch.enabled_marker, true);
					ProbeLog("Bundled patch enabled for %s: %s\n", patch.serial, patch.name);
				}
			}
		}
		std::string CheatKey(const CheatEntry& entry)
		{
			return std::string(entry.patch ? "P|" : "C|") + entry.name;
		}
		// Uses PCSX2's own pnach parser, so the list matches what the game will load.
		std::vector<CheatEntry> LoadCheatEntries(const CheatGame& game, u32* unlabelled)
		{
			std::vector<CheatEntry> entries;
			*unlabelled = 0;
			for (const bool cheats : {true, false})
			{
				u32 count = 0;
				for (const Patch::PatchInfo& info : Patch::GetPatchInfo(game.serial, game.crc, cheats, false, &count))
				{
					if (info.name.empty() || std::any_of(entries.begin(), entries.end(), [&](const CheatEntry& e) {
							return e.patch == !cheats && e.name == info.name;
						}))
						continue;
					CheatEntry entry{info.name, info.description, !cheats};
					if (!info.author.empty())
						entry.help += (entry.help.empty() ? "" : " · ") + std::string("Autor: ") + info.author;
					entries.push_back(std::move(entry));
				}
				if (cheats)
					*unlabelled += count;
			}
			return entries;
		}
		std::vector<Item> BuildCheatItems(const CheatGame& game, const std::vector<CheatEntry>& entries, bool searching)
		{
			std::vector<Item> items;
			Item search{searching ? "Buscando trucos en internet..." : "Buscar trucos en internet", CheatSearchPath, {}, false};
			search.detail = searching ? "Buscando..." : "X: buscar";
			search.help = "Busca trucos y mejoras para " + game.serial + " / " + CrcText(game.crc) +
			              " en las bases de datos públicas de PCSX2 y en gamehacking.org.";
			const bool without_lua = Marker("vm-use-ppsuperia2") && !PPEmu::UsesTitleLua(game.serial);
			if (without_lua)
				search.help += " Esta prueba de Strike Force arranca sin menú Lua ni trucos.";
			items.push_back(std::move(search));
			const std::vector<std::string> enabled = LoadEnabledCheats(game.serial);
			for (size_t i = 0; i < entries.size(); ++i)
			{
				const CheatEntry& entry = entries[i];
				const bool on = std::find(enabled.begin(), enabled.end(), CheatKey(entry)) != enabled.end();
				Item item{entry.name, std::string(CheatPrefix) + std::to_string(i), {}, false};
				item.detail = on ? (without_lua ? "Guardado" : "Activado") : "Desactivado";
				item.help = without_lua ? "La prueba de Strike Force no aplica trucos ni mejoras Lua." :
					std::string(entry.patch ? "Mejora. " : "Truco. ") + entry.help;
				items.push_back(std::move(item));
			}
			return items;
		}
		// Downloads one game's cheat and patch files in the background.
		class CheatDownload
		{
		public:
			~CheatDownload()
			{
				// Leaving the menu cancels the remaining sources; at most one request is waited for.
				m_cancel.store(true);
				if (m_active)
					pthread_join(m_thread, nullptr);
			}
			bool Start(const CheatGame& game)
			{
				if (m_active || game.serial.empty() || game.serial.size() > 32 ||
					game.serial.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
					return false;
				m_game = game;
				m_found_cheats = m_found_patches = false;
				m_done.store(false);
				m_cancel.store(false);
				pthread_attr_t attr;
				if (pthread_attr_init(&attr) != 0)
					return false;
				pthread_attr_setstacksize(&attr, 1024 * 1024);
				m_active = pthread_create(&m_thread, &attr, [](void* context) -> void* {
					auto* job = static_cast<CheatDownload*>(context);
					job->Run();
					job->m_done.store(true, std::memory_order_release);
					return nullptr;
				}, this) == 0;
				pthread_attr_destroy(&attr);
				return m_active;
			}
			bool Collect()
			{
				if (!m_active || !m_done.load(std::memory_order_acquire))
					return false;
				pthread_join(m_thread, nullptr);
				m_active = false;
				return true;
			}
			bool Active() const { return m_active; }
			const CheatGame& Game() const { return m_game; }
			bool FoundCheats() const { return m_found_cheats; }
			bool FoundPatches() const { return m_found_patches; }

		private:
			std::string Url(const char* pattern) const
			{
				std::string url(pattern);
				for (const auto& [key, value] : {std::pair<std::string, std::string>{"{SERIAL}", m_game.serial},
						 std::pair<std::string, std::string>{"{CRC}", CrcText(m_game.crc)}})
				{
					for (size_t at = url.find(key); at != std::string::npos; at = url.find(key, at + value.size()))
						url.replace(at, key.size(), value);
				}
				return url;
			}
			bool Fetch(const char* const* sources, size_t count, const char* directory)
			{
				for (size_t i = 0; i < count && !m_cancel.load(); ++i)
				{
					const std::string url = Url(sources[i]);
					std::vector<unsigned char> bytes;
					if (!PS4CoverHttp::Get(url, "PS4SX2/1.00 cheat-search", bytes, 1024 * 1024))
						continue;
					const std::string text(bytes.begin(), bytes.end());
					if (text.find("patch=") == std::string::npos)
						continue;
					mkdir(directory, 0777);
					// "_internet" keeps the user's own SERIAL_CRC.pnach untouched; PCSX2 loads both.
					const std::string path = std::string(directory) + "/" + CheatFileStem(m_game) + "_internet.pnach";
					const std::string temp = path + ".tmp";
					if (FILE* file = std::fopen(temp.c_str(), "wb"))
					{
						const bool ok = std::fprintf(file, "// Descargado por PPsuperIA2 de:\n// %s\n\n", url.c_str()) >= 0 &&
							std::fwrite(text.data(), 1, text.size(), file) == text.size();
						if (std::fclose(file) != 0 || !ok || std::rename(temp.c_str(), path.c_str()) != 0)
						{
							std::remove(temp.c_str());
							return false;
						}
						ProbeLog("Cheats: saved %s (%zu bytes) from %s\n", path.c_str(), text.size(), url.c_str());
						return true;
					}
				}
				return false;
			}
			// gamehacking.org: the site's export of all the game's codes, cleaned (see
			// GameHackingCheats.h) and kept in its own file beside the GitHub one.
			bool FetchGameHacking()
			{
				const PS4GameHacking::Entry* entry = PS4GameHacking::Find(m_game.serial, m_game.crc);
				if (!entry)
				{
					ProbeLog("Cheats: gamehacking.org has no entry for %s\n", CheatFileStem(m_game).c_str());
					return false;
				}
				std::vector<unsigned char> bytes;
				const std::string body = PS4GameHacking::ExportBody(*entry, CheatFileStem(m_game));
				if (!PS4CoverHttp::Post(PS4GameHacking::ExportUrl, "PS4SX2/1.00 cheat-search", body,
						"application/x-www-form-urlencoded", bytes, 2 * 1024 * 1024))
				{
					ProbeLog("Cheats: gamehacking.org request failed for game %u\n", entry->game_id);
					return false;
				}
				const std::string text(bytes.begin(), bytes.end());
				if (text.find("patch=") == std::string::npos)
				{
					ProbeLog("Cheats: gamehacking.org answered without codes for game %u (%zu bytes)\n", entry->game_id,
						text.size());
					return false;
				}
				// Names in the other cheat file of this game, which PCSX2 loads too.
				std::set<std::string> taken;
				const std::string other = std::string(CheatsDirectory) + "/" + CheatFileStem(m_game) + "_internet.pnach";
				if (FILE* file = std::fopen(other.c_str(), "rb"))
				{
					std::string existing;
					char chunk[4096];
					size_t read = 0;
					while ((read = std::fread(chunk, 1, sizeof(chunk), file)) > 0 && existing.size() < (4u << 20))
						existing.append(chunk, read);
					std::fclose(file);
					taken = PS4GameHacking::SectionNames(existing);
				}
				const std::string title = m_game.title.empty() ? m_game.serial : m_game.title;
				const PS4GameHacking::CleanResult clean = PS4GameHacking::Clean(text, title, taken);
				ProbeLog("Cheats: gamehacking.org game %u: %u codes kept, %u left out (malformed or master codes)\n",
					entry->game_id, clean.kept, clean.dropped);
				if (!clean.kept)
					return false;
				mkdir(CheatsDirectory, 0777);
				const std::string path = std::string(CheatsDirectory) + "/" + CheatFileStem(m_game) + "_gamehacking.pnach";
				const std::string temp = path + ".tmp";
				FILE* file = std::fopen(temp.c_str(), "wb");
				if (!file)
					return false;
				const bool ok = std::fprintf(file, "// Descargado por PPsuperIA2 de gamehacking.org (juego %u).\n"
					"// Solo códigos completos. Se quitaron %u mal convertidos o códigos maestros.\n",
					entry->game_id, clean.dropped) >= 0 &&
					std::fwrite(clean.pnach.data(), 1, clean.pnach.size(), file) == clean.pnach.size();
				if (std::fclose(file) != 0 || !ok || std::rename(temp.c_str(), path.c_str()) != 0)
				{
					std::remove(temp.c_str());
					return false;
				}
				ProbeLog("Cheats: saved %s (%zu bytes)\n", path.c_str(), clean.pnach.size());
				return true;
			}
			void Run()
			{
				pthread_setname_np(pthread_self(), "PS4 cheat fetch");
				m_found_cheats = Fetch(CheatSources, std::size(CheatSources), CheatsDirectory);
				if (!m_cancel.load() && FetchGameHacking())
					m_found_cheats = true;
				m_found_patches = Fetch(PatchSources, std::size(PatchSources), PatchesDirectory);
				if (m_cancel.load() || (!m_found_cheats && !m_found_patches))
					return;
				mkdir(CheatsDirectory, 0777);
				if (FILE* file = std::fopen(CheatSearchedMarker(m_game).c_str(), "wb"))
					std::fclose(file);
				ProbeLog("Cheats: search %s cheats=%d patches=%d\n", CheatFileStem(m_game).c_str(),
					m_found_cheats ? 1 : 0, m_found_patches ? 1 : 0);
			}
			pthread_t m_thread{};
			std::atomic<bool> m_done{false}, m_cancel{false};
			bool m_active = false, m_found_cheats = false, m_found_patches = false;
			CheatGame m_game;
		};

		// True when /data/PPsuperIA2/bios contains at least one valid PS2 BIOS image.
		bool HasBiosImage()
		{
			DIR* dir = opendir(BiosDirectory);
			if (!dir)
				return false;
			bool found = false;
			while (dirent* entry = readdir(dir))
			{
				if (entry->d_name[0] == '.')
					continue;
				const std::string full = std::string(BiosDirectory) + "/" + entry->d_name;
				struct stat info{};
				if (stat(full.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
					continue;
				u32 version = 0, region = 0;
				std::string description, zone;
				if (IsBIOS(full.c_str(), version, description, region, zone))
				{
					found = true;
					break;
				}
			}
			closedir(dir);
			return found;
		}

		std::vector<Item> BuildView(const std::vector<Item>& library, LibraryView view,
			const std::vector<std::string>& favorites, const std::vector<std::string>& recent, const SettingsEditor& editor)
		{
			std::vector<Item> items;
			if (view == LibraryView::Disc)
			{
				// Detection is asynchronous; the CPU publishes the result when it is ready.
			}
			else if (view == LibraryView::Settings)
			{
				const auto& game = editor.game;
				if (game.serial.empty())
				{
					for (const Item& item : library)
						if (item.platform == GamePlatform::PS2 && !item.serial.empty())
							items.push_back(item);
					if (!editor.disc.serial.empty())
						items.push_back(editor.disc);
					const std::string folder = CustomGamesFolder();
					Item folder_item{"Carpeta de juegos", GamesFolderPath, {}, false};
					folder_item.detail = folder.empty() ? "Sin elegir" : folder;
					folder_item.help = "Elige la carpeta (USB o disco interno) donde tienes tus ISO. "
					                   "Sus juegos salen en la Biblioteca junto a /data/PPsuperIA2/roms.";
					items.push_back(std::move(folder_item));
				}
				for (size_t id = game.serial.empty() ? FirstGlobalSetting : 0;
					id < (game.serial.empty() ? SettingCount : FirstGlobalSetting); ++id)
				{
					Item item{LauncherSettings[id].name, std::string(SettingPrefix) + std::to_string(id), {}, false};
					item.detail = LauncherSettings[id].values[std::min(editor.Value(id), id == 0 ? 3u : LauncherSettings[id].count - 1)];
					item.name = std::string(LauncherSettings[id].name) + ": " + item.detail;
					if (IsGlobalSetting(id))
						item.name += "  ·  todos los juegos";
					else if (!game.name.empty())
						item.name += "  ·  " + game.name;
					items.push_back(std::move(item));
				}
			}
			else if (view == LibraryView::Recent)
			{
				for (const std::string& path : recent)
				{
					const auto found = std::find_if(library.begin(), library.end(), [&](const Item& item) { return item.path == path; });
					if (found != library.end())
					{
						items.push_back(*found);
						items.back().favorite = ContainsPath(favorites, path);
					}
				}
			}
			else if (view == LibraryView::Library || view == LibraryView::Favorites)
			{
				// The first Library card boots the original PS2 system menu.
				if (view == LibraryView::Library)
				{
					Item bios{BiosEntryName, BiosEntryPath, {}, false};
					bios.platform = GamePlatform::PS2;
					items.push_back(std::move(bios));
				}
				for (Item item : library)
				{
					item.favorite = ContainsPath(favorites, item.path);
					if (view == LibraryView::Library || item.favorite)
						items.push_back(std::move(item));
				}
			}
			if (items.empty() || (view == LibraryView::Library && items.size() == 1))
			{
				const char* message = view == LibraryView::Disc      ? "No se detecta ningún disco" :
				                      view == LibraryView::Recent    ? "Aún no has jugado a nada" :
				                      view == LibraryView::Favorites ? "No tienes juegos favoritos (Cuadrado añade uno)" :
				                      view == LibraryView::Settings  ? "No hay ajustes disponibles" :
				                                                       "No hay juegos. Elige tu carpeta en Ajustes > Carpeta de juegos o copia tus ISO a /data/PPsuperIA2/roms";
				items.push_back({message, {}, {}, false});
			}
			return items;
		}

		void Publish(const std::vector<Item>& items, LibraryView view)
		{
			const bool main_emu = access("/data/PPsuperIA2/vm-use-ppsuperia2", F_OK) == 0;
			MTGS::RunOnGSThread([items, view, main_emu]() {
				ClearCoverTextures();
				s_main_emu = main_emu;
				s_items = items;
				s_library_view = view;
				s_loading_visible = false;
				s_loading_carousel = false;
				s_intro_visible = false;
				s_visible = true;
			});
		}

		void Present(size_t selected, const std::string& status, bool connected, bool sidebar_focused,
			bool exit_dialog_visible, bool exit_confirm)
		{
			MTGS::RunOnGSThread([selected, status, connected, sidebar_focused, exit_dialog_visible, exit_confirm]() {
				s_connected = connected;
				s_sidebar_focused = sidebar_focused;
				s_exit_dialog_visible = exit_dialog_visible;
				s_exit_confirm = exit_confirm;
				s_selected = selected;
				s_status = status;
				GSPresentCurrentFrame();
			});
			// The PS4 window is surfaceless, so MTGS's generic idle loop does not present.
			// Keep at most one menu frame queued. Transition to the VM needs console testing.
			MTGS::WaitGS(false);
		}

		void PresentStartupLoading(unsigned progress, float carousel_phase)
		{
			MTGS::RunOnGSThread([progress, carousel_phase]() {
				s_visible = false;
				s_intro_visible = false;
				s_loading_visible = true;
				s_loading_carousel = true;
				s_loading_progress = std::min(progress, 100u);
				s_loading_carousel_phase = carousel_phase;
				s_loading_status = "Cargando...";
				GSPresentCurrentFrame();
			});
			MTGS::WaitGS(false);
		}

		void PresentIntroFrame(const std::shared_ptr<CoverImage>& frame)
		{
			MTGS::RunOnGSThread([frame]() {
				ClearIntroTexture();
				s_intro_frame = frame;
				s_loading_visible = false;
				s_loading_carousel = false;
				s_intro_visible = static_cast<bool>(frame);
				GSPresentCurrentFrame();
			});
			MTGS::WaitGS(false);
		}

		void HideIntro()
		{
			MTGS::RunOnGSThread([]() {
				s_intro_visible = false;
				s_intro_frame.reset();
				ClearIntroTexture();
			});
			MTGS::WaitGS(false);
		}

		class IntroAudio
		{
		public:
			bool Start()
			{
				const std::string path = std::string(IntroDirectory) + "/audio_s16le_48k_stereo.pcm";
				FILE* file = std::fopen(path.c_str(), "rb");
				if (!file)
				{
					ProbeLog("Startup intro: audio file unavailable %s\n", path.c_str());
					return false;
				}
				std::fseek(file, 0, SEEK_END);
				const long bytes = std::ftell(file);
				std::rewind(file);
				if (bytes <= 0 || (bytes % sizeof(int16_t)) != 0)
				{
					std::fclose(file);
					ProbeLog("Startup intro: invalid audio size=%ld\n", bytes);
					return false;
				}
				m_samples.resize(static_cast<size_t>(bytes) / sizeof(int16_t));
				const size_t read = std::fread(m_samples.data(), 1, static_cast<size_t>(bytes), file);
				std::fclose(file);
				if (read != static_cast<size_t>(bytes))
				{
					ProbeLog("Startup intro: short audio read=%zu expected=%ld\n", read, bytes);
					m_samples.clear();
					return false;
				}

				const int module = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
				const int init = sceAudioOutInit();
				m_handle = sceAudioOutOpen(ORBIS_USER_SERVICE_USER_ID_SYSTEM, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
					0, Grain, 48000, ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
				ProbeLog("Startup intro: audio module=%#x init=%#x open=%#x samples=%zu\n",
					module, init, m_handle, m_samples.size());
				if (m_handle < 0)
					return false;
				int32_t levels[2] = {32768, 32768};
				sceAudioOutSetVolume(m_handle, 0x3, levels);
				pthread_attr_t attr;
				int result = pthread_attr_init(&attr);
				if (result == 0)
				{
					result = pthread_attr_setstacksize(&attr, 256 * 1024);
					if (result == 0)
						result = pthread_create(&m_thread, &attr, ThreadEntry, this);
					pthread_attr_destroy(&attr);
				}
				if (result != 0)
				{
					sceAudioOutClose(m_handle);
					m_handle = -1;
					ProbeLog("Startup intro: audio thread failed=%d\n", result);
					return false;
				}
				m_started = true;
				return true;
			}

			void Finish()
			{
				if (m_started)
				{
					pthread_join(m_thread, nullptr);
					m_started = false;
				}
				if (m_handle >= 0)
				{
					const int result = sceAudioOutClose(m_handle);
					ProbeLog("Startup intro: audio close=%#x\n", result);
					m_handle = -1;
				}
			}

			~IntroAudio() { Finish(); }

			void Stop() { m_stop.store(true, std::memory_order_relaxed); }

		private:
			static constexpr size_t Grain = 512;
			static void* ThreadEntry(void* context)
			{
				static_cast<IntroAudio*>(context)->Run();
				return nullptr;
			}

			void Run()
			{
				alignas(64) int16_t buffer[Grain * 2]{};
				for (size_t offset = 0; offset < m_samples.size() && !m_stop.load(std::memory_order_relaxed); offset += Grain * 2)
				{
					const size_t count = std::min(Grain * 2, m_samples.size() - offset);
					std::memset(buffer, 0, sizeof(buffer));
					std::memcpy(buffer, m_samples.data() + offset, count * sizeof(int16_t));
					const int result = sceAudioOutOutput(m_handle, buffer);
					if (result < 0)
					{
						ProbeLog("Startup intro: audio output failed=%#x offset=%zu\n", result, offset);
						break;
					}
				}
				sceAudioOutOutput(m_handle, nullptr);
			}

			std::vector<int16_t> m_samples;
			std::atomic<bool> m_stop{false};
			int m_handle = -1;
			pthread_t m_thread{};
			bool m_started = false;
		};

		// X, O or OPTIONS skips the intro video (a button already held at launch does not).
		bool IntroSkipPressed(int pad, u32& previous)
		{
			OrbisPadData data{};
			if (pad < 0 || scePadReadState(pad, &data) != 0 || !data.connected)
				return false;
			const u32 pressed = data.buttons & ~previous;
			previous = data.buttons;
			return (pressed & (ORBIS_PAD_BUTTON_CROSS | ORBIS_PAD_BUTTON_CIRCLE | ORBIS_PAD_BUTTON_OPTIONS)) != 0;
		}

		void PlayStartupSequence(int pad)
		{
			ProbeLog("STAGE: branded startup loading\n");
			constexpr double loading_seconds = 2.35;
			Common::Timer loading_timer;
			for (;;)
			{
				const double elapsed = loading_timer.GetTimeSeconds();
				const unsigned progress = static_cast<unsigned>(std::min(elapsed / loading_seconds, 1.0) * 100.0);
				PresentStartupLoading(progress, static_cast<float>(elapsed * 275.0));
				if (elapsed >= loading_seconds)
					break;
				Threading::Sleep(16);
			}

			ProbeLog("STAGE: startup intro video\n");
			unsigned frame_count = 0;
			double fps = 0.0;
			const std::string manifest_path = std::string(IntroDirectory) + "/manifest.txt";
			if (FILE* manifest = std::fopen(manifest_path.c_str(), "r"))
			{
				char line[96];
				while (std::fgets(line, sizeof(line), manifest))
				{
					unsigned value = 0;
					double decimal = 0.0;
					if (std::sscanf(line, "frames=%u", &value) == 1)
						frame_count = value;
					else if (std::sscanf(line, "fps=%lf", &decimal) == 1)
						fps = decimal;
				}
				std::fclose(manifest);
			}
			if (frame_count == 0 || frame_count > 300 || fps < 1.0 || fps > 60.0)
			{
				ProbeLog("Startup intro: invalid manifest frames=%u fps=%.3f\n", frame_count, fps);
				HideIntro();
				return;
			}
			char path[160];
			std::snprintf(path, sizeof(path), "%s/frame_%03u.jpg", IntroDirectory, 1u);
			auto frame = LoadImageFile(path, "intro frame", false);
			if (!frame)
			{
				ProbeLog("Startup intro: first frame unavailable; continuing to library\n");
				HideIntro();
				return;
			}
			PresentIntroFrame(frame);
			IntroAudio audio;
			audio.Start();
			u32 held = 0;
			IntroSkipPressed(pad, held);
			bool skipped = false;
			Common::Timer video_timer;
			for (unsigned index = 2; index <= frame_count && !skipped; index++)
			{
				std::snprintf(path, sizeof(path), "%s/frame_%03u.jpg", IntroDirectory, index);
				auto next = LoadImageFile(path, "intro frame", false);
				if (!next)
					break;
				const double deadline = static_cast<double>(index - 1) / fps;
				while (!skipped && video_timer.GetTimeSeconds() < deadline)
				{
					skipped = IntroSkipPressed(pad, held);
					Threading::Sleep(1);
				}
				if (!skipped)
					PresentIntroFrame(next);
			}
			while (!skipped && video_timer.GetTimeSeconds() < static_cast<double>(frame_count) / fps)
			{
				skipped = IntroSkipPressed(pad, held);
				Threading::Sleep(1);
			}
			if (skipped)
			{
				audio.Stop();
				ProbeLog("Startup intro: skipped at %.2f s\n", video_timer.GetTimeSeconds());
			}
			audio.Finish();
			HideIntro();
			ProbeLog("Startup intro: finished frames=%u fps=%.3f\n", frame_count, fps);
		}
	} // namespace

	const char* ActivePerformanceProfileName()
	{
		return LauncherSettings[0].values[GetSetting(0, Marker)];
	}

	bool Select(int& pad, std::string& path, GamePlatform& platform)
	{
		platform = GamePlatform::Unknown;
		ProbeLog("STAGE: Game menu\n");
		if (!MTGS::WaitForOpen())
		{
			ProbeLog("Game menu: GS initialization failed\n");
			return false;
		}
		// Decode the packaged button artwork on the CPU thread; the GS callback
		// only uploads textures and draws them.
		LoadUiAssets();
		PresentStartupLoading(0, 0.0f);
		// Keep the system pic1 visible until the first Vulkan loading frame exists.
		sceSystemServiceHideSplashScreen();
		PlayStartupSequence(pad);
		MigrateSettings();
		InitializeDefaultProfile();
		InstallBundledPatches();
		PPEmu::ExportLogs();
		// (AI-assisted) Query the public release endpoint asynchronously. The
		// launcher remains usable while DNS/HTTPS is in progress.
		PS4Release::Start();
		auto library = Scan();
		auto favorites = LoadPathList(FavoritesFile);
		auto recent = LoadPathList(RecentFile);
		LibraryView view = LibraryView::Library;
		SettingsEditor editor;
		auto items = BuildView(library, view, favorites, recent, editor);
		Publish(items, view);
		size_t selected = 0;
		OrbisPadData initial{};
		u32 previous = pad >= 0 && scePadReadState(pad, &initial) == 0 ? initial.buttons : 0;
		Common::Timer timer;
		double next_repeat = 0.0, next_pad_open = 0.0;
		u32 held_direction = 0;
		bool start = false;
		bool sidebar_focused = false;
		bool exit_dialog_visible = false;
		bool exit_confirm = false;
		std::string status;
		DiscProbe disc_probe;
		DiscCoverDownload disc_cover;
		DiscCoverDownload library_cover;
		size_t library_cover_index = 0;
		std::string disc_status;
		bool boot_disc_when_ready = false;
		const auto pump_library_cover = [&]() {
			if (library_cover.Active())
				return;
			while (library_cover_index < library.size())
			{
				Item& item = library[library_cover_index++];
				if (item.cover || item.serial.empty())
					continue;
				if (library_cover.Start(item.serial, item.name, item.platform))
				{
					ProbeLog("Game menu: queued cover serial=%s title=%s\n", item.serial.c_str(), item.name.c_str());
					return;
				}
			}
		};
		const auto probe_disc = [&](bool boot) {
			if (disc_probe.active) return;
			editor.disc = {};
			boot_disc_when_ready = boot;
			const bool started = disc_probe.Start();
			items = {{started ? "Comprobando el DVD..." : "Falló la detección del disco", {}, {}, false}};
			selected = 0;
			Publish(items, view);
			status = started ? "Reading the drive. You can continue browsing." : disc_probe.error;
			disc_status = status;
		};
		const auto set_view = [&](LibraryView next) {
			boot_disc_when_ready = false;
			view = next;
			editor.game = {};
			items = BuildView(library, view, favorites, recent, editor);
			selected = 0;
			Publish(items, view);
			status.clear();
			if (view == LibraryView::Disc)
			{
				if (!disc_probe.active) probe_disc(false);
				else status = "Comprobando el DVD...";
			}
		};
		// Cheats view state.
		CheatGame cheat_game;
		std::vector<CheatEntry> cheat_entries;
		CheatDownload cheat_download;
		LibraryView cheat_return_view = LibraryView::Library;
		size_t cheat_return_selected = 0;
		const auto refresh_cheats = [&](bool keep_selection) {
			u32 unlabelled = 0;
			cheat_entries = LoadCheatEntries(cheat_game, &unlabelled);
			const bool searching = cheat_download.Active() && cheat_download.Game().serial == cheat_game.serial &&
			                       cheat_download.Game().crc == cheat_game.crc;
			items = BuildCheatItems(cheat_game, cheat_entries, searching);
			if (!keep_selection || selected >= items.size())
				selected = cheat_entries.empty() ? 0 : 1;
			Publish(items, view);
			if (unlabelled > 0)
				ProbeLog("Cheats: %s has %u unlabelled cheat lines (always on when any cheat is enabled)\n",
					CheatFileStem(cheat_game).c_str(), unlabelled);
		};
		const auto search_cheats = [&]() {
			if (cheat_download.Active())
				status = "Ya hay una búsqueda en marcha...";
			else if (cheat_download.Start(cheat_game))
				status = "Buscando trucos y mejoras para " + cheat_game.title + "...";
			else
				status = "No se puede buscar: este juego no tiene un serial válido.";
		};
		const auto open_cheats = [&](const Item& game_item) {
			cheat_game = {game_item.serial, game_item.name, game_item.crc};
			cheat_return_view = view;
			cheat_return_selected = selected;
			view = LibraryView::Cheats;
			status = "Trucos de " + cheat_game.title + " (" + cheat_game.serial + " / " + CrcText(cheat_game.crc) + ")";
			u32 unlabelled = 0;
			if (LoadCheatEntries(cheat_game, &unlabelled).empty() && access(CheatSearchedMarker(cheat_game).c_str(), F_OK) != 0)
				search_cheats();
			refresh_cheats(false);
			ProbeLog("Cheats: opened %s entries=%zu\n", CheatFileStem(cheat_game).c_str(), cheat_entries.size());
		};
		const auto close_cheats = [&]() {
			view = cheat_return_view;
			items = BuildView(library, view, favorites, recent, editor);
			selected = std::min(cheat_return_selected, items.empty() ? size_t{0} : items.size() - 1);
			Publish(items, view);
			status.clear();
		};
		// Games folder browser (Settings > Carpeta de juegos).
		std::string browse_folder;
		size_t folder_return_selected = 0;
		const auto show_folders = [&](const std::string& folder) {
			browse_folder = folder;
			view = LibraryView::Folders;
			items = BuildFolderItems(folder);
			selected = 0;
			Publish(items, view);
			status = folder.empty() ? "Elige la unidad donde están tus juegos." : folder;
		};
		const auto close_folders = [&]() {
			view = LibraryView::Settings;
			items = BuildView(library, view, favorites, recent, editor);
			selected = std::min(folder_return_selected, items.empty() ? size_t{0} : items.size() - 1);
			Publish(items, view);
		};
		// Library refreshes now begin a serialized cover queue. The UI remains
		// responsive while each native HTTPS request completes in its own thread.
		pump_library_cover();
		for (;;)
		{
			const double now = timer.GetTimeSeconds();
			if (cheat_download.Collect())
			{
				const CheatGame& found = cheat_download.Game();
				const bool any = cheat_download.FoundCheats() || cheat_download.FoundPatches();
				if (view == LibraryView::Cheats && found.serial == cheat_game.serial && found.crc == cheat_game.crc)
				{
					refresh_cheats(true);
					status = any ? (std::to_string(cheat_entries.size()) + " trucos/mejoras para " + cheat_game.title +
					                   ". X: activar o desactivar.") :
					               "No se encontraron trucos en internet para " + cheat_game.title + ".";
				}
			}
			if (library_cover.Collect())
			{
				for (Item& item : library)
				{
					if (item.serial == library_cover.Serial() && !item.cover)
						item.cover = LoadCover(item.name + ".iso");
				}
				if (view != LibraryView::Disc && view != LibraryView::Cheats && view != LibraryView::Folders)
				{
					items = BuildView(library, view, favorites, recent, editor);
					Publish(items, view);
				}
				pump_library_cover();
			}
			if (disc_cover.Collect() && view == LibraryView::Disc && !disc_probe.active && disc_probe.reader &&
				disc_probe.reader->GetInfo().serial == disc_cover.Serial() && items.size() == 1 && items[0].path == PS4Disc::DevicePath)
			{
				if (disc_cover.Succeeded())
				{
					items[0].cover = LoadCover(disc_cover.Serial() + ".iso");
					Publish(items, view);
				}
				status = disc_status;
				if (!disc_cover.Succeeded())
					status += " Carátula no disponible. Triángulo para reintentar.";
			}
			if (disc_probe.Collect())
			{
				if (disc_probe.reader)
				{
					const auto& disc = disc_probe.reader->GetInfo();
					const auto* game = GameDatabase::findGame(disc.serial);
					const std::string title = game ? std::string(game->name) : "PS2 DVD - " + disc.serial;
					// Serial identifies the exact disc edition; the database title is a fallback.
					auto cover = LoadCover(disc.serial + ".iso");
					if (!cover && game && title.find_first_of("/\\") == std::string::npos)
						cover = LoadCover(title + ".iso");
					if (!cover && !boot_disc_when_ready && !disc_cover.Active())
						disc_cover.Start(disc.serial);
					editor.disc = {title, PS4Disc::DevicePath, std::move(cover), false, disc.serial, GamePlatform::PS2};
					if (view == LibraryView::Settings && editor.game.serial.empty())
					{
						const std::string selected_path = items[selected].path;
						items = BuildView(library, view, favorites, recent, editor);
						const auto same = std::find_if(items.begin(), items.end(),
							[&](const Item& item) { return item.path == selected_path; });
						selected = same == items.end() ? 0 : static_cast<size_t>(same - items.begin());
						Publish(items, view);
					}
					if (view != LibraryView::Disc)
						continue;
					items = {editor.disc};
					status = disc.serial + (disc.dual_type ? " | Dual-layer DVD | Press X to start." : " | DVD | Press X to start.");
					if (boot_disc_when_ready)
					{
						path = PS4Disc::DevicePath;
						platform = GamePlatform::PS2;
						PS4Disc::Prepare(std::move(disc_probe.reader));
						PrepareGameSettings(disc.serial, title);
						start = true;
						ProbeLog("Game menu: selected physical DVD %s\n", title.c_str());
						break;
					}
				}
				else
				{
					if (view != LibraryView::Disc)
						continue;
					items = {{"DVD no disponible", {}, {}, false}};
					status = disc_probe.error;
				}
				boot_disc_when_ready = false;
				disc_status = status;
				if (disc_cover.Active())
					status += " Descargando carátula...";
				selected = 0;
				Publish(items, view);
			}
			if (pad < 0 && now >= next_pad_open)
			{
				next_pad_open = now + 1.0;
				OrbisUserServiceUserId user = 0;
				if (sceUserServiceGetInitialUser(&user) == 0)
					pad = scePadOpen(user, 0, 0, nullptr);
			}
			OrbisPadData data{};
			const bool connected = pad >= 0 && scePadReadState(pad, &data) == 0 && data.connected;
			const u32 buttons = connected ? data.buttons : 0;
			const u32 pressed = buttons & ~previous;
			previous = buttons;
			if (exit_dialog_visible)
			{
				u32 dialog_navigation = 0;
				if (buttons & ORBIS_PAD_BUTTON_LEFT)
					dialog_navigation = ORBIS_PAD_BUTTON_LEFT;
				else if (buttons & ORBIS_PAD_BUTTON_RIGHT)
					dialog_navigation = ORBIS_PAD_BUTTON_RIGHT;
				else if (connected && data.leftStick.x < 72)
					dialog_navigation = ORBIS_PAD_BUTTON_LEFT;
				else if (connected && data.leftStick.x > 184)
					dialog_navigation = ORBIS_PAD_BUTTON_RIGHT;
				if (dialog_navigation && (dialog_navigation != held_direction || now >= next_repeat))
				{
					exit_confirm = dialog_navigation == ORBIS_PAD_BUTTON_LEFT;
					next_repeat = now + (dialog_navigation == held_direction ? 0.12 : 0.35);
				}
				held_direction = dialog_navigation;
				if (pressed & ORBIS_PAD_BUTTON_LEFT)
					exit_confirm = true;
				else if (pressed & ORBIS_PAD_BUTTON_RIGHT)
					exit_confirm = false;
				if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
					exit_dialog_visible = false;
				else if (pressed & ORBIS_PAD_BUTTON_CROSS)
				{
					if (exit_confirm)
						break;
					exit_dialog_visible = false;
				}
				Present(selected, status, connected, sidebar_focused, exit_dialog_visible, exit_confirm);
				Threading::Sleep(16);
				continue;
			}
			if ((pressed & ORBIS_PAD_BUTTON_CIRCLE) && view == LibraryView::Settings && !editor.game.serial.empty())
			{
				set_view(LibraryView::Settings);
				continue;
			}
			if ((pressed & ORBIS_PAD_BUTTON_CIRCLE) && view == LibraryView::Cheats)
			{
				close_cheats();
				Present(selected, status, connected, false, false, false);
				Threading::Sleep(16);
				continue;
			}
			if (view == LibraryView::Folders &&
				(pressed & (ORBIS_PAD_BUTTON_CIRCLE | ORBIS_PAD_BUTTON_CROSS | ORBIS_PAD_BUTTON_TRIANGLE)))
			{
				if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
				{
					if (browse_folder.empty())
					{
						close_folders();
						status.clear();
					}
					else
						show_folders(ParentFolder(browse_folder));
				}
				else if (pressed & ORBIS_PAD_BUTTON_TRIANGLE)
					show_folders(browse_folder);
				else if (selected < items.size() && items[selected].path == UseFolderPath)
				{
					const std::string folder = browse_folder;
					if (!SaveGamesFolder(folder))
						status = "No se pudo guardar la carpeta de juegos.";
					else
					{
						library = Scan();
						library_cover_index = 0;
						pump_library_cover();
						close_folders();
						const size_t games = CountGames(folder);
						status = "Carpeta de juegos: " + folder + " (" + std::to_string(games) +
						         (games == 1 ? " juego). Ya está en la Biblioteca." : " juegos). Ya están en la Biblioteca.");
						ProbeLog("Game menu: games folder -> %s (%zu images)\n", folder.c_str(), games);
					}
				}
				else if (selected < items.size() && items[selected].path.rfind(FolderPrefix, 0) == 0)
					show_folders(items[selected].path.substr(std::strlen(FolderPrefix)));
				Present(selected, status, connected, false, false, false);
				Threading::Sleep(16);
				continue;
			}
			if ((pressed & ORBIS_PAD_BUTTON_OPTIONS) && !sidebar_focused &&
				(view == LibraryView::Library || view == LibraryView::Recent || view == LibraryView::Favorites) &&
				selected < items.size())
			{
				const Item game_item = items[selected]; // copy: opening the view replaces items
				if (game_item.platform == GamePlatform::PS2 && !game_item.serial.empty() && game_item.crc != 0)
				{
					open_cheats(game_item);
					Present(selected, status, connected, false, false, false);
					Threading::Sleep(16);
					continue;
				}
				status = "Los trucos solo están disponibles para juegos de PS2 con serial detectado.";
			}
			if (pressed & ORBIS_PAD_BUTTON_CIRCLE)
			{
				boot_disc_when_ready = false;
				exit_dialog_visible = true;
				exit_confirm = false;
				Present(selected, status, connected, sidebar_focused, true, false);
				Threading::Sleep(16);
				continue;
			}
			if ((pressed & ORBIS_PAD_BUTTON_TRIANGLE) && view == LibraryView::Cheats)
			{
				search_cheats();
				refresh_cheats(true);
			}
			else if ((pressed & ORBIS_PAD_BUTTON_TRIANGLE) && view == LibraryView::Disc)
				probe_disc(false);
			else if (pressed & ORBIS_PAD_BUTTON_TRIANGLE)
			{
				const std::string old_path = items[selected].path;
				library = Scan();
				library_cover_index = 0;
				items = BuildView(library, view, favorites, recent, editor);
				pump_library_cover();
				const auto old_item = std::find_if(items.begin(), items.end(), [&](const Item& item) { return item.path == old_path; });
				selected = old_item == items.end() ? 0 : static_cast<size_t>(old_item - items.begin());
				Publish(items, view);
				status.clear();
			}
			if ((pressed & (ORBIS_PAD_BUTTON_L1 | ORBIS_PAD_BUTTON_R1)) && view != LibraryView::Cheats &&
				view != LibraryView::Folders)
			{
				constexpr unsigned view_count = 5;
				unsigned next = static_cast<unsigned>(view);
				next = pressed & ORBIS_PAD_BUTTON_L1 ? (next + view_count - 1) % view_count : (next + 1) % view_count;
				set_view(static_cast<LibraryView>(next));
			}
			u32 navigation = 0;
			if (buttons & ORBIS_PAD_BUTTON_LEFT)
				navigation = ORBIS_PAD_BUTTON_LEFT;
			else if (buttons & ORBIS_PAD_BUTTON_RIGHT)
				navigation = ORBIS_PAD_BUTTON_RIGHT;
			else if (buttons & ORBIS_PAD_BUTTON_UP)
				navigation = ORBIS_PAD_BUTTON_UP;
			else if (buttons & ORBIS_PAD_BUTTON_DOWN)
				navigation = ORBIS_PAD_BUTTON_DOWN;
			if (connected && navigation == 0)
			{
				if (data.leftStick.x < 72)
					navigation = ORBIS_PAD_BUTTON_LEFT;
				else if (data.leftStick.x > 184)
					navigation = ORBIS_PAD_BUTTON_RIGHT;
				else if (data.leftStick.y < 72)
					navigation = ORBIS_PAD_BUTTON_UP;
				else if (data.leftStick.y > 184)
					navigation = ORBIS_PAD_BUTTON_DOWN;
			}
			if (navigation && (navigation != held_direction || now >= next_repeat))
			{
				// (AI-assisted) Carousel: Left/Right move along the row, Up goes to the tabs;
				// on the tabs Left/Right change the page and Down comes back to the row.
				if (sidebar_focused)
				{
					unsigned next = static_cast<unsigned>(view);
					if (navigation == ORBIS_PAD_BUTTON_LEFT && next > 0)
						set_view(static_cast<LibraryView>(next - 1));
					else if (navigation == ORBIS_PAD_BUTTON_RIGHT && next < 4)
						set_view(static_cast<LibraryView>(next + 1));
					else if (navigation == ORBIS_PAD_BUTTON_DOWN)
						sidebar_focused = false;
				}
				else
				{
					if (navigation == ORBIS_PAD_BUTTON_LEFT && selected > 0)
						--selected;
					else if (navigation == ORBIS_PAD_BUTTON_RIGHT && selected + 1 < items.size())
						++selected;
					else if (navigation == ORBIS_PAD_BUTTON_UP)
						sidebar_focused = view != LibraryView::Cheats && view != LibraryView::Folders;
				}
				next_repeat = now + (navigation == held_direction ? 0.10 : 0.35);
				status.clear();
			}
			held_direction = navigation;
			if ((pressed & ORBIS_PAD_BUTTON_SQUARE) && !sidebar_focused && view != LibraryView::Disc)
			{
				const std::string selected_path = items[selected].path;
				if (!selected_path.empty() && selected_path != BiosEntryPath && !IsSettingPath(selected_path) &&
					view != LibraryView::Cheats && view != LibraryView::Settings && view != LibraryView::Folders)
				{
					const auto found = std::find(favorites.begin(), favorites.end(), selected_path);
					const bool removing = found != favorites.end();
					if (removing)
						favorites.erase(found);
					else
						favorites.push_back(selected_path);
					status = SavePathList(FavoritesFile, favorites) ?
					             (removing ? "Quitado de favoritos." : "Añadido a favoritos.") :
					             "No se pudieron guardar los favoritos.";
					items = BuildView(library, view, favorites, recent, editor);
					const auto same_item = std::find_if(items.begin(), items.end(), [&](const Item& item) { return item.path == selected_path; });
					selected = same_item == items.end() ? std::min(selected, items.size() - 1) : static_cast<size_t>(same_item - items.begin());
					Publish(items, view);
				}
			}
			if (pressed & ORBIS_PAD_BUTTON_CROSS)
			{
				if (sidebar_focused)
				{
					sidebar_focused = false;
					continue;
				}
				if (view == LibraryView::Disc)
				{
					// Re-probe before launch, so an ejected/replaced DVD cannot use old metadata.
					probe_disc(true);
					Present(selected, status, connected, false, false, false);
					Threading::Sleep(16);
					continue;
				}
				if (view == LibraryView::Cheats)
				{
					if (items[selected].path == CheatSearchPath)
						search_cheats();
					else if (IsCheatPath(items[selected].path))
					{
						const size_t index = std::strtoul(items[selected].path.c_str() + std::strlen(CheatPrefix), nullptr, 10);
						if (index < cheat_entries.size())
						{
							const std::string key = CheatKey(cheat_entries[index]);
							std::vector<std::string> enabled = LoadEnabledCheats(cheat_game.serial);
							const auto found = std::find(enabled.begin(), enabled.end(), key);
							const bool on = found == enabled.end();
							if (on)
								enabled.push_back(key);
							else
								enabled.erase(found);
							if (!SaveEnabledCheats(cheat_game.serial, enabled))
								status = "No se pudieron guardar los trucos. Comprueba el almacenamiento.";
							else if (Marker("vm-use-ppsuperia2") && !PPEmu::UsesTitleLua(cheat_game.serial))
								status = "Selección guardada. Esta prueba de Strike Force arranca sin trucos.";
							else
								status = cheat_entries[index].name + (on ? ": activado." : ": desactivado.") +
									" Se aplica al iniciar el juego.";
						}
					}
					refresh_cheats(true);
					Present(selected, status, connected, false, false, false);
					Threading::Sleep(16);
					continue;
				}
				if (view == LibraryView::Settings && items[selected].path == GamesFolderPath)
				{
					folder_return_selected = selected;
					const std::string folder = CustomGamesFolder();
					DIR* current = folder.empty() ? nullptr : opendir(folder.c_str());
					if (current)
						closedir(current);
					show_folders(current ? folder : std::string());
					Present(selected, status, connected, false, false, false);
					Threading::Sleep(16);
					continue;
				}
				if (view == LibraryView::Settings && !items[selected].serial.empty())
				{
					const Item& item = items[selected];
					if (ReadGameProfile(item.serial, editor.enabled))
					{
						editor.game = {item.serial, item.name};
						items = BuildView(library, view, favorites, recent, editor);
						selected = 0;
						Publish(items, view);
						status.clear();
					}
					else
						status = "No se pudo leer el perfil de " + item.name;
					Present(selected, status, connected, false, false, false);
					continue;
				}
				if (view == LibraryView::Settings && IsSettingPath(items[selected].path))
				{
					const size_t id = SettingIndex(items[selected].path);
					const unsigned value = (editor.Value(id) + 1) % LauncherSettings[id].count;
					const CurrentGame& game = editor.game;
					if (!editor.Change(id, value))
					{
						status = "No se pudieron guardar los ajustes de " + game.name;
						Present(selected, status, connected, false, false, false);
						continue;
					}
					status = std::string(LauncherSettings[id].name) + ": " + LauncherSettings[id].values[value] +
					         (id == FirstGlobalSetting ? ". Se aplica al volver a abrir PPsuperIA2." :
					          IsGlobalSetting(id) ? ". Se aplica al iniciar el próximo juego (todos los juegos)." :
					          game.name.empty() ? ". Se aplica al iniciar el próximo juego." :
					                              ". Guardado para " + game.name + ".");
					if (id == 0)
						status += " Los demás ajustes se han actualizado.";
					ProbeLog("Game menu: setting %s -> %s\n", LauncherSettings[id].name, LauncherSettings[id].values[value]);
					items = BuildView(library, view, favorites, recent, editor);
					Publish(items, view);
					Present(selected, status, connected, false, false, false);
					Threading::Sleep(16);
					continue;
				}
				path = items[selected].path;
				struct stat info{};
				if (path == BiosEntryPath)
				{
					if (!HasBiosImage())
					{
						status = "No se encontró BIOS de PS2. Copia un archivo BIOS a /data/PPsuperIA2/bios.";
						path.clear();
					}
					else
					{
						Present(selected, "Iniciando menú del sistema PS2...", connected, false, false, false);
						while (scePadReadState(pad, &data) == 0 && data.connected && (data.buttons & ORBIS_PAD_BUTTON_CROSS))
							Threading::Sleep(16);
						// Empty path = boot the BIOS with no disc (main.cpp uses CDVD_SourceType::NoDisc).
						SaveCurrentGame({}, {});
						path.clear();
						platform = GamePlatform::PS2;
						start = true;
						ProbeLog("Game menu: selected PS2 System Menu (BIOS, no disc)\n");
						break;
					}
				}
				else if (path.empty())
					status = view == LibraryView::Disc     ? "Physical disc support is being prepared." :
					         view == LibraryView::Settings ? "Settings options will be added here." :
					                                         "No game is available in this view.";
				else if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0)
					status = "Archivo no disponible. Pulsa Triángulo para recargar la biblioteca.";
				else if (Marker("vm-use-ppsuperia2") && items[selected].platform != GamePlatform::PS1)
				{
					// Settings > Emulador de PS2 = PPsuperIA2: the main (Sony) emulator boots the image
					// through the separately installed launcher package.
					std::string extension = path.size() >= 4 ? path.substr(path.size() - 4) : std::string();
					std::transform(extension.begin(), extension.end(), extension.begin(),
						[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
					if (extension != ".iso")
						status = "El emulador PPsuperIA2 solo abre imágenes ISO. Para este juego pon Ajustes > Emulador de PS2: PCSX2.";
					else
					{
						Present(selected, "Abriendo PPsuperIA2...", connected, false, false, false);
						while (scePadReadState(pad, &data) == 0 && data.connected && (data.buttons & ORBIS_PAD_BUTTON_CROSS))
							Threading::Sleep(16);
						// (AI-assisted) The cheats and patches switched on in Trucos also work here: they go
						// to the emulator's Lua title config (with the in-game menu), written every frame.
						std::vector<std::string> cheat_names, patch_names;
						for (const std::string& key : LoadEnabledCheats(items[selected].serial))
							(key[0] == 'C' ? cheat_names : patch_names).push_back(key.substr(2));
						u32 cheat_groups = 0;
						const std::string cheats_lua = items[selected].serial.empty() || !PPEmu::UsesTitleLua(items[selected].serial) ? std::string() :
							Patch::BuildMainEmulatorCheats(items[selected].serial, items[selected].crc, cheat_names, patch_names, &cheat_groups);
						std::string message;
						if (PPEmu::Launch(path, items[selected].serial, items[selected].name, message, cheats_lua))
						{
							if (cheat_groups)
								message += cheat_groups == 1 ? " Con 1 truco." : " Con " + std::to_string(cheat_groups) + " trucos.";
							recent.erase(std::remove(recent.begin(), recent.end(), path), recent.end());
							recent.insert(recent.begin(), path);
							if (recent.size() > 24)
								recent.resize(24);
							SavePathList(RecentFile, recent);
						}
						status = message;
						if (PPEmu::ExecRequested())
						{
							// Combined package: close the library; main() starts the emulator.
							Present(selected, status, connected, false, false, false);
							path.clear();
							break;
						}
					}
					path.clear();
					Present(selected, status, connected, false, false, false);
					Threading::Sleep(16);
					continue;
				}
				else
				{
					// (AI-assisted) Keep an unreadable/unsupported image in the launcher
					// with an error, instead of tearing down the UI and exiting the app.
					InputIsoFile image;
					Error image_error;
					if (!image.Open(path, &image_error))
					{
						status = "No se puede abrir el juego: " + image_error.GetDescription();
						ProbeLog("Game menu: launch rejected %s: %s\n", path.c_str(), image_error.GetDescription().c_str());
						Present(selected, status, connected, false, false, false);
						Threading::Sleep(16);
						continue;
					}
					image.Close();
					recent.erase(std::remove(recent.begin(), recent.end(), path), recent.end());
					recent.insert(recent.begin(), path);
					if (recent.size() > 24)
						recent.resize(24);
					if (!SavePathList(RecentFile, recent))
						ProbeLog("Game menu: could not save recent list\n");
					Present(selected, "Iniciando...", connected, false, false, false);
					// Consume the confirmation before handing the controller to the game.
					while (scePadReadState(pad, &data) == 0 && data.connected && (data.buttons & ORBIS_PAD_BUTTON_CROSS))
						Threading::Sleep(16);
					PrepareGameSettings(items[selected].serial, items[selected].name);
					start = true;
					ProbeLog("Game menu: selected %s\n", path.c_str());
					platform = items[selected].platform;
					break;
				}
			}
			Present(selected, connected ? (view == LibraryView::Disc && status.empty() ? disc_status : status) : "Conecta un mando para elegir un juego.", connected,
				sidebar_focused, false, false);
			Threading::Sleep(16);
		}
		// Never destroy a live probe or leave a detached thread using menu state.
		disc_cover.Cancel();
		while (disc_cover.Active() && !disc_cover.Collect())
		{
			Present(selected, "Terminando la descarga de la carátula...", true, sidebar_focused, false, false);
			Threading::Sleep(16);
		}
		// The driver timeout is requested per command; hardware behavior needs proper testing.
		while (disc_probe.active && !disc_probe.Collect())
		{
			Present(selected, "Terminando la detección del disco...", true, sidebar_focused, false, false);
			Threading::Sleep(16);
		}
		if (start && path == PS4Disc::DevicePath)
		{
			OrbisPadData released{};
			while (scePadReadState(pad, &released) == 0 && released.connected && (released.buttons & ORBIS_PAD_BUTTON_CROSS))
				Threading::Sleep(16);
		}
		MTGS::RunOnGSThread([start]() {
			s_visible = false;
			s_sidebar_focused = false;
			s_exit_dialog_visible = false;
			s_exit_confirm = false;
			s_items.clear();
			s_status.clear();
			s_loading_visible = start;
			s_loading_carousel = false;
			s_loading_progress = start ? 10u : 0u;
			s_loading_status = start ? "Preparando el emulador..." : "";
			ClearCoverTextures();
			if (start)
				GSPresentCurrentFrame();
		});
		MTGS::WaitGS(false);
		return start;
	}

	bool Render()
	{
		if (s_intro_visible)
		{
			ImDrawList* draw = ImGui::GetBackgroundDrawList();
			const ImVec2 size = ImGui::GetIO().DisplaySize;
			draw->AddRectFilled(ImVec2(0, 0), size, IM_COL32(0, 0, 0, 255));
			if (ImTextureData* frame = GetIntroTexture())
			{
				const float scale = std::min(size.x / static_cast<float>(frame->Width), size.y / static_cast<float>(frame->Height));
				const ImVec2 frame_size(frame->Width * scale, frame->Height * scale);
				const ImVec2 origin((size.x - frame_size.x) * 0.5f, (size.y - frame_size.y) * 0.5f);
				draw->AddImage(frame->GetTexRef(), origin, ImVec2(origin.x + frame_size.x, origin.y + frame_size.y));
			}
			return true;
		}
		if (s_loading_visible)
		{
			ImDrawList* draw = ImGui::GetBackgroundDrawList();
			ImFont* font = ImGui::GetFont();
			const ImVec2 size = ImGui::GetIO().DisplaySize;
			const float scale = std::min(size.x / 1920.0f, size.y / 1080.0f);
			const ImVec2 origin((size.x - 1920.0f * scale) * 0.5f, (size.y - 1080.0f * scale) * 0.5f);
			const auto point = [&](float x, float y) { return ImVec2(origin.x + x * scale, origin.y + y * scale); };
			draw->AddRectFilled(ImVec2(0, 0), size, IM_COL32(15, 2, 3, 255));
			if (ImTextureData* background = GetCoverTexture(FindUiAsset("loading_background")))
				draw->AddImage(background->GetTexRef(), point(0, 0), point(1920, 1080));
			if (s_loading_carousel)
			{
				constexpr float travel = 2380.0f;
				constexpr float spacing = 520.0f;
				constexpr float art_size = 220.0f;
				for (unsigned index = 0; index < 4; index++)
				{
					const float x = std::fmod(s_loading_carousel_phase + static_cast<float>(index) * spacing, travel) - 230.0f;
					char name[32];
					std::snprintf(name, sizeof(name), "loading_carousel_%u", index + 1);
					if (ImTextureData* art = GetCoverTexture(FindUiAsset(name)))
						draw->AddImage(art->GetTexRef(), point(x, 475), point(x + art_size, 475 + art_size),
							ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 238, 236, 235));
				}
			}

			// (AI-assisted) CyberTV-style loading bar: compact dark rail, neon glow,
			// blue/cyan fill, highlight and a real stage percentage. Needs proper testing
			// on a 720p console output in addition to the normal 1080p path.
			constexpr float bx = 630.0f, bw = 660.0f, bh = 14.0f;
			const float by = s_loading_carousel ? 748.0f : 674.0f;
			const float progress = static_cast<float>(std::min(s_loading_progress, 100u)) / 100.0f;
			const float fill_width = std::max(0.0f, (bw - 4.0f) * progress);
			for (int glow = 4; glow >= 1; --glow)
			{
				const float spread = static_cast<float>(glow) * 5.0f;
				draw->AddRectFilled(point(bx - spread, by - spread), point(bx + bw + spread, by + bh + spread),
					IM_COL32(255, 0, 4, 12 + (4 - glow) * 7), (7.0f + spread) * scale);
			}
			draw->AddRectFilled(point(bx, by), point(bx + bw, by + bh), IM_COL32(35, 5, 7, 245), 7.0f * scale);
			draw->AddRect(point(bx, by), point(bx + bw, by + bh), IM_COL32(143, 49, 51, 235), 7.0f * scale,
				1.0f * scale, 0);
			if (fill_width > 0.0f)
			{
				draw->AddRectFilledMultiColor(point(bx + 2, by + 2), point(bx + 2 + fill_width, by + bh - 2),
					IM_COL32(255, 0, 30, 255), IM_COL32(255, 62, 0, 255),
					IM_COL32(255, 33, 0, 255), IM_COL32(255, 34, 49, 255));
				if (fill_width > 8.0f)
					draw->AddRectFilled(point(bx + 4, by + 3), point(bx + fill_width - 2, by + 6),
						IM_COL32(255, 235, 229, 125), 1.5f * scale);
			}
			char percentage[16];
			std::snprintf(percentage, sizeof(percentage), "%u%%", std::min(s_loading_progress, 100u));
			const float percent_width = font->CalcTextSizeA(17.0f * scale, FLT_MAX, 0.0f, percentage).x / scale;
			draw->AddText(font, 17.0f * scale, point(960.0f - percent_width * 0.5f, by + 29),
				IM_COL32(241, 204, 203, 255), percentage);
			if (!s_loading_status.empty())
			{
				const float status_width = font->CalcTextSizeA(18.0f * scale, FLT_MAX, 0.0f, s_loading_status.c_str()).x / scale;
				draw->AddText(font, 18.0f * scale, point(960.0f - status_width * 0.5f, by + 62),
					IM_COL32(249, 222, 222, 255), s_loading_status.c_str());
			}
			return true;
		}
		const auto menu_state = UnpackInGameMenuState(s_in_game_state.load(std::memory_order_acquire));
		if (menu_state.visible)
		{
			const unsigned selected_row = menu_state.selected;
			const unsigned max_upscale = menu_state.max_upscale;
			const unsigned upscale = menu_state.upscale;
			const unsigned aspect = menu_state.aspect;
			const bool show_performance_overlay = menu_state.show_overlay;
			const unsigned quick_slot = menu_state.quick_slot;
			const bool reset_armed = menu_state.reset_armed;
			ImDrawList* draw = ImGui::GetBackgroundDrawList();
			ImFont* font = ImGui::GetFont();
			const ImVec2 size = ImGui::GetIO().DisplaySize;
			const float scale = std::min(size.x / 1920.0f, size.y / 1080.0f);
			const auto point = [scale](float x, float y) { return ImVec2(x * scale, y * scale); };
			const auto image = [&](const char* name, float x, float y, float w, float h) {
				if (ImTextureData* texture = GetCoverTexture(FindUiAsset(name)))
					draw->AddImage(texture->GetTexRef(), point(x, y), point(x + w, y + h));
			};
			const ImU32 white = IM_COL32(239, 246, 253, 255);
			const ImU32 muted = IM_COL32(193, 158, 157, 255);
			const ImU32 accent = IM_COL32(255, 45, 45, 255);
			const ImU32 panel = IM_COL32(40, 7, 7, 218);
			draw->AddRectFilled(ImVec2(0, 0), size, IM_COL32(14, 0, 2, 158));
			draw->AddRectFilled(point(64, 38), point(1856, 1042), panel, 24.0f * scale);
			draw->AddRect(point(64, 38), point(1856, 1042), IM_COL32(204, 39, 36, 235), 24.0f * scale,
				2.0f * scale, 0);
			draw->AddRectFilled(point(64, 38), point(1856, 170), IM_COL32(34, 4, 4, 205), 24.0f * scale);
			draw->AddLine(point(64, 170), point(1856, 170), IM_COL32(157, 41, 38, 150), 1.0f * scale);
			image("status_controle", 126, 82, 40, 34);
			draw->AddText(font, 34.0f * scale, point(196, 82), white, "Menú del emulador");
			draw->AddText(font, 18.0f * scale, point(138, 177), muted, "JUEGO EN PAUSA");
			if (!s_in_game_title.empty())
			{
				// The game's name at the header's right end, cut with "..." when it would reach the title.
				std::string title = s_in_game_title;
				const auto width = [&](const std::string& t) { return font->CalcTextSizeA(24.0f * scale, FLT_MAX, 0.0f, t.c_str()).x / scale; };
				while (title.size() > 4 && width(title) > 1000.0f)
				{
					title.pop_back();
					while (!title.empty() && (static_cast<unsigned char>(title.back()) & 0xC0) == 0x80)
						title.pop_back(); // never cut a UTF-8 character in half
				}
				if (title != s_in_game_title)
					title += "...";
				draw->AddText(font, 24.0f * scale, point(1800.0f - width(title), 92), IM_COL32(236, 202, 202, 255), title.c_str());
			}
			char resolution[96];
			std::snprintf(resolution, sizeof(resolution), "Resolución interna:  < %ux >%s", upscale,
				upscale == 1 ? "  (nativa, recomendado)" : "  (baja los FPS)");
			static constexpr const char* aspect_names[] = {"Estirar", "Auto", "4:3", "16:9", "10:7"};
			char aspect_label[96];
			std::snprintf(aspect_label, sizeof(aspect_label), "Formato de imagen:  < %s >", aspect_names[std::min(aspect, 4u)]);
			char performance_label[96];
			std::snprintf(performance_label, sizeof(performance_label), "Datos de rendimiento:  < %s >",
				show_performance_overlay ? "Sí" : "No");
			const char* labels[InGameRowCount] = {};
			const char* descriptions[InGameRowCount] = {};
			ImU32 description_colors[InGameRowCount];
			for (ImU32& color : description_colors)
				color = muted;
			const auto tone_color = [&](unsigned tone) {
				return tone == InGameToneBusy ? IM_COL32(255, 214, 102, 255) :
					tone == InGameToneGood ? IM_COL32(112, 230, 140, 255) :
					tone == InGameToneError ? IM_COL32(255, 120, 110, 255) : muted;
			};
			char quick_save_label[64], quick_load_label[64];
			std::snprintf(quick_save_label, sizeof(quick_save_label), "Guardado rápido:  < Ranura %u >", quick_slot);
			std::snprintf(quick_load_label, sizeof(quick_load_label), "Carga rápida:  < Ranura %u >", quick_slot);
			labels[InGameRowResume] = "Continuar";
			descriptions[InGameRowResume] = "Sigue jugando desde este mismo momento";
			labels[InGameRowQuickSave] = quick_save_label;
			descriptions[InGameRowQuickSave] = s_quick_save_text.empty() ?
				"Guarda la partida en este punto exacto (aparte de la memory card)" : s_quick_save_text.c_str();
			description_colors[InGameRowQuickSave] = tone_color(s_quick_save_tone);
			labels[InGameRowQuickLoad] = quick_load_label;
			descriptions[InGameRowQuickLoad] = s_quick_load_text.empty() ?
				"Vuelve al último guardado rápido de este juego" : s_quick_load_text.c_str();
			description_colors[InGameRowQuickLoad] = tone_color(s_quick_load_tone);
			labels[InGameRowResolution] = resolution;
			descriptions[InGameRowResolution] = "Calidad de imagen interna solo para esta partida";
			labels[InGameRowAspect] = aspect_label;
			descriptions[InGameRowAspect] = "Forma de la imagen en pantalla";
			labels[InGameRowOverlay] = performance_label;
			descriptions[InGameRowOverlay] = "Muestra u oculta FPS, velocidad y tiempos; L1 captura el código VU1";
			labels[InGameRowReset] = "Reiniciar juego";
			descriptions[InGameRowReset] = reset_armed ? "Pulsa X otra vez para reiniciar. Lo que no hayas guardado se pierde" :
				"Vuelve a empezar el juego desde el arranque";
			description_colors[InGameRowReset] = reset_armed ? tone_color(InGameToneError) : muted;
			labels[InGameRowMainMenu] = "Volver a la biblioteca";
			descriptions[InGameRowMainMenu] = "Cierra el juego y vuelve a la lista de juegos de PPsuperIA2";
			labels[InGameRowExit] = "Salir de PPsuperIA2";
			descriptions[InGameRowExit] = "Cierra el juego y sale de la aplicación";
			const auto draw_option_icon = [&](unsigned row, float cx, float cy, bool selected) {
				const ImU32 icon_bg = selected ? IM_COL32(214, 34, 34, 255) : IM_COL32(86, 18, 16, 255);
				const ImU32 icon_line = selected ? IM_COL32(231, 247, 255, 255) : IM_COL32(235, 179, 175, 255);
				draw->AddCircleFilled(point(cx, cy), 25.0f * scale, icon_bg, 32);
				draw->AddCircle(point(cx, cy), 25.0f * scale, selected ? accent : IM_COL32(155, 54, 49, 255), 32, 1.5f * scale);
				if (row == InGameRowResume)
				{
					draw->AddTriangleFilled(point(cx - 7, cy - 11), point(cx - 7, cy + 11), point(cx + 13, cy), icon_line);
				}
				else if (row == InGameRowQuickSave || row == InGameRowQuickLoad)
				{
					// A tray with an arrow going into it (save) or out of it (load).
					draw->AddLine(point(cx - 13, cy + 12), point(cx + 13, cy + 12), icon_line, 2.5f * scale);
					draw->AddLine(point(cx - 13, cy + 4), point(cx - 13, cy + 12), icon_line, 2.5f * scale);
					draw->AddLine(point(cx + 13, cy + 4), point(cx + 13, cy + 12), icon_line, 2.5f * scale);
					if (row == InGameRowQuickSave)
					{
						draw->AddLine(point(cx, cy - 14), point(cx, cy + 1), icon_line, 3.0f * scale);
						draw->AddTriangleFilled(point(cx - 7, cy - 2), point(cx + 7, cy - 2), point(cx, cy + 7), icon_line);
					}
					else
					{
						draw->AddLine(point(cx, cy + 7), point(cx, cy - 7), icon_line, 3.0f * scale);
						draw->AddTriangleFilled(point(cx - 7, cy - 6), point(cx + 7, cy - 6), point(cx, cy - 15), icon_line);
					}
				}
				else if (row == InGameRowResolution)
				{
					draw->AddRect(point(cx - 13, cy - 13), point(cx + 13, cy + 13), icon_line, 3 * scale, 2 * scale, 0);
					draw->AddLine(point(cx - 7, cy + 6), point(cx + 7, cy + 6), icon_line, 2 * scale);
				}
				else if (row == InGameRowAspect)
				{
					draw->AddRect(point(cx - 15, cy - 10), point(cx + 15, cy + 10), icon_line, 3 * scale, 2 * scale, 0);
					draw->AddLine(point(cx - 8, cy - 15), point(cx + 8, cy - 15), icon_line, 2 * scale);
				}
				else if (row == InGameRowOverlay)
				{
					draw->AddRect(point(cx - 15, cy - 9), point(cx + 15, cy + 9), icon_line, 3 * scale, 2 * scale, 0);
					draw->AddLine(point(cx - 9, cy), point(cx + 9, cy), icon_line, 2 * scale);
					draw->AddCircle(point(cx, cy), 4 * scale, icon_line, 16, 2 * scale);
				}
				else if (row == InGameRowReset)
				{
					draw->PathArcTo(point(cx, cy), 12.0f * scale, -0.6f, 4.4f, 20);
					draw->PathStroke(icon_line, 3.0f * scale); // ImGui 1.92.8: (col, thickness, flags)
					// Arrow head at the arc's open end (angle -0.6 rad, about 1 o'clock).
					const float ax = cx + 12.0f * 0.825f, ay = cy - 12.0f * 0.565f;
					draw->AddTriangleFilled(point(ax - 6, ay - 4), point(ax + 6, ay - 3), point(ax + 1, ay + 6), icon_line);
				}
				else if (row == InGameRowMainMenu)
				{
					draw->AddLine(point(cx - 12, cy), point(cx + 10, cy), icon_line, 3 * scale);
					draw->AddLine(point(cx - 12, cy), point(cx - 2, cy - 9), icon_line, 3 * scale);
					draw->AddLine(point(cx - 12, cy), point(cx - 2, cy + 9), icon_line, 3 * scale);
				}
				else
				{
					draw->AddLine(point(cx - 10, cy - 12), point(cx + 10, cy + 12), icon_line, 3 * scale);
					draw->AddLine(point(cx + 10, cy - 12), point(cx - 10, cy + 12), icon_line, 3 * scale);
				}
			};
			// Nine rows: 70 px apart, 66 px tall, from y=204 to y=830.
			static_assert(InGameRowCount == 9, "the pause panel's layout fits nine rows");
			for (unsigned row = 0; row < InGameRowCount; row++)
			{
				const float y = 204.0f + row * 70.0f;
				const bool selected = selected_row == row;
				draw->AddRectFilled(point(112, y), point(1808, y + 66),
					selected ? IM_COL32(125, 22, 20, 255) : IM_COL32(52, 12, 11, 255), 10.0f * scale);
				if (selected)
					draw->AddRect(point(112, y), point(1808, y + 66), accent, 10.0f * scale, 2.0f * scale, 0);
				draw_option_icon(row, 168, y + 33, selected);
				draw->AddText(font, 26.0f * scale, point(226, y + 9), white, labels[row]);
				draw->AddText(font, 16.0f * scale, point(226, y + 42), description_colors[row], descriptions[row]);
				const char* tag = row == InGameRowResolution ? "AJUSTAR" :
					row == InGameRowAspect ? "ELEGIR" :
					row == InGameRowOverlay ? "CAMBIAR" :
					row == InGameRowQuickSave ? "GUARDAR" :
					row == InGameRowQuickLoad ? "CARGAR" : nullptr;
				if (tag)
					draw->AddText(font, 20.0f * scale, point(1580, y + 22), selected ? white : muted, tag);
			}
			char hint[128];
			std::snprintf(hint, sizeof(hint), "Izquierda/Derecha: cambiar valor o ranura (1-3)   |   Resolución: de 1x a %ux", max_upscale);
			draw->AddText(font, 17.0f * scale, point(138, 850), muted, hint);
			draw->AddText(font, 17.0f * scale, point(138, 875), muted, "1x recomendado en PS4 normal: 2x o más puede bajar mucho los FPS (3x-4x solo para PS4 Pro).");
			draw->AddText(font, 17.0f * scale, point(138, 900), muted,
				"Arriba/Abajo: elegir   Izquierda/Derecha: cambiar   X: aceptar   L1 en Datos de rendimiento: capturar VU1   Círculo: continuar");
			image("controle_x", 1480, 950, 30, 30);
			draw->AddText(font, 20.0f * scale, point(1524, 955), white, "Aceptar");
			image("controle_bola", 1690, 950, 30, 30);
			draw->AddText(font, 20.0f * scale, point(1734, 955), muted, "Continuar");
			return true;
		}
		if (!s_visible || s_items.empty())
			return false;
		// (AI-assisted) PPsuperIA2 menu: tabs on top (L1/R1), one row of covers with the
		// selected one large in the centre, and its details below. Drawn only with
		// ImDrawList primitives and the cover textures: no file I/O on the GS thread.
		ImDrawList* draw = ImGui::GetBackgroundDrawList();
		ImFont* font = ImGui::GetFont();
		const ImVec2 size = ImGui::GetIO().DisplaySize;
		const float scale = std::min(size.x / 1920.0f, size.y / 1080.0f);
		const ImVec2 origin((size.x - 1920 * scale) * 0.5f, (size.y - 1080 * scale) * 0.5f);
		const auto point = [&](float x, float y) { return ImVec2(origin.x + x * scale, origin.y + y * scale); };
		const auto fill = [&](float x, float y, float w, float h, ImU32 color, float radius = 12.0f) {
			draw->AddRectFilled(point(x, y), point(x + w, y + h), color, radius * scale);
		};
		const auto text_width = [&](float pixels, const char* value) {
			return font->CalcTextSizeA(pixels * scale, FLT_MAX, 0, value).x / scale;
		};
		const auto text = [&](float x, float baseline, float pixels, ImU32 color, const char* value) {
			draw->AddText(font, pixels * scale, point(x, baseline - pixels * 0.82f), color, value);
		};
		const auto centered_text = [&](float center_x, float baseline, float pixels, ImU32 color, const char* value) {
			text(center_x - text_width(pixels, value) * 0.5f, baseline, pixels, color, value);
		};
		const auto image = [&](const char* name, float x, float y, float w, float h) {
			if (ImTextureData* texture = GetCoverTexture(FindUiAsset(name)))
				draw->AddImage(texture->GetTexRef(), point(x, y), point(x + w, y + h));
		};
		const auto fit = [&](std::string value, float pixels, float width) {
			if (font->CalcTextSizeA(pixels * scale, FLT_MAX, 0, value.c_str()).x > width * scale)
			{
				do
				{
					size_t last = value.size() - 1;
					while (last > 0 && (static_cast<unsigned char>(value[last]) & 0xc0) == 0x80)
						--last;
					value.resize(last);
				} while (!value.empty() && font->CalcTextSizeA(pixels * scale, FLT_MAX, 0, (value + "…").c_str()).x > width * scale);
				value += "…";
			}
			return value;
		};
		const auto with_alpha = [](ImU32 color, float alpha) {
			const unsigned a = static_cast<unsigned>(((color >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(alpha, 0.0f, 1.0f));
			return (color & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
		};
		const ImU32 white = IM_COL32(246, 238, 238, 255);
		const ImU32 muted = IM_COL32(201, 165, 168, 255);
		const ImU32 faint = IM_COL32(128, 86, 90, 255);
		const ImU32 accent = IM_COL32(255, 45, 58, 255);
		const ImU32 card_bg = IM_COL32(40, 10, 13, 255);
		const ImU32 art_a[] = {IM_COL32(150, 32, 40, 255), IM_COL32(112, 44, 70, 255),
			IM_COL32(150, 70, 36, 255), IM_COL32(96, 40, 110, 255), IM_COL32(40, 70, 130, 255)};
		const ImU32 art_b[] = {IM_COL32(46, 8, 12, 255), IM_COL32(40, 12, 26, 255),
			IM_COL32(50, 20, 10, 255), IM_COL32(30, 12, 40, 255), IM_COL32(12, 22, 48, 255)};

		// Background: deep red with a glow behind the carousel and a perspective floor.
		draw->AddRectFilled(ImVec2(0, 0), size, IM_COL32(10, 2, 4, 255));
		draw->AddRectFilledMultiColor(point(0, 0), point(1920, 1080), IM_COL32(58, 10, 16, 255),
			IM_COL32(34, 5, 9, 255), IM_COL32(10, 2, 4, 255), IM_COL32(14, 3, 5, 255));
		for (int ring = 16; ring >= 1; --ring)
			draw->AddCircleFilled(point(960, 450), (130.0f + ring * 36.0f) * scale, IM_COL32(255, 28, 44, 3), 72);
		for (int line = 0; line <= 9; ++line)
		{
			const float t = static_cast<float>(line) / 9.0f;
			const float y = 760.0f + 320.0f * t * t;
			draw->AddLine(point(0, y), point(1920, y), IM_COL32(255, 45, 58, static_cast<int>(8 + 26 * t)), 1.0f * scale);
		}
		for (int line = -14; line <= 14; ++line)
			draw->AddLine(point(960 + line * 36.0f, 760), point(960 + line * 250.0f, 1080), IM_COL32(255, 45, 58, 16), 1.0f * scale);

		// Controller glyphs drawn by hand (no PNGs): X, circle, triangle, square, OPTIONS, L1, R1.
		enum Glyph { GlyphCross, GlyphCircle, GlyphTriangle, GlyphSquare, GlyphOptions, GlyphL1, GlyphR1 };
		const auto glyph_width = [&](Glyph glyph) {
			return glyph == GlyphOptions ? 92.0f : glyph == GlyphL1 || glyph == GlyphR1 ? 44.0f : 34.0f;
		};
		const auto draw_glyph = [&](Glyph glyph, float x, float cy, float alpha, bool mono = false) {
			if (glyph == GlyphOptions || glyph == GlyphL1 || glyph == GlyphR1)
			{
				const float w = glyph_width(glyph);
				draw->AddRect(point(x, cy - 15), point(x + w, cy + 15), with_alpha(IM_COL32(255, 255, 255, 150), alpha), 7 * scale, 1.6f * scale, 0);
				const char* label = glyph == GlyphOptions ? "OPTIONS" : glyph == GlyphL1 ? "L1" : "R1";
				centered_text(x + w * 0.5f, cy + 6, glyph == GlyphOptions ? 13.0f : 15.0f, with_alpha(white, alpha), label);
				return;
			}
			const ImU32 colors[] = {IM_COL32(127, 181, 255, 255), IM_COL32(255, 123, 138, 255),
				IM_COL32(94, 226, 181, 255), IM_COL32(233, 160, 255, 255)};
			const ImU32 color = with_alpha(mono ? white : colors[glyph], alpha);
			const float cx = x + 17;
			draw->AddCircle(point(cx, cy), 16 * scale, color, 32, 1.8f * scale);
			if (glyph == GlyphCross)
			{
				draw->AddLine(point(cx - 6, cy - 6), point(cx + 6, cy + 6), color, 2.2f * scale);
				draw->AddLine(point(cx + 6, cy - 6), point(cx - 6, cy + 6), color, 2.2f * scale);
			}
			else if (glyph == GlyphCircle)
				draw->AddCircle(point(cx, cy), 7 * scale, color, 24, 2.2f * scale);
			else if (glyph == GlyphTriangle)
				draw->AddTriangle(point(cx, cy - 8), point(cx + 7.5f, cy + 5.5f), point(cx - 7.5f, cy + 5.5f), color, 2.2f * scale);
			else
				draw->AddRect(point(cx - 6.5f, cy - 6.5f), point(cx + 6.5f, cy + 6.5f), color, 1.5f * scale, 2.2f * scale, 0);
		};
		const auto draw_star = [&](float cx, float cy, float r, ImU32 color) {
			ImVec2 outer[5], inner[5];
			for (int i = 0; i < 5; ++i)
			{
				const float a = -1.5708f + i * 1.25664f;
				const float b = a + 0.62832f;
				outer[i] = point(cx + std::cos(a) * r, cy + std::sin(a) * r);
				inner[i] = point(cx + std::cos(b) * r * 0.45f, cy + std::sin(b) * r * 0.45f);
			}
			draw->AddConvexPolyFilled(inner, 5, color);
			for (int i = 0; i < 5; ++i)
				draw->AddTriangleFilled(outer[i], inner[i], inner[(i + 4) % 5], color);
		};

		const size_t count = s_items.size();
		const size_t selected = std::min(s_selected, count - 1);
		const Item& current = s_items[selected];
		const unsigned active_view = static_cast<unsigned>(s_library_view);
		const bool disc_view = s_library_view == LibraryView::Disc;
		const bool settings_view = s_library_view == LibraryView::Settings;
		const bool cheats_view = s_library_view == LibraryView::Cheats;
		const bool folders_view = s_library_view == LibraryView::Folders;
		const bool tabs_available = !cheats_view && !folders_view;

		// Top bar: logo, tabs (or the sub-page title) and the update notice.
		image("menu_logo", 56, 26, 180, 60);
		if (tabs_available)
		{
			static constexpr const char* tab_labels[] = {"Biblioteca", "Disco", "Recientes", "Favoritos", "Ajustes"};
			constexpr float tab_px = 23.0f, tab_gap = 48.0f;
			float total = tab_gap * 4.0f;
			for (const char* label : tab_labels)
				total += text_width(tab_px, label);
			float x = 960.0f - total * 0.5f;
			draw_glyph(GlyphL1, x - 34 - glyph_width(GlyphL1), 58, 0.9f);
			draw_glyph(GlyphR1, x + total + 34, 58, 0.9f);
			for (unsigned i = 0; i < 5; ++i)
			{
				const float w = text_width(tab_px, tab_labels[i]);
				const bool active = i == active_view;
				if (active && s_sidebar_focused)
				{
					fill(x - 20, 34, w + 40, 48, accent, 24);
					text(x, 66, tab_px, white, tab_labels[i]);
				}
				else
				{
					text(x, 66, tab_px, active ? white : muted, tab_labels[i]);
					if (active)
						fill(x, 80, w, 4, accent, 2);
				}
				x += w + tab_gap;
			}
		}
		else
			centered_text(960, 66, 26, white, cheats_view ? "Trucos" : "Carpeta de juegos");
		if (PS4Release::HasUpdate())
		{
			char update_text[96];
			std::snprintf(update_text, sizeof(update_text), "Actualización disponible: %s", PS4Release::LatestVersion());
			const float w = text_width(17, update_text) + 36;
			fill(1864 - w, 34, w, 46, IM_COL32(91, 10, 14, 235), 23);
			draw->AddRect(point(1864 - w, 34), point(1864, 80), accent, 23 * scale, 1.0f * scale, 0);
			text(1882 - w, 63, 17, white, update_text);
		}

		// Smooth scroll towards the selected card (frame-rate independent).
		static float s_carousel_pos = 0.0f;
		static unsigned s_carousel_view = ~0u;
		static size_t s_carousel_count = 0;
		static Common::Timer::Value s_carousel_time = 0;
		const Common::Timer::Value now_ticks = Common::Timer::GetCurrentValue();
		const float dt = s_carousel_time ? std::clamp(static_cast<float>(Common::Timer::ConvertValueToSeconds(now_ticks - s_carousel_time)), 0.0f, 0.1f) : 0.0f;
		s_carousel_time = now_ticks;
		const float target = static_cast<float>(selected);
		if (s_carousel_view != active_view || s_carousel_count != count)
		{
			s_carousel_pos = target;
			s_carousel_view = active_view;
			s_carousel_count = count;
		}
		s_carousel_pos = std::clamp(s_carousel_pos, target - 4.0f, target + 4.0f);
		s_carousel_pos += (target - s_carousel_pos) * (1.0f - std::exp(-dt * 14.0f));
		if (std::fabs(target - s_carousel_pos) < 0.002f)
			s_carousel_pos = target;

		// Card geometry by distance from the centre: width, centre offset and brightness.
		const auto slot = [](float r, float& center_x, float& width, float& bright) {
			static constexpr float W[] = {380.0f, 280.0f, 230.0f, 200.0f, 180.0f};
			static constexpr float X[] = {0.0f, 364.0f, 653.0f, 902.0f, 1126.0f};
			static constexpr float B[] = {1.0f, 0.62f, 0.45f, 0.30f, 0.0f};
			const float a = std::min(std::fabs(r), 4.0f);
			const int i = std::min(static_cast<int>(a), 3);
			const float f = a - static_cast<float>(i);
			width = W[i] + (W[i + 1] - W[i]) * f;
			bright = B[i] + (B[i + 1] - B[i]) * f;
			const float offset = X[i] + (X[i + 1] - X[i]) * f;
			center_x = 960.0f + (r < 0 ? -offset : offset);
		};
		constexpr float card_aspect = 1.40f, row_center_y = 452.0f;
		const auto draw_card = [&](size_t index, float x, float y, float w, float h, bool focused, float bright) {
			const Item& item = s_items[index];
			const float k = w / 270.0f;
			if (focused)
			{
				for (int glow = 5; glow >= 1; --glow)
				{
					const float spread = glow * 7.0f;
					fill(x - spread, y - spread, w + spread * 2, h + spread * 2, IM_COL32(255, 30, 45, 14), 16 + spread);
				}
			}
			else
				fill(x + 6, y + 14, w, h, IM_COL32(0, 0, 0, 120), 14 * k);
			fill(x, y, w, h, card_bg, 14 * k);
			if (ImTextureData* cover = GetCoverTexture(item.cover))
			{
				const float box_w = w - 4.0f, box_h = h - 4.0f;
				const float fit_scale = std::min(box_w / cover->Width, box_h / cover->Height);
				const float image_w = cover->Width * fit_scale, image_h = cover->Height * fit_scale;
				const float image_x = x + 2.0f + (box_w - image_w) * 0.5f, image_y = y + 2.0f + (box_h - image_h) * 0.5f;
				draw->AddImageRounded(cover->GetTexRef(), point(image_x, image_y), point(image_x + image_w, image_y + image_h),
					ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 11 * k * scale);
			}
			else if (IsSettingPath(item.path) || IsCheatPath(item.path) || item.path == CheatSearchPath || IsFolderCard(item.path))
			{
				// Option cards: name at the top, the current value in a pill.
				const bool green = (IsCheatPath(item.path) && item.detail == "Activado") || item.path == UseFolderPath;
				fill(x + 2, y + 2, w - 4, h - 4, focused ? IM_COL32(70, 14, 20, 255) : IM_COL32(48, 11, 15, 255), 12 * k);
				fill(x + 2, y + 2, w - 4, 8 * k, accent, 4 * k);
				const std::string name = IsSettingPath(item.path) ? LauncherSettings[SettingIndex(item.path)].name : item.name;
				draw->AddText(font, 25 * k * scale, point(x + 20 * k, y + 30 * k), white, name.c_str(), nullptr, (w - 40 * k) * scale);
				const float pill_y = y + h * 0.52f;
				fill(x + 18 * k, pill_y, w - 36 * k, 62 * k, green ? IM_COL32(46, 170, 92, 255) : accent, 31 * k);
				const std::string value = fit(item.detail.empty() ? std::string("Abrir") : item.detail, 22 * k, w - 64 * k);
				centered_text(x + w * 0.5f, pill_y + 40 * k, 22 * k, white, value.c_str());
			}
			else
			{
				// Game without a cover: gradient, diagonal light and a disc, with the name.
				draw->AddRectFilledMultiColor(point(x + 2, y + 2), point(x + w - 2, y + h - 2), art_a[index % 5], art_b[index % 5],
					IM_COL32(20, 4, 6, 255), art_a[index % 5]);
				for (int stripe = 0; stripe < 4; ++stripe)
					draw->AddLine(point(x + 2, y + (90 + stripe * 70) * k), point(x + w - 2, y + (40 + stripe * 70) * k),
						IM_COL32(255, 170, 170, 26), 2.0f * scale);
				const float disc_y = y + h * 0.40f;
				draw->AddCircleFilled(point(x + w * 0.5f, disc_y), 58 * k * scale, IM_COL32(255, 255, 255, 34), 48);
				draw->AddCircle(point(x + w * 0.5f, disc_y), 58 * k * scale, IM_COL32(255, 255, 255, 90), 48, 2.0f * scale);
				draw->AddCircleFilled(point(x + w * 0.5f, disc_y), 12 * k * scale, IM_COL32(20, 4, 6, 220), 24);
				const char* name = item.path == BiosEntryPath ? "Menú de PS2" : item.name.c_str();
				draw->AddText(font, 21 * k * scale, point(x + 18 * k, y + h - 92 * k), white, name, nullptr, (w - 36 * k) * scale);
			}
			if (item.favorite)
			{
				draw->AddCircleFilled(point(x + w - 26 * k, y + 26 * k), 19 * k * scale, IM_COL32(16, 3, 5, 220), 32);
				draw_star(x + w - 26 * k, y + 26 * k, 12 * k, IM_COL32(255, 196, 64, 255));
			}
			if (focused)
				draw->AddRect(point(x - 4, y - 4), point(x + w + 4, y + h + 4), accent, 16 * k * scale, 3.5f * scale, 0);
			if (bright < 1.0f)
				fill(x - 1, y - 1, w + 2, h + 2, IM_COL32(12, 2, 4, static_cast<int>((1.0f - bright) * 225.0f)), 14 * k);
		};

		// Carousel: far cards first, the selected one last.
		{
			size_t order[9];
			size_t visible = 0;
			const long first = std::max(0L, static_cast<long>(std::floor(s_carousel_pos)) - 4);
			const long last = std::min(static_cast<long>(count) - 1, static_cast<long>(std::ceil(s_carousel_pos)) + 4);
			for (long i = first; i <= last && visible < 9; ++i)
				order[visible++] = static_cast<size_t>(i);
			std::sort(order, order + visible, [&](size_t a, size_t b) {
				return std::fabs(static_cast<float>(a) - s_carousel_pos) > std::fabs(static_cast<float>(b) - s_carousel_pos);
			});
			for (size_t n = 0; n < visible; ++n)
			{
				const size_t index = order[n];
				float center_x, w, bright;
				slot(static_cast<float>(index) - s_carousel_pos, center_x, w, bright);
				if (bright <= 0.01f)
					continue;
				const float h = w * card_aspect;
				draw_card(index, center_x - w * 0.5f, row_center_y - h * 0.5f, w, h, index == selected, bright);
			}
		}
		// Position track.
		if (count > 1)
		{
			constexpr float track_w = 360.0f, track_x = 960.0f - track_w * 0.5f, track_y = 750.0f;
			fill(track_x, track_y, track_w, 4, IM_COL32(255, 255, 255, 38), 2);
			const float thumb_w = std::clamp(track_w / static_cast<float>(count), 22.0f, track_w);
			const float thumb_x = track_x + (track_w - thumb_w) * static_cast<float>(selected) / static_cast<float>(count - 1);
			fill(thumb_x, track_y - 1, thumb_w, 6, accent, 3);
			char position[32];
			std::snprintf(position, sizeof(position), "%zu / %zu", selected + 1, count);
			text(track_x + track_w + 18, track_y + 9, 16, faint, position);
		}

		// Details of the selected card.
		const bool is_option = IsSettingPath(current.path) || IsCheatPath(current.path) || current.path == CheatSearchPath ||
		                       IsFolderCard(current.path);
		const bool is_game = !current.path.empty() && !is_option && current.path != BiosEntryPath;
		const bool disc_detected = disc_view && current.path == PS4Disc::DevicePath;
		std::string title = IsSettingPath(current.path) ? LauncherSettings[SettingIndex(current.path)].name : current.name;
		if (disc_view && !disc_detected)
			title = "DVD de PS2";
		else if (current.path == BiosEntryPath)
			title = "Menú del sistema PS2";
		centered_text(960, 822, 44, white, fit(title, 44, 1500).c_str());
		std::vector<std::pair<std::string, bool>> chips;
		if (is_game && !disc_view)
		{
			std::string format = current.path.substr(current.path.find_last_of('.') == std::string::npos ? current.path.size() : current.path.find_last_of('.') + 1);
			for (char& c : format)
				c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
			if (!format.empty() && format.size() <= 4)
				chips.emplace_back(format, false);
			if (!current.serial.empty())
				chips.emplace_back(current.serial, false);
			if (current.platform == GamePlatform::PS1)
				chips.emplace_back("PlayStation", false);
			else
				chips.emplace_back(s_main_emu && format == "ISO" ? "Emulador: PPsuperIA2" : "Emulador: PCSX2", true);
			if (current.favorite)
				chips.emplace_back("Favorito", false);
		}
		else if (current.path == BiosEntryPath)
			chips.emplace_back("Sin disco", false);
		else if (is_option && !current.detail.empty())
			chips.emplace_back(current.detail, true);
		else if (disc_detected)
			chips.emplace_back("DVD", true);
		if (!chips.empty())
		{
			constexpr float chip_px = 18.0f, chip_pad = 16.0f, chip_gap = 12.0f;
			float total = chip_gap * static_cast<float>(chips.size() - 1);
			for (auto& chip : chips)
			{
				chip.first = fit(chip.first, chip_px, 700);
				total += text_width(chip_px, chip.first.c_str()) + chip_pad * 2;
			}
			float x = 960.0f - total * 0.5f;
			for (const auto& chip : chips)
			{
				const float w = text_width(chip_px, chip.first.c_str()) + chip_pad * 2;
				fill(x, 842, w, 36, chip.second ? IM_COL32(255, 45, 58, 40) : IM_COL32(255, 255, 255, 20), 18);
				draw->AddRect(point(x, 842), point(x + w, 878), chip.second ? IM_COL32(255, 45, 58, 150) : IM_COL32(255, 255, 255, 40),
					18 * scale, 1.0f * scale, 0);
				text(x + chip_pad, 867, chip_px, chip.second ? IM_COL32(255, 186, 190, 255) : IM_COL32(234, 214, 215, 255), chip.first.c_str());
				x += w + chip_gap;
			}
		}
		const char* help = nullptr;
		if (IsSettingPath(current.path))
			help = LauncherSettings[SettingIndex(current.path)].help;
		else if (is_option && !current.help.empty())
			help = current.help.c_str();
		else if (disc_view)
			help = disc_detected ? "Disco detectado. Pulsa X para empezar." : "Mete un DVD y pulsa Triángulo para comprobarlo.";
		if (help)
		{
			// Up to two lines, centred as a block.
			const float wrap = 1240.0f;
			const ImVec2 block = font->CalcTextSizeA(21.0f * scale, FLT_MAX, wrap * scale, help);
			const float block_w = std::min(wrap, block.x / scale);
			draw->PushClipRect(point(0, 892), point(1920, 892 + 2 * 21.0f * 1.25f + 6), true);
			draw->AddText(font, 21.0f * scale, point(960.0f - block_w * 0.5f, 896), muted, help, nullptr, wrap * scale);
			draw->PopClipRect();
		}
		else if (is_game || current.path == BiosEntryPath)
		{
			// Main action as a red pill under the details (in Ajustes a game card opens its settings).
			const char* label = settings_view ? "Ajustar juego" : "Jugar";
			const float w = text_width(22, label) + glyph_width(GlyphCross) + 70;
			fill(960 - w * 0.5f, 900, w, 54, accent, 27);
			draw_glyph(GlyphCross, 960 - w * 0.5f + 24, 927, 1.0f, true);
			text(960 - w * 0.5f + 24 + glyph_width(GlyphCross) + 14, 935, 22, white, label);
		}

		// Footer: status on the left, button hints on the right.
		if (!s_status.empty())
			text(60, 1046, 18, accent, fit(s_status, 18, 860).c_str());
		const bool editing_game = settings_view && IsSettingPath(current.path) && !IsGlobalSetting(SettingIndex(current.path));
		std::vector<std::tuple<Glyph, const char*, bool>> hints;
		if (folders_view)
		{
			hints.emplace_back(GlyphCross, current.path == UseFolderPath ? "Usar carpeta" : "Abrir", true);
			hints.emplace_back(GlyphTriangle, "Actualizar", true);
			hints.emplace_back(GlyphCircle, "Atrás", true);
		}
		else if (cheats_view)
		{
			hints.emplace_back(GlyphCross, "Cambiar", true);
			hints.emplace_back(GlyphTriangle, "Buscar en internet", true);
			hints.emplace_back(GlyphCircle, "Volver", true);
		}
		else if (settings_view)
		{
			hints.emplace_back(GlyphCross, current.path == GamesFolderPath ? "Elegir carpeta" : IsSettingPath(current.path) ? "Cambiar" : "Ajustar juego", true);
			hints.emplace_back(GlyphTriangle, "Recargar biblioteca", true);
			hints.emplace_back(GlyphCircle, editing_game ? "Volver" : "Salir", true);
		}
		else if (disc_view)
		{
			hints.emplace_back(GlyphCross, "Jugar", disc_detected);
			hints.emplace_back(GlyphTriangle, "Comprobar disco", true);
			hints.emplace_back(GlyphCircle, "Salir", true);
		}
		else
		{
			hints.emplace_back(GlyphSquare, current.favorite ? "Quitar favorito" : "Añadir favorito", is_game);
			hints.emplace_back(GlyphTriangle, "Recargar biblioteca", true);
			hints.emplace_back(GlyphCircle, "Salir", true);
			hints.emplace_back(GlyphOptions, "Trucos", current.platform == GamePlatform::PS2 && current.crc != 0);
		}
		{
			float x = 1864.0f;
			for (auto it = hints.rbegin(); it != hints.rend(); ++it)
			{
				const auto& [glyph, label, enabled] = *it;
				x -= text_width(18, label);
				text(x, 1046, 18, enabled ? IM_COL32(234, 214, 215, 255) : faint, label);
				x -= glyph_width(glyph) + 10;
				draw_glyph(glyph, x, 1040, enabled ? 1.0f : 0.4f);
				x -= 34;
			}
		}
		if (s_exit_dialog_visible)
		{
			draw->AddRectFilled(ImVec2(0, 0), size, IM_COL32(0, 0, 0, 165));
			fill(398, 282, 1124, 516, IM_COL32(0, 0, 0, 120), 20);
			fill(438, 322, 1044, 436, IM_COL32(31, 4, 5, 252), 12);
			draw->AddRect(point(438, 322), point(1482, 758), IM_COL32(161, 39, 35, 225), 12 * scale,
				1.5f * scale, 0);
			image("menu_logo", 790, 338, 340, 113);
			centered_text(960, 480, 32, white, "¿Cerrar PPsuperIA2?");
			centered_text(960, 520, 18, muted, "¿Seguro que quieres salir de la aplicación?");
			const auto dialog_button = [&](float x, const char* label, bool active) {
				fill(x, 580, 260, 72, active ? IM_COL32(153, 18, 18, 255) : IM_COL32(54, 12, 11, 255), 10);
				draw->AddRect(point(x, 580), point(x + 260, 652),
					active ? IM_COL32(255, 59, 48, 255) : IM_COL32(113, 40, 37, 190), 10 * scale,
					active ? 2.0f * scale : 1.0f * scale, 0);
				centered_text(x + 130, 626, 20, active ? white : muted, label);
			};
			dialog_button(670, "Salir de PPsuperIA2", s_exit_confirm);
			dialog_button(990, "Cancelar", !s_exit_confirm);
			draw_glyph(GlyphCross, 780, 708, 1.0f);
			text(824, 715, 16, white, "Aceptar");
			draw_glyph(GlyphCircle, 995, 708, 1.0f);
			text(1039, 715, 16, muted, "Volver");
		}
		return true;
	}

	void SetInGameMenu(bool visible, unsigned selected, unsigned upscale, unsigned max_upscale, unsigned aspect,
		bool show_performance_overlay, unsigned quick_slot, bool reset_armed)
	{
		const unsigned state = PackInGameMenuState({visible, selected, upscale, max_upscale, aspect,
			show_performance_overlay, quick_slot, reset_armed});
		s_in_game_state.store(state, std::memory_order_release);
		// Paused emulation produces no VSync. Queue the redraw on the GS thread
		// so every value change is visible immediately in the panel.
		MTGS::RunOnGSThread([]() {
			GSPresentCurrentFrame();
		});
		MTGS::WaitGS(false);
	}

	void SetInGameTitle(std::string title)
	{
		MTGS::RunOnGSThread([title = std::move(title)]() { s_in_game_title = title; });
		MTGS::WaitGS(false);
	}

	void SetInGameQuickStateText(std::string save_text, unsigned save_tone, std::string load_text, unsigned load_tone)
	{
		MTGS::RunOnGSThread([save_text = std::move(save_text), save_tone, load_text = std::move(load_text), load_tone]() {
			s_quick_save_text = save_text;
			s_quick_save_tone = save_tone;
			s_quick_load_text = load_text;
			s_quick_load_tone = load_tone;
		});
		MTGS::WaitGS(false);
	}

	void ShowLoading(unsigned progress, const char* status)
	{
		const std::string text = status ? status : "";
		MTGS::RunOnGSThread([progress, text]() {
			s_visible = false;
			s_loading_visible = true;
			s_loading_carousel = false;
			s_loading_progress = std::min(progress, 100u);
			s_loading_status = text;
			GSPresentCurrentFrame();
		});
		MTGS::WaitGS(false);
	}

	void HideLoading()
	{
		MTGS::RunOnGSThread([]() {
			s_loading_visible = false;
			s_loading_carousel = false;
			s_loading_progress = 0;
			s_loading_status.clear();
		});
		MTGS::WaitGS(false);
	}
} // namespace PS4GameMenu
