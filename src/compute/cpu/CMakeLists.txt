# ISA 选项只用于各自的归约文件，分派本身必须能在基线 CPU 上运行。
get_filename_component(_portable_source "../portable/PortableCompute.cpp" ABSOLUTE)
set(_score_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    set(_score_arch "${CMAKE_OSX_ARCHITECTURES}")
elseif(CMAKE_VS_PLATFORM_NAME)
    set(_score_arch "${CMAKE_VS_PLATFORM_NAME}")
endif()
string(TOLOWER "${_score_arch}" _score_arch)
if(_score_arch MATCHES "(x86_64|amd64|x64)")
    target_sources(mosaicraft_core PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance512.cpp"
    )
    set_property(SOURCE "${_portable_source}" "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance.cpp"
        TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_DEFINITIONS MOSAICRAFT_AVX2_DISTANCE)
    if(MSVC)
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance.cpp"
            TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS /arch:AVX2 /fp:precise)
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance512.cpp"
            TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS /arch:AVX512 /fp:precise)
    else()
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance.cpp"
            TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS -mavx2 -ffp-contract=off)
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance512.cpp"
            TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS -mavx512f -mavx512bw -mavx512dq -ffp-contract=off)
        if(MOSAICRAFT_LTO AND mosaicraft_ipo_supported)
            # 保持基线分派和各指令集专用对象的编译边界。
            set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance512.cpp"
                TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Release>:-fno-lto>")
        endif()
    endif()
elseif(_score_arch MATCHES "(aarch64|arm64)" AND NOT MSVC)
    target_sources(mosaicraft_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance.cpp")
    set_property(SOURCE "${_portable_source}"
        TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_DEFINITIONS MOSAICRAFT_NEON_DISTANCE)
    set_property(SOURCE "${_portable_source}" "${CMAKE_CURRENT_SOURCE_DIR}/FastDistance.cpp"
        TARGET_DIRECTORY mosaicraft_core APPEND PROPERTY COMPILE_OPTIONS -ffp-contract=off)
endif()
