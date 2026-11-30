// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) A CPU sampling profiler for PS4SX2's emulation threads, after ps4/runtime/ps4_sampler.cpp (the
// DolphinPS4 sampler, tested on the console): a helper thread sends SIGPROF to each registered thread about every
// millisecond and the handler records the interrupted instruction pointer. Every interval the samples are sorted
// by function, named from the eboot's symbol table (tools/ci/make-syms.py writes it from the linked ELF at build
// time; the PKG carries it at /app0/resources/shaders/common/vm_boot.syms), and logged per thread with the share
// of recompiled code (EE, IOP, VU0, VU1). Only with "Diagnóstico completo". Needs proper testing.

#include "CPUSamplerPS4.h"

#include "pcsx2/Memory.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <time.h>
#include <vector>

extern void ProbeLog(const char*, ...);
extern "C" int32_t sceKernelGetModuleList(int32_t* handles, size_t count, size_t* available);
extern "C" int32_t sceKernelGetModuleInfo(int32_t handle, void* info);

// The anchor make-syms.py looks up: its address here minus its ELF address is the eboot's load offset.
extern "C" __attribute__((noinline, used)) void PS4CPUSamplerAnchor()
{
	asm volatile("");
}

namespace PS4CPUSampler
{
	namespace
	{
		// The Orbis ucontext as PageFaultHandler reads it (ps4/vm/PlatformVM.cpp): mcontext 0x40 bytes in, rip at
		// +0xa0 (the DolphinPS4 sampler's kMcontextOffset 0x40 and kRipIndex 20, measured on the console).
		constexpr int SigProf = 27; // FreeBSD
		constexpr size_t RipOffset = 0x40 + 0xa0;
		constexpr size_t RspOffset = 0x40 + 0xb8; // mc_rsp, three slots after mc_rip (cs, rflags)
		// A sample in a system module (a kernel wait, the GPU driver's submission) is charged to the eboot function
		// it returns to when the word at RSP is an eboot address: exact for libkernel's leaf syscall stubs. Tagged.
		constexpr uint64_t CallerTag = 1ULL << 62;
		constexpr int MaxThreads = 8;
		constexpr unsigned MaxSamples = 16384; // per thread and buffer: 16 s at 1 kHz

		struct ThreadSlot
		{
			std::atomic<pthread_t> thread{};
			char name[16] = {};
			std::atomic<unsigned> active{0}; // the buffer the handler writes to
			std::atomic<unsigned> count[2] = {};
			uint64_t samples[2][MaxSamples];
		};
		ThreadSlot s_threads[MaxThreads];
		std::atomic<int> s_thread_count{0}; // slots handed out (a slot is live once its thread is set)
		std::atomic<bool> s_running{false};

		struct Symbol
		{
			uint64_t address;
			uint64_t size;
			uint32_t name; // offset in s_names
		};
		std::vector<Symbol> s_symbols;
		std::string s_names;
		int64_t s_load_offset = 0; // runtime address - ELF address
		bool s_symbols_ok = false;
		// Runtime bounds of the eboot's functions and of the recompilers' code, for the handler (set before it runs).
		uint64_t s_text_lo = 0, s_text_hi = 0;
		uint64_t s_rec_lo[4] = {}, s_rec_hi[4] = {};

