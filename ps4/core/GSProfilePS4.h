// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) GS-owned wall-time measurements; nested scopes are inclusive.
#pragma once

#if defined(PCSX2_PS4_VM_BOOT)
#include "common/Pcsx2Defs.h"
#include "common/Timer.h"
#include <atomic>

namespace PS4GSProfile
{
	// First nine values match VKOrbisTiming's existing Vulkan call sites.
	enum Kind
	{
		ReuseFence,
		ExplicitWait,
		FenceCounter,
		Acquire,
		Submit,
		Present,
		Idle,
		Pipeline,
		Shader,
		HWDraw,
		VKRender,
		TextureUpdate,
		Readback,
		SWSprite,
		FlushPrim,     // GSState::FlushPrim: one batch of primitives, vertex trace and draw included
		VertexTrace,   // GSVertexTrace::Update: the batch's bounds, colours and texture coordinates
		TCLookupSource, // GSTextureCache::LookupSource: the texture a draw reads
		TCLookupTarget, // GSTextureCache::LookupDrawTarget: the render target or depth buffer
		TCFindSource,   // LookupSource: the search of the page's source list (FindSourceInMap)
		TCSearchTargets, // LookupSource: no source cached, the search of render targets to read from
		TCSourceHit,    // LookupSource: a cached source's refresh (target alpha, region, palette)
		TCCreateSource, // LookupSource: a new source (CreateSource)
		FenceWaitGPU,   // WaitForCommandBufferCompletion: vkWaitForFences only (every call timed)
		FrameCleanup,   // CommandBufferCompleted: the finished frame's deferred frees and queries (every call)
		FlipWait,       // BeginPresent: waiting for the previous frame's flip (its GPU work) to be out (every call)
		StreamWait,     // VKStreamBuffer: waiting for the GPU to free stream buffer space (every call)
		FlipPoll,       // PS4CompleteDeferredFlip's non-blocking path once the fence reads as done (every call)
		BlankFlip,      // RenderBlankFrame: waiting for the previous frame's flip (every call)
		// GSDeviceVK::RenderHW's phases (PhaseScope, 1 draw in 64): state set-up (constant buffers, textures,
		// pipeline selector), render pass and targets, vertex/index upload, pipeline and descriptor binding,
		// the draw commands, and the rest (second passes).
		VKSetup,
		VKPass,
		VKUpload,
		VKBind,
		VKSend,
		VKAfter,
		Count
	};
	enum GIFKind
	{
		GIFPackedUnknown,
		GIFPackedADOnly,
		GIFPackedSTQRGBAXYZF2,
		GIFPackedSTQRGBAXYZ2,
		GIFReglist,
		GIFImage,
		GIFImage2,
		GIFOther,
		GIFCount
	};
	struct Counter
	{
		u64 calls = 0, samples = 0;
		Common::Timer::Value elapsed = 0, maximum = 0;
		u32 random = 0x47535035;
	};
	struct GIFCounter
	{
		u64 calls = 0, samples = 0;
		Common::Timer::Value elapsed = 0, maximum = 0;
		u32 random = 0x47494635;
	};
	inline Counter counters[Count];
	// (AI-assisted) Why each draw was cut from the next (GSState::FlushDraw): its GSFlushReason bit, and the
	// registers that changed since the draw before it (GSState's REG_DIRTY bits, 20 of them). GS thread.
	inline u64 flush_reasons[16] = {};
	inline u64 flush_dirty[24] = {};
	inline u64 flush_draws = 0, flush_no_dirty = 0;
	// (AI-assisted) PS4CompleteDeferredFlip's non-blocking fence checks, by result (GS thread).
	inline u64 flip_poll_success = 0, flip_poll_timeout = 0, flip_poll_not_ready = 0, flip_poll_other = 0;
	inline int flip_poll_last_other = 0;
	// (AI-assisted) Vulkan state each draw changes (GSDeviceVK::ApplyTFXState), to see what the per-draw driver
	// time goes to: a pipeline bind re-emits the most state in RADV. GS thread.
	inline u64 vk_state_applies = 0, vk_pipeline_binds = 0, vk_texture_updates = 0, vk_ubo_binds = 0, vk_scissor_sets = 0,
		vk_dyn_blend_sets = 0;
	// (AI-assisted) "Agrupar dibujos" (upstream's draw buffering): draws kept apart in another buffer instead of
	// cutting, and the cuts it couldn't avoid (GSState::CheckFlushes). Counted whenever the option is on.
	enum class EffectFilter { Off, Particles, GlowsAndReflections };
	inline std::atomic<EffectFilter> effect_filter{EffectFilter::Off};
	inline std::atomic<u64> skipped_reflection_candidates{0};
	inline std::atomic<u64> skipped_particle_draws{0};
	inline u64 drawbuf_kept = 0, drawbuf_flushed = 0;
	// (AI-assisted) What differed from the previous draw when the Vulkan pipeline changed (GSDeviceVK::
	// BindDrawPipeline), and the pixel shader selector bits that changed most. GS thread, full diagnostics.
	inline u64 pipe_changes = 0, pipe_vs = 0, pipe_ps = 0, pipe_dss = 0, pipe_bs = 0, pipe_cms = 0, pipe_other = 0;
	struct PSXor
	{
		u64 lo, hi, count;
	};
	inline PSXor pipe_ps_xor[8] = {};
	inline void CountPipelineChange(bool vs, u64 ps_lo, u64 ps_hi, bool dss, bool bs, bool cms, bool other)
	{
		pipe_changes++;
		pipe_vs += vs;
		pipe_ps += (ps_lo | ps_hi) != 0;
		pipe_dss += dss;
		pipe_bs += bs;
		pipe_cms += cms;
		pipe_other += other;
		if (!(ps_lo | ps_hi))
			return;
		PSXor* least = &pipe_ps_xor[0];
		for (PSXor& e : pipe_ps_xor)
		{
			if (e.count && e.lo == ps_lo && e.hi == ps_hi)
			{
				e.count++;
				return;
			}
			if (e.count < least->count)
				least = &e;
		}
		*least = {ps_lo, ps_hi, 1};
	}
	inline GIFCounter gif_counters[GIFCount];
	inline bool enabled = false; // Set before opening GS; thereafter GS is sole owner.
	inline void CountFlush(u32 reason, u32 dirty)
	{
		if (!enabled)
			return;
		++flush_draws;
		for (u32 bit = 0; bit < 16; bit++)
			flush_reasons[bit] += (reason >> bit) & 1;
		if (!dirty)
			++flush_no_dirty;
		for (u32 bit = 0; bit < 24; bit++)
			flush_dirty[bit] += (dirty >> bit) & 1;
	}
	class Scope
	{
		Counter* m_counter = nullptr;
		Common::Timer::Value m_start = 0;

