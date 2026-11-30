// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) "Dibujo en paralelo": the GS thread stops calling the Vulkan driver (RADV) to record its
// commands. Every vkCmd* call is copied into a ring buffer and a worker thread on another core replays it
// on the real command buffer, in the same order. Calls that hand a command buffer to the GPU or reset it
// (vkQueueSubmit, vkEndCommandBuffer, ...) first wait until the worker has replayed everything.
// In Bee Movie's heavy scene RADV's recording work was ~15-20% of the GS thread. Needs proper testing.
#pragma once

#include <atomic>

namespace PS4VKWorker
{
	// Per game ("Dibujo en paralelo"). Read at each vkQueueSubmit: the mode only changes between command buffers.
	extern std::atomic<bool> requested;

	// After Vulkan::LoadVulkanDeviceFunctions: wraps the global vkCmd* entry points.
	void Install();

	// Heartbeat line (only while the worker has been used).
	void LogInterval(double seconds);
} // namespace PS4VKWorker
