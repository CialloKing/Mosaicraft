set(_webui_frontend "${CMAKE_CURRENT_SOURCE_DIR}/frontend")

# Read each source at configure time so the shipped Web UI stays self-contained.
function(webui_asset variable relative_path)
    set(path "${_webui_frontend}/${relative_path}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
    file(READ "${path}" content)
    if(relative_path MATCHES "[.]in$")
        string(CONFIGURE "${content}" content @ONLY)
    endif()
    # Each placeholder already occupies a line in index.html.
    string(REGEX REPLACE "\n$" "" content "${content}")
    set(${variable} "${content}" PARENT_SCOPE)
endfunction()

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

webui_asset(baseStyle styles/base.css)
webui_asset(workspaceCss styles/workspace.css)

webui_asset(workspaceSvg assets/icons.svg)

webui_asset(commandPreviewScript app/command-preview.js)
webui_asset(commandShellUiScript app/command-shell.js)
webui_asset(commandsScript app/commands.js.in)
webui_asset(draftScript app/drafts.js)
webui_asset(formScript app/forms.js.in)
webui_asset(localPathUiScript app/local-path-browser.js)
webui_asset(mainScript app/main.js)
webui_asset(navigationScript app/navigation.js)
webui_asset(payloadScript app/payloads.js)
webui_asset(restoreScript app/restore.js)
webui_asset(submitScript app/submit.js)

webui_asset(clientScript api/client.js)
webui_asset(serviceScript api/service.js.in)

webui_asset(libraryStitchUiScript library/library-stitch.js)
webui_asset(libraryVisualsUiScript library/library-visuals.js)
webui_asset(libraryReportsScript library/reports.js)

webui_asset(taskArtifactsScript tasks/artifacts.js)
webui_asset(comparisonUiScript tasks/comparison.js)
webui_asset(taskDetailsScript tasks/details.js)
webui_asset(taskMonitorScript tasks/monitor.js)
webui_asset(taskProgressScript tasks/progress.js)
webui_asset(jobStatusScript tasks/status.js)
webui_asset(taskMetricsUiScript tasks/task-metrics.js)

webui_asset(mosaicPreviewInsightsScript preview/preview-insights.js)
webui_asset(interactivePreviewPickerScript preview/preview-picker.js)
webui_asset(interactivePreviewScript preview/preview.js)

webui_asset(mosaicOutputPlanningScript output/output-planning.js)
webui_asset(taskResultAnalysisScript output/result-analysis.js)

configure_file("${_webui_frontend}/index.html" "${CMAKE_BINARY_DIR}/generated/index.html" @ONLY)

# The shipping and test entry points use the same compiled server implementation.
add_library(mosaicraft_webui_server OBJECT server.cpp Server.h)
target_link_libraries(mosaicraft_webui_server PUBLIC Mosaicraft::Core)
target_include_directories(mosaicraft_webui_server PRIVATE "${CMAKE_SOURCE_DIR}/third_party/cpp-httplib")
add_executable(MosaicraftWebUI main.cpp)
target_link_libraries(MosaicraftWebUI PRIVATE mosaicraft_webui_server)

add_custom_target(mosaicraft_webui_html
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:MosaicraftWebUI>"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_BINARY_DIR}/generated/index.html"
        "$<TARGET_FILE_DIR:MosaicraftWebUI>/index.html"
    VERBATIM)
add_dependencies(MosaicraftWebUI mosaicraft_webui_html)
