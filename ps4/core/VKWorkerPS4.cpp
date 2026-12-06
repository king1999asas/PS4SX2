// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) See VKWorkerPS4.h. Needs proper testing.

#include "VKWorkerPS4.h"

#include "common/Threading.h"
#include "GS/Renderers/Vulkan/VKLoader.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <pthread.h>
#include <unistd.h>
#include <x86intrin.h>

extern void ProbeLog(const char*, ...);
extern "C" void* scePthreadSelf();
extern "C" int scePthreadSetaffinity(void* thread, unsigned long long mask);
extern "C" int scePthreadSetprio(void* thread, int prio);

namespace PS4VKWorker
{
	std::atomic<bool> requested{false};

	namespace
	{
		// The entry points wrapped: every vkCmd* the GS renderer records (X), and the calls that need the
		// worker to have caught up first (D).
#define PS4VK_CMD_LIST(X) \
	X(vkCmdWriteTimestamp) X(vkCmdPipelineBarrier) X(vkCmdClearAttachments) X(vkCmdBeginRenderPass) \
	X(vkCmdResetQueryPool) X(vkCmdPushConstants) X(vkCmdEndRenderPass) X(vkCmdDrawIndexed) X(vkCmdClearColorImage) \
	X(vkCmdBindPipeline) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdEndQuery) X(vkCmdDraw) X(vkCmdDispatch) \
	X(vkCmdBlitImage) X(vkCmdBindDescriptorSets) X(vkCmdSetLineWidth) X(vkCmdSetColorWriteMaskEXT) \
	X(vkCmdSetColorBlendEquationEXT) X(vkCmdSetColorBlendEnableEXT) X(vkCmdSetBlendConstants) \
	X(vkCmdPushDescriptorSetKHR) X(vkCmdInsertDebugUtilsLabelEXT) X(vkCmdFillBuffer) X(vkCmdEndDebugUtilsLabelEXT) \
	X(vkCmdCopyImageToBuffer) X(vkCmdCopyImage) X(vkCmdCopyBufferToImage) X(vkCmdCopyBuffer) \
	X(vkCmdClearDepthStencilImage) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdBeginQuery) \
	X(vkCmdBeginDebugUtilsLabelEXT)