		void ProfHandler(int, siginfo_t*, void* context)
		{
			const pthread_t self = pthread_self();
			const int count = std::min(s_thread_count.load(std::memory_order_acquire), MaxThreads);
			for (int i = 0; i < count; i++)
			{
				ThreadSlot& t = s_threads[i];
				if (t.thread.load(std::memory_order_relaxed) != self)
					continue;
				uint64_t rip;
				std::memcpy(&rip, static_cast<const char*>(context) + RipOffset, sizeof(rip));
				if (s_text_hi && (rip < s_text_lo || rip >= s_text_hi))
				{
					bool jit = false;
					for (int r = 0; r < 4; r++)
						jit |= rip >= s_rec_lo[r] && rip < s_rec_hi[r];
					if (!jit)
					{
						uint64_t rsp, ret;
						std::memcpy(&rsp, static_cast<const char*>(context) + RspOffset, sizeof(rsp));
						std::memcpy(&ret, reinterpret_cast<const void*>(static_cast<uintptr_t>(rsp)), sizeof(ret));
						if (ret >= s_text_lo && ret < s_text_hi)
							rip = ret | CallerTag;
					}
				}
				const unsigned b = t.active.load(std::memory_order_acquire) & 1;
				const unsigned n = t.count[b].load(std::memory_order_relaxed);
				if (n < MaxSamples)
				{
					t.samples[b][n] = rip;
					t.count[b].store(n + 1, std::memory_order_release);
				}
				return;
			}
		}

		void* SamplerThread(void*)
		{
			const timespec period = {0, 1000000};
			for (;;)
			{
				nanosleep(&period, nullptr);
				const int count = std::min(s_thread_count.load(std::memory_order_acquire), MaxThreads);
				for (int i = 0; i < count; i++)
				{
					const pthread_t thread = s_threads[i].thread.load(std::memory_order_relaxed);
					if (thread)
						pthread_kill(thread, SigProf);
				}
			}
			return nullptr;
		}

		void LoadSymbols()
		{
			FILE* file = std::fopen("/app0/resources/shaders/common/vm_boot.syms", "rb");
			if (!file)
			{
				ProbeLog("CPU sampler: no symbol table in the package; functions not named\n");
				return;
			}
			char line[512];
			uint64_t anchor = 0;
			if (std::fgets(line, sizeof(line), file))
			{
				const char* a = std::strstr(line, "anchor=");
				if (a)
					anchor = std::strtoull(a + 7, nullptr, 16);
			}
			s_symbols.reserve(65536);
			s_names.reserve(4u << 20);
			while (std::fgets(line, sizeof(line), file))
			{
				char* end = nullptr;
				const uint64_t address = std::strtoull(line, &end, 16);
				if (!end || *end != ' ')
					continue;
				const uint64_t size = std::strtoull(end + 1, &end, 16);
				if (!end || *end != ' ')
					continue;
				char* name = end + 1;
				const size_t length = std::strcspn(name, "\r\n");
				s_symbols.push_back({address, size, static_cast<uint32_t>(s_names.size())});
				s_names.append(name, length);
				s_names.push_back('\0');
			}
			std::fclose(file);
			std::sort(s_symbols.begin(), s_symbols.end(), [](const Symbol& a, const Symbol& b) { return a.address < b.address; });
			if (anchor)
			{
				s_load_offset = static_cast<int64_t>(reinterpret_cast<uintptr_t>(&PS4CPUSamplerAnchor)) - static_cast<int64_t>(anchor);
				s_symbols_ok = !s_symbols.empty();
				if (s_symbols_ok)
				{
					const Symbol& last = s_symbols.back();
					s_text_lo = s_symbols.front().address + static_cast<uint64_t>(s_load_offset);
					s_text_hi = last.address + (last.size ? last.size : 4096) + static_cast<uint64_t>(s_load_offset);
				}
			}
			ProbeLog("CPU sampler: %zu functions, anchor ELF 0x%llx, load offset %lld\n", s_symbols.size(),
				static_cast<unsigned long long>(anchor), static_cast<long long>(s_load_offset));
		}

		// The function containing ELF address `address`, or -1.
		int FindSymbol(uint64_t address)
		{
			if (!s_symbols_ok)
				return -1;
			auto it = std::upper_bound(s_symbols.begin(), s_symbols.end(), address,
				[](uint64_t a, const Symbol& s) { return a < s.address; });
			if (it == s_symbols.begin())
				return -1;
			--it;
			const uint64_t limit = it->size ? it->address + it->size :
			                       (it + 1 != s_symbols.end() ? (it + 1)->address : it->address + 4096);
			return address < limit ? static_cast<int>(it - s_symbols.begin()) : -1;
		}

