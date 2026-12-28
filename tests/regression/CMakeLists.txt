target_sources(mosaicraft_regression_tests PRIVATE
    Main.cpp
    compute/Portable.cpp
    library/ConcurrentReaders.cpp
    normalize/CropPipeline.cpp
    normalize/CudaTuning.cpp
    normalize/CudaWorkers.cpp
    normalize/PngMetadata.cpp
    project/PortableHtml.cpp
)
