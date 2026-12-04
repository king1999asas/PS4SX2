// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) EE-owned histograms plus MTVU VU1 samples, handed off through double buffers.
#include "EEHotspotsPS4.h"
#include "VU1DispatchStatsPS4.h"
#include "pcsx2/vtlb.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>

extern void ProbeLog(const char*, ...);

namespace PS4EEHotspots
{
	bool enabled = false;
	bool block_sampling_enabled = false;
	u32 block_sample_countdown = 0xffffffffU;
	namespace
	{
		struct VU1ProgramEntry
		{
			u64 runs = 0;
			u64 cycles = 0;
			u64 instruction = 0;
		};
		struct VU1MicroEntry
		{
			u64 segments = 0;
			u64 cycles = 0;
			u64 compile_blocks = 0;
			u64 compile_ns = 0;
			u64 compile_max_ns = 0;
		};
		constexpr u32 VU1ProgramCount = 0x4000 / 8;
		struct VU1ProgramBuffer
		{
			std::array<VU1ProgramEntry, VU1ProgramCount> entries{};
			std::array<VU1MicroEntry, VU1ProgramCount> micro_entries{};
		};
		std::array<VU1ProgramBuffer, 2> s_vu1_program_buffers{};
		std::atomic<u32> s_vu1_program_active{0};
		std::array<std::atomic<u32>, 2> s_vu1_program_writers{};
		std::atomic<bool> s_vu1_program_profile_enabled{false};

		struct Entry
		{
			u32 pc = 0;
			u32 count = 0;
		};
		struct Histogram
		{
			std::array<Entry, 4096> entries{};
			u32 samples = 0;
			u32 dropped = 0;
			void Add(u32 pc)
			{
				++samples;
				const u32 hash = ((pc >> 2) * 2654435761U) >> 20;
				for (u32 i = 0; i < 32; ++i)
				{
					auto& entry = entries[(hash + i) & 4095];
					if (entry.count == 0 || entry.pc == pc)
					{
						entry.pc = pc;
						++entry.count;
						return;
					}
				}
				++dropped;
			}
		};
		struct BlockMetadata
		{
			u32 pc = 0;
			u16 guest_words = 0;
			u16 host_bytes = 0;
		};
		struct BlockEntry
		{
			u32 pc = 0;
			u32 hits = 0;
			u64 guest_words = 0;
			u64 host_bytes = 0;
		};
		struct BlockHistogram
		{
			std::array<BlockEntry, 4096> entries{};
			u32 samples = 0;
			u32 dropped = 0;
			void Add(u32 pc, u32 guest_words, u32 host_bytes)
			{
				++samples;
				const u32 hash = ((pc >> 2) * 2654435761U) >> 20;
				for (u32 i = 0; i < 32; ++i)
				{
					auto& entry = entries[(hash + i) & 4095];
					if (entry.hits == 0 || entry.pc == pc)
					{
						entry.pc = pc;
						++entry.hits;
						entry.guest_words += guest_words;
						entry.host_bytes += host_bytes;
						return;
					}
				}
				++dropped;
			}
		};
		Histogram s_events, s_ipu, s_blocks;
		BlockHistogram s_weighted_blocks;
		std::array<BlockMetadata, 65536> s_block_metadata{};
		u64 s_access[2][2][64]{}; // read/write, 32/64 bits, register offset / 4.
		u64 s_workers[16]{};
		u32 s_pending[32]{};
		std::array<u32, 16> s_dumped_pcs{};
		u32 s_dumped_count = 0;
		u32 s_event_random = 0x4a39b70d;
		u32 s_ipu_random = 0x89abcdef;
		u32 s_block_random = 0x618b7a35;

		bool Select(u32& random, u32 mask)
		{
			random ^= random << 13;
			random ^= random >> 17;
			random ^= random << 5;
			return (random & mask) == 0;
		}

