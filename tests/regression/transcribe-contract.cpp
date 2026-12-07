#include "../../src/asr/transcribe-contract.h"
#include <iostream>
#include <limits>
#include <stdexcept>
using namespace localvocal::asr;
static void check(bool c,const char *s) { if(!c)throw std::runtime_error(s); }
int main() {
	try {
		TranscribeConfig c{"ko","Nemotron","model.gguf",std::string(64,'a'),"cpu","worker.exe",0,5000};
		check(c.valid(),"valid settings");c.language="auto";check(!c.valid(),"explicit language");
		c.language="en";c.sha256="bad";check(!c.valid(),"checksum");c.sha256=std::string(64,'a');
		c.device="auto";check(!c.valid(),"no fallback");
		check(valid_transcribe_commit("60f6f85")&&!valid_transcribe_commit("60f6"),"pin");
		check(!valid_transcribe_commit("abcdef1"),"wrong runtime");
		check(read_frame_length(frame_length(0x01020304u).data())==0x01020304u,"LE frame");
		check(read_frame_length(frame_length(transcribe_error_frame).data())==transcribe_error_frame,"error frame");
		const float pcm[]={-2.0f,0.0f,2.0f,std::numeric_limits<float>::quiet_NaN()};
		const auto b=pcm16le(pcm,4);
		check(b.size()==8,"byte count");
		check(static_cast<unsigned char>(b[0])==1&&static_cast<unsigned char>(b[1])==128,"negative clamp");
		check(static_cast<unsigned char>(b[4])==255&&static_cast<unsigned char>(b[5])==127,"positive clamp");
		check(b[2]==0&&b[3]==0&&b[6]==0&&b[7]==0,"silence");
		check(pcm16le(pcm,transcribe_max_frames+1).empty()&&pcm16le(nullptr,1).empty(),"bound");
		std::cout<<"Managed transcribe.cpp protocol checks passed\n";return 0;
	}catch(const std::exception &e){std::cerr<<e.what()<<'\n';return 1;}
}
