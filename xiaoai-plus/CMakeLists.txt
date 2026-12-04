cmake_minimum_required(VERSION 3.16)
project(xiaoai_plus LANGUAGES CXX)

option(XIAOAI_NATIVE_ONLY "Build the native speech frontend without ALSA capture/KWS" OFF)
option(XIAOAI_CASCADE_HOST_TESTS "Build host-native cascade offline unit tests without sherpa/webrtc" OFF)
option(XIAOAI_CASCADE_HOST_E2E "Build host-native cascade E2E black-box benchmark without sherpa/webrtc" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SHERPA_ONNX_STATIC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/assets/sherpa_onnx_static" CACHE PATH "Path to sherpa_onnx static package root")

include(FetchContent)

# Force ZLIB and OpenSSL to resolve to static .a BEFORE FetchContent
# so that ixwebsocket picks up the static versions.
find_library(ZLIB_STATIC_LIB NAMES libz.a HINTS ${CMAKE_SYSROOT}/usr/lib NO_DEFAULT_PATH)
find_library(SSL_STATIC_LIB NAMES libssl.a HINTS ${CMAKE_SYSROOT}/usr/lib NO_DEFAULT_PATH)
find_library(CRYPTO_STATIC_LIB NAMES libcrypto.a HINTS ${CMAKE_SYSROOT}/usr/lib NO_DEFAULT_PATH)
if(ZLIB_STATIC_LIB)
  set(ZLIB_LIBRARY ${ZLIB_STATIC_LIB} CACHE FILEPATH "" FORCE)
endif()


if(SSL_STATIC_LIB)
  set(OPENSSL_SSL_LIBRARY ${SSL_STATIC_LIB} CACHE FILEPATH "" FORCE)
endif()
if(CRYPTO_STATIC_LIB)
  set(OPENSSL_CRYPTO_LIBRARY ${CRYPTO_STATIC_LIB} CACHE FILEPATH "" FORCE)
endif()

FetchContent_Declare(
  nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3
)
FetchContent_MakeAvailable(nlohmann_json)

FetchContent_Declare(
  spdlog
  GIT_REPOSITORY https://github.com/gabime/spdlog.git
  GIT_TAG v1.15.1
)
FetchContent_MakeAvailable(spdlog)

find_package(Threads REQUIRED)

set(XIAOAI_CASCADE_OFFLINE_SOURCES
  src/cascade/cascade_config.cpp
  src/cascade/cost_meter.cpp
  src/cascade/vad_endpoint.cpp
  src/cascade/sentence_splitter.cpp
  src/cascade/local_intent.cpp
  src/cascade/cascade_app.cpp
  src/cascade/admin_http_server.cpp
  src/audio/kws_preprocess.cpp
)

set(XIAOAI_CASCADE_CORE_SOURCES
  ${XIAOAI_CASCADE_OFFLINE_SOURCES}
  src/cascade/https_stream_client.cpp
  src/cascade/web_search.cpp
  src/cascade/weather_client.cpp
  src/cascade/llm_openai_sse.cpp
  src/cascade/asr_volc_sauc.cpp
  src/cascade/asr_openai_http.cpp
  src/cascade/tts_volc_bidi.cpp
  src/cascade/tts_openai_stream.cpp
)

if(XIAOAI_CASCADE_HOST_TESTS)
  add_library(xiaoai_cascade_offline STATIC ${XIAOAI_CASCADE_OFFLINE_SOURCES})
  target_include_directories(xiaoai_cascade_offline PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(xiaoai_cascade_offline PUBLIC
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    Threads::Threads
  )
  add_executable(cascade_offline_tests tests/cascade_offline_tests.cpp)
  target_link_libraries(cascade_offline_tests PRIVATE xiaoai_cascade_offline)
  target_compile_options(cascade_offline_tests PRIVATE -UNDEBUG)
  return()
endif()

if(XIAOAI_CASCADE_HOST_E2E)
  # Container x86_64 ships versioned shared libs (.so.3/.so.1) without dev symlinks.
  if(NOT OPENSSL_SSL_LIBRARY AND EXISTS "/usr/lib/x86_64-linux-gnu/libssl.so.3")
    set(OPENSSL_SSL_LIBRARY "/usr/lib/x86_64-linux-gnu/libssl.so.3" CACHE FILEPATH "" FORCE)
  endif()
  if(NOT OPENSSL_CRYPTO_LIBRARY AND EXISTS "/usr/lib/x86_64-linux-gnu/libcrypto.so.3")
    set(OPENSSL_CRYPTO_LIBRARY "/usr/lib/x86_64-linux-gnu/libcrypto.so.3" CACHE FILEPATH "" FORCE)
  endif()
  if(NOT OPENSSL_INCLUDE_DIR AND EXISTS "/usr/include/openssl/ssl.h")
    set(OPENSSL_INCLUDE_DIR "/usr/include" CACHE PATH "" FORCE)
  endif()
  if(NOT ZLIB_LIBRARY AND EXISTS "/usr/lib/x86_64-linux-gnu/libz.so.1")
    set(ZLIB_LIBRARY "/usr/lib/x86_64-linux-gnu/libz.so.1" CACHE FILEPATH "" FORCE)
  endif()
  if(NOT ZLIB_INCLUDE_DIR AND EXISTS "/usr/include/zlib.h")
    set(ZLIB_INCLUDE_DIR "/usr/include" CACHE PATH "" FORCE)
  endif()
endif()

FetchContent_Declare(
  ixwebsocket
  GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
  GIT_TAG v11.4.5
)
set(USE_TLS ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(ixwebsocket)

if(XIAOAI_CASCADE_HOST_E2E)
  add_library(xiaoai_cascade_e2e_core STATIC
    ${XIAOAI_CASCADE_CORE_SOURCES}
    src/realtime/frame_codec.cpp
  )
  target_include_directories(xiaoai_cascade_e2e_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${OPENSSL_INCLUDE_DIR}
    ${ZLIB_INCLUDE_DIR}
  )
  target_link_libraries(xiaoai_cascade_e2e_core PUBLIC
    nlohmann_json::nlohmann_json
    ixwebsocket::ixwebsocket
    spdlog::spdlog
    ${ZLIB_LIBRARY}
    ${OPENSSL_SSL_LIBRARY}
    ${OPENSSL_CRYPTO_LIBRARY}
    Threads::Threads
    ${CMAKE_DL_LIBS}
  )
  add_executable(cascade_e2e_bench tests/cascade_e2e_bench.cpp)
  target_link_libraries(cascade_e2e_bench PRIVATE xiaoai_cascade_e2e_core)
  target_compile_options(cascade_e2e_bench PRIVATE -UNDEBUG)
  return()
endif()

if(XIAOAI_NATIVE_ONLY)
  add_executable(xiaoai_native_probe
    src/native_probe_main.cpp
    src/native_speech/probe.cpp
    src/native_speech/source.cpp)
  target_include_directories(xiaoai_native_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(xiaoai_native_probe PRIVATE Threads::Threads)
  if(CMAKE_CROSSCOMPILING)
    target_link_options(xiaoai_native_probe PRIVATE -static -Wl,-z,noexecstack)
  endif()
  add_executable(xiaoai_native_speaker
    src/native_main.cpp
    src/app/native_app.cpp
    src/native_speech/source.cpp
    src/audio/player_aplay.cpp
    src/config/config.cpp
    src/realtime/client.cpp
    src/realtime/daily_usage.cpp
    src/realtime/o2_protocol.cpp
    src/realtime/frame_codec.cpp
    src/realtime/duplex_protocol.cpp)
  target_include_directories(xiaoai_native_speaker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(xiaoai_native_speaker PRIVATE
    nlohmann_json::nlohmann_json ixwebsocket::ixwebsocket spdlog::spdlog
    ${ZLIB_STATIC_LIB} ${SSL_STATIC_LIB} ${CRYPTO_STATIC_LIB}
    Threads::Threads ${CMAKE_DL_LIBS})
  if(CMAKE_CROSSCOMPILING)
    target_link_options(xiaoai_native_speaker PRIVATE -static -Wl,-z,noexecstack)
  endif()
  return()
endif()

# --- sherpa-onnx static libraries ---
find_path(SHERPA_ONNX_INCLUDE_DIR
  NAMES sherpa-onnx/c-api/cxx-api.h
  HINTS ${SHERPA_ONNX_STATIC_ROOT}
  PATH_SUFFIXES include
  NO_CMAKE_FIND_ROOT_PATH)

set(_sherpa_static_libs
  sherpa-onnx-cxx-api
  sherpa-onnx-c-api
  sherpa-onnx-core
  kaldi-decoder-core
  sherpa-onnx-kaldifst-core
  sherpa-onnx-fstfar
  sherpa-onnx-fst
  kaldi-native-fbank-core
  kissfft-float
  onnxruntime
  ssentencepiece_core
)
set(SHERPA_ONNX_STATIC_LIBRARIES "")
foreach(_lib ${_sherpa_static_libs})
  find_library(_found_${_lib}
    NAMES ${_lib}
    HINTS ${SHERPA_ONNX_STATIC_ROOT}
    PATH_SUFFIXES lib
    NO_DEFAULT_PATH
    NO_CMAKE_FIND_ROOT_PATH)
  if(NOT _found_${_lib})
    message(FATAL_ERROR "Static lib not found: ${_lib} in ${SHERPA_ONNX_STATIC_ROOT}/lib")
  endif()
  list(APPEND SHERPA_ONNX_STATIC_LIBRARIES ${_found_${_lib}})
endforeach()

# --- webrtc static library ---
find_library(WEBRTC_STATIC_LIB NAMES libwebrtc_audio_processing.a HINTS ${CMAKE_SYSROOT}/usr/lib NO_DEFAULT_PATH)

if(NOT SHERPA_ONNX_INCLUDE_DIR)
  message(FATAL_ERROR "sherpa-onnx headers not found. Set SHERPA_ONNX_STATIC_ROOT")
endif()
if(NOT ZLIB_STATIC_LIB)
  message(FATAL_ERROR "libz.a not found in sysroot")
endif()
if(NOT WEBRTC_STATIC_LIB)
  message(FATAL_ERROR "libwebrtc_audio_processing.a not found in sysroot")
endif()

find_path(ZLIB_INCLUDE_DIR NAMES zlib.h HINTS ${CMAKE_SYSROOT}/usr/include)
find_path(WEBRTC_INCLUDE_DIR NAMES webrtc/modules/audio_processing/include/audio_processing.h
  HINTS ${CMAKE_SYSROOT}/usr/include/webrtc_audio_processing ${CMAKE_SYSROOT}/usr/include)

# --- core library ---
add_library(xiaoai_plus_core
  src/memory/core.cpp
  src/memory/service.cpp
  src/memory/http.cpp
  src/memory/selftest.cpp
  src/app/app.cpp
  src/bridge/ax5_bridge_server.cpp
  src/device/device_control.cpp
  src/input/stop_key.cpp
  src/app/native_wake_monitor.cpp
  src/audio/recorder_arecord.cpp
  src/audio/kws_diagnostics.cpp
  src/audio/kws_preprocess.cpp
  src/audio/player_aplay.cpp
  src/config/config.cpp
  src/audio/aec_webrtc.cpp
  src/audio/subband_aec.cpp
  src/audio/shadow_voice.cpp
  src/audio/shadow_webrtc.cpp
  src/audio/ordinary_barge_capture.cpp
  src/realtime/client.cpp
  src/realtime/daily_usage.cpp
  src/realtime/o2_protocol.cpp
  src/realtime/frame_codec.cpp
  src/realtime/duplex_protocol.cpp
  src/wakeup/gate.cpp
  src/wakeup/trigger.cpp
  src/wakeup/dual_wake_decider.cpp
  src/wakeup/local_listener.cpp
  src/wakeup/kws_zipformer.cpp
)

target_include_directories(xiaoai_plus_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${SHERPA_ONNX_INCLUDE_DIR}
  ${ZLIB_INCLUDE_DIR}
)
if(WEBRTC_INCLUDE_DIR)
  target_include_directories(xiaoai_plus_core PUBLIC ${WEBRTC_INCLUDE_DIR})
endif()
target_compile_definitions(xiaoai_plus_core PUBLIC WEBRTC_POSIX WEBRTC_AUDIO_PROCESSING_ONLY_BUILD)

target_link_libraries(xiaoai_plus_core
  PUBLIC
    nlohmann_json::nlohmann_json
    ixwebsocket::ixwebsocket
    spdlog::spdlog
    ${SHERPA_ONNX_STATIC_LIBRARIES}
    ${WEBRTC_STATIC_LIB}
    ${ZLIB_STATIC_LIB}
    ${SSL_STATIC_LIB}
    ${CRYPTO_STATIC_LIB}
    Threads::Threads
    ${CMAKE_DL_LIBS}
)

# Read-only input mapping utility; only run during the later authorized install.
add_executable(xiaoai_input_keys toolchain/input-keys.cpp)
if(CMAKE_CROSSCOMPILING)
  target_link_options(xiaoai_input_keys PRIVATE -static -Wl,-z,noexecstack)
endif()

# --- main executable ---
add_executable(xiaoai_plus_speaker src/main.cpp)
target_link_libraries(xiaoai_plus_speaker PRIVATE xiaoai_plus_core)

# Fully static binary so it runs on older glibc devices (device has glibc 2.25)
if(CMAKE_CROSSCOMPILING)
  target_link_options(xiaoai_plus_speaker PRIVATE -static -Wl,-z,noexecstack)
endif()

# --- cascade AX5 server (new clean ASR+LLM+TTS architecture) ---
add_library(xiaoai_cascade_core STATIC ${XIAOAI_CASCADE_CORE_SOURCES})
target_include_directories(xiaoai_cascade_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(xiaoai_cascade_core PUBLIC
  nlohmann_json::nlohmann_json
  ixwebsocket::ixwebsocket
  spdlog::spdlog
  ${ZLIB_STATIC_LIB}
  ${SSL_STATIC_LIB}
  ${CRYPTO_STATIC_LIB}
  Threads::Threads
)

add_executable(xiaoai_cascade_server src/cascade_main.cpp)
target_link_libraries(xiaoai_cascade_server PRIVATE xiaoai_cascade_core xiaoai_plus_core)
if(CMAKE_CROSSCOMPILING)
  target_link_options(xiaoai_cascade_server PRIVATE -static -Wl,-z,noexecstack)
endif()

# --- lightweight LX06 audio/control bridge (no onnxruntime/webrtc/openssl) ---
add_executable(lx06_audio_bridge
  src/bridge/lx06_bridge_main.cpp
  src/device/device_control.cpp
  src/audio/kws_preprocess.cpp
  src/audio/subband_aec.cpp
  src/audio/recorder_arecord.cpp
  src/audio/player_aplay.cpp
  src/app/native_wake_monitor.cpp
  src/input/stop_key.cpp
)
target_include_directories(lx06_audio_bridge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lx06_audio_bridge PRIVATE spdlog::spdlog Threads::Threads)
if(CMAKE_CROSSCOMPILING)
  target_link_options(lx06_audio_bridge PRIVATE -static -Wl,-z,noexecstack)
endif()

# Local integration probe; never part of the resident binary or deployment.
add_executable(ordinary_barge_app_offline_test EXCLUDE_FROM_ALL tests/ordinary_barge_app_offline_test.cpp)
target_link_libraries(ordinary_barge_app_offline_test PRIVATE xiaoai_plus_core)
target_compile_options(ordinary_barge_app_offline_test PRIVATE -UNDEBUG)
if(CMAKE_CROSSCOMPILING)
  target_link_options(ordinary_barge_app_offline_test PRIVATE -static -Wl,-z,noexecstack)
endif()

foreach(probe stop_key_app_test ordinary_barge_identity_app_test resume_snapshot_lifecycle_test
              kws_consumer_offline_test kws_prefix_freshness_test)
  add_executable(${probe} EXCLUDE_FROM_ALL tests/${probe}.cpp)
  target_link_libraries(${probe} PRIVATE xiaoai_plus_core)
  target_compile_options(${probe} PRIVATE -UNDEBUG)
  if(CMAKE_CROSSCOMPILING)
    target_link_options(${probe} PRIVATE -static -Wl,-z,noexecstack)
  endif()
endforeach()
