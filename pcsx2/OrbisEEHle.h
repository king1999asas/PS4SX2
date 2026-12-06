// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

// PS5 port (vk-285-102/103): GetThreadId (EE syscall 0x2f) answered from a cache while the running thread can't
// have changed. Shadow of the Colossus's heavy view makes ~143,000 GetThreadId calls a second (of ~315,000
// syscalls, vk-285-101's [eesys] line). Each one ran the kernel's exception entry, its syscall dispatch, the
// context restore and the ERET, and the ERET forced an event test 4 cycles on.
//
// The PS2 kernel changes threads only inside its exception handlers, which all leave through ERET. So:
// - seq counts every exception entry (cpuException) and every ERET;
// - an exception entry remembers where it came from (its EPC and the stack pointer); when the ERET that
//   follows (with no other exception in between) returns there -- EPC, or EPC + 4 after a syscall, with the
//   same stack pointer -- the same thread runs again: a cache that held before the exception still holds, and
//   an ERET that ends a GetThreadId call records v0's low 64 bits as the id;
// - an ERET anywhere else (another thread, a new thread's start) or a second exception before the ERET
//   leaves the cache stale until the next GetThreadId call goes to the kernel.
// vk-285-102 kept the cache only across the GetThreadId calls themselves (~60K of the 143K calls a second
// answered); vk-285-103 keeps it across the other syscalls and interrupts that return to the same thread.
// The cache answers unless flags/nohletid (vk-285-105: on by default, after vk-285-104's check mode found no
// mismatch in ~130,000 checks a second); with the flag every call goes to the kernel, and the calls the cache could
// have answered are compared with the kernel's answer ([eefast] checked/mismatched). v0's upper 64 bits are
// left as they are (the kernel's restore leaves the caller's there). Needs proper testing.

#include "R5900.h"
#include "OrbisEEDiag.h"
#if defined(PCSX2_PS4_VM_BOOT)
#include "Config.h"
#endif

// vk-285-107: a cache line of its own (the EE thread writes it at every exception and ERET).
struct alignas(64) OrbisTidCache
{
	u64 seq = 1;
	u64 valid_seq = 0; // seq at which value is the running thread's id (0: never)
	u64 value = 0;
	u64 ex_seq = 0; // the seq of the exception in flight (0: none, or one that can't be matched)
	u32 ex_pc = 0; // its EPC
	u32 ex_sp = 0; // and the stack pointer it interrupted
	bool ex_tid = false; // it is a GetThreadId call to record
	bool tid_pending = false; // a GetThreadId SYSCALL is about to raise its exception
	bool check = false; // that call is one the cache could have answered
	// (AI-assisted) PS4: RotateThreadReadyQueue spins (OrbisYieldFastForward below).
	bool yield_pending = false; // a RotateThreadReadyQueue (0x2b) SYSCALL is about to raise its exception
	bool ex_yield = false; // the exception in flight is that call
	bool ex_short = false; // and it came within YieldSpinCycles of the last yield's return, from the same call
	bool yield_ff = false; // the event test right after this ERET fast-forwards
	bool yield_ret_valid = false; // the last yield returned to a thread waiting in a yield (yield_pc)
	u8 streak_count = 0; // threads (stack pointers) seen in the current run of quick yields
	u32 yield_pc = 0; // where the last yield returned to (the call + 4)
	u32 streak_sps[8] = {};
	u32 yield_priority = 0; // a0 of the last RotateThreadReadyQueue call
	u64 ex_cycle = 0; // cpuRegs.cycle at the exception entry
	u64 yield_cycle = 0; // cpuRegs.cycle when the last yield returned (or after its fast-forward)
	u64 yield_ff_seq = 0; // seq right after that ERET: no exception may come before the event test
	u64 expected = 0;
};
extern OrbisTidCache g_orbis_tid;

#if defined(PCSX2_PS4_VM_BOOT)
// (AI-assisted) PS4, "Atajos del kernel" (main.cpp; on unless /data/PPsuperIA2/vm-no-kernel-hle).
//
// Threads that wait by calling RotateThreadReadyQueue in a loop (KH2's prologue video: ~150,000 calls a
// second, 2/3 of the EE's time with two event tests per call) give the CPU only to each other: the threads
// of their own priority. PKG-86 caught one thread getting the CPU straight back; KH2 has several taking
// turns (none kept it). Here a yield is quick when it comes within YieldSpinCycles of the previous yield's
// return, from the same call: the thread got the CPU and gave it away again at once. Once every thread of
// the round has done that (a thread seen again in a run of quick yields, the same thread included), none
// of them works between its yields and nothing they wait for can change before the next event:
// interrupts, DMA, the IOP, the VUs and lower-priority threads all advance with the scheduled events. So,
// as the recompiler's wait loop detection does for loops that only read (EmuConfig.Speedhacks.WaitLoop,
// upstream), the event test that follows each such ERET moves cpuRegs.cycle to the next event (at most
// eeWaitCycles, 3072, on). The loops run fewer times per emulated second and find the same state. A slow
// yield (a thread that worked) or any other exception in between starts the run again. Needs proper testing.
extern bool g_ps4_yield_ff;
extern u64 g_ps4_yield_calls, g_ps4_yield_kept, g_ps4_yield_switched, g_ps4_yield_spins, g_ps4_yield_ffs,
	g_ps4_yield_ff_cycles;
static constexpr u64 YieldSpinCycles = 2048;
#endif

// SYSCALL 0x2f, before the exception: true when answered here (the caller returns without raising it).
static __fi bool OrbisTidSyscall()
{
	OrbisTidCache& t = g_orbis_tid;
	const bool hit = t.valid_seq == t.seq;
	if (hit && g_orbis_hle_tid.load(std::memory_order_relaxed))
	{
		cpuRegs.GPR.n.v0.UD[0] = t.value;
		g_orbis_tid_hits++;
		return true;
	}
	t.check = hit;
	t.expected = t.value;
	t.tid_pending = true;
	return false;
}

