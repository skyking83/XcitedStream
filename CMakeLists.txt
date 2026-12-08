cmake_minimum_required(VERSION 3.22)
project(XcitedStream VERSION 1.0.0 LANGUAGES C CXX)

# Embed build version & Git commit SHA for automatic GitHub update detection
set(XCITED_GIT_SHA "" CACHE STRING "Git commit SHA embedded into binary for auto-updates")
if(NOT XCITED_GIT_SHA)
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE XCITED_GIT_SHA_DETECTED
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(XCITED_GIT_SHA_DETECTED)
            set(XCITED_GIT_SHA "${XCITED_GIT_SHA_DETECTED}")
        endif()
    endif()
endif()
if(NOT XCITED_GIT_SHA)
    set(XCITED_GIT_SHA "dev")
endif()
set(XCITED_UPDATE_REPO "skyking83/XcitedStream" CACHE STRING "Default GitHub owner/repo for auto-updates")

add_compile_definitions(
    XCITED_APP_VERSION="${PROJECT_VERSION}"
    XCITED_GIT_SHA="${XCITED_GIT_SHA}"
    XCITED_UPDATE_REPO="${XCITED_UPDATE_REPO}"
)

if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS deployment target")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(ANDROID)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

if(MSVC)
    add_compile_options(/W3 /MP /utf-8 /EHsc)
    add_compile_definitions(
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
        UNICODE
        _UNICODE
    )
else()
    add_compile_options(-Wall -Wextra -Wno-unused-parameter)
    if(APPLE)
        add_compile_definitions(GL_SILENCE_DEPRECATION)
    endif()
endif()

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

# 1. nlohmann/json
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
    GIT_SHALLOW TRUE
)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

# 2. MbedTLS (pure C TLS/DTLS + Linux AES-GCM vault backend - zero OpenSSL/Perl/NASM needed)
FetchContent_Declare(
    mbedtls
    GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
    GIT_TAG v3.6.2
    GIT_SHALLOW TRUE
)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
add_compile_definitions(MBEDTLS_USER_CONFIG_FILE="${CMAKE_CURRENT_SOURCE_DIR}/cmake/mbedtls_user_config.h")
FetchContent_MakeAvailable(mbedtls)

# Provide FindMbedTLS compatibility variables & targets for libdatachannel + libsrtp
set(MbedTLS_FOUND TRUE CACHE BOOL "" FORCE)
set(MBEDTLS_FOUND TRUE CACHE BOOL "" FORCE)
set(MbedTLS_INCLUDE_DIR "${mbedtls_SOURCE_DIR}/include" CACHE PATH "" FORCE)
set(MBEDTLS_INCLUDE_DIRS "${mbedtls_SOURCE_DIR}/include" CACHE PATH "" FORCE)
set(MbedTLS_LIBRARY mbedtls CACHE STRING "" FORCE)
set(MbedCrypto_LIBRARY mbedcrypto CACHE STRING "" FORCE)
set(MbedX509_LIBRARY mbedx509 CACHE STRING "" FORCE)
set(MBEDTLS_LIBRARIES "$<BUILD_INTERFACE:mbedtls>;$<BUILD_INTERFACE:mbedx509>;$<BUILD_INTERFACE:mbedcrypto>" CACHE STRING "" FORCE)

if(NOT TARGET MbedTLS::MbedCrypto)
    add_library(MbedTLS::MbedCrypto INTERFACE IMPORTED GLOBAL)
    target_link_libraries(MbedTLS::MbedCrypto INTERFACE $<BUILD_INTERFACE:mbedcrypto>)
    target_include_directories(MbedTLS::MbedCrypto INTERFACE $<BUILD_INTERFACE:${mbedtls_SOURCE_DIR}/include>)
endif()
if(NOT TARGET MbedTLS::MbedX509)
    add_library(MbedTLS::MbedX509 INTERFACE IMPORTED GLOBAL)
    target_link_libraries(MbedTLS::MbedX509 INTERFACE $<BUILD_INTERFACE:mbedtls> $<BUILD_INTERFACE:mbedx509> $<BUILD_INTERFACE:mbedcrypto>)
    target_include_directories(MbedTLS::MbedX509 INTERFACE $<BUILD_INTERFACE:${mbedtls_SOURCE_DIR}/include>)
endif()
if(NOT TARGET MbedTLS::MbedTLS)
    add_library(MbedTLS::MbedTLS INTERFACE IMPORTED GLOBAL)
    target_link_libraries(MbedTLS::MbedTLS INTERFACE $<BUILD_INTERFACE:mbedtls> MbedTLS::MbedX509 MbedTLS::MbedCrypto)
    target_include_directories(MbedTLS::MbedTLS INTERFACE $<BUILD_INTERFACE:${mbedtls_SOURCE_DIR}/include>)
endif()

