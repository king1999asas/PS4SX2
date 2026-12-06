// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Boot the full PCSX2 VM on PS4, bypassing the incremental probe methodology.
#include "Config.h"
#include "PhysicalDisc.h"
#include "VMManager.h"
#include "Host.h"
#include "MTGS.h"
#include "GS/GS.h"
#include "GS/Renderers/Vulkan/GSDeviceVK.h"
#include "GS/Renderers/Vulkan/VKShaderCache.h"
#include "common/Console.h"
#include "common/Threading.h"
#include "common/HostSys.h"
#include "common/Error.h"
#include "common/FileSystem.h"
#include "Memory.h"
#include "common/MemorySettingsInterface.h"
#include "common/Timer.h"
#include "ps2/BiosTools.h"
#include "R5900.h"
#include "R3000A.h"
#include "IPU/IPU.h"
#include "IPU/IPU_MultiISA.h"
#include "SIO/Pad/Pad.h"
#include "SIO/Pad/PadBase.h"
#include "SIO/Pad/PadDualshock2.h"
#include <sys/stat.h>
#include "CDVD/CDVD.h"
#include "ps4/core/VulkanVideoOut.h"
#include "ps4/core/ThreadCPUMetricsPS4.h"
#include "ps4/core/ThreadAffinityPS4.h"
#include "ps4/core/VKWorkerPS4.h"
#include "ps4/core/CPUSamplerPS4.h"
#include "ps4/core/GSFrameSkipPS4.h"
#include "ps4/core/AudioStreamPS4.h"
#include "ps4/core/ProbeLoggerPS4.h"
#include "ps4/core/TelemetryPS4.h"
#include "ps4/core/IPUProfilePS4.h"
#include "ps4/core/EEEventProfilePS4.h"
#include "ps4/core/EEHotspotsPS4.h"
#include "ps4/core/GSProfilePS4.h"
#include "HostPollGate.h"
#include "GameMenu.h"
#include "MainEmuLauncher.h"
#include "InGameMenuState.h"
#include "SIO/Sio.h"
#include "SessionLogs.h"
#include "ps4/core/WorkerProfilePS4.h"

#include <orbis/Pad.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>
#include <string>
#include <string_view>
#include <cstdio>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <dirent.h>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <pthread.h>

#ifndef PCSX2_VM_BUILD_ID
#define PCSX2_VM_BUILD_ID "local"
#endif

static int s_log = -1;
// pcsx2/CDVD/CDVDcommon.cpp: called with each 2048-byte sector the game reads.
extern void (*g_ps4_disc_read_hook)(u8* buffer, u32 lsn);

#if defined(PCSX2_PS4_VM_BOOT_JIT)
extern std::atomic<u32> g_orbis_rec_compiles, g_orbis_rec_discards, g_orbis_rec_page_resets, g_orbis_rec_full_resets;
extern bool g_ps4_vtlb_register_cache;
extern bool g_ps4_vtlb_bulk_register_cache;
extern bool g_ps4_skip_smc_checks;
extern bool g_ps4_smc_page_protect; // iR5900.cpp: "JIT rápido: Seguro"
extern std::atomic<u32> g_ps4_protected_pages, g_ps4_protect_failures, g_orbis_rec_faults; // vtlb.cpp
extern bool g_ps4_bytecopy_fusion;
extern bool g_ps4_bytefill_fusion;
extern u64 g_ps4_bytefill_blocks, g_ps4_bytefill_runs, g_ps4_bytefill_bytes, g_ps4_bytefill_declined;
extern std::atomic<int> g_orbis_waitloop_ext;
extern u64 g_ps4_vtlb_cached_quad_reads, g_ps4_vtlb_cached_writes;
extern u64 g_ps4_multiblock_wait_blocks, g_ps4_multiblock_wait_runs, g_ps4_multiblock_wait_iterations;
extern u64 g_ps4_bytecopy_blocks, g_ps4_bytecopy_runs, g_ps4_bytecopy_bytes;
extern u64 g_ps4_bytecopy_short, g_ps4_bytecopy_deadline, g_ps4_bytecopy_mapping, g_ps4_bytecopy_state, g_ps4_bytecopy_scratch;
extern u32 g_ps4_bytecopy_last_source, g_ps4_bytecopy_last_destination;
#endif

void ProbeLog(const char* format, ...)
{
	char text[4096];
	va_list args;
	va_start(args, format);
	const int length = std::vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	if (length <= 0)
		return;
	const auto bytes = std::min(static_cast<std::size_t>(length), sizeof(text) - 1);
	PS4ProbeLogger::Write(text, bytes);
}

static int MigrateLegacyLogs()
{
	static constexpr const char* names[] = {
		"PCSX2-vm-boot.log", "PCSX2-vm-stdout.log", "PCSX2-vm-stderr.log",
		"emulog.txt", "xmb-trace.log", "crash.log", "session-metrics.csv"};
	int migrated = 0;
	mkdir("/data/PPsuperIA2/logs", 0777);
	for (const char* name : names)
	{
		char old_path[128];
		char new_path[128];
		snprintf(old_path, sizeof(old_path), "/data/PPsuperIA2/%s", name);
		snprintf(new_path, sizeof(new_path), "/data/PPsuperIA2/logs/%s", name);
		if (access(old_path, F_OK) != 0)
			continue;
		if (access(new_path, F_OK) == 0)
			snprintf(new_path, sizeof(new_path), "/data/PPsuperIA2/logs/legacy-%s", name);
		if (rename(old_path, new_path) == 0)
		{
			migrated++;
			if (s_log >= 0)
				ProbeLog("Log migration: %s -> %s\n", old_path, new_path);
		}
	}
	return migrated;
}

static void ConsoleMessage(LOGLEVEL level, ConsoleColors, std::string_view message)
{
	// (AI-assisted) Preserve errors and lifecycle logs; omit successful shader plumbing.
	if (level > LOGLEVEL_WARNING &&
		(message.starts_with("PS4 shaderc:") || message.starts_with("PS4 shader cache:") ||
			message.starts_with("PS4 Vulkan shader module:")))
		return;
	ProbeLog("%.*s\n", static_cast<int>(message.size()), message.data());
}

// (AI-assisted) All control callbacks execute on the CPU thread, including interpreter polling.
extern void VMHostSetCPUThread();
extern void VMHostDrainCPUQueue();
extern u64 VMHostGetCPUQueueLockCount();
static int s_pad = -1;
static std::string s_selected_game;
static bool s_use_vulkan_selector = false;
static u32 s_previous_pad_buttons = 0;
static u32 s_previous_pad_stick_directions = 0;
static u32 s_previous_host_buttons = 0;
// (AI-assisted) The last controller state read, kept for a moment when a read fails, and the failures (heartbeat).
static OrbisPadData s_last_good_pad{};
static double s_last_good_pad_time = -1.0;
static unsigned s_pad_read_failures = 0, s_pad_read_retries = 0;
static unsigned s_previous_trigger_bits = 0;
// (AI-assisted) "Agrupar dibujos" (per game): upstream's draw buffering hack (Pcsx2Config.cpp MaskUserHacks).
bool g_ps4_draw_buffering = false;
extern std::atomic<bool> g_ps4_dyn_blend; // GSDeviceVK.cpp: "Mezcla dinámica"
static u32 s_blocked_pad_buttons = 0;
static bool s_menu_chord_latched = false;
static bool s_game_menu_open = false;
static unsigned s_game_menu_selection = 0;
static unsigned s_game_upscale = 1;
static unsigned s_max_game_upscale = 1;
static unsigned s_game_aspect = 1;
static bool s_game_show_performance_overlay = true;
static u32 s_game_menu_direction = 0;
static double s_game_menu_next_repeat = 0.0;
static unsigned s_quick_slot = 1; // quick save/load slot chosen in the pause panel (1..3)
static bool s_reset_armed = false; // "Reiniciar juego" pressed once; the next X resets
static bool s_reset_request = false; // run by the paused loop (RunQuickStateRequest)
static std::atomic<bool> s_return_to_main_menu{false};
static Common::Timer s_run_timer;
static double s_last_log = -5.0;
static double s_last_input = -1.0;
static double s_last_pause_log = -5.0;

// Keep all game sessions under /mnt/usbN/logs/sessions/<session-id>/, with a
// summary and the full independent logs. The active folder is refreshed every
// 30 s and on exit; completed folders are never removed. Archived on-device
// sessions are synchronized to the USB when it next becomes writable.
static bool s_game_session = false;
static double s_last_usb_copy = 0.0;
static std::atomic<bool> s_detailed_session_metrics{false};

bool PS4SessionStatsDetailedSamplingRequested()
{
	return s_detailed_session_metrics.load(std::memory_order_relaxed);
}

#if defined(PCSX2_PS4_VM_BOOT_JIT)
extern std::atomic<int> g_orbis_vu1_dump_request; // MTVU.cpp
#endif
// (AI-assisted) "Atajos del kernel" (pcsx2/OrbisEEHle.h, ps4/core/OrbisCompatPS4.cpp).
extern bool g_ps4_yield_ff;
extern u64 g_ps4_yield_calls, g_ps4_yield_kept, g_ps4_yield_switched, g_ps4_yield_spins, g_ps4_yield_ffs,
	g_ps4_yield_ff_cycles, g_ps4_status_skips;
extern std::atomic<int> g_orbis_hle_tid, g_orbis_eret_fast;
extern u64 g_orbis_tid_hits, g_orbis_eret_skips;

namespace SessionSummary
{
	constexpr const char* HistoryPath = "/data/PPsuperIA2/session-history.txt";
	constexpr const char* CurrentPath = "/data/PPsuperIA2/session-current.txt";
	constexpr const char* Separator = "------------------------------------------------------------\n";

	struct Sample
	{
		float t, ps2_hz, speed, fps, frame_ms, frame_max_ms;
		float ee, ee_ms, gs, gs_ms, vu1, vu1_ms, gpu, gpu_ms;
	};
	static std::mutex s_mutex;
	static std::vector<Sample> s_samples;
	static std::vector<float> s_marks;
	static Common::Timer::Value s_start = 0;
	static std::string s_title, s_serial, s_date, s_stamp;
	static std::string s_settings = "Ajustes: no registrados\n";
	static bool s_active = false;
	static int s_vu1_dumps = 0; // VU1 code captures requested this session (full diagnostics)
	static float s_vu1_dump_at = 0.0f;
	static size_t s_metrics_flushed = 0;
	static bool s_metrics_header_written = false;
	static constexpr const char* MetricsPath = "/data/PPsuperIA2/logs/session-metrics.csv";

	static float Elapsed() // caller holds s_mutex
	{
		return s_start ? static_cast<float>(Common::Timer::ConvertValueToSeconds(Common::Timer::GetCurrentValue() - s_start)) : 0.0f;
	}

	static std::string ReadFile(const char* path)
	{
		std::string text;
		const int fd = open(path, O_RDONLY);
		if (fd < 0)
			return text;
		char buffer[4096];
		ssize_t n;
		while ((n = read(fd, buffer, sizeof(buffer))) > 0)
			text.append(buffer, static_cast<size_t>(n));
		close(fd);
		return text;
	}

	static void WriteFile(const char* path, const std::string& text)
	{
		char temporary[256];
		std::snprintf(temporary, sizeof(temporary), "%s.tmp", path);
		const int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (fd < 0)
			return;
		size_t written = 0;
		while (written < text.size())
		{
			const ssize_t count = write(fd, text.data() + written, text.size() - written);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
				break;
			written += static_cast<size_t>(count);
		}
		const bool complete = written == text.size();
		const bool synced = fsync(fd) == 0;
		close(fd);
		if (complete && synced)
			(void)rename(temporary, path);
		else
			unlink(temporary);
	}

	// Keep every completed summary. Raw session archives are stored beside logs.
	static bool WriteAll(int fd, const char* data, size_t size);

	static void AppendHistory(const std::string& entry)
	{
		if (entry.empty())
			return;
		const int fd = open(HistoryPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
		if (fd < 0)
			return;
		const std::string text = entry + Separator;
		size_t written = 0;
		while (written < text.size())
		{
			const ssize_t count = write(fd, text.data() + written, text.size() - written);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
				break;
			written += static_cast<size_t>(count);
		}
		fsync(fd);
		close(fd);
		// (AI-assisted) Keep the history to its latest ~128 KB (about 150 sessions) once it passes 256 KB.
		struct stat st{};
		if (stat(HistoryPath, &st) == 0 && st.st_size > (256 << 10))
		{
			const int in = open(HistoryPath, O_RDONLY);
			if (in < 0)
				return;
			std::string tail(128 << 10, '\0');
			const off_t from = st.st_size - static_cast<off_t>(tail.size());
			const ssize_t got = pread(in, tail.data(), tail.size(), from);
			close(in);
			if (got <= 0)
				return;
			tail.resize(static_cast<size_t>(got));
			const size_t cut = tail.find(Separator);
			if (cut == std::string::npos)
				return;
			tail.erase(0, cut + std::strlen(Separator));
			const std::string temporary = std::string(HistoryPath) + ".tmp";
			const int out = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
			if (out < 0)
				return;
			const bool ok = WriteAll(out, tail.data(), tail.size()) && fsync(out) == 0;
			close(out);
			if (!ok || rename(temporary.c_str(), HistoryPath) != 0)
				unlink(temporary.c_str());
		}
	}

	static bool WriteAll(int fd, const char* data, size_t size)
	{
		size_t written = 0;
		while (written < size)
		{
			const ssize_t count = write(fd, data + written, size - written);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
				return false;
			written += static_cast<size_t>(count);
		}
		return true;
	}

	static std::string CsvField(const std::string& value)
	{
		std::string result = "\"";
		for (const char c : value)
		{
			if (c == '"')
				result += "\"\"";
			else if (c != '\r' && c != '\n')
				result += c;
		}
		result += '"';
		return result;
	}

	// Persist new samples on the archive worker, not on the GS thread that supplies them.
	// A failed write leaves the sample cursor unchanged so the next flush retries it.
	static bool FlushMetrics()
	{
		std::string batch;
		size_t next_sample = 0;
		bool add_session_header = false;
		std::string started, title, serial;
		{
			std::lock_guard lock(s_mutex);
			next_sample = s_samples.size();
			if (s_metrics_header_written && next_sample == s_metrics_flushed)
				return true;
			add_session_header = !s_metrics_header_written;
			started = s_stamp;
			title = s_title;
			serial = s_serial;
			if (add_session_header)
				batch += "# SESSION started=" + started + " title=" + CsvField(title) + " serial=" + CsvField(serial) + "\n";
			for (size_t i = s_metrics_flushed; i < next_sample; ++i)
			{
				const Sample& sample = s_samples[i];
				char row[512];
				const int length = std::snprintf(row, sizeof(row),
					"%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n",
					sample.t, sample.ps2_hz, sample.speed, sample.fps, sample.frame_ms, sample.frame_max_ms,
					sample.ee, sample.ee_ms, sample.gs, sample.gs_ms, sample.vu1, sample.vu1_ms, sample.gpu, sample.gpu_ms);
				if (length <= 0 || static_cast<size_t>(length) >= sizeof(row))
					return false;
				batch.append(row, static_cast<size_t>(length));
			}
		}

		const int fd = open(MetricsPath, O_WRONLY | O_CREAT | O_APPEND, 0666);
		if (fd < 0)
			return false;
		struct stat st{};
		bool ok = fstat(fd, &st) == 0;
		if (ok && st.st_size == 0)
			batch.insert(0, "elapsed_s,ps2_hz,speed_pct,game_fps,frame_ms,frame_max_ms,ee_pct,ee_ms,gs_pct,gs_ms,vu1_pct,vu1_ms,gpu_pct,gpu_ms\n");
		ok = ok && WriteAll(fd, batch.data(), batch.size()) && fsync(fd) == 0;
		close(fd);
		if (!ok)
			return false;
		{
			std::lock_guard lock(s_mutex);
			s_metrics_flushed = std::max(s_metrics_flushed, next_sample);
			s_metrics_header_written = s_metrics_header_written || add_session_header;
		}
		return true;
	}

	// A session that ended without going through the menu (PS button, crash) left
	// its last snapshot behind; keep it in the history.
	static std::string KeepLeftover()
	{
		const std::string leftover = ReadFile(CurrentPath);
		if (!leftover.empty())
			AppendHistory(leftover);
		unlink(CurrentPath);
		unlink("/data/PPsuperIA2/session-current.txt.tmp");
		return leftover;
	}

	static void Begin()
	{
		std::string started;
		{
			std::lock_guard lock(s_mutex);
			s_samples.clear();
			s_marks.clear();
			s_vu1_dumps = 0;
			s_vu1_dump_at = 0.0f;
			s_start = Common::Timer::GetCurrentValue();
			const time_t now = time(nullptr);
			struct tm local{};
			char date[32] = "";
			char stamp[32] = "";
			if (localtime_r(&now, &local))
			{
				strftime(date, sizeof(date), "%d/%m/%Y %H:%M", &local);
				strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
			}
			s_date = date;
			s_stamp = stamp;
			s_title.clear();
			s_serial.clear();
			s_active = true;
			s_metrics_flushed = 0;
			s_metrics_header_written = false;
			started = s_stamp;
		}
		PS4SessionLogs::UpdateGameMetadata(started.c_str(), nullptr, nullptr);
	}

	static void RefreshGame()
	{
		std::string title = VMManager::GetTitle(true);
		std::string serial = VMManager::GetDiscSerial();
		std::string metadata_title, metadata_serial, metadata_started;
		{
			std::lock_guard lock(s_mutex);
			if (!title.empty())
				s_title = std::move(title);
			if (!serial.empty())
				s_serial = std::move(serial);
			metadata_title = s_title;
			metadata_serial = s_serial;
			metadata_started = s_stamp;
		}
		PS4SessionLogs::UpdateGameMetadata(metadata_started.c_str(), metadata_serial.c_str(), metadata_title.c_str());
	}

	static std::string DirectoryName()
	{
		return PS4SessionLogs::CurrentDirectoryName();
	}

	static void Mark()
	{
		std::lock_guard lock(s_mutex);
		if (s_active)
			s_marks.push_back(Elapsed());
	}

	static void Add(double ps2_hz, double speed, double fps, double frame_ms, double frame_max_ms,
		             double ee, double ee_ms, double gs, double gs_ms, double vu1, double vu1_ms,
		             double gpu, double gpu_ms)
	{
		std::lock_guard lock(s_mutex);
		if (!s_active)
			return;
		s_samples.push_back({Elapsed(), static_cast<float>(ps2_hz), static_cast<float>(speed), static_cast<float>(fps),
			static_cast<float>(frame_ms), static_cast<float>(frame_max_ms), static_cast<float>(ee), static_cast<float>(ee_ms),
			static_cast<float>(gs), static_cast<float>(gs_ms), static_cast<float>(vu1), static_cast<float>(vu1_ms),
			static_cast<float>(gpu), static_cast<float>(gpu_ms)});
#if defined(PCSX2_PS4_VM_BOOT_JIT)
		// (AI-assisted) With full diagnostics, capture the VU1 recompiler's code (vu1dump-N.bin, archived
		// with the session) once VU1 has held the game back for 5 seconds in a row, and once more at
		// least 3 minutes later: the x86 code of the hot programs, to see what each VU1 instruction
		// costs. The MTVU thread takes it between two programs (~20 MB in a city, a one-off hitch).
		if (PS4EEHotspots::VU1ProgramProfileEnabled() && s_vu1_dumps < 2 && s_samples.size() >= 5)
		{
			bool held = true;
			for (size_t i = s_samples.size() - 5; i < s_samples.size() && held; i++)
			{
				const Sample& v = s_samples[i];
				held = v.speed < 92.0f && v.vu1 >= 85.0f && v.vu1 >= v.ee && v.vu1 >= v.gs;
			}
			const float now = s_samples.back().t;
			if (held && (s_vu1_dumps == 0 || now - s_vu1_dump_at >= 180.0f))
			{
				g_orbis_vu1_dump_request.store(1, std::memory_order_release);
				s_vu1_dumps++;
				s_vu1_dump_at = now;
				ProbeLog("VU1 dump requested automatically: VU1 held the game back for 5 s (capture %d of 2, at %.0f s)\n",
					s_vu1_dumps, static_cast<double>(now));
			}
		}
#endif
	}

	static void SetSettings(int ee_rate, int ee_skip, bool fast_cdvd, bool fast_boot, bool audio, int download_mode,
		bool min_blend, bool fast_math, const std::vector<std::string>& patches, const std::vector<std::string>& cheats)
	{
		const auto marker = [](const char* name) {
			return access((std::string("/data/PPsuperIA2/") + name).c_str(), F_OK) == 0;
		};
		const unsigned fast_jit = marker("vm-skip-smc") ? 2u : marker("vm-smc-pages") ? 1u : 0u; // no / seguro / máximo
		const unsigned readback = download_mode == static_cast<int>(GSHardwareDownloadMode::Disabled) ? 2u :
		                          download_mode == static_cast<int>(GSHardwareDownloadMode::Unsynchronized) ? 1u : 0u;
		const char* ee = ee_rate == 0 ? "100%" : ee_rate == -1 ? "75%" : ee_rate == -2 ? "60%" : ee_rate == -3 ? "50%" : "?";
		static constexpr const char* readback_names[3] = {"precisas", "sin sincronizar", "desactivadas"};
		const auto join = [](const std::vector<std::string>& list) {
			std::string text;
			for (const std::string& item : list)
				text += (text.empty() ? "" : ", ") + item;
			return text.empty() ? std::string("ninguno") : text;
		};
		char line[512];
		std::snprintf(line, sizeof(line),
			"Ajustes: perfil %s · CPU EE %s · saltar ciclos %s · carga rápida %s · JIT rápido %s · lecturas GPU %s · "
			"mezcla %s · matemáticas %s · sonido %s · intro BIOS %s · atajos del kernel %s · saltar fotogramas %s · "
			"agrupar dibujos %s · mezcla dinámica %s · dibujo en paralelo %s\n",
			PS4GameMenu::ActivePerformanceProfileName(), ee, ee_skip == 0 ? "no" : ee_skip == 1 ? "nivel 1" : ee_skip == 2 ? "nivel 2" : "nivel 3",
			fast_cdvd ? "sí" : "no", fast_jit == 2 ? "máximo" : fast_jit == 1 ? "seguro" : "no", readback_names[readback], min_blend ? "mínima" : "básica",
			fast_math ? "rápida" : "normal", audio ? "sí" : "no", fast_boot ? "saltar" : "mostrar",
			marker("vm-no-kernel-hle") ? "no" : "sí",
			marker("vm-gs-frameskip-max") ? "auto máximo" : marker("vm-gs-frameskip-half") ? "1 de cada 2" :
			marker("vm-gs-frameskip-auto") ? "auto" : "no",
			marker("vm-gs-draw-buffering") ? "sí" : "no", marker("vm-dyn-blend") ? "sí" : "no",
			marker("vm-vk-worker") ? "sí" : "no");
		std::string text = line;
		text += "Parches: " + join(patches) + " · Trucos: " + join(cheats) + "\n";
		const bool diagnostics = marker("vm-ee-hotspots") || marker("vm-profile-perf") ||
			marker("vm-profile-ee") || marker("vm-profile-gs") || marker("vm-profile-ipu");
		text += diagnostics ? "Diagnóstico completo: sí (EE/JIT, eventos EE, GS/GIF e IPU)\n" : "Diagnóstico completo: no\n";
		std::lock_guard lock(s_mutex);
		s_settings = std::move(text);
	}

	static std::string Build(const char* status) // caller holds s_mutex
	{
		std::string out;
		char line[640];
		const int seconds = static_cast<int>(Elapsed());
		std::snprintf(line, sizeof(line), "Partida: %s (%s) · %s · %d min %02d s · %s\n",
			s_title.empty() ? "juego desconocido" : s_title.c_str(), s_serial.empty() ? "?" : s_serial.c_str(),
			s_date.c_str(), seconds / 60, seconds % 60, status);
		out += line;
		out += s_settings;
		if (s_samples.empty())
			out += "Rendimiento: sin datos todavía\n";
		else
		{
			double speed = 0, fps = 0, ee = 0, gs = 0, vu1 = 0, gpu = 0;
			float min_speed = 1000.0f;
			size_t full = 0, slow = 0, limits[3] = {0, 0, 0};
			for (const Sample& s : s_samples)
			{
				speed += s.speed;
				fps += s.fps;
				ee += s.ee;
				gs += s.gs;
				vu1 += s.vu1;
				gpu += s.gpu;
				min_speed = std::min(min_speed, s.speed);
				full += s.speed >= 97.0f;
				if (s.speed < 95.0f)
				{
					++slow;
					const float busiest = std::max({s.ee, s.gs, s.vu1});
					if (busiest >= 85.0f)
						++limits[busiest == s.ee ? 0 : busiest == s.gs ? 1 : 2];
				}
			}
			const double n = static_cast<double>(s_samples.size());
			std::snprintf(line, sizeof(line),
				"Resultado: velocidad media %.0f%% (mínima %.0f%%, a velocidad completa el %.0f%% del tiempo) · FPS medios %.0f\n"
				"Uso medio: procesador EE %.0f%% · gráficos GS %.0f%% · VU1 %.0f%% · GPU %.0f%%\n",
				speed / n, static_cast<double>(min_speed), 100.0 * full / n, fps / n, ee / n, gs / n, vu1 / n, gpu / n);
			out += line;
			if (slow == 0)
				out += "Freno: ninguno, no baja del 95%\n";
			else
			{
				static constexpr const char* limit_names[3] = {"procesador (EE)", "gráficos (GS)", "gráficos (VU1)"};
				const size_t worst = static_cast<size_t>(std::max_element(limits, limits + 3) - limits);
				if (limits[worst] == 0)
					std::snprintf(line, sizeof(line), "Freno cuando va lento (%.0f%% del tiempo): ningún hilo al límite\n", 100.0 * slow / n);
				else
					std::snprintf(line, sizeof(line), "Freno cuando va lento (%.0f%% del tiempo): %s, en el %.0f%% de esos momentos\n",
						100.0 * slow / n, limit_names[worst], 100.0 * limits[worst] / slow);
				out += line;
			}
			// Speed and FPS per minute (per few minutes in long sessions), to tell menus,
			// videos and gameplay apart.
			const int step = std::max(1, (seconds + 40 * 60 - 1) / (40 * 60));
			std::snprintf(line, sizeof(line), "Cada %d min (minuto: velocidad%%/FPS):", step);
			out += line;
			const int buckets = s_samples.back().t / (60.0f * step) + 1;
			size_t index = 0;
			for (int bucket = 0; bucket < buckets; ++bucket)
			{
				double bucket_speed = 0, bucket_fps = 0;
				size_t count = 0;
				for (; index < s_samples.size() && s_samples[index].t < (bucket + 1) * 60.0f * step; ++index, ++count)
				{
					bucket_speed += s_samples[index].speed;
					bucket_fps += s_samples[index].fps;
				}
				if (count == 0)
					continue;
				std::snprintf(line, sizeof(line), " %d:%.0f/%.0f", bucket * step + 1, bucket_speed / count, bucket_fps / count);
				out += line;
			}
			out += "\n";
		}
		if (!s_marks.empty())
		{
			out += "Menú L3+R3 abierto en (min:seg):";
			for (const float mark : s_marks)
			{
				std::snprintf(line, sizeof(line), " %d:%02d", static_cast<int>(mark) / 60, static_cast<int>(mark) % 60);
				out += line;
			}
			out += "\n";
		}
		return out;
	}
} // namespace SessionSummary

void PS4SessionStatsAdd(double ps2_hz, double speed, double fps, double frame_ms, double frame_max_ms,
	                   double ee, double ee_ms, double gs, double gs_ms, double vu1, double vu1_ms,
	                   double gpu, double gpu_ms)
{
	SessionSummary::Add(ps2_hz, speed, fps, frame_ms, frame_max_ms, ee, ee_ms, gs, gs_ms, vu1, vu1_ms, gpu, gpu_ms);
}

namespace UsbLog
{
	constexpr const char* InternalSessionsPath = "/data/PPsuperIA2/logs/sessions";
	constexpr const char* LiveLogsPath = "/data/PPsuperIA2/logs";
	static std::mutex s_copy_mutex; // held while the USB file is written
	static std::mutex s_request_mutex;
	static std::condition_variable s_request_cv;
	static bool s_requested = false;
	static std::string s_requested_entry, s_requested_leftover, s_requested_session_name;
	static std::atomic<bool> s_closing{false};
	static bool s_thread_tried = false;
	static int s_thread_result = -1;
	static bool s_archive_sync_done = false;
	static std::string s_usb_session_name;
	static int s_last_state = 0;
	static char s_buffer[64 * 1024]; // used only under s_copy_mutex

