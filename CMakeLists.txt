cmake_minimum_required(VERSION 3.16)
project(WidelaneCodec VERSION 0.10.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()

if(MSVC)
    add_compile_options(/O2 /arch:AVX2)
elseif(WIN32)
    # x86-64-v3 = AVX2, alla PC-processorer för den här sortens arbete sedan cirka 2015.
    add_compile_options(-O3 -march=x86-64-v3)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _USE_MATH_DEFINES)
else()
    # Som standard optimeras bygget för den egna datorn. WLC_PORTABLE ger program som kan köras på andra Mac-datorer.
    option(WLC_PORTABLE "Build for other computers of the same kind" OFF)
    if(WLC_PORTABLE)
        add_compile_options(-O3)
    else()
        add_compile_options(-O3 -march=native)
    endif()
endif()

include(FetchContent)

# Hämta LZ4 (BSD-licens)
FetchContent_Declare(
    lz4
    GIT_REPOSITORY https://github.com/lz4/lz4.git
    GIT_TAG        v1.10.0
    SOURCE_SUBDIR  build/cmake
)
set(LZ4_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LZ4_BUILD_LEGACY_LZ4C OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(lz4)

# Hämta bc7enc_rdo (MIT-licens)
FetchContent_Declare(
    bc7enc
    GIT_REPOSITORY https://github.com/richgel999/bc7enc_rdo.git
    GIT_TAG        b9438627eef73a1157e84201b6fa6eb2ffd6d9f0 # låst version, så att bygget alltid blir likadant
)
FetchContent_GetProperties(bc7enc)
if(NOT bc7enc_POPULATED)
    FetchContent_Populate(bc7enc)
endif()

# Hämta Dear ImGui (MIT-licens) med explicit källkodsmapp
set(IMGUI_DIR "${CMAKE_BINARY_DIR}/_deps/imgui-src")
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.5
    SOURCE_DIR     "${IMGUI_DIR}"
)
FetchContent_GetProperties(imgui)
if(NOT imgui_POPULATED)
    FetchContent_Populate(imgui)
endif()

# Hämta nlohmann/json (MIT-licens), för fjärrstyrningen
FetchContent_Declare(json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d)
FetchContent_GetProperties(json)
if(NOT json_POPULATED)
    FetchContent_Populate(json)
endif()

# Kärnbiblioteket libwlc: WLC1 (wlc1.cpp) och läsning av äldre WLC1-filer (wlc_color, wlc_codec)
add_library(wlc STATIC
    src/wlc1.cpp
    src/notchlc.cpp
    src/notchlc_encode.cpp
    src/wlc_color.cpp
    src/wlc_codec.cpp
    ${bc7enc_SOURCE_DIR}/bc7decomp.cpp
)

target_include_directories(wlc PUBLIC
    include
    ${bc7enc_SOURCE_DIR}
)

find_package(Threads REQUIRED)
target_link_libraries(wlc PUBLIC lz4_static Threads::Threads)

# Test av WLC1: felgränser, alla format och skadad indata
add_executable(wlc1-test tests/wlc1_test.cpp)
target_link_libraries(wlc1-test PRIVATE wlc)

# Hitta FFmpeg-bibliotek och SDL2 via pkg-config
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavformat
    libavcodec
    libswscale
    libswresample
    libavutil
)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)

# Befintlig GPU-uppspelare
# Fönsterytan med 10 och 12 bitar per färg görs på olika sätt i varje system
if(APPLE)
    enable_language(OBJCXX)
    set(WLC_SCREEN src/deep_screen_mac.mm)
    set(WLC_SCREEN_LIBS "-framework OpenGL" "-framework Cocoa" "-framework IOSurface" "-framework QuartzCore")
elseif(WIN32)
    set(WLC_SCREEN src/deep_screen_win.cpp)
    set(WLC_SCREEN_LIBS opengl32 d3d11 dxgi)
else()
    set(WLC_SCREEN src/deep_screen_plain.cpp)
endif()
add_executable(wlc-player src/player.cpp ${WLC_SCREEN})
target_link_libraries(wlc-player PRIVATE wlc PkgConfig::FFMPEG PkgConfig::SDL2 ${WLC_SCREEN_LIBS})
set_target_properties(wlc-player PROPERTIES OBJCXX_STANDARD 17)