#define PS4VK_DRAIN_LIST(D) \
	D(vkQueueSubmit) D(vkEndCommandBuffer) D(vkBeginCommandBuffer) D(vkResetCommandPool) D(vkResetCommandBuffer) \
	D(vkFreeCommandBuffers) D(vkQueueWaitIdle) D(vkDeviceWaitIdle) D(vkQueuePresentKHR) D(vkUpdateDescriptorSets) \
	D(vkResetDescriptorPool)

		struct RealFunctions
		{
#define PS4VK_FIELD(name) PFN_##name name = nullptr;
			PS4VK_CMD_LIST(PS4VK_FIELD)
			PS4VK_DRAIN_LIST(PS4VK_FIELD)
#undef PS4VK_FIELD
		};
		RealFunctions R;

		// Ring buffer: one producer (the GS thread), one consumer (the worker). Positions only grow.
		constexpr size_t RingSize = 8u << 20;
		struct alignas(16) Header
		{
			void (*exec)(void*); // nullptr: filler up to the end of the ring
			uint32_t size; // header + command + its arrays
			uint32_t pad;
		};
		static_assert(sizeof(Header) == 16);

		unsigned char* s_ring = nullptr;
		alignas(64) std::atomic<uint64_t> s_write{0}; // published by the producer
		alignas(64) std::atomic<uint64_t> s_read{0}; // published by the worker
		alignas(64) std::atomic<bool> s_sleeping{false};
		alignas(64) uint64_t s_wpos = 0; // producer: end of the last committed command
		// Producer-owned lower bound on the space already released by the worker.
		uint64_t s_cached_read = 0;
		size_t s_pending = 0; // producer: bytes reserved for the command being written
		Threading::KernelSemaphore* s_wake = nullptr;
		bool s_started = false;
		bool s_failed = false;
		// Zero disables deferral. Each activation gets a fresh token, so a GS
		// thread from an earlier device cannot enqueue commands after reinstall.
		std::atomic<uint64_t> s_active_generation{0};
		uint64_t s_generation = 0; // updated only by the recording thread at activation
		__attribute__((tls_model("initial-exec"))) thread_local uint64_t t_generation = 0;
		pthread_t s_recording_thread{}; // installed together with the device function table

		// Drain and submit counters can have multiple writers; the heartbeat reads their deltas.
		std::atomic<uint64_t> st_cmds{0}, st_bytes{0}, st_drains{0}, st_drain_ticks{0}, st_full_ticks{0},
			st_fallbacks{0}, st_submits_active{0};
		std::atomic<uint64_t> st_busy_ticks{0}, st_sleeps{0};
		struct Seen
		{
			uint64_t cmds, bytes, drains, drain_ticks, full_ticks, fallbacks, submits, busy, sleeps;
		} s_seen = {};
		std::atomic<bool> s_ever_active{false};

		inline void Bump(std::atomic<uint64_t>& counter, uint64_t value)
		{
			counter.store(counter.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
		}

		constexpr size_t Align16(size_t v) { return (v + 15) & ~size_t(15); }

		inline bool RecordingThread() { return pthread_equal(pthread_self(), s_recording_thread); }
		inline bool Deferring()
		{
			const uint64_t active = s_active_generation.load(std::memory_order_relaxed);
			return active != 0 && active == t_generation;
		}

		void WakeWorker()
		{
			if (s_sleeping.load(std::memory_order_seq_cst) && s_sleeping.exchange(false, std::memory_order_seq_cst))
				s_wake->Post();
		}

		void WaitForSpace(size_t bytes)
		{
			const uint64_t end = s_wpos + bytes;
			if (end - s_cached_read <= RingSize)
				return;
			s_cached_read = s_read.load(std::memory_order_acquire);
			if (end - s_cached_read <= RingSize)
				return;
			const uint64_t t0 = __rdtsc();
			WakeWorker();
			do
			{
				_mm_pause();
				s_cached_read = s_read.load(std::memory_order_acquire);
			} while (end - s_cached_read > RingSize);
			Bump(st_full_ticks, __rdtsc() - t0);
		}

		// Space for a command of `bytes` (header included), contiguous in the ring.
		unsigned char* Reserve(size_t bytes)
		{
			size_t offset = static_cast<size_t>(s_wpos % RingSize);
			if (offset + bytes > RingSize)
			{
				const size_t filler = RingSize - offset;
				WaitForSpace(filler + bytes);
				Header* h = reinterpret_cast<Header*>(s_ring + offset);
				h->exec = nullptr;
				h->size = static_cast<uint32_t>(filler);
				s_wpos += filler; // published with the command
				offset = 0;
			}
			else
			{
				WaitForSpace(bytes);
			}
			return s_ring + offset;
		}

		template <typename T>
		void Exec(void* p)
		{
			(*static_cast<T*>(p))();
		}

		void Fallback();

		// Storage for a T followed by `extra` bytes of arrays (*extra_out). Construct the T, then Commit().
		template <typename T>
		void* Alloc(size_t extra, unsigned char** extra_out)
		{
			static_assert(alignof(T) <= 16);
			constexpr size_t fixed = sizeof(Header) + Align16(sizeof(T));
			static_assert(fixed <= RingSize / 2);
			// A wrapping reservation also needs end padding of up to bytes - 16.
			if (extra > RingSize / 2 - fixed)
			{
				Fallback();
				return nullptr;
			}
			const size_t bytes = fixed + extra;
			unsigned char* base = Reserve(bytes);
			Header* h = reinterpret_cast<Header*>(base);
			h->exec = &Exec<T>;
			h->size = static_cast<uint32_t>(bytes);
			s_pending = bytes;
			if (extra_out)
				*extra_out = base + sizeof(Header) + Align16(sizeof(T));
			return base + sizeof(Header);
		}

		void Commit()
		{
			s_wpos += s_pending;
			Bump(st_cmds, 1);
			Bump(st_bytes, s_pending);
			s_pending = 0;
			s_write.store(s_wpos, std::memory_order_seq_cst);
			if (s_sleeping.load(std::memory_order_seq_cst) && s_sleeping.exchange(false, std::memory_order_seq_cst))
				s_wake->Post();
		}

		template <typename T>
		void Push(const T& cmd)
		{
			new (Alloc<T>(0, nullptr)) T(cmd);
			Commit();
		}

		template <typename T>
		T* CopyArray(unsigned char*& p, const T* src, uint32_t count)
		{
			if (!src || count == 0)
				return nullptr;
			T* dst = reinterpret_cast<T*>(p);
			std::memcpy(dst, src, sizeof(T) * count);
			p += Align16(sizeof(T) * count);
			return dst;
		}

		template <typename T>
		constexpr size_t ArrayBytes(const T* src, uint32_t count)
		{
			return (src && count) ? Align16(sizeof(T) * count) : 0;
		}

		// Waits until the worker has replayed every committed command.
		void Drain()
		{
			const uint64_t target = s_write.load(std::memory_order_acquire);
			if (s_read.load(std::memory_order_acquire) >= target)
				return;
			const uint64_t t0 = __rdtsc();
			WakeWorker();
			while (s_read.load(std::memory_order_acquire) < target)
				_mm_pause();
			st_drains.fetch_add(1, std::memory_order_relaxed);
			st_drain_ticks.fetch_add(__rdtsc() - t0, std::memory_order_relaxed);
		}

		// A call the ring can't copy (unexpected pNext chains): the worker catches up and it runs here.
		void Fallback()
		{
			Drain();
			Bump(st_fallbacks, 1);
		}

		void* WorkerMain(void*)
		{
			// Core 5: same Jaguar module (shared L2) as the GS thread on core 4, next to the light audio thread,
			// which keeps priority over this one.
			if (access("/data/PPsuperIA2/vm-no-thread-affinity", F_OK) != 0)
				scePthreadSetaffinity(scePthreadSelf(), 1ull << 5);
			if (access("/data/PPsuperIA2/vm-no-thread-priority", F_OK) != 0)
				scePthreadSetprio(scePthreadSelf(), 320);
			uint64_t r = s_read.load(std::memory_order_relaxed);
			for (;;)
			{
				uint64_t w = s_write.load(std::memory_order_acquire);
				if (r == w)
				{
					// Spin ~0.5 ms, then sleep. With 0.1 ms the worker slept ~900 times a second in Bee Movie's heavy
					// scene, and every wake-up is a semaphore post (a kernel call) on the GS thread. This core is
					// otherwise idle: the audio thread on it keeps priority.
					const uint64_t spin_start = __rdtsc();
					while ((w = s_write.load(std::memory_order_acquire)) == r && __rdtsc() - spin_start < 800000)
						_mm_pause();
					if (w == r)
					{
						s_sleeping.store(true, std::memory_order_seq_cst);
						if (s_write.load(std::memory_order_seq_cst) == r)
						{
							Bump(st_sleeps, 1);
							s_wake->Wait();
						}
						s_sleeping.store(false, std::memory_order_seq_cst);
						continue;
					}
				}
				const uint64_t t0 = __rdtsc();
				while (r != w)
				{
					// Release space in small batches. Always publish the tail before spinning or sleeping.
					for (unsigned int count = 0; count < 8 && r != w; ++count)
					{
						Header* h = reinterpret_cast<Header*>(s_ring + (r % RingSize));
						const uint32_t size = h->size;
						if (h->exec)
							h->exec(h + 1);
						r += size;
					}
					s_read.store(r, std::memory_order_release);
				}
				Bump(st_busy_ticks, __rdtsc() - t0);
			}
			return nullptr;
		}

		bool StartWorker()
		{
			if (s_started)
				return true;
			if (s_failed)
				return false;
			void* raw = std::malloc(RingSize + 64);
			s_ring = raw ? reinterpret_cast<unsigned char*>((reinterpret_cast<uintptr_t>(raw) + 63) & ~uintptr_t(63)) : nullptr;
			if (!s_ring)
			{
				s_failed = true;
				ProbeLog("GS Vulkan worker: no memory for the %zu MiB ring; Dibujo en paralelo off\n", RingSize >> 20);
				return false;
			}
			s_wake = new Threading::KernelSemaphore();
			pthread_attr_t attr;
			pthread_attr_init(&attr);
			pthread_attr_setstacksize(&attr, 512 * 1024);
			pthread_t thread;
			const int res = pthread_create(&thread, &attr, WorkerMain, nullptr);
			pthread_attr_destroy(&attr);
			if (res != 0)
			{
				s_failed = true;
				ProbeLog("GS Vulkan worker: thread not created (%d); Dibujo en paralelo off\n", res);
				return false;
			}
			pthread_detach(thread);
			s_started = true;
			ProbeLog("GS Vulkan worker: started (core 5, %zu MiB ring)\n", RingSize >> 20);
			return true;
		}

		// ---- Commands ----

		struct CWriteTimestamp
		{
			VkCommandBuffer cb; VkPipelineStageFlagBits stage; VkQueryPool pool; uint32_t query;
			void operator()() const { R.vkCmdWriteTimestamp(cb, stage, pool, query); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdWriteTimestamp(VkCommandBuffer cb, VkPipelineStageFlagBits stage, VkQueryPool pool, uint32_t query)
		{
			if (!Deferring())
				return R.vkCmdWriteTimestamp(cb, stage, pool, query);
			Push(CWriteTimestamp{cb, stage, pool, query});
		}

		struct CPipelineBarrier
		{
			VkCommandBuffer cb; VkPipelineStageFlags src, dst; VkDependencyFlags deps;
			uint32_t nm; const VkMemoryBarrier* m; uint32_t nb; const VkBufferMemoryBarrier* b;
			uint32_t ni; const VkImageMemoryBarrier* i;
			void operator()() const { R.vkCmdPipelineBarrier(cb, src, dst, deps, nm, m, nb, b, ni, i); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
			VkDependencyFlags deps, uint32_t nm, const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b,
			uint32_t ni, const VkImageMemoryBarrier* i)
		{
			if (!Deferring())
				return R.vkCmdPipelineBarrier(cb, src, dst, deps, nm, m, nb, b, ni, i);
			bool chained = false;
			for (uint32_t k = 0; k < nm && m; k++) chained |= m[k].pNext != nullptr;
			for (uint32_t k = 0; k < nb && b; k++) chained |= b[k].pNext != nullptr;
			for (uint32_t k = 0; k < ni && i; k++) chained |= i[k].pNext != nullptr;
			if (chained)
			{
				Fallback();
				return R.vkCmdPipelineBarrier(cb, src, dst, deps, nm, m, nb, b, ni, i);
			}
			unsigned char* p;
			void* mem = Alloc<CPipelineBarrier>(ArrayBytes(m, nm) + ArrayBytes(b, nb) + ArrayBytes(i, ni), &p);
			if (!mem)
				return R.vkCmdPipelineBarrier(cb, src, dst, deps, nm, m, nb, b, ni, i);
			const VkMemoryBarrier* cm = CopyArray(p, m, nm);
			const VkBufferMemoryBarrier* cbb = CopyArray(p, b, nb);
			const VkImageMemoryBarrier* ci = CopyArray(p, i, ni);
			new (mem) CPipelineBarrier{cb, src, dst, deps, cm ? nm : 0, cm, cbb ? nb : 0, cbb, ci ? ni : 0, ci};
			Commit();
		}

		struct CClearAttachments
		{
			VkCommandBuffer cb; uint32_t na; const VkClearAttachment* a; uint32_t nr; const VkClearRect* r;
			void operator()() const { R.vkCmdClearAttachments(cb, na, a, nr, r); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdClearAttachments(VkCommandBuffer cb, uint32_t na, const VkClearAttachment* a, uint32_t nr, const VkClearRect* r)
		{
			if (!Deferring())
				return R.vkCmdClearAttachments(cb, na, a, nr, r);
			unsigned char* p;
			void* mem = Alloc<CClearAttachments>(ArrayBytes(a, na) + ArrayBytes(r, nr), &p);
			if (!mem)
				return R.vkCmdClearAttachments(cb, na, a, nr, r);
			const VkClearAttachment* ca = CopyArray(p, a, na);
			const VkClearRect* cr = CopyArray(p, r, nr);
			new (mem) CClearAttachments{cb, na, ca, nr, cr};
			Commit();
		}

		struct CBeginRenderPass
		{
			VkCommandBuffer cb; VkRenderPassBeginInfo info; VkSubpassContents contents;
			void operator()() const { R.vkCmdBeginRenderPass(cb, &info, contents); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
		{
			if (!Deferring())
				return R.vkCmdBeginRenderPass(cb, info, contents);
			if (info->pNext)
			{
				Fallback();
				return R.vkCmdBeginRenderPass(cb, info, contents);
			}
			unsigned char* p;
			void* mem = Alloc<CBeginRenderPass>(ArrayBytes(info->pClearValues, info->clearValueCount), &p);
			if (!mem)
				return R.vkCmdBeginRenderPass(cb, info, contents);
			VkRenderPassBeginInfo copy = *info;
			copy.pClearValues = CopyArray(p, info->pClearValues, info->clearValueCount);
			if (!copy.pClearValues)
				copy.clearValueCount = 0;
			new (mem) CBeginRenderPass{cb, copy, contents};
			Commit();
		}

		struct CResetQueryPool
		{
			VkCommandBuffer cb; VkQueryPool pool; uint32_t first, count;
			void operator()() const { R.vkCmdResetQueryPool(cb, pool, first, count); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdResetQueryPool(VkCommandBuffer cb, VkQueryPool pool, uint32_t first, uint32_t count)
		{
			if (!Deferring())
				return R.vkCmdResetQueryPool(cb, pool, first, count);
			Push(CResetQueryPool{cb, pool, first, count});
		}

		struct CPushConstants
		{
			VkCommandBuffer cb; VkPipelineLayout layout; VkShaderStageFlags stages; uint32_t offset, size; const void* data;
			void operator()() const { R.vkCmdPushConstants(cb, layout, stages, offset, size, data); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages,
			uint32_t offset, uint32_t size, const void* data)
		{
			if (!Deferring())
				return R.vkCmdPushConstants(cb, layout, stages, offset, size, data);
			unsigned char* p;
			void* mem = Alloc<CPushConstants>(ArrayBytes(static_cast<const uint8_t*>(data), size), &p);
			if (!mem)
				return R.vkCmdPushConstants(cb, layout, stages, offset, size, data);
			const void* copy = CopyArray(p, static_cast<const uint8_t*>(data), size);
			new (mem) CPushConstants{cb, layout, stages, offset, size, copy};
			Commit();
		}

		struct CEndRenderPass
		{
			VkCommandBuffer cb;
			void operator()() const { R.vkCmdEndRenderPass(cb); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdEndRenderPass(VkCommandBuffer cb)
		{
			if (!Deferring())
				return R.vkCmdEndRenderPass(cb);
			Push(CEndRenderPass{cb});
		}

		struct CDrawIndexed
		{
			VkCommandBuffer cb; uint32_t index_count, instance_count, first_index; int32_t vertex_offset; uint32_t first_instance;
			void operator()() const { R.vkCmdDrawIndexed(cb, index_count, instance_count, first_index, vertex_offset, first_instance); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdDrawIndexed(VkCommandBuffer cb, uint32_t index_count, uint32_t instance_count,
			uint32_t first_index, int32_t vertex_offset, uint32_t first_instance)
		{
			if (!Deferring())
				return R.vkCmdDrawIndexed(cb, index_count, instance_count, first_index, vertex_offset, first_instance);
			Push(CDrawIndexed{cb, index_count, instance_count, first_index, vertex_offset, first_instance});
		}

		struct CClearColorImage
		{
			VkCommandBuffer cb; VkImage image; VkImageLayout layout; VkClearColorValue color; uint32_t n;
			const VkImageSubresourceRange* ranges;
			void operator()() const { R.vkCmdClearColorImage(cb, image, layout, &color, n, ranges); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdClearColorImage(VkCommandBuffer cb, VkImage image, VkImageLayout layout,
			const VkClearColorValue* color, uint32_t n, const VkImageSubresourceRange* ranges)
		{
			if (!Deferring())
				return R.vkCmdClearColorImage(cb, image, layout, color, n, ranges);
			unsigned char* p;
			void* mem = Alloc<CClearColorImage>(ArrayBytes(ranges, n), &p);
			if (!mem)
				return R.vkCmdClearColorImage(cb, image, layout, color, n, ranges);
			const VkImageSubresourceRange* cr = CopyArray(p, ranges, n);
			new (mem) CClearColorImage{cb, image, layout, *color, n, cr};
			Commit();
		}

		struct CBindPipeline
		{
			VkCommandBuffer cb; VkPipelineBindPoint point; VkPipeline pipeline;
			void operator()() const { R.vkCmdBindPipeline(cb, point, pipeline); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipeline pipeline)
		{
			if (!Deferring())
				return R.vkCmdBindPipeline(cb, point, pipeline);
			Push(CBindPipeline{cb, point, pipeline});
		}

		struct CSetViewport
		{
			VkCommandBuffer cb; uint32_t first, n; const VkViewport* v;
			void operator()() const { R.vkCmdSetViewport(cb, first, n, v); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* v)
		{
			if (!Deferring())
				return R.vkCmdSetViewport(cb, first, n, v);
			unsigned char* p;
			void* mem = Alloc<CSetViewport>(ArrayBytes(v, n), &p);
			if (!mem)
				return R.vkCmdSetViewport(cb, first, n, v);
			const VkViewport* cv = CopyArray(p, v, n);
			new (mem) CSetViewport{cb, first, n, cv};
			Commit();
		}

		struct CSetScissor
		{
			VkCommandBuffer cb; uint32_t first, n; const VkRect2D* r;
			void operator()() const { R.vkCmdSetScissor(cb, first, n, r); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D* r)
		{
			if (!Deferring())
				return R.vkCmdSetScissor(cb, first, n, r);
			unsigned char* p;
			void* mem = Alloc<CSetScissor>(ArrayBytes(r, n), &p);
			if (!mem)
				return R.vkCmdSetScissor(cb, first, n, r);
			const VkRect2D* cr = CopyArray(p, r, n);
			new (mem) CSetScissor{cb, first, n, cr};
			Commit();
		}

		struct CEndQuery
		{
			VkCommandBuffer cb; VkQueryPool pool; uint32_t query;
			void operator()() const { R.vkCmdEndQuery(cb, pool, query); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdEndQuery(VkCommandBuffer cb, VkQueryPool pool, uint32_t query)
		{
			if (!Deferring())
				return R.vkCmdEndQuery(cb, pool, query);
			Push(CEndQuery{cb, pool, query});
		}

		struct CDraw
		{
			VkCommandBuffer cb; uint32_t vertex_count, instance_count, first_vertex, first_instance;
			void operator()() const { R.vkCmdDraw(cb, vertex_count, instance_count, first_vertex, first_instance); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdDraw(VkCommandBuffer cb, uint32_t vertex_count, uint32_t instance_count,
			uint32_t first_vertex, uint32_t first_instance)
		{
			if (!Deferring())
				return R.vkCmdDraw(cb, vertex_count, instance_count, first_vertex, first_instance);
			Push(CDraw{cb, vertex_count, instance_count, first_vertex, first_instance});
		}

		struct CDispatch
		{
			VkCommandBuffer cb; uint32_t x, y, z;
			void operator()() const { R.vkCmdDispatch(cb, x, y, z); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z)
		{
			if (!Deferring())
				return R.vkCmdDispatch(cb, x, y, z);
			Push(CDispatch{cb, x, y, z});
		}

		struct CBlitImage
		{
			VkCommandBuffer cb; VkImage src; VkImageLayout src_layout; VkImage dst; VkImageLayout dst_layout;
			uint32_t n; const VkImageBlit* regions; VkFilter filter;
			void operator()() const { R.vkCmdBlitImage(cb, src, src_layout, dst, dst_layout, n, regions, filter); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout src_layout, VkImage dst,
			VkImageLayout dst_layout, uint32_t n, const VkImageBlit* regions, VkFilter filter)
		{
			if (!Deferring())
				return R.vkCmdBlitImage(cb, src, src_layout, dst, dst_layout, n, regions, filter);
			unsigned char* p;
			void* mem = Alloc<CBlitImage>(ArrayBytes(regions, n), &p);
			if (!mem)
				return R.vkCmdBlitImage(cb, src, src_layout, dst, dst_layout, n, regions, filter);
			const VkImageBlit* cr = CopyArray(p, regions, n);
			new (mem) CBlitImage{cb, src, src_layout, dst, dst_layout, n, cr, filter};
			Commit();
		}

		struct CBindDescriptorSets
		{
			VkCommandBuffer cb; VkPipelineBindPoint point; VkPipelineLayout layout; uint32_t first, n;
			const VkDescriptorSet* sets; uint32_t nd; const uint32_t* dynamic;
			void operator()() const { R.vkCmdBindDescriptorSets(cb, point, layout, first, n, sets, nd, dynamic); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout,
			uint32_t first, uint32_t n, const VkDescriptorSet* sets, uint32_t nd, const uint32_t* dynamic)
		{
			if (!Deferring())
				return R.vkCmdBindDescriptorSets(cb, point, layout, first, n, sets, nd, dynamic);
			unsigned char* p;
			void* mem = Alloc<CBindDescriptorSets>(ArrayBytes(sets, n) + ArrayBytes(dynamic, nd), &p);
			if (!mem)
				return R.vkCmdBindDescriptorSets(cb, point, layout, first, n, sets, nd, dynamic);
			const VkDescriptorSet* cs = CopyArray(p, sets, n);
			const uint32_t* cd = CopyArray(p, dynamic, nd);
			new (mem) CBindDescriptorSets{cb, point, layout, first, n, cs, cd ? nd : 0, cd};
			Commit();
		}

		struct CSetLineWidth
		{
			VkCommandBuffer cb; float width;
			void operator()() const { R.vkCmdSetLineWidth(cb, width); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdSetLineWidth(VkCommandBuffer cb, float width)
		{
			if (!Deferring())
				return R.vkCmdSetLineWidth(cb, width);
			Push(CSetLineWidth{cb, width});
		}

		struct CSetColorWriteMask
		{
			VkCommandBuffer cb; uint32_t first, n; const VkColorComponentFlags* masks;
			void operator()() const { R.vkCmdSetColorWriteMaskEXT(cb, first, n, masks); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdSetColorWriteMaskEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkColorComponentFlags* masks)
		{
			if (!Deferring())
				return R.vkCmdSetColorWriteMaskEXT(cb, first, n, masks);
			unsigned char* p;
			void* mem = Alloc<CSetColorWriteMask>(ArrayBytes(masks, n), &p);
			if (!mem)
				return R.vkCmdSetColorWriteMaskEXT(cb, first, n, masks);
			const VkColorComponentFlags* cm = CopyArray(p, masks, n);
			new (mem) CSetColorWriteMask{cb, first, n, cm};
			Commit();
		}

		struct CSetColorBlendEquation
		{
			VkCommandBuffer cb; uint32_t first, n; const VkColorBlendEquationEXT* eq;
			void operator()() const { R.vkCmdSetColorBlendEquationEXT(cb, first, n, eq); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdSetColorBlendEquationEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkColorBlendEquationEXT* eq)
		{
			if (!Deferring())
				return R.vkCmdSetColorBlendEquationEXT(cb, first, n, eq);
			unsigned char* p;
			void* mem = Alloc<CSetColorBlendEquation>(ArrayBytes(eq, n), &p);
			if (!mem)
				return R.vkCmdSetColorBlendEquationEXT(cb, first, n, eq);
			const VkColorBlendEquationEXT* ce = CopyArray(p, eq, n);
			new (mem) CSetColorBlendEquation{cb, first, n, ce};
			Commit();
		}

		struct CSetColorBlendEnable
		{
			VkCommandBuffer cb; uint32_t first, n; const VkBool32* enables;
			void operator()() const { R.vkCmdSetColorBlendEnableEXT(cb, first, n, enables); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdSetColorBlendEnableEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBool32* enables)
		{
			if (!Deferring())
				return R.vkCmdSetColorBlendEnableEXT(cb, first, n, enables);
			unsigned char* p;
			void* mem = Alloc<CSetColorBlendEnable>(ArrayBytes(enables, n), &p);
			if (!mem)
				return R.vkCmdSetColorBlendEnableEXT(cb, first, n, enables);
			const VkBool32* ce = CopyArray(p, enables, n);
			new (mem) CSetColorBlendEnable{cb, first, n, ce};
			Commit();
		}

		struct CSetBlendConstants
		{
			VkCommandBuffer cb; float c[4];
			void operator()() const { R.vkCmdSetBlendConstants(cb, c); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdSetBlendConstants(VkCommandBuffer cb, const float constants[4])
		{
			if (!Deferring())
				return R.vkCmdSetBlendConstants(cb, constants);
			Push(CSetBlendConstants{cb, {constants[0], constants[1], constants[2], constants[3]}});
		}

		struct CPushDescriptorSet
		{
			VkCommandBuffer cb; VkPipelineBindPoint point; VkPipelineLayout layout; uint32_t set, n;
			const VkWriteDescriptorSet* writes;
			void operator()() const { R.vkCmdPushDescriptorSetKHR(cb, point, layout, set, n, writes); }
		};
		bool UsesImageInfo(VkDescriptorType type)
		{
			return type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
			       type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
			       type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
		}
		bool UsesBufferInfo(VkDescriptorType type)
		{
			return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
			       type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
		}
		bool UsesTexelView(VkDescriptorType type)
		{
			return type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
		}
		VKAPI_ATTR void VKAPI_CALL T_vkCmdPushDescriptorSetKHR(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout,
			uint32_t set, uint32_t n, const VkWriteDescriptorSet* writes)
		{
			if (!Deferring())
				return R.vkCmdPushDescriptorSetKHR(cb, point, layout, set, n, writes);
			size_t extra = ArrayBytes(writes, n);
			bool supported = true;
			for (uint32_t k = 0; k < n && supported && extra <= RingSize / 2; k++)
			{
				const VkWriteDescriptorSet& w = writes[k];
				if (w.pNext)
					supported = false;
				else if (UsesImageInfo(w.descriptorType))
					extra += ArrayBytes(w.pImageInfo, w.descriptorCount);
				else if (UsesBufferInfo(w.descriptorType))
					extra += ArrayBytes(w.pBufferInfo, w.descriptorCount);
				else if (UsesTexelView(w.descriptorType))
					extra += ArrayBytes(w.pTexelBufferView, w.descriptorCount);
				else
					supported = false;
			}
			if (!supported)
			{
				Fallback();
				return R.vkCmdPushDescriptorSetKHR(cb, point, layout, set, n, writes);
			}
			unsigned char* p;
			void* mem = Alloc<CPushDescriptorSet>(extra, &p);
			if (!mem)
				return R.vkCmdPushDescriptorSetKHR(cb, point, layout, set, n, writes);
			VkWriteDescriptorSet* cw = CopyArray(p, writes, n);
			for (uint32_t k = 0; k < n && cw; k++)
			{
				VkWriteDescriptorSet& w = cw[k];
				if (UsesImageInfo(w.descriptorType))
				{
					w.pImageInfo = CopyArray(p, w.pImageInfo, w.descriptorCount);
					w.pBufferInfo = nullptr;
					w.pTexelBufferView = nullptr;
				}
				else if (UsesBufferInfo(w.descriptorType))
				{
					w.pBufferInfo = CopyArray(p, w.pBufferInfo, w.descriptorCount);
					w.pImageInfo = nullptr;
					w.pTexelBufferView = nullptr;
				}
				else
				{
					w.pTexelBufferView = CopyArray(p, w.pTexelBufferView, w.descriptorCount);
					w.pImageInfo = nullptr;
					w.pBufferInfo = nullptr;
				}
			}
			new (mem) CPushDescriptorSet{cb, point, layout, set, n, cw};
			Commit();
		}

		struct CDebugLabel
		{
			VkCommandBuffer cb; int kind; VkDebugUtilsLabelEXT label;
			void operator()() const
			{
				if (kind == 0)
					R.vkCmdBeginDebugUtilsLabelEXT(cb, &label);
				else if (kind == 1)
					R.vkCmdInsertDebugUtilsLabelEXT(cb, &label);
				else
					R.vkCmdEndDebugUtilsLabelEXT(cb);
			}
		};
		void PushLabel(VkCommandBuffer cb, int kind, const VkDebugUtilsLabelEXT* label)
		{
			const char* name = (label && label->pLabelName) ? label->pLabelName : "";
			const size_t len = std::strlen(name) + 1;
			unsigned char* p;
			void* mem = Alloc<CDebugLabel>(kind == 2 ? 0 : Align16(len), &p);
			if (!mem)
			{
				if (kind == 0)
					return R.vkCmdBeginDebugUtilsLabelEXT(cb, label);
				return R.vkCmdInsertDebugUtilsLabelEXT(cb, label);
			}
			VkDebugUtilsLabelEXT copy = {VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
			if (kind != 2)
			{
				if (label)
					std::memcpy(copy.color, label->color, sizeof(copy.color));
				copy.pLabelName = CopyArray(p, name, static_cast<uint32_t>(len));
			}
			new (mem) CDebugLabel{cb, kind, copy};
			Commit();
		}
		VKAPI_ATTR void VKAPI_CALL T_vkCmdBeginDebugUtilsLabelEXT(VkCommandBuffer cb, const VkDebugUtilsLabelEXT* label)
		{
			if (!Deferring() || (label && label->pNext))
			{
				if (Deferring())
					Fallback();
				return R.vkCmdBeginDebugUtilsLabelEXT(cb, label);
			}
			PushLabel(cb, 0, label);
		}
		VKAPI_ATTR void VKAPI_CALL T_vkCmdInsertDebugUtilsLabelEXT(VkCommandBuffer cb, const VkDebugUtilsLabelEXT* label)
		{
			if (!Deferring() || (label && label->pNext))
			{
				if (Deferring())
					Fallback();
				return R.vkCmdInsertDebugUtilsLabelEXT(cb, label);
			}
			PushLabel(cb, 1, label);
		}
		VKAPI_ATTR void VKAPI_CALL T_vkCmdEndDebugUtilsLabelEXT(VkCommandBuffer cb)
		{
			if (!Deferring())
				return R.vkCmdEndDebugUtilsLabelEXT(cb);
			PushLabel(cb, 2, nullptr);
		}

		struct CFillBuffer
		{
			VkCommandBuffer cb; VkBuffer buffer; VkDeviceSize offset, size; uint32_t data;
			void operator()() const { R.vkCmdFillBuffer(cb, buffer, offset, size, data); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdFillBuffer(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, uint32_t data)
		{
			if (!Deferring())
				return R.vkCmdFillBuffer(cb, buffer, offset, size, data);
			Push(CFillBuffer{cb, buffer, offset, size, data});
		}

		struct CCopyImageToBuffer
		{
			VkCommandBuffer cb; VkImage image; VkImageLayout layout; VkBuffer buffer; uint32_t n; const VkBufferImageCopy* regions;
			void operator()() const { R.vkCmdCopyImageToBuffer(cb, image, layout, buffer, n, regions); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage image, VkImageLayout layout, VkBuffer buffer,
			uint32_t n, const VkBufferImageCopy* regions)
		{
			if (!Deferring())
				return R.vkCmdCopyImageToBuffer(cb, image, layout, buffer, n, regions);
			unsigned char* p;
			void* mem = Alloc<CCopyImageToBuffer>(ArrayBytes(regions, n), &p);
			if (!mem)
				return R.vkCmdCopyImageToBuffer(cb, image, layout, buffer, n, regions);
			const VkBufferImageCopy* cr = CopyArray(p, regions, n);
			new (mem) CCopyImageToBuffer{cb, image, layout, buffer, n, cr};
			Commit();
		}

		struct CCopyImage
		{
			VkCommandBuffer cb; VkImage src; VkImageLayout src_layout; VkImage dst; VkImageLayout dst_layout;
			uint32_t n; const VkImageCopy* regions;
			void operator()() const { R.vkCmdCopyImage(cb, src, src_layout, dst, dst_layout, n, regions); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout src_layout, VkImage dst,
			VkImageLayout dst_layout, uint32_t n, const VkImageCopy* regions)
		{
			if (!Deferring())
				return R.vkCmdCopyImage(cb, src, src_layout, dst, dst_layout, n, regions);
			unsigned char* p;
			void* mem = Alloc<CCopyImage>(ArrayBytes(regions, n), &p);
			if (!mem)
				return R.vkCmdCopyImage(cb, src, src_layout, dst, dst_layout, n, regions);
			const VkImageCopy* cr = CopyArray(p, regions, n);
			new (mem) CCopyImage{cb, src, src_layout, dst, dst_layout, n, cr};
			Commit();
		}

		struct CCopyBufferToImage
		{
			VkCommandBuffer cb; VkBuffer buffer; VkImage image; VkImageLayout layout; uint32_t n; const VkBufferImageCopy* regions;
			void operator()() const { R.vkCmdCopyBufferToImage(cb, buffer, image, layout, n, regions); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer buffer, VkImage image, VkImageLayout layout,
			uint32_t n, const VkBufferImageCopy* regions)
		{
			if (!Deferring())
				return R.vkCmdCopyBufferToImage(cb, buffer, image, layout, n, regions);
			unsigned char* p;
			void* mem = Alloc<CCopyBufferToImage>(ArrayBytes(regions, n), &p);
			if (!mem)
				return R.vkCmdCopyBufferToImage(cb, buffer, image, layout, n, regions);
			const VkBufferImageCopy* cr = CopyArray(p, regions, n);
			new (mem) CCopyBufferToImage{cb, buffer, image, layout, n, cr};
			Commit();
		}

		struct CCopyBuffer
		{
			VkCommandBuffer cb; VkBuffer src, dst; uint32_t n; const VkBufferCopy* regions;
			void operator()() const { R.vkCmdCopyBuffer(cb, src, dst, n, regions); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy* regions)
		{
			if (!Deferring())
				return R.vkCmdCopyBuffer(cb, src, dst, n, regions);
			unsigned char* p;
			void* mem = Alloc<CCopyBuffer>(ArrayBytes(regions, n), &p);
			if (!mem)
				return R.vkCmdCopyBuffer(cb, src, dst, n, regions);
			const VkBufferCopy* cr = CopyArray(p, regions, n);
			new (mem) CCopyBuffer{cb, src, dst, n, cr};
			Commit();
		}

		struct CClearDepthStencilImage
		{
			VkCommandBuffer cb; VkImage image; VkImageLayout layout; VkClearDepthStencilValue value; uint32_t n;
			const VkImageSubresourceRange* ranges;
			void operator()() const { R.vkCmdClearDepthStencilImage(cb, image, layout, &value, n, ranges); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage image, VkImageLayout layout,
			const VkClearDepthStencilValue* value, uint32_t n, const VkImageSubresourceRange* ranges)
		{
			if (!Deferring())
				return R.vkCmdClearDepthStencilImage(cb, image, layout, value, n, ranges);
			unsigned char* p;
			void* mem = Alloc<CClearDepthStencilImage>(ArrayBytes(ranges, n), &p);
			if (!mem)
				return R.vkCmdClearDepthStencilImage(cb, image, layout, value, n, ranges);
			const VkImageSubresourceRange* cr = CopyArray(p, ranges, n);
			new (mem) CClearDepthStencilImage{cb, image, layout, *value, n, cr};
			Commit();
		}

		struct CBindVertexBuffers
		{
			VkCommandBuffer cb; uint32_t first, n; const VkBuffer* buffers; const VkDeviceSize* offsets;
			void operator()() const { R.vkCmdBindVertexBuffers(cb, first, n, buffers, offsets); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* buffers,
			const VkDeviceSize* offsets)
		{
			if (!Deferring())
				return R.vkCmdBindVertexBuffers(cb, first, n, buffers, offsets);
			unsigned char* p;
			void* mem = Alloc<CBindVertexBuffers>(ArrayBytes(buffers, n) + ArrayBytes(offsets, n), &p);
			if (!mem)
				return R.vkCmdBindVertexBuffers(cb, first, n, buffers, offsets);
			const VkBuffer* cbuf = CopyArray(p, buffers, n);
			const VkDeviceSize* coff = CopyArray(p, offsets, n);
			new (mem) CBindVertexBuffers{cb, first, n, cbuf, coff};
			Commit();
		}

		struct CBindIndexBuffer
		{
			VkCommandBuffer cb; VkBuffer buffer; VkDeviceSize offset; VkIndexType type;
			void operator()() const { R.vkCmdBindIndexBuffer(cb, buffer, offset, type); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
		{
			if (!Deferring())
				return R.vkCmdBindIndexBuffer(cb, buffer, offset, type);
			Push(CBindIndexBuffer{cb, buffer, offset, type});
		}

		struct CBeginQuery
		{
			VkCommandBuffer cb; VkQueryPool pool; uint32_t query; VkQueryControlFlags flags;
			void operator()() const { R.vkCmdBeginQuery(cb, pool, query, flags); }
		};
		VKAPI_ATTR void VKAPI_CALL T_vkCmdBeginQuery(VkCommandBuffer cb, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags)
		{
			if (!Deferring())
				return R.vkCmdBeginQuery(cb, pool, query, flags);
			Push(CBeginQuery{cb, pool, query, flags});
		}

		// ---- Calls that need the worker to have caught up ----

		// The mode changes only here, between command buffers: whatever was recorded is drained first.
		VKAPI_ATTR VkResult VKAPI_CALL T_vkQueueSubmit(VkQueue queue, uint32_t n, const VkSubmitInfo* submits, VkFence fence)
		{
			if (s_active_generation.load(std::memory_order_acquire))
			{
				Drain();
				st_submits_active.fetch_add(1, std::memory_order_relaxed);
			}
			const bool want = requested.load(std::memory_order_relaxed);
			// Only the thread that records (the GS thread) switches the mode.
			if (want != (s_active_generation.load(std::memory_order_relaxed) != 0) && RecordingThread())
			{
				if (want && StartWorker())
				{
					t_generation = ++s_generation;
					s_active_generation.store(t_generation, std::memory_order_release);
					s_ever_active = true;
					ProbeLog("GS Vulkan worker: on (Dibujo en paralelo)\n");
				}
				else if (!want)
				{
					s_active_generation.store(0, std::memory_order_release);
					ProbeLog("GS Vulkan worker: off\n");
				}
			}
			return R.vkQueueSubmit(queue, n, submits, fence);
		}
		VKAPI_ATTR VkResult VKAPI_CALL T_vkEndCommandBuffer(VkCommandBuffer cb)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			return R.vkEndCommandBuffer(cb);
		}
		VKAPI_ATTR VkResult VKAPI_CALL T_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* info)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			return R.vkBeginCommandBuffer(cb, info);
		}
		VKAPI_ATTR VkResult VKAPI_CALL T_vkResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			return R.vkResetCommandPool(device, pool, flags);
		}
		VKAPI_ATTR VkResult VKAPI_CALL T_vkResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags flags)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			return R.vkResetCommandBuffer(cb, flags);
		}
		VKAPI_ATTR void VKAPI_CALL T_vkFreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t n, const VkCommandBuffer* buffers)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			R.vkFreeCommandBuffers(device, pool, n, buffers);
		}
		VKAPI_ATTR VkResult VKAPI_CALL T_vkQueueWaitIdle(VkQueue queue)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			return R.vkQueueWaitIdle(queue);
		}
		VKAPI_ATTR VkResult VKAPI_CALL T_vkDeviceWaitIdle(VkDevice device)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			return R.vkDeviceWaitIdle(device);
		}
		VKAPI_ATTR VkResult VKAPI_CALL T_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			return R.vkQueuePresentKHR(queue, info);
		}
		VKAPI_ATTR void VKAPI_CALL T_vkUpdateDescriptorSets(VkDevice device, uint32_t nw, const VkWriteDescriptorSet* writes,
			uint32_t nc, const VkCopyDescriptorSet* copies)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			R.vkUpdateDescriptorSets(device, nw, writes, nc, copies);
		}
		VKAPI_ATTR VkResult VKAPI_CALL T_vkResetDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
		{
			if (s_active_generation.load(std::memory_order_acquire))
				Drain();
			return R.vkResetDescriptorPool(device, pool, flags);
		}
	} // namespace

	void Install()
	{
		// Called after the entry points were (re)loaded from the driver; a second call without a reload keeps
		// the real ones.
		if (s_active_generation.load(std::memory_order_acquire))
		{
			Drain();
			s_active_generation.store(0, std::memory_order_release);
		}
		s_recording_thread = pthread_self();
		unsigned wrapped = 0;
#define PS4VK_WRAP(name) \
	if (name && name != &T_##name) \
	{ \
		R.name = name; \
		name = &T_##name; \
		wrapped++; \
	}
		PS4VK_CMD_LIST(PS4VK_WRAP)
		PS4VK_DRAIN_LIST(PS4VK_WRAP)
#undef PS4VK_WRAP
		ProbeLog("GS Vulkan worker: %u Vulkan entry points wrapped (used only with Dibujo en paralelo)\n", wrapped);
	}

	void LogInterval(double seconds)
	{
		if (!s_ever_active || seconds <= 0.0)
			return;
		const Seen now = {st_cmds.load(std::memory_order_relaxed), st_bytes.load(std::memory_order_relaxed),
			st_drains.load(std::memory_order_relaxed), st_drain_ticks.load(std::memory_order_relaxed),
			st_full_ticks.load(std::memory_order_relaxed), st_fallbacks.load(std::memory_order_relaxed),
			st_submits_active.load(std::memory_order_relaxed), st_busy_ticks.load(std::memory_order_relaxed),
			st_sleeps.load(std::memory_order_relaxed)};
		const double ms_per_tick = 1.0 / 1596000.0; // Jaguar TSC: 1.596 GHz
		ProbeLog("GS Vulkan worker: active=%d commands_per_second=%.0f KiB_per_second=%.0f submits=%llu drains=%llu "
				 "gs_wait_drain_ms_per_second=%.1f gs_wait_full_ms_per_second=%.1f worker_busy=%.0f%% sleeps=%llu fallbacks=%llu\n",
			s_active_generation.load(std::memory_order_relaxed) ? 1 : 0, (now.cmds - s_seen.cmds) / seconds, (now.bytes - s_seen.bytes) / 1024.0 / seconds,
			static_cast<unsigned long long>(now.submits - s_seen.submits), static_cast<unsigned long long>(now.drains - s_seen.drains),
			(now.drain_ticks - s_seen.drain_ticks) * ms_per_tick / seconds, (now.full_ticks - s_seen.full_ticks) * ms_per_tick / seconds,
			(now.busy - s_seen.busy) * ms_per_tick / seconds / 10.0, static_cast<unsigned long long>(now.sleeps - s_seen.sleeps),
			static_cast<unsigned long long>(now.fallbacks - s_seen.fallbacks));
		s_seen = now;
	}
} // namespace PS4VKWorker