	// First writable /mnt/usbN/logs; otherwise empty, with what was found in why.
	static std::string FindTargetDir(std::string& why)
	{
		for (int i = 0; i < 8; ++i)
		{
			char root[32];
			std::snprintf(root, sizeof(root), "/mnt/usb%d", i);
			struct stat st{};
			if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode))
			{
				if (i == 0 || errno != ENOENT)
					why += std::string(" ") + root + " errno=" + std::to_string(errno);
				continue;
			}
			const std::string dir = std::string(root) + "/logs";
			mkdir(dir.c_str(), 0777);
			if (stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && access(dir.c_str(), W_OK) == 0)
				return dir;
			why += " " + dir + " errno=" + std::to_string(errno);
		}
		return {};
	}

	static bool EnsureDirectory(const std::string& path)
	{
		if (mkdir(path.c_str(), 0777) == 0)
			return true;
		if (errno != EEXIST)
			return false;
		struct stat st{};
		return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
	}

	static bool WriteTextAtomic(const std::string& target, const std::string& text)
	{
		const std::string temporary = target + ".tmp";
		const int fd = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (fd < 0)
			return false;
		size_t written = 0;
		while (written < text.size())
		{
			const ssize_t count = write(fd, text.data() + written, text.size() - written);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
				break;
			written += static_cast<size_t>(count);
		}
		const bool complete = written == text.size();
		const bool synced = fsync(fd) == 0;
		const bool closed = close(fd) == 0;
		if (!complete || !synced || !closed || rename(temporary.c_str(), target.c_str()) != 0)
		{
			unlink(temporary.c_str());
			return false;
		}
		return true;
	}

	// A destination is replaced only after a full, synced copy. Missing optional logs are normal.
	static bool CopyFileAtomic(const std::string& source, const std::string& target, bool& missing)
	{
		missing = false;
		const int in = open(source.c_str(), O_RDONLY);
		if (in < 0)
		{
			missing = errno == ENOENT;
			return missing;
		}
		const std::string temporary = target + ".tmp";
		const int out = open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
		if (out < 0)
		{
			close(in);
			return false;
		}
		bool ok = true;
		for (;;)
		{
			const ssize_t count = read(in, s_buffer, sizeof(s_buffer));
			if (count == 0)
				break;
			if (count < 0)
			{
				if (errno == EINTR)
					continue;
				ok = false;
				break;
			}
			size_t written = 0;
			while (written < static_cast<size_t>(count))
			{
				const ssize_t amount = write(out, s_buffer + written, static_cast<size_t>(count) - written);
				if (amount < 0 && errno == EINTR)
					continue;
				if (amount <= 0)
				{
					ok = false;
					break;
				}
				written += static_cast<size_t>(amount);
			}
			if (!ok)
				break;
		}
		ok = fsync(out) == 0 && ok;
		close(in);
		ok = close(out) == 0 && ok;
		if (ok && rename(temporary.c_str(), target.c_str()) == 0)
			return true;
		unlink(temporary.c_str());
		return false;
	}

	// Append only the bytes added since the last snapshot; the final copy replaces
	// the file atomically. This keeps 30-second crash snapshots from rewriting large logs.
	static bool CopyGrowingFile(const std::string& source, const std::string& target, bool final_snapshot)
	{
		if (final_snapshot)
		{
			bool missing = false;
			return CopyFileAtomic(source, target, missing);
		}
		const int in = open(source.c_str(), O_RDONLY);
		if (in < 0)
			return errno == ENOENT;
		struct stat source_stat{}, target_stat{};
		if (fstat(in, &source_stat) != 0)
		{
			close(in);
			return false;
		}
		if (stat(target.c_str(), &target_stat) != 0)
		{
			close(in);
			bool missing = false;
			return errno == ENOENT ? CopyFileAtomic(source, target, missing) : false;
		}
		// The live marker is rewritten in place between snapshots; other logs grow
		// by appending, so a length match means there are no new bytes to transfer.
		if (source_stat.st_size == target_stat.st_size && source.substr(source.find_last_of('/') + 1) != "session-platform.txt")
		{
			close(in);
			return true;
		}
		if (source_stat.st_size < target_stat.st_size || source.substr(source.find_last_of('/') + 1) == "session-platform.txt")
		{
			close(in);
			bool missing = false;
			return CopyFileAtomic(source, target, missing);
		}
		if (lseek(in, target_stat.st_size, SEEK_SET) < 0)
		{
			close(in);
			return false;
		}
		const int out = open(target.c_str(), O_WRONLY | O_APPEND);
		if (out < 0)
		{
			close(in);
			return false;
		}
		bool ok = true;
		off_t remaining = source_stat.st_size - target_stat.st_size;
		while (remaining > 0)
		{
			const size_t capacity = static_cast<size_t>(std::min<off_t>(remaining, sizeof(s_buffer)));
			const ssize_t count = read(in, s_buffer, capacity);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
			{
				ok = false;
				break;
			}
			size_t written = 0;
			while (written < static_cast<size_t>(count))
			{
				const ssize_t amount = write(out, s_buffer + written, static_cast<size_t>(count) - written);
				if (amount < 0 && errno == EINTR)
					continue;
				if (amount <= 0)
				{
					ok = false;
					break;
				}
				written += static_cast<size_t>(amount);
			}
			if (!ok)
				break;
			remaining -= count;
		}
		ok = fsync(out) == 0 && ok;
		close(in);
		close(out);
		return ok;
	}

	static bool CopyCurrentLogs(const std::string& target_dir, bool final_snapshot)
	{
		if (!EnsureDirectory(target_dir))
			return false;
		DIR* source_dir = opendir(LiveLogsPath);
		if (!source_dir)
			return errno == ENOENT;
		bool ok = true;
		while (dirent* entry = readdir(source_dir))
		{
			if (entry->d_name[0] == '.' && (!entry->d_name[1] ||
			    (entry->d_name[1] == '.' && !entry->d_name[2])))
				continue;
			if (std::strcmp(entry->d_name, "session-summary.txt") == 0)
				continue;
			const std::string source = std::string(LiveLogsPath) + "/" + entry->d_name;
			struct stat st{};
			if (stat(source.c_str(), &st) != 0)
			{
				if (errno != ENOENT)
					ok = false;
				continue;
			}
			if (!S_ISREG(st.st_mode))
				continue;
			const std::string target = target_dir + "/" + entry->d_name;
			if (!CopyGrowingFile(source, target, final_snapshot))
				ok = false;
		}
		closedir(source_dir);
		return ok;
	}

	static bool CopySessionFiles(const std::string& source_dir, const std::string& target_dir)
	{
		if (!EnsureDirectory(target_dir))
			return false;
		DIR* source_root = opendir(source_dir.c_str());
		if (!source_root)
			return errno == ENOENT;
		bool ok = true;
		while (dirent* entry = readdir(source_root))
		{
			if (entry->d_name[0] == '.' && (!entry->d_name[1] ||
			    (entry->d_name[1] == '.' && !entry->d_name[2])))
				continue;
			const std::string source = source_dir + "/" + entry->d_name;
			const std::string target = target_dir + "/" + entry->d_name;
			struct stat source_stat{}, target_stat{};
			if (stat(source.c_str(), &source_stat) != 0)
			{
				if (errno != ENOENT)
					ok = false;
				continue;
			}
			if (!S_ISREG(source_stat.st_mode))
				continue;
			const bool replace_small_metadata = std::strcmp(entry->d_name, "session-info.txt") == 0 ||
			                                     std::strcmp(entry->d_name, "session-summary.txt") == 0;
			if (!replace_small_metadata && stat(target.c_str(), &target_stat) == 0 &&
			    target_stat.st_size == source_stat.st_size)
				continue;
			bool missing = false;
			if (!CopyFileAtomic(source, target, missing))
				ok = false;
		}
		closedir(source_root);
		return ok;
	}

	// Attach final metadata after the internal archive is finalized at process exit.
	// The raw logs have already been copied by Final(), so only these small files
	// need a second pass here.
	static bool SyncFinalMetadata(const std::string& archive_dir)
	{
		const size_t slash = archive_dir.find_last_of('/');
		if (slash == std::string::npos || slash + 1 >= archive_dir.size())
			return false;
		if (!PS4SessionLogs::FullDiagnostics())
			return true; // (AI-assisted) USB copies only with Diagnóstico completo
		std::string why;
		const std::string usb_logs = FindTargetDir(why);
		if (usb_logs.empty())
			return false;
		const std::string usb_session = usb_logs + "/sessions/" + archive_dir.substr(slash + 1);
		if (!EnsureDirectory(usb_session))
			return false;
		for (const char* name : {"session-info.txt", "session-summary.txt", PS4SessionLogs::CompleteLog})
		{
			bool missing = false;
			if (!CopyFileAtomic(archive_dir + "/" + name, usb_session + "/" + name, missing))
				return false;
		}
		return true;
	}

	// Flush all archived sessions that were created while no USB was mounted.
	static bool SyncArchivedSessions(const std::string& usb_logs_dir)
	{
		DIR* source_root = opendir(InternalSessionsPath);
		if (!source_root)
			return errno == ENOENT;
		const std::string usb_sessions = usb_logs_dir + "/sessions";
		if (!EnsureDirectory(usb_sessions))
		{
			closedir(source_root);
			return false;
		}
		bool ok = true;
		while (dirent* entry = readdir(source_root))
		{
			if (entry->d_name[0] == '.' && (!entry->d_name[1] ||
			    (entry->d_name[1] == '.' && !entry->d_name[2])))
				continue;
			const std::string source = std::string(InternalSessionsPath) + "/" + entry->d_name;
			struct stat st{};
			if (stat(source.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
				continue;
			const std::string target = usb_sessions + "/" + entry->d_name;
			if (!CopySessionFiles(source, target))
				ok = false;
		}
		closedir(source_root);
		return ok;
	}

	static std::string UniqueUsbSessionDir(const std::string& usb_logs_dir, const std::string& session_name)
	{
		const std::string sessions = usb_logs_dir + "/sessions";
		if (!EnsureDirectory(sessions))
			return {};
		if (s_usb_session_name.empty())
		{
			for (unsigned collision = 0; collision < 10000; ++collision)
			{
				std::string candidate = session_name;
				if (collision)
					candidate += "_" + std::to_string(collision + 1);
				const std::string path = sessions + "/" + candidate;
				if (mkdir(path.c_str(), 0777) == 0)
				{
					s_usb_session_name = std::move(candidate);
					return path;
				}
				if (errno != EEXIST)
					return {};
			}
			return {};
		}
		const std::string path = sessions + "/" + s_usb_session_name;
		return EnsureDirectory(path) ? path : std::string();
	}

	// One durable directory per session; 30 s snapshots append only the new log bytes.
	static int CopyNow(const std::string& current_entry, const std::string& session_name, bool final_snapshot,
	                   std::string& why)
	{
		// (AI-assisted) Without Diagnóstico completo nothing is written to a USB drive: a player's drive
		// (often the one with their games) gets no logs folder they never asked for.
		if (!PS4SessionLogs::FullDiagnostics())
			return -4;
		const std::string dir = FindTargetDir(why);
		if (dir.empty())
			return -1;
		if (!s_archive_sync_done)
		{
			if (SyncArchivedSessions(dir))
				s_archive_sync_done = true;
			else
				ProbeLog("USB log: some archived sessions could not be synchronized; will retry\n");
		}
		std::string desired_session_name = session_name.empty() ? PS4SessionLogs::CurrentDirectoryName() : session_name;
		if (desired_session_name.empty())
			desired_session_name = "untracked_" + std::to_string(static_cast<int>(getpid())) + "_" +
				std::to_string(static_cast<long long>(time(nullptr)));
		const std::string session_dir = UniqueUsbSessionDir(dir, desired_session_name);
		if (session_dir.empty())
		{
			why = " " + dir + "/sessions (directory create failed)";
			return -2;
		}
		bool ok = CopyCurrentLogs(session_dir, final_snapshot);
		if (!WriteTextAtomic(session_dir + "/session-summary.txt", current_entry))
			ok = false;
		if (!ok)
		{
			why = " " + session_dir + " (one or more files could not be saved)";
			return -3;
		}
		why = session_dir;
		return s_archive_sync_done ? 1 : 2;
	}

	// Logs the outcome when it changes (first copy, USB plugged or removed).
	static void Report(int state, const std::string& why)
	{
		if (state == s_last_state)
			return;
		s_last_state = state;
		if (state == 1)
			ProbeLog("USB log: this session and all archived sessions saved under %s\n", why.c_str());
		else if (state == 2)
			ProbeLog("USB log: current session saved under %s; archived sessions still pending\n", why.c_str());
		else if (state == -1)
			ProbeLog("USB log: no writable USB drive found (/mnt/usb0-7):%s\n", why.c_str());
		else if (state == -4)
			ProbeLog("USB log: off (Diagnóstico completo: No); the last %zu sessions stay on the console\n",
				PS4SessionLogs::KeptSessions);
		else
			ProbeLog("USB log: copy failed (%d):%s\n", state, why.c_str());
	}

	static void* Worker(void*)
	{
		for (;;)
		{
			std::string entry, leftover;
			std::string session_name;
			{
				std::unique_lock lock(s_request_mutex);
				s_request_cv.wait(lock, [] { return s_requested; });
				s_requested = false;
				entry.swap(s_requested_entry);
				leftover.swap(s_requested_leftover);
				session_name.swap(s_requested_session_name);
			}
			std::lock_guard copy_lock(s_copy_mutex);
			if (s_closing.load(std::memory_order_acquire))
				continue;
			SessionSummary::WriteFile(SessionSummary::CurrentPath, leftover);
			std::string why;
			if (!SessionSummary::FlushMetrics())
				ProbeLog("Session metrics: flush failed; will retry on the next snapshot or exit\n");
			Report(CopyNow(entry, session_name, false, why), why);
		}
		return nullptr;
	}

	// From the EE thread: snapshot this session and all pending archives in the background.
	static void Request()
	{
		std::string entry, leftover, session_name;
		{
			std::lock_guard lock(SessionSummary::s_mutex);
			entry = SessionSummary::Build("en curso");
			leftover = SessionSummary::Build("cerrada sin salir desde el menú (botón PS o cuelgue)");
			session_name = SessionSummary::DirectoryName();
		}
		if (!s_thread_tried)
		{
			s_thread_tried = true;
			pthread_attr_t attr;
			s_thread_result = pthread_attr_init(&attr);
			if (s_thread_result == 0)
			{
				s_thread_result = pthread_attr_setstacksize(&attr, 256 * 1024);
				pthread_t thread;
				if (s_thread_result == 0)
					s_thread_result = pthread_create(&thread, &attr, Worker, nullptr);
				pthread_attr_destroy(&attr);
			}
			if (s_thread_result != 0)
				ProbeLog("USB log: copy thread failed to start (error %d); archive sync will run on exit\n", s_thread_result);
		}
		if (s_thread_result != 0)
		{
			SessionSummary::WriteFile(SessionSummary::CurrentPath, leftover);
			if (!SessionSummary::FlushMetrics())
				ProbeLog("Session metrics: fallback flush failed; root log preserved for next startup archive\n");
			return;
		}
		{
			std::lock_guard lock(s_request_mutex);
			s_requested_entry = std::move(entry);
			s_requested_leftover = std::move(leftover);
			s_requested_session_name = std::move(session_name);
			s_requested = true;
		}
		s_request_cv.notify_one();
	}

	// On exit, after the log file is complete and closed: save this session and return its summary.
	static std::string Final()
	{
		std::string entry, session_name;
		{
			std::lock_guard lock(SessionSummary::s_mutex);
			entry = SessionSummary::Build("cerrada desde el menú");
			session_name = SessionSummary::DirectoryName();
		}
		s_closing.store(true, std::memory_order_release);
		bool locked = false;
		for (int waited = 0; waited < 3000 && !(locked = s_copy_mutex.try_lock()); waited += 20)
			usleep(20 * 1000);
		SessionSummary::AppendHistory(entry);
		unlink(SessionSummary::CurrentPath);
		if (!locked)
			return entry; // a USB write is stuck; the history is kept for the next copy
		if (!SessionSummary::FlushMetrics())
			ProbeLog("Session metrics: final flush failed; root log preserved for next startup archive\n");
		std::string why;
		Report(CopyNow(entry, session_name, true, why), why);
		s_copy_mutex.unlock();
		return entry;
	}
} // namespace UsbLog
static u32 s_last_ee_cycle = 0;
static u64 s_host_poll_calls = 0;
static u64 s_last_host_poll_calls = 0;
static HostPollGate s_host_poll_gate;
static u64 s_host_clock_checks = 0;
static u64 s_last_host_clock_checks = 0;
static bool s_verbose_diag = false;
// (AI-assisted) Diagnóstico completo off (the default): the logs are cut back past a size and nothing
// goes to a USB drive (UsbLog), so players don't fill their console or drive with files they can't use.
static bool s_light_logs = false;
static constexpr size_t LightBootLogLimit = 2u << 20, LightBootLogHead = 512u << 10;
static constexpr off_t LightStreamLogLimit = 1 << 20, LightStreamLogHead = 256 << 10;

// Cuts stdout's or stderr's log file back to its first `keep_head` bytes and a marker once it passes
// `limit`, like the boot log (ProbeLogger). Called from the 5-second heartbeat.
static void CapStreamLog(int fd, off_t limit, off_t keep_head)
{
	struct stat st{};
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= limit)
		return;
	std::fflush(fd == STDOUT_FILENO ? stdout : stderr);
	static constexpr char marker[] =
		"\n[... log recortado: se guardan el principio y lo más reciente. Con Diagnóstico completo se guarda entero ...]\n";
	if (lseek(fd, keep_head, SEEK_SET) >= 0 && ftruncate(fd, keep_head) == 0)
	{
		[[maybe_unused]] const ssize_t written = write(fd, marker, sizeof(marker) - 1);
	}
}

