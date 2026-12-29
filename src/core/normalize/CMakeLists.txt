target_sources(mosaicraft_core PRIVATE
    BatchProcessor.cpp
    BatchProcessor.h
    ImageNormalizer.cpp
    ImageNormalizer.h
    NormalizeService.cpp
    NormalizeService.h
    crop/CudaCropSchedule.cpp
    crop/SmartCropPipeline.cpp

    crop/CudaCropCache.cpp
    crop/CudaCropCache.h
    crop/CudaCropPipeline.cpp
    crop/CudaCropPipeline.h
    crop/CudaCropInference.cpp
    crop/CudaCropIo.cpp
    crop/CudaCropRun.h
    crop/CudaCropTuning.cpp
    crop/CudaCropTuning.h
    crop/SmartCrop.h
    crop/SmartCropCudaRecovery.h
    crop/SmartCropInference.cpp
    crop/AnimeCudaInput.h
    crop/SmartCropDevice.cpp
    crop/SmartCropDevice.h
    crop/SmartCropModels.cpp
    crop/SmartCropSession.cpp
    crop/SmartCropSession.h
    crop/SmartCropVulkan.h
)

if(MOSAICRAFT_SMART_CROP)
    target_sources(mosaicraft_core PRIVATE crop/SmartCropGeometry.cpp)
endif()
if(MOSAICRAFT_SMART_CROP_CUDA)
    target_sources(mosaicraft_core PRIVATE crop/SmartCropCudaRecovery.cpp)
endif()
if(MOSAICRAFT_SMART_CROP_VULKAN)
    target_sources(mosaicraft_core PRIVATE crop/SmartCropVulkan.cpp)
    target_link_libraries(mosaicraft_core PRIVATE ncnn)
endif()
