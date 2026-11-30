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

option(MOSAICRAFT_BUILD_ZIP_INFO "Build the optional ZIP inventory tool" OFF)
if(TARGET mosaicraft_archive OR MOSAICRAFT_BUILD_ZIP_INFO)
    add_executable(mosaicraft_zip_info EXCLUDE_FROM_ALL ZipInfo.cpp)
    target_compile_features(mosaicraft_zip_info PRIVATE cxx_std_17)
    target_compile_definitions(mosaicraft_zip_info PRIVATE MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
    target_include_directories(mosaicraft_zip_info PRIVATE ../../third_party/nlohmann-json)
    if(TARGET mosaicraft_archive)
        target_link_libraries(mosaicraft_zip_info PRIVATE mosaicraft_archive)
    else()
        enable_language(C)
        set(miniz "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/miniz")
        target_include_directories(mosaicraft_zip_info PRIVATE "${miniz}")
        target_sources(mosaicraft_zip_info PRIVATE
            "${miniz}/miniz.c" "${miniz}/miniz_zip.c" "${miniz}/miniz_tdef.c" "${miniz}/miniz_tinfl.c")
    endif()
endif()
