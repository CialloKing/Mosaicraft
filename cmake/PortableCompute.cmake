option(MOSAICRAFT_VULKAN "Build optional dynamically loaded Vulkan compute backend" OFF)
option(MOSAICRAFT_METAL "Build candidate Metal backend on macOS" OFF)
option(MOSAICRAFT_VULKAN_AUTO "Prefer Vulkan for automatic selection in Vulkan-only packages" OFF)
if(MOSAICRAFT_VULKAN_AUTO)
    if(NOT MOSAICRAFT_VULKAN OR MOSAICRAFT_CUDA OR MOSAICRAFT_METAL)
        message(FATAL_ERROR "Vulkan automatic selection requires a Vulkan-only GPU build")
    endif()
    target_compile_definitions(mosaicraft_core PRIVATE MOSAICRAFT_VULKAN_AUTO)
endif()
target_sources(mosaicraft_core PRIVATE src/compute/ComputeBackend.cpp src/compute/PortableCompute.cpp)
# ISA 选项只用于各自的归约文件，分派本身必须能在基线 CPU 上运行。
set(_score_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    set(_score_arch "${CMAKE_OSX_ARCHITECTURES}")
elseif(CMAKE_VS_PLATFORM_NAME)
    set(_score_arch "${CMAKE_VS_PLATFORM_NAME}")
endif()
string(TOLOWER "${_score_arch}" _score_arch)
if(_score_arch MATCHES "(x86_64|amd64|x64)")
    target_sources(mosaicraft_core PRIVATE src/compute/FastDistance.cpp src/compute/FastDistance512.cpp)
    set_property(SOURCE src/compute/PortableCompute.cpp src/compute/FastDistance.cpp APPEND PROPERTY COMPILE_DEFINITIONS MOSAICRAFT_AVX2_DISTANCE)
    if(MSVC)
        set_property(SOURCE src/compute/FastDistance.cpp APPEND PROPERTY COMPILE_OPTIONS /arch:AVX2 /fp:precise)
        set_property(SOURCE src/compute/FastDistance512.cpp APPEND PROPERTY COMPILE_OPTIONS /arch:AVX512 /fp:precise)
    else()
        set_property(SOURCE src/compute/FastDistance.cpp APPEND PROPERTY COMPILE_OPTIONS -mavx2 -ffp-contract=off)
        set_property(SOURCE src/compute/FastDistance512.cpp APPEND PROPERTY COMPILE_OPTIONS -mavx512f -mavx512bw -mavx512dq -ffp-contract=off)
        if(MOSAICRAFT_LTO AND mosaicraft_ipo_supported)
            # 保持基线分派和各指令集专用对象的编译边界。
            set_property(SOURCE src/compute/FastDistance.cpp src/compute/FastDistance512.cpp APPEND PROPERTY
                COMPILE_OPTIONS "$<$<CONFIG:Release>:-fno-lto>")
        endif()
    endif()
elseif(_score_arch MATCHES "(aarch64|arm64)" AND NOT MSVC)
    target_sources(mosaicraft_core PRIVATE src/compute/FastDistance.cpp)
    set_property(SOURCE src/compute/PortableCompute.cpp APPEND PROPERTY COMPILE_DEFINITIONS MOSAICRAFT_NEON_DISTANCE)
    set_property(SOURCE src/compute/PortableCompute.cpp src/compute/FastDistance.cpp APPEND PROPERTY COMPILE_OPTIONS -ffp-contract=off)
endif()
set(_embed_shader "${CMAKE_CURRENT_LIST_DIR}/EmbedBinary.cmake")
if(MOSAICRAFT_VULKAN)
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
        add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/${shader}.spv"
            COMMAND "${MOSAICRAFT_GLSLANG}" -V --target-env vulkan1.1
                "-I${CMAKE_CURRENT_SOURCE_DIR}/src/core" -o "${CMAKE_CURRENT_BINARY_DIR}/generated/${shader}.spv"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/compute/shaders/${shader}.comp"
            DEPENDS "src/compute/shaders/${shader}.comp" src/core/GridWeights.inc VERBATIM)
    endforeach()
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/PortableSpirv.h"
        COMMAND "${CMAKE_COMMAND}" -DFORMAT=spirv
            "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/PortableSpirv.h"
            "-DFEATURES=${CMAKE_CURRENT_BINARY_DIR}/generated/features.spv"
            "-DSCORING=${CMAKE_CURRENT_BINARY_DIR}/generated/scoring.spv" -P "${_embed_shader}"
        DEPENDS "${_embed_shader}" "${CMAKE_CURRENT_BINARY_DIR}/generated/features.spv"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/scoring.spv" VERBATIM)
    target_sources(mosaicraft_core PRIVATE src/compute/VulkanBackend.cpp "${CMAKE_CURRENT_BINARY_DIR}/generated/PortableSpirv.h")
    target_include_directories(mosaicraft_core PRIVATE "${MOSAICRAFT_VULKAN_INCLUDE}")
    target_compile_definitions(mosaicraft_core PRIVATE MOSAICRAFT_VULKAN)
    target_link_libraries(mosaicraft_core PRIVATE ${CMAKE_DL_LIBS})
endif()
if(MOSAICRAFT_METAL)
    if(NOT APPLE)
        message(FATAL_ERROR "Metal requires macOS")
    endif()
    enable_language(OBJCXX)
    set_target_properties(mosaicraft_core PROPERTIES OBJCXX_STANDARD 17 OBJCXX_STANDARD_REQUIRED ON)
    find_program(MOSAICRAFT_XCRUN xcrun REQUIRED)
    set(air "${CMAKE_CURRENT_BINARY_DIR}/generated/portable.air")
    set(metallib "${CMAKE_CURRENT_BINARY_DIR}/generated/portable.metallib")
    set(metal_header "${CMAKE_CURRENT_BINARY_DIR}/generated/PortableMetal.h")
    add_custom_command(OUTPUT "${air}"
        COMMAND "${MOSAICRAFT_XCRUN}" -sdk macosx metal -std=metal3.0 -fno-fast-math -ffp-contract=off
            "-I${CMAKE_CURRENT_SOURCE_DIR}/src/core" -c "${CMAKE_CURRENT_SOURCE_DIR}/src/compute/shaders/portable.metal"
            -o "${air}"
        DEPENDS src/compute/shaders/portable.metal src/core/GridWeights.inc VERBATIM)
    add_custom_command(OUTPUT "${metallib}"
        COMMAND "${MOSAICRAFT_XCRUN}" -sdk macosx metallib "${air}" -o "${metallib}"
        DEPENDS "${air}" VERBATIM)
    add_custom_command(OUTPUT "${metal_header}"
        COMMAND "${CMAKE_COMMAND}" -DFORMAT=metal "-DINPUT=${metallib}" "-DOUTPUT=${metal_header}" -P "${_embed_shader}"
        DEPENDS "${metallib}" "${_embed_shader}" VERBATIM)
    target_sources(mosaicraft_core PRIVATE src/compute/MetalBackend.mm "${metal_header}")
    set_source_files_properties(src/compute/MetalBackend.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_compile_definitions(mosaicraft_core PRIVATE MOSAICRAFT_METAL)
    target_link_libraries(mosaicraft_core PRIVATE "-framework Metal" "-framework Foundation")
endif()
