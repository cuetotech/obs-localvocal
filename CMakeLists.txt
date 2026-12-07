cmake_minimum_required(VERSION 3.28...4.12)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" ON)
option(ENABLE_QT "Use Qt functionality" ON)
option(ENABLE_TESTS "Enable tests" OFF)
option(ENABLE_TRANSCRIBE_CPP "Enable experimental Windows managed native transcribe.cpp ASR" OFF)
option(ENABLE_MANAGED_ASR "Enable Windows managed NeMo runtime installer/supervisor" OFF)
option(ENABLE_DOWNLOAD_TESTS "Build isolated Qt/curl model download tests" OFF)
option(ENABLE_RESPONSE_TESTS "Build Responses API parser contract tests" OFF)
option(ENABLE_WEBVTT "Enable WebVTT embedding" ON)
option(ENABLE_NEMO_ASR "Experimental loopback NeMo streaming ASR (Windows x64)" OFF)

option(USE_SYSTEM_CURL "Use system cURL" OFF)
option(USE_SYSTEM_ICU "Use system ICU" OFF)
option(USE_SYSTEM_ONNXRUNTIME "Use system ONNX Runtime" OFF)
option(USE_SYSTEM_WHISPERCPP "Use system Whisper.cpp library" OFF)
option(USE_SYSTEM_CTRANSLATE2 "Use system CTranslate2 library" OFF)
option(USE_SYSTEM_SENTENCEPIECE "Use system sentencepiece library" OFF)
option(LINUX_SOURCE_BUILD
       "Build Whispercpp dependency from source on Linux instead of using one of the precompiled variants" OFF)
option(
  WHISPER_DYNAMIC_BACKENDS
  "Build backends for all CPU variants when building Whispercpp from source, instead of only building one CPU backend optimised for the host system"
  OFF)
option(
  WHISPER_BUILD_ALL_CUDA_ARCHITECTURES
  "Build CUDA backend for all NVidia architectures when building Whispercpp from source, instead of only building for the host system's GPU"
  OFF)

# Doesn't seem to do anything set(DISABLE_ONNXRUNTIME_GPU OFF CACHE STRING "Disables GPU support of ONNX Runtime (Only
# valid on Linux)")

if(CMAKE_MAJOR_VERSION EQUAL 4)
  message(STATUS "CMake 4 detected")
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

# Identify the revision compiled into the DLL, not just the outer artifact.
# Unknown/dirty builds must not masquerade as a clean CI revision.
set(LOCALVOCAL_BUILD_REVISION "unknown")
find_package(Git QUIET)
if(Git_FOUND)
  execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE _localvocal_git_head OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _localvocal_git_status ERROR_QUIET)
  string(LENGTH "${_localvocal_git_head}" _localvocal_git_length)
  if(_localvocal_git_status EQUAL 0 AND _localvocal_git_length EQUAL 40 AND
     _localvocal_git_head MATCHES "^[0-9a-fA-F]+$")
    execute_process(COMMAND "${GIT_EXECUTABLE}" diff --quiet HEAD --
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
      RESULT_VARIABLE _localvocal_dirty ERROR_QUIET)
    if(_localvocal_dirty EQUAL 0)
      set(LOCALVOCAL_BUILD_REVISION "${_localvocal_git_head}")
    elseif(_localvocal_dirty EQUAL 1)
      set(LOCALVOCAL_BUILD_REVISION "${_localvocal_git_head}-dirty")
    endif()
  endif()
endif()
if(DEFINED ENV{GITHUB_SHA} AND NOT LOCALVOCAL_BUILD_REVISION STREQUAL "$ENV{GITHUB_SHA}")
  message(FATAL_ERROR "LocalVocal CI source revision is not the exact clean checkout")
endif()
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
  LOCALVOCAL_BUILD_REVISION="${LOCALVOCAL_BUILD_REVISION}")

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)
endif()

