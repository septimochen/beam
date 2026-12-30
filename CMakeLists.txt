cmake_minimum_required(VERSION 3.25)
if(CMAKE_HOST_APPLE AND BEAM_ENABLE_DESKTOP)
    # Desktop builds follow the selected SDK, including existing build trees
    # that cached the former macOS 13 baseline. Homebrew/runtime dependencies
    # built for this macOS must not be linked into an older deployment target.
    set(beam_macos_sdk macosx)
    if(CMAKE_OSX_SYSROOT)
        set(beam_macos_sdk "${CMAKE_OSX_SYSROOT}")
    endif()
    execute_process(COMMAND xcrun --sdk "${beam_macos_sdk}" --show-sdk-version
        OUTPUT_VARIABLE beam_macos_version OUTPUT_STRIP_TRAILING_WHITESPACE
        COMMAND_ERROR_IS_FATAL ANY)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "${beam_macos_version}" CACHE STRING
        "Desktop deployment version (follows the selected macOS SDK)" FORCE)
    message(STATUS "Beam desktop targets macOS ${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()
include(cmake/BeamVersion.cmake)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${beam_version_file}")
project(Beam VERSION "${BEAM_RELEASE_VERSION}" LANGUAGES CXX)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "Use an out-of-tree build: cmake -S . -B build")
endif()

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(ANDROID)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

