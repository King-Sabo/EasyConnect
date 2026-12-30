cmake_minimum_required(VERSION 3.21)
project(EasyConnect CXX)

# One project for both systems. The protocol (frame, mux, crc32) and EasyTun are
# shared; the device layer and the two shell tools have one source per system.
if(WIN32)
    if(NOT MSVC)
        message(FATAL_ERROR "On Windows, EasyConnect targets MSVC (Visual Studio 2022) only")
    endif()
    enable_language(RC)  # VERSIONINFO resources on the three exes
    # Static runtime (/MT, /MTd), matching the .vcxproj projects.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
elseif(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "EasyConnect supports Windows and Linux")
elseif(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

# ---------------------------------------------------------------------------
# EasyCommon -- the shared static library (device / framing / mux / driver).
# ---------------------------------------------------------------------------
add_library(EasyCommon STATIC common/frame.cpp common/mux.cpp)
target_include_directories(EasyCommon PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_compile_features(EasyCommon PUBLIC cxx_std_17)

if(WIN32)
    target_sources(EasyCommon PRIVATE common/device.cpp common/driver.cpp)
    target_compile_definitions(EasyCommon PUBLIC
        WIN32_LEAN_AND_MEAN UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(EasyCommon PUBLIC winusb setupapi cfgmgr32 ole32)

    add_executable(EasyServer server/server.cpp server/session.cpp server/EasyServer.rc)
    add_executable(EasyClient client/client.cpp client/link.cpp client/EasyClient.rc)
    add_executable(EasyTun    tun/main.cpp      tun/EasyTun.rc)
    foreach(tool EasyServer EasyClient EasyTun)
        target_link_libraries(${tool} PRIVATE EasyCommon)
    endforeach()
    # Wintun is loaded at run time via LoadLibrary, so it is no build dependency.
    target_link_libraries(EasyTun PRIVATE ws2_32 advapi32 iphlpapi)
    return()
endif()

# ---------------------------------------------------------------------------
# Linux
# ---------------------------------------------------------------------------
option(EASYCONNECT_STATIC_RUNTIME "Link libstdc++ and libgcc statically" ON)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)

target_sources(EasyCommon PRIVATE common/text_posix.cpp)
target_compile_options(EasyCommon PUBLIC -Wall -Wextra)
target_link_libraries(EasyCommon PUBLIC Threads::Threads)
if(EASYCONNECT_STATIC_RUNTIME)
    target_link_options(EasyCommon PUBLIC -static-libstdc++ -static-libgcc)
endif()

add_library(EasyDevice STATIC common/device_linux.cpp)
target_link_libraries(EasyDevice PUBLIC EasyCommon PkgConfig::LIBUSB)

set(EasyServer_src server/server_linux.cpp server/session.cpp)
set(EasyClient_src client/client_linux.cpp client/link.cpp)
set(EasyTun_src    tun/main.cpp)
foreach(tool EasyServer EasyClient EasyTun)
    string(TOLOWER ${tool} exe)
    add_executable(${tool} ${${tool}_src})
    target_link_libraries(${tool} PRIVATE EasyDevice)
    set_target_properties(${tool} PROPERTIES OUTPUT_NAME ${exe})
endforeach()

include(GNUInstallDirs)
install(TARGETS EasyServer EasyClient EasyTun RUNTIME)
configure_file(linux/easytun.service.in easytun.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/easytun.service DESTINATION lib/systemd/system)
install(FILES linux/70-easyconnect.rules DESTINATION lib/udev/rules.d)

# Tests: the same tools, linked against a fake cable (a Unix socket).
include(CTest)
if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_library(FakeDevice STATIC tests/device_fake.cpp)
    target_link_libraries(FakeDevice PUBLIC EasyCommon)
    foreach(tool EasyServer EasyClient EasyTun)
        string(TOLOWER ${tool} exe)
        add_executable(${tool}Test ${${tool}_src})
        target_link_libraries(${tool}Test PRIVATE FakeDevice)
        set_target_properties(${tool}Test PROPERTIES OUTPUT_NAME ${exe}_test)
    endforeach()
    add_executable(FramingTest tests/test_framing.cpp)
    target_link_libraries(FramingTest PRIVATE FakeDevice)
    target_include_directories(FramingTest PRIVATE client)
    add_test(NAME framing COMMAND FramingTest)
    foreach(t shell connect tunnel l3)
        add_test(NAME ${t} COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e.py
                 ${CMAKE_CURRENT_BINARY_DIR} ${t})
        set_tests_properties(${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    endforeach()
endif()