# WLC Player som riktig app på macOS (.app) och Windows (.exe)
set_target_properties(wlc-player PROPERTIES
    OUTPUT_NAME "WLC Player"
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_BUNDLE_NAME "WLC Player"
    MACOSX_BUNDLE_GUI_IDENTIFIER "se.widelane.wlcplayer"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    WIN32_EXECUTABLE TRUE
)

if(WIN32 AND TARGET SDL2::SDL2main)
    target_link_libraries(wlc-player PRIVATE SDL2::SDL2main)
endif()

if(APPLE)
    # Ikonerna ritas av tools/make-icons.js i widelane-utilities-web.
    set(WLC_PLAYER_LOGO "${CMAKE_SOURCE_DIR}/logo.png")
    set(WLC_PLAYER_ICNS "${CMAKE_SOURCE_DIR}/resources/mac/player.icns")
    set_source_files_properties("${WLC_PLAYER_ICNS}" "${WLC_PLAYER_LOGO}" PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
    target_sources(wlc-player PRIVATE "${WLC_PLAYER_ICNS}" "${WLC_PLAYER_LOGO}")
    set_target_properties(wlc-player PROPERTIES MACOSX_BUNDLE_ICON_FILE "player.icns")
elseif(WIN32 AND EXISTS "${CMAKE_SOURCE_DIR}/logo.png")
    add_custom_command(TARGET wlc-player POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/logo.png"
        "$<TARGET_FILE_DIR:wlc-player>/logo.png"
    )
endif()

# WLC Batch Transcoder (byggmål: wlc-gui)
add_executable(wlc-gui
    src/gui_transcoder.cpp
    src/watch_folder.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdl2.cpp
    ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
)
target_include_directories(wlc-gui PRIVATE
    "${IMGUI_DIR}"
    "${IMGUI_DIR}/backends"
)
target_link_libraries(wlc-gui PRIVATE wlc PkgConfig::FFMPEG PkgConfig::SDL2)
if(APPLE)
    target_link_libraries(wlc-gui PRIVATE "-framework OpenGL")
elseif(WIN32)
    target_link_libraries(wlc-gui PRIVATE opengl32)
endif()

# WLC Batch Transcoder som riktig app på macOS (.app) och Windows (.exe)
set_target_properties(wlc-gui PROPERTIES
    OUTPUT_NAME "WLC Batch Transcoder"
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_BUNDLE_NAME "WLC Batch Transcoder"
    MACOSX_BUNDLE_GUI_IDENTIFIER "se.widelane.wlcbatchtranscoder"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    WIN32_EXECUTABLE TRUE
)
if(WIN32 AND TARGET SDL2::SDL2main)
    target_link_libraries(wlc-gui PRIVATE SDL2::SDL2main)
endif()

set(WLC_BATCH_LOGO "${CMAKE_SOURCE_DIR}/Batchlogo.png")
if(APPLE)
    set(WLC_BATCH_ICNS "${CMAKE_SOURCE_DIR}/resources/mac/transcoder.icns")
    set_source_files_properties("${WLC_BATCH_ICNS}" "${WLC_BATCH_LOGO}" PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
    target_sources(wlc-gui PRIVATE "${WLC_BATCH_ICNS}" "${WLC_BATCH_LOGO}")
    set_target_properties(wlc-gui PROPERTIES MACOSX_BUNDLE_ICON_FILE "transcoder.icns")
elseif(WIN32)
    add_custom_command(TARGET wlc-gui POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${WLC_BATCH_LOGO}" "$<TARGET_FILE_DIR:wlc-gui>/Batchlogo.png")
endif()

# WLC2 Format Core med streaming och indexering
add_subdirectory(wlc2_core_work)
target_link_libraries(wlc-player PRIVATE wlc2-format)

# WLC2 Streaming - include paths

target_include_directories(wlc-player PRIVATE
    "${CMAKE_SOURCE_DIR}/wlc2_core_work/include"
)

target_link_libraries(wlc-player PRIVATE
    wlc2-format
)
target_link_libraries(wlc-gui PRIVATE wlc2-format)

# WLC2_MEDIA_UPDATE_V1: LZ4 support for WLC2FMT2 packets
target_compile_definitions(wlc2-format PUBLIC WLC2_ENABLE_LZ4)
target_link_libraries(wlc2-format PUBLIC lz4_static)

# Spelarens ljudmotor
target_sources(wlc-player PRIVATE src/player_audio.cpp)

# Gemensam konverteringsmotor (alla format in och ut) för GUI och kommandorad.
add_library(wlc-transcode-core STATIC
    src/wlc_transcode.cpp
    src/wlc_hap.cpp
    src/wlc_dxv.cpp
    ${bc7enc_SOURCE_DIR}/rgbcx.cpp
)
target_link_libraries(wlc-transcode-core PUBLIC wlc2-format wlc PkgConfig::FFMPEG)
target_link_libraries(wlc-gui PRIVATE wlc-transcode-core)

add_executable(wlc-transcode src/transcode_cli.cpp)
target_link_libraries(wlc-transcode PRIVATE wlc-transcode-core)

# Test av mappbevakningen: vilka filer som konverteras och vilka som lämnas ifred.
add_executable(watch-folder-test tests/watch_folder_test.cpp src/watch_folder.cpp)
target_link_libraries(watch-folder-test PRIVATE wlc-transcode-core)

# Test av spelarens ljudmotor: jämför mixen mot FFmpeg, utan ljudkort.
add_executable(player-audio-test tests/player_audio_test.cpp src/player_audio.cpp)
target_include_directories(player-audio-test PRIVATE include)
target_link_libraries(player-audio-test PRIVATE wlc2-format PkgConfig::FFMPEG PkgConfig::SDL2)

# Test: grafikkortet ska avkoda WLC1 till exakt samma pixlar som processorn.
add_executable(wlc1-gpu-test tests/wlc1_gpu_test.cpp src/player_audio.cpp ${WLC_SCREEN})
target_include_directories(wlc1-gpu-test PRIVATE include)
target_link_libraries(wlc1-gpu-test PRIVATE wlc wlc2-format PkgConfig::FFMPEG PkgConfig::SDL2 ${WLC_SCREEN_LIBS})
set_target_properties(wlc1-gpu-test PROPERTIES OBJCXX_STANDARD 17)

# Fjärrstyrning från Bitfocus Companion
foreach(app wlc-player wlc-gui wlc1-gpu-test) # testet bygger in player.cpp
    target_sources(${app} PRIVATE src/control.cpp src/crash_log.cpp)
    if(APPLE)
        target_link_libraries(${app} PRIVATE "-framework CoreFoundation")
    endif()
    target_include_directories(${app} SYSTEM PRIVATE ${json_SOURCE_DIR}/include)
    target_compile_definitions(${app} PRIVATE WLC_VERSION="${PROJECT_VERSION}")
    if(WIN32)
        target_link_libraries(${app} PRIVATE ws2_32 shell32 psapi)
    else()
        target_link_libraries(${app} PRIVATE ${CMAKE_DL_LIBS})
        set_target_properties(${app} PROPERTIES ENABLE_EXPORTS TRUE) # namn på funktionerna i loggen efter en krasch
    endif()
endforeach()

# Test av loggen: programmet kraschar på sex sätt och läser vad som står i loggen nästa gång.
add_executable(crash-log-test tests/crash_log_test.cpp src/crash_log.cpp)
target_include_directories(crash-log-test PRIVATE include)
target_link_libraries(crash-log-test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(APPLE)
    target_link_libraries(crash-log-test PRIVATE "-framework CoreFoundation")
endif()
if(WIN32)
    target_link_libraries(crash-log-test PRIVATE shell32 psapi)
endif()

# Test av NotchLC-läsningen. Behöver en riktig NotchLC-fil.
add_executable(notchlc-test tests/notchlc_test.cpp)
target_link_libraries(notchlc-test PRIVATE wlc wlc2-format PkgConfig::FFMPEG)

# Windows: ikoner, och UTF-8 i filnamn så att åäö fungerar.
if(WIN32)
    enable_language(RC)
    target_sources(wlc-player PRIVATE resources/windows/player.rc)
    target_sources(wlc-gui PRIVATE resources/windows/transcoder.rc)
    target_link_libraries(wlc-gui PRIVATE ole32 uuid shell32)
    foreach(tool wlc-transcode watch-folder-test player-audio-test notchlc-test)
        target_sources(${tool} PRIVATE resources/windows/console.rc)
    endforeach()
endif()
