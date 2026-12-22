set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE dynamic)
set(VCPKG_CMAKE_SYSTEM_NAME Darwin)
set(VCPKG_OSX_ARCHITECTURES arm64)
set(VCPKG_OSX_DEPLOYMENT_TARGET 13.0)
set(VCPKG_BUILD_TYPE release)
set(VCPKG_CMAKE_CONFIGURE_OPTIONS "-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew")
if(PORT MATCHES "^qt")
    # vcpkg flattens QtCore.framework/Versions/A/QtCore to QtCore, which breaks
    # both the build tools and macdeployqt. Keep Qt's framework install names.
    set(VCPKG_FIXUP_MACHO_RPATH OFF)
    # The Qt ports move host tools from bin to tools/Qt6/bin after installation.
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS "-DCMAKE_INSTALL_RPATH:STRING=@loader_path/../../../lib")
endif()
