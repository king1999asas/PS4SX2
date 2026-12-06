// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Native PS4 output for the existing PCSX2 SPU2 audio queue.
#include "AudioStreamPS4.h"
#include "ThreadAffinityPS4.h"
#include "AudioLimiterPS4.h"
#include "AudioDeclickPS4.h"
#include "Host/AudioStream.h"
#include "common/Error.h"
#include "common/Threading.h"
#include "3rdparty/cubeb/subprojects/speex/speex_resampler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <unistd.h>
#include <orbis/AudioOut.h>
#include <orbis/Sysmodule.h>

extern void ProbeLog(const char* format, ...);

namespace
{
	struct OutputCounters
	{
		std::atomic<bool> attempted{false};
		std::atomic<int> status{0}; // 1 = active, 0 = closed, negative = error
		std::atomic<u64> buffers{0}, pcm_buffers{0}, input_short{0}, paused{0};
		std::atomic<u64> refill_pending{0};
		std::atomic<u64> late_submits{0}, late_with_short_input{0};
		std::atomic<u64> max_gap_us{0}, max_port_us{0}, max_between_calls_us{0};
		std::atomic<u32> queue_min{0}, queue_max{0};
		std::atomic<u32> peak_q15{0}, rms_q15{0};
		std::atomic<u64> invalid_samples{0}, clipped_samples{0};
		// (AI-assisted) The output limiter (AudioLimiterPS4.h): blocks it lowered, the lowest gain
		// since the last report (in 1/1000 dB below 0), and samples still over full scale after it.
		std::atomic<u64> limited_blocks{0}, hard_clipped{0}, declick_fades{0};
		std::atomic<u32> limit_min_gain_mdb{0};
		std::atomic<int> port_result{0}, port_volume{0};
		std::atomic<u32> port_output{0}, port_channels{0};
		std::atomic<u64> port_flags{0};
	};
	OutputCounters s_output;

	class PS4AudioStream final : public AudioStream
	{
	public:
		PS4AudioStream(u32 sample_rate, const AudioStreamParameters& parameters)
			: AudioStream(sample_rate, parameters)
		{
		}

		~PS4AudioStream() override
		{
			m_quit.store(true, std::memory_order_release);
			if (m_thread_started)
				pthread_join(m_thread, nullptr);
			if (m_resampler)
				speex_resampler_destroy(m_resampler);
			// (AI-assisted) The submitted buffer remains alive until the port closes.
			if (m_handle >= 0)
			{
				const int result = sceAudioOutClose(m_handle);
				ProbeLog("PS4 audio: close=%#x\n", result);
			}
			if (s_output.status.load(std::memory_order_relaxed) == 1)
				s_output.status.store(0, std::memory_order_relaxed);
			PS4Audio::LogStatus();
		}

		void SetPaused(bool paused) override
		{
			// SetStretchEnabled reallocates the queue after pausing. Wait for any
			// in-flight ReadFrames, and keep hardware waits outside this lock.
			std::lock_guard lock(m_read_mutex);
			if (paused != m_paused && m_resampler)
			{
				// Discard buffered samples/filter history when pausing or rebuilding
				// the base queue. Do not play pre-pause audio after resuming.
				speex_resampler_reset_mem(m_resampler);
				m_source_offset = m_source_frames = 0;
			}
			m_paused = paused;
		}

