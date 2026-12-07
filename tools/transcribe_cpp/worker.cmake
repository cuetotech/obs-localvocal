# Included in the independently configured upstream checkout; never link ggml into OBS.
if(NOT DEFINED LOCALVOCAL_SOURCE)
  message(FATAL_ERROR "LOCALVOCAL_SOURCE required")
endif()
add_executable(localvocal-transcribe-worker
  "${LOCALVOCAL_SOURCE}/tools/transcribe_cpp/worker.cpp"
  "${LOCALVOCAL_SOURCE}/src/model-utils/sha256.cpp")
target_include_directories(localvocal-transcribe-worker PRIVATE "${LOCALVOCAL_SOURCE}/src")
target_link_libraries(localvocal-transcribe-worker PRIVATE transcribe)
target_compile_features(localvocal-transcribe-worker PRIVATE cxx_std_17)
if(MSVC)
  target_compile_options(localvocal-transcribe-worker PRIVATE /utf-8)
endif()
