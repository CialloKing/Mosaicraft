set_target_properties(mosaicraft_core PROPERTIES OBJCXX_STANDARD 17 OBJCXX_STANDARD_REQUIRED ON)
find_program(MOSAICRAFT_XCRUN xcrun REQUIRED)
set(air "${CMAKE_BINARY_DIR}/generated/portable.air")
set(metallib "${CMAKE_BINARY_DIR}/generated/portable.metallib")
set(metal_header "${CMAKE_BINARY_DIR}/generated/PortableMetal.h")
add_custom_command(OUTPUT "${air}"
    COMMAND "${MOSAICRAFT_XCRUN}" -sdk macosx metal -std=metal3.0 -fno-fast-math -ffp-contract=off
        "-I${CMAKE_SOURCE_DIR}/src" -c "${CMAKE_CURRENT_SOURCE_DIR}/shaders/portable.metal"
        -o "${air}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/portable.metal" "${_core_dir}/features/GridWeights.inc" VERBATIM)
add_custom_command(OUTPUT "${metallib}"
    COMMAND "${MOSAICRAFT_XCRUN}" -sdk macosx metallib "${air}" -o "${metallib}"
    DEPENDS "${air}" VERBATIM)
add_custom_command(OUTPUT "${metal_header}"
    COMMAND "${CMAKE_COMMAND}" -DFORMAT=metal "-DINPUT=${metallib}" "-DOUTPUT=${metal_header}" -P "${_embed_shader}"
    DEPENDS "${metallib}" "${_embed_shader}" VERBATIM)
add_custom_target(mosaicraft_metal_shaders DEPENDS "${metal_header}")
add_dependencies(mosaicraft_core mosaicraft_metal_shaders)
target_sources(mosaicraft_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/MetalBackend.mm" "${metal_header}")
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/MetalBackend.mm"
    TARGET_DIRECTORY mosaicraft_core PROPERTIES COMPILE_FLAGS "-fobjc-arc")
target_compile_definitions(mosaicraft_core PRIVATE MOSAICRAFT_METAL)
target_link_libraries(mosaicraft_core PRIVATE "-framework Metal" "-framework Foundation")
