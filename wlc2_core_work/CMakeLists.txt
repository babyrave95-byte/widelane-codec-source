cmake_minimum_required(VERSION 3.16)
project(WLC2FormatCore LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_library(wlc2-format STATIC src/wlc2_format.cpp src/wlc2_stream.cpp src/wlc2_predict.cpp)
find_package(Threads REQUIRED)
target_link_libraries(wlc2-format PUBLIC Threads::Threads)
target_include_directories(wlc2-format PUBLIC include)
# LZ4 is configured by parent project; standalone core defaults to raw packets
option(WLC2_STANDALONE_LZ4 "Standalone LZ4 dependency discovery" OFF)
if(WLC2_STANDALONE_LZ4)
  find_path(LZ4_INCLUDE_DIR lz4.h REQUIRED)
  find_library(LZ4_LIBRARY NAMES lz4 REQUIRED)
  target_include_directories(wlc2-format PRIVATE ${LZ4_INCLUDE_DIR})
  target_link_libraries(wlc2-format PUBLIC ${LZ4_LIBRARY})
  target_compile_definitions(wlc2-format PUBLIC WLC2_ENABLE_LZ4)
endif()
add_executable(wlc2-format-tests tests/wlc2_format_tests.cpp)
target_link_libraries(wlc2-format-tests PRIVATE wlc2-format)
enable_testing()
add_test(NAME wlc2-format-tests COMMAND wlc2-format-tests)

add_executable(wlc2-stream-tests tests/wlc2_stream_tests.cpp)
target_link_libraries(wlc2-stream-tests PRIVATE wlc2-format)
add_test(NAME wlc2-stream-tests COMMAND wlc2-stream-tests)

# WLC2 container stream inspector
add_executable(wlc2-inspect tests/wlc2_inspect.cpp)
target_link_libraries(wlc2-inspect PRIVATE wlc2-format)

# Förlustfri prediktion: exakthet för alla pixelformat samt skadad indata
add_executable(wlc2-predict-tests tests/wlc2_predict_tests.cpp)
target_link_libraries(wlc2-predict-tests PRIVATE wlc2-format)
add_test(NAME wlc2-predict-tests COMMAND wlc2-predict-tests)
