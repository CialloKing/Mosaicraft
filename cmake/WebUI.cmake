set(commandShellScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/command-shell.js")
set(previewScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/preview.js")
set(previewPickerScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/preview-picker.js")
set(resultAnalysisScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/result-analysis.js")
set(outputPlanningScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/output-planning.js")
set(libraryVisualsScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/library-visuals.js")
set(libraryStitchScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/library-stitch.js")
set(previewInsightsScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/preview-insights.js")
set(taskMetricsScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/task-metrics.js")
set(comparisonScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/comparison.js")
set(localPathScript "${CMAKE_CURRENT_SOURCE_DIR}/tools/command-builder/local-path-browser.js")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${commandShellScript}" "${previewScript}" "${previewPickerScript}" "${resultAnalysisScript}"
    "${outputPlanningScript}" "${libraryVisualsScript}" "${libraryStitchScript}" "${previewInsightsScript}" "${taskMetricsScript}"
    "${comparisonScript}" "${localPathScript}")
file(READ "${commandShellScript}" commandShellUiScript)
file(READ "${previewScript}" interactivePreviewScript)
file(READ "${previewPickerScript}" interactivePreviewPickerScript)
file(READ "${resultAnalysisScript}" taskResultAnalysisScript)
file(READ "${outputPlanningScript}" mosaicOutputPlanningScript)
file(READ "${libraryVisualsScript}" libraryVisualsUiScript)
file(READ "${libraryStitchScript}" libraryStitchUiScript)
file(READ "${previewInsightsScript}" mosaicPreviewInsightsScript)
file(READ "${taskMetricsScript}" taskMetricsUiScript)
file(READ "${comparisonScript}" comparisonUiScript)
file(READ "${localPathScript}" localPathUiScript)

# Keep the Web UI's presets in sync with the compiled CUDA dispatch table.
set(cudaTemplateSizeFile "${CMAKE_CURRENT_SOURCE_DIR}/compute/TemplateFeatureSizes.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cudaTemplateSizeFile}")
file(READ "${cudaTemplateSizeFile}" cudaTemplateSizeSource)
string(REGEX MATCHALL "X\\([0-9]+, *[0-9]+\\)" cudaTemplateSizeRows "${cudaTemplateSizeSource}")
set(cudaTemplateSizeValues)
foreach(row IN LISTS cudaTemplateSizeRows)
    string(REGEX REPLACE "X\\(([0-9]+), *([0-9]+)\\)" "\"\\1x\\2\"" size "${row}")
    list(APPEND cudaTemplateSizeValues "${size}")
endforeach()
string(JOIN ", " cudaTemplateSizesJson ${cudaTemplateSizeValues})
configure_file(tools/command-builder/index.html generated/index.html @ONLY)

add_executable(MosaicraftWebUI src/server.cpp)
target_link_libraries(MosaicraftWebUI PRIVATE Mosaicraft::Core)
target_include_directories(MosaicraftWebUI PRIVATE
    "${CMAKE_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cpp-httplib")

add_custom_target(mosaicraft_webui_html
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MosaicraftWebUI>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_BINARY_DIR}/generated/index.html"
        "$<TARGET_FILE_DIR:MosaicraftWebUI>/index.html"
    VERBATIM)
add_dependencies(MosaicraftWebUI mosaicraft_webui_html)
