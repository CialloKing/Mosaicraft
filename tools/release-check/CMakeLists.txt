cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(MosaicraftReleaseCheck LANGUAGES CXX)
endif()

find_package(Threads REQUIRED)
add_executable(mosaicraft_release_check main.cpp DocsCheck.cpp)
target_compile_features(mosaicraft_release_check PRIVATE cxx_std_17)
target_include_directories(mosaicraft_release_check PRIVATE
    ../../third_party/cpp-httplib
    ../../third_party/nlohmann-json
)
target_link_libraries(mosaicraft_release_check PRIVATE Threads::Threads)
if(WIN32)
    target_link_libraries(mosaicraft_release_check PRIVATE ws2_32)
endif()
if(MSVC)
    # The verifier runs independently of the packaged CRT and project dependencies.
    set_property(TARGET mosaicraft_release_check PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_compile_options(mosaicraft_release_check PRIVATE /utf-8)
endif()

option(MOSAICRAFT_BUILD_FIXTURE_CHECK "Build the optional annotated PNG verifier" OFF)
if(MOSAICRAFT_BUILD_FIXTURE_CHECK AND NOT TARGET PNG::PNG)
    find_package(PNG REQUIRED)
endif()
if(TARGET PNG::PNG)
    # Keep the standalone release checker independent of image codec libraries.
    add_executable(mosaicraft_fixture_check EXCLUDE_FROM_ALL FixtureCheck.cpp)
    target_compile_features(mosaicraft_fixture_check PRIVATE cxx_std_17)
    target_link_libraries(mosaicraft_fixture_check PRIVATE PNG::PNG)
endif()