#if defined(PCSX2_PS4_VM_BOOT_JIT)
extern std::atomic<int> g_orbis_vu1_dump_request;
void OrbisVU1DumpWait();
#endif

// (AI-assisted) Convert the DS4's 0..255 axis to DS2's range and absorb stick-center noise.
static u8 MapStickAxis(u8 value)
{
	constexpr int center = 128;
	constexpr int deadzone = 8;
	const int delta = static_cast<int>(value) - center;
	if (std::abs(delta) <= deadzone)
		return Pad::ANALOG_NEUTRAL_POSITION;
	if (delta < 0)
		return static_cast<u8>(center - 1 - ((-delta - deadzone) * 127 / (center - deadzone)));
	return static_cast<u8>(center - 1 + ((delta - deadzone) * 128 / (127 - deadzone)));
}

// (AI-assisted) Forward the PS4 controller to the first emulated DualShock 2.
static void VMHostUpdateController(const OrbisPadData& data)
{
	struct ButtonMapping
	{
		u32 host_mask;
		u32 ps2_button;
		const char* name;
	};
	static constexpr ButtonMapping mappings[] = {
		{ORBIS_PAD_BUTTON_UP, PadDualshock2::Inputs::PAD_UP, "up"},
		{ORBIS_PAD_BUTTON_RIGHT, PadDualshock2::Inputs::PAD_RIGHT, "right"},
		{ORBIS_PAD_BUTTON_DOWN, PadDualshock2::Inputs::PAD_DOWN, "down"},
		{ORBIS_PAD_BUTTON_LEFT, PadDualshock2::Inputs::PAD_LEFT, "left"},
		{ORBIS_PAD_BUTTON_TRIANGLE, PadDualshock2::Inputs::PAD_TRIANGLE, "triangle"},
		{ORBIS_PAD_BUTTON_CIRCLE, PadDualshock2::Inputs::PAD_CIRCLE, "circle"},
		{ORBIS_PAD_BUTTON_CROSS, PadDualshock2::Inputs::PAD_CROSS, "cross"},
		{ORBIS_PAD_BUTTON_SQUARE, PadDualshock2::Inputs::PAD_SQUARE, "square"},
		{ORBIS_PAD_BUTTON_L1, PadDualshock2::Inputs::PAD_L1, "L1"},
		{ORBIS_PAD_BUTTON_R1, PadDualshock2::Inputs::PAD_R1, "R1"},
		{ORBIS_PAD_BUTTON_L3, PadDualshock2::Inputs::PAD_L3, "L3"},
		{ORBIS_PAD_BUTTON_R3, PadDualshock2::Inputs::PAD_R3, "R3"},
		{ORBIS_PAD_BUTTON_OPTIONS, PadDualshock2::Inputs::PAD_START, "options/start"},
		{ORBIS_PAD_BUTTON_TOUCH_PAD, PadDualshock2::Inputs::PAD_SELECT, "touchpad/select"},
	};
	for (const ButtonMapping& mapping : mappings)
	{
		const bool was_pressed = (s_previous_pad_buttons & mapping.host_mask) != 0;
		const bool is_pressed = (data.buttons & mapping.host_mask) != 0;
		if (was_pressed != is_pressed)
		{
			Pad::SetControllerState(0, mapping.ps2_button, is_pressed ? 1.0f : 0.0f);
			if (s_game_session)
				ProbeLog("Controller input: t=%.3f %s=%s host=%08x ps2_bind=%u\n", s_run_timer.GetTimeSeconds(),
					mapping.name, is_pressed ? "down" : "up", data.buttons, mapping.ps2_button);
		}
	}
	s_previous_pad_buttons = data.buttons;

	// Record only directional crossings, so analog-stick navigation can be checked
	// in the session logs without sampling every small stick movement.
	u32 stick_directions = 0;
	if (data.leftStick.y < 72)
		stick_directions |= ORBIS_PAD_BUTTON_UP;
	else if (data.leftStick.y > 184)
		stick_directions |= ORBIS_PAD_BUTTON_DOWN;
	if (data.leftStick.x < 72)
		stick_directions |= ORBIS_PAD_BUTTON_LEFT;
	else if (data.leftStick.x > 184)
		stick_directions |= ORBIS_PAD_BUTTON_RIGHT;
	if (stick_directions != s_previous_pad_stick_directions)
	{
		s_previous_pad_stick_directions = stick_directions;
		if (s_game_session)
			ProbeLog("Controller input: t=%.3f left-stick directions=%08x axes=%u,%u\n",
				s_run_timer.GetTimeSeconds(), stick_directions, data.leftStick.x, data.leftStick.y);
	}

	// Triggers: log when each one crosses "pressed" (analog over 1/4, or its digital bit), to check L2/R2.
	const unsigned trigger_bits = ((data.analogButtons.l2 > 64) ? 1u : 0u) | ((data.buttons & ORBIS_PAD_BUTTON_L2) ? 2u : 0u) |
		((data.analogButtons.r2 > 64) ? 4u : 0u) | ((data.buttons & ORBIS_PAD_BUTTON_R2) ? 8u : 0u);
	if (trigger_bits != s_previous_trigger_bits)
	{
		s_previous_trigger_bits = trigger_bits;
		if (s_game_session)
			ProbeLog("Controller input: t=%.3f triggers L2=%u%s R2=%u%s\n", s_run_timer.GetTimeSeconds(),
				data.analogButtons.l2, (data.buttons & ORBIS_PAD_BUTTON_L2) ? "+bit" : "", data.analogButtons.r2,
				(data.buttons & ORBIS_PAD_BUTTON_R2) ? "+bit" : "");
	}

	if (PadBase* pad = Pad::GetPad(0))
	{
		pad->SetRawAnalogs(
			{MapStickAxis(data.leftStick.x), MapStickAxis(data.leftStick.y)},
			{MapStickAxis(data.rightStick.x), MapStickAxis(data.rightStick.y)});
		// (AI-assisted) Triggers: the DS4 rests at 1 or so after a release (PKG-97's log: "L2=1"), and the emulated
		// DS2 counts any pressure above 0 as held, so L2 never let go and the next press was missed. Pressed now
		// follows the DS4's own L2/R2 bit (or a clear pull), and a light pull already gives a good pressure: the
		// DS4 trigger travels much further than the DS2 button.
		const auto trigger = [](u8 analog, bool bit) {
			if (!bit && analog < 32)
				return 0.0f;
			return std::clamp(static_cast<float>(std::max<u8>(analog, 32)) / 160.0f, 0.2f, 1.0f);
		};
		Pad::SetControllerState(0, PadDualshock2::Inputs::PAD_L2,
			trigger(data.analogButtons.l2, (data.buttons & ORBIS_PAD_BUTTON_L2) != 0));
		Pad::SetControllerState(0, PadDualshock2::Inputs::PAD_R2,
			trigger(data.analogButtons.r2, (data.buttons & ORBIS_PAD_BUTTON_R2) != 0));
	}
}

// (AI-assisted) Called only with the VM paused. Device limits and GSConfig belong
// to the GS thread; wait for that snapshot before showing the applied value.
static void ReadGameResolution()
{
	MTGS::RunOnGSThread([]() {
		s_max_game_upscale = (g_gs_device && GSIsHardwareRenderer()) ?
			std::clamp(GSGetMaxUpscaleMultiplier(g_gs_device->GetMaxTextureSize()), 1u, 4u) : 1u;
		const float configured = GSConfig.UpscaleMultiplier;
		// A corrupted/uninitialized value must never be exposed as a 68x or 20x
		// menu choice. The launcher intentionally exposes only 1x..4x.
		s_game_upscale = (std::isfinite(configured) && configured >= 1.0f && configured <= 4.0f) ?
			static_cast<unsigned>(configured + 0.5f) : 1u;
		s_game_upscale = std::min(s_game_upscale, s_max_game_upscale);
		s_game_aspect = std::clamp(static_cast<unsigned>(GSConfig.AspectRatio), 0u, 4u);
	});
	if (s_verbose_diag)
	{
		if (!MTGS::TimedWaitGS(2000, false, false, false))
			ProbeLog("pause step: ReadGameResolution TIMEOUT vsyncq=%d\n", MTGS::GetCurrentVsyncQueueSize());
	}
	else
		MTGS::WaitGS(false, false, false);
}

static void PublishGameMenu()
{
	PS4GameMenu::SetInGameMenu(s_game_menu_open, s_game_menu_selection, s_game_upscale, s_max_game_upscale,
		s_game_aspect, s_game_show_performance_overlay, s_quick_slot, s_reset_armed);
}

namespace ImGuiManager
{
	void SetPerformanceHUDVisible(bool visible);
}

static void ApplyPerformanceOverlay()
{
	const bool visible = s_game_show_performance_overlay;
	MTGS::RunOnGSThread([visible]() { ImGuiManager::SetPerformanceHUDVisible(visible); });
	MTGS::WaitGS(false, false, false);
	ProbeLog("Performance overlay: %s (session only)\n", visible ? "shown" : "hidden");
}

static void ApplyGameAspect(unsigned aspect)
{
	const auto value = static_cast<AspectRatioType>(std::clamp(aspect, 0u, 4u));
	// ApplySettings copies the CPU-side EmuConfig into GSConfig on the GS
	// thread. Calling ApplySettings from inside a GS callback queues a nested
	// callback and leaves the displayed aspect unchanged.
	EmuConfig.GS.AspectRatio = value;
	EmuConfig.CurrentAspectRatio = value;
	MTGS::ApplySettings();
	MTGS::WaitGS(false, false, false);
	ProbeLog("Aspect ratio applied: index=%u\n", aspect);
}

// (AI-assisted) Quick save/load from the L3+R3 pause panel. The panel only
// queues the request; the paused CPU loop in main runs it, outside
// VMManager::Execute and with the VM paused, which is where PCSX2 expects
// state saves and loads to happen.
enum QuickStateRequest : int
{
	QuickStateNone = 0,
	QuickStateSave,
	QuickStateLoad,
};
static QuickStateRequest s_quick_state_request = QuickStateNone;
static std::string s_quick_save_line;
static std::string s_quick_load_line;
static unsigned s_quick_save_tone = PS4GameMenu::InGameToneNormal;
static unsigned s_quick_load_tone = PS4GameMenu::InGameToneNormal;

// Path of this game's quick state, or empty when the game has no serial (BIOS, homebrew).
static std::string QuickStatePath()
{
	const std::string serial = VMManager::GetDiscSerial();
	if (serial.empty())
		return {};
	return VMManager::GetSaveStateFileName(serial.c_str(), VMManager::GetDiscCRC(), static_cast<s32>(s_quick_slot));
}

static void DescribeQuickStateFile()
{
	s_quick_load_tone = PS4GameMenu::InGameToneNormal;
	const std::string path = QuickStatePath();
	FILESYSTEM_STAT_DATA sd;
	if (path.empty())
	{
		s_quick_load_line = "Este juego no tiene número de serie: el guardado rápido no está disponible";
		return;
	}
	if (!FileSystem::StatFile(path.c_str(), &sd))
	{
		s_quick_load_line = "Esta ranura está vacía";
		return;
	}
	const long long age = std::max<long long>(0, static_cast<long long>(std::time(nullptr) - sd.ModificationTime));
	char when[64];
	if (age < 60)
		std::snprintf(when, sizeof(when), "hace unos segundos");
	else if (age < 3600)
		std::snprintf(when, sizeof(when), "hace %lld min", age / 60);
	else if (age < 86400)
		std::snprintf(when, sizeof(when), "hace %lld h", age / 3600);
	else
		std::snprintf(when, sizeof(when), "hace %lld días", age / 86400);
	char line[160];
	std::snprintf(line, sizeof(line), "Vuelve al guardado de esta ranura (%s)", when);
	s_quick_load_line = line;
}

static void PublishQuickStateText()
{
	PS4GameMenu::SetInGameQuickStateText(s_quick_save_line, s_quick_save_tone, s_quick_load_line, s_quick_load_tone);
}

// Called when the panel opens: default text under both rows.
static void ResetQuickStateText()
{
	s_quick_state_request = QuickStateNone;
	s_quick_save_line.clear();
	s_quick_save_tone = PS4GameMenu::InGameToneNormal;
	DescribeQuickStateFile();
	PublishQuickStateText();
}

static void SetQuickRowLine(QuickStateRequest kind, std::string line, unsigned tone)
{
	if (kind == QuickStateSave)
	{
		s_quick_save_line = std::move(line);
		s_quick_save_tone = tone;
	}
	else
	{
		s_quick_load_line = std::move(line);
		s_quick_load_tone = tone;
	}
	PublishQuickStateText();
	PublishGameMenu();
}

static void QueueQuickState(QuickStateRequest kind)
{
	const std::string path = QuickStatePath();
	if (path.empty())
	{
		SetQuickRowLine(kind, "Este juego no tiene número de serie: el guardado rápido no está disponible",
			PS4GameMenu::InGameToneError);
		return;
	}
	if (kind == QuickStateLoad && !FileSystem::FileExists(path.c_str()))
	{
		SetQuickRowLine(kind, "Esta ranura está vacía. Elige otra con Izquierda/Derecha o guarda antes en ella",
			PS4GameMenu::InGameToneError);
		return;
	}
	if (MemcardBusy::IsBusy())
	{
		// PCSX2 refuses states while the game is writing the memory card, so a
		// state can never hold a half-written save.
		SetQuickRowLine(kind, "La memory card está ocupada (el juego acaba de guardar). Espera unos segundos y repite",
			PS4GameMenu::InGameToneError);
		return;
	}
	ProbeLog("Quick %s: queued for slot %d (%s)\n", kind == QuickStateSave ? "save" : "load", static_cast<int>(s_quick_slot), path.c_str());
	// The panel is redrawn with the "working" line before the paused loop
	// starts the (blocking) save or load.
	SetQuickRowLine(kind, kind == QuickStateSave ? "Guardando..." : "Cargando...", PS4GameMenu::InGameToneBusy);
	s_quick_state_request = kind;
}

// (AI-assisted) "Reiniciar juego": VMManager::Reset() with the VM paused, outside Execute (as
// PCSX2's own reset path does when paused), then the game resumes from its boot.
static void RunResetRequest()
{
	if (!s_reset_request)
		return;
	s_reset_request = false;
	s_reset_armed = false;
	if (!s_game_menu_open || VMManager::GetState() != VMState::Paused)
		return;
	if (MemcardBusy::IsBusy())
	{
		ProbeLog("Game reset: refused, the memory card is busy\n");
		PublishGameMenu();
		return;
	}
	ProbeLog("Game reset: requested from the pause panel\n");
	VMManager::Reset();
	s_last_ee_cycle = cpuRegs.cycle;
	s_host_poll_gate.Reset();
	s_game_menu_open = false;
	s_game_menu_direction = 0;
	s_blocked_pad_buttons |= s_previous_host_buttons; // the X that confirmed must not reach the game
	PS4GameMenu::SetInGameMenu(false, 0);
	VMManager::SetPaused(false);
	ProbeLog("Game reset: done, resuming\n");
}

