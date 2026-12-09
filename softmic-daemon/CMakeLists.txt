# If not stated otherwise in this file or this component's license file the
# following copyright and licenses apply:
#
# Copyright 2026 RDK Management
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.16)
project(softmic-daemon LANGUAGES C CXX)

set(SOFTMIC_VERSION_MAJOR 0)
set(SOFTMIC_VERSION_MINOR 1)
execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE GIT_COMMIT_SHA
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(NOT GIT_COMMIT_SHA)
    set(GIT_COMMIT_SHA "unknown")
endif()

set(SOFTMIC_VERSION_PATCH ${GIT_COMMIT_SHA})
set(SOFTMIC_VERSION "${SOFTMIC_VERSION_MAJOR}.${SOFTMIC_VERSION_MINOR}.${SOFTMIC_VERSION_PATCH}")

include(GNUInstallDirs)

find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(WPEFrameworkCOM CONFIG REQUIRED)

pkg_check_modules(LWS REQUIRED IMPORTED_TARGET libwebsockets)
pkg_check_modules(WPEFRAMEWORKCORE REQUIRED IMPORTED_TARGET WPEFrameworkCore)
pkg_check_modules(WPEFRAMEWORKWEBSOCKET REQUIRED IMPORTED_TARGET WPEFrameworkWebSocket)

option(SOFTMIC_BUILD_TEST_APP "Build the softmic WebSocket sample client" OFF)
option(SOFTMIC_ENFORCE_EGRESS_PEERS "Enforce active container PID/UID check on app egress ports" OFF)

add_executable(softmic-daemon src/main.cpp)

target_compile_features(softmic-daemon PRIVATE cxx_std_17)
target_compile_options(softmic-daemon PRIVATE
    -Wall
    -Wextra
    -Werror
    -Wno-error=unused-parameter
)

target_compile_definitions(softmic-daemon PRIVATE
    PROJECT_VERSION="${SOFTMIC_VERSION}"
    $<$<BOOL:${SOFTMIC_ENFORCE_EGRESS_PEERS}>:SOFTMIC_ENFORCE_EGRESS_PEERS=1>
)

target_link_libraries(softmic-daemon PRIVATE
    PkgConfig::LWS
    WPEFrameworkCOM
    PkgConfig::WPEFRAMEWORKWEBSOCKET
    PkgConfig::WPEFRAMEWORKCORE
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)

install(TARGETS softmic-daemon RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES config/softmic.json DESTINATION /etc/softmic)
install(FILES systemd/softmic-daemon.service DESTINATION /lib/systemd/system)

if(SOFTMIC_BUILD_TEST_APP)
    add_executable(softmic-test-app src/test_client.cpp)
    target_compile_features(softmic-test-app PRIVATE cxx_std_17)
    target_compile_options(softmic-test-app PRIVATE
        -Wall
        -Wextra
        -Werror
        -Wno-error=unused-parameter
    )
    target_compile_definitions(softmic-test-app PRIVATE PROJECT_VERSION="${SOFTMIC_VERSION}")
    target_link_libraries(softmic-test-app PRIVATE
        PkgConfig::LWS
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
    install(TARGETS softmic-test-app RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
