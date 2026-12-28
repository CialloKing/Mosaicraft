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

set(_compute_dir "${CMAKE_CURRENT_SOURCE_DIR}")
set(_core_dir "${CMAKE_SOURCE_DIR}/src/core")

target_sources(mosaicraft_core PRIVATE
    "${_compute_dir}/ComputeBackend.cpp"
    "${_compute_dir}/portable/PortableCompute.cpp"
)

if(NOT MOSAICRAFT_CUDA)
    target_sources(mosaicraft_core PRIVATE cuda/CudaStubs.cpp)
endif()

# ISA 选项只用于各自的归约文件，分派本身必须能在基线 CPU 上运行。
set(_score_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    set(_score_arch "${CMAKE_OSX_ARCHITECTURES}")
elseif(CMAKE_VS_PLATFORM_NAME)
    set(_score_arch "${CMAKE_VS_PLATFORM_NAME}")
endif()
string(TOLOWER "${_score_arch}" _score_arch)
if(_score_arch MATCHES "(x86_64|amd64|x64)")
    target_sources(mosaicraft_core PRIVATE
        "${_compute_dir}/cpu/FastDistance.cpp"
        "${_compute_dir}/cpu/FastDistance512.cpp"
    )
    set_property(SOURCE "${_compute_dir}/portable/PortableCompute.cpp" "${_compute_dir}/cpu/FastDistance.cpp"
        TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_DEFINITIONS MOSAICRAFT_AVX2_DISTANCE)
    if(MSVC)
        set_property(SOURCE "${_compute_dir}/cpu/FastDistance.cpp"
            TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS /arch:AVX2 /fp:precise)
        set_property(SOURCE "${_compute_dir}/cpu/FastDistance512.cpp"
            TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS /arch:AVX512 /fp:precise)
    else()
        set_property(SOURCE "${_compute_dir}/cpu/FastDistance.cpp"
            TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS -mavx2 -ffp-contract=off)
        set_property(SOURCE "${_compute_dir}/cpu/FastDistance512.cpp"
            TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS -mavx512f -mavx512bw -mavx512dq -ffp-contract=off)
        if(MOSAICRAFT_LTO AND mosaicraft_ipo_supported)
            # 保持基线分派和各指令集专用对象的编译边界。
            set_property(SOURCE "${_compute_dir}/cpu/FastDistance.cpp" "${_compute_dir}/cpu/FastDistance512.cpp"
                TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Release>:-fno-lto>")
        endif()
    endif()
elseif(_score_arch MATCHES "(aarch64|arm64)" AND NOT MSVC)
    target_sources(mosaicraft_core PRIVATE "${_compute_dir}/cpu/FastDistance.cpp")
    set_property(SOURCE "${_compute_dir}/portable/PortableCompute.cpp"
        TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_DEFINITIONS MOSAICRAFT_NEON_DISTANCE)
    set_property(SOURCE "${_compute_dir}/portable/PortableCompute.cpp" "${_compute_dir}/cpu/FastDistance.cpp"
        TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS -ffp-contract=off)
endif()

set(_embed_shader "${CMAKE_SOURCE_DIR}/cmake/EmbedBinary.cmake")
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
        add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/generated/${shader}.spv"
            COMMAND "${MOSAICRAFT_GLSLANG}" -V --target-env vulkan1.1
                "-I${_core_dir}" -o "${CMAKE_BINARY_DIR}/generated/${shader}.spv"
                "${_compute_dir}/vulkan/shaders/${shader}.comp"
            DEPENDS "${_compute_dir}/vulkan/shaders/${shader}.comp" "${_core_dir}/GridWeights.inc" VERBATIM)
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
    target_sources(mosaicraft_core PRIVATE "${_compute_dir}/vulkan/VulkanBackend.cpp" "${_spirv_header}")
    target_include_directories(mosaicraft_core PRIVATE "${MOSAICRAFT_VULKAN_INCLUDE}")
    target_compile_definitions(mosaicraft_core PRIVATE MOSAICRAFT_VULKAN)
    target_link_libraries(mosaicraft_core PRIVATE ${CMAKE_DL_LIBS})
endif()

if(MOSAICRAFT_METAL)
    set_target_properties(mosaicraft_core PROPERTIES OBJCXX_STANDARD 17 OBJCXX_STANDARD_REQUIRED ON)
    find_program(MOSAICRAFT_XCRUN xcrun REQUIRED)
    set(air "${CMAKE_BINARY_DIR}/generated/portable.air")
    set(metallib "${CMAKE_BINARY_DIR}/generated/portable.metallib")
    set(metal_header "${CMAKE_BINARY_DIR}/generated/PortableMetal.h")
    add_custom_command(OUTPUT "${air}"
        COMMAND "${MOSAICRAFT_XCRUN}" -sdk macosx metal -std=metal3.0 -fno-fast-math -ffp-contract=off
            "-I${_core_dir}" -c "${_compute_dir}/metal/shaders/portable.metal"
            -o "${air}"
        DEPENDS "${_compute_dir}/metal/shaders/portable.metal" "${_core_dir}/GridWeights.inc" VERBATIM)
    add_custom_command(OUTPUT "${metallib}"
        COMMAND "${MOSAICRAFT_XCRUN}" -sdk macosx metallib "${air}" -o "${metallib}"
        DEPENDS "${air}" VERBATIM)
    add_custom_command(OUTPUT "${metal_header}"
        COMMAND "${CMAKE_COMMAND}" -DFORMAT=metal "-DINPUT=${metallib}" "-DOUTPUT=${metal_header}" -P "${_embed_shader}"
        DEPENDS "${metallib}" "${_embed_shader}" VERBATIM)
    add_custom_target(mosaicraft_metal_shaders DEPENDS "${metal_header}")
    add_dependencies(mosaicraft_core mosaicraft_metal_shaders)
    target_sources(mosaicraft_core PRIVATE "${_compute_dir}/metal/MetalBackend.mm" "${metal_header}")
    set_source_files_properties("${_compute_dir}/metal/MetalBackend.mm"
        TARGET_DIRECTORY mosaicraft_core PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_compile_definitions(mosaicraft_core PRIVATE MOSAICRAFT_METAL)
    target_link_libraries(mosaicraft_core PRIVATE "-framework Metal" "-framework Foundation")
endif()

# ============================================================
# 手动编译 CUDA 源文件
# ============================================================
if(MOSAICRAFT_CUDA)
    set(CUDA_OBJ1 "${cuda_object_dir}/CudaBackend${CUDA_OBJ_EXT}")
    set(CUDA_OBJ2 "${cuda_object_dir}/FeatureExtractorCuda${CUDA_OBJ_EXT}")
    set(CUDA_OBJ3 "${cuda_object_dir}/CompatibleFeatures${CUDA_OBJ_EXT}")
    set(CUDA_OBJ4 "${cuda_object_dir}/CompatibleScoring${CUDA_OBJ_EXT}")

    add_custom_command(
        OUTPUT ${CUDA_OBJ1}
        COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
            -c "${_compute_dir}/cuda/CudaBackend.cu"
            -o "${CUDA_OBJ1}"
            ${CUDA_CODE_FLAGS} -std=c++17
            -ccbin "${CMAKE_CXX_COMPILER}"
            -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
            ${NVCC_INCLUDE_FLAGS}
            ${NVCC_EXTRA_FLAGS}
        VERBATIM
        DEPENDS ${cuda_compile_dependencies}
            "${_compute_dir}/cuda/scoring/FastScore.cuh" "${_core_dir}/GridWeights.inc"
            "${_compute_dir}/cuda/CudaBackend.cu" "${_compute_dir}/cuda/CudaBackend.h"
            "${_compute_dir}/cuda/DeviceBuffer.cuh" "${_compute_dir}/cuda/CudaPreflight.cuh"
        COMMENT "Compiling CudaBackend.cu (${CUDA_ARCH})..."
    )

    add_custom_command(
        OUTPUT ${CUDA_OBJ2}
        COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
            -c "${_compute_dir}/cuda/features/FeatureExtractorCuda.cu"
            -o "${CUDA_OBJ2}"
            ${CUDA_CODE_FLAGS} -std=c++17
            -ccbin "${CMAKE_CXX_COMPILER}"
            -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
            ${NVCC_INCLUDE_FLAGS}
            ${NVCC_EXTRA_FLAGS}
        VERBATIM
        DEPENDS ${cuda_compile_dependencies}
            "${_compute_dir}/cuda/features/FeatureExtractorCuda.cu" "${_compute_dir}/cuda/features/FeatureExtractorCuda.h"
            "${_compute_dir}/cuda/features/TileCanny.cuh" "${_compute_dir}/cuda/features/TileResize.cuh"
            "${_compute_dir}/cuda/CudaBackend.h" "${_compute_dir}/cuda/DeviceBuffer.cuh" "${_compute_dir}/cuda/CudaPreflight.cuh"
            "${_compute_dir}/cuda/TemplateFeatureSizes.h"
            "${_core_dir}/FeatureUtils.h" "${_core_dir}/GridWeights.inc" "${_core_dir}/FeatureExtractor.h"
            "${_core_dir}/UnicodeIO.h" "${_core_dir}/WorkerPool.h"
        COMMENT "Compiling FeatureExtractorCuda.cu..."
    )

    add_custom_command(
        OUTPUT ${CUDA_OBJ3}
        COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
            -c "${_compute_dir}/cuda/features/CompatibleFeatures.cu"
            -o "${CUDA_OBJ3}"
            ${CUDA_CODE_FLAGS} -std=c++17
            -ccbin "${CMAKE_CXX_COMPILER}"
            -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
            ${NVCC_INCLUDE_FLAGS}
            ${NVCC_EXTRA_FLAGS}
        VERBATIM
        DEPENDS ${cuda_compile_dependencies}
            "${_compute_dir}/cuda/features/CompatibleFeatures.cu" "${_compute_dir}/cuda/features/CompatibleFeatures.h"
            "${_compute_dir}/cuda/features/TileResize.cuh" "${_compute_dir}/cuda/CudaBackend.h"
            "${_compute_dir}/cuda/DeviceBuffer.cuh" "${_compute_dir}/cuda/CudaPreflight.cuh"
            "${_core_dir}/FeatureUtils.h" "${_core_dir}/GridWeights.inc"
            "${_core_dir}/FeatureExtractor.h" "${_core_dir}/WorkerPool.h"
        COMMENT "Compiling CPU-compatible dynamic CUDA features..."
    )

    # 只约束新评分内核；原模板的编译选项与算术保持不变。
    add_custom_command(
        OUTPUT ${CUDA_OBJ4}
        COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
            -c "${_compute_dir}/cuda/scoring/CompatibleScoring.cu"
            -o "${CUDA_OBJ4}"
            ${CUDA_CODE_FLAGS} -std=c++17 --fmad=false --prec-div=true --prec-sqrt=true --ftz=false
            -ccbin "${CMAKE_CXX_COMPILER}"
            -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
            ${NVCC_INCLUDE_FLAGS}
            ${NVCC_EXTRA_FLAGS}
        VERBATIM
        DEPENDS ${cuda_compile_dependencies}
            "${_compute_dir}/cuda/scoring/FastScore.cuh" "${_compute_dir}/cuda/scoring/CompatibleScoring.cu"
            "${_compute_dir}/cuda/scoring/CompatibleScoring.h" "${_compute_dir}/cuda/CudaBackend.h"
            "${_compute_dir}/cuda/DeviceBuffer.cuh" "${_compute_dir}/cuda/CudaPreflight.cuh"
            "${_core_dir}/MatchingBatch.h" "${_core_dir}/GridWeights.inc"
        COMMENT "Compiling CPU-compatible CUDA scoring..."
    )

    set(cuda_objects ${CUDA_OBJ1} ${CUDA_OBJ2} ${CUDA_OBJ3} ${CUDA_OBJ4})
    if(MOSAICRAFT_SMART_CROP_CUTLASS)
        set(CUDA_CROP_INPUT_OBJ "${cuda_object_dir}/SmartCropCudaInput${CUDA_OBJ_EXT}")
        add_custom_command(
            OUTPUT ${CUDA_CROP_INPUT_OBJ}
            COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
                -c "${_compute_dir}/cuda/crop/SmartCropCudaInput.cu"
                -o "${CUDA_CROP_INPUT_OBJ}"
                ${CUDA_CODE_FLAGS} -std=c++17 -ccbin "${CMAKE_CXX_COMPILER}" ${NVCC_EXTRA_FLAGS}
            VERBATIM
            DEPENDS ${cuda_compile_dependencies}
                "${_compute_dir}/cuda/crop/SmartCropCudaInput.cu" "${_compute_dir}/cuda/crop/SmartCropCudaInput.h"
            COMMENT "Compiling CUDA smart crop input packing..."
        )
        list(APPEND cuda_objects ${CUDA_CROP_INPUT_OBJ})
    endif()

    add_custom_target(mosaicraft_cuda_objects DEPENDS ${cuda_objects})
    add_dependencies(mosaicraft_core mosaicraft_cuda_objects)
    set_source_files_properties(${cuda_objects}
        TARGET_DIRECTORY mosaicraft_core PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    target_sources(mosaicraft_core PRIVATE ${cuda_objects})
    target_link_libraries(mosaicraft_core PRIVATE CUDA::cudart)
endif()
