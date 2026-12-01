cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain file")
  else()
    message(FATAL_ERROR "Please define VITASDK environment variable to point to your VitaSDK installation.")
  endif()
endif()

project(XcitedStreamVita LANGUAGES C CXX)

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "XcitedStream")
set(VITA_TITLEID  "XCIT00001")
set(VITA_VERSION  "01.00")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
FetchContent_Declare(
  nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3
  GIT_SHALLOW TRUE
)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

set(XCITED_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(XCITED_VITA_GIT_SHA "dev" CACHE STRING "Short git commit SHA embedded for OTA self-updater")

add_executable(${PROJECT_NAME}
  # PS Vita platform & native streaming engine
  src/main_vita.cpp
  src/vita_http_client.cpp
  src/vita_vault.cpp
  src/vita_decoder.cpp
  src/vita_audio.cpp
  src/vita_input.cpp
  src/vita_webrtc.cpp
  src/vita_autotuner.cpp
  src/vita_updater.cpp
  src/vita_telemetry.cpp

  # Shared XcitedStream core / Xbox Live / GSSV / RTP / Input / QR modules
  ${XCITED_ROOT}/src/core/logger.cpp
  ${XCITED_ROOT}/src/auth/xbox_auth.cpp
  ${XCITED_ROOT}/src/protocol/gssv_client.cpp
  ${XCITED_ROOT}/src/protocol/sdp_utils.cpp
  ${XCITED_ROOT}/src/protocol/input_packet.cpp
  ${XCITED_ROOT}/src/ui/qr_code.cpp
)

target_include_directories(${PROJECT_NAME} PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${XCITED_ROOT}/src
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
  XCITED_VITA=1
  XCITED_VITA_GIT_SHA="${XCITED_VITA_GIT_SHA}"
)

target_compile_options(${PROJECT_NAME} PRIVATE
  -O2
  -pthread
  -Wall
  -Wno-unused-parameter
  -Wno-sign-compare
  -Wno-psabi
)

# Force static libpthread.a to link pthread_create so libstdc++ __gthread_active_p() == 1
# and std::mutex is genuinely active across native sceKernelCreateThread workers.
target_link_options(${PROJECT_NAME} PRIVATE
  -Wl,-u,pthread_create
)

target_link_libraries(${PROJECT_NAME} PRIVATE
  nlohmann_json::nlohmann_json
  vita2d
  freetype
  curl
  zstd
  ssl
  crypto
  opus
  png
  bz2
  jpeg
  z
  m
  pthread
  SceDisplay_stub
  SceGxm_stub
  SceCtrl_stub
  SceTouch_stub
  SceAudio_stub
  SceVideodec_stub
  SceNet_stub
  SceNetCtl_stub
  SceHttp_stub
  SceSsl_stub
  SceSysmodule_stub
  ScePgf_stub
  ScePower_stub
  SceCommonDialog_stub
  SceAppMgr_stub
  ScePromoterUtil_stub
)

# Tiny VitaShell-style OTA updater helper (XCITUPD01) bundled inside app0:updater/
# so XcitedStream can close itself, promote the verified VPK via ScePromoterUtil,
# and relaunch automatically without hitting EACCES on read-only ux0:app/XCIT00001.
add_executable(XcitedUpdater
  src/vita_updater_helper.cpp
)
target_compile_options(XcitedUpdater PRIVATE -O2 -Wall -Wno-unused-parameter)
target_link_libraries(XcitedUpdater PRIVATE
  SceAppMgr_stub
  SceSysmodule_stub
  ScePromoterUtil_stub
)
vita_create_self(updater_eboot.bin XcitedUpdater UNSAFE)

add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/updater_param.sfo"
  COMMAND "$ENV{VITASDK}/bin/vita-mksfoex" -s TITLE_ID=XCITUPD01 -s APP_VER=01.00 "XcitedUpdater" "${CMAKE_CURRENT_BINARY_DIR}/updater_param.sfo"
  COMMENT "Generating XCITUPD01 updater_param.sfo"
)
add_custom_target(XcitedUpdaterAssets ALL
  DEPENDS
    "${CMAKE_CURRENT_BINARY_DIR}/updater_eboot.bin"
    "${CMAKE_CURRENT_BINARY_DIR}/updater_param.sfo"
)
add_dependencies(${PROJECT_NAME} XcitedUpdaterAssets)

# UNSAFE flag enables full hardware H.264 videodec, ScePromoterUtil & ux0:data vault access
vita_create_self(eboot.bin ${PROJECT_NAME} UNSAFE)

set(VPK_FILES
  FILE sce_sys/icon0.png sce_sys/icon0.png
  FILE sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
  FILE sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
  FILE sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
  FILE "${CMAKE_CURRENT_BINARY_DIR}/updater_eboot.bin" updater/eboot.bin
  FILE "${CMAKE_CURRENT_BINARY_DIR}/updater_param.sfo" updater/param.sfo
)

# Bundle Mozilla CA certificates so HTTPS works even on Vitas without iTLS-Enso!
if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/cacert.pem")
  list(APPEND VPK_FILES FILE "${CMAKE_CURRENT_BINARY_DIR}/cacert.pem" cacert.pem)
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/cacert.pem")
  list(APPEND VPK_FILES FILE "${CMAKE_CURRENT_SOURCE_DIR}/cacert.pem" cacert.pem)
endif()

# Bundle hinted Roboto Medium TTF for razor-sharp FreeType vector UI typography
if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/font.ttf")
  list(APPEND VPK_FILES FILE "${CMAKE_CURRENT_BINARY_DIR}/font.ttf" font.ttf)
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/font.ttf")
  list(APPEND VPK_FILES FILE "${CMAKE_CURRENT_SOURCE_DIR}/font.ttf" font.ttf)
endif()

vita_create_vpk(XcitedStream-vita.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  ${VPK_FILES}
)