if(ENABLE_QT)
  find_package(Qt6 COMPONENTS Widgets Core)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Core Qt6::Widgets)
  target_compile_options(
    ${CMAKE_PROJECT_NAME} PRIVATE $<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-quoted-include-in-framework-header
                                  -Wno-comma>)
  set_target_properties(
    ${CMAKE_PROJECT_NAME}
    PROPERTIES AUTOMOC ON
               AUTOUIC ON
               AUTORCC ON)
endif()

if(USE_SYSTEM_CURL)
  find_package(CURL REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE "${CURL_LIBRARIES}")
  target_include_directories(${CMAKE_PROJECT_NAME} SYSTEM PUBLIC "${CURL_INCLUDE_DIRS}")
else()
  include(cmake/BuildMyCurl.cmake)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE libcurl)
endif()

if(DEFINED ENV{ACCELERATION})
  set(ACCELERATION
      $ENV{ACCELERATION}
      CACHE STRING "Acceleration to use" FORCE)
endif()
if(NOT DEFINED ACCELERATION)
  set(ACCELERATION
      "generic"
      CACHE STRING "Acceleration to use")
endif()
set_property(CACHE ACCELERATION PROPERTY STRINGS "generic" "nvidia" "amd")

if(UNIX AND NOT APPLE)
  set(BLA_VENDOR OpenBLAS)
  set(BLA_PREFER_PKGCONFIG ON)
  set(BLA_PKGCONFIG_BLAS openblas)
  find_package(BLAS REQUIRED)
endif()

include(cmake/BuildWhispercpp.cmake)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Whispercpp)

include(cmake/BuildCTranslate2.cmake)
include(cmake/BuildSentencepiece.cmake)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ct2 sentencepiece)

# Doesn't seem to do anything if(DISABLE_ONNXRUNTIME_GPU) target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
# DISABLE_ONNXRUNTIME_GPU) endif()

if(USE_SYSTEM_ONNXRUNTIME)
  if(OS_LINUX)
    find_package(Onnxruntime 1.20.1 REQUIRED)
    set(Onnxruntime_INCLUDE_PATH
        ${Onnxruntime_INCLUDE_DIR} ${Onnxruntime_INCLUDE_DIR}/onnxruntime
        ${Onnxruntime_INCLUDE_DIR}/onnxruntime/core/session ${Onnxruntime_INCLUDE_DIR}/onnxruntime/core/providers/cpu)
    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE "${Onnxruntime_LIBRARIES}")
    target_include_directories(${CMAKE_PROJECT_NAME} SYSTEM PUBLIC "${Onnxruntime_INCLUDE_PATH}")
  else()
    message(FATAL_ERROR "System ONNX Runtime is only supported on Linux!")
  endif()
else()
  include(cmake/FetchOnnxruntime.cmake)
endif()

if(USE_SYSTEM_ICU)
  find_package(
    ICU 70.1
    COMPONENTS data uc i18n
    REQUIRED)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE "${ICU_LIBRARIES}")
  target_include_directories(${CMAKE_PROJECT_NAME} SYSTEM PUBLIC "${ICU_INCLUDE_DIRS}")
else()
  find_library(ICU_DATA_LIB icudata OPTIONAL)
  find_library(ICU_UC_LIB icuuc OPTIONAL)
  find_library(ICU_I18N_LIB icui18n OPTIONAL)

  if(ICU_DATA_LIB
     AND ICU_UC_LIB
     AND ICU_I18N_LIB)
    list(APPEND ICU_LIBRARIES ${ICU_DATA_LIB} ${ICU_UC_LIB} ${ICU_I18N_LIB})
    message(STATUS "Cached ICU libs: " ${ICU_LIBRARIES})
    set(ICU_INCLUDE_DIR "${CMAKE_BINARY_DIR}/ICU_build-prefix/include")
    message(STATUS "Cached ICU include dir: " ${ICU_INCLUDE_DIR})

    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE "${ICU_LIBRARIES}")
    target_include_directories(${CMAKE_PROJECT_NAME} SYSTEM PUBLIC ${ICU_INCLUDE_DIR})
  else()
    include(cmake/BuildICU.cmake)
    # Add ICU to the target
    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ICU)
    target_include_directories(${CMAKE_PROJECT_NAME} SYSTEM PUBLIC ${ICU_INCLUDE_DIR})
  endif()