# 3. libdatachannel (WebRTC: ICE, DTLS, SRTP, SCTP, Media, RTCP)
FetchContent_Declare(
    libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    GIT_TAG v0.22.5
    GIT_SHALLOW TRUE
)
set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(USE_GNUTLS OFF CACHE BOOL "" FORCE)
set(USE_NICE OFF CACHE BOOL "" FORCE)
set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(NO_MEDIA OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(libdatachannel)

# 4. Opus audio codec
FetchContent_Declare(
    opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG v1.5.2
    GIT_SHALLOW TRUE
)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
if(WIN32)
    set(OPUS_STATIC_RUNTIME ON CACHE BOOL "" FORCE)
endif()
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(opus)

# 5. Dear ImGui
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.6
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(imgui)

if(WIN32)
    add_library(imgui_lib STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
    )
    target_include_directories(imgui_lib PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
elseif(ANDROID)
    add_library(imgui_lib STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
    )
    target_include_directories(imgui_lib PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
    target_compile_definitions(imgui_lib PUBLIC IMGUI_IMPL_OPENGL_ES3)
    target_link_libraries(imgui_lib PUBLIC GLESv3 EGL)
else()
    find_package(PkgConfig REQUIRED)
    find_package(OpenGL REQUIRED)
    find_package(CURL REQUIRED)
    find_package(ZLIB REQUIRED)
    pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil)

    add_library(imgui_lib STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl2.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
    )
    target_include_directories(imgui_lib PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
    target_link_libraries(imgui_lib PUBLIC
        PkgConfig::SDL2
        OpenGL::GL
    )
endif()

# Cross-platform core library shared by main executable and unit tests
set(XCITED_COMMON_SOURCES
    src/core/logger.cpp
    src/core/config.cpp
    src/core/http_client.cpp
    src/core/auto_tuner.cpp
    src/core/auto_updater.cpp
    src/auth/dpapi_vault.cpp
    src/auth/xbox_auth.cpp
    src/protocol/gssv_client.cpp
    src/protocol/sdp_utils.cpp
    src/protocol/input_packet.cpp
    src/webrtc/h264_depacketizer.cpp
    src/webrtc/xbox_rtcp_session.cpp
    src/webrtc/stream_session.cpp
    src/ui/qr_code.cpp
    src/ui/ui_manager.cpp
)

if(WIN32)
    add_library(xcited_core STATIC
        ${XCITED_COMMON_SOURCES}
        src/video/mf_decoder.cpp
        src/video/d3d11_renderer.cpp
        src/audio/audio_engine.cpp
        src/input/input_manager.cpp
        src/capture/media_capture.cpp
    )
elseif(ANDROID)
    add_library(xcited_core STATIC
        ${XCITED_COMMON_SOURCES}
        src/platform/android/android_bridge.cpp
        src/platform/android/android_mediacodec_decoder.cpp
        src/platform/android/android_gl_renderer.cpp
        src/platform/android/android_audio_engine.cpp
        src/platform/android/android_input_manager.cpp
    )
else()
    add_library(xcited_core STATIC
        ${XCITED_COMMON_SOURCES}
        src/platform/linux/vaapi_decoder.cpp
        src/platform/linux/v4l2_m2m_decoder.cpp
        src/platform/linux/gl_renderer.cpp
        src/platform/linux/sdl_audio_engine.cpp
        src/platform/linux/sdl_input_manager.cpp
    )
endif()

target_include_directories(xcited_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(xcited_core PUBLIC
    nlohmann_json::nlohmann_json
    LibDataChannel::LibDataChannelStatic
    Opus::opus
    MbedTLS::MbedCrypto
    imgui_lib
)

if(WIN32)
    target_link_libraries(xcited_core PUBLIC
        d3d11
        dxgi
        d3dcompiler
        mfplat
        mf
        mfuuid
        mfreadwrite
        winhttp
        crypt32
        xinput
        ole32
        avrt
        windowscodecs
        shell32
        shlwapi
        dwmapi
        ws2_32
        iphlpapi
        winmm
    )

    # Main Win32 Desktop Executable
    add_executable(XcitedStream WIN32
        src/main.cpp
        resources/xcitedstream.rc
    )
    target_link_libraries(XcitedStream PRIVATE xcited_core)
elseif(ANDROID)
    target_link_libraries(xcited_core PUBLIC
        android
        log
        EGL
        GLESv3
        mediandk
        aaudio
        z
    )

    # Native Android JNI shared library loaded by com.skyking83.xcitedstream.NativeBridge
    add_library(xcitedstream SHARED
        src/platform/android/android_main.cpp
    )
    target_link_libraries(xcitedstream PRIVATE xcited_core)
else()
    target_link_libraries(xcited_core PUBLIC
        PkgConfig::SDL2
        PkgConfig::FFMPEG
        OpenGL::GL
        CURL::libcurl
        ZLIB::ZLIB
        pthread
    )
    if(NOT APPLE)
        target_link_libraries(xcited_core PUBLIC dl)
    endif()

    # Native Linux / SteamOS / macOS Executable
    add_executable(XcitedStream
        src/main_linux.cpp
    )
    target_link_libraries(XcitedStream PRIVATE xcited_core)
endif()

if(NOT ANDROID)
    # Unit & Hardware Smoke Test Executable
    add_executable(XcitedStreamTests
        tests/unit_tests.cpp
    )
    target_link_libraries(XcitedStreamTests PRIVATE xcited_core)

    enable_testing()
    add_test(NAME XcitedStreamUnitTests COMMAND XcitedStreamTests)
endif()
