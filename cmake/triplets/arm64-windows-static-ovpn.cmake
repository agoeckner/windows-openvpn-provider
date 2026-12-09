set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
# Same toolset as the project (VS 2026, v145); see x64-windows-static-ovpn.cmake.
set(VCPKG_PLATFORM_TOOLSET v145)
set(OPENSSL_NO_AUTOLOAD_CONFIG ON)
