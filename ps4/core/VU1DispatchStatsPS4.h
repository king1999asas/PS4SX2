// SPDX-License-Identifier: GPL-3.0+
#pragma once

// (AI-assisted) PS4: counters for how VU1 programs and JR/JALR targets are found, and for microcode
// uploads. Each counter has a single writer (the thread that runs VU1: MTVU, or the EE thread without
// it), so an increment is a plain load and store, never a locked add. The diagnostics report reads
// them every 5 seconds and logs the differences ("VU1 dispatch:").

#include <atomic>
#include <cstdint>

namespace PS4VU1Dispatch
{
	enum Counter : unsigned
	{
		MicroWrites,      // microcode uploads (VIF MPG, or the EE writing micro memory)
		MicroSame,        // of those, identical to what micro memory already held: not cleared
		MicroBytes,       // bytes uploaded that changed micro memory
		EntryHits,        // program starts found in the entry cache
		EntryMisses,      // program starts that went through mVUsearchProg
		ListSearches,     // searches of a start PC's program list (after a clear)
		ListCompares,     // programs compared during those searches
		NewPrograms,      // searches that found nothing and made a new program
		JitCalls,         // JR/JALR targets looked up in C (the generated code's cache missed)
		JitHits,          // of those, hits of the block's jump cache
		Count
	};

	inline std::atomic<uint64_t> g_counters[Count];

	inline void Add(Counter counter, uint64_t value = 1)
	{
		std::atomic<uint64_t>& c = g_counters[counter];
		c.store(c.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
	}

	inline uint64_t Get(Counter counter)
	{
		return g_counters[counter].load(std::memory_order_relaxed);
	}
} // namespace PS4VU1Dispatch
