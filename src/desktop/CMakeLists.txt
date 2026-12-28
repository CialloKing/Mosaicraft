cmake_minimum_required(VERSION 3.21)
project(MosaicraftDesktop LANGUAGES CXX)

set(vcpkg_qt_prefix "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
if(DEFINED MOSAICRAFT_QT_RELEASE_VERSION AND NOT MOSAICRAFT_QT_RELEASE_VERSION STREQUAL "")
    find_package(Qt6 ${MOSAICRAFT_QT_RELEASE_VERSION} EXACT CONFIG REQUIRED
        COMPONENTS Widgets Network LinguistTools
        PATHS "${vcpkg_qt_prefix}/share/Qt6" NO_DEFAULT_PATH)
elseif(MOSAICRAFT_USE_VCPKG_QT)
    find_package(Qt6 6.5 CONFIG REQUIRED
        COMPONENTS Widgets Network LinguistTools
        PATHS "${vcpkg_qt_prefix}/share/Qt6" NO_DEFAULT_PATH)
else()
    find_package(Qt6 6.5 CONFIG REQUIRED COMPONENTS Widgets Network LinguistTools
        HINTS "${vcpkg_qt_prefix}/share/Qt6")
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOUIC_SEARCH_PATHS "${CMAKE_CURRENT_SOURCE_DIR}/ui")
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The root project reads and tracks contracts.json for the shared version.
set(mosaicraft_version "${Mosaicraft_VERSION}")

