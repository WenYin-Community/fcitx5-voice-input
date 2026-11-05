cmake_minimum_required(VERSION 3.20)
project(fcitx5-voice-input VERSION 0.6.5 LANGUAGES CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Include custom find modules
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")

# ─── Options ─────────────────────────────────────────────────────────────────
option(BUILD_TESTS "Build unit tests" OFF)
set(ONNXRUNTIME_ROOT "" CACHE PATH "Path to an ONNX Runtime installation")

# ─── Dependencies ─────────────────────────────────────────────────────────────
find_package(PkgConfig REQUIRED)

# Fcitx5 core — try "fcitx5" (Arch) then "Fcitx5Core" (Ubuntu/Debian)
pkg_check_modules(FCITX5 QUIET fcitx5)
if(NOT FCITX5_FOUND)
    pkg_check_modules(FCITX5 REQUIRED Fcitx5Core)
endif()

# Determine fcitx5 addon directory (handles multiarch like Ubuntu's lib/x86_64-linux-gnu)
# Use FCITX5_LIBRARY_DIRS from pkg-config, then make relative to install prefix
# so packaging (CPack, PKGBUILD) works correctly.
if(FCITX5_LIBRARY_DIRS)
    list(GET FCITX5_LIBRARY_DIRS 0 _fcitx5_libdir)
    file(RELATIVE_PATH _rel_fcitx5_libdir "${CMAKE_INSTALL_PREFIX}" "${_fcitx5_libdir}")
    set(FCITX5_ADDON_DIR "${_rel_fcitx5_libdir}/fcitx5")
    message(STATUS "Fcitx5 addon dir: ${FCITX5_ADDON_DIR}")
else()
    set(FCITX5_ADDON_DIR "lib/fcitx5")
endif()

# PulseAudio 采集是必需基线，也兼容现代 PipeWire 桌面的 pipewire-pulse 服务。
pkg_check_modules(PULSE REQUIRED libpulse-simple libpulse)

# PipeWire 直连采集是可选运行时回退。
pkg_check_modules(PIPEWIRE QUIET pipewire-0.3)
if(NOT PIPEWIRE_FOUND)
    pkg_check_modules(PIPEWIRE QUIET libpipewire-0.3)
endif()

if(NOT PIPEWIRE_FOUND)
    message(WARNING "PipeWire not found — building without PipeWire capture backend")
endif()

# JSON parsing：vendored jsoncpp（静态编入 addon）
# 发行版的 libjsoncpp 主版本不同（openSUSE .so.27 / Fedora .so.26），动态依赖
# 会让通用 RPM 绑定单一发行版；静态链接消除该差异。
add_library(jsoncpp_vendored STATIC
    third_party/jsoncpp/src/json_reader.cpp
    third_party/jsoncpp/src/json_value.cpp
    third_party/jsoncpp/src/json_writer.cpp
)
target_include_directories(jsoncpp_vendored PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/jsoncpp/include
)
set_target_properties(jsoncpp_vendored PROPERTIES POSITION_INDEPENDENT_CODE ON)

# HTTP/WebSocket client (for cloud ASR backends)
find_package(CURL REQUIRED)
if(CURL_VERSION_STRING VERSION_LESS "7.86.0")
    message(FATAL_ERROR "Volcengine WebSocket ASR requires libcurl >= 7.86.0; found ${CURL_VERSION_STRING}")
endif()

# Gzip compression (for Volcengine WebSocket ASR)
find_package(ZLIB REQUIRED)

# Silero VAD via ONNX Runtime (the only VAD backend).
# onnxruntime 在运行期 dlopen，不链接；编译只需要头文件。优先使用
# ONNXRUNTIME_ROOT 指定的一版头文件（CI 固定 1.20，兼容任意 >=1.20 的系统库），
# 否则回退到发行版系统头文件。
set(ENABLE_SILERO_VAD ON)
if(ONNXRUNTIME_ROOT)
    find_path(ONNXRUNTIME_INCLUDE_DIR
        NAMES onnxruntime_cxx_api.h
        PATHS
            "${ONNXRUNTIME_ROOT}/include"
            "${ONNXRUNTIME_ROOT}/include/onnxruntime"
        NO_DEFAULT_PATH
    )
    if(ONNXRUNTIME_INCLUDE_DIR)
        set(ONNXRUNTIME_FOUND TRUE)
        set(ONNXRUNTIME_INCLUDE_DIRS "${ONNXRUNTIME_INCLUDE_DIR}")
    endif()
endif()

if(NOT ONNXRUNTIME_FOUND)
    pkg_check_modules(ONNXRUNTIME QUIET onnxruntime)
    if(NOT ONNXRUNTIME_FOUND)
        pkg_check_modules(ONNXRUNTIME QUIET libonnxruntime)
    endif()
endif()

if(NOT ONNXRUNTIME_FOUND)
    find_path(ONNXRUNTIME_INCLUDE_DIR
        NAMES onnxruntime_cxx_api.h
        HINTS
            "${ONNXRUNTIME_ROOT}/include"
            "${ONNXRUNTIME_ROOT}/include/onnxruntime"
            /usr/include/onnxruntime
            /usr/local/include/onnxruntime
    )
    if(ONNXRUNTIME_INCLUDE_DIR)
        set(ONNXRUNTIME_FOUND TRUE)
        set(ONNXRUNTIME_INCLUDE_DIRS "${ONNXRUNTIME_INCLUDE_DIR}")
    endif()
endif()

if(NOT ONNXRUNTIME_FOUND)
    message(FATAL_ERROR "Silero VAD requires ONNX Runtime headers; install onnxruntime (Arch: onnxruntime, Debian: libonnxruntime-dev)")
endif()

set(SILERO_VAD_MODEL_SOURCE "${CMAKE_SOURCE_DIR}/third_party/silero-vad/src/silero_vad/data/silero_vad.onnx")
if(NOT EXISTS "${SILERO_VAD_MODEL_SOURCE}")
    message(FATAL_ERROR "Silero VAD model not found at ${SILERO_VAD_MODEL_SOURCE}. Run: git submodule update --init --recursive")
endif()
set(VOICE_INPUT_MODEL_DIR "${CMAKE_INSTALL_FULL_DATADIR}/fcitx5/voice-input/models")
message(STATUS "Silero VAD enabled with model: ${SILERO_VAD_MODEL_SOURCE}")

# ─── Sources ──────────────────────────────────────────────────────────────────
set(ADDON_SOURCES
    src/addon/engine.cpp
    src/addon/engine_results.cpp
    src/addon/vad/vad.cpp
    src/addon/vad/silero_vad.cpp
    src/addon/pipeline/pipeline.cpp
    src/addon/pipeline/result_coordinator.cpp
    src/addon/asr/openai_asr.cpp
    src/addon/asr/realtime_asr.cpp
    src/addon/asr/mistral_asr.cpp
    src/addon/asr/volcengine_asr.cpp
    src/addon/asr/asr_engine.cpp
    src/addon/asr/session_reaper.cpp
    src/addon/asr/utils/base64.cpp
    src/addon/asr/utils/chat_asr_request.cpp
    src/addon/llm/llm_client.cpp
)

# PipeWire 仅在可用时编入；PulseAudio 是必需基线。
if(PIPEWIRE_FOUND)
    list(APPEND ADDON_SOURCES src/addon/capture/pipewire_capture.cpp)
endif()
list(APPEND ADDON_SOURCES src/addon/capture/pulse_audio_capture.cpp)

set(ADDON_HEADERS
    src/addon/engine.h
    src/addon/types.h
    src/addon/config/voiceinput-config.h
    src/addon/capture/audio_capture.h
    src/addon/vad/vad.h
    src/addon/vad/silero_vad.h
    src/addon/asr/asr_engine.h
    src/addon/asr/asr_session.h
    src/addon/asr/session_reaper.h
    src/addon/pipeline/ordered_result_buffer.h
    src/addon/pipeline/result_coordinator.h
    src/addon/asr/openai_asr.h
    src/addon/asr/realtime_asr.h
    src/addon/asr/mistral_asr.h
    src/addon/asr/volcengine_asr.h
    src/addon/llm/llm_client.h
    src/addon/pipeline/pipeline.h
    src/addon/utils/audio_buffer.h
    src/addon/utils/thread_safe_queue.h
    src/addon/asr/utils/base64.h
    src/addon/asr/utils/chat_asr_request.h
)

# 头文件仅用于 IDE 索引；PipeWire 按可用性追加。
if(PIPEWIRE_FOUND)
    list(APPEND ADDON_HEADERS src/addon/capture/pipewire_capture.h)
endif()
list(APPEND ADDON_HEADERS src/addon/capture/pulse_audio_capture.h)

# ─── Library ──────────────────────────────────────────────────────────────────
add_library(voice-input-addon MODULE ${ADDON_SOURCES} ${ADDON_HEADERS})

# fcitx5 resolves addon .so as <Library>.so (no lib prefix)
set_target_properties(voice-input-addon PROPERTIES PREFIX "")

target_include_directories(voice-input-addon PRIVATE
    ${FCITX5_INCLUDE_DIRS}
    ${CURL_INCLUDE_DIRS}
    ${ONNXRUNTIME_INCLUDE_DIRS}
    src/addon
)
# 录音库仅在编译期需要头文件（结构体/枚举/宏定义）；
# 运行期通过 dlopen 按需加载（见 pulse/pipewire capture 的 LoadLib），
# 因此不链接这两个库——避免 DT_NEEDED 硬依赖，库升级/soname 变更时 addon 仍可加载。
if(PIPEWIRE_FOUND)
    target_include_directories(voice-input-addon PRIVATE ${PIPEWIRE_INCLUDE_DIRS})
endif()
target_include_directories(voice-input-addon PRIVATE ${PULSE_INCLUDE_DIRS})

target_link_libraries(voice-input-addon PRIVATE
    ${FCITX5_LIBRARIES}
    jsoncpp_vendored
    ${CMAKE_DL_LIBS}
    CURL::libcurl
    ZLIB::ZLIB
)

target_compile_definitions(voice-input-addon PRIVATE
    VOICE_INPUT_VERSION="${PROJECT_VERSION}"
    FCITX_GETTEXT_DOMAIN="fcitx5-voice-input"
    VOICE_INPUT_LOCALE_DIR="${CMAKE_INSTALL_FULL_LOCALEDIR}"
)
if(PIPEWIRE_FOUND)
    target_compile_definitions(voice-input-addon PRIVATE HAVE_PIPEWIRE)
endif()
target_compile_definitions(voice-input-addon PRIVATE HAVE_PULSEAUDIO)

# ─── Translations ────────────────────────────────────────────────────────────
find_program(GETTEXT_MSGFMT msgfmt REQUIRED)
file(GLOB PO_FILES "${CMAKE_SOURCE_DIR}/po/*.po")
foreach(PO_FILE ${PO_FILES})
    get_filename_component(PO_LANG ${PO_FILE} NAME_WE)
    set(MO_FILE "${CMAKE_BINARY_DIR}/locale/${PO_LANG}/LC_MESSAGES/fcitx5-voice-input.mo")
    add_custom_command(
        OUTPUT ${MO_FILE}
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/locale/${PO_LANG}/LC_MESSAGES"
        COMMAND ${GETTEXT_MSGFMT} -o ${MO_FILE} ${PO_FILE}
        DEPENDS ${PO_FILE}
        COMMENT "Compiling ${PO_LANG} translation"
    )
    list(APPEND MO_FILES ${MO_FILE})
    install(FILES ${MO_FILE}
        DESTINATION ${CMAKE_INSTALL_LOCALEDIR}/${PO_LANG}/LC_MESSAGES
        RENAME "fcitx5-voice-input.mo"
    )
endforeach()
add_custom_target(translations ALL DEPENDS ${MO_FILES})
add_dependencies(voice-input-addon translations)

target_compile_definitions(voice-input-addon PRIVATE
    ENABLE_SILERO_VAD
    VOICE_INPUT_MODEL_DIR="${VOICE_INPUT_MODEL_DIR}"
)
if(ONNXRUNTIME_CFLAGS_OTHER)
    target_compile_options(voice-input-addon PRIVATE ${ONNXRUNTIME_CFLAGS_OTHER})
endif()
# onnxruntime 运行期 dlopen，无需链接或 link directories

# ─── Addon Config ──────────────────────────────────────────────────────────────
# Generate addon .conf from .conf.in template (substitutes @PROJECT_VERSION@)
configure_file(
    src/addon/voiceinput.conf.in
    ${CMAKE_BINARY_DIR}/share/fcitx5/addon/voiceinput.conf
    @ONLY
)

# ─── Install ──────────────────────────────────────────────────────────────────
install(TARGETS voice-input-addon
    LIBRARY DESTINATION ${FCITX5_ADDON_DIR}
)

install(FILES ${CMAKE_BINARY_DIR}/share/fcitx5/addon/voiceinput.conf
    DESTINATION share/fcitx5/addon
)

install(FILES ${SILERO_VAD_MODEL_SOURCE}
    DESTINATION share/fcitx5/voice-input/models
    RENAME silero_vad.onnx
)

install(FILES data/icons/fcitx_voiceinput.svg
    DESTINATION share/icons/hicolor/scalable/apps
)

# Multi-size PNG icons for classicui compatibility (GTK icon theme lookup)
foreach(SIZE 16 22 24 32 48)
    install(FILES data/icons/hicolor/${SIZE}x${SIZE}/apps/fcitx_voiceinput.png
        DESTINATION share/icons/hicolor/${SIZE}x${SIZE}/apps
    )
endforeach()

install(FILES data/inputmethod/voiceinput.conf
    DESTINATION share/fcitx5/inputmethod
)

# ─── Tests ────────────────────────────────────────────────────────────────────
if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ─── Packaging ──────────────────────────────────────────────────────────────
set(CPACK_PACKAGE_NAME "fcitx5-voice-input")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Fcitx5 voice input addon with ASR via OpenAI-compatible API")
set(CPACK_PACKAGE_VENDOR "WenYin Community")
set(CPACK_PACKAGE_CONTACT "Wenyin Root <ruojiner@hotmail.com>")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/WenYin-Community/fcitx5-voice-input")
# 详细描述（DEB/RPM 正文，首行已由 SUMMARY 提供）
set(CPACK_PACKAGE_DESCRIPTION
"Captures audio via PulseAudio (or PipeWire fallback), detects speech
segments with Silero ONNX VAD, and transcribes via OpenAI-compatible or
Volcengine Doubao streaming ASR. Supports VAD auto-segmentation and
push-to-talk, with optional LLM post-processing.")

# DEB package
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "Wenyin Root <ruojiner@hotmail.com>")
set(CPACK_DEBIAN_PACKAGE_SECTION "libs")
# 正文描述需显式设置：CPack 默认描述文件会盖掉 CPACK_PACKAGE_DESCRIPTION
set(CPACK_DEBIAN_PACKAGE_DESCRIPTION "${CPACK_PACKAGE_DESCRIPTION}")
# 通用 DEB（Debian 12 基线构建，可在 Debian/Ubuntu 系安装）：
# - libcurl4 为 Debian 12/13 包名，Ubuntu 24.04 起改为 libcurl4t64，用备选声明；
# - 关闭 SHLIBDEPS：onnxruntime 不在 Debian/Ubuntu 官方仓库，自动依赖会锁定
#   具体 soname 版本；用户需自行安装 onnxruntime 运行时（见 README）。
set(CPACK_DEBIAN_PACKAGE_DEPENDS "fcitx5, libcurl4 | libcurl4t64, zlib1g, libpulse0 | libpulse0t64" CACHE STRING "DEB runtime dependencies (generic)")
# PulseAudio 客户端库是基础录音能力的必需依赖；PipeWire 直连仅作可选回退。
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "libpipewire-0.3-0" CACHE STRING "DEB optional PipeWire capture fallback")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS OFF CACHE BOOL "Compute DEB dependencies with dpkg-shlibdeps")
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "${CPACK_PACKAGE_HOMEPAGE_URL}")

# 通用 RPM（openSUSE Tumbleweed 基线构建）：依赖按包名声明，不锁版本。
# dlopen 加载的录音库不会形成 ELF 依赖，需要显式声明运行时包名。
set(CPACK_RPM_FILE_NAME RPM-DEFAULT) # fcitx5-voice-input-0.6.5-1.x86_64.rpm
set(CPACK_RPM_PACKAGE_LICENSE "LGPL-3.0-or-later")
set(CPACK_RPM_PACKAGE_GROUP "Unspecified")
set(CPACK_RPM_PACKAGE_RELEASE "1")
set(CPACK_RPM_PACKAGE_REQUIRES "onnxruntime >= 1.20" CACHE STRING "RPM runtime dependencies (generic, may be extended by CI)")
# onnxruntime 用 version script 导出 VERS_x.y.z 符号版本节点，rpmbuild 会据此
# 生成 libonnxruntime.so.1(VERS_x.y.z) 的精确依赖；发行版升级后节点名变化，
# 旧包便无法安装。过滤这条自动依赖，改由包名 onnxruntime 声明（不锁版本）。
set(CPACK_RPM_SPEC_MORE_DEFINE "%global __requires_exclude ^libonnxruntime\\\\.so\\\\.1")

include(CPack)
