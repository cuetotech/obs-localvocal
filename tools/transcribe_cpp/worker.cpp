// Private persistent worker: compiled against the exact pinned upstream C ABI.
#include "transcribe.h"
#include "asr/transcribe-contract.h"
#include "model-utils/model-integrity.h"
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#endif
using namespace localvocal::asr;
namespace {
FILE *output=nullptr;
std::string safe(const char *s) { return s?s:""; }
bool reply(std::string_view s) {
	if(s.size()>transcribe_max_text_bytes) return false;
	const auto h=frame_length(static_cast<uint32_t>(s.size()));
	return std::fwrite(h.data(),1,h.size(),output)==h.size() &&
	       std::fwrite(s.data(),1,s.size(),output)==s.size() && std::fflush(output)==0;
}
transcribe_device_t select_device(const std::string &kind,int ordinal) {
	for(int i=0;i<transcribe_device_count();++i) {
		auto dev=transcribe_device_get(i);
		transcribe_device_info info;
		transcribe_device_info_init(&info);
		if(dev && transcribe_device_get_info(dev,&info)==TRANSCRIBE_OK &&
		   kind==safe(info.kind) && ordinal--==0) return dev;
	}
	return nullptr;
}
std::string language_for(const transcribe_capabilities &caps,const std::string &lang) {
	const auto locale=lang=="ko"?"ko-KR":"en-US";
	for(const auto &tag:{lang,std::string(locale)})
		for(int i=0;i<caps.n_languages;++i)
			if(tag==safe(caps.languages[i])) return tag;
	return {};
}
#ifdef _WIN32
std::string utf8(const wchar_t *s) {
	const int n=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,s,-1,nullptr,0,nullptr,nullptr);
	if(n<=0) throw std::runtime_error("invalid argument");
	std::string out(static_cast<size_t>(n),'\0');
	if(!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,s,-1,out.data(),n,nullptr,nullptr))
		throw std::runtime_error("invalid argument");
	out.pop_back();return out;
}
#endif
int run(const std::vector<std::string> &args) {
	const auto commit=safe(transcribe_version_commit());
	if(!valid_transcribe_commit(commit)) return 2;
	if(args.size()==2 && args[1]=="--probe") {
		if(!select_device("cpu",0)) return 2;
		std::printf("LVTC2|%s|cpu\n",commit.c_str());return 0;
	}
	if(args.size()!=7 || !valid_transcribe_sha(args[2]) || !valid_transcribe_language(args[3]) ||
	   (args[4]!="cpu"&&args[4]!="vulkan")) return 2;
	const int ordinal=std::stoi(args[5]);
	if(ordinal<0||ordinal>15) return 2;
#ifdef _WIN32
	HANDLE parent=OpenProcess(SYNCHRONIZE,FALSE,static_cast<DWORD>(std::stoul(args[6])));
	if(!parent) return 2;
	std::thread([parent] {
		WaitForSingleObject(parent,INFINITE);CloseHandle(parent);ExitProcess(3);
	}).detach();
	// Native diagnostics must not contaminate the private binary protocol.
	const int fd=_dup(_fileno(stdout));
	if(fd<0 || _setmode(fd,_O_BINARY)<0 || _setmode(_fileno(stdin),_O_BINARY)<0 ||
	   _dup2(_fileno(stderr),_fileno(stdout))!=0) return 2;
	output=_fdopen(fd,"wb");
#else
	output=stdout;
#endif
	if(!output || !localvocal::model_file_valid(std::filesystem::u8path(args[1]),args[2])) return 2;
	auto device=select_device(args[4],args[4]=="cpu"?0:ordinal);
	if(!device) return 2;
	transcribe_model_load_params params;
	transcribe_model_load_params_init(&params);params.device=device;
	transcribe_model *raw=nullptr;
	if(transcribe_model_load_file(args[1].c_str(),&params,&raw)!=TRANSCRIBE_OK) return 2;
	std::unique_ptr<transcribe_model,decltype(&transcribe_model_free)> model(raw,transcribe_model_free);
	if(!model || transcribe_model_device(model.get())!=device) return 2;
	transcribe_capabilities caps;
	transcribe_capabilities_init(&caps);
	if(transcribe_model_get_capabilities(model.get(),&caps)!=TRANSCRIBE_OK ||
	   caps.native_sample_rate!=16000) return 2;
	const auto language=language_for(caps,args[3]);
	if(language.empty()) return 2;
	transcribe_device_info info;
	transcribe_device_info_init(&info);
	if(transcribe_device_get_info(device,&info)!=TRANSCRIBE_OK) return 2;
	auto label=safe(info.description);if(label.empty()) label=safe(info.name);
	std::replace(label.begin(),label.end(),'|','_');
	if(!reply("LVTC2|"+commit+"|"+args[4]+"|"+label)) return 2;
	for(;;) {
		char h[4];const auto n=std::fread(h,1,sizeof(h),stdin);
		if(n==0 && std::feof(stdin)) return 0;
		if(n!=sizeof(h)) return 2;
		const uint32_t size=read_frame_length(h);
		if(!size || size%2 || size>transcribe_max_frames*2) return 2;
		if(caps.max_audio_ms>0 && static_cast<int64_t>(size/2)*1000>caps.max_audio_ms*16000) return 2;
		std::vector<unsigned char> bytes(size);
		if(std::fread(bytes.data(),1,bytes.size(),stdin)!=bytes.size()) return 2;
		std::vector<float> pcm(size/2);bool nonzero=false;
		for(size_t i=0;i<pcm.size();++i) {
			const uint32_t v=bytes[2*i]|(static_cast<uint32_t>(bytes[2*i+1])<<8);
			const int sample=v>=32768?static_cast<int>(v)-65536:static_cast<int>(v);
			pcm[i]=static_cast<float>(sample)/32768.0f;nonzero=nonzero||sample!=0;
		}
		if(!nonzero) { if(!reply("")) return 2;continue; }
		transcribe_session *raw_session=nullptr;
		if(transcribe_session_init(model.get(),nullptr,&raw_session)!=TRANSCRIBE_OK) return 2;
		std::unique_ptr<transcribe_session,decltype(&transcribe_session_free)> session(raw_session,transcribe_session_free);
		transcribe_run_params options;
		transcribe_run_params_init(&options);
		options.task=TRANSCRIBE_TASK_TRANSCRIBE;options.timestamps=TRANSCRIBE_TIMESTAMPS_NONE;
		options.language=language.c_str();
		if(transcribe_run(session.get(),pcm.data(),static_cast<int>(pcm.size()),&options)!=TRANSCRIBE_OK) return 2;
		const auto detected=safe(transcribe_detected_language(session.get()));
		if(!detected.empty() && detected!=language && detected!=args[3]) return 2;
		if(!reply(safe(transcribe_full_text(session.get())))) return 2;
	}
}
}
#ifdef _WIN32
int wmain(int argc,wchar_t **argv) {
	try { std::vector<std::string> a;for(int i=0;i<argc;++i)a.push_back(utf8(argv[i]));return run(a); }
	catch(...) { return 2; }
}
#else
int main(int argc,char **argv) {
	try { return run(std::vector<std::string>(argv,argv+argc)); }catch(...) { return 2; }
}
#endif
