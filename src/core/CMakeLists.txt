# ============================================================
# 共享核心及归档库
# ============================================================
add_library(mosaicraft_archive SHARED
    "${CMAKE_SOURCE_DIR}/third_party/miniz/miniz.c"
    "${CMAKE_SOURCE_DIR}/third_party/miniz/miniz_zip.c"
    "${CMAKE_SOURCE_DIR}/third_party/miniz/miniz_tdef.c"
    "${CMAKE_SOURCE_DIR}/third_party/miniz/miniz_tinfl.c"
)
target_include_directories(mosaicraft_archive PUBLIC "${CMAKE_SOURCE_DIR}/third_party/miniz")
target_compile_definitions(mosaicraft_archive PRIVATE MINIZ_NO_ZLIB_COMPATIBLE_NAMES)

add_library(mosaicraft_core SHARED
    output/OutputPublication.cpp
    project/ProjectService.cpp
    project/ProjectArchive.cpp
    project/ProjectHtml.cpp
    project/ProjectManifest.cpp
    project/ProjectManifest.h
    project/ProjectVerification.cpp
    runtime/RuntimeContext.cpp
    runtime/TaskResources.cpp
    app/HistoryStore.cpp
    mosaic/analysis/AnalysisReport.cpp
    mosaic/analysis/AnalysisHtml.cpp
    mosaic/analysis/AnalysisSummary.cpp
    mosaic/analysis/AnalysisSummary.h
    api/ApiHandlers.cpp
    api/ApiImageHandlers.cpp
    api/ApiImages.h
    api/ApiJobHandlers.cpp
    api/ApiLibraryHandlers.cpp
    api/ApiOperations.h
    api/ApiPreviewHandlers.cpp
    api/ApiResponses.h
    api/ApiJson.cpp
    api/ApiLibraryJson.cpp
    api/ApiRequestJson.cpp
    api/ApiRuntimeJson.cpp
    api/ApiMetadata.cpp
    api/ApiEndpoints.cpp
    api/ApiRequestParser.cpp
    api/ApiBuildRequest.cpp
    api/ApiDatabaseRequest.cpp
    api/ApiMosaicRequest.cpp
    api/ApiRequestFields.cpp
    api/ApiRequestFields.h
    image/ImageSource.cpp
    image/TargetImage.cpp
    image/OpenCvImageSource.cpp
    image/JxlImageSource.cpp
    image/AvifGridReader.cpp
    image/AvifImageSource.cpp
    normalize/ImageNormalizer.cpp
    normalize/crop/SmartCropInference.cpp
    normalize/crop/AnimeCudaInput.h
    normalize/crop/SmartCropDevice.cpp
    normalize/crop/SmartCropDevice.h
    normalize/crop/SmartCropModels.cpp
    normalize/crop/SmartCropSession.cpp
    library/LibraryPng.cpp
    normalize/BatchProcessor.cpp
    normalize/NormalizeService.cpp
    normalize/crop/CudaCropSchedule.cpp
    normalize/crop/SmartCropPipeline.cpp
    normalize/crop/CudaCropPipeline.cpp
    normalize/crop/CudaCropInference.cpp
    normalize/crop/CudaCropIo.cpp
    normalize/crop/CudaCropRun.h
    normalize/crop/CudaCropTuning.cpp
    normalize/crop/CudaCropCache.cpp
    library/BuildService.cpp
    library/BuildOrderedBatches.cpp
    library/BuildPipeline.cpp
    library/BuildPipeline.h
    library/BuildTemplateQueue.cpp
    library/ColorOrder.cpp
    library/storage/Database.cpp
    library/storage/DatabaseImages.cpp
    library/storage/DatabaseQueries.cpp
    library/storage/DatabaseUsage.cpp
    library/DatabaseService.cpp
    features/FeatureExtractor.cpp
    library/storage/LibraryFeatureStore.cpp
    runtime/DesktopPreviewMemory.cpp
    runtime/ProcessResources.cpp
    preview/EditorSession.cpp
    preview/EditorCapture.cpp
    preview/EditorFrame.cpp
    preview/EditorFrame.h
    preview/EditorMaterials.cpp
    preview/EditorMaterials.h
    runtime/platform/ExecutablePath.cpp
    library/InspectService.cpp
    app/JobManager.cpp
    app/PreviewJobs.cpp
    app/ServiceJobs.cpp
    library/storage/LibraryAccess.cpp
    library/storage/LibraryPaths.cpp
    library/LibraryMaintenance.cpp
    library/storage/DatabaseSchema.cpp
    library/LibraryColorOrder.cpp
    library/LibraryIngest.cpp
    library/LibraryJournal.cpp
    library/LibraryJournal.h
    output/MosaicOutput.cpp
    output/MosaicRowWriter.cpp
    output/MosaicRowWriter.h
    output/OutputBudget.cpp
    output/OutputEncoding.h
    output/MosaicRegionRenderer.cpp
    output/writers/JxlWriter.cpp
    output/avif/AvifGridPlanner.cpp
    output/avif/AvifTileEncoder.cpp
    output/avif/AvifWriter.cpp
    output/avif/AvifGridTasks.cpp
    output/avif/AvifGridWriter.cpp
    output/avif/AvifGridWriter.h
    output/writers/ParallelPngWriter.cpp
    output/OutputPlan.cpp
    mosaic/MosaicPlanning.cpp
    mosaic/MosaicSampling.cpp
    library/LibraryVisuals.cpp
    library/LibraryStitch.cpp
    preview/PreviewEvaluation.cpp
    mosaic/analysis/MosaicMetrics.cpp
    mosaic/matching/NeighborhoodState.cpp
    features/TileFeatures.cpp
    mosaic/MosaicEngine.cpp
    mosaic/MosaicBackends.cpp
    mosaic/MosaicBatches.cpp
    mosaic/matching/BatchDevices.cpp
    mosaic/matching/BatchIndex.cpp
    mosaic/matching/BatchCudaScoring.cpp
    mosaic/matching/BatchExpansion.cpp
    mosaic/matching/BatchFeatures.cpp
    mosaic/matching/BatchScoring.cpp
    mosaic/MosaicGeneration.h
    mosaic/matching/BatchWork.h
    mosaic/MosaicInputs.cpp
    mosaic/MosaicResult.cpp
    mosaic/MosaicSelectionRun.cpp
    mosaic/MosaicSelection.cpp
    preview/PreviewCandidates.cpp
    preview/PreviewCache.cpp
    mosaic/MosaicService.cpp
)
# 导入库由当前构建生成，CLI、Web UI 和 Qt 使用同一套核心接口。
set_target_properties(mosaicraft_core mosaicraft_archive PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

if(MOSAICRAFT_LTO AND mosaicraft_ipo_supported)
    set_property(TARGET mosaicraft_core mosaicraft_archive PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()

# 候选构建供真实 CLI 配对对照，验收前不改变发行版。
option(MOSAICRAFT_TRIAL_GENERIC_TARGET "Benchmark raw input for generic fast CUDA features" OFF)
option(MOSAICRAFT_TRIAL_CUDA_ORDERED_GRID "Diagnose template CUDA grid reduction order" OFF)
option(MOSAICRAFT_TRIAL_CUDA_TARGET "Benchmark tile-local resizing on the CUDA device" OFF)
option(MOSAICRAFT_TRIAL_SCHEDULE "Share the explicit worker budget across matching stages" OFF)
option(MOSAICRAFT_TRIAL_ANN_ROWS "Benchmark direct ANN batch rows" OFF)
option(MOSAICRAFT_TRIAL_CUDA_CANNY "Benchmark end-to-end CUDA target features" OFF)
option(MOSAICRAFT_TRIAL_CPU_TILES "Use verified reusable features for fast CPU tiles" ON)
option(MOSAICRAFT_TRIAL_LBP_SIMD "Vectorize LBP in the CPU tile trial" ON)
set(_trial_mosaic_engine_sources
    mosaic/MosaicEngine.cpp
    mosaic/MosaicBackends.cpp
    mosaic/MosaicBatches.cpp
    mosaic/matching/BatchDevices.cpp
    mosaic/matching/BatchIndex.cpp
    mosaic/matching/BatchCudaScoring.cpp
    mosaic/matching/BatchExpansion.cpp
    mosaic/matching/BatchFeatures.cpp
    mosaic/matching/BatchScoring.cpp
    mosaic/MosaicInputs.cpp
    mosaic/MosaicResult.cpp
    mosaic/MosaicSelectionRun.cpp
)
set_property(SOURCE ${_trial_mosaic_engine_sources} APPEND PROPERTY COMPILE_DEFINITIONS
    MOSAICRAFT_TRIAL_GENERIC_TARGET=$<BOOL:${MOSAICRAFT_TRIAL_GENERIC_TARGET}>
    MOSAICRAFT_TRIAL_CUDA_ORDERED_GRID=$<BOOL:${MOSAICRAFT_TRIAL_CUDA_ORDERED_GRID}>
    MOSAICRAFT_TRIAL_CUDA_CANNY=$<BOOL:${MOSAICRAFT_TRIAL_CUDA_CANNY}>
    MOSAICRAFT_TRIAL_CUDA_TARGET=$<BOOL:${MOSAICRAFT_TRIAL_CUDA_TARGET}>
    MOSAICRAFT_TRIAL_SCHEDULE=$<BOOL:${MOSAICRAFT_TRIAL_SCHEDULE}>)
# 单格补算使用与整图 CPU 路径相同的特征和 ANN 试验开关。
set_property(SOURCE ${_trial_mosaic_engine_sources} preview/PreviewCandidates.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    MOSAICRAFT_TRIAL_ANN_ROWS=$<BOOL:${MOSAICRAFT_TRIAL_ANN_ROWS}>
    MOSAICRAFT_TRIAL_CPU_TILES=$<BOOL:${MOSAICRAFT_TRIAL_CPU_TILES}>
    MOSAICRAFT_TRIAL_LBP_SIMD=$<BOOL:${MOSAICRAFT_TRIAL_LBP_SIMD}>)
option(MOSAICRAFT_TRIAL_TIFF_STRIPS "Group streamed TIFF rows in bounded strips" OFF)
option(MOSAICRAFT_TRIAL_PNG_FINAL_FLUSH "Only flush a streamed PNG at finalization" OFF)
option(MOSAICRAFT_TRIAL_PNG_SUB "Use fixed Sub filtering for speed-oriented streamed PNG" ON)
option(MOSAICRAFT_TRIAL_STREAM "Overlap explicit-budget JPEG/PNG encoding and placement" OFF)
set(_trial_mosaic_output_sources
    output/MosaicOutput.cpp
    output/MosaicRowWriter.cpp
    output/OutputBudget.cpp
)
set_property(SOURCE ${_trial_mosaic_output_sources} APPEND PROPERTY COMPILE_DEFINITIONS
    MOSAICRAFT_TRIAL_TIFF_STRIPS=$<BOOL:${MOSAICRAFT_TRIAL_TIFF_STRIPS}>
    MOSAICRAFT_TRIAL_PNG_FINAL_FLUSH=$<BOOL:${MOSAICRAFT_TRIAL_PNG_FINAL_FLUSH}>
    MOSAICRAFT_TRIAL_PNG_SUB=$<BOOL:${MOSAICRAFT_TRIAL_PNG_SUB}>
    MOSAICRAFT_TRIAL_STREAM=$<BOOL:${MOSAICRAFT_TRIAL_STREAM}>)
option(MOSAICRAFT_TRIAL_MATCH_READ "Read matching rows in the validated snapshot for small CPU creates" ON)
set_property(SOURCE ${_trial_mosaic_engine_sources} APPEND PROPERTY COMPILE_DEFINITIONS MOSAICRAFT_TRIAL_MATCH_READ=$<BOOL:${MOSAICRAFT_TRIAL_MATCH_READ}>)
option(MOSAICRAFT_TRIAL_LIBRARY_PATHS "Use validated sequential reads for the existing library format" ON)
set_property(SOURCE library/storage/LibraryPaths.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    MOSAICRAFT_TRIAL_LIBRARY_PATHS=$<BOOL:${MOSAICRAFT_TRIAL_LIBRARY_PATHS}>)
option(MOSAICRAFT_TRIAL_BUILD_AHEAD "Benchmark bounded build normalization lookahead" OFF)
option(MOSAICRAFT_TRIAL_BUILD_HASH "Hash new CPU library inputs in producer slots" ON)
set(_trial_build_service_sources
    library/BuildService.cpp
    library/BuildOrderedBatches.cpp
    library/BuildPipeline.cpp
    library/BuildTemplateQueue.cpp
)
set_property(SOURCE ${_trial_build_service_sources} APPEND PROPERTY COMPILE_DEFINITIONS
    MOSAICRAFT_TRIAL_BUILD_AHEAD=$<BOOL:${MOSAICRAFT_TRIAL_BUILD_AHEAD}>
    MOSAICRAFT_TRIAL_BUILD_HASH=$<BOOL:${MOSAICRAFT_TRIAL_BUILD_HASH}>)
option(MOSAICRAFT_TRIAL_HOT_ANN "Reuse validated read-only CPU/CUDA library data across Web UI jobs" ON)
set(_trial_job_manager_sources
    app/JobManager.cpp
    app/PreviewJobs.cpp
    app/ServiceJobs.cpp
)
set_property(SOURCE ${_trial_job_manager_sources} APPEND PROPERTY COMPILE_DEFINITIONS
    MOSAICRAFT_TRIAL_HOT_ANN=$<BOOL:${MOSAICRAFT_TRIAL_HOT_ANN}>)

target_compile_definitions(mosaicraft_core PRIVATE
    $<$<BOOL:${MOSAICRAFT_CUDA}>:MOSAICRAFT_CUDA>
)

if(MOSAICRAFT_SMART_CROP)
    target_sources(mosaicraft_core PRIVATE normalize/crop/SmartCropGeometry.cpp)
endif()
if(MOSAICRAFT_SMART_CROP_CUDA)
    target_sources(mosaicraft_core PRIVATE normalize/crop/SmartCropCudaRecovery.cpp)
endif()
if(MOSAICRAFT_SMART_CROP_VULKAN)
    target_sources(mosaicraft_core PRIVATE normalize/crop/SmartCropVulkan.cpp)
    target_link_libraries(mosaicraft_core PRIVATE ncnn)
endif()
target_compile_definitions(mosaicraft_core PRIVATE
    MOSAICRAFT_SMART_CROP=$<BOOL:${MOSAICRAFT_SMART_CROP}>
    MOSAICRAFT_SMART_CROP_VULKAN=$<BOOL:${MOSAICRAFT_SMART_CROP_VULKAN}>
    MOSAICRAFT_SMART_CROP_CUTLASS=$<BOOL:${MOSAICRAFT_SMART_CROP_CUTLASS}>
    MOSAICRAFT_SMART_CROP_CUDA=$<BOOL:${MOSAICRAFT_SMART_CROP_CUDA}>)

target_include_directories(mosaicraft_core PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}"
    "${CMAKE_BINARY_DIR}/generated"
    "${CMAKE_SOURCE_DIR}/third_party/hnswlib"
    "${CMAKE_SOURCE_DIR}/third_party/nlohmann-json"
    ${TIFF_INCLUDE_DIR}
)

# libjxl 提供分块编码回调，vcpkg 安装头文件和库但没有 CMake 配置。
find_path(MOSAICRAFT_JXL_INCLUDE_DIR jxl/encode.h REQUIRED)
find_library(MOSAICRAFT_JXL_LIBRARY NAMES jxl libjxl REQUIRED)
find_library(MOSAICRAFT_JXL_THREADS_LIBRARY NAMES jxl_threads libjxl_threads REQUIRED)
target_include_directories(mosaicraft_core PRIVATE "${MOSAICRAFT_JXL_INCLUDE_DIR}")
target_link_libraries(mosaicraft_core PRIVATE avif "${MOSAICRAFT_JXL_LIBRARY}" "${MOSAICRAFT_JXL_THREADS_LIBRARY}")

target_link_libraries(mosaicraft_core PUBLIC
    mosaicraft_archive
    ${OpenCV_LIBS}
    ${TIFF_LIBRARIES}
    PNG::PNG
    ZLIB::ZLIB
    JPEG::JPEG
    Threads::Threads
)
if(WIN32)
    target_link_libraries(mosaicraft_core PRIVATE Psapi)
endif()
if(MOSAICRAFT_CUDA)
    target_include_directories(mosaicraft_core PRIVATE ${CUDAToolkit_INCLUDE_DIRS})
    if(CMAKE_DL_LIBS)
        target_link_libraries(mosaicraft_core PRIVATE ${CMAKE_DL_LIBS})
    endif()
endif()
# sqlite3：根据 find_package 结果选择对应的 CMake target
if(TARGET unofficial::sqlite3::sqlite3)
    target_link_libraries(mosaicraft_core PUBLIC unofficial::sqlite3::sqlite3)
else()
    target_link_libraries(mosaicraft_core PUBLIC SQLite::SQLite3)
endif()

add_library(Mosaicraft::Core ALIAS mosaicraft_core)
