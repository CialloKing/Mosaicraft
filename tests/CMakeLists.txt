add_executable(mosaicraft_tests EXCLUDE_FROM_ALL)
add_subdirectory(unit)
target_compile_definitions(mosaicraft_tests PRIVATE
    MOSAICRAFT_SMART_CROP=$<BOOL:${MOSAICRAFT_SMART_CROP}>
    MOSAICRAFT_SMART_CROP_CUDA=$<BOOL:${MOSAICRAFT_SMART_CROP_CUDA}>
    MOSAICRAFT_SMART_CROP_VULKAN=$<BOOL:${MOSAICRAFT_SMART_CROP_VULKAN}>)
target_link_libraries(mosaicraft_tests PRIVATE
    Mosaicraft::Core
)
target_include_directories(mosaicraft_tests PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/third_party/doctest
)

option(MOSAICRAFT_PYTHON_TESTS "Register optional Python integration and study tests" OFF)
add_test(NAME manifest_paths COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_manifest_paths.cmake")
add_test(NAME cuda_architecture_config COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_cuda_architectures.cmake")
add_test(NAME cuda_toolkit_config COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_cuda_toolkit.cmake")
add_test(NAME mosaicraft_tests COMMAND mosaicraft_tests)

add_executable(mosaicraft_regression_tests EXCLUDE_FROM_ALL support/RegressionFixtures.cpp)
add_subdirectory(regression)
if(MOSAICRAFT_SMART_CROP_CUTLASS)
    target_sources(mosaicraft_regression_tests PRIVATE regression/compute/SmartCropCudaInput.cpp)
    # The tensor parity test allocates device buffers directly through the CUDA runtime.
    target_link_libraries(mosaicraft_regression_tests PRIVATE CUDA::cudart)
endif()
target_link_libraries(mosaicraft_regression_tests PRIVATE
    Mosaicraft::Core
    "${MOSAICRAFT_JXL_LIBRARY}"
)
target_include_directories(mosaicraft_regression_tests PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/third_party/doctest
    "${MOSAICRAFT_JXL_INCLUDE_DIR}"
)
add_test(NAME mosaicraft_regression_tests COMMAND mosaicraft_regression_tests)
option(TESTS "Include Mosaicraft test targets in the default build" OFF)
set(_test_targets_default)
if(TESTS)
    set(_test_targets_default ALL)
endif()
add_custom_target(mosaicraft_test_targets ${_test_targets_default} DEPENDS mosaicraft
    mosaicraft_tests mosaicraft_regression_tests mosaicraft_release_check)
if(TARGET MosaicraftDesktop)
    add_dependencies(mosaicraft_test_targets MosaicraftDesktop)
endif()
if(TARGET MosaicraftDesktopSmoke)
    add_dependencies(mosaicraft_test_targets MosaicraftDesktopSmoke)
endif()
add_test(NAME documentation_native COMMAND mosaicraft_release_check --docs "${CMAKE_SOURCE_DIR}")
add_test(NAME cuda_build_info_native COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/test_cuda_build_info.cmake")
if(TARGET MosaicraftWebUI)
    add_executable(mosaicraft_webui_test_server EXCLUDE_FROM_ALL webui/ServerMain.cpp)
    target_link_libraries(mosaicraft_webui_test_server PRIVATE mosaicraft_webui_server)
    add_dependencies(mosaicraft_webui_test_server MosaicraftWebUI)
    add_dependencies(mosaicraft_test_targets mosaicraft_webui_test_server)
    add_test(NAME webui_entry COMMAND MosaicraftWebUI --help)
    add_test(NAME webui_native_smoke COMMAND mosaicraft_release_check
        "$<TARGET_FILE:mosaicraft_webui_test_server>" "${CMAKE_SOURCE_DIR}/contracts.json" --current)
    set_tests_properties(webui_native_smoke PROPERTIES TIMEOUT 240)
endif()
if(MOSAICRAFT_PYTHON_TESTS)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME portable_library COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/integration/portable_library.py"
        --cli "$<TARGET_FILE:mosaicraft>" --regression "$<TARGET_FILE:mosaicraft_regression_tests>")
    set_tests_properties(portable_library PROPERTIES TIMEOUT 120)
    add_test(NAME portable_project COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/integration/portable_project.py"
        --cli "$<TARGET_FILE:mosaicraft>")
    set_tests_properties(portable_project PROPERTIES TIMEOUT 180)
    add_test(NAME study_paths COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_study_paths.py")
    add_test(NAME dependency_dedup COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/integration/test_dependency_dedup.py")
endif()
