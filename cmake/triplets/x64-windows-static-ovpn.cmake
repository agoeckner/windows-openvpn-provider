set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
# Build ports with the same toolset as the project (VS 2026, v145): mixing toolsets produces
# unresolved STL symbols at link time.
set(VCPKG_PLATFORM_TOOLSET v145)
set(OPENSSL_NO_AUTOLOAD_CONFIG ON)