static void RunQuickStateRequest()
{
	RunResetRequest();
	const QuickStateRequest request = s_quick_state_request;
	if (request == QuickStateNone)
		return;
	s_quick_state_request = QuickStateNone;
	if (!s_game_menu_open || VMManager::GetState() != VMState::Paused)
		return;

	const std::string path = QuickStatePath();
	const auto start = Common::Timer::GetCurrentValue();
	const auto elapsed_ms = [start]() {
		return Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - start);
	};
	if (request == QuickStateSave)
	{
		bool failed = false;
		std::string failure;
		// zip_on_thread=false: the panel is paused anyway, and a synchronous
		// write means "saved" is only shown once the file is complete.
		VMManager::SaveStateToSlot(static_cast<int>(s_quick_slot), false, [&failed, &failure](const std::string& message) {
			failed = true;
			failure = message;
		});
		FILESYSTEM_STAT_DATA sd = {};
		if (!failed && !FileSystem::StatFile(path.c_str(), &sd))
		{
			failed = true;
			failure = "el archivo no se ha creado";
		}
		if (failed)
		{
			ProbeLog("Quick save: slot %d FAILED after %.0f ms: %s\n", static_cast<int>(s_quick_slot), elapsed_ms(), failure.c_str());
			SetQuickRowLine(QuickStateSave, "No se pudo guardar: " + failure, PS4GameMenu::InGameToneError);
			return;
		}
		ProbeLog("Quick save: slot %d written to %s (%lld bytes) in %.0f ms\n", static_cast<int>(s_quick_slot), path.c_str(),
			static_cast<long long>(sd.Size), elapsed_ms());
		DescribeQuickStateFile();
		SetQuickRowLine(QuickStateSave, "Partida guardada. Pulsa Círculo para seguir jugando", PS4GameMenu::InGameToneGood);
		return;
	}

	// Return point: PCSX2 resets the game when a state fails half-way through
	// loading (a damaged file, or one from an incompatible build). Saving the
	// current moment first means a failed load puts the player back here
	// instead, so nothing played since the last save is lost.
	const std::string undo_path = EmuFolders::Savestates + "/quickload-undo.p2s";
	bool undo_failed = false;
	std::string undo_failure;
	VMManager::SaveState(undo_path.c_str(), false, false, [&undo_failed, &undo_failure](const std::string& message) {
		undo_failed = true;
		undo_failure = message;
	});
	const bool have_undo = !undo_failed && FileSystem::FileExists(undo_path.c_str());
	if (!have_undo)
	{
		// Without a return point a failed load could cost the current game, so do not try.
		ProbeLog("Quick load: return point FAILED after %.0f ms (%s); load cancelled\n", elapsed_ms(), undo_failure.c_str());
		SetQuickRowLine(QuickStateLoad, "No se pudo crear el punto de retorno, así que no se ha cargado: " + undo_failure,
			PS4GameMenu::InGameToneError);
		return;
	}
	ProbeLog("Quick load: return point written to %s in %.0f ms\n", undo_path.c_str(), elapsed_ms());

	Error error;
	if (!VMManager::LoadStateFromSlot(static_cast<int>(s_quick_slot), false, &error))
	{
		const std::string reason = error.GetDescription();
		ProbeLog("Quick load: slot %d FAILED after %.0f ms: %s\n", static_cast<int>(s_quick_slot), elapsed_ms(), reason.c_str());
		Error undo_error;
		const bool restored = VMManager::LoadState(undo_path.c_str(), &undo_error);
		ProbeLog("Quick load: return point %s%s%s\n", restored ? "restored" : "FAILED to restore: ",
			restored ? "" : undo_error.GetDescription().c_str(), restored ? "; game is where it was" : "");
		const bool other_build = reason.find("version") != std::string::npos ||
			reason.find("Not an Orbis save state") != std::string::npos;
		std::string line = other_build ? "Ese guardado rápido es de una versión del emulador incompatible" :
										 "No se pudo cargar: " + reason;
		line += restored ? ". La partida sigue donde estaba" : ". Tampoco se pudo volver al punto de partida";
		SetQuickRowLine(QuickStateLoad, std::move(line), PS4GameMenu::InGameToneError);
		return;
	}
	FileSystem::DeleteFilePath(undo_path.c_str());
	ProbeLog("Quick load: slot %d loaded from %s in %.0f ms; resuming\n", static_cast<int>(s_quick_slot), path.c_str(), elapsed_ms());
	// The guest clock jumped to the saved cycle count; restart the per-second
	// counters from it instead of reporting one bogus interval.
	s_last_ee_cycle = cpuRegs.cycle;
	s_host_poll_gate.Reset();
	s_game_menu_open = false;
	s_game_menu_direction = 0;
	s_blocked_pad_buttons |= s_previous_host_buttons; // the X that chose "load" must not reach the game
	PS4GameMenu::SetInGameMenu(false, 0);
	VMManager::SetPaused(false);
}

void VMHostPoll()
{
	++s_host_poll_calls;
	// (AI-assisted) Paused/menu input must not be gated by EE cycles - otherwise
	// the 16 ms paused loop (62 Hz) is throttled to one pad poll per 1024 calls
	// ~16 seconds, appearing as a hang on L3+R3. Needs proper testing.
	const VMState vm_state_early = VMManager::GetState();
	const bool is_paused_menu = (vm_state_early == VMState::Paused) || s_game_menu_open;
	if (!is_paused_menu)
	{
		// Fast path: gate clock query and CPU queue draining first to avoid
		// atomic memory fences and state queries on ~600k events/s during FMV/DMA.
		// Needs proper testing across games.
		if (!s_host_poll_gate.ShouldCheckClock(cpuRegs.cycle))
			return;
	}
	VMHostDrainCPUQueue();
	const VMState vm_state = VMManager::GetState();
	if (vm_state != VMState::Running && vm_state != VMState::Paused)
		return;
	++s_host_clock_checks;
	const double elapsed = s_run_timer.GetTimeSeconds();
	// (AI-assisted) Avoid a Pad syscall on every EE event; poll at most 100 times/s.
	// While paused/menu we still respect this 10 ms throttle for 100 Hz pad polling.
	if (elapsed - s_last_input < 0.01)
		return;
	s_last_input = elapsed;
	PS4ThreadCPUMetrics::Sample(PS4ThreadCPUMetrics::Role::EE);
	// (AI-assisted) Verbose 1s heartbeat when paused/menu open, 5s otherwise. Needs proper testing.
	const bool should_log_heartbeat = s_verbose_diag ?
		(s_game_menu_open || vm_state == VMState::Paused ? (elapsed - s_last_log >= 1.0) : (elapsed - s_last_log >= 2.0)) :
		(elapsed - s_last_log >= 5.0);
	if (should_log_heartbeat)
	{
		// Late loader logs still need migration, but never at EE event frequency.
		// Filesystem calls here are bounded by the heartbeat (normally 5 seconds).
		MigrateLegacyLogs();
		if (s_light_logs)
		{
			CapStreamLog(STDOUT_FILENO, LightStreamLogLimit, LightStreamLogHead);
			CapStreamLog(STDERR_FILENO, LightStreamLogLimit, LightStreamLogHead);
		}
		const double interval = elapsed - s_last_log;
		const double ee_mcycles = static_cast<u32>(cpuRegs.cycle - s_last_ee_cycle) / (interval * 1000000.0);
		const double host_polls_per_second = (s_host_poll_calls - s_last_host_poll_calls) / interval;
		const double host_clock_checks_per_second = (s_host_clock_checks - s_last_host_clock_checks) / interval;
		s_last_host_clock_checks = s_host_clock_checks;
		s_last_host_poll_calls = s_host_poll_calls;
		s_last_log = elapsed;
		s_last_ee_cycle = cpuRegs.cycle;
		if (s_game_session && elapsed - s_last_usb_copy >= 30.0)
		{
			s_last_usb_copy = elapsed;
			SessionSummary::RefreshGame();
			UsbLog::Request();
		}
			ProbeLog("VM heartbeat: seconds=%.1f EE_PC=%08x IOP_PC=%08x EE_cycles=%u EE_Mcycles_per_second=%.2f "
				 "Host_polls_per_second=%.0f Host_clock_checks_per_second=%.0f CPU_queue_drain_locks=%llu verbose=%d paused=%d menu=%d vsyncq=%d\n",
			elapsed, cpuRegs.pc, psxRegs.pc,
			cpuRegs.cycle, ee_mcycles, host_polls_per_second, host_clock_checks_per_second,
			static_cast<unsigned long long>(VMHostGetCPUQueueLockCount()), s_verbose_diag ? 1 : 0,
			vm_state == VMState::Paused ? 1 : 0, s_game_menu_open ? 1 : 0, MTGS::GetCurrentVsyncQueueSize());
		// Live telemetry heartbeat (PC debug server). Needs proper testing.
		{
			const double boot_s = PS4Telemetry::GetBootSeconds();
			const char* game = s_selected_game.empty() ? "" : s_selected_game.c_str();
			PS4Telemetry::Heartbeat(boot_s, elapsed, cpuRegs.pc, psxRegs.pc,
				ee_mcycles, host_polls_per_second, host_clock_checks_per_second,
				static_cast<int>(vm_state), s_game_menu_open, MTGS::GetCurrentVsyncQueueSize(), game);
		}
		if (s_verbose_diag && g_gs_device)
		{
			if (auto* vkdev = dynamic_cast<GSDeviceVK*>(g_gs_device.get()))
				ProbeLog("GS verbose: completed_fence=%llu current_fence=%llu deferred_flip=%d\n",
					(unsigned long long)vkdev->GetCompletedFenceCounter(), (unsigned long long)vkdev->GetCurrentFenceCounter(),
					vkdev->PS4HasDeferredFlip() ? 1 : 0);
		}
		if (PS4EECycleSkip::respect_event_deadline)
			ProbeLog("EE cycle skip: limited_skips=%llu withheld_cycles=%llu (cumulative)\n",
				static_cast<unsigned long long>(PS4EECycleSkip::limited_skips),
				static_cast<unsigned long long>(PS4EECycleSkip::withheld_cycles));
		PS4EEHotspots::LogInterval(interval);
		PS4CPUSampler::LogInterval(interval);
		PS4GSFrameSkip::LogInterval(interval);
		PS4VKWorker::LogInterval(interval);
		if (PS4GSProfile::effect_filter.load(std::memory_order_relaxed) != PS4GSProfile::EffectFilter::Off)
			ProbeLog("GS particle filter: skipped_draws_total=%llu reflection_candidates=%llu\n",
				static_cast<unsigned long long>(PS4GSProfile::skipped_particle_draws.load(std::memory_order_relaxed)),
				static_cast<unsigned long long>(PS4GSProfile::skipped_reflection_candidates.load(std::memory_order_relaxed)));
		if (EmuConfig.GS.UserHacks_DrawBuffering)
		{
			const u64 kept = PS4GSProfile::drawbuf_kept, flushed = PS4GSProfile::drawbuf_flushed;
			PS4GSProfile::drawbuf_kept = PS4GSProfile::drawbuf_flushed = 0;
			ProbeLog("GS draw buffering: kept_apart_per_second=%.0f cuts_per_second=%.0f\n", kept / interval, flushed / interval);
		}
		if (s_pad_read_failures || s_pad_read_retries)
		{
			ProbeLog("Controller reads: failed=%u retried=%u in %.1f s (a failed read keeps the last state for 0.25 s)\n",
				s_pad_read_failures, s_pad_read_retries, interval);
			s_pad_read_failures = s_pad_read_retries = 0;
		}
		if (PS4EEHotspots::enabled && (psxRegs.pc & 0x1fffffffu) < 0x200000u)
		{
			// Where the IOP sits when it hands control back to the EE (diagnostics only).
			extern u32 iopMemRead32(u32 mem);
			const u32 start = (psxRegs.pc & ~3u) - ((psxRegs.pc & 0x1fffffffu) >= 16 ? 16u : 0u);
			ProbeLog("IOP code: pc=%08x start=%08x words=%08x %08x %08x %08x %08x %08x %08x %08x\n", psxRegs.pc, start,
				iopMemRead32(start), iopMemRead32(start + 4), iopMemRead32(start + 8), iopMemRead32(start + 12),
				iopMemRead32(start + 16), iopMemRead32(start + 20), iopMemRead32(start + 24), iopMemRead32(start + 28));
		}
		// Read on the owning EE thread, once per heartbeat. No MMIO reads or
		// worker calls here: observing a stalled IPU must not advance it.
		ProbeLog("IPU state: ctrl=%08x cmd=%08x index=%d pos=%d,%d,%d,%d,%d,%d "
			"IFC=%u OFC=%u BP=%u FP=%u wait_to=%d wait_from=%d requested=%d "
			"dma_to_qwc=%u dma_to_str=%u dma_from_qwc=%u dma_from_str=%u\n",
			ipuRegs.ctrl._u32, ipu_cmd.current, ipu_cmd.index,
			ipu_cmd.pos[0], ipu_cmd.pos[1], ipu_cmd.pos[2], ipu_cmd.pos[3], ipu_cmd.pos[4], ipu_cmd.pos[5],
			g_BP.IFC, static_cast<u32>(ipuRegs.ctrl.OFC), g_BP.BP, g_BP.FP,
			IPUCoreStatus.WaitingOnIPUTo, IPUCoreStatus.WaitingOnIPUFrom, IPUCoreStatus.DataRequested,
			ipu1ch.qwc, static_cast<u32>(ipu1ch.chcr.STR), ipu0ch.qwc, static_cast<u32>(ipu0ch.chcr.STR));
		PS4Audio::LogStatus();
		PS4ProbeLogger::LogStatus();
		// Do not attribute host logging/control work to the following guest gap.
		PS4EEEventProfile::s_sampling.gap_pending = false;
		PS4EEEventProfile::LogGaps(interval);
#if defined(PCSX2_PS4_VM_BOOT_JIT)
		ProbeLog("EE JIT cumulative: compiles=%u discards=%u page_resets=%u full_resets=%u protected_pages=%u code_page_faults=%u protect_failures=%u\n",
			g_orbis_rec_compiles.load(std::memory_order_relaxed), g_orbis_rec_discards.load(std::memory_order_relaxed),
			g_orbis_rec_page_resets.load(std::memory_order_relaxed), g_orbis_rec_full_resets.load(std::memory_order_relaxed),
			g_ps4_protected_pages.load(std::memory_order_relaxed), g_orbis_rec_faults.load(std::memory_order_relaxed),
			g_ps4_protect_failures.load(std::memory_order_relaxed));
		ProbeLog("VTLB cached access sites compiled: quad_reads=%llu writes=%llu (not runtime calls)\n",
			static_cast<unsigned long long>(g_ps4_vtlb_cached_quad_reads),
			static_cast<unsigned long long>(g_ps4_vtlb_cached_writes));
		ProbeLog("EE kernel shortcuts cumulative: yields=%llu kept_thread=%llu switched=%llu spins=%llu fast_forwards=%llu skipped_cycles=%llu thread_id_hits=%llu eret_event_skips=%llu status_event_skips=%llu\n",
			static_cast<unsigned long long>(g_ps4_yield_calls), static_cast<unsigned long long>(g_ps4_yield_kept),
			static_cast<unsigned long long>(g_ps4_yield_switched), static_cast<unsigned long long>(g_ps4_yield_spins),
			static_cast<unsigned long long>(g_ps4_yield_ffs), static_cast<unsigned long long>(g_ps4_yield_ff_cycles),
			static_cast<unsigned long long>(g_orbis_tid_hits), static_cast<unsigned long long>(g_orbis_eret_skips),
			static_cast<unsigned long long>(g_ps4_status_skips));
		ProbeLog("EE multi-block wait cumulative: blocks=%llu fast_forwards=%llu skipped_iterations=%llu\n",
			static_cast<unsigned long long>(g_ps4_multiblock_wait_blocks),
			static_cast<unsigned long long>(g_ps4_multiblock_wait_runs),
			static_cast<unsigned long long>(g_ps4_multiblock_wait_iterations));
		ProbeLog("EE byte-copy fusion cumulative: blocks=%llu runs=%llu bytes=%llu\n",
			static_cast<unsigned long long>(g_ps4_bytecopy_blocks),
			static_cast<unsigned long long>(g_ps4_bytecopy_runs),
			static_cast<unsigned long long>(g_ps4_bytecopy_bytes));
		ProbeLog("EE byte-copy native fallback: short=%llu deadline=%llu mapping=%llu state=%llu scratch_batches=%llu last_declined_source=%08x last_declined_destination=%08x\n",
			static_cast<unsigned long long>(g_ps4_bytecopy_short),
			static_cast<unsigned long long>(g_ps4_bytecopy_deadline),
			static_cast<unsigned long long>(g_ps4_bytecopy_mapping),
			static_cast<unsigned long long>(g_ps4_bytecopy_state),
			static_cast<unsigned long long>(g_ps4_bytecopy_scratch),
			g_ps4_bytecopy_last_source, g_ps4_bytecopy_last_destination);
		ProbeLog("EE byte-fill fusion cumulative: blocks=%llu runs=%llu bytes=%llu declined=%llu\n",
			static_cast<unsigned long long>(g_ps4_bytefill_blocks),
			static_cast<unsigned long long>(g_ps4_bytefill_runs),
			static_cast<unsigned long long>(g_ps4_bytefill_bytes),
			static_cast<unsigned long long>(g_ps4_bytefill_declined));
#endif
	}
	// (AI-assisted) Even when heartbeat throttled, keep a 1s paused tick visible. Needs proper testing.
	if (s_verbose_diag && (s_game_menu_open || vm_state == VMState::Paused) && elapsed - s_last_pause_log >= 1.0)
	{
		s_last_pause_log = elapsed;
		ProbeLog("VM paused heartbeat: seconds=%.1f EE_PC=%08x IOP_PC=%08x vsyncq=%d\n",
			elapsed, cpuRegs.pc, psxRegs.pc, MTGS::GetCurrentVsyncQueueSize());
		PS4ProbeLogger::LogStatus();
	}
	OrbisPadData buttons{};
	bool pad_read = false;
	if (s_pad >= 0)
	{
		// (AI-assisted) With full diagnostics the CPU sampler signals this thread; keep that off the pad read,
		// retry a failed read once, and keep the last good state for up to 0.25 s, so a single failed read no
		// longer releases every held button (L2/R2 included) for a moment.
		PS4CPUSampler::SignalBlock no_sampling;
		pad_read = scePadReadState(s_pad, &buttons) == 0 && buttons.connected;
		if (!pad_read)
		{
			s_pad_read_retries++;
			buttons = {};
			pad_read = scePadReadState(s_pad, &buttons) == 0 && buttons.connected;
		}
	}
	if (pad_read)
	{
		s_last_good_pad = buttons;
		s_last_good_pad_time = elapsed;
	}
	else if (s_last_good_pad_time >= 0.0 && elapsed - s_last_good_pad_time < 0.25)
	{
		s_pad_read_failures++;
		buttons = s_last_good_pad;
		pad_read = true;
	}
	else
	{
		if (s_pad >= 0)
			s_pad_read_failures++;
		buttons = {};
	}
	const u32 raw = buttons.buttons;
	const u32 pressed = raw & ~s_previous_host_buttons;
	s_previous_host_buttons = raw;
	s_blocked_pad_buttons &= raw;
	constexpr u32 menu_chord = ORBIS_PAD_BUTTON_L3 | ORBIS_PAD_BUTTON_R3;
	const bool chord_edge = (raw & menu_chord) == menu_chord && !s_menu_chord_latched;
	const bool analog_left = pad_read && buttons.leftStick.x < 72;
	const bool analog_right = pad_read && buttons.leftStick.x > 184;
	const bool analog_up = pad_read && buttons.leftStick.y < 72;
	const bool analog_down = pad_read && buttons.leftStick.y > 184;
	if ((raw & menu_chord) == 0)
		s_menu_chord_latched = false;
	else if (chord_edge)
		s_menu_chord_latched = true;

	// (AI-assisted) Keep raw edges separate from guest buttons. Release all guest
	// controls on pause; consume held menu buttons until released on resume.
	const bool menu_was_open = s_game_menu_open;
	if (chord_edge && !s_game_menu_open && vm_state == VMState::Running)
	{
		s_game_menu_open = true;
		s_game_menu_selection = 0;
		s_game_menu_direction = 0;
		s_game_menu_next_repeat = elapsed;
	}
	if (!pad_read || s_game_menu_open || vm_state == VMState::Paused)
	{
		buttons = {};
		buttons.leftStick.x = buttons.leftStick.y = 128;
		buttons.rightStick.x = buttons.rightStick.y = 128;
	}
	else
		buttons.buttons &= ~s_blocked_pad_buttons;
	VMHostUpdateController(buttons);
	if (!menu_was_open && s_game_menu_open)
	{
		// (AI-assisted) Verbose bracket to isolate which pause step hangs. Needs proper testing.
		const auto pause_t0 = Common::Timer::GetCurrentValue();
		ProbeLog("pause chord: raw=%08x pressed=%08x vm_state=%d EE_PC=%08x IOP_PC=%08x vsyncq=%d\n",
			raw, pressed, static_cast<int>(vm_state), cpuRegs.pc, psxRegs.pc, MTGS::GetCurrentVsyncQueueSize());
		ProbeLog("pause step: SetPaused(true) begin\n");
		const auto setpause_t0 = Common::Timer::GetCurrentValue();
		if (s_verbose_diag)
		{
			// Diagnostic: try timed VU+GS drain, log on timeout instead of infinite hang.
			const bool vu_ok = true; // VMManager::SetPaused does vu1Thread.WaitVU internally; we bracket around full SetPaused
			if (!MTGS::TimedWaitGS(0, false, false, false))
			{
				// Probe: GS not idle before pause - this is informational, real drain is inside SetPaused
			}
			VMManager::SetPaused(true);
			(void)vu_ok;
		}
		else
		{
			VMManager::SetPaused(true);
		}
		ProbeLog("pause step: SetPaused done dur_ms=%.2f state=%d\n",
			Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - setpause_t0),
			static_cast<int>(VMManager::GetState()));
		ProbeLog("pause step: FlushPipelineCache queue begin vsyncq=%d\n", MTGS::GetCurrentVsyncQueueSize());
		MTGS::RunOnGSThread([]() {
			ProbeLog("GS: FlushPipelineCache begin\n");
			if (g_vulkan_shader_cache)
				g_vulkan_shader_cache->FlushPipelineCache();
			ProbeLog("GS: FlushPipelineCache end\n");
		});
		ProbeLog("pause step: ReadGameResolution begin\n");
		const auto readres_t0 = Common::Timer::GetCurrentValue();
		ReadGameResolution();
		ProbeLog("pause step: ReadGameResolution done dur_ms=%.2f vsyncq=%d\n",
			Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - readres_t0),
			MTGS::GetCurrentVsyncQueueSize());
		ProbeLog("pause step: PublishGameMenu begin\n");
		ResetQuickStateText();
		s_reset_armed = s_reset_request = false;
		PublishGameMenu();
		SessionSummary::Mark();
		ProbeLog("Emulator menu: opened with L3+R3 total_ms=%.2f verbose=%d\n",
			Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - pause_t0), s_verbose_diag ? 1 : 0);
		return;
	}
	if (!s_game_menu_open)
		return;
	// A quick save or load is queued: ignore the pad until the paused loop has run it.
	if (s_quick_state_request != QuickStateNone || s_reset_request)
		return;

	const bool cancel = (pressed & ORBIS_PAD_BUTTON_CIRCLE) != 0 || chord_edge;
	const bool confirm = (pressed & ORBIS_PAD_BUTTON_CROSS) != 0;
	const unsigned row = s_game_menu_selection;
	const bool adjustable_row = row == PS4GameMenu::InGameRowResolution || row == PS4GameMenu::InGameRowAspect ||
		row == PS4GameMenu::InGameRowOverlay;
	const bool quick_row = row == PS4GameMenu::InGameRowQuickSave || row == PS4GameMenu::InGameRowQuickLoad;
	const bool reset_row = row == PS4GameMenu::InGameRowReset;