add_library(beam-core STATIC src/core/beam.cpp src/core/config.cpp)
add_library(Beam::Core ALIAS beam-core)
target_compile_features(beam-core PUBLIC cxx_std_23)
target_include_directories(beam-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(beam-core PRIVATE BEAM_VERSION="${PROJECT_VERSION}")

option(BEAM_ENABLE_QUIC "Build macOS/Linux QUIC transfers" ${UNIX})
option(BEAM_BUNDLE_MSQUIC "Install a private MsQuic runtime on Linux (macOS always bundles)" OFF)
if(BEAM_ENABLE_QUIC)
    if(NOT UNIX)
        message(FATAL_ERROR "Receive storage currently supports macOS/Linux only")
    endif()
    if(NOT TARGET OpenSSL::Crypto)
        # Homebrew upgrades can remove the versioned paths cached by FindOpenSSL.
        # Rediscover the headers and libraries together, including pkg-config hints.
        foreach(beam_openssl_entry OPENSSL_INCLUDE_DIR OPENSSL_CRYPTO_LIBRARY OPENSSL_SSL_LIBRARY)
            set(beam_openssl_path "$CACHE{${beam_openssl_entry}}")
            if(IS_ABSOLUTE "${beam_openssl_path}" AND NOT EXISTS "${beam_openssl_path}")
                unset(OPENSSL_INCLUDE_DIR CACHE)
                unset(OPENSSL_CRYPTO_LIBRARY CACHE)
                unset(OPENSSL_SSL_LIBRARY CACHE)
                get_cmake_property(beam_cache_entries CACHE_VARIABLES)
                foreach(beam_cache_entry IN LISTS beam_cache_entries)
                    if(beam_cache_entry MATCHES "^(_OPENSSL_|pkgcfg_lib__OPENSSL_|__pkg_config_(checked|arguments)__OPENSSL$)")
                        unset("${beam_cache_entry}" CACHE)
                    endif()
                endforeach()
                break()
            endif()
        endforeach()
        find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    endif()
    find_package(Threads REQUIRED)
    include(cmake/FindMsQuic.cmake)
    target_sources(beam-core PRIVATE src/core/identity.cpp src/core/routing.cpp src/core/transfer.cpp src/core/errors.cpp src/protocol/codec.cpp
        src/transfer/files.cpp src/transfer/content.cpp src/transfer/sync.cpp src/transport/msquic.cpp)
    target_include_directories(beam-core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_include_directories(beam-core SYSTEM PRIVATE "${MSQUIC_INCLUDE_DIR}")
    target_link_libraries(beam-core PRIVATE OpenSSL::Crypto Threads::Threads "${MSQUIC_LIBRARY}")
    target_compile_definitions(beam-core PUBLIC BEAM_HAS_QUIC=1)
endif()

option(BEAM_ENABLE_PAIRING "Build authenticated LAN pairing" ${BEAM_ENABLE_QUIC})
if(BEAM_ENABLE_PAIRING)
    if(NOT BEAM_ENABLE_QUIC)
        message(FATAL_ERROR "Pairing requires the QUIC identity core")
    endif()
    if(NOT TARGET OpenSSL::SSL)
        find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL Crypto)
    endif()
    target_sources(beam-core PRIVATE src/core/pairing.cpp src/protocol/pairing.cpp src/transport/pairing_tls.cpp third_party/qrcodegen/qrcodegen.cpp)
    target_include_directories(beam-core SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/qrcodegen")
    target_compile_definitions(beam-core PUBLIC BEAM_HAS_PAIRING=1)
    target_link_libraries(beam-core PRIVATE OpenSSL::SSL)
endif()

set(beam_optional_discovery ${BEAM_ENABLE_QUIC})
if(ANDROID)
    set(beam_optional_discovery OFF)
endif()
option(BEAM_ENABLE_DISCOVERY "Build LAN discovery with Bonjour/Avahi DNS-SD" ${beam_optional_discovery})
if(BEAM_ENABLE_DISCOVERY)
    if(NOT UNIX)
        message(FATAL_ERROR "LAN discovery currently supports macOS/Linux only")
    endif()
    find_package(Threads REQUIRED)
    find_path(DNSSD_INCLUDE_DIR dns_sd.h REQUIRED)
    if(NOT APPLE)
        find_library(DNSSD_LIBRARY NAMES dns_sd REQUIRED)
        target_link_libraries(beam-core PRIVATE "${DNSSD_LIBRARY}")
    endif()
    target_sources(beam-core PRIVATE src/discovery/dnssd.cpp)
    if(BEAM_ENABLE_QUIC)
        target_sources(beam-core PRIVATE src/discovery/lan.cpp src/discovery/desktop_records.cpp)
        if(NOT APPLE)
            find_package(PkgConfig REQUIRED)
            pkg_check_modules(AVAHI REQUIRED IMPORTED_TARGET avahi-client)
            target_link_libraries(beam-core PRIVATE PkgConfig::AVAHI)
        endif()
    endif()
    target_include_directories(beam-core SYSTEM PRIVATE "${DNSSD_INCLUDE_DIR}")
    target_link_libraries(beam-core PRIVATE Threads::Threads)
    target_compile_definitions(beam-core PUBLIC BEAM_HAS_DISCOVERY=1)
endif()

function(beam_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    endif()
endfunction()
beam_enable_warnings(beam-core)

if(BEAM_ENABLE_QUIC)
    add_library(beam-app-support STATIC src/desktop/service.cpp src/android/session.cpp)
    target_include_directories(beam-app-support PUBLIC "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(beam-app-support PUBLIC Beam::Core PRIVATE Threads::Threads)
    beam_enable_warnings(beam-app-support)
endif()

if(ANDROID)
    if(NOT BEAM_ENABLE_QUIC OR BEAM_ENABLE_DISCOVERY)
        message(FATAL_ERROR "Android requires QUIC with desktop DNS-SD discovery disabled")
    endif()
    target_sources(beam-core PRIVATE src/discovery/lan.cpp src/discovery/mobile.cpp src/discovery/mobile_dns.cpp)
    add_library(beam-android SHARED src/android/jni.cpp)
    target_link_libraries(beam-android PRIVATE beam-app-support)
    target_link_options(beam-android PRIVATE "-Wl,-z,max-page-size=16384")
    beam_enable_warnings(beam-android)
    return()
endif()

add_executable(beam src/cli/main.cpp)
target_link_libraries(beam PRIVATE Beam::Core)
beam_enable_warnings(beam)

option(BEAM_ENABLE_DESKTOP "Build the optional native macOS or Qt Linux tray app" OFF)
include(CTest)
if(BEAM_ENABLE_DESKTOP)
    add_subdirectory(src/desktop)
endif()

if(BUILD_TESTING)
    add_executable(beam-config-tests tests/config_tests.cpp)
    target_link_libraries(beam-config-tests PRIVATE Beam::Core)
    beam_enable_warnings(beam-config-tests)
    add_test(NAME config COMMAND beam-config-tests)
    if(UNIX)
        add_test(NAME clean COMMAND "${CMAKE_COMMAND}"
            "-DBEAM_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/clean-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/clean_tests.cmake")
        add_test(NAME msquic-dependency COMMAND "${CMAKE_COMMAND}"
            "-DBEAM_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/msquic-dependency-test"
            "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/msquic_dependency_tests.cmake")
        set_tests_properties(msquic-dependency PROPERTIES TIMEOUT 120)
        add_test(NAME dependency-download COMMAND "${CMAKE_COMMAND}"
            "-DBEAM_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/dependency-download-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/dependency_download_tests.cmake")
        add_test(NAME android-tools COMMAND "${CMAKE_COMMAND}"
            "-DBEAM_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/android-tools-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/android_tools_tests.cmake")
        add_test(NAME gradle-latest COMMAND "${CMAKE_COMMAND}"
            "-DBEAM_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/gradle-latest-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/gradle_latest_tests.cmake")
        add_test(NAME uninstall COMMAND "${CMAKE_COMMAND}"
            "-DBEAM_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/uninstall-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/uninstall_tests.cmake")
        add_test(NAME android-installer COMMAND "${CMAKE_COMMAND}"
            "-DBEAM_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}/android-installer-test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/android_install_tests.cmake")
        add_test(NAME install COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/install_smoke.sh"
            "${CMAKE_COMMAND}" "${CMAKE_CURRENT_BINARY_DIR}"
            "-DBEAM_HAS_DESKTOP=${BEAM_ENABLE_DESKTOP}"
            "-DBEAM_BUNDLE_MSQUIC=${BEAM_BUNDLE_MSQUIC}"
            "-DBEAM_HAS_QUIC=${BEAM_ENABLE_QUIC}"
            "-DBEAM_MACOS_VERSION=${CMAKE_OSX_DEPLOYMENT_TARGET}"
            "-DBEAM_MACOS_BUNDLE_ID=${BEAM_MACOS_BUNDLE_ID}"
            "-DBEAM_CONFIG=$<CONFIG>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/install_tests.cmake")
        if(APPLE AND BEAM_ENABLE_DESKTOP)
            add_test(NAME macos-bundle-identity COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/macos_bundle_identity.sh"
                "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}")
            set_tests_properties(macos-bundle-identity PROPERTIES TIMEOUT 90)
            add_test(NAME macos-lifecycle COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/macos_lifecycle.sh"
                "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}" "$<CONFIG>" "${BEAM_MACOS_BUNDLE_ID}")
            set_tests_properties(macos-lifecycle PROPERTIES TIMEOUT 120)
        endif()
    endif()
    add_executable(beam-core-tests tests/core_tests.cpp)
    target_link_libraries(beam-core-tests PRIVATE Beam::Core)
    beam_enable_warnings(beam-core-tests)
    add_test(NAME core COMMAND beam-core-tests)
    add_test(NAME cli COMMAND "${CMAKE_COMMAND}"
        "-DBEAM_EXECUTABLE=$<TARGET_FILE:beam>"
        "-DBEAM_VERSION=${PROJECT_VERSION}"
        "-DBEAM_HAS_QUIC=${BEAM_ENABLE_QUIC}"
        "-DBEAM_HAS_DISCOVERY=${BEAM_ENABLE_DISCOVERY}"
        "-DBEAM_HAS_PAIRING=${BEAM_ENABLE_PAIRING}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_tests.cmake")
    if(BEAM_ENABLE_DISCOVERY)
        add_executable(beam-discovery-tests tests/discovery_tests.cpp src/discovery/dnssd.cpp)
        target_compile_features(beam-discovery-tests PRIVATE cxx_std_23)
        target_include_directories(beam-discovery-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_include_directories(beam-discovery-tests SYSTEM PRIVATE "${DNSSD_INCLUDE_DIR}")
        target_link_libraries(beam-discovery-tests PRIVATE Threads::Threads)
        beam_enable_warnings(beam-discovery-tests)
        add_test(NAME discovery COMMAND beam-discovery-tests)
        set_tests_properties(discovery PROPERTIES TIMEOUT 10)
        if(BEAM_ENABLE_QUIC)
            add_executable(beam-mobile-mdns-tests tests/mobile_mdns_tests.cpp src/discovery/mobile.cpp src/discovery/mobile_dns.cpp)
            target_include_directories(beam-mobile-mdns-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
            target_link_libraries(beam-mobile-mdns-tests PRIVATE Beam::Core Threads::Threads)
            beam_enable_warnings(beam-mobile-mdns-tests)
            add_test(NAME mobile-mdns COMMAND beam-mobile-mdns-tests)
        endif()
        add_executable(beam-discovery-live-tests tests/discovery_live_tests.cpp)
        target_link_libraries(beam-discovery-live-tests PRIVATE Beam::Core)
        beam_enable_warnings(beam-discovery-live-tests)
    endif()
    if(BEAM_ENABLE_QUIC)
        if(BEAM_ENABLE_PAIRING)
            add_executable(beam-seamless-pairing-tests tests/seamless_pairing_tests.cpp)
            target_include_directories(beam-seamless-pairing-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
            target_link_libraries(beam-seamless-pairing-tests PRIVATE Beam::Core OpenSSL::Crypto)
            beam_enable_warnings(beam-seamless-pairing-tests)
            add_test(NAME seamless-pairing COMMAND beam-seamless-pairing-tests)
            set_tests_properties(seamless-pairing PROPERTIES TIMEOUT 90)
        endif()
        add_executable(beam-android-tests tests/android_tests.cpp)
        target_link_libraries(beam-android-tests PRIVATE beam-app-support)
        beam_enable_warnings(beam-android-tests)
        add_test(NAME android-session COMMAND beam-android-tests)
        set_tests_properties(android-session PROPERTIES TIMEOUT 45)
        add_executable(beam-routing-tests tests/routing_tests.cpp)
        target_include_directories(beam-routing-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(beam-routing-tests PRIVATE Beam::Core)
        beam_enable_warnings(beam-routing-tests)
        add_test(NAME routing COMMAND beam-routing-tests)
        add_executable(beam-identity-tests tests/identity_tests.cpp)
        target_link_libraries(beam-identity-tests PRIVATE Beam::Core OpenSSL::Crypto)
        beam_enable_warnings(beam-identity-tests)
        add_test(NAME identity COMMAND beam-identity-tests)
        add_executable(beam-device-management-tests tests/device_management_tests.cpp)
        target_link_libraries(beam-device-management-tests PRIVATE Beam::Core)
        beam_enable_warnings(beam-device-management-tests)
        add_test(NAME device-management COMMAND beam-device-management-tests)

        set_tests_properties(identity PROPERTIES TIMEOUT 15)
        add_executable(beam-transfer-tests tests/transfer_tests.cpp)
        target_include_directories(beam-transfer-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(beam-transfer-tests PRIVATE Beam::Core)
        beam_enable_warnings(beam-transfer-tests)
        add_test(NAME transfer COMMAND beam-transfer-tests)
        add_executable(beam-content-tests tests/content_tests.cpp)
        target_include_directories(beam-content-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(beam-content-tests PRIVATE Beam::Core)
        beam_enable_warnings(beam-content-tests)
        add_test(NAME content COMMAND beam-content-tests)
        add_executable(beam-phase2-tests tests/phase2_tests.cpp)
        target_include_directories(beam-phase2-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(beam-phase2-tests PRIVATE Beam::Core)
        beam_enable_warnings(beam-phase2-tests)
        find_program(OPENSSL_EXECUTABLE openssl REQUIRED)
        find_program(BASH_EXECUTABLE bash REQUIRED)
        add_test(NAME routing-localhost COMMAND "${BASH_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/routing_integration.sh"
            "$<TARGET_FILE:beam>" "$<TARGET_FILE:beam-routing-tests>")
        set_tests_properties(routing-localhost PROPERTIES TIMEOUT 45)
        add_test(NAME content-localhost COMMAND "${BASH_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/content_integration.sh"
            "$<TARGET_FILE:beam>" "$<TARGET_FILE:beam-content-tests>")
        set_tests_properties(content-localhost PROPERTIES TIMEOUT 90)
        add_test(NAME device-management-cli COMMAND "${BASH_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/device_management_cli.sh" "$<TARGET_FILE:beam>")
        add_test(NAME pairing-localhost COMMAND "${BASH_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/pairing_integration.sh" "$<TARGET_FILE:beam>" "${OPENSSL_EXECUTABLE}")
        set_tests_properties(pairing-localhost PROPERTIES TIMEOUT 45)
        add_test(NAME quic-localhost COMMAND "${BASH_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration.sh" "$<TARGET_FILE:beam>"
            "${OPENSSL_EXECUTABLE}" "$<TARGET_FILE:beam-transfer-tests>" "$<TARGET_FILE:beam-phase2-tests>")
        set_tests_properties(quic-localhost PROPERTIES TIMEOUT 120)
    endif()
    if(BEAM_ENABLE_DISCOVERY)
        if(BEAM_ENABLE_QUIC)
            add_custom_target(discovery-test
                COMMAND "$<TARGET_FILE:beam-discovery-live-tests>"
                COMMAND "${BASH_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration.sh"
                    "$<TARGET_FILE:beam>" "${OPENSSL_EXECUTABLE}"
                    "$<TARGET_FILE:beam-transfer-tests>" "$<TARGET_FILE:beam-phase2-tests>" discovery
                COMMAND "${BASH_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/mdns_integration.sh" "$<TARGET_FILE:beam>"
                DEPENDS beam-discovery-live-tests beam beam-transfer-tests beam-phase2-tests
                USES_TERMINAL)
        else()
            add_custom_target(discovery-test COMMAND "$<TARGET_FILE:beam-discovery-live-tests>"
                DEPENDS beam-discovery-live-tests USES_TERMINAL)
        endif()
    endif()
endif()

include(cmake/Install.cmake)