endif()

# check env var for extra verbose logging
if(DEFINED ENV{LOCALVOCAL_EXTRA_VERBOSE})
  target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE LOCALVOCAL_EXTRA_VERBOSE)
endif()

if(ENABLE_WEBVTT)
  include(cmake/BuildWebVTT.cmake)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE c_webvtt_in_video_stream)
  target_compile_definitions(c_webvtt_in_video_stream INTERFACE ENABLE_WEBVTT)
endif()

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE src/plugin-main.c
          src/translation-hotkeys.cpp
          src/transcription-filter.cpp
          src/captions/caption-audit-obs.cpp
          src/transcription-filter.c
          src/transcription-filter-callbacks.cpp
          src/transcription-filter-properties.cpp
          src/transcription-filter-utils.cpp
          src/transcription-utils.cpp
          src/model-utils/model-downloader.cpp
          src/model-utils/model-downloader-ui.cpp
          src/model-utils/model-infos.cpp
          src/model-utils/model-find-utils.cpp
          src/model-utils/sha256.cpp
          src/whisper-utils/whisper-processing.cpp
          src/whisper-utils/whisper-utils.cpp
          src/whisper-utils/whisper-model-utils.cpp
          src/whisper-utils/whisper-params.cpp
          src/whisper-utils/silero-vad-onnx.cpp
          src/whisper-utils/token-buffer-thread.cpp
          src/whisper-utils/vad-processing.cpp
          src/translation/language_codes.cpp
          src/translation/translation.cpp
          src/translation/translation-utils.cpp
          src/ui/filter-replace-utils.cpp
          src/translation/translation-language-utils.cpp
          src/ui/filter-replace-dialog.cpp
          src/ui/model-library-dialog.cpp
          src/ui/language-library-dialog.cpp)

if(ENABLE_TRANSCRIBE_CPP)
  if(NOT WIN32 OR NOT ENABLE_QT OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "ENABLE_TRANSCRIBE_CPP requires Windows x64 and Qt")
  endif()
  target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE ENABLE_TRANSCRIBE_CPP)
  target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/asr/transcribe-client.cpp)
endif()

if(ENABLE_NEMO_ASR)
  if(NOT WIN32 OR NOT ENABLE_QT OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "ENABLE_NEMO_ASR requires Windows x64 and Qt")
  endif()
  find_package(Qt6 REQUIRED COMPONENTS Network)
  target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE Qt6::Network)
  target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE LOCALVOCAL_NEMO_ASR)
  target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/asr/nemo-service.cpp)
  add_subdirectory(tests/nemo-qt)
endif()

if(ENABLE_MANAGED_ASR)
  if(NOT WIN32 OR NOT ENABLE_QT OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT ENABLE_NEMO_ASR OR NOT ENABLE_TRANSCRIBE_CPP)
    message(FATAL_ERROR "ENABLE_MANAGED_ASR requires Windows x64, Qt and both ASR adapters")
  endif()
  target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE LOCALVOCAL_MANAGED_ASR)
  target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/asr/managed-asr.cpp)
endif()

add_subdirectory(src/translation/cloud-translation)

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})

if(APPLE)
  # Brute force ftw
  add_custom_command(
    TARGET "${CMAKE_PROJECT_NAME}"
    POST_BUILD VERBATIM
    COMMAND /usr/bin/codesign --force --deep --verify --verbose --sign "${CODESIGN_IDENTITY}"
            "${CMAKE_BINARY_DIR}/${CMAKE_BUILD_TYPE}/${PROJECT_NAME}.plugin/Contents/MacOS/${PROJECT_NAME}")
endif()

if(ENABLE_TESTS)
  add_subdirectory(src/tests)
endif()
if(ENABLE_DOWNLOAD_TESTS)
  add_subdirectory(tests/download-qt)
endif()
if(ENABLE_RESPONSE_TESTS)
  enable_testing()
  add_subdirectory(tests/responses)
endif()