		// Kinds of sample that aren't eboot functions.
		enum : int64_t
		{
			KindEERec = -2,
			KindIOPRec = -3,
			KindVU0Rec = -4,
			KindVU1Rec = -5,
			KindOther = -6, // not in the eboot's table: system modules, other code
			KindCallerBase = -(1LL << 32), // KindCallerBase - symbol: a system module called from that function
			KindModuleBase = -(1LL << 40), // KindModuleBase - (module << 20 | offset / 64): in that system module
			KindUnknownBase = -(1LL << 50), // KindUnknownBase - (rip >> 20): nowhere known, by 1 MiB
		};
		bool IsCallerKey(int64_t key) { return key <= KindCallerBase && key > KindModuleBase; }
		bool IsModuleKey(int64_t key) { return key <= KindModuleBase && key > KindUnknownBase; }
		bool IsUnknownKey(int64_t key) { return key <= KindUnknownBase; }

		// The loaded system modules (PRX), from the kernel's module list: where an unnamed sample is.
		struct ModuleSegment
		{
			void* address;
			uint32_t size;
			int32_t prot;
		};
		struct ModuleInfo // sceKernelGetModuleInfo's layout (the DolphinPS4 sampler's)
		{
			size_t size;
			char name[256];
			ModuleSegment segments[4];
			uint32_t segment_count;
			uint8_t fingerprint[20];
		};
		struct Module
		{
			uint64_t lo, hi;
			char name[48];
		};
		std::vector<Module> s_modules;
		size_t s_modules_listed = 0;

		void RefreshModules()
		{
			int32_t handles[256];
			size_t count = 0;
			if (sceKernelGetModuleList(handles, 256, &count) != 0 || count == s_modules_listed)
				return;
			s_modules_listed = count;
			s_modules.clear();
			for (size_t m = 0; m < count && m < 256; m++)
			{
				ModuleInfo info;
				std::memset(&info, 0, sizeof(info));
				info.size = sizeof(info);
				if (sceKernelGetModuleInfo(handles[m], &info) != 0)
					continue;
				for (uint32_t g = 0; g < info.segment_count && g < 4; g++)
				{
					if (!(info.segments[g].prot & 4)) // executable segments only
						continue;
					Module module;
					module.lo = reinterpret_cast<uintptr_t>(info.segments[g].address);
					module.hi = module.lo + info.segments[g].size;
					std::snprintf(module.name, sizeof(module.name), "%.47s", info.name);
					s_modules.push_back(module);
				}
			}
			ProbeLog("CPU sampler: %zu executable module segments\n", s_modules.size());
		}

		int64_t ClassifyUnnamed(uint64_t rip)
		{
			for (size_t m = 0; m < s_modules.size(); m++)
				if (rip >= s_modules[m].lo && rip < s_modules[m].hi)
					return KindModuleBase - static_cast<int64_t>((m << 20) | (((rip - s_modules[m].lo) >> 6) & 0xfffffu));
			return KindUnknownBase - static_cast<int64_t>(rip >> 20);
		}

		int64_t Classify(uint64_t rip)
		{
			if (rip & CallerTag)
			{
				const int caller = FindSymbol((rip & ~CallerTag) - static_cast<uint64_t>(s_load_offset));
				return caller >= 0 ? KindCallerBase - caller : KindOther;
			}
			const auto in = [rip](const u8* start, const u8* end) {
				return rip >= reinterpret_cast<uintptr_t>(start) && rip < reinterpret_cast<uintptr_t>(end);
			};
			if (in(SysMemory::GetEERec(), SysMemory::GetEERecEnd()))
				return KindEERec;
			if (in(SysMemory::GetVU1Rec(), SysMemory::GetVU1RecEnd()))
				return KindVU1Rec;
			if (in(SysMemory::GetVU0Rec(), SysMemory::GetVU0RecEnd()))
				return KindVU0Rec;
			if (in(SysMemory::GetIOPRec(), SysMemory::GetIOPRecEnd()))
				return KindIOPRec;
			const int symbol = FindSymbol(rip - static_cast<uint64_t>(s_load_offset));
			return symbol >= 0 ? symbol : ClassifyUnnamed(rip);
		}

