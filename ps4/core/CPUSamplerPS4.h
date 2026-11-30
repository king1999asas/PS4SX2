// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) A CPU sampling profiler for the emulation threads (diagnostics only).
#pragma once

namespace PS4CPUSampler
{
	// Called by each emulation thread when it starts (PS4ThreadAffinity::PinCurrentThread). Up to 8 threads.
	void RegisterCurrentThread(const char* name);
	// Starts sampling the registered threads (and those registering later) about 1,000 times a second.
	// Loads the eboot's symbol table (CI's vm_boot.syms, packaged with the shaders) to name the functions.
	void Start();
	bool Running();
	// Every few seconds (the heartbeat): the samples since the last call, per thread, by function.
	void LogInterval(double seconds);

	// While sampling, keeps SIGPROF off the calling thread for a scope: around the Vulkan driver's waits and
	// submissions, which may not expect a signal to end their kernel waits. Nothing when not sampling.
	class SignalBlock
	{
		alignas(16) unsigned char m_old[128] = {}; // the previous sigset_t (16 bytes on Orbis, 128 on glibc)
		bool m_on = false;

	public:
		SignalBlock();
		~SignalBlock();
		SignalBlock(const SignalBlock&) = delete;
		SignalBlock& operator=(const SignalBlock&) = delete;
	};
} // namespace PS4CPUSampler
