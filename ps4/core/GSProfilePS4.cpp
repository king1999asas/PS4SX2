// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Called and reset on GS, never read concurrently by the CPU ticker.
#include "GSProfilePS4.h"
#include "GS/GSPerfMon.h"

#include <cstdio>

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
	if (flush_draws)
	{
		// GSState::GSFlushReason bits and REG_DIRTY bits, in their order.
		constexpr const char* reasons[16] = {"unknown", "reset", "context_change", "clut_change", "gs_transfer",
			"upload_dirty_tex", "upload_dirty_frame", "upload_dirty_zbuf", "local_to_local", "download_fifo",
			"save_state", "load_state", "auto_flush", "vsync", "gs_reopen", "vertex_count"};
		constexpr const char* regs[20] = {"ALPHA", "CLAMP", "COLCLAMP", "DIMX", "DTHE", "FBA", "FOGCOL", "FRAME",
			"MIPTBP1", "MIPTBP2", "PABE", "PRIM", "SCANMSK", "SCISSOR", "TEST", "TEX0", "TEX1", "TEXA", "XYOFFSET",
			"ZBUF"};
		char text[640];
		int length = std::snprintf(text, sizeof(text), "GS draw cuts: interval=%.3f draws=%llu reasons:", seconds,
			static_cast<unsigned long long>(flush_draws));
		for (u32 bit = 0; bit < 16 && length < static_cast<int>(sizeof(text)) - 48; bit++)
			if (flush_reasons[bit])
				length += std::snprintf(text + length, sizeof(text) - length, " %s=%llu", reasons[bit],
					static_cast<unsigned long long>(flush_reasons[bit]));
		length += std::snprintf(text + length, sizeof(text) - length, " | changed: none=%llu",
			static_cast<unsigned long long>(flush_no_dirty));
		for (u32 bit = 0; bit < 20 && length < static_cast<int>(sizeof(text)) - 32; bit++)
			if (flush_dirty[bit])
				length += std::snprintf(text + length, sizeof(text) - length, " %s=%llu", regs[bit],
					static_cast<unsigned long long>(flush_dirty[bit]));
		ProbeLog("%s\n", text);
	}
	for (auto& v : flush_reasons)
		v = 0;
	for (auto& v : flush_dirty)
		v = 0;
	flush_draws = flush_no_dirty = 0;
	if (vk_state_applies)
		ProbeLog("GS Vulkan state: interval=%.3f applies=%llu pipeline_binds=%llu texture_updates=%llu ubo_binds=%llu scissor_sets=%llu "
				 "dynamic_blend_sets=%llu\n",
			seconds, static_cast<unsigned long long>(vk_state_applies), static_cast<unsigned long long>(vk_pipeline_binds),
			static_cast<unsigned long long>(vk_texture_updates), static_cast<unsigned long long>(vk_ubo_binds),
			static_cast<unsigned long long>(vk_scissor_sets), static_cast<unsigned long long>(vk_dyn_blend_sets));
	vk_state_applies = vk_pipeline_binds = vk_texture_updates = vk_ubo_binds = vk_scissor_sets = vk_dyn_blend_sets = 0;
	if (pipe_changes)
	{
		char text[640];
		int length = std::snprintf(text, sizeof(text),
			"GS pipeline changes: interval=%.3f changes=%llu differ: vs=%llu ps=%llu dss=%llu blend=%llu colour_mask=%llu other=%llu | ps bits:",
			seconds, static_cast<unsigned long long>(pipe_changes), static_cast<unsigned long long>(pipe_vs),
			static_cast<unsigned long long>(pipe_ps), static_cast<unsigned long long>(pipe_dss),
			static_cast<unsigned long long>(pipe_bs), static_cast<unsigned long long>(pipe_cms),
			static_cast<unsigned long long>(pipe_other));
		for (const PSXor& e : pipe_ps_xor)
			if (e.count && length < static_cast<int>(sizeof(text)) - 48)
				length += std::snprintf(text + length, sizeof(text) - length, " %016llx:%016llx=%llu",
					static_cast<unsigned long long>(e.hi), static_cast<unsigned long long>(e.lo),
					static_cast<unsigned long long>(e.count));
		ProbeLog("%s\n", text);
	}
	pipe_changes = pipe_vs = pipe_ps = pipe_dss = pipe_bs = pipe_cms = pipe_other = 0;
	for (PSXor& e : pipe_ps_xor)
		e = {};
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