// Every exception entry, before cpuException changes anything: pc is the EPC to be (SYSCALL has already moved
// it back to the SYSCALL). Not matched: one in a branch delay slot (EPC is the branch then) and one taken with
// EXL already set (EPC keeps the outer exception's return).
static __fi void OrbisTidException(u32 bd)
{
	OrbisTidCache& t = g_orbis_tid;
	t.seq++;
	t.ex_seq = (bd || cpuRegs.CP0.n.Status.b.EXL) ? 0 : t.seq;
	t.ex_pc = cpuRegs.pc;
	t.ex_sp = cpuRegs.GPR.n.sp.UL[0];
	t.ex_tid = t.tid_pending;
	t.tid_pending = false;
#if defined(PCSX2_PS4_VM_BOOT)
	t.ex_yield = t.yield_pending;
	t.yield_pending = false;
	// An unrelated or unmatched exception breaks the sequence of idle yields.
	if (!t.ex_yield || t.ex_seq == 0)
	{
		t.yield_ret_valid = false;
		t.streak_count = 0;
	}
	t.ex_cycle = cpuRegs.cycle;
	t.ex_short = t.ex_yield && t.yield_ret_valid && cpuRegs.pc + 4 == t.yield_pc && t.ex_cycle >= t.yield_cycle &&
	             t.ex_cycle - t.yield_cycle < YieldSpinCycles;
#endif
}

// ERET, after the new pc is set.
static __fi void OrbisTidEret()
{
	OrbisTidCache& t = g_orbis_tid;
	const bool same_thread = t.ex_seq != 0 && t.ex_seq == t.seq &&
		(cpuRegs.pc == t.ex_pc || cpuRegs.pc == t.ex_pc + 4) && cpuRegs.GPR.n.sp.UL[0] == t.ex_sp;
#if defined(PCSX2_PS4_VM_BOOT)
	// A yield's ERET with no other exception in between, to a thread waiting at the same call (itself or another).
	const bool yield_return = t.ex_yield && t.ex_seq != 0 && t.ex_seq == t.seq && cpuRegs.pc == t.ex_pc + 4;
#endif
	const bool held = t.valid_seq == t.ex_seq - 1; // valid just before that exception
	t.seq++;
	if (same_thread)
	{
		if (t.ex_tid)
		{
			const u64 id = cpuRegs.GPR.n.v0.UD[0];
			if (t.check)
			{
				g_orbis_tid_checks++;
				if (id != t.expected)
					g_orbis_tid_mismatches++;
			}
			t.value = id;
			t.valid_seq = t.seq;
		}
		else if (held)
			t.valid_seq = t.seq;
	}
#if defined(PCSX2_PS4_VM_BOOT)
	if (t.ex_yield)
	{
		if (!yield_return)
		{
			t.yield_ret_valid = false;
			t.streak_count = 0;
		}
		else
		{
			if (same_thread)
				g_ps4_yield_kept++;
			else
				g_ps4_yield_switched++;
			const u32 sp = cpuRegs.GPR.n.sp.UL[0];
			if (!t.ex_short)
				t.streak_count = 0;
			bool round = false;
			for (unsigned i = 0; i < t.streak_count && !round; ++i)
				round = t.streak_sps[i] == sp;
			if (round)
			{
				g_ps4_yield_spins++;
				if (g_ps4_yield_ff)
				{
					t.yield_ff = true;
					t.yield_ff_seq = t.seq;
				}
			}
			else
			{
				if (t.streak_count == sizeof(t.streak_sps) / sizeof(t.streak_sps[0]))
					t.streak_count = 0;
				t.streak_sps[t.streak_count++] = sp;
			}
			t.yield_pc = cpuRegs.pc;
			t.yield_cycle = cpuRegs.cycle;
			t.yield_ret_valid = true;
		}
	}
#endif
	t.ex_seq = 0;
	t.ex_tid = false;
#if defined(PCSX2_PS4_VM_BOOT)
	t.ex_yield = false;
#endif
}

#if defined(PCSX2_PS4_VM_BOOT)
// SYSCALL, before the exception (the call number as SYSCALL computes it).
static __fi void OrbisYieldSyscall(u8 call)
{
	if (call == 0x2b) // RotateThreadReadyQueue
	{
		g_ps4_yield_calls++;
		OrbisTidCache& t = g_orbis_tid;
		const u32 priority = cpuRegs.GPR.n.a0.UL[0];
		// The same syscall site can rotate different ready queues.
		if (priority != t.yield_priority)
			t.yield_ret_valid = false;
		t.yield_priority = priority;
		t.yield_pending = true;
	}
}

// The end of _cpuEventTest_Shared, once the next event is scheduled: the fast-forward a spinning yield asked
// for, if nothing came in between (no exception since its ERET, still at its return address).
static __fi void OrbisYieldFastForward()
{
	OrbisTidCache& t = g_orbis_tid;
	if (!t.yield_ff) [[likely]]
		return;
	t.yield_ff = false;
	if (t.yield_ff_seq != t.seq || cpuRegs.pc != t.yield_pc || !EmuConfig.Speedhacks.WaitLoop)
		return;
	const s64 ahead = static_cast<s64>(cpuRegs.nextEventCycle - cpuRegs.cycle);
	if (ahead <= 0)
		return;
	cpuRegs.cycle += static_cast<u64>(ahead);
	t.yield_cycle = cpuRegs.cycle;
	g_ps4_yield_ffs++;
	g_ps4_yield_ff_cycles += static_cast<u64>(ahead);
}
#endif
