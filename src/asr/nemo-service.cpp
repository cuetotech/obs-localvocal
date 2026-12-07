#include "nemo-service.h"
#include "nemo-websocket.h"
#include "transcription-filter-data.h"
#include "transcription-filter-utils.h"
#include "translation-hotkeys.h"
#include "transcription-utils.h"
#include "plugin-support.h"
#include <obs-module.h>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <chrono>
#include <memory>

namespace localvocal::asr {
namespace {
constexpr int sample_rate = 16000;
constexpr size_t max_packet_ms = 2000;
struct Config {
	std::string language;
	int port, chunk, endpoint;
	bool punctuation, cloud;
#ifdef LOCALVOCAL_MANAGED_ASR
	ManagedOptions managed{};
#endif
};
void clear_locked(transcription_filter_data *gf)
{
	for (size_t c = 0; c < gf->channels; ++c)
		deque_pop_front(&gf->input_buffers[c], nullptr, gf->input_buffers[c].size);
	deque_pop_front(&gf->info_buffer, nullptr, gf->info_buffer.size);
}
void retry_delay(transcription_filter_data *gf)
{
	for (int n = 0; n < 20 && gf->nemo_running.load(); ++n)
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
}
bool wait_event(LoopbackWebSocket &socket, const char *type, QJsonObject &event,
		transcription_filter_data *gf)
{
	QElapsedTimer timer;
	timer.start();
	while (gf->nemo_running.load() && timer.elapsed() < 2000) {
		QByteArray message;
		const auto r = socket.read(message, 20);
		if (r == LoopbackWebSocket::Read::Failed) return false;
		if (r == LoopbackWebSocket::Read::Empty) continue;
		const auto doc = QJsonDocument::fromJson(message);
		if (!doc.isObject()) return false;
		event = doc.object();
		return event.value("type").toString() == QString::fromLatin1(type);
	}
	return false;
}
bool take_packet(transcription_filter_data *gf, audio_resampler_t *resampler, QByteArray &pcm,
		 uint64_t &anchor, bool &has_anchor)
{
	transcription_filter_audio_info info{};
	{
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		if (gf->info_buffer.size < sizeof(info)) return true;
		deque_pop_front(&gf->info_buffer, &info, sizeof(info));
		if (!info.frames || info.frames > gf->frames ||
		    info.frames > static_cast<size_t>(gf->sample_rate) * max_packet_ms / 1000)
			return false;
		const size_t bytes = static_cast<size_t>(info.frames) * sizeof(float);
		for (size_t c = 0; c < gf->channels; ++c)
			if (gf->input_buffers[c].size < bytes) return false;
		for (size_t c = 0; c < gf->channels; ++c)
			deque_pop_front(&gf->input_buffers[c], gf->copy_buffers[c], bytes);
	}
	if (!has_anchor) {
		// Common AudioPacketClock supplies recording-relative monotonic offsets.
		anchor = info.timestamp_offset_ns / 1000000ULL;
		has_anchor = true;
	}
	uint8_t *resampled[MAX_PREPROC_CHANNELS]{};
	uint32_t frames = 0;
	uint64_t offset = 0;
	const uint8_t *input[MAX_PREPROC_CHANNELS]{};
	for (size_t c = 0; c < gf->channels; ++c)
		input[c] = reinterpret_cast<const uint8_t *>(gf->copy_buffers[c]);
	if (!audio_resampler_resample(resampler, resampled, &frames, &offset, input, info.frames))
		return false;
	if (frames > sample_rate * max_packet_ms / 1000 || (frames && !resampled[0]))
		return false;
	const auto *samples = reinterpret_cast<const float *>(resampled[0]);
	for (uint32_t i = 0; i < frames; ++i) {
		const auto value = static_cast<uint16_t>(pcm16(samples[i]));
		pcm.append(static_cast<char>(value & 255));
		pcm.append(static_cast<char>(value >> 8));
	}
	return pcm.size() <= static_cast<qsizetype>(sample_rate * 2 * 3);
}
bool serve_session(transcription_filter_data *gf, const Config &config)
{
	LoopbackWebSocket socket;
	if (!socket.open(static_cast<unsigned short>(config.port))) return false;
	QJsonObject event;
	if (!wait_event(socket, "session.created", event, gf)) return false;
	if (event.value("session").toObject().value("model").toString() !=
	    QString::fromLatin1(model_id.data(), static_cast<int>(model_id.size()))) {
		obs_log(LOG_WARNING, "NeMo ASR unexpected model id; use the pinned service launch script");
		return false;
	}
	const auto loc = locale(config.language);
	const QJsonObject options{{"sample_rate", sample_rate},
		{"language", QString::fromLatin1(loc.data(), static_cast<int>(loc.size()))},
		{"automatic_punctuation", config.punctuation}, {"word_timestamps", true},
		{"endpointing_ms", config.endpoint}};
	const QJsonObject update{{"type", "session.update"}, {"session", options}};
	if (!socket.send(1, QJsonDocument(update).toJson(QJsonDocument::Compact)) ||
	    !wait_event(socket, "session.updated", event, gf)) return false;

	resample_info from{}, to{};
	from.samples_per_sec = gf->sample_rate;
	from.format = AUDIO_FORMAT_FLOAT_PLANAR;
	from.speakers = convert_speaker_layout(static_cast<uint8_t>(gf->channels));
	to.samples_per_sec = sample_rate;
	to.format = AUDIO_FORMAT_FLOAT_PLANAR;
	to.speakers = convert_speaker_layout(1);
	std::unique_ptr<audio_resampler_t, decltype(&audio_resampler_destroy)> resampler(
		audio_resampler_create(&to, &from), audio_resampler_destroy);
	if (!resampler) return false;

	clear_nemo_input(gf);
	bool reset_context = false;
	{
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		const bool gap = gf->nemo_input_gap.exchange(false);
		reset_context = gf->audio_reset_clears_context || gap;
		gf->audio_reset_clears_context = false;
		gf->clear_buffers = false;
	}
	if (reset_context)
		clear_current_caption(gf);
	const auto generation = gf->caption_generation.load();
	const auto epoch = config.cloud ? localvocal_translation_epoch() : UINT64_MAX;
	if (!gf->nemo_running.load() || !gf->active.load() || gf->nemo_muted.load()) return true;
	gf->nemo_accept_audio = true;
	obs_log(LOG_INFO, "NeMo ASR connected: %s, transport=%d ms, endpoint=%d ms",
		config.language.c_str(), config.chunk, config.endpoint);
	QByteArray pcm;
	uint64_t sent_frames = 0, previous_final_ms = 0, anchor = 0;
	bool has_anchor = false;
	bool first_partial = true;
	const qsizetype chunk_bytes = config.chunk * sample_rate * 2 / 1000;
	QElapsedTimer audio_idle;
	audio_idle.start();
	while (gf->nemo_running.load() && gf->active.load()) {
		if (gf->clear_buffers.load() || gf->nemo_input_gap.load() || gf->nemo_muted.load()) {
			gf->nemo_accept_audio = false;
			bool reset = false;
			{
				std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
				const bool gap = gf->nemo_input_gap.exchange(false);
				reset = gf->audio_reset_clears_context || gap || gf->nemo_muted.load();
				gf->audio_reset_clears_context = false;
				gf->clear_buffers = false;
			}
			// Pure F7/F8 transitions retain the bounded cloud context policy.
			if (reset)
				clear_current_caption(gf);
			const auto overflows = gf->audio_overflow_events.load();
			obs_log(LOG_WARNING, "NeMo ASR input discontinuity; discarded old stream; audio_overflow_events=%llu",
				static_cast<unsigned long long>(overflows));
			return true;
		}
		if (gf->caption_generation.load() != generation ||
		    (config.cloud && localvocal_translation_epoch() != epoch))
			return true;
		const auto previous = pcm.size();
		if (!take_packet(gf, resampler.get(), pcm, anchor, has_anchor)) return false;
		if (pcm.size() > previous) audio_idle.restart();
		if (pcm.size() >= chunk_bytes) {
			if (!socket.send(2, pcm.left(chunk_bytes))) return false;
			sent_frames += static_cast<uint64_t>(chunk_bytes / 2);
			pcm.remove(0, chunk_bytes);
		}
		// Never replay buffered microphone data across a reconnect, mute or pause.
		if (audio_idle.elapsed() > 1000) return true;

		for (int n = 0; n < 64; ++n) {
			QByteArray message;
			const auto state = socket.read(message, n == 0 && pcm.size() < chunk_bytes &&
				pcm.size() == previous ? 5 : 0);
			if (state == LoopbackWebSocket::Read::Failed) return false;
			if (state == LoopbackWebSocket::Read::Empty) break;
			const auto doc = QJsonDocument::fromJson(message);
			if (!doc.isObject()) return false;
			const auto obj = doc.object();
			const auto type = obj.value("type").toString();
			if (type == "error") return false;
			if (type == "conversation.item.input_audio_transcription.delta") {
				if (first_partial && !obj.value("delta").toString().isEmpty()) {
					obs_log(LOG_DEBUG, "NeMo ASR first partial received; sent_audio_ms=%llu",
						static_cast<unsigned long long>(sent_frames * 1000 / sample_rate));
					first_partial = false;
				}
				continue; // Partial results never enter the translation/caption pipeline.
			}
			if (type != "conversation.item.input_audio_transcription.completed") continue;
			if (!has_anchor || !obj.value("transcript").isString()) return false;
			const auto sent_ms = sent_frames * 1000 / sample_rate;
			const auto end_ms = final_end_ms(obj.value("audio_processed").toDouble(-1),
				sent_ms, previous_final_ms);
			if (!end_ms) continue; // duplicate, invalid or stale result
			auto start = previous_final_ms;
			auto end = end_ms;
			previous_final_ms = end_ms;
			first_partial = true;
			const auto transcript = obj.value("transcript").toString().trimmed().toUtf8();
			if (transcript.isEmpty() || transcript.size() > 8192) continue;
			// Decoder word times are emission positions, not forced-aligned reference times.
			const auto words = obj.value("words").toArray();
			if (!words.isEmpty()) {
				const auto a = words.first().toObject().value("start").toDouble(-1);
				const auto b = words.last().toObject().value("end").toDouble(-1);
				if (std::isfinite(a) && std::isfinite(b) && a >= 0 && b >= a &&
				    b <= static_cast<double>(sent_ms) / 1000.0) {
					const auto word_start = static_cast<uint64_t>(std::llround(a * 1000));
					const auto word_end = static_cast<uint64_t>(std::llround(b * 1000));
					if (word_start >= start && word_end > word_start && word_end <= end) {
						start = word_start;
						end = word_end;
					}
				}
			}
			if (!gf->nemo_running.load() || !gf->active.load() || gf->clear_buffers.load() ||
			    gf->nemo_input_gap.load() || gf->caption_generation.load() != generation ||
			    (config.cloud && localvocal_translation_epoch() != epoch))
				return true;
			DetectionResultWithText result{DETECTION_RESULT_SPEECH,
				transcript.toStdString(), anchor + start, anchor + end, {}, config.language};
			const auto received = now_ms();
			obs_log(LOG_INFO, "NeMo ASR final: processed_ms=%llu sent_ms=%llu",
				static_cast<unsigned long long>(end_ms), static_cast<unsigned long long>(sent_ms));
			result.translation_pause_epoch = epoch;
			result.audit_asr_source_span_ms = static_cast<int64_t>(end - start);
			set_text_callback(received, gf, result, generation);
		}
		drain_cloud_captions(gf);
		if (!gf->cleared_last_sub && now_ms() - gf->last_sub_render_time > gf->max_sub_duration)
			clear_current_caption(gf, false);
		// Upstream caps session audio at 512 MiB. Rotate well below that on a final.
		const auto sent_ms = sent_frames * 1000 / sample_rate;
		if ((previous_final_ms && sent_ms >= 3ULL * 60 * 60 * 1000 &&
		     sent_ms - previous_final_ms < static_cast<uint64_t>(config.chunk)) ||
		    sent_ms >= 4ULL * 60 * 60 * 1000) {
			obs_log(LOG_INFO, "NeMo ASR rotating bounded audio session");
			return true;
		}
	}
	return true;
}
void run(transcription_filter_data *gf, Config config)
{
#ifdef LOCALVOCAL_MANAGED_ASR
	std::unique_ptr<ManagedProcess> managed;
	if (config.managed.enabled) {
		managed = std::make_unique<ManagedProcess>();
		if (!managed->start(config.managed, [gf] { return !gf->nemo_running.load(); })) {
			gf->nemo_accept_audio = false;
			gf->nemo_running = false;
			return;
		}
		config.port = managed->port();
	}
#endif
	while (gf->nemo_running.load()) {
#ifdef LOCALVOCAL_MANAGED_ASR
		if (managed && !managed->alive()) {
			obs_log(LOG_ERROR, "Managed NeMo service stopped; re-enable the filter to retry");
			gf->nemo_running = false;
			break;
		}
#endif
		if (!gf->active.load() || gf->nemo_muted.load()) {
			clear_nemo_input(gf);
			retry_delay(gf);
			continue;
		}
		bool clean = false;
		try {
			clean = serve_session(gf, config);
		} catch (...) {
			// Never log exception payloads: they can include private text.
		}
		clear_nemo_input(gf);
		if (!gf->nemo_running.load()) break;
		if (!clean) {
			obs_log(LOG_WARNING, "NeMo ASR service unavailable or protocol error; microphone unchanged; retrying");
			clear_current_caption(gf);
			retry_delay(gf);
		}
	}
	gf->nemo_accept_audio = false;
}
}
void clear_nemo_input(transcription_filter_data *gf)
{
	gf->nemo_accept_audio = false;
	std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
	clear_locked(gf);
	gf->audio_packet_clock.break_continuity();
	// Only called after Whisper has joined or by the NeMo worker.
	deque_pop_front(&gf->resampled_buffer, nullptr, gf->resampled_buffer.size);
	deque_pop_front(&gf->whisper_buffer, nullptr, gf->whisper_buffer.size);
	// Reset flags are consumed by the session loop, not lost on reconnect.
}
void start_nemo_service(transcription_filter_data *gf, obs_data *s)
{
	Config config{obs_data_get_string(s, "whisper_language_select"),
		static_cast<int>(obs_data_get_int(s, "nemo_port")),
		static_cast<int>(obs_data_get_int(s, "nemo_chunk_ms")),
		static_cast<int>(obs_data_get_int(s, "nemo_endpoint_ms")),
		obs_data_get_bool(s, "nemo_punctuation"), obs_data_get_bool(s, "translate_cloud")};
	#ifdef LOCALVOCAL_MANAGED_ASR
	config.managed = read_managed_options(s, "nemo");
	const bool invalid_service = config.managed.enabled ? !valid_managed_options(config.managed) :
		(config.port < 1024 || config.port > 65535);
#else
	const bool invalid_service = config.port < 1024 || config.port > 65535;
#endif
	if (locale(config.language).empty() || invalid_service ||
	    !valid_chunk(config.chunk) || config.endpoint < 200 || config.endpoint > 2000 ||
	    obs_data_get_bool(s, "whisper_translate") ||
	    (obs_data_get_bool(s, "translate") &&
	     std::string(obs_data_get_string(s, "translate_model")) == "whisper-based-translation")) {
		obs_log(LOG_ERROR, "NeMo ASR settings invalid: select Korean/English and disable Whisper-native translation");
		return;
	}
	gf->nemo_running = true;
	try {
		gf->whisper_thread = std::thread(run, gf, config);
	} catch (...) {
		gf->nemo_running = false;
		obs_log(LOG_ERROR, "Unable to start NeMo ASR worker");
	}
}
}