#if defined(PCSX2_PS4_VM_BOOT_JIT)
	// Queue a VU1 recompiler snapshot from the paused menu's diagnostic action.
	// The MTVU worker takes it at the next program boundary; file I/O stays off
	// emulation threads and the session archiver picks up the completed dump.
	if (s_game_session && row == PS4GameMenu::InGameRowOverlay && (pressed & ORBIS_PAD_BUTTON_L1))
	{
		g_orbis_vu1_dump_request.store(1, std::memory_order_release);
		ProbeLog("VU1 dump requested from paused menu; captured at next VU1 program boundary\n");
		return;
	}
#endif
	if (cancel || (confirm && !adjustable_row && !quick_row && !reset_row))
	{
		s_game_menu_open = false;
		s_blocked_pad_buttons |= raw;
		PS4GameMenu::SetInGameMenu(false, 0);
		if (!cancel && row == PS4GameMenu::InGameRowMainMenu)
		{
			s_return_to_main_menu.store(true, std::memory_order_release);
			ProbeLog("VM stop request: return to main menu\n");
			VMManager::SetState(VMState::Stopping);
		}
		else if (!cancel && row == PS4GameMenu::InGameRowExit)
		{
			ProbeLog("VM stop request: exit application\n");
			VMManager::SetState(VMState::Stopping);
		}
		else
		{
			ProbeLog("Emulator menu: resume\n");
			VMManager::SetPaused(false);
		}
	}
	else
	{
		if (confirm && reset_row)
		{
			// First X arms it (the row turns red and says what is lost), the second one resets.
			if (s_reset_armed)
				s_reset_request = true;
			else
				s_reset_armed = true;
			ProbeLog("Game reset: %s\n", s_reset_request ? "confirmed" : "asked once, waiting for a second X");
			PublishGameMenu();
			s_game_menu_direction = 0;
			return;
		}
		if (confirm && quick_row)
		{
			QueueQuickState(row == PS4GameMenu::InGameRowQuickSave ? QuickStateSave : QuickStateLoad);
			s_game_menu_direction = 0;
			return;
		}
		if (confirm && row == PS4GameMenu::InGameRowOverlay)
		{
			s_game_show_performance_overlay = !s_game_show_performance_overlay;
			ApplyPerformanceOverlay();
			PublishGameMenu();
			s_game_menu_direction = 0;
			return;
		}
		u32 navigation = 0;
		if (raw & ORBIS_PAD_BUTTON_UP || analog_up)
			navigation = ORBIS_PAD_BUTTON_UP;
		else if (raw & ORBIS_PAD_BUTTON_DOWN || analog_down)
			navigation = ORBIS_PAD_BUTTON_DOWN;
		else if (raw & ORBIS_PAD_BUTTON_LEFT || analog_left)
			navigation = ORBIS_PAD_BUTTON_LEFT;
		else if (raw & ORBIS_PAD_BUTTON_RIGHT || analog_right)
			navigation = ORBIS_PAD_BUTTON_RIGHT;
		if (navigation && (navigation != s_game_menu_direction || elapsed >= s_game_menu_next_repeat))
		{
			s_game_menu_next_repeat = elapsed + (navigation == s_game_menu_direction ? 0.12 : 0.35);
			if (navigation == ORBIS_PAD_BUTTON_UP || navigation == ORBIS_PAD_BUTTON_DOWN)
				s_reset_armed = false;
			if (navigation == ORBIS_PAD_BUTTON_UP)
				s_game_menu_selection = s_game_menu_selection == 0 ? PS4GameMenu::InGameRowCount - 1 : s_game_menu_selection - 1;
			else if (navigation == ORBIS_PAD_BUTTON_DOWN)
				s_game_menu_selection = (s_game_menu_selection + 1) % PS4GameMenu::InGameRowCount;
			else if (quick_row)
			{
				// Left/Right choose the quick save slot (shared by both rows); the lines under them follow it.
				const unsigned count = PS4GameMenu::InGameQuickSlots;
				s_quick_slot = navigation == ORBIS_PAD_BUTTON_LEFT ? (s_quick_slot + count - 2) % count + 1 : s_quick_slot % count + 1;
				s_quick_save_line.clear();
				s_quick_save_tone = PS4GameMenu::InGameToneNormal;
				DescribeQuickStateFile();
				PublishQuickStateText();
			}
			else if (adjustable_row)
			{
				const int delta = navigation == ORBIS_PAD_BUTTON_LEFT ? -1 : 1;
				if (row == PS4GameMenu::InGameRowResolution)
				{
					const unsigned requested = static_cast<unsigned>(std::clamp(static_cast<int>(s_game_upscale) + delta,
						1, static_cast<int>(s_max_game_upscale)));
					if (requested != s_game_upscale)
					{
						EmuConfig.GS.UpscaleMultiplier = static_cast<float>(requested);
						MTGS::ApplySettings();
						ReadGameResolution();
						EmuConfig.GS.UpscaleMultiplier = static_cast<float>(s_game_upscale);
						ProbeLog("Internal resolution: requested=%ux applied=%ux menu_limit=%ux (session only)\n",
							requested, s_game_upscale, s_max_game_upscale);
					}
				}
				else if (row == PS4GameMenu::InGameRowAspect)
				{
					s_game_aspect = static_cast<unsigned>((static_cast<int>(s_game_aspect) + delta + 5) % 5);
					ApplyGameAspect(s_game_aspect);
					ProbeLog("Aspect ratio: index=%u (session only)\n", s_game_aspect);
				}
				else if (delta != 0)
				{
					s_game_show_performance_overlay = !s_game_show_performance_overlay;
					ApplyPerformanceOverlay();
				}
			}
			PublishGameMenu();
		}
		s_game_menu_direction = navigation;
	}
}

static void PrepareEmulatorFolders(SettingsInterface& settings)
{
	// (AI-assisted) Initialize the same paths before the launcher and the VM.
	// Settings must be absolute before LoadConfig derives its debugger paths.
	EmuFolders::AppRoot = "/app0";
	EmuFolders::DataRoot = "/data/PPsuperIA2";
	EmuFolders::Resources = "/app0/resources";
	EmuFolders::Settings = "/data/PPsuperIA2/inis";
	EmuFolders::LoadConfig(settings);
	EmuFolders::Bios = "/data/PPsuperIA2/bios";
	EmuFolders::Logs = "/data/PPsuperIA2/logs";
	EmuFolders::Cache = "/data/PPsuperIA2/cache/vm-boot";
	const char* paths[] = {
		EmuFolders::DataRoot.c_str(), EmuFolders::Settings.c_str(),
		EmuFolders::Bios.c_str(), "/data/PPsuperIA2/roms",
		EmuFolders::MemoryCards.c_str(), EmuFolders::Savestates.c_str(),
		EmuFolders::Snapshots.c_str(), EmuFolders::Logs.c_str(),
		EmuFolders::Cheats.c_str(), EmuFolders::Patches.c_str(),
		EmuFolders::Covers.c_str(), EmuFolders::GameSettings.c_str(),
		EmuFolders::UserResources.c_str(), EmuFolders::Cache.c_str(),
		EmuFolders::Textures.c_str(), EmuFolders::InputProfiles.c_str(),
		EmuFolders::Videos.c_str(), EmuFolders::DebuggerLayouts.c_str(),
		EmuFolders::DebuggerSettings.c_str()};
	for (const char* path : paths)
	{
		Error error;
		if (FileSystem::CreateDirectoryPath(path, true, &error))
			ProbeLog("Emulator directory ready: %s\n", path);
		else
			ProbeLog("Emulator directory FAILED: %s: %s\n", path, error.GetDescription().c_str());
	}
}

// (fork) Re-read the launcher Settings markers after the game menu closes, so a
// change made in Settings applies to the game started now. Fastmem stays as set
// before CPUThreadInitialize (its VTLB mappings already exist).
// (fork) Bee Movie Game (PAL, SLES-55016): no car engine or horn sounds. Every sound
// object in the game's data keeps its base volume in dB, and the game itself uses
// -96 dB for sounds it silences. With the patch "Sonido: sin motores de coches" on,
// the disc reader rewrites the base volume of the engine loops (traffic and player
// cars, scooter, race cars, drifts) and of the horns to -96 dB as the sectors are
// read. Each value is checked against the original and against the 0x3ed record
// tag 0x14 bytes before it, so another disc or version is never touched.
namespace BeeCarMute
{
	constexpr const char* Serial = "SLES-55016";
	constexpr const char* PatchName = "Sonido: sin motores de coches";
	struct Fix
	{
		u32 offset; // byte offset of the volume in the disc image
		u32 original;
		const char* name;
	};
	constexpr Fix Fixes[] = {
		{49261920, 0xc1900000, "CarIdle"},
		{49262276, 0xc0800000, "BeeHiveCar_Drift_Lp"},
		{49262744, 0xc1180000, "Beehivescooter01_Lp"},
		{49264872, 0xc2480000, "BeeHiveCar02_Lp"},
		{49266900, 0xc1500000, "HiveCar01_Lp"},
		{49267256, 0xc1100000, "HiveCar02_Lp"},
		{49267612, 0xc1500000, "HiveCar03_Lp"},
		{49267968, 0xc1c80000, "BonusCar03_Lp"},
		{49268324, 0xc1500000, "BonusCar04_Lp"},
		{49268680, 0xc1b80000, "BonusCar05_Lp"},
		{49269036, 0xc1600000, "HiveCar04_Lp"},
		{49269392, 0xc1a80000, "HiveCar05_Lp"},
		{49269748, 0xc0c00000, "HiveCab_Lp"},
		{49270104, 0xc1a00000, "honexCar_Lp"},
		{49270460, 0xc1ac0000, "BonusCar02_Lp"},
		{49270816, 0xc1900000, "BonusCar01_Lp"},
		{49271512, 0x00000000, "Npc_honexCar_Lp"},
		{49271868, 0xc0c00000, "Npc_HiveCar05_Lp"},
		{49272224, 0xc0800000, "Npc_HiveCar04_Lp"},
		{49272580, 0xc0900000, "Npc_HiveCar03_Lp"},
		{49272936, 0xbfc00000, "Npc_HiveCar02_Lp"},
		{49273292, 0xc0400000, "Npc_HiveCar01_Lp"},
		{49273648, 0xc0a00000, "Npc_HiveCab_Lp"},
		{49274004, 0xc1200000, "RaceCar01"},
		{49274360, 0xc1200000, "RaceCar02"},
		{49274716, 0xc1980000, "HiveSuperCab_Lp"},
		{49275072, 0x00000000, "Horn_HiveCar01"},
		{49275412, 0x00000000, "Horn_HiveCar02"},
		{49275752, 0x00000000, "Horn_HiveCar03"},
		{49276092, 0x00000000, "Horn_HiveCar04"},
		{49276432, 0x00000000, "Horn_HiveCar05"},
		{49276772, 0x00000000, "Horn_BonusCar01"},
		{49277112, 0x00000000, "Horn_BonusCar02"},
		{49277452, 0x00000000, "Horn_BonusCar03"},
		{49277792, 0x00000000, "Horn_BonusCar04"},
		{49278132, 0x00000000, "Horn_BonusCar05"},
		{69596652, 0xc1200000, "BeeUnderCar_Lp"},
		{69599032, 0x00000000, "RainCarEngine_3D_Lp"},
		{208582344, 0x00000000, "Race_Npc_Car_Drift_3D_Lp"},
		{336736704, 0xc0200000, "Random_CityHornAmb"},
		{343362268, 0xc0200000, "Random_CityHornAmb"},
	};
	constexpr u32 Silent = 0xc2c00000; // -96.0f

	// (AI-assisted) The volume change above did not silence them for good: the car code sets the volume of the
	// engine loops itself. So the patch also blanks the sounds: the PS-ADPCM data of the engine, drift, scooter and
	// horn samples (sample chunks: tag 0x26, then "PS2S", data size, pitch, rate, then the data), in all the level
	// packs that have them. In every 16-byte block the predictor/shift byte and the 14 data bytes become 0 and the
	// flags byte (loop start/end) is kept, so the voices still loop exactly as before, but play silence. A sample is
	// only touched after its "PS2S" header was read with the expected size, and only sectors that look like
	// PS-ADPCM. Found by scanning DATA.DAT of SLES-55016 (sound definition -> sample id -> sample chunk).
	struct Sample
	{
		u32 data; // byte offset of the ADPCM data in the disc image
		u32 size;
		const char* name;
	};
	constexpr Sample Samples[] = {
		{60786040u, 70528u, "Car_Drift_Lp01"},
		{60856704u, 64512u, "BeeHiveCar_Drift_Lp01"},
		{60921352u, 19392u, "Car_Drift_End01"},
		{60940880u, 11072u, "Car_Drift_In01"},
		{60952088u, 17408u, "CarEngine_Low"},
		{61033216u, 12608u, "Horn01"},
		{61045960u, 11008u, "Horn02"},
		{61057104u, 21120u, "Horn03"},
		{61337512u, 15680u, "BonusCar03_Lp"},
		{61353328u, 12480u, "BonusCar05"},
		{61365944u, 22592u, "BonusCar04"},
		{61388672u, 11456u, "BonusCar02"},
		{61400264u, 16512u, "BonusCar01"},
		{61416912u, 25920u, "HonexCar01"},
		{61442968u, 27392u, "HiveCar05"},
		{61470496u, 37632u, "HiveCar04"},
		{61508264u, 23744u, "HiveCar02"},
		{61532144u, 11072u, "HiveCar01"},
		{61543352u, 9152u, "CabCar"},
		{61552640u, 17280u, "BeehiveScooter_End"},
		{61570056u, 9984u, "BeehiveScooter_Lp"},
		{61580176u, 14400u, "BeehiveScooter_Start"},
		{61599968u, 9152u, "HiveCar03"},
		{72466464u, 23744u, "HiveCar02 (rain level)"},
	};
	constexpr u32 SampleMagic = 0x53325350; // "PS2S"
	enum class SampleState : u8
	{
		NotRead,
		HeaderVerified,
		Silenced,
		HeaderMismatch,
	};
	static std::atomic<u8> s_sample_state[std::size(Samples)]{};
	static std::atomic<u32> s_sample_sectors{0};
	static std::atomic<u32> s_sample_rejected{0};

	static void SampleHook(u8* buffer, u64 begin, u64 end, bool mute)
	{
		if (end <= Samples[0].data - 16 || begin >= std::end(Samples)[-1].data + std::end(Samples)[-1].size)
			return;
		for (size_t i = 0; i < std::size(Samples); ++i)
		{
			const Sample& sample = Samples[i];
			std::atomic<u8>& state = s_sample_state[i];
			const u64 header = static_cast<u64>(sample.data) - 16;
			if (header >= begin && header + 16 <= end)
			{
				u32 magic, size;
				std::memcpy(&magic, buffer + (header - begin), sizeof(magic));
				std::memcpy(&size, buffer + (header - begin) + 4, sizeof(size));
				if (magic != SampleMagic || size != sample.size)
					state.store(static_cast<u8>(SampleState::HeaderMismatch), std::memory_order_relaxed);
				else if (state.load(std::memory_order_relaxed) != static_cast<u8>(SampleState::Silenced))
					state.store(static_cast<u8>(SampleState::HeaderVerified), std::memory_order_relaxed);
			}
			const u64 from = std::max<u64>(begin, sample.data);
			const u64 to = std::min<u64>(end, static_cast<u64>(sample.data) + sample.size);
			if (!mute || from >= to)
				continue;
			const u8 seen = state.load(std::memory_order_relaxed);
			bool plausible = seen == static_cast<u8>(SampleState::HeaderVerified) || seen == static_cast<u8>(SampleState::Silenced);
			for (u64 pos = from; pos < to && plausible; ++pos)
			{
				const u8 value = buffer[pos - begin];
				const u64 block_byte = (pos - sample.data) & 15;
				if (block_byte == 0)
					plausible = (value >> 4) <= 4 && (value & 15) <= 12; // predictor 0-4, shift 0-12
				else if (block_byte == 1)
					plausible = value <= 7; // end / repeat / loop start flags
			}
			if (!plausible)
			{
				const u32 rejected = s_sample_rejected.fetch_add(1, std::memory_order_relaxed) + 1;
				if (rejected <= 16)
					ProbeLog("Bee Movie: car sample left as is: %s (header %s, sector at disc offset %llu)\n", sample.name,
						seen == static_cast<u8>(SampleState::NotRead) ? "not read yet" :
						seen == static_cast<u8>(SampleState::HeaderMismatch) ? "different" : "ok, data not ADPCM",
						static_cast<unsigned long long>(begin));
				continue;
			}
			for (u64 pos = from; pos < to; ++pos)
				if (((pos - sample.data) & 15) != 1)
					buffer[pos - begin] = 0;
			s_sample_sectors.fetch_add(1, std::memory_order_relaxed);
			if (state.exchange(static_cast<u8>(SampleState::Silenced), std::memory_order_relaxed) != static_cast<u8>(SampleState::Silenced))
				ProbeLog("Bee Movie: car sample silenced: %s (disc offset %u, %u bytes)\n", sample.name, sample.data, sample.size);
		}
	}
	enum class AuditState : u8
	{
		NotRead,
		Matched,
		Applied,
		WrongTag,
		WrongVolume,
	};
	static std::atomic<u8> s_audit[std::size(Fixes)]{};
	static std::atomic<u32> s_matched{0};
	static std::atomic<u32> s_unique_matched{0};
	static std::atomic<u32> s_applied{0};
	static std::atomic<u32> s_unique_applied{0};

	static void ResetAudit()
	{
		s_matched.store(0, std::memory_order_relaxed);
		s_unique_matched.store(0, std::memory_order_relaxed);
		s_applied.store(0, std::memory_order_relaxed);
		s_unique_applied.store(0, std::memory_order_relaxed);
		for (std::atomic<u8>& state : s_audit)
			state.store(static_cast<u8>(AuditState::NotRead), std::memory_order_relaxed);
		s_sample_sectors.store(0, std::memory_order_relaxed);
		s_sample_rejected.store(0, std::memory_order_relaxed);
		for (std::atomic<u8>& state : s_sample_state)
			state.store(static_cast<u8>(SampleState::NotRead), std::memory_order_relaxed);
	}

