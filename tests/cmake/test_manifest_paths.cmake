cmake_minimum_required(VERSION 3.21)
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/release/ReleaseChecks.cmake")

get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
if(NOT MOSAICRAFT_REPO STREQUAL root)
    message(FATAL_ERROR "Release scripts resolved the wrong checkout: ${MOSAICRAFT_REPO}")
endif()

mosaicraft_manifest_dir(current "${root}")
if(NOT current STREQUAL "${root}/cmake/manifests")
    message(FATAL_ERROR "Expected the current manifest directory, got ${current}")
endif()
foreach(lock IN ITEMS vcpkg-tool smart-crop-models smart-crop-vulkan vulkan-tools qt-ifw)
    release_file("${current}/${lock}.json")
endforeach()
release_file("${root}/cmake/release/release-packages.json")

# Older source tags store their locks directly under cmake/.
set(legacy "${CMAKE_CURRENT_BINARY_DIR}/legacy-source")
mosaicraft_manifest_dir(previous "${legacy}")
if(NOT previous STREQUAL "${legacy}/cmake")
    message(FATAL_ERROR "Expected locks from the legacy checkout, got ${previous}")
endif()
