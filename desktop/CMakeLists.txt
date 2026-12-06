cmake_minimum_required(VERSION 3.21)
project(MosaicraftDesktop LANGUAGES CXX)

find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network LinguistTools)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOUIC_SEARCH_PATHS "${CMAKE_CURRENT_SOURCE_DIR}/ui")
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(contracts "${CMAKE_CURRENT_SOURCE_DIR}/../contracts.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${contracts}")
file(READ "${contracts}" contract_json)
string(JSON mosaicraft_version GET "${contract_json}" softwareVersion)

qt_add_executable(MosaicraftDesktop WIN32 MACOSX_BUNDLE
    CanvasImageItem.cpp
    CanvasImageItem.h
    PreviewImage.cpp
    PreviewImage.h
    EditPage/DimensionEdit.h
    EditPage/MainWindowEditor.cpp
    ExportPage/ImagePreviewView.cpp
    ExportPage/ImagePreviewView.h
    ExportPage/MainWindowExport.cpp
    main.cpp
    MainWindow.cpp
    MainWindow.h
    MainWindowJobs.cpp
    MainWindowLibrary.cpp
    LibraryPage/LibraryRegistry.cpp
    LibraryPage/MainWindowLibraryReport.cpp
    LibraryPage/LibraryDialog.cpp
    LibraryPage/MainWindowLibraryPage.cpp
    MainWindowStartup.cpp
    ../tests/test_desktop.cpp
    Dialogs.cpp
    Dialogs.h
    LibraryLocation.cpp
    LibraryLocation.h
    ui/MainWindow.ui
    ui/SettingsDialog.ui
)
target_link_libraries(MosaicraftDesktop PRIVATE Qt6::Widgets Qt6::Network)

set(mosaicraft_icon_dir "${CMAKE_CURRENT_SOURCE_DIR}/resources")
qt_add_resources(MosaicraftDesktop mosaicraft_app_icon
    PREFIX "/icons"
    BASE "${mosaicraft_icon_dir}"
    FILES "${mosaicraft_icon_dir}/mosaicraft-icon.png"
)
if(WIN32)
    set(icon_rc "${CMAKE_CURRENT_BINARY_DIR}/mosaicraft-icon.rc")
    configure_file("${mosaicraft_icon_dir}/mosaicraft-icon.rc.in" "${icon_rc}" @ONLY)
    set_source_files_properties("${icon_rc}" PROPERTIES
        OBJECT_DEPENDS "${mosaicraft_icon_dir}/mosaicraft-icon.ico"
    )
    target_sources(MosaicraftDesktop PRIVATE WindowsTitleBar.cpp WindowsProjectAssociation.cpp "${icon_rc}")
    target_link_libraries(MosaicraftDesktop PRIVATE user32 shell32)