		bool Open(bool stretch_enabled, Error* error)
		{
			s_output.attempted.store(true, std::memory_order_relaxed);
			s_output.status.store(0, std::memory_order_relaxed);
			s_output.buffers.store(0, std::memory_order_relaxed);
			s_output.pcm_buffers.store(0, std::memory_order_relaxed);
			s_output.input_short.store(0, std::memory_order_relaxed);
			s_output.paused.store(0, std::memory_order_relaxed);
			s_output.refill_pending.store(0, std::memory_order_relaxed);
			s_output.late_submits.store(0, std::memory_order_relaxed);
			s_output.late_with_short_input.store(0, std::memory_order_relaxed);
			s_output.max_gap_us.store(0, std::memory_order_relaxed);
			s_output.max_port_us.store(0, std::memory_order_relaxed);
			s_output.max_between_calls_us.store(0, std::memory_order_relaxed);
			s_output.queue_min.store(0, std::memory_order_relaxed);
			s_output.queue_max.store(0, std::memory_order_relaxed);
			s_output.peak_q15.store(0, std::memory_order_relaxed);
			s_output.rms_q15.store(0, std::memory_order_relaxed);
			s_output.invalid_samples.store(0, std::memory_order_relaxed);
			s_output.clipped_samples.store(0, std::memory_order_relaxed);
			s_output.limited_blocks.store(0, std::memory_order_relaxed);
			s_output.declick_fades.store(0, std::memory_order_relaxed);
			s_output.hard_clipped.store(0, std::memory_order_relaxed);
			s_output.limit_min_gain_mdb.store(0, std::memory_order_relaxed);
			s_output.port_result.store(0, std::memory_order_relaxed);
			s_output.port_output.store(0, std::memory_order_relaxed);
			s_output.port_channels.store(0, std::memory_order_relaxed);
			s_output.port_volume.store(0, std::memory_order_relaxed);
			s_output.port_flags.store(0, std::memory_order_relaxed);
			// (AI-assisted) Keep the queue/time-stretcher at the emulated console's
			// native rate and convert only at the hardware output boundary.
			if (m_sample_rate != OUTPUT_RATE && m_sample_rate != 44100)
			{
				Error::SetStringFmt(error, "PS4 audio supports 44100/48000 Hz input; requested {} Hz", m_sample_rate);
				ProbeLog("PS4 audio: unsupported sample_rate=%u; falling back to Null\n", m_sample_rate);
				s_output.status.store(-1, std::memory_order_relaxed);
				return false;
			}
			if (m_sample_rate != OUTPUT_RATE)
			{
				int result = RESAMPLER_ERR_SUCCESS;
				m_resampler = speex_resampler_init(2, m_sample_rate, OUTPUT_RATE, SPEEX_RESAMPLER_QUALITY_DEFAULT, &result);
				if (!m_resampler || result != RESAMPLER_ERR_SUCCESS)
					return Fail("audio resampler creation", result ? result : -1, error);
			}

			const int module_result = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
			const int init_result = sceAudioOutInit();
			ProbeLog("PS4 audio: module=%#x init=%#x\n", module_result, init_result);
			if (init_result < 0 && static_cast<u32>(init_result) != ORBIS_AUDIO_OUT_ERROR_ALREADY_INIT)
				return Fail("sceAudioOutInit", init_result, error);

			m_handle = sceAudioOutOpen(ORBIS_USER_SERVICE_USER_ID_SYSTEM, ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
				0, GRAIN, OUTPUT_RATE, ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
			ProbeLog("PS4 audio: open=%#x input_rate=%u output_rate=%u resampler=%s channels=2 grain=%u format=s16_stereo stretch=%s buffer_ms=%u\n",
				m_handle, m_sample_rate, OUTPUT_RATE, m_resampler ? "speex" : "bypass", GRAIN, stretch_enabled ? "on" : "off", m_parameters.buffer_ms);
			if (m_handle < 0)
				return Fail("sceAudioOutOpen", m_handle, error);

			// (AI-assisted) Match DolphinPS4's main-port PCM16 and explicit 0 dB
			// gain. The upstream queue already applies the user's volume/mute.
			RefreshPortState();
			ProbeLog("PS4 audio port before gain: result=%#x output=%#x channels=%u volume_raw=%d flags=%#llx\n",
				s_output.port_result.load(), s_output.port_output.load(), s_output.port_channels.load(),
				s_output.port_volume.load(), static_cast<unsigned long long>(s_output.port_flags.load()));
			int32_t levels[2] = {32768, 32768};
			const int volume_result = sceAudioOutSetVolume(m_handle, 0x3, levels);
			ProbeLog("PS4 audio: set_volume=%#x left=32768 right=32768 (0 dB)\n", volume_result);
			if (volume_result < 0)
				return Fail("sceAudioOutSetVolume", volume_result, error);
			RefreshPortState();

			BaseInitialize(&StereoSampleReaderImpl, stretch_enabled);
			ProbeLog("PS4 audio stretch: sequence_ms=%u seek_ms=%u overlap_ms=%u quick_seek=%u target_ms=%u\n",
				m_parameters.stretch_sequence_length_ms, m_parameters.stretch_seekwindow_ms,
				m_parameters.stretch_overlap_ms, static_cast<unsigned>(m_parameters.stretch_use_quickseek),
				m_parameters.buffer_ms);
			pthread_attr_t attr;
			int result = pthread_attr_init(&attr);
			if (result == 0)
			{
				result = pthread_attr_setstacksize(&attr, 256 * 1024);
				if (result == 0)
				{
					s_output.status.store(1, std::memory_order_relaxed);
					result = pthread_create(&m_thread, &attr, ThreadEntry, this);
				}
				pthread_attr_destroy(&attr);
			}
			if (result != 0)
				return Fail("audio worker creation", result, error);
			m_thread_started = true;
			return true;
		}

	private:
		static constexpr u32 GRAIN = 512;
		static constexpr u32 OUTPUT_RATE = 48000;

		// Called with m_read_mutex held. Keep unconsumed input and filter state
		// across hardware blocks: 512 output frames are not 512 PS1 input frames.
		bool ReadOutputFrames(float* output, u64& input_short, u64& refill_pending, u32& queue_min, u32& queue_max, bool& starved)
		{
			starved = false;
			const auto read_source = [&](float* samples) {
				const u32 queued = GetBufferedFramesRelaxed();
				input_short += queued < GRAIN;
				queue_min = std::min(queue_min, queued);
				queue_max = std::max(queue_max, queued);
				ReadFrames(samples, GRAIN);
				refill_pending += m_filling;
				// Short of frames, or still refilling after an underrun: AudioStream filled the read
				// with silence or a crude stretch of the few frames it had.
				starved = starved || queued < GRAIN || m_filling;
			};
			if (!m_resampler)
			{
				read_source(output);
				return true;
			}
			u32 produced = 0;
			while (produced < GRAIN)
			{
				if (!m_source_frames)
				{
					read_source(m_source);
					m_source_frames = GRAIN;
					m_source_offset = 0;
				}
				spx_uint32_t consumed = m_source_frames, written = GRAIN - produced;
				const int result = speex_resampler_process_interleaved_float(m_resampler,
					m_source + m_source_offset * 2, &consumed, output + produced * 2, &written);
				if (result != RESAMPLER_ERR_SUCCESS || (consumed == 0 && written == 0))
					return Fail("audio resampler process", result ? result : -1, nullptr);
				m_source_offset += consumed;
				m_source_frames -= consumed;
				produced += written;
			}
			return true;
		}

		void RefreshPortState()
		{
			OrbisAudioOutPostState state{};
			static_assert(sizeof(state) == 32);
			const int result = sceAudioOutGetPortState(m_handle, &state);
			s_output.port_result.store(result, std::memory_order_relaxed);
			// A failed query must not look like a new disconnected/muted state.
			if (result < 0)
				return;
			s_output.port_output.store(state.output, std::memory_order_relaxed);
			s_output.port_channels.store(state.channel, std::memory_order_relaxed);
			s_output.port_volume.store(state.volume, std::memory_order_relaxed);
			s_output.port_flags.store(state.flag, std::memory_order_relaxed);
		}

		static bool Fail(const char* operation, int result, Error* error)
		{
			Error::SetStringFmt(error, "{} failed: {:#x}", operation, static_cast<u32>(result));
			ProbeLog("PS4 audio: %s failed=%#x\n", operation, result);
			s_output.status.store(result < 0 ? result : -result, std::memory_order_relaxed);
			return false;
		}

		static void* ThreadEntry(void* context)
		{
			static_cast<PS4AudioStream*>(context)->Run();
			return nullptr;
		}

		void Run()
		{
			Threading::SetNameOfCurrentThread("PS4 AudioOut");
			PS4ThreadAffinity::PinCurrentThread("Audio", 5);
			u64 buffers = 0, pcm_buffers = 0, input_short = 0, paused_buffers = 0;
			u64 invalid_samples = 0, clipped_samples = 0, hard_clipped = 0;
			// /data/PPsuperIA2/vm-audio-no-limiter: the old hard clamp only.
			const bool use_limiter = access("/data/PPsuperIA2/vm-audio-no-limiter", F_OK) != 0;
			PS4AudioLimiter::State limiter;
			// /data/PPsuperIA2/vm-audio-no-declick: dropouts start and stop with a step again.
			const bool use_declick = access("/data/PPsuperIA2/vm-audio-no-declick", F_OK) != 0;
			PS4AudioDeclick::State declick;
			static_assert(GRAIN <= PS4AudioDeclick::MaxFrames);
			u64 refill_pending = 0;
			u32 queue_min = UINT32_MAX, queue_max = 0;
			u32 current_buffer = 0, window_frames = 0;
			float window_peak = 0.0f, window_energy = 0.0f;
			using Clock = std::chrono::steady_clock;
			Clock::time_point previous_submit{}, previous_return{};
			bool previous_active = false;
			while (!m_quit.load(std::memory_order_acquire))
			{
				float* samples = m_samples[current_buffer];
				bool starved = true;
				bool active;
				{
					std::lock_guard lock(m_read_mutex);
					active = !m_paused;
					if (!active)
					{
						std::memset(samples, 0, sizeof(m_samples[0]));
						paused_buffers++;
					}
					else
					{
						if (!ReadOutputFrames(samples, input_short, refill_pending, queue_min, queue_max, starved))
							return;
					}
				}
				float peak = 0.0f;
				// clipped_samples counts what reaches the output over full scale (the time-stretcher's
				// overshoot); the limiter then lowers those blocks instead of clamping each sample.
				for (u32 i = 0; i < GRAIN * 2; i++)
				{
					if (!std::isfinite(samples[i]))
					{
						invalid_samples++;
						samples[i] = 0.0f;
					}
					clipped_samples += samples[i] < -1.0f || samples[i] > 1.0f;
				}
				if (use_declick)
				{
					float* previous = m_samples[current_buffer ^ 1];
					PS4AudioDeclick::Process(declick, samples, previous, GRAIN, starved);
					samples = previous;
				}
				if (use_limiter)
					PS4AudioLimiter::Process(limiter, samples, GRAIN);
				for (u32 i = 0; i < GRAIN * 2; i++)
				{
					float sample = samples[i];
					hard_clipped += sample < -1.0f || sample > 1.0f;
					sample = std::clamp(sample, -1.0f, 1.0f);
					// Scaling/clamping before conversion keeps both signed endpoints valid.
					const s32 pcm = static_cast<s32>(sample * 32768.0f);
					m_pcm[current_buffer][i] = static_cast<s16>(std::clamp(pcm, -32768, 32767));
					peak = std::max(peak, std::abs(sample));
					window_energy += sample * sample;
				}
				// (AI-assisted) Alternate buffers as in DolphinPS4. Output paces the
				// loop; do not drain/restart the port for every block. Needs proper
				// testing with console capture, pause/resume and shutdown.
				const auto submit = Clock::now();
				const int result = sceAudioOutOutput(m_handle, m_pcm[current_buffer]);
				const auto returned = Clock::now();
				if (result < 0)
				{
					Fail("sceAudioOutOutput submit", result, nullptr);
					return;
				}
				// Compare consecutive active calls only. A long interval signals jitter;
				// AudioOut may have queued audio, so it does not prove a hardware underrun.
				if (active && previous_active)
				{
					using std::chrono::duration_cast;
					using std::chrono::microseconds;
					const auto gap = duration_cast<microseconds>(submit - previous_submit).count();
					constexpr u64 late_us = 1500000ULL * GRAIN / OUTPUT_RATE;
					if (static_cast<u64>(gap) >= late_us)
					{
						const auto record_max = [](std::atomic<u64>& counter, u64 value) {
							if (value > counter.load(std::memory_order_relaxed))
								counter.store(value, std::memory_order_relaxed);
						};
						record_max(s_output.max_gap_us, gap);
						record_max(s_output.max_port_us, duration_cast<microseconds>(previous_return - previous_submit).count());
						record_max(s_output.max_between_calls_us, duration_cast<microseconds>(submit - previous_return).count());
						s_output.late_submits.fetch_add(1, std::memory_order_relaxed);
						if (starved)
							s_output.late_with_short_input.fetch_add(1, std::memory_order_relaxed);
					}
				}
				previous_active = active;
				previous_submit = submit;
				previous_return = returned;
				current_buffer ^= 1;
				buffers++;
				if (peak > 0.00001f)
					pcm_buffers++;
				s_output.buffers.store(buffers, std::memory_order_relaxed);
				s_output.pcm_buffers.store(pcm_buffers, std::memory_order_relaxed);
				s_output.input_short.store(input_short, std::memory_order_relaxed);
				s_output.paused.store(paused_buffers, std::memory_order_relaxed);
				s_output.refill_pending.store(refill_pending, std::memory_order_relaxed);
				window_peak = std::max(window_peak, peak);
				window_frames += GRAIN;
				if (window_frames >= OUTPUT_RATE)
				{
					s_output.queue_min.store(queue_min == UINT32_MAX ? 0 : queue_min, std::memory_order_relaxed);
					s_output.queue_max.store(queue_max, std::memory_order_relaxed);
					queue_min = UINT32_MAX;
					queue_max = 0;
					s_output.peak_q15.store(static_cast<u32>(window_peak * 32768.0f), std::memory_order_relaxed);
					s_output.rms_q15.store(static_cast<u32>(std::sqrt(window_energy / (window_frames * 2)) * 32768.0f),
						std::memory_order_relaxed);
					s_output.invalid_samples.store(invalid_samples, std::memory_order_relaxed);
					s_output.clipped_samples.store(clipped_samples, std::memory_order_relaxed);
					s_output.hard_clipped.store(hard_clipped, std::memory_order_relaxed);
					s_output.limited_blocks.store(limiter.limited_blocks, std::memory_order_relaxed);
					s_output.declick_fades.store(declick.fades, std::memory_order_relaxed);
					s_output.limit_min_gain_mdb.store(static_cast<u32>(-20000.0f * std::log10(std::max(limiter.min_gain, 1e-4f))),
						std::memory_order_relaxed);
					limiter.min_gain = 1.0f;
					RefreshPortState();
					window_frames = 0;
					window_peak = window_energy = 0.0f;
				}
			}
			const int result = sceAudioOutOutput(m_handle, nullptr);
			if (result < 0)
				Fail("sceAudioOutOutput final drain", result, nullptr);
		}

		int m_handle = -1;
		pthread_t m_thread{};
		bool m_thread_started = false;
		std::atomic<bool> m_quit{false};
		std::mutex m_read_mutex;
		SpeexResamplerState* m_resampler = nullptr;
		u32 m_source_offset = 0, m_source_frames = 0;
		alignas(64) float m_source[GRAIN * 2]{};
		alignas(64) float m_samples[2][GRAIN * 2]{};
		alignas(64) s16 m_pcm[2][GRAIN * 2]{};
	};
} // namespace

void PS4Audio::LogStatus()
{
	if (!s_output.attempted.load(std::memory_order_relaxed))
		return;
	ProbeLog("PS4 audio output: status=%d buffers=%llu pcm_buffers=%llu input_short=%llu paused=%llu\n",
		s_output.status.load(std::memory_order_relaxed),
		static_cast<unsigned long long>(s_output.buffers.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.pcm_buffers.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.input_short.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.paused.load(std::memory_order_relaxed)));
	ProbeLog("PS4 audio queue: min_frames=%u max_frames=%u refill_pending=%llu\n",
		s_output.queue_min.load(std::memory_order_relaxed), s_output.queue_max.load(std::memory_order_relaxed),
		static_cast<unsigned long long>(s_output.refill_pending.load(std::memory_order_relaxed)));
	ProbeLog("PS4 audio cadence: late_16ms=%llu late_with_short_or_refill=%llu "
		"late_max_gap_us=%llu late_max_prev_port_us=%llu late_max_between_calls_us=%llu\n",
		static_cast<unsigned long long>(s_output.late_submits.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.late_with_short_input.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.max_gap_us.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.max_port_us.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.max_between_calls_us.load(std::memory_order_relaxed)));
	ProbeLog("PS4 audio signal: peak_q15=%u rms_q15=%u invalid_samples=%llu clipped_samples=%llu "
			 "limited_blocks=%llu limit_min_gain_db=-%.2f hard_clipped=%llu declick_fades=%llu "
			 "port_result=%#x output=%#x channels=%u volume_raw=%d flags=%#llx\n",
		s_output.peak_q15.load(std::memory_order_relaxed), s_output.rms_q15.load(std::memory_order_relaxed),
		static_cast<unsigned long long>(s_output.invalid_samples.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.clipped_samples.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.limited_blocks.load(std::memory_order_relaxed)),
		s_output.limit_min_gain_mdb.load(std::memory_order_relaxed) / 1000.0,
		static_cast<unsigned long long>(s_output.hard_clipped.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(s_output.declick_fades.load(std::memory_order_relaxed)),
		s_output.port_result.load(std::memory_order_relaxed), s_output.port_output.load(std::memory_order_relaxed),
		s_output.port_channels.load(std::memory_order_relaxed), s_output.port_volume.load(std::memory_order_relaxed),
		static_cast<unsigned long long>(s_output.port_flags.load(std::memory_order_relaxed)));
}

// (AI-assisted) Reuse the backend slot supplied by the Orbis shim; no cubeb library.
std::vector<std::pair<std::string, std::string>> AudioStream::GetCubebDriverNames()
{
	return {};
}

std::vector<AudioStream::DeviceInfo> AudioStream::GetCubebOutputDevices(const char*)
{
	return {};
}

std::unique_ptr<AudioStream> AudioStream::CreateCubebAudioStream(u32 sample_rate, const AudioStreamParameters& parameters,
	const char*, const char*, bool stretch_enabled, Error* error)
{
	AudioStreamParameters stereo = parameters;
	stereo.expansion_mode = AudioExpansionMode::Disabled;
	auto stream = std::make_unique<PS4AudioStream>(sample_rate, stereo);
	if (!stream->Open(stretch_enabled, error))
		return nullptr;
	return stream;
}

std::unique_ptr<AudioStream> AudioStream::CreateSDLAudioStream(u32, const AudioStreamParameters&, bool, Error* error)
{
	Error::SetString(error, "SDL audio unavailable on PS4; use native AudioOut");
	return nullptr;
}
