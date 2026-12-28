target_sources(mosaicraft_regression_tests PRIVATE
    Main.cpp
    compute/Portable.cpp
    library/Build.cpp
    library/ColorOrder.cpp
    library/ConcurrentReaders.cpp
    library/Deduplication.cpp
    library/Maintenance.cpp
    library/Transactions.cpp
    normalize/CropPipeline.cpp
    normalize/CudaTuning.cpp
    normalize/CudaWorkers.cpp
    normalize/PngMetadata.cpp
    project/PortableHtml.cpp
)
