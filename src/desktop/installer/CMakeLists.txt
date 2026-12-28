cmake_minimum_required(VERSION 3.21)
project(MosaicraftSetup LANGUAGES C CXX RC)

if(DEFINED MOSAICRAFT_QT_RELEASE_VERSION AND NOT MOSAICRAFT_QT_RELEASE_VERSION STREQUAL "")
    find_package(Qt6 ${MOSAICRAFT_QT_RELEASE_VERSION} EXACT REQUIRED COMPONENTS Widgets Network Svg Xml)
else()
    find_package(Qt6 6.10 REQUIRED COMPONENTS Widgets Network Svg Xml)
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
add_library(setup_ui STATIC
    SetupWizard.cpp
    SetupWizardDialog.h
    SetupWizardPages.cpp
    SetupWizardFlow.cpp
    SetupPlan.cpp
    SetupElevation.cpp
    SetupAppearance.cpp
)
set_target_properties(setup_ui PROPERTIES AUTOMOC ON)
target_link_libraries(setup_ui PUBLIC Qt6::Widgets Qt6::Network Qt6::Svg Qt6::Xml shell32 ole32 advapi32)
target_compile_definitions(setup_ui PUBLIC UNICODE _UNICODE NOMINMAX)
qt_add_resources(setup_ui "setup_brand" PREFIX "/setup" BASE "../resources" FILES "../resources/mosaicraft-icon.svg")
add_executable(SetupWizard WIN32 SetupMain.cpp)
target_link_libraries(SetupWizard PRIVATE setup_ui)

set(miniz "${CMAKE_CURRENT_SOURCE_DIR}/../../../third_party/miniz")
set(app_icon "${CMAKE_CURRENT_SOURCE_DIR}/../resources/mosaicraft-icon.ico")
configure_file(bundle.rc.in "${CMAKE_CURRENT_BINARY_DIR}/bundle.rc" @ONLY)
set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/bundle.rc" PROPERTIES OBJECT_DEPENDS "${SETUP_ARCHIVE};${app_icon}")
add_executable(SetupHost WIN32 SetupHost.cpp "${CMAKE_CURRENT_BINARY_DIR}/bundle.rc"
    "${miniz}/miniz.c" "${miniz}/miniz_zip.c" "${miniz}/miniz_tdef.c" "${miniz}/miniz_tinfl.c")
target_include_directories(SetupHost PRIVATE "${miniz}")
target_compile_definitions(SetupHost PRIVATE UNICODE _UNICODE NOMINMAX MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
target_link_libraries(SetupHost PRIVATE shell32 ole32 advapi32)
if(MSVC)
    target_compile_options(SetupWizard PRIVATE /utf-8)
    target_compile_options(setup_ui PRIVATE /utf-8)
    target_compile_options(SetupHost PRIVATE /utf-8)
    set_property(TARGET SetupHost PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(TESTS)
    enable_testing()
    add_executable(SetupWizardTests ../../../tests/installer/SetupWizard.cpp)
    target_include_directories(SetupWizardTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(SetupWizardTests PRIVATE setup_ui)
    if(MSVC)
        target_compile_options(SetupWizardTests PRIVATE /utf-8)
    endif()
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../../../contracts.json" contracts)
    string(JSON version GET "${contracts}" softwareVersion)
    file(MAKE_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    file(WRITE "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/version.txt" "${version}\n")
    set(updates "<Updates>\n")
    foreach(part IN ITEMS desktop webui smartcrop)
        string(SHA1 content_sha1 "test-${part}")
        string(APPEND updates "<PackageUpdate><Name>org.mosaicraft.${part}</Name><Version>${version}.1</Version>"
            "<ContentSha1>${content_sha1}</ContentSha1>"
            "<UpdateFile UncompressedSize=\"16777216\"/></PackageUpdate>\n")
    endforeach()
    file(WRITE "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/repository/Updates.xml" "${updates}</Updates>\n")
    configure_file(../../../LICENSE "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/LICENSE" COPYONLY)
    configure_file(../resources/mosaicraft-icon.png "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/icon.png" COPYONLY)
    foreach(scale IN ITEMS 1 1.25 1.5 2)
        add_test(NAME setup_wizard_${scale} COMMAND SetupWizardTests)
        set_tests_properties(setup_wizard_${scale} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_PLUGIN_PATH=$<TARGET_FILE_DIR:Qt6::QOffscreenIntegrationPlugin>/..;QT_SCALE_FACTOR=${scale};QT_QPA_FONTDIR=$ENV{WINDIR}/Fonts"
            ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
    endforeach()
endif()
