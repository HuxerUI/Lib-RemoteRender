cmake_minimum_required(VERSION 3.24)
project(remoterender_tests LANGUAGES CXX)

set(HUXERUI_HOME "$ENV{HUXERUI_HOME}" CACHE PATH "HuxerUI SDK")
find_package(HuxerUI CONFIG REQUIRED COMPONENTS static HINTS "${HUXERUI_HOME}")
add_subdirectory(.. remoterender)

enable_testing()

add_executable(remoterender_canvas_test canvas_replay.cpp)
target_compile_features(remoterender_canvas_test PRIVATE cxx_std_20)
target_include_directories(remoterender_canvas_test PRIVATE ../src)
target_link_libraries(remoterender_canvas_test PRIVATE HuxerUI::RemoteRender HuxerUI::huxerui_static)
add_test(NAME remoterender_canvas_replay COMMAND remoterender_canvas_test)
set_tests_properties(remoterender_canvas_replay PROPERTIES TIMEOUT 10)
