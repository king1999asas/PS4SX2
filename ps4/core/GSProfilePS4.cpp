// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Called and reset on GS, never read concurrently by the CPU ticker.
#include "GSProfilePS4.h"
#include "GS/GSPerfMon.h"

extern void ProbeLog(const char* format, ...);

void PS4GSProfile::LogInterval(double seconds)
{
	if (!enabled)
		return;
	ProbeLog("GS workload: averages_per_emulated_frame prim=%.0f draws=%.0f draw_calls=%.0f "
			 "readbacks=%.1f uploads=%.1f copies=%.1f barriers=%.1f render_passes=%.1f\n",
		g_perfmon.Get(GSPerfMon::Prim), g_perfmon.Get(GSPerfMon::Draw),
		g_perfmon.Get(GSPerfMon::DrawCalls), g_perfmon.Get(GSPerfMon::Readbacks),
		g_perfmon.Get(GSPerfMon::TextureUploads), g_perfmon.Get(GSPerfMon::TextureCopies),
		g_perfmon.Get(GSPerfMon::Barriers), g_perfmon.Get(GSPerfMon::RenderPasses));
	constexpr const char* names[] = {"reuse_fence", "explicit_wait", "fence_counter", "acquire",
		"submit", "present", "idle", "pipeline", "shader", "hw_draw", "vk_render",
		"texture_update", "readback", "sw_sprite", "flush_prim", "vertex_trace", "tc_lookup_source", "tc_lookup_target",
		"tc_find_source", "tc_search_targets", "tc_source_hit", "tc_create_source", "fence_wait_gpu", "frame_cleanup", "flip_wait", "stream_wait", "flip_poll", "blank_flip",
		"vk_setup", "vk_pass", "vk_upload", "vk_bind", "vk_send", "vk_after"};
	static_assert(std::size(names) == Count);
	for (unsigned i = 0; i < Count; i++)
	{
		auto& c = counters[i];
		if (c.calls)
		{
			// Raw sampled wall time only: do not sum nested scopes or label it CPU usage.
			// Short-call clock overhead and sampling variance need proper console testing.
			ProbeLog("GS timing: interval=%.3f scope=%s calls=%llu samples=%llu sampled_wall_ms=%.3f "
					 "sample_max_ms=%.3f inclusive=yes\n",
				seconds, names[i],
				static_cast<unsigned long long>(c.calls), static_cast<unsigned long long>(c.samples),
				Common::Timer::ConvertValueToMilliseconds(c.elapsed),
				Common::Timer::ConvertValueToMilliseconds(c.maximum));
		}
		c.calls = c.samples = 0;
		c.elapsed = c.maximum = 0;
	}
	if (flip_poll_success || flip_poll_timeout || flip_poll_not_ready || flip_poll_other)
		ProbeLog("GS flip polls: interval=%.3f done=%llu timeout=%llu not_ready=%llu other=%llu last_other=%d\n", seconds,
			static_cast<unsigned long long>(flip_poll_success), static_cast<unsigned long long>(flip_poll_timeout),
			static_cast<unsigned long long>(flip_poll_not_ready), static_cast<unsigned long long>(flip_poll_other),
			flip_poll_last_other);
	flip_poll_success = flip_poll_timeout = flip_poll_not_ready = flip_poll_other = 0;
	constexpr const char* gif_names[] = {"packed_unknown", "packed_ad_only", "packed_stq_rgbaxyzf2",
		"packed_stq_rgbaxyz2", "reglist", "image", "image2", "other"};
	static_assert(std::size(gif_names) == GIFCount);
	for (unsigned i = 0; i < GIFCount; i++)
	{
		auto& c = gif_counters[i];
		if (c.calls)
		{
			ProbeLog("GS GIF path timing: interval=%.3f kind=%s calls=%llu samples=%llu sampled_wall_ms=%.3f "
					 "sample_max_ms=%.3f sample_ratio=1/256 inclusive=yes\n",
				seconds, gif_names[i],
				static_cast<unsigned long long>(c.calls), static_cast<unsigned long long>(c.samples),
				Common::Timer::ConvertValueToMilliseconds(c.elapsed),
				Common::Timer::ConvertValueToMilliseconds(c.maximum));
		}
		c.calls = c.samples = 0;
		c.elapsed = c.maximum = 0;
	}
}