		std::vector<int64_t> s_keys; // work buffer (heartbeat thread)
	} // namespace

	void RegisterCurrentThread(const char* name)
	{
		const pthread_t self = pthread_self();
		const int count = std::min(s_thread_count.load(std::memory_order_acquire), MaxThreads);
		for (int i = 0; i < count; i++)
			if (s_threads[i].thread.load(std::memory_order_relaxed) == self)
				return;
		const int index = s_thread_count.fetch_add(1, std::memory_order_acq_rel);
		if (index >= MaxThreads)
			return;
		ThreadSlot& t = s_threads[index];
		std::snprintf(t.name, sizeof(t.name), "%s", name ? name : "?");
		t.thread.store(self, std::memory_order_release); // live from here

	}

	void Start()
	{
		if (s_running.exchange(true))
			return;
		LoadSymbols();
		const u8* recs[4][2] = {{SysMemory::GetEERec(), SysMemory::GetEERecEnd()}, {SysMemory::GetIOPRec(), SysMemory::GetIOPRecEnd()},
			{SysMemory::GetVU0Rec(), SysMemory::GetVU0RecEnd()}, {SysMemory::GetVU1Rec(), SysMemory::GetVU1RecEnd()}};
		for (int r = 0; r < 4; r++)
		{
			s_rec_lo[r] = reinterpret_cast<uintptr_t>(recs[r][0]);
			s_rec_hi[r] = reinterpret_cast<uintptr_t>(recs[r][1]);
		}
		struct sigaction action;
		std::memset(&action, 0, sizeof(action));
		action.sa_sigaction = ProfHandler;
		action.sa_flags = SA_SIGINFO | SA_RESTART;
		sigemptyset(&action.sa_mask);
		if (sigaction(SigProf, &action, nullptr) != 0)
		{
			ProbeLog("CPU sampler: sigaction failed\n");
			return;
		}
		pthread_t thread;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 64 * 1024);
		const int result = pthread_create(&thread, &attr, SamplerThread, nullptr);
		pthread_attr_destroy(&attr);
		ProbeLog("CPU sampler: %s (1 kHz per emulation thread)\n", result == 0 ? "started" : "thread creation failed");
	}

	bool Running()
	{
		return s_running.load(std::memory_order_relaxed);
	}

	static_assert(sizeof(sigset_t) <= 128, "SignalBlock keeps the old mask in 128 bytes");
	SignalBlock::SignalBlock()
	{
		if (!s_running.load(std::memory_order_relaxed))
			return;
		sigset_t set;
		sigemptyset(&set);
		sigaddset(&set, SigProf);
		sigset_t old;
		if (pthread_sigmask(SIG_BLOCK, &set, &old) == 0)
		{
			std::memcpy(m_old, &old, sizeof(old));
			m_on = true;
		}
	}
	SignalBlock::~SignalBlock()
	{
		if (!m_on)
			return;
		sigset_t old;
		std::memcpy(&old, m_old, sizeof(old));
		pthread_sigmask(SIG_SETMASK, &old, nullptr);
	}

	void LogInterval(double seconds)
	{
		if (!s_running.load(std::memory_order_relaxed))
			return;
		const int count = std::min(s_thread_count.load(std::memory_order_acquire), MaxThreads);
		unsigned old_buffer[MaxThreads];
		for (int i = 0; i < count; i++)
			old_buffer[i] = s_threads[i].active.fetch_xor(1, std::memory_order_acq_rel) & 1;
		// Let a handler that read the old buffer index finish its store.
		const timespec settle = {0, 2000000};
		nanosleep(&settle, nullptr);
		RefreshModules();
		for (int i = 0; i < count; i++)
		{
			ThreadSlot& t = s_threads[i];
			if (!t.thread.load(std::memory_order_acquire))
				continue;
			const unsigned b = old_buffer[i];
			const unsigned n = std::min(t.count[b].load(std::memory_order_acquire), MaxSamples);
			s_keys.resize(n);
			for (unsigned j = 0; j < n; j++)
				s_keys[j] = Classify(t.samples[b][j]);
			t.count[b].store(0, std::memory_order_release);
			if (n == 0)
				continue;
			std::sort(s_keys.begin(), s_keys.end());
			struct Entry
			{
				int64_t key;
				unsigned count;
			};
			std::vector<Entry> entries;
			for (unsigned j = 0; j < n;)
			{
				unsigned k = j;
				while (k < n && s_keys[k] == s_keys[j])
					k++;
				entries.push_back({s_keys[j], k - j});
				j = k;
			}
			const auto share = [n](int64_t kind, const std::vector<Entry>& list) {
				for (const Entry& e : list)
					if (e.key == kind)
						return 100.0 * e.count / n;
				return 0.0;
			};
			unsigned in_system = 0, in_modules = 0, unknown = 0; // charged to an eboot caller / in a module / nowhere
			for (const Entry& e : entries)
			{
				in_system += IsCallerKey(e.key) ? e.count : 0;
				in_modules += IsModuleKey(e.key) ? e.count : 0;
				unknown += IsUnknownKey(e.key) ? e.count : 0;
			}
			ProbeLog("CPU samples: thread=%s seconds=%.2f samples=%u per_second=%.0f jit_ee=%.1f%% jit_iop=%.1f%% "
					 "jit_vu0=%.1f%% jit_vu1=%.1f%% system_calls=%.1f%% modules=%.1f%% unknown=%.1f%% unnamed=%.1f%%\n",
				t.name, seconds, n, n / seconds, share(KindEERec, entries), share(KindIOPRec, entries),
				share(KindVU0Rec, entries), share(KindVU1Rec, entries), 100.0 * in_system / n, 100.0 * in_modules / n,
				100.0 * unknown / n, share(KindOther, entries));
			std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.count > b.count; });
			int shown = 0;
			for (const Entry& e : entries)
			{
				const bool via_system = IsCallerKey(e.key);
				if (e.key < 0 && !via_system && !IsModuleKey(e.key) && !IsUnknownKey(e.key))
					continue;
				if (shown++ >= 30 || e.count < 2)
					break;
				if (IsModuleKey(e.key))
				{
					// By 64-byte block: one hot block right after a syscall would mean the signal only lands when
					// the thread enters the kernel, not where it spends its time.
					const uint64_t code = static_cast<uint64_t>(KindModuleBase - e.key);
					ProbeLog("CPU sample: thread=%s pct=%.1f fn=[módulo %s +0x%llx]\n", t.name, 100.0 * e.count / n,
						s_modules[static_cast<size_t>(code >> 20)].name, static_cast<unsigned long long>((code & 0xfffffu) << 6));
					continue;
				}
				if (IsUnknownKey(e.key))
				{
					ProbeLog("CPU sample: thread=%s pct=%.1f fn=[desconocido 0x%llx]\n", t.name, 100.0 * e.count / n,
						static_cast<unsigned long long>(KindUnknownBase - e.key) << 20);
					continue;
				}
				const Symbol& s = s_symbols[static_cast<size_t>(via_system ? KindCallerBase - e.key : e.key)];
				ProbeLog("CPU sample: thread=%s pct=%.1f fn=%s%.150s\n", t.name, 100.0 * e.count / n,
					via_system ? "[sistema] " : "", &s_names[s.name]);
			}
		}
	}
} // namespace PS4CPUSampler
