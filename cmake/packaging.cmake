# Installation and packages (CPack), with urdpc's icon on every system
# (assets/icons, made by tools/icon-generator/generate.py):
#   macOS:   urdpc.app (icon in Contents/Resources) in a .dmg (DragNDrop)
#   Windows: urdpc.exe (icon resource) and urdpc-lavc.dll, NSIS installer
#            with Start menu entry, and a .zip
#   Linux:   /usr/lib/urdpc/{urdpc,liburdpc-lavc.so}, /usr/bin/urdpc,
#            urdpc.desktop and hicolor icons, in a .deb and a .tar.gz
# `cpack --config build/CPackConfig.cmake` (or `cmake --build build --target package`).

set(URDPC_ICONS ${CMAKE_CURRENT_SOURCE_DIR}/assets/icons)

if(APPLE)
    install(TARGETS urdpc BUNDLE DESTINATION . COMPONENT urdpc)
    set(CPACK_GENERATOR DragNDrop)
    set(CPACK_DMG_VOLUME_NAME urdpc)
    # the licence is in the bundle's folder, not a click-through on opening
    # the image (which also stops scripted mounts)
    set(CPACK_DMG_SLA_USE_RESOURCE_FILE_LICENSE OFF)
    set(CPACK_PACKAGE_ICON ${URDPC_ICONS}/urdpc.icns)
elseif(WIN32)
    install(TARGETS urdpc RUNTIME DESTINATION . COMPONENT urdpc)
    if(URDPC_LAVC_TARGET)
        install(TARGETS ${URDPC_LAVC_TARGET} RUNTIME DESTINATION . LIBRARY DESTINATION . COMPONENT urdpc)
    endif()
    set(CPACK_GENERATOR NSIS ZIP)
    set(CPACK_PACKAGE_INSTALL_DIRECTORY urdpc)
    set(CPACK_PACKAGE_EXECUTABLES urdpc urdpc)
    set(CPACK_NSIS_MUI_ICON ${URDPC_ICONS}/urdpc.ico)
    set(CPACK_NSIS_MUI_UNIICON ${URDPC_ICONS}/urdpc.ico)
    set(CPACK_NSIS_INSTALLED_ICON_NAME urdpc.exe)
    set(CPACK_NSIS_DISPLAY_NAME urdpc)
    set(CPACK_NSIS_PACKAGE_NAME urdpc)
    set(CPACK_NSIS_ENABLE_UNINSTALL_BEFORE_INSTALL ON)
else()
    include(GNUInstallDirs)
    install(TARGETS urdpc RUNTIME DESTINATION ${CMAKE_INSTALL_LIBDIR}/urdpc COMPONENT urdpc)
    if(URDPC_LAVC_TARGET)
        # found next to the executable at run time
        install(TARGETS ${URDPC_LAVC_TARGET} LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/urdpc COMPONENT urdpc)
    endif()
    install(CODE "file(MAKE_DIRECTORY \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\")
                  file(CREATE_LINK ../${CMAKE_INSTALL_LIBDIR}/urdpc/urdpc
                       \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}/urdpc\" SYMBOLIC)"
            COMPONENT urdpc)
    install(FILES packaging/linux/urdpc.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications COMPONENT urdpc)
    foreach(px 16 22 24 32 48 64 96 128 256 512)
        install(FILES ${URDPC_ICONS}/png/urdpc-${px}.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${px}x${px}/apps
                RENAME urdpc.png COMPONENT urdpc)
    endforeach()
    install(FILES ${URDPC_ICONS}/urdpc.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
            COMPONENT urdpc)
    set(CPACK_GENERATOR DEB TGZ)
    set(CPACK_PACKAGING_INSTALL_PREFIX /usr)
    set(CPACK_DEBIAN_PACKAGE_NAME urdpc)
    set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
    set(CPACK_DEBIAN_PACKAGE_SECTION net)
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
    # the drawn login form and manager: GTK 3 at run time (dlopen)
    set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "libgtk-3-0")
    set(CPACK_DEBIAN_PACKAGE_MAINTAINER "unreal-rdp")
endif()

set(CPACK_PACKAGE_NAME urdpc)
set(CPACK_PACKAGE_VENDOR unreal-rdp)
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "urdpc: RDP client (unreal-rdp-client)")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/alfishe/unreal-rdp-client")
set(CPACK_RESOURCE_FILE_LICENSE ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE)
set(CPACK_COMPONENTS_ALL urdpc)
set(CPACK_ARCHIVE_COMPONENT_INSTALL OFF)
set(CPACK_STRIP_FILES ON)
include(CPack)