	static void RecordMismatch(size_t index, AuditState state)
	{
		u8 expected = static_cast<u8>(AuditState::NotRead);
		s_audit[index].compare_exchange_strong(expected, static_cast<u8>(state), std::memory_order_relaxed);
	}

	static void Hook(u8* buffer, u32 lsn, bool mute)
	{
		const u64 begin = static_cast<u64>(lsn) * 2048;
		const u64 end = begin + 2048;
		SampleHook(buffer, begin, end, mute);
		if (end <= Fixes[0].offset || begin > std::end(Fixes)[-1].offset)
			return;
		const Fix* fix = std::lower_bound(std::begin(Fixes), std::end(Fixes), begin,
			[](const Fix& f, u64 value) { return f.offset < value; });
		for (; fix != std::end(Fixes) && fix->offset < end; ++fix)
		{
			const size_t index = static_cast<size_t>(fix - std::begin(Fixes));
			const u32 pos = static_cast<u32>(fix->offset - begin);
			u32 value, tag = 0x3ed;
			std::memcpy(&value, buffer + pos, sizeof(value));
			if (pos >= 0x14)
				std::memcpy(&tag, buffer + pos - 0x14, sizeof(tag));
			if (tag != 0x3ed)
			{
				RecordMismatch(index, AuditState::WrongTag);
				continue;
			}
			if (value != fix->original)
			{
				RecordMismatch(index, AuditState::WrongVolume);
				continue;
			}
			const AuditState result = mute ? AuditState::Applied : AuditState::Matched;
			const u8 prior = s_audit[index].exchange(static_cast<u8>(result), std::memory_order_relaxed);
			if (prior != static_cast<u8>(AuditState::Matched) && prior != static_cast<u8>(AuditState::Applied))
				s_unique_matched.fetch_add(1, std::memory_order_relaxed);
			const u32 matches = s_matched.fetch_add(1, std::memory_order_relaxed) + 1;
			if (mute)
			{
				std::memcpy(buffer + pos, &Silent, sizeof(Silent));
				const u32 mutations = s_applied.fetch_add(1, std::memory_order_relaxed) + 1;
				if (prior != static_cast<u8>(AuditState::Applied))
					s_unique_applied.fetch_add(1, std::memory_order_relaxed);
				if (mutations <= 128)
					ProbeLog("Bee Movie: car sound muted: %s (disc offset %u, applied %u)\n", fix->name, fix->offset, mutations);
			}
			else if (matches <= 128)
			{
				ProbeLog("Bee Movie: car sound verified (read-only): %s (disc offset %u, match %u)\n",
					fix->name, fix->offset, matches);
			}
		}
	}

	static void LogAudit()
	{
		u32 not_read = 0, wrong_tag = 0, wrong_volume = 0;
		for (size_t i = 0; i < std::size(Fixes); ++i)
		{
			switch (static_cast<AuditState>(s_audit[i].load(std::memory_order_relaxed)))
			{
				case AuditState::NotRead: ++not_read; break;
				case AuditState::Matched: break;
				case AuditState::WrongTag: ++wrong_tag; break;
				case AuditState::WrongVolume: ++wrong_volume; break;
				case AuditState::Applied: break;
			}
		}
		ProbeLog("Bee Movie: car sound audit candidates=%zu unique_verified=%u matches=%u uniquely_muted=%u mutations=%u not_read=%u wrong_tag=%u wrong_volume=%u\n",
			std::size(Fixes), s_unique_matched.load(std::memory_order_relaxed),
			s_matched.load(std::memory_order_relaxed), s_unique_applied.load(std::memory_order_relaxed),
			s_applied.load(std::memory_order_relaxed), not_read, wrong_tag, wrong_volume);
		u32 samples_read = 0, samples_silenced = 0, samples_mismatch = 0;
		for (const std::atomic<u8>& state : s_sample_state)
		{
			const SampleState value = static_cast<SampleState>(state.load(std::memory_order_relaxed));
			samples_read += value != SampleState::NotRead;
			samples_silenced += value == SampleState::Silenced;
			samples_mismatch += value == SampleState::HeaderMismatch;
		}
		ProbeLog("Bee Movie: car samples=%zu read=%u silenced=%u header_mismatch=%u sectors_blanked=%u sectors_left=%u\n",
			std::size(Samples), samples_read, samples_silenced, samples_mismatch,
			s_sample_sectors.load(std::memory_order_relaxed), s_sample_rejected.load(std::memory_order_relaxed));
		for (size_t i = 0; i < std::size(Fixes); ++i)
		{
			const AuditState state = static_cast<AuditState>(s_audit[i].load(std::memory_order_relaxed));
			if (state == AuditState::Matched || state == AuditState::Applied)
				continue;
			const char* result = state == AuditState::NotRead ? "not read" :
			                     state == AuditState::WrongTag ? "tag mismatch" : "volume mismatch";
			ProbeLog("Bee Movie: sound audit: %s offset=%u outcome=%s\n", Fixes[i].name, Fixes[i].offset, result);
		}
	}
} // namespace BeeCarMute

// (fork) Which parts of the disc a game reads, and when: contiguous runs of 256 KB
// or more are logged when the next non-contiguous read starts, so the log shows
// level loads, streamed videos and audio next to the performance lines.
namespace DiscReadLog
{
	static bool s_bee_car_sound_audit = false;
	static bool s_bee_car_mute = false;
	static bool s_log_short_reads = false;
	static u32 s_first = 0, s_next = 0, s_sectors = 0;

	static void Flush()
	{
		if (s_sectors >= 128 || (s_log_short_reads && s_sectors))
			ProbeLog("Disc read: %.2f-%.2f MB (%u KB, sectors %u-%u)\n", s_first * 2048.0 / 1048576.0,
				(s_first + s_sectors) * 2048.0 / 1048576.0, s_sectors * 2, s_first, s_first + s_sectors - 1);
		s_sectors = 0;
	}

	static void Hook(u8* buffer, u32 lsn)
	{
		if (s_sectors == 0 || lsn != s_next)
		{
			// Repeated reads of the same sector (retries, buffered re-reads) do not split a run.
			if (s_sectors != 0 && lsn == s_next - 1)
				return s_bee_car_sound_audit ? BeeCarMute::Hook(buffer, lsn, s_bee_car_mute) : void();
			Flush();
			s_first = lsn;
		}
		s_next = lsn + 1;
		++s_sectors;
		if (s_bee_car_sound_audit)
			BeeCarMute::Hook(buffer, lsn, s_bee_car_mute);
	}
} // namespace DiscReadLog

static void ApplyLauncherSettings(SettingsInterface* settings, bool& fast_boot)
{
	int ee_cycle_rate = -1;
	if (access("/data/PPsuperIA2/vm-ee-cycle-normal", F_OK) == 0)
		ee_cycle_rate = 0;
	else if (access("/data/PPsuperIA2/vm-ee-cycle-minimum", F_OK) == 0)
		ee_cycle_rate = -3;
	else if (access("/data/PPsuperIA2/vm-ee-cycle-underclock", F_OK) == 0)
		ee_cycle_rate = -2;
	settings->SetIntValue("EmuCore/Speedhacks", "EECycleRate", ee_cycle_rate);
	const int ee_cycle_skip = access("/data/PPsuperIA2/vm-ee-cycle-skip3", F_OK) == 0 ? 3 :
	                          access("/data/PPsuperIA2/vm-ee-cycle-skip2", F_OK) == 0 ? 2 :
	                          access("/data/PPsuperIA2/vm-ee-cycle-skip", F_OK) == 0 ? 1 : 0;
	settings->SetIntValue("EmuCore/Speedhacks", "EECycleSkip", ee_cycle_skip);
	const bool fast_cdvd = access("/data/PPsuperIA2/vm-fast-cdvd", F_OK) == 0 &&
	                       access("/data/PPsuperIA2/vm-no-fast-cdvd", F_OK) != 0;
	settings->SetBoolValue("EmuCore/Speedhacks", "fastCDVD", fast_cdvd);
	fast_boot = access("/data/PPsuperIA2/vm-no-fast-boot", F_OK) != 0;
	settings->SetBoolValue("EmuCore", "EnableFastBoot", fast_boot);
	settings->SetBoolValue("EmuCore", "EnableFastBootFastForward", fast_boot);
	const bool audio_enabled = access("/data/PPsuperIA2/vm-no-audio", F_OK) != 0;
	settings->SetStringValue("SPU2/Output", "Backend", audio_enabled ? "Cubeb" : "Null");
	// GPU readbacks stall the EE thread while the GPU finishes; unsynchronized or
	// disabled readbacks trade some effects for fewer hitches.
	const int download_mode = access("/data/PPsuperIA2/vm-gpu-readback-off", F_OK) == 0 ?
	                              static_cast<int>(GSHardwareDownloadMode::Disabled) :
	                          access("/data/PPsuperIA2/vm-gpu-readback-unsync", F_OK) == 0 ?
	                              static_cast<int>(GSHardwareDownloadMode::Unsynchronized) : -1;
	if (download_mode >= 0)
		settings->SetIntValue("EmuCore/GS", "HWDownloadMode", download_mode);
	else
		settings->DeleteValue("EmuCore/GS", "HWDownloadMode");
	const bool minimum_blending = access("/data/PPsuperIA2/vm-blend-minimum", F_OK) == 0;
	if (minimum_blending)
		settings->SetIntValue("EmuCore/GS", "accurate_blending_unit", static_cast<int>(AccBlendLevel::Minimum));
	else
		settings->DeleteValue("EmuCore/GS", "accurate_blending_unit");
	// Fast math: no overflow/underflow clamping in the EE FPU and VU recompilers,
	// like PCSX2's "None" clamping mode. Fewer instructions per FPU/VU op.
	const bool fast_math = access("/data/PPsuperIA2/vm-fast-math", F_OK) == 0;
	for (const char* key : {"vu0Overflow", "vu0ExtraOverflow", "vu0SignOverflow", "vu0Underflow", "vu1Overflow",
			 "vu1ExtraOverflow", "vu1SignOverflow", "vu1Underflow", "fpuOverflow", "fpuExtraOverflow", "fpuFullMode"})
	{
		// Only VU1 (the 3D geometry): its clamps cost two instructions per result, and VU1 is what
		// holds Bee Movie's city back. The EE FPU and VU0 run game logic and sound and stay exact.
		if (fast_math && std::strncmp(key, "vu1", 3) == 0)
			settings->SetBoolValue("EmuCore/CPU/Recompiler", key, false);
		else
			settings->DeleteValue("EmuCore/CPU/Recompiler", key);
	}
	// Cheats and patches enabled for this game in the launcher's Trucos view
	// (game-settings/SERIAL.cheats: "C|name" = cheat, "P|name" = patch).
	std::vector<std::string> enabled_cheats, enabled_patches;
	std::string game_serial;
	{
		const auto read_line = [](FILE* file, std::string& out) {
			char line[512];
			if (!std::fgets(line, sizeof(line), file))
				return false;
			out = line;
			while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
				out.pop_back();
			return true;
		};
		std::string serial;
		if (FILE* file = std::fopen("/data/PPsuperIA2/game-settings/current.txt", "rb"))
		{
			read_line(file, serial);
			std::fclose(file);
		}
		FILE* file = serial.empty() ? nullptr : std::fopen(("/data/PPsuperIA2/game-settings/" + serial + ".cheats").c_str(), "rb");
		for (std::string line; file && read_line(file, line);)
		{
			if (line.size() > 2 && line[1] == '|')
				(line[0] == 'P' ? enabled_patches : enabled_cheats).push_back(line.substr(2));
		}
		if (file)
			std::fclose(file);
		game_serial = serial;
	}
	PS4EECycleSkip::respect_event_deadline = game_serial == "SLES-55016" && ee_cycle_skip == 1;
	PS4EECycleSkip::limited_skips = PS4EECycleSkip::withheld_cycles = 0;
	const bool bee_car_sound_audit = game_serial == BeeCarMute::Serial;
	const bool bee_car_mute = bee_car_sound_audit &&
		std::find(enabled_patches.begin(), enabled_patches.end(), BeeCarMute::PatchName) != enabled_patches.end();
	if (bee_car_sound_audit)
		BeeCarMute::ResetAudit();
	DiscReadLog::s_log_short_reads = PS4SessionLogs::FullDiagnostics();
	DiscReadLog::s_bee_car_sound_audit = bee_car_sound_audit;
	DiscReadLog::s_bee_car_mute = bee_car_mute;
	g_ps4_disc_read_hook = DiscReadLog::Hook;
	settings->SetBoolValue("EmuCore", "EnableCheats", !enabled_cheats.empty());
	if (enabled_cheats.empty())
		settings->DeleteValue("Cheats", "Enable");
	else
		settings->SetStringList("Cheats", "Enable", enabled_cheats);
	if (enabled_patches.empty())
		settings->DeleteValue("Patches", "Enable");
	else
		settings->SetStringList("Patches", "Enable", enabled_patches);
#if defined(PCSX2_PS4_VM_BOOT_JIT)
	g_ps4_skip_smc_checks = access("/data/PPsuperIA2/vm-skip-smc", F_OK) == 0;
	// (AI-assisted) The per-game options are on disk only now that the library has loaded the chosen game's
	// settings: read at start-up only (PKG-84 to 86), "JIT rápido: Seguro" and "Atajos del kernel" came from the
	// game played before.
	g_ps4_smc_page_protect = !g_ps4_skip_smc_checks && access("/data/PPsuperIA2/vm-smc-pages", F_OK) == 0;
	{
		const bool shortcuts = access("/data/PPsuperIA2/vm-no-kernel-hle", F_OK) != 0;
		g_ps4_yield_ff = shortcuts;
		g_orbis_hle_tid.store(shortcuts ? 1 : 0, std::memory_order_relaxed);
		g_orbis_eret_fast.store(shortcuts ? 1 : 0, std::memory_order_relaxed);
		ProbeLog("Per-game EE options: JIT rápido %s, atajos del kernel %s\n",
			g_ps4_skip_smc_checks ? "máximo" : g_ps4_smc_page_protect ? "seguro" : "no", shortcuts ? "sí" : "no");
	}
	g_ps4_bytecopy_fusion = g_ps4_skip_smc_checks && access("/data/PPsuperIA2/vm-no-bytecopy-fusion", F_OK) != 0;
	// Off by default since memory card saves started failing after it was added (PKG-35);
	// /data/PPsuperIA2/vm-bytefill-fusion switches it back on.
	g_ps4_bytefill_fusion = access("/data/PPsuperIA2/vm-bytefill-fusion", F_OK) == 0;
#endif
	{
		// (AI-assisted) "Saltar fotogramas" (ps4/core/GSFrameSkipPS4.cpp), per game.
		const int frameskip = access("/data/PPsuperIA2/vm-gs-frameskip-max", F_OK) == 0 ? PS4GSFrameSkip::AutoMax :
		                      access("/data/PPsuperIA2/vm-gs-frameskip-half", F_OK) == 0 ? PS4GSFrameSkip::Half :
		                      access("/data/PPsuperIA2/vm-gs-frameskip-auto", F_OK) == 0 ? PS4GSFrameSkip::Auto :
		                                                                              PS4GSFrameSkip::Off;
		PS4GSFrameSkip::Reset();
		PS4GSFrameSkip::mode.store(frameskip, std::memory_order_relaxed);
		ProbeLog("GS frame skip: %s (Saltar fotogramas)\n",
			frameskip == PS4GSFrameSkip::AutoMax ? "auto máximo" : frameskip == PS4GSFrameSkip::Half ? "1 de cada 2" :
			frameskip == PS4GSFrameSkip::Auto ? "auto" : "no");
		// (AI-assisted) "Agrupar dibujos": draws that alternate between a few states are kept in separate
		// buffers and drawn together instead of one by one (upstream's draw buffering; the game database
		// still turns it on for the games it lists).
		using PS4GSProfile::EffectFilter;
		const EffectFilter filter = access("/data/PPsuperIA2/vm-filter-glows-reflections", F_OK) == 0 ? EffectFilter::GlowsAndReflections :
			access("/data/PPsuperIA2/vm-reduce-particles", F_OK) == 0 ? EffectFilter::Particles : EffectFilter::Off;
		PS4GSProfile::effect_filter.store(filter, std::memory_order_relaxed);
		ProbeLog("GS effect filter: %s\n", filter == EffectFilter::Off ? "off" :
			filter == EffectFilter::Particles ? "particles" : "particles, glows and reflections");
		g_ps4_draw_buffering = access("/data/PPsuperIA2/vm-gs-draw-buffering", F_OK) == 0;
		// (AI-assisted) "Mezcla dinámica" (GSDeviceVK::BindDrawPipeline), per game; the device is made before the
		// game's settings load, so the choice is read per draw. Off by default: in Bee Movie (PKG-101) the
		// pipeline still changed on 96% of draws with it on.
		{
			const bool dyn_blend = access("/data/PPsuperIA2/vm-dyn-blend", F_OK) == 0;
			g_ps4_dyn_blend.store(dyn_blend, std::memory_order_relaxed);
			ProbeLog("GS dynamic blend: %s (Mezcla dinámica)\n", dyn_blend ? "on" : "off");
		}
		// (AI-assisted) "Dibujo en paralelo" (ps4/core/VKWorkerPS4.cpp), per game: takes effect at the next
		// command buffer submitted.
		{
			const bool vk_worker = access("/data/PPsuperIA2/vm-vk-worker", F_OK) == 0;
			PS4VKWorker::requested.store(vk_worker, std::memory_order_relaxed);
			ProbeLog("GS Vulkan worker: %s (Dibujo en paralelo)\n", vk_worker ? "requested" : "off");
		}
		PS4GSProfile::drawbuf_kept = PS4GSProfile::drawbuf_flushed = 0;
		ProbeLog("GS draw buffering: %s (Agrupar dibujos)\n", g_ps4_draw_buffering ? "on" : "off (game database may still enable it)");
	}
	VMManager::ApplySettings();
	ProbeLog("Launcher settings applied: EE rate=%d skip=%d fastCDVD=%d fastBoot=%d audio=%d readback=%d minBlend=%d fastMath=%d\n",
		ee_cycle_rate, ee_cycle_skip, fast_cdvd ? 1 : 0, fast_boot ? 1 : 0, audio_enabled ? 1 : 0, download_mode,
		minimum_blending ? 1 : 0, fast_math ? 1 : 0);
	for (const std::string& name : enabled_cheats)
		ProbeLog("Launcher cheat enabled: %s\n", name.c_str());
	for (const std::string& name : enabled_patches)
		ProbeLog("Launcher patch enabled: %s\n", name.c_str());
	if (bee_car_sound_audit)
		ProbeLog("Bee Movie: car sound audit armed (%zu candidate records; %s; confirmed outcomes logged at shutdown)\n",
			std::size(BeeCarMute::Fixes), bee_car_mute ? "mute patch enabled" : "read-only; no audio data changed");
	SessionSummary::SetSettings(ee_cycle_rate, ee_cycle_skip, fast_cdvd, fast_boot, audio_enabled, download_mode,
		minimum_blending, fast_math, enabled_patches, enabled_cheats);
}

