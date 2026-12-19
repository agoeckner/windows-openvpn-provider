cmake_minimum_required(VERSION 3.25)
project(windows_openvpn_provider CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT everywhere: the plug-in DLL must not depend on the VC++ runtime package.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_options(/EHsc /permissive- /utf-8 /bigobj /W3)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)

# openvpn3 core (MPL-2.0): git submodule at external/openvpn3, pinned by the submodule commit.
set(OPENVPN3_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/openvpn3" CACHE PATH "openvpn3 source tree")
if(NOT EXISTS "${OPENVPN3_DIR}/client/ovpncli.cpp")
    message(FATAL_ERROR "openvpn3 not found in ${OPENVPN3_DIR}. Run: git submodule update --init")
endif()

find_package(asio CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)

# ---- ovpn_core: openvpn3 + external tun/transport, no WinRT ----
add_library(ovpn_core STATIC
    src/core/session.cpp
    "${OPENVPN3_DIR}/openvpn/crypto/data_epoch.cpp")
target_include_directories(ovpn_core PUBLIC src/core PRIVATE "${OPENVPN3_DIR}")
# openvpn3's Windows code uses ANSI Win32 APIs: never define UNICODE for this target.
target_compile_definitions(ovpn_core PRIVATE
    ASIO_STANDALONE USE_ASIO HAVE_LZ4 USE_OPENSSL _CRT_SECURE_NO_WARNINGS ASIO_DISABLE_LOCAL_SOCKETS
    OPENVPN_EXTERNAL_TUN_FACTORY OPENVPN_EXTERNAL_TRANSPORT_FACTORY)
target_link_libraries(ovpn_core
    PRIVATE asio::asio fmt::fmt lz4::lz4 OpenSSL::SSL OpenSSL::Crypto
    PUBLIC iphlpapi ws2_32 crypt32 bcrypt rpcrt4 winmm)

# ---- ovpn_common: WinRT-free helpers shared by the plug-in and the app exports ----
add_library(ovpn_common STATIC src/common/config_xml.cpp)
target_include_directories(ovpn_common PUBLIC src/common)

# ---- ovpn_plugin.dll: IVpnPlugIn + background task (C++/WinRT), hosted by ovpn-plugin-host.exe ----
add_library(ovpn_plugin SHARED
    src/plugin/plugin.cpp src/plugin/background.cpp src/plugin/diag.cpp src/plugin/exports.cpp src/plugin/exports.def)
target_link_libraries(ovpn_plugin PRIVATE ovpn_core ovpn_common windowsapp ws2_32)

# ---- ovpn-plugin-host.exe: hidden app-container host that runs CoreApplication ----
add_executable(ovpn-plugin-host WIN32 src/host/main.cpp)
target_link_libraries(ovpn-plugin-host PRIVATE windowsapp)

# ---- unit tests ----
find_package(Catch2 3 CONFIG REQUIRED)
add_executable(unit_tests tests/unit_tests.cpp tests/profile_tests.cpp)
target_link_libraries(unit_tests PRIVATE ovpn_common ovpn_core Catch2::Catch2WithMain)
enable_testing()
add_test(NAME unit_tests COMMAND unit_tests)

# ---- core_harness: drives ovpn_core over Winsock against a real server ----
add_executable(core_harness tests/core_harness.cpp)
target_link_libraries(core_harness PRIVATE ovpn_core)

# ---- ovpncli_ref: openvpn3's own CLI (built-in transports, null tun), for comparison tests ----
option(BUILD_OVPNCLI_REF "Build openvpn3's reference CLI" OFF)
if (BUILD_OVPNCLI_REF)
    add_executable(ovpncli_ref "${OPENVPN3_DIR}/test/ovpncli/cli.cpp" "${OPENVPN3_DIR}/openvpn/crypto/data_epoch.cpp")
    target_include_directories(ovpncli_ref PRIVATE "${OPENVPN3_DIR}")
    target_compile_definitions(ovpncli_ref PRIVATE
        ASIO_STANDALONE USE_ASIO HAVE_LZ4 USE_OPENSSL _CRT_SECURE_NO_WARNINGS ASIO_DISABLE_LOCAL_SOCKETS
        OPENVPN_FORCE_TUN_NULL)
    target_link_libraries(ovpncli_ref PRIVATE asio::asio fmt::fmt lz4::lz4 OpenSSL::SSL OpenSSL::Crypto
        iphlpapi ws2_32 crypt32 bcrypt rpcrt4 winmm fwpuclnt wininet setupapi wtsapi32)
endif ()
