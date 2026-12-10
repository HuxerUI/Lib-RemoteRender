cmake_minimum_required(VERSION 3.24)
project(remoterender_pluginkit_host LANGUAGES CXX)

set(HUXERUI_HOME "$ENV{HUXERUI_HOME}" CACHE PATH "Matching shared HuxerUI SDK")
set(PLUGIN_KIT_SOURCE "" CACHE PATH "Lib-PluginKit source directory")
set(remoterender_root "${CMAKE_CURRENT_LIST_DIR}/../../..")
set(example_include "${CMAKE_CURRENT_LIST_DIR}/../include")

find_package(HuxerUI CONFIG REQUIRED COMPONENTS shared HINTS "${HUXERUI_HOME}")
add_subdirectory("${remoterender_root}" remoterender)
add_subdirectory("${PLUGIN_KIT_SOURCE}" pluginkit)

add_executable(remoterender_plugin_host main.cpp)
target_compile_features(remoterender_plugin_host PRIVATE cxx_std_20)
target_include_directories(remoterender_plugin_host PRIVATE "${example_include}")
target_link_libraries(remoterender_plugin_host PRIVATE HuxerUI::PluginKit HuxerUI::RemoteRender)
include("${PLUGIN_KIT_SOURCE}/cmake/PluginKit.cmake")
hpk_add_sdk(remoterender_plugin_host HEADERS "${example_include}/huxerui/remote_render_extension.h"
            BASE_DIRECTORY "${example_include}/huxerui"
            OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/sdk")
hpk_use_worker(remoterender_plugin_host)