static void* RunVM(void*)
{
	PS4ThreadAffinity::PinCurrentThread("EE", 2);
	VMHostSetCPUThread();
	PS4ThreadCPUMetrics::Sample(PS4ThreadCPUMetrics::Role::EE);
	const bool ipu_profile_requested = access("/data/PPsuperIA2/vm-profile-ipu", F_OK) == 0 ||
	                                   access("/data/PPsuperIA2/vm-profile-perf", F_OK) == 0 ||
	                                   access("/data/PPsuperIA2/vm-profile-ee", F_OK) == 0 ||
	                                   access("/data/PPsuperIA2/vm-profile-gs", F_OK) == 0 ||
	                                   access("/data/PPsuperIA2/vm-ee-hotspots", F_OK) == 0 || s_verbose_diag;
	PS4IPUProfile::s_sampling.enabled = ipu_profile_requested &&
	                                    access("/data/PPsuperIA2/vm-no-ipu-profile", F_OK) != 0;
	PS4IPUProfile::s_access_sampling.enabled = PS4IPUProfile::s_sampling.enabled;
	ProbeLog("IPU profiling: %s (duration ratio 1/%u; accesses 1/1024; disable with /data/PPsuperIA2/vm-no-ipu-profile)\n",
		PS4IPUProfile::s_sampling.enabled ? "enabled by complete-diagnostics marker" : "disabled for performance",
		PS4IPUProfile::SAMPLE_WEIGHT);
	static MemorySettingsInterface settings_storage;
	static MemorySettingsInterface secrets_storage;
	auto* settings = &settings_storage;
	Host::Internal::SetBaseSettingsLayer(settings);
	Host::Internal::SetSecretsSettingsLayer(&secrets_storage);
	VMManager::SetDefaultSettings(*settings, true, true, false, false, false);
	// (AI-assisted) Fase 1: EE is 30-38ms bottleneck on Jaguar (Speed 48-55% in GTA/GoW FMV, GPU 1-2ms).
	// Default to mild underclock (-1 = 75% cycles) for headroom; exact cycle accuracy costs ~25%
	// EE time on this CPU. Original 100% stays via marker for sensitive titles. Needs proper testing.
	int ee_cycle_rate = -1;
	if (access("/data/PPsuperIA2/vm-ee-cycle-normal", F_OK) == 0)
		ee_cycle_rate = 0;
	else if (access("/data/PPsuperIA2/vm-ee-cycle-underclock", F_OK) == 0)
		ee_cycle_rate = -2;
	else if (access("/data/PPsuperIA2/vm-ee-cycle-mild", F_OK) == 0)
		ee_cycle_rate = -1;
	settings->SetIntValue("EmuCore/Speedhacks", "EECycleRate", ee_cycle_rate);
	// (AI-assisted) Fase 3-A reverted: EECycleSkip=1 gave -1.2pp on GoW FMV (32.8ms vs 31.4ms) and no gain on GTA.
	// Reverted to 0 (opt-in via /data/PPsuperIA2/vm-ee-cycle-skip only). Needs proper testing.
	int ee_cycle_skip = 0;
	if (access("/data/PPsuperIA2/vm-ee-cycle-skip2", F_OK) == 0)
		ee_cycle_skip = 2;
	else if (access("/data/PPsuperIA2/vm-ee-cycle-skip", F_OK) == 0)
		ee_cycle_skip = 1;
	settings->SetIntValue("EmuCore/Speedhacks", "EECycleSkip", ee_cycle_skip);
	ProbeLog("EE cycle profile requested: rate=%d skip=%d (underclock marker=%s, mild marker=%s, normal marker=%s, skip marker=%s)\n",
		ee_cycle_rate, ee_cycle_skip,
		access("/data/PPsuperIA2/vm-ee-cycle-underclock", F_OK) == 0 ? "present" : "absent",
		access("/data/PPsuperIA2/vm-ee-cycle-mild", F_OK) == 0 ? "present" : "absent",
		access("/data/PPsuperIA2/vm-ee-cycle-normal", F_OK) == 0 ? "present" : "absent",
		access("/data/PPsuperIA2/vm-ee-cycle-skip", F_OK) == 0 ? "present" : "absent");

	// (AI-assisted) Recommended speedhacks: vuFlagHack eliminates VU1 status flag overhead,
	// IntcStat and WaitLoop bypass guest idle loops. Keep normal disc timing by default.
	// Needs proper testing per game.
	settings->SetBoolValue("EmuCore/Speedhacks", "vuFlagHack", true);
	settings->SetBoolValue("EmuCore/Speedhacks", "IntcStat", true);
	settings->SetBoolValue("EmuCore/Speedhacks", "WaitLoop", true);
	const bool fast_cdvd = access("/data/PPsuperIA2/vm-fast-cdvd", F_OK) == 0 &&
	                       access("/data/PPsuperIA2/vm-no-fast-cdvd", F_OK) != 0;
	settings->SetBoolValue("EmuCore/Speedhacks", "fastCDVD", fast_cdvd);
	ProbeLog("CDVD timing: %s\n", fast_cdvd ? "accelerated by opt-in marker" : "normal (compatibility default)");
	// (AI-assisted) Let the backend choose the compiled renderer; on this PS4 build that is Vulkan.
	settings->SetIntValue("EmuCore/GS", "Renderer", static_cast<int>(GSRendererType::VK));
	settings->SetFloatValue("EmuCore/GS", "upscale_multiplier", 1.0f);
	const bool disable_shader_cache = access("/data/PPsuperIA2/vm-no-shader-cache", F_OK) == 0;
	settings->SetBoolValue("EmuCore/GS", "DisableShaderCache", disable_shader_cache);
	settings->SetBoolValue("EmuCore/GS", "HWSpinGPUForReadbacks", false);
	settings->SetBoolValue("EmuCore/GS", "HWSpinCPUForReadbacks", false);
	// (AI-assisted) Hardware palette conversion, frame preloading, and partial invalidation bypass
	// reduce CPU stalls in 1x/2x upscale; needs proper testing.
	settings->SetBoolValue("EmuCore/GS", "paltex", true);
	settings->SetBoolValue("EmuCore/GS", "preload_frame_with_gs_data", true);
	// (AI-assisted) Let per-game GameDB HW fixes apply (autoFlush, halfPixelOffset, etc) to fix
	// shadows/post-processing without forcing manual overrides. GTA SA (SLUS-20946) needs
	// autoFlush=1 + halfPixelOffset=5. DisablePartialInvalidation=true stays as PS4 perf
	// default when GameDB has no entry. Needs proper testing across titles.
	settings->SetBoolValue("EmuCore/GS", "UserHacks", false);
	settings->SetBoolValue("EmuCore/GS", "UserHacks_DisablePartialInvalidation", true);
	// (AI-assisted) Triple VideoOut (ImageCount=3) with VsyncQueueSize=3 queues 2 extra frames
	// and can show stale buffers as ghosting. Use 2 (upstream default) to reduce latency
	// and present stalls; vsyncq was 0..1 in baseline. Needs proper testing.
	settings->SetIntValue("EmuCore/GS", "VsyncQueueSize", 2);
	// (AI-assisted) Skip the PS2 BIOS animation and fast-forward only the
	// emulator's boot phase. The game's own logos and loading still run normally.
	bool fast_boot = access("/data/PPsuperIA2/vm-no-fast-boot", F_OK) != 0;
	settings->SetBoolValue("EmuCore", "EnableFastBoot", fast_boot);
	settings->SetBoolValue("EmuCore", "EnableFastBootFastForward", fast_boot);
	settings->SetBoolValue("EmuCore", "EnablePINE", false);
	settings->SetBoolValue("EmuCore", "EnableThreadPinning", false);
	// (AI-assisted) Respect the PS4 build option; release scripts enable MTVU.
#if defined(PCSX2_PS4_VM_BOOT_MTVU)
	settings->SetBoolValue("EmuCore/Speedhacks", "vuThread", true);
#else
	settings->SetBoolValue("EmuCore/Speedhacks", "vuThread", false);
#endif
#if defined(PCSX2_PS4_VM_BOOT_JIT)
	settings->SetBoolValue("EmuCore/CPU/Recompiler", "EnableEE", true);
	settings->SetBoolValue("EmuCore/CPU/Recompiler", "EnableIOP", true);
	settings->SetBoolValue("EmuCore/CPU/Recompiler", "EnableVU0", true);
	settings->SetBoolValue("EmuCore/CPU/Recompiler", "EnableVU1", true);
#if defined(PCSX2_PS4_VM_BOOT_FASTMEM)
	// (AI-assisted) Fastmem is compiled in for performance, but keep a
	// console-side escape hatch for page-fault diagnosis. The marker must be
	// checked before CPUThreadInitialize creates the VTLB mappings.
	const bool fastmem_disabled_by_marker = access("/data/PPsuperIA2/vm-no-fastmem", F_OK) == 0;
	settings->SetBoolValue("EmuCore/CPU/Recompiler", "EnableFastmem", !fastmem_disabled_by_marker);
	ProbeLog("Fastmem runtime override: %s\n",
		fastmem_disabled_by_marker ? "disabled by /data/PPsuperIA2/vm-no-fastmem" : "enabled");
#else
	settings->SetBoolValue("EmuCore/CPU/Recompiler", "EnableFastmem", false);
#endif
#endif
	settings->SetBoolValue("Achievements", "Enabled", false);
	// (AI-assisted) Both library and VM poll scePad directly on PS4.
	settings->SetBoolValue("InputSources", "SDL", false);
	// (AI-assisted) The Orbis Cubeb slot routes to native PS4 AudioOut.
	const bool audio_enabled = access("/data/PPsuperIA2/vm-no-audio", F_OK) != 0;
	settings->SetStringValue("SPU2/Output", "Backend", audio_enabled ? "Cubeb" : "Null");
	settings->SetStringValue("SPU2/Output", "SyncMode", "TimeStretch");
	// (AI-assisted) Longer sequences suit slowed audio and need fewer overlap
	// searches. Leave enough queued audio for the resulting larger bursts.
	// Needs proper testing with speech, transitions and pause on the console.
	// (AI-assisted) Optimize audio buffer and time-stretching window for PS4.
	// 70 ms buffer with 35 ms sequences avoids audio buffer underruns (input_short)
	// while keeping speech and sound effects responsive and glitch-free.
	// Needs proper testing across games on the console.
	const bool legacy_audio = access("/data/PPsuperIA2/vm-audio-legacy-stretch", F_OK) == 0;
	settings->SetIntValue("SPU2/Output", "BufferMS", legacy_audio ? 50 : 70);
	settings->SetIntValue("SPU2/Output", "StretchSequenceLengthMS", legacy_audio ? 30 : 35);
	settings->SetIntValue("SPU2/Output", "StretchSeekWindowMS", legacy_audio ? 20 : 15);
	settings->SetIntValue("SPU2/Output", "StretchOverlapMS", legacy_audio ? 10 : 8);
	settings->SetBoolValue("SPU2/Output", "StretchUseQuickSeek", false);
	settings->SetIntValue("SPU2/Output", "StandardVolume", 100);
	settings->SetBoolValue("SPU2/Output", "OutputMuted", false);
	ProbeLog("PS4 audio configuration: %s (stereo PCM16 48 kHz, main port, explicit 0 dB; disable with /data/PPsuperIA2/vm-no-audio)\n",
		audio_enabled ? "native AudioOut with TimeStretch" : "Null by marker");
	PrepareEmulatorFolders(*settings);
	const bool performance_profile = access("/data/PPsuperIA2/vm-profile-perf", F_OK) == 0 &&
	                                 access("/data/PPsuperIA2/vm-no-perf-profile", F_OK) != 0;
	s_detailed_session_metrics.store(performance_profile || s_verbose_diag ||
		(access("/data/PPsuperIA2/vm-ee-hotspots", F_OK) == 0 && access("/data/PPsuperIA2/vm-no-ee-hotspots", F_OK) != 0) ||
		access("/data/PPsuperIA2/vm-profile-ee", F_OK) == 0 || access("/data/PPsuperIA2/vm-profile-gs", F_OK) == 0 ||
		access("/data/PPsuperIA2/vm-profile-ipu", F_OK) == 0, std::memory_order_relaxed);
	const bool gs_profile_opt_in = access("/data/PPsuperIA2/vm-profile-gs", F_OK) == 0 ||
	                               performance_profile || s_verbose_diag;
	const bool gs_profile_disabled = access("/data/PPsuperIA2/vm-no-gs-profile", F_OK) == 0;
	// Set this before CPUThreadInitialize starts the GS thread. Once GS is open,
	// the GS thread is the sole reader of this plain bool.
	PS4GSProfile::enabled = gs_profile_opt_in && !gs_profile_disabled;
	ProbeLog("GS profiling: %s (1/64 hot-call samples; explicit disable overrides verbose)\n",
		PS4GSProfile::enabled ? "enabled by opt-in marker" : "disabled for performance");
	ProbeLog("VM configuration: observation=unlimited renderer=vulkan mtvu=%s fastmem-build=%s shader_cache=%s directory=%s\n",
#if defined(PCSX2_PS4_VM_BOOT_MTVU)
		"on",
#else
		"off",
#endif
#if defined(PCSX2_PS4_VM_BOOT_FASTMEM)
		"on",
#else
		"off",
#endif
		disable_shader_cache ? "disabled by marker" : "enabled", EmuFolders::Cache.c_str());
	ProbeLog("STAGE: CPUThreadInitialize (real VM, JIT, optional user disc)\n");
	PS4Telemetry::Stage("cpu-init");
	if (!VMManager::Internal::CPUThreadInitialize())
	{
		ProbeLog("CPUThreadInitialize FAILED\n");
		PS4Telemetry::Stage("cpu-init-failed");
		return nullptr;
	}
	ProbeLog("VM settings loaded: MTVU=%s Fastmem=%s; awaiting initial VTLB mappings\n",
		EmuConfig.Speedhacks.vuThread ? "on" : "off",
		EmuConfig.Cpu.Recompiler.EnableFastmem ? "on" : "off");
	ProbeLog("VM runtime EE cycle profile: rate=%d skip=%u\n",
		static_cast<int>(EmuConfig.Speedhacks.EECycleRate),
		static_cast<unsigned>(EmuConfig.Speedhacks.EECycleSkip));
	VMBootParameters boot{};
	GamePlatform platform = GamePlatform::Unknown;
	g_ps4_ipu_csc_reuse = access("/data/PPsuperIA2/vm-no-ipu-csc-reuse", F_OK) != 0;
	ProbeLog("IPU CSC output reuse: %s (partial FIFO drain; timing unchanged)\n",
		g_ps4_ipu_csc_reuse ? "enabled" : "disabled by marker");
	g_ps4_ipu0_burst = access("/data/PPsuperIA2/vm-no-ipu-burst", F_OK) != 0;
	ProbeLog("IPU output burst: %s (up to 32 FIFO fills per DMA event, cycles preserved; disable with /data/PPsuperIA2/vm-no-ipu-burst)\n",
		g_ps4_ipu0_burst ? "enabled" : "disabled by marker");
#if defined(PCSX2_PS4_VM_BOOT_JIT)
	g_ps4_vtlb_register_cache = access("/data/PPsuperIA2/vm-no-vtlb-register-cache", F_OK) != 0;
	ProbeLog("VTLB scalar read register cache: %s (device handlers retained; Fastmem unchanged)\n",
		g_ps4_vtlb_register_cache ? "enabled" : "disabled by marker");
	g_ps4_vtlb_bulk_register_cache = g_ps4_vtlb_register_cache &&
	                                 access("/data/PPsuperIA2/vm-no-vtlb-bulk-cache", F_OK) != 0;
	g_ps4_vtlb_cached_quad_reads = g_ps4_vtlb_cached_writes = 0;
	ProbeLog("VTLB quad read/store register cache: %s (disable with /data/PPsuperIA2/vm-no-vtlb-bulk-cache)\n",
		g_ps4_vtlb_bulk_register_cache ? "enabled (default since v0.87)" : "disabled by marker");
	// (AI-assisted) Fase 3-B REVERTED 2026-10-12: SMC skip default ON broke GTA SLUS-20946
	// (Unknown SPECIAL 00000001 at 00eaa1c4, Trap 00eaa1d4, stuck at 8000fe74 100% unavailable).
	// GoW gained +18pp but GTA unbootable -> revert to exact SMC. Opt-in via /data/PPsuperIA2/vm-skip-smc. Needs proper testing.
	g_ps4_skip_smc_checks = access("/data/PPsuperIA2/vm-skip-smc", F_OK) == 0;
	g_ps4_smc_page_protect = !g_ps4_skip_smc_checks && access("/data/PPsuperIA2/vm-smc-pages", F_OK) == 0;
	ProbeLog("EE JIT manual SMC validation: %s (%s)\n",
		g_ps4_skip_smc_checks ? "relaxed (skip per-block checks, manual protection only)" :
		g_ps4_smc_page_protect ? "page protection (code pages read-only; a page written to falls back to exact checks)" :
		"enabled for all games (exact block checks)",
		g_ps4_skip_smc_checks ? "enabled by /data/PPsuperIA2/vm-skip-smc" :
		g_ps4_smc_page_protect ? "JIT rápido: Seguro, /data/PPsuperIA2/vm-smc-pages" : "exact (reverted Fase 3-B)");
	{
		// (AI-assisted) "Atajos del kernel": RotateThreadReadyQueue spins fast-forwarded to the next event and
		// GetThreadId from the cache of the PS5 port (pcsx2/OrbisEEHle.h). Off with /data/PPsuperIA2/vm-no-kernel-hle.
		const bool shortcuts = access("/data/PPsuperIA2/vm-no-kernel-hle", F_OK) != 0;
		g_ps4_yield_ff = shortcuts;
		g_orbis_hle_tid.store(shortcuts ? 1 : 0, std::memory_order_relaxed);
		g_orbis_eret_fast.store(shortcuts ? 1 : 0, std::memory_order_relaxed);
		g_ps4_yield_calls = g_ps4_yield_kept = g_ps4_yield_switched = g_ps4_yield_spins = g_ps4_yield_ffs = 0;
		g_ps4_yield_ff_cycles = g_ps4_status_skips = 0;
		g_orbis_tid_hits = g_orbis_eret_skips = 0;
		ProbeLog("EE kernel shortcuts: %s (Atajos del kernel; off with /data/PPsuperIA2/vm-no-kernel-hle)\n",
			shortcuts ? "on (yield spins fast-forwarded, GetThreadId cached, event tests after ERET/Status only when needed)" : "off");
	}
	// (AI-assisted) Exact SMC mode must inspect code on every loop iteration.
	g_ps4_bytecopy_fusion = g_ps4_skip_smc_checks && access("/data/PPsuperIA2/vm-no-bytecopy-fusion", F_OK) != 0;
	g_ps4_bytecopy_blocks = g_ps4_bytecopy_runs = g_ps4_bytecopy_bytes = 0;
	g_ps4_bytecopy_short = g_ps4_bytecopy_deadline = g_ps4_bytecopy_mapping = g_ps4_bytecopy_state = g_ps4_bytecopy_scratch = 0;
	g_ps4_bytecopy_last_source = g_ps4_bytecopy_last_destination = 0;
	ProbeLog("EE byte-copy fusion: %s (disable with /data/PPsuperIA2/vm-no-bytecopy-fusion)\n",
		g_ps4_bytecopy_fusion ? "enabled with inline deadline gate, mapped RAM batches and native fallback" : "disabled by marker or exact SMC checks");
	// Off by default since memory card saves started failing after it was added (PKG-35);
	// /data/PPsuperIA2/vm-bytefill-fusion switches it back on.
	g_ps4_bytefill_fusion = access("/data/PPsuperIA2/vm-bytefill-fusion", F_OK) == 0;
	g_ps4_bytefill_blocks = g_ps4_bytefill_runs = g_ps4_bytefill_bytes = g_ps4_bytefill_declined = 0;
	ProbeLog("EE byte-fill fusion: %s\n",
		g_ps4_bytefill_fusion ? "enabled by /data/PPsuperIA2/vm-bytefill-fusion (memset byte loops run natively, page and event bounded)" :
		                        "disabled (default; enable with /data/PPsuperIA2/vm-bytefill-fusion)");
#endif
	// (AI-assisted) This process has never initialized Piglet. The recovery
	// selector and the VM share only the Vulkan backend on the GS thread.
	if (s_use_vulkan_selector)
	{
		ProbeLog("STAGE: Vulkan game library\n");
		if (!PS4GameMenu::Select(s_pad, s_selected_game, platform))
		{
			ProbeLog("Vulkan selector ended without a selection\n");
			VMManager::Internal::CPUThreadShutdown();
			return nullptr;
		}
	}
	ApplyLauncherSettings(settings, fast_boot);
	if (platform == GamePlatform::PS1)
	{
		// (AI-assisted) PS1DRV takes over the EE after the BIOS. Do not carry the
		// experimental PS2 FMV shortcuts into its boot/code replacement sequence.
		// This compatibility profile needs proper testing on the console.
		fast_boot = false;
		settings->SetBoolValue("EmuCore", "EnableFastBoot", false);
		settings->SetBoolValue("EmuCore", "EnableFastBootFastForward", false);
		settings->SetBoolValue("EmuCore/Speedhacks", "fastCDVD", false);
		// Restore the core's conservative idle-loop detection. Keep the port's
		// wider loop rule disabled for PS1, and retain exact code validation.
		settings->SetBoolValue("EmuCore/Speedhacks", "WaitLoop", true);
		settings->SetBoolValue("EmuCore/Speedhacks", "IntcStat", false);
		settings->SetBoolValue("EmuCore/Speedhacks", "vuThread", false);
		settings->SetIntValue("EmuCore/Speedhacks", "EECycleRate", 0);
		settings->SetIntValue("EmuCore/Speedhacks", "EECycleSkip", 0);
#if defined(PCSX2_PS4_VM_BOOT_JIT)
		g_ps4_skip_smc_checks = false;
		g_ps4_bytecopy_fusion = false;
		g_ps4_bytefill_fusion = false;
		g_ps4_vtlb_register_cache = false;
		g_ps4_vtlb_bulk_register_cache = false;
		g_orbis_waitloop_ext.store(0, std::memory_order_relaxed);
#endif
		// Still before VM reset and the first guest instruction. Updating the base
		// layer also preserves the profile when menu settings are reapplied later.
		VMManager::ApplySettings();
		ProbeLog("PS1 compatibility profile: full BIOS boot; exact SMC checks; byte-copy fusion and VTLB register caches OFF; WaitLoop=upstream; IntcStat/fastCDVD/MTVU OFF; EE rate=0 skip=0\n");
	}
	boot.filename = s_selected_game;
	ProbeLog("Session archive: platform marker saved=%d platform=%s\n",
		PS4SessionLogs::MarkGame(platform) ? 1 : 0,
		platform == GamePlatform::PS1 ? "PS1" : platform == GamePlatform::PS2 ? "PS2" : "Other");
	PS4Telemetry::GameSelect(boot.filename.c_str(),
		platform == GamePlatform::PS1 ? "PS1" : platform == GamePlatform::PS2 ? "PS2" : "Other");
	PS4Telemetry::Stage(boot.filename.empty() ? "game-bios" : "game-selected");
	if (s_use_vulkan_selector)
		PS4GameMenu::ShowLoading(24, boot.filename.empty() ? "Preparando la BIOS de PS2..." :
			boot.filename == PS4Disc::DevicePath ? "Abriendo el DVD..." : "Abriendo el juego...");
	ProbeLog("Disc selection: library returned %s\n", boot.filename.empty() ? "BIOS (no disc)" : boot.filename.c_str());
	if (boot.filename.empty())
	{
		boot.source_type = CDVD_SourceType::NoDisc;
		ProbeLog("Disc selection: BIOS without a disc selected in menu.\n");
	}
	else
	{
		boot.source_type = boot.filename == PS4Disc::DevicePath ? CDVD_SourceType::Disc : CDVD_SourceType::Iso;
		ProbeLog("Disc selection: mounting %s\n", boot.filename.c_str());
	}
	boot.fast_boot = fast_boot;
	ProbeLog("Fast boot: %s (PS1 always uses full BIOS boot; PS2 override: /data/PPsuperIA2/vm-no-fast-boot)\n", fast_boot ? "enabled" : "disabled");
	Error error;
	if (s_use_vulkan_selector)
		PS4GameMenu::ShowLoading(45, "Iniciando la máquina virtual...");
	ProbeLog("STAGE: VMManager::Initialize\n");
	PS4Telemetry::Stage("vm-init");
	const auto result = VMManager::Initialize(boot, &error);
	if (result == VMBootResult::StartupSuccess)
	{
		if (s_use_vulkan_selector)
			PS4GameMenu::ShowLoading(92, "Arrancando la PlayStation 2...");
		ProbeLog("VM runtime Fastmem=%s (after initial VTLB mappings)\n",
			EmuConfig.Cpu.Recompiler.EnableFastmem ? "on" : "off");
		ProbeLog("VM initialized: executing BIOS; no probe MMIO shadows\n");
		PS4Telemetry::Stage("vm-running");
		// (AI-assisted) A DS4 has no dedicated analog-mode switch; start the emulated DS2 in analog mode.
		Pad::SetControllerState(0, PadDualshock2::Inputs::PAD_ANALOG, 1.0f);
		Pad::SetControllerState(0, PadDualshock2::Inputs::PAD_ANALOG, 0.0f);
		ProbeLog("Controller: DualShock 2 analog mode enabled; both sticks and analog triggers forwarded.\n");
		ProbeLog("Verbose diagnostics: %s (single marker /data/PPsuperIA2/vm-verbose-log forces 1s heartbeat, TimedWaitGS, and GS/EE hotspot sampling)\n",
			s_verbose_diag ? "ENABLED" : "disabled");
		s_run_timer.Reset();
		const bool hotspot_marker = access("/data/PPsuperIA2/vm-ee-hotspots", F_OK) == 0 && access("/data/PPsuperIA2/vm-no-ee-hotspots", F_OK) != 0;
		PS4EEHotspots::Reset(hotspot_marker || s_verbose_diag);
		PS4EEHotspots::ResetVU1ProgramProfile(hotspot_marker || s_verbose_diag);
		// (AI-assisted) The CPU sampler (ps4/core/CPUSamplerPS4.cpp) with full diagnostics: which functions each
		// emulation thread spends its time in. Off with /data/PPsuperIA2/vm-no-cpu-sampler.
		if ((hotspot_marker || s_verbose_diag) && access("/data/PPsuperIA2/vm-no-cpu-sampler", F_OK) != 0)
			PS4CPUSampler::Start();
		ProbeLog("VU1 program sampling: %s (all entries; per-second run and guest-cycle counts by PC)\n",
			(hotspot_marker || s_verbose_diag) ? "enabled" : "disabled for performance");
		ProbeLog("EE hotspots: %s; event and IPU-call frequencies, not CPU-time shares (disable with /data/PPsuperIA2/vm-no-ee-hotspots)\n",
			PS4EEHotspots::enabled ? "enabled" : "disabled");
#if defined(PCSX2_PS4_VM_EE_BLOCK_PROFILE)
		const bool block_profile_requested = hotspot_marker || s_verbose_diag;
		PS4EEHotspots::ResetBlockSampling(block_profile_requested);
		ProbeLog("EE JIT block sampling: %s (diagnostic build; randomized interval 2048-4095 block entries)\n",
			block_profile_requested ? "enabled by marker" : "disabled for performance");
#else
		PS4EEHotspots::ResetBlockSampling(false);
		ProbeLog("EE JIT block sampling: unavailable (build without PCSX2_VM_EE_BLOCK_PROFILE)\n");
#endif
		PS4EEEventProfile::s_sampling = {};
		// (AI-assisted) Keep deep profiling opt-in: PS1 can reach over a million
		// event polls per second. Normal FPS/CPU metrics and heartbeat stay active.
		PS4WorkerProfile::enabled.store(performance_profile, std::memory_order_relaxed);
		PS4EEEventProfile::s_sampling.enabled = ((performance_profile || access("/data/PPsuperIA2/vm-profile-ee", F_OK) == 0) && access("/data/PPsuperIA2/vm-no-ee-profile", F_OK) != 0) || s_verbose_diag;
		PS4EEEventProfile::s_sampling.gaps_only = false;
		PS4EEEventProfile::s_sampling.gap_observer = PS4EEEventProfile::RecordGap;
		ProbeLog("Performance diagnosis: workers=%d EE_phases=%d sample_ratio=1/1024; opt-in with /data/PPsuperIA2/vm-profile-perf\n",
			performance_profile ? 1 : 0, PS4EEEventProfile::s_sampling.enabled ? 1 : 0);
		s_host_poll_gate.Reset();
		ProbeLog("Host clock gate runtime: max_calls=%u cycle_interval=%u input_interval_ms=10\n",
			s_host_poll_gate.GetMaxCalls(), s_host_poll_gate.GetCycleInterval());
		s_host_poll_calls = s_last_host_poll_calls = 0;
		s_host_clock_checks = s_last_host_clock_checks = 0;
		s_last_log = 0.0;
		s_last_pause_log = 0.0;
		s_last_input = -1.0;
		s_last_ee_cycle = cpuRegs.cycle;
		s_previous_pad_buttons = s_previous_pad_stick_directions = s_previous_host_buttons = 0;
		s_blocked_pad_buttons = ~u32{0}; // Consume any launcher button still held.
		s_menu_chord_latched = s_game_menu_open = false;
		s_game_menu_selection = 0;
		s_quick_slot = 1;
		ProbeLog("Controller: OPTIONS=PS2 Start, touchpad=PS2 Select, L3+R3=emulator menu\n");
		if (s_use_vulkan_selector)
		{
			PS4GameMenu::ShowLoading(100, "Listo");
			Threading::Sleep(50);
			PS4GameMenu::HideLoading();
		}
		{
			// The pause panel's header: the game's file name without folder or extension, as the
			// library lists it.
			std::string title;
			if (boot.filename.empty())
				title = "Menú del sistema PS2";
			else if (boot.filename == PS4Disc::DevicePath)
				title = "DVD de PS2";
			else
			{
				const size_t slash = boot.filename.find_last_of("/\\");
				title = slash == std::string::npos ? boot.filename : boot.filename.substr(slash + 1);
				const size_t dot = title.find_last_of('.');
				if (dot != std::string::npos && dot > 0)
					title.resize(dot);
			}
			PS4GameMenu::SetInGameTitle(std::move(title));
		}
		VMManager::SetPaused(false);
		s_game_session = true;
		SessionSummary::Begin();
		SessionSummary::RefreshGame();
		UsbLog::Request(); // save metadata and start syncing prior sessions immediately
		while (VMManager::GetState() != VMState::Stopping && VMManager::GetState() != VMState::Shutdown)
		{
			if (VMManager::GetState() == VMState::Paused)
			{
				// Keep reading menu controls while the EE is paused.
				VMHostPoll();
				RunQuickStateRequest();
				Threading::Sleep(16);
			}
			else
			{
				VMManager::Execute();
			}
		}
		// Flush the last partial heartbeat while its samples still belong to this session.
		PS4EEEventProfile::LogGaps(s_run_timer.GetTimeSeconds() - s_last_log,
			VMManager::GetState() != VMState::Shutdown);
		PS4EEEventProfile::s_sampling.enabled = false;
		PS4EEHotspots::Reset(false);
		PS4EEHotspots::ResetBlockSampling(false);
		PS4EEEventProfile::s_sampling.gap_pending = false;
		ProbeLog("STAGE: VMManager::Shutdown\n");
		PS4Telemetry::Stage("vm-shutdown");
		VMManager::Shutdown(false);
#if defined(PCSX2_PS4_VM_BOOT_JIT)
		OrbisVU1DumpWait();
#endif
		if (DiscReadLog::s_bee_car_sound_audit)
			BeeCarMute::LogAudit();
	}
	else
	{
		if (s_use_vulkan_selector)
			PS4GameMenu::HideLoading();
		ProbeLog("VM initialization failed: %s\n", error.GetDescription().c_str());
		PS4Telemetry::Stage("vm-init-failed");
		// A failed mount is not an exit request. Reuse the clean-process return
		// path, since Initialize may already have shut down the shared GS device.
		s_return_to_main_menu.store(true, std::memory_order_release);
	}
	DiscReadLog::Flush();
	VMManager::Internal::CPUThreadShutdown();
	ProbeLog("VM lifecycle finished\n");
	return nullptr;
}

