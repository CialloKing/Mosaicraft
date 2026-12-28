set(_webui_frontend "${CMAKE_CURRENT_SOURCE_DIR}/frontend")
set(workspaceStyle "${_webui_frontend}/styles/workspace.css")
set(workspaceIcons "${_webui_frontend}/assets/icons.svg")
set(commandShellScript "${_webui_frontend}/app/command-shell.js")
set(previewScript "${_webui_frontend}/preview/preview.js")
set(previewPickerScript "${_webui_frontend}/preview/preview-picker.js")
set(resultAnalysisScript "${_webui_frontend}/output/result-analysis.js")
set(outputPlanningScript "${_webui_frontend}/output/output-planning.js")
set(libraryVisualsScript "${_webui_frontend}/library/library-visuals.js")
set(libraryStitchScript "${_webui_frontend}/library/library-stitch.js")
set(previewInsightsScript "${_webui_frontend}/preview/preview-insights.js")
set(taskMetricsScript "${_webui_frontend}/tasks/task-metrics.js")
set(comparisonScript "${_webui_frontend}/tasks/comparison.js")
set(localPathScript "${_webui_frontend}/app/local-path-browser.js")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${workspaceStyle}" "${workspaceIcons}"
    "${commandShellScript}" "${previewScript}" "${previewPickerScript}" "${resultAnalysisScript}"
    "${outputPlanningScript}" "${libraryVisualsScript}" "${libraryStitchScript}" "${previewInsightsScript}" "${taskMetricsScript}"
    "${comparisonScript}" "${localPathScript}")
file(READ "${workspaceStyle}" workspaceCss)
file(READ "${workspaceIcons}" workspaceSvg)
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
set(cudaTemplateSizeFile "${CMAKE_SOURCE_DIR}/src/compute/cuda/TemplateFeatureSizes.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cudaTemplateSizeFile}")
file(READ "${cudaTemplateSizeFile}" cudaTemplateSizeSource)
string(REGEX MATCHALL "X\\([0-9]+, *[0-9]+\\)" cudaTemplateSizeRows "${cudaTemplateSizeSource}")
set(cudaTemplateSizeValues)
foreach(row IN LISTS cudaTemplateSizeRows)
    string(REGEX REPLACE "X\\(([0-9]+), *([0-9]+)\\)" "\"\\1x\\2\"" size "${row}")
    list(APPEND cudaTemplateSizeValues "${size}")
endforeach()
string(JOIN ", " cudaTemplateSizesJson ${cudaTemplateSizeValues})
configure_file("${_webui_frontend}/index.html" "${CMAKE_BINARY_DIR}/generated/index.html" @ONLY)

add_executable(MosaicraftWebUI server.cpp)
target_link_libraries(MosaicraftWebUI PRIVATE Mosaicraft::Core)
target_include_directories(MosaicraftWebUI PRIVATE
    "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/third_party/cpp-httplib")

add_custom_target(mosaicraft_webui_html
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:MosaicraftWebUI>"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_BINARY_DIR}/generated/index.html"
        "$<TARGET_FILE_DIR:MosaicraftWebUI>/index.html"
    VERBATIM)
add_dependencies(MosaicraftWebUI mosaicraft_webui_html)
