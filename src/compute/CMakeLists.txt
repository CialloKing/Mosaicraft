# ============================================================
# 计算后端（CPU SIMD / CUDA / Vulkan / Metal）
# ============================================================
option(MOSAICRAFT_VULKAN "Build optional dynamically loaded Vulkan compute backend" OFF)
option(MOSAICRAFT_VULKAN_AUTO "Prefer Vulkan for automatic selection in Vulkan-only packages" OFF)
if(MOSAICRAFT_VULKAN_AUTO)
    if(NOT MOSAICRAFT_VULKAN OR MOSAICRAFT_CUDA OR MOSAICRAFT_METAL)
        message(FATAL_ERROR "Vulkan automatic selection requires a Vulkan-only GPU build")
    endif()
    target_compile_definitions(mosaicraft_core PRIVATE MOSAICRAFT_VULKAN_AUTO)
endif()

set(_core_dir "${CMAKE_SOURCE_DIR}/src/core")
set(_embed_shader "${CMAKE_SOURCE_DIR}/cmake/generate/EmbedBinary.cmake")

target_sources(mosaicraft_core PRIVATE ComputeBackend.cpp ComputeBackend.h ComputeFeatures.h)

add_subdirectory(portable)
add_subdirectory(cpu)
add_subdirectory(cuda)
if(MOSAICRAFT_VULKAN)
    add_subdirectory(vulkan)
endif()
if(MOSAICRAFT_METAL)
    add_subdirectory(metal)
endif()