	public:
		explicit Scope(Kind kind)
		{
			if (!enabled)
				return;
			auto& c = counters[kind];
			++c.calls;
			if (kind == HWDraw || kind == VKRender || kind == TextureUpdate || kind == SWSprite || (kind >= FlushPrim && kind < FenceWaitGPU))
			{
				c.random = c.random * 1664525U + 1013904223U;
				if ((c.random >> 26) != 0) // Time roughly 1/64 hot calls.
					return;
			}
			m_counter = &c;
			m_start = Common::Timer::GetCurrentValue();
		}
		~Scope()
		{
			if (!m_counter)
				return;
			const auto duration = Common::Timer::GetCurrentValue() - m_start;
			++m_counter->samples;
			m_counter->elapsed += duration;
			if (duration > m_counter->maximum)
				m_counter->maximum = duration;
		}
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;
	};
	// (AI-assisted) Consecutive phases of one call, all timed on the same 1 call in 64 (chosen when the first
	// one starts): each phase counts every call; the timed calls add samples and time.
	class PhaseScope
	{
		Kind m_kind;
		bool m_timed = false;
		Common::Timer::Value m_start = 0;
		static void Record(Kind kind, Common::Timer::Value duration)
		{
			auto& c = counters[kind];
			++c.samples;
			c.elapsed += duration;
			if (duration > c.maximum)
				c.maximum = duration;
		}

	public:
		explicit PhaseScope(Kind kind)
			: m_kind(kind)
		{
			if (!enabled)
				return;
			auto& c = counters[kind];
			++c.calls;
			c.random = c.random * 1664525U + 1013904223U;
			m_timed = (c.random >> 26) == 0;
			if (m_timed)
				m_start = Common::Timer::GetCurrentValue();
		}
		void Switch(Kind next)
		{
			if (!enabled)
				return;
			++counters[next].calls;
			if (m_timed)
			{
				const auto now = Common::Timer::GetCurrentValue();
				Record(m_kind, now - m_start);
				m_start = now;
			}
			m_kind = next;
		}
		~PhaseScope()
		{
			if (enabled && m_timed)
				Record(m_kind, Common::Timer::GetCurrentValue() - m_start);
		}
		PhaseScope(const PhaseScope&) = delete;
		PhaseScope& operator=(const PhaseScope&) = delete;
	};
	class GIFScope
	{
		GIFCounter* m_counter = nullptr;
		Common::Timer::Value m_start = 0;

	public:
		explicit GIFScope(GIFKind kind)
		{
			if (!enabled)
				return;
			auto& c = gif_counters[kind];
			++c.calls;
			c.random = c.random * 1664525U + 1013904223U;
			if ((c.random >> 24) != 0) // Time roughly 1/256 payload-handler calls.
				return;
			m_counter = &c;
			m_start = Common::Timer::GetCurrentValue();
		}
		~GIFScope()
		{
			if (!m_counter)
				return;
			const auto duration = Common::Timer::GetCurrentValue() - m_start;
			++m_counter->samples;
			m_counter->elapsed += duration;
			if (duration > m_counter->maximum)
				m_counter->maximum = duration;
		}
		GIFScope(const GIFScope&) = delete;
		GIFScope& operator=(const GIFScope&) = delete;
	};
	void LogInterval(double seconds);
} // namespace PS4GSProfile
#define PS4_GS_SCOPE(kind) PS4GSProfile::Scope ps4_gs_scope_(PS4GSProfile::kind)
#else
#define PS4_GS_SCOPE(kind) \
	do \
	{ \
	} while (0)
#endif