# Share the desktop implementation while keeping the smoke harness out of the shipped executable.
qt_add_library(MosaicraftDesktopLogic OBJECT
    app/DesktopApplication.cpp
    app/DesktopTheme.cpp
    app/DesktopTheme.h
    tasks/DesktopTasks.cpp
    canvas/CanvasImageItem.cpp
    canvas/CanvasImageItem.h
    canvas/PreviewImage.cpp
    canvas/PreviewImage.h
    pages/edit/DimensionEdit.h
    pages/edit/MainWindowEditor.cpp
    canvas/ImagePreviewView.cpp
    canvas/ImagePreviewView.h
    pages/export/MainWindowExport.cpp
    pages/export/MainWindowPlanning.cpp
    window/MainWindow.cpp
    window/MainWindow.h
    tasks/MainWindowJobs.cpp
    tasks/MainWindowTaskHistory.cpp
    libraries/MainWindowLibrary.cpp
    pages/library/widgets/LibraryCardWidget.cpp
    pages/library/widgets/LibraryCardWidget.h
    pages/library/widgets/LibraryColorWidgets.cpp
    pages/library/widgets/LibraryColorWidgets.h
    pages/library/LibraryDialog.cpp
    pages/library/widgets/LibraryIcons.cpp
    pages/library/widgets/LibraryIcons.h
    pages/library/materials/LibraryMaterialsWidget.cpp
    pages/library/materials/LibraryMaterialsWidget.h
    libraries/LibraryRegistry.cpp
    pages/library/settings/LibrarySettingsWidget.cpp
    pages/library/settings/LibrarySettingsWidget.h
    pages/library/stitch/LibraryStitchWidget.cpp
    pages/library/stitch/LibraryStitchWidget.h
    pages/library/LibraryWindowDialog.cpp
    pages/library/LibraryWindowDialog.h
    pages/library/materials/MainWindowLibraryMaterials.cpp
    pages/library/MainWindowLibraryPage.cpp
    pages/library/MainWindowLibraryReport.cpp
    pages/library/stitch/MainWindowLibraryStitch.cpp
    window/MainWindowStartup.cpp
    dialogs/Dialogs.cpp
    dialogs/Dialogs.h
    libraries/LibraryLocation.cpp
    libraries/LibraryLocation.h
    ui/MainWindow.ui
    ui/LibraryWindow.ui
    ui/SettingsDialog.ui
)
target_link_libraries(MosaicraftDesktopLogic PUBLIC Qt6::Widgets Qt6::Network Mosaicraft::Core)
target_include_directories(MosaicraftDesktopLogic PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/.." "${CMAKE_SOURCE_DIR}")
target_compile_definitions(MosaicraftDesktopLogic PUBLIC QT_NO_KEYWORDS PRIVATE
    MOSAICRAFT_DESKTOP_VERSION="${mosaicraft_version}"
)
if(MSVC)
    target_compile_options(MosaicraftDesktopLogic PUBLIC /utf-8)
endif()

if(APPLE AND MOSAICRAFT_DEPLOY_QT)
    # vcpkg's app-local step copies bare framework binaries into the bundle.
    # Let macdeployqt install complete frameworks before the app is signed.
    set(VCPKG_APPLOCAL_DEPS OFF)
endif()
qt_add_executable(MosaicraftDesktop WIN32 MACOSX_BUNDLE main.cpp)
target_link_libraries(MosaicraftDesktop PRIVATE MosaicraftDesktopLogic)

qt_add_resources(MosaicraftDesktopLogic mosaicraft_styles
    PREFIX "/styles"
    BASE ui
    FILES ui/MainWindow.qss ui/SettingsDialog.qss ui/LibraryWindow.qss
)

set(mosaicraft_icon_dir "${CMAKE_CURRENT_SOURCE_DIR}/resources")
# The toolbar PNGs are 4x exports of the SVG sources and load with Qt's built-in PNG support.
qt_add_resources(MosaicraftDesktopLogic mosaicraft_icons
    PREFIX "/icons"
    BASE "${mosaicraft_icon_dir}"
    FILES
        "${mosaicraft_icon_dir}/mosaicraft-icon.png"
        "${mosaicraft_icon_dir}/library.png"
        "${mosaicraft_icon_dir}/normalize.png"
        "${mosaicraft_icon_dir}/settings.png"
        "${mosaicraft_icon_dir}/shield.png"
        "${mosaicraft_icon_dir}/checkmark.png"
        "${mosaicraft_icon_dir}/light/chevron-down.png"
        "${mosaicraft_icon_dir}/light/chevron-up.png"
        "${mosaicraft_icon_dir}/light/tab-close.png"
        "${mosaicraft_icon_dir}/chevron-down.png"
        "${mosaicraft_icon_dir}/chevron-up.png"
        "${mosaicraft_icon_dir}/tab-close.png"
        "${mosaicraft_icon_dir}/tab-close-hover.png"
        "${mosaicraft_icon_dir}/view-modes/target.png"
        "${mosaicraft_icon_dir}/view-modes/result.png"
        "${mosaicraft_icon_dir}/view-modes/compare.png"
)
if(WIN32)
    target_sources(MosaicraftDesktopLogic PRIVATE platform/windows/WindowsFirstFrame.cpp platform/windows/WindowsTitleBar.cpp
        platform/windows/WindowsProjectAssociation.cpp platform/windows/WindowsPortableSettings.cpp platform/windows/WindowsAvifSettings.cpp)
    target_sources(MosaicraftDesktop PRIVATE "${icon_rc}")
    target_link_libraries(MosaicraftDesktopLogic PUBLIC user32 shell32 dwmapi gdi32 advapi32 ole32 uuid)
    add_dependencies(MosaicraftDesktop MosaicraftAvifHandler)
elseif(APPLE)
    set(bundle_icon "${mosaicraft_icon_dir}/mosaicraft-icon.icns")
    set_source_files_properties("${bundle_icon}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(MosaicraftDesktop PRIVATE "${bundle_icon}")
    set_target_properties(MosaicraftDesktop PROPERTIES MACOSX_BUNDLE_ICON_FILE mosaicraft-icon.icns)
endif()
set(translation_source_targets)
if(Qt6_VERSION VERSION_GREATER_EQUAL 6.7)
    # Avoid deferred target discovery splitting build paths that contain spaces.
    set(translation_source_targets SOURCE_TARGETS MosaicraftDesktopLogic)
endif()
qt_add_translations(MosaicraftDesktopLogic ${translation_source_targets}
    TS_FILES i18n/mosaicraft_en.ts
    RESOURCE_PREFIX "/i18n"
)
# Keep the Qt dialog translations available when the executable is deployed without the SDK.
set(qt_translations_dir "")
foreach(candidate IN ITEMS "${Qt6_DIR}/../../../translations" "${Qt6_DIR}/../../translations/Qt6")
    if(EXISTS "${candidate}/qtbase_zh_CN.qm")
        cmake_path(NORMAL_PATH candidate OUTPUT_VARIABLE qt_translations_dir)
        break()
    endif()
endforeach()
if(NOT EXISTS "${qt_translations_dir}/qtbase_zh_CN.qm" AND TARGET Qt6::qmake)
    get_target_property(qt_qmake Qt6::qmake LOCATION)
    if(qt_qmake)
        execute_process(COMMAND "${qt_qmake}" -query QT_INSTALL_TRANSLATIONS
            OUTPUT_VARIABLE qt_translations_dir
            OUTPUT_STRIP_TRAILING_WHITESPACE
        )
    endif()
endif()
if(EXISTS "${qt_translations_dir}/qtbase_zh_CN.qm")
    qt_add_resources(MosaicraftDesktopLogic qt_dialog_translations
        PREFIX "/i18n"
        BASE "${qt_translations_dir}"
        FILES "${qt_translations_dir}/qtbase_zh_CN.qm"
    )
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
        message(FATAL_ERROR "MOSAICRAFT_DEPLOY_QT requires the Qt Image Formats component (WebP and TIFF). Install it in the selected Qt SDK or enable the vcpkg desktop feature.")
    endif()
    include(GNUInstallDirs)
    if(WIN32 AND NOT MOSAICRAFT_DESKTOP_ARCHIVE_LAYOUT)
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
        # Keep the installer and qt.conf on the same layout for both vcpkg and SDK builds.
        qt6_generate_deploy_script(TARGET MosaicraftDesktop OUTPUT_SCRIPT deploy_script CONTENT "
            set(QT_DEPLOY_BIN_DIR \"${CMAKE_INSTALL_BINDIR}\")
            set(QT_DEPLOY_LIB_DIR \"${CMAKE_INSTALL_BINDIR}\")
            set(QT_DEPLOY_PLUGINS_DIR \"plugins\")
            qt6_deploy_runtime_dependencies(EXECUTABLE \"$<TARGET_FILE:MosaicraftDesktop>\"
                GENERATE_QT_CONF NO_COMPILER_RUNTIME INCLUDE_PLUGINS qwebp qtiff)")
    elseif(APPLE)
        qt_generate_deploy_app_script(TARGET MosaicraftDesktop OUTPUT_SCRIPT deploy_script ${deploy_options})
    else()
        # Preserve the installed project libraries and their adjusted search paths.
        qt6_generate_deploy_script(TARGET MosaicraftDesktop OUTPUT_SCRIPT deploy_script CONTENT "
            qt6_deploy_runtime_dependencies(EXECUTABLE \"$<TARGET_FILE:MosaicraftDesktop>\" GENERATE_QT_CONF
                ${deploy_options} POST_EXCLUDE_FILES \"$<TARGET_FILE:mosaicraft_core>\"
                    \"$<TARGET_FILE:mosaicraft_archive>\" \${_resolved})")
    endif()
    set(MOSAICRAFT_QT_DEPLOY_SCRIPT "${deploy_script}" PARENT_SCOPE)
    install(FILES "${CMAKE_SOURCE_DIR}/BRAND-NOTICE.txt" DESTINATION .)
    if(WIN32)
        install(FILES "${mosaicraft_icon_dir}/mosaicraft-project-icon.ico" DESTINATION "${CMAKE_INSTALL_BINDIR}")
        if(TARGET mosaicraft)
            set(MOSAICRAFT_QT_IFW_BIN_DIR "$ENV{MOSAICRAFT_QT_IFW_BIN_DIR}" CACHE PATH "Directory containing binarycreator.exe and installerbase.exe")
            if(MOSAICRAFT_QT_IFW_BIN_DIR)
                set(installer_targets MosaicraftDesktop mosaicraft)
                if(TARGET MosaicraftWebUI)
                    list(APPEND installer_targets MosaicraftWebUI)
                endif()
                add_custom_target(mosaicraft_desktop_installer
                    COMMAND "${CMAKE_COMMAND}" "-DBUILD_DIR=${CMAKE_BINARY_DIR}" "-DBUILD_CONFIG=$<CONFIG>"
                        "-DQT_IFW_BIN_DIR=${MOSAICRAFT_QT_IFW_BIN_DIR}"
                        "-DSETUP_QT_DIR=${Qt6_DIR}" "-DSETUP_GENERATOR=${CMAKE_GENERATOR}"
                        "-DSETUP_PLATFORM=${CMAKE_GENERATOR_PLATFORM}" "-DSETUP_COMPILER=${CMAKE_CXX_COMPILER}"
                        "-DOUTPUT_FILE=${CMAKE_BINARY_DIR}/Mosaicraft_v${mosaicraft_version}_desktop_setup.exe"
                        -P "${CMAKE_SOURCE_DIR}/cmake/MakeDesktopInstaller.cmake"
                    DEPENDS ${installer_targets}
                    VERBATIM)
            endif()
        endif()
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(MosaicraftDesktopSmoke EXCLUDE_FROM_ALL
        "${CMAKE_SOURCE_DIR}/tests/test_desktop.cpp"
        "${CMAKE_SOURCE_DIR}/tests/desktop/DesktopSmokeWindow.cpp"
        "${CMAKE_SOURCE_DIR}/tests/desktop/Workspace.cpp"
        "${CMAKE_SOURCE_DIR}/tests/desktop/Canvas.cpp"
        "${CMAKE_SOURCE_DIR}/tests/desktop/Library.cpp"
        "${CMAKE_SOURCE_DIR}/tests/desktop/Preview.cpp"
        "${CMAKE_SOURCE_DIR}/tests/desktop/Export.cpp"
        "${CMAKE_SOURCE_DIR}/tests/desktop/Backend.cpp")
    target_link_libraries(MosaicraftDesktopSmoke PRIVATE MosaicraftDesktopLogic)
    # Reuse the exact same generated form headers as the desktop implementation.
    set(ui_include "${CMAKE_CURRENT_BINARY_DIR}/MosaicraftDesktopLogic_autogen/include")
    if(CMAKE_CONFIGURATION_TYPES)
        string(APPEND ui_include "_$<CONFIG>")
    endif()
    target_include_directories(MosaicraftDesktopSmoke PRIVATE "${ui_include}")
    set_target_properties(MosaicraftDesktopSmoke PROPERTIES AUTOMOC OFF AUTOUIC OFF)
    if(UNIX AND MOSAICRAFT_DESKTOP_ARCHIVE_LAYOUT)
        # The verifier runs this binary beside the unpacked client, away from the build tree.
        if(APPLE)
            set(package_rpath "@executable_path/../Frameworks")
        else()
            set(package_rpath "$ORIGIN/../lib")
        endif()
        set_target_properties(MosaicraftDesktopSmoke PROPERTIES
            BUILD_WITH_INSTALL_RPATH ON INSTALL_RPATH "${package_rpath}")
    endif()
    if(WIN32 AND QT6_IS_SHARED_LIBS_BUILD)
        # Reuse the deployed runtime when the smoke target is built on its own.
        add_dependencies(MosaicraftDesktopSmoke MosaicraftDesktop)
        if(TARGET Qt6::QOffscreenIntegrationPlugin)
            add_custom_command(TARGET MosaicraftDesktopSmoke POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:Qt6::QOffscreenIntegrationPlugin>"
                    "$<TARGET_FILE_DIR:MosaicraftDesktopSmoke>/plugins/platforms/"
                VERBATIM)
        endif()
    endif()
    foreach(suite IN ITEMS workspace canvas library preview export codecs)
        add_test(NAME desktop_${suite} COMMAND MosaicraftDesktopSmoke --suite ${suite} -platform offscreen)
        set_tests_properties(desktop_${suite} PROPERTIES LABELS desktop TIMEOUT 180)
    endforeach()
endif()
