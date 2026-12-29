cmake_minimum_required(VERSION 3.25)
project(mosaicraft_smart_crop_vulkan_probe LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The Vulkan model probe requires Windows x64")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/dependencies/DependencyVersions.cmake")
file(READ "${CMAKE_CURRENT_LIST_DIR}/../../../cmake/manifests/smart-crop-vulkan.json" assets)
find_package(ncnn CONFIG REQUIRED)
mosaicraft_require_ncnn("${assets}")

add_executable(smart_crop_vulkan_probe main.cpp)
target_compile_features(smart_crop_vulkan_probe PRIVATE cxx_std_17)
target_link_libraries(smart_crop_vulkan_probe PRIVATE ncnn)
