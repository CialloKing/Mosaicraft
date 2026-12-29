# 显式性能采样目标，不增加默认构建或 CTest 的负担。
add_executable(mosaicraft_ann_benchmark EXCLUDE_FROM_ALL benchmark_ann.cpp)
target_link_libraries(mosaicraft_ann_benchmark PRIVATE Mosaicraft::Core)

if(MOSAICRAFT_CUDA)
    set(CUDA_FLAT_BENCHMARK_OBJ "${cuda_object_dir}/FlatAnnBenchmark${CUDA_OBJ_EXT}")
    set(CUDA_FLAT_BENCHMARK_HOST_FLAGS)
    if(MSVC)
        set(CUDA_FLAT_BENCHMARK_HOST_FLAGS -Xcompiler=/Zc:preprocessor)
    endif()
    add_custom_command(
        OUTPUT ${CUDA_FLAT_BENCHMARK_OBJ}
        COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}" -c "${CMAKE_CURRENT_SOURCE_DIR}/benchmark_flat_ann.cu"
            -o "${CUDA_FLAT_BENCHMARK_OBJ}" ${CUDA_CODE_FLAGS} -std=c++17
            -ccbin "${CMAKE_CXX_COMPILER}" -I"${CMAKE_SOURCE_DIR}/src" -I"${CMAKE_SOURCE_DIR}" -I"${CMAKE_BINARY_DIR}/generated"
            -I"${CMAKE_SOURCE_DIR}/third_party/hnswlib" ${NVCC_INCLUDE_FLAGS} ${NVCC_EXTRA_FLAGS}
            ${CUDA_FLAT_BENCHMARK_HOST_FLAGS}
        VERBATIM
        DEPENDS ${cuda_compile_dependencies} benchmark_flat_ann.cu
            "${CMAKE_SOURCE_DIR}/src/compute/cuda/DeviceBuffer.cuh" "${CMAKE_SOURCE_DIR}/src/core/features/FeatureIndex.h"
    )
    set_source_files_properties(${CUDA_FLAT_BENCHMARK_OBJ} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
    add_executable(mosaicraft_flat_ann_benchmark EXCLUDE_FROM_ALL ${CUDA_FLAT_BENCHMARK_OBJ})
    set_target_properties(mosaicraft_flat_ann_benchmark PROPERTIES LINKER_LANGUAGE CXX)
    target_link_libraries(mosaicraft_flat_ann_benchmark PRIVATE Mosaicraft::Core CUDA::cudart)
endif()

add_executable(mosaicraft_match_benchmark EXCLUDE_FROM_ALL benchmark_match.cpp)
target_link_libraries(mosaicraft_match_benchmark PRIVATE Mosaicraft::Core)

add_executable(mosaicraft_quality_benchmark EXCLUDE_FROM_ALL benchmark_quality.cpp)
target_link_libraries(mosaicraft_quality_benchmark PRIVATE Mosaicraft::Core)

add_executable(mosaicraft_cuda_replay EXCLUDE_FROM_ALL benchmark_cuda_replay.cpp)
target_link_libraries(mosaicraft_cuda_replay PRIVATE Mosaicraft::Core)

add_executable(mosaicraft_compatible_benchmark EXCLUDE_FROM_ALL benchmark_compatible.cpp)
target_link_libraries(mosaicraft_compatible_benchmark PRIVATE Mosaicraft::Core)

add_executable(mosaicraft_score_benchmark EXCLUDE_FROM_ALL benchmark_scoring.cpp)
target_link_libraries(mosaicraft_score_benchmark PRIVATE Mosaicraft::Core)

add_executable(mosaicraft_arch_benchmark EXCLUDE_FROM_ALL benchmark_cuda_architectures.cpp)
target_link_libraries(mosaicraft_arch_benchmark PRIVATE Mosaicraft::Core)
