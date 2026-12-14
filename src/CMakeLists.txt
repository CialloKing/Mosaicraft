option(MOSAICRAFT_BUILD_DESKTOP "Build the Qt Widgets desktop application" OFF)
option(MOSAICRAFT_DESKTOP_WEBUI "Include the optional Web UI in a desktop build" OFF)
option(MOSAICRAFT_METAL "Build candidate Metal backend on macOS" OFF)
option(MOSAICRAFT_LTO "Experiment with link-time optimization for the Release shared libraries" OFF)

if(MOSAICRAFT_METAL)
    if(NOT APPLE)
        message(FATAL_ERROR "Metal requires macOS")
    endif()
    # Enable OBJCXX above both core/ and compute/ so mosaicraft_core inherits CMAKE_OBJCXX_COMPILE_OBJECT.
    enable_language(OBJCXX)
endif()

set(mosaicraft_ipo_supported FALSE)
if(MOSAICRAFT_LTO)
    if(WIN32 AND MSVC)
        # CMake 的 DLL 导出扫描无法读取 MSVC /GL 对象。
        message(WARNING "MOSAICRAFT_LTO is unavailable with MSVC DLL automatic exports")
    else()
        include(CheckIPOSupported)
        check_ipo_supported(RESULT mosaicraft_ipo_supported OUTPUT ipo_error LANGUAGES C CXX)
        if(mosaicraft_ipo_supported)
            message(STATUS "Mosaicraft LTO: enabled for Release shared libraries")
        else()
            message(WARNING "MOSAICRAFT_LTO is unavailable: ${ipo_error}")
        endif()
    endif()
endif()

add_subdirectory(core)
add_subdirectory(compute)
add_subdirectory(cli)

if(NOT MOSAICRAFT_BUILD_DESKTOP OR MOSAICRAFT_DESKTOP_WEBUI)
    add_subdirectory(webui)
endif()

if(WIN32)
    set(mosaicraft_icon_dir "${CMAKE_CURRENT_SOURCE_DIR}/desktop/resources")
    set(icon_rc "${CMAKE_CURRENT_BINARY_DIR}/mosaicraft-icon.rc")
    configure_file("${mosaicraft_icon_dir}/mosaicraft-icon.rc.in" "${icon_rc}" @ONLY)
    set_source_files_properties("${icon_rc}" PROPERTIES OBJECT_DEPENDS "${mosaicraft_icon_dir}/mosaicraft-icon.ico")

    # 各入口共用同一工具，管理员进程只加载系统库。
    add_executable(MosaicraftAvifHandler WIN32 windows/WindowsAvifHandlerMain.cpp "${icon_rc}")
    set_property(TARGET MosaicraftAvifHandler PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_link_libraries(MosaicraftAvifHandler PRIVATE advapi32 shell32)
    # CLI、Web UI 和 Qt 使用同一个 bin 目录，单独构建任一入口也会同步脚本。
    add_custom_target(mosaicraft_avif_script
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:MosaicraftAvifHandler>"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/windows/Set-AvifPropertyHandler.ps1"
            "$<TARGET_FILE_DIR:MosaicraftAvifHandler>/Set-AvifPropertyHandler.ps1"
        VERBATIM)
    add_dependencies(MosaicraftAvifHandler mosaicraft_avif_script)
    add_dependencies(mosaicraft MosaicraftAvifHandler)
    if(TARGET MosaicraftWebUI)
        add_dependencies(MosaicraftWebUI MosaicraftAvifHandler)
    endif()
endif()

if(MOSAICRAFT_BUILD_DESKTOP)
    add_subdirectory(desktop)
    if(MOSAICRAFT_QT_DEPLOY_SCRIPT)
        set(MOSAICRAFT_QT_DEPLOY_SCRIPT "${MOSAICRAFT_QT_DEPLOY_SCRIPT}" PARENT_SCOPE)
    endif()
endif()
