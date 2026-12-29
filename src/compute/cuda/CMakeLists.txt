if(NOT MOSAICRAFT_CUDA)
    target_sources(mosaicraft_core PRIVATE CudaStubs.cpp)
    return()
endif()

# CUDA objects are compiled with nvcc directly to preserve per-kernel flags.
set(CUDA_OBJ1 "${cuda_object_dir}/CudaBackend${CUDA_OBJ_EXT}")
set(CUDA_OBJ2 "${cuda_object_dir}/FeatureExtractorCuda${CUDA_OBJ_EXT}")
set(CUDA_OBJ3 "${cuda_object_dir}/CompatibleFeatures${CUDA_OBJ_EXT}")
set(CUDA_OBJ4 "${cuda_object_dir}/CompatibleScoring${CUDA_OBJ_EXT}")

add_custom_command(
    OUTPUT ${CUDA_OBJ1}
    COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
        -c "${CMAKE_CURRENT_SOURCE_DIR}/CudaBackend.cu"
        -o "${CUDA_OBJ1}"
        ${CUDA_CODE_FLAGS} -std=c++17
        -ccbin "${CMAKE_CXX_COMPILER}"
        -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
        ${NVCC_INCLUDE_FLAGS}
        ${NVCC_EXTRA_FLAGS}
    VERBATIM
    DEPENDS ${cuda_compile_dependencies}
        "${CMAKE_CURRENT_SOURCE_DIR}/scoring/FastScore.cuh" "${_core_dir}/features/GridWeights.inc"
        "${CMAKE_CURRENT_SOURCE_DIR}/CudaBackend.cu" "${CMAKE_CURRENT_SOURCE_DIR}/CudaBackend.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/DeviceBuffer.cuh" "${CMAKE_CURRENT_SOURCE_DIR}/CudaPreflight.cuh"
    COMMENT "Compiling CudaBackend.cu (${CUDA_ARCH})..."
)

add_custom_command(
    OUTPUT ${CUDA_OBJ2}
    COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
        -c "${CMAKE_CURRENT_SOURCE_DIR}/features/FeatureExtractorCuda.cu"
        -o "${CUDA_OBJ2}"
        ${CUDA_CODE_FLAGS} -std=c++17
        -ccbin "${CMAKE_CXX_COMPILER}"
        -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
        ${NVCC_INCLUDE_FLAGS}
        ${NVCC_EXTRA_FLAGS}
    VERBATIM
    DEPENDS ${cuda_compile_dependencies}
        "${CMAKE_CURRENT_SOURCE_DIR}/features/FeatureExtractorCuda.cu" "${CMAKE_CURRENT_SOURCE_DIR}/features/FeatureExtractorCuda.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/features/TileCanny.cuh" "${CMAKE_CURRENT_SOURCE_DIR}/features/TileResize.cuh"
        "${CMAKE_CURRENT_SOURCE_DIR}/CudaBackend.h" "${CMAKE_CURRENT_SOURCE_DIR}/DeviceBuffer.cuh" "${CMAKE_CURRENT_SOURCE_DIR}/CudaPreflight.cuh"
        "${CMAKE_CURRENT_SOURCE_DIR}/TemplateFeatureSizes.h"
        "${_core_dir}/features/FeatureUtils.h" "${_core_dir}/features/GridWeights.inc" "${_core_dir}/features/FeatureExtractor.h"
        "${_core_dir}/runtime/platform/UnicodeIO.h" "${_core_dir}/runtime/WorkerPool.h"
    COMMENT "Compiling FeatureExtractorCuda.cu..."
)

add_custom_command(
    OUTPUT ${CUDA_OBJ3}
    COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
        -c "${CMAKE_CURRENT_SOURCE_DIR}/features/CompatibleFeatures.cu"
        -o "${CUDA_OBJ3}"
        ${CUDA_CODE_FLAGS} -std=c++17
        -ccbin "${CMAKE_CXX_COMPILER}"
        -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
        ${NVCC_INCLUDE_FLAGS}
        ${NVCC_EXTRA_FLAGS}
    VERBATIM
    DEPENDS ${cuda_compile_dependencies}
        "${CMAKE_CURRENT_SOURCE_DIR}/features/CompatibleFeatures.cu" "${CMAKE_CURRENT_SOURCE_DIR}/features/CompatibleFeatures.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/features/TileResize.cuh" "${CMAKE_CURRENT_SOURCE_DIR}/CudaBackend.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/DeviceBuffer.cuh" "${CMAKE_CURRENT_SOURCE_DIR}/CudaPreflight.cuh"
        "${_core_dir}/features/FeatureUtils.h" "${_core_dir}/features/GridWeights.inc"
        "${_core_dir}/features/FeatureExtractor.h" "${_core_dir}/runtime/WorkerPool.h"
    COMMENT "Compiling CPU-compatible dynamic CUDA features..."
)

# 只约束新评分内核；原模板的编译选项与算术保持不变。
add_custom_command(
    OUTPUT ${CUDA_OBJ4}
    COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
        -c "${CMAKE_CURRENT_SOURCE_DIR}/scoring/CompatibleScoring.cu"
        -o "${CUDA_OBJ4}"
        ${CUDA_CODE_FLAGS} -std=c++17 --fmad=false --prec-div=true --prec-sqrt=true --ftz=false
        -ccbin "${CMAKE_CXX_COMPILER}"
        -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
        ${NVCC_INCLUDE_FLAGS}
        ${NVCC_EXTRA_FLAGS}
    VERBATIM
    DEPENDS ${cuda_compile_dependencies}
        "${CMAKE_CURRENT_SOURCE_DIR}/scoring/FastScore.cuh" "${CMAKE_CURRENT_SOURCE_DIR}/scoring/CompatibleScoring.cu"
        "${CMAKE_CURRENT_SOURCE_DIR}/scoring/CompatibleScoring.h" "${CMAKE_CURRENT_SOURCE_DIR}/CudaBackend.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/DeviceBuffer.cuh" "${CMAKE_CURRENT_SOURCE_DIR}/CudaPreflight.cuh"
        "${_core_dir}/mosaic/matching/MatchingBatch.h" "${_core_dir}/features/GridWeights.inc"
    COMMENT "Compiling CPU-compatible CUDA scoring..."
)

set(cuda_objects ${CUDA_OBJ1} ${CUDA_OBJ2} ${CUDA_OBJ3} ${CUDA_OBJ4})
if(MOSAICRAFT_SMART_CROP_CUTLASS)
    set(CUDA_CROP_INPUT_OBJ "${cuda_object_dir}/SmartCropCudaInput${CUDA_OBJ_EXT}")
    add_custom_command(
        OUTPUT ${CUDA_CROP_INPUT_OBJ}
        COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}"
            -c "${CMAKE_CURRENT_SOURCE_DIR}/crop/SmartCropCudaInput.cu"
            -o "${CUDA_CROP_INPUT_OBJ}"
            ${CUDA_CODE_FLAGS} -std=c++17 -ccbin "${CMAKE_CXX_COMPILER}" ${NVCC_EXTRA_FLAGS}
        VERBATIM
        DEPENDS ${cuda_compile_dependencies}
            "${CMAKE_CURRENT_SOURCE_DIR}/crop/SmartCropCudaInput.cu" "${CMAKE_CURRENT_SOURCE_DIR}/crop/SmartCropCudaInput.h"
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
