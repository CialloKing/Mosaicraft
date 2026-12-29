find_path(MOSAICRAFT_VULKAN_INCLUDE vulkan/vulkan.h HINTS "$ENV{MOSAICRAFT_VULKAN_INCLUDE}" "$ENV{VULKAN_SDK}/Include")
if(NOT MOSAICRAFT_VULKAN_INCLUDE)
    message(FATAL_ERROR "Vulkan headers required; set MOSAICRAFT_VULKAN_INCLUDE (runtime loader is not linked)")
endif()
if(NOT MOSAICRAFT_GLSLANG AND DEFINED ENV{MOSAICRAFT_GLSLANG})
    set(MOSAICRAFT_GLSLANG "$ENV{MOSAICRAFT_GLSLANG}" CACHE FILEPATH "Offline GLSL compiler")
endif()
find_program(MOSAICRAFT_GLSLANG NAMES glslang glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin")
if(NOT MOSAICRAFT_GLSLANG)
    message(FATAL_ERROR "glslang is required to build offline SPIR-V")
endif()
foreach(shader IN ITEMS features scoring)
    add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/generated/${shader}.spv"
        COMMAND "${MOSAICRAFT_GLSLANG}" -V --target-env vulkan1.1
            "-I${CMAKE_SOURCE_DIR}/src" -o "${CMAKE_BINARY_DIR}/generated/${shader}.spv"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${shader}.comp"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${shader}.comp" "${_core_dir}/features/GridWeights.inc" VERBATIM)
endforeach()
set(_spirv_header "${CMAKE_BINARY_DIR}/generated/PortableSpirv.h")
add_custom_command(OUTPUT "${_spirv_header}"
    COMMAND "${CMAKE_COMMAND}" -DFORMAT=spirv
        "-DOUTPUT=${_spirv_header}"
        "-DFEATURES=${CMAKE_BINARY_DIR}/generated/features.spv"
        "-DSCORING=${CMAKE_BINARY_DIR}/generated/scoring.spv" -P "${_embed_shader}"
    DEPENDS "${_embed_shader}" "${CMAKE_BINARY_DIR}/generated/features.spv"
        "${CMAKE_BINARY_DIR}/generated/scoring.spv" VERBATIM)
add_custom_target(mosaicraft_vulkan_shaders DEPENDS "${_spirv_header}")
add_dependencies(mosaicraft_core mosaicraft_vulkan_shaders)
target_sources(mosaicraft_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/VulkanBackend.cpp" "${_spirv_header}")
target_include_directories(mosaicraft_core PRIVATE "${MOSAICRAFT_VULKAN_INCLUDE}")
target_compile_definitions(mosaicraft_core PRIVATE MOSAICRAFT_VULKAN)
target_link_libraries(mosaicraft_core PRIVATE ${CMAKE_DL_LIBS})
