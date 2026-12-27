cmake_minimum_required(VERSION 3.16)
project(WidelaneCodec VERSION 0.6.0 LANGUAGES C CXX)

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
add_executable(wlc-player src/player.cpp)
target_link_libraries(wlc-player PRIVATE wlc PkgConfig::FFMPEG PkgConfig::SDL2)
if(APPLE)
    target_link_libraries(wlc-player PRIVATE "-framework OpenGL")
elseif(WIN32)
    target_link_libraries(wlc-player PRIVATE opengl32)
endif()

# WLC Player som riktig app på macOS (.app) och Windows (.exe)
set_target_properties(wlc-player PROPERTIES
    OUTPUT_NAME "WLC Player"
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_BUNDLE_NAME "WLC Player"
    MACOSX_BUNDLE_GUI_IDENTIFIER "se.widelane.wlcplayer"
    MACOSX_BUNDLE_BUNDLE_VERSION "1.0"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "1.0"
    WIN32_EXECUTABLE TRUE
)

if(WIN32 AND TARGET SDL2::SDL2main)
    target_link_libraries(wlc-player PRIVATE SDL2::SDL2main)
endif()

if(APPLE)
    set(WLC_PLAYER_LOGO "${CMAKE_SOURCE_DIR}/logo.png")
    if(EXISTS "${WLC_PLAYER_LOGO}")
        set(WLC_ICONSET_DIR "${CMAKE_BINARY_DIR}/AppIcon.iconset")
        set(WLC_ICNS_FILE "${CMAKE_BINARY_DIR}/AppIcon.icns")

        add_custom_command(
            OUTPUT "${WLC_ICNS_FILE}"
            COMMAND ${CMAKE_COMMAND} -E rm -rf "${WLC_ICONSET_DIR}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${WLC_ICONSET_DIR}"
            COMMAND sips -z 16 16     "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_16x16.png" >/dev/null
            COMMAND sips -z 32 32     "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_16x16@2x.png" >/dev/null
            COMMAND sips -z 32 32     "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_32x32.png" >/dev/null
            COMMAND sips -z 64 64     "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_32x32@2x.png" >/dev/null
            COMMAND sips -z 128 128   "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_128x128.png" >/dev/null
            COMMAND sips -z 256 256   "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_128x128@2x.png" >/dev/null
            COMMAND sips -z 256 256   "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_256x256.png" >/dev/null
            COMMAND sips -z 512 512   "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_256x512@2x.png" >/dev/null
            COMMAND sips -z 512 512   "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_512x512.png" >/dev/null
            COMMAND sips -z 1024 1024 "${WLC_PLAYER_LOGO}" --out "${WLC_ICONSET_DIR}/icon_512x512@2x.png" >/dev/null
            COMMAND iconutil -c icns "${WLC_ICONSET_DIR}" -o "${WLC_ICNS_FILE}"
            DEPENDS "${WLC_PLAYER_LOGO}"
            COMMENT "Generating AppIcon.icns from logo.png"
        )

        set_source_files_properties("${WLC_ICNS_FILE}" PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
        set_source_files_properties("${WLC_PLAYER_LOGO}" PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
        target_sources(wlc-player PRIVATE "${WLC_ICNS_FILE}" "${WLC_PLAYER_LOGO}")
        set_target_properties(wlc-player PROPERTIES MACOSX_BUNDLE_ICON_FILE "AppIcon.icns")
    endif()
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
    MACOSX_BUNDLE_BUNDLE_VERSION "1.0"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "1.0"
    WIN32_EXECUTABLE TRUE
)
if(WIN32 AND TARGET SDL2::SDL2main)
    target_link_libraries(wlc-gui PRIVATE SDL2::SDL2main)
endif()

set(WLC_BATCH_LOGO "${CMAKE_SOURCE_DIR}/Batchlogo.png")
if(APPLE)
    # Loggan är 4:3. Den fylls ut till en kvadrat först, så att ikonen inte blir ihoptryckt.
    set(BATCH_ICONSET "${CMAKE_BINARY_DIR}/BatchIcon.iconset")
    set(BATCH_ICNS "${CMAKE_BINARY_DIR}/BatchIcon.icns")
    set(BATCH_SQUARE "${CMAKE_BINARY_DIR}/BatchIcon_square.png")
    set(BATCH_ICON_COMMANDS)
    foreach(size 16 32 128 256 512)
        math(EXPR double "${size} * 2")
        list(APPEND BATCH_ICON_COMMANDS
            COMMAND sips -z ${size} ${size} "${BATCH_SQUARE}" --out "${BATCH_ICONSET}/icon_${size}x${size}.png" >/dev/null
            COMMAND sips -z ${double} ${double} "${BATCH_SQUARE}" --out "${BATCH_ICONSET}/icon_${size}x${size}@2x.png" >/dev/null)
    endforeach()
    add_custom_command(
        OUTPUT "${BATCH_ICNS}"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${BATCH_ICONSET}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${BATCH_ICONSET}"
        COMMAND sips --padToHeightWidth 1200 1200 "${WLC_BATCH_LOGO}" --out "${BATCH_SQUARE}" >/dev/null
        ${BATCH_ICON_COMMANDS}
        COMMAND iconutil -c icns "${BATCH_ICONSET}" -o "${BATCH_ICNS}"
        DEPENDS "${WLC_BATCH_LOGO}"
        COMMENT "Generating BatchIcon.icns from Batchlogo.png"
    )
    set_source_files_properties("${BATCH_ICNS}" "${WLC_BATCH_LOGO}" PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
    target_sources(wlc-gui PRIVATE "${BATCH_ICNS}" "${WLC_BATCH_LOGO}")
    set_target_properties(wlc-gui PROPERTIES MACOSX_BUNDLE_ICON_FILE "BatchIcon.icns")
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
    ${bc7enc_SOURCE_DIR}/rgbcx.cpp
)
target_link_libraries(wlc-transcode-core PUBLIC wlc2-format wlc PkgConfig::FFMPEG)
target_link_libraries(wlc-gui PRIVATE wlc-transcode-core)

add_executable(wlc-transcode src/transcode_cli.cpp)
target_link_libraries(wlc-transcode PRIVATE wlc-transcode-core)

# Test av spelarens ljudmotor: jämför mixen mot FFmpeg, utan ljudkort.
add_executable(player-audio-test tests/player_audio_test.cpp src/player_audio.cpp)
target_include_directories(player-audio-test PRIVATE include)
target_link_libraries(player-audio-test PRIVATE wlc2-format PkgConfig::FFMPEG PkgConfig::SDL2)

# Test: grafikkortet ska avkoda WLC1 till exakt samma pixlar som processorn.
add_executable(wlc1-gpu-test tests/wlc1_gpu_test.cpp src/player_audio.cpp)
target_include_directories(wlc1-gpu-test PRIVATE include)
target_link_libraries(wlc1-gpu-test PRIVATE wlc wlc2-format PkgConfig::FFMPEG PkgConfig::SDL2)
if(APPLE)
    target_link_libraries(wlc1-gpu-test PRIVATE "-framework OpenGL")
elseif(WIN32)
    target_link_libraries(wlc1-gpu-test PRIVATE opengl32)
endif()

# Fjärrstyrning från Bitfocus Companion
foreach(app wlc-player wlc-gui wlc1-gpu-test) # testet bygger in player.cpp
    target_sources(${app} PRIVATE src/control.cpp)
    target_include_directories(${app} SYSTEM PRIVATE ${json_SOURCE_DIR}/include)
    target_compile_definitions(${app} PRIVATE WLC_VERSION="${PROJECT_VERSION}")
    if(WIN32)
        target_link_libraries(${app} PRIVATE ws2_32)
    endif()
endforeach()

# Test av NotchLC-läsningen. Behöver en riktig NotchLC-fil.
add_executable(notchlc-test tests/notchlc_test.cpp)
target_link_libraries(notchlc-test PRIVATE wlc wlc2-format PkgConfig::FFMPEG)

# Windows: ikoner, och UTF-8 i filnamn så att åäö fungerar.
if(WIN32)
    enable_language(RC)
    target_sources(wlc-player PRIVATE resources/windows/player.rc)
    target_sources(wlc-gui PRIVATE resources/windows/transcoder.rc)
    target_link_libraries(wlc-gui PRIVATE ole32 uuid shell32)
    foreach(tool wlc-transcode player-audio-test notchlc-test)
        target_sources(${tool} PRIVATE resources/windows/console.rc)
    endforeach()
endif()