int main()
{
	mkdir("/data/PPsuperIA2", 0777);
	// (AI-assisted) Keep all runtime diagnostics together for FTP collection.
	mkdir("/data/PPsuperIA2/logs", 0777);
	const int migrated_logs = MigrateLegacyLogs();
	const std::string leftover_summary = SessionSummary::KeepLeftover();
	const auto archived_logs = PS4SessionLogs::ArchivePrevious(leftover_summary.c_str());
	// If archiving fails, append rather than destroying the remaining evidence.
	const int log_flags = O_WRONLY | O_CREAT | (archived_logs.error ? O_APPEND : O_TRUNC);
	// (AI-assisted) Redirect descriptors without reopening or altering libc FILE
	// objects. The GS diagnostics use ProbeLog directly; needs proper testing.
	const char* stream_paths[] = {"/data/PPsuperIA2/logs/PCSX2-vm-stdout.log", "/data/PPsuperIA2/logs/PCSX2-vm-stderr.log"};
	for (int stream = 0; stream < 2; stream++)
	{
		const int fd = open(stream_paths[stream], log_flags, 0666);
		if (fd >= 0)
		{
			if (fd != stream + 1)
			{
				dup2(fd, stream + 1);
				close(fd);
			}
		}
	}
	s_log = open("/data/PPsuperIA2/logs/PCSX2-vm-boot.log", log_flags, 0666);
	s_verbose_diag = access("/data/PPsuperIA2/vm-verbose-log", F_OK) == 0;
	const bool synchronous_log = access("/data/PPsuperIA2/vm-sync-log", F_OK) == 0 || s_verbose_diag;
	const bool kernel_log = access("/data/PPsuperIA2/vm-kernel-log", F_OK) == 0 || s_verbose_diag;
	const int log_thread_result = PS4ProbeLogger::Start(s_log, synchronous_log, kernel_log);
	s_light_logs = !PS4SessionLogs::FullDiagnostics();
	if (s_light_logs)
		PS4ProbeLogger::SetSizeLimit(LightBootLogLimit, LightBootLogHead);
	// Live telemetry to PC debug server (reads /data/PPsuperIA2/telemetry.conf). Needs proper testing.
	const bool telemetry_started = PS4Telemetry::Start();
	// Record entry before module loading, so a stalled re-launch still has a startup marker.
	ProbeLog("PS4SX2 Emu 1.00 CHD (AI-assisted) BUILD: PS4SX2-EMU-1.00-CHD-SMC-TELEMETRY\n");
	ProbeLog("PS4SX2 build id: %s\n", PCSX2_VM_BUILD_ID);
	ProbeLog("Telemetry: start=%d\n", telemetry_started ? 1 : 0);
	PS4Telemetry::Stage("boot");
	ProbeLog("Telemetry: PC debug server target from /data/PPsuperIA2/telemetry.conf (create with 'host=PC_IP port=19423')\n");
	ProbeLog("Log directory: /data/PPsuperIA2/logs migrated=%d\n", migrated_logs);
	ProbeLog("Logs: %s\n", s_light_logs ?
		"light (Diagnóstico completo: No): boot log cut back past 2 MB, stdout/stderr past 1 MB, last 10 sessions kept, no USB copy" :
		"full (Diagnóstico completo: Sí): whole logs, last 20 sessions kept, copied to a USB drive");
	ProbeLog("Session archive: directory=%s moved=%d errno=%d (all sessions retained)\n",
		archived_logs.directory, archived_logs.moved, archived_logs.error);
	ProbeLog("PS4 log startup: fd=%d synchronous_marker=%d kernel_mirror=%d thread_result=%d verbose=%d\n", s_log, synchronous_log, kernel_log, log_thread_result, s_verbose_diag ? 1 : 0);
	PS4ProbeLogger::LogStatus();
	PS4Telemetry::Stage("loading-modules");
	ProbeLog("STAGE: loading system modules\n");
	const int system_service_result = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
	// (AI-assisted) Load VideoOut before the shared Vulkan menu/game device.
	const int video_out_result = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_VIDEO_OUT);
	Log::SetHostOutputLevel(LOGLEVEL_DEV, ConsoleMessage);
	// (AI-assisted) v0.72 still queried the host clock 17–19k times/s in GoW FMV.
	// At the measured ~240M EE cycles/s, 131072 cycles span ~0.55 ms. The
	// call limit also allows progress without guest cycles; input latency on
	// much slower titles needs proper console testing. Paused VMs bypass this gate.
	// v0.86: 512/262144 halves that again and reduces per-event overhead in FMV.
	// v0.87: 1024/524288 halves Host_clock_checks again (FMV ~1.2k -> ~0.6k/s)
	// and benefits all games during busy loops. Needs proper testing on input latency and slow titles.
	// (AI-assisted) Fase 2: HostPollGate 1024/524288 -> 2048/1M. FMV loops hit VMHostPoll ~600k/s;
	// doubling the gate halves Host_clock_checks and CPU queue fences; input stays 100 Hz via 10ms throttle. Needs proper testing.
	const bool legacy_host_poll = access("/data/PPsuperIA2/vm-legacy-host-poll", F_OK) == 0;
	const u32 host_poll_calls = legacy_host_poll ? 64 : 2048;
	const u32 host_poll_cycles = legacy_host_poll ? 32768 : 1048576;
	s_host_poll_gate = HostPollGate(host_poll_calls, host_poll_cycles);
	ProbeLog("Host clock gate: max_calls=%u cycle_interval=%u input_interval_ms=10 legacy_marker=%d\n",
		host_poll_calls, host_poll_cycles, legacy_host_poll);
	ProbeLog("Launch profile: PAID=0x3800000000000011 APP_TYPE=1 ATTRIBUTE=0 CATEGORY=gd\n");
	ProbeLog("Vulkan preflight: SystemService=%#x VideoOut=%#x\n", system_service_result, video_out_result);
	{
		MemorySettingsInterface folder_settings;
		ProbeLog("STAGE: emulator directories before launcher\n");
		PrepareEmulatorFolders(folder_settings);
	}
	// (AI-assisted) Never initialize RADV under the mini-app memory profile
	// observed in v0.49. This guard runs before CPUThreadInitialize or any GPU map.
	const size_t direct_memory = sceKernelGetDirectMemorySize();
	ProbeLog("Vulkan preflight: direct memory pool=%zu MiB\n", direct_memory / (1024 * 1024));
	if (direct_memory < 1024ULL * 1024 * 1024)
	{
		ProbeLog("Vulkan startup BLOCKED: application memory profile is too small; no GPU initialized\n");
		Log::SetHostOutputLevel(LOGLEVEL_NONE, nullptr);
		PS4ProbeLogger::Stop();
		if (s_log >= 0)
			fsync(s_log);
		sceSystemServiceLoadExec("exit", nullptr);
		return 1;
	}
	// Old one-shot files must not bypass the library after this package update.
	unlink("/data/PPsuperIA2/vm-launch-request");
	unlink("/data/PPsuperIA2/vm-launch-request.tmp");
	s_use_vulkan_selector = true;
	ProbeLog("STAGE: unified Vulkan library and VM; SDL/Piglet disabled\n");
	{
		// A new process must reopen both services and its own controller handle.
		sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
		sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_PAD);
		OrbisUserServiceUserId user = 0;
		int user_result = sceUserServiceGetInitialUser(&user);
		if (user_result != 0)
		{
			OrbisUserServiceInitializeParams params{};
			params.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST;
			const int init_result = sceUserServiceInitialize(&params);
			ProbeLog("Vulkan input: UserService init=%#x\n", init_result);
			user_result = sceUserServiceGetInitialUser(&user);
		}
		if (s_pad < 0)
		{
			const int pad_result = scePadInit();
			if (user_result == 0)
				s_pad = scePadOpen(user, 0, 0, nullptr);
			ProbeLog("Vulkan input: pad init=%#x user=%#x handle=%d\n", pad_result, user_result, s_pad);
		}
	}
	int rc = 0;
	s_return_to_main_menu.store(false, std::memory_order_release);
	pthread_attr_t attr;
	pthread_t cpu_thread;
	rc = pthread_attr_init(&attr);
	if (rc == 0)
	{
		rc = pthread_attr_setstacksize(&attr, 16 * 1024 * 1024);
		if (rc == 0)
			rc = pthread_create(&cpu_thread, &attr, RunVM, nullptr);
		pthread_attr_destroy(&attr);
		if (rc == 0)
			pthread_join(cpu_thread, nullptr);
	}
	if (rc != 0)
		ProbeLog("CPU thread failed: %d\n", rc);
	if (s_pad >= 0)
		scePadClose(s_pad);
	const bool relaunch_main_menu = rc == 0 && s_return_to_main_menu.load(std::memory_order_acquire);
	Log::SetHostOutputLevel(LOGLEVEL_NONE, nullptr);
	PS4Telemetry::Stage(relaunch_main_menu ? "exit-relaunch" : "exit");
	PS4Telemetry::Stop();
	PS4ProbeLogger::Stop();
	if (s_log >= 0)
	{
		fsync(s_log);
		close(s_log);
	}
	const std::string final_summary = s_game_session ? UsbLog::Final() : std::string();
	// Preserve this run immediately, even if the next launch never happens or the USB was absent.
	const auto final_archive = PS4SessionLogs::ArchivePrevious(final_summary.c_str());
	if (final_archive.error)
		std::fprintf(stderr, "Session archive failed: directory=%s errno=%d; root logs and marker retained\n",
			final_archive.directory, final_archive.error);
	else if (s_game_session && !UsbLog::SyncFinalMetadata(final_archive.directory))
		std::fprintf(stderr, "Session archive: final session metadata remains in internal archive %s\n",
			final_archive.directory);
	if (PPEmu::ExecRequested())
	{
		// Combined package (PS4SX2 + Sony's emulator): replace this process with the
		// emulator; it reads the chosen game from /data/PPsuperIA2/emulador/juego.txt.
		const int exec_result = sceSystemServiceLoadExec(PPEmu::ExecPath(), nullptr);
		std::fprintf(stderr, "Main emulator exec failed: %#x\n", static_cast<unsigned>(exec_result));
	}
	if (relaunch_main_menu)
	{
		// VM teardown closes Vulkan/VideoOut resources. Reinitializing them in the
		// same process was the source of the return-to-menu crash; ask the shell to
		// start a clean selector process instead.
		sceSystemServiceLoadExec("/app0/eboot.bin", nullptr);
	}
	sceSystemServiceLoadExec("exit", nullptr);
	return rc == 0 ? 0 : 1;
}