elseif(APPLE)
    set(bundle_icon "${mosaicraft_icon_dir}/mosaicraft-icon.icns")
    set_source_files_properties("${bundle_icon}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(MosaicraftDesktop PRIVATE "${bundle_icon}")
    set_target_properties(MosaicraftDesktop PROPERTIES MACOSX_BUNDLE_ICON_FILE mosaicraft-icon.icns)
endif()
target_include_directories(MosaicraftDesktop PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/..")
target_compile_definitions(MosaicraftDesktop PRIVATE
    MOSAICRAFT_DESKTOP_VERSION="${mosaicraft_version}"
)
if(MSVC)
    target_compile_options(MosaicraftDesktop PRIVATE /utf-8)
endif()
if(Qt6_VERSION VERSION_GREATER_EQUAL 6.7)
    # Avoid deferred target discovery splitting build paths that contain spaces.
    set(translation_source_targets SOURCE_TARGETS MosaicraftDesktop)
endif()
qt_add_translations(MosaicraftDesktop ${translation_source_targets}
    TS_FILES i18n/mosaicraft_en.ts
    RESOURCE_PREFIX "/i18n"
)
# Keep the Qt dialog translations available when the executable is deployed without the SDK.
if(TARGET Qt6::qmake)
    get_target_property(qt_qmake Qt6::qmake LOCATION)
    if(qt_qmake)
        execute_process(COMMAND "${qt_qmake}" -query QT_INSTALL_TRANSLATIONS
            OUTPUT_VARIABLE qt_translations_dir
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
        set(qt_chinese_catalog "${qt_translations_dir}/qtbase_zh_CN.qm")
        if(EXISTS "${qt_chinese_catalog}")
            qt_add_resources(MosaicraftDesktop qt_dialog_translations
                PREFIX "/i18n"
                BASE "${qt_translations_dir}"
                FILES "${qt_chinese_catalog}"
            )
        endif()
    endif()
endif()

if(WIN32 AND QT6_IS_SHARED_LIBS_BUILD)
    qt6_generate_deploy_script(TARGET MosaicraftDesktop OUTPUT_SCRIPT build_deploy_script
        CONTENT [[
            set(QT_DEPLOY_PREFIX "$<TARGET_FILE_DIR:MosaicraftDesktop>")
            set(QT_DEPLOY_BIN_DIR ".")
            set(QT_DEPLOY_PLUGINS_DIR "plugins")
            qt6_deploy_runtime_dependencies(
                EXECUTABLE "$<TARGET_FILE:MosaicraftDesktop>"
                GENERATE_QT_CONF
            )
        ]]
    )
    add_custom_command(TARGET MosaicraftDesktop POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -P "${build_deploy_script}"
        COMMENT "Deploying the Qt runtime beside MosaicraftDesktop"
        VERBATIM
    )
    # windeployqt selects qwindows by default. The desktop smoke test uses offscreen.
    if(TARGET Qt6::QOffscreenIntegrationPlugin)
        add_custom_command(TARGET MosaicraftDesktop POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:Qt6::QOffscreenIntegrationPlugin>"
                "$<TARGET_FILE_DIR:MosaicraftDesktop>/plugins/platforms/"
            VERBATIM
        )
    endif()
endif()

option(MOSAICRAFT_DEPLOY_QT "Install the GUI with a relocatable Qt runtime" OFF)
if(MOSAICRAFT_DEPLOY_QT)
    if(DEFINED MOSAICRAFT_QT_RELEASE_VERSION AND NOT Qt6_VERSION VERSION_EQUAL MOSAICRAFT_QT_RELEASE_VERSION)
        message(FATAL_ERROR "Desktop release requires Qt ${MOSAICRAFT_QT_RELEASE_VERSION}, found ${Qt6_VERSION}")
    endif()
    if(Qt6_VERSION VERSION_LESS 6.10)
        message(FATAL_ERROR "Desktop redistribution needs Qt 6.10+ for plugin selection")
    endif()
    if(WIN32 AND (NOT TARGET Qt6::QWebpPlugin OR NOT TARGET Qt6::QTiffPlugin))
        message(FATAL_ERROR "MOSAICRAFT_DEPLOY_QT requires the Qt Image Formats component (WebP and TIFF). Install it in the selected Qt SDK or prepare the pinned SDK with cmake -DMODE=Qt -P cmake/PrepareRelease.cmake.")
    endif()
    include(GNUInstallDirs)
    if(WIN32 AND TARGET mosaicraft)
        # The root install places the native backend and its DLLs at the prefix.
        set(CMAKE_INSTALL_BINDIR .)
    endif()
    install(TARGETS MosaicraftDesktop BUNDLE DESTINATION . RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    set(deploy_options)
    if(NOT APPLE)
        # The image picker supports WebP and TIFF.
        set(included_plugins qwebp qtiff)
        if(UNIX)
            # Qt's Linux SDK defaults to XCB deployment even when it includes Wayland.
            list(APPEND included_plugins qxcb qwayland)
            # Desktop users need X11/Wayland, not device-specific framebuffer backends.
            list(APPEND deploy_options EXCLUDE_PLUGINS qeglfs qlinuxfb qminimalegl qvkkhrdisplay qvnc qgtk3)
        endif()
        list(APPEND deploy_options INCLUDE_PLUGINS ${included_plugins})
    endif()
    if(WIN32)
        # The native backend installer already puts the MSVC runtime beside the GUI.
        list(APPEND deploy_options NO_COMPILER_RUNTIME)
    endif()
    if(WIN32 AND TARGET mosaicraft)
        qt6_generate_deploy_script(TARGET MosaicraftDesktop OUTPUT_SCRIPT deploy_script CONTENT "
            set(QT_DEPLOY_BIN_DIR .)
            set(QT_DEPLOY_LIB_DIR .)
            qt6_deploy_runtime_dependencies(EXECUTABLE \"$<TARGET_FILE:MosaicraftDesktop>\"
                GENERATE_QT_CONF NO_COMPILER_RUNTIME INCLUDE_PLUGINS qwebp qtiff)")
    else()
        qt_generate_deploy_app_script(TARGET MosaicraftDesktop OUTPUT_SCRIPT deploy_script ${deploy_options})
    endif()
    install(SCRIPT "${deploy_script}")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/../BRAND-NOTICE.txt" DESTINATION .)
    if(WIN32)
        install(FILES "${mosaicraft_icon_dir}/mosaicraft-project-icon.ico" DESTINATION "${CMAKE_INSTALL_BINDIR}")
        if(TARGET mosaicraft AND NOT CMAKE_CROSSCOMPILING)
            install(CODE [[
                if("$ENV{DESTDIR}" STREQUAL "" AND NOT "$ENV{MOSAICRAFT_STAGE_INSTALL}" STREQUAL "1")
                    execute_process(COMMAND "${CMAKE_INSTALL_PREFIX}/MosaicraftDesktop.exe" --register-project-file
                        COMMAND_ERROR_IS_FATAL ANY)
                endif()
            ]])
        endif()
        if(TARGET mosaicraft)
            set(MOSAICRAFT_QT_IFW_BIN_DIR "$ENV{MOSAICRAFT_QT_IFW_BIN_DIR}" CACHE PATH "Directory containing binarycreator.exe and installerbase.exe")
            if(MOSAICRAFT_QT_IFW_BIN_DIR)
                add_custom_target(mosaicraft_desktop_installer
                    COMMAND "${CMAKE_COMMAND}" "-DBUILD_DIR=${CMAKE_BINARY_DIR}" "-DBUILD_CONFIG=$<CONFIG>"
                        "-DQT_IFW_BIN_DIR=${MOSAICRAFT_QT_IFW_BIN_DIR}"
                        "-DSETUP_QT_DIR=${Qt6_DIR}" "-DSETUP_GENERATOR=${CMAKE_GENERATOR}"
                        "-DSETUP_PLATFORM=${CMAKE_GENERATOR_PLATFORM}" "-DSETUP_COMPILER=${CMAKE_CXX_COMPILER}"
                        "-DOUTPUT_FILE=${CMAKE_BINARY_DIR}/Mosaicraft_v${mosaicraft_version}_desktop_setup.exe"
                        -P "${CMAKE_CURRENT_SOURCE_DIR}/../cmake/MakeDesktopInstaller.cmake"
                    DEPENDS MosaicraftDesktop
                    VERBATIM)
            endif()
        endif()
    endif()
endif()

if(TARGET mosaicraft)
    add_dependencies(MosaicraftDesktop mosaicraft)
    if(TARGET MosaicraftWebUI)
        add_dependencies(MosaicraftDesktop MosaicraftWebUI)
    endif()
    if(APPLE)
        # Stage on every requested build, even when only the backend changed.
        set(backend_dir "$<TARGET_BUNDLE_CONTENT_DIR:MosaicraftDesktop>/MacOS")
        add_custom_target(mosaicraft_desktop_backend
            COMMAND ${CMAKE_COMMAND} -E make_directory "${backend_dir}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:mosaicraft>" "${backend_dir}"
            VERBATIM
        )
        add_dependencies(MosaicraftDesktop mosaicraft_desktop_backend)
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    add_test(NAME desktop_smoke COMMAND MosaicraftDesktop --smoke-test -platform offscreen)
    if(TARGET mosaicraft)
        set_tests_properties(desktop_smoke PROPERTIES
            ENVIRONMENT "MOSAICRAFT_DESKTOP_SMOKE_CLI=$<TARGET_FILE_DIR:MosaicraftDesktop>/$<TARGET_FILE_NAME:mosaicraft>")
    endif()
endif()
