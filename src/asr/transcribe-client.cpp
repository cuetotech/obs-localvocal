#include "transcribe-client.h"
#include "transcription-filter-data.h"
#include "plugin-support.h"
#include "model-utils/installed-models.h"
#include <obs-module.h>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#include <QStringList>
#include <chrono>
#include <memory>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif
namespace localvocal::asr {
namespace {
thread_local std::unique_ptr<QProcess> worker;
bool cancelled(transcription_filter_data *gf,uint64_t generation) {
	return !gf->transcribe_running.load() || !gf->active.load() || gf->transcribe_muted.load() ||
	       gf->clear_buffers.load() || gf->caption_generation.load()!=generation;
}
bool read_exact(transcription_filter_data *gf,uint64_t generation,QByteArray &out,
		qsizetype count,QElapsedTimer &timer,int timeout) {
	while(out.size()<count) {
		if(cancelled(gf,generation)||timer.elapsed()>=timeout) return false;
		out.append(worker->read(count-out.size()));
		if(out.size()==count) return true;
		if(worker->state()==QProcess::NotRunning) return false;
		worker->waitForReadyRead(25);
	}
	return true;
}
std::optional<std::string> read_reply(transcription_filter_data *gf,uint64_t generation,
				     QElapsedTimer &timer,int timeout) {
	QByteArray h;
	if(!read_exact(gf,generation,h,4,timer,timeout)) return {};
	const auto size=read_frame_length(h.constData());
	if(size>transcribe_max_text_bytes) return {};
	QByteArray data;
	if(!read_exact(gf,generation,data,static_cast<qsizetype>(size),timer,timeout)) return {};
	if(QString::fromUtf8(data).toUtf8()!=data||data.contains('\0')) return {};
	return data.toStdString();
}
bool failed(transcription_filter_data *gf,bool was_cancelled) {
	stop_transcribe_worker(gf);
	{
		std::lock_guard<std::mutex> lock(gf->whisper_buf_mutex);
		discard_audio_input_locked(gf,false,!was_cancelled);
	}
	gf->transcribe_retry_after=std::chrono::steady_clock::now()+std::chrono::seconds(3);
	if(!was_cancelled) obs_log(LOG_WARNING,"Managed transcribe.cpp worker unavailable; retrying without fallback");
	return false;
}
}
TranscribeConfig read_transcribe_settings(obs_data *s) {
	TranscribeConfig c;
	c.language=obs_data_get_string(s,"transcribe_language");
	c.model=obs_data_get_string(s,"transcribe_model");
	c.device=obs_data_get_string(s,"transcribe_device");
	c.device_ordinal=static_cast<int>(obs_data_get_int(s,"transcribe_device_ordinal"));
	c.timeout_ms=static_cast<int>(obs_data_get_int(s,"transcribe_timeout_ms"));
	try {
		const auto &catalog=models_info();const auto it=catalog.find(c.model);
		if(it==catalog.end()||it->second.type!=MODEL_TYPE_TRANSCRIPTION_GGUF||
		   it->second.files.size()!=1||!localvocal::model_installed_locally(it->second)) return c;
		const auto &file=it->second.files.front();const auto folder=find_model_folder(it->second);
		if(!folder||!valid_transcribe_sha(file.sha256)) return c;
		const auto path=(*folder/std::filesystem::u8path(localvocal::model_filename(file.url))).u8string();
		c.model_path.assign(path.begin(),path.end());
		c.sha256=file.sha256;
		char *exe=obs_module_file(c.device=="cpu"?"runtime/transcribe-worker-cpu.exe":"runtime/transcribe-worker-vulkan.exe");
		if(exe){c.worker_path=exe;bfree(exe);}
	}catch(...){c.model_path.clear();}
	return c;
}
void stop_transcribe_worker(transcription_filter_data *gf) {
	gf->transcribe_ready=false;
	if(!worker)return;
	worker->closeWriteChannel();
	if(worker->state()!=QProcess::NotRunning&&!worker->waitForFinished(100)){
		worker->kill();worker->waitForFinished(1000);
	}
	worker.reset();
}
bool ensure_transcribe_worker(transcription_filter_data *gf) {
	if(worker&&worker->state()==QProcess::Running&&gf->transcribe_ready.load())return true;
	if(worker)return failed(gf,false);
	if(std::chrono::steady_clock::now()<gf->transcribe_retry_after)return false;
	const auto generation=gf->caption_generation.load();
	if(cancelled(gf,generation))return false;
	const auto &c=gf->transcribe_config;
	if(!c.valid())return false;
	worker=std::make_unique<QProcess>();
	worker->setProcessChannelMode(QProcess::SeparateChannels);
	worker->setStandardErrorFile(QProcess::nullDevice());
	worker->setProgram(QString::fromUtf8(c.worker_path.c_str()));
	worker->setWorkingDirectory(QFileInfo(worker->program()).absolutePath());
#ifdef _WIN32
	worker->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args){args->flags|=CREATE_NO_WINDOW;});
#endif
	worker->setArguments({QString::fromUtf8(c.model_path.c_str()),QString::fromStdString(c.sha256),
		QString::fromStdString(c.language),QString::fromStdString(c.device),
		QString::number(c.device_ordinal),QString::number(QCoreApplication::applicationPid())});
	worker->start(QIODevice::ReadWrite);
	if(!worker->waitForStarted(1000))return failed(gf,cancelled(gf,generation));
	QElapsedTimer timer;timer.start();
	const auto hello=read_reply(gf,generation,timer,60000);
	if(!hello)return failed(gf,cancelled(gf,generation));
	const auto parts=QString::fromStdString(*hello).split('|');
	if(parts.size()!=4||parts[0]!="LVTC2"||!valid_transcribe_commit(parts[1].toStdString())||
	   parts[2].toStdString()!=c.device||parts[3].isEmpty()||cancelled(gf,generation))
		return failed(gf,cancelled(gf,generation));
	obs_log(LOG_INFO,"Managed transcribe.cpp ready: %s; device=%s; startup=%lld ms",
		c.model.c_str(),parts[3].toUtf8().constData(),static_cast<long long>(timer.elapsed()));
	gf->transcribe_ready=true;return true;
}
std::optional<std::string> request_transcription(transcription_filter_data *gf,const float *pcm,size_t frames,uint64_t generation) {
	if(cancelled(gf,generation)||!ensure_transcribe_worker(gf)||cancelled(gf,generation))return {};
	try {
		const auto body=pcm16le(pcm,frames);if(body.empty())return {};
		const auto header=frame_length(static_cast<uint32_t>(body.size()));
		QElapsedTimer timer;timer.start();const int timeout=gf->transcribe_config.timeout_ms;
		if(worker->write(header.data(),static_cast<qint64>(header.size()))!=static_cast<qint64>(header.size())||
		   worker->write(body.data(),static_cast<qint64>(body.size()))!=static_cast<qint64>(body.size())){
			failed(gf,cancelled(gf,generation));return {};
		}
		while(worker->bytesToWrite()>0&&!cancelled(gf,generation)&&timer.elapsed()<timeout){
			worker->waitForBytesWritten(25);if(worker->state()==QProcess::NotRunning)break;
		}
		if(worker->bytesToWrite()>0||cancelled(gf,generation)){failed(gf,cancelled(gf,generation));return {};}
		const auto result=read_reply(gf,generation,timer,timeout);
		if(!result||cancelled(gf,generation)){failed(gf,cancelled(gf,generation));return {};}
		return result;
	}catch(...){failed(gf,cancelled(gf,generation));return {};}
}
}
