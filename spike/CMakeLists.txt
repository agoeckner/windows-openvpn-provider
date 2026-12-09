cmake_minimum_required(VERSION 3.25)
project(ovpn_spike CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: the loose-registered package has no VCLibs framework dependency.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_options(/EHsc /permissive- /utf-8 /bigobj /W3)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)

add_library(ovpn_spike_plugin SHARED plugin/plugin.cpp plugin/exports.def)
target_link_libraries(ovpn_spike_plugin PRIVATE windowsapp)

add_executable(ovpn-spike-host WIN32 host/main.cpp)
target_link_libraries(ovpn-spike-host PRIVATE windowsapp)

# ---- openvpn3 probe (Phase 0 h) ----
set(OPENVPN3_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../openvpn3" CACHE PATH "openvpn3 source tree")
find_package(asio CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
target_sources(ovpn_spike_plugin PRIVATE plugin/ovpn3_probe.cpp "${OPENVPN3_DIR}/openvpn/crypto/data_epoch.cpp")
target_include_directories(ovpn_spike_plugin PRIVATE "${OPENVPN3_DIR}")
target_compile_definitions(ovpn_spike_plugin PRIVATE
    ASIO_STANDALONE USE_ASIO HAVE_LZ4 USE_OPENSSL _CRT_SECURE_NO_WARNINGS ASIO_DISABLE_LOCAL_SOCKETS
    _WIN32_WINNT=0x0A00 OPENVPN_EXTERNAL_TUN_FACTORY OPENVPN_EXTERNAL_TRANSPORT_FACTORY)
target_link_libraries(ovpn_spike_plugin PRIVATE asio::asio fmt::fmt lz4::lz4 OpenSSL::SSL OpenSSL::Crypto
    iphlpapi ws2_32 crypt32 bcrypt rpcrt4 winmm)
