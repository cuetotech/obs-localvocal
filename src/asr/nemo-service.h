#pragma once
#include "nemo-contract.h"
struct transcription_filter_data;
struct obs_data;
namespace localvocal::asr {
void clear_nemo_input(transcription_filter_data *gf);
void start_nemo_service(transcription_filter_data *gf, obs_data *settings);
}