		// Logs up to 128 instruction words (512 bytes) around pc, in lines of 8,
		// once per address; never crosses the VTLB page, never calls a handler.
		void DumpCodeOnce(u32 pc)
		{
			for (u32 i = 0; i < s_dumped_count; ++i)
				if (s_dumped_pcs[i] == pc)
					return;
			if (s_dumped_count == s_dumped_pcs.size())
				return;
			const u32 page = pc & ~4095U;
			const u32 first = (pc & ~31U) - std::min(128U, (pc & ~31U) - page);
			const u32 length = std::min(512U, 4096U - (first - page));
			const auto mapping = vtlb_private::vtlbdata.vmap[first >> vtlb_private::VTLB_PAGE_BITS];
			if (mapping.isHandler(first))
				return;
			s_dumped_pcs[s_dumped_count++] = pc;
			for (u32 offset = 0; offset < length; offset += 32)
			{
				const u32 address = first + offset;
				u32 words[8];
				std::memcpy(words, reinterpret_cast<const void*>(mapping.assumePtr(address)), sizeof(words));
				ProbeLog("EE hotspot code: pc=%08x at=%08x %08x %08x %08x %08x %08x %08x %08x %08x\n", pc, address,
					words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
			}
		}

		void LogHistogram(const char* kind, Histogram& histogram)
		{
			ProbeLog("EE hotspots: kind=%s samples=%u dropped=%u metric=occurrences_not_CPU_time\n",
				kind, histogram.samples, histogram.dropped);
			std::array<Entry, 8> top{};
			for (const auto& entry : histogram.entries)
			{
				if (entry.count <= top.back().count)
					continue;
				top.back() = entry;
				std::sort(top.begin(), top.end(), [](const Entry& a, const Entry& b) { return a.count > b.count; });
			}
			for (const auto& entry : top)
			{
				if (!entry.count)
					break;
				ProbeLog("EE hotspot: kind=%s pc=%08x hits=%u sample_share_pct=%.2f\n", kind, entry.pc,
					entry.count, 100.0 * entry.count / histogram.samples);
				// Read the mapped RAM/ROM directly; never invoke a device handler for
				// diagnostics. Stay within one VTLB page, even at its boundary.
				// The reported PC is an event/call boundary, not an instruction-time sample.
				const u32 first = (entry.pc & ~15U) - ((entry.pc & 0xfff) >= 16 ? 16 : 0);
				const auto mapping = vtlb_private::vtlbdata.vmap[first >> vtlb_private::VTLB_PAGE_BITS];
				if (!mapping.isHandler(first))
				{
					u32 words[8]{};
					const u32 count = std::min(8U, (4096 - (first & 4095)) / 4);
					std::memcpy(words, reinterpret_cast<const void*>(mapping.assumePtr(first)), count * 4);
					ProbeLog("EE hotspot context: start=%08x words=%u data=%08x %08x %08x %08x %08x %08x %08x %08x\n",
						first, count, words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
					// The busiest code (first entry) is also dumped in full once, so a
					// native replacement for it can be written from the log.
					if (&entry == &top.front())
						DumpCodeOnce(entry.pc);
				}
			}
			histogram = {};
		}

		BlockMetadata FindBlockMetadata(u32 pc)
		{
			const u32 hash = ((pc >> 2) * 2654435761U) >> 16;
			for (u32 i = 0; i < 128; ++i)
			{
				const auto& metadata = s_block_metadata[(hash + i) & 65535];
				if (metadata.guest_words == 0 || metadata.pc == pc)
					return metadata;
			}
			return {};
		}

		void LogWeightedBlocks()
		{
			ProbeLog("EE block work: samples=%u dropped=%u metric=sampled_guest_words_not_CPU_time\n",
				s_weighted_blocks.samples, s_weighted_blocks.dropped);
			std::array<BlockEntry, 12> top{};
			for (const auto& entry : s_weighted_blocks.entries)
			{
				if (entry.guest_words <= top.back().guest_words)
					continue;
				top.back() = entry;
				std::sort(top.begin(), top.end(), [](const BlockEntry& a, const BlockEntry& b) {
					return a.guest_words > b.guest_words;
				});
			}
			for (const auto& entry : top)
			{
				if (!entry.hits)
					break;
				const u32 words = static_cast<u32>(entry.guest_words / entry.hits);
				const u32 host_bytes = static_cast<u32>(entry.host_bytes / entry.hits);
				ProbeLog("EE block work item: pc=%08x hits=%u guest_words=%u host_bytes=%u sampled_guest_words=%llu\n",
					entry.pc, entry.hits, words, host_bytes, static_cast<unsigned long long>(entry.guest_words));
				const auto mapping = vtlb_private::vtlbdata.vmap[entry.pc >> vtlb_private::VTLB_PAGE_BITS];
				if (!mapping.isHandler(entry.pc))
				{
					u32 opcodes[32]{};
					const u32 count = std::min({words, 32U, (4096 - (entry.pc & 4095)) / 4});
					std::memcpy(opcodes, reinterpret_cast<const void*>(mapping.assumePtr(entry.pc)), count * 4);
					for (u32 offset = 0; offset < count; offset += 8)
					{
						const u32 remaining = std::min(8U, count - offset);
						ProbeLog("EE block opcodes: pc=%08x offset=%u words=%u data=%08x %08x %08x %08x %08x %08x %08x %08x\n",
							entry.pc, offset, remaining, opcodes[offset], opcodes[offset + 1], opcodes[offset + 2],
							opcodes[offset + 3], opcodes[offset + 4], opcodes[offset + 5], opcodes[offset + 6],
							opcodes[offset + 7]);
					}
				}
			}
			s_weighted_blocks = {};
		}

		void LogVU1Programs(double seconds)
		{
			struct RankedProgram
			{
				u32 pc = 0;
				u64 runs = 0;
				u64 cycles = 0;
				u64 instruction = 0;
			};
			struct RankedMicro
			{
				u32 pc = 0;
				u64 segments = 0;
				u64 cycles = 0;
			};
			struct RankedCompile
			{
				u32 pc = 0;
				u64 blocks = 0;
				u64 elapsed_ns = 0;
				u64 max_ns = 0;
			};
			std::array<RankedProgram, 12> top{};
			std::array<RankedMicro, 12> top_micro{};
			std::array<RankedCompile, 12> top_compile{};
			u64 total_runs = 0;
			u64 total_cycles = 0;
			u64 total_micro_segments = 0;
			u64 total_micro_cycles = 0;
			u64 total_compile_blocks = 0;
			u64 total_compile_ns = 0;
			u64 max_compile_ns = 0;
			const u32 active = s_vu1_program_active.load(std::memory_order_relaxed) & 1;
			const u32 read_buffer = s_vu1_program_active.exchange(active ^ 1, std::memory_order_acq_rel);
			while (s_vu1_program_writers[read_buffer].load(std::memory_order_acquire) != 0)
			{
			}
			auto& entries = s_vu1_program_buffers[read_buffer].entries;
			for (u32 i = 0; i < VU1ProgramCount; ++i)
			{
				VU1ProgramEntry& entry = entries[i];
				const u64 runs = entry.runs;
				const u64 cycles = entry.cycles;
				if (runs)
				{
					total_runs += runs;
					total_cycles += cycles;
					RankedProgram candidate{i * 8, runs, cycles, entry.instruction};
					if (candidate.cycles > top.back().cycles)
					{
						top.back() = candidate;
						std::sort(top.begin(), top.end(), [](const RankedProgram& a, const RankedProgram& b) {
							return a.cycles > b.cycles;
						});
					}
				}

				const VU1MicroEntry& micro = s_vu1_program_buffers[read_buffer].micro_entries[i];
				if (micro.segments)
				{
					total_micro_segments += micro.segments;
					total_micro_cycles += micro.cycles;
					RankedMicro micro_candidate{i * 8, micro.segments, micro.cycles};
					if (micro_candidate.cycles > top_micro.back().cycles)
					{
						top_micro.back() = micro_candidate;
						std::sort(top_micro.begin(), top_micro.end(), [](const RankedMicro& a, const RankedMicro& b) {
							return a.cycles > b.cycles;
						});
					}
				}
				if (micro.compile_blocks)
				{
					total_compile_blocks += micro.compile_blocks;
					total_compile_ns += micro.compile_ns;
					max_compile_ns = std::max(max_compile_ns, micro.compile_max_ns);
					RankedCompile compile_candidate{i * 8, micro.compile_blocks, micro.compile_ns, micro.compile_max_ns};
					if (compile_candidate.elapsed_ns > top_compile.back().elapsed_ns)
					{
						top_compile.back() = compile_candidate;
						std::sort(top_compile.begin(), top_compile.end(), [](const RankedCompile& a, const RankedCompile& b) {
							return a.elapsed_ns > b.elapsed_ns;
						});
					}
				}
			}
			entries = {};
			s_vu1_program_buffers[read_buffer].micro_entries = {};
			ProbeLog("VU1 program profile: seconds=%.2f runs=%llu cycles=%llu metric=exact_guest_cycles_by_entry_pc dropped=0\n",
				seconds, static_cast<unsigned long long>(total_runs), static_cast<unsigned long long>(total_cycles));
			{
				// (AI-assisted) How programs and JR/JALR targets were found since the last report, and how
				// many microcode uploads changed nothing (not cleared). See VU1DispatchStatsPS4.h.
				static u64 s_last[PS4VU1Dispatch::Count] = {};
				u64 d[PS4VU1Dispatch::Count];
				for (unsigned i = 0; i < PS4VU1Dispatch::Count; i++)
				{
					const u64 now = PS4VU1Dispatch::Get(static_cast<PS4VU1Dispatch::Counter>(i));
					d[i] = now - s_last[i];
					s_last[i] = now;
				}
				const auto ull = [](u64 v) { return static_cast<unsigned long long>(v); };
				ProbeLog("VU1 dispatch: seconds=%.2f micro_writes=%llu micro_same=%llu micro_changed_bytes=%llu "
						 "entry_hits=%llu entry_misses=%llu list_searches=%llu list_compares=%llu new_programs=%llu "
						 "jit_calls=%llu jit_hits=%llu\n",
					seconds, ull(d[PS4VU1Dispatch::MicroWrites]), ull(d[PS4VU1Dispatch::MicroSame]),
					ull(d[PS4VU1Dispatch::MicroBytes]), ull(d[PS4VU1Dispatch::EntryHits]),
					ull(d[PS4VU1Dispatch::EntryMisses]), ull(d[PS4VU1Dispatch::ListSearches]),
					ull(d[PS4VU1Dispatch::ListCompares]), ull(d[PS4VU1Dispatch::NewPrograms]),
					ull(d[PS4VU1Dispatch::JitCalls]), ull(d[PS4VU1Dispatch::JitHits]));
			}
			for (const RankedProgram& program : top)
			{
				if (!program.runs)
					break;
				ProbeLog("VU1 program work item: pc=%04x runs=%llu cycles=%llu cycle_share_pct=%.2f avg_cycles=%llu instruction=%016llx\n",
					program.pc, static_cast<unsigned long long>(program.runs), static_cast<unsigned long long>(program.cycles),
					100.0 * static_cast<double>(program.cycles) / std::max<u64>(1, total_cycles),
					static_cast<unsigned long long>(program.cycles / program.runs),
					static_cast<unsigned long long>(program.instruction));
			}
			ProbeLog("VU1 microcode segment profile: seconds=%.2f segments=%llu cycles=%llu metric=exact_guest_cycles_between_dynamic_JR_JALR_dispatches\n",
				seconds, static_cast<unsigned long long>(total_micro_segments),
				static_cast<unsigned long long>(total_micro_cycles));
			for (const RankedMicro& segment : top_micro)
			{
				if (!segment.segments)
					break;
				ProbeLog("VU1 microcode work item: pc=%04x segments=%llu cycles=%llu cycle_share_pct=%.2f avg_cycles=%llu\n",
					segment.pc, static_cast<unsigned long long>(segment.segments),
					static_cast<unsigned long long>(segment.cycles),
					100.0 * static_cast<double>(segment.cycles) / std::max<u64>(1, total_micro_cycles),
					static_cast<unsigned long long>(segment.cycles / segment.segments));
			}
			ProbeLog("VU1 microcode compile profile: seconds=%.2f blocks=%llu total_ms=%.3f max_ms=%.3f metric=host_wall_time_on_compile_miss\n",
				seconds, static_cast<unsigned long long>(total_compile_blocks),
				static_cast<double>(total_compile_ns) / 1000000.0,
				static_cast<double>(max_compile_ns) / 1000000.0);
			for (const RankedCompile& compile : top_compile)
			{
				if (!compile.blocks)
					break;
				ProbeLog("VU1 microcode compile item: pc=%04x blocks=%llu total_ms=%.3f max_ms=%.3f avg_us=%.2f\n",
					compile.pc, static_cast<unsigned long long>(compile.blocks),
					static_cast<double>(compile.elapsed_ns) / 1000000.0,
					static_cast<double>(compile.max_ns) / 1000000.0,
					static_cast<double>(compile.elapsed_ns) / static_cast<double>(compile.blocks) / 1000.0);
			}
		}
	} // namespace

	void Reset(bool enable)
	{
		enabled = enable;
		s_dumped_count = 0;
		s_events = {};
		s_ipu = {};
		std::memset(s_access, 0, sizeof(s_access));
		std::memset(s_workers, 0, sizeof(s_workers));
		std::memset(s_pending, 0, sizeof(s_pending));
		s_event_random = 0x4a39b70d;
		s_ipu_random = 0x89abcdef;
	}

	void ResetBlockSampling(bool enable)
	{
		block_sampling_enabled = enable;
		s_blocks = {};
		s_weighted_blocks = {};
		s_block_metadata = {};
		s_block_random = 0x618b7a35;
		block_sample_countdown = enable ? 2048U : 0xffffffffU;
	}

	void RegisterBlock(u32 pc, u32 guest_words, u32 host_bytes)
	{
		if (!block_sampling_enabled || guest_words == 0)
			return;
		const u32 hash = ((pc >> 2) * 2654435761U) >> 16;
		for (u32 i = 0; i < 128; ++i)
		{
			auto& metadata = s_block_metadata[(hash + i) & 65535];
			if (metadata.guest_words == 0 || metadata.pc == pc)
			{
				metadata.pc = pc;
				metadata.guest_words = static_cast<u16>(std::min(guest_words, 65535U));
				metadata.host_bytes = static_cast<u16>(std::min(host_bytes, 65535U));
				return;
			}
		}
	}

	void RecordBlock(u32 pc)
	{
		if (block_sampling_enabled)
		{
			s_blocks.Add(pc);
			const BlockMetadata metadata = FindBlockMetadata(pc);
			s_weighted_blocks.Add(pc, metadata.guest_words, metadata.host_bytes);
		}
		// Vary the interval to avoid aliasing with a repeating guest loop. This is
		// an execution-frequency sample, so it still needs proper testing before
		// being used to justify a permanent optimization.
		s_block_random ^= s_block_random << 13;
		s_block_random ^= s_block_random >> 17;
		s_block_random ^= s_block_random << 5;
		block_sample_countdown = block_sampling_enabled ? 2048U + (s_block_random & 2047U) : 0xffffffffU;
	}

	void ResetVU1ProgramProfile(bool enable)
	{
		s_vu1_program_profile_enabled.store(false, std::memory_order_relaxed);
		s_vu1_program_active.store(0, std::memory_order_relaxed);
		for (std::atomic<u32>& writers : s_vu1_program_writers)
			writers.store(0, std::memory_order_relaxed);
		for (VU1ProgramBuffer& buffer : s_vu1_program_buffers)
		{
			buffer.entries = {};
			buffer.micro_entries = {};
		}
		s_vu1_program_profile_enabled.store(enable, std::memory_order_relaxed);
	}

	void RecordVU1Program(u32 pc, u64 cycles, u64 instruction)
	{
		if (!s_vu1_program_profile_enabled.load(std::memory_order_relaxed) || pc >= 0x4000)
			return;
		for (;;)
		{
			const u32 buffer_index = s_vu1_program_active.load(std::memory_order_acquire) & 1;
			s_vu1_program_writers[buffer_index].fetch_add(1, std::memory_order_acquire);
			if (buffer_index != (s_vu1_program_active.load(std::memory_order_acquire) & 1))
			{
				s_vu1_program_writers[buffer_index].fetch_sub(1, std::memory_order_release);
				continue;
			}
			VU1ProgramEntry& entry = s_vu1_program_buffers[buffer_index].entries[(pc & ~7U) >> 3];
			++entry.runs;
			entry.cycles += cycles;
			entry.instruction = instruction;
			s_vu1_program_writers[buffer_index].fetch_sub(1, std::memory_order_release);
			return;
		}
	}

	bool VU1ProgramProfileEnabled()
	{
		return s_vu1_program_profile_enabled.load(std::memory_order_relaxed);
	}

	void RecordVU1MicroProfile(const u16* pc_indices, const u64* segments_by_pc, const u64* cycles_by_pc,
		u32 touched_count)
	{
		if (!s_vu1_program_profile_enabled.load(std::memory_order_relaxed) || !touched_count)
			return;
		for (;;)
		{
			const u32 buffer_index = s_vu1_program_active.load(std::memory_order_acquire) & 1;
			s_vu1_program_writers[buffer_index].fetch_add(1, std::memory_order_acquire);
			if (buffer_index != (s_vu1_program_active.load(std::memory_order_acquire) & 1))
			{
				s_vu1_program_writers[buffer_index].fetch_sub(1, std::memory_order_release);
				continue;
			}
			for (u32 i = 0; i < touched_count; ++i)
			{
				const u32 pc_index = pc_indices[i];
				if (pc_index >= VU1ProgramCount)
					continue;
				VU1MicroEntry& entry = s_vu1_program_buffers[buffer_index].micro_entries[pc_index];
				entry.segments += segments_by_pc[pc_index];
				entry.cycles += cycles_by_pc[pc_index];
			}
			s_vu1_program_writers[buffer_index].fetch_sub(1, std::memory_order_release);
			return;
		}
	}

	void RecordVU1Compile(u32 pc, u64 elapsed_ns)
	{
		if (!s_vu1_program_profile_enabled.load(std::memory_order_relaxed) || elapsed_ns == 0)
			return;
		const u32 pc_index = (pc & 0x3ff8) >> 3;
		if (pc_index >= VU1ProgramCount)
			return;
		for (;;)
		{
			const u32 buffer_index = s_vu1_program_active.load(std::memory_order_acquire) & 1;
			s_vu1_program_writers[buffer_index].fetch_add(1, std::memory_order_acquire);
			if (buffer_index != (s_vu1_program_active.load(std::memory_order_acquire) & 1))
			{
				s_vu1_program_writers[buffer_index].fetch_sub(1, std::memory_order_release);
				continue;
			}
			VU1MicroEntry& entry = s_vu1_program_buffers[buffer_index].micro_entries[pc_index];
			++entry.compile_blocks;
			entry.compile_ns += elapsed_ns;
			entry.compile_max_ns = std::max(entry.compile_max_ns, elapsed_ns);
			s_vu1_program_writers[buffer_index].fetch_sub(1, std::memory_order_release);
			return;
		}
	}

	void SampleEvent(u32 pc, u32 pending)
	{
		if (!enabled || !Select(s_event_random, 255))
			return;
		s_events.Add(pc);
		while (pending)
		{
			++s_pending[std::countr_zero(pending)];
			pending &= pending - 1;
		}
	}

	void RecordIPU(u32 pc, u32 address, bool write, bool wide)
	{
		if (!enabled)
			return;
		++s_access[write][wide][(address & 255) >> 2];
		if (!write && Select(s_ipu_random, 1023))
			s_ipu.Add(pc);
	}

	void RecordWorker(u32 command)
	{
		if (enabled)
			++s_workers[command & 15];
	}

	// (AI-assisted) SYSCALL, by call number (the caller checks enabled). EE thread only.
	static u64 s_syscalls[256];
	void RecordSyscall(u8 call)
	{
		++s_syscalls[call];
	}

	void LogInterval(double seconds)
	{
		if (seconds <= 0)
			return;
		if (s_vu1_program_profile_enabled.load(std::memory_order_relaxed))
			LogVU1Programs(seconds);
		if (block_sampling_enabled)
		{
			LogHistogram("JIT_block_entry_random_1of2048to4095", s_blocks);
			LogWeightedBlocks();
		}
		if (!enabled)
			return;
		LogHistogram("event_entry_1of256", s_events);
		LogHistogram("IPU_read_boundary_1of1024", s_ipu);
		for (unsigned bit = 0; bit < 32; ++bit)
		{
			if (s_pending[bit])
				ProbeLog("EE pending: bit=%u sampled_events=%u\n", bit, s_pending[bit]);
			s_pending[bit] = 0;
		}
		for (unsigned write = 0; write < 2; ++write)
			for (unsigned wide = 0; wide < 2; ++wide)
				for (unsigned reg = 0; reg < 64; ++reg)
				{
					auto& count = s_access[write][wide][reg];
					if (count)
						ProbeLog("IPU access: write=%u bits=%u addr=%08x calls=%llu calls_per_second=%.0f\n",
							write, wide ? 64 : 32, 0x10002000 + reg * 4, static_cast<unsigned long long>(count), count / seconds);
					count = 0;
				}
		{
			u64 total = 0;
			u8 top[8] = {};
			unsigned found = 0;
			for (unsigned call = 0; call < 256; ++call)
			{
				const u64 count = s_syscalls[call];
				total += count;
				if (!count)
					continue;
				unsigned at = found < 8 ? found++ : 8;
				while (at > 0 && s_syscalls[top[at - 1]] < count)
				{
					if (at < 8)
						top[at] = top[at - 1];
					--at;
				}
				if (at < 8)
					top[at] = static_cast<u8>(call);
			}
			if (total)
			{
				char text[256];
				int length = 0;
				for (unsigned i = 0; i < found && length < static_cast<int>(sizeof(text)) - 24; ++i)
					length += std::snprintf(text + length, sizeof(text) - length, "%s%02x:%.0f", i ? "," : "",
						top[i], s_syscalls[top[i]] / seconds);
				ProbeLog("EE syscalls: seconds=%.2f per_second=%.0f top_call_per_second=%s\n", seconds, total / seconds,
					found ? text : "-");
			}
			std::memset(s_syscalls, 0, sizeof(s_syscalls));
		}
		for (unsigned command = 0; command < 16; ++command)
		{
			if (s_workers[command])
				ProbeLog("IPU worker calls: command=%u calls=%llu calls_per_second=%.0f\n", command,
					static_cast<unsigned long long>(s_workers[command]), s_workers[command] / seconds);
			s_workers[command] = 0;
		}
	}
} // namespace PS4EEHotspots
